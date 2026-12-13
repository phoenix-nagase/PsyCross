// The motion trace (PsyX_Trace_* in PsyX_public.h): for each scene, each polygon, line and sprite drawn,
// with where its corners were drawn, to the sub-pixel where the GTE projected them, and which of the
// game's objects and vertices those were. Followed from scene to scene, it shows what moves unevenly
// between the frames: a corner that steps, flips between two places, or takes another vertex's place.
//
// The text it writes, a line each:
//   N id name                 a name the game gave a group or a list (PsyX_Trace_Name)
//   S scene label             a scene begins: its number, and the game's note for it (PsyX_Trace_Scene)
//   P list code texture persp corners x y id ...
//                             a primitive: the display list it was drawn from (PsyX_Trace_List), its GPU
//                             code, its texture (its first corner's place in it with its palette, its
//                             second's with its page; 0 untextured), 1 if drawn in perspective (2 if by
//                             its depths too, PsyX_Depth_Add), and for each corner its place in the
//                             drawing area's pixels and the projected vertex it was drawn at,
//                             group:object:vertex in hex, or - for none; then,
//                             for a textured one, its texture page and palette (the GPU's words, in hex)
//                             and for each corner its place in the texture, u and v, and its depth for
//                             the texture's perspective (0 for none); a sprite's corner is its top left
//                             (traces written before these were added end at the corners).
//                             A mesh's polygons (PsyX_Mesh_*) are written as the console's they stand
//                             for, in perspective, each corner where its vertex falls on the screen,
//                             and always with the texture's part, for the depths (page, palette and
//                             places 0 when untextured).
//                             A mesh's lines and points are written as the console's lines and
//                             tiles, with their ends' vertices and, as its polygons, their depths.
//                             A corner the near plane cuts off (the polygon is drawn as far as the
//                             plane) is written where the line through it and the camera meets the
//                             screen's plane, with its own depth, negative behind the camera: a place
//                             on the polygon is still its corners' weighed by their depths, and is
//                             drawn where its own depth is the near plane's or more

#include "PsyX_MotionTrace.h"
#include "PsyX/PsyX_public.h"

#include <cmath>
#include <stdio.h>
#include <string.h>
#include <string>
#include <vector>

int g_traceOn = 0;

static FILE* g_traceStream = NULL;
static int g_tracePaused = 0;
static int g_traceKeep = 0;
static std::vector<std::string> g_traceKept;	// a ring of the last scenes, oldest at g_traceKeptNext
static int g_traceKeptNext = 0;
static std::string g_traceNames;
static std::string g_traceScene;				// the scene being drawn
static std::string g_traceLabel;				// the game's note for the next scene
static unsigned int g_traceSceneCount = 0;
static int g_traceList = 0;
static int g_traceInScene = 0;

static unsigned int g_traceGroup = 0, g_traceObject = 0, g_traceVertex = 0;

// the primitive being parsed
#define TRACE_CORNERS 4
static int g_traceCorners;
static float g_traceX[TRACE_CORNERS], g_traceY[TRACE_CORNERS];
static int g_tracePersp;
static int g_traceDepth;	// the polygon is drawn by its depths (Trace_Depth)
static unsigned long long g_traceId[TRACE_CORNERS];
static float g_traceW[TRACE_CORNERS];
static int g_traceTexcoords;
static unsigned int g_tracePage, g_traceClut;
static unsigned char g_traceU[TRACE_CORNERS], g_traceV[TRACE_CORNERS];

static void TraceUpdate(void)
{
	g_traceOn = (g_traceStream || g_traceKeep > 0) && !g_tracePaused;
}

extern "C" int PsyX_Trace_Stream(const char* path)
{
	if (g_traceStream)
	{
		fclose(g_traceStream);
		g_traceStream = NULL;
	}
	if (path)
	{
		g_traceStream = fopen(path, "w");
		if (g_traceStream)
			fputs(g_traceNames.c_str(), g_traceStream);
	}
	TraceUpdate();
	return !path || g_traceStream;
}

extern "C" void PsyX_Trace_Keep(int scenes)
{
	g_traceKeep = scenes > 0 ? scenes : 0;
	g_traceKept.clear();
	g_traceKept.resize(g_traceKeep);
	g_traceKeptNext = 0;
	TraceUpdate();
}

extern "C" int PsyX_Trace_Save(const char* path)
{
	FILE* f = fopen(path, "w");
	if (!f)
		return 0;
	fputs(g_traceNames.c_str(), f);
	for (int i = 0; i < g_traceKeep; i++)
	{
		const std::string& s = g_traceKept[(g_traceKeptNext + i) % g_traceKeep];
		fwrite(s.data(), 1, s.size(), f);
	}
	const int ok = !ferror(f);
	fclose(f);
	return ok;
}

extern "C" void PsyX_Trace_Pause(int paused)
{
	g_tracePaused = paused;
	TraceUpdate();
}

extern "C" void PsyX_Trace_Name(int id, const char* name)
{
	char line[128];
	snprintf(line, sizeof(line), "N %d %s\n", id, name);
	g_traceNames += line;
	if (g_traceStream)
		fputs(line, g_traceStream);
}

extern "C" void PsyX_Trace_Scene(const char* label)
{
	g_traceLabel = label ? label : "";
}

extern "C" void PsyX_Trace_Object(int group, int object)
{
	g_traceGroup = (unsigned int)group & 0xFFFF;
	g_traceObject = (unsigned int)object;
	g_traceVertex = 0;
}

extern "C" void PsyX_Trace_List(int list)
{
	g_traceList = list;
}

unsigned long long Trace_NextVertex(void)
{
	if (!g_traceGroup)
		return 0;
	return (unsigned long long)g_traceGroup << 48 | (unsigned long long)g_traceObject << 16 | (g_traceVertex++ & 0xFFFF);
}

unsigned long long Trace_CurrentObject(void)
{
	if (!g_traceGroup)
		return 0;
	return (unsigned long long)g_traceGroup << 48 | (unsigned long long)g_traceObject << 16;
}

void Trace_BeginScene(void)
{
	g_traceInScene = g_traceOn;
	if (!g_traceInScene)
	{
		g_traceLabel.clear();
		return;
	}
	char line[64];
	snprintf(line, sizeof(line), "S %u ", g_traceSceneCount);
	g_traceScene = line;
	g_traceScene += g_traceLabel;
	g_traceScene += "\n";
	g_traceLabel.clear();	// a scene the game says nothing of has no note
}

void Trace_EndScene(void)
{
	g_traceSceneCount++;
	if (!g_traceInScene)
		return;
	g_traceInScene = 0;
	if (g_traceStream)
		fwrite(g_traceScene.data(), 1, g_traceScene.size(), g_traceStream);
	if (g_traceKeep > 0)
	{
		g_traceKept[g_traceKeptNext].swap(g_traceScene);
		g_traceKeptNext = (g_traceKeptNext + 1) % g_traceKeep;
	}
	g_traceScene.clear();
}

void Trace_Begin(P_TAG* tag)
{
	(void)tag;
	g_traceCorners = 0;
	g_traceTexcoords = 0;
	g_tracePersp = 1;
	g_traceDepth = 0;
}

void Trace_Depth(void)
{
	g_traceDepth = 1;
}

void Trace_Corners(const GrVertex* vertex, const unsigned long long* id, int count)
{
	if (!g_traceInScene)
		return;
	// in perspective only if every corner of a polygon has its depth (lines and sprites have none;
	// a mesh's corner behind the camera has a negative one)
	for (int i = 0; i < count; i++)
	{
#if USE_SUBPIXEL_VERTICES
		if (!id || vertex[i].w == 0.0f)
			g_tracePersp = 0;
#else
		g_tracePersp = 0;
#endif
	}
	for (int i = 0; i < count && g_traceCorners < TRACE_CORNERS; i++)
	{
		g_traceX[g_traceCorners] = (float)vertex[i].x;
		g_traceY[g_traceCorners] = (float)vertex[i].y;
		g_traceId[g_traceCorners] = id ? id[i] : 0;
#if USE_SUBPIXEL_VERTICES
		g_traceW[g_traceCorners] = vertex[i].w;
#else
		g_traceW[g_traceCorners] = 0.0f;
#endif
		g_traceCorners++;
	}
}

void Trace_Texcoords(const GrVertex* vertex, int count)
{
	if (!g_traceInScene)
		return;
	if (!g_traceTexcoords)
	{
		g_tracePage = (unsigned int)vertex[0].page & 0xFFFF;
		g_traceClut = (unsigned int)vertex[0].clut & 0xFFFF;
	}
	for (int i = 0; i < count && g_traceTexcoords < TRACE_CORNERS; i++)
	{
		g_traceU[g_traceTexcoords] = vertex[i].u;
		g_traceV[g_traceTexcoords] = vertex[i].v;
		g_traceTexcoords++;
	}
}

// The texture's words of a console packet by its code: a polygon's first corner's (its place in the
// texture and its palette) and second's (and its page)
static unsigned int TraceTexture(const unsigned int* w, int code)
{
	if ((code & 0xE4) != 0x24)
		return 0;
	const int shaded = code & 0x10;
	// tag, colour and code, corner 0, its texture; then (colour,) corner 1, its texture
	const int first = 3, second = shaded ? 6 : 5;
	return w[first] ^ (w[second] >> 16) << 16;
}

void Trace_End(P_TAG* tag)
{
	if (!g_traceInScene || !g_traceCorners)
		return;
#if USE_EXTENDED_PRIM_POINTERS
	Trace_EndPolygon(tag->code, 0u);
#else
	Trace_EndPolygon(tag->code, TraceTexture(reinterpret_cast<const unsigned int*>(tag), tag->code));
#endif
}

static TracePrim g_traceLast;
static int g_traceLastSet = 0;

// A polygon's line written by hand, as snprintf would ("%d", "%x", "%0Nx", "%.2f"): snprintf's
// conversions, nine or so a polygon and most of them of floats, took the trace 0.58 µs a vertex on an
// M1 (13 ms of a frame of 22,000 with distance=farther), more with MSVC's C library
static char* TraceDecimal(char* o, long long v)
{
	char digits[24];
	int n = 0;
	unsigned long long u = v < 0 ? 0ULL - (unsigned long long)v : (unsigned long long)v;
	if (v < 0)
		*o++ = '-';
	do
	{
		digits[n++] = (char)('0' + u % 10);
		u /= 10;
	} while (u);
	while (n)
		*o++ = digits[--n];
	return o;
}

static char* TraceHex(char* o, unsigned int v, int width)
{
	static const char hex[] = "0123456789abcdef";
	char digits[8];
	int n = 0;
	do
	{
		digits[n++] = hex[v & 15];
		v >>= 4;
	} while (v);
	while (n < width)
		digits[n++] = '0';
	while (n)
		*o++ = digits[--n];
	return o;
}

// "%.2f": a float times 100 is exact in a double (24 bits of the float's and 7 of the 100's), so
// rounded here as the C library rounds the exact value, a half to the even hundredth
static char* TraceFixed2(char* o, float f)
{
	const double v = (double)f;
	if (!(v > -1e15 && v < 1e15))
	{
		// none drawn so far out: kept to 20 characters, the line's room for it
		char t[64];
		const int n = snprintf(t, sizeof(t), "%.2f", v);
		const int k = n < 0 ? 0 : n < 20 ? n : 20;
		memcpy(o, t, (size_t)k);
		return o + k;
	}
	if (std::signbit(v))
		*o++ = '-';
	const double a = std::fabs(v) * 100.0;
	long long h = (long long)a;
	const double part = a - (double)h;
	if (part > 0.5 || (part == 0.5 && (h & 1)))
		h++;
	o = TraceDecimal(o, h / 100);
	*o++ = '.';
	*o++ = (char)('0' + h / 10 % 10);
	*o++ = (char)('0' + h % 10);
	return o;
}

void Trace_WritePrim(const TracePrim& p)
{
	// "P list code texture persp corners", each corner's "x y group:object:vertex" (or "x y -"), and
	// with the texture's places "page clut" and each corner's "u v w"
	char line[512];
	char* o = line;
	char* const room = line + sizeof(line) - 64;
	*o++ = 'P';
	*o++ = ' ';
	o = TraceDecimal(o, p.list);
	*o++ = ' ';
	o = TraceHex(o, (unsigned int)p.code, 2);
	*o++ = ' ';
	o = TraceHex(o, (unsigned int)p.texture, 8);
	*o++ = ' ';
	o = TraceDecimal(o, p.persp);
	*o++ = ' ';
	o = TraceDecimal(o, p.corners);
	for (int i = 0; i < p.corners && o < room; i++)
	{
		const unsigned long long id = p.id[i];
		*o++ = ' ';
		o = TraceFixed2(o, p.x[i]);
		*o++ = ' ';
		o = TraceFixed2(o, p.y[i]);
		*o++ = ' ';
		if (id)
		{
			o = TraceHex(o, (unsigned int)(id >> 48), 0);
			*o++ = ':';
			o = TraceHex(o, (unsigned int)(id >> 16), 0);
			*o++ = ':';
			o = TraceHex(o, (unsigned int)(id & 0xFFFF), 0);
		}
		else
			*o++ = '-';
	}
	// the texture's places, when each corner has one
	if (p.texcoords && o < line + sizeof(line) - 128)
	{
		*o++ = ' ';
		o = TraceHex(o, (unsigned int)p.page, 4);
		*o++ = ' ';
		o = TraceHex(o, (unsigned int)p.clut, 4);
		for (int i = 0; i < p.corners && o < line + sizeof(line) - 32; i++)
		{
			*o++ = ' ';
			o = TraceDecimal(o, p.u[i]);
			*o++ = ' ';
			o = TraceDecimal(o, p.v[i]);
			*o++ = ' ';
			o = TraceFixed2(o, p.w[i]);
		}
	}
	*o++ = '\n';
	g_traceScene.append(line, (size_t)(o - line));
}

void Trace_EndPolygon(int code, unsigned int texture)
{
	if (!g_traceInScene || !g_traceCorners)
		return;
	TracePrim& p = g_traceLast;
	p.list = g_traceList;
	p.code = code;
	p.texture = texture;
	p.persp = g_tracePersp ? (g_traceDepth ? 2 : 1) : 0;
	p.corners = g_traceCorners;
	p.texcoords = g_traceTexcoords == g_traceCorners;
	p.page = g_tracePage;
	p.clut = g_traceClut;
	for (int i = 0; i < g_traceCorners; i++)
	{
		p.x[i] = g_traceX[i];
		p.y[i] = g_traceY[i];
		p.w[i] = g_traceW[i];
		p.id[i] = g_traceId[i];
		p.u[i] = g_traceU[i];
		p.v[i] = g_traceV[i];
	}
	g_traceLastSet = 1;
	Trace_WritePrim(p);
	g_traceCorners = 0;
}

int Trace_TakeLast(TracePrim* prim)
{
	if (!g_traceLastSet)
		return 0;
	*prim = g_traceLast;
	g_traceLastSet = 0;
	return 1;
}

void Trace_RestartScene(const char* label)
{
	if (!g_traceInScene)
		return;
	char line[64];
	snprintf(line, sizeof(line), "S %u ", g_traceSceneCount);
	g_traceScene = line;
	g_traceScene += label ? label : "";
	g_traceScene += "\n";
}

static std::string g_traceSuspended;
static int g_traceSuspendedIn = 0;

void Trace_SuspendScene(void)
{
	g_traceSuspended.swap(g_traceScene);
	g_traceScene.clear();
	g_traceSuspendedIn = g_traceInScene;
	g_traceInScene = 0;
}

void Trace_ResumeScene(void)
{
	g_traceScene.swap(g_traceSuspended);
	g_traceSuspended.clear();
	g_traceInScene = g_traceSuspendedIn;
}
