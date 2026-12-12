#include "pch.h"
#include "video_shared.h"

RGB* video_buffer = nullptr;
int xfb_width = 0;
int xfb_height = 0;
bool xfb_frame_ready = false;

static constexpr int XFB_MAX_W = 720;
static constexpr int XFB_MAX_H = 576;

static std::atomic<int64_t> output_frames{ 0 };

using namespace Debug;

bool VideoOutOpen(HWConfig* config, int width, int height, RGB** gfxbuf)
{
	printf("[VIDEO] VideoOutOpen %dx%d\n", width, height);
	fflush(stdout);

	if (width > XFB_MAX_W || height > XFB_MAX_H)
		return false;

	xfb_width = width;
	xfb_height = height;

	if (video_buffer == nullptr)
		video_buffer = new RGB[XFB_MAX_W * XFB_MAX_H];

	memset(video_buffer, 0, sizeof(RGB) * XFB_MAX_W * XFB_MAX_H);

	*gfxbuf = video_buffer;
	return true;
}

void VideoOutClose()
{
	xfb_frame_ready = false;
}

void VideoOutRefresh()
{
	xfb_frame_ready = true;
	output_frames++;
}

void VideoOutResize(int width, int height)
{
	if (width <= XFB_MAX_W && height <= XFB_MAX_H)
	{
		xfb_width = width;
		xfb_height = height;
		printf("[VIDEO] Resize %dx%d\n", width, height);
		fflush(stdout);
	}
}

int64_t VideoOutTakeFrames()
{
	return output_frames.exchange(0);
}