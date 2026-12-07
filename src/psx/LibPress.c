/* PsyCross LibPress: the movie decoder (MDEC) in software.

   DecDCTvlc turns a frame's bitstream (versions 2 and 3 of the BS format the SDK's
   encoder writes) into the MDEC's run-level codes; DecDCTin hands the codes to the
   decoder; DecDCTout decodes as many 16x16 macroblocks as fit the words asked for,
   15 or 24 bits a pixel, and calls the output callback before it returns: the
   console's decoder works while the game goes on, this one is done at once.

   Not here: DecDCTvlc2's table (DecDCTvlcBuild; it decodes as DecDCTvlc), and
   quantisation tables other than the default. */
#include <string.h>
#include <math.h>
#include "psx/libpress.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef void (*DecDCTCallback)(void);

static DecDCTCallback s_in_callback = 0;
static DecDCTCallback s_out_callback = 0;

/* --------------------------------------------------------------------------
   The bitstream: 16-bit little-endian words, read from the top bit down. */

typedef struct
{
	const u_short* p;
	u_int bits;		/* the bits not taken yet, in the low `count` */
	int count;
} BitReader;

static u_int Bits_Peek(BitReader* r, int n)
{
	while (r->count < n)
	{
		r->bits = (r->bits << 16) | *r->p++;
		r->count += 16;
	}

	return (r->bits >> (r->count - n)) & ((1u << n) - 1);
}

static void Bits_Skip(BitReader* r, int n)
{
	r->count -= n;
}

static u_int Bits_Read(BitReader* r, int n)
{
	u_int v = Bits_Peek(r, n);

	Bits_Skip(r, n);
	return v;
}

/* The AC coefficients' codes: MPEG-1's (ISO 11172-2, table B.14) without its
   end-of-block and escape, each followed by a sign bit. */
typedef struct
{
	const char* code;
	u_char run, level;
} VlcCode;

static const VlcCode s_acCodes[] = {
	{ "11", 0, 1 },
	{ "011", 1, 1 },
	{ "0100", 0, 2 }, { "0101", 2, 1 },
	{ "00101", 0, 3 }, { "00111", 3, 1 }, { "00110", 4, 1 },
	{ "000110", 1, 2 }, { "000111", 5, 1 }, { "000101", 6, 1 }, { "000100", 7, 1 },
	{ "0000110", 0, 4 }, { "0000100", 2, 2 }, { "0000111", 8, 1 }, { "0000101", 9, 1 },
	{ "00100110", 0, 5 }, { "00100001", 0, 6 }, { "00100101", 1, 3 }, { "00100100", 3, 2 },
	{ "00100111", 10, 1 }, { "00100011", 11, 1 }, { "00100010", 12, 1 }, { "00100000", 13, 1 },
	{ "0000001010", 0, 7 }, { "0000001100", 1, 4 }, { "0000001011", 2, 3 }, { "0000001111", 4, 2 },
	{ "0000001001", 5, 2 }, { "0000001110", 14, 1 }, { "0000001101", 15, 1 }, { "0000001000", 16, 1 },
	{ "000000011101", 0, 8 }, { "000000011000", 0, 9 }, { "000000010011", 0, 10 }, { "000000010000", 0, 11 },
	{ "000000011011", 1, 5 }, { "000000010100", 2, 4 }, { "000000011100", 3, 3 }, { "000000010010", 4, 3 },
	{ "000000011110", 6, 2 }, { "000000010101", 7, 2 }, { "000000010001", 8, 2 }, { "000000011111", 17, 1 },
	{ "000000011010", 18, 1 }, { "000000011001", 19, 1 }, { "000000010111", 20, 1 }, { "000000010110", 21, 1 },
	{ "0000000011010", 0, 12 }, { "0000000011001", 0, 13 }, { "0000000011000", 0, 14 }, { "0000000010111", 0, 15 },
	{ "0000000010110", 1, 6 }, { "0000000010101", 1, 7 }, { "0000000010100", 2, 5 }, { "0000000010011", 3, 4 },
	{ "0000000010010", 5, 3 }, { "0000000010001", 9, 2 }, { "0000000010000", 10, 2 }, { "0000000011111", 22, 1 },
	{ "0000000011110", 23, 1 }, { "0000000011101", 24, 1 }, { "0000000011100", 25, 1 }, { "0000000011011", 26, 1 },
	{ "00000000011111", 0, 16 }, { "00000000011110", 0, 17 }, { "00000000011101", 0, 18 }, { "00000000011100", 0, 19 },
	{ "00000000011011", 0, 20 }, { "00000000011010", 0, 21 }, { "00000000011001", 0, 22 }, { "00000000011000", 0, 23 },
	{ "00000000010111", 0, 24 }, { "00000000010110", 0, 25 }, { "00000000010101", 0, 26 }, { "00000000010100", 0, 27 },
	{ "00000000010011", 0, 28 }, { "00000000010010", 0, 29 }, { "00000000010001", 0, 30 }, { "00000000010000", 0, 31 },
	{ "000000000011000", 0, 32 }, { "000000000010111", 0, 33 }, { "000000000010110", 0, 34 }, { "000000000010101", 0, 35 },
	{ "000000000010100", 0, 36 }, { "000000000010011", 0, 37 }, { "000000000010010", 0, 38 }, { "000000000010001", 0, 39 },
	{ "000000000010000", 0, 40 }, { "000000000011111", 1, 8 }, { "000000000011110", 1, 9 }, { "000000000011101", 1, 10 },
	{ "000000000011100", 1, 11 }, { "000000000011011", 1, 12 }, { "000000000011010", 1, 13 }, { "000000000011001", 1, 14 },
	{ "0000000000010011", 1, 15 }, { "0000000000010010", 1, 16 }, { "0000000000010001", 1, 17 }, { "0000000000010000", 1, 18 },
	{ "0000000000010100", 6, 3 }, { "0000000000011010", 11, 2 }, { "0000000000011001", 12, 2 }, { "0000000000011000", 13, 2 },
	{ "0000000000010111", 14, 2 }, { "0000000000010110", 15, 2 }, { "0000000000010101", 16, 2 }, { "0000000000011111", 27, 1 },
	{ "0000000000011110", 28, 1 }, { "0000000000011101", 29, 1 }, { "0000000000011100", 30, 1 }, { "0000000000011011", 31, 1 },
};

#define AC_CODES	((int)(sizeof(s_acCodes) / sizeof(s_acCodes[0])))
#define AC_MAX_LEN	16

/* the codes as numbers */
static u_short s_acValue[AC_CODES];
static u_char s_acLength[AC_CODES];
static int s_acReady = 0;

static void Vlc_Init(void)
{
	int i;

	for (i = 0; i < AC_CODES; i++)
	{
		const char* c = s_acCodes[i].code;
		u_int v = 0;
		int len = 0;

		for (; *c; c++, len++)
			v = (v << 1) | (u_int)(*c - '0');

		s_acValue[i] = (u_short)v;
		s_acLength[i] = (u_char)len;
	}

	s_acReady = 1;
}

/* Version 3's DC coefficients: the size in bits of a difference, MPEG-1's codes
   for luminance and for chrominance (tables B.12 and B.13); the index is the size. */
static const char* const s_dcLuma[9] = { "100", "00", "01", "101", "110", "1110", "11110", "111110", "1111110" };
static const char* const s_dcChroma[9] = { "00", "01", "10", "110", "1110", "11110", "111110", "1111110", "11111110" };

/* reads a version 3 DC difference; 0 and *ok cleared at a code that is none */
static int Vlc_ReadDCDiff(BitReader* r, const char* const* table, int* ok)
{
	int size;

	for (size = 0; size < 9; size++)
	{
		const char* c = table[size];
		const int len = (int)strlen(c);
		u_int v = 0;
		int i;

		for (i = 0; i < len; i++)
			v = (v << 1) | (u_int)(c[i] - '0');

		if (Bits_Peek(r, len) == v)
		{
			int diff;

			Bits_Skip(r, len);

			if (size == 0)
				return 0;

			diff = (int)Bits_Read(r, size);

			/* a first bit of 0 is a negative difference */
			if (!(diff & (1 << (size - 1))))
				diff -= (1 << size) - 1;

			return diff;
		}
	}

	*ok = 0;
	return 0;
}

#define MDEC_EOB	0xFE00

void DecDCTReset(int mode)
{
	/* mode 0 also loads the default quantisation tables, which are the only ones here */
	(void)mode;
	s_in_callback = 0;
	s_out_callback = 0;
}

int DecDCTBufSize(u_int *bs)
{
	/* the run-level codes' size in 32-bit words, and one for their header */
	return (int)(bs[0] & 0xFFFF) + 1;
}

/* bs: a frame's bitstream (its header: the codes' size in 32-bit words, 0x3800, the
   quantisation scale, the version). buf: the codes, after a word of 0x3800 and their
   size. Reads no further than the codes need; a bitstream cut short ends in zeros or
   whatever follows it, which is no code, and the rest is padding. */
void DecDCTvlc(u_int *bs, u_int *buf)
{
	const u_short* head = (const u_short*)bs;
	const int total = head[0] * 2;			/* codes to write */
	const u_int qscale = head[2] & 0x3F;
	const int version = head[3];
	u_short* out = (u_short*)(buf + 1);
	BitReader r;
	int n = 0;
	int block = 0;
	int dc[3] = { 0, 0, 0 };				/* version 3: the DC before, of Cr, Cb and Y */
	int ok = 1;

	if (!s_acReady)
		Vlc_Init();

	buf[0] = 0x38000000 | head[0];

	r.p = head + 4;
	r.bits = 0;
	r.count = 0;

	while (ok && n < total)
	{
		int value;

		/* a block: the DC coefficient, with the frame's quantisation scale */
		if (version == 3)
		{
			const int which = block % 6 < 2 ? block % 6 : 2;

			dc[which] += Vlc_ReadDCDiff(&r, which < 2 ? s_dcChroma : s_dcLuma, &ok) * 4;
			value = dc[which];
		}
		else
		{
			value = (int)Bits_Read(&r, 10);

			/* the end of the frame's blocks */
			if (value == 0x1FF)
				break;
		}

		if (!ok)
			break;

		out[n++] = (u_short)((qscale << 10) | ((u_int)value & 0x3FF));
		block++;

		/* then run-level pairs up to the end of the block */
		while (n < total)
		{
			const u_int w = Bits_Peek(&r, AC_MAX_LEN + 1);
			int i;

			if ((w >> (AC_MAX_LEN - 1)) == 2)			/* 10: end of block */
			{
				Bits_Skip(&r, 2);
				out[n++] = MDEC_EOB;
				break;
			}

			if ((w >> (AC_MAX_LEN - 5)) == 1)			/* 000001: a run of 6 bits and a level of 10 follow */
			{
				Bits_Skip(&r, 6);
				out[n++] = (u_short)Bits_Read(&r, 16);
				continue;
			}

			for (i = 0; i < AC_CODES; i++)
			{
				const int len = s_acLength[i];

				if ((w >> (AC_MAX_LEN + 1 - len)) == s_acValue[i])
				{
					const int negative = (int)(w >> (AC_MAX_LEN - len)) & 1;
					const int level = negative ? -(int)s_acCodes[i].level : (int)s_acCodes[i].level;

					Bits_Skip(&r, len + 1);
					out[n++] = (u_short)((s_acCodes[i].run << 10) | ((u_int)level & 0x3FF));
					break;
				}
			}

			if (i == AC_CODES)
			{
				/* no such code: past the frame's last block */
				ok = 0;
				break;
			}
		}
	}

	while (n < total)
		out[n++] = MDEC_EOB;
}

int DecDCTvlc2(u_long *bs, u_long *buf, DECDCTTAB table)
{
	(void)table;
	DecDCTvlc((u_int*)bs, (u_int*)buf);
	return 0;
}

void DecDCTvlcBuild(u_short *table)
{
	/* the table is the SDK's own form of the codes; DecDCTvlc2 here does not read it */
	if (table)
		memset(table, 0, sizeof(DECDCTTAB));
}

/* --------------------------------------------------------------------------
   The decoder. */

/* the default quantisation table, for luminance and chrominance, in zigzag order */
static const u_char s_quant[64] = {
	 2, 16, 16, 19, 16, 19, 22, 22,
	22, 22, 22, 22, 26, 24, 26, 27,
	27, 27, 26, 26, 26, 26, 27, 27,
	27, 29, 29, 29, 34, 34, 34, 29,
	29, 29, 27, 27, 29, 29, 32, 32,
	34, 34, 37, 38, 37, 35, 35, 34,
	35, 38, 38, 40, 40, 40, 48, 48,
	46, 46, 56, 56, 58, 69, 69, 83
};

static const u_char s_zigzag[64] = {
	 0,  1,  8, 16,  9,  2,  3, 10,
	17, 24, 32, 25, 18, 11,  4,  5,
	12, 19, 26, 33, 40, 48, 41, 34,
	27, 20, 13,  6,  7, 14, 21, 28,
	35, 42, 49, 56, 57, 50, 43, 36,
	29, 22, 15, 23, 30, 37, 44, 51,
	58, 59, 52, 45, 38, 31, 39, 46,
	53, 60, 61, 54, 47, 55, 62, 63
};

static const u_short* s_codes = 0;		/* the codes DecDCTin gave, not decoded yet */
static int s_codesLeft = 0;
static int s_depth24 = 0;
static int s_stp = 0;

static float s_idctCos[8][8];			/* [x][u]: C(u)/2 cos((2x+1)u pi/16) */
static int s_idctReady = 0;

static void Idct_Init(void)
{
	int x, u;

	for (x = 0; x < 8; x++)
	{
		for (u = 0; u < 8; u++)
			s_idctCos[x][u] = (float)((u == 0 ? 0.70710678118654752 : 1.0) * 0.5 * cos((2 * x + 1) * u * 3.14159265358979323846 / 16.0));
	}

	s_idctReady = 1;
}

static int SignExtend10(u_int v)
{
	return (int)((v & 0x3FF) ^ 0x200) - 0x200;
}

/* decodes one block's codes into 64 samples, about -128 to 127; 0 when the codes end */
static int Mdec_Block(float* out)
{
	float coef[64];
	float tmp[64];
	int k = 0;
	int q, value;
	int x, y, u;
	u_int w;

	/* the padding after a frame's last block */
	while (s_codesLeft > 0 && *s_codes == MDEC_EOB)
	{
		s_codes++;
		s_codesLeft--;
	}

	if (s_codesLeft <= 0)
		return 0;

	memset(coef, 0, sizeof(coef));

	w = *s_codes++;
	s_codesLeft--;
	q = (int)(w >> 10);
	value = SignExtend10(w) * s_quant[0];

	for (;;)
	{
		if (value < -0x400)
			value = -0x400;
		else if (value > 0x3FF)
			value = 0x3FF;

		coef[q ? s_zigzag[k] : k] = (float)value;

		if (s_codesLeft <= 0)
			break;

		w = *s_codes++;
		s_codesLeft--;

		if (w == MDEC_EOB)
			break;

		k += (int)(w >> 10) + 1;

		if (k > 63)
			break;

		/* a scale of 0: the level as it is, twice */
		value = q ? (SignExtend10(w) * s_quant[k] * q + 4) / 8 : SignExtend10(w) * 2;
	}

	/* the inverse transform, columns then rows */
	for (x = 0; x < 8; x++)
	{
		for (y = 0; y < 8; y++)
		{
			float sum = 0;

			for (u = 0; u < 8; u++)
				sum += coef[u * 8 + x] * s_idctCos[y][u];

			tmp[y * 8 + x] = sum;
		}
	}

	for (y = 0; y < 8; y++)
	{
		for (x = 0; x < 8; x++)
		{
			float sum = 0;

			for (u = 0; u < 8; u++)
				sum += tmp[y * 8 + u] * s_idctCos[x][u];

			out[y * 8 + x] = sum;
		}
	}

	return 1;
}

static int Clamp8(float v)
{
	int i = (int)floor(v + 0.5f);

	if (i < -128)
		i = -128;
	else if (i > 127)
		i = 127;

	return i + 128;
}

/* decodes one macroblock to 16 rows of 16 pixels at `out`; 0 when the codes end */
static int Mdec_Macroblock(u_char* out)
{
	float cr[64], cb[64], lum[4][64];
	int i, x, y;

	if (!Mdec_Block(cr) || !Mdec_Block(cb))
		return 0;

	for (i = 0; i < 4; i++)
	{
		if (!Mdec_Block(lum[i]))
			return 0;
	}

	for (y = 0; y < 16; y++)
	{
		for (x = 0; x < 16; x++)
		{
			const float l = lum[(y >> 3) * 2 + (x >> 3)][(y & 7) * 8 + (x & 7)];
			const float r0 = cr[(y >> 1) * 8 + (x >> 1)];
			const float b0 = cb[(y >> 1) * 8 + (x >> 1)];
			const int r = Clamp8(l + 1.402f * r0);
			const int g = Clamp8(l - 0.3437f * b0 - 0.7143f * r0);
			const int b = Clamp8(l + 1.772f * b0);

			if (s_depth24)
			{
				u_char* p = out + (y * 16 + x) * 3;

				p[0] = (u_char)r;
				p[1] = (u_char)g;
				p[2] = (u_char)b;
			}
			else
			{
				const u_int v = (u_int)(r >> 3) | ((u_int)(g >> 3) << 5) | ((u_int)(b >> 3) << 10) | (s_stp ? 0x8000u : 0u);
				u_char* p = out + (y * 16 + x) * 2;

				p[0] = (u_char)v;
				p[1] = (u_char)(v >> 8);
			}
		}
	}

	return 1;
}

/* buf: the codes as DecDCTvlc wrote them. mode bit 0: 24 bits a pixel, else 15;
   bit 1: the 15-bit pixels' top bit set. */
void DecDCTin(u_int *buf, int mode)
{
	s_codes = (const u_short*)(buf + 1);
	s_codesLeft = (int)(buf[0] & 0xFFFF) * 2;
	s_depth24 = mode & 1;
	s_stp = (mode >> 1) & 1;

	if (s_in_callback)
		s_in_callback();
}

/* Decodes the macroblocks that fit `size` 32-bit words into buf, each 16 rows of 16
   pixels, in the frame's order: down each 16-pixel column, the columns left to right. */
void DecDCTout(u_int *buf, int size)
{
	const int mbBytes = 16 * 16 * (s_depth24 ? 3 : 2);
	u_char* out = (u_char*)buf;
	int left = size * 4;

	if (!s_idctReady)
		Idct_Init();

	for (; left >= mbBytes; left -= mbBytes, out += mbBytes)
	{
		if (!s_codes || !Mdec_Macroblock(out))
		{
			memset(out, 0, (size_t)left);
			break;
		}
	}

	if (s_out_callback)
		s_out_callback();
}

int DecDCTinSync(int mode)
{
	(void)mode;
	return 0;
}

int DecDCToutSync(int mode)
{
	(void)mode;
	return 0;
}

int DecDCTinCallback(void (*func)())
{
	s_in_callback = (DecDCTCallback)func;
	return 0;
}

int DecDCToutCallback(void (*func)())
{
	s_out_callback = (DecDCTCallback)func;
	return 0;
}

#ifdef __cplusplus
}
#endif
