// GPU dumps: what the game sends the GPU, in the GPU dump format of the
// PlayStation development community (https://github.com/ps1dev/standards,
// GPUDUMP.md), which emulators such as PCSX-Redux replay. The words are the
// ones the console's libgpu sends: a primitive's are its packet's, as the
// ordering table's DMA reads them, and an environment's or an image's are
// the commands libgpu builds for it. A dump made here can then be compared
// with one of the game on an emulator, or replayed by one.

#include "PsyX_GPUDump.h"

#include "psx/libgpu.h"
#include "psx/libetc.h"
#include "PsyX/PsyX_public.h"
#include "PsyX/PsyX_render.h"

#include <stdio.h>
#include <string.h>
#include <vector>

enum
{
	DUMP_GP0 = 0x00,
	DUMP_GP1 = 0x01,
	DUMP_VSYNC = 0x02,
	DUMP_DISCARD = 0x03,
	DUMP_TRACE_BEGIN = 0x05,
	DUMP_GPU_VERSION = 0x06,
	DUMP_GAME_ID = 0x10,
	DUMP_VIDEO_FORMAT = 0x11,
	DUMP_COMMENT = 0x12,
};

extern unsigned short vram[];

static FILE* dumpFile;
static int dumpVBlank;	// the vblank count the dump has reached
static int dumpEnd;		// the vblank count it stops at
static std::vector<u_int> gp0;	// port 0's words, not yet written

static void DumpWord(u_int w)
{
	fwrite(&w, 4, 1, dumpFile);
}

static void DumpPacket(int type, const u_int* words, size_t count)
{
	while (true)
	{
		size_t n = count > 0xFFFFFF ? 0xFFFFFF : count;

		DumpWord((u_int)n | ((u_int)type << 24));
		if (n)
			fwrite(words, 4, n, dumpFile);
		words += n;
		count -= n;
		if (count == 0)
			break;
	}
}

static void DumpString(int type, const char* text)
{
	u_int words[64] = { 0 };
	size_t n = strlen(text);

	if (n > sizeof(words) - 1)
		n = sizeof(words) - 1;
	memcpy(words, text, n);
	DumpPacket(type, words, (n + 4) / 4);
}

static void FlushGP0()
{
	if (!gp0.empty())
	{
		DumpPacket(DUMP_GP0, gp0.data(), gp0.size());
		gp0.clear();
	}
}

static void DumpGP1(u_int w)
{
	FlushGP0();
	DumpPacket(DUMP_GP1, &w, 1);
}

static void DumpClose()
{
	FlushGP0();
	fclose(dumpFile);
	dumpFile = NULL;
}

// The vblanks since the last word, then whether the dump goes on.
static int DumpCatchUp()
{
	if (!dumpFile)
		return 0;

	int now = PsyX_GetVBlanks();

	while (dumpVBlank < now)
	{
		FlushGP0();
		DumpPacket(DUMP_VSYNC, NULL, 0);
		dumpVBlank++;
		if (dumpVBlank >= dumpEnd)
		{
			DumpClose();
			return 0;
		}
	}
	return 1;
}

// libgpu's display commands for env: the display area's start, the
// horizontal and vertical ranges and the mode, as GP1(05) to GP1(08).
static void WriteDispEnv(DISPENV* env)
{
	int pal = GetVideoMode() == MODE_PAL;
	int w = env->disp.w;
	int h = env->disp.h;
	int hres, clocks;

	if (w > 560)
		hres = 3, clocks = 4;
	else if (w > 400)
		hres = 2, clocks = 5;
	else if (w > 352)
		hres = 0x40, clocks = 7;
	else if (w > 280)
		hres = 1, clocks = 8;
	else
		hres = 0, clocks = 10;

	int x1 = 0x260 + env->screen.x * clocks;
	int x2 = x1 + (env->screen.w ? env->screen.w : w) * clocks;
	int y1 = (pal ? 0x13 : 0x10) + env->screen.y;
	int lines = env->screen.h ? env->screen.h : (h > 256 ? h / 2 : h);
	int y2 = y1 + lines;

	int mode = hres;
	if (h > 256)
		mode |= 0x04;
	if (pal)
		mode |= 0x08;
	if (env->isrgb24)
		mode |= 0x10;
	if (env->isinter)
		mode |= 0x20;

	DumpGP1(0x05000000 | (env->disp.x & 0x3FF) | ((env->disp.y & 0x1FF) << 10));
	DumpGP1(0x06000000 | (x1 & 0xFFF) | ((x2 & 0xFFF) << 12));
	DumpGP1(0x07000000 | (y1 & 0x3FF) | ((y2 & 0x3FF) << 10));
	DumpGP1(0x08000000 | mode);
}

// libgpu's drawing commands for env (SetDrawEnv's), and its fill of the
// clip area when isbg is set.
static void WriteDrawEnv(DRAWENV* env)
{
	const RECT16& c = env->clip;

	gp0.push_back(0xE1000000 | (env->tpage & 0x1FF) | ((env->dtd != 0) << 9) | ((env->dfe != 0) << 10));
	gp0.push_back(0xE2000000 | (((256 - env->tw.w) >> 3) & 0x1F) | ((((256 - env->tw.h) >> 3) & 0x1F) << 5) |
		(((env->tw.x >> 3) & 0x1F) << 10) | (((env->tw.y >> 3) & 0x1F) << 15));
	gp0.push_back(0xE3000000 | (c.x & 0x3FF) | ((c.y & 0x3FF) << 10));
	gp0.push_back(0xE4000000 | ((c.x + c.w - 1) & 0x3FF) | (((c.y + c.h - 1) & 0x3FF) << 10));
	gp0.push_back(0xE5000000 | (env->ofs[0] & 0x7FF) | ((env->ofs[1] & 0x7FF) << 11));
	if (env->isbg)
	{
		gp0.push_back(0x02000000 | env->r0 | (env->g0 << 8) | (env->b0 << 16));
		gp0.push_back((c.x & 0xFFFF) | (c.y << 16));
		gp0.push_back((c.w & 0xFFFF) | (c.h << 16));
	}
}

static void DumpImage(u_int command, RECT16* rect, const unsigned short* pixels)
{
	gp0.push_back(command);
	gp0.push_back((rect->x & 0xFFFF) | (rect->y << 16));
	gp0.push_back((rect->w & 0xFFFF) | (rect->h << 16));
	if (pixels)
	{
		size_t n = (size_t)rect->w * rect->h;
		size_t i;

		for (i = 0; i + 1 < n; i += 2)
			gp0.push_back(pixels[i] | (pixels[i + 1] << 16));
		if (i < n)
			gp0.push_back(pixels[i]);
	}
}

extern "C" {

int PsyX_GPUDump_Begin(const char* path, int vblanks, const char* gameId)
{
	if (dumpFile)
		DumpClose();

	dumpFile = fopen(path, "wb");
	if (!dumpFile)
		return 0;

	fwrite("PSXGPUDUMPv1r1\0\0", 1, 16, dumpFile);
	if (gameId)
		DumpString(DUMP_GAME_ID, gameId);
	DumpString(DUMP_VIDEO_FORMAT, GetVideoMode() == MODE_PAL ? "PAL" : "NTSC");
	DumpString(DUMP_COMMENT, "PsyCross");
	u_int version = 2;
	DumpPacket(DUMP_GPU_VERSION, &version, 1);

	// The state: the VRAM, the display's and the drawing's
	GR_ReadFramebufferDataToVRAM();
	RECT16 all = { 0, 0, VRAM_WIDTH, VRAM_HEIGHT };
	DumpImage(0xA0000000, &all, vram);
	DumpGP1(0x04000002);
	WriteDispEnv(&activeDispEnv);
	DumpGP1(0x03000000 | (g_GPUDisabledState ? 1 : 0));
	DRAWENV env = activeDrawEnv;
	env.isbg = 0;
	WriteDrawEnv(&env);
	gp0.push_back(0xE6000000);
	FlushGP0();
	DumpPacket(DUMP_TRACE_BEGIN, NULL, 0);

	dumpVBlank = PsyX_GetVBlanks();
	dumpEnd = dumpVBlank + (vblanks > 0 ? vblanks : 1);
	return 1;
}

int PsyX_GPUDump_Recording(void)
{
	return DumpCatchUp();
}

void PsyX_GPUDump_End(void)
{
	if (dumpFile)
		DumpClose();
}

void GPUDump_OT(u_long* p, int single)
{
	if (!DumpCatchUp() || !p)
		return;

	for (uintptr_t packet = (uintptr_t)p;; packet = (uintptr_t)nextPrim(packet))
	{
		int len = getlen(packet);
		const u_int* words = (const u_int*)packet + P_LEN;

		// a mesh's packet (DR_PSYX_MESH) is PsyCross's own: the console's GPU never sees it
		const bool mesh = len == 2 && (words[0] >> 24) == 0xB3;
		for (int i = 0; i < len && !mesh; i++)
			gp0.push_back(words[i]);
		if (single || isendprim(packet))
			break;
	}
}

void GPUDump_DrawEnv(DRAWENV* env)
{
	if (DumpCatchUp())
		WriteDrawEnv(env);
}

void GPUDump_DispEnv(DISPENV* env)
{
	if (DumpCatchUp())
		WriteDispEnv(env);
}

void GPUDump_DispMask(int mask)
{
	if (DumpCatchUp())
		DumpGP1(0x03000000 | (mask ? 0 : 1));
}

void GPUDump_Load(RECT16* rect, const unsigned short* pixels)
{
	if (DumpCatchUp())
		DumpImage(0xA0000000, rect, pixels);
}

void GPUDump_Move(RECT16* rect, int x, int y)
{
	if (!DumpCatchUp())
		return;
	gp0.push_back(0x80000000);
	gp0.push_back((rect->x & 0xFFFF) | (rect->y << 16));
	gp0.push_back((x & 0xFFFF) | (y << 16));
	gp0.push_back((rect->w & 0xFFFF) | (rect->h << 16));
}

void GPUDump_Clear(RECT16* rect, int r, int g, int b)
{
	if (!DumpCatchUp())
		return;
	gp0.push_back(0x02000000 | r | (g << 8) | (b << 16));
	gp0.push_back((rect->x & 0xFFFF) | (rect->y << 16));
	gp0.push_back((rect->w & 0xFFFF) | (rect->h << 16));
}

void GPUDump_Store(RECT16* rect)
{
	if (!DumpCatchUp())
		return;
	DumpImage(0xC0000000, rect, NULL);
	FlushGP0();
	u_int words = ((u_int)rect->w * rect->h + 1) / 2;
	DumpPacket(DUMP_DISCARD, &words, 1);
}

}
