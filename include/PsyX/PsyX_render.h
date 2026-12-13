#ifndef EMULATOR_H
#define EMULATOR_H

#include "PsyX/PsyX_config.h"

/*
 * Platform specific emulator setup
 */
#if defined(PSYX_GLES3) || defined(__ANDROID__)
// OpenGL ES 3.0: Android's, and a desktop's or a browser's (WebGL 2) when PSYX_GLES3 asks for it, which
// runs the renderer Android draws with where it can be tested (Mesa on Linux, a browser)
#   define RENDERER_OGLES
#   define OGLES_VERSION (3)
#elif (defined(_WIN32) || defined(__APPLE__) || defined(__linux__)) && !defined(__EMSCRIPTEN__) && !defined(__RPI__)
#   define RENDERER_OGL
#   define USE_GLAD
#elif defined(__RPI__)
#   define RENDERER_OGLES
#   define OGLES_VERSION (3)
#elif defined(__EMSCRIPTEN__)
#   define RENDERER_OGLES
#   define OGLES_VERSION (2)
#endif

#if defined(RENDERER_OGL) || defined(RENDERER_OGLES)
#   define USE_OPENGL 1
#else
#   define USE_OPENGL 0
#endif

#if OGLES_VERSION == 2
#   define ES2_SHADERS
#elif OGLES_VERSION == 3
#   define ES3_SHADERS
#endif

 /*
  * OpenGL
  */

#if defined (RENDERER_OGL)

#   define GL_GLEXT_PROTOTYPES

#if defined(USE_GLAD)
#   include "common/glad.h"
#endif

#elif defined (RENDERER_OGLES)

#   define GL_GLEXT_PROTOTYPES

#if defined(USE_GLAD)
#   include "common/glad.h"
#else
#   if defined(__EMSCRIPTEN__) && OGLES_VERSION == 2
#      include <GL/gl.h>
#   elif OGLES_VERSION == 2
#      include <GLES2/gl2.h>
#      include <GLES2/gl2ext.h>
#   elif OGLES_VERSION == 3
// The core of OpenGL ES 3.0 alone, whose functions every driver's library has: an extension's are
// looked up while running (GR_InitialiseGLExt), and only its constants are named here
#      undef GL_GLEXT_PROTOTYPES
#      include <GLES3/gl3.h>
#   endif
#endif


#endif

  // setup renderer texture formats
#if defined(RENDERER_OGL)
#   define TEXTURE_FORMAT GL_UNSIGNED_SHORT_1_5_5_5_REV
#elif defined(RENDERER_OGLES)
#   define TEXTURE_FORMAT GL_UNSIGNED_SHORT_5_5_5_1
#endif

#include "psx/types.h"

#include "common/pgxp_defs.h"

#include "psx/libgte.h"
#include "psx/libgpu.h"
#include "PsyX/PsyX_public.h"

#include <stdio.h>
#include <stddef.h>

#ifndef NULL
#define NULL		0
#endif

/*
// FIXME: enable when needed
#if defined(RENDERER_OGLES)

#	define glGenVertexArrays       glGenVertexArraysOES
#	define glBindVertexArray       glBindVertexArrayOES
#	define glDeleteVertexArrays    glDeleteVertexArraysOES

#endif
*/

// VRAM's texture: a 16-bit word of VRAM a texel, its two bytes the texel's two channels. Eight bits each
// (they were 32-bit floats: four times the memory and the texture cache's room for the same bytes, where the
// averaged far textures look up to 64 texels a pixel)
#if defined(RENDERER_OGL)
#	define VRAM_FORMAT            GL_RG
#	define VRAM_INTERNAL_FORMAT   GL_RG8
#elif defined(RENDERER_OGLES) && OGLES_VERSION == 3
#	define VRAM_FORMAT            GL_RG
#	define VRAM_INTERNAL_FORMAT   GL_RG8
#elif defined(RENDERER_OGLES)
#	define VRAM_FORMAT            GL_LUMINANCE_ALPHA
#	define VRAM_INTERNAL_FORMAT   GL_LUMINANCE_ALPHA
#endif

#define LUT_WIDTH 		(256)
#define LUT_HEIGHT		(256)

#define VRAM_WIDTH		(1024)
#define VRAM_HEIGHT		(512)

#define TPAGE_WIDTH		(256)
#define TPAGE_HEIGHT	(256)

#define MAX_VERTEX_BUFFER_SIZE	(1 << (sizeof(ushort) * 8))

#pragma pack(push,1)
typedef struct
{
#if USE_PGXP
	float		x, y, page, clut;
	float		z, scr_h, ofsX, ofsY;
#elif USE_SUBPIXEL_VERTICES
	float		x, y, page, clut;
	float		w;			// the vertex's depth for textures in perspective, 0 for none
	float		depth;		// a depth-tested mesh's (PsyX_Mesh_Depth): what its depth is times (a polygon's), or its depth (a line's, a point's)
#else
	short		x, y, page, clut;
#endif

	u_char		u, v, bright, dither;
	u_char		r, g, b, a;

	char		tcx, tcy, _p0, _p1;	// _p1: 1 a mesh's vertex (homogeneous), 2 one whose texture is filtered, 3 averaged, 4 both; 5 a 2D primitive's, its texture sharp (PsyX_SetSharp2D); 6 and 7 a 2D picture's, blended or doubled (PsyX_SetPictureFilter)

	u_char		fu0, fv0, fu1, fv1;	// a filtered mesh's polygon: the texture's rectangle it is filtered within; a sharp 2D primitive's: its first and last texels

	short		nx, ny, nz;	// a mesh's polygon lit per pixel (PsyX_Mesh_Normals): the corner's normal
	short		shade;		// bit 0 lit per pixel, bit 1 in the fog (PsyX_Mesh_Fog); 0 for all else

	u_short		farLayer;	// an averaged mesh's polygon: its texture's averaged copies, the layer of GR_FarFind's plus 1; 0 none
	u_short		farSize;	// and the texels across and down its layer holds (GR_FarFind's size code)
} GrVertex;
#pragma pack(pop)

typedef enum 
{
	a_position,
	a_zw,
	a_texcoord,
	a_color,
	a_extra,
	a_rect,
	a_normal,
	a_far,
} ShaderAttrib;

typedef enum
{
	BM_NONE,
	BM_AVERAGE,
	BM_ADD,
	BM_SUBTRACT,
	BM_ADD_QUATER_SOURCE,
	BM_COVERAGE		// not see-through: a pixel drawn by the share its fragment says (a mesh's averaged texture)
} BlendMode;

typedef enum
{
	TF_4_BIT,
	TF_8_BIT,
	TF_16_BIT,

	TF_32_BIT_RGBA,		// custom texture
	TF_VECTOR,			// the vector shapes' masks (PsyX_Vector.h): a share a texel, at the vertex's a_rect

	TF_NONE = 0xFFFF	// no texture yet (the first split)
} TexFormat;


#if defined(RENDERER_OGLES) || defined(RENDERER_OGL)
typedef uint TextureID;
typedef uint ShaderID;
#else
#error
#endif

#if defined(_LANGUAGE_C_PLUS_PLUS)||defined(__cplusplus)||defined(c_plusplus)
extern "C" {
#endif

extern TextureID	g_whiteTexture;
extern TextureID	g_vramTexture;

extern void			GR_SwapWindow();

// What the scene being drawn costs (PsyX_FrameCost_Last), counted as it goes; GR_CostNow in milliseconds
extern PsyX_FrameCost	g_frameCost;
extern double			GR_CostNow(void);

// PSX VRAM operations
extern void			GR_SaveVRAM(const char* outputFileName, int x, int y, int width, int height, int bReadFromFrameBuffer);
extern void			GR_CopyVRAM(unsigned short* src, int x, int y, int w, int h, int dst_x, int dst_y);
extern void			GR_ReadVRAM(unsigned short* dst, int x, int y, int dst_w, int dst_h);

extern void			GR_StoreFrameBuffer(int x, int y, int w, int h);
extern void			GR_UpdateVRAM();
extern void			GR_VRAMFetch(int x, int y, int w, int h);		// the CPU's copy made current there: the frames stored there read back
extern void			GR_VRAMWrite(int x, int y, int w, int h);		// the CPU's copy about to be written there
extern int			GR_VRAMStaleAt(int x, int y, int w, int h);	// whether a frame stored there is not read back yet
extern void			GR_ReadFramebufferDataToVRAM();

extern TextureID	GR_CreateRGBATexture(int width, int height, u_char* data /*= nullptr*/);
extern ShaderID		GR_Shader_Compile(const char* source, int isPsxShader);

extern void			GR_SetShader(const ShaderID shader);
extern void			GR_Perspective3D(const float fov, const float width, const float height, const float zNear, const float zFar);
extern void			GR_Ortho2D(float left, float right, float bottom, float top, float znear, float zfar);

extern void			GR_SetBlendMode(BlendMode blendMode);
extern void			GR_SetPolygonOffset(float ofs);
extern void			GR_SetStencilMode(int drawPrim);
extern void			GR_EnableDepth(int enable);
extern int			GR_MeshDepthAvailable(void);	// whether a fragment can write its depth (PsyX_Mesh_Depth)
extern void			GR_SetMeshDepth(int mode);		// 0 not tested; 1 tested and written; 2 tested
extern int			GR_MeshShadingAvailable(void);	// whether meshes can be shaded per pixel (PsyX_Mesh_Normals, PsyX_Mesh_Fog)
extern int			GR_Sharp2DAvailable(void);	// whether 2D primitives' textures can be sharp (PsyX_SetSharp2D)
extern void			GR_SetBlendKind(BlendMode blendMode);	// how the split drawn next is blended, for a sharp texture's fragments
extern void			GR_SetMeshShade(const void* shade);	// the MeshShade (PsyX_Mesh.h) of what is drawn next, or NULL
extern void			GR_ClearMeshDepth(void);
extern void			GR_SetScissorState(int enable);
extern void			GR_SetOffscreenState(const RECT16* offscreenRect, int enable);
extern void			GR_SetupClipMode(const RECT16* clipRect, float partX, float partY, int enable, int kept);	// part: the area's edges that part of a pixel further (a moved set's, PsyX_Moved_Begin); kept: a 2D split cut at the area in a wide view (PsyX_SetWideKeep2D)
extern void			GR_SetViewPort(int x, int y, int width, int height);
extern void			GR_SetTexture(TextureID texture, TexFormat texFormat);
extern void			GR_SetOverrideTextureSize(int width, int height);
extern void			GR_SetWireframe(int enable);

extern void			GR_DestroyTexture(TextureID texture);
extern void			GR_Clear(int x, int y, int w, int h, unsigned char r, unsigned char g, unsigned char b);
extern int			GR_WideMargin();
extern int			GR_TallMargin();
extern int			GR_WideKeep2D();	// PsyX_SetWideKeep2D, with a wide view's margins
extern void			GR_ClearVRAM(int x, int y, int w, int h, unsigned char r, unsigned char g, unsigned char b);
extern void			GR_UpdateVertexBuffer(const GrVertex* vertices, int count);
extern void			GR_DrawTriangles(int start_vertex, int triangles);

// PsyX_Between_*: the screen's render target as a scene began, kept in one of three slots, to draw the
// scene again from (a frame between two of the game's): Save takes the current target's; Use makes the
// slot's target current and binds it, 0 if it is gone (the window resized); Restore puts what was kept
// back into it and clears its depth and stencil, as a scene's start does; Show shows it in the window
extern int			GR_Between_Save(int slot);
extern int			GR_Between_Use(int slot);
extern void			GR_Between_Restore(int slot);
extern void*		GR_Between_Current(void);
extern void			GR_Between_UseTarget(void* target);
extern void			GR_Between_Show(void);

// The far ground's averaged copies (PsyX_Mesh_SetAverage): an averaged polygon whose rectangle in the
// texture is 64 texels or fewer each way is drawn from a copy of those texels through their palette, and
// copies of that averaged ahead of time a half, a quarter, ... the size, in a layer of an array texture: the
// GPU's own filtering of those (trilinear, anisotropic) rather than tens of texels looked up a pixel.
// GR_FarAvailable: whether the GL has them. GR_FarFind: the layer (plus 1) for a polygon of this page,
// palette and rectangle of texels (inclusive), *size its texels across and down less 1 (six bits each), the
// copy made before it is drawn; 0 where the rectangle is larger or no layer is free (the polygon averaged
// as before). GR_FarPrepare, before a table's splits are drawn: the layers found since the last made from
// VRAM as it is then
extern int			GR_FarAvailable(void);
extern int			GR_FarFind(int tpage, int clut, const unsigned char rect[4], int* size);
extern void			GR_FarPrepare(void);

extern void			GR_PushDebugLabel(const char* label);
extern void			GR_PopDebugLabel();

#if defined(_LANGUAGE_C_PLUS_PLUS)||defined(__cplusplus)||defined(c_plusplus)
}
#endif

#endif