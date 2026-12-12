// The SDL2 frontend of the GBA and Game Boy emulators (see gba_sdl.h).
//
// The portable machines carry the new debugger (debugui2) with them. This file cannot talk to it
// directly - the debugger's headers are part of the GameCube side, which needs the emulator's own
// precompiled header, and this module deliberately does not pull that in (see src/gba/Readme.md).
// The bridge in gba_debug.cpp is the host-facing half of it instead: this frontend starts and
// stops the debugger session through `DebugStart` / `DebugStop` and drives it from its event loop
// with `DebugPumpEvents` / `DebugFrame`.

#include "gba_sdl.h"
#include <set>
#include <string>
#include "gba.h"
#include "gba_audio.h"
#include "gba_bootrom.h"
#include "gba_debug.h"
#include "gb.h"

#define SDL_MAIN_HANDLED

#if defined(_WIN32) || defined(__APPLE__)
#include "SDL.h"
#else
#include <SDL2/SDL.h>
#endif

#include <cctype>
#include <cstring>
#include <vector>

#ifdef __EMSCRIPTEN__
#include <emscripten.h>
#endif

#include <memory>

namespace GBA
{
	/// <summary>
	/// What the frontend's own keys asked for. The two toggles (fast forward, full screen) are the
	/// state itself and live here across frames; the rest are requests for the iteration that saw
	/// the key and are cleared with the struct.
	/// </summary>
	struct Hotkeys
	{
		bool fastForward = false;		// F1 toggles
		bool fullscreen = false;		// F11 toggles
		bool debugger = false;			// F2
		bool screenshot = false;		// F12
		bool saveBattery = false;		// F5: write the cartridge's .sav
		bool saveState = false;			// F3: write the quick save of the current slot
		bool loadState = false;			// F4: read it back
		int slotStep = 0;				// Shift+F3 (-1) / Shift+F4 (+1): pick another slot
	};

	// ---------------------------------------------------------------------------------------
	// Small helpers
	// ---------------------------------------------------------------------------------------

	static bool HasExtension(const std::string& path, const char* extension)
	{
		size_t dot = path.find_last_of('.');
		if (dot == std::string::npos)
		{
			return false;
		}

		std::string ext = path.substr(dot);

		for (char& c : ext)
		{
			c = (char)tolower((unsigned char)c);
		}

		return ext == extension;
	}

	bool IsGameBoyImage(const std::string& path)
	{
		// .gba/.agb = Game Boy Advance, .gb/.gbc/.sgb and the .dmg/.cgb the selector offers as
		// well = the Game Boy family. A ROM with an ambiguous extension (.bin, .rom) is run with
		// the explicit `--gba <file>` form.
		return HasExtension(path, ".gba") || HasExtension(path, ".agb")
			|| HasExtension(path, ".gb") || HasExtension(path, ".gbc") || HasExtension(path, ".sgb")
			|| HasExtension(path, ".dmg") || HasExtension(path, ".cgb");
	}

	bool IsDmgImage(const std::string& path)
	{
		return HasExtension(path, ".gb") || HasExtension(path, ".gbc") || HasExtension(path, ".sgb")
			|| HasExtension(path, ".dmg") || HasExtension(path, ".cgb");
	}

	const char* const DefaultsFileName = "DefaultGBASettings.json";
	const char* const UserFileName = "GBASettings.json";

	GbaSettingsFiles FindSettingsFiles()
	{
		// The shipped defaults decide the directory: the user's file is the one next to them, and
		// the two are always a pair of the same directory, so that the settings window writes the
		// user's file where it read the defaults from. The places are the working directory (the
		// shipped build runs with Data/ in it) and the build directory of a run from the repository
		// root, which is how a developer build and the tests find them.
		static const char* const dirs[] = { "Data/", "../build/Data/", "build/Data/" };

		for (const char* dir : dirs)
		{
			std::string defaults = std::string(dir) + DefaultsFileName;
			FILE* probe = fopen(defaults.c_str(), "rb");

			if (probe == nullptr)
			{
				continue;
			}

			fclose(probe);

			GbaSettingsFiles files;
			files.defaults = defaults;
			files.user = std::string(dir) + UserFileName;
			return files;
		}

		// No shipped file anywhere: the built-in defaults are the configuration and a save writes
		// the user's file where the shipped build reads it from by default.
		GbaSettingsFiles files;
		files.defaults = std::string(dirs[0]) + DefaultsFileName;
		files.user = std::string(dirs[0]) + UserFileName;
		return files;
	}

	bool LoadSettings(const GbaSettingsFiles& files, GbaSettings& settings, std::string* error)
	{
		if (error != nullptr)
		{
			error->clear();
		}

		std::string defaultsError;
		std::string userError;

		// The shipped defaults first - the built-in ones stand in for a file that is not there -
		// and then the members the user's file names over them.
		bool defaultsOk = GbaSettings::Load(files.defaults, settings, &defaultsError);
		bool userOk = GbaSettings::Merge(files.user, settings, &userError);

		if (error != nullptr)
		{
			if (!defaultsError.empty() && !userError.empty())
			{
				*error = defaultsError + "; " + userError;
			}
			else if (!defaultsError.empty())
			{
				*error = defaultsError;
			}
			else
			{
				*error = userError;
			}
		}

		// Either file being unreadable is reported to the caller; the settings themselves are
		// runnable in every case (the defaults are what the reader leaves behind).
		return defaultsOk && userOk;
	}

	// The log sink: the cores report through GBA::Log, which the frontend routes to the console.
	static void FrontendLog(LogLevel level, const char* text, void* user)
	{
		static const char* names[] = { "error", "warning", "info", "debug" };
		int index = (int)level;
		if (index < 0 || index > 3)
		{
			index = 2;
		}

#ifdef __EMSCRIPTEN__
		// Every console line costs real time in the browser, and a game that rewrites a whole
		// register block each frame would repeat the same few warnings 60 times a second.
		// Each distinct message is reported once.
		static std::set<std::string> seen;
		if (seen.size() >= 512 || !seen.insert(text).second)
			return;
#endif

		printf("emu: [%s] %s\n", names[index], text);
#ifndef __EMSCRIPTEN__
		fflush(stdout);
#endif
	}

	// ---------------------------------------------------------------------------------------
	// The SDL2 host: the window, the streaming texture and the sound device
	// ---------------------------------------------------------------------------------------

	class Host
	{
	public:
		SDL_Window* window = nullptr;
		Uint32 windowID = 0;				// the id of `window`, to tell its events from the console's
		SDL_Renderer* renderer = nullptr;
		SDL_Texture* texture = nullptr;
		SDL_AudioDeviceID audio = 0;

		// The mixer buffer the audio callback plays (see gba_audio.h). The machine pushes into
		// it every frame; SDL pulls from it on its own audio thread.
		AudioBuffer sound;

		int width = 0;
		int height = 0;
		int sampleRate = 32768;
		bool vsync = false;
		bool audioEnabled = false;

		// The LCD effect (settings.video.lcdEffect, dmgemu's `lcd_effect`): the frame that is
		// shown is the blend of the machine's frame with the last one shown, which is the
		// ghosting an LCD has while the picture moves. `lcdBuffer` is that last shown frame; it
		// starts black, exactly as dmgemu's frame buffer does, so the first frames fade in.
		bool lcdEffect = true;
		std::vector<uint32_t> lcdBuffer;

		double fps = 0.0;
		int screenshots = 0;

		~Host()
		{
			if (audio != 0) SDL_CloseAudioDevice(audio);
			if (texture != nullptr) SDL_DestroyTexture(texture);
			if (renderer != nullptr) SDL_DestroyRenderer(renderer);
			if (window != nullptr) SDL_DestroyWindow(window);
		}
		
		bool embedded = false;
        const uint32_t* lastFrame = nullptr;

		bool Open(const char* title, int frameWidth, int frameHeight, const GbaSettings& settings)
		{
			width = frameWidth;
			height = frameHeight;
			sampleRate = settings.sampleRate;
			audioEnabled = settings.audioEnabled;
			lcdEffect = settings.lcdEffect;
			
			#ifdef __EMSCRIPTEN__
            embedded = true;
            #endif

			if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_AUDIO | SDL_INIT_GAMECONTROLLER | SDL_INIT_EVENTS) != 0)
			{
				printf("emu: SDL_Init failed: %s\n", SDL_GetError());
				return false;
			}
			
			if (!embedded) {
			    Uint32 flags = SDL_WINDOW_RESIZABLE;
			    
			    if (settings.fullscreen)
			    {
			    	flags |= SDL_WINDOW_FULLSCREEN_DESKTOP;
			    }
			    
			    int scale = settings.videoScale > 0 ? settings.videoScale : 1;
			    
			    window = SDL_CreateWindow(title, SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED,
			    	width * scale, height * scale, flags);
			    
			    if (window == nullptr)
			    {
			    	printf("emu: cannot create the window: %s\n", SDL_GetError());
			    	return false;
			    }
			    
			    windowID = SDL_GetWindowID(window);
			    
			    Uint32 rendererFlags = SDL_RENDERER_ACCELERATED;
			    
			    vsync = settings.vsync;
			    
			    if (vsync)
			    {
			    	rendererFlags |= SDL_RENDERER_PRESENTVSYNC;
			    }
			    
			    renderer = SDL_CreateRenderer(window, -1, rendererFlags);
			    
			    if (renderer == nullptr)
			    {
			    	// A machine without an accelerated renderer still runs the emulator.
			    	renderer = SDL_CreateRenderer(window, -1, SDL_RENDERER_SOFTWARE);
			    }
			    
			    if (renderer == nullptr)
			    {
			    	printf("emu: cannot create the renderer: %s\n", SDL_GetError());
			    	return false;
			    }
			    
			    SDL_SetHint(SDL_HINT_RENDER_SCALE_QUALITY, settings.integerScale ? "0" : "1");
			    
			    texture = SDL_CreateTexture(renderer, SDL_PIXELFORMAT_ARGB8888,
			    	SDL_TEXTUREACCESS_STREAMING, width, height);
			    
			    if (texture == nullptr)
			    {
			    	printf("emu: cannot create the texture: %s\n", SDL_GetError());
			    	return false;
			    }
			}

			if (audioEnabled)
			{
				// The device is opened in *callback* mode: the mixer buffer is what feeds it (see
				// gba_audio.h), and SDL calls AudioCallback on its own audio thread with a period
				// of `samples` frames. 512 frames is about 16 ms at the GBA's 32768 Hz: short
				// enough to not add much delay, long enough that the OS is not asked for a
				// miniature buffer.
				SDL_AudioSpec want{}, have{};
				want.freq = sampleRate;
				want.format = AUDIO_S16SYS;
				want.channels = 2;
				want.samples = 1024;
				want.callback = AudioCallback;
				want.userdata = &sound;

				audio = SDL_OpenAudioDevice(nullptr, 0, &want, &have, 0);

				if (audio == 0)
				{
					printf("emu: no audio device (%s); running silently\n", SDL_GetError());
					audioEnabled = false;
				}
				else
				{
					// The core follows the device's rate if it gave us another one. The buffer is
					// sized and primed before the device is started, so its first callbacks
					// already find the cushion of silence.
					sampleRate = have.freq;
					sound.Reset(have.freq, have.samples);
					sound.Prime();
					SDL_PauseAudioDevice(audio, 0);
				}
			}

			return true;
		}

		/// <summary>
		/// Show one frame. With the LCD effect on it is blended half and half with the frame
		/// before it (`(previous &gt;&gt; 1) + (current &gt;&gt; 1)`, the recipe dmgemu's
		/// `lcd_refresh` uses): a still picture settles after a few frames, a moving one leaves
		/// the ghosting a real LCD has. The blend is recursive - the buffer holds the frame that
		/// was shown, not the machine's - so the trail decays by half every frame. Each of the
		/// three colour bytes is halved on its own; the mask drops the bit that a shift pushes
		/// across a byte boundary. The machine's own frame is never touched, so `FrameBuffer()`
		/// - what the screenshots and the debug interface read - stays clean.
		/// </summary>
		void Present(const uint32_t* pixels)
		{
			const uint32_t* shown = pixels;

			if (lcdEffect)
			{
				size_t count = (size_t)width * (size_t)height;

				if (lcdBuffer.size() != count)
				{
					lcdBuffer.assign(count, 0);
				}

				for (size_t i = 0; i < count; i++)
				{
					lcdBuffer[i] = (0x7F7F7Fu & (lcdBuffer[i] >> 1)) + (0x7F7F7Fu & (pixels[i] >> 1));
				}

				shown = lcdBuffer.data();
			}
			
			if (embedded) { lastFrame = shown; return; }

			SDL_UpdateTexture(texture, nullptr, shown, width * 4);
			SDL_RenderClear(renderer);
			SDL_RenderCopy(renderer, texture, nullptr, nullptr);
			SDL_RenderPresent(renderer);
		}

		/// <summary>
		/// SDL's audio callback (dmgemu's `Mixer`): it plays what the machine pushed into the
		/// mixer buffer. `stream` holds `len` bytes of AUDIO_S16SYS stereo frames, and the buffer
		/// fills the whole of it - the samples it has, then silence.
		/// </summary>
		static void SDLCALL AudioCallback(void* userdata, Uint8* stream, int len)
		{
			AudioBuffer* mixer = (AudioBuffer*)userdata;

			if (mixer != nullptr)
			{
				mixer->Play((int16_t*)stream, len / (int)(2 * sizeof(int16_t)));
			}
		}

		/// <summary>True while the mixer buffer is short enough that another frame is needed at
		/// once to refill it (the catch-up of the frame loop).</summary>
		bool SoundStarving() const
		{
			return audio != 0 && audioEnabled && sound.Starving();
		}

		/// <summary>
		/// Steer the mixer's playback rate from the buffer's level (see AudioBuffer::UpdateClock):
		/// this is what lets the machine keep its own speed while the sound device's clock is
		/// slightly different.
		/// </summary>
		void UpdateAudioClock()
		{
			if (audio != 0 && audioEnabled)
			{
				sound.UpdateClock();
			}
		}

		/// <summary>Push the samples the machine mixed in one frame into the mixer buffer.</summary>
		void PushAudio(const int16_t* frames, int count)
		{
			if (audio != 0 && audioEnabled)
			{
				sound.Push(frames, count);
			}
		}

		/// <summary>
		/// The sound status for the window title: the delay the buffer adds, how far the device's
		/// clock is from the machine's (the mixer's rate correction), and the counters that say the
		/// sound is not keeping up.
		/// </summary>
		std::string AudioText() const
		{
			if (audio == 0 || !audioEnabled)
			{
				return std::string();
			}

			char text[128];
			snprintf(text, sizeof(text), " - sound %i ms", sound.LatencyMs());

			std::string status = text;

			int rate = sound.RatePermille();

			if (rate != 1000)
			{
				int delta = rate - 1000;
				snprintf(text, sizeof(text), " (%s%i.%i%%)", delta < 0 ? "-" : "+",
					(delta < 0 ? -delta : delta) / 10, (delta < 0 ? -delta : delta) % 10);
				status += text;
			}

			if (sound.Underruns() > 0 || sound.Drops() > 0)
			{
				snprintf(text, sizeof(text), " [%u gaps, %u drops]",
					sound.Underruns(), sound.Drops());
				status += text;
			}

			return status;
		}

		void HandleHotkey(const SDL_Event& event, Hotkeys& keys)
		{
			if (event.type != SDL_KEYDOWN)
			{
				return;
			}

			// Shift turns the two save state keys into the slot selection (F3/F4 write and read
			// the current slot, Shift+F3/Shift+F4 step through the ten of them).
			bool shift = (event.key.keysym.mod & KMOD_SHIFT) != 0;

			switch (event.key.keysym.sym)
			{
				case SDLK_F1: keys.fastForward = !keys.fastForward; break;
				case SDLK_F2: keys.debugger = true; break;
				case SDLK_F3: if (shift) keys.slotStep = -1; else keys.saveState = true; break;
				case SDLK_F4: if (shift) keys.slotStep = 1; else keys.loadState = true; break;
				case SDLK_F5: keys.saveBattery = true; break;
				case SDLK_F11: keys.fullscreen = !keys.fullscreen; break;
				case SDLK_F12: keys.screenshot = true; break;
				default: break;
			}
		}

		void ApplyFullscreen(bool fullscreen)
		{
			if (fullscreen != ((SDL_GetWindowFlags(window) & SDL_WINDOW_FULLSCREEN_DESKTOP) != 0))
			{
				SDL_SetWindowFullscreen(window, fullscreen ? SDL_WINDOW_FULLSCREEN_DESKTOP : 0);
			}
		}

		/// <summary>
		/// True when the event is the close of the window this frontend owns. SDL posts SDL_QUIT
		/// only when the *last* window of the process is closed, and the console's game selector
		/// keeps a window of its own open behind this one when the machine was started from the
		/// selector (issue #468), so the close of this window has to be seen here as well.
		/// </summary>
		bool CloseRequested(const SDL_Event& event) const
		{
			return event.type == SDL_WINDOWEVENT && event.window.event == SDL_WINDOWEVENT_CLOSE &&
				event.window.windowID == windowID;
		}

		void UpdateFps()
		{
			static uint32_t timer = 0;
			static int frames = 0;

			uint32_t now = SDL_GetTicks();

			if (timer == 0)
			{
				timer = now;
			}

			frames++;

			if (now - timer >= 1000)
			{
				fps = frames * 1000.0 / (now - timer);
				timer = now;
				frames = 0;
			}
		}

		void SaveScreenshot(const uint32_t* pixels)
		{
			SDL_Surface* surface = SDL_CreateRGBSurfaceWithFormat(0, width, height, 32,
				SDL_PIXELFORMAT_ARGB8888);

			if (surface == nullptr)
			{
				return;
			}

			for (int y = 0; y < height; y++)
			{
				memcpy((uint8_t*)surface->pixels + y * surface->pitch, pixels + (size_t)y * width,
					(size_t)width * 4);
			}

			char name[128];
			snprintf(name, sizeof(name), "emu_screenshot_%03i.bmp", screenshots++);
			SDL_SaveBMP(surface, name);
			SDL_FreeSurface(surface);

			printf("emu: screenshot -> %s\n", name);
		}

		/// <summary>
		/// Wait for the next frame boundary: the machine's own frame rate is the wall clock's
		/// (59.7275 Hz for both machines), whatever the display does. With vsync on the renderer
		/// already waits for the display, and this only takes up the slack between its refresh and
		/// the machine's (so a 120 Hz display does not run the machine twice as fast); with vsync
		/// off it is the only thing pacing the loop.
		/// </summary>
		void PaceFrame(uint64_t frameIndex, uint32_t startTicks, double frameMilliseconds, uint32_t& paceStart, uint64_t& paceFrames)
		{
			paceFrames++;
			uint32_t next = paceStart + (uint32_t)(frameMilliseconds * paceFrames);
			uint32_t now = SDL_GetTicks();

			if (now < next)
			{
				SDL_Delay(next - now);
			}
			else if (now > next + 250)
			{
				// The host could not keep up: rebase the schedule instead of spinning.
				paceStart = now;
				paceFrames = 0;
			}

			(void)frameIndex;
			(void)startTicks;
		}
	};

	// ---------------------------------------------------------------------------------------
	// Input
	// ---------------------------------------------------------------------------------------

	/// <summary>The key state of the GBA, mapped from the settings' bindings.</summary>
	class GbaInput
	{
		const GbaSettings& settings;
		uint16_t pressed = 0;
		SDL_GameController* controller = nullptr;

	public:
		explicit GbaInput(const GbaSettings& settings) : settings(settings)
		{
			if (SDL_NumJoysticks() > 0 && SDL_IsGameController(0))
			{
				controller = SDL_GameControllerOpen(0);
			}
		}

		~GbaInput()
		{
			if (controller != nullptr)
			{
				SDL_GameControllerClose(controller);
			}
		}

		uint16_t Pressed() const { return pressed; }

		/// <summary>Feed one SDL event to the key state. Answers false when the user asked to
		/// quit (the window's close button or Escape).</summary>
		bool Handle(const SDL_Event& event)
		{
			switch (event.type)
			{
				case SDL_QUIT:
					return false;

				case SDL_KEYDOWN:
				case SDL_KEYUP:
				{
					bool down = (event.type == SDL_KEYDOWN);

					if (event.key.keysym.sym == SDLK_ESCAPE && down)
					{
						return false;
					}

					// A host key that is bound to a GBA key toggles that key's bit. The binding
					// names are the ones SDL itself uses ("X", "Return", "Up", "Space"...).
					uint16_t bit = settings.KeyBitFor(SDL_GetKeyName(event.key.keysym.sym));

					if (bit != 0)
					{
						if (down) pressed |= bit; else pressed &= (uint16_t)~bit;
					}
					break;
				}

				case SDL_CONTROLLERBUTTONDOWN:
				case SDL_CONTROLLERBUTTONUP:
				{
					bool down = (event.type == SDL_CONTROLLERBUTTONDOWN);
					uint16_t bit = ControllerBit((SDL_GameControllerButton)event.cbutton.button);

					if (bit != 0)
					{
						if (down) pressed |= bit; else pressed &= (uint16_t)~bit;
					}
					break;
				}

				default:
					break;
			}

			return true;
		}

	private:
		/// <summary>The fixed game controller layout: A/B, Start/Back, the d-pad and the shoulders.</summary>
		static uint16_t ControllerBit(SDL_GameControllerButton button)
		{
			switch (button)
			{
				case SDL_CONTROLLER_BUTTON_A: return KEY_A;
				case SDL_CONTROLLER_BUTTON_B: return KEY_B;
				case SDL_CONTROLLER_BUTTON_X: return KEY_B;
				case SDL_CONTROLLER_BUTTON_Y: return KEY_A;
				case SDL_CONTROLLER_BUTTON_START: return KEY_START;
				case SDL_CONTROLLER_BUTTON_BACK: return KEY_SELECT;
				case SDL_CONTROLLER_BUTTON_DPAD_UP: return KEY_UP;
				case SDL_CONTROLLER_BUTTON_DPAD_DOWN: return KEY_DOWN;
				case SDL_CONTROLLER_BUTTON_DPAD_LEFT: return KEY_LEFT;
				case SDL_CONTROLLER_BUTTON_DPAD_RIGHT: return KEY_RIGHT;
				case SDL_CONTROLLER_BUTTON_LEFTSHOULDER: return KEY_L;
				case SDL_CONTROLLER_BUTTON_RIGHTSHOULDER: return KEY_R;
				default: return 0;
			}
		}
	};

	/// <summary>
	/// The key state of the Game Boy. The Game Boy has eight buttons and no bindings section of its
	/// own, so it takes the eight it shares with the Game Boy Advance from the settings: a binding
	/// of A, B, SELECT, START, RIGHT, LEFT, UP or DOWN drives the Game Boy too, and the two
	/// shoulder keys and the fast forward - which the Game Boy does not have - are ignored. The two
	/// machines therefore answer the same key with the same button, which is what a player moving
	/// between them expects (the default layout is A on X and B on Z, the way the two consoles have
	/// the buttons side by side). The controller layout stays the fixed one of the Game Boy
	/// Advance: its buttons are named on the pad itself, so there is nothing to map.
	/// </summary>
	class GbInput
	{
		const GbaSettings& settings;
		uint8_t pressed = 0;
		SDL_GameController* controller = nullptr;

	public:
		explicit GbInput(const GbaSettings& settings) : settings(settings)
		{
			if (SDL_NumJoysticks() > 0 && SDL_IsGameController(0))
			{
				controller = SDL_GameControllerOpen(0);
			}
		}

		~GbInput()
		{
			if (controller != nullptr)
			{
				SDL_GameControllerClose(controller);
			}
		}

		uint8_t Pressed() const { return pressed; }

		/// <summary>Feed one SDL event to the key state. Answers false when the user asked to
		/// quit (the window's close button or Escape).</summary>
		bool Handle(const SDL_Event& event)
		{
			switch (event.type)
			{
				case SDL_QUIT:
					return false;

				case SDL_KEYDOWN:
				case SDL_KEYUP:
				{
					bool down = (event.type == SDL_KEYDOWN);

					if (event.key.keysym.sym == SDLK_ESCAPE && down)
					{
						return false;
					}

					uint8_t bit = GbBit(settings.KeyBitFor(SDL_GetKeyName(event.key.keysym.sym)));

					if (bit != 0)
					{
						if (down) pressed |= bit; else pressed &= (uint8_t)~bit;
					}
					break;
				}

				case SDL_CONTROLLERBUTTONDOWN:
				case SDL_CONTROLLERBUTTONUP:
				{
					bool down = (event.type == SDL_CONTROLLERBUTTONDOWN);
					uint8_t bit = ControllerBit((SDL_GameControllerButton)event.cbutton.button);

					if (bit != 0)
					{
						if (down) pressed |= bit; else pressed &= (uint8_t)~bit;
					}
					break;
				}

				default:
					break;
			}

			return true;
		}

	private:
		/// <summary>The Game Boy button a Game Boy Advance keypad bit stands for, or 0 for the
		/// three actions the Game Boy has no button for (the two shoulders and the fast forward).</summary>
		static uint8_t GbBit(uint16_t gbaBit)
		{
			switch (gbaBit)
			{
				case KEY_A: return GbButtonA;
				case KEY_B: return GbButtonB;
				case KEY_SELECT: return GbButtonSelect;
				case KEY_START: return GbButtonStart;
				case KEY_RIGHT: return GbButtonRight;
				case KEY_LEFT: return GbButtonLeft;
				case KEY_UP: return GbButtonUp;
				case KEY_DOWN: return GbButtonDown;
				default: return 0;
			}
		}

		static uint8_t ControllerBit(SDL_GameControllerButton button)
		{
			switch (button)
			{
				case SDL_CONTROLLER_BUTTON_A: return GbButtonA;
				case SDL_CONTROLLER_BUTTON_B: return GbButtonB;
				case SDL_CONTROLLER_BUTTON_START: return GbButtonStart;
				case SDL_CONTROLLER_BUTTON_BACK: return GbButtonSelect;
				case SDL_CONTROLLER_BUTTON_DPAD_UP: return GbButtonUp;
				case SDL_CONTROLLER_BUTTON_DPAD_DOWN: return GbButtonDown;
				case SDL_CONTROLLER_BUTTON_DPAD_LEFT: return GbButtonLeft;
				case SDL_CONTROLLER_BUTTON_DPAD_RIGHT: return GbButtonRight;
				default: return 0;
			}
		}
	};

	// ---------------------------------------------------------------------------------------
	// The frame loops
	// ---------------------------------------------------------------------------------------

	static const double GbaFrameMilliseconds = 1000.0 * 228.0 * 1232.0 / (double)CyclesPerSecond;
	static const double GbFrameMilliseconds = 1000.0 * 154.0 * 456.0 / 4194304.0;

	// A sound device that stops calling the callback (it was removed, its driver stalled) must not
	// stop the machine: the frame loop never waits for it, and the mixer buffer's own drop rule is
	// what keeps the delay bounded in that case.
	static const int SoundCatchUpFrames = 1;

	/// <summary>
	/// Hand everything the machine mixed for the frame it just ran to the mixer buffer: the core
	/// queues its samples (`System::ReadAudio`) and the frontend pushes them, so the device always
	/// gets a whole frame at a time and the core's queue stays empty. With `discard` the samples
	/// are dropped instead, which is what fast forward wants (no stale audio when it ends).
	/// </summary>
	template <typename System>
	static void DrainFrameAudio(System& system, Host& host, std::vector<int16_t>& scratch, bool discard)
	{
		const int Chunk = 2048;			// frames per call; one frame of the machine is ~549

		scratch.resize((size_t)Chunk * 2);

		for (;;)
		{
			int got = system.ReadAudio(scratch.data(), Chunk);

			if (got <= 0)
			{
				break;
			}

			if (!discard)
			{
				host.PushAudio(scratch.data(), got);
			}
		}
	}
	
	namespace
	{
		struct GbaLoopState
		{
			GbaSystem system;
			GbaSettings settings;
			Host host;
			GbaInput input;
			std::vector<int16_t> samples;
			Hotkeys keys;
			int slot = 0;
			bool running = true;
			uint32_t paceStart = 0;
			uint64_t paceFrames = 0;
			uint64_t frames = 0;

			explicit GbaLoopState(const GbaSettings& s)
				: settings(s), input(settings)
			{
				keys.fullscreen = settings.fullscreen;
			}
		};

				void GbaStep(void* arg)
		{
			auto* ctx = static_cast<GbaLoopState*>(arg);
			if (ctx == nullptr || !ctx->running)
			{
				return;
			}

#ifndef __EMSCRIPTEN__
			// En escritorio la función lee sus propios eventos; en wasm llegan por
			// PortableEvent y se acumulan en ctx->keys.
			{
				Hotkeys pressed;
				pressed.fastForward = ctx->keys.fastForward;
				pressed.fullscreen = ctx->keys.fullscreen;

				DebugPumpEvents();

				SDL_Event event;
				while (SDL_PollEvent(&event))
				{
					ctx->host.HandleHotkey(event, pressed);

					if (!ctx->input.Handle(event) || ctx->host.CloseRequested(event))
					{
						ctx->running = false;
					}
				}

				ctx->keys = pressed;
			}
#endif

			if (ctx->keys.debugger)
			{
				if (DebugActive())
					DebugStop();
				else
					DebugStart();
			}

			if (!ctx->running)
			{
				return;
			}

			ctx->host.ApplyFullscreen(ctx->keys.fullscreen);

			if (ctx->keys.saveBattery)
			{
				std::string saveError;
				ctx->system.SaveBattery(&saveError);
				printf("gba: battery saved%s%s\n", saveError.empty() ? "" : " - ", saveError.c_str());
			}

			if (ctx->keys.slotStep != 0)
			{
				ctx->slot = (ctx->slot + ctx->keys.slotStep + (MaxStateSlot + 1)) % (MaxStateSlot + 1);
				printf("gba: save state slot %i\n", ctx->slot);
			}

			if (ctx->keys.saveState || ctx->keys.loadState)
			{
				std::string path = ctx->system.StateFilePath(ctx->slot);
				std::string stateError;
				bool ok = ctx->keys.saveState
					? ctx->system.SaveStateFile(path, &stateError)
					: ctx->system.LoadStateFile(path, &stateError);

				printf("gba: %s slot %i (%s)%s%s\n",
					ctx->keys.saveState ? "state saved to" : "state loaded from",
					ctx->slot, path.c_str(), ok ? "" : " - ", ok ? "" : stateError.c_str());
			}

			if (ctx->keys.fastForward)
			{
				for (int i = 0; i < 4; i++)
				{
					ctx->system.SetPressedKeys(ctx->input.Pressed());
					ctx->system.RunFrame();
					ctx->frames++;
				}

				DrainFrameAudio(ctx->system, ctx->host, ctx->samples, true);
			}
			else
			{
				uint32_t started = SDL_GetTicks();

				ctx->system.SetPressedKeys(ctx->input.Pressed());
				ctx->system.RunFrame();
				ctx->frames++;
				DrainFrameAudio(ctx->system, ctx->host, ctx->samples, false);

				for (int extra = 1; extra < SoundCatchUpFrames && ctx->host.SoundStarving(); extra++)
				{
					if (SDL_GetTicks() - started >= (uint32_t)GbaFrameMilliseconds)
					{
						break;
					}

					ctx->system.RunFrame();
					ctx->frames++;
					DrainFrameAudio(ctx->system, ctx->host, ctx->samples, false);
				}

				ctx->host.UpdateAudioClock();
			}

			ctx->host.Present(ctx->system.FrameBuffer());

			if (ctx->keys.screenshot)
			{
				ctx->host.SaveScreenshot(ctx->system.FrameBuffer());
			}

			ctx->host.UpdateFps();

			if (ctx->settings.showFps && ctx->host.window != nullptr)
			{
				char title[256];
				snprintf(title, sizeof(title), "pureikyubu GBA - %s - state %i - %.1f fps%s%s%s",
					ctx->system.RomTitle().empty()
						? (ctx->system.LinkMode() ? "link mode" : "no cartridge")
						: ctx->system.RomTitle().c_str(),
					ctx->slot,
					ctx->host.fps,
					ctx->host.AudioText().c_str(),
					ctx->keys.fastForward ? " [fast forward]" : "",
					ctx->system.Link().Peer() != nullptr ? " [linked]" : "");
				SDL_SetWindowTitle(ctx->host.window, title);
			}

			DebugFrame();

#ifdef __EMSCRIPTEN__
			ctx->keys.debugger = false;
			ctx->keys.screenshot = false;
			ctx->keys.saveBattery = false;
			ctx->keys.saveState = false;
			ctx->keys.loadState = false;
			ctx->keys.slotStep = 0;
#else
			ctx->host.PaceFrame(ctx->frames, ctx->paceStart, GbaFrameMilliseconds,
				ctx->paceStart, ctx->paceFrames);
#endif
		}
	}
	
#ifdef __EMSCRIPTEN__
    static std::unique_ptr<GbaLoopState> g_portable;
	static double g_portableLast = 0.0;
    static double g_portableAcc = 0.0;
    static int g_portableLog = 0;

    
    void PortableEnd();

    bool PortableBegin(const std::string& romPath, const GbaSettings& settings)
    {
    	SetLogSink(FrontendLog, nullptr);
    	PortableEnd();
    
    	g_portable = std::make_unique<GbaLoopState>(settings);
    	GbaLoopState& s = *g_portable;
    	s.settings.debugger = false;        // debugui2 abriría otro contexto GL
    	s.system.ApplySettings(s.settings);
    
    	std::string error;
    	if (!romPath.empty() && !s.system.LoadRomFile(romPath, error))
    	{
    		printf("gba: cannot load the ROM: %s\n", error.c_str());
    		g_portable.reset();
    		return false;
    	}
    
    	s.system.Reset();
    
    	if (!s.host.Open("pureikyubu GBA", ScreenWidth, ScreenHeight, s.settings))
    	{
    		g_portable.reset();
    		return false;
    	}
    
    	s.system.SetSampleRate(s.host.sampleRate);
    	SetDebugMachine(&s.system);
		g_portableLast = emscripten_get_now();
	    g_portableAcc = 0.0;
    	return true;
    }
#endif

	int RunSdlFrontend(const std::string& romPath, bool linkMode, const GbaSettings& settings)
	{
		SetLogSink(FrontendLog, nullptr);

		auto state = std::make_unique<GbaLoopState>(settings);
		state->system.ApplySettings(settings);

		std::string error;

		if (!romPath.empty())
		{
			if (!state->system.LoadRomFile(romPath, error))
			{
				printf("gba: cannot load the ROM: %s\n", error.c_str());
				return 2;
			}
		}

		if (linkMode && !state->system.RomLoaded())
		{
			printf("gba: no cartridge, the boot ROM link driver is in charge\n");
		}

		state->system.Reset();

		printf("gba: %s\n", state->system.Describe().c_str());
		printf("gba: the boot ROM animation runs for %i frames\n", BootRom::GbaAnimationFrames());

		if (!state->host.Open("pureikyubu GBA", ScreenWidth, ScreenHeight, settings))
		{
			return 3;
		}

		state->system.SetSampleRate(state->host.sampleRate);
		state->paceStart = SDL_GetTicks();

		SetDebugMachine(&state->system);
		DebugStart(settings.debugger);

#ifdef __EMSCRIPTEN__
		// Nota: emscripten_set_main_loop_arg con simulate_infinite_loop = 1 no retorna
		// normalmente; guarda el puntero si necesitas limpiarlo desde un shutdown explícito.
		emscripten_set_main_loop_arg(GbaStep, state.get(), 0, 1);
		return 0;
#else
		while (state->running)
		{
			GbaStep(state.get());
		}

		DebugStop();

		std::string saveError;
		state->system.SaveBattery(&saveError);

		return 0;
#endif
	}

	namespace
	{
		struct GbLoopState
		{
			GbSystem system;
			GbaSettings settings;
			Host host;
			GbInput input;
			std::vector<int16_t> samples;
			Hotkeys keys;
			int slot = 0;
			bool running = true;
			uint32_t paceStart = 0;
			uint64_t paceFrames = 0;
			uint64_t frames = 0;

			// El mando debe estar inicializado antes de construir GbInput.
			explicit GbLoopState(const GbaSettings& s)
				: settings((SDL_InitSubSystem(SDL_INIT_GAMECONTROLLER), s)), input(settings)
			{
				keys.fullscreen = settings.fullscreen;
			}
		};

		// 0 = bien, 2 = fallo de ROM, 3 = fallo de SDL
		int GbStart(GbLoopState& s, const std::string& romPath, bool forceDmg)
		{
			GbSettings gbSettings = GbSettings::Defaults();
			gbSettings.sampleRate = s.settings.sampleRate;
			gbSettings.highPassFilter = s.settings.highPassFilter;
			gbSettings.useBootRom = s.settings.useCustomBootRom;
			gbSettings.logLevel = s.settings.logLevel;
			gbSettings.cgb = !forceDmg;
			gbSettings.bootRomPath = forceDmg ? s.settings.dmgBiosPath : s.settings.cgbBiosPath;
			s.system.ApplySettings(gbSettings);

			std::string error;
			if (!romPath.empty() && !s.system.LoadRomFile(romPath, error))
			{
				printf("gb: cannot load the ROM: %s\n", error.c_str());
				return 2;
			}

			s.system.Reset();
			printf("gb: %s\n", s.system.Describe().c_str());

			if (!s.host.Open("pureikyubu Game Boy", GbScreenWidth, GbScreenHeight, s.settings))
				return 3;

			s.system.SetSampleRate(s.host.sampleRate);
			SetDebugMachine(&s.system);
			s.paceStart = SDL_GetTicks();
			return 0;
		}

		void GbStep(void* arg)
		{
			auto* ctx = static_cast<GbLoopState*>(arg);
			if (ctx == nullptr || !ctx->running)
				return;

			auto& [system, settings, host, input, samples, keys, slot, running,
				paceStart, paceFrames, frames] = *ctx;

#ifdef __EMSCRIPTEN__
			keys.debugger = false;		// debugui2 abriría otro contexto GL
#endif

#ifndef __EMSCRIPTEN__
			// En wasm los eventos llegan por PortableEvent.
			{
			Hotkeys pressed;
			pressed.fastForward = keys.fastForward;
			pressed.fullscreen = keys.fullscreen;

			DebugPumpEvents();

			SDL_Event event;
			while (SDL_PollEvent(&event))
			{
				host.HandleHotkey(event, pressed);

				if (!input.Handle(event) || host.CloseRequested(event))
				{
					running = false;
				}
			}

			keys = pressed;
			}
#endif

			if (keys.debugger)
			{
				if (DebugActive())
					DebugStop();
				else
					DebugStart();
			}

			if (!running)
			{
				return;
			}

			if (host.window != nullptr)
				host.ApplyFullscreen(keys.fullscreen);

			if (keys.saveBattery)
			{
				std::string saveError;
				system.SaveBattery(&saveError);
				printf("gb: battery saved%s%s\n", saveError.empty() ? "" : " - ", saveError.c_str());
			}

			// The Game Boy's quick save and quick load, exactly as the GBA's above: F3 writes the
			// current slot, F4 reads it back and Shift+F3/Shift+F4 pick another one. The state
			// carries the console kind, so a colour state is never loaded into a monochrome
			// machine (the machine says so instead).
			if (keys.slotStep != 0)
			{
				slot = (slot + keys.slotStep + (MaxStateSlot + 1)) % (MaxStateSlot + 1);
				printf("gb: save state slot %i\n", slot);
			}

			if (keys.saveState || keys.loadState)
			{
				std::string path = system.StateFilePath(slot);
				std::string stateError;
				bool ok = keys.saveState ? system.SaveStateFile(path, &stateError)
					: system.LoadStateFile(path, &stateError);

				printf("gb: %s slot %i (%s)%s%s\n",
					keys.saveState ? "state saved to" : "state loaded from", slot, path.c_str(),
					ok ? "" : " - ", ok ? "" : stateError.c_str());
			}

			// The machine runs one frame per iteration and the mixer absorbs the difference
			// between the frame loop's clock and the sound device's, exactly as in the GBA loop
			// above (the Game Boy's frame is 59.7275 Hz too).
			if (keys.fastForward)
			{
				for (int i = 0; i < 4; i++)
				{
					system.SetPressedKeys(input.Pressed());
					system.RunFrame();
					frames++;
				}

				DrainFrameAudio(system, host, samples, true);
			}
			else
			{
				uint32_t started = SDL_GetTicks();

				system.SetPressedKeys(input.Pressed());
				system.RunFrame();
				frames++;
				DrainFrameAudio(system, host, samples, false);

				for (int extra = 1; extra < SoundCatchUpFrames && host.SoundStarving(); extra++)
				{
					if (SDL_GetTicks() - started >= (uint32_t)GbFrameMilliseconds)
					{
						break;
					}

					system.RunFrame();
					frames++;
					DrainFrameAudio(system, host, samples, false);
				}

				host.UpdateAudioClock();
			}

			host.Present(system.FrameBuffer());

			if (keys.screenshot)
			{
				host.SaveScreenshot(system.FrameBuffer());
			}

			host.UpdateFps();

			if (settings.showFps && host.window != nullptr)
			{
				char title[256];
				snprintf(title, sizeof(title), "pureikyubu Game Boy - %s - %s - state %i - %.1f fps%s%s",
					system.Cgb() ? "CGB" : "DMG",
					system.RomTitle().empty() ? "no cartridge" : system.RomTitle().c_str(),
					slot,
					host.fps,
					host.AudioText().c_str(),
					keys.fastForward ? " [fast forward]" : "");
				SDL_SetWindowTitle(host.window, title);
			}

			DebugFrame();
#ifdef __EMSCRIPTEN__
			keys.debugger = keys.screenshot = keys.saveBattery = false;
			keys.saveState = keys.loadState = false;
			keys.slotStep = 0;
#else
			host.PaceFrame(frames, paceStart, GbFrameMilliseconds, paceStart, paceFrames);
#endif
		}
	}

#ifdef __EMSCRIPTEN__
	static std::unique_ptr<GbLoopState> g_portableGb;

	bool PortableBeginGb(const std::string& romPath, const GbaSettings& settings, bool forceDmg)
	{
		SetLogSink(FrontendLog, nullptr);
		PortableEnd();

		g_portableGb = std::make_unique<GbLoopState>(settings);
		g_portableGb->settings.debugger = false;

		if (GbStart(*g_portableGb, romPath, forceDmg) != 0)
		{
			g_portableGb.reset();
			return false;
		}

		g_portableLast = emscripten_get_now();
		g_portableAcc = 0.0;
		return true;
	}

	void PortableEvent(const SDL_Event& event)
	{
		if (g_portableGb)
		{
			g_portableGb->host.HandleHotkey(event, g_portableGb->keys);
			if (!g_portableGb->input.Handle(event))
				g_portableGb->running = false;
		}
		else if (g_portable)
		{
			g_portable->host.HandleHotkey(event, g_portable->keys);
			if (!g_portable->input.Handle(event))
				g_portable->running = false;
		}
	}

	bool PortableTick()
	{
		if (!g_portable && !g_portableGb) return false;

		const double frameMs = g_portableGb ? GbFrameMilliseconds : GbaFrameMilliseconds;
		double now = emscripten_get_now();
		g_portableAcc += now - g_portableLast;
		g_portableLast = now;
		if (g_portableAcc > 100.0) g_portableAcc = 100.0;

		for (int steps = 0; g_portableAcc >= frameMs && steps < 2; steps++)
		{
			if (g_portableGb) GbStep(g_portableGb.get());
			else GbaStep(g_portable.get());
			g_portableAcc -= frameMs;

			if (!(g_portableGb ? g_portableGb->running : g_portable->running))
				return false;
		}
		return true;
	}

	const uint32_t* PortableFrame(int& w, int& h)
	{
		if (g_portableGb)
		{
			w = GbScreenWidth;
			h = GbScreenHeight;
			return g_portableGb->host.lastFrame;
		}
		if (!g_portable) return nullptr;
		w = ScreenWidth;
		h = ScreenHeight;
		return g_portable->host.lastFrame;
	}

	void PortableEnd()
	{
		std::string saveError;
		if (g_portableGb) g_portableGb->system.SaveBattery(&saveError);
		if (g_portable) g_portable->system.SaveBattery(&saveError);
		g_portableGb.reset();
		g_portable.reset();
	}
#endif

	int RunSdlFrontendGb(const std::string& romPath, const GbaSettings& settings, bool forceDmg)
	{
		SetLogSink(FrontendLog, nullptr);

		auto state = std::make_unique<GbLoopState>(settings);

		int result = GbStart(*state, romPath, forceDmg);
		if (result != 0)
			return result;

		DebugStart(settings.debugger);

#ifdef __EMSCRIPTEN__
		emscripten_set_main_loop_arg(GbStep, state.get(), 0, 1);
		return 0;
#else
		while (state->running)
			GbStep(state.get());

		DebugStop();

		std::string saveError;
		state->system.SaveBattery(&saveError);
		return 0;
#endif
	}
}