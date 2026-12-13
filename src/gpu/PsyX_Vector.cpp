// Vector shapes for 2D primitives (PsyX_Vector_* in PsyX_public.h, PsyX_Vector.h).
//
// A shape is line segments (strokes) in the units of the texels it stands for, drawn with a round pen.
// Its mask is the share of each of the screen's pixels the pen covers, worked out at the scale the
// shape is drawn at, so that it is as sharp as the window allows at any size:
// - the pen is a whole number of pixels wide, at least one;
// - the strokes' ends are moved to the pixels' grid (to the middles of pixels for a pen of an odd
//   width, to their corners for an even one), so that upright and level strokes cover whole pixels
//   and all strokes are the same width;
// - a pixel's share is the pen's width past the pixel's middle, half a pixel either way (the edges
//   of slanted strokes and of the pen's round ends are smooth whatever the target's samples).
// The strokes of a shape are joined in the mask (the greatest share of any), so a see-through shape
// is not drawn twice where two strokes meet.

#include "PsyX_Vector.h"

#include <math.h>
#include <string.h>
#include <vector>
#include <unordered_map>

extern void GR_UpdateRGBATextureRows(TextureID texture, int width, int y, int rows, const unsigned char* rgba);

int g_vector2D = 0;

struct VectorShape
{
	int first, count;		// its strokes in g_strokes
	float pen;
	float x0, y0, x1, y1;	// the strokes' bounds
};

struct VectorMap
{
	int shape;
	int ink;
};

static std::vector<PsyX_VectorStroke> g_strokes;
static std::vector<VectorShape> g_shapes;
static std::unordered_map<unsigned long long, VectorMap> g_maps;
static unsigned int g_mappedPages = 0;	// a bit a page with a map

#define VECTOR_MISSED	1024
static std::unordered_map<unsigned long long, unsigned int> g_missed;
static unsigned int g_drawnCount = 0, g_missedCount = 0;

// the atlas: the masks side by side in rows (shelves), found by shape and scale
static unsigned char* g_atlas = NULL;	// RGBA
static TextureID g_atlasTexture = 0;
static bool g_atlasMade = false;
static int g_shelfX = 0, g_shelfY = 0, g_shelfH = 0;
static int g_dirty0 = VECTOR_ATLAS_SIZE, g_dirty1 = 0;	// the rows to upload
static std::unordered_map<unsigned long long, VectorMask> g_masks;
static bool g_atlasFilled = false;	// emptied since the last upload: not again before the next

static inline unsigned long long MapKey(int page, int u, int v, int w, int h)
{
	return (unsigned long long)(page & 31) | (unsigned long long)(u & 255) << 8 | (unsigned long long)(v & 255) << 16 |
		(unsigned long long)(w & 0xFFF) << 24 | (unsigned long long)(h & 0xFFF) << 36;
}

static void AtlasEmpty()
{
	g_masks.clear();
	g_shelfX = g_shelfY = g_shelfH = 0;
	if (g_atlas)
		memset(g_atlas, 0, (size_t)VECTOR_ATLAS_SIZE * VECTOR_ATLAS_SIZE * 4);
	g_dirty0 = 0;
	g_dirty1 = VECTOR_ATLAS_SIZE;
}

extern "C" void PsyX_SetVector2D(int on)
{
	g_vector2D = on != 0;
}

extern "C" void PsyX_Vector_Clear(void)
{
	g_strokes.clear();
	g_shapes.clear();
	g_maps.clear();
	g_missed.clear();
	g_mappedPages = 0;
	if (g_atlas)
		AtlasEmpty();
}

extern "C" int PsyX_Vector_Shape(const PsyX_VectorStroke* strokes, int count, float pen)
{
	if (!strokes || count <= 0 || !(pen > 0.0f))
		return 0;
	VectorShape s;
	s.first = (int)g_strokes.size();
	s.count = count;
	s.pen = pen;
	s.x0 = s.y0 = 1e30f;
	s.x1 = s.y1 = -1e30f;
	for (int i = 0; i < count; i++)
	{
		const PsyX_VectorStroke& k = strokes[i];
		s.x0 = fminf(s.x0, fminf(k.x0, k.x1));
		s.x1 = fmaxf(s.x1, fmaxf(k.x0, k.x1));
		s.y0 = fminf(s.y0, fminf(k.y0, k.y1));
		s.y1 = fmaxf(s.y1, fmaxf(k.y0, k.y1));
		g_strokes.push_back(k);
	}
	g_shapes.push_back(s);
	return (int)g_shapes.size();
}

extern "C" void PsyX_Vector_Map(int page, int u, int v, int w, int h, int shape, int ink)
{
	if (shape < 0 || shape > (int)g_shapes.size() || w <= 0 || h <= 0)
		return;
	VectorMap m;
	m.shape = shape;
	m.ink = ink;
	g_maps[MapKey(page, u, v, w, h)] = m;
	g_mappedPages |= 1u << (page & 31);
}

extern "C" void PsyX_Vector_Counts(unsigned int* drawn, unsigned int* missed)
{
	if (drawn)
		*drawn = g_drawnCount;
	if (missed)
		*missed = g_missedCount;
}

extern "C" int PsyX_Vector_Missed(int i, int* page, int* u, int* v, int* w, int* h, unsigned int* count)
{
	if (i < 0 || i >= (int)g_missed.size())
		return 0;
	std::unordered_map<unsigned long long, unsigned int>::const_iterator it = g_missed.begin();
	std::advance(it, i);
	const unsigned long long k = it->first;
	if (page) *page = (int)(k & 31);
	if (u) *u = (int)(k >> 8 & 255);
	if (v) *v = (int)(k >> 16 & 255);
	if (w) *w = (int)(k >> 24 & 0xFFF);
	if (h) *h = (int)(k >> 36 & 0xFFF);
	if (count) *count = it->second;
	return 1;
}

extern "C" int PsyX_Vector_Mapped(int page, int u, int v, int w, int h)
{
	std::unordered_map<unsigned long long, VectorMap>::const_iterator it = g_maps.find(MapKey(page, u, v, w, h));
	return it == g_maps.end() ? -1 : it->second.shape;
}

void Vector_Drawn(void)
{
	g_drawnCount++;
}

int Vector_Find(int page, int u, int v, int w, int h, int* ink)
{
	if (!(g_mappedPages & 1u << (page & 31)))
		return 0;
	const unsigned long long key = MapKey(page, u, v, w, h);
	std::unordered_map<unsigned long long, VectorMap>::const_iterator it = g_maps.find(key);
	if (it == g_maps.end())
	{
		g_missedCount++;
		std::unordered_map<unsigned long long, unsigned int>::iterator m = g_missed.find(key);
		if (m != g_missed.end())
			m->second++;
		else if (g_missed.size() < VECTOR_MISSED)
			g_missed[key] = 1;
		return 0;
	}
	*ink = it->second.ink;
	// a part of the texture mapped to no shape (0) is the game's own, and not missed
	return it->second.shape;
}

TextureID Vector_Texture(void)
{
	if (!g_atlasMade)
	{
		g_atlas = new unsigned char[(size_t)VECTOR_ATLAS_SIZE * VECTOR_ATLAS_SIZE * 4];
		g_atlasTexture = (TextureID)PsyX_CreateRGBATexture(VECTOR_ATLAS_SIZE, VECTOR_ATLAS_SIZE);
		g_atlasMade = true;
		AtlasEmpty();
	}
	return g_atlasTexture;
}

void Vector_Upload(void)
{
	g_atlasFilled = false;
	if (!g_atlasMade || g_dirty1 <= g_dirty0)
		return;
	GR_UpdateRGBATextureRows(g_atlasTexture, VECTOR_ATLAS_SIZE, g_dirty0, g_dirty1 - g_dirty0,
		g_atlas + (size_t)g_dirty0 * VECTOR_ATLAS_SIZE * 4);
	g_dirty0 = VECTOR_ATLAS_SIZE;
	g_dirty1 = 0;
}

// A stroke's end at the pixels' grid: the middle of a pixel for a pen of an odd width, a corner for
// an even one
static inline float Snap(float p, int pen)
{
	return (pen & 1) ? floorf(p) + 0.5f : floorf(p + 0.5f);
}

bool Vector_Mask(int shape, float sx, float sy, VectorMask* mask)
{
	if (shape <= 0 || shape > (int)g_shapes.size() || !(sx > 0.0f) || !(sy > 0.0f))
		return false;
	Vector_Texture();

	const unsigned long long key = (unsigned long long)shape << 40 |
		(unsigned long long)((unsigned int)lroundf(sx * 256.0f) & 0xFFFFF) << 20 | (unsigned long long)((unsigned int)lroundf(sy * 256.0f) & 0xFFFFF);
	std::unordered_map<unsigned long long, VectorMask>::const_iterator it = g_masks.find(key);
	if (it != g_masks.end())
	{
		*mask = it->second;
		return true;
	}

	const VectorShape& s = g_shapes[shape - 1];
	int pen = (int)floorf(s.pen * sx + 0.5f);
	if (pen < 1)
		pen = 1;
	const float half = pen * 0.5f;

	VectorMask m;
	m.left = (int)floorf(s.x0 * sx - half) - 1;
	m.top = (int)floorf(s.y0 * sy - half) - 1;
	m.w = (int)ceilf(s.x1 * sx + half) + 2 - m.left;
	m.h = (int)ceilf(s.y1 * sy + half) + 2 - m.top;
	if (m.w > VECTOR_ATLAS_SIZE || m.h > VECTOR_ATLAS_SIZE)
		return false;

	// its place: on the shelf, on the next, or in the atlas emptied (once between two uploads: what
	// was parsed before is drawn from the masks as they were)
	if (g_shelfX + m.w > VECTOR_ATLAS_SIZE)
	{
		g_shelfY += g_shelfH;
		g_shelfX = 0;
		g_shelfH = 0;
	}
	if (g_shelfY + m.h > VECTOR_ATLAS_SIZE)
	{
		if (g_atlasFilled)
			return false;
		AtlasEmpty();
		g_atlasFilled = true;
	}
	m.x = g_shelfX;
	m.y = g_shelfY;
	g_shelfX += m.w;
	if (m.h > g_shelfH)
		g_shelfH = m.h;

	// the boxes and the lines, each over the pixels it reaches, the greatest share kept; then the cuts,
	// each leaving what its pen does not cover
	for (int pass = 0; pass < 2; pass++)
	{
		for (int k = 0; k < s.count; k++)
		{
			const PsyX_VectorStroke& st = g_strokes[s.first + k];
			if ((st.kind == PSYX_VECTOR_CUT) != (pass == 1))
				continue;
			if (st.kind == PSYX_VECTOR_BOX)
			{
				int i0 = (int)floorf(fminf(st.x0, st.x1) * sx + 0.5f) - m.left, i1 = (int)floorf(fmaxf(st.x0, st.x1) * sx + 0.5f) - m.left;
				int j0 = (int)floorf(fminf(st.y0, st.y1) * sy + 0.5f) - m.top, j1 = (int)floorf(fmaxf(st.y0, st.y1) * sy + 0.5f) - m.top;
				if (i0 < 0) i0 = 0;
				if (j0 < 0) j0 = 0;
				if (i1 > m.w) i1 = m.w;
				if (j1 > m.h) j1 = m.h;
				for (int j = j0; j < j1; j++)
				{
					unsigned char* row = g_atlas + ((size_t)(m.y + j) * VECTOR_ATLAS_SIZE + m.x) * 4;
					for (int i = i0; i < i1; i++)
						row[i * 4] = row[i * 4 + 1] = row[i * 4 + 2] = row[i * 4 + 3] = 255;
				}
				continue;
			}
			const float ax = Snap(st.x0 * sx, pen) - m.left, ay = Snap(st.y0 * sy, pen) - m.top;
			const float bx = Snap(st.x1 * sx, pen) - m.left, by = Snap(st.y1 * sy, pen) - m.top;
			const float dx = bx - ax, dy = by - ay;
			const float len2 = dx * dx + dy * dy;
			int i0 = (int)floorf(fminf(ax, bx) - half - 1.0f), i1 = (int)ceilf(fmaxf(ax, bx) + half + 1.0f);
			int j0 = (int)floorf(fminf(ay, by) - half - 1.0f), j1 = (int)ceilf(fmaxf(ay, by) + half + 1.0f);
			if (i0 < 0) i0 = 0;
			if (j0 < 0) j0 = 0;
			if (i1 > m.w) i1 = m.w;
			if (j1 > m.h) j1 = m.h;
			for (int j = j0; j < j1; j++)
			{
				unsigned char* row = g_atlas + ((size_t)(m.y + j) * VECTOR_ATLAS_SIZE + m.x) * 4;
				const float py = j + 0.5f;
				for (int i = i0; i < i1; i++)
				{
					const float px = i + 0.5f;
					float t = len2 > 0.0f ? ((px - ax) * dx + (py - ay) * dy) / len2 : 0.0f;
					t = t < 0.0f ? 0.0f : t > 1.0f ? 1.0f : t;
					const float ex = px - (ax + dx * t), ey = py - (ay + dy * t);
					float share = half - sqrtf(ex * ex + ey * ey) + 0.5f;
					if (share <= 0.0f)
						continue;
					if (share > 1.0f)
						share = 1.0f;
					unsigned char c = (unsigned char)lroundf(share * 255.0f);
					if (pass == 1)
					{
						c = (unsigned char)((row[i * 4] * (255 - c) + 127) / 255);
						if (c < row[i * 4])
							row[i * 4] = row[i * 4 + 1] = row[i * 4 + 2] = row[i * 4 + 3] = c;
					}
					else if (c > row[i * 4])
						row[i * 4] = row[i * 4 + 1] = row[i * 4 + 2] = row[i * 4 + 3] = c;
				}
			}
		}
	}

	if (m.y < g_dirty0)
		g_dirty0 = m.y;
	if (m.y + m.h > g_dirty1)
		g_dirty1 = m.y + m.h;
	g_masks[key] = m;
	*mask = m;
	return true;
}
