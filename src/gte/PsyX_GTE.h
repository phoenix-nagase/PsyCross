#ifndef PSYX_GTE_H
#define PSYX_GTE_H

#include "PsyX/PsyX_config.h"

//----------------------------------------------------------------------------------------------------------------

#if defined(_LANGUAGE_C_PLUS_PLUS)||defined(__cplusplus)||defined(c_plusplus)
extern "C" {
#endif

extern unsigned int gte_leadingzerocount(unsigned int lzcs);

#if USE_SUBPIXEL_VERTICES
/* Where each vertex the GTE projected fell between pixels, kept for this frame and the one before
   under its whole-pixel position (sx, sy): x and y in the same units, z the depth */
extern int g_subpixelOn;
extern int g_subpixelPerspective;
extern void Subpixel_Store(short sx, short sy, float x, float y, float z);
extern int Subpixel_Find(short sx, short sy, float* x, float* y, float* z);
// and the other vertex at that pixel this frame, z2 0 for none
extern int Subpixel_FindBoth(short sx, short sy, float* x, float* y, float* z, float* x2, float* y2, float* z2);
extern void Subpixel_NextFrame(void);
// a translation to the sub-pixel for the projections that follow (PsyX_GTE_SetPreciseTranslation),
// in place of the GTE's in the vertices' sub-pixel places; dropped when the game sets the GTE's
extern int g_preciseTr;
// and the game's own place for each vertex (PsyX_GTE_SetPreciseVertex), NULL for none; both dropped when
// the game sets the GTE's rotation or translation
extern void (*g_preciseVertex)(const short v[3], double out[3]);
extern unsigned int g_subpixelExact, g_subpixelTotal;
extern unsigned int g_subpixelPerspectivePolygons, g_subpixelPolygons, g_subpixelPartialPolygons;
#endif

#if defined(_LANGUAGE_C_PLUS_PLUS)||defined(__cplusplus)||defined(c_plusplus)
}
#endif

#endif