#ifndef PSYX_GPUDUMP_H
#define PSYX_GPUDUMP_H

// The GPU dump's records of what libgpu sends (PsyX_GPUDump.cpp), called by
// LIBGPU.C; each does nothing while no dump is recorded.

#include "PsyX_GPU.h"

#if defined(_LANGUAGE_C_PLUS_PLUS)||defined(__cplusplus)||defined(c_plusplus)
extern "C" {
#endif

void GPUDump_OT(u_long* p, int single);
void GPUDump_DrawEnv(DRAWENV* env);
void GPUDump_DispEnv(DISPENV* env);
void GPUDump_DispMask(int mask);
void GPUDump_Load(RECT16* rect, const unsigned short* pixels);
void GPUDump_Move(RECT16* rect, int x, int y);
void GPUDump_Clear(RECT16* rect, int r, int g, int b);
void GPUDump_Store(RECT16* rect);

#if defined(_LANGUAGE_C_PLUS_PLUS)||defined(__cplusplus)||defined(c_plusplus)
}
#endif

#endif
