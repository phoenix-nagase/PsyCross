#ifndef EMULATOR_PUBLIC_H
#define EMULATOR_PUBLIC_H

#define CONTROLLER_MAP_FLAG_AXIS		0x4000
#define CONTROLLER_MAP_FLAG_INVERSE		0x8000

typedef struct
{
	int id;

	int kc_square, kc_circle, kc_triangle, kc_cross;

	int kc_l1, kc_l2, kc_l3;
	int kc_r1, kc_r2, kc_r3;

	int kc_start, kc_select;

	int kc_dpad_left, kc_dpad_right, kc_dpad_up, kc_dpad_down;
} PsyXKeyboardMapping;

typedef struct
{
	int id;

	// you can bind axis by adding CONTROLLER_MAP_AXIS_FLAG
	int gc_square, gc_circle, gc_triangle, gc_cross;

	int gc_l1, gc_l2, gc_l3;
	int gc_r1, gc_r2, gc_r3;

	int gc_start, gc_select;

	int gc_dpad_left, gc_dpad_right, gc_dpad_up, gc_dpad_down;

	int gc_axis_left_x, gc_axis_left_y;
	int gc_axis_right_x, gc_axis_right_y;
} PsyXControllerMapping;

typedef void(*GameDebugKeysHandlerFunc)(int nKey, char down);
typedef void(*GameDebugMouseHandlerFunc)(int x, int y, int dx, int dy);
typedef void(*GameOnTextInputHandler)(const char* buf);
typedef int(*PsyXEventHookFunc)(const void* sdlEvent);
typedef void(*PsyXOverlayFunc)(void);

//------------------------------------------------------------------------

#if defined(_LANGUAGE_C_PLUS_PLUS)||defined(__cplusplus)||defined(c_plusplus)
extern "C" {
#endif

/* Mapped inputs */
extern PsyXControllerMapping		g_cfg_controllerMapping;
extern PsyXKeyboardMapping			g_cfg_keyboardMapping;
extern int							g_cfg_controllerToSlotMapping[2];

/* Game inputs */
extern GameOnTextInputHandler		g_cfg_gameOnTextInput;

/* Graphics configuration */
extern int							g_cfg_swapInterval;
extern int							g_cfg_pgxpZBuffer;
extern int							g_cfg_bilinearFiltering;
extern int							g_cfg_pgxpTextureCorrection;

/* Debug inputs */
extern GameDebugKeysHandlerFunc		g_dbg_gameDebugKeys;
extern GameDebugMouseHandlerFunc	g_dbg_gameDebugMouse;

/* PsyCross's own debug keys (F3 filtering, F4 the keyboard's controller, F5 and F6 PGXP's flags, F12 a
   screenshot, Backspace the swap interval off while held, and F1, F2 and F10 in a _DEBUG build): 1, the
   default, they act; 0, they do nothing, for a game's release build. g_dbg_gameDebugKeys is given
   every key either way */
extern int							g_dbg_keys;

/* The game's own window over the picture (a settings menu, a note): the event hook is given each of
   SDL's events (an SDL_Event*) as it is read, before PsyCross handles it, and returns 1 to keep a
   key, a mouse or a text event from PsyCross and the debug keys (quitting and the window's events
   are always handled); the overlay is called once a frame, after the frame is drawn to the window
   and before it is shown, with the window's framebuffer bound, at the window's resolution */
extern PsyXEventHookFunc			g_cfg_eventHook;
extern PsyXOverlayFunc				g_cfg_overlay;

/* Usually called at the beginning of main function */
extern void PsyX_Initialise(char* windowName, int screenWidth, int screenHeight, int fullscreen);

/* Cleans all resources and closes open instances */
extern void PsyX_Shutdown(void);

/* Returns the screen size dimensions */
extern void PsyX_GetScreenSize(int* screenWidth, int* screenHeight);

/* Sets mouse cursor position */
extern void PsyX_SetCursorPosition(int x, int y);

/* Sets mouse relative movement */
extern void PsyX_SetCursorRelative(int enable);

/* Usually called after ClearOTag/ClearOTagR */
extern char PsyX_BeginScene(void);

/* Usually called after DrawOTag/DrawOTagEnv */
extern void PsyX_EndScene(void);

/* Explicitly updates emulator input loop */
extern void PsyX_UpdateInput(void);

/* Returns keyboard mapping index */
extern int PsyX_LookupKeyboardMapping(const char* str, int default_value);

/* Returns controller mapping index */
extern int PsyX_LookupGameControllerMapping(const char* str, int default_value);

/* Screen size of emulated PSX viewport with widescreen offsets */
extern void PsyX_GetPSXWidescreenMappedViewport(struct _RECT16* rect);

/* Waits for timer */
extern void PsyX_WaitForTimestep(int count);

/* Virtual time, for tests: call before PsyX_Initialise. The vblanks no longer
   follow the clock: a wait for one (VSync) makes it at once, with what a
   vblank does (the CD drive's interrupts, the VSyncCallback, the sound's
   share of samples, mixed and dropped), so the game runs as fast as the host
   draws it. No audio device is opened and the window is hidden. A game that
   polls the counter (VSync(-1)) or the drive (CdSync, CdReady) without
   waiting gets a vblank every so many polls. */
extern void PsyX_SetVirtualTime(int on);
extern int PsyX_IsVirtualTime(void);

/* The vblanks counted since the start, without the side effects of VSync */
extern int PsyX_GetVBlanks(void);

/* GPU dumps, in the format of https://github.com/ps1dev/standards (GPUDUMP.md),
   which emulators replay: what the game sends the GPU from now on, as the
   console's libgpu would send it, written to path for the next `vblanks`
   vblanks. The dump starts with the state (the VRAM, the display's and the
   drawing's). gameId, as "SLUS-00000", may be NULL. Returns 0 if the file
   cannot be written. */
extern int PsyX_GPUDump_Begin(const char* path, int vblanks, const char* gameId);

/* 1 while a dump is recorded */
extern int PsyX_GPUDump_Recording(void);

/* Ends the dump now */
extern void PsyX_GPUDump_End(void);

/* Sub-pixel vertices (USE_SUBPIXEL_VERTICES): on by default where built in. Off, polygons are
   drawn at the whole pixels the game gives, as on the console */
extern void PsyX_Subpixel_Enable(int on);

/* Where a vertex the game placed on the screen itself, not through the GTE's projection (a sky or
   a horizon drawn flat), falls between pixels this frame: drawn at (x, y) where the game's packets
   have it at (sx, sy), as the GTE's projections are, but still flat (no depth; a wide view widens a
   shape of such vertices as it widens one of whole pixels) */
extern void PsyX_Subpixel_Place(short sx, short sy, float x, float y);

/* The same for a vertex the game placed itself whose (x, y) is already where a wide view needs it (a
   sky's band drawn on along its own slope to the margins): drawn there as the 3D scene's are, not
   moved out by the margins (which, moving a turned shape's corners straight across, turns its edges)
   nor kept to the display (PsyX_SetWideKeep2D) */
extern void PsyX_Subpixel_PlaceWide(short sx, short sy, float x, float y);

/* A translation to the sub-pixel for the GTE's projections that follow, in its translation's units
   (TRX, TRY, TRZ): the vertices' sub-pixel places are projected with it, the whole pixels the game
   reads with the GTE's own. For a game that works its translation out from a place it rounds (a
   camera's, to the units of its vertices): the rounding moves every vertex it places, and moves
   them by a different fraction each frame. Dropped when the game sets the GTE's translation */
extern void PsyX_GTE_SetPreciseTranslation(double x, double y, double z);

/* For a game that bends what it draws as a whole by its middle (an earth's curve given each cell of
   ground by its middle's distance): where it places each vertex of the GTE's projections that follow
   itself, so that a vertex two such shapes share falls at one place between pixels. place gets the
   vertex as the GTE does and gives the point in the camera's space, in the translation's units (as
   the translation plus the rotated vertex over 4096). Dropped when the game sets the GTE's rotation
   or translation; NULL for none */
typedef void (*PsyX_PreciseVertex)(const short v[3], double out[3]);
extern void PsyX_GTE_SetPreciseVertex(PsyX_PreciseVertex place);

/* The motion trace (PsyX_MotionTrace.cpp): for each scene drawn, each polygon, line and sprite, with
   the places its corners were drawn at, to the sub-pixel, whether its texture was in perspective (and
   whether it was drawn by its depths, PsyX_Depth_Add), the
   projected vertex each corner was drawn at, by the game's group and object and the vertex's number
   among the object's, and a textured one's page, palette and each corner's place in the texture and
   depth. Followed from scene to scene it shows what moves unevenly: a corner that steps, that flips
   between two places, or that takes another vertex's place; a polygon whose texture goes in and out
   of perspective; a place in a texture that moves on the screen as the polygons drawing it change.
   Its text is described in PsyX_MotionTrace.cpp.

   PsyX_Trace_Stream writes every scene to path as it is drawn (NULL closes it); PsyX_Trace_Keep keeps
   the last scenes in memory instead (0 none), for PsyX_Trace_Save to write when something is seen;
   the two can run together. Both return 0 on failure. While paused, scenes are not traced. */
extern int PsyX_Trace_Stream(const char* path);
extern void PsyX_Trace_Keep(int scenes);
extern int PsyX_Trace_Save(const char* path);
extern void PsyX_Trace_Pause(int paused);

/* What the game tells the trace: a name for a group or a list, written at the top; a note for the
   scene being built (its frame, how far between two updates, ...), written with it; the group
   (1 to 65535; 0 for none) and the object the GTE's projections that follow belong to, their
   vertices numbered from 0 (an object drawn the same way each frame keeps its vertices' numbers;
   -1 for the group's things with none of their own, as effects that come and go);
   and the display list (an ordering table) about to be drawn. */
extern void PsyX_Trace_Name(int id, const char* name);
extern void PsyX_Trace_Scene(const char* label);
extern void PsyX_Trace_Object(int group, int object);
extern void PsyX_Trace_List(int list);

/* Textures in perspective with sub-pixel vertices: on by default. A polygon whose corners all
   have their depth in the GTE's table has its texture and colours interpolated in perspective;
   off, across the screen, as on the console (the texture slides on large polygons up close) */
extern void PsyX_Subpixel_Perspective(int on);

/* A wide view: drawing on screen goes past the display's sides by as much as the window's width
   allows at the display's 4:3 (the game projects and culls for it), and the window shows it. Off,
   the display alone */
extern void PsyX_SetWideView(int on);

/* A wide view of screens laid out for the display (a game's menus): the 2D keeps to the display, as
   the console's screen cut it, and the margins show what extends there. On, with a wide view's
   margins: each scene starts with the margins filled with PsyX_SetMarginFill's colour (black by
   default); a drawing area that spans the display is not cut at its edges, so that what the GTE
   projected (3D) is drawn into the margins, while a 2D primitive (none of its corners projected) that
   reaches past the display is cut at the drawing area, as on the console; and a horizontal or
   vertical line drawn to an edge of the display goes on to the margin's, as an untextured shape
   drawn to an edge already does (a frame, a fill, a gradient), along a side it spans 8 pixels or
   more (a thin bar at the edge stays one); a quad textured from a single texel is such a fill. Off
   (the default), as before */
extern void PsyX_SetWideKeep2D(int on);
extern void PsyX_SetMarginFill(unsigned char r, unsigned char g, unsigned char b);

/* With PsyX_SetWideKeep2D: the packets from start to end are what a game draws into the margins on
   purpose (a pattern that goes on there), which are not cut; one range in each of 4 slots, an empty
   one (start == end) for none */
extern void PsyX_SetMarginPackets(int slot, const void* start, const void* end);

/* With PsyX_SetWideKeep2D, since the start (a test's counts): the 2D primitives cut at the display's
   edges, the lines and shapes widened to the margins, and the primitives of the 3D drawn past the
   display's edges */
extern void PsyX_WideKeep2DCounts(unsigned int* cut, unsigned int* widened, unsigned int* projected);

/* Frames between a game's scenes (a game's menus at the display's rate). With PsyX_Between_Record on, each
   scene is kept as drawn, and each primitive of it found in the scene before: one where another was
   (the same corners) is kept in place, the same thing or not; the others by what they are (their kind,
   their texture, their place in the display list), at most a few dozen pixels away, of the same shape,
   not a jump from standing still, their corners agreeing with their neighbours'; a polygon of the 3D
   not found is placed by the corners it shares with those found; at its end the scene
   is drawn again from what the screen held as it began, each primitive found placed PsyX_Between_Shown's
   share (of 4096) of the way from where it was in the scene before, its colour too, and the others where
   they are (the newer scene's), and shown so. PsyX_Between_Draw draws it again so at another share and shows it, for a frame
   of the display's before the game's next: 0 if it cannot (no scene kept, one that cannot be drawn
   again). The scene's motion trace is of what was shown, with the label given (PsyX_Trace_Scene).
   A scene with fewer than a quarter of its primitives found or kept in place is a cut, drawn as it is,
   and so is the next to end after PsyX_Between_Cut (the game's change of screen). */
extern void PsyX_Between_Record(int on);
extern void PsyX_Between_Shown(int share, const char* label);
extern int PsyX_Between_Draw(int share, const char* label);
extern void PsyX_Between_Cut(void);

/* Since the start (a test's counts) */
enum
{
	PSYX_BETWEEN_ENDED,			/* scenes ended, kept or not */
	PSYX_BETWEEN_SCENES,		/* kept */
	PSYX_BETWEEN_UNDRAWABLE,	/* of them, not drawn again (a mesh, a list left unsent) */
	PSYX_BETWEEN_DRAWN,			/* drawn again at their end */
	PSYX_BETWEEN_CUTS,			/* of them, cuts (PsyX_Between_Cut's too) */
	PSYX_BETWEEN_PRIMS,			/* their primitives */
	PSYX_BETWEEN_FOUND,			/* of them, found in the scene before (cuts aside) */
	PSYX_BETWEEN_BETWEEN,		/* frames drawn between */
	PSYX_BETWEEN_STILL,			/* primitives at the place of another of the scene before (cuts aside) */
	PSYX_BETWEEN_REFUSED,		/* primitives whose partner was refused: not the same thing, a jump */
	PSYX_BETWEEN_PLACED,		/* polygons of the 3D not found, placed by their corners' vertices */
	PSYX_BETWEEN_COUNTS
};
extern void PsyX_Between_Counts(unsigned int* counts);

/* The console's dither on the polygons that have it (shaded ones, and textured ones in a drawing
   environment or a texture page that asks for it): 1, the default, adds its 4 by 4 pattern, a pixel
   of the screen's render target a cell; 0 draws them plain */
extern void PsyX_SetDither(int on);

/* The samples a pixel of the screen's render target has, for smooth edges: 1 (the default) none
   beyond the pixel's middle; 2, 4 or 8 multisampled, as far as the GL has them, and resolved when the
   screen is shown or read. It costs that many times the target's memory. Where the GL has no
   multisampled renderbuffers (OpenGL ES 2) it stays 1. Returns the samples in use from the next
   time the target is made */
extern int PsyX_SetScreenSamples(int samples);

/* The samples a pixel of the screen's render target that was drawn last has (1 before any) */
extern int PsyX_GetScreenSamples(void);

/* The GPU's time for each frame, for measuring what drawing costs: on, each scene's GL commands, from
   its start (PsyX_BeginScene) to the end of its drawing, before the swap (PsyX_EndScene), are timed
   by a timer query. Returns 1 where the GL has them (desktop GL), 0 elsewhere */
extern int PsyX_FrameTimes_Enable(int on);

/* The oldest frame's GPU time not yet given, in milliseconds, once the GL has it (a few frames
   later, so as not to wait for it): 1 and *ms, or 0 while there is none */
extern int PsyX_FrameTimes_Gpu(double* ms);

/* The CPU time the calling thread has had since it started, in seconds (0 where the system does not
   say): to a microsecond or so (Windows: the thread's cycles, QueryThreadCycleTime, at the processor's
   time-stamp counter's rate; GetThreadTimes counts in the 15.6 ms of the system's clock) */
extern double PsyX_ThreadSeconds(void);

/* What a scene cost the CPU and the GL, counted from its start (PsyX_BeginScene) to the end of its swap
   (PsyX_EndScene): for measuring a frame's parts, and for tests that keep the counts from growing */
typedef struct
{
	unsigned int tables;		/* lists of primitives drawn (DrawOTag's, DrawSync's): a vertex upload each */
	unsigned int draws;			/* the GL's draw calls for them */
	unsigned int vertices;		/* the vertices uploaded for them */
	unsigned int states;		/* changes of the GL's state between the draws: shader, texture, blending,
								   scissor, depth test, render target */
	unsigned int uniforms;		/* uniform values set between the draws */
	unsigned int vramUploads;	/* VRAM's texture uploaded from the CPU's copy, whole */
	unsigned int vramRects;		/* rectangles of it uploaded */
	unsigned int vramBytes;		/* the bytes of those */
	unsigned int vramWrites;	/* writes to the CPU's copy of VRAM: images loaded, moved, cleared */
	unsigned int readbacks;		/* pictures read back from the GL into the CPU's copy of VRAM */
	unsigned int farCopies;		/* the far ground's averaged copies made (PsyX_Mesh_FarCounts): a texture
								   newly drawn, or its texels or palette written */
	double parseMs;				/* the CPU's milliseconds: the lists turned into vertices and draws, */
	double farMs;				/* the far ground's averaged copies made and uploaded, */
	double uploadMs;			/* the vertices uploaded, */
	double drawMs;				/* the draws given the GL, */
	double vramMs;				/* VRAM's texture uploaded, */
	double readbackMs;			/* pictures read back, */
	double swapMs;				/* the frame shown: the screen put in the window, and the swap */
} PsyX_FrameCost;

/* The last scene's, once it has ended */
extern void PsyX_FrameCost_Last(PsyX_FrameCost* cost);

/* The width of the console's lines (LINE_F2 to LINE_F4, LINE_G2), in its pixels: 1, the default, a pixel
   wide as the console draws them; less, thinner, as wide as that of a console's pixel at the scale the
   window draws at, to a whole number of the window's pixels and at least one: thin lines at the window's
   resolution. A thin line lies in the console's pixels the line covers: in their middle, or for a
   polyline of three or four points next to what it encloses, its sides and ends against the inside of
   the shape (a box's corners meet, and its sides still touch what fills it). Not for meshes' lines
   (PsyX_Mesh_Line), which have their own width */
extern void PsyX_SetLineWidth(float width);

/* 2D primitives' textures sharp at every scale (1), or the console's nearest texel (0, the default). At
   a scale that is not whole (a 1920x1080 window draws at four and a half times the console's 320x240)
   the nearest texel makes texels four pixels wide and five by turns, and text uneven. Sharp, a pixel
   within one texel is that texel, as before; a pixel across the line between two texels is their blend
   by the share of the pixel each covers, each looked up in its palette first, so every texel is as wide
   as the scale. At a whole scale the picture is the nearest texel's: across or down, where the scale is
   whole or within a 20th of it, or a texel is that near a whole number of pixels, the nearest is taken. A
   texel the console does not draw (all zero) has no share, and the pixel is drawn by the share of those
   that are, over what is behind it; a see-through primitive is blended by its mode with that share. No
   texel is taken from outside the primitive's own. For textured rectangles (SPRT, SPRT_8, SPRT_16) and
   for textured quads (POLY_FT4, POLY_GT4) that are upright rectangles of the screen with an upright
   rectangle of their texture, no corner one the GTE projected, drawn on screen and no smaller than their
   texture; not for meshes (PsyX_Mesh_SetFilter), nor for what is drawn into VRAM.
   PsyX_Sharp2DAvailable: whether the GL can (OpenGL 3, OpenGL ES 3); without, the call does nothing.
   PsyX_Sharp2DCount: the primitives drawn so since the start (a sprite reaching past its texture page's
   edge counts once for each piece) */
extern void PsyX_SetSharp2D(int on);
extern int PsyX_Sharp2DAvailable(void);
extern unsigned int PsyX_Sharp2DCount(void);

/* 2D pictures filtered: the 2D primitives PsyX_SetSharp2D is for (textured rectangles and upright
   textured quads, drawn on screen from VRAM, no smaller than their texture) whose texels are 16 or
   more both across and down (a picture; a font's cell is narrower), with a pixel-art filter in the
   place of the nearest texel or the sharp one: PSYX_PICTURE_SMOOTH, the four texels about each
   pixel blended, each looked up in its palette first, a texel the console does not draw left out;
   PSYX_PICTURE_SCALE2X, each texel as four quarters by the Scale2x rule (a quarter takes its two
   neighbours' colour where they are the same and the opposite two differ: the steps of a diagonal
   edge filled), the colours compared after the palette. No texel is taken from outside the
   primitive's own. 0 (the default): none. PsyX_PictureFilterCount: the primitives drawn so since
   the start */
#define PSYX_PICTURE_SMOOTH		1
#define PSYX_PICTURE_SCALE2X	2
extern void PsyX_SetPictureFilter(int mode);
extern unsigned int PsyX_PictureFilterCount(void);

/* Custom textures (DR_PSYX_TEX: a movie's frames in true colour) filtered: 0 the nearest texel (the
   default); 1 bilinear, the four texels about each pixel blended; 2 bicubic (Catmull-Rom), the
   sixteen about it, crisper than the blend. Filtered, a texel lies from its number to the next (the
   nearest takes it about its number), and none is taken from outside the texture: a picture cut in
   two textures keeps a margin of two texels of its own about each part. PsyX_RGBAFilterCount: the
   quads drawn filtered since the start */
extern void PsyX_SetRGBAFilter(int mode);
extern unsigned int PsyX_RGBAFilterCount(void);

/* Vector shapes for 2D primitives: parts of a game's textures (a font's letters, a HUD's words and
   marks) drawn as line strokes of the game's own, at the window's resolution, so that they are sharp
   at any size, where the texture's texels are squares of the scale.
   PsyX_Vector_Shape gives a shape: count strokes, in the units of the texels the shape stands for,
   from the corner of their rectangle, drawn with a round pen that many units wide (a stroke is a
   line, a filled box, or a line cut out of the others: letters dark on a filled label); it returns
   the shape's number (from 1; 0 for none). PsyX_Vector_Map gives the texels a shape stands for: w by h
   at u, v of the texture page (its number, 0 to 31, as a tpage's low five bits), and ink, the entry
   of the primitive's palette whose colour the shape is drawn in (times the primitive's own colour,
   as its texels are; see-through as that entry is). A shape of 0 leaves those texels the game's,
   not counted as missed. PsyX_Vector_Clear forgets all shapes and maps (a game's next screen has
   other textures on the page).
   With PsyX_SetVector2D on (off by default), a textured rectangle (SPRT, SPRT_8, SPRT_16) drawn on
   screen whose texels are exactly a map's, or an upright textured quad (POLY_FT4) of them at any
   size, is drawn as the shape, where the primitive is (moved, anchored and nudged as it is), to the
   nearest whole pixel of the screen, the shape as much larger as the quad is than its texels. The
   pen is a whole number of the screen's pixels wide and its upright and level strokes cover whole
   pixels; slanted edges are smooth by the pixel's share.
   PsyX_Vector_Counts: since the start, the primitives drawn as shapes, and those of a page with
   maps that had none (missed), which PsyX_Vector_Missed lists while on, up to 1024 different ones
   since the last clear: the i-th's texels and how many times (0 past the last).
   PsyX_Vector_Mapped: the shape of those texels, or -1 without a map.
   PsyX_Vector_Placed: since the start, the furthest a shape was drawn from its primitive's corner
   (the way to the screen's nearest pixel), and the furthest a shape's ink reached past its
   primitive's rectangle (a pen at the rectangle's edge), both in the console's pixels.
   PsyX_Vector_Raster: the shape's mask as it is drawn at sx and sy of the screen's pixels to a unit
   of the shape, a byte a pixel (the pen's share of it, 0 to 255), w by h from left, top of the
   rectangle's corner (the pen reaches past it); 1 when out had room (size bytes), else 0 with the
   size said. For a tool that shows the shapes beside the game's texels */
#define PSYX_VECTOR_LINE	0	/* a line from x0, y0 to x1, y1, drawn with the shape's round pen */
#define PSYX_VECTOR_BOX		1	/* the rectangle between x0, y0 and x1, y1, filled, its sides at whole pixels */
#define PSYX_VECTOR_CUT		2	/* a line as PSYX_VECTOR_LINE's, taken out of the shape's boxes and lines */

typedef struct
{
	float x0, y0, x1, y1;
	int kind;	/* PSYX_VECTOR_* */
} PsyX_VectorStroke;

extern void PsyX_SetVector2D(int on);
extern void PsyX_Vector_Clear(void);
extern int PsyX_Vector_Shape(const PsyX_VectorStroke* strokes, int count, float pen);
extern void PsyX_Vector_Map(int page, int u, int v, int w, int h, int shape, int ink);
extern void PsyX_Vector_Counts(unsigned int* drawn, unsigned int* missed);
extern int PsyX_Vector_Missed(int i, int* page, int* u, int* v, int* w, int* h, unsigned int* count);
extern int PsyX_Vector_Mapped(int page, int u, int v, int w, int h);
extern void PsyX_Vector_Placed(float* off, float* past);
extern int PsyX_Vector_Raster(int shape, float sx, float sy, unsigned char* out, int size, int* left, int* top,
	int* w, int* h);

/* The drawing environments' fills of their clip area with the background colour drawn since the start
   (SetDrawEnv with isbg: the TILE after the mask setting in a DR_ENV, as the console's libgpu builds it;
   with a wide view, as wide as it, as any shape drawn to the display's edges) */
extern unsigned int PsyX_EnvFillCount(void);

/* The columns the wide view adds on each side of the display now (0 without one): a game culls
   what it projects past -margin and width + margin */
extern int PsyX_GetWideMargin(void);

/* The rows the wide view adds above and below the display now, in a window taller than 4:3, where
   the display keeps the window's width (0 without a wide view or in a window 4:3 or wider): a game
   culls what it projects past -rows and height + rows */
extern int PsyX_GetTallMargin(void);

/* An anchor's sides (PsyX_Anchor_Set), one of left and right and one of top and bottom */
#define PSYX_ANCHOR_LEFT	1
#define PSYX_ANCHOR_RIGHT	2
#define PSYX_ANCHOR_TOP		4
#define PSYX_ANCHOR_BOTTOM	8

/* An anchor: the packets in [start, end), drawn on screen with a wide view, moved by its margins
   to the sides it names (PSYX_ANCHOR_*; 0 clears it), with the drawing areas they set unless an
   area spans the display: a HUD's corners kept in the window's. slot (0 to 31) names the range,
   so that setting it again replaces it */
extern void PsyX_Anchor_Set(int slot, const void* start, const void* end, int side);

/* Anchors on or off (the default) */
extern void PsyX_Anchor_Enable(int on);

/* Packets moved together on the screen, as a HUD's middle follows a view the game does not know of:
   PsyX_Moved_Begin starts the set for the frame being built, with the columns and rows its packets
   move by, with their parts of a pixel (hidden: not drawn), and PsyX_Moved_Add puts a packet in it.
   The drawing areas the set's packets set move with them, unless an area spans the display: their
   edges the same part of a pixel further, at the render target's pixels, so that what an area cuts
   is cut where it was. The set holds for what is drawn after the scene that frame's display ends
   (PsyX_EndScene), until the next ends; without a Begin for a frame, nothing is moved. A packet in
   an anchor's range keeps the anchor's place, without the set's part of a pixel.
   A packet anchored or in the set, moved or not (dx and dy 0), is drawn where they place it: a shape
   at the display's edge is not widened to the margins, and one moved past the edges into them is
   not cut there (PsyX_SetWideKeep2D) */
extern void PsyX_Moved_Begin(float dx, float dy, int hidden);
extern void PsyX_Moved_Add(const void* packet);

/* A packet drawn a part of a pixel from where its whole pixels put it: a mark of a HUD that follows
   a point of the 3D scene (a target's box), which the game places at a whole pixel while the scene
   under it is drawn between them. dx, dy: the part, in the console's pixels, added to every corner
   of the packet. For the frame being built, as a moved set is: it holds for what is drawn after the
   scene that frame's display ends, until the next ends */
extern void PsyX_Nudge_Add(const void* packet, float dx, float dy);

/* A corner of a packet drawn a part of a pixel further than the packet's nudge puts it: a HUD's
   line or polygon turned and placed by the game at whole pixels, each corner drawn where it falls
   between them. corner: the address of the corner's x in the packet (x0, x1, ...), up to four a
   packet; dx, dy as PsyX_Nudge_Add's. For the frame being built, as a nudge is */
extern void PsyX_Nudge_Corner(const void* packet, const void* corner, float dx, float dy);

/* Where a packet of the frame being built is drawn from its own places, in the console's pixels:
   its moved set's columns and rows (unless an anchor's range holds it), else its anchor's margins,
   and its nudge, with its first corner's own; hidden, whether its moved set is not drawn. For a
   game's logs and tests */
extern void PsyX_Packet_Offset(const void* packet, float* dx, float* dy, int* hidden);

/* The picture kept to its aspect in the window, with black bars where it does not fill it: 4:3,
   or wider with a wide view. Off (the default), it fills the window */
extern void PsyX_SetKeepAspect(int on);

/* Of the polygons drawn since the start, how many were drawn in perspective, and how many in all */
extern void PsyX_Subpixel_PerspectiveCounts(unsigned int* perspective, unsigned int* total);

/* Of the polygons drawn since the start, how many had some of their corners where the GTE projected
   them and not all: drawn as the console draws them, among neighbours drawn in perspective */
extern void PsyX_Subpixel_PartialCount(unsigned int* partial);

/* How many drawings rendered off screen since the start were copied into VRAM partly past its edges
   (the part past them left out) */
extern void PsyX_VRAM_ClippedCount(unsigned int* clipped);

/* Of the polygon vertices drawn since the start, how many were drawn where the GTE projected
   them (exact) and how many in all */
extern void PsyX_Subpixel_Counts(unsigned int* exact, unsigned int* total);

/* Meshes: what a game draws in 3D given as it is, in place of the flat polygons the GTE projects for
   the console's GPU. A mesh is triangles and quads with their corners in the camera's space, as the
   GTE has them after its rotation and translation and before it divides (x to the right, y down, z
   forward, in the translation's units), in floating point; each polygon carries what the console's
   polygon it stands for does: its GPU code (POLY_F3's 0x20 to POLY_GT4's 0x3C with the bits for
   semi-transparency, 2, and a texture unlit, 1), its texture page and palette, and for each corner
   its colour and its place in the texture.

   The game links the mesh's packet (DR_PSYX_MESH, libgpu.h: a tag and two words, which only PsyCross
   reads) into its ordering table where the polygons would have gone, with addPrim, and the mesh is
   drawn at that place in the table's order, among the console's primitives before and after it. The
   polygons themselves are kept by PsyCross, for the scene they were begun in and the next: a table
   drawn later than that draws nothing for the packet.

   A mesh is drawn with the projection the GTE had when it was begun (its screen distance H and its
   centre OFX, OFY), in the drawing environment its packet is drawn in (the area's offset and clip,
   an anchor or a moved set its packet is in, a wide view's margins): each vertex falls where the GTE
   would have projected it, without the rounding to a pixel, and the host's GPU clips the polygons
   at the screen's edges and at the near plane (a polygon with corners behind the camera is drawn as
   far as the plane, not dropped) and interpolates texture and colours in perspective. Nothing is
   culled or sorted, and no depth is tested unless asked for (PsyX_Mesh_Depth): the game leaves out
   what faces away and orders the packets, as before, and a mesh covers what was drawn before it, the
   console's polygons and other meshes, whatever their depths. Without USE_SUBPIXEL_VERTICES a mesh draws nothing.

   A mesh also takes what the console draws as lines and tiles at projected points (PsyX_Mesh_Line,
   PsyX_Mesh_Point): placed in 3D like the polygons, drawn flat at a set width.

       PsyX_MeshVertex v[4] = { ... };
       DR_PSYX_MESH* m = (DR_PSYX_MESH*)packets; packets += sizeof(DR_PSYX_MESH);
       PsyX_Mesh_Begin(m);
       PsyX_Mesh_Add(0x3C, tpage, clut, v);      // a POLY_GT4: corners 0 1 2 3 as the console's
       PsyX_Mesh_End();
       addPrim(ot + depth, m);

   PsyX_Mesh_Polygon is the three calls for a mesh of one polygon (a game that sorts each polygon to
   its own place in the table). */
typedef struct PsyX_MeshVertex
{
	float			x, y, z;	/* in the camera's space */
	unsigned char	r, g, b;	/* the colour (a flat polygon's is its first corner's) */
	unsigned char	pad;
	unsigned char	u, v;		/* the place in the texture page, in texels */
	unsigned short	n;			/* the vertex's number in its object, for the motion trace */
} PsyX_MeshVertex;

/* Begins a mesh in packet (a DR_PSYX_MESH in the game's packet buffer), with the GTE's projection
   as it is now and, for the motion trace, the group and object named last (PsyX_Trace_Object).
   Ends the one begun before, if any, with nothing to draw */
extern void PsyX_Mesh_Begin(void* packet);

/* Adds a polygon to the mesh begun: three corners or, with code's bit 3, four, in the console's
   order (a quad's as POLY_F4's: 0 1 2 across the first triangle, 1 2 3 the second). tpage and clut
   are a textured polygon's, as getTPage and getClut give them; an untextured semi-transparent
   polygon blends as the drawing environment's texture page says, as on the console */
extern void PsyX_Mesh_Add(int code, int tpage, int clut, const PsyX_MeshVertex* v);

/* Adds a line to the mesh begun, in place of the console's LINE_F2 or LINE_G2 between two projected
   points: its two ends in the camera's space, code LINE_F2's 0x40 (the first end's colour) or
   LINE_G2's 0x50 (a colour an end), with the bit for semi-transparency, 2. The line is cut at the
   near plane, projected without the rounding to a pixel, and drawn flat, width of the console's
   pixels wide at every depth (1 for the console's line, at the scale the window draws at; less for a
   line finer than the console's), a pixel's share past each end as the console's is, so one whose
   ends fall together is still a dot. A mesh draws its polygons, lines and points in the order added */
extern void PsyX_Mesh_Line(int code, const PsyX_MeshVertex* v, float width);

/* Adds a point to the mesh begun, in place of a TILE at a projected point (a star, a spark): a
   square of size of the console's pixels (1 for TILE_1's) about where v falls on the screen, in v's
   colour, the same size at every depth; code TILE's 0x60, with the bit for semi-transparency. Not
   drawn nearer than the near plane */
extern void PsyX_Mesh_Point(int code, const PsyX_MeshVertex* v, float size);

/* Ends the mesh: its packet is ready to be linked into an ordering table */
extern void PsyX_Mesh_End(void);

/* A mesh of one polygon */
extern void PsyX_Mesh_Polygon(void* packet, int code, int tpage, int clut, const PsyX_MeshVertex* v);

/* The projection of the meshes begun from now on, for a game that keeps its own: the screen distance
   and the centre, in pixels. h 0 (the default): the GTE's registers, read when a mesh is begun */
extern void PsyX_Mesh_SetProjection(float h, float ofx, float ofy);

/* The depth of the near plane, in the camera's units (1 by default): what is nearer is clipped */
extern void PsyX_Mesh_SetNear(float z);

/* The meshes' textures filtered (1) or the console's nearest texel (0, the default). Filtered, a
   pixel of a mesh's textured polygon is the four texels about it, weighed by how near each is
   (bilinear), each looked up in its palette first; a texel the console does not draw (all zero) has no
   weight, and where the four are mostly such the pixel is not drawn. No texel is taken from outside
   the rectangle of the polygon's own corners in the texture (PsyX_Mesh_Rect gives another), so what
   lies beside it in VRAM does not bleed in. Whether a texel is see-through (its top bit) is the
   nearest's. Polygons that are not meshes are as before */
extern void PsyX_Mesh_SetFilter(int on);

/* The meshes' textures averaged where they are drawn smaller than they are (1), or the console's
   nearest texel there too (0, the default). A pixel of a mesh's textured polygon that covers more than
   a texel, across or down (a far polygon, or one seen along its plane), is then the mean of the texels
   it covers, each looked up in its palette first, taken at up to 16 places each way and 64 in all,
   none from outside the polygon's rectangle in the texture (as PsyX_Mesh_SetFilter's); texels the
   console does not draw (all zero) have no part in the colour, and the pixel is drawn by the share of
   those that are drawn: a far texture of a few bright texels among undrawn ones is a faint even
   sheen, where the nearest texel glitters from pixel to pixel and from frame to frame. A pixel no
   larger than a texel is drawn as before. For polygons that are not see-through (without the code's
   bit 2); needs the GPU's derivatives (OpenGL 3, OpenGL ES 3), else nothing changes */
extern void PsyX_Mesh_SetAverage(int on);

/* The depth test of the polygons, lines and points added to meshes from now on (until changed; it
   is not reset when a mesh is begun). The console has no depths: a game orders its packets far to
   near, and where two things overlap wrongly at one place of its table the nearer may be covered.
     PSYX_MESH_DEPTH_NONE (the default): drawn over what was drawn before, as the console's.
     PSYX_MESH_DEPTH_WRITTEN: a pixel is drawn where nothing nearer has been written, and its depth
       written: for what is not see-through.
     PSYX_MESH_DEPTH_TESTED: drawn where nothing nearer has been written, writing nothing: for what
       is see-through. These are also held back and drawn, in their own order, after the meshes that
       follow them in the table, up to the next packet that is not a mesh (or the table's end): what
       is see-through is so drawn over all that is behind it, whatever the table's order.
   Only meshes have depths, and the packets of PsyX_Depth_Add. The console's packets are drawn as
   before, over what is there, and write none (a HUD drawn after the scene covers it). The depths are cleared before the first depth-tested
   mesh of each ordering table drawn, so a table's meshes are tested among themselves alone.
   nearer is the part of its depth (0 to 0.5) by which what is added is tested, and written, nearer
   than it is: 0 for a surface; a little for what lies on another and is drawn after it (a marking
   on a wall, the later faces of a model that lie in one plane with earlier ones), so that the
   table's order still decides between them: a depth is kept to under a millionth of itself
   (a 24-bit buffer over the logarithm of 1 to 262144 units), so a few millionths more for each
   layer are enough. Without the means (OpenGL 3 or OpenGL ES 3: a fragment writes its own depth)
   every mode is PSYX_MESH_DEPTH_NONE */
#define PSYX_MESH_DEPTH_NONE	0
#define PSYX_MESH_DEPTH_WRITTEN	1
#define PSYX_MESH_DEPTH_TESTED	2
extern void PsyX_Mesh_Depth(int mode, float nearer);

/* One of the game's polygons drawn by its depths, with the test of PsyX_Mesh_Depth's mode and its nearer,
   among the depth-tested meshes and polygons of its table: a model the game projects with the GTE and
   orders far to near by its faces' middles, where two faces that overlap change places in the table from
   one frame to the next as it turns, the farther shown over the nearer in one and under it in the next.
   Each corner has the depth the GTE projected it at (USE_SUBPIXEL_VERTICES); a polygon with a corner it
   did not project is drawn by the table's order. For the frame being built, as a moved set is: it holds
   for what is drawn after the scene that frame's display ends, until the next ends. Kept with the scene
   for its frames between (PsyX_Between_*) */
extern void PsyX_Depth_Add(const void* packet, int mode, float nearer);

/* Since the start: the polygons of PsyX_Depth_Add drawn by their depths, and those drawn by the table's
   order for a corner not projected */
extern void PsyX_Depth_Counts(unsigned int* drawn, unsigned int* ordered);

/* Shading per pixel. The console shades at a polygon's corners: a game works a colour out for each
   (the GTE's light on a normal, a palette faded by the polygon's depth) and the GPU runs the colours
   evenly between them. A mesh's polygon can have the same formulas worked out at each of its pixels:

   PsyX_Mesh_Normals: the polygon added next (one polygon) is lit per pixel by the GTE's light as it
   is now, its light matrix, its colour matrix and its back colour: n is the corners' normals, x y z for
   each corner in the polygon's order, as the game would give them to the GTE's NCS or NCT. A pixel's
   normal is the corners' run across the polygon in perspective and made their length again (a
   corner's own at a corner); its colour is what NCS makes of that normal, with its limits (the light
   on each of the three lights no less than 0, the colour 0 to 255), without the rounding to 4096ths
   and to whole colours: at a corner the GTE's colour within a step. It takes the place of the
   corners' colours, which should still be the GTE's, for where there is no shading per pixel and
   for the motion trace; the texture is modulated by it as by a colour. NULL: the corners' colours.

   PsyX_Mesh_Fog: the polygons added from now on (until changed; it is not reset when a mesh is
   begun) fade into a colour with their depth, pixel by pixel: none nearer than start, wholly from
   end, in the camera's units; between, a pixel's colour (its texel, through its palette, filtered or
   averaged as it is, times the corners' colour or the light's) is on its way to rgb (0 to 1 each)
   by k + ease k (1 - k), k its depth's part of the way from start to end: ease 0 evenly, 1 for
   k (2 - k), fast at first. With cut, what is at end and past it is not drawn. A game that fades
   its palettes step by step gives the unfaded palette here. rgb NULL: no fog (the default).

   PsyX_Mesh_ShadingAvailable: whether there is shading per pixel (OpenGL 3, OpenGL ES 3). Without,
   both calls do nothing and a polygon is drawn with its corners' colours: a game asks, and gives the
   colours and palettes the console's way if not */
extern int PsyX_Mesh_ShadingAvailable(void);
extern void PsyX_Mesh_Normals(const short* n);
extern void PsyX_Mesh_Fog(const float* rgb, float start, float end, float ease, int cut);

/* The rectangle of the texture the polygons added to the mesh from now on are filtered within
   (PsyX_Mesh_SetFilter): its first and last columns and rows, for polygons that are pieces of one
   stretch of texture (a quad fanned about its middle). NULL: each polygon's own corners' (the default
   for each mesh begun) */
extern void PsyX_Mesh_Rect(const unsigned char* u0v0u1v1);

/* Since the start: the meshes drawn, their polygons, and the polygons left out (a packet too old,
   or more vertices than a scene's buffer holds). Any may be NULL */
extern void PsyX_Mesh_Counts(unsigned int* meshes, unsigned int* polygons, unsigned int* dropped);

/* Since the start, the averaged polygons (PsyX_Mesh_SetAverage) and the far ground's averaged copies:
   the polygons given a copy (found), those whose rectangle in the texture is larger than a copy, over 64
   texels either way (larger), and those that found no copy free (missed), both averaged texel by texel;
   and the copies made. A copy is of a polygon's rectangle in the texture through its palette, made by the CPU
   at 64 texels a side with its mipmaps (each texel the mean of four) and uploaded, and made again when VRAM is
   written at its texels or its palette: the GPU's filtering of those (trilinear, anisotropic) draws the
   polygon where it is smaller than its texture, where the mean of up to 64 texels was looked up at each
   pixel. Any may be NULL */
extern void PsyX_Mesh_FarCounts(unsigned int* found, unsigned int* larger, unsigned int* missed, unsigned int* made);

/* The far ground's copies' layers the GL gave storage for (each level of each), 0 where there are none
   (OpenGL ES 2, or no storage given), and since the start the batches of uploads to them the GL refused
   (checked in the first batches after the texture is made; may be NULL) */
extern int PsyX_Mesh_FarStorage(unsigned int* uploadErrors);

/* For tests without a window: what DrawOTag would draw of an ordering table is parsed in the drawing
   environment as it is and written to the motion trace as a scene of its own; nothing is drawn */
extern void PsyX_Trace_OTag(void* ot);

/* Changes swap interval state */
extern void PsyX_EnableSwapInterval(int enable);

/* Changes swap interval interval interval */
extern void PsyX_SetSwapInterval(int interval);

/* A texture of the host's of width x height, 32 bits a pixel (RGBA), drawn with DR_PSYX_TEX (SetPsyXTexture):
   a picture of more colours than VRAM's 15 bits, as a movie's 24. Returns its name, for SetPsyXTexture */
extern unsigned int PsyX_CreateRGBATexture(int width, int height);

/* Replaces the texture's top left width x height pixels (RGBA, rows of width) */
extern void PsyX_UpdateRGBATexture(unsigned int texture, int width, int height, const unsigned char* rgba);

/* Deletes the texture */
extern void PsyX_DestroyRGBATexture(unsigned int texture);

/* The GL context lost and made again (SDL_RENDER_DEVICE_RESET: Android, when the device did not keep it
   while the application was in the background): every object of PsyCross's is made again and VRAM
   uploaded again. The hook is called before with 0, when the host forgets its own objects (deleting
   them is harmless: the new context ignores names it never made, so long as nothing new is made
   first), and after with 1, when it makes them again; a custom texture (PsyX_CreateRGBATexture) is the
   host's to make again. PsyX_ContextsMade counts the contexts made again since the start */
extern void PsyX_SetContextHook(void (*hook)(int made));
extern unsigned int PsyX_ContextsMade(void);

/* For tests: the GL context deleted and another made for the window, then everything made again as
   above. 1 when it was */
extern int PsyX_LoseContext(void);

#if defined(_LANGUAGE_C_PLUS_PLUS)||defined(__cplusplus)||defined(c_plusplus)
}
#endif

#endif