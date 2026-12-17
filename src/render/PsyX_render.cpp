#include <cstddef>
#include "PsyX/PsyX_public.h"

#include "../platform.h"
#include "../gpu/PsyX_GPU.h"
#include "../gpu/PsyX_Mesh.h"

#include "PsyX/PsyX_render.h"
#include "PsyX/PsyX_globals.h"
#include "PsyX/util/timer.h"

#include <assert.h>
#include <string.h>
#include <math.h>
#include <time.h>

#ifdef _WIN32
#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <intrin.h>

#if defined(_LANGUAGE_C_PLUS_PLUS)||defined(__cplusplus)||defined(c_plusplus)
extern "C" {
#endif

	__declspec(dllexport) DWORD NvOptimusEnablement = 0x00000001;
	__declspec(dllexport) int AmdPowerXpressRequestHighPerformance = 1;

#if defined(_LANGUAGE_C_PLUS_PLUS)||defined(__cplusplus)||defined(c_plusplus)
}
#endif

#endif //def WIN32

#if defined(RENDERER_OGL)

#define USE_PBO					1
#define USE_OFFSCREEN_BLIT		1
#define USE_FRAMEBUFFER_BLIT	1

#else

// OpenGL ES/Web GL has slowdowns and doesn't allow GL_LUMINANCE_ALPHA format as framebuffer, so it's disabled.
// OpenGL ES 3 blits; it reads a texture back through its framebuffer, at once (GR_SetOffscreenState), having
// no glGetTexImage for the buffers' way
#define USE_PBO					0
#define USE_OFFSCREEN_BLIT		(OGLES_VERSION == 3)
#define USE_FRAMEBUFFER_BLIT	(OGLES_VERSION == 3)

#endif

extern SDL_Window* g_window;


#define MAX_NUM_VERTEX_BUFFERS		(2)
#define PSX_SCREEN_ASPECT	(240.0f / 320.0f)			// PSX screen is mapped always to this aspect

int g_PreviousBlendMode = BM_NONE;
int g_PreviousDepthMode = 0;
int g_PreviousStencilMode = 0;
int g_PreviousScissorState = 0;
int g_PreviousOffscreenState = 0;
RECT16 g_PreviousFramebuffer = { 0,0,0,0 };
RECT16 g_PreviousOffscreen = { 0,0,0,0 };

ShaderID g_PreviousShader = -1;

TextureID g_vramTexture;
TextureID g_rgLutTexture;

TextureID g_fbTexture = -1;
TextureID g_offscreenRTTexture = -1;

TextureID g_whiteTexture = -1;
TextureID g_lastBoundTexture = -1;

int g_windowWidth = 0;
int g_windowHeight = 0;

int g_dbg_wireframeMode = 0;
int g_dbg_texturelessMode = 0;

int g_cfg_pgxpTextureCorrection = 1;
int g_cfg_pgxpZBuffer = 1;
int g_cfg_bilinearFiltering = 0;

extern "C" float g_meshNear;	// PsyX_Mesh.cpp

#if USE_OPENGL
// The framebuffers bound for drawing and for reading, kept here rather than asked of the GL: a GL that
// runs the commands on a thread of its own (NVIDIA's "threaded optimization") answers glGetIntegerv only
// once that thread has run every command before it, the calling thread waiting
static GLuint g_boundDrawFramebuffer, g_boundReadFramebuffer;

static void GR_BindFramebuffer(GLenum target, GLuint framebuffer)
{
	if (target == GL_FRAMEBUFFER || target == GL_DRAW_FRAMEBUFFER)
		g_boundDrawFramebuffer = framebuffer;
	if (target == GL_FRAMEBUFFER || target == GL_READ_FRAMEBUFFER)
		g_boundReadFramebuffer = framebuffer;
	glBindFramebuffer(target, framebuffer);
}

// one deleted while bound leaves 0 bound in its place
static void GR_DeleteFramebuffer(GLuint* framebuffer)
{
	if (g_boundDrawFramebuffer == *framebuffer)
		g_boundDrawFramebuffer = 0;
	if (g_boundReadFramebuffer == *framebuffer)
		g_boundReadFramebuffer = 0;
	glDeleteFramebuffers(1, framebuffer);
}
#endif


// What a scene costs (PsyX_FrameCost_Last): the one being drawn, counted as it goes, and the last ended
PsyX_FrameCost g_frameCost;
static PsyX_FrameCost g_frameCostLast;

double GR_CostNow(void)
{
	return (double)SDL_GetPerformanceCounter() * 1000.0 / (double)SDL_GetPerformanceFrequency();
}

extern "C" void PsyX_FrameCost_Last(PsyX_FrameCost* cost)
{
	*cost = g_frameCostLast;
}

// The screen's render targets: one for each display area drawn on (GR_UpdateScreenTarget), the window's
// size, with room for a wide view's margins at the display's sides, or its rows above and below it
static void GR_UpdateScreenTarget();
static void GR_BindScreen();
static void GR_FillMargins();
static void GR_ShowScreen();
static void GR_ScreenRect(int x, int y, int w, int h, int* sx, int* sy, int* sw, int* sh);
static void GR_ClearRect(int x, int y, int w, int h, float r, float g, float b, GLbitfield mask);
static void GR_FarWritten(int x, int y, int w, int h);
static void GR_FarInitialise();
static void GR_FarShutdown();
extern GLuint g_glScreenFramebuffer;
static int g_screenTargetWidth = 0, g_screenTargetHeight = 0;

// The screen's multisampled target resolved last (GR_ResolveScreen), and nothing drawn since: a frame's
// shown part is resolved to show it, and its display area again to store it, with nothing between
static bool g_screenResolved = false;
static GLuint g_screenResolvedTarget;
static int g_screenResolvedRect[4];

#if defined(__EMSCRIPTEN__) || defined(__RPI__) || defined(__ANDROID__)
#if defined(RENDERER_OGL)
#error It should not be enabled
#endif
#endif



#if USE_OPENGL
typedef struct
{
	GLenum fmt;
	GLuint* pbos;
	uint64_t num_pbos;
	uint64_t dx;
	uint64_t num_downloads;

	int width;
	int height;
	int nbytes; /* number of bytes in the pbo buffer. */
	unsigned char* pixels; /* the downloaded pixels. */
} GrPBO;

int PBO_Init(GrPBO* pbo, GLenum format, int w, int h, int num)
{
	if (pbo->pbos)
	{
		eprinterr("Already initialized. Not necessary to initialize again; or shutdown first.");
		return -1;
	}

	if (0 >= num)
	{
		eprinterr("Invalid number of PBOs: %d", num);
		return -2;
	}

	pbo->fmt = format;
	pbo->width = w;
	pbo->height = h;
	pbo->num_pbos = num;

#ifndef GL_BGR
#define GL_BGR 0x80E0
#endif

#ifndef GL_BGRA
#define GL_BGRA 0x80E1
#endif

#if USE_OPENGL
	if (GL_RED == pbo->fmt || GL_GREEN == pbo->fmt || GL_BLUE == pbo->fmt) {
		pbo->nbytes = pbo->width * pbo->height;
	}
	else if (GL_RGB == pbo->fmt || GL_BGR == pbo->fmt)
	{
		pbo->nbytes = pbo->width * pbo->height * 3;
	}
	else if (GL_RGBA == pbo->fmt || GL_BGRA == pbo->fmt) {
		pbo->nbytes = pbo->width * pbo->height * 4;
	}
	else
	{
		eprinterr("Unhandled pixel format, use GL_R, GL_RG, GL_RGB or GL_RGBA.");
		return -3;
	}

	if (pbo->nbytes == 0)
	{
		eprinterr("Invalid width or height given: %d x %d", pbo->width, pbo->height);
		return -4;
	}

	pbo->pixels = (u_char*)malloc(pbo->nbytes);

#if USE_PBO
	pbo->pbos = (GLuint*)malloc(sizeof(GLuint) * num);
	glGenBuffers(num, pbo->pbos);
	for (int i = 0; i < num; ++i)
	{
		glBindBuffer(GL_PIXEL_PACK_BUFFER, pbo->pbos[i]);
		glBufferData(GL_PIXEL_PACK_BUFFER, pbo->nbytes, NULL, GL_STREAM_READ);
	}

	glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
#endif
#endif
	return 0;
}

void PBO_Destroy(GrPBO* pbo)
{
#if USE_PBO
	if(pbo->pbos)
	{
		glDeleteBuffers(pbo->num_pbos, pbo->pbos);
	
		free(pbo->pbos);
		pbo->num_pbos = 0;
		pbo->pbos = NULL;
	}

#endif
	if (pbo->pixels)
	{
		free(pbo->pixels);
		pbo->pixels = NULL;
	}

	pbo->num_downloads = 0;
	pbo->dx = 0;
	pbo->fmt = 0;
	pbo->nbytes = 0;
}

void PBO_Download(GrPBO* pbo)
{
	unsigned char* ptr;

	g_frameCost.readbacks++;
	
#if USE_PBO
	if (pbo->num_downloads < pbo->num_pbos)
	{
		/*
		   First we need to make sure all our pbos are bound, so glMap/Unmap will
		   read from the oldest bound buffer first.
		*/
		glBindBuffer(GL_PIXEL_PACK_BUFFER, pbo->pbos[pbo->dx]);

#if defined(RENDERER_OGL)
		glGetTexImage(GL_TEXTURE_2D, 0, pbo->fmt, GL_UNSIGNED_BYTE, 0);
#else
		glReadPixels(0, 0, pbo->width, pbo->height, pbo->fmt, GL_UNSIGNED_BYTE, 0);   /* When a GL_PIXEL_PACK_BUFFER is bound, the last 0 is used as offset into the buffer to read into. */
#endif
	}
	else
	{
		/* Read from the oldest bound pbo */
		glBindBuffer(GL_PIXEL_PACK_BUFFER, pbo->pbos[pbo->dx]);

#if defined(RENDERER_OGL)
		ptr = (unsigned char*)glMapBuffer(GL_PIXEL_PACK_BUFFER, GL_READ_ONLY);
		if (NULL != ptr)
		{
			memcpy(pbo->pixels, ptr, pbo->nbytes);
			glUnmapBuffer(GL_PIXEL_PACK_BUFFER);
		}
		else
			eprintwarn("Failed to map the buffer\n");

		/* Trigger the next read. */
		glGetTexImage(GL_TEXTURE_2D, 0, pbo->fmt, GL_UNSIGNED_BYTE, 0);
#else
		glReadPixels(0, 0, pbo->width, pbo->height, GL_RGBA, GL_UNSIGNED_BYTE, pbo->pixels);
#endif
	}

	++pbo->dx;
	pbo->dx = pbo->dx % pbo->num_pbos;

	pbo->num_downloads++;

	if (pbo->num_downloads == UINT64_MAX)
		pbo->num_downloads = pbo->num_pbos;

	glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
#else
	// FIXME: THIS is very slow
	// Do not use at all

	// glBindBuffer(GL_PIXEL_PACK_BUFFER, 0); /* just make sure we're not accidentilly using a PBO. */
	// glGetTexImage(GL_TEXTURE_2D, 0, GL_RGBA, GL_UNSIGNED_BYTE, pbo->pixels);
#endif
}

GLuint		g_glVertexArray[2];
GLuint		g_glVertexBuffer[2];
int			g_curVertexBuffer = 0;

GLuint		g_glBlitFramebuffer;

GLuint		g_glVRAMFramebuffer;

GLuint		g_glOffscreenFramebuffer;
GrPBO		g_glOffscreenPBO;

#endif

#if defined(RENDERER_OGL) || defined(RENDERER_OGLES)
int GR_InitialiseGLContext(char* windowName, int fullscreen)
{
	int windowFlags = SDL_WINDOW_OPENGL | SDL_WINDOW_RESIZABLE;

#if defined(__ANDROID__)
	// the whole screen, at its own size (SDL's window on Android is the activity's surface)
	windowFlags |= SDL_WINDOW_FULLSCREEN;
#else
	if (fullscreen)
		windowFlags |= SDL_WINDOW_FULLSCREEN;
#endif

	if(g_windowWidth <= 0 || g_windowHeight <= 0)
		windowFlags |= SDL_WINDOW_FULLSCREEN_DESKTOP;

	// virtual time is for tests: nobody watches
	if (PsyX_IsVirtualTime())
		windowFlags = (windowFlags & ~(SDL_WINDOW_FULLSCREEN | SDL_WINDOW_FULLSCREEN_DESKTOP)) | SDL_WINDOW_HIDDEN;

#if defined(RENDERER_OGLES)
	// asked for before the window is made: SDL chooses the window's EGL configuration for the context it
	// will hold as it makes it (Android, X11's EGL), and one chosen for ES 2 takes no ES 3 context
	SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, OGLES_VERSION);
	SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 0);
	SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_ES);
#endif

	g_window = SDL_CreateWindow(windowName, SDL_WINDOWPOS_UNDEFINED, SDL_WINDOWPOS_UNDEFINED, g_windowWidth, g_windowHeight, windowFlags);

	if (g_window == NULL)
	{
		eprinterr("Failed to initialise SDL window!\n");
		return 0;
	}

#if defined(__ANDROID__)
	// the window is the activity's surface, at the screen's size, whatever size was asked for
	SDL_GetWindowSize(g_window, &g_windowWidth, &g_windowHeight);
	eprintf("window: %dx%d\n", g_windowWidth, g_windowHeight);
#endif
	
#if defined(RENDERER_OGLES)

	if(!SDL_GL_CreateContext(g_window))
	{
		eprinterr("Failed to initialise - OpenGL ES %d.x is not supported: %s\n", OGLES_VERSION, SDL_GetError());
		return 0;
	}

#elif defined(RENDERER_OGL)

	int major_version = 3;
	int minor_version = 3;
	int profile = SDL_GL_CONTEXT_PROFILE_CORE;

	// find best OpenGL version
	do
	{
		SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, major_version);
		SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, minor_version);
		SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, profile);

		if (SDL_GL_CreateContext(g_window))
			break;
	
		minor_version--;
		
	} while (minor_version >= 0);

	if (minor_version == -1)
	{
		eprinterr("Failed to initialise - OpenGL 3.x is not supported. Please update video drivers.\n");
		return 0;
	}
#endif

	return 1;
}
#endif

int GR_InitialiseGLExt()
{
#ifdef USE_GLAD
	GLenum err = gladLoadGL();

	if (err == 0)
		return 0;
#endif
	
	const char* rend = (const char*)glGetString(GL_RENDERER);
	const char* vendor = (const char*)glGetString(GL_VENDOR);
	eprintf("*Video adapter: %s by %s\n", rend, vendor);

	const char* versionStr = (const char*)glGetString(GL_VERSION);
	eprintf("*OpenGL version: %s\n", versionStr);

	const char* glslVersionStr = (const char*)glGetString(GL_SHADING_LANGUAGE_VERSION);
	eprintf("*GLSL version: %s\n", glslVersionStr);

	return 1;
}

int GR_InitialiseRender(char* windowName, int width, int height, int fullscreen)
{
	g_windowWidth = width;
	g_windowHeight = height;

	// Due to debugging in fullscreen
	SDL_SetHint(SDL_HINT_ALLOW_TOPMOST, "0");
	SDL_GL_SetAttribute(SDL_GL_DOUBLEBUFFER, 1);
#ifdef SDL_HINT_WINDOWS_DPI_AWARENESS
	SDL_SetHint(SDL_HINT_WINDOWS_DPI_AWARENESS, "permonitor");
#endif

#if USE_OPENGL
	SDL_GL_SetAttribute(SDL_GL_STENCIL_SIZE, 1);

#if defined(RENDERER_OGL) || defined(RENDERER_OGLES)
	if (!GR_InitialiseGLContext(windowName, fullscreen))
	{
		eprinterr("Failed to Initialise GL Context!\n");
		return 0;
	}
#endif

	if (!GR_InitialiseGLExt())
	{
		eprinterr("Failed to Intialise GL extensions\n");
		return 0;
	}
#endif
	
	return 1;
}

void GR_Shutdown()
{
#if USE_OPENGL
	glDeleteVertexArrays(2, g_glVertexArray);
	glDeleteBuffers(2, g_glVertexBuffer);

	PBO_Destroy(&g_glOffscreenPBO);

	GR_DeleteFramebuffer(&g_glBlitFramebuffer);
	GR_DeleteFramebuffer(&g_glOffscreenFramebuffer);
	GR_DeleteFramebuffer(&g_glVRAMFramebuffer);

	GR_DestroyTexture(g_vramTexture);

	GR_DestroyTexture(g_whiteTexture);
	GR_DestroyTexture(g_rgLutTexture);
	GR_DestroyTexture(g_fbTexture);
	GR_DestroyTexture(g_offscreenRTTexture);
#endif
	GR_FarShutdown();
}

static int g_swapIntervalSet = 0;	// the last set: a context made again is given it

void GR_UpdateSwapIntervalState(int swapInterval)
{
	g_swapIntervalSet = swapInterval;
	// not the web's, whose swap interval is its main loop's timing, which the game does not have
#if defined(RENDERER_OGL) || (defined(RENDERER_OGLES) && !defined(__EMSCRIPTEN__))
	SDL_GL_SetSwapInterval(swapInterval);
#endif
}

static void GR_FrameTimeBegin();

static void GR_FarFrame();

void GR_BeginScene()
{
	g_lastBoundTexture = 0;
	GR_FarFrame();
	g_screenResolved = false;
	GR_FrameTimeBegin();

#if USE_OPENGL
#ifdef RENDERER_OGLES
	//glClearDepthf(1.0f);
#else
	glClearDepth(1.0f);
#endif

	// drawing on screen is to the screen's render target (the window's size may have changed its scale)
	GR_UpdateScreenTarget();
	GR_BindFramebuffer(GL_FRAMEBUFFER, g_glScreenFramebuffer);
	GR_ClearRect(0, 0, g_screenTargetWidth, g_screenTargetHeight, 0.0f, 0.0f, 0.0f, GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT);
	GR_FillMargins();
	GR_BindScreen();
#endif

	GR_UpdateVRAM();

	if (g_dbg_wireframeMode)
	{
		GR_SetWireframe(1);

#if USE_OPENGL
		glClearColor(0.1f, 0.1f, 0.1f, 1.0f);
		glClear(GL_COLOR_BUFFER_BIT);
#endif
	}
}

void GR_EndScene()
{
	if (g_dbg_wireframeMode)
		GR_SetWireframe(0);

#if USE_OPENGL
	glBindVertexArray(0);

	const double t = GR_CostNow();
	GR_ShowScreen();
	g_frameCost.swapMs += GR_CostNow() - t;
#endif
}

//----------------------------------------------------------------------------------------

unsigned short vram[VRAM_WIDTH * VRAM_HEIGHT];
static u_char rgLUT[LUT_WIDTH * LUT_HEIGHT * sizeof(u_int)];

void GR_ResetDevice()
{
	GR_UpdateSwapIntervalState(0);
}

typedef struct
{
	// shader itself
	ShaderID shader;

#if USE_OPENGL
	GLint projectionLoc;
	GLint projection3DLoc;
	GLint bilinearFilterLoc;
	GLint blendKindLoc;
	GLint sharpAxesLoc;
	GLint ditherLoc;
	GLint meshNearLoc;
	GLint meshLightLoc;
	GLint meshLightColourLoc;
	GLint meshBackLoc;
	GLint meshFogLoc;
	GLint meshFogColourLoc;
	GLint texelSizeLoc;
	GLint texLoc;
	GLint lutLoc;
#endif
} PSXGPU_Shader;

PSXGPU_Shader g_gpu_shader_4;
PSXGPU_Shader g_gpu_shader_8;
PSXGPU_Shader g_gpu_shader_16;
PSXGPU_Shader g_gpu_shader_32_rgba;

#if USE_OPENGL

GLint u_projectionLoc;
GLint u_projection3DLoc;
GLint u_texelSizeLoc;

#if defined(ES2_SHADERS)
// OpenGL ES 2 (no texelFetch, no integers to speak of): samplePSX(tc) fetches the texel tc lies in at a
// place in VRAM's texture. A texel found by floor() is fetched at its middle (+0.5): at its corner, the
// page's place (v_page_clut, a varying, only 0.00025 of a texel past the corner) is as the GL interpolates
// it, which on some (Mesa's llvmpipe) falls short and takes the texel before. VRAM's bytes, a palette's
// index or two, are rounded to whole ones as read: a texture read at a GL's lowest precision (GLSL ES's
// default for textures, 8 bits on some phones) is near them, not on them
#define GPU_SAMPLE_TEXTURE_4BIT_FUNC\
    "   // returns 16 bit colour\n"\
    "   vec2 samplePSX(vec2 tc) {\n"\
    "       tc = clamp(tc, vec2(0.0), vec2(255.99));\n"\
    "       vec2 uv = (tc * vec2(0.25, 1.0) + v_page_clut.xy) * c_VRAMTexel;\n"\
    "       vec2 comp = VRAM(uv);\n"\
    "       int index = int(mod(floor(tc.x), 4.0));\n"\
    "       float b = floor(_idx2(comp, index / 2) * 255.0 + 0.5);\n"\
    "       float f = floor(b / 16.0);\n"\
    "       vec2 c = vec2( b - f * 16.0, f );\n"\
    "       vec2 clut_pos = v_page_clut.zw;\n"\
    "       clut_pos.x += mix(c[0], c[1], mod(float(index), 2.0)) * c_VRAMTexel.x;\n"\
    "       return VRAM(clut_pos);\n"\
    "   }\n"

#define GPU_SAMPLE_TEXTURE_8BIT_FUNC\
	"	// returns 16 bit colour\n"\
	"	vec2 samplePSX(vec2 tc) {\n"\
	"		tc = clamp(tc, vec2(0.0), vec2(255.99));\n"\
	"		vec2 uv = (tc * vec2(0.5, 1.0) + v_page_clut.xy) * c_VRAMTexel;\n"\
	"		vec2 comp = VRAM(uv);\n"\
	"		vec2 clut_pos = v_page_clut.zw;\n"\
	"		int index = int(mod(tc.x, 2.0));\n"\
	"		clut_pos.x += floor(_idx2(comp, index) * 255.0 + 0.5) * c_VRAMTexel.x;\n"\
	"		vec2 color_rg = VRAM(clut_pos);\n"\
	"		return VRAM(clut_pos);\n"\
	"	}\n"

#define GPU_SAMPLE_TEXTURE_16BIT_FUNC\
	"	vec2 samplePSX(vec2 tc) {\n"\
	"		tc = clamp(tc, vec2(0.0), vec2(255.99));\n"\
	"		vec2 uv = (tc + v_page_clut.xy) * c_VRAMTexel;\n"\
	"		vec2 color_rg = VRAM(uv);\n"\
	"		return color_rg;\n"\
	"	}\n"

#if (VRAM_FORMAT == GL_LUMINANCE_ALPHA)

#define GPU_FETCH_VRAM_FUNC \
		"	const vec2 c_VRAMTexel = vec2(1.0 / 1024.0, 1.0 / 512.0);\n"\
		"	uniform sampler2D s_texture;\n"\
		"	vec2 VRAM(vec2 uv) { return texture2D(s_texture, uv).ra; }\n"
#else

#define GPU_FETCH_VRAM_FUNC \
		"	const vec2 c_VRAMTexel = vec2(1.0 / 1024.0, 1.0 / 512.0);\n"\
		"	uniform sampler2D s_texture;\n"\
		"	vec2 VRAM(vec2 uv) { return texture2D(s_texture, uv).rg; }\n"
#endif

#else
// OpenGL 3 and OpenGL ES 3: samplePSX(tc) is the texel tc lies in, read as the console's GPU reads it, by
// whole words of VRAM (texelFetch): the texel's word in the page, its index there (4 or 8 bits), the
// palette's word at that index, no place in a texture made of floats and rounded by the GL. The page's
// and the palette's places (v_page_clut: a texel's, and a part of VRAM's size) are the same at every
// corner, rounded to the whole word they are. VRAM's bytes rounded to whole ones as read, as on ES 2. A
// word's place wraps at the texture's size, VRAM's or an untextured polygon's white texel's (1 by 1)
#define GPU_FETCH_VRAM_FUNC \
		"	uniform sampler2D s_texture;\n"\
		"	vec2 VRAM(ivec2 p) { return texelFetch(s_texture, p & (textureSize(s_texture, 0) - ivec2(1)), 0).rg; }\n"\
		"	ivec2 pageAt() { return ivec2(floor(v_page_clut.xy + vec2(0.5))); }\n"\
		"	ivec2 clutAt() { return ivec2(floor(v_page_clut.zw * vec2(1024.0, 512.0) + vec2(0.5))); }\n"\
		"	ivec2 texelAt(vec2 tc) { return ivec2(clamp(floor(tc), vec2(0.0), vec2(255.0))); }\n"\
		"	int byteOf(float b) { return int(floor(b * 255.0 + 0.5)); }\n"

#define GPU_SAMPLE_TEXTURE_4BIT_FUNC\
	"	// returns 16 bit colour\n"\
	"	vec2 samplePSX(vec2 tc) {\n"\
	"		ivec2 t = texelAt(tc);\n"\
	"		vec2 word = VRAM(pageAt() + ivec2(t.x >> 2, t.y));\n"\
	"		int b = byteOf(_idx2(word, (t.x >> 1) & 1));\n"\
	"		int index = (t.x & 1) == 0 ? (b & 15) : (b >> 4);\n"\
	"		return VRAM(clutAt() + ivec2(index, 0));\n"\
	"	}\n"

#define GPU_SAMPLE_TEXTURE_8BIT_FUNC\
	"	// returns 16 bit colour\n"\
	"	vec2 samplePSX(vec2 tc) {\n"\
	"		ivec2 t = texelAt(tc);\n"\
	"		vec2 word = VRAM(pageAt() + ivec2(t.x >> 1, t.y));\n"\
	"		return VRAM(clutAt() + ivec2(byteOf(_idx2(word, t.x & 1)), 0));\n"\
	"	}\n"

#define GPU_SAMPLE_TEXTURE_16BIT_FUNC\
	"	vec2 samplePSX(vec2 tc) {\n"\
	"		return VRAM(pageAt() + texelAt(tc));\n"\
	"	}\n"
#endif

#if defined(RENDERER_OGL) || (OGLES_VERSION == 3)

#	define GPU_DITHERING \
		"	const mat4 c_dither = mat4(\n"\
		"		-4.0,  +0.0,  -3.0,  +1.0,\n"\
		"		+2.0,  -2.0,  +3.0,  -1.0,\n"\
		"		-3.0,  +1.0,  -4.0,  +0.0,\n"\
		"		+3.0,  -1.0,  +2.0,  -2.0) / 255.0;\n"\
		"	uniform float ditherOn;\n"\
		"	vec4 dither(vec4 color) {\n"\
		"		ivec2 dc = ivec2(fract(gl_FragCoord.xy / 4.0) * 4.0);\n"\
		"		color.xyz += vec3(c_dither[dc.x][dc.y] * v_texcoord.w * ditherOn);\n"\
		"		return color;\n"\
		"	}\n"

#	define GPU_ARRAY_FUNC\
		"	float _idx2(vec2 array, int idx) { return array[idx]; }\n"

#else

#	define GPU_DITHERING \
		"	vec4 dither(vec4 color) { return color; }\n"

#	define GPU_ARRAY_FUNC \
		"	float _idx2(vec2 array, int idx) { return idx == 0 ? array.x : array.y; }\n"

#endif

// A mesh's averaged texture (PsyX_Mesh_SetAverage): mipmaps, filtered by the GPU. Each averaged
// polygon's rectangle of the texture (v_rect) is copied through its palette into a layer of an array
// texture with its mipmaps (GR_FarFind: v_far.x, the layer plus 1; v_far.y its size code, the texels
// across and down the rectangle less 1, eight bits each). Where a pixel covers more than a texel either
// way (by P's derivatives, dx and dy), the pixel is the GPU's sampling of those (GR_FarParameters: with
// the meshes' textures filtered trilinear and anisotropic, else the nearest texel of the levels about the
// pixel's size), the place in the rectangle and the pixel's extent there over the rectangle's size; where
// it covers a texel or less, the console's own texel, the filtered or the nearest, whole. A copy's texel
// is its colour times the share of the texels under it the console draws, and that share
// (premultiplied): the colour is the one over the other, the fragment's share (its alpha, for
// BM_COVERAGE) the share. A polygon given no
// layer (none free) is the console's texel at every size. The derivatives are taken by main() before
// anything is discarded: after a fragment of the pixels' quad is, GLSL ES leaves them undefined
#if defined(RENDERER_OGL) || (OGLES_VERSION == 3)
#	define FAR_AVAILABLE 1
#	define GPU_FAR_SAMPLE \
	"	uniform sampler2DArray s_far;\n"\
	"	vec4 farSample(vec2 P, vec2 dx, vec2 dy) {\n"\
	"		float code = floor(v_far.y + 0.5);\n"\
	"		vec2 size = vec2(mod(code, 256.0), floor(code / 256.0)) + vec2(1.0);\n"\
	"		vec3 T = vec3((P - floor(v_rect.xy + 0.5)) / size, floor(v_far.x + 0.5) - 1.0);\n"\
	"		vec4 c = textureGrad(s_far, T, dx / size, dy / size);\n"\
	"		// A resampled base level can already differ from the nearest VRAM texel.\n"\
	"		// Blend in premultiplied colour before testing coverage on either side.\n"\
	"		float footprint = sqrt(max(dot(dx, dx), dot(dy, dy)));\n"\
	"		if (v_filter < 0.5 && footprint < 2.0 && any(notEqual(mod(vec2(64.0), size), vec2(0.0)))) {\n"\
	"			vec2 rg = samplePSX(P);\n"\
	"			vec4 nearColor = rg.x + rg.y > 0.0 ? vec4(lut(rg).rgb, 1.0) : vec4(0.0);\n"\
	"			c = mix(nearColor, c, smoothstep(1.0, 2.0, footprint));\n"\
	"		}\n"\
	"		if (c.a < 0.002) { discard; }\n"\
	"		return vec4(c.rgb / c.a, c.a);\n"\
	"	}\n"
#	define GPU_AVERAGED_SAMPLE \
	"	vec4 averagedTextureSample(vec2 P, vec2 dx, vec2 dy) {\n"\
	"		if (v_far.x > 0.5 && max(dot(dx, dx), dot(dy, dy)) > 1.002) return farSample(P, dx, dy);\n"\
	"		vec4 t = v_filter > 0.5 ? filteredTextureSample(P) : nearestTextureSample(P);\n"\
	"		t.w = 1.0;\n"\
	"		return t;\n"\
	"	}\n"
#	define GPU_DERIVATIVES \
	"		vec2 dx = dFdx(v_texcoord.xy);\n"\
	"		vec2 dy = dFdy(v_texcoord.xy);\n"
#else
#	define FAR_AVAILABLE 0
#	define GPU_FAR_SAMPLE
#	define GPU_AVERAGED_SAMPLE \
	"	vec4 averagedTextureSample(vec2 P, vec2 dx, vec2 dy) { vec4 t = nearestTextureSample(P); t.w = 1.0; return t; }\n"
#	define GPU_DERIVATIVES \
	"		vec2 dx = vec2(0.0);\n"\
	"		vec2 dy = vec2(0.0);\n"
#endif

#if defined(RENDERER_OGL) || (OGLES_VERSION == 3)
// A depth-tested mesh's fragment (PsyX_Mesh_Depth) writes its depth: the logarithm of the vertex's
// depth (the reciprocal of gl_FragCoord.w, which runs evenly across the polygon on the screen) times
// v_depth, 1 to 262144 units over the buffer's range (four times the console's 16-bit depths, for a
// game drawn further out than the console draws it), so that a step of a 24-bit buffer is the same
// part of the depth, under a millionth, near and far. A line's or a point's vertices are not
// homogeneous (gl_FragCoord.w is 1) and v_depth is the depth itself
#	define GPU_MESH_DEPTH \
	"		gl_FragDepth = clamp(log2(max(v_depth / gl_FragCoord.w, 1.0)) / 18.0, 0.0, 1.0);\n"
#	define MESH_DEPTH_AVAILABLE 1
#else
#	define GPU_MESH_DEPTH
#	define MESH_DEPTH_AVAILABLE 0
#endif

// A mesh's polygon shaded per pixel (PsyX_Mesh_Normals, PsyX_Mesh_Fog; v_shade's bits say which):
// - lit: the colour is not the corners' but the GTE's light on the pixel's normal, the corners' run
//   across the polygon and made as long as theirs again (v_normal.w, a corner's own length at a
//   corner): the light on each of the three lights MeshLight times the normal, 0 to 0x7FFF, and the
//   colour MeshBack plus MeshLightColour times those, 0 to 1, as NCS has them without its roundings;
//   times what a corner's colour is multiplied by (v_texcoord.z: twice for a textured polygon);
// - in the fog: the texel times the colour on its way to MeshFogColour by its depth (the reciprocal of
//   gl_FragCoord.w, a mesh's vertex being homogeneous): k from MeshFog's start (x) to its end (by
//   y, the reciprocal of the way), eased by z; with w, not drawn from the end.
// v_shade is the same whole number at each corner, but a GL may run it across the polygon to a little
// under or over it (Mesa's llvmpipe: 2, in the fog alone, came to under 2, whose half's fraction read
// as lit, by no normal: black): it is rounded to the whole number before its bits are read.
#if defined(RENDERER_OGL) || (OGLES_VERSION == 3)
#	define MESH_SHADING_AVAILABLE 1
#	define GPU_MESH_SHADE_VARYINGS \
	"	varying vec4 v_normal;\n"\
	"	varying float v_shade;\n"
#	define GPU_MESH_SHADE_VERTEX \
	"		v_normal = vec4(a_normal.xyz, length(a_normal.xyz));\n"\
	"		v_shade = a_normal.w;\n"
#	define GPU_MESH_SHADE \
	"	uniform mat3 MeshLight;\n"\
	"	uniform mat3 MeshLightColour;\n"\
	"	uniform vec3 MeshBack;\n"\
	"	uniform vec4 MeshFog;\n"\
	"	uniform vec3 MeshFogColour;\n"\
	"	// what is past the fog's end is not drawn: said first, before the texture is looked up\n"\
	"	void meshCut() {\n"\
	"		if (floor(v_shade + 0.5) > 1.5 && MeshFog.w > 0.5 && (1.0 / gl_FragCoord.w - MeshFog.x) * MeshFog.y >= 1.0) { discard; }\n"\
	"	}\n"\
	"	vec4 meshShade(vec4 texel) {\n"\
	"		vec4 c = v_color;\n"\
	"		float shade = floor(v_shade + 0.5);\n"\
	"		if (shade > 0.5) {\n"\
	"			bool lit = shade == 1.0 || shade == 3.0;\n"\
	"			if (lit) {\n"\
	"				vec3 n = v_normal.xyz * (v_normal.w / max(length(v_normal.xyz), 0.000001));\n"\
	"				vec3 ir = clamp(MeshLight * n, 0.0, 32767.0);\n"\
	"				c.xyz = clamp(MeshBack + MeshLightColour * ir, 0.0, 1.0) * v_texcoord.z;\n"\
	"			}\n"\
	"			if (shade > 1.5) {\n"\
	"				float k = clamp((1.0 / gl_FragCoord.w - MeshFog.x) * MeshFog.y, 0.0, 1.0);\n"\
	"				texel *= c;\n"\
	"				texel.xyz = mix(texel.xyz, MeshFogColour, k + MeshFog.z * k * (1.0 - k));\n"\
	"				return texel;\n"\
	"			}\n"\
	"		}\n"\
	"		return texel * c;\n"\
	"	}\n"
#else
#	define MESH_SHADING_AVAILABLE 0
#	define GPU_MESH_SHADE_VARYINGS
#	define GPU_MESH_SHADE_VERTEX
#	define GPU_MESH_SHADE \
	"	void meshCut() { }\n"\
	"	vec4 meshShade(vec4 texel) { return texel * v_color; }\n"
#endif

// A 2D primitive's sharp texture (PsyX_SetSharp2D; v_filter 2): the texels the pixel covers, by how
// far the place in the texture moves from this pixel to the next, each by its share of the pixel. A
// pixel within one texel, every pixel at a whole scale, is that texel as the nearest is, the same
// bytes; one across the line between two texels is their blend by their shares (four, at a corner),
// so that at a scale that is not whole every texel is as wide as the scale, not a pixel more or less
// from one to the next. No texel is taken from outside v_rect (the primitive's own texels, first and
// last), each goes through its palette first, and one the console does not draw has no share. What
// the fragment is depends on how its split is blended (blendKind): its colour and its share of the
// pixel as its alpha (1, BM_COVERAGE: not see-through; 2, BM_AVERAGE: a see-through texel half its
// share), or its colour times its share (3, the modes that add or subtract). A share under a 34th is
// none, so that a pixel whose side lies on the line between two texels, give or take the GL's
// arithmetic, is one texel whole. Drawn smaller than it is (a pixel more than a texel), the nearest.
// Across or down, where the screen's scale is whole or within a 20th of it (sharpAxes 0), or a texel
// is that near a whole number of pixels, the texel is the nearest: the texels are even there already
// (at 1280x720 with a wide view's margins the scale across is 3.005: one texel in two hundred a pixel
// wider), and blending would only soften what is placed between pixels: taken as
// nearestTextureSample takes it, the same texel in every case, so at a whole scale the picture is the
// nearest texel's whatever is drawn and wherever. Given the derivatives (main's)
#if defined(RENDERER_OGL) || (OGLES_VERSION == 3)
#	define SHARP_2D_AVAILABLE 1
#	define GPU_SHARP_SAMPLE \
	"	void sharpTexel(vec2 T, float W, inout vec4 sum) {\n"\
	"		if (W <= 0.0) return;\n"\
	"		vec2 C = samplePSX(T);\n"\
	"		if (C.r + C.g == 0.0) return;\n"\
	"		vec4 L = lut(C);\n"\
	"		if (blendKind > 1.5 && blendKind < 2.5) W *= 1.0 - L.w;\n"\
	"		sum += vec4(L.rgb * W, W);\n"\
	"	}\n"\
	"	vec4 sharpTextureSample(vec2 P, vec2 dx, vec2 dy) {\n"\
	"		vec2 d = abs(dx) + abs(dy);\n"\
	"		if (max(d.x, d.y) > 1.0) {\n"\
	"			vec4 n = nearestTextureSample(P);\n"\
	"			if (blendKind < 1.5) n.w = 1.0;\n"\
	"			return n;\n"\
	"		}\n"\
	"		vec2 lo = floor(v_rect.xy + 0.5);\n"\
	"		vec2 hi = floor(v_rect.zw + 0.5) + vec2(1.0);\n"\
	"		vec2 a = clamp(P - 0.5 * d, lo, hi);\n"\
	"		vec2 b = clamp(P + 0.5 * d, lo, hi);\n"\
	"		vec2 t0 = min(floor(a), hi - vec2(1.0));\n"\
	"		vec2 w = clamp((b - t0 - vec2(1.0)) / max(b - a, vec2(0.00001)), 0.0, 1.0);\n"\
	"		w = clamp((w - 0.5) * 1.0625 + 0.5, 0.0, 1.0);\n"\
	"		// across or down, a scale that is whole or nearly: the nearest texel, taken at the place\n"\
	"		// itself as nearestTextureSample takes it (at a multisampled edge too, where the place is\n"\
	"		// past the primitive's)\n"\
	"		vec2 s = vec2(1.0) / max(d, vec2(0.0001));\n"\
	"		vec2 soft = sharpAxes * step(vec2(0.05), abs(s - floor(s + vec2(0.5))));\n"\
	"		w *= soft;\n"\
	"		vec2 t1 = min(t0 + vec2(1.0), hi - vec2(1.0));\n"\
	"		vec2 c0 = mix(P, t0 + vec2(0.5), soft);\n"\
	"		vec2 c1 = mix(P, t1 + vec2(0.5), soft);\n"\
	"		if ((w.x <= 0.0 || w.x >= 1.0) && (w.y <= 0.0 || w.y >= 1.0)) {\n"\
	"			// one texel: as the nearest\n"\
	"			vec2 C = samplePSX(mix(c0, c1, w));\n"\
	"			if (C.r + C.g == 0.0) { discard; }\n"\
	"			vec4 n = lut(C);\n"\
	"			n.w = blendKind < 1.5 ? 1.0 : 1.0 - n.w;\n"\
	"			return n;\n"\
	"		}\n"\
	"		vec4 sum = vec4(0.0);\n"\
	"		sharpTexel(c0, (1.0 - w.x) * (1.0 - w.y), sum);\n"\
	"		sharpTexel(vec2(c1.x, c0.y), w.x * (1.0 - w.y), sum);\n"\
	"		sharpTexel(vec2(c0.x, c1.y), (1.0 - w.x) * w.y, sum);\n"\
	"		sharpTexel(c1, w.x * w.y, sum);\n"\
	"		if (sum.w < 0.002) { discard; }\n"\
	"		if (blendKind < 2.5) sum.rgb /= sum.w;\n"\
	"		return sum;\n"\
	"	}\n"
#else
#	define SHARP_2D_AVAILABLE 0
#	define GPU_SHARP_SAMPLE \
	"	vec4 sharpTextureSample(vec2 P, vec2 dx, vec2 dy) { return nearestTextureSample(P); }\n"
#endif

#define GPU_FRAGMENT_SAMPLE_SHADER(bit) \
	GPU_FETCH_VRAM_FUNC\
	GPU_ARRAY_FUNC\
	GPU_SAMPLE_TEXTURE_## bit ##BIT_FUNC\
	"	uniform sampler2D s_rgLut;\n"\
	"	const vec2 c_LUTTexel = vec2(1.0 / 256.0, 1.0 / 256.0);\n"\
	"	vec4 lut(vec2 rg) { return texture2D(s_rgLut, (floor(rg * 255.0 + vec2(0.5)) + vec2(0.5)) * c_LUTTexel); }\n"\
	"	vec4 bilinearTextureSample(vec2 P) {\n"\
	"		vec2 frac = fract(P);\n"\
	"		vec2 pixel = floor(P);\n"\
	"		vec2 C11 = samplePSX(pixel + vec2(0.5));\n"\
	"		vec2 C21 = samplePSX(pixel + vec2(1.5, 0.5));\n"\
	"		vec2 C12 = samplePSX(pixel + vec2(0.5, 1.5));\n"\
	"		vec2 C22 = samplePSX(pixel + vec2(1.5));\n"\
	"		float ax1 = mix(float(C11.r + C11.g > 0.0), float(C21.r + C21.g > 0.0), frac.x);\n"\
	"		float ax2 = mix(float(C12.r + C12.g > 0.0), float(C22.r + C22.g > 0.0), frac.x);\n"\
	"		float axm = mix(ax1, ax2, frac.y);\n"\
	"		if(axm < 0.5) { discard; }\n"\
	"		vec4 x1 = mix(lut(C11), lut(C21), frac.x);\n"\
	"		vec4 x2 = mix(lut(C12), lut(C22), frac.x);\n"\
	"		vec4 t = mix(x1, x2, frac.y);\n"\
	"		t.w = 1.0 - t.w;\n"\
	"		return t;\n"\
	"	}\n"\
	"	// a mesh's filtered texture (PsyX_Mesh_SetFilter): the four texels about P, none from outside\n"\
	"	// v_rect, each through its palette, weighed by its nearness and not at all when the console\n"\
	"	// does not draw it; see-through or not as the nearest texel is\n"\
	"	vec4 filteredTextureSample(vec2 P) {\n"\
	"		vec2 lo = floor(v_rect.xy + 0.5);\n"\
	"		vec2 hi = floor(v_rect.zw + 0.5);\n"\
	"		vec2 Q = P - vec2(0.5);\n"\
	"		vec2 frac = fract(Q);\n"\
	"		vec2 p0 = clamp(floor(Q), lo, hi) + vec2(0.5);\n"\
	"		vec2 p1 = clamp(floor(Q) + vec2(1.0), lo, hi) + vec2(0.5);\n"\
	"		vec2 C11 = samplePSX(p0);\n"\
	"		vec2 C21 = samplePSX(vec2(p1.x, p0.y));\n"\
	"		vec2 C12 = samplePSX(vec2(p0.x, p1.y));\n"\
	"		vec2 C22 = samplePSX(p1);\n"\
	"		float w11 = float(C11.r + C11.g > 0.0) * (1.0 - frac.x) * (1.0 - frac.y);\n"\
	"		float w21 = float(C21.r + C21.g > 0.0) * frac.x * (1.0 - frac.y);\n"\
	"		float w12 = float(C12.r + C12.g > 0.0) * (1.0 - frac.x) * frac.y;\n"\
	"		float w22 = float(C22.r + C22.g > 0.0) * frac.x * frac.y;\n"\
	"		float sum = w11 + w21 + w12 + w22;\n"\
	"		if (sum < 0.5) { discard; }\n"\
	"		vec4 t = (lut(C11) * w11 + lut(C21) * w21 + lut(C12) * w12 + lut(C22) * w22) / sum;\n"\
	"		vec2 N = samplePSX(clamp(floor(P), lo, hi) + vec2(0.5));\n"\
	"		t.w = (N.r + N.g > 0.0) ? 1.0 - lut(N).w : 1.0 - step(0.5, t.w);\n"\
	"		return t;\n"\
	"	}\n"\
	"	vec4 nearestTextureSample(vec2 P) {\n"\
	"		vec2 rg = samplePSX(P);\n"\
	"		float rgm = rg.x + rg.y;\n"\
	"		if (rgm == 0.0) { discard; }\n"\
	"		vec4 t = lut(rg);\n"\
	"		t.w = 1.0 - t.w;\n"\
	"		return t;\n"\
	"	}\n"\
	GPU_FAR_SAMPLE\
	GPU_AVERAGED_SAMPLE\
	"	uniform float blendKind;\n"\
	"	uniform vec2 sharpAxes;\n"\
	GPU_SHARP_SAMPLE\
	"	// a 2D picture's texels doubled by the Scale2x rule (PsyX_SetPictureFilter): a quarter of a texel\n"\
	"	// is its neighbours' colour where the two neighbours next to that quarter are the same colour and\n"\
	"	// the two opposite differ from them (a diagonal edge's step filled), else the texel's own; the\n"\
	"	// colours compared as the palette gives them, none from outside v_rect\n"\
	"	vec4 scale2xTextureSample(vec2 P) {\n"\
	"		vec2 lo = floor(v_rect.xy + 0.5);\n"\
	"		vec2 hi = floor(v_rect.zw + 0.5);\n"\
	"		vec2 T = clamp(floor(P), lo, hi);\n"\
	"		vec2 q = step(vec2(0.5), P - floor(P)) * 2.0 - vec2(1.0);\n"\
	"		vec2 E = samplePSX(T + vec2(0.5));\n"\
	"		vec2 H = samplePSX(clamp(T + vec2(q.x, 0.0), lo, hi) + vec2(0.5));\n"\
	"		vec2 V = samplePSX(clamp(T + vec2(0.0, q.y), lo, hi) + vec2(0.5));\n"\
	"		vec2 H2 = samplePSX(clamp(T - vec2(q.x, 0.0), lo, hi) + vec2(0.5));\n"\
	"		vec2 V2 = samplePSX(clamp(T - vec2(0.0, q.y), lo, hi) + vec2(0.5));\n"\
	"		vec2 C = (H == V && H != H2 && V != V2) ? H : E;\n"\
	"		if (C.r + C.g == 0.0) { discard; }\n"\
	"		vec4 t = lut(C);\n"\
	"		t.w = 1.0 - t.w;\n"\
	"		return t;\n"\
	"	}\n"\
	"	uniform int bilinearFilter;\n"\
	"	void main() {\n"\
	"		// the place in the texture's derivatives, first: every fragment of the pixels' quad still\n"\
	"		// there (none discarded yet), out of any branch\n"\
	GPU_DERIVATIVES\
	"		meshCut();\n"\
	"		vec4 color = (v_filter > 2.5) ? scale2xTextureSample(v_texcoord.xy) : (v_filter > 1.5) ? sharpTextureSample(v_texcoord.xy, dx, dy) : (v_average > 0.5) ? averagedTextureSample(v_texcoord.xy, dx, dy) : (v_filter > 0.5) ? filteredTextureSample(v_texcoord.xy) : (bilinearFilter > 0) ? bilinearTextureSample(v_texcoord.xy) : nearestTextureSample(v_texcoord.xy);\n"\
	"		// not see-through, in a split drawn by its fragments' shares (a sharp 2D one): whole\n"\
	"		if (blendKind > 0.5 && blendKind < 1.5 && (v_filter < 1.5 || v_filter > 2.5) && v_average < 0.5) color.w = 1.0;\n"\
	"		fragColor = dither(meshShade(color));\n"\
	GPU_MESH_DEPTH\
	"	}\n"
	
static const char* gpu_shader_common = R"(
	varying vec4 v_texcoord;
	varying vec4 v_color;
	varying vec4 v_page_clut;
	varying float v_z;
	varying vec4 v_rect;	// a filtered mesh's polygon: its texture's rectangle, the same at each corner
	varying float v_filter;	// 1 for one; 2 for a 2D primitive's sharp texture (PsyX_SetSharp2D), v_rect its texels
	varying float v_average;	// 1 for a mesh's polygon whose texture is averaged where it is drawn smaller
	varying float v_depth;	// a depth-tested mesh's: what the vertex's depth is times, or a line's or a point's depth
	varying vec2 v_far;	// an averaged mesh's polygon drawn from the far copies: the layer plus 1 (0 none), and its size code
)" GPU_MESH_SHADE_VARYINGS;

const char* gpu_shader_4 = GPU_FRAGMENT_SAMPLE_SHADER(4);
const char* gpu_shader_8 = GPU_FRAGMENT_SAMPLE_SHADER(8);
const char* gpu_shader_16 = GPU_FRAGMENT_SAMPLE_SHADER(16);
// A custom texture's fragment (DR_PSYX_TEX: a movie's frames). rgbaFilter (PsyX_SetRGBAFilter): 0 the
// nearest texel, as it always was (the texel i about the place i); 1 the four texels about the place
// blended (bilinear), 2 the sixteen about it by Catmull-Rom's cubic, which keeps edges crisper than the
// blend; both with the texel i from the place i to i + 1, its middle at i + 0.5, and no texel taken
// from outside the texture (a picture's texture has a margin of two of its own about it)
const char* gpu_shader_32_rgba = 
	"	uniform sampler2D s_texture;\n"\
	"	uniform vec2 texelSize;\n"\
	"	uniform float rgbaFilter;\n"\
	"	vec4 rgbaTexel(vec2 t) {\n"\
	"		return texture2D(s_texture, (clamp(t, vec2(0.0), vec2(1.0) / texelSize - vec2(1.0)) + vec2(0.5)) * texelSize);\n"\
	"	}\n"\
	"	vec4 cubicWeights(float f) {\n"\
	"		float f2 = f * f, f3 = f2 * f;\n"\
	"		return vec4(-0.5 * f3 + f2 - 0.5 * f, 1.5 * f3 - 2.5 * f2 + 1.0, -1.5 * f3 + 2.0 * f2 + 0.5 * f, 0.5 * f3 - 0.5 * f2);\n"\
	"	}\n"\
	"	void main() {\n"\
	"		meshCut();\n"\
	"		vec4 color;\n"\
	"		if (rgbaFilter < 0.5) {\n"\
	"			vec2 tc = v_texcoord.xy * texelSize + texelSize * 0.5;\n"\
	"			color = texture2D(s_texture, tc);\n"\
	"		} else {\n"\
	"			vec2 Q = v_texcoord.xy - vec2(0.5);\n"\
	"			vec2 base = floor(Q);\n"\
	"			vec2 f = Q - base;\n"\
	"			if (rgbaFilter < 1.5) {\n"\
	"				color = mix(mix(rgbaTexel(base), rgbaTexel(base + vec2(1.0, 0.0)), f.x),\n"\
	"					mix(rgbaTexel(base + vec2(0.0, 1.0)), rgbaTexel(base + vec2(1.0)), f.x), f.y);\n"\
	"			} else {\n"\
	"				vec4 wx = cubicWeights(f.x), wy = cubicWeights(f.y);\n"\
	"				color = vec4(0.0);\n"\
	"				for (int j = 0; j < 4; j++) {\n"\
	"					vec4 row = vec4(0.0);\n"\
	"					for (int i = 0; i < 4; i++)\n"\
	"						row += rgbaTexel(base + vec2(float(i) - 1.0, float(j) - 1.0)) * wx[i];\n"\
	"					color += row * wy[j];\n"\
	"				}\n"\
	"				color = clamp(color, 0.0, 1.0);\n"\
	"			}\n"\
	"		}\n"\
	"		fragColor = dither(meshShade(color));\n"\
	GPU_MESH_DEPTH\
	"	}\n";

#if USE_PGXP
#	define GTE_PERSPECTIVE_CORRECTION \
		"	mat4 ofsMat = mat4(\n"\
		"		vec4(1.0,  0.0,  0.0,  0.0),\n"\
		"		vec4(0.0,  1.0,  0.0,  0.0),\n"\
		"		vec4(0.0,  0.0,  1.0,  0.0),\n"\
		"		vec4(a_zw.z, -a_zw.w,  0.0,  1.0));\n"\
		"	vec2 geom_ofs = vec2(0.5, 0.5);\n"\
		"	vec4 fragPosition = (a_zw.y > 100.0 ? ofsMat * (Projection3D * vec4((a_position.xy + geom_ofs) * vec2(1.0,-1.0) * a_zw.y, a_zw.x, 1.0)) : (Projection * vec4(a_position.xy, 0.5, 1.0)));\n" \
		"	gl_Position = fragPosition;\n"
#elif USE_SUBPIXEL_VERTICES
// a vertex with a depth (a_zw.x) has its position scaled by it: the same point once divided, and the
// texture coordinates and colours between the vertices interpolated in perspective
// A mesh's vertex (a_extra.w set, PsyX_Mesh_*) comes in homogeneous coordinates, its place on the
// screen times its depth and the depth (a_zw.x), which may be zero or behind the camera: the GPU clips
// its polygon at the near plane (the depth MeshNear) and divides
#	define GTE_PERSPECTIVE_CORRECTION \
		"	if (a_extra.w > 0.5 && a_extra.w < 4.5) {\n"\
		"		gl_Position = Projection * vec4(a_position.xy, 0.0, a_zw.x);\n"\
		"		gl_Position.z = a_zw.x - 2.0 * MeshNear;\n"\
		"	} else {\n"\
		"		gl_Position = Projection * vec4(a_position.xy, 0.0, 1.0);\n"\
		"		if (a_zw.x > 0.0) gl_Position *= a_zw.x;\n"\
		"	}\n"
#else
#	define GTE_PERSPECTIVE_CORRECTION \
		"	gl_Position = Projection * vec4(a_position.xy, 0.0, 1.0);\n"
#endif

#define GTE_VERTEX_SHADER \
	"	attribute vec4 a_position;\n"\
	"	attribute vec4 a_texcoord; // uv, color multiplier, dither\n"\
	"	attribute vec4 a_color;\n"\
	"	attribute vec4 a_extra; // texcoord.xy ofs, unused.xy\n"\
	"	attribute vec4 a_zw;\n"\
	"	attribute vec4 a_rect;\n"\
	"	attribute vec4 a_normal;\n"\
	"	attribute vec4 a_far;\n"\
	"	uniform mat4 Projection;\n"\
	"	uniform mat4 Projection3D;\n"\
	"	uniform float MeshNear;\n"\
	"	const vec2 c_UVFudge = vec2(0.00025, 0.00025);\n"\
	"	void main() {\n"\
	"		v_texcoord = a_texcoord;\n"\
	"		v_texcoord.xy += a_extra.xy * 0.5;\n"\
	"		v_rect = a_rect;\n"\
	"		v_filter = a_extra.w > 6.5 ? 3.0 : a_extra.w > 5.5 ? 1.0 : a_extra.w > 4.5 ? 2.0 : ((a_extra.w > 1.5 && a_extra.w < 2.5) || a_extra.w > 3.5) ? 1.0 : 0.0;\n"\
	"		v_average = (a_extra.w > 2.5 && a_extra.w < 4.5) ? 1.0 : 0.0;\n"\
	"		v_depth = a_zw.y;\n"\
	"		v_far = a_far.xy;\n"\
	GPU_MESH_SHADE_VERTEX\
	"		v_color = a_color;\n"\
	"		v_color.xyz *= a_texcoord.z;\n"\
	"		v_page_clut.x = fract(a_position.z / 16.0) * 1024.0;\n"\
	"		v_page_clut.y = floor(a_position.z / 16.0) * 256.0;\n"\
	"		v_page_clut.z = fract(a_position.w / 64.0);\n"\
	"		v_page_clut.w = floor(a_position.w / 64.0) / 512.0;\n"\
	"		v_page_clut.xy += c_UVFudge;\n"\
	"		v_page_clut.zw += c_UVFudge;\n"\
	GTE_PERSPECTIVE_CORRECTION\
	"		v_z = (gl_Position.z - 40.0) * 0.005;\n"\
	"	}\n"

int GR_Shader_CheckShaderStatus(GLuint shader)
{
	char info[1024];
	GLint result;

	glGetShaderiv(shader, GL_COMPILE_STATUS, &result);

	if (result == GL_TRUE)
		return 1;
	
	glGetShaderInfoLog(shader, sizeof(info), NULL, info);
	if (info[0] && strlen(info) > 8)
	{
		eprinterr("%s\n", info);
		assert(0);
	}

	return 0;
}

int GR_Shader_CheckProgramStatus(GLuint program)
{
	char info[1024];
	GLint result;

	glGetProgramiv(program, GL_LINK_STATUS, &result);

	if (result == GL_TRUE)
		return 1;

	glGetProgramInfoLog(program, sizeof(info), NULL, info);
	if (info[0] && strlen(info) > 8)
	{
		eprinterr("%s\n", info);
		assert(0);
	}

	return 0;
}

ShaderID GR_Shader_Compile(const char* source, int isPsxShader)
{
#if defined(ES2_SHADERS)
	const char* GLSL_HEADER_VERT = R"(
		#version 100
		precision lowp  int;
		precision highp float;
	)";

	const char* GLSL_HEADER_FRAG = R"(
		#version 100
		precision lowp  int;
		precision highp float;
		#define fragColor gl_FragColor
	)";
#elif defined(ES3_SHADERS)
	// highp ints: a phone's GPU may keep lowp to the 9 bits the language promises it (Mali's, Adreno's);
	// the array texture's precision, which GLSL ES gives no default; and the textures', which it gives
	// lowp, as few as 8 bits: VRAM's bytes, read as a palette's index or a colour's, come back whole
	// (the decodes round them, as they do at any precision)
	// (#version on the first line, as GLSL ES has it: not after the raw string's newline)
	const char* GLSL_HEADER_VERT =
		"#version 300 es\n"
		"precision highp int;\n"
		"precision highp float;\n"
		"#define varying   out\n"
		"#define attribute in\n"
		"#define texture2D texture\n";

	const char* GLSL_HEADER_FRAG =
		"#version 300 es\n"
		"precision highp int;\n"
		"precision highp float;\n"
		"precision highp sampler2D;\n"
		"precision highp sampler2DArray;\n"
		"#define varying     in\n"
		"#define texture2D   texture\n"
		"out vec4 fragColor;\n";
#else
	const char* GLSL_HEADER_VERT = R"(
		#version 140
		precision lowp  int;
		precision highp float;
		#define varying   out
		#define attribute in
		#define texture2D texture
	)";

	const char* GLSL_HEADER_FRAG = R"(
		#version 140
		precision lowp  int;
		precision highp float;
		#define varying     in
		#define texture2D   texture
		out vec4 fragColor;
	)";
#endif

	char extra_vs_defines[1024];
	char extra_fs_defines[1024];
	extra_vs_defines[0] = 0;
	extra_fs_defines[0] = 0;

	strcat(extra_vs_defines, "#define VERTEX\n");
	strcat(extra_fs_defines, "#define FRAGMENT\n");
	if (g_cfg_bilinearFiltering)
	{
		strcat(extra_fs_defines, "#define BILINEAR_FILTER\n");
	}

	const char* vs_list_psx[] = { 
		GLSL_HEADER_VERT,
		extra_vs_defines,
		gpu_shader_common,
		GTE_VERTEX_SHADER
	};
	const char* fs_list_psx[] = {
		GLSL_HEADER_FRAG,
		extra_fs_defines,
		gpu_shader_common,
		GPU_DITHERING GPU_MESH_SHADE,
		source
	};

	const char* vs_list_src[] = { 
		GLSL_HEADER_VERT,
		extra_vs_defines,
		source,
	};
	const char* fs_list_src[] = {
		GLSL_HEADER_FRAG,
		extra_fs_defines,
		source
	};

	const char** vs_list = isPsxShader ? vs_list_psx : vs_list_src;
	const char** fs_list = isPsxShader ? fs_list_psx : fs_list_src;
	const int vs_list_cnt = isPsxShader ? 4 : 3;
	const int fs_list_cnt = isPsxShader ? 5 : 3;

	GLuint program = glCreateProgram();

	{
		GLuint vertexShader = glCreateShader(GL_VERTEX_SHADER);
		glShaderSource(vertexShader, vs_list_cnt, vs_list, NULL);
		glCompileShader(vertexShader);

		if( GR_Shader_CheckShaderStatus(vertexShader) == 0 )
			eprinterr("Failed to compile Vertex Shader!\n");
	
		glAttachShader(program, vertexShader);
		glDeleteShader(vertexShader);
	}

	{
		GLuint fragmentShader = glCreateShader(GL_FRAGMENT_SHADER);
		glShaderSource(fragmentShader, fs_list_cnt, fs_list, NULL);
		glCompileShader(fragmentShader);

		if(GR_Shader_CheckShaderStatus(fragmentShader) == 0)
			eprinterr("Failed to compile Fragment Shader!\n");
	
		glAttachShader(program, fragmentShader);
		glDeleteShader(fragmentShader);
	}

	glBindAttribLocation(program, a_position, "a_position");
	glBindAttribLocation(program, a_texcoord, "a_texcoord");
	glBindAttribLocation(program, a_color, "a_color");
	glBindAttribLocation(program, a_extra, "a_extra");
	glBindAttribLocation(program, a_rect, "a_rect");
	glBindAttribLocation(program, a_normal, "a_normal");
	glBindAttribLocation(program, a_far, "a_far");

#if USE_PGXP || USE_SUBPIXEL_VERTICES
	glBindAttribLocation(program, a_zw, "a_zw");
#endif

	glLinkProgram(program);
	if(GR_Shader_CheckProgramStatus(program) == 0)
		eprinterr("Failed to link Shader!\n");

	GLint sampler = 0;
	glUseProgram(program);
	glUniform1iv(glGetUniformLocation(program, "s_rgLut"), 1, &sampler);
	glUniform1iv(glGetUniformLocation(program, "s_texture"), 1, &sampler);
	// the meshes' averaged copies (GR_FarFind), at a unit of their own
	glUniform1i(glGetUniformLocation(program, "s_far"), 2);
	glUseProgram(0);

	return program;
}
#else
#error
#endif

//--------------------------------------------------------------------------------------------

void GR_GenerateCommonTextures()
{
	unsigned int whitePixelData = 0xFFFFFFFF;

#if USE_OPENGL
	glGenTextures(1, &g_whiteTexture);
	{
		glBindTexture(GL_TEXTURE_2D, g_whiteTexture);

		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
		glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 1, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, &whitePixelData);

		glBindTexture(GL_TEXTURE_2D, 0);
	}

	glGenTextures(1, &g_rgLutTexture);
	{
		glBindTexture(GL_TEXTURE_2D, g_rgLutTexture);

		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
		glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, LUT_WIDTH, LUT_HEIGHT, 0, GL_RGBA, GL_UNSIGNED_BYTE, &rgLUT);

		glBindTexture(GL_TEXTURE_2D, 0);
	}
#endif
}

// Poison (PsyX_SetPoison): every texture and buffer made without its contents is given a pattern of
// bytes at once (0xA5, 0x5A, ...: in RGBA8 a purple at a third of its alpha), not what the driver left
// there. What is drawn is then the same on every GL wherever it is right, and shows the pattern where
// the renderer reads what it never wrote: a desktop driver mostly gives zeros, a phone's whatever the
// memory held (docs/testing.md)
static int g_poison;

extern "C" void PsyX_SetPoison(int on)
{
	g_poison = on != 0;
}

extern "C" int PsyX_IsPoison(void)
{
	return g_poison;
}

// The pattern, n bytes (freed by the caller), or NULL
static unsigned char* GR_PoisonBytes(size_t n)
{
	unsigned char* p = (unsigned char*)malloc(n);
	for (size_t i = 0; p && i < n; i++)
		p[i] = (i & 1) ? 0x5A : 0xA5;
	return p;
}

// The texture bound at GL_TEXTURE_2D, level 0 of w by h texels of `bytes` each in `format`, poisoned
static void GR_PoisonTexture2D(int w, int h, GLenum format, int bytes)
{
	if (!g_poison || w <= 0 || h <= 0)
		return;
	unsigned char* p = GR_PoisonBytes((size_t)w * h * bytes);
	if (!p)
		return;
	glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
	glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, w, h, format, GL_UNSIGNED_BYTE, p);
	glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
	free(p);
}

// The buffer bound at target, its first n bytes poisoned
static void GR_PoisonBuffer(GLenum target, size_t n)
{
	if (!g_poison || !n)
		return;
	unsigned char* p = GR_PoisonBytes(n);
	if (!p)
		return;
	glBufferSubData(target, 0, (GLsizeiptr)n, p);
	free(p);
}

TextureID GR_CreateRGBATexture(int width, int height, u_char* data /*= nullptr*/)
{
	TextureID newTexture;
	glGenTextures(1, &newTexture);

	glBindTexture(GL_TEXTURE_2D, newTexture);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, g_cfg_bilinearFiltering ? GL_LINEAR : GL_NEAREST);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, g_cfg_bilinearFiltering ? GL_LINEAR : GL_NEAREST);
	
	// another WebGL stuff. Texture will be black without clamp to edge
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);

	glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, width, height, 0, GL_RGBA, GL_UNSIGNED_BYTE, data);
	if (!data)
		GR_PoisonTexture2D(width, height, GL_RGBA, 4);
	glBindTexture(GL_TEXTURE_2D, 0);

	return newTexture;
}

unsigned int PsyX_CreateRGBATexture(int width, int height)
{
	TextureID texture = GR_CreateRGBATexture(width, height, NULL);

	// the texture PsyCross takes as bound
	glBindTexture(GL_TEXTURE_2D, g_lastBoundTexture == (TextureID)-1 ? 0 : g_lastBoundTexture);
	return texture;
}

void PsyX_UpdateRGBATexture(unsigned int texture, int width, int height, const unsigned char* rgba)
{
	glBindTexture(GL_TEXTURE_2D, texture);
	glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, width, height, GL_RGBA, GL_UNSIGNED_BYTE, rgba);
	glBindTexture(GL_TEXTURE_2D, g_lastBoundTexture == (TextureID)-1 ? 0 : g_lastBoundTexture);
}

void PsyX_DestroyRGBATexture(unsigned int texture)
{
	if (g_lastBoundTexture == texture)
		g_lastBoundTexture = 0;

	GR_DestroyTexture(texture);
}

//--------------------------------------------------------------------------------------------
// The screen: what is drawn on screen goes to a render target the size of VRAM (times a scale),
// each display area at its place in VRAM, and the display's area is shown in the window at the
// scene's end. It keeps what was drawn as the console's frame buffer does: a frame that draws over
// part of the last one, or draws nothing, shows the rest as it was, and each buffer of a
// double-buffered display keeps its own.

#ifndef GL_DEPTH_STENCIL_ATTACHMENT
#define GL_DEPTH_STENCIL_ATTACHMENT 0x821A
#endif

#ifndef GL_DEPTH24_STENCIL8
#define GL_DEPTH24_STENCIL8 0x88F0
#endif


static int g_wideView = 0;
static int g_dither = 1;			// PsyX_SetDither
static int g_screenSamplesWanted = 1;	// PsyX_SetScreenSamples
static int g_screenPercent = 100;		// PsyX_SetScreenResolution; 0 the console's
static int g_screenUpscale = PSYX_UPSCALE_SHARP;	// PsyX_SetScreenUpscale
static int g_screenSamples = 1;		// the screen's render target's, as it was made

extern "C" void PsyX_SetDither(int on)
{
	g_dither = on != 0;
}

// Multisampled renderbuffers: desktop GL 3 and OpenGL ES 3
#if defined(RENDERER_OGL) || (OGLES_VERSION == 3)
#define SCREEN_MULTISAMPLE 1
#else
#define SCREEN_MULTISAMPLE 0
#endif

extern "C" int PsyX_SetScreenSamples(int samples)
{
#if SCREEN_MULTISAMPLE
	g_screenSamplesWanted = samples >= 8 ? 8 : samples >= 4 ? 4 : samples >= 2 ? 2 : 1;
#else
	(void)samples;
	g_screenSamplesWanted = 1;
#endif
	return g_screenSamplesWanted;
}

extern "C" int PsyX_GetScreenSamples(void)
{
	return g_screenSamples;
}

extern "C" void PsyX_SetScreenResolution(int percent)
{
	g_screenPercent = percent >= 100 ? 100 : percent >= 75 ? 75 : percent >= 50 ? 50 : percent >= 25 ? 25 : 0;
}

extern "C" void PsyX_SetScreenUpscale(int kind)
{
	g_screenUpscale = kind == PSYX_UPSCALE_NEAREST || kind == PSYX_UPSCALE_BILINEAR ? kind : PSYX_UPSCALE_SHARP;
}

extern "C" void PsyX_GetScreenTargetSize(int* width, int* height)
{
	*width = g_screenTargetWidth;
	*height = g_screenTargetHeight;
}
static int g_keepAspect = 0;

extern "C" void PsyX_SetWideView(int on)
{
	g_wideView = on;
}

static int g_wideKeep2D = 0;
static float g_marginFill[3] = { 0.0f, 0.0f, 0.0f };

extern "C" void PsyX_SetWideKeep2D(int on)
{
	g_wideKeep2D = on != 0;
}

extern "C" void PsyX_SetMarginFill(unsigned char r, unsigned char g, unsigned char b)
{
	g_marginFill[0] = r / 255.0f;
	g_marginFill[1] = g / 255.0f;
	g_marginFill[2] = b / 255.0f;
}

int GR_WideMargin();
int GR_TallMargin();

extern "C" int PsyX_GetWideMargin(void)
{
	return GR_WideMargin();
}

extern "C" int PsyX_GetTallMargin(void)
{
	return GR_TallMargin();
}

extern "C" void PsyX_SetKeepAspect(int on)
{
	g_keepAspect = on;
}

// The columns that fill the window's width on each side of a display of width w at its 4:3
static int GR_FillMargin(int w)
{
	if (w <= 0 || g_windowHeight <= 0)
		return 0;

	// in whole numbers: the width at 4:3 is w * width * 3 / (height * 4), and in floats a window of
	// exactly 4:3 came out a hair wider where the compiler fuses the multiplications (GCC on arm64), a
	// column of margin on each side
	const long long excess = (long long)w * g_windowWidth * 3 - (long long)w * g_windowHeight * 4;
	const long long per = (long long)g_windowHeight * 4 * 2;
	return excess <= 0 ? 0 : (int)((excess + per - 1) / per);
}

// The rows that fill a window taller than 4:3 above and below a display of height h, its width filling the
// window's
static int GR_FillRows(int h)
{
	if (h <= 0 || g_windowWidth <= 0)
		return 0;

	// the height at 4:3 is h * height * 4 / (width * 3), in whole numbers as GR_FillMargin's
	const long long excess = (long long)h * g_windowHeight * 4 - (long long)h * g_windowWidth * 3;
	const long long per = (long long)g_windowWidth * 3 * 2;
	return excess <= 0 ? 0 : (int)((excess + per - 1) / per);
}

// The columns a wide view adds on each side of the display: as many as fill the window's width at the
// display's 4:3; 0 without a wide view
int GR_WideMargin()
{
	if (!g_wideView)
		return 0;

	return GR_FillMargin(activeDispEnv.disp.w);
}

// The rows a wide view adds above and below the display in a window taller than 4:3, which keeps the
// display's width across the window's: as many as fill its height; 0 without a wide view or in a window
// 4:3 or wider
int GR_TallMargin()
{
	if (!g_wideView)
		return 0;

	return GR_FillRows(activeDispEnv.disp.h);
}

// PsyX_SetWideKeep2D, where it does anything: with a wide view's margins
int GR_WideKeep2D()
{
	return g_wideKeep2D && (GR_WideMargin() || GR_TallMargin());
}

// A display area's render target. It covers the area (x, y, w, h in VRAM) and margin columns at each
// side and rows above and below it, scaleX and scaleY of its pixels to the console's: the scale at which
// the area and the wide view's margins fill the window, so that what is shown is the window's pixels one
// for one. Multisampled (PsyX_SetScreenSamples), it is drawn to renderbuffers, framebuffer's, and texture
// is their resolved copy, resolveFramebuffer's: brought up to date where it is read (GR_ResolveScreen)
struct ScreenTarget
{
	int x, y, w, h;			// the display area, in VRAM
	int margin, rows;		// its room
	float scaleX, scaleY;
	int width, height;		// in pixels
	int samples;
	int windowWidth, windowHeight;	// the window's size it was made for
	int percent;			// the resolution it was made for (PsyX_SetScreenResolution)
	unsigned int used;		// the scene it was last drawn in
	GLuint framebuffer, depthStencil, color, resolveFramebuffer;
	TextureID texture;
};

#define SCREEN_TARGETS		4
#define SCREEN_TARGET_IDLE	300		// scenes after which a target no display area has used is let go
static ScreenTarget g_screenTargets[SCREEN_TARGETS];
static ScreenTarget* g_screen = NULL;	// the current one: the display's (activeDispEnv)
static unsigned int g_screenScene = 0;

// The current target's, as the rest of the renderer uses them
GLuint		g_glScreenFramebuffer = 0;
TextureID	g_screenTexture = 0;
GLuint		g_glScreenResolveFramebuffer = 0;

static ShaderID	g_screenShader = 0;
static GLint	g_screenRectLoc = -1;
static GLint	g_screenUpscaleLoc = -1;
static GLint	g_screenScaleLoc = -1;
static GLuint	g_glScreenVertexArray = 0;
static GLuint	g_glScreenVertexBuffer = 0;

static const char* screen_shader = R"(
	varying vec2 v_uv;
#ifdef VERTEX
	attribute vec4 a_position;
	uniform vec4 u_rect;
	void main() {
		v_uv = u_rect.xy + a_position.xy * u_rect.zw;
		gl_Position = vec4(a_position.xy * 2.0 - 1.0, 0.0, 1.0);
	}
#else
	uniform sampler2D s_texture;
	// the window's filter (PsyX_SetScreenUpscale): x its kind, y unused, zw the texture's size in texels;
	// u_scale the window's pixels a texel each way, 1 or more
	uniform vec4 u_upscale;
	uniform vec2 u_scale;
	void main() {
		vec2 uv = v_uv;
		if (u_upscale.x > 0.5) {
			vec2 texel = uv * u_upscale.zw;
			vec2 whole = floor(texel);
			if (u_upscale.x < 1.5) {
				// nearest: the texel's middle
				texel = whole + 0.5;
			} else {
				// sharp: the texel's own colour but for the last window's pixel at each side, blended
				// with the next texel's by its share (sharp bilinear)
				vec2 off = texel - whole - 0.5;
				vec2 inner = 0.5 - 0.5 / u_scale;
				texel = whole + (off - clamp(off, -inner, inner)) * u_scale + 0.5;
			}
			uv = texel / u_upscale.zw;
		}
		fragColor = vec4(texture2D(s_texture, uv).rgb, 1.0);
	}
#endif
)";

// The largest texture and renderbuffer side the GL takes
static int GR_MaxTargetSide()
{
	GLint maxTexture = 0, maxRenderbuffer = 0;
	glGetIntegerv(GL_MAX_TEXTURE_SIZE, &maxTexture);
	glGetIntegerv(GL_MAX_RENDERBUFFER_SIZE, &maxRenderbuffer);
	return maxTexture < maxRenderbuffer ? maxTexture : maxRenderbuffer;
}

// Draws a part of a texture (uv origin and size) over the whole viewport, with no blending, stencil,
// depth or scissor test; the state PsyCross keeps track of is put back after. Filtered by the GPU
// (bilinear), or by an upscale's kind for a texture of texW x texH texels shown scaleX and scaleY of the
// viewport's pixels a texel (GR_ShowScreen)
static void GR_DrawScreenTextureFiltered(TextureID texture, float u, float v, float w, float h, int kind, int texW, int texH,
	float scaleX, float scaleY);

static void GR_DrawScreenTexture(TextureID texture, float u, float v, float w, float h)
{
	GR_DrawScreenTextureFiltered(texture, u, v, w, h, PSYX_UPSCALE_BILINEAR, 1, 1, 1.0f, 1.0f);
}

static void GR_DrawScreenTextureFiltered(TextureID texture, float u, float v, float w, float h, int kind, int texW, int texH,
	float scaleX, float scaleY)
{
	g_screenResolved = false;
	if (g_PreviousScissorState)
		glDisable(GL_SCISSOR_TEST);
	if (g_PreviousBlendMode != BM_NONE)
		glDisable(GL_BLEND);
	glDisable(GL_STENCIL_TEST);
	glDisable(GL_DEPTH_TEST);

	glUseProgram(g_screenShader);
	float rect[] = { u, v, w, h };
	glUniform4fv(g_screenRectLoc, 1, rect);
	const float upscale[] = { (float)kind, 0.0f, (float)texW, (float)texH };
	const float scale[] = { scaleX < 1.0f ? 1.0f : scaleX, scaleY < 1.0f ? 1.0f : scaleY };
	glUniform4fv(g_screenUpscaleLoc, 1, upscale);
	glUniform2fv(g_screenScaleLoc, 1, scale);

	glActiveTexture(GL_TEXTURE0);
	glBindTexture(GL_TEXTURE_2D, texture);

	glBindVertexArray(g_glScreenVertexArray);
	glBindBuffer(GL_ARRAY_BUFFER, g_glScreenVertexBuffer);
	glEnableVertexAttribArray(a_position);
	glVertexAttribPointer(a_position, 2, GL_FLOAT, GL_FALSE, 2 * sizeof(float), 0);
	glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
	glBindVertexArray(0);

	glBindTexture(GL_TEXTURE_2D, g_lastBoundTexture == (TextureID)-1 ? 0 : g_lastBoundTexture);
	glUseProgram(g_PreviousShader == (ShaderID)-1 ? 0 : g_PreviousShader);

	glEnable(GL_STENCIL_TEST);
#if USE_PGXP
	// (the depth test is PGXP's: GR_EnableDepth)
	if (g_PreviousDepthMode && g_cfg_pgxpZBuffer)
		glEnable(GL_DEPTH_TEST);
#endif
	if (g_PreviousBlendMode != BM_NONE)
		glEnable(GL_BLEND);
	if (g_PreviousScissorState)
		glEnable(GL_SCISSOR_TEST);
}

// Clears a rectangle of the bound framebuffer, in its pixels, whatever the scissor state
static void GR_ClearRect(int x, int y, int w, int h, float r, float g, float b, GLbitfield mask)
{
	g_screenResolved = false;
	if (!g_PreviousScissorState)
		glEnable(GL_SCISSOR_TEST);
	glScissor(x, y, w, h);
	glClearColor(r, g, b, 1.0f);
	glClear(mask);
	if (!g_PreviousScissorState)
		glDisable(GL_SCISSOR_TEST);
}

// The samples the screen's render target can have of those wanted (PsyX_SetScreenSamples)
static int GR_WantedScreenSamples()
{
#if SCREEN_MULTISAMPLE
	GLint most = 1;
	if (g_screenSamplesWanted > 1)
		glGetIntegerv(GL_MAX_SAMPLES, &most);
	int samples = g_screenSamplesWanted;
	while (samples > 1 && samples > most)
		samples /= 2;
	return samples;
#else
	return 1;
#endif
}

// A multisampled screen's resolved copy (g_screenTexture) brought up to date in a rectangle of the
// target's pixels, before it is read; the screen's framebuffer is bound after, as before. Nothing to do
// for a target that is not multisampled
static void GR_ResolveScreen(int x, int y, int w, int h)
{
#if SCREEN_MULTISAMPLE
	if (g_screenSamples <= 1 || !g_glScreenResolveFramebuffer)
		return;

	if (x < 0) { w += x; x = 0; }
	if (y < 0) { h += y; y = 0; }
	if (x + w > g_screenTargetWidth) w = g_screenTargetWidth - x;
	if (y + h > g_screenTargetHeight) h = g_screenTargetHeight - y;
	if (w <= 0 || h <= 0)
		return;

	const int* r = g_screenResolvedRect;
	if (g_screenResolved && g_screenResolvedTarget == g_glScreenFramebuffer &&
		x >= r[0] && y >= r[1] && x + w <= r[0] + r[2] && y + h <= r[1] + r[3])
		return;
	g_screenResolved = true;
	g_screenResolvedTarget = g_glScreenFramebuffer;
	g_screenResolvedRect[0] = x;
	g_screenResolvedRect[1] = y;
	g_screenResolvedRect[2] = w;
	g_screenResolvedRect[3] = h;

	// a blit is cut by the scissor
	if (g_PreviousScissorState)
		glDisable(GL_SCISSOR_TEST);
	GR_BindFramebuffer(GL_READ_FRAMEBUFFER, g_glScreenFramebuffer);
	GR_BindFramebuffer(GL_DRAW_FRAMEBUFFER, g_glScreenResolveFramebuffer);
	glBlitFramebuffer(x, y, x + w, y + h, x, y, x + w, y + h, GL_COLOR_BUFFER_BIT, GL_NEAREST);
	GR_BindFramebuffer(GL_FRAMEBUFFER, g_glScreenFramebuffer);
	if (g_PreviousScissorState)
		glEnable(GL_SCISSOR_TEST);
#else
	(void)x; (void)y; (void)w; (void)h;
#endif
}

// The current target's aliases (g_glScreenFramebuffer and the rest) set to t's
static void GR_UseScreen(ScreenTarget* t)
{
	g_screen = t;
	g_glScreenFramebuffer = t->framebuffer;
	g_screenTexture = t->texture;
	g_glScreenResolveFramebuffer = t->resolveFramebuffer;
	g_screenSamples = t->samples;
	g_screenTargetWidth = t->width;
	g_screenTargetHeight = t->height;
}

// Where a column or a row of VRAM falls in a target, in its pixels from its left or its top
static int GR_ScreenColumn(const ScreenTarget* t, int x)
{
	return (int)lroundf((float)(x - t->x + t->margin) * t->scaleX);
}

static int GR_ScreenRow(const ScreenTarget* t, int y)
{
	return (int)lroundf((float)(y - t->y + t->rows) * t->scaleY);
}

// Where a rectangle of VRAM is in a target, in its pixels (GL's, the first row at the bottom)
static void GR_TargetRect(const ScreenTarget* t, int x, int y, int w, int h, int* sx, int* sy, int* sw, int* sh)
{
	const int x0 = GR_ScreenColumn(t, x);
	const int x1 = GR_ScreenColumn(t, x + w);
	const int top = GR_ScreenRow(t, y);
	const int bottom = GR_ScreenRow(t, y + h);
	*sx = x0;
	*sy = t->height - bottom;
	*sw = x1 - x0;
	*sh = bottom - top;
}

static void GR_DeleteScreenTarget(ScreenTarget* t)
{
	if (t->texture)
		GR_DestroyTexture(t->texture);
	if (t->framebuffer)
		GR_DeleteFramebuffer(&t->framebuffer);
	if (t->resolveFramebuffer)
		GR_DeleteFramebuffer(&t->resolveFramebuffer);
	if (t->depthStencil)
		glDeleteRenderbuffers(1, &t->depthStencil);
	if (t->color)
		glDeleteRenderbuffers(1, &t->color);
	memset(t, 0, sizeof(*t));
}

// Makes the GL's objects of a target for its area, room, size and samples
static void GR_MakeScreenTarget(ScreenTarget* t)
{
	const int width = t->width;
	const int height = t->height;
	const int samples = t->samples;

	glGenTextures(1, &t->texture);
	glBindTexture(GL_TEXTURE_2D, t->texture);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
	glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, width, height, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
	GR_PoisonTexture2D(width, height, GL_RGBA, 4);
	glBindTexture(GL_TEXTURE_2D, g_lastBoundTexture == (TextureID)-1 ? 0 : g_lastBoundTexture);

	glGenFramebuffers(1, &t->framebuffer);
	glGenRenderbuffers(1, &t->depthStencil);

#if SCREEN_MULTISAMPLE
	if (samples > 1)
	{
		// the texture is the resolved copy's; the screen is drawn to renderbuffers of so many samples
		glGenFramebuffers(1, &t->resolveFramebuffer);
		GR_BindFramebuffer(GL_FRAMEBUFFER, t->resolveFramebuffer);
		glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, t->texture, 0);
		GR_ClearRect(0, 0, width, height, 0.0f, 0.0f, 0.0f, GL_COLOR_BUFFER_BIT);

		glGenRenderbuffers(1, &t->color);
		GR_BindFramebuffer(GL_FRAMEBUFFER, t->framebuffer);
		glBindRenderbuffer(GL_RENDERBUFFER, t->color);
		glRenderbufferStorageMultisample(GL_RENDERBUFFER, samples, GL_RGBA8, width, height);
		glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, t->color);
		glBindRenderbuffer(GL_RENDERBUFFER, t->depthStencil);
		glRenderbufferStorageMultisample(GL_RENDERBUFFER, samples, GL_DEPTH24_STENCIL8, width, height);
		glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_RENDERBUFFER, t->depthStencil);
	}
	else
#endif
	{
	GR_BindFramebuffer(GL_FRAMEBUFFER, t->framebuffer);
	glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, t->texture, 0);

	// depth and stencil together where the GL has them (WebGL 1 by its own name), else the stencil alone
	glBindRenderbuffer(GL_RENDERBUFFER, t->depthStencil);
#if defined(__EMSCRIPTEN__) && OGLES_VERSION == 2
	glRenderbufferStorage(GL_RENDERBUFFER, 0x84F9 /* WebGL's DEPTH_STENCIL */, width, height);
#else
	glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH24_STENCIL8, width, height);
#endif
	glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_RENDERBUFFER, t->depthStencil);
	}

	if (samples <= 1 && glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE)
	{
		glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_RENDERBUFFER, 0);
		glRenderbufferStorage(GL_RENDERBUFFER, GL_STENCIL_INDEX8, width, height);
		glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_STENCIL_ATTACHMENT, GL_RENDERBUFFER, t->depthStencil);
	}
	glBindRenderbuffer(GL_RENDERBUFFER, 0);

	if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE)
		eprinterr("The screen's render target is incomplete\n");

	GR_ClearRect(0, 0, width, height, 0.0f, 0.0f, 0.0f, GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT);
}

// A new target starts with what VRAM holds at its area (and its room, where that lies in VRAM), as the
// console's display would show it: what the game cleared or loaded there, or the frames it drew, as they
// were stored back into VRAM (GR_StoreFrameBuffer). t's framebuffer is bound
static void GR_ScreenFromVRAM(const ScreenTarget* t)
{
	int x0 = t->x - t->margin, y0 = t->y - t->rows;
	int x1 = t->x + t->w + t->margin, y1 = t->y + t->h + t->rows;
	if (x0 < 0) x0 = 0;
	if (y0 < 0) y0 = 0;
	if (x1 > VRAM_WIDTH) x1 = VRAM_WIDTH;
	if (y1 > VRAM_HEIGHT) y1 = VRAM_HEIGHT;
	const int w = x1 - x0, h = y1 - y0;
	if (w <= 0 || h <= 0)
		return;

	u_int* rgba = (u_int*)malloc((size_t)w * h * sizeof(u_int));
	if (!rgba)
		return;
	for (int j = 0; j < h; j++)
	{
		// the texture's rows from the bottom up, as the target's
		const u_short* src = vram + (size_t)(y1 - 1 - j) * VRAM_WIDTH + x0;
		u_int* dst = rgba + (size_t)j * w;
		for (int i = 0; i < w; i++)
		{
			const u_short c = src[i];
			dst[i] = ((c & 31) << 3) | (((c >> 5) & 31) << 11) | (((c >> 10) & 31) << 19) | 0xFF000000u;
		}
	}
	TextureID texture = GR_CreateRGBATexture(w, h, (u_char*)rgba);
	free(rgba);

	int sx, sy, sw, sh;
	GR_TargetRect(t, x0, y0, w, h, &sx, &sy, &sw, &sh);
	GR_SetViewPort(sx, sy, sw, sh);
	GR_DrawScreenTexture(texture, 0.0f, 0.0f, 1.0f, 1.0f);
	GR_DestroyTexture(texture);
}

// The target for the display (activeDispEnv) made current, made or made again for the window's size, the
// wide view's room and the samples wanted (keeping what it held, scaled), or found among those of the
// display areas drawn before, each of which keeps its own picture as each buffer of the console's
// double-buffered display does. A target no display has used for a while is let go
static void GR_UpdateScreenTarget()
{
	g_screenResolved = false;
	g_screenScene++;

	int x = activeDispEnv.disp.x, y = activeDispEnv.disp.y, w = activeDispEnv.disp.w, h = activeDispEnv.disp.h;
	if (w <= 0 || h <= 0)
	{
		// no display: the current target, or one for the console's usual area
		if (g_screen)
		{
			g_screen->used = g_screenScene;
			GR_UseScreen(g_screen);
			return;
		}
		x = 0; y = 0; w = 320; h = 240;
	}

	// the room for a wide view's margins at its widest: whether the view is wide or not, the target keeps
	// it (it is the window's whole width or height)
	const int margin = GR_FillMargin(w);
	const int rows = GR_FillRows(h);
	const int windowWidth = g_windowWidth > 0 ? g_windowWidth : 640;
	const int windowHeight = g_windowHeight > 0 ? g_windowHeight : 480;
	const int samples = GR_WantedScreenSamples();

	ScreenTarget* found = NULL;
	ScreenTarget* freeSlot = NULL;
	ScreenTarget* oldest = NULL;
	for (int i = 0; i < SCREEN_TARGETS; i++)
	{
		ScreenTarget* t = &g_screenTargets[i];
		if (!t->framebuffer)
		{
			if (!freeSlot)
				freeSlot = t;
			continue;
		}
		if (t->x == x && t->y == y && t->w == w && t->h == h)
			found = t;
		else if (g_screenScene - t->used > SCREEN_TARGET_IDLE)
		{
			GR_DeleteScreenTarget(t);
			if (!freeSlot)
				freeSlot = t;
		}
		else if (!oldest || t->used < oldest->used)
			oldest = t;
	}

	if (found && found->margin == margin && found->rows == rows && found->samples == samples &&
		found->windowWidth == windowWidth && found->windowHeight == windowHeight && found->percent == g_screenPercent)
	{
		found->used = g_screenScene;
		GR_UseScreen(found);
		return;
	}

	ScreenTarget made;
	memset(&made, 0, sizeof(made));
	made.x = x; made.y = y; made.w = w; made.h = h;
	made.margin = margin;
	made.rows = rows;
	made.samples = samples;
	made.windowWidth = windowWidth;
	made.windowHeight = windowHeight;
	made.percent = g_screenPercent;
	made.used = g_screenScene;

	// the window's pixels for the area and its room, or a share of them each way (PsyX_SetScreenResolution),
	// never fewer rows than the console's display and its room, the console's own being one row each
	// (where the window has them), as far as the GL's largest target allows
	int width = windowWidth, height = windowHeight;
	if (g_screenPercent != 100)
	{
		const int consoleRows = h + 2 * rows;
		if (g_screenPercent > 0)
		{
			width = (int)((long long)windowWidth * g_screenPercent / 100);
			height = (int)((long long)windowHeight * g_screenPercent / 100);
		}
		if (g_screenPercent <= 0 || height < consoleRows)
		{
			height = consoleRows < windowHeight ? consoleRows : windowHeight;
			width = (int)(((long long)windowWidth * height + windowHeight / 2) / windowHeight);
		}
		if (width < 1) width = 1;
		if (height < 1) height = 1;
	}
	const int most = GR_MaxTargetSide();
	if (width > most) { height = (int)((long long)height * most / width); width = most; }
	if (height > most) { width = (int)((long long)width * most / height); height = most; }
	made.width = width;
	made.height = height;
	made.scaleX = (float)width / (float)(w + 2 * margin);
	made.scaleY = (float)height / (float)(h + 2 * rows);
	GR_MakeScreenTarget(&made);
	if (width != windowWidth || height != windowHeight)
		eprintf("screen: drawn at %dx%d for the window's %dx%d\n", width, height, windowWidth, windowHeight);

	if (found)
	{
		// what it held, scaled: its area and room where they fall in the new one
#if SCREEN_MULTISAMPLE
		if (found->samples > 1)
		{
			GR_BindFramebuffer(GL_READ_FRAMEBUFFER, found->framebuffer);
			GR_BindFramebuffer(GL_DRAW_FRAMEBUFFER, found->resolveFramebuffer);
			if (g_PreviousScissorState)
				glDisable(GL_SCISSOR_TEST);
			glBlitFramebuffer(0, 0, found->width, found->height, 0, 0, found->width, found->height, GL_COLOR_BUFFER_BIT, GL_NEAREST);
			if (g_PreviousScissorState)
				glEnable(GL_SCISSOR_TEST);
		}
#endif
		GR_BindFramebuffer(GL_FRAMEBUFFER, made.framebuffer);
		int sx, sy, sw, sh;
		GR_TargetRect(&made, found->x - found->margin, found->y - found->rows, found->w + 2 * found->margin, found->h + 2 * found->rows, &sx, &sy, &sw, &sh);
		GR_SetViewPort(sx, sy, sw, sh);
		GR_DrawScreenTexture(found->texture, 0.0f, 0.0f, 1.0f, 1.0f);
		GR_DeleteScreenTarget(found);
		*found = made;
		found->used = g_screenScene;
		GR_UseScreen(found);
		return;
	}

	ScreenTarget* slot = freeSlot;
	if (!slot)
	{
		slot = oldest;
		GR_DeleteScreenTarget(slot);
	}
	*slot = made;
	GR_BindFramebuffer(GL_FRAMEBUFFER, slot->framebuffer);
	GR_ScreenFromVRAM(slot);
	GR_UseScreen(slot);
}

static void GR_InitialiseScreen()
{
	static const float corners[] = { 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 1.0f, 1.0f, 1.0f };

	g_screenShader = GR_Shader_Compile(screen_shader, 0);
	g_screenRectLoc = glGetUniformLocation(g_screenShader, "u_rect");
	g_screenUpscaleLoc = glGetUniformLocation(g_screenShader, "u_upscale");
	g_screenScaleLoc = glGetUniformLocation(g_screenShader, "u_scale");

	glGenVertexArrays(1, &g_glScreenVertexArray);
	glGenBuffers(1, &g_glScreenVertexBuffer);
	glBindBuffer(GL_ARRAY_BUFFER, g_glScreenVertexBuffer);
	glBufferData(GL_ARRAY_BUFFER, sizeof(corners), corners, GL_STATIC_DRAW);
	glBindBuffer(GL_ARRAY_BUFFER, 0);

	GR_UpdateScreenTarget();
}

// Where a rectangle of VRAM is in the current screen's target, in its pixels (GL's, the first row at the
// bottom)
static void GR_ScreenRect(int x, int y, int w, int h, int* sx, int* sy, int* sw, int* sh)
{
	GR_TargetRect(g_screen, x, y, w, h, sx, sy, sw, sh);
}

// A pixel of the current screen's target, in the console's pixels: across (0) or down (1)
float GR_ScreenPixel(int vertical)
{
	if (!g_screen)
		return 1.0f;
	return 1.0f / (vertical ? g_screen->scaleY : g_screen->scaleX);
}

// PsyX_SetWideKeep2D: the wide view's margins about the display's area of the screen's render target (bound)
// filled with the margins' colour, before the scene draws what extends there
static void GR_FillMargins()
{
	if (!GR_WideKeep2D() || activeDispEnv.disp.w <= 0 || activeDispEnv.disp.h <= 0)
		return;

	const int m = GR_WideMargin();
	const int r = GR_TallMargin();
	const int dx = activeDispEnv.disp.x, dy = activeDispEnv.disp.y, dw = activeDispEnv.disp.w, dh = activeDispEnv.disp.h;
	// the four bands about the display: left and right the display's height, above and below the whole width
	const int bands[4][4] = {
		{ dx - m, dy, m, dh },
		{ dx + dw, dy, m, dh },
		{ dx - m, dy - r, dw + 2 * m, r },
		{ dx - m, dy + dh, dw + 2 * m, r },
	};
	for (int i = 0; i < 4; i++)
	{
		if (bands[i][2] <= 0 || bands[i][3] <= 0)
			continue;
		int x, y, w, h;
		GR_ScreenRect(bands[i][0], bands[i][1], bands[i][2], bands[i][3], &x, &y, &w, &h);
		GR_ClearRect(x, y, w, h, g_marginFill[0], g_marginFill[1], g_marginFill[2], GL_COLOR_BUFFER_BIT);
	}
}

// Draws on screen from here on: to the display's area of the screen's render target, and a wide view's margins
static void GR_BindScreen()
{
	const int m = GR_WideMargin();
	const int r = GR_TallMargin();
	int x, y, w, h;
	GR_ScreenRect(activeDispEnv.disp.x - m, activeDispEnv.disp.y - r, activeDispEnv.disp.w + 2 * m, activeDispEnv.disp.h + 2 * r, &x, &y, &w, &h);

	GR_BindFramebuffer(GL_FRAMEBUFFER, g_glScreenFramebuffer);
	GR_SetViewPort(x, y, w, h);
}

// PsyX_Between_*: what a scene's target held as it began, in a texture of the target's size
struct SceneBase
{
	ScreenTarget* target;
	GLuint targetFramebuffer;	// the target's framebuffer then: a target made again is not the same
	GLuint framebuffer;
	TextureID texture;
	int width, height;
};
#define SCENE_BASES 3
static SceneBase g_sceneBases[SCENE_BASES];

// Copies framebuffer from's w by h pixels into to (whose colour is toTexture), the scissor aside.
// OpenGL ES 2 (the web) has no blit; its screen is not multisampled, so a copy into the texture
// does the same.
static void GR_BlitWhole(GLuint from, GLuint to, TextureID toTexture, int w, int h)
{
	g_screenResolved = false;
	if (g_PreviousScissorState)
		glDisable(GL_SCISSOR_TEST);
#if SCREEN_MULTISAMPLE
	GR_BindFramebuffer(GL_READ_FRAMEBUFFER, from);
	GR_BindFramebuffer(GL_DRAW_FRAMEBUFFER, to);
	glBlitFramebuffer(0, 0, w, h, 0, 0, w, h, GL_COLOR_BUFFER_BIT, GL_NEAREST);
#else
	(void)to;
	GR_BindFramebuffer(GL_FRAMEBUFFER, from);
	glBindTexture(GL_TEXTURE_2D, toTexture);
	glCopyTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 0, 0, w, h);
	glBindTexture(GL_TEXTURE_2D, g_lastBoundTexture == (TextureID)-1 ? 0 : g_lastBoundTexture);
#endif
	if (g_PreviousScissorState)
		glEnable(GL_SCISSOR_TEST);
}

int GR_Between_Save(int slot)
{
	if (slot < 0 || slot >= SCENE_BASES || !g_screen)
		return 0;
	SceneBase& b = g_sceneBases[slot];
	if (!b.framebuffer || b.width != g_screen->width || b.height != g_screen->height)
	{
		if (b.texture)
			GR_DestroyTexture(b.texture);
		if (b.framebuffer)
			GR_DeleteFramebuffer(&b.framebuffer);
		b.width = g_screen->width;
		b.height = g_screen->height;
		b.texture = GR_CreateRGBATexture(b.width, b.height, NULL);
		glGenFramebuffers(1, &b.framebuffer);
		GR_BindFramebuffer(GL_FRAMEBUFFER, b.framebuffer);
		glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, b.texture, 0);
	}
	b.target = g_screen;
	b.targetFramebuffer = g_screen->framebuffer;
	// (a multisampled target's samples resolved: what is put back is the same for all of a pixel's)
	GR_BlitWhole(g_screen->framebuffer, b.framebuffer, b.texture, b.width, b.height);
	GR_BindScreen();
	return 1;
}

int GR_Between_Use(int slot)
{
	if (slot < 0 || slot >= SCENE_BASES)
		return 0;
	const SceneBase& b = g_sceneBases[slot];
	if (!b.target || !b.framebuffer || b.target->framebuffer != b.targetFramebuffer ||
		b.target->width != b.width || b.target->height != b.height)
		return 0;
	GR_UseScreen(b.target);
	return 1;
}

void GR_Between_Restore(int slot)
{
	const SceneBase& b = g_sceneBases[slot];
	// drawn, not copied: a copy cannot go into a multisampled target everywhere (OpenGL ES)
	GR_BindFramebuffer(GL_FRAMEBUFFER, g_glScreenFramebuffer);
	GR_SetViewPort(0, 0, b.width, b.height);
	GR_DrawScreenTexture(b.texture, 0.0f, 0.0f, 1.0f, 1.0f);
	GR_ClearRect(0, 0, g_screenTargetWidth, g_screenTargetHeight, 0.0f, 0.0f, 0.0f, GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT);
	GR_BindScreen();
}

void* GR_Between_Current(void)
{
	return g_screen;
}

void GR_Between_UseTarget(void* target)
{
	if (!target)
		return;
	GR_UseScreen((ScreenTarget*)target);
	GR_BindScreen();
}

void GR_Between_Show(void)
{
	glBindVertexArray(0);
	GR_ShowScreen();
}

// Shows the display's area of the screen in the window, with a wide view's margins. Kept to its aspect
// (PsyX_SetKeepAspect), the picture is as wide as the console's 4:3 and the margins make it, centred, with
// black bars where it does not fill the window; otherwise it fills the window
static void GR_ShowScreen()
{
	int x = 0, y = 0, w = 0, h = 0;
	if (activeDispEnv.disp.w > 0 && activeDispEnv.disp.h > 0)
	{
		// a multisampled screen's copy of what is shown
		const int m = GR_WideMargin();
		const int r = GR_TallMargin();
		GR_ScreenRect(activeDispEnv.disp.x - m, activeDispEnv.disp.y - r, activeDispEnv.disp.w + 2 * m, activeDispEnv.disp.h + 2 * r, &x, &y, &w, &h);
		GR_ResolveScreen(x, y, w, h);
	}

	GR_BindFramebuffer(GL_FRAMEBUFFER, 0);
	GR_SetViewPort(0, 0, g_windowWidth, g_windowHeight);

	if (activeDispEnv.disp.w <= 0 || activeDispEnv.disp.h <= 0)
	{
		GR_ClearRect(0, 0, g_windowWidth, g_windowHeight, 0.0f, 0.0f, 0.0f, GL_COLOR_BUFFER_BIT);
	}
	else
	{
		const int m = GR_WideMargin();
		const int r = GR_TallMargin();
		const int dw = activeDispEnv.disp.w + 2 * m;
		const int dh = activeDispEnv.disp.h + 2 * r;

		int vw = g_windowWidth, vh = g_windowHeight;
		if (g_keepAspect)
		{
			const float aspect = 4.0f / 3.0f * ((float)dw / (float)activeDispEnv.disp.w) / ((float)dh / (float)activeDispEnv.disp.h);
			int ww = g_windowWidth, wh = g_windowHeight;
			if ((float)ww > (float)wh * aspect)
				ww = (int)lroundf((float)wh * aspect);
			else
				wh = (int)lroundf((float)ww / aspect);

			GR_ClearRect(0, 0, g_windowWidth, g_windowHeight, 0.0f, 0.0f, 0.0f, GL_COLOR_BUFFER_BIT);
			GR_SetViewPort((g_windowWidth - ww) / 2, (g_windowHeight - wh) / 2, ww, wh);
			vw = ww;
			vh = wh;
		}

		// the viewport's pixels a pixel of the target, each way: 1 at the window's resolution, where any
		// filter gives the texels as they are
		const float scaleX = w > 0 ? (float)vw / (float)w : 1.0f;
		const float scaleY = h > 0 ? (float)vh / (float)h : 1.0f;
		const bool same = vw == w && vh == h;
		GR_DrawScreenTextureFiltered(g_screenTexture,
			(float)x / g_screenTargetWidth,
			(float)y / g_screenTargetHeight,
			(float)w / g_screenTargetWidth,
			(float)h / g_screenTargetHeight,
			same ? PSYX_UPSCALE_BILINEAR : g_screenUpscale, g_screenTargetWidth, g_screenTargetHeight, scaleX, scaleY);

		GR_SetViewPort(0, 0, g_windowWidth, g_windowHeight);
	}

	GR_BindFramebuffer(GL_FRAMEBUFFER, g_glScreenFramebuffer);
}

void GR_CompilePSXShader(PSXGPU_Shader* sh, const char* source)
{
	sh->shader = GR_Shader_Compile(source, true);

#if USE_OPENGL
	sh->bilinearFilterLoc = glGetUniformLocation(sh->shader, "bilinearFilter");
	sh->blendKindLoc = glGetUniformLocation(sh->shader, "blendKind");
	sh->sharpAxesLoc = glGetUniformLocation(sh->shader, "sharpAxes");
	sh->ditherLoc = glGetUniformLocation(sh->shader, "ditherOn");
	sh->projectionLoc = glGetUniformLocation(sh->shader, "Projection");
	sh->meshNearLoc = glGetUniformLocation(sh->shader, "MeshNear");
	sh->meshLightLoc = glGetUniformLocation(sh->shader, "MeshLight");
	sh->meshLightColourLoc = glGetUniformLocation(sh->shader, "MeshLightColour");
	sh->meshBackLoc = glGetUniformLocation(sh->shader, "MeshBack");
	sh->meshFogLoc = glGetUniformLocation(sh->shader, "MeshFog");
	sh->meshFogColourLoc = glGetUniformLocation(sh->shader, "MeshFogColour");
	sh->texelSizeLoc = glGetUniformLocation(sh->shader, "texelSize");
	sh->texLoc = glGetUniformLocation(sh->shader, "s_texture");
	sh->lutLoc = glGetUniformLocation(sh->shader, "s_rgLut");
#if USE_PGXP
	sh->projection3DLoc = glGetUniformLocation(sh->shader, "Projection3D");
#endif
#endif
}

void GR_InitialisePSXShaders()
{
	GR_CompilePSXShader(&g_gpu_shader_4, gpu_shader_4);
	GR_CompilePSXShader(&g_gpu_shader_8, gpu_shader_8);
	GR_CompilePSXShader(&g_gpu_shader_16, gpu_shader_16);
	GR_CompilePSXShader(&g_gpu_shader_32_rgba, gpu_shader_32_rgba);
}

void GR_InitRG8LUT()
{
	for (u_short y = 0; y < LUT_HEIGHT; y++)
	{
		u_char* row = rgLUT + y * (LUT_HEIGHT * 4);
		for (u_short x = 0; x < LUT_WIDTH; x++)
		{
			const u_short c = (y << 8) | x;
			u_char* pixel = row + x * 4;
			pixel[0] = (u_char)((c & 31)) << 3;
			pixel[1] = (u_char)((c >> 5) & 31) << 3;
			pixel[2] = (u_char)((c >> 10) & 31) << 3;
			pixel[3] = (u_char)((c >> 15) & 1) << 7;
		}
	}
}

// The GL's objects: the textures, shaders, framebuffers and buffers, and the state set once
static void GR_CreateDeviceObjects()
{
	GR_GenerateCommonTextures();
	GR_InitialisePSXShaders();
	GR_FarInitialise();

#if USE_OPENGL
	glDepthFunc(GL_LEQUAL);
	glEnable(GL_STENCIL_TEST);
	glBlendColor(0.5f, 0.5f, 0.5f, 0.25f);

	// gen framebuffer
	{
		// the frames stored (GR_StoreFrameBuffer), at their places in VRAM
		glGenTextures(1, &g_fbTexture);
		{
			glBindTexture(GL_TEXTURE_2D, g_fbTexture);

			glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
			glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);

			// default to VRAM size
			glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, VRAM_WIDTH, VRAM_HEIGHT, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
			GR_PoisonTexture2D(VRAM_WIDTH, VRAM_HEIGHT, GL_RGBA, 4);

			glBindTexture(GL_TEXTURE_2D, 0);
		}

		glGenFramebuffers(1, &g_glBlitFramebuffer);
		{
			GR_BindFramebuffer(GL_FRAMEBUFFER, g_glBlitFramebuffer);

			glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, g_fbTexture, 0);
			glFramebufferTexture2D(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_TEXTURE_2D, 0, 0);
			glFramebufferTexture2D(GL_FRAMEBUFFER, GL_STENCIL_ATTACHMENT, GL_TEXTURE_2D, 0, 0);

			GR_BindFramebuffer(GL_FRAMEBUFFER, 0);
		}
	}

	// gen offscreen RT
	{
		memset(&g_glOffscreenPBO, 0, sizeof(g_glOffscreenPBO));
		PBO_Init(&g_glOffscreenPBO, GL_RGBA, VRAM_WIDTH, VRAM_HEIGHT, 2);
		
		// offscreen texture render target
		glGenTextures(1, &g_offscreenRTTexture);
		{
			glBindTexture(GL_TEXTURE_2D, g_offscreenRTTexture);

			glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
			glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);

			// default to VRAM size
			glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, VRAM_WIDTH, VRAM_HEIGHT, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
			GR_PoisonTexture2D(VRAM_WIDTH, VRAM_HEIGHT, GL_RGBA, 4);

			glBindTexture(GL_TEXTURE_2D, 0);
		}

		glGenFramebuffers(1, &g_glOffscreenFramebuffer);
		{
			GR_BindFramebuffer(GL_FRAMEBUFFER, g_glOffscreenFramebuffer);

			glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, g_offscreenRTTexture, 0);
			glFramebufferTexture2D(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_TEXTURE_2D, 0, 0);
			glFramebufferTexture2D(GL_FRAMEBUFFER, GL_STENCIL_ATTACHMENT, GL_TEXTURE_2D, 0, 0);

			GR_BindFramebuffer(GL_FRAMEBUFFER, 0);
		}
	}

	// gen VRAM's texture: one, updated a rectangle at a time (GR_UpdateVRAM)
	{
		glGenTextures(1, &g_vramTexture);

		glBindTexture(GL_TEXTURE_2D, g_vramTexture);

		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);

		// set storage size
		glTexImage2D(GL_TEXTURE_2D, 0, VRAM_INTERNAL_FORMAT, VRAM_WIDTH, VRAM_HEIGHT, 0, VRAM_FORMAT, GL_UNSIGNED_BYTE, NULL);
		GR_PoisonTexture2D(VRAM_WIDTH, VRAM_HEIGHT, VRAM_FORMAT, 2);

		glBindTexture(GL_TEXTURE_2D, 0);

		// VRAM framebuffer for offscreen blitting to VRAM
		glGenFramebuffers(1, &g_glVRAMFramebuffer);
		{
			GR_BindFramebuffer(GL_FRAMEBUFFER, g_glVRAMFramebuffer);

			glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, g_vramTexture, 0);
			glFramebufferTexture2D(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_TEXTURE_2D, 0, 0);
			glFramebufferTexture2D(GL_FRAMEBUFFER, GL_STENCIL_ATTACHMENT, GL_TEXTURE_2D, 0, 0);

			GR_BindFramebuffer(GL_FRAMEBUFFER, 0);
		}
	}

	// gen vertex buffer and index buffer
	{
		int i;

		glGenBuffers(MAX_NUM_VERTEX_BUFFERS, g_glVertexBuffer);
		glGenVertexArrays(MAX_NUM_VERTEX_BUFFERS, g_glVertexArray);

		for (i = 0; i < MAX_NUM_VERTEX_BUFFERS; i++)
		{
			glBindVertexArray(g_glVertexArray[i]);

			glBindBuffer(GL_ARRAY_BUFFER, g_glVertexBuffer[i]);
			glBufferData(GL_ARRAY_BUFFER, sizeof(GrVertex) * MAX_VERTEX_BUFFER_SIZE, NULL, GL_DYNAMIC_DRAW);
			GR_PoisonBuffer(GL_ARRAY_BUFFER, sizeof(GrVertex) * MAX_VERTEX_BUFFER_SIZE);
		}

		glBindVertexArray(0);
	}
#else
#error
#endif

	GR_InitialiseScreen();
}

int GR_InitialisePSX()
{
	// VRAM as the game first finds it: cleared, or poisoned (PsyX_SetPoison): the console's is not blank
	// at power-on either, and a read of what the game never wrote there shows
	if (g_poison)
	{
		for (int i = 0; i < VRAM_WIDTH * VRAM_HEIGHT; i++)
			vram[i] = (i & 1) ? 0x5AA5 : 0x25A5;
	}
	else
		SDL_memset(vram, 0, VRAM_WIDTH * VRAM_HEIGHT * sizeof(unsigned short));
	GR_InitRG8LUT();
	GR_CreateDeviceObjects();

	GR_ResetDevice();

	return 1;
}


void GR_Ortho2D(float left, float right, float bottom, float top, float znear, float zfar)
{
	float a = 2.0f / (right - left);
	float b = 2.0f / (top - bottom);
	float c = 2.0f / (znear - zfar);

	float x = (left + right) / (left - right);
	float y = (bottom + top) / (bottom - top);

#if USE_OPENGL 
	// -1..1
	float z = (znear + zfar) / (znear - zfar);
#endif

	float ortho[16] = {
		a, 0, 0, 0,
		0, b, 0, 0,
		0, 0, c, 0,
		x, y, z, 1
	};

#if USE_OPENGL
	glUniformMatrix4fv(u_projectionLoc, 1, GL_FALSE, ortho);
	g_frameCost.uniforms++;
#endif
}

void GR_Perspective3D(const float fov, const float width, const float height, const float zNear, const float zFar)
{
	float sinF, cosF;
	sinF = sinf(0.5f * fov);
	cosF = cosf(0.5f * fov);

	float h = cosF / sinF;
	float w = (h * height) / width;

	float persp[16] = {
		w, 0, 0, 0,
		0, h, 0, 0,
		0, 0, (zFar + zNear) / (zFar - zNear), 1,
		0, 0, -(2 * zFar * zNear) / (zFar - zNear), 0
	};

#if USE_OPENGL
	glUniformMatrix4fv(u_projection3DLoc, 1, GL_FALSE, persp);
	g_frameCost.uniforms++;
#endif
}

void GR_SetupClipMode(const RECT16* rect, float partX, float partY, int enable, int kept)
{
	const bool spans = !(rect->x - activeDispEnv.disp.x > 0 ||
		rect->y - activeDispEnv.disp.y > 0 ||
		rect->w < activeDispEnv.disp.w - 1 ||
		rect->h < activeDispEnv.disp.h - 1);
	// [A] isinterlaced dirty hack for widescreen. With PsyX_SetWideKeep2D an area that spans the display is
	// not cut, so that the 3D reaches the margins, but for its 2D past the display (kept), cut at the area
	const bool scissorOn = enable && (GR_WideKeep2D() ? !spans || kept : activeDispEnv.isinter || !spans);

	GR_SetScissorState(scissorOn);

	if (!scissorOn)
		return;

#if USE_OPENGL
	// the area's rectangle where it falls in the screen's render target, its edges rounded there as every
	// rectangle of VRAM's is (GR_ScreenRect): a scissor worked out from the display's rounded rectangle
	// could fall a pixel short of a polygon's edge at a scale that is not whole
	int x0, y0, w0, h0;
	if (partX == 0.0f && partY == 0.0f)
		GR_ScreenRect(rect->x, rect->y, rect->w, rect->h, &x0, &y0, &w0, &h0);
	else
	{
		// moved with a moved set's packets the part of a pixel further: its edges at the target's
		// pixels nearest
		const ScreenTarget* t = g_screen;
		const int left = (int)lroundf((rect->x + partX - t->x + t->margin) * t->scaleX);
		const int right = (int)lroundf((rect->x + rect->w + partX - t->x + t->margin) * t->scaleX);
		const int top = (int)lroundf((rect->y + partY - t->y + t->rows) * t->scaleY);
		const int bottom = (int)lroundf((rect->y + rect->h + partY - t->y + t->rows) * t->scaleY);
		x0 = left;
		y0 = t->height - bottom;
		w0 = right - left;
		h0 = bottom - top;
	}
	glScissor(x0, y0, w0, h0);
#endif
}

void PsyX_GetPSXWidescreenMappedViewport(struct _RECT16* rect)
{
#if USE_PGXP
	float psxScreenW, psxScreenH;
	float emuScreenAspect;

	emuScreenAspect = (float)(g_windowWidth) / (float)(g_windowHeight);

	psxScreenW = activeDispEnv.disp.w;
	psxScreenH = activeDispEnv.disp.h;

	rect->x = activeDispEnv.screen.x;
	rect->y = activeDispEnv.screen.y;

	rect->w = psxScreenW * emuScreenAspect * PSX_SCREEN_ASPECT; // windowWidth;
	rect->h = psxScreenH; // windowHeight;

	rect->x -= (rect->w - activeDispEnv.disp.w) / 2;

	rect->w += rect->x;
#else
	rect->x = activeDispEnv.screen.x;
	rect->y = activeDispEnv.screen.y;
	rect->w = activeDispEnv.disp.w;
	rect->h = activeDispEnv.disp.h;
#endif
}

void GR_SetShader(const ShaderID shader)
{
	if (g_PreviousShader != shader)
	{
		g_frameCost.states++;
#if USE_OPENGL
		glUseProgram(shader);
#else
#error
#endif

		g_PreviousShader = shader;
	}
}


// How custom textures are filtered (PsyX_SetRGBAFilter)
int g_rgbaFilter = 0;

extern "C" void PsyX_SetRGBAFilter(int mode)
{
	g_rgbaFilter = mode < 0 ? 0 : mode > 2 ? 2 : mode;
}

// The shader GR_SetTexture chose last: GR_SetMeshShade's uniforms are its
static const PSXGPU_Shader* g_curPsxShader = NULL;

void GR_SetTexture(TextureID texture, TexFormat texFormat)
{
	GLint texLoc = 0;
	GLint lutLoc = 0;
	GLint bilinearFilterLoc = 0;
	GLint meshNearLoc = -1;
	GLint ditherLoc = -1;
	static GLint rgbaFilterLoc = -1;
	switch (texFormat)
	{
	case TF_4_BIT:
		GR_SetShader(g_gpu_shader_4.shader);
		g_curPsxShader = &g_gpu_shader_4;
		bilinearFilterLoc = g_gpu_shader_4.bilinearFilterLoc;
		u_projectionLoc = g_gpu_shader_4.projectionLoc;
		meshNearLoc = g_gpu_shader_4.meshNearLoc;
		ditherLoc = g_gpu_shader_4.ditherLoc;
		u_projection3DLoc = g_gpu_shader_4.projection3DLoc;
		texLoc = g_gpu_shader_4.texLoc;
		lutLoc = g_gpu_shader_4.lutLoc;
		u_texelSizeLoc = -1;
		break;
	case TF_8_BIT:
		GR_SetShader(g_gpu_shader_8.shader);
		g_curPsxShader = &g_gpu_shader_8;
		bilinearFilterLoc = g_gpu_shader_8.bilinearFilterLoc;
		u_projectionLoc = g_gpu_shader_8.projectionLoc;
		meshNearLoc = g_gpu_shader_8.meshNearLoc;
		ditherLoc = g_gpu_shader_8.ditherLoc;
		u_projection3DLoc = g_gpu_shader_8.projection3DLoc;
		texLoc = g_gpu_shader_8.texLoc;
		lutLoc = g_gpu_shader_8.lutLoc;
		u_texelSizeLoc = -1;
		break;
	case TF_16_BIT:
		GR_SetShader(g_gpu_shader_16.shader);
		g_curPsxShader = &g_gpu_shader_16;
		bilinearFilterLoc = g_gpu_shader_16.bilinearFilterLoc;
		u_projectionLoc = g_gpu_shader_16.projectionLoc;
		meshNearLoc = g_gpu_shader_16.meshNearLoc;
		ditherLoc = g_gpu_shader_16.ditherLoc;
		u_projection3DLoc = g_gpu_shader_16.projection3DLoc;
		texLoc = g_gpu_shader_16.texLoc;
		lutLoc = g_gpu_shader_16.lutLoc;
		u_texelSizeLoc = -1;
		break;
	case TF_32_BIT_RGBA:
		GR_SetShader(g_gpu_shader_32_rgba.shader);
		g_curPsxShader = &g_gpu_shader_32_rgba;
		bilinearFilterLoc = -1;
		u_projectionLoc = g_gpu_shader_32_rgba.projectionLoc;
		meshNearLoc = g_gpu_shader_32_rgba.meshNearLoc;
		ditherLoc = g_gpu_shader_32_rgba.ditherLoc;
		u_projection3DLoc = g_gpu_shader_32_rgba.projection3DLoc;
		texLoc = g_gpu_shader_32_rgba.texLoc;
		lutLoc = -1;
		u_texelSizeLoc = g_gpu_shader_32_rgba.texelSizeLoc;
		rgbaFilterLoc = glGetUniformLocation(g_gpu_shader_32_rgba.shader, "rgbaFilter");
		break;
	}

	if (g_dbg_texturelessMode) {
		texture = g_whiteTexture;
	}

#if USE_OPENGL
	// the uniforms belong to the shader: they are set also when only the shader has changed
	glUniform1i(texLoc, 0);
	glUniform1i(lutLoc, 1);
	g_frameCost.uniforms += 2;

	if(bilinearFilterLoc != -1)
		glUniform1i(bilinearFilterLoc, g_cfg_bilinearFiltering), g_frameCost.uniforms++;
	if (meshNearLoc != -1)
		glUniform1f(meshNearLoc, g_meshNear), g_frameCost.uniforms++;
	if (ditherLoc != -1)
		glUniform1f(ditherLoc, g_dither ? 1.0f : 0.0f), g_frameCost.uniforms++;
	if (texFormat == TF_32_BIT_RGBA && rgbaFilterLoc != -1)
		glUniform1f(rgbaFilterLoc, (float)g_rgbaFilter), g_frameCost.uniforms++;
#endif

	if (g_lastBoundTexture == texture) {
		return;
	}

	g_frameCost.states++;
#if USE_OPENGL
	glActiveTexture(GL_TEXTURE0);
	glBindTexture(GL_TEXTURE_2D, texture);

	glActiveTexture(GL_TEXTURE1);
	glBindTexture(GL_TEXTURE_2D, g_rgLutTexture);

	glActiveTexture(GL_TEXTURE0);
#endif

	g_lastBoundTexture = texture;
}

void GR_SetOverrideTextureSize(int width, int height)
{
	if(u_texelSizeLoc == -1)
		return;

	// WebGL is fucking around with glUniform2f, so use vector version
	float vec[] = { 1.0f / (float)width, 1.0f / (float)height };
	glUniform2fv(u_texelSizeLoc, 1, vec);
	g_frameCost.uniforms++;
}

void GR_DestroyTexture(TextureID texture)
{
	if (texture == -1)
		return;

#if USE_OPENGL
	glDeleteTextures(1, &texture);
#else
#error
#endif
}

void GR_ClearVRAM(int x, int y, int w, int h, unsigned char r, unsigned char g, unsigned char b)
{
	GR_VRAMWrite(x, y, w, h);

	u_short* dst = vram + x + y * VRAM_WIDTH;

	if (x + w > VRAM_WIDTH)
		w = VRAM_WIDTH - x;

	if (y + h > VRAM_HEIGHT)
		h = VRAM_HEIGHT - y;

	// clear VRAM region with given color
	for (int i = 0; i < h; i++)
	{
		u_short* tmp = dst;

		for (int j = 0; j < w; j++)
			*tmp++ = r | (g << 5) | (b << 11);

		dst += VRAM_WIDTH;
	}
}

// Clears a rectangle of VRAM on the screen, whichever framebuffer is being drawn to: in each display
// area's target, the part of the area it covers; a clear across the area's width or height clears the
// target's room on those sides too (a wide view's margins belong to their display)
void GR_Clear(int x, int y, int w, int h, unsigned char r, unsigned char g, unsigned char b)
{
	g_screenResolved = false;
#if USE_OPENGL
	const GLuint bound = g_boundDrawFramebuffer;

	for (int i = 0; i < SCREEN_TARGETS; i++)
	{
		const ScreenTarget* t = &g_screenTargets[i];
		if (!t->framebuffer)
			continue;

		int x0 = x > t->x ? x : t->x;
		int x1 = x + w < t->x + t->w ? x + w : t->x + t->w;
		int y0 = y > t->y ? y : t->y;
		int y1 = y + h < t->y + t->h ? y + h : t->y + t->h;
		if (x0 >= x1 || y0 >= y1)
			continue;
		if (x <= t->x && x + w >= t->x + t->w)
		{
			x0 -= t->margin;
			x1 += t->margin;
		}
		if (y <= t->y && y + h >= t->y + t->h)
		{
			y0 -= t->rows;
			y1 += t->rows;
		}

		int sx, sy, sw, sh;
		GR_TargetRect(t, x0, y0, x1 - x0, y1 - y0, &sx, &sy, &sw, &sh);
		GR_BindFramebuffer(GL_FRAMEBUFFER, t->framebuffer);
		GR_ClearRect(sx, sy, sw, sh, r / 255.0f, g / 255.0f, b / 255.0f, GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
	}
	GR_BindFramebuffer(GL_FRAMEBUFFER, bound);
#endif
}

void GR_SaveVRAM(const char* outputFileName, int x, int y, int width, int height, int bReadFromFrameBuffer)
{
#if !defined(__EMSCRIPTEN__) && !defined(__ANDROID__)

#if USE_OPENGL

#define FLIP_Y (VRAM_HEIGHT - i - 1)

#endif

	FILE* fp = fopen(outputFileName, "wb");
	if (fp == NULL)
		return;

	unsigned char TGAheader[12] = { 0,0,2,0,0,0,0,0,0,0,0,0 };
	unsigned char header[6];
	header[0] = (width % 256);
	header[1] = (width / 256);
	header[2] = (height % 256);
	header[3] = (height / 256);
	header[4] = 16;
	header[5] = 0;

	fwrite(TGAheader, sizeof(unsigned char), 12, fp);
	fwrite(header, sizeof(unsigned char), 6, fp);

	for (int i = 0; i < VRAM_HEIGHT; i++)
	{
		fwrite(vram + VRAM_WIDTH * FLIP_Y, sizeof(short), VRAM_WIDTH, fp);
	}

	fclose(fp);

#undef FLIP_Y
#endif
}

static unsigned int g_vramCopiesClipped;

extern "C" void PsyX_VRAM_ClippedCount(unsigned int* clipped)
{
	*clipped = g_vramCopiesClipped;
}

// VRAM's texture is kept as the CPU's copy (vram) is written, a rectangle at a time: the rectangles written
// since the last upload (GR_UpdateVRAM) are uploaded, not the whole of it. (It was uploaded whole at each
// change: 4 MB a frame where a game changes a palette each frame, the GL making the CPU wait for the GPU
// to be done with the texture first.) More rectangles than are kept: the whole
#define VRAM_DIRTY_MAX	16
#if defined(RENDERER_OGL) || (OGLES_VERSION == 3)
#define VRAM_ROW_LENGTH	1
#else
#define VRAM_ROW_LENGTH	0
#endif
static RECT16 g_vramDirty[VRAM_DIRTY_MAX];
static int g_vramDirtyCount = 0;
static bool g_vramDirtyAll = true;

// The frames the GPU has stored in VRAM (GR_StoreFrameBuffer) that the CPU's copy does not have yet
#define VRAM_STALE_MAX	8
static RECT16 g_vramStale[VRAM_STALE_MAX];
static int g_vramStaleCount = 0;

static bool GR_VRAMClip(int& x, int& y, int& w, int& h)
{
	if (x < 0) { w += x; x = 0; }
	if (y < 0) { h += y; y = 0; }
	if (x + w > VRAM_WIDTH) w = VRAM_WIDTH - x;
	if (y + h > VRAM_HEIGHT) h = VRAM_HEIGHT - y;
	return w > 0 && h > 0;
}

static inline RECT16 GR_Rect(int x, int y, int w, int h)
{
	RECT16 r;
	r.x = (short)x;
	r.y = (short)y;
	r.w = (short)w;
	r.h = (short)h;
	return r;
}

static inline bool GR_RectsMeet(const RECT16& r, int x, int y, int w, int h)
{
	return x < r.x + r.w && r.x < x + w && y < r.y + r.h && r.y < y + h;
}

static inline bool GR_RectHolds(int x, int y, int w, int h, const RECT16& r)
{
	return x <= r.x && y <= r.y && x + w >= r.x + r.w && y + h >= r.y + r.h;
}

// The CPU's copy written at a rectangle: to be uploaded
static void GR_VRAMWritten(int x, int y, int w, int h)
{
	if (g_vramDirtyAll || !GR_VRAMClip(x, y, w, h))
		return;
	for (int i = 0; i < g_vramDirtyCount; i++)
	{
		if (GR_RectHolds(g_vramDirty[i].x, g_vramDirty[i].y, g_vramDirty[i].w, g_vramDirty[i].h, GR_Rect(x, y, w, h)))
			return;
	}
	if (g_vramDirtyCount == VRAM_DIRTY_MAX)
	{
		g_vramDirtyAll = true;
		g_vramDirtyCount = 0;
		return;
	}
	g_vramDirty[g_vramDirtyCount++] = GR_Rect(x, y, w, h);
}

void GR_CopyRGBAFramebufferToVRAM(u_int* src, int x, int y, int w, int h, int update_vram, int flip_y);

// A stored frame read back into the CPU's copy, and uploaded with the rest
static void GR_VRAMReadBack(const RECT16& r)
{
#if USE_OPENGL && USE_FRAMEBUFFER_BLIT
	const double t = GR_CostNow();
	g_frameCost.readbacks++;

	u_int* pixels = (u_int*)malloc((size_t)r.w * r.h * sizeof(u_int));
	if (!pixels)
		return;
	const GLuint read = g_boundReadFramebuffer;
	GR_BindFramebuffer(GL_READ_FRAMEBUFFER, g_glBlitFramebuffer);
	glReadPixels(r.x, r.y, r.w, r.h, GL_RGBA, GL_UNSIGNED_BYTE, pixels);
	GR_BindFramebuffer(GL_READ_FRAMEBUFFER, read);
	GR_CopyRGBAFramebufferToVRAM(pixels, r.x, r.y, r.w, r.h, 0, 0);
	GR_VRAMWritten(r.x, r.y, r.w, r.h);
	free(pixels);

	g_frameCost.readbackMs += GR_CostNow() - t;
#else
	(void)r;
#endif
}

// A frame stored on the GPU at a rectangle: the CPU's copy behind there until it is read back. One that
// covers a stored frame takes its place
static void GR_VRAMStored(int x, int y, int w, int h)
{
	if (!GR_VRAMClip(x, y, w, h))
		return;
	for (int i = 0; i < g_vramStaleCount;)
	{
		if (GR_RectHolds(x, y, w, h, g_vramStale[i]))
			g_vramStale[i] = g_vramStale[--g_vramStaleCount];
		else
			i++;
	}
	if (g_vramStaleCount == VRAM_STALE_MAX)
	{
		// (not seen: a game shows a few display areas) the oldest read back to make room
		GR_VRAMReadBack(g_vramStale[0]);
		g_vramStale[0] = g_vramStale[--g_vramStaleCount];
	}
	g_vramStale[g_vramStaleCount++] = GR_Rect(x, y, w, h);
}

int GR_VRAMStaleAt(int x, int y, int w, int h)
{
	for (int i = 0; i < g_vramStaleCount; i++)
	{
		if (GR_RectsMeet(g_vramStale[i], x, y, w, h))
			return 1;
	}
	return 0;
}

// The CPU's copy made current within a rectangle: the frames stored there read back
void GR_VRAMFetch(int x, int y, int w, int h)
{
	for (int i = 0; i < g_vramStaleCount;)
	{
		if (GR_RectsMeet(g_vramStale[i], x, y, w, h))
		{
			const RECT16 r = g_vramStale[i];
			g_vramStale[i] = g_vramStale[--g_vramStaleCount];
			GR_VRAMReadBack(r);
		}
		else
			i++;
	}
}

// The CPU's copy about to be written at a rectangle: a stored frame it covers whole is let go, one it covers
// in part is read back first (the rest of it is kept as the frame was)
void GR_VRAMWrite(int x, int y, int w, int h)
{
	g_frameCost.vramWrites++;
	for (int i = 0; i < g_vramStaleCount;)
	{
		if (GR_RectHolds(x, y, w, h, g_vramStale[i]))
			g_vramStale[i] = g_vramStale[--g_vramStaleCount];
		else
			i++;
	}
	GR_VRAMFetch(x, y, w, h);
	GR_VRAMWritten(x, y, w, h);
}

void GR_CopyRGBAFramebufferToVRAM(u_int* src, int x, int y, int w, int h, int update_vram, int flip_y)
{
	// (to be uploaded: what is drawn off screen)
	if (update_vram)
		GR_VRAMWrite(x, y, w, h);
	if (x < 0 || y < 0 || x + w > VRAM_WIDTH || y + h > VRAM_HEIGHT)
		g_vramCopiesClipped++;

	ushort* fb = (ushort*)malloc(w * h * sizeof(ushort));
	uint* data_src = (uint*)src;
	ushort* data_dst = (ushort*)fb;

	for (int i = 0; i < h; i++)
	{
		for (int j = 0; j < w; j++)
		{
			uint c = *data_src++;

			u_char b = ((c >> 3) & 0x1F);
			u_char g = ((c >> 11) & 0x1F);
			u_char r = ((c >> 19) & 0x1F);
			//u_char a = ((c >> 24) & 0x1F);

			int a = r == g == b == 0 ? 0 : 1;

			*data_dst++ = r | (g << 5) | (b << 10) | (a << 15);
		}
	}

	// only the rectangle's part in VRAM: an area past its edges (a drawing area moved by a wide view's
	// margins, say) is not written past the array, over what follows it in memory
	for (int fy = 0; fy < h; fy++)
	{
		const int vy = y + fy;
		if (vy < 0 || vy >= VRAM_HEIGHT)
			continue;

		const int py = flip_y ? (h - fy - 1) : fy;
		const ushort* fb_ptr = fb + py * w;
		ushort* row = (ushort*)vram + VRAM_WIDTH * vy;

		for (int fx = 0; fx < w; fx++)
		{
			const int vx = x + fx;
			if (vx >= 0 && vx < VRAM_WIDTH)
				row[vx] = fb_ptr[fx];
		}
	}

	free(fb);

}

// The CPU's copy of VRAM made whole: the frames the GPU has stored and it has not read back (a GPU dump's
// VRAM, say)
void GR_ReadFramebufferDataToVRAM()
{
	GR_VRAMFetch(0, 0, VRAM_WIDTH, VRAM_HEIGHT);
}

void GR_SetScissorState(int enable)
{
	if (g_PreviousScissorState == enable)
		return;
	g_frameCost.states++;

#if USE_OPENGL
	if (g_PreviousScissorState)
		glDisable(GL_SCISSOR_TEST);
	else
		glEnable(GL_SCISSOR_TEST);
#endif
	g_PreviousScissorState = enable;
}

void GR_SetOffscreenState(const RECT16* offscreenRect, int enable)
{
	if (enable)
	{
		// setup render target viewport
#if USE_PGXP
		GR_Ortho2D(-0.5f, 0.5f, 0.5f, -0.5f, -1.0f, 1.0f);
#else
		GR_Ortho2D(0, offscreenRect->w, offscreenRect->h, 0, -1.0f, 1.0f);
#endif
	}
	else
	{
		// setup default viewport
#if USE_PGXP

		// these constants below are guessed
		const float perspectiveFOV = 0.9265f;
		const float perspectiveZNear = 0.25f;
		const float perspectiveZFar = 1000.0f;

		const float emuScreenAspect = (float)(g_windowWidth) / (float)(g_windowHeight);

		GR_Ortho2D(-0.5f * emuScreenAspect * PSX_SCREEN_ASPECT, 0.5f * emuScreenAspect * PSX_SCREEN_ASPECT, 0.5f, -0.5f, -1.0f, 1.0f);
		GR_Perspective3D(perspectiveFOV, 1.0f, 1.0f / (emuScreenAspect * PSX_SCREEN_ASPECT), perspectiveZNear, perspectiveZFar);
#else
		// the display in the middle of the viewport, a wide view's margins beside, above and below it (GR_BindScreen).
		// Everything a 256th of a pixel right and down: at a scale that is not whole, an edge can fall on the
		// middle of a pixel of the target (228 rows of 3.125 at 712.5), which the GL then draws with the place
		// in the texture at the edge itself, the next texel past the polygon's (a bright row under a sprite)
		// (At a whole scale no edge at a whole pixel of the console's falls there: none.)
		const bool whole = g_screen && g_screen->scaleX == floorf(g_screen->scaleX) && g_screen->scaleY == floorf(g_screen->scaleY);
		const float nudge = whole ? 0.0f : 1.0f / 256.0f;
		const int m = GR_WideMargin();
		const int r = GR_TallMargin();
		GR_Ortho2D(-m - nudge, activeDispEnv.disp.w + m - nudge, activeDispEnv.disp.h + r - nudge, -r - nudge, -1.0f, 1.0f);
#endif
	}

	if (g_PreviousOffscreenState == enable)
		return;

	g_PreviousOffscreenState = enable;
	g_frameCost.states++;

#if USE_OPENGL
	if (enable)
	{
		// set storage size first
		if (g_PreviousOffscreen.w != offscreenRect->w ||
			g_PreviousOffscreen.h != offscreenRect->h)
		{
			glBindTexture(GL_TEXTURE_2D, g_offscreenRTTexture);
			glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, offscreenRect->w, offscreenRect->h, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
			GR_PoisonTexture2D(offscreenRect->w, offscreenRect->h, GL_RGBA, 4);
			glBindTexture(GL_TEXTURE_2D, 0);
		}

		g_PreviousOffscreen = *offscreenRect;

		GR_SetViewPort(0, 0, offscreenRect->w, offscreenRect->h);
		GR_BindFramebuffer(GL_FRAMEBUFFER, g_glOffscreenFramebuffer);

		// clear it out
		glClearColor(0.5f, 0.5f, 0.5f, 0.0f);
		glClear(GL_COLOR_BUFFER_BIT);
	}
	else
	{
#if USE_OFFSCREEN_BLIT
		// before drawing set source and target
		{
			GR_BindFramebuffer(GL_FRAMEBUFFER, g_glVRAMFramebuffer);

			// rebind texture
			glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, g_vramTexture, 0);

			// setup draw and read framebuffers
			GR_BindFramebuffer(GL_READ_FRAMEBUFFER, g_glOffscreenFramebuffer);					// source is backbuffer
			GR_BindFramebuffer(GL_DRAW_FRAMEBUFFER, g_glVRAMFramebuffer);

			glBlitFramebuffer(0, 0, g_PreviousOffscreen.w, g_PreviousOffscreen.h, 
								g_PreviousOffscreen.x, g_PreviousOffscreen.y + g_PreviousOffscreen.h, g_PreviousOffscreen.x + g_PreviousOffscreen.w, g_PreviousOffscreen.y,
								GL_COLOR_BUFFER_BIT, GL_NEAREST);

			// done, unbind
			GR_BindFramebuffer(GL_READ_FRAMEBUFFER, 0);
			GR_BindFramebuffer(GL_DRAW_FRAMEBUFFER, 0);
		}
#endif
		
		GR_BindScreen();
		// copy rendering results to VRAM texture
		{
			// reat the texture
			const double t = GR_CostNow();
#if USE_PBO
			glBindTexture(GL_TEXTURE_2D, g_offscreenRTTexture);
			//glGetTexImage(GL_TEXTURE_2D, 0, GL_RGBA, GL_UNSIGNED_BYTE, data);
			PBO_Download(&g_glOffscreenPBO);
			glBindTexture(GL_TEXTURE_2D, g_lastBoundTexture);
#else
			// read through the framebuffer the texture is drawn in (OpenGL ES has no glGetTexImage)
			g_frameCost.readbacks++;
			const GLuint read = g_boundReadFramebuffer;
			GR_BindFramebuffer(GL_READ_FRAMEBUFFER, g_glOffscreenFramebuffer);
			glReadPixels(0, 0, g_PreviousOffscreen.w, g_PreviousOffscreen.h, GL_RGBA, GL_UNSIGNED_BYTE, g_glOffscreenPBO.pixels);
			GR_BindFramebuffer(GL_READ_FRAMEBUFFER, read);
#endif

			// Don't forcely update VRAM
			GR_CopyRGBAFramebufferToVRAM((u_int*)g_glOffscreenPBO.pixels, 
				g_PreviousOffscreen.x, g_PreviousOffscreen.y, g_PreviousOffscreen.w, g_PreviousOffscreen.h, 
				1, 1);
			g_frameCost.readbackMs += GR_CostNow() - t;
		}

	}
#endif
}

// The frame drawn at a display area stored at its place in VRAM: on the GPU, in g_fbTexture (VRAM's size),
// downscaled from the screen's render target, as the console's frame buffer holds it. The CPU's copy and
// VRAM's texture have it only once it is read back (GR_VRAMFetch), which a game's reading VRAM there, its
// writing there in part, or a texture or palette drawn from there makes happen: not at each frame, which
// made the CPU wait for the GPU to finish the frame, each frame
void GR_StoreFrameBuffer(int x, int y, int w, int h)
{
#if USE_OPENGL
	g_PreviousFramebuffer.x = x;
	g_PreviousFramebuffer.y = y;
	g_PreviousFramebuffer.w = w;
	g_PreviousFramebuffer.h = h;

#if USE_FRAMEBUFFER_BLIT
	// setup draw and read framebuffers
	int sx, sy, sw, sh;
	GR_ScreenRect(x, y, w, h, &sx, &sy, &sw, &sh);

	// (a multisampled screen's resolved copy: a blit from many samples cannot scale)
	GR_ResolveScreen(sx, sy, sw, sh);
	GR_BindFramebuffer(GL_READ_FRAMEBUFFER, g_screenSamples > 1 ? g_glScreenResolveFramebuffer : g_glScreenFramebuffer);	// source is the screen
	GR_BindFramebuffer(GL_DRAW_FRAMEBUFFER, g_glBlitFramebuffer);

	// the screen's top row at the area's first: the rows read back in VRAM's order
	glBlitFramebuffer(sx, sy, sx + sw, sy + sh, x, y + h, x + w, y, GL_COLOR_BUFFER_BIT, GL_LINEAR);

	// done, unbind
	GR_BindFramebuffer(GL_READ_FRAMEBUFFER, 0);
	GR_BindFramebuffer(GL_DRAW_FRAMEBUFFER, 0);

	// after drawing
	GR_BindFramebuffer(GL_FRAMEBUFFER, g_glScreenFramebuffer);

	GR_VRAMStored(x, y, w, h);
#endif
#endif
}

void GR_CopyVRAM(unsigned short* src, int x, int y, int w, int h, int dst_x, int dst_y)
{
	int stride = w;

	if (!src)
	{
		// from VRAM itself (MoveImage): what the GPU stored there first
		GR_VRAMFetch(x, y, w, h);

		src = vram;
		stride = VRAM_WIDTH;
	}

	src += x + y * stride;

	GR_VRAMWrite(dst_x, dst_y, w, h);
	unsigned short* dst = vram + dst_x + dst_y * VRAM_WIDTH;

	for (int i = 0; i < h; i++) {
		SDL_memcpy(dst, src, w * sizeof(short));
		dst += VRAM_WIDTH;
		src += stride;
	}
}

void GR_ReadVRAM(unsigned short* dst, int x, int y, int dst_w, int dst_h)
{
	GR_VRAMFetch(x, y, dst_w, dst_h);

	unsigned short* src = vram + x + VRAM_WIDTH * y;

	for (int i = 0; i < dst_h; i++) {
		SDL_memcpy(dst, src, dst_w * sizeof(short));
		dst += dst_w;
		src += VRAM_WIDTH;
	}
}

void GR_UpdateVRAM()
{
	if (!g_vramDirtyAll && !g_vramDirtyCount)
		return;

	const double t = GR_CostNow();

#if USE_OPENGL
	glBindTexture(GL_TEXTURE_2D, g_vramTexture);

	if (g_vramDirtyAll)
	{
		GR_FarWritten(0, 0, VRAM_WIDTH, VRAM_HEIGHT);
		g_frameCost.vramUploads++;
		glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, VRAM_WIDTH, VRAM_HEIGHT, VRAM_FORMAT, GL_UNSIGNED_BYTE, vram);
	}
	else
	{
		for (int i = 0; i < g_vramDirtyCount; i++)
		{
			const RECT16& r = g_vramDirty[i];
			GR_FarWritten(r.x, r.y, r.w, r.h);
			g_frameCost.vramRects++;
			g_frameCost.vramBytes += (unsigned int)(r.w * r.h * sizeof(u_short));
#if VRAM_ROW_LENGTH
			glPixelStorei(GL_UNPACK_ROW_LENGTH, VRAM_WIDTH);
			glTexSubImage2D(GL_TEXTURE_2D, 0, r.x, r.y, r.w, r.h, VRAM_FORMAT, GL_UNSIGNED_BYTE, vram + r.x + r.y * VRAM_WIDTH);
			glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
#else
			// whole rows, where the GL cannot skip along one (OpenGL ES 2)
			glTexSubImage2D(GL_TEXTURE_2D, 0, 0, r.y, VRAM_WIDTH, r.h, VRAM_FORMAT, GL_UNSIGNED_BYTE, vram + r.y * VRAM_WIDTH);
#endif
		}
	}

	glBindTexture(GL_TEXTURE_2D, g_lastBoundTexture == (TextureID)-1 ? 0 : g_lastBoundTexture);
#endif
	g_vramDirtyAll = false;
	g_vramDirtyCount = 0;
	g_frameCost.vramMs += GR_CostNow() - t;
}

// The meshes' averaged copies (GR_FarFind; PsyX_render.h): mipmaps of each averaged polygon's rectangle of
// the texture (a tile of the ground's, mostly 32 or 64 texels a side, up to the page's 256), copied once,
// through its palette, into a layer of an array texture of FAR_SIZE texels a side (a rectangle of 32 has
// each texel twice each way; one of 20, each 3 or 4 times; one of 128, the mean of four), and each level of
// the layer's mipmaps made the mean of four of the level before, on the CPU from its copy of VRAM, and
// uploaded (drawn into on the GPU, an M1's GL waited 0.2 ms each for the frames drawn from the texture; made
// so, 0.03 ms): the GPU samples those (GR_FarParameters), a few fetches from a small texture a pixel at
// any distance. A texel's colour is times the share of the texels under it the console draws, and the share
// is its alpha (premultiplied), so that undrawn texels have no part in the colour. GL_RGBA8, the one format
// every GL (and WebGL 2) stores, filters and uploads alike: a share under 1/510 (a texel drawn of more than
// 510 under a texel of level 5 or 6, the farthest ground's) is rounded to none, and a small share's colour,
// divided by it, to fewer steps. A layer is made again when VRAM's words it was made from change
// (GR_UpdateVRAM: the sea's palette, at every step of the game's), before it is next drawn.
// A layer made is kept on the CPU (g_farShadow, its levels as uploaded), and the copies' texture is a ring
// of FAR_TEXTURES of them, one drawn from at a time: the layers made are uploaded only into a texture
// the GPU is done drawing from (by a fence put after the draws from it, GL 3.2's and ES 3.0's), every
// layer made since it was last drawn from, and the frames are then drawn from it. A write into a texture
// that frames still to be drawn read is the GL's to keep apart from them, and an Adreno 740's driver
// (OpenGL ES 3.2 V@0676.53) lost the first such write of a batch now and then, a
// layer's first level, with no error: the layer's texels as they were (none drawn, as made: tiles of the
// far sea the background's colour), read back from the texture so. With all the textures still drawn
// from, the one drawn from longest ago is waited for; with one, the GPU is waited for (no copy is
// uploaded into a texture the GPU is still to read), as glFinish before each batch was, which had it
// lose none
#define FAR_SIZE		64
#define FAR_LEVELS		7		// 64 texels a side to 1
#define FAR_LAYERS_MOST	1024	// 22 MB a texture: 64 by 64 by 4 bytes, a third more for the levels
#define FAR_TEXTURES	3		// the ring's, 66 MB of the GPU's (fewer where it has no room), and the CPU's
								// 22 MB of the layers made
#define FAR_LAYER_BYTES	((64 * 64 + 32 * 32 + 16 * 16 + 8 * 8 + 4 * 4 + 2 * 2 + 1) * 4)	// its levels
#define FAR_HASH		4096	// the slots of the table from a rectangle to its layer: four for each layer
#define FAR_KEPT		16		// frames a layer drawn is not given to another rectangle: frames between draw a
								// scene kept from up to a game's step before (8 at 240 a second)

struct FarLayer
{
	unsigned long long	key;	// the page, the palette and the rectangle; 0 a free layer
	unsigned int		frame;	// the last drawn
	bool				valid;	// made from VRAM as it is
	bool				pending;	// to be made at the next GR_FarPrepare
	int					tpage, clut;
	int					x0, y0, x1, y1;	// the texels drawn (inclusive), in the page
	int					ox, oy, sx, sy;	// the copy's: its first texel and its texels each way (up to 256)
	unsigned int		sum;	// of the words of VRAM it was made from: its texels' and its palette's
	unsigned int		version;	// when it was last made (g_farVersion then); 0 never
};

static FarLayer* g_farLayer;
static int g_farLayers;			// 0: not available (OpenGL ES 2; a GL without array textures)
static int g_farHash[FAR_HASH];	// a layer plus 1; 0 empty; -1 a layer given to another rectangle
static int g_farHashGone;
static int g_farPending[FAR_LAYERS_MOST];
static int g_farPendingCount;
static int g_farClock;			// where the search for a layer to give to a new tile goes on from
static unsigned int g_farFrame = FAR_KEPT + 1;
static unsigned int g_farFound, g_farMissed, g_farMade;	// since the start (PsyX_Mesh_FarCounts)
#define FAR_UPLOAD_CHECKS	8	// batches of uploads checked for the GL's errors after the texture is made
static int g_farUploadChecks;
static unsigned int g_farUploadErrors;	// since the start (PsyX_Mesh_FarStorage)

#if FAR_AVAILABLE
static TextureID g_farTextures[FAR_TEXTURES];
static int g_farTextureCount;
static int g_farCurrent;			// the texture drawn from, bound at unit 2
static unsigned int g_farUpTo[FAR_TEXTURES];	// each texture's layers: as made up to this version
static unsigned int g_farVersion;	// the last layer made's
static unsigned char* g_farShadow;	// each layer's levels as uploaded, FAR_LAYER_BYTES a layer
static unsigned int g_farSwitches, g_farWaits;	// since the start (PsyX_Mesh_FarRing)

// The fences (GL 3.2's, ES 3.0's; PsyCross's glad loads OpenGL 3.1's functions, so the window's GL is
// asked for them): after the last draws from each texture of the ring. Without them (a GL 3.0 or 3.1
// context), the ring is taken in turn
#if defined(USE_GLAD)
#ifndef GL_SYNC_GPU_COMMANDS_COMPLETE
#define GL_SYNC_GPU_COMMANDS_COMPLETE	0x9117
#define GL_SYNC_FLUSH_COMMANDS_BIT		0x00000001
#define GL_ALREADY_SIGNALED				0x911A
#define GL_TIMEOUT_EXPIRED				0x911B
#define GL_CONDITION_SATISFIED			0x911C
#define GL_WAIT_FAILED					0x911D
#endif
typedef GLsync (APIENTRYP FarFenceSyncProc)(GLenum condition, GLbitfield flags);
typedef GLenum (APIENTRYP FarClientWaitSyncProc)(GLsync sync, GLbitfield flags, GLuint64 timeout);
typedef void (APIENTRYP FarDeleteSyncProc)(GLsync sync);
#else
typedef decltype(&glFenceSync) FarFenceSyncProc;
typedef decltype(&glClientWaitSync) FarClientWaitSyncProc;
typedef decltype(&glDeleteSync) FarDeleteSyncProc;
#endif
static FarFenceSyncProc g_farFenceSync;
static FarClientWaitSyncProc g_farClientWaitSync;
static FarDeleteSyncProc g_farDeleteSync;
static GLsync g_farFence[FAR_TEXTURES];

static void GR_FarLoadFences()
{
#if defined(USE_GLAD)
	g_farFenceSync = (FarFenceSyncProc)SDL_GL_GetProcAddress("glFenceSync");
	g_farClientWaitSync = (FarClientWaitSyncProc)SDL_GL_GetProcAddress("glClientWaitSync");
	g_farDeleteSync = (FarDeleteSyncProc)SDL_GL_GetProcAddress("glDeleteSync");
	GLint major = 0, minor = 0;
	glGetIntegerv(GL_MAJOR_VERSION, &major);
	glGetIntegerv(GL_MINOR_VERSION, &minor);
	if (major * 10 + minor < 32 && !SDL_GL_ExtensionSupported("GL_ARB_sync"))
		g_farFenceSync = NULL;
#else
	g_farFenceSync = glFenceSync;
	g_farClientWaitSync = glClientWaitSync;
	g_farDeleteSync = glDeleteSync;
#endif
	if (!g_farFenceSync || !g_farClientWaitSync || !g_farDeleteSync)
		g_farFenceSync = NULL;
}
static unsigned short* g_farTexels;	// a copy's levels, made on the CPU from its copy of VRAM at 16 bits a channel
static unsigned char* g_farConverted;	// a level as uploaded, 8 bits a channel, each the nearest

// A level of n texels a side as the texture has it: 8 bits the nearest (a 16-bit value made of 8 bits,
// 257 times them, gives them back)
static const void* GR_FarLevelData(const unsigned short* level, int n)
{
	for (int i = 0; i < n * n * 4; i++)
		g_farConverted[i] = (unsigned char)((level[i] + 128u) / 257u);
	return g_farConverted;
}

#ifndef GL_TEXTURE_MAX_ANISOTROPY
#define GL_TEXTURE_MAX_ANISOTROPY		0x84FE
#define GL_MAX_TEXTURE_MAX_ANISOTROPY	0x84FF
#endif
#endif

#if FAR_AVAILABLE
// The copies' texture, bound, given storage for every level of the layers, and whether the GL took it.
// OpenGL ES 3.0 has glTexStorage3D, every level at once: some drivers of ES refuse glTexImage3D's level
// of an array texture with more layers than their largest 3D texture's side at that level (SwiftShader's,
// Android's emulator's: 8192 >> 4 is under 1024 layers, so levels 4 to 6, the farthest ground's, were
// never made): an incomplete texture, black on one GL, on another whatever its memory held (the likely
// static an Android handheld showed where the ground is farthest). OpenGL 3.3 has no glTexStorage3D
// (4.2's): each level, as before
static bool GR_FarStorage(int layers)
{
	while (glGetError() != GL_NO_ERROR)
		;
#if defined(RENDERER_OGLES)
	glTexStorage3D(GL_TEXTURE_2D_ARRAY, FAR_LEVELS, GL_RGBA8, FAR_SIZE, FAR_SIZE, layers);
#else
	for (int level = 0; level < FAR_LEVELS; level++)
		glTexImage3D(GL_TEXTURE_2D_ARRAY, level, GL_RGBA8, FAR_SIZE >> level, FAR_SIZE >> level, layers, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
#endif
	const GLenum error = glGetError();
	if (error != GL_NO_ERROR)
		eprintwarn("the meshes' averaged copies: %d layers refused (GL error 0x%x)\n", layers, error);
	return error == GL_NO_ERROR;
}

// Every level of every layer of the bound texture made 0, nothing drawn: a GL gives new
// storage whatever its memory held (a desktop's driver mostly zeros it, a phone's may not), and a copy
// drawn before it is made, or a level a driver mishandles, is then nothing drawn, not static
static void GR_FarFill(int layers, int poison);

static void GR_FarZero(int layers)
{
	// poisoned first (PsyX_SetPoison): a level or layer the zeros miss shows
	if (g_poison)
		GR_FarFill(layers, 1);
	GR_FarFill(layers, 0);
}

static void GR_FarFill(int layers, int poison)
{
	const int most = 16;	// layers of the first level a call
	const size_t room = (size_t)FAR_SIZE * FAR_SIZE * most;	// texels
	void* zeros = poison ? GR_PoisonBytes(room * 4) : calloc(room, 4);
	if (!zeros)
		return;
	while (glGetError() != GL_NO_ERROR)
		;
	for (int l = 0, n = FAR_SIZE; l < FAR_LEVELS; l++, n >>= 1)
	{
		const int step = (int)(room / ((size_t)n * n));
		for (int z = 0; z < layers; z += step)
			glTexSubImage3D(GL_TEXTURE_2D_ARRAY, l, 0, 0, z, n, n, step < layers - z ? step : layers - z, GL_RGBA, GL_UNSIGNED_BYTE, zeros);
	}
	free(zeros);
	const GLenum error = glGetError();
	if (error != GL_NO_ERROR)
		eprintwarn("the meshes' averaged copies: clearing them refused (GL error 0x%x)\n", error);
}

static int g_farFiltered = -1;	// g_meshFilter when GR_FarParameters last gave the ring its sampling

// The bound texture's sampling: every level, clamped. With the meshes' textures filtered
// (PsyX_Mesh_SetFilter), trilinear, and as many texels along the pixel's longer side as the GL takes (16
// at most), where it has it. Without, each level's nearest texel, the two levels about the pixel's size
// blended (no line across the ground where one level gives way to the next), and one texel along the
// pixel: the copies' texels square, as the console's are, only as many as fit the pixel (anisotropy with
// the nearest texel is each GL's own to give or not)
static void GR_FarParameters()
{
	static int anisotropic = -1;
	static GLfloat most = 1.0f;
	if (anisotropic < 0)
	{
		anisotropic = SDL_GL_ExtensionSupported("GL_EXT_texture_filter_anisotropic") || SDL_GL_ExtensionSupported("GL_ARB_texture_filter_anisotropic");
		if (anisotropic)
		{
			glGetFloatv(GL_MAX_TEXTURE_MAX_ANISOTROPY, &most);
			most = most > 16.0f ? 16.0f : most < 1.0f ? 1.0f : most;
		}
	}

	glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_BASE_LEVEL, 0);
	glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MAX_LEVEL, FAR_LEVELS - 1);
	glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
	glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
	glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MAG_FILTER, g_meshFilter ? GL_LINEAR : GL_NEAREST);
	glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MIN_FILTER, g_meshFilter ? GL_LINEAR_MIPMAP_LINEAR : GL_NEAREST_MIPMAP_LINEAR);
	if (anisotropic)
		glTexParameterf(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MAX_ANISOTROPY, g_meshFilter ? most : 1.0f);
}

#endif

static void GR_FarInitialise()
{
#if FAR_AVAILABLE
	GLint layers = 0;
	glGetIntegerv(GL_MAX_ARRAY_TEXTURE_LAYERS, &layers);
	if (layers < 64)
		return;
	layers = layers < FAR_LAYERS_MOST ? layers : FAR_LAYERS_MOST;

	// as many layers as the GL gives storage for, halved until it does (64 at least), or none: each
	// polygon then drawn with the console's texel, as it is where no copy is free
	glActiveTexture(GL_TEXTURE2);
	glGenTextures(1, &g_farTextures[0]);
	glBindTexture(GL_TEXTURE_2D_ARRAY, g_farTextures[0]);
	while (layers >= 64 && !GR_FarStorage(layers))
		layers /= 2;
	if (layers < 64)
	{
		eprintwarn("the meshes' averaged copies: no storage, averaged polygons drawn with the nearest texel\n");
		glActiveTexture(GL_TEXTURE0);
		GR_DestroyTexture(g_farTextures[0]);
		g_farTextures[0] = 0;
		return;
	}
	g_farUploadChecks = FAR_UPLOAD_CHECKS;
	GR_FarParameters();
	GR_FarZero(layers);
	g_farTextureCount = 1;
	// the rest of the ring with as many layers, as many as the GL gives storage for
	while (g_farTextureCount < FAR_TEXTURES)
	{
		TextureID& t = g_farTextures[g_farTextureCount];
		glGenTextures(1, &t);
		glBindTexture(GL_TEXTURE_2D_ARRAY, t);
		if (!GR_FarStorage(layers))
		{
			GR_DestroyTexture(t);
			t = 0;
			break;
		}
		GR_FarParameters();
		GR_FarZero(layers);
		g_farTextureCount++;
	}
	g_farCurrent = 0;
	g_farFiltered = g_meshFilter;
	glBindTexture(GL_TEXTURE_2D_ARRAY, g_farTextures[0]);
	glActiveTexture(GL_TEXTURE0);
	for (int i = 0; i < FAR_TEXTURES; i++)
	{
		g_farUpTo[i] = 0;
		g_farFence[i] = NULL;
	}
	g_farVersion = 0;
	GR_FarLoadFences();
	// the layers' table; a copy's levels: 64 by 64 and the rest, four 16-bit channels a texel; a level
	// as uploaded; and every layer's levels as uploaded
	g_farLayer = (FarLayer*)calloc(layers, sizeof(FarLayer));
	g_farTexels = (unsigned short*)malloc(FAR_SIZE * FAR_SIZE * 4 * sizeof(unsigned short) * 2);
	g_farConverted = (unsigned char*)malloc(FAR_SIZE * FAR_SIZE * 4);
	g_farShadow = (unsigned char*)malloc((size_t)layers * FAR_LAYER_BYTES);
	g_farLayers = layers;
	if (!g_farLayer || !g_farTexels || !g_farConverted || !g_farShadow)
	{
		GR_FarShutdown();
		return;
	}
	eprintinfo("the meshes' averaged copies: %d layers, %d textures%s\n", g_farLayers, g_farTextureCount,
		g_farFenceSync ? "" : " (no fences: taken in turn)");
#endif
}

static void GR_FarShutdown()
{
#if FAR_AVAILABLE
	if (!g_farLayers)
		return;
	// (the fences are forgotten, not deleted: a lost context's are gone with it, and a GLsync names
	// memory the new one never had; the context's end ends them otherwise)
	for (int i = 0; i < g_farTextureCount; i++)
	{
		GR_DestroyTexture(g_farTextures[i]);
		g_farTextures[i] = 0;
		g_farFence[i] = NULL;
	}
	g_farTextureCount = 0;
	free(g_farShadow);
	g_farShadow = NULL;
	free(g_farTexels);
	g_farTexels = NULL;
	free(g_farConverted);
	g_farConverted = NULL;
	free(g_farLayer);
	g_farLayer = NULL;
	g_farLayers = 0;
	// the table and the pending list are of those layers: a texture made again (a context lost) may
	// have fewer
	memset(g_farHash, 0, sizeof(g_farHash));
	g_farHashGone = 0;
	g_farPendingCount = 0;
	g_farClock = 0;
#endif
}

static void GR_FarFrame()
{
	g_farFrame++;
}

int GR_FarAvailable(void)
{
	return g_farLayers > 0;
}

static unsigned int GR_FarHashOf(unsigned long long key)
{
	key ^= key >> 33;
	key *= 0xFF51AFD7ED558CCDULL;
	key ^= key >> 33;
	return (unsigned int)key & (FAR_HASH - 1);
}

// The slot of the table holding the key's layer, or -1
static int GR_FarSlot(unsigned long long key)
{
	for (unsigned int i = GR_FarHashOf(key), n = 0; n < FAR_HASH; i = (i + 1) & (FAR_HASH - 1), n++)
	{
		const int v = g_farHash[i];
		if (v == 0)
			return -1;
		if (v > 0 && g_farLayer[v - 1].key == key)
			return (int)i;
	}
	return -1;
}

static void GR_FarHashAdd(unsigned long long key, int layer)
{
	if (g_farHashGone > FAR_HASH / 4)
	{
		// the slots of layers given to other tiles: the table made again without them
		memset(g_farHash, 0, sizeof(g_farHash));
		g_farHashGone = 0;
		for (int l = 0; l < g_farLayers; l++)
		{
			if (g_farLayer[l].key && l != layer)
				GR_FarHashAdd(g_farLayer[l].key, l);
		}
	}
	unsigned int i = GR_FarHashOf(key);
	while (g_farHash[i] > 0)
		i = (i + 1) & (FAR_HASH - 1);
	if (g_farHash[i] < 0)
		g_farHashGone--;
	g_farHash[i] = layer + 1;
}

static void GR_FarPend(int layer)
{
	if (g_farLayer[layer].pending)
		return;
	g_farLayer[layer].pending = true;
	g_farPending[g_farPendingCount++] = layer;
}

int GR_FarFind(int tpage, int clut, const unsigned char drawn[4], int* size)
{
	if (!g_farLayers)
		return 0;

	// the rectangle drawn (a polygon's, or a picture's part of the page: PsyX_Mesh_Rect), up to the page's
	// 256 texels each way, copied whole into the layer's FAR_SIZE: a texel of a smaller one is two or more
	// of the layer's, or one or the next as their ratio has it; of a larger one, the mean of those under it.
	// One a texel short of a power of two (16 or more) that way, as a quarter of a ground's faces are (63
	// or 31 of a tile's 64 or 32 texels), with the texel past it, within the page: a power of two's texels
	// are each a whole number of the layer's, or the mean of a whole number, so that each level's texel is
	// the console's texels it covers and no part of the next (unfiltered, each level's nearest texel is the
	// console's texel, as nearer, where the two meet)
	unsigned char rect[4] = { drawn[0], drawn[1], drawn[2], drawn[3] };
	for (int k = 0; k < 2; k++)
	{
		const int n = rect[k + 2] - rect[k] + 1;
		if (n >= 15 && !(n & (n + 1)) && rect[k + 2] < 255)
			rect[k + 2]++;
	}
	const int nx = rect[2] - rect[0] + 1, ny = rect[3] - rect[1] + 1;
	if (nx < 1 || ny < 1)
		return 0;
	const int tile[2] = { rect[0], rect[1] }, span[2] = { nx, ny };

	const int page = tpage & 0x19F;	// the page and the texels' format
	const unsigned long long key = 1ULL | (unsigned long long)page << 1 | (unsigned long long)(clut & 0xFFFF) << 10 |
		(unsigned long long)rect[0] << 26 | (unsigned long long)rect[1] << 34 | (unsigned long long)rect[2] << 42 |
		(unsigned long long)rect[3] << 50;
	*size = (nx - 1) | (ny - 1) << 8;

	const int slot = GR_FarSlot(key);
	int layer;
	if (slot >= 0)
		layer = g_farHash[slot] - 1;
	else
	{
		// a layer free, or one not drawn for FAR_KEPT frames, given to this rectangle
		layer = -1;
		for (int n = 0; n < g_farLayers; n++)
		{
			const int l = g_farClock;
			g_farClock = (g_farClock + 1) % g_farLayers;
			if (!g_farLayer[l].key || g_farLayer[l].frame + FAR_KEPT < g_farFrame)
			{
				layer = l;
				break;
			}
		}
		if (layer < 0)
		{
			g_farMissed++;
			return 0;
		}
		FarLayer& f = g_farLayer[layer];
		if (f.key)
		{
			const int old = GR_FarSlot(f.key);
			if (old >= 0)
			{
				g_farHash[old] = -1;
				g_farHashGone++;
			}
		}
		f.key = key;
		f.valid = false;
		f.tpage = tpage;
		f.clut = clut;
		f.x0 = rect[0];
		f.y0 = rect[1];
		f.x1 = rect[2];
		f.y1 = rect[3];
		f.ox = tile[0];
		f.oy = tile[1];
		f.sx = span[0];
		f.sy = span[1];
		GR_FarHashAdd(key, layer);
	}

	FarLayer& f = g_farLayer[layer];
	f.frame = g_farFrame;
	if (!f.valid)
		GR_FarPend(layer);
	g_farFound++;
	return layer + 1;
}

// The words of the CPU's copy of VRAM a layer is made from: its rectangle's rows and its palette
static unsigned int GR_FarSum(const FarLayer& f)
{
	const int format = (f.tpage >> 7) & 3;
	const int shift = format == 0 ? 2 : format == 1 ? 1 : 0;
	const int px = (f.tpage & 15) * 64, py = ((f.tpage >> 4) & 1) * 256;
	unsigned int sum = 2166136261u;
	for (int v = f.y0; v <= f.y1; v++)
	{
		const unsigned short* row = vram + ((py + v) & (VRAM_HEIGHT - 1)) * VRAM_WIDTH;
		for (int x = px + (f.x0 >> shift); x <= px + (f.x1 >> shift); x++)
			sum = (sum ^ row[x & (VRAM_WIDTH - 1)]) * 16777619u;
	}
	if (format < 2)
	{
		const unsigned short* clut = vram + ((f.clut >> 6) & 511) * VRAM_WIDTH;
		const int cx = (f.clut & 63) * 16, entries = format == 0 ? 16 : 256;
		for (int i = 0; i < entries; i++)
			sum = (sum ^ clut[(cx + i) & (VRAM_WIDTH - 1)]) * 16777619u;
	}
	return sum;
}

// VRAM written at a rectangle (of its words): the layers whose texels or palette are there, and whose
// words there have changed (a game may write a palette again as it was), made again
static void GR_FarWritten(int x, int y, int w, int h)
{
	for (int l = 0; l < g_farLayers; l++)
	{
		FarLayer& f = g_farLayer[l];
		if (!f.key || !f.valid)
			continue;
		const int format = (f.tpage >> 7) & 3;
		const int shift = format == 0 ? 2 : format == 1 ? 1 : 0;
		const int px = (f.tpage & 15) * 64, py = ((f.tpage >> 4) & 1) * 256;
		const int tx0 = px + (f.ox >> shift), tx1 = px + ((f.ox + f.sx - 1) >> shift);
		const int ty0 = py + f.oy, ty1 = py + f.oy + f.sy - 1;
		bool meets = x <= tx1 && x + w > tx0 && y <= ty1 && y + h > ty0;
		if (!meets && format < 2)
		{
			const int cx = (f.clut & 63) * 16, cy = (f.clut >> 6) & 511, entries = format == 0 ? 16 : 256;
			meets = x < cx + entries && x + w > cx && y <= cy && y + h > cy;
		}
		if (!meets || GR_FarSum(f) == f.sum)
			continue;
		f.valid = false;
		// one drawn lately made again at once: frames between draw it from scenes kept
		if (f.frame + FAR_KEPT >= g_farFrame)
			GR_FarPend(l);
	}
}

// A copy's level 0 (FAR_SIZE square) from the CPU's copy of VRAM: each texel the rectangle's texels under it
// (one, where the rectangle is FAR_SIZE or fewer that way; the mean of two to four, where it is more),
// through its palette, its colour times whether the console draws it (not all zero), and that; then each
// level the mean of four of the one before. The CPU's copy is VRAM as the GPU's texture has it, or newer
// where the game has written and the upload is still to come (then the copy is made again, the same)
static void GR_FarMake(const FarLayer& f, unsigned short* texels)
{
	const int format = (f.tpage >> 7) & 3;
	const int px = (f.tpage & 15) * 64, py = ((f.tpage >> 4) & 1) * 256;
	const int cx = (f.clut & 63) * 16, cy = (f.clut >> 6) & 511;
	const unsigned short* clut = vram + cy * VRAM_WIDTH;
	// each of the layer's texels' first texel of the rectangle and how many, across and down
	int across[FAR_SIZE], acrossN[FAR_SIZE], down[FAR_SIZE], downN[FAR_SIZE];
	for (int i = 0; i < FAR_SIZE; i++)
	{
		for (int k = 0; k < 2; k++)
		{
			const int o = k ? f.oy : f.ox, span = k ? f.sy : f.sx, lo = k ? f.y0 : f.x0, hi = k ? f.y1 : f.x1;
			int first, n;
			if (span <= FAR_SIZE)
			{
				first = o + (2 * i + 1) * span / (2 * FAR_SIZE);
				n = 1;
			}
			else
			{
				first = o + i * span / FAR_SIZE;
				n = o + (i + 1) * span / FAR_SIZE - first;
			}
			first = first < lo ? lo : first > hi ? hi : first;
			n = first + n - 1 > hi ? hi - first + 1 : n;
			(k ? down : across)[i] = first;
			(k ? downN : acrossN)[i] = n < 1 ? 1 : n;
		}
	}
	for (int y = 0; y < FAR_SIZE; y++)
	{
		unsigned short* out = texels + y * FAR_SIZE * 4;
		for (int x = 0; x < FAR_SIZE; x++, out += 4)
		{
			unsigned int sum[3] = { 0, 0, 0 }, drawn = 0;
			for (int v = down[y]; v < down[y] + downN[y]; v++)
			{
				const unsigned short* row = vram + ((py + v) & (VRAM_HEIGHT - 1)) * VRAM_WIDTH;
				for (int u = across[x]; u < across[x] + acrossN[x]; u++)
				{
					unsigned short c;
					if (format == 0)
						c = clut[(cx + ((row[(px + (u >> 2)) & (VRAM_WIDTH - 1)] >> ((u & 3) * 4)) & 15)) & (VRAM_WIDTH - 1)];
					else if (format == 1)
						c = clut[(cx + ((row[(px + (u >> 1)) & (VRAM_WIDTH - 1)] >> ((u & 1) * 8)) & 255)) & (VRAM_WIDTH - 1)];
					else
						c = row[(px + u) & (VRAM_WIDTH - 1)];
					if (!c)
						continue;
					// as the colours' table (GR_InitRG8LUT) has them: five bits each, eight in the
					// texture (257 times, in sixteen bits)
					sum[0] += ((c & 31) << 3) * 257;
					sum[1] += (((c >> 5) & 31) << 3) * 257;
					sum[2] += (((c >> 10) & 31) << 3) * 257;
					drawn++;
				}
			}
			const unsigned int all = (unsigned int)(acrossN[x] * downN[y]);
			for (int k = 0; k < 3; k++)
				out[k] = (unsigned short)((sum[k] + all / 2) / all);
			out[3] = (unsigned short)((drawn * 65535u + all / 2) / all);
		}
	}
}

#if FAR_AVAILABLE
// The texture of the ring to upload into next: of those after the one drawn from, in turn, the first the
// GPU is done drawing from (its fence passed, or none drawn from yet); with every one still drawn from,
// the one drawn from longest ago, waited for. The one drawn from until now is fenced first: with one
// texture, it is the one waited for
static int GR_FarNextTexture()
{
	const int count = g_farTextureCount;
	if (!g_farFenceSync)
		return (g_farCurrent + 1) % count;
	if (g_farFence[g_farCurrent])
		g_farDeleteSync(g_farFence[g_farCurrent]);
	g_farFence[g_farCurrent] = g_farFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
	for (int k = 1; k <= count; k++)
	{
		const int t = (g_farCurrent + k) % count;
		if (!g_farFence[t])
			return t;
		const GLenum done = g_farClientWaitSync(g_farFence[t], 0, 0);
		if (done == GL_ALREADY_SIGNALED || done == GL_CONDITION_SATISFIED)
		{
			g_farDeleteSync(g_farFence[t]);
			g_farFence[t] = NULL;
			return t;
		}
	}
	const int t = (g_farCurrent + 1) % count;
	g_farWaits++;
#ifdef __EMSCRIPTEN__
	// (WebGL 2 waits for nothing: a browser's GL keeps a texture's writes apart from the frames still to
	// be drawn from it itself)
	const GLenum done = GL_ALREADY_SIGNALED;
#else
	// flushed, so that the GPU gets to it; a second at most, which a GPU that does not get there in a
	// second has passed anyway
	const GLenum done = g_farClientWaitSync(g_farFence[t], GL_SYNC_FLUSH_COMMANDS_BIT, 1000000000ull);
#endif
	if (done != GL_ALREADY_SIGNALED && done != GL_CONDITION_SATISFIED)
		eprintwarn("the meshes' averaged copies: a texture of the ring not done with (0x%x)\n", done);
	g_farDeleteSync(g_farFence[t]);
	g_farFence[t] = NULL;
	return t;
}
#endif

void GR_FarPrepare(void)
{
#if FAR_AVAILABLE
	if (!g_farLayers)
		return;

	// the ring's sampling as the meshes' filtering is now (a setting changed since)
	if (g_farFiltered != g_meshFilter)
	{
		glActiveTexture(GL_TEXTURE2);
		for (int i = 0; i < g_farTextureCount; i++)
		{
			glBindTexture(GL_TEXTURE_2D_ARRAY, g_farTextures[i]);
			GR_FarParameters();
		}
		glBindTexture(GL_TEXTURE_2D_ARRAY, g_farTextures[g_farCurrent]);
		glActiveTexture(GL_TEXTURE0);
		g_farFiltered = g_meshFilter;
	}

	// the layers found since the last table drawn, made on the CPU from its copy of VRAM, each level
	// kept as uploaded
	for (int i = 0; i < g_farPendingCount; i++)
	{
		const int layer = g_farPending[i];
		unsigned char* kept = g_farShadow + (size_t)layer * FAR_LAYER_BYTES;
		unsigned short* level = g_farTexels;
		GR_FarMake(g_farLayer[layer], level);
		g_farLayer[layer].sum = GR_FarSum(g_farLayer[layer]);
		for (int l = 0, n = FAR_SIZE; l < FAR_LEVELS; l++, n >>= 1)
		{
			memcpy(kept, GR_FarLevelData(level, n), (size_t)n * n * 4);
			kept += n * n * 4;
			if (n == 1)
				break;
			// the next level, after this one in the buffer (the first goes to its second half)
			unsigned short* next = level == g_farTexels ? g_farTexels + FAR_SIZE * FAR_SIZE * 4 : level + n * n * 4;
			const int m = n >> 1;
			for (int y = 0; y < m; y++)
			{
				for (int x = 0; x < m; x++)
				{
					const unsigned short* a = level + ((2 * y) * n + 2 * x) * 4;
					const unsigned short* b = a + n * 4;
					unsigned short* o = next + (y * m + x) * 4;
					for (int k = 0; k < 4; k++)
						o[k] = (unsigned short)(((unsigned int)a[k] + a[4 + k] + b[k] + b[4 + k] + 2) >> 2);
				}
			}
			level = next;
		}
		g_farLayer[layer].valid = true;
		g_farLayer[layer].pending = false;
		g_farLayer[layer].version = ++g_farVersion;
	}
	g_farMade += g_farPendingCount;
	g_frameCost.farCopies += g_farPendingCount;
	g_farPendingCount = 0;
	if (g_farUpTo[g_farCurrent] == g_farVersion)
		return;

	// the table drawn from a texture of the ring the GPU is done with, given every layer made since it
	// was last drawn from: uploaded as VRAM's rectangles are (no drawing to the texture, which a GL may
	// make wait for the frames still drawn from it)
	const int t = GR_FarNextTexture();
	g_farSwitches++;
	glActiveTexture(GL_TEXTURE2);
	glBindTexture(GL_TEXTURE_2D_ARRAY, g_farTextures[t]);
	if (g_farUploadChecks > 0)
		while (glGetError() != GL_NO_ERROR)
			;
	for (int layer = 0; layer < g_farLayers; layer++)
	{
		if (g_farLayer[layer].version <= g_farUpTo[t])
			continue;
		const unsigned char* kept = g_farShadow + (size_t)layer * FAR_LAYER_BYTES;
		for (int l = 0, n = FAR_SIZE; l < FAR_LEVELS; l++, n >>= 1)
		{
			glTexSubImage3D(GL_TEXTURE_2D_ARRAY, l, 0, 0, layer, n, n, 1, GL_RGBA, GL_UNSIGNED_BYTE, kept);
			kept += n * n * 4;
		}
	}
	g_farUpTo[t] = g_farVersion;
	g_farCurrent = t;
	// the uploads of the first batches after the textures are made checked, and an error said: not every
	// batch, as glGetError waits for the driver's own thread on some GLs (Android's)
	if (g_farUploadChecks > 0)
	{
		g_farUploadChecks--;
		const GLenum error = glGetError();
		if (error != GL_NO_ERROR)
		{
			g_farUploadErrors++;
			eprintwarn("the meshes' averaged copies: an upload refused (GL error 0x%x)\n", error);
		}
	}
	glActiveTexture(GL_TEXTURE0);
#endif
}

extern "C" int PsyX_Mesh_FarRing(unsigned int* switches, unsigned int* waits)
{
#if FAR_AVAILABLE
	if (switches)
		*switches = g_farSwitches;
	if (waits)
		*waits = g_farWaits;
	return g_farLayers ? g_farTextureCount : 0;
#else
	if (switches)
		*switches = 0;
	if (waits)
		*waits = 0;
	return 0;
#endif
}

extern "C" void PsyX_Mesh_FarCheck(unsigned int* checked, unsigned int* differ)
{
	unsigned int n = 0, bad = 0;
#if FAR_AVAILABLE
	if (g_farLayers)
	{
		// each level of each layer each texture holds as it was made (made no later than the texture was
		// last given the layers made), read back through a framebuffer of its own
		GLuint fb = 0;
		GLint read = 0;
		glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &read);
		glGenFramebuffers(1, &fb);
		glBindFramebuffer(GL_READ_FRAMEBUFFER, fb);
		unsigned char* got = (unsigned char*)malloc(FAR_SIZE * FAR_SIZE * 4);
		for (int t = 0; got && t < g_farTextureCount; t++)
		{
			for (int layer = 0; layer < g_farLayers; layer++)
			{
				const FarLayer& f = g_farLayer[layer];
				if (!f.version || f.version > g_farUpTo[t])
					continue;
				const unsigned char* kept = g_farShadow + (size_t)layer * FAR_LAYER_BYTES;
				char levels[FAR_LEVELS * 24 + 1];
				int said = 0;
				levels[0] = 0;
				for (int l = 0, m = FAR_SIZE; l < FAR_LEVELS; l++, m >>= 1)
				{
					glFramebufferTextureLayer(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, g_farTextures[t], l, layer);
					if (glCheckFramebufferStatus(GL_READ_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE)
						memset(got, 0xFF, (size_t)m * m * 4);
					else
						glReadPixels(0, 0, m, m, GL_RGBA, GL_UNSIGNED_BYTE, got);
					// the texels not as uploaded, and of those the ones read back none (all four bytes 0)
					int differ = 0, none = 0;
					for (int i = 0; i < m * m; i++)
					{
						if (memcmp(got + i * 4, kept + i * 4, 4))
						{
							differ++;
							none += !(got[i * 4] | got[i * 4 + 1] | got[i * 4 + 2] | got[i * 4 + 3]);
						}
					}
					if (differ)
						said += snprintf(levels + said, sizeof(levels) - said, " %d (%d of %d, %d none)", l, differ, m * m, none);
					kept += m * m * 4;
				}
				n++;
				if (said)
				{
					bad++;
					eprintwarn("the meshes' averaged copies: texture %d, layer %d not as uploaded at levels%s\n", t, layer, levels);
				}
			}
		}
		free(got);
		glFramebufferTextureLayer(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, 0, 0, 0);
		glBindFramebuffer(GL_READ_FRAMEBUFFER, read);
		glDeleteFramebuffers(1, &fb);
		eprintinfo("the meshes' averaged copies: %u read back from the GPU, %u not as uploaded\n", n, bad);
	}
#endif
	if (checked)
		*checked = n;
	if (differ)
		*differ = bad;
}

extern "C" int PsyX_Mesh_FarStorage(unsigned int* uploadErrors)
{
	if (uploadErrors)
		*uploadErrors = g_farUploadErrors;
	return g_farLayers;
}

extern "C" void PsyX_Mesh_FarCounts(unsigned int* found, unsigned int* missed, unsigned int* made)
{
	if (found)
		*found = g_farFound;
	if (missed)
		*missed = g_farMissed;
	if (made)
		*made = g_farMade;
}

// Frame times (PsyX_FrameTimes_Enable): a ring of timer queries, one begun at each scene's start and
// ended before its swap (GR_FrameTimeEnd), read back once the GL has the result. OpenGL ES 3 has them
// where the driver has GL_EXT_disjoint_timer_query (its queries are the core's, by the extension's
// target), whose results are dropped when the GPU's clock was disturbed meanwhile (GL_GPU_DISJOINT_EXT)
#if defined(RENDERER_OGL) || (OGLES_VERSION == 3)
#define FRAME_QUERIES_BUILT 1
#ifndef GL_TIME_ELAPSED
#define GL_TIME_ELAPSED 0x88BF
#endif
#ifndef GL_GPU_DISJOINT_EXT
#define GL_GPU_DISJOINT_EXT 0x8FBB
#endif
#define FRAME_QUERIES 8
static GLuint g_frameQueries[FRAME_QUERIES];
static int g_frameQueryFirst;	// the oldest pending
static int g_frameQueryPending;	// ended, not read
static int g_frameQueryOpen;	// begun, not ended
#else
#define FRAME_QUERIES_BUILT 0
#endif
static int g_frameTimesOn;

extern "C" int PsyX_FrameTimes_Enable(int on)
{
#if FRAME_QUERIES_BUILT
#if defined(RENDERER_OGLES)
	if (on && !SDL_GL_ExtensionSupported("GL_EXT_disjoint_timer_query"))
		return 0;
#endif
	if (on && !g_frameQueries[0])
		glGenQueries(FRAME_QUERIES, g_frameQueries);
	g_frameTimesOn = on;
	return 1;
#else
	(void)on;
	return 0;
#endif
}

// The queries of a context lost (0): forgotten, with those pending; made again in the new one (1)
static void GR_FrameTimesContext(int made)
{
#if FRAME_QUERIES_BUILT
	if (!made)
	{
		glDeleteQueries(FRAME_QUERIES, g_frameQueries);
		memset(g_frameQueries, 0, sizeof(g_frameQueries));
		g_frameQueryFirst = g_frameQueryPending = g_frameQueryOpen = 0;
	}
	else if (g_frameTimesOn)
		glGenQueries(FRAME_QUERIES, g_frameQueries);
#else
	(void)made;
#endif
}

static void GR_FrameTimeBegin()
{
#if FRAME_QUERIES_BUILT
	if (!g_frameTimesOn || g_frameQueryOpen || g_frameQueryPending == FRAME_QUERIES)
		return;
	glBeginQuery(GL_TIME_ELAPSED, g_frameQueries[(g_frameQueryFirst + g_frameQueryPending) % FRAME_QUERIES]);
	g_frameQueryOpen = 1;
#endif
}

void GR_FrameTimeEnd()
{
#if FRAME_QUERIES_BUILT
	if (!g_frameQueryOpen)
		return;
	glEndQuery(GL_TIME_ELAPSED);
	g_frameQueryOpen = 0;
	g_frameQueryPending++;
#endif
}

extern "C" int PsyX_FrameTimes_Gpu(double* ms)
{
#if FRAME_QUERIES_BUILT
	if (!g_frameQueryPending)
		return 0;

	const GLuint query = g_frameQueries[g_frameQueryFirst];
	GLuint available = 0;
	glGetQueryObjectuiv(query, GL_QUERY_RESULT_AVAILABLE, &available);
	// all in flight: the oldest is waited for, so that timing goes on
	if (!available && g_frameQueryPending < FRAME_QUERIES)
		return 0;

	GLuint ns = 0;
	glGetQueryObjectuiv(query, GL_QUERY_RESULT, &ns);
	g_frameQueryFirst = (g_frameQueryFirst + 1) % FRAME_QUERIES;
	g_frameQueryPending--;
#if defined(RENDERER_OGLES)
	GLint disjoint = 0;
	glGetIntegerv(GL_GPU_DISJOINT_EXT, &disjoint);
	if (disjoint)
		return 0;
#endif
	*ms = ns / 1e6;
	return 1;
#else
	(void)ms;
	return 0;
#endif
}

#if defined(_WIN32) && (defined(_M_IX86) || defined(_M_X64))
// The processor's time-stamp counter's ticks a second, which QueryThreadCycleTime counts the thread's time
// in: measured once against the performance counter, over 2 ms
static double ThreadCycleRate(void)
{
	static double rate;
	if (rate)
		return rate;
	LARGE_INTEGER frequency, start, now;
	QueryPerformanceFrequency(&frequency);
	QueryPerformanceCounter(&start);
	const unsigned long long tscStart = __rdtsc();
	do
		QueryPerformanceCounter(&now);
	while ((now.QuadPart - start.QuadPart) * 500 < frequency.QuadPart);
	const unsigned long long tsc = __rdtsc();
	rate = (double)(tsc - tscStart) * (double)frequency.QuadPart / (double)(now.QuadPart - start.QuadPart);
	return rate;
}
#endif

extern "C" double PsyX_ThreadSeconds(void)
{
#if defined(_WIN32)
#if defined(_M_IX86) || defined(_M_X64)
	// the thread's cycles, counted at the time-stamp counter's rate; GetThreadTimes counts in the system
	// clock's 15.6 ms, which a frame's few milliseconds read as 0 or 15.6
	ULONG64 cycles;
	if (QueryThreadCycleTime(GetCurrentThread(), &cycles))
		return (double)cycles / ThreadCycleRate();
#endif
	FILETIME created, exited, kernel, user;
	if (!GetThreadTimes(GetCurrentThread(), &created, &exited, &kernel, &user))
		return 0;
	return ((((unsigned long long)kernel.dwHighDateTime << 32) | kernel.dwLowDateTime) +
		(((unsigned long long)user.dwHighDateTime << 32) | user.dwLowDateTime)) / 1e7;
#elif defined(CLOCK_THREAD_CPUTIME_ID) && !defined(__EMSCRIPTEN__)
	struct timespec t;
	if (clock_gettime(CLOCK_THREAD_CPUTIME_ID, &t) != 0)
		return 0;
	return t.tv_sec + t.tv_nsec / 1e9;
#else
	return 0;
#endif
}

void GR_SwapWindow()
{
	const double t = GR_CostNow();
#if defined(RENDERER_OGL) || defined(RENDERER_OGLES)
	// the window's framebuffer bound for the swap: the frame ends with another one bound (VRAM's, the frame
	// buffer stored back into it), and macOS's GL shows nothing of a swap made so
	const GLuint framebuffer = g_boundDrawFramebuffer;
	GR_BindFramebuffer(GL_FRAMEBUFFER, 0);

	// the game's overlay over the frame, at the window's resolution (g_cfg_overlay)
	if (g_cfg_overlay)
		g_cfg_overlay();

	SDL_GL_SwapWindow(g_window);

	GR_BindFramebuffer(GL_FRAMEBUFFER, framebuffer);
#endif

	//glFinish();

	// the scene's cost complete
	g_frameCost.swapMs += GR_CostNow() - t;
	g_frameCostLast = g_frameCost;
	memset(&g_frameCost, 0, sizeof(g_frameCost));
}

// The depth test is PGXP's, whose vertices have depths. Without it every polygon of the console's is
// drawn at one depth, which the test passes, and only a mesh's vertices (PsyX_Mesh_*) have their own,
// for the GL to clip them at the near plane: tested, a mesh failed wherever a polygon of the console's
// had been drawn since the depths were last cleared (a game that never clears its picture: for good),
// and wherever a nearer mesh had. What is drawn later covers what was drawn before, meshes too
#if USE_PGXP
#define DEPTH_TESTED(enable) ((enable) && g_cfg_pgxpZBuffer)
#else
#define DEPTH_TESTED(enable) 0
#endif

void GR_EnableDepth(int enable)
{
	if (g_PreviousDepthMode == enable)
		return;

	g_PreviousDepthMode = enable;

#if USE_OPENGL
	if (DEPTH_TESTED(enable))
		glEnable(GL_DEPTH_TEST);
	else
		glDisable(GL_DEPTH_TEST);
#endif
}

// The meshes' depth (PsyX_Mesh_Depth): a split of depth-tested meshes is drawn with the test, written
// too or not; everything else without, as before, neither tested nor written. The depths are the
// fragments' own (GPU_MESH_DEPTH), nearer the smaller
static int g_PreviousMeshDepth = 0;

int GR_MeshDepthAvailable(void)
{
	return MESH_DEPTH_AVAILABLE;
}

void GR_SetMeshDepth(int mode)
{
	if (g_PreviousMeshDepth == mode)
		return;
	g_PreviousMeshDepth = mode;
	g_frameCost.states++;

#if USE_OPENGL && !USE_PGXP
	if (mode)
	{
		glEnable(GL_DEPTH_TEST);
		glDepthFunc(GL_LEQUAL);
		glDepthMask(mode == 1 ? GL_TRUE : GL_FALSE);
	}
	else
	{
		glDisable(GL_DEPTH_TEST);
		glDepthMask(GL_TRUE);
	}
#endif
}

// Meshes shaded per pixel (PsyX_Mesh_Normals, PsyX_Mesh_Fog): the light and the fog of the polygons
// drawn next, for the shader GR_SetTexture has chosen (a vertex says whether it is lit or in the fog)
int GR_MeshShadingAvailable(void)
{
	return MESH_SHADING_AVAILABLE;
}

void GR_SetMeshShade(const void* shade)
{
#if USE_OPENGL && MESH_SHADING_AVAILABLE
	const MeshShade* s = (const MeshShade*)shade;
	const PSXGPU_Shader* sh = g_curPsxShader;

	if (!s || !sh)
		return;
	g_frameCost.uniforms += 5;
	// by rows here, by columns there
	if (sh->meshLightLoc != -1)
		glUniformMatrix3fv(sh->meshLightLoc, 1, GL_TRUE, s->light);
	if (sh->meshLightColourLoc != -1)
		glUniformMatrix3fv(sh->meshLightColourLoc, 1, GL_TRUE, s->colour);
	if (sh->meshBackLoc != -1)
		glUniform3fv(sh->meshBackLoc, 1, s->back);
	if (sh->meshFogLoc != -1)
		glUniform4f(sh->meshFogLoc, s->fogStart, s->fog ? 1.0f / (s->fogEnd - s->fogStart) : 0.0f, s->fogEase, s->fog == 2 ? 1.0f : 0.0f);
	if (sh->meshFogColourLoc != -1)
		glUniform3fv(sh->meshFogColourLoc, 1, s->fogColour);
#endif
}

// 2D primitives' sharp textures (PsyX_SetSharp2D): whether there are any; and how the split drawn next
// is blended and whether the screen's scale, across and down, is far enough from whole for them (a
// 20th), for the shader GR_SetTexture has chosen (GPU_SHARP_SAMPLE)
int GR_Sharp2DAvailable(void)
{
	return SHARP_2D_AVAILABLE;
}

void GR_SetBlendKind(BlendMode blendMode)
{
#if USE_OPENGL
	const PSXGPU_Shader* sh = g_curPsxShader;

	if (!sh || sh->blendKindLoc == -1)
		return;
	g_frameCost.uniforms += sh->sharpAxesLoc != -1 ? 2 : 1;
	glUniform1f(sh->blendKindLoc, blendMode == BM_NONE ? 0.0f : blendMode == BM_COVERAGE ? 1.0f : blendMode == BM_AVERAGE ? 2.0f : 3.0f);
	if (sh->sharpAxesLoc != -1)
	{
		const float sx = g_screen ? g_screen->scaleX : 1.0f, sy = g_screen ? g_screen->scaleY : 1.0f;
		glUniform2f(sh->sharpAxesLoc, fabsf(sx - floorf(sx + 0.5f)) >= 0.05f ? 1.0f : 0.0f, fabsf(sy - floorf(sy + 0.5f)) >= 0.05f ? 1.0f : 0.0f);
	}
#endif
}

// The depths cleared to the farthest, over the whole target: before a table's first depth-tested mesh
void GR_ClearMeshDepth(void)
{
#if USE_OPENGL && !USE_PGXP
	if (g_PreviousScissorState)
		glDisable(GL_SCISSOR_TEST);
	if (g_PreviousMeshDepth == 2)
		glDepthMask(GL_TRUE);
	glClear(GL_DEPTH_BUFFER_BIT);
	if (g_PreviousMeshDepth == 2)
		glDepthMask(GL_FALSE);
	if (g_PreviousScissorState)
		glEnable(GL_SCISSOR_TEST);
#endif
}

void GR_SetStencilMode(int drawPrim)
{
	if (g_PreviousStencilMode == drawPrim)
		return;
	g_frameCost.states++;

	g_PreviousStencilMode = drawPrim;

#if USE_OPENGL
	if (drawPrim)
	{
		glStencilFunc(GL_ALWAYS, 1, 0x10);
		glStencilOp(GL_REPLACE, GL_REPLACE, GL_REPLACE);
	}
	else
	{
		glStencilFunc(GL_NOTEQUAL, 1, 0xFF);
		glStencilOp(GL_REPLACE, GL_KEEP, GL_KEEP);
	}
#endif
}

void GR_SetBlendMode(BlendMode blendMode)
{
	if (g_PreviousBlendMode == blendMode)
		return;
	g_frameCost.states++;

#if USE_OPENGL
	if (blendMode == BM_NONE)
	{
		if (g_PreviousBlendMode != BM_NONE)
		{
			glBlendColor(1.f, 1.f, 1.f, 1.f);
			glDisable(GL_BLEND);
		}

		g_PreviousBlendMode = blendMode;
		GR_EnableDepth(1);
		return;
	}
	else
	{
		if(g_PreviousBlendMode == BM_NONE)
		{
			glBlendColor(0.25f, 0.25f, 0.25f, 0.5f);
			glEnable(GL_BLEND);
		}

		g_PreviousBlendMode = blendMode;
		GR_EnableDepth(0);
	}

	glBlendEquationSeparate(blendMode == BM_SUBTRACT ? GL_FUNC_REVERSE_SUBTRACT : GL_FUNC_ADD, GL_FUNC_ADD);
	switch (blendMode) {
	case BM_AVERAGE:
		glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
		break;
	case BM_ADD:
	case BM_SUBTRACT:
		glBlendFunc(GL_ONE, GL_ONE);
		break;
	case BM_ADD_QUATER_SOURCE:
		glBlendFunc(GL_CONSTANT_ALPHA, GL_ONE); 
		break;
	case BM_COVERAGE:
		// the fragment's share of the pixel; the target's alpha as an opaque pixel's
		glBlendFuncSeparate(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
		break;
	}
#endif

	g_PreviousBlendMode = blendMode;
}

void GR_SetPolygonOffset(float ofs)
{
#if USE_OPENGL
	if (ofs == 0.0f)
	{
		glDisable(GL_POLYGON_OFFSET_FILL);
	}
	else
	{
		glEnable(GL_POLYGON_OFFSET_FILL);
		glPolygonOffset(0.0f, ofs);
	}
#endif
}

void GR_SetViewPort(int x, int y, int width, int height)
{
#if USE_OPENGL
	glViewport(x, y, width, height);
#endif
}

void GR_SetWireframe(int enable)
{
#if defined(RENDERER_OGL)
	glPolygonMode(GL_FRONT_AND_BACK, enable ? GL_LINE : GL_FILL);
#endif
}

void GR_BindVertexBuffer()
{
#if USE_OPENGL
	glBindVertexArray(g_glVertexArray[g_curVertexBuffer]);

	// the array buffer is not part of the vertex array's state: the attributes and the data that follows go to this one's
	glBindBuffer(GL_ARRAY_BUFFER, g_glVertexBuffer[g_curVertexBuffer]);

	glEnableVertexAttribArray(a_position);
	glEnableVertexAttribArray(a_texcoord);
	glEnableVertexAttribArray(a_color);
	glEnableVertexAttribArray(a_extra);
	glEnableVertexAttribArray(a_rect);
	glEnableVertexAttribArray(a_normal);
	glEnableVertexAttribArray(a_far);

#if USE_PGXP
	glVertexAttribPointer(a_position, 4, GL_FLOAT, GL_FALSE, sizeof(GrVertex), (const void*)offsetof(GrVertex, x));
	glVertexAttribPointer(a_zw, 4, GL_FLOAT, GL_FALSE, sizeof(GrVertex), (const void*)offsetof(GrVertex, z));

	glEnableVertexAttribArray(a_zw);
#else
#if USE_SUBPIXEL_VERTICES
	glVertexAttribPointer(a_position, 4, GL_FLOAT, GL_FALSE, sizeof(GrVertex), (const void*)offsetof(GrVertex, x));
	glVertexAttribPointer(a_zw, 2, GL_FLOAT, GL_FALSE, sizeof(GrVertex), (const void*)offsetof(GrVertex, w));	// w, depth
	glEnableVertexAttribArray(a_zw);
#else
	glVertexAttribPointer(a_position, 4, GL_SHORT, GL_FALSE, sizeof(GrVertex), (const void*)offsetof(GrVertex, x));
#endif
#endif
	glVertexAttribPointer(a_texcoord, 4, GL_UNSIGNED_BYTE, GL_FALSE, sizeof(GrVertex), (const void*)offsetof(GrVertex, u));
	glVertexAttribPointer(a_color, 4, GL_UNSIGNED_BYTE, GL_TRUE, sizeof(GrVertex), (const void*)offsetof(GrVertex, r));
	glVertexAttribPointer(a_extra, 4, GL_BYTE, GL_FALSE, sizeof(GrVertex), (const void*)offsetof(GrVertex, tcx));
	glVertexAttribPointer(a_rect, 4, GL_UNSIGNED_BYTE, GL_FALSE, sizeof(GrVertex), (const void*)offsetof(GrVertex, fu0));
	glVertexAttribPointer(a_normal, 4, GL_SHORT, GL_FALSE, sizeof(GrVertex), (const void*)offsetof(GrVertex, nx));
	glVertexAttribPointer(a_far, 2, GL_UNSIGNED_SHORT, GL_FALSE, sizeof(GrVertex), (const void*)offsetof(GrVertex, farLayer));

	g_curVertexBuffer++;
	g_curVertexBuffer &= 1;
#else
#error
#endif
}

void GR_UpdateVertexBuffer(const GrVertex* vertices, int num_vertices)
{
	if (num_vertices >= MAX_VERTEX_BUFFER_SIZE)
	{
		eprinterr("MAX_VERTEX_BUFFER_SIZE reached, expect rendering errors\n");
		num_vertices = MAX_VERTEX_BUFFER_SIZE;
	}

	//assert(num_vertices <= MAX_VERTEX_BUFFER_SIZE);
	g_frameCost.tables++;
	g_frameCost.vertices += num_vertices;
	GR_BindVertexBuffer();

#if USE_OPENGL
	// fresh storage of these vertices' size, given them in the same call: the GL keeps the old for the
	// draws not yet done, rather than waiting for them (a frame draws a few tables into the two buffers,
	// the GPU still drawing the last). The buffer's whole room given up and its start written after
	// (glBufferData of 3.4 MB, then glBufferSubData) cost a fresh 3.4 MB a table: on Windows' Mesa ten
	// times the upload of the vertices alone (0.52 ms against 0.05 for 24,000)
	glBufferData(GL_ARRAY_BUFFER, num_vertices * sizeof(GrVertex), vertices, GL_STREAM_DRAW);
#else
#error
#endif
}

void GR_DrawTriangles(int start_vertex, int triangles)
{
	g_frameCost.draws++;
	g_screenResolved = false;
#if USE_OPENGL
	glDrawArrays(GL_TRIANGLES, start_vertex, triangles * 3);
#else
#error
#endif
}

void GR_PushDebugLabel(const char* label)
{
#if USE_OPENGL && !defined(__EMSCRIPTEN__) && defined(GL_DEBUG_SOURCE_APPLICATION)
	if (!glPushDebugGroup)
		return;
	glPushDebugGroup(GL_DEBUG_SOURCE_APPLICATION, 0x8000, strlen(label), label);
#endif
}

void GR_PopDebugLabel()
{
#if USE_OPENGL && !defined(__EMSCRIPTEN__) && defined(GL_DEBUG_SOURCE_APPLICATION)
	if (!glPopDebugGroup)
		return;
	glPopDebugGroup();
#endif
}

// The GL context lost and made again (Android's, after the application was in the background, when the
// device did not keep it; SDL_RENDER_DEVICE_RESET): every object of the old one is gone with it. Their
// names are forgotten (deleted as a shutdown deletes them, before anything is made: the new context,
// which never made them, ignores them), every one made again, VRAM uploaded again from the CPU's copy
// (the frames the GPU stored in it and the CPU did not fetch are gone: the game draws its next frame
// anew), the custom textures made again, and the host told before and
// after (PsyX_SetContextHook) to do the same with its own
static void (*g_contextHook)(int made) = NULL;
static unsigned int g_contextsMade = 0;

extern "C" void PsyX_SetContextHook(void (*hook)(int made))
{
	g_contextHook = hook;
}

extern "C" unsigned int PsyX_ContextsMade(void)
{
	return g_contextsMade;
}

static void GR_FrameTimesContext(int made);

void GR_ContextRestore()
{
	eprintwarn("the GL context was made again: its objects made again\n");

	// the host's own first: nothing new is made before every old name is forgotten
	if (g_contextHook)
		g_contextHook(0);

	GR_Shutdown();
	for (int i = 0; i < SCREEN_TARGETS; i++)
		GR_DeleteScreenTarget(&g_screenTargets[i]);
	g_screen = NULL;
	g_glScreenFramebuffer = 0;
	g_screenTexture = 0;
	g_glScreenResolveFramebuffer = 0;
	for (int i = 0; i < SCENE_BASES; i++)
	{
		if (g_sceneBases[i].texture)
			GR_DestroyTexture(g_sceneBases[i].texture);
		if (g_sceneBases[i].framebuffer)
			GR_DeleteFramebuffer(&g_sceneBases[i].framebuffer);
		memset(&g_sceneBases[i], 0, sizeof(g_sceneBases[i]));
	}
	glDeleteVertexArrays(1, &g_glScreenVertexArray);
	glDeleteBuffers(1, &g_glScreenVertexBuffer);
	g_glScreenVertexArray = g_glScreenVertexBuffer = 0;
	// the programs, which the new context would refuse to delete: forgotten
	g_screenShader = 0;
	memset(&g_gpu_shader_4, 0, sizeof(PSXGPU_Shader));
	memset(&g_gpu_shader_8, 0, sizeof(PSXGPU_Shader));
	memset(&g_gpu_shader_16, 0, sizeof(PSXGPU_Shader));
	memset(&g_gpu_shader_32_rgba, 0, sizeof(PSXGPU_Shader));
	GR_FrameTimesContext(0);

	// what PsyCross takes as bound and set: nothing
	g_whiteTexture = g_fbTexture = g_offscreenRTTexture = (TextureID)-1;
	g_vramTexture = g_rgLutTexture = 0;
	g_lastBoundTexture = (TextureID)-1;
	g_PreviousShader = (ShaderID)-1;
	g_curPsxShader = NULL;
	g_PreviousBlendMode = BM_NONE;
	g_PreviousDepthMode = 0;
	g_PreviousStencilMode = 0;
	g_PreviousScissorState = 0;
	g_PreviousOffscreenState = 0;
	g_PreviousMeshDepth = 0;
	g_boundDrawFramebuffer = g_boundReadFramebuffer = 0;
	g_screenResolved = false;
	g_vramStaleCount = 0;
	while (glGetError() != GL_NO_ERROR)
		;

#ifdef USE_GLAD
	// the functions, which a GL may give again for a new context
	gladLoadGL();
#endif
	GR_CreateDeviceObjects();
	g_vramDirtyAll = true;
	GR_FrameTimesContext(1);
	GR_UpdateSwapIntervalState(g_swapIntervalSet);
	g_contextsMade++;

	if (g_contextHook)
		g_contextHook(1);
}

// For tests: the GL context deleted and another made for the window, as a device that loses it makes
// one, and every object made again in it (GR_ContextRestore)
extern "C" int PsyX_LoseContext(void)
{
#if defined(RENDERER_OGL) || defined(RENDERER_OGLES)
	SDL_GLContext old = SDL_GL_GetCurrentContext();
	if (!g_window || !old)
		return 0;
	SDL_GL_MakeCurrent(g_window, NULL);
	SDL_GL_DeleteContext(old);
	SDL_GLContext made = SDL_GL_CreateContext(g_window);
	if (!made || SDL_GL_MakeCurrent(g_window, made) != 0)
	{
		eprinterr("the GL context could not be made again: %s\n", SDL_GetError());
		return 0;
	}
	GR_ContextRestore();
	return 1;
#else
	return 0;
#endif
}
