#ifndef PSYX_VECTOR_H
#define PSYX_VECTOR_H

// Vector shapes for 2D primitives (PsyX_Vector_* in PsyX_public.h): the shapes a game gives for parts
// of its textures, and their masks, each shape's strokes rasterised at the scale it is drawn at into
// one texture (the atlas), from which ProcessTileAndSprt and ProcessFlatPoly (PsyX_GPU.cpp) draw them

#include "PsyX/PsyX_public.h"
#include "PsyX/PsyX_render.h"

// A shape's mask in the atlas: its place there, and where its first pixel lies from the corner of the
// primitive's rectangle, in the screen's pixels (the strokes' pen reaches past the rectangle)
typedef struct
{
	int x, y, w, h;
	int left, top;
	int ink[4];	// the pixels with any share: the first and one past the last, across and down, from the corner
} VectorMask;

// The atlas's side, in texels
#define VECTOR_ATLAS_SIZE	2048

// Whether shapes are drawn (PsyX_SetVector2D)
extern int g_vector2D;

// The shape given for the w by h texels at u, v of the texture page (its number, 0 to 31), and the
// palette's entry its colour is; 0 without one, counted as missed when the page has any
int Vector_Find(int page, int u, int v, int w, int h, int* ink);

// The shape's mask at sx and sy of the screen's pixels to a unit of the shape; false when it cannot
// be made (the atlas is full of this frame's, or the mask is larger than it)
bool Vector_Mask(int shape, float sx, float sy, VectorMask* mask);

// The atlas's texture, made at the first call
TextureID Vector_Texture(void);

// The masks made since the last call given to the texture: before what was parsed is drawn
void Vector_Upload(void);

// One more primitive drawn as its shape
void Vector_Drawn(void);

// A shape drawn: how far from its primitive's corner (to the screen's nearest pixel), and how far
// its mask reaches past the primitive's rectangle, both in the console's pixels (PsyX_Vector_Placed)
void Vector_Placed(float off, float past);

#endif
