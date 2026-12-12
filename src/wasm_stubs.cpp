#include "pch.h"
#include "video_shared.h"

#ifdef __EMSCRIPTEN__

extern "C" {
void glPolygonMode(GLenum face, GLenum mode) { (void)face; (void)mode; }
void glLogicOp(GLenum opcode)                { (void)opcode; }
void glPointSize(GLfloat size)               { (void)size; }
}

Gekko::Jit::Jit(Gekko::GekkoCore*) {}
Gekko::Jit::~Jit() {}
void Gekko::Jit::Run() {}
void Gekko::Jit::InvalidateAll() {}
void Gekko::Jit::ReportHotBlocks(unsigned long) const {}

DSP::Jit::Jit(DSP::DspCore*) {}
DSP::Jit::~Jit() {}
uint32_t DSP::Jit::Run() { return 0; }
void DSP::Jit::InvalidateAll() {}
void DSP::Jit::DumpBlock(unsigned int) {}

#endif