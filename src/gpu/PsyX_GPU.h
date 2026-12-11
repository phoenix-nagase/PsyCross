#ifndef PSYX_GPU_H
#define PSYX_GPU_H

#include "psx/libgte.h"
#include "psx/libgpu.h"
#include "psx/types.h"

#include "PsyX/PsyX_config.h"
#include "PsyX/common/pgxp_defs.h"

#if defined(_LANGUAGE_C_PLUS_PLUS)||defined(__cplusplus)||defined(c_plusplus)
extern "C" {
#endif

extern OT_TAG prim_terminator; // P_TAG with zero length

extern int g_splitIndex;
extern DISPENV currentDispEnv;
extern DISPENV activeDispEnv;
extern DRAWENV activeDrawEnv;
extern int g_GPUDisabledState;

void ClearSplits();
void ResetAnchoredArea();
void DrawAllSplits();

extern void ParsePrimitivesLinkedList(u_long* p, int singlePrimitive);

// PsyX_Between_*: a scene begins (its screen's target ready) and ends (before it is shown; 1 if it
// was drawn again, the frame the game drew stored already)
void Between_SceneBegin(void);
int Between_SceneEnd(void);

#if defined(_LANGUAGE_C_PLUS_PLUS)||defined(__cplusplus)||defined(c_plusplus)
}
#endif

#endif