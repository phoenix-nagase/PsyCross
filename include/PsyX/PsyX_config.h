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

#endif // PSYX_CONFIG_H