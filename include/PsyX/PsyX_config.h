#ifndef PSYX_CONFIG_H
#define PSYX_CONFIG_H

// Primitives and ordering table entries start with a host pointer, a length and a PGXP index.
// When turned off they have the console's layout, a tag of one word (see nextPrim in libgpu.h),
// for games that build their tags and packets by size and offset; that also disables PGXP

#ifndef USE_EXTENDED_PRIM_POINTERS
#define USE_EXTENDED_PRIM_POINTERS 1
#endif

// PGXP-Z: Precise GTE transform pipeline with Z-depth and widescreen fixes. Recommended for game mode
#ifndef USE_PGXP
#define USE_PGXP USE_EXTENDED_PRIM_POINTERS
#endif

// Sub-pixel vertices without PGXP: the GTE keeps, for each vertex it projects, where it fell
// between pixels, under its whole-pixel position; a polygon's vertex at that position is drawn
// where it fell. Rendering above the console's resolution then draws polygons where they are,
// not snapped to its pixel grid. Works with either primitive layout (PsyX_Subpixel_* below)
#ifndef USE_SUBPIXEL_VERTICES
#define USE_SUBPIXEL_VERTICES 0
#endif

#endif // PSYX_CONFIG_H