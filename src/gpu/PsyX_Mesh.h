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
	unsigned short	shade;		// how it is shaded per pixel (Mesh_Shade), 0 as its corners' colours say
	unsigned short	lit;		// with normals (PsyX_Mesh_Normals): lit per pixel by its shade's light
	short			n[4][3];	// the corners' normals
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
	unsigned int		shades;		// what a polygon's shade is added to for Mesh_Shade
} Mesh;

// How a mesh's polygons are shaded per pixel (PsyX_Mesh_Normals, PsyX_Mesh_Fog): the GTE's light as
// it was when the polygon was added, for one with normals (a normal's x y z in the GTE's 4096ths give
// the light on each of the three lights, light times it, 0 to 32767; the colour, 0 to 1, is back plus
// colour times those), and the fog the polygon fades into
typedef struct
{
	float	light[9];	// by rows
	float	colour[9];
	float	back[3];
	int		fog;		// 0 none; 1 fades; 2 and is not drawn from the end
	float	fogColour[3];
	float	fogStart, fogEnd, fogEase;
} MeshShade;

#if defined(__cplusplus)
extern "C" {
#endif

// The shade a polygon names (its shade, of the mesh's buffer), or NULL
extern const MeshShade* Mesh_Shade(unsigned int id);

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
