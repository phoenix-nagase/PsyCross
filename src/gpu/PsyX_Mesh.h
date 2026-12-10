#ifndef PSYX_MESH_H
#define PSYX_MESH_H

// Meshes (PsyX_Mesh_* in PsyX_public.h): polygons a game gives in the camera's space, kept here until
// the packet that names them is drawn from an ordering table (ProcessMesh in PsyX_GPU.cpp)

#include "PsyX/PsyX_public.h"

// A polygon of a mesh: the GPU code of the console's polygon it stands for (POLY_F3 to POLY_GT4),
// its texture page and palette, and its corners in the console's order. Or a line (LINE_F2's code or
// LINE_G2's, two ends) or a point (TILE's code, one corner), with its width on the screen
typedef struct
{
	unsigned char	code;
	unsigned char	count;		// 3 or 4; a line 2, a point 1
	unsigned short	tpage;
	unsigned short	clut;
	unsigned char	rect;		// its texture is filtered within rect_uv (PsyX_Mesh_Rect), not its own corners'
	unsigned char	depth;		// PsyX_Mesh_Depth's mode when it was added
	unsigned char	rect_uv[4];	// the first and last columns and rows
	float			width;		// a line's or a point's, in the console's pixels
	float			nearer;		// PsyX_Mesh_Depth's: the part of its depth it is tested and written nearer by
	PsyX_MeshVertex	v[4];
} MeshPolygon;

// A mesh: its polygons, the projection it is drawn with (the GTE's screen distance and centre when
// it was begun) and the trace's object its vertices belong to (group and object, 0 for none)
typedef struct
{
	unsigned int		serial;
	unsigned int		count;
	const MeshPolygon*	polygons;
	float				h, ofx, ofy;
	unsigned long long	object;
} Mesh;

#if defined(__cplusplus)
extern "C" {
#endif

// The mesh a packet's two words name, or NULL (one from more than a scene ago, or never ended)
extern const Mesh* Mesh_Find(unsigned int word0, unsigned int word1, Mesh* out);

// The depth nearer than which meshes are clipped (PsyX_Mesh_SetNear)
extern float g_meshNear;

// The meshes' textures filtered (PsyX_Mesh_SetFilter)
extern int g_meshFilter;

// The meshes' textures averaged where they are drawn smaller (PsyX_Mesh_SetAverage)
extern int g_meshAverage;

// Counted as they are drawn (PsyX_Mesh_Counts)
extern unsigned int g_meshesDrawn, g_meshPolygonsDrawn, g_meshPolygonsDropped;

// A scene ends (PsyX_EndScene): the meshes begun before the one before it are freed
extern void Mesh_NextScene(void);

#if defined(__cplusplus)
}
#endif

#endif
