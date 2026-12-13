#include <vector>
#include "PsyX_GPU.h"

#include "PsyX/PsyX_public.h"
#include "PsyX/PsyX_globals.h"
#include "PsyX/PsyX_render.h"

#include "../PsyX_main.h"
#include "../gte/PsyX_GTE.h"
#include "PsyX_MotionTrace.h"
#include "PsyX_Mesh.h"
#include "PsyX_Vector.h"

#include <assert.h>
#include <math.h>
#include <string.h>

#define GET_TPAGE_FORMAT(tpage) ((TexFormat)((tpage >> 7) & 0x3))
#define GET_TPAGE_BLEND(tpage)  ((BlendMode)(((tpage >> 5) & 3) + 1))

#define GET_TPAGE_DITHER(tpage) ((tpage >> 9) & 0x1)

#define GET_CLUT_X(clut)        ((clut & 0x3F) << 4)
#define GET_CLUT_Y(clut)        (clut >> 6)

OT_TAG prim_terminator = { -1, 0 }; // P_TAG with zero primLength

#if !USE_EXTENDED_PRIM_POINTERS
// where the game's primitives are, for the console's 24-bit tags (nextPrim)
uintptr_t prim_base = 0;

void PsyX_SetPrimBase(void* base)
{
	prim_base = (uintptr_t)base;
}
#endif

DISPENV currentDispEnv;
DISPENV activeDispEnv;
DRAWENV activeDrawEnv;

static const char* currentSplitDebugText = nullptr;
TextureID overrideTexture = 0;
int overrideTextureWidth = 0;
int overrideTextureHeight = 0;

int g_GPUDisabledState = 0;
int g_DrawPrimMode = 0;

struct GPUDrawSplit
{
	DRAWENV			drawenv;
	DISPENV			dispenv;

	BlendMode		blendMode;

	TexFormat		texFormat;
	TextureID		textureId;

	int				drawPrimMode;
	int				depthMode;		// a run of depth-tested meshes: PSYX_MESH_DEPTH_WRITTEN or _TESTED; 0 for all else
	unsigned int	shade;			// a run of meshes' polygons shaded per pixel: their shade (Mesh_Shade); 0 for all else
	bool			areaAnchored;	// its drawing area moved with anchored packets (g_areaAnchored)
	float			areaPartX, areaPartY;	// and the part of a pixel further, with a moved set's (g_areaPartX)
	bool			kept;			// 2D past the display, cut at its drawing area in a wide view (PsyX_SetWideKeep2D)

	u_short			startVertex;
	u_short			numVerts;

	const char*		debugText;
};

#define MAX_DRAW_SPLITS	 4096

GrVertex g_vertexBuffer[MAX_VERTEX_BUFFER_SIZE];
GPUDrawSplit g_splits[MAX_DRAW_SPLITS];

int g_vertexIndex = 0;
int g_splitIndex = 0;

void ClearSplits()
{
	currentSplitDebugText = nullptr;
	g_vertexIndex = 0;
	g_splitIndex = 0;
	g_splits[0].texFormat = TF_NONE;
	g_splits[0].depthMode = 0;
	g_splits[0].shade = 0;
	g_splits[0].kept = false;
	g_splits[0].areaPartX = g_splits[0].areaPartY = 0.0f;
}

// Is the drawing environment's area on the screen?
// It is with dfe, and when it lies in the display area whatever dfe says: dfe only lets the GPU draw on the
// field being shown of an interlaced display (SetDefDrawEnv leaves it off for a 480-line one), and a game
// may turn it off with a texture page command (DR_TPAGE, DR_MODE) for what it draws on a frame all the same
// The drawing area moved with anchored packets (PsyX_Anchor_Set): drawn on screen, though the margins it
// was moved by take it past the display's edges, never rendered off screen and copied into VRAM
static int g_areaAnchored;

static bool DrawEnvOnScreen(const DRAWENV& drawenv, const DISPENV& dispenv)
{
	if (drawenv.dfe)
		return true;

	return drawenv.clip.x >= dispenv.disp.x && drawenv.clip.x + drawenv.clip.w <= dispenv.disp.x + dispenv.disp.w &&
		drawenv.clip.y >= dispenv.disp.y && drawenv.clip.y + drawenv.clip.h <= dispenv.disp.y + dispenv.disp.h;
}

static bool ActiveAreaOnScreen()
{
	return g_areaAnchored || DrawEnvOnScreen(activeDrawEnv, activeDispEnv);
}

template<class T>
void DrawEnvDimensions(T& width, T& height)
{
	if (ActiveAreaOnScreen())
	{
		width = activeDispEnv.disp.w;
		height = activeDispEnv.disp.h;
	}
	else
	{
		width = activeDrawEnv.clip.w;
		height = activeDrawEnv.clip.h;
	}
}

// Anchors (PsyX_Anchor_Set): the packets in a range of memory, drawn on screen, moved to the sides of the wide
// view by its margins, as a HUD's corners are moved to the window's
#define ANCHOR_SLOTS 32

static struct
{
	const char* start;
	const char* end;
	int side;
} g_anchors[ANCHOR_SLOTS];

static int g_anchorsOn;
static int g_anchorShift;	// the packet being parsed: the columns it moves, or 0
static int g_anchorShiftY;	// and the rows
static bool g_anchorPlaced;	// it is in an anchor's range or the moved set: drawn where they place it, whatever
							// the shift (0 too), neither widened to the margins nor cut at the display's edges
static float g_shiftPartX, g_shiftPartY;	// and the part of a pixel further its moved set moves it

void PsyX_Anchor_Set(int slot, const void* start, const void* end, int side)
{
	if (slot < 0 || slot >= ANCHOR_SLOTS)
		return;

	g_anchors[slot].start = (const char*)start;
	g_anchors[slot].end = (const char*)end;
	g_anchors[slot].side = side;
}

// The drawing area's part of a pixel, moved with a moved set's packets (PsyX_Moved_Begin): its edges
// drawn that far from the whole pixels, as the packets are
static float g_areaPartX, g_areaPartY;

// PutDrawEnv: a new area, not moved
void ResetAnchoredArea()
{
	g_areaAnchored = 0;
	g_areaPartX = g_areaPartY = 0.0f;
}

void PsyX_Anchor_Enable(int on)
{
	g_anchorsOn = on;
}

// The moved packets (PsyX_Moved_Begin): two sets, the one being built and the one drawn, each an
// open-addressed table of packet addresses
#define MOVED_BITS	11

typedef struct
{
	const void* packets[1 << MOVED_BITS];
	int dx, dy, hidden;
	float partX, partY;		// the part of a pixel past dx, dy
	int begun;
} MovedSet;

static MovedSet g_moved[2];
static int g_movedBuilt = 0;		// the set PsyX_Moved_Add fills
static MovedSet* g_movedDrawn;		// the set of what is drawn now, or NULL
int g_movedHidden;					// the packet being parsed is not drawn

static inline unsigned int MovedSlot(const void* packet)
{
	return (unsigned int)(((uintptr_t)packet >> 2) * 0x9E3779B1u) >> (32 - MOVED_BITS);
}

void PsyX_Moved_Begin(float dx, float dy, int hidden)
{
	MovedSet* set = &g_moved[g_movedBuilt];
	memset(set->packets, 0, sizeof(set->packets));
	set->dx = (int)floorf(dx + 0.5f);
	set->dy = (int)floorf(dy + 0.5f);
	set->partX = dx - set->dx;
	set->partY = dy - set->dy;
	set->hidden = hidden;
	set->begun = 1;
}

void PsyX_Moved_Add(const void* packet)
{
	MovedSet* set = &g_moved[g_movedBuilt];
	if (!set->begun || !packet)
		return;

	unsigned int slot = MovedSlot(packet);
	for (int i = 0; i < 64; i++, slot = (slot + 1) & ((1 << MOVED_BITS) - 1))
	{
		if (set->packets[slot] == packet)
			return;
		if (!set->packets[slot])
		{
			set->packets[slot] = packet;
			return;
		}
	}
	// a full run: the packet is not moved
}

static void Nudge_NextScene(void);
static void Depth_NextScene(void);

// A display's scene ends: the set built for the frame it showed is drawn from now on
void Moved_NextScene(void)
{
	MovedSet* built = &g_moved[g_movedBuilt];
	if (built->begun)
	{
		g_movedDrawn = built;
		g_movedBuilt ^= 1;
		g_moved[g_movedBuilt].begun = 0;
	}
	else
	{
		g_movedDrawn = NULL;
	}
	Nudge_NextScene();
	Depth_NextScene();
}

// The nudged packets (PsyX_Nudge_Add, PsyX_Nudge_Corner): two sets as the moved ones are, the one
// being built and the one drawn, each an open-addressed table of packets with their parts of a pixel,
// and up to four corners' own, each known by its place in the packet
#define NUDGE_BITS	10
#define NUDGE_CORNERS	4

typedef struct
{
	const void* packets[1 << NUDGE_BITS];
	float dx[1 << NUDGE_BITS], dy[1 << NUDGE_BITS];
	unsigned char corners[1 << NUDGE_BITS];
	unsigned short cornerAt[1 << NUDGE_BITS][NUDGE_CORNERS];
	float cornerX[1 << NUDGE_BITS][NUDGE_CORNERS], cornerY[1 << NUDGE_BITS][NUDGE_CORNERS];
	int count;
} NudgeSet;

static NudgeSet g_nudges[2];
static int g_nudgeBuilt = 0;		// the set PsyX_Nudge_Add fills
static NudgeSet* g_nudgeDrawn;		// the set of what is drawn now, or NULL
static float g_nudgeX, g_nudgeY;	// the packet being parsed: the part of a pixel it is drawn off by
// and its corners' own: how many, where in the packet, and their parts
static const char* g_nudgePacket;
static int g_nudgeCorners;
static unsigned short g_nudgeCornerAt[NUDGE_CORNERS];
static float g_nudgeCornerX[NUDGE_CORNERS], g_nudgeCornerY[NUDGE_CORNERS];

static inline unsigned int NudgeSlot(const void* packet)
{
	return (unsigned int)(((uintptr_t)packet >> 2) * 0x9E3779B1u) >> (32 - NUDGE_BITS);
}

// The packet's slot in the set being built, taken if new; -1 for a full run (drawn at its whole pixels)
static int NudgeTake(const void* packet)
{
	NudgeSet* set = &g_nudges[g_nudgeBuilt];
	unsigned int slot = NudgeSlot(packet);
	for (int i = 0; i < 64; i++, slot = (slot + 1) & ((1 << NUDGE_BITS) - 1))
	{
		if (set->packets[slot] && set->packets[slot] != packet)
			continue;
		if (!set->packets[slot])
		{
			set->count++;
			set->packets[slot] = packet;
			set->dx[slot] = set->dy[slot] = 0.0f;
			set->corners[slot] = 0;
		}
		return (int)slot;
	}
	return -1;
}

void PsyX_Nudge_Add(const void* packet, float dx, float dy)
{
	NudgeSet* set = &g_nudges[g_nudgeBuilt];
	if (!packet)
		return;

	const int slot = NudgeTake(packet);
	if (slot < 0)
		return;
	set->dx[slot] = dx;
	set->dy[slot] = dy;
}

extern "C" void PsyX_Nudge_Corner(const void* packet, const void* corner, float dx, float dy)
{
	NudgeSet* set = &g_nudges[g_nudgeBuilt];
	if (!packet || !corner)
		return;
	const ptrdiff_t at = (const char*)corner - (const char*)packet;
	if (at <= 0 || at > 0xFFFF)
		return;

	const int slot = NudgeTake(packet);
	if (slot < 0)
		return;
	int k;
	for (k = 0; k < set->corners[slot] && set->cornerAt[slot][k] != at; k++)
		;
	if (k == NUDGE_CORNERS)
		return;
	if (k == set->corners[slot])
		set->corners[slot]++;
	set->cornerAt[slot][k] = (unsigned short)at;
	set->cornerX[slot][k] = dx;
	set->cornerY[slot][k] = dy;
}

// The part of a pixel further the corner at p of the packet being parsed is drawn, besides the
// packet's (PsyX_Nudge_Corner), added to x and y
static inline void CornerNudge(const VERTTYPE* p, float& x, float& y)
{
	if (!g_nudgeCorners)
		return;
	const ptrdiff_t at = (const char*)p - g_nudgePacket;
	for (int k = 0; k < g_nudgeCorners; k++)
	{
		if (g_nudgeCornerAt[k] == at)
		{
			x += g_nudgeCornerX[k];
			y += g_nudgeCornerY[k];
			return;
		}
	}
}

// A display's scene ends: the set built for the frame it showed is drawn from now on
static void Nudge_NextScene(void)
{
	NudgeSet* built = &g_nudges[g_nudgeBuilt];
	if (built->count)
	{
		g_nudgeDrawn = built;
		g_nudgeBuilt ^= 1;
		if (g_nudges[g_nudgeBuilt].count)
		{
			memset(g_nudges[g_nudgeBuilt].packets, 0, sizeof(g_nudges[g_nudgeBuilt].packets));
			g_nudges[g_nudgeBuilt].count = 0;
		}
	}
	else
	{
		g_nudgeDrawn = NULL;
	}
}

static void NudgeFind(const void* packet)
{
	g_nudgeX = g_nudgeY = 0.0f;
	g_nudgeCorners = 0;
	g_nudgePacket = (const char*)packet;
	if (!g_nudgeDrawn)
		return;

	unsigned int slot = NudgeSlot(packet);
	for (int i = 0; i < 64; i++, slot = (slot + 1) & ((1 << NUDGE_BITS) - 1))
	{
		if (g_nudgeDrawn->packets[slot] == packet)
		{
			g_nudgeX = g_nudgeDrawn->dx[slot];
			g_nudgeY = g_nudgeDrawn->dy[slot];
			g_nudgeCorners = g_nudgeDrawn->corners[slot];
			for (int k = 0; k < g_nudgeCorners; k++)
			{
				g_nudgeCornerAt[k] = g_nudgeDrawn->cornerAt[slot][k];
				g_nudgeCornerX[k] = g_nudgeDrawn->cornerX[slot][k];
				g_nudgeCornerY[k] = g_nudgeDrawn->cornerY[slot][k];
			}
			return;
		}
		if (!g_nudgeDrawn->packets[slot])
			return;
	}
}

// The packets drawn by their depths (PsyX_Depth_Add): two sets as the moved ones are, the one being
// built and the one drawn, each an open-addressed table of packets with their depth tests and nearers
#define DEPTH_BITS	12

typedef struct
{
	const void* packets[1 << DEPTH_BITS];
	unsigned char mode[1 << DEPTH_BITS];
	float nearer[1 << DEPTH_BITS];
	int count;
} DepthSet;

static DepthSet g_depths[2];
static int g_depthBuilt = 0;		// the set PsyX_Depth_Add fills
static DepthSet* g_depthDrawn;		// the set of what is drawn now, or NULL
static int g_depthMode;				// the packet being parsed: its depth test (PSYX_MESH_DEPTH_*), or 0,
static float g_depthNearer;			// and the part of its depth it is drawn nearer by
static unsigned int g_depthCounts[2];	// since the start: polygons drawn by their depths, and those of the
										// sets drawn by the table's order (a corner not projected)

static inline unsigned int DepthSlot(const void* packet)
{
	return (unsigned int)(((uintptr_t)packet >> 2) * 0x9E3779B1u) >> (32 - DEPTH_BITS);
}

extern "C" void PsyX_Depth_Add(const void* packet, int mode, float nearer)
{
	DepthSet* set = &g_depths[g_depthBuilt];
	if (!packet || !mode)
		return;

	unsigned int slot = DepthSlot(packet);
	for (int i = 0; i < 64; i++, slot = (slot + 1) & ((1 << DEPTH_BITS) - 1))
	{
		if (set->packets[slot] && set->packets[slot] != packet)
			continue;
		if (!set->packets[slot])
			set->count++;
		set->packets[slot] = packet;
		set->mode[slot] = (unsigned char)mode;
		set->nearer[slot] = nearer;
		return;
	}
	// a full run: the packet is drawn by the table's order
}

extern "C" void PsyX_Depth_Counts(unsigned int* drawn, unsigned int* ordered)
{
	*drawn = g_depthCounts[0];
	*ordered = g_depthCounts[1];
}

// A display's scene ends: the set built for the frame it showed is drawn from now on
static void Depth_NextScene(void)
{
	DepthSet* built = &g_depths[g_depthBuilt];
	if (built->count)
	{
		g_depthDrawn = built;
		g_depthBuilt ^= 1;
		if (g_depths[g_depthBuilt].count)
		{
			memset(g_depths[g_depthBuilt].packets, 0, sizeof(g_depths[g_depthBuilt].packets));
			g_depths[g_depthBuilt].count = 0;
		}
	}
	else
	{
		g_depthDrawn = NULL;
	}
}

static void DepthFind(const void* packet)
{
	g_depthMode = 0;
	g_depthNearer = 0.0f;
	if (!g_depthDrawn)
		return;

	unsigned int slot = DepthSlot(packet);
	for (int i = 0; i < 64; i++, slot = (slot + 1) & ((1 << DEPTH_BITS) - 1))
	{
		if (g_depthDrawn->packets[slot] == packet)
		{
			g_depthMode = g_depthDrawn->mode[slot];
			g_depthNearer = g_depthDrawn->nearer[slot];
			return;
		}
		if (!g_depthDrawn->packets[slot])
			return;
	}
}

static int MovedFind(const void* packet)
{
	if (!g_movedDrawn)
		return 0;

	unsigned int slot = MovedSlot(packet);
	for (int i = 0; i < 64; i++, slot = (slot + 1) & ((1 << MOVED_BITS) - 1))
	{
		if (g_movedDrawn->packets[slot] == packet)
			return 1;
		if (!g_movedDrawn->packets[slot])
			return 0;
	}
	return 0;
}

static int Anchored(const void* packet)
{
	const char* p = (const char*)packet;
	for (int i = 0; i < ANCHOR_SLOTS; i++)
	{
		if (g_anchors[i].side && p >= g_anchors[i].start && p < g_anchors[i].end)
			return 1;
	}
	return 0;
}

extern "C" void PsyX_Packet_Offset(const void* packet, float* dx, float* dy, int* hidden)
{
	const MovedSet* moved = &g_moved[g_movedBuilt];
	const NudgeSet* nudges = &g_nudges[g_nudgeBuilt];
	unsigned int slot;
	int i;

	*dx = *dy = 0.0f;
	*hidden = 0;
	// a drawing area: moved by the whole columns and rows alone, unless it spans the display
	const P_TAG* tag = (const P_TAG*)packet;
	const bool area = tag->code == 0xE3;
	if (area)
	{
		const u_int* code = ((const DR_AREA*)packet)->code;
		const int x0 = code[0] & 1023, y0 = (code[0] >> 10) & 1023, x1 = code[1] & 1023, y1 = (code[1] >> 10) & 1023;
		// (the frame being built is not the one shown: by its size)
		if (x1 - x0 + 1 >= activeDispEnv.disp.w && y1 - y0 + 1 >= activeDispEnv.disp.h)
			return;
	}
	slot = NudgeSlot(packet);
	for (i = 0; i < 64 && !area && nudges->packets[slot]; i++, slot = (slot + 1) & ((1 << NUDGE_BITS) - 1))
	{
		if (nudges->packets[slot] == packet)
		{
			// and the first corner's own
			const ptrdiff_t first = (const char*)&((const LINE_F2*)packet)->x0 - (const char*)packet;
			*dx = nudges->dx[slot];
			*dy = nudges->dy[slot];
			for (int k = 0; k < nudges->corners[slot]; k++)
			{
				if (nudges->cornerAt[slot][k] == first)
				{
					*dx += nudges->cornerX[slot][k];
					*dy += nudges->cornerY[slot][k];
				}
			}
			break;
		}
	}
	if (moved->begun && !Anchored(packet))
	{
		slot = MovedSlot(packet);
		for (i = 0; i < 64 && moved->packets[slot]; i++, slot = (slot + 1) & ((1 << MOVED_BITS) - 1))
		{
			if (moved->packets[slot] == packet)
			{
				*dx += moved->dx + moved->partX;
				*dy += moved->dy + moved->partY;
				*hidden = moved->hidden;
				return;
			}
		}
	}
	if (!g_anchorsOn)
		return;
	const char* p = (const char*)packet;
	for (i = 0; i < ANCHOR_SLOTS; i++)
	{
		const int side = g_anchors[i].side;
		if (side && p >= g_anchors[i].start && p < g_anchors[i].end)
		{
			*dx += (side & PSYX_ANCHOR_LEFT) ? -GR_WideMargin() : (side & PSYX_ANCHOR_RIGHT) ? GR_WideMargin() : 0;
			*dy += (side & PSYX_ANCHOR_TOP) ? -GR_TallMargin() : (side & PSYX_ANCHOR_BOTTOM) ? GR_TallMargin() : 0;
			return;
		}
	}
}

// Sets g_anchorShift and g_anchorShiftY for a packet: the margins it is moved by, if anchored, or
// the moved set's shift; and g_movedHidden
// PsyX_SetMarginPackets: the packets a game draws into a wide view's margins on purpose, which
// PsyX_SetWideKeep2D does not cut (g_marginPacket, for the packet being drawn)
#define MARGIN_SLOTS 4
static const char* g_marginStart[MARGIN_SLOTS];
static const char* g_marginEnd[MARGIN_SLOTS];
static bool g_marginPacket = false;

extern "C" void PsyX_SetMarginPackets(int slot, const void* start, const void* end)
{
	if (slot < 0 || slot >= MARGIN_SLOTS)
		return;
	g_marginStart[slot] = (const char*)start;
	g_marginEnd[slot] = (const char*)end;
}

static void AnchorShift(const void* packet)
{
	g_marginPacket = false;
	for (int i = 0; i < MARGIN_SLOTS; i++)
	{
		if ((const char*)packet >= g_marginStart[i] && (const char*)packet < g_marginEnd[i])
			g_marginPacket = true;
	}
	g_anchorShift = 0;
	g_anchorShiftY = 0;
	g_anchorPlaced = false;
	g_shiftPartX = g_shiftPartY = 0.0f;
	g_movedHidden = 0;
	NudgeFind(packet);
	DepthFind(packet);
	if (g_movedDrawn && MovedFind(packet) && !Anchored(packet))
	{
		g_anchorPlaced = true;
		g_anchorShift = g_movedDrawn->dx;
		g_anchorShiftY = g_movedDrawn->dy;
		g_shiftPartX = g_movedDrawn->partX;
		g_shiftPartY = g_movedDrawn->partY;
		g_nudgeX += g_shiftPartX;
		g_nudgeY += g_shiftPartY;
		g_movedHidden = g_movedDrawn->hidden;
		return;
	}
	if (!g_anchorsOn)
		return;

	const int m = GR_WideMargin();
	const int r = GR_TallMargin();
	if (!m && !r)
		return;

	const char* p = (const char*)packet;
	for (int i = 0; i < ANCHOR_SLOTS; i++)
	{
		const int side = g_anchors[i].side;
		if (side && p >= g_anchors[i].start && p < g_anchors[i].end)
		{
			g_anchorPlaced = true;
			g_anchorShift = (side & PSYX_ANCHOR_LEFT) ? -m : (side & PSYX_ANCHOR_RIGHT) ? m : 0;
			g_anchorShiftY = (side & PSYX_ANCHOR_TOP) ? -r : (side & PSYX_ANCHOR_BOTTOM) ? r : 0;
			return;
		}
	}
}

void DrawEnvOffset(float& ofsX, float& ofsY)
{
	if (ActiveAreaOnScreen())
	{
		// also make offset in draw dimensions range to prevent flicker
		const int x = activeDispEnv.disp.x;
		const int y = activeDispEnv.disp.y;
		ofsX = activeDrawEnv.ofs[0] - activeDispEnv.disp.x + g_anchorShift + g_nudgeX;
		ofsY = activeDrawEnv.ofs[1] - activeDispEnv.disp.y + g_anchorShiftY + g_nudgeY;
		// a hidden packet's shapes are drawn far past the screen; its drawing areas only move
		if (g_movedHidden)
			ofsY += 65536.0f;
	}
	else
	{
		ofsX = 0.0f;
		ofsY = 0.0f;
	}
}

// remaps screen coordinates to [0..1]
// without clamping
inline void ScreenCoordsToEmulator(GrVertex* vertex, int count)
{
#if USE_PGXP
	float w, h;
	DrawEnvDimensions(w, h);

	while (count--)
	{
		vertex[count].x = vertex[count].x / w - 0.5f;
		vertex[count].y = vertex[count].y / h - 0.5f;
	}
#endif
}

void LineSwapSourceVerts(VERTTYPE*& p0, VERTTYPE*& p1, unsigned char*& c0, unsigned char*& c1)
{
	// swap line coordinates for left-to-right and up-to-bottom direction
	if ((p0[0] > p1[0]) ||
		(p0[1] > p1[1] && p0[0] == p1[0]))
	{
		VERTTYPE* tmp = p0;
		p0 = p1;
		p1 = tmp;

		unsigned char* tmpCol = c0;
		c0 = c1;
		c1 = tmpCol;
	}
}

// The console's lines' width (PsyX_SetLineWidth), in its pixels; and the middle of the polyline whose
// segments are being made (its points' pixels' middles), toward which a thin line keeps (ThinLineSet)
static float g_lineWidth = 1.0f;
static bool g_lineMiddleSet = false;
static float g_lineMiddleX, g_lineMiddleY;

extern "C" void PsyX_SetLineWidth(float width)
{
	g_lineWidth = width > 1.0f ? 1.0f : width > 0.0f ? width : 1.0f;
}

extern float GR_ScreenPixel(int vertical);	// PsyX_render.cpp

static void ThinLineSet(VERTTYPE* const* points, int count)
{
	float x = 0.0f, y = 0.0f;
	for (int i = 0; i < count; i++)
	{
		x += points[i][0];
		y += points[i][1];
	}
	g_lineMiddleX = x / count + 0.5f;
	g_lineMiddleY = y / count + 0.5f;
	g_lineMiddleSet = true;
}

// Where a thin line keeps in the console's pixel cell, across it (from its first side) or at an end (from
// the cell's outer edge): next to what the line's polyline encloses, so that the corners of a box meet and
// its sides keep touching what fills it, a quarter of a pixel either way telling; else in the middle
static float ThinLineKeep(float toward, float room)
{
	if (!g_lineMiddleSet || (toward > -0.25f && toward < 0.25f))
		return room * 0.5f;
	return toward > 0.0f ? room : 0.0f;
}

// PsyX_SetWideKeep2D: what KeepSplit is told of the primitive being made besides its vertices
static bool g_primWidened = false;		// widened to the margins (WidenEdges, WidenLine)
static bool g_primProjected = false;	// a line between vertices the GTE projected (MakeLineArray)

void MakeLineArray(GrVertex* vertex, VERTTYPE* p0, VERTTYPE* p1, ushort gteidx)
{
	const VERTTYPE dx = p1[0] - p0[0];
	const VERTTYPE dy = p1[1] - p0[1];

	float ofsX, ofsY;
	DrawEnvOffset(ofsX, ofsY);

#if USE_SUBPIXEL_VERTICES
	// a line of the 3D (a wireframe), which a wide view's margins show: an end where the GTE projected a vertex
	if (GR_WideKeep2D())
	{
		float x, y, z;
		if ((Subpixel_Find(p0[0], p0[1], &x, &y, &z) && z >= 0.0f) || (Subpixel_Find(p1[0], p1[1], &x, &y, &z) && z >= 0.0f))
			g_primProjected = true;
	}
#endif

	memset(vertex, 0, sizeof(GrVertex) * 4);

	if (g_lineWidth < 1.0f)
	{
		// thin (PsyX_SetLineWidth): a band of the console's line's pixels, that wide across it and a whole
		// number of the screen's pixels, at least one; as long, less what of the end pixels it leaves
		const bool across = dx > abs((short)dy);
		const float pixel = GR_ScreenPixel(across);
		float t = floorf(g_lineWidth / pixel + 0.5f) * pixel;
		if (t < pixel)
			t = pixel;
		if (t > 1.0f)
			t = 1.0f;
		const float room = 1.0f - t;

		// a: along the line, b: across it, in the console's pixels
		const float a0 = across ? p0[0] : p0[1], a1 = across ? p1[0] : p1[1];
		const float b0 = across ? p0[1] : p0[0], b1 = across ? p1[1] : p1[0];
		const float ma = across ? g_lineMiddleX : g_lineMiddleY, mb = across ? g_lineMiddleY : g_lineMiddleX;
		const float slope = (b1 - b0) / (a1 + 1.0f - a0);

		const float e0 = ThinLineKeep(ma - (a0 + 0.5f), room);
		const float e1 = ThinLineKeep((a1 + 0.5f) - ma, room);
		const float o = ThinLineKeep(mb - (b0 + (ma - a0) * slope + 0.5f), room);

		const float s0 = a0 + e0, s1 = a1 + 1.0f - e1;
		const float c0 = b0 + e0 * slope + o, c1 = b0 + (s1 - a0) * slope + o;
		const float cornerA[4] = { s0, s1, s1, s0 };
		const float cornerB[4] = { c0, c1, c1 + t, c0 + t };
		for (int i = 0; i < 4; i++)
		{
			vertex[i].x = (across ? cornerA[i] : cornerB[i]) + ofsX;
			vertex[i].y = (across ? cornerB[i] : cornerA[i]) + ofsY;
		}
		// (the corners in the order of the console's below, across and down alike)
	}
	else if (dx > abs((short)dy)) 
	{ // horizontal
		vertex[0].x = p0[0] + ofsX;
		vertex[0].y = p0[1] + ofsY;

		vertex[1].x = p1[0] + ofsX + 1;
		vertex[1].y = p1[1] + ofsY;

		vertex[2].x = vertex[1].x;
		vertex[2].y = vertex[1].y + 1;

		vertex[3].x = vertex[0].x;
		vertex[3].y = vertex[0].y + 1;
	}
	else 
	{ // vertical
		vertex[0].x = p0[0] + ofsX;
		vertex[0].y = p0[1] + ofsY;

		vertex[1].x = p1[0] + ofsX;
		vertex[1].y = p1[1] + ofsY + 1;

		vertex[2].x = vertex[1].x + 1;
		vertex[2].y = vertex[1].y;

		vertex[3].x = vertex[0].x + 1;
		vertex[3].y = vertex[0].y;
	} // TODO diagonal line alignment

	// each end its own part of a pixel further (PsyX_Nudge_Corner): the corners 0 and 3 are p0's end
	if (g_nudgeCorners)
	{
		float ax = 0.0f, ay = 0.0f, bx = 0.0f, by = 0.0f;
		CornerNudge(p0, ax, ay);
		CornerNudge(p1, bx, by);
		vertex[0].x += ax; vertex[0].y += ay;
		vertex[3].x += ax; vertex[3].y += ay;
		vertex[1].x += bx; vertex[1].y += by;
		vertex[2].x += bx; vertex[2].y += by;
	}

#if USE_PGXP
	vertex[0].scr_h = vertex[1].scr_h = vertex[2].scr_h = vertex[3].scr_h = 0.0f;
#endif

	Trace_Corners(vertex, NULL, 2);

	ScreenCoordsToEmulator(vertex, 4);
}

#if USE_SUBPIXEL_VERTICES
// The vertices the GTE's table has at each corner of the polygon being made (Subpixel_FindAll), in
// the order of the corners, for PolygonResolve to choose from; and the vertex each corner was drawn at
// (its object and number, for the motion trace; 0 for none)
static SubpixelCandidate g_subpixelCandidates[4][SUBPIXEL_CANDIDATES];
static int g_subpixelCandidateCount[4];
static int g_subpixelOther;
static unsigned long long g_subpixelIds[4];
#endif

inline void ApplyVertexPGXP(GrVertex* v, VERTTYPE* p, float ofsX, float ofsY, ushort gteidx, int lookupOfs)
{
#if USE_SUBPIXEL_VERTICES
	// a vertex at the whole pixel where the GTE projected one this frame or the last is drawn where
	// that one fell (PolygonResolve picks which, when more than one fell there)
	g_subpixelTotal++;
	if (g_subpixelOther < 4)
	{
		const int i = g_subpixelOther;
		g_subpixelIds[i] = 0;
		g_subpixelCandidateCount[i] = g_subpixelOn ? Subpixel_FindAll(p[0], p[1], g_subpixelCandidates[i]) : 0;
		if (g_subpixelCandidateCount[i])
			g_subpixelExact++;
	}
	g_subpixelOther++;
#endif
#if USE_PGXP
	uint lookup = PGXP_LOOKUP_VALUE(p[0], p[1]);

	PGXPVData vd;
	if (gteidx != 0xffff &&
		g_cfg_pgxpTextureCorrection && 
		PGXP_GetCacheData(&vd, lookup, gteidx + lookupOfs))
	{
		v->x = vd.px;
		v->y = vd.py;
		v->z = vd.pz;

		// calculate offset for our perspective matrix based on supposed GTE transformed geometry offset
		float dispW, dispH;
		DrawEnvDimensions(dispW, dispH);

		const float gteOfsX = fmodf(vd.ofx, dispW) - dispW * 0.5f;
		const float gteOfsY = fmodf(vd.ofy, dispH) - dispH * 0.5f;

		v->ofsX = (ofsX + gteOfsX) / dispW * 2.0f;
		v->ofsY = (ofsY + gteOfsY) / dispH * 2.0f;
		v->scr_h = vd.scr_h;
	}
	else
	{
		v->scr_h = 0.0f;
		v->z = 0.0f;
	}
#endif
}

#if USE_SUBPIXEL_VERTICES
// The object a candidate belongs to: its group and object, its number left out
static inline unsigned long long CandidateObject(const SubpixelCandidate* c)
{
	return c->id >> 16;
}

static inline float CandidateDepth(const SubpixelCandidate* c)
{
	return c->z > 0.0f ? logf(c->z) : 0.0f;
}

// Each corner's vertex, of those that fell on its pixel (Subpixel_FindAll): the one of the object
// most of the polygon's corners have a vertex of; else of its group; else the one placed as the
// others were (flat or projected) whose depth, by ratio, is nearest the others'. Corners with none,
// or with only another group's, stay at their whole pixels
static void PolygonResolve(GrVertex* vertex, int count, float ofsX, float ofsY)
{
	// the group most corners have a vertex of, then its object most of them have one of
	unsigned long long best = 0;
	for (int pass = 0; pass < 2; pass++)
	{
		int bestVotes = 0;
		unsigned long long found = 0;
		for (int i = 0; i < count; i++)
		{
			for (int k = 0; k < g_subpixelCandidateCount[i]; k++)
			{
				const unsigned long long o = CandidateObject(&g_subpixelCandidates[i][k]);
				const unsigned long long key = pass == 0 ? o >> 32 : o;
				if (!o || key == found || (pass == 1 && (o >> 32) != (best >> 32)))
					continue;
				int votes = 0;
				for (int j = 0; j < count; j++)
				{
					for (int m = 0; m < g_subpixelCandidateCount[j]; m++)
					{
						const unsigned long long p = CandidateObject(&g_subpixelCandidates[j][m]);
						if (p && (pass == 0 ? p >> 32 : p) == key)
						{
							votes++;
							break;
						}
					}
				}
				if (votes > bestVotes)
				{
					found = key;
					bestVotes = votes;
				}
			}
		}
		if (!found)
			break;
		best = pass == 0 ? found << 32 : found;
	}

	// each corner's candidates: those of that object, else of its group, else all
	int choice[4], within[4];
	int left = 0;
	for (int i = 0; i < count; i++)
	{
		const int n = g_subpixelCandidateCount[i];
		within[i] = (1 << n) - 1;
		for (int pass = 0; best && pass < 2; pass++)
		{
			int set = 0;
			for (int k = 0; k < n; k++)
			{
				const unsigned long long o = CandidateObject(&g_subpixelCandidates[i][k]);
				if (pass == 0 ? o == best : (o >> 32) == (best >> 32))
					set |= 1 << k;
			}
			if (set)
			{
				within[i] = set;
				break;
			}
		}
		choice[i] = -1;
		if (within[i] && !(within[i] & (within[i] - 1)))
		{
			for (int k = 0; k < n; k++)
				if (within[i] & (1 << k))
					choice[i] = k;
		}
		else if (within[i])
			left |= 1 << i;
	}

	if (left)
	{
		// more than one (two vertices of an object, or two things, at the pixel): the one placed as
		// the corners decided were (flat or projected) whose depth, by ratio, is nearest theirs; with
		// none decided, all the vertices'
		int flat = 0, projected = 0, known = 0;
		float sum = 0.0f;
		for (int pass = 0; pass < 2 && !(flat + projected); pass++)
		{
			for (int i = 0; i < count; i++)
			{
				for (int k = 0; k < g_subpixelCandidateCount[i]; k++)
				{
					if (pass == 0 ? k != choice[i] : !(within[i] & (1 << k)))
						continue;
					const SubpixelCandidate* c = &g_subpixelCandidates[i][k];
					if (c->z < 0.0f)
						flat++;
					else
					{
						projected++;
						sum += CandidateDepth(c);
						known++;
					}
				}
			}
		}
		const int wantFlat = flat > projected;
		const float mean = known ? sum / known : 0.0f;
		for (int i = 0; i < count; i++)
		{
			if (!(left & (1 << i)))
				continue;
			float nearest = 1e30f;
			for (int k = 0; k < g_subpixelCandidateCount[i]; k++)
			{
				if (!(within[i] & (1 << k)))
					continue;
				const SubpixelCandidate* c = &g_subpixelCandidates[i][k];
				float d = (c->z < 0.0f) != wantFlat ? 1e20f : 0.0f;
				if (c->z >= 0.0f && known)
					d += fabsf(CandidateDepth(c) - mean);
				if (d < nearest)
				{
					nearest = d;
					choice[i] = k;
				}
			}
		}
	}

	for (int i = 0; i < count; i++)
	{
		if (choice[i] < 0)
			continue;
		const SubpixelCandidate* c = &g_subpixelCandidates[i][choice[i]];
		// only another group's vertex at the pixel (a corner the game placed itself between two it
		// projected): the corner stays at its whole pixel, not at another thing's vertex
		if (best && c->id && (c->id >> 48) != (best >> 32))
			continue;
		vertex[i].x = c->x + ofsX;
		vertex[i].y = c->y + ofsY;
		// projected: in the 3D scene (WidenEdges), its depth for the texture's perspective; a vertex
		// placed flat on the screen (PsyX_Subpixel_Place, depth -1) has neither, one placed flat for a
		// wide view (PsyX_Subpixel_PlaceWide, -2) the first
		if (c->z >= 0.0f)
		{
			vertex[i]._p0 = 1;
			if (g_subpixelPerspective)
				vertex[i].w = c->z;
		}
		else if (c->z < -1.5f)
			vertex[i]._p0 = 1;
		g_subpixelIds[i] = c->id;
	}
}
#endif

// textures in perspective across a polygon only when each of its corners has a depth; a polygon
// partly in the GTE's table (or not at all) is drawn as the console draws them all
static inline void PolygonDepths(GrVertex* vertex, int count, float ofsX, float ofsY)
{
#if USE_SUBPIXEL_VERTICES
	if (g_subpixelOther == count)
		PolygonResolve(vertex, count, ofsX, ofsY);
	g_subpixelOther = 0;
	g_subpixelPolygons++;
	for (int i = 0; i < count; i++)
	{
		if (vertex[i].w <= 0.0f)
		{
			for (int j = 0; j < count; j++)
			{
				if (vertex[j].w > 0.0f)
				{
					g_subpixelPartialPolygons++;
					break;
				}
			}
			for (int j = 0; j < count; j++)
				vertex[j].w = 0.0f;
			return;
		}
	}
	g_subpixelPerspectivePolygons++;
#endif
}

void MakeVertexTriangle(GrVertex* vertex, VERTTYPE* p0, VERTTYPE* p1, VERTTYPE* p2, ushort gteidx)
{
	assert(p0);
	assert(p1);
	assert(p2);

	float ofsX, ofsY;
	DrawEnvOffset(ofsX, ofsY);

	memset(vertex, 0, sizeof(GrVertex) * 3);

	vertex[0].x = p0[0] + ofsX;
	vertex[0].y = p0[1] + ofsY;

	vertex[1].x = p1[0] + ofsX;
	vertex[1].y = p1[1] + ofsY;

	vertex[2].x = p2[0] + ofsX;
	vertex[2].y = p2[1] + ofsY;

	CornerNudge(p0, vertex[0].x, vertex[0].y);
	CornerNudge(p1, vertex[1].x, vertex[1].y);
	CornerNudge(p2, vertex[2].x, vertex[2].y);

#if USE_SUBPIXEL_VERTICES
	g_subpixelOther = 0;
#endif
	ApplyVertexPGXP(&vertex[0], p0, ofsX, ofsY, gteidx, -2);
	ApplyVertexPGXP(&vertex[1], p1, ofsX, ofsY, gteidx, -1);
	ApplyVertexPGXP(&vertex[2], p2, ofsX, ofsY, gteidx, 0);
	PolygonDepths(vertex, 3, ofsX, ofsY);
#if USE_SUBPIXEL_VERTICES
	Trace_Corners(vertex, g_subpixelIds, 3);
#else
	Trace_Corners(vertex, NULL, 3);
#endif

	ScreenCoordsToEmulator(vertex, 3);
}

void MakeVertexQuad(GrVertex* vertex, VERTTYPE* p0, VERTTYPE* p1, VERTTYPE* p2, VERTTYPE* p3, ushort gteidx)
{
	assert(p0);
	assert(p1);
	assert(p2);
	assert(p3);

	float ofsX, ofsY;
	DrawEnvOffset(ofsX, ofsY);

	memset(vertex, 0, sizeof(GrVertex) * 4);

	vertex[0].x = p0[0] + ofsX;
	vertex[0].y = p0[1] + ofsY;

	vertex[1].x = p1[0] + ofsX;
	vertex[1].y = p1[1] + ofsY;

	vertex[2].x = p2[0] + ofsX;
	vertex[2].y = p2[1] + ofsY;

	vertex[3].x = p3[0] + ofsX;
	vertex[3].y = p3[1] + ofsY;

	CornerNudge(p0, vertex[0].x, vertex[0].y);
	CornerNudge(p1, vertex[1].x, vertex[1].y);
	CornerNudge(p2, vertex[2].x, vertex[2].y);
	CornerNudge(p3, vertex[3].x, vertex[3].y);

#if USE_SUBPIXEL_VERTICES
	g_subpixelOther = 0;
#endif
	ApplyVertexPGXP(&vertex[0], p0, ofsX, ofsY, gteidx, -3);
	ApplyVertexPGXP(&vertex[1], p1, ofsX, ofsY, gteidx, -2);
	ApplyVertexPGXP(&vertex[2], p2, ofsX, ofsY, gteidx, -1);
	ApplyVertexPGXP(&vertex[3], p3, ofsX, ofsY, gteidx, 0);
	PolygonDepths(vertex, 4, ofsX, ofsY);
#if USE_SUBPIXEL_VERTICES
	Trace_Corners(vertex, g_subpixelIds, 4);
#else
	Trace_Corners(vertex, NULL, 4);
#endif

	ScreenCoordsToEmulator(vertex, 4);
}

void MakeVertexRect(GrVertex* vertex, VERTTYPE* p0, short w, short h, ushort gteidx)
{
	assert(p0);

	float ofsX, ofsY;
	DrawEnvOffset(ofsX, ofsY);

	memset(vertex, 0, sizeof(GrVertex) * 4);

	vertex[0].x = p0[0] + ofsX;
	vertex[0].y = p0[1] + ofsY;

	vertex[1].x = vertex[0].x;
	vertex[1].y = vertex[0].y + h;

	vertex[2].x = vertex[0].x + w;
	vertex[2].y = vertex[0].y + h;

	vertex[3].x = vertex[0].x + w;
	vertex[3].y = vertex[0].y;

#if USE_PGXP
	vertex[0].scr_h = vertex[1].scr_h = vertex[2].scr_h = vertex[3].scr_h = 0.0f;
#endif

	Trace_Corners(vertex, NULL, 1);

	ScreenCoordsToEmulator(vertex, 4);
}

// PsyX_SetWideKeep2D: in a wide view's drawing area that spans the display, which is not cut at its edges
// so that the 3D reaches the margins, a 2D primitive (none of its corners projected) that reaches past the
// display, and was not widened to the margins (WidenEdges, WidenLine), is cut at the area, as the console
// cut it: its split is kept (GR_SetupClipMode). Called for each primitive once its vertices are made, at
// g_vertexIndex, before they are counted: a split is started here when the primitive is kept and the
// current split's is not, or the other way round
static unsigned int g_keptCount = 0;	// since the start (PsyX_WideKeep2DCounts)
static unsigned int g_widenedCount = 0;
static unsigned int g_projectedCount = 0;

extern "C" void PsyX_WideKeep2DCounts(unsigned int* cut, unsigned int* widened, unsigned int* projected)
{
	*cut = g_keptCount;
	*widened = g_widenedCount;
	*projected = g_projectedCount;
}

static void KeepSplit(const GrVertex* vertex, int count)
{
	bool kept = false;
	const bool keep = GR_WideKeep2D();
	if (keep && !g_primWidened && !g_marginPacket && !g_anchorPlaced && ActiveAreaOnScreen())
	{
		const float w = (float)activeDispEnv.disp.w;
		const float h = (float)activeDispEnv.disp.h;
		bool projected = false, past = false;
		for (int i = 0; i < count; i++)
		{
			if (vertex[i]._p0)
				projected = true;
			if (vertex[i].x < 0.0f || vertex[i].x > w || vertex[i].y < 0.0f || vertex[i].y > h)
				past = true;
		}
		kept = past && !projected && !g_primProjected;
		if (past && (projected || g_primProjected))
			g_projectedCount++;
	}
	g_primProjected = false;
	if (g_primWidened && keep)
		g_widenedCount++;
	g_primWidened = false;
	if (kept)
		g_keptCount++;

	GPUDrawSplit& cur = g_splits[g_splitIndex];
	if (cur.kept == kept)
		return;
	if (cur.startVertex == g_vertexIndex)
	{
		cur.kept = kept;
		return;
	}
	if (g_splitIndex + 1 >= MAX_DRAW_SPLITS)
		return;
	cur.numVerts = g_vertexIndex - cur.startVertex;
	GPUDrawSplit& split = g_splits[++g_splitIndex];
	split = cur;
	split.kept = kept;
	split.startVertex = g_vertexIndex;
	split.numVerts = 0;
}

static void WidenEdges(GrVertex* vertex, int count);

void MakeTexcoordQuad(GrVertex* vertex, unsigned char* uv0, unsigned char* uv1, unsigned char* uv2, unsigned char* uv3, short page, short clut, unsigned char dither)
{
	assert(uv0);
	assert(uv1);
	assert(uv2);
	assert(uv3);

	const unsigned char bright = 2;

	vertex[0].u = uv0[0];
	vertex[0].v = uv0[1];
	vertex[0].bright = bright;
	vertex[0].dither = dither;
	vertex[0].page = page;
	vertex[0].clut = clut;

	vertex[1].u = uv1[0];
	vertex[1].v = uv1[1];
	vertex[1].bright = bright;
	vertex[1].dither = dither;
	vertex[1].page = page;
	vertex[1].clut = clut;

	vertex[2].u = uv2[0];
	vertex[2].v = uv2[1];
	vertex[2].bright = bright;
	vertex[2].dither = dither;
	vertex[2].page = page;
	vertex[2].clut = clut;

	vertex[3].u = uv3[0];
	vertex[3].v = uv3[1];
	vertex[3].bright = bright;
	vertex[3].dither = dither;
	vertex[3].page = page;
	vertex[3].clut = clut;
	Trace_Texcoords(vertex, 4);
	// PsyX_SetWideKeep2D: a quad textured from one texel (its coordinates no further apart than one) is a
	// plain fill, which a wide view's margins go on with as an untextured shape's (WidenEdges)
	if (GR_WideKeep2D())
	{
		int u0 = 255, u1 = 0, v0 = 255, v1 = 0;
		for (int i = 0; i < 4; i++)
		{
			u0 = vertex[i].u < u0 ? vertex[i].u : u0;
			u1 = vertex[i].u > u1 ? vertex[i].u : u1;
			v0 = vertex[i].v < v0 ? vertex[i].v : v0;
			v1 = vertex[i].v > v1 ? vertex[i].v : v1;
		}
		if (u1 - u0 <= 1 && v1 - v0 <= 1)
			WidenEdges(vertex, 4);
	}
	KeepSplit(vertex, 4);
	/*
	if (g_cfg_bilinearFiltering)
	{
		vertex[0].tcx = -1;
		vertex[0].tcy = -1;

		vertex[1].tcx = -1;
		vertex[1].tcy = -1;

		vertex[2].tcx = -1;
		vertex[2].tcy = -1;

		vertex[3].tcx = -1;
		vertex[3].tcy = -1;
	}*/
}

void MakeTexcoordTriangle(GrVertex* vertex, unsigned char* uv0, unsigned char* uv1, unsigned char* uv2, short page, short clut, unsigned char dither)
{
	assert(uv0);
	assert(uv1);
	assert(uv2);

	const unsigned char bright = 2;

	vertex[0].u = uv0[0];
	vertex[0].v = uv0[1];
	vertex[0].bright = bright;
	vertex[0].dither = dither;
	vertex[0].page = page;
	vertex[0].clut = clut;

	vertex[1].u = uv1[0];
	vertex[1].v = uv1[1];
	vertex[1].bright = bright;
	vertex[1].dither = dither;
	vertex[1].page = page;
	vertex[1].clut = clut;

	vertex[2].u = uv2[0];
	vertex[2].v = uv2[1];
	vertex[2].bright = bright;
	vertex[2].dither = dither;
	vertex[2].page = page;
	vertex[2].clut = clut;
	Trace_Texcoords(vertex, 3);
	KeepSplit(vertex, 3);
	/*
	if (g_cfg_bilinearFiltering)
	{
		vertex[0].tcx = -1;
		vertex[0].tcy = -1;

		vertex[1].tcx = -1;
		vertex[1].tcy = -1;

		vertex[2].tcx = -1;
		vertex[2].tcy = -1;

		vertex[3].tcx = -1;
		vertex[3].tcy = -1;
	}*/
}

void MakeTexcoordRect(GrVertex* vertex, unsigned char* uv, short page, short clut, short w, short h)
{
	assert(uv);

	// the far edge, at most the page's (MakeSprite splits a rectangle reaching past it, as it wraps on the console);
	// the page's edge itself, 256, is past what a vertex's byte holds: 255 there, and the last texel's width
	// through tcx and tcy (in half texels), else the rectangle's last column or row is never drawn
	int u1 = int(uv[0]) + w;
	int v1 = int(uv[1]) + h;
	char ex = 0, ey = 0;
	if (u1 > TPAGE_WIDTH) u1 = TPAGE_WIDTH;
	if (v1 > TPAGE_HEIGHT) v1 = TPAGE_HEIGHT;
	if (u1 == TPAGE_WIDTH) { u1 = TPAGE_WIDTH - 1; ex = 2; }
	if (v1 == TPAGE_HEIGHT) { v1 = TPAGE_HEIGHT - 1; ey = 2; }

	// bilinear filtering samples half a texel in
	const char e = g_cfg_bilinearFiltering ? -1 : 0;

	const unsigned char bright = 2;
	const unsigned char dither = 0;

	vertex[0].u = uv[0];
	vertex[0].v = uv[1];
	vertex[0].tcx = e;
	vertex[0].tcy = e;

	vertex[1].u = uv[0];
	vertex[1].v = v1;
	vertex[1].tcx = e;
	vertex[1].tcy = e + ey;

	vertex[2].u = u1;
	vertex[2].v = v1;
	vertex[2].tcx = e + ex;
	vertex[2].tcy = e + ey;

	vertex[3].u = u1;
	vertex[3].v = uv[1];
	vertex[3].tcx = e + ex;
	vertex[3].tcy = e;

	for (int i = 0; i < 4; i++)
	{
		vertex[i].bright = bright;
		vertex[i].dither = dither;
		vertex[i].page = page;
		vertex[i].clut = clut;
	}

	Trace_Texcoords(vertex, 1);
	KeepSplit(vertex, 4);
}

void MakeTexcoordLineZero(GrVertex* vertex, unsigned char dither)
{
	const unsigned char bright = 1;

	vertex[0].u = 0;
	vertex[0].v = 0;
	vertex[0].bright = bright;
	vertex[0].dither = dither;
	vertex[0].page = 0;
	vertex[0].clut = 0;

	vertex[1].u = 0;
	vertex[1].v = 0;
	vertex[1].bright = bright;
	vertex[1].dither = dither;
	vertex[1].page = 0;
	vertex[1].clut = 0;

	vertex[2].u = 0;
	vertex[2].v = 0;
	vertex[2].bright = bright;
	vertex[2].dither = dither;
	vertex[2].page = 0;
	vertex[2].clut = 0;

	vertex[3].u = 0;
	vertex[3].v = 0;
	vertex[3].bright = bright;
	vertex[3].dither = dither;
	vertex[3].page = 0;
	vertex[3].clut = 0;

	KeepSplit(vertex, 4);
}

// With a wide view (PsyX_SetWideView), an untextured shape none of whose corners was projected, drawn on
// screen (a clear, a sky, a fade over the frame), has the corners at or past the display's edges moved out
// by the margins, so it covers them as it covered the display. The 3D scene needs nothing: its polygons
// are projected past the edges as they are
#define WIDEN_LEAST	8.0f	// the console's pixels a shape spans along a side to be widened along it

static void WidenEdges(GrVertex* vertex, int count)
{
#if USE_SUBPIXEL_VERTICES
	const int m = GR_WideMargin();
	const int r = GR_TallMargin();
	if ((!m && !r) || g_anchorPlaced || !ActiveAreaOnScreen())
		return;

	for (int i = 0; i < count; i++)
	{
		if (vertex[i]._p0)
			return;
	}

	const float w = (float)activeDispEnv.disp.w;
	const float h = (float)activeDispEnv.disp.h;
	// PsyX_SetWideKeep2D: a shape goes on to the margins only along a side it is a fill along, not a thin
	// bar at the display's edge (a frame's or a grid's line: two pixels wide at the right edge, which would
	// become a block as wide as the margin)
	int across = m, down = r;
	if (GR_WideKeep2D())
	{
		float x0 = vertex[0].x, x1 = vertex[0].x, y0 = vertex[0].y, y1 = vertex[0].y;
		for (int i = 1; i < count; i++)
		{
			x0 = vertex[i].x < x0 ? vertex[i].x : x0;
			x1 = vertex[i].x > x1 ? vertex[i].x : x1;
			y0 = vertex[i].y < y0 ? vertex[i].y : y0;
			y1 = vertex[i].y > y1 ? vertex[i].y : y1;
		}
		if (x1 - x0 < WIDEN_LEAST)
			across = 0;
		if (y1 - y0 < WIDEN_LEAST)
			down = 0;
	}
	for (int i = 0; i < count; i++)
	{
		if ((across && (vertex[i].x <= 0.0f || vertex[i].x >= w)) || (down && (vertex[i].y <= 0.0f || vertex[i].y >= h)))
			g_primWidened = true;
		if (vertex[i].x <= 0.0f)
			vertex[i].x -= across;
		else if (vertex[i].x >= w)
			vertex[i].x += across;
		if (vertex[i].y <= 0.0f)
			vertex[i].y -= down;
		else if (vertex[i].y >= h)
			vertex[i].y += down;
	}
#endif
}

// PsyX_SetWideKeep2D: a horizontal line drawn to the display's left or right edge goes on to the margin's
// edge, and a vertical one drawn to its top or bottom to the rows', as WidenEdges widens a shape: p0 and p1
// (from left to right, or top to bottom: LineSwapSourceVerts) point at copies in w0 and w1 if so
static void WidenLine(VERTTYPE*& p0, VERTTYPE*& p1, VERTTYPE* w0, VERTTYPE* w1)
{
	if (!GR_WideKeep2D() || g_anchorPlaced || !ActiveAreaOnScreen())
		return;

	float ofsX, ofsY;
	DrawEnvOffset(ofsX, ofsY);
	const int m = GR_WideMargin();
	const int r = GR_TallMargin();
	const float w = (float)activeDispEnv.disp.w;
	const float h = (float)activeDispEnv.disp.h;
	w0[0] = p0[0]; w0[1] = p0[1];
	w1[0] = p1[0]; w1[1] = p1[1];
	bool widened = false;
	if (p0[1] == p1[1] && m)
	{
		if (p0[0] + ofsX <= 0.0f) { w0[0] -= m; widened = true; }
		if (p1[0] + ofsX >= w - 1.0f) { w1[0] += m; widened = true; }
	}
	else if (p0[0] == p1[0] && r)
	{
		if (p0[1] + ofsY <= 0.0f) { w0[1] -= r; widened = true; }
		if (p1[1] + ofsY >= h - 1.0f) { w1[1] += r; widened = true; }
	}
	if (!widened)
		return;
	p0 = w0;
	p1 = w1;
	g_primWidened = true;
}

void MakeTexcoordTriangleZero(GrVertex* vertex, unsigned char dither)
{
	const unsigned char bright = 1;

	vertex[0].u = 0;
	vertex[0].v = 0;
	vertex[0].bright = bright;
	vertex[0].dither = dither;
	vertex[0].page = 0;
	vertex[0].clut = 0;

	vertex[1].u = 0;
	vertex[1].v = 0;
	vertex[1].bright = bright;
	vertex[1].dither = dither;
	vertex[1].page = 0;
	vertex[1].clut = 0;

	vertex[2].u = 0;
	vertex[2].v = 0;
	vertex[2].bright = bright;
	vertex[2].dither = dither;
	vertex[2].page = 0;
	vertex[2].clut = 0;

	WidenEdges(vertex, 3);
	KeepSplit(vertex, 3);
}

void MakeTexcoordQuadZero(GrVertex* vertex, unsigned char dither)
{
	const unsigned char bright = 1;

	vertex[0].u = 0;
	vertex[0].v = 0;
	vertex[0].bright = bright;
	vertex[0].dither = dither;
	vertex[0].page = 0;
	vertex[0].clut = 0;

	vertex[1].u = 0;
	vertex[1].v = 0;
	vertex[1].bright = bright;
	vertex[1].dither = dither;
	vertex[1].page = 0;
	vertex[1].clut = 0;

	vertex[2].u = 0;
	vertex[2].v = 0;
	vertex[2].bright = bright;
	vertex[2].dither = dither;
	vertex[2].page = 0;
	vertex[2].clut = 0;

	vertex[3].u = 0;
	vertex[3].v = 0;
	vertex[3].bright = bright;
	vertex[3].dither = dither;
	vertex[3].page = 0;
	vertex[3].clut = 0;

	WidenEdges(vertex, 4);
	KeepSplit(vertex, 4);
}

void MakeColourNoShade(GrVertex* vertex, int n)
{
	--n;
	while (n >= 0)
	{
		vertex[n].r = 128;
		vertex[n].g = 128;
		vertex[n].b = 128;
		vertex[n].a = 255;
		--n;
	}
}

void MakeColourLine(GrVertex* vertex, bool shadeTexOn, unsigned char* col0, unsigned char* col1)
{
	if (!shadeTexOn)
	{
		MakeColourNoShade(vertex, 4);
		return;
	}
	assert(col0);
	assert(col1);

	vertex[0].r = col0[0];
	vertex[0].g = col0[1];
	vertex[0].b = col0[2];
	vertex[0].a = 255;

	vertex[1].r = col1[0];
	vertex[1].g = col1[1];
	vertex[1].b = col1[2];
	vertex[1].a = 255;

	vertex[2].r = col1[0];
	vertex[2].g = col1[1];
	vertex[2].b = col1[2];
	vertex[2].a = 255;

	vertex[3].r = col0[0];
	vertex[3].g = col0[1];
	vertex[3].b = col0[2];
	vertex[3].a = 255;
}

void MakeColourTriangle(GrVertex* vertex, bool shadeTexOn, unsigned char* col0, unsigned char* col1, unsigned char* col2)
{
	if (!shadeTexOn)
	{
		MakeColourNoShade(vertex, 3);
		return;
	}

	assert(col0);
	assert(col1);
	assert(col2);

	vertex[0].r = col0[0];
	vertex[0].g = col0[1];
	vertex[0].b = col0[2];
	vertex[0].a = 255;

	vertex[1].r = col1[0];
	vertex[1].g = col1[1];
	vertex[1].b = col1[2];
	vertex[1].a = 255;

	vertex[2].r = col2[0];
	vertex[2].g = col2[1];
	vertex[2].b = col2[2];
	vertex[2].a = 255;
}

void MakeColourQuad(GrVertex* vertex, bool shadeTexOn, unsigned char* col0, unsigned char* col1, unsigned char* col2, unsigned char* col3)
{
	if (!shadeTexOn)
	{
		MakeColourNoShade(vertex, 4);
		return;
	}

	assert(col0);
	assert(col1);
	assert(col2);
	assert(col3);

	vertex[0].r = col0[0];
	vertex[0].g = col0[1];
	vertex[0].b = col0[2];
	vertex[0].a = 255;

	vertex[1].r = col1[0];
	vertex[1].g = col1[1];
	vertex[1].b = col1[2];
	vertex[1].a = 255;

	vertex[2].r = col2[0];
	vertex[2].g = col2[1];
	vertex[2].b = col2[2];
	vertex[2].a = 255;

	vertex[3].r = col3[0];
	vertex[3].g = col3[1];
	vertex[3].b = col3[2];
	vertex[3].a = 255;
}

void TriangulateQuad()
{
	/*
	Triangulate like this:

	v0--v1
	|  / |
	| /  |
	v2--v3

	NOTE: v2 swapped with v3 during primitive parsing but it not shown here
	*/

	g_vertexBuffer[g_vertexIndex + 4] = g_vertexBuffer[g_vertexIndex + 3];

	g_vertexBuffer[g_vertexIndex + 5] = g_vertexBuffer[g_vertexIndex + 2];
	g_vertexBuffer[g_vertexIndex + 2] = g_vertexBuffer[g_vertexIndex + 3];
	g_vertexBuffer[g_vertexIndex + 3] = g_vertexBuffer[g_vertexIndex + 1];
}

//------------------------------------------------------------------------------------------------------------------------

// What the split of a mesh's polygon being added has that no other does (ProcessMesh sets them for
// its polygon and clears them after): its depth test, and its pixels drawn by the fragment's share
static int g_splitDepth = 0;
static bool g_splitCoverage = false;
static bool g_splitVector = false;		// a vector shape's (VectorPrimitive): drawn from the shapes' masks
static unsigned int g_splitShade = 0;	// shaded per pixel (PsyX_Mesh_Normals, PsyX_Mesh_Fog): the shade
// The depths are to be cleared before the first depth-tested split drawn: a table has been parsed since
static bool g_meshDepthFresh = false;

static void AddSplit(bool semiTrans, bool textured)
{
	int tpage = activeDrawEnv.tpage;
	GPUDrawSplit& curSplit = g_splits[g_splitIndex];

	BlendMode blendMode = semiTrans ? GET_TPAGE_BLEND(tpage) : g_splitCoverage ? BM_COVERAGE : BM_NONE;
	TexFormat texFormat = GET_TPAGE_FORMAT(tpage);
	TextureID textureId = textured ? g_vramTexture : g_whiteTexture;

	if (textured && overrideTexture != 0)
	{
		// override texture format, zero tpage
		texFormat = TF_32_BIT_RGBA;
		textureId = overrideTexture;
	}
	if (g_splitVector)
	{
		texFormat = TF_VECTOR;
		textureId = Vector_Texture();
	}

	// FIXME: compare drawing environment too?
	if (curSplit.blendMode == blendMode &&
		curSplit.texFormat == texFormat &&
		curSplit.textureId == textureId &&
		curSplit.drawPrimMode == g_DrawPrimMode &&
		curSplit.depthMode == g_splitDepth &&
		curSplit.shade == g_splitShade &&
		curSplit.drawenv.clip.x == activeDrawEnv.clip.x &&
		curSplit.drawenv.clip.y == activeDrawEnv.clip.y &&
		curSplit.drawenv.clip.w == activeDrawEnv.clip.w &&
		curSplit.drawenv.clip.h == activeDrawEnv.clip.h &&
		curSplit.drawenv.dfe == activeDrawEnv.dfe &&
		curSplit.areaAnchored == (g_areaAnchored != 0) &&
		curSplit.areaPartX == g_areaPartX && curSplit.areaPartY == g_areaPartY &&
		curSplit.debugText == currentSplitDebugText)
	{
		return;
	}

	curSplit.numVerts = g_vertexIndex - curSplit.startVertex;

	if (g_splitIndex + 1 >= MAX_DRAW_SPLITS)
	{
		eprinterr("MAX_DRAW_SPLITS reached (too many blend modes, texture formats, drawEnv clip rects, dfe switches), expect rendering errors\n");
		return;
	}

	GPUDrawSplit& split = g_splits[++g_splitIndex];
	split.blendMode = blendMode;
	split.texFormat = texFormat;
	split.textureId = textureId;
	split.drawPrimMode = g_DrawPrimMode;
	split.depthMode = g_splitDepth;
	split.shade = g_splitShade;
	split.areaAnchored = g_areaAnchored != 0;
	split.areaPartX = g_areaPartX;
	split.areaPartY = g_areaPartY;
	split.kept = false;
	split.drawenv = activeDrawEnv;
	split.dispenv = activeDispEnv;
	split.debugText = currentSplitDebugText;

	split.drawenv.tw.w = overrideTextureWidth;
	split.drawenv.tw.h = overrideTextureHeight;

	split.startVertex = g_vertexIndex;
	split.numVerts = 0;
}

// A polygon of the depth sets (PsyX_Depth_Add) drawn by its depths: its split depth-tested, as a mesh's
// (DepthBegin, before AddSplit), and once its vertices are made, each given the depth it is tested by,
// its own (the GTE's, which the vertex's position is scaled by) times one less the packet's nearer. One
// with a corner not projected has no depth there: its split started again, drawn by the table's order
static inline void DepthBegin()
{
	g_splitDepth = GR_MeshDepthAvailable() ? g_depthMode : 0;
}

static void DepthEnd(GrVertex* vertex, int count, bool semiTrans, bool textured, bool coverage)
{
	if (!g_splitDepth)
		return;
	bool solid = true;
#if USE_SUBPIXEL_VERTICES
	for (int i = 0; i < count; i++)
	{
		if (!(vertex[i].w > 0.0f))
			solid = false;
	}
#else
	solid = false;
#endif
	if (solid)
	{
		for (int i = 0; i < count; i++)
			vertex[i].depth = 1.0f - g_depthNearer;
		g_depthCounts[0]++;
		Trace_Depth();
	}
	else
	{
		g_splitDepth = 0;
		g_splitCoverage = coverage;
		AddSplit(semiTrans, textured);
		g_splitCoverage = false;
		g_depthCounts[1]++;
	}
	g_splitDepth = 0;
}

void DrawSplit(const GPUDrawSplit& split)
{
	if(split.debugText)
		GR_PushDebugLabel(split.debugText);

	GR_SetStencilMode(split.drawPrimMode);	// draw with mask 0x16

	GR_SetTexture(split.textureId, split.texFormat);

	if (split.texFormat == TF_32_BIT_RGBA)
		GR_SetOverrideTextureSize(split.drawenv.tw.w, split.drawenv.tw.h);
	else if (split.texFormat == TF_VECTOR)
		GR_SetOverrideTextureSize(VECTOR_ATLAS_SIZE, VECTOR_ATLAS_SIZE);

	const bool drawOnScreen = split.areaAnchored || DrawEnvOnScreen(split.drawenv, split.dispenv);
	GR_SetupClipMode(&split.drawenv.clip, split.areaPartX, split.areaPartY, drawOnScreen, split.kept);
	GR_SetOffscreenState(&split.drawenv.clip, !drawOnScreen);

	GR_SetBlendMode(split.blendMode);
	GR_SetBlendKind(split.blendMode);

	// depth-tested meshes (PsyX_Mesh_Depth): among themselves, the table's alone
	if (split.depthMode && g_meshDepthFresh)
	{
		GR_ClearMeshDepth();
		g_meshDepthFresh = false;
	}
	GR_SetMeshDepth(split.depthMode);

	// meshes shaded per pixel (PsyX_Mesh_Normals, PsyX_Mesh_Fog)
	GR_SetMeshShade(split.shade ? Mesh_Shade(split.shade) : NULL);

	GR_DrawTriangles(split.startVertex, split.numVerts / 3);

	if (split.debugText)
		GR_PopDebugLabel();
}

// 2D primitives' textures sharp (PsyX_SetSharp2D). A 2D primitive is a textured rectangle (SPRT, SPRT_8,
// SPRT_16) or a textured quad (POLY_FT4, POLY_GT4) that is an upright rectangle of the screen with an
// upright rectangle of its texture on it, turned by quarters or mirrored or not, none of its corners one
// the GTE projected (Subpixel_FindAll); drawn on screen, from VRAM. One that is not see-through is in a
// split drawn by its fragments' shares (BM_COVERAGE), as a mesh's averaged texture is
static bool g_sharp2D = false;
static unsigned int g_sharp2DDrawn = 0;	// primitives made sharp since the start (PsyX_Sharp2DCount)

extern "C" void PsyX_SetSharp2D(int on)
{
	g_sharp2D = on != 0;
}

extern "C" int PsyX_Sharp2DAvailable(void)
{
	return GR_Sharp2DAvailable();
}

extern "C" unsigned int PsyX_Sharp2DCount(void)
{
	return g_sharp2DDrawn;
}

// 2D pictures filtered (PsyX_SetPictureFilter): the vertices' code for a 2D primitive of w by h texels
// (6 blended, 7 doubled), or 0: not a picture, or no filter
static int g_pictureFilter = 0;
static unsigned int g_picturesDrawn = 0;
extern int g_rgbaFilter;	// PsyX_render.cpp
static unsigned int g_rgbaFiltered = 0;

extern "C" void PsyX_SetPictureFilter(int mode)
{
	g_pictureFilter = mode == PSYX_PICTURE_SMOOTH || mode == PSYX_PICTURE_SCALE2X ? mode : 0;
}

extern "C" unsigned int PsyX_PictureFilterCount(void)
{
	return g_picturesDrawn;
}

extern "C" unsigned int PsyX_RGBAFilterCount(void)
{
	return g_rgbaFiltered;
}

static int PictureCode(int w, int h)
{
	if (!g_pictureFilter || w < 16 || h < 16 || !GR_Sharp2DAvailable() || overrideTexture != 0 || !ActiveAreaOnScreen())
		return 0;
	return g_pictureFilter == PSYX_PICTURE_SMOOTH ? 6 : 7;
}

static bool SharpActive()
{
	return g_sharp2D && GR_Sharp2DAvailable() && overrideTexture == 0 && ActiveAreaOnScreen();
}

// Whether a quad's corners (in the packet's order: two rows of two) are such a rectangle
static bool SharpQuad(const VERTTYPE* p0, const VERTTYPE* p1, const VERTTYPE* p2, const VERTTYPE* p3,
	const unsigned char* uv0, const unsigned char* uv1, const unsigned char* uv2, const unsigned char* uv3)
{
	if (!SharpActive() && !PictureCode(256, 256))
		return false;
	// the screen's: 0 and 1 a row, or 0 and 1 a column
	const bool rows = p0[1] == p1[1] && p2[1] == p3[1] && p0[0] == p2[0] && p1[0] == p3[0];
	const bool columns = p0[0] == p1[0] && p2[0] == p3[0] && p0[1] == p2[1] && p1[1] == p3[1];
	if (!rows && !columns)
		return false;
	// the texture's, either way
	return (uv0[1] == uv1[1] && uv2[1] == uv3[1] && uv0[0] == uv2[0] && uv1[0] == uv3[0]) ||
		(uv0[0] == uv1[0] && uv2[0] == uv3[0] && uv0[1] == uv2[1] && uv1[1] == uv3[1]);
}

// Marks the four vertices of a primitive made (before TriangulateQuad) as a sharp 2D one's, its texels
// u0 to u1 and v0 to v1, the last included
static void MarkSharp(GrVertex* vertex, int u0, int v0, int u1, int v1, int code = 5)
{
	if (code == 5)
		g_sharp2DDrawn++;
	else
		g_picturesDrawn++;
	for (int i = 0; i < 4; i++)
	{
		vertex[i]._p1 = (char)code;
		vertex[i].fu0 = (unsigned char)u0;
		vertex[i].fv0 = (unsigned char)v0;
		vertex[i].fu1 = (unsigned char)u1;
		vertex[i].fv1 = (unsigned char)v1;
	}
}

// A quad's, by its corners' places in the texture: less the last column and row (corners at 0 and 16
// draw the texels 0 to 15; what is beside them in VRAM begins at 16). Not one with a corner the GTE
// projected: a polygon of the 3D scene that happens to be upright
static void MarkSharpQuad(GrVertex* vertex, bool picture = false)
{
	int u0 = 255, v0 = 255, u1 = 0, v1 = 0;
	for (int i = 0; i < 4; i++)
	{
		if (vertex[i]._p0)
			return;
		if (u0 > vertex[i].u) u0 = vertex[i].u;
		if (v0 > vertex[i].v) v0 = vertex[i].v;
		if (u1 < vertex[i].u) u1 = vertex[i].u;
		if (v1 < vertex[i].v) v1 = vertex[i].v;
	}
	if (u1 > u0) u1--;
	if (v1 > v0) v1--;
	// a picture (PsyX_SetPictureFilter) by its texels' size
	const int code = picture ? PictureCode(u1 - u0 + 1, v1 - v0 + 1) : 0;
	if (!code && !SharpActive())
		return;
	MarkSharp(vertex, u0, v0, u1, v1, code ? code : 5);
}

extern int g_dbg_polygonSelected;

static void Between_BatchHook();
static int g_betOpenScene();
static int g_betOpenSceneSet(int scene);

// A texture or palette drawn from where a frame was stored (GR_StoreFrameBuffer) and not read back yet: it
// is read back, and VRAM's texture has it, before the splits are drawn (their vertices in vertices). Each triangle's texels and palette, by its corners' places in the texture
static void FetchSampled(const GrVertex* vertices, const GPUDrawSplit* splits, int count)
{
	if (!GR_VRAMStaleAt(0, 0, VRAM_WIDTH, VRAM_HEIGHT))
		return;
	bool fetched = false;
	for (int i = 0; i < count; i++)
	{
		const GPUDrawSplit& split = splits[i];
		if (split.textureId != g_vramTexture || split.texFormat > TF_16_BIT)
			continue;
		// a texel's place in VRAM: 4, 2 or 1 a column
		const int shift = split.texFormat == TF_4_BIT ? 2 : split.texFormat == TF_8_BIT ? 1 : 0;
		const int entries = split.texFormat == TF_4_BIT ? 16 : split.texFormat == TF_8_BIT ? 256 : 0;
		for (int v = split.startVertex; v + 2 < split.startVertex + split.numVerts; v += 3)
		{
			const GrVertex* t = &vertices[v];
			const int page = (int)t->page, clut = (int)t->clut;
			int u0 = t[0].u, u1 = t[0].u, v0 = t[0].v, v1 = t[0].v;
			for (int k = 1; k < 3; k++)
			{
				u0 = t[k].u < u0 ? t[k].u : u0;
				u1 = t[k].u > u1 ? t[k].u : u1;
				v0 = t[k].v < v0 ? t[k].v : v0;
				v1 = t[k].v > v1 ? t[k].v : v1;
			}
			const int px = (page & 15) * 64 + (u0 >> shift), py = (page >> 4) * 256 + v0;
			const int pw = ((u1 - u0) >> shift) + 1, ph = v1 - v0 + 1;
			if (GR_VRAMStaleAt(px, py, pw, ph))
			{
				GR_VRAMFetch(px, py, pw, ph);
				fetched = true;
			}
			if (entries && GR_VRAMStaleAt((clut & 63) * 16, clut >> 6, entries, 1))
			{
				GR_VRAMFetch((clut & 63) * 16, clut >> 6, entries, 1);
				fetched = true;
			}
			if (!GR_VRAMStaleAt(0, 0, VRAM_WIDTH, VRAM_HEIGHT))
				break;
		}
	}
	if (fetched)
		GR_UpdateVRAM();
}

//
// Draws all polygons after AggregatePTAG
//
void DrawAllSplits()
{
#ifdef _DEBUG
	if (g_dbg_emulatorPaused)
	{
		for (int i = 0; i < 3; i++)
		{
			GrVertex* vert = &g_vertexBuffer[g_dbg_polygonSelected + i];
			vert->r = 255;
			vert->g = 0;
			vert->b = 0;

			eprintf("==========================================\n");
			eprintf("POLYGON: %d\n", g_dbg_polygonSelected);
#if USE_PGXP
			eprintf("X: %.2f Y: %.2f\n", (float)vert->x, (float)vert->y);
			eprintf("U: %.2f V: %.2f\n", (float)vert->u, (float)vert->v);
			eprintf("TP: %d CLT: %d\n", (int)vert->page, (int)vert->clut);
#else
			eprintf("X: %d Y: %d\n", vert->x, vert->y);
			eprintf("U: %d V: %d\n", vert->u, vert->v);
			eprintf("TP: %d CLT: %d\n", vert->page, vert->clut);
#endif
			
			eprintf("==========================================\n");
		}

		PsyX_UpdateInput();
	}
#endif // _DEBUG

	if (g_betOpenScene())
		Between_BatchHook();

	FetchSampled(g_vertexBuffer, g_splits + 1, g_splitIndex);
	Vector_Upload();
	// the far ground's averaged copies found since the last table made, from VRAM as it is now
	double t = GR_CostNow();
	GR_FarPrepare();
	double now = GR_CostNow();
	g_frameCost.farMs += now - t;

	// next code ideally should be called before EndScene
	t = now;
	GR_UpdateVertexBuffer(g_vertexBuffer, g_vertexIndex);
	now = GR_CostNow();
	g_frameCost.uploadMs += now - t;

	t = now;
	for (int i = 1; i <= g_splitIndex; i++)
		DrawSplit(g_splits[i]);
	GR_SetMeshDepth(0);
	g_frameCost.drawMs += GR_CostNow() - t;

	ClearSplits();
}

// forward declarations
int ParsePrimitive(P_TAG* polyTag);
static int ProcessDrawEnvCode(const u_int code);
static void FlushDeferredMeshes();
// A DR_ENV's fill of its clip area with the background colour (SetDrawEnv with isbg), the TILE after
// its mask setting, which the game draws first in a frame: as wide as a wide view (WidenEdges), so that no
// earlier frame is left where the frame's own drawing does not reach (a see-through texture's holes)
static unsigned int g_envFills = 0;		// since the start (PsyX_EnvFillCount)

extern "C" unsigned int PsyX_EnvFillCount(void)
{
	return g_envFills;
}

static void ParsePrimitivesLinkedListTimed(u_long* p, int singlePrimitive);

void ParsePrimitivesLinkedList(u_long* p, int singlePrimitive)
{
	if (!p)
		return;

	const double t = GR_CostNow();
	ParsePrimitivesLinkedListTimed(p, singlePrimitive);
	g_frameCost.parseMs += GR_CostNow() - t;
}

static void ParsePrimitivesLinkedListTimed(u_long* p, int singlePrimitive)
{

	// setup single primitive flag (needed for AddSplits)
	g_DrawPrimMode = singlePrimitive;
	if (!singlePrimitive)
		g_meshDepthFresh = true;

	if (singlePrimitive)
	{
		P_TAG* polyTag = reinterpret_cast<P_TAG*>(p);
#if USE_PGXP && USE_EXTENDED_PRIM_POINTERS
		// force PGXP off
		polyTag->pgxp_index = 0xFFFF;
#endif
		ParsePrimitive(polyTag);
		FlushDeferredMeshes();

		GPUDrawSplit& lastSplit = g_splits[g_splitIndex];
		lastSplit.numVerts = g_vertexIndex - lastSplit.startVertex;
	}
	else
	{
		// walk OT_TAG linked list
		for (uintptr_t basePacket = reinterpret_cast<uintptr_t>(p);; basePacket = reinterpret_cast<uintptr_t>(nextPrim(basePacket)))
		{
			const int tagLength = getlen(basePacket);
			if (tagLength > 0)
			{
				if (tagLength > 32)
				{
					eprinterr("got invalid tag length %d, code %d\n", tagLength, reinterpret_cast<P_TAG*>(basePacket)->code);
				}

				uintptr_t currentPacket = basePacket;
				const uintptr_t endPacket = basePacket + (tagLength + P_LEN) * sizeof(u_int);

				// the packet's anchor, for its environment codes too (ParsePrimitive sets it for the rest)
				AnchorShift(reinterpret_cast<void*>(basePacket));
				int primLength = 0;
				int afterMask = 0; // the last command was a mask setting (E6), as in a DR_ENV before its fill
#if USE_EXTENDED_PRIM_POINTERS
				while (currentPacket < endPacket)
				{
					primLength = ParsePrimitive(reinterpret_cast<P_TAG*>(currentPacket));
					currentPacket += (primLength + P_LEN) * sizeof(u_int);
				}
#else
				// the console's packet: the words after the tag are GPU commands, one after another.
				// A command is parsed as a primitive whose tag is the word before it;
				// a zero word is a NOP (the tag of a primitive merged by MargePrim is one)
				while (currentPacket + sizeof(u_int) < endPacket)
				{
					const u_int code = reinterpret_cast<u_int*>(currentPacket)[1];
					const int words = (endPacket - currentPacket) / sizeof(u_int) - 1;

					// a packet that is not a mesh: the see-through meshes held back are drawn first
					if (code != 0 && (code >> 24) != 0xB3)
						FlushDeferredMeshes();

					if (code == 0)
						primLength = 1;
					else if ((code >> 24) == 0xA0)
					{
						// DR_LOAD: the image data is the rest of the packet
						ParsePrimitive(reinterpret_cast<P_TAG*>(currentPacket));
						primLength = words;
					}
					else if ((code >> 24) >= 0xE1 && (code >> 24) <= 0xE6)
						primLength = ProcessDrawEnvCode(code);
					else
					{
						if (afterMask && ((code >> 24) & 0xFD) == 0x60)
							g_envFills++;
						primLength = ParsePrimitive(reinterpret_cast<P_TAG*>(currentPacket));
					}
					afterMask = (code >> 24) == 0xE6;

					if (primLength == 0 || primLength > words)
					{
						// unknown command, or one longer than its packet: drop the rest
						eprinterr("command %08x (%d words) in a packet with %d left\n", code, primLength, words);
						currentPacket = endPacket - sizeof(u_int);
						break;
					}

					currentPacket += primLength * sizeof(u_int);
				}
				currentPacket += sizeof(u_int);
#endif

				if (currentPacket != endPacket)
				{
					eprinterr("did not output valid primitive or ptag length is not valid (diff=%d)\n", endPacket-currentPacket);
				}
			}

			if (isendprim(basePacket))
				FlushDeferredMeshes();

			GPUDrawSplit& lastSplit = g_splits[g_splitIndex];
			lastSplit.numVerts = g_vertexIndex - lastSplit.startVertex;

			if (isendprim(basePacket))
				break;
		}
	}
}

inline int IsNull(POLY_FT3* poly)
{
	return  poly->x0 == -1 &&
		poly->y0 == -1 &&
		poly->x1 == -1 &&
		poly->y1 == -1 &&
		poly->x2 == -1 &&
		poly->y2 == -1;
}

static int ProcessFlatLines(P_TAG* polyTag)
{
#if USE_PGXP && USE_EXTENDED_PRIM_POINTERS
	const u_short gteIndex = polyTag->pgxp_index;
#else
	const u_short gteIndex = 0xFFFF;
#endif

	const bool shadeTexOn = true;
	const bool semiTrans = (polyTag->code & 2);
	const int primSubType = polyTag->code & 0x0C;

	switch (primSubType)
	{
	case 0x0:
	{
		LINE_F2* poly = (LINE_F2*)polyTag;

		AddSplit(semiTrans, false);

		VERTTYPE* p0 = &poly->x0;
		VERTTYPE* p1 = &poly->x1;
		unsigned char* c0 = &poly->r0;
		unsigned char* c1 = c0;

		GrVertex* firstVertex = &g_vertexBuffer[g_vertexIndex];
		LineSwapSourceVerts(p0, p1, c0, c1);
		VERTTYPE wide0[2], wide1[2];
		WidenLine(p0, p1, wide0, wide1);
		MakeLineArray(firstVertex, p0, p1, gteIndex);
		MakeTexcoordLineZero(firstVertex, 0);
		MakeColourLine(firstVertex, shadeTexOn, c0, c1);

		TriangulateQuad();

		g_vertexIndex += 6;

#if defined(DEBUG_POLY_COUNT)
		polygon_count++;
#endif
		return 3;
	}
	case 0x8: // TODO (unused)
	{
		LINE_F3* poly = (LINE_F3*)polyTag;

		AddSplit(semiTrans, false);
		VERTTYPE* const points[3] = { &poly->x0, &poly->x1, &poly->x2 };
		ThinLineSet(points, 3);

		{
			VERTTYPE* p0 = &poly->x0;
			VERTTYPE* p1 = &poly->x1;
			unsigned char* c0 = &poly->r0;
			unsigned char* c1 = c0;

			GrVertex* firstVertex = &g_vertexBuffer[g_vertexIndex];
			LineSwapSourceVerts(p0, p1, c0, c1);
			MakeLineArray(firstVertex, p0, p1, gteIndex);
			MakeTexcoordLineZero(firstVertex, 0);
			MakeColourLine(firstVertex, shadeTexOn, c0, c1);

			TriangulateQuad();

			g_vertexIndex += 6;
#if defined(DEBUG_POLY_COUNT)
			polygon_count++;
#endif
		}

		{
			VERTTYPE* p0 = &poly->x1;
			VERTTYPE* p1 = &poly->x2;
			unsigned char* c0 = &poly->r0;
			unsigned char* c1 = c0;

			GrVertex* firstVertex = &g_vertexBuffer[g_vertexIndex];
			LineSwapSourceVerts(p0, p1, c0, c1);
			MakeLineArray(firstVertex, p0, p1, gteIndex);
			MakeTexcoordLineZero(firstVertex, 0);
			MakeColourLine(firstVertex, shadeTexOn, c0, c1);

			TriangulateQuad();

			g_vertexIndex += 6;
#if defined(DEBUG_POLY_COUNT)
			polygon_count++;
#endif
		}

		g_lineMiddleSet = false;
		return 5;
	}
	case 0xc:
	{
		int i;
		LINE_F4* poly = (LINE_F4*)polyTag;

		AddSplit(semiTrans, false);
		VERTTYPE* const points[4] = { &poly->x0, &poly->x1, &poly->x2, &poly->x3 };
		ThinLineSet(points, 4);

		{
			VERTTYPE* p0 = &poly->x0;
			VERTTYPE* p1 = &poly->x1;
			unsigned char* c0 = &poly->r0;
			unsigned char* c1 = c0;

			GrVertex* firstVertex = &g_vertexBuffer[g_vertexIndex];
			LineSwapSourceVerts(p0, p1, c0, c1);
			MakeLineArray(firstVertex, p0, p1, gteIndex);
			MakeTexcoordLineZero(firstVertex, 0);
			MakeColourLine(firstVertex, shadeTexOn, c0, c1);

			TriangulateQuad();

			g_vertexIndex += 6;
#if defined(DEBUG_POLY_COUNT)
			polygon_count++;
#endif
		}

		{
			VERTTYPE* p0 = &poly->x1;
			VERTTYPE* p1 = &poly->x2;
			unsigned char* c0 = &poly->r0;
			unsigned char* c1 = c0;

			GrVertex* firstVertex = &g_vertexBuffer[g_vertexIndex];
			LineSwapSourceVerts(p0, p1, c0, c1);
			MakeLineArray(firstVertex, p0, p1, gteIndex);
			MakeTexcoordLineZero(firstVertex, 0);
			MakeColourLine(firstVertex, shadeTexOn, c0, c1);

			TriangulateQuad();

			g_vertexIndex += 6;
#if defined(DEBUG_POLY_COUNT)
			polygon_count++;
#endif
		}

		{
			VERTTYPE* p0 = &poly->x2;
			VERTTYPE* p1 = &poly->x3;
			unsigned char* c0 = &poly->r0;
			unsigned char* c1 = c0;

			GrVertex* firstVertex = &g_vertexBuffer[g_vertexIndex];
			LineSwapSourceVerts(p0, p1, c0, c1);
			MakeLineArray(firstVertex, p0, p1, gteIndex);
			MakeTexcoordLineZero(firstVertex, 0);
			MakeColourLine(firstVertex, shadeTexOn, c0, c1);

			TriangulateQuad();

			g_vertexIndex += 6;
#if defined(DEBUG_POLY_COUNT)
			polygon_count++;
#endif
		}

		g_lineMiddleSet = false;
		return 6;
	}
	}
	return 0;
}

static int ProcessGouraudLines(P_TAG* polyTag)
{
#if USE_PGXP && USE_EXTENDED_PRIM_POINTERS
	const u_short gteIndex = polyTag->pgxp_index;
#else
	const u_short gteIndex = 0xFFFF;
#endif

	const bool shadeTexOn = true;
	const bool semiTrans = (polyTag->code & 2);
	const int primSubType = polyTag->code & 0x0C;

	switch (primSubType)
	{
	case 0x0:
	{
		LINE_G2* poly = (LINE_G2*)polyTag;

		AddSplit(semiTrans, false);

		VERTTYPE* p0 = &poly->x0;
		VERTTYPE* p1 = &poly->x1;
		unsigned char* c0 = &poly->r0;
		unsigned char* c1 = &poly->r1;

		GrVertex* firstVertex = &g_vertexBuffer[g_vertexIndex];
		LineSwapSourceVerts(p0, p1, c0, c1);
		VERTTYPE wide0[2], wide1[2];
		WidenLine(p0, p1, wide0, wide1);
		MakeLineArray(firstVertex, p0, p1, gteIndex);
		MakeTexcoordLineZero(firstVertex, 0);
		MakeColourLine(firstVertex, shadeTexOn, c0, c1);

		TriangulateQuad();

		g_vertexIndex += 6;

#if defined(DEBUG_POLY_COUNT)
		polygon_count++;
#endif
		return 4;
	}
	case 0x8:
	{
		// TODO: LINE_G3
		return 7;
	}
	case 0xC:
	{
		// TODO: LINE_G4
		return 9;
	}
	}
	return 0;
}

static bool VectorPrimitive(const VERTTYPE* p0, float qw, float qh, int page, int u, int v, int tw, int th, int clut,
	const unsigned char* rgb, bool shadeTexOn, bool semiTrans);

static int ProcessFlatPoly(P_TAG* polyTag)
{
#if USE_PGXP && USE_EXTENDED_PRIM_POINTERS
	const u_short gteIndex = polyTag->pgxp_index;
#else
	const u_short gteIndex = 0xFFFF;
#endif

	const bool shadeTexOn = (polyTag->code & 1) == 0;
	const bool semiTrans = (polyTag->code & 2);
	const int primSubType = polyTag->code & 0x0C;

	switch (primSubType)
	{
	case 0x0:
	{
		POLY_F3* poly = (POLY_F3*)polyTag;

		DepthBegin();
		AddSplit(semiTrans, false);

		GrVertex* firstVertex = &g_vertexBuffer[g_vertexIndex];
		MakeVertexTriangle(firstVertex, &poly->x0, &poly->x1, &poly->x2, gteIndex);
		MakeTexcoordTriangleZero(firstVertex, 0);
		MakeColourTriangle(firstVertex, true, &poly->r0, &poly->r0, &poly->r0);	// no texture: the raw bit is ignored

		DepthEnd(firstVertex, 3, semiTrans, false, false);
		g_vertexIndex += 3;

#if defined(DEBUG_POLY_COUNT)
		polygon_count++;
#endif
		return 4;
	}
	case 0x4:
	{
		POLY_FT3* poly = (POLY_FT3*)polyTag;
		activeDrawEnv.tpage = poly->tpage;

		// It is an official hack from SCE devs to not use DR_TPAGE and instead use null polygon
		if (!IsNull(poly))
		{
			DepthBegin();
			AddSplit(semiTrans, true);

			GrVertex* firstVertex = &g_vertexBuffer[g_vertexIndex];
			MakeVertexTriangle(firstVertex, &poly->x0, &poly->x1, &poly->x2, gteIndex);
			MakeTexcoordTriangle(firstVertex, &poly->u0, &poly->u1, &poly->u2, poly->tpage, poly->clut, GET_TPAGE_DITHER(activeDrawEnv.tpage) || activeDrawEnv.dtd);
			MakeColourTriangle(firstVertex, shadeTexOn, &poly->r0, &poly->r0, &poly->r0);

			DepthEnd(firstVertex, 3, semiTrans, true, false);
			g_vertexIndex += 3;

#if defined(DEBUG_POLY_COUNT)
			polygon_count++;
#endif
		}
		return 7;
	}
	case 0x8:
	{
		POLY_F4* poly = (POLY_F4*)polyTag;

		DepthBegin();
		AddSplit(semiTrans, false);

		GrVertex* firstVertex = &g_vertexBuffer[g_vertexIndex];
		MakeVertexQuad(firstVertex, &poly->x0, &poly->x1, &poly->x3, &poly->x2, gteIndex);
		MakeTexcoordQuadZero(firstVertex, 0);
		MakeColourQuad(firstVertex, true, &poly->r0, &poly->r0, &poly->r0, &poly->r0);	// no texture: the raw bit is ignored

		DepthEnd(firstVertex, 4, semiTrans, false, false);
		TriangulateQuad();

		g_vertexIndex += 6;
#if defined(DEBUG_POLY_COUNT)
		polygon_count++;
#endif
		return 5;
	}
	case 0xC:
	{
		POLY_FT4* poly = (POLY_FT4*)polyTag;
		activeDrawEnv.tpage = poly->tpage;

		// an upright quad of an upright rectangle of its texture, not mirrored: a vector shape's, if those
		// texels have one (its far corners at the last texels, or past them)
		if (g_vector2D && poly->y0 == poly->y1 && poly->y2 == poly->y3 && poly->x0 == poly->x2 && poly->x1 == poly->x3 &&
			poly->x1 > poly->x0 && poly->y2 > poly->y0 &&
			poly->v0 == poly->v1 && poly->v2 == poly->v3 && poly->u0 == poly->u2 && poly->u1 == poly->u3 &&
			poly->u1 > poly->u0 && poly->v2 > poly->v0)
		{
			const float qw = (float)(poly->x1 - poly->x0), qh = (float)(poly->y2 - poly->y0);
			const int tw = poly->u1 - poly->u0, th = poly->v2 - poly->v0;
			if (PsyX_Vector_Mapped(poly->tpage & 31, poly->u0, poly->v0, tw + 1, th + 1) >= 0)
			{
				if (VectorPrimitive(&poly->x0, qw, qh, poly->tpage, poly->u0, poly->v0, tw + 1, th + 1, poly->clut, &poly->r0, shadeTexOn, semiTrans))
					return 9;
			}
			else if (VectorPrimitive(&poly->x0, qw, qh, poly->tpage, poly->u0, poly->v0, tw, th, poly->clut, &poly->r0, shadeTexOn, semiTrans))
				return 9;
		}

		const bool sharp = SharpQuad(&poly->x0, &poly->x1, &poly->x2, &poly->x3, &poly->u0, &poly->u1, &poly->u2, &poly->u3);
		g_splitCoverage = sharp && !semiTrans;
		DepthBegin();
		AddSplit(semiTrans, true);
		g_splitCoverage = false;

		GrVertex* firstVertex = &g_vertexBuffer[g_vertexIndex];
		MakeVertexQuad(firstVertex, &poly->x0, &poly->x1, &poly->x3, &poly->x2, gteIndex);
		MakeTexcoordQuad(firstVertex, &poly->u0, &poly->u1, &poly->u3, &poly->u2, poly->tpage, poly->clut, GET_TPAGE_DITHER(activeDrawEnv.tpage) || activeDrawEnv.dtd);
		MakeColourQuad(firstVertex, shadeTexOn, &poly->r0, &poly->r0, &poly->r0, &poly->r0);
		if (sharp)
			MarkSharpQuad(firstVertex, true);
		if (overrideTexture != 0 && g_rgbaFilter)
			g_rgbaFiltered++;

		DepthEnd(firstVertex, 4, semiTrans, true, sharp && !semiTrans);
		TriangulateQuad();

		g_vertexIndex += 6;

#if defined(DEBUG_POLY_COUNT)
		polygon_count++;
#endif
		return 9;
	}
	}
	return 0;
}

static int ProcessGouraudPoly(P_TAG* polyTag)
{
#if USE_PGXP && USE_EXTENDED_PRIM_POINTERS
	const u_short gteIndex = polyTag->pgxp_index;
#else
	const u_short gteIndex = 0xFFFF;
#endif

	const bool shadeTexOn = true;
	const bool semiTrans = (polyTag->code & 2);
	const int primSubType = polyTag->code & 0x0C;

	switch (primSubType)
	{
	case 0x0:
	{
		POLY_G3* poly = (POLY_G3*)polyTag;

		DepthBegin();
		AddSplit(semiTrans, false);

		GrVertex* firstVertex = &g_vertexBuffer[g_vertexIndex];
		MakeVertexTriangle(firstVertex, &poly->x0, &poly->x1, &poly->x2, gteIndex);
		MakeTexcoordTriangleZero(firstVertex, 1);
		MakeColourTriangle(firstVertex, shadeTexOn, &poly->r0, &poly->r1, &poly->r2);

		DepthEnd(firstVertex, 3, semiTrans, false, false);
		g_vertexIndex += 3;

#if defined(DEBUG_POLY_COUNT)
		polygon_count++;
#endif
		return 6;
	}
	case 0x4:
	{
		POLY_GT3* poly = (POLY_GT3*)polyTag;
		activeDrawEnv.tpage = poly->tpage;

		DepthBegin();
		AddSplit(semiTrans, true);

		GrVertex* firstVertex = &g_vertexBuffer[g_vertexIndex];
		MakeVertexTriangle(firstVertex, &poly->x0, &poly->x1, &poly->x2, gteIndex);
		MakeTexcoordTriangle(firstVertex, &poly->u0, &poly->u1, &poly->u2, poly->tpage, poly->clut, GET_TPAGE_DITHER(activeDrawEnv.tpage) || activeDrawEnv.dtd);
		MakeColourTriangle(firstVertex, shadeTexOn, &poly->r0, &poly->r1, &poly->r2);

		DepthEnd(firstVertex, 3, semiTrans, true, false);
		g_vertexIndex += 3;

#if defined(DEBUG_POLY_COUNT)
		polygon_count++;
#endif
		return 9;
	}
	case 0x8:
	{
		POLY_G4* poly = (POLY_G4*)polyTag;

		DepthBegin();
		AddSplit(semiTrans, false);

		GrVertex* firstVertex = &g_vertexBuffer[g_vertexIndex];
		MakeVertexQuad(firstVertex, &poly->x0, &poly->x1, &poly->x3, &poly->x2, gteIndex);
		MakeTexcoordQuadZero(firstVertex, 1);
		MakeColourQuad(firstVertex, shadeTexOn, &poly->r0, &poly->r1, &poly->r3, &poly->r2);

		DepthEnd(firstVertex, 4, semiTrans, false, false);
		TriangulateQuad();

		g_vertexIndex += 6;

#if defined(DEBUG_POLY_COUNT)
		polygon_count++;
#endif
		return 8;
	}
	case 0xC:
	{
		POLY_GT4* poly = (POLY_GT4*)polyTag;
		activeDrawEnv.tpage = poly->tpage;

		const bool sharp = SharpQuad(&poly->x0, &poly->x1, &poly->x2, &poly->x3, &poly->u0, &poly->u1, &poly->u2, &poly->u3);
		g_splitCoverage = sharp && !semiTrans;
		DepthBegin();
		AddSplit(semiTrans, true);
		g_splitCoverage = false;

		GrVertex* firstVertex = &g_vertexBuffer[g_vertexIndex];
		MakeVertexQuad(firstVertex, &poly->x0, &poly->x1, &poly->x3, &poly->x2, gteIndex);
		MakeTexcoordQuad(firstVertex, &poly->u0, &poly->u1, &poly->u3, &poly->u2, poly->tpage, poly->clut, GET_TPAGE_DITHER(activeDrawEnv.tpage) || activeDrawEnv.dtd);
		MakeColourQuad(firstVertex, shadeTexOn, &poly->r0, &poly->r1, &poly->r3, &poly->r2);
		if (sharp)
			MarkSharpQuad(firstVertex);

		DepthEnd(firstVertex, 4, semiTrans, true, sharp && !semiTrans);
		TriangulateQuad();

		g_vertexIndex += 6;

#if defined(DEBUG_POLY_COUNT)
		polygon_count++;
#endif
		return 12;
	}
	}
	return 0;
}

// A textured rectangle (SPRT, SPRT_8, SPRT_16): the console's texture coordinates are bytes, so a
// rectangle reaching past the texture page's edge (u + w or v + h past 256) wraps to its other side,
// texels 0 on; drawn here as one rectangle for each piece of the page it reads
// A textured rectangle or upright quad drawn as the vector shape given for its texels (PsyX_Vector_Map):
// at p0, qw by qh of the console's pixels, the tw by th texels at u, v of the texture page, in the colour
// of the palette's entry the map names times the primitive's own (rgb, unless raw), see-through as the
// primitive and that entry are. The shape's mask (Vector_Mask) is drawn texel for pixel, its place the
// primitive's to the nearest whole pixel of the screen. False without a shape for them: drawn as it is
static unsigned int g_vectorKey = 0;	// the shape primitive just made, for Between_Prim's key

static bool VectorPrimitive(const VERTTYPE* p0, float qw, float qh, int page, int u, int v, int tw, int th, int clut,
	const unsigned char* rgb, bool shadeTexOn, bool semiTrans)
{
	if (!g_vector2D || overrideTexture != 0 || !ActiveAreaOnScreen() || tw <= 0 || th <= 0)
		return false;
	int ink = 0;
	const int shape = Vector_Find(page & 31, u, v, tw, th, &ink);
	if (!shape)
		return false;

	g_vectorKey = (unsigned int)(page & 31) << 24 ^ (unsigned int)u << 16 ^ (unsigned int)v << 8 ^ (unsigned int)tw ^ (unsigned int)th << 12 ^ 0x80000000u;
	Vector_Drawn();

	// the colour: the palette's entry (none drawn where it is zero, as its texels are not)
	unsigned short c = 0x7FFF;
	if (ink >= 0)
		GR_ReadVRAM(&c, GET_CLUT_X(clut) + ink, GET_CLUT_Y(clut), 1, 1);
	if (c == 0)
		return true;
	unsigned char col[3] = {
		(unsigned char)(((c & 31) * 255 + 15) / 31),
		(unsigned char)(((c >> 5 & 31) * 255 + 15) / 31),
		(unsigned char)(((c >> 10 & 31) * 255 + 15) / 31) };
	if (shadeTexOn)
	{
		for (int i = 0; i < 3; i++)
		{
			const int m = col[i] * rgb[i] / 128;
			col[i] = (unsigned char)(m > 255 ? 255 : m);
		}
	}
	const bool semi = semiTrans && (c & 0x8000);

	const float sx = 1.0f / GR_ScreenPixel(0), sy = 1.0f / GR_ScreenPixel(1);
	VectorMask mask;
	if (!Vector_Mask(shape, sx * qw / tw, sy * qh / th, &mask))
		return false;

	g_splitVector = true;
	g_splitCoverage = !semi;
	AddSplit(semi, false);
	g_splitVector = false;
	g_splitCoverage = false;

	float ofsX, ofsY;
	DrawEnvOffset(ofsX, ofsY);
	const int m = GR_WideMargin(), r = GR_TallMargin();
	// the rectangle's corner at the screen's nearest pixel, and the mask's from it
	const float left = floorf((p0[0] + ofsX + m) * sx + 0.5f) + mask.left;
	const float top = floorf((p0[1] + ofsY + r) * sy + 0.5f) + mask.top;
	const float x0 = left / sx - m, x1 = (left + mask.w) / sx - m;
	const float y0 = top / sy - r, y1 = (top + mask.h) / sy - r;
	{
		// how far that is from the primitive's own corner, and how far the ink reaches past the
		// primitive's rectangle
		const float cx = (left - mask.left) / sx - m - (p0[0] + ofsX), cy = (top - mask.top) / sy - r - (p0[1] + ofsY);
		const float inkL = mask.ink[0] / sx, inkT = mask.ink[1] / sy;
		const float inkR = mask.ink[2] / sx - qw, inkB = mask.ink[3] / sy - qh;
		float past = 0.0f;
		if (-inkL > past) past = -inkL;
		if (-inkT > past) past = -inkT;
		if (inkR > past) past = inkR;
		if (inkB > past) past = inkB;
		Vector_Placed(fmaxf(fabsf(cx), fabsf(cy)), past);
	}

	GrVertex* vertex = &g_vertexBuffer[g_vertexIndex];
	memset(vertex, 0, sizeof(GrVertex) * 4);
	// the trace's line: the primitive's corner as drawn, and its texels, as a sprite's
	{
		GrVertex corner;
		memset(&corner, 0, sizeof(corner));
		corner.x = (left - mask.left) / sx - m;
		corner.y = (top - mask.top) / sy - r;
		corner.u = (unsigned char)u;
		corner.v = (unsigned char)v;
		corner.page = (float)page;
		corner.clut = (float)clut;
		Trace_Corners(&corner, NULL, 1);
		Trace_Texcoords(&corner, 1);
	}
	const float xs[4] = { x0, x0, x1, x1 }, ys[4] = { y0, y1, y1, y0 };
	const int us[4] = { mask.x, mask.x, mask.x + mask.w, mask.x + mask.w };
	const int vs[4] = { mask.y, mask.y + mask.h, mask.y + mask.h, mask.y };
	for (int i = 0; i < 4; i++)
	{
		vertex[i].x = xs[i];
		vertex[i].y = ys[i];
		vertex[i].bright = 1;
		vertex[i].r = col[0];
		vertex[i].g = col[1];
		vertex[i].b = col[2];
		vertex[i].a = 255;
		vertex[i].fu0 = (unsigned char)(us[i] & 255);
		vertex[i].fv0 = (unsigned char)(vs[i] & 255);
		vertex[i].fu1 = (unsigned char)(us[i] >> 8);
		vertex[i].fv1 = (unsigned char)(vs[i] >> 8);
	}
	KeepSplit(vertex, 4);
	TriangulateQuad();
	g_vertexIndex += 6;
	return true;
}

static void MakeSprite(VERTTYPE* p0, unsigned char* uv, short clut, int w, int h, bool shadeTexOn, unsigned char* rgb, ushort gteIndex, bool sharp)
{
	// a picture's filter in the place of the sharp texels
	const int picture = sharp ? PictureCode(w, h) : 0;
	for (int dy = 0; dy < h;)
	{
		unsigned char v = (unsigned char)(uv[1] + dy);
		int ph = h - dy;
		if (ph > TPAGE_HEIGHT - v)
			ph = TPAGE_HEIGHT - v;

		for (int dx = 0; dx < w;)
		{
			unsigned char u = (unsigned char)(uv[0] + dx);
			int pw = w - dx;
			if (pw > TPAGE_WIDTH - u)
				pw = TPAGE_WIDTH - u;

			VERTTYPE xy[2] = { (VERTTYPE)(p0[0] + dx), (VERTTYPE)(p0[1] + dy) };
			unsigned char piece[2] = { u, v };

			GrVertex* firstVertex = &g_vertexBuffer[g_vertexIndex];
			MakeVertexRect(firstVertex, xy, pw, ph, gteIndex);
			MakeTexcoordRect(firstVertex, piece, activeDrawEnv.tpage, clut, pw, ph);
			MakeColourQuad(firstVertex, shadeTexOn, rgb, rgb, rgb, rgb);
			if (picture || (sharp && SharpActive()))
				MarkSharp(firstVertex, u, v, u + pw - 1, v + ph - 1, picture ? picture : 5);

			TriangulateQuad();

			g_vertexIndex += 6;
			dx += pw;
		}
		dy += ph;
	}
}

static int ProcessTileAndSprt(P_TAG* polyTag)
{
#if USE_PGXP && USE_EXTENDED_PRIM_POINTERS
	const u_short gteIndex = polyTag->pgxp_index;
#else
	const u_short gteIndex = 0xFFFF;
#endif

	// NOTE: TILE does not support switching shadeTex on real PSX
	const bool shadeTexOn = (polyTag->code & 1) == 0;
	const bool semiTrans = (polyTag->code & 2);

	switch (polyTag->code & 0xFD)
	{
	case 0x60:
	{
		TILE* poly = (TILE*)polyTag;

		AddSplit(semiTrans, false);

		GrVertex* firstVertex = &g_vertexBuffer[g_vertexIndex];
		MakeVertexRect(firstVertex, &poly->x0, poly->w, poly->h, gteIndex);
		MakeTexcoordQuadZero(firstVertex, 0);
		MakeColourQuad(firstVertex, true, &poly->r0, &poly->r0, &poly->r0, &poly->r0);	// no texture: the raw bit is ignored

		TriangulateQuad();

		g_vertexIndex += 6;

#if defined(DEBUG_POLY_COUNT)
		polygon_count++;
#endif
		return 3;
	}
	case 0x64:
	{
		SPRT* poly = (SPRT*)polyTag;

		if (VectorPrimitive(&poly->x0, poly->w, poly->h, activeDrawEnv.tpage, poly->u0, poly->v0, poly->w, poly->h, poly->clut, &poly->r0, shadeTexOn, semiTrans))
			return 4;

		const bool sharp = SharpActive() || PictureCode(poly->w, poly->h) != 0;
		g_splitCoverage = sharp && !semiTrans;
		AddSplit(semiTrans, true);
		g_splitCoverage = false;

		MakeSprite(&poly->x0, &poly->u0, poly->clut, poly->w, poly->h, shadeTexOn, &poly->r0, gteIndex, sharp);

#if defined(DEBUG_POLY_COUNT)
		polygon_count++;
#endif
		return 4;
	}
	case 0x68:
	{
		TILE_1* poly = (TILE_1*)polyTag;

		AddSplit(semiTrans, false);

		GrVertex* firstVertex = &g_vertexBuffer[g_vertexIndex];
		MakeVertexRect(firstVertex, &poly->x0, 1, 1, gteIndex);
		MakeTexcoordQuadZero(firstVertex, 0);
		MakeColourQuad(firstVertex, true, &poly->r0, &poly->r0, &poly->r0, &poly->r0);

		TriangulateQuad();

		g_vertexIndex += 6;

#if defined(DEBUG_POLY_COUNT)
		polygon_count++;
#endif
		return 2;
	}
	case 0x70:
	{
		TILE_8* poly = (TILE_8*)polyTag;

		AddSplit(semiTrans, false);

		GrVertex* firstVertex = &g_vertexBuffer[g_vertexIndex];
		MakeVertexRect(firstVertex, &poly->x0, 8, 8, gteIndex);
		MakeTexcoordQuadZero(firstVertex, 0);
		MakeColourQuad(firstVertex, true, &poly->r0, &poly->r0, &poly->r0, &poly->r0);

		TriangulateQuad();

		g_vertexIndex += 6;

#if defined(DEBUG_POLY_COUNT)
		polygon_count++;
#endif
		return 2;
	}
	case 0x74:
	{
		SPRT_8* poly = (SPRT_8*)polyTag;

		if (VectorPrimitive(&poly->x0, 8, 8, activeDrawEnv.tpage, poly->u0, poly->v0, 8, 8, poly->clut, &poly->r0, shadeTexOn, semiTrans))
			return 3;

		const bool sharp = SharpActive();
		g_splitCoverage = sharp && !semiTrans;
		AddSplit(semiTrans, true);
		g_splitCoverage = false;

		MakeSprite(&poly->x0, &poly->u0, poly->clut, 8, 8, shadeTexOn, &poly->r0, gteIndex, sharp);

#if defined(DEBUG_POLY_COUNT)
		polygon_count++;
#endif
		return 3;
	}
	case 0x78:
	{
		TILE_16* poly = (TILE_16*)polyTag;

		AddSplit(semiTrans, false);

		GrVertex* firstVertex = &g_vertexBuffer[g_vertexIndex];
		MakeVertexRect(firstVertex, &poly->x0, 16, 16, gteIndex);
		MakeTexcoordQuadZero(firstVertex, 0);
		MakeColourQuad(firstVertex, true, &poly->r0, &poly->r0, &poly->r0, &poly->r0);

		TriangulateQuad();

		g_vertexIndex += 6;

#if defined(DEBUG_POLY_COUNT)
		polygon_count++;
#endif
		return 2;
	}
	case 0x7C:
	{
		SPRT_16* poly = (SPRT_16*)polyTag;

		if (VectorPrimitive(&poly->x0, 16, 16, activeDrawEnv.tpage, poly->u0, poly->v0, 16, 16, poly->clut, &poly->r0, shadeTexOn, semiTrans))
			return 3;

		const bool sharp = SharpActive() || PictureCode(16, 16) != 0;
		g_splitCoverage = sharp && !semiTrans;
		AddSplit(semiTrans, true);
		g_splitCoverage = false;

		MakeSprite(&poly->x0, &poly->u0, poly->clut, 16, 16, shadeTexOn, &poly->r0, gteIndex, sharp);

#if defined(DEBUG_POLY_COUNT)
		polygon_count++;
#endif
		return 3;
	}
	}
	return 0;
}

// Processes one draw environment command
// returns 1, or 0 when the word is not one
static int ProcessDrawEnvCode(const u_int code)
{
	{
		const int primSubType = code >> 24 & 0x0F;

		switch (primSubType)
		{
		case 0x1:
		{
			// DR_TPAGE
			activeDrawEnv.tpage = (code & 0x1FF);
			activeDrawEnv.dtd = (code >> 9) & 1;
			activeDrawEnv.dfe = (code >> 10) & 1;
			break;
		}
		case 0x2:
		{
			// DR_TWIN
			activeDrawEnv.tw.w = (code & 0x1F);
			activeDrawEnv.tw.h = ((code >> 5) & 0x1F);
			activeDrawEnv.tw.x = ((code >> 10) & 0x1F);
			activeDrawEnv.tw.y = ((code >> 15) & 0x1F);
			break;
		}
		case 0x3:
		{
			// DR_AREA
			activeDrawEnv.clip.x = code & 1023;
			activeDrawEnv.clip.y = (code >> 10) & 1023;
			g_areaAnchored = 0;
			g_areaPartX = g_areaPartY = 0.0f;
			break;
		}
		case 0x4:
		{
			// DR_AREA (second part): the area's last column and row, which it includes
			activeDrawEnv.clip.w = code & 1023;
			activeDrawEnv.clip.h = (code >> 10) & 1023;

			activeDrawEnv.clip.w -= activeDrawEnv.clip.x - 1;
			activeDrawEnv.clip.h -= activeDrawEnv.clip.y - 1;

			// an anchored area moves with its packets, unless it spans the display (which is not clipped)
			if ((g_anchorShift || g_anchorShiftY || g_shiftPartX != 0.0f || g_shiftPartY != 0.0f) &&
				(activeDrawEnv.clip.x > activeDispEnv.disp.x ||
				activeDrawEnv.clip.x + activeDrawEnv.clip.w < activeDispEnv.disp.x + activeDispEnv.disp.w ||
				activeDrawEnv.clip.y > activeDispEnv.disp.y ||
				activeDrawEnv.clip.y + activeDrawEnv.clip.h < activeDispEnv.disp.y + activeDispEnv.disp.h))
			{
				activeDrawEnv.clip.x += g_anchorShift;
				activeDrawEnv.clip.y += g_anchorShiftY;
				// and its edges the part of a pixel further, as its packets are drawn
				g_areaPartX = g_shiftPartX;
				g_areaPartY = g_shiftPartY;
				g_areaAnchored = 1;
			}
			break;
		}
		case 0x5:
		{
			// DR_OFFSET
			// TODO
			activeDrawEnv.ofs[0] = code & 2047;
			activeDrawEnv.ofs[1] = (code >> 11) & 2047;
			break;
		}
		case 0x6:
		{
			// the mask bits are not drawn with: said once when a packet sets one (libgpu's SetDrawEnv sends
			// both clear in every drawing environment, which needs nothing)
			static bool maskSaid = false;
			if ((code & 3) && !maskSaid)
			{
				eprintf("Mask setting: %08x (not drawn with; said once)\n", code);
				maskSaid = true;
			}
			//MaskSetOR = (*cb & 1) ? 0x8000 : 0x0000;
			//MaskEvalAND = (*cb & 2) ? 0x8000 : 0x0000;
			break;
		}
		case 0:
			// a zero word is a GPU NOP (DR_MODE with no texture window); keep going
			if (code == 0)
				break;

			// proceed to next primitive tag
			return 0;
		}
	}

	return 1;
}

static int ProcessDrawEnv(P_TAG* polyTag)
{
	const u_int* codePtr = (u_int*)&polyTag->pad0;
	int processedLongs = 0;
	for (int i = 0; i < polyTag->len; ++i)
	{
		if (!ProcessDrawEnvCode(codePtr[i]))
			break;
		++processedLongs;
	}

	return processedLongs;
}

// A mesh's line or point (PsyX_Mesh_Line, PsyX_Mesh_Point): projected here, as the GTE would without
// its rounding, and drawn flat as the console's line or tile at that place is, the same width at every
// depth: a line a pixel wide (m.width) across its longer way on the screen and half a width past each
// end, which is MakeLineArray's shape about the ends' places rather than from their pixels' corners; a
// point a square about its place. A line is cut at the near plane first (a point nearer is not drawn),
// its colours with it. cx, cy: the projection's centre in the drawing area. Returns 0 when the scene's
// vertices are used up
static int ProcessMeshFlat(P_TAG* polyTag, const Mesh& mesh, const MeshPolygon& m, float cx, float cy)
{
	const int count = m.count;
	const bool semiTrans = (m.code & 0x02) != 0;
	const bool gouraud = count == 2 && (m.code & 0x10) != 0;
	const float h = mesh.h;
	const float zNear = g_meshNear;
	const float half = m.width * 0.5f;

	if (g_vertexIndex + 6 > MAX_VERTEX_BUFFER_SIZE)
		return 0;

	if (g_traceOn)
	{
		// the ends where they fall on the screen, as a mesh's polygon's corners are written: one the
		// near plane cuts off where the line through it and the camera meets the screen's plane, with
		// its own depth
		GrVertex corner[2];
		unsigned long long id[2];
		for (int i = 0; i < count; i++)
		{
			const PsyX_MeshVertex& s = m.v[i];
			const float z = s.z > 0.001f || s.z < -0.001f ? s.z : (s.z < 0.0f ? -0.001f : 0.001f);
			memset(&corner[i], 0, sizeof(GrVertex));
			corner[i].x = cx + s.x * h / z;
			corner[i].y = cy + s.y * h / z;
			corner[i].w = z;
			id[i] = mesh.object ? (mesh.object | s.n) : 0;
		}
		Trace_Begin(polyTag);
		Trace_Corners(corner, id, count);
		Trace_Texcoords(corner, count);
		Trace_EndPolygon(m.code, 0u);
		Trace_Begin(polyTag);
	}

	// the ends before the near plane, and their colours
	float e[2][3];
	float col[2][3];
	for (int i = 0; i < count; i++)
	{
		const PsyX_MeshVertex& s = m.v[i];
		const PsyX_MeshVertex& c = gouraud ? s : m.v[0];
		e[i][0] = s.x;
		e[i][1] = s.y;
		e[i][2] = s.z;
		col[i][0] = c.r;
		col[i][1] = c.g;
		col[i][2] = c.b;
	}
	g_meshPolygonsDrawn++;
	g_subpixelTotal += count;
	g_subpixelExact += count;
	if (count == 1)
	{
		if (e[0][2] < zNear)
			return 1;
		memcpy(e[1], e[0], sizeof(e[0]));
		memcpy(col[1], col[0], sizeof(col[0]));
	}
	else
	{
		if (e[0][2] < zNear && e[1][2] < zNear)
			return 1;
		for (int i = 0; i < 2; i++)
		{
			if (e[i][2] >= zNear)
				continue;
			const float t = (zNear - e[i][2]) / (e[1 - i][2] - e[i][2]);
			for (int j = 0; j < 3; j++)
			{
				e[i][j] += (e[1 - i][j] - e[i][j]) * t;
				col[i][j] += (col[1 - i][j] - col[i][j]) * t;
			}
			e[i][2] = zNear;
		}
	}

	float p[2][2];
	for (int i = 0; i < 2; i++)
	{
		p[i][0] = cx + e[i][0] * h / e[i][2];
		p[i][1] = cy + e[i][1] * h / e[i][2];
	}

	const int depthMode = GR_MeshDepthAvailable() ? m.depth : 0;
	g_splitDepth = depthMode;
	AddSplit(semiTrans, false);
	g_splitDepth = 0;

	// the quad's corners round it: the first end's two, then the second's (MakeLineArray)
	GrVertex* vertex = &g_vertexBuffer[g_vertexIndex];
	memset(vertex, 0, sizeof(GrVertex) * 4);
	const float dx = p[1][0] - p[0][0], dy = p[1][1] - p[0][1];
	int a = 0, b = 1;
	if (fabsf(dx) >= fabsf(dy))
	{
		// across: left to right
		if (dx < 0.0f)
			a = 1, b = 0;
		vertex[0].x = p[a][0] - half;	vertex[0].y = p[a][1] - half;
		vertex[1].x = p[b][0] + half;	vertex[1].y = p[b][1] - half;
		vertex[2].x = p[b][0] + half;	vertex[2].y = p[b][1] + half;
		vertex[3].x = p[a][0] - half;	vertex[3].y = p[a][1] + half;
	}
	else
	{
		// down: top to bottom
		if (dy < 0.0f)
			a = 1, b = 0;
		vertex[0].x = p[a][0] - half;	vertex[0].y = p[a][1] - half;
		vertex[1].x = p[b][0] - half;	vertex[1].y = p[b][1] + half;
		vertex[2].x = p[b][0] + half;	vertex[2].y = p[b][1] + half;
		vertex[3].x = p[a][0] + half;	vertex[3].y = p[a][1] - half;
	}
	for (int i = 0; i < 4; i++)
	{
		const float* c = col[(i == 0 || i == 3) ? a : b];
		// its depth, for the test: the end's own (not homogeneous: PsyX_Mesh_Depth)
		vertex[i].depth = e[(i == 0 || i == 3) ? a : b][2] * (1.0f - m.nearer);
		vertex[i]._p0 = 1;	// projected
		vertex[i].bright = 1;
		vertex[i].dither = gouraud;
		vertex[i].r = (unsigned char)(c[0] + 0.5f);
		vertex[i].g = (unsigned char)(c[1] + 0.5f);
		vertex[i].b = (unsigned char)(c[2] + 0.5f);
		vertex[i].a = 255;
	}
	ScreenCoordsToEmulator(vertex, 4);

	TriangulateQuad();
	g_vertexIndex += 6;
	return 1;
}

// A mesh's packet (PsyX_Mesh_*): its polygons join the stream here, each vertex in homogeneous
// coordinates (its place on the screen times its depth, and the depth), in the drawing environment as
// it is now, as a console's polygon would be: the same offset, anchor and moved set (DrawEnvOffset),
// the same splits by texture page and blending. The place on the screen is the GTE's projection of
// the vertex without its rounding: the centre plus the point times the screen distance over the depth
// A polygon of a mesh into the stream of vertices; 0 when the scene's buffer is full
static int EmitMeshPolygon(P_TAG* polyTag, const Mesh& mesh, const MeshPolygon& m, float cx, float cy)
{
	const int count = m.count;
	const float h = mesh.h;
	const bool textured = (m.code & 0x04) != 0;
	const bool semiTrans = (m.code & 0x02) != 0;
	const bool gouraud = (m.code & 0x10) != 0;
	const bool lit = !textured || (m.code & 0x01) == 0;	// no texture: the raw bit is ignored

	if (g_vertexIndex + 6 > MAX_VERTEX_BUFFER_SIZE)
		return 0;

	if (textured)
		activeDrawEnv.tpage = m.tpage;
	// averaged where it is drawn smaller (PsyX_Mesh_SetAverage): one that is not see-through, its
	// pixels drawn by their fragments' share
	const bool averaged = textured && !semiTrans && g_meshAverage;
	const int depthMode = GR_MeshDepthAvailable() ? m.depth : 0;
	// shaded per pixel (PsyX_Mesh_Normals, PsyX_Mesh_Fog): lit by its normals, faded by its depth
	const MeshShade* shade = m.shade && GR_MeshShadingAvailable() ? Mesh_Shade(mesh.shades | m.shade) : NULL;
	const bool perPixelLit = shade && m.lit;
	g_splitDepth = depthMode;
	g_splitCoverage = averaged;
	g_splitShade = shade ? (mesh.shades | m.shade) : 0;
	AddSplit(semiTrans, textured);
	g_splitDepth = 0;
	g_splitCoverage = false;
	g_splitShade = 0;

	// the corners as the console's polygons are made (MakeVertexQuad): 0 1 3 2, then triangulated
	static const int quadOrder[4] = { 0, 1, 3, 2 };
	GrVertex* vertex = &g_vertexBuffer[g_vertexIndex];
	const unsigned char dither = textured ? (GET_TPAGE_DITHER(activeDrawEnv.tpage) || activeDrawEnv.dtd) : gouraud;
	memset(vertex, 0, sizeof(GrVertex) * count);

	// filtered (PsyX_Mesh_SetFilter), the texture's rectangle no texel is taken from outside of:
	// the one given (PsyX_Mesh_Rect), or the corners' own, less the last column and row when it
	// has more than one (a polygon whose corners are at 0 and 64 draws the texels 0 to 63, the
	// last only at its very edge; the next texture begins at 64)
	const bool filtered = textured && g_meshFilter;
	unsigned char rect[4] = { 255, 255, 0, 0 };
	if ((filtered || averaged) && m.rect)
		memcpy(rect, m.rect_uv, sizeof(rect));
	else if (filtered || averaged)
	{
		for (int i = 0; i < count; i++)
		{
			const PsyX_MeshVertex& s = m.v[i];
			if (rect[0] > s.u) rect[0] = s.u;
			if (rect[1] > s.v) rect[1] = s.v;
			if (rect[2] < s.u) rect[2] = s.u;
			if (rect[3] < s.v) rect[3] = s.v;
		}
		if (rect[2] > rect[0]) rect[2]--;
		if (rect[3] > rect[1]) rect[3]--;
	}
	// averaged, from the far ground's averaged copies where its texture is a tile of them (GR_FarFind)
	int farSize = 0;
	const int farLayer = averaged ? GR_FarFind(m.tpage, m.clut, rect, &farSize) : 0;

	for (int i = 0; i < count; i++)
	{
		const PsyX_MeshVertex& s = m.v[count == 4 ? quadOrder[i] : i];
		const PsyX_MeshVertex& c = gouraud ? s : m.v[0];
		GrVertex& v = vertex[i];
		v.x = s.x * h + cx * s.z;
		v.y = s.y * h + cy * s.z;
		v.w = s.z;
		v._p0 = 1;	// projected
		v._p1 = 1 + (filtered ? 1 : 0) + (averaged ? 2 : 0);	// homogeneous; its texture filtered, averaged
		v.depth = 1.0f - m.nearer;
		if (shade)
		{
			// the normal, for one lit: its length is made the corner's again at each pixel
			if (perPixelLit)
			{
				const short* n = m.n[count == 4 ? quadOrder[i] : i];
				v.nx = n[0];
				v.ny = n[1];
				v.nz = n[2];
			}
			v.shade = (perPixelLit ? 1 : 0) | (shade->fog ? 2 : 0);
		}
		if (textured)
		{
			v.u = s.u;
			v.v = s.v;
			v.page = m.tpage;
			v.clut = m.clut;
			v.bright = 2;
			if (filtered || averaged)
			{
				v.fu0 = rect[0];
				v.fv0 = rect[1];
				v.fu1 = rect[2];
				v.fv1 = rect[3];
			}
			v.farLayer = (u_short)farLayer;
			v.farSize = (u_short)farSize;
		}
		else
			v.bright = 1;
		v.dither = dither;
		if (lit)
		{
			v.r = c.r;
			v.g = c.g;
			v.b = c.b;
		}
		else
			v.r = v.g = v.b = 128;
		v.a = 255;
	}

	if (g_traceOn)
	{
		// where the corners fall on the screen, as the console's polygons' are written. One the
		// near plane cuts off, behind the camera too, is written where the line through it and
		// the camera meets the screen's plane, with its own depth (negative behind): the place
		// times the depth, and the depth, still run evenly along the polygon's edges and across
		// it, so what follows the trace finds where the part that is drawn falls
		GrVertex corner[4];
		unsigned long long id[4];
		for (int i = 0; i < count; i++)
		{
			const PsyX_MeshVertex& s = m.v[count == 4 ? quadOrder[i] : i];
			const float z = s.z > 0.001f || s.z < -0.001f ? s.z : (s.z < 0.0f ? -0.001f : 0.001f);
			corner[i].x = cx + s.x * h / z;
			corner[i].y = cy + s.y * h / z;
			corner[i].w = z;
			corner[i].u = textured ? s.u : 0;
			corner[i].v = textured ? s.v : 0;
			corner[i].page = textured ? m.tpage : 0;
			corner[i].clut = textured ? m.clut : 0;
			id[i] = mesh.object ? (mesh.object | s.n) : 0;
		}
		Trace_Begin(polyTag);
		Trace_Corners(corner, id, count);
		// an untextured one's too, all 0: the corners' depths are written with them
		Trace_Texcoords(corner, count);
		Trace_EndPolygon(m.code, textured ? ((unsigned int)m.v[0].u | (unsigned int)m.v[0].v << 8 | (unsigned int)m.clut << 16) ^
			(unsigned int)m.tpage << 16 : 0u);
		Trace_Begin(polyTag);
	}

	if (count == 4)
	{
		TriangulateQuad();
		g_vertexIndex += 6;
	}
	else
		g_vertexIndex += 3;

	g_meshPolygonsDrawn++;
	g_subpixelTotal += count;
	g_subpixelExact += count;
	g_subpixelPolygons++;
	g_subpixelPerspectivePolygons++;
	return 1;
}

// The see-through depth-tested polygons, lines and points held back (PSYX_MESH_DEPTH_TESTED): drawn
// after the meshes that follow them, when a packet that is not a mesh comes or the table ends
struct DeferredMesh
{
	P_TAG*				polyTag;
	Mesh				mesh;
	const MeshPolygon*	polygon;
	float				cx, cy;
	int					tpage;		// the drawing environment's when it was held back: an untextured one blends by it
};
static std::vector<DeferredMesh> g_meshDeferred;

static void FlushDeferredMeshes()
{
	if (g_meshDeferred.empty())
		return;

	const int tpage = activeDrawEnv.tpage;
	for (size_t i = 0; i < g_meshDeferred.size(); i++)
	{
		const DeferredMesh& d = g_meshDeferred[i];
		activeDrawEnv.tpage = d.tpage;
		const int drawn = d.polygon->count < 3 ? ProcessMeshFlat(d.polyTag, d.mesh, *d.polygon, d.cx, d.cy)
			: EmitMeshPolygon(d.polyTag, d.mesh, *d.polygon, d.cx, d.cy);
		if (!drawn)
		{
			g_meshPolygonsDropped += (unsigned int)(g_meshDeferred.size() - i);
			break;
		}
	}
	g_meshDeferred.clear();
	activeDrawEnv.tpage = tpage;
}

static int ProcessMesh(P_TAG* polyTag)
{
#if USE_SUBPIXEL_VERTICES
	const u_int* words = reinterpret_cast<const u_int*>(polyTag) + P_LEN;
	Mesh mesh;
	if (!Mesh_Find(words[0], words[1], &mesh))
	{
		g_meshPolygonsDropped++;
		return 2;
	}

	float ofsX, ofsY;
	DrawEnvOffset(ofsX, ofsY);
	const float cx = mesh.ofx + ofsX, cy = mesh.ofy + ofsY;

	g_meshesDrawn++;
	const bool depths = GR_MeshDepthAvailable() != 0;
	for (unsigned int k = 0; k < mesh.count; k++)
	{
		const MeshPolygon& m = mesh.polygons[k];
		if (depths && m.depth == PSYX_MESH_DEPTH_TESTED)
		{
			DeferredMesh d = { polyTag, mesh, &m, cx, cy, activeDrawEnv.tpage };
			g_meshDeferred.push_back(d);
			continue;
		}
		if (!(m.count < 3 ? ProcessMeshFlat(polyTag, mesh, m, cx, cy) : EmitMeshPolygon(polyTag, mesh, m, cx, cy)))
		{
			g_meshPolygonsDropped += mesh.count - k;
			break;
		}
	}
#else
	(void)polyTag;
#endif
	return 2;
}

static int ProcessPsyXPrims(P_TAG* polyTag)
{
	const int primType = polyTag->code & 0xF0;
	const int primSubType = polyTag->code & 0x0F;

	switch (primSubType)
	{
	case 0x01:
	{
		DR_PSYX_TEX* psytex = (DR_PSYX_TEX*)polyTag;
		overrideTexture = psytex->code[0] & 0xFFFFFF;
		overrideTextureWidth = psytex->code[1] & 0xFFF;
		overrideTextureHeight = psytex->code[1] >> 16 & 0xFFF;
		return 2;
	}
	case 0x02:
	{
		// [A] Psy-X custom texture packet
		DR_PSYX_DBGMARKER* psydbg = (DR_PSYX_DBGMARKER*)polyTag;
		currentSplitDebugText = psydbg->text;
		return 2;
	}
	case 0x03:
		return ProcessMesh(polyTag);
	}

	return 0;
}

// Processes primitive
// returns processed primitive primLength in longs
static void Between_PrimHook(P_TAG* polyTag, int first);

int ParsePrimitive(P_TAG* polyTag)
{
	const int primType = polyTag->code & 0xF0;
	const int betweenFirst = g_vertexIndex;

	AnchorShift(polyTag);
	Trace_Begin(polyTag);

	int primLength = 0;

	switch (primType)
	{
	case 0x00:
	{
		const int primSubType = polyTag->code & 0x0F;
		if (primSubType == 0x0)
		{
			primLength = 3;
		}
		else if (primSubType == 0x1)
		{
			DR_MOVE* drmove = (DR_MOVE*)polyTag;

			const int y = drmove->code[3] >> 0x10 & 0xFFFF;
			const int x = drmove->code[3] & 0xFFFF;

			RECT16 rect;
			*(uint*)&rect.x = *(uint*)&drmove->code[2];
			*(uint*)&rect.w = *(uint*)&drmove->code[4];

			MoveImage(&rect, x, y);
			primLength = 5;
		}
		break;
	}
	case 0x20:
		// Flat polygons
		primLength = ProcessFlatPoly(polyTag);
		break;
	case 0x30:
		// Gouraud shaded polygons
		primLength = ProcessGouraudPoly(polyTag);
		break;
	case 0x40:
		// Flat (single colour) Lines
		primLength = ProcessFlatLines(polyTag);
		break;
	case 0x50:
		// Gouraud lines
		primLength = ProcessGouraudLines(polyTag);
		break;
	case 0x60:
	case 0x70:
		// TILE and SPRT
		primLength = ProcessTileAndSprt(polyTag);
		break;
	case 0xA0:
		// DR_LOAD
		{
			DR_LOAD* drload = (DR_LOAD*)polyTag;

			RECT16 rect;
			*(uint*)&rect.x = *(uint*)&drload->code[1];
			*(uint*)&rect.w = *(uint*)&drload->code[2];

			LoadImage(&rect, (u_long*)drload->p);
			//Emulator_UpdateVRAM();			// FIXME: should it be updated immediately?

			// FIXME: is there othercommands?
		}
		primLength = getlen(polyTag);
		break;
	case 0xB0:
		// [A] Psy-X custom primitives
		primLength = ProcessPsyXPrims(polyTag);
		break;
	case 0xE0:
		// Draw Env setup
		primLength = ProcessDrawEnv(polyTag);
		break;
	//default:
	//	eprinterr("got %0x primitive\n", primType);
	}

	Trace_End(polyTag);
	if (g_betOpenScene())
		Between_PrimHook(polyTag, betweenFirst);

	if(primLength == 0)
	{
		eprinterr("Unhandled zero length %0x primitive\n", primType);
	}

	return primLength;
}

// A table parsed into the motion trace alone, for tests without a window: a scene of its own, which
// ends as PsyX_EndScene ends one, without the drawing
void Mesh_NextScene(void);

void PsyX_Trace_OTag(void* ot)
{
	// (not a scene: nothing of it kept for frames between)
	const int betweenOpen = g_betOpenSceneSet(-1);
	ClearSplits();
	Trace_BeginScene();
	ParsePrimitivesLinkedList((u_long*)ot, 0);
	ClearSplits();
#if USE_SUBPIXEL_VERTICES
	Subpixel_NextFrame();
#endif
	Trace_EndScene();
	Moved_NextScene();
	Mesh_NextScene();
	g_betOpenSceneSet(betweenOpen);
}

// --- Frames between the game's scenes (PsyX_Between_*) ---------------------------------------------
//
// While on, each scene is kept as it was drawn: the vertices and splits of each display list sent, and
// for each primitive what it is (its kind and texture: a key), where its vertices are, and its line of
// the motion trace. A scene's primitives are found in the scene before by their keys: each the one with
// the same key at the same place among them, when both scenes have as many, or else the nearest; not
// one further than BETWEEN_FARTHEST pixels. A scene is then drawn again from what its target held as it
// began (GR_Between_*), each primitive found placed a share of the way from where it was in the scene
// before, its colour too, and one not found where it is: in the place of what the game drew, at the
// scene's end, and between two scenes for the frames between

#include <unordered_map>

#define BETWEEN_FARTHEST	96.0f	// the console's pixels a primitive moves at most from a scene to the next
#define BETWEEN_GROUP_MOST	256		// a key's primitives found by the nearest, at most; more by their order
#define BETWEEN_CUT			4		// a scene with fewer than one in so many primitives found is a cut
#define BETWEEN_JUMP		12.0f	// a primitive moving further from one scene to the next jumps, unless it was moving
#define BETWEEN_JUMP_RATIO	3.0f	// at least a third as far in the scene before
#define BETWEEN_WALK		4		// primitives of a key left out of either list where the two differ, at most
#define BETWEEN_SPLIT		1.5f	// two places a corner is said to come from, further apart: not the same vertex
#define BETWEEN_SHAPE		2.0f	// the pixels a primitive's corners may move about its middle,
#define BETWEEN_SHAPE_SHARE	0.25f	// and the share of its size, from one scene to the next

struct BetweenBatch
{
	int first, count;					// its vertices in the scene's
	std::vector<GPUDrawSplit> splits;	// their startVertex the batch's
	bool depthFresh;					// its table's depths cleared before its first depth-tested split
};

struct BetweenPrim
{
	unsigned long long key;
	int code;				// its packet's code
	int first, count;		// its vertices in the scene's
	float cx, cy;			// its middle
	float size;				// its larger side
	unsigned long long place;	// its corners' places (a hash)
	bool solid;				// of the 3D: every corner projected, with a depth
	bool moved;				// found in the scene before, by
	float mx, my;			// so far (BetweenMatch)
	int trace;				// its trace line, or -1
};

struct BetweenScene
{
	std::vector<GrVertex> vertices;
	std::vector<BetweenBatch> batches;
	std::vector<BetweenPrim> prims;
	std::vector<TracePrim> traces;
	std::vector<int> found;	// for each primitive, the scene before's it was, or -1 (BetweenMatch)
	std::vector<char> still;	// for each, another thing at its place in the scene before: drawn as it is
	std::vector<int> from;	// for each vertex, the scene before's it is placed from, or -1
	std::vector<TracePrim> traceWas;	// for each trace line of a polygon placed by its vertices alone,
	std::vector<char> traceWasSet;		// the line it is placed from
	int foundCount, stillCount, refused, placed;
	bool cut;				// nothing placed between it and the scene before
	DISPENV dispenv;
	int base;				// GR_Between_Save's slot, or -1
	bool ok;				// it can be drawn again: no mesh, nothing pending at its end
};

static BetweenScene g_betScenes[3];
static int g_betRecord = 0;
static int g_betOpen = -1;				// the scene being recorded
static int g_betNew = -1, g_betOld = -1;	// the last two recorded
static size_t g_betBatchPrims = 0;		// the open batch's primitives: their first is the batch's
static int g_betShare = 4096;			// the share the scene ending is drawn at
static char g_betLabel[128];
static unsigned int g_betCounts[PSYX_BETWEEN_COUNTS];
static bool g_betCut = false;			// the next scene ended is a cut (PsyX_Between_Cut)

extern "C" void PsyX_Between_Record(int on)
{
	g_betRecord = on != 0;
	if (!g_betRecord)
	{
		g_betOpen = g_betNew = g_betOld = -1;
		g_betCut = false;
	}
}

extern "C" void PsyX_Between_Cut(void)
{
	g_betCut = true;
}

extern "C" void PsyX_Between_Shown(int share, const char* label)
{
	g_betShare = share;
	snprintf(g_betLabel, sizeof(g_betLabel), "%s", label ? label : "");
}

extern "C" void PsyX_Between_Counts(unsigned int* counts)
{
	for (int i = 0; i < PSYX_BETWEEN_COUNTS; i++)
		counts[i] = g_betCounts[i];
}

static unsigned long long BetweenHash(unsigned long long h, unsigned int v)
{
	for (int i = 0; i < 4; i++)
	{
		h ^= (v >> (i * 8)) & 0xFF;
		h *= 0x100000001B3ull;
	}
	return h;
}

void Between_SceneBegin(void)
{
	if (!g_betRecord)
	{
		g_betOpen = -1;
		return;
	}
	int slot = 0;
	while (slot == g_betNew || slot == g_betOld)
		slot++;
	BetweenScene& s = g_betScenes[slot];
	s.vertices.clear();
	s.batches.clear();
	s.prims.clear();
	s.traces.clear();
	s.found.clear();
	s.still.clear();
	s.from.clear();
	s.traceWas.clear();
	s.traceWasSet.clear();
	s.foundCount = s.stillCount = s.refused = s.placed = 0;
	s.cut = true;
	s.ok = true;
	s.base = GR_Between_Save(slot) ? slot : -1;
	g_betOpen = slot;
	g_betBatchPrims = 0;
}

static void Between_Prim(int code, int first)
{
	BetweenScene& s = g_betScenes[g_betOpen];
	TracePrim trace;
	const bool traced = Trace_TakeLast(&trace);
	const int count = g_vertexIndex - first;
	if (count <= 0)
		return;
	BetweenPrim p;
	unsigned long long h = 0xCBF29CE484222325ull;
	h = BetweenHash(h, (unsigned int)s.batches.size());
	h = BetweenHash(h, (unsigned int)code);
	h = BetweenHash(h, (unsigned int)count);
	// a vector shape's: the texels it stands for, as a sprite's key has them in its vertices
	h = BetweenHash(h, g_vectorKey);
	g_vectorKey = 0;
	float cx = 0.0f, cy = 0.0f;
	float x0 = 1e30f, y0 = 1e30f, x1 = -1e30f, y1 = -1e30f;
	unsigned long long place = 0xCBF29CE484222325ull;
	place = BetweenHash(place, (unsigned int)count);
	p.solid = true;
	for (int i = first; i < g_vertexIndex; i++)
	{
		const GrVertex& v = g_vertexBuffer[i];
		h = BetweenHash(h, (unsigned int)(int)v.page | (unsigned int)(int)v.clut << 16);
		h = BetweenHash(h, (unsigned int)v.u | (unsigned int)v.v << 8 | (unsigned int)(unsigned char)v._p1 << 16);
		place = BetweenHash(place, (unsigned int)lroundf((float)v.x * 64.0f));
		place = BetweenHash(place, (unsigned int)lroundf((float)v.y * 64.0f));
		cx += (float)v.x;
		cy += (float)v.y;
		x0 = fminf(x0, (float)v.x);
		x1 = fmaxf(x1, (float)v.x);
		y0 = fminf(y0, (float)v.y);
		y1 = fmaxf(y1, (float)v.y);
#if USE_SUBPIXEL_VERTICES
		if (!(v.w > 0.0f))
			p.solid = false;
#else
		p.solid = false;
#endif
	}
	p.place = place;
	p.size = fmaxf(x1 - x0, y1 - y0);
	p.moved = false;
	p.mx = p.my = 0.0f;
	p.key = h;
	p.code = code & 0xFF;
	p.first = first;
	p.count = count;
	p.cx = cx / count;
	p.cy = cy / count;
	p.trace = -1;
	if (traced)
	{
		p.trace = (int)s.traces.size();
		s.traces.push_back(trace);
	}
	s.prims.push_back(p);
}

static void Between_Batch(void)
{
	BetweenScene& s = g_betScenes[g_betOpen];
	if (g_vertexIndex <= 0)
		return;
	BetweenBatch b;
	b.first = (int)s.vertices.size();
	b.count = g_vertexIndex;
	b.depthFresh = g_meshDepthFresh;
	s.vertices.insert(s.vertices.end(), g_vertexBuffer, g_vertexBuffer + g_vertexIndex);
	for (int i = 1; i <= g_splitIndex; i++)
		b.splits.push_back(g_splits[i]);
	if (!b.splits.empty())
		b.splits.back().numVerts = g_vertexIndex - b.splits.back().startVertex;
	for (size_t i = g_betBatchPrims; i < s.prims.size(); i++)
		s.prims[i].first += b.first;
	g_betBatchPrims = s.prims.size();
	s.batches.push_back(b);
}

// The new scene's primitives found in the old one's, refused where the partner is not the same thing,
// and the vertices of its 3D placed by those found (BetweenScene's found, still, from)

static inline float BetweenDistance(const BetweenPrim& p, const BetweenPrim& q)
{
	const float dx = q.cx - p.cx, dy = q.cy - p.cy;
	return sqrtf(dx * dx + dy * dy);
}

// How far q is from where p was going: its place moved on as it moved into the scene before (a scroll,
// a turn, keep their pace from a 60th of a second to the next), which tells the next row of a grid from
// the same row moved on
static inline float BetweenMiss(const BetweenPrim& p, const BetweenPrim& q)
{
	const float dx = q.cx - p.cx - p.mx, dy = q.cy - p.cy - p.my;
	return sqrtf(dx * dx + dy * dy);
}

// The same corners: as many, each where the other's is (to a 64th of a pixel)
static bool BetweenSamePlace(const BetweenScene& now, const BetweenPrim& q, const BetweenScene& before, const BetweenPrim& p)
{
	if (p.count != q.count)
		return false;
	for (int i = 0; i < q.count; i++)
	{
		const GrVertex& v = now.vertices[q.first + i];
		const GrVertex& w = before.vertices[p.first + i];
		if (fabsf((float)v.x - (float)w.x) > 1.0f / 64.0f || fabsf((float)v.y - (float)w.y) > 1.0f / 64.0f)
			return false;
	}
	return true;
}

// Whether p (the scene before's) may be q's partner: not too far, of the same shape near enough (a
// polygon in perspective changes its shape a little from a 60th of a second to the next; a mirrored
// face, or another glyph, by much more), and not a jump: a thing found standing still (or nearly) in
// the scene before that is suddenly elsewhere is drawn there, as the console shows it, not swept across
static bool BetweenAcceptable(const BetweenScene& now, const BetweenPrim& q, const BetweenScene& before, const BetweenPrim& p)
{
	const float d = BetweenDistance(p, q);
	if (d > BETWEEN_FARTHEST)
		return false;
	if (d > BETWEEN_JUMP && p.moved && sqrtf(p.mx * p.mx + p.my * p.my) * BETWEEN_JUMP_RATIO < d)
		return false;
	const float slack = BETWEEN_SHAPE + BETWEEN_SHAPE_SHARE * fmaxf(p.size, q.size);
	for (int i = 0; i < q.count; i++)
	{
		const GrVertex& v = now.vertices[q.first + i];
		const GrVertex& w = before.vertices[p.first + i];
		if (fabsf(((float)v.x - q.cx) - ((float)w.x - p.cx)) > slack || fabsf(((float)v.y - q.cy) - ((float)w.y - p.cy)) > slack)
			return false;
	}
	return true;
}

static inline long long BetweenPlaceKey(float x, float y)
{
	return (long long)lroundf(x * 64.0f) * 0x100000000ll + (long long)(lroundf(y * 64.0f) & 0xFFFFFFFF);
}

struct BetweenVote
{
	int from;		// the scene before's vertex
	bool split;		// voted two places
};

static void BetweenMatch(BetweenScene& now, const BetweenScene& before)
{
	const size_t n = now.prims.size();
	now.found.assign(n, -1);
	now.still.assign(n, 0);
	now.from.assign(now.vertices.size(), -1);
	now.foundCount = 0;
	now.stillCount = 0;
	now.refused = 0;
	now.placed = 0;
	std::vector<char> taken(before.prims.size(), 0);

	// 1. what is at the same place: the same thing, its colour perhaps changed, or another thing in its
	// place (a glyph of another palette as a menu's choice moves, a number changed); found when it has
	// the same key, and else drawn as it is now, neither taken for something that moved
	std::unordered_multimap<unsigned long long, int> places;
	for (size_t i = 0; i < before.prims.size(); i++)
		places.emplace(before.prims[i].place, (int)i);
	for (int pass = 0; pass < 2; pass++)
	{
		for (size_t i = 0; i < n; i++)
		{
			const BetweenPrim& q = now.prims[i];
			if (now.found[i] >= 0 || now.still[i])
				continue;
			auto range = places.equal_range(q.place);
			for (auto it = range.first; it != range.second; ++it)
			{
				const int k = it->second;
				const BetweenPrim& p = before.prims[k];
				if (taken[k] || (pass == 0 && p.key != q.key) || !BetweenSamePlace(now, q, before, p))
					continue;
				taken[k] = 1;
				if (p.key == q.key)
					now.found[i] = k;
				else
					now.still[i] = 1;
				break;
			}
		}
	}

	// 2. what moved, by its key: in the order of the display list, when both scenes have as many of the
	// key and those paired keep their order on the screen and are each acceptable; else each the
	// nearest, when it is the other's nearest too and clearly nearer than the next (two glyphs alike,
	// or a model's faces drawn in another order as it turns, are not swapped)
	std::unordered_map<unsigned long long, std::vector<int>> was, is;
	for (size_t i = 0; i < before.prims.size(); i++)
		if (!taken[i])
			was[before.prims[i].key].push_back((int)i);
	for (size_t i = 0; i < n; i++)
		if (now.found[i] < 0 && !now.still[i])
			is[now.prims[i].key].push_back((int)i);

	for (auto& group : is)
	{
		auto w = was.find(group.first);
		if (w == was.end())
			continue;
		std::vector<int> a = w->second;
		std::vector<int> b = group.second;
		{
			// by their order: walked along both lists, a few left out of either where they differ (a
			// face turned away, another turned to the camera), each pair acceptable, and not where two
			// neighbours in the list changed places on the screen (a model's faces sorted anew as it
			// turns); when most are, those are taken, and the rest found by the nearest
			std::vector<int> pa, pb;
			size_t i = 0, j = 0;
			while (i < a.size() && j < b.size())
			{
				// the pair here, or one a few further along either list where that is clearly nearer
				// where it was going (the lists differ there)
				const float here = BetweenAcceptable(now, now.prims[b[j]], before, before.prims[a[i]]) ?
					BetweenMiss(before.prims[a[i]], now.prims[b[j]]) : 1e30f;
				int skip = 0;
				float best = here;
				for (int k = 1; k <= BETWEEN_WALK; k++)
				{
					if (i + k < a.size())
					{
						const float d = BetweenMiss(before.prims[a[i + k]], now.prims[b[j]]);
						if (d * 2.0f + 1.0f <= best && BetweenAcceptable(now, now.prims[b[j]], before, before.prims[a[i + k]]))
						{
							best = d;
							skip = k;
						}
					}
					if (j + k < b.size())
					{
						const float d = BetweenMiss(before.prims[a[i]], now.prims[b[j + k]]);
						if (d * 2.0f + 1.0f <= best && BetweenAcceptable(now, now.prims[b[j + k]], before, before.prims[a[i]]))
						{
							best = d;
							skip = -k;
						}
					}
				}
				if (!skip && here < 1e30f)
				{
					pa.push_back(a[i++]);
					pb.push_back(b[j++]);
					continue;
				}
				if (skip > 0)
					i += skip;
				else if (skip < 0)
					j += -skip;
				else
				{
					i++;
					j++;
				}
			}
			const size_t m = pa.size();
			std::vector<char> ok(m, 1), cross(m + 1, 0);
			for (size_t k = 0; k < m; k++)
			{
				if (k > 0)
				{
					const BetweenPrim& p0 = before.prims[pa[k - 1]];
					const BetweenPrim& q0 = now.prims[pb[k - 1]];
					const BetweenPrim& p = before.prims[pa[k]];
					const BetweenPrim& q = now.prims[pb[k]];
					const float ax = p.cx - p0.cx, bx = q.cx - q0.cx, ay = p.cy - p0.cy, by = q.cy - q0.cy;
					cross[k] = (ax * bx < 0.0f && fabsf(ax) > 0.5f && fabsf(bx) > 0.5f) ||
						(ay * by < 0.0f && fabsf(ay) > 0.5f && fabsf(by) > 0.5f);
				}
			}
			size_t good = 0;
			for (size_t k = 0; k < m; k++)
			{
				ok[k] = ok[k] && !cross[k] && !cross[k + 1];
				good += ok[k];
			}
			if (good * 2 >= std::max(a.size(), b.size()))
			{
				std::vector<char> tookA(before.prims.size(), 0);
				for (size_t k = 0; k < m; k++)
				{
					if (!ok[k])
						continue;
					now.found[pb[k]] = pa[k];
					tookA[pa[k]] = 1;
				}
				std::vector<int> restA, restB;
				for (int k : a)
					if (!tookA[k])
						restA.push_back(k);
				for (int k : b)
					if (now.found[k] < 0)
						restB.push_back(k);
				a.swap(restA);
				b.swap(restB);
				if (b.empty() || a.empty())
				{
					now.refused += (int)b.size();
					continue;
				}
			}
		}
		if (a.size() * b.size() > BETWEEN_GROUP_MOST * BETWEEN_GROUP_MOST)
		{
			now.refused += (int)b.size();
			continue;
		}
		// each's nearest and the next nearest distance, both ways
		std::vector<int> nearA(a.size(), -1), nearB(b.size(), -1);
		std::vector<float> dA(a.size(), 1e30f), dA2(a.size(), 1e30f), dB(b.size(), 1e30f), dB2(b.size(), 1e30f);
		for (size_t j = 0; j < b.size(); j++)
		{
			for (size_t k = 0; k < a.size(); k++)
			{
				const float d = BetweenMiss(before.prims[a[k]], now.prims[b[j]]);
				if (d < dB[j]) { dB2[j] = dB[j]; dB[j] = d; nearB[j] = (int)k; }
				else if (d < dB2[j]) dB2[j] = d;
				if (d < dA[k]) { dA2[k] = dA[k]; dA[k] = d; nearA[k] = (int)j; }
				else if (d < dA2[k]) dA2[k] = d;
			}
		}
		for (size_t j = 0; j < b.size(); j++)
		{
			const int k = nearB[j];
			const BetweenPrim& q = now.prims[b[j]];
			if (k < 0 || nearA[k] != (int)j || dB2[j] < dB[j] * 2.0f + 1.0f || dA2[k] < dA[k] * 2.0f + 1.0f ||
				!BetweenAcceptable(now, q, before, before.prims[a[k]]))
			{
				now.refused++;
				continue;
			}
			now.found[b[j]] = a[k];
		}
	}

	// 3. the vertices: each place of the new scene's corners comes from the place of the old one's that
	// every pair found there says; a pair whose corner is said to come from two places (a face of a
	// model taken for its mirror image, which shares its corners with faces found rightly) is refused,
	// until all agree
	std::unordered_map<long long, BetweenVote> votes;
	for (int round = 0; round < 4; round++)
	{
		votes.clear();
		for (size_t i = 0; i < n; i++)
		{
			const int f = now.found[i];
			if (f < 0)
				continue;
			const BetweenPrim& q = now.prims[i];
			const BetweenPrim& p = before.prims[f];
			for (int c = 0; c < q.count; c++)
			{
				const GrVertex& v = now.vertices[q.first + c];
				const int from = p.first + c;
				auto ins = votes.emplace(BetweenPlaceKey(v.x, v.y), BetweenVote{ from, false });
				if (!ins.second && !ins.first->second.split)
				{
					const GrVertex& u = before.vertices[ins.first->second.from];
					const GrVertex& w = before.vertices[from];
					if (fabsf((float)u.x - (float)w.x) > BETWEEN_SPLIT || fabsf((float)u.y - (float)w.y) > BETWEEN_SPLIT)
						ins.first->second.split = true;
				}
			}
		}
		int dropped = 0;
		for (size_t i = 0; i < n; i++)
		{
			if (now.found[i] < 0)
				continue;
			const BetweenPrim& q = now.prims[i];
			for (int c = 0; c < q.count; c++)
			{
				const GrVertex& v = now.vertices[q.first + c];
				if (votes[BetweenPlaceKey(v.x, v.y)].split)
				{
					now.found[i] = -1;
					now.refused++;
					dropped++;
					break;
				}
			}
		}
		if (!dropped)
			break;
	}

	// what each vertex is placed from: a primitive found, its partner's; a polygon of the 3D not found
	// (a face turned to the camera this frame, one refused), at each corner the vertex the pairs agree on
	// there, so that the faces about it keep meeting it
	for (size_t i = 0; i < n; i++)
	{
		const BetweenPrim& q = now.prims[i];
		const int f = now.found[i];
		if (f >= 0)
		{
			now.foundCount++;
			for (int c = 0; c < q.count; c++)
				now.from[q.first + c] = before.prims[f].first + c;
			continue;
		}
		if (now.still[i])
		{
			now.stillCount++;
			continue;
		}
		if (!q.solid)
			continue;
		int got = 0;
		for (int c = 0; c < q.count; c++)
		{
			const GrVertex& v = now.vertices[q.first + c];
			auto it = votes.find(BetweenPlaceKey(v.x, v.y));
			if (it != votes.end() && !it->second.split)
			{
				now.from[q.first + c] = it->second.from;
				got++;
			}
		}
		now.placed += got > 0;
	}
	// each primitive's motion, for the next scene's jumps
	for (size_t i = 0; i < n; i++)
	{
		BetweenPrim& q = now.prims[i];
		const int f = now.found[i];
		q.moved = f >= 0;
		q.mx = f >= 0 ? q.cx - before.prims[f].cx : 0.0f;
		q.my = f >= 0 ? q.cy - before.prims[f].cy : 0.0f;
	}
}

// The trace's lines of the polygons of the 3D placed by their vertices (BetweenMatch): each corner from
// the trace's corner that the lines found there say
static void BetweenMatchTraces(BetweenScene& now, const BetweenScene& before)
{
	now.traceWas.clear();
	now.traceWasSet.assign(now.traces.size(), 0);
	if (now.traces.empty() || !now.placed)
		return;
	now.traceWas.resize(now.traces.size());
	struct Corner { float x, y, w; bool split; };
	std::unordered_map<long long, Corner> corners;
	for (size_t i = 0; i < now.prims.size(); i++)
	{
		const BetweenPrim& q = now.prims[i];
		const int f = now.found[i];
		if (f < 0 || q.trace < 0 || before.prims[f].trace < 0)
			continue;
		const TracePrim& line = now.traces[q.trace];
		const TracePrim& old = before.traces[before.prims[f].trace];
		for (int c = 0; c < line.corners && c < old.corners; c++)
		{
			auto ins = corners.emplace(BetweenPlaceKey(line.x[c], line.y[c]), Corner{ old.x[c], old.y[c], old.w[c], false });
			if (!ins.second && (fabsf(ins.first->second.x - old.x[c]) > 1.0f / 64.0f || fabsf(ins.first->second.y - old.y[c]) > 1.0f / 64.0f))
				ins.first->second.split = true;
		}
	}
	for (size_t i = 0; i < now.prims.size(); i++)
	{
		const BetweenPrim& q = now.prims[i];
		if (now.found[i] >= 0 || now.still[i] || !q.solid || q.trace < 0)
			continue;
		TracePrim was = now.traces[q.trace];
		bool any = false;
		for (int c = 0; c < was.corners; c++)
		{
			auto it = corners.find(BetweenPlaceKey(was.x[c], was.y[c]));
			if (it == corners.end() || it->second.split)
				continue;
			was.x[c] = it->second.x;
			was.y[c] = it->second.y;
			was.w[c] = it->second.w;
			any = true;
		}
		if (any)
		{
			now.traceWas[q.trace] = was;
			now.traceWasSet[q.trace] = 1;
		}
	}
}

static inline float BetweenLerp(float a, float b, float t)
{
	return a + (b - a) * t;
}

// Draws the scene now, from what its target held as it began, each vertex placed share/4096 of the way
// from the scene before's it comes from (BetweenMatch), and a primitive found its colour too; their
// trace lines written
static void Between_Render(const BetweenScene& now, const BetweenScene* before, int share)
{
	const float t = (float)share / 4096.0f;
	const bool placed = before && !now.cut && share < 4096;
	GR_Between_Restore(now.base);

	size_t p = 0;
	for (const BetweenBatch& b : now.batches)
	{
		memcpy(g_vertexBuffer, &now.vertices[b.first], sizeof(GrVertex) * b.count);
		for (; p < now.prims.size() && now.prims[p].first < b.first + b.count; p++)
		{
			if (!placed)
				continue;
			const BetweenPrim& q = now.prims[p];
			const bool tint = now.found[p] >= 0;
			for (int i = 0; i < q.count; i++)
			{
				const int from = now.from[q.first + i];
				if (from < 0)
					continue;
				GrVertex& v = g_vertexBuffer[q.first - b.first + i];
				const GrVertex& w = before->vertices[from];
				v.x = BetweenLerp(w.x, v.x, t);
				v.y = BetweenLerp(w.y, v.y, t);
#if USE_SUBPIXEL_VERTICES
				if (v.w > 0.0f && w.w > 0.0f)
					v.w = BetweenLerp(w.w, v.w, t);
				v.depth = BetweenLerp(w.depth, v.depth, t);
#endif
				if (!tint)
					continue;
				v.r = (u_char)lroundf(BetweenLerp(w.r, v.r, t));
				v.g = (u_char)lroundf(BetweenLerp(w.g, v.g, t));
				v.b = (u_char)lroundf(BetweenLerp(w.b, v.b, t));
			}
		}
		if (!b.splits.empty())
			FetchSampled(g_vertexBuffer, &b.splits[0], (int)b.splits.size());
		GR_UpdateVertexBuffer(g_vertexBuffer, b.count);
		g_meshDepthFresh = b.depthFresh;	// drawn again, the depths of its table's own (PsyX_Depth_Add)
		for (const GPUDrawSplit& split : b.splits)
		{
			if (split.numVerts && (split.areaAnchored || DrawEnvOnScreen(split.drawenv, split.dispenv)))
				DrawSplit(split);
		}
	}
	GR_SetMeshDepth(0);

	if (!g_traceOn)
		return;
	for (size_t i = 0; i < now.prims.size(); i++)
	{
		const BetweenPrim& q = now.prims[i];
		if (q.trace < 0)
			continue;
		TracePrim line = now.traces[q.trace];
		const int f = now.found[i];
		const TracePrim* was = NULL;
		if (placed && f >= 0 && before->prims[f].trace >= 0)
			was = &before->traces[before->prims[f].trace];
		else if (placed && f < 0 && q.trace < (int)now.traceWasSet.size() && now.traceWasSet[q.trace])
			was = &now.traceWas[q.trace];
		if (was)
		{
			for (int c = 0; c < line.corners && c < was->corners; c++)
			{
				line.x[c] = BetweenLerp(was->x[c], line.x[c], t);
				line.y[c] = BetweenLerp(was->y[c], line.y[c], t);
				if (line.w[c] > 0.0f && was->w[c] > 0.0f)
					line.w[c] = BetweenLerp(was->w[c], line.w[c], t);
			}
		}
		Trace_WritePrim(line);
	}
}


static bool BetweenDrawable(int scene)
{
	if (scene < 0)
		return false;
	const BetweenScene& s = g_betScenes[scene];
	return s.ok && s.base >= 0 && !s.batches.empty();
}

// At a scene's end, before it is shown: kept, and drawn again at the share PsyX_Between_Shown gave;
// 1 if so, what the game drew having been stored as the frame shown (GR_StoreFrameBuffer) first
int Between_SceneEnd(void)
{
	g_betCounts[PSYX_BETWEEN_ENDED]++;
	if (g_betOpen < 0)
		return 0;
	const int scene = g_betOpen;
	g_betOpen = -1;
	BetweenScene& s = g_betScenes[scene];
	// what is left unsent: drawn later, in another scene
	if (g_vertexIndex > 0)
		s.ok = false;
	s.dispenv = activeDispEnv;
	g_betCounts[PSYX_BETWEEN_SCENES]++;
	g_betOld = g_betNew;
	g_betNew = scene;
	if (!BetweenDrawable(scene))
	{
		g_betCounts[PSYX_BETWEEN_UNDRAWABLE]++;
		return 0;
	}

	const bool asked = g_betCut;
	g_betCut = false;
	const BetweenScene* before = !asked && BetweenDrawable(g_betOld) ? &g_betScenes[g_betOld] : NULL;
	if (before && (before->dispenv.disp.x != s.dispenv.disp.x || before->dispenv.disp.y != s.dispenv.disp.y ||
		before->dispenv.disp.w != s.dispenv.disp.w || before->dispenv.disp.h != s.dispenv.disp.h))
		before = NULL;
	if (before)
	{
		BetweenMatch(s, *before);
		BetweenMatchTraces(s, *before);
		s.cut = (size_t)(s.foundCount + s.stillCount) * BETWEEN_CUT < s.prims.size();
	}
	else
	{
		s.found.assign(s.prims.size(), -1);
		s.still.assign(s.prims.size(), 0);
		s.from.assign(s.vertices.size(), -1);
		s.cut = asked;
	}
	g_betCounts[PSYX_BETWEEN_PRIMS] += (unsigned int)s.prims.size();
	if (!s.cut)
	{
		g_betCounts[PSYX_BETWEEN_FOUND] += (unsigned int)s.foundCount;
		g_betCounts[PSYX_BETWEEN_STILL] += (unsigned int)s.stillCount;
		g_betCounts[PSYX_BETWEEN_REFUSED] += (unsigned int)s.refused;
		g_betCounts[PSYX_BETWEEN_PLACED] += (unsigned int)s.placed;
	}
	if (s.cut)
		g_betCounts[PSYX_BETWEEN_CUTS]++;

	g_betCounts[PSYX_BETWEEN_DRAWN]++;
	// (the frame the game reads back, as it drew it)
	GR_StoreFrameBuffer(activeDispEnv.disp.x, activeDispEnv.disp.y, activeDispEnv.disp.w, activeDispEnv.disp.h);
	Trace_RestartScene(g_betLabel);
	Between_Render(s, before, g_betShare);
	g_betLabel[0] = 0;
	return 1;
}

extern "C" int PsyX_Between_Draw(int share, const char* label)
{
	if (!g_betRecord || !BetweenDrawable(g_betNew) || g_vertexIndex > 0)
		return 0;
	const BetweenScene& s = g_betScenes[g_betNew];
	if (!GR_Between_Use(s.base))
		return 0;
	const BetweenScene* before = !s.cut && BetweenDrawable(g_betOld) ? &g_betScenes[g_betOld] : NULL;
	void* const was = GR_Between_Current();
	const DISPENV dispenv = activeDispEnv;

	// the scene's display, target and room, as when it was shown
	activeDispEnv = s.dispenv;
	Trace_SuspendScene();
	PsyX_Trace_Scene(label);
	Trace_BeginScene();
	Between_Render(s, before, share);
	Trace_EndScene();
	Trace_ResumeScene();
	GR_Between_Show();
	GR_SwapWindow();
	activeDispEnv = dispenv;
	GR_Between_UseTarget(was);
	g_betCounts[PSYX_BETWEEN_BETWEEN]++;
	return 1;
}

static int g_betOpenScene()
{
	return g_betOpen >= 0;
}

static int g_betOpenSceneSet(int scene)
{
	const int was = g_betOpen;
	g_betOpen = scene;
	return was;
}

static void Between_PrimHook(P_TAG* polyTag, int first)
{
	// a mesh's polygons are drawn later, with the list's next packet that is not a mesh
	if ((polyTag->code & 0xFF) == 0xB3)
		g_betScenes[g_betOpen].ok = false;
	Between_Prim(polyTag->code, first);
}

static void Between_BatchHook()
{
	Between_Batch();
}
