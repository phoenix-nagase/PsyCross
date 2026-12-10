// Meshes (PsyX_Mesh_* in PsyX_public.h): what a game draws in 3D given as it is, polygons with their
// corners in the camera's space, in place of the flat polygons the GTE projects for the console's GPU.
// A mesh is kept here, in a buffer of the scene's, and named by a packet of two words that the game
// links into its ordering table where the polygons would have gone; when the table is drawn the
// packet's polygons join the stream of vertices at its place (ProcessMesh in PsyX_GPU.cpp), each
// vertex in homogeneous coordinates, so that the host's GPU projects it, clips it at the near plane
// and the screen's edges and interpolates its texture and colours in perspective.
//
// A mesh also takes lines and points (PsyX_Mesh_Line, PsyX_Mesh_Point): their ends in the camera's
// space, drawn a set width on the screen whatever their depth, as the console's lines and tiles are.
//
// The buffers are two, of this scene and the one before (a game builds a frame's table while the last
// one's is drawn, or draws a table twice): a packet names its mesh by the buffer, its place there and
// a serial number, and a packet older than that draws nothing.

#include "PsyX_Mesh.h"

#include "PsyX/PsyX_globals.h"
#include "PsyX/PsyX_render.h"
#include "../platform.h"
#include "PsyX_MotionTrace.h"

#include "psx/libgte.h"
#include "psx/libgpu.h"
#include "psx/gtereg.h"

#include <vector>
#include <string.h>

#define MESH_CODE		0xB3000000u
#define MESH_INDEX_BITS	23
#define MESH_MAX_POLYGONS (1 << 20)	// in a buffer: more is a game that never ends a scene

struct MeshRecord
{
	unsigned int		serial;
	unsigned int		first, count;
	float				h, ofx, ofy;
	unsigned long long	object;
};

static std::vector<MeshRecord> g_meshRecords[2];
static std::vector<MeshPolygon> g_meshPolygons[2];
static std::vector<MeshShade> g_meshShades[2];	// a polygon's shade is one's place here, from 1
static int g_meshBuffer = 0;
static unsigned int g_meshSerial = 0;
static DR_PSYX_MESH* g_meshPacket = NULL;	// the mesh begun, or NULL
static float g_meshH = 0.0f, g_meshOfx = 0.0f, g_meshOfy = 0.0f;	// PsyX_Mesh_SetProjection; h 0 for the GTE's

float g_meshNear = 1.0f;
int g_meshFilter = 0;
int g_meshAverage = 0;
static int g_meshDepth = 0;					// PsyX_Mesh_Depth: the mode and the part nearer of what is added
static float g_meshNearer = 0.0f;
static int g_meshRectOn = 0;				// PsyX_Mesh_Rect: the polygons added are filtered within g_meshRect
static unsigned char g_meshRect[4];
unsigned int g_meshesDrawn = 0, g_meshPolygonsDrawn = 0, g_meshPolygonsDropped = 0;

// Shading per pixel (PsyX_Mesh_Normals, PsyX_Mesh_Fog): the normals of the polygon added next, and
// the fog of those added from now on
static int g_meshNormalsOn = 0;
static short g_meshNormals[4][3];
static MeshShade g_meshLight;				// the GTE's light when the normals were given
static int g_meshFog = 0;
static float g_meshFogColour[3], g_meshFogStart = 0.0f, g_meshFogEnd = 0.0f, g_meshFogEase = 0.0f;

extern "C" int PsyX_Mesh_ShadingAvailable(void)
{
	return GR_MeshShadingAvailable();
}

extern "C" void PsyX_Mesh_Normals(const short* n)
{
	g_meshNormalsOn = n != NULL && GR_MeshShadingAvailable();
	if (!g_meshNormalsOn)
		return;
	memcpy(g_meshNormals, n, sizeof(g_meshNormals));

	// the light as NCS has it: IR = L n >> 12, 0 to 0x7FFF; the colour (BK << 12 + LC IR) >> 12 >> 4,
	// 0 to 255
	const short l[9] = { C2_L11, C2_L12, C2_L13, C2_L21, C2_L22, C2_L23, C2_L31, C2_L32, C2_L33 };
	const short c[9] = { C2_LR1, C2_LR2, C2_LR3, C2_LG1, C2_LG2, C2_LG3, C2_LB1, C2_LB2, C2_LB3 };
	const int back[3] = { C2_RBK, C2_GBK, C2_BBK };
	for (int i = 0; i < 9; i++)
	{
		g_meshLight.light[i] = (float)l[i] / 4096.0f;
		g_meshLight.colour[i] = (float)c[i] / (4096.0f * 16.0f * 255.0f);
	}
	for (int i = 0; i < 3; i++)
		g_meshLight.back[i] = (float)back[i] / (16.0f * 255.0f);
}

extern "C" void PsyX_Mesh_Fog(const float* rgb, float start, float end, float ease, int cut)
{
	g_meshFog = rgb != NULL && end > start && GR_MeshShadingAvailable() ? (cut ? 2 : 1) : 0;
	if (!g_meshFog)
		return;
	memcpy(g_meshFogColour, rgb, sizeof(g_meshFogColour));
	g_meshFogStart = start;
	g_meshFogEnd = end;
	g_meshFogEase = ease;
}

// The shade of the polygon being added, lit or not: the last one's again if it is the same, else a
// new one; 0 for none
static unsigned short MeshShadeOf(int lit)
{
	if (!lit && !g_meshFog)
		return 0;

	MeshShade s;
	memset(&s, 0, sizeof(s));
	if (lit)
	{
		memcpy(s.light, g_meshLight.light, sizeof(s.light));
		memcpy(s.colour, g_meshLight.colour, sizeof(s.colour));
		memcpy(s.back, g_meshLight.back, sizeof(s.back));
	}
	if (g_meshFog)
	{
		s.fog = g_meshFog;
		memcpy(s.fogColour, g_meshFogColour, sizeof(s.fogColour));
		s.fogStart = g_meshFogStart;
		s.fogEnd = g_meshFogEnd;
		s.fogEase = g_meshFogEase;
	}

	// a few a scene (the fog's, a lit model's with and without it): one of the last few again
	std::vector<MeshShade>& shades = g_meshShades[g_meshBuffer];
	for (size_t i = shades.size(); i > 0 && i + 4 > shades.size(); i--)
	{
		if (memcmp(&shades[i - 1], &s, sizeof(s)) == 0)
			return (unsigned short)i;
	}
	if (shades.size() >= 0xFFFF)
		return 0;
	shades.push_back(s);
	return (unsigned short)shades.size();
}

const MeshShade* Mesh_Shade(unsigned int id)
{
	const std::vector<MeshShade>& shades = g_meshShades[id >> 16 & 1];
	const unsigned int index = id & 0xFFFF;

	return index && index <= shades.size() ? &shades[index - 1] : NULL;
}

extern "C" void PsyX_Mesh_SetProjection(float h, float ofx, float ofy)
{
	g_meshH = h > 0.0f ? h : 0.0f;
	g_meshOfx = ofx;
	g_meshOfy = ofy;
}

extern "C" void PsyX_Mesh_SetNear(float z)
{
	g_meshNear = z > 0.0f ? z : 1.0f;
}

extern "C" void PsyX_Mesh_SetFilter(int on)
{
	g_meshFilter = on != 0;
}

extern "C" void PsyX_Mesh_SetAverage(int on)
{
	g_meshAverage = on != 0;
}

extern "C" void PsyX_Mesh_Depth(int mode, float nearer)
{
	g_meshDepth = mode == PSYX_MESH_DEPTH_WRITTEN || mode == PSYX_MESH_DEPTH_TESTED ? mode : PSYX_MESH_DEPTH_NONE;
	g_meshNearer = nearer > 0.0f ? (nearer < 0.5f ? nearer : 0.5f) : 0.0f;
}

extern "C" void PsyX_Mesh_Rect(const unsigned char* u0v0u1v1)
{
	g_meshRectOn = u0v0u1v1 != NULL;
	if (u0v0u1v1)
		memcpy(g_meshRect, u0v0u1v1, sizeof(g_meshRect));
}

extern "C" void PsyX_Mesh_Counts(unsigned int* meshes, unsigned int* polygons, unsigned int* dropped)
{
	if (meshes)
		*meshes = g_meshesDrawn;
	if (polygons)
		*polygons = g_meshPolygonsDrawn;
	if (dropped)
		*dropped = g_meshPolygonsDropped;
}

extern "C" void PsyX_Mesh_Begin(void* packet)
{
	DR_PSYX_MESH* p = (DR_PSYX_MESH*)packet;
	std::vector<MeshRecord>& records = g_meshRecords[g_meshBuffer];

	g_meshRectOn = 0;

	// until it is ended the packet draws nothing: two words the GPU's parser passes over
	setlen(p, 2);
	p->code[0] = 0;
	p->code[1] = 0;
	g_meshPacket = NULL;

	if (records.size() >= (1u << MESH_INDEX_BITS) || g_meshPolygons[g_meshBuffer].size() >= MESH_MAX_POLYGONS)
	{
		static int said = 0;
		if (!said)
			eprinterr("meshes: too many in a scene; the rest are not drawn\n");
		said = 1;
		return;
	}

	MeshRecord r;
	if (++g_meshSerial == 0)
		g_meshSerial = 1;
	r.serial = g_meshSerial;
	r.first = (unsigned int)g_meshPolygons[g_meshBuffer].size();
	r.count = 0;
	if (g_meshH > 0.0f)
	{
		r.h = g_meshH;
		r.ofx = g_meshOfx;
		r.ofy = g_meshOfy;
	}
	else
	{
		r.h = (float)(unsigned short)C2_H;
		r.ofx = (float)((double)C2_OFX / 65536.0);
		r.ofy = (float)((double)C2_OFY / 65536.0);
	}
	r.object = Trace_CurrentObject();
	records.push_back(r);
	g_meshPacket = p;
}

extern "C" void PsyX_Mesh_Add(int code, int tpage, int clut, const PsyX_MeshVertex* v)
{
	if (!g_meshPacket)
		return;

	// a polygon's code alone: 0x20 to 0x3F
	if ((code & 0xE0) != 0x20)
	{
		eprinterr("meshes: %02x is not a polygon's code\n", code);
		return;
	}

	std::vector<MeshPolygon>& polygons = g_meshPolygons[g_meshBuffer];
	polygons.emplace_back();
	MeshPolygon& m = polygons.back();
	m.code = (unsigned char)code;
	m.count = (code & 0x08) ? 4 : 3;
	m.tpage = (unsigned short)tpage;
	m.clut = (unsigned short)clut;
	m.rect = (unsigned char)g_meshRectOn;
	m.depth = (unsigned char)g_meshDepth;
	m.nearer = g_meshNearer;
	memcpy(m.rect_uv, g_meshRect, sizeof(m.rect_uv));
	m.width = 0.0f;
	for (int i = 0; i < m.count; i++)
		m.v[i] = v[i];
	// lit per pixel, this one alone (PsyX_Mesh_Normals), and in the fog
	m.lit = (unsigned short)g_meshNormalsOn;
	if (m.lit)
		memcpy(m.n, g_meshNormals, sizeof(m.n));
	m.shade = MeshShadeOf(m.lit);
	g_meshNormalsOn = 0;
	g_meshRecords[g_meshBuffer].back().count++;
}

// A line or a point: kept among the mesh's polygons, in the order given
static void MeshAddFlat(int code, int count, const PsyX_MeshVertex* v, float width)
{
	std::vector<MeshPolygon>& polygons = g_meshPolygons[g_meshBuffer];
	polygons.emplace_back();
	MeshPolygon& m = polygons.back();
	m.code = (unsigned char)code;
	m.count = (unsigned char)count;
	m.tpage = 0;
	m.clut = 0;
	m.rect = 0;
	m.depth = (unsigned char)g_meshDepth;
	m.nearer = g_meshNearer;
	m.width = width > 0.0f ? width : 1.0f;
	m.shade = 0;
	m.lit = 0;
	for (int i = 0; i < count; i++)
		m.v[i] = v[i];
	g_meshRecords[g_meshBuffer].back().count++;
}

extern "C" void PsyX_Mesh_Line(int code, const PsyX_MeshVertex* v, float width)
{
	if (!g_meshPacket)
		return;

	// a line's code alone: LINE_F2's 0x40 or LINE_G2's 0x50, with the bit for semi-transparency
	if ((code & 0xED) != 0x40)
	{
		eprinterr("meshes: %02x is not a line's code\n", code);
		return;
	}
	MeshAddFlat(code, 2, v, width);
}

extern "C" void PsyX_Mesh_Point(int code, const PsyX_MeshVertex* v, float size)
{
	if (!g_meshPacket)
		return;

	// a tile's code alone: TILE's 0x60, with the bit for semi-transparency
	if ((code & 0xFD) != 0x60)
	{
		eprinterr("meshes: %02x is not a point's code\n", code);
		return;
	}
	MeshAddFlat(code, 1, v, size);
}

extern "C" void PsyX_Mesh_End(void)
{
	if (!g_meshPacket)
		return;

	const std::vector<MeshRecord>& records = g_meshRecords[g_meshBuffer];
	g_meshPacket->code[0] = MESH_CODE | (unsigned int)g_meshBuffer << MESH_INDEX_BITS | (unsigned int)(records.size() - 1);
	g_meshPacket->code[1] = records.back().serial;
	g_meshPacket = NULL;
}

extern "C" void PsyX_Mesh_Polygon(void* packet, int code, int tpage, int clut, const PsyX_MeshVertex* v)
{
	PsyX_Mesh_Begin(packet);
	PsyX_Mesh_Add(code, tpage, clut, v);
	PsyX_Mesh_End();
}

const Mesh* Mesh_Find(unsigned int word0, unsigned int word1, Mesh* out)
{
	const int buffer = (word0 >> MESH_INDEX_BITS) & 1;
	const unsigned int index = word0 & ((1u << MESH_INDEX_BITS) - 1);
	const std::vector<MeshRecord>& records = g_meshRecords[buffer];

	if (index >= records.size() || records[index].serial != word1)
		return NULL;

	const MeshRecord& r = records[index];
	out->serial = r.serial;
	out->count = r.count;
	out->polygons = r.count ? &g_meshPolygons[buffer][r.first] : NULL;
	out->h = r.h;
	out->ofx = r.ofx;
	out->ofy = r.ofy;
	out->object = r.object;
	out->shades = (unsigned int)buffer << 16;
	return out;
}

void Mesh_NextScene(void)
{
	// a mesh begun and not ended stays without a packet
	g_meshPacket = NULL;
	g_meshBuffer ^= 1;
	g_meshRecords[g_meshBuffer].clear();
	g_meshPolygons[g_meshBuffer].clear();
	g_meshShades[g_meshBuffer].clear();
}
