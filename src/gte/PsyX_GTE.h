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
// A vertex the GTE's table keeps at a pixel: where it fell, its depth (-1 placed flat, PsyX_Subpixel_Place),
// and its object and number (PsyX_Trace_Object; 0 for none)
typedef struct
{
	float x, y, z;
	unsigned long long id;
} SubpixelCandidate;
#define SUBPIXEL_CANDIDATES 6

extern void Subpixel_Store(short sx, short sy, float x, float y, float z, unsigned long long id);
extern int Subpixel_Find(short sx, short sy, float* x, float* y, float* z);
// the vertices that fell on the pixel this frame, at most SUBPIXEL_CANDIDATES; how many
extern int Subpixel_FindAll(short sx, short sy, SubpixelCandidate* out);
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