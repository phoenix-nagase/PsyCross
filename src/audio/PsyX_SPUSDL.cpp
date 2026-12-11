// The SPU in software, on SDL's audio: the backend of libspu (psx/LIBSPU.C) when
// PSYX_SPU_SDL is defined, in place of the OpenAL one (PsyX_SPUAL.cpp), which then
// compiles to nothing. Needs SDL alone.
//
// 24 voices play ADPCM from the SPU's 512 KB of sound memory as the console's do: the
// blocks' loop flags, the pitch counter, the ADSR envelope (so a game sees a voice's
// key and envelope states change as it expects) and the left and right volumes; then
// the CD input (PsyX_audio.h) with CdMix's and the SPU's CD volumes, and the master
// volume. SDL's audio callback mixes at 44100 Hz, the SPU's rate, and SDL converts to
// what the device takes.
//
// Resampling (PsyX_SPU_SetResample): a voice's samples are interpolated at its pitch
// as the console's SPU does, by its 4-point Gaussian interpolation and table; or
// linearly; or by a windowed sinc. The CD input's XA sound, at 37800 Hz, is taken to
// 44100 as the console's CD decoder does (its zigzag tables), linearly, or by the
// same sinc. The console's are from the public hardware documentation, psx-spx
// (Martin Korth's nocash PSX specifications, psx-spx.github.io): "SPU ADPCM Pitch",
// "4-Point Gaussian Interpolation" and the CD-ROM's "25-point Zigzag Interpolation".
//
// Not here: reverb, noise, pitch modulation, volume sweeps and the SPU's interrupt.

#ifdef PSYX_SPU_SDL

#include "../PsyX_main.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "PsyX_SPUAL.h"
#include "PsyX/PsyX_audio.h"
#include "psx/libcd.h"

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

#define SPU_MEMSIZE			(512 * 1024)
#define SPU_VOICES			24
#define SPU_RATE			44100
#define SPU_ENV_MAX			0x7FFF

#define CD_QUEUE_FRAMES		(SPU_RATE * 2)

// a voice's decoded samples about its place: those the interpolations take behind it
// and, for the sinc, ahead of it (a power of two)
#define SPU_RING			256
#define SPU_RING_MASK		(SPU_RING - 1)

// the windowed sinc: taps on each side at a pitch of 1000h or less (more when higher,
// the cutoff lowered with the rate), its cutoff in the source's samples (0.5 is its
// Nyquist frequency), the Kaiser window's beta and the table's entries a sample
#define SINC_HALF			16
#define SINC_CUTOFF			0.45
#define SINC_BETA			7.0
#define SINC_RES			256

enum
{
	ENV_OFF,
	ENV_ATTACK,
	ENV_DECAY,
	ENV_SUSTAIN,
	ENV_RELEASE
};

typedef struct
{
	// what the game sets
	short	volL, volR;
	u_short	pitch;
	u_short	note, sampleNote;
	u_int	startAddr;
	u_int	loopAddr;
	u_short	adsr1, adsr2;

	// playing
	int		keyOn;			// keyed on and not off since, as libspu remembers it
	int		phase;
	int		env;			// 0 to SPU_ENV_MAX
	int		envCount;
	u_int	addr;			// the block to decode next
	int		blockFlags;		// of the block being decoded
	short	block[28];
	int		blockPos;		// the next sample of `block`
	int		prev[2];		// the decoder's two samples before

	// The pitch counter: `pos` the sample the voice is at (the console's "new", the
	// counter's bits 12 and up; counted from the key on), `counter` its bits 0 to 11
	// (4 to 11 the Gaussian's index). `ring` holds the samples decoded, up to
	// `decoded`, at their place & SPU_RING_MASK; past an end without a loop, at
	// `endAt`, the voice is silent.
	u_int	pos;
	u_int	counter;
	u_int	decoded;
	u_int	endAt;
	int		ended;
	short	ring[SPU_RING];
} SPUVoice;

static u_char		s_spuMemory[SPU_MEMSIZE];
static u_int		s_spuTransfer;
static int			s_spuMallocVal;

static SPUVoice		s_voices[SPU_VOICES];
static int			s_mute;
static int			s_resample = PSYX_SPU_RESAMPLE_CONSOLE;

static PsyX_SPUTap	s_tap;
static void*		s_tapUser;
static int			s_reverb;
static u_int		s_reverbVoices;

static short		s_mvolL = 0x3FFF, s_mvolR = 0x3FFF;
static short		s_cdVolL = 0x7FFF, s_cdVolR = 0x7FFF;
static int			s_cdMix = 1;

// the CD input: a ring of stereo frames at SPU_RATE
static short		s_cdQueue[CD_QUEUE_FRAMES * 2];
static int			s_cdRead, s_cdCount;
static int			s_cdLast[2];	// the last frame written, for the linear resampler
static u_int		s_cdFrac;		// the resampler's position after it, in 1/65536 of an input frame
static int			s_cdRate;
static int			s_cdResample;	// what the CD input's resamplers were set up for

// the console's zigzag: the last 32 frames at 37800 Hz, and the count of six
static short		s_zzRing[2][32];
static u_int		s_zzPos;
static int			s_zzSix;

// the sinc's: the last frames written, the next output's place among them (in
// frames, from the frame `s_cdSincBase`)
#define CD_SINC_RING		128
static short		s_cdSincRing[2][CD_SINC_RING];
static u_int		s_cdSincIn;		// frames written
static double		s_cdSincAt;		// the next output's place, in frames written

static SDL_AudioDeviceID s_device;
static int			s_audioInit;

// since PsyX_SPU_GetStats
static int			s_statFrames, s_statVoicePeak, s_statCdPeak;
static double		s_statVoiceSq, s_statCdSq;

extern "C" CdlATV g_cdMixVolume;

// The audio callback runs on SDL's audio thread (with the game's, on the web); the
// device's lock keeps it out while the game changes what it reads.
#define SPU_LOCK()		do { if (s_device) SDL_LockAudioDevice(s_device); } while (0)
#define SPU_UNLOCK()	do { if (s_device) SDL_UnlockAudioDevice(s_device); } while (0)

//--------------------------------------------------------------------------------
// Voices

// The console's Gaussian interpolation table, 512 entries, as psx-spx gives it ("SPU
// ADPCM Pitch", "4-Point Gaussian Interpolation"). Each four of it taken together
// (i, FFh-i, 100h+i, 1FFh-i) sum to 7F7Fh to 7F81h.
static const short s_gauss[512] =
{
	-0x001, -0x001, -0x001, -0x001, -0x001, -0x001, -0x001, -0x001,
	-0x001, -0x001, -0x001, -0x001, -0x001, -0x001, -0x001, -0x001,
	0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0001,
	0x0001, 0x0001, 0x0001, 0x0002, 0x0002, 0x0002, 0x0003, 0x0003,
	0x0003, 0x0004, 0x0004, 0x0005, 0x0005, 0x0006, 0x0007, 0x0007,
	0x0008, 0x0009, 0x0009, 0x000A, 0x000B, 0x000C, 0x000D, 0x000E,
	0x000F, 0x0010, 0x0011, 0x0012, 0x0013, 0x0015, 0x0016, 0x0018,
	0x0019, 0x001B, 0x001C, 0x001E, 0x0020, 0x0021, 0x0023, 0x0025,
	0x0027, 0x0029, 0x002C, 0x002E, 0x0030, 0x0033, 0x0035, 0x0038,
	0x003A, 0x003D, 0x0040, 0x0043, 0x0046, 0x0049, 0x004D, 0x0050,
	0x0054, 0x0057, 0x005B, 0x005F, 0x0063, 0x0067, 0x006B, 0x006F,
	0x0074, 0x0078, 0x007D, 0x0082, 0x0087, 0x008C, 0x0091, 0x0096,
	0x009C, 0x00A1, 0x00A7, 0x00AD, 0x00B3, 0x00BA, 0x00C0, 0x00C7,
	0x00CD, 0x00D4, 0x00DB, 0x00E3, 0x00EA, 0x00F2, 0x00FA, 0x0101,
	0x010A, 0x0112, 0x011B, 0x0123, 0x012C, 0x0135, 0x013F, 0x0148,
	0x0152, 0x015C, 0x0166, 0x0171, 0x017B, 0x0186, 0x0191, 0x019C,
	0x01A8, 0x01B4, 0x01C0, 0x01CC, 0x01D9, 0x01E5, 0x01F2, 0x0200,
	0x020D, 0x021B, 0x0229, 0x0237, 0x0246, 0x0255, 0x0264, 0x0273,
	0x0283, 0x0293, 0x02A3, 0x02B4, 0x02C4, 0x02D6, 0x02E7, 0x02F9,
	0x030B, 0x031D, 0x0330, 0x0343, 0x0356, 0x036A, 0x037E, 0x0392,
	0x03A7, 0x03BC, 0x03D1, 0x03E7, 0x03FC, 0x0413, 0x042A, 0x0441,
	0x0458, 0x0470, 0x0488, 0x04A0, 0x04B9, 0x04D2, 0x04EC, 0x0506,
	0x0520, 0x053B, 0x0556, 0x0572, 0x058E, 0x05AA, 0x05C7, 0x05E4,
	0x0601, 0x061F, 0x063E, 0x065C, 0x067C, 0x069B, 0x06BB, 0x06DC,
	0x06FD, 0x071E, 0x0740, 0x0762, 0x0784, 0x07A7, 0x07CB, 0x07EF,
	0x0813, 0x0838, 0x085D, 0x0883, 0x08A9, 0x08D0, 0x08F7, 0x091E,
	0x0946, 0x096F, 0x0998, 0x09C1, 0x09EB, 0x0A16, 0x0A40, 0x0A6C,
	0x0A98, 0x0AC4, 0x0AF1, 0x0B1E, 0x0B4C, 0x0B7A, 0x0BA9, 0x0BD8,
	0x0C07, 0x0C38, 0x0C68, 0x0C99, 0x0CCB, 0x0CFD, 0x0D30, 0x0D63,
	0x0D97, 0x0DCB, 0x0E00, 0x0E35, 0x0E6B, 0x0EA1, 0x0ED7, 0x0F0F,
	0x0F46, 0x0F7F, 0x0FB7, 0x0FF1, 0x102A, 0x1065, 0x109F, 0x10DB,
	0x1116, 0x1153, 0x118F, 0x11CD, 0x120B, 0x1249, 0x1288, 0x12C7,
	0x1307, 0x1347, 0x1388, 0x13C9, 0x140B, 0x144D, 0x1490, 0x14D4,
	0x1517, 0x155C, 0x15A0, 0x15E6, 0x162C, 0x1672, 0x16B9, 0x1700,
	0x1747, 0x1790, 0x17D8, 0x1821, 0x186B, 0x18B5, 0x1900, 0x194B,
	0x1996, 0x19E2, 0x1A2E, 0x1A7B, 0x1AC8, 0x1B16, 0x1B64, 0x1BB3,
	0x1C02, 0x1C51, 0x1CA1, 0x1CF1, 0x1D42, 0x1D93, 0x1DE5, 0x1E37,
	0x1E89, 0x1EDC, 0x1F2F, 0x1F82, 0x1FD6, 0x202A, 0x207F, 0x20D4,
	0x2129, 0x217F, 0x21D5, 0x222C, 0x2282, 0x22DA, 0x2331, 0x2389,
	0x23E1, 0x2439, 0x2492, 0x24EB, 0x2545, 0x259E, 0x25F8, 0x2653,
	0x26AD, 0x2708, 0x2763, 0x27BE, 0x281A, 0x2876, 0x28D2, 0x292E,
	0x298B, 0x29E7, 0x2A44, 0x2AA1, 0x2AFF, 0x2B5C, 0x2BBA, 0x2C18,
	0x2C76, 0x2CD4, 0x2D33, 0x2D91, 0x2DF0, 0x2E4F, 0x2EAE, 0x2F0D,
	0x2F6C, 0x2FCC, 0x302B, 0x308B, 0x30EA, 0x314A, 0x31AA, 0x3209,
	0x3269, 0x32C9, 0x3329, 0x3389, 0x33E9, 0x3449, 0x34A9, 0x3509,
	0x3569, 0x35C9, 0x3629, 0x3689, 0x36E8, 0x3748, 0x37A8, 0x3807,
	0x3867, 0x38C6, 0x3926, 0x3985, 0x39E4, 0x3A43, 0x3AA2, 0x3B00,
	0x3B5F, 0x3BBD, 0x3C1B, 0x3C79, 0x3CD7, 0x3D35, 0x3D92, 0x3DEF,
	0x3E4C, 0x3EA9, 0x3F05, 0x3F62, 0x3FBD, 0x4019, 0x4074, 0x40D0,
	0x412A, 0x4185, 0x41DF, 0x4239, 0x4292, 0x42EB, 0x4344, 0x439C,
	0x43F4, 0x444C, 0x44A3, 0x44FA, 0x4550, 0x45A6, 0x45FC, 0x4651,
	0x46A6, 0x46FA, 0x474E, 0x47A1, 0x47F4, 0x4846, 0x4898, 0x48E9,
	0x493A, 0x498A, 0x49D9, 0x4A29, 0x4A77, 0x4AC5, 0x4B13, 0x4B5F,
	0x4BAC, 0x4BF7, 0x4C42, 0x4C8D, 0x4CD7, 0x4D20, 0x4D68, 0x4DB0,
	0x4DF7, 0x4E3E, 0x4E84, 0x4EC9, 0x4F0E, 0x4F52, 0x4F95, 0x4FD7,
	0x5019, 0x505A, 0x509A, 0x50DA, 0x5118, 0x5156, 0x5194, 0x51D0,
	0x520C, 0x5247, 0x5281, 0x52BA, 0x52F3, 0x532A, 0x5361, 0x5397,
	0x53CC, 0x5401, 0x5434, 0x5467, 0x5499, 0x54CA, 0x54FA, 0x5529,
	0x5558, 0x5585, 0x55B2, 0x55DE, 0x5609, 0x5632, 0x565B, 0x5684,
	0x56AB, 0x56D1, 0x56F6, 0x571B, 0x573E, 0x5761, 0x5782, 0x57A3,
	0x57C3, 0x57E2, 0x57FF, 0x581C, 0x5838, 0x5853, 0x586D, 0x5886,
	0x589E, 0x58B5, 0x58CB, 0x58E0, 0x58F4, 0x5907, 0x5919, 0x592A,
	0x593A, 0x5949, 0x5958, 0x5965, 0x5971, 0x597C, 0x5986, 0x598F,
	0x5997, 0x599E, 0x59A4, 0x59A9, 0x59AD, 0x59B0, 0x59B2, 0x59B3,
};

// decodes the block at the voice's address and moves the address on; past an end
// without a loop the voice decodes no more
static void Voice_DecodeBlock(SPUVoice* v)
{
	static const int filters[5][2] = { { 0, 0 }, { 60, 0 }, { 115, -52 }, { 98, -55 }, { 122, -60 } };
	const u_char* p;
	int shift, filter;

	// the block before decides where this one is
	if (v->blockFlags & 1)
	{
		v->addr = v->loopAddr;

		if (!(v->blockFlags & 2))
		{
			// an end without a loop: the voice is silent from the sample that would
			// have been next, still keyed on
			v->ended = 1;
			v->endAt = v->decoded + 1;
			return;
		}
	}

	v->addr &= (SPU_MEMSIZE - 1) & ~15;
	p = s_spuMemory + v->addr;

	shift = p[0] & 15;
	filter = p[0] >> 4;
	v->blockFlags = p[1];

	if (shift > 12)
		shift = 9;

	if (filter > 4)
		filter = 4;

	if (v->blockFlags & 4)
		v->loopAddr = v->addr;

	for (int i = 0; i < 28; i++)
	{
		int nibble = (p[2 + (i >> 1)] >> ((i & 1) * 4)) & 15;
		int s = (short)(nibble << 12) >> shift;

		s += (v->prev[0] * filters[filter][0] + v->prev[1] * filters[filter][1] + 32) >> 6;

		if (s > 32767)
			s = 32767;
		else if (s < -32768)
			s = -32768;

		v->prev[1] = v->prev[0];
		v->prev[0] = s;
		v->block[i] = (short)s;
	}

	v->blockPos = 0;
	v->addr += 16;
}

// decodes the voice's samples up to `upTo`, zeros past its end
static void Voice_Decode(SPUVoice* v, u_int upTo)
{
	while ((int)(upTo - v->decoded) > 0)
	{
		int s = 0;

		if (!v->ended && v->blockPos >= 28)
			Voice_DecodeBlock(v);

		if (!v->ended)
			s = v->block[v->blockPos++];

		v->decoded++;
		v->ring[v->decoded & SPU_RING_MASK] = (short)s;
	}
}

// one step of the envelope at `rate` (7 bits: a shift and a step)
static void Voice_EnvStep(SPUVoice* v, int rate, int decreasing, int exponential)
{
	const int shift = rate >> 2;
	int step = decreasing ? -8 + (rate & 3) : 7 - (rate & 3);
	int cycles = 1 << (shift > 11 ? shift - 11 : 0);

	step *= 1 << (shift < 11 ? 11 - shift : 0);	// a multiple: step may be negative

	if (exponential)
	{
		if (decreasing)
			step = (step * v->env) >> 15;
		else if (v->env > 0x6000)
			cycles <<= 2;
	}

	if (++v->envCount < cycles)
		return;

	v->envCount = 0;
	v->env += step;

	if (v->env < 0)
		v->env = 0;
	else if (v->env > SPU_ENV_MAX)
		v->env = SPU_ENV_MAX;
}

static void Voice_Envelope(SPUVoice* v)
{
	switch (v->phase)
	{
	case ENV_ATTACK:
		Voice_EnvStep(v, (v->adsr1 >> 8) & 0x7F, 0, v->adsr1 >> 15);

		if (v->env >= SPU_ENV_MAX)
		{
			v->phase = ENV_DECAY;
			v->envCount = 0;
		}
		break;
	case ENV_DECAY:
		Voice_EnvStep(v, ((v->adsr1 >> 4) & 15) << 2, 1, 1);

		if (v->env <= (((v->adsr1 & 15) + 1) << 11))
		{
			v->phase = ENV_SUSTAIN;
			v->envCount = 0;
		}
		break;
	case ENV_SUSTAIN:
		Voice_EnvStep(v, (v->adsr2 >> 6) & 0x7F, (v->adsr2 >> 14) & 1, v->adsr2 >> 15);
		break;
	case ENV_RELEASE:
		Voice_EnvStep(v, (v->adsr2 & 31) << 2, 1, (v->adsr2 >> 5) & 1);

		if (v->env <= 0)
			v->phase = ENV_OFF;
		break;
	}
}

static void Voice_KeyOn(SPUVoice* v)
{
	v->keyOn = 1;
	v->phase = ENV_ATTACK;
	v->env = 0;
	v->envCount = 0;
	v->addr = v->startAddr;
	v->loopAddr = v->startAddr;
	v->blockFlags = 0;
	v->blockPos = 28;
	v->prev[0] = v->prev[1] = 0;

	// the counter at 0 on the first sample, nothing before it
	memset(v->ring, 0, sizeof(v->ring));
	v->pos = 0;
	v->counter = 0;
	v->decoded = (u_int)-1;
	v->ended = 0;
	v->endAt = 0;
	Voice_Decode(v, 0);
}

static void Voice_KeyOff(SPUVoice* v)
{
	v->keyOn = 0;

	if (v->phase != ENV_OFF)
	{
		v->phase = ENV_RELEASE;
		v->envCount = 0;
	}
}

// the pitch of `note` for a sample that plays at 44100 Hz at `sampleNote`: each a
// semitone in the high byte and 1/128 of one in the low
static u_short NoteToPitch(u_short note, u_short sampleNote)
{
	const double semitones = ((note >> 8) + (note & 0x7F) / 128.0) - ((sampleNote >> 8) + (sampleNote & 0x7F) / 128.0);
	const double pitch = 4096.0 * pow(2.0, semitones / 12.0);

	return pitch > 0x3FFF ? 0x3FFF : (u_short)pitch;
}

//--------------------------------------------------------------------------------
// Resampling

// the step of the pitch counter: the console's takes 4000h for anything above 3FFFh
static inline u_int Voice_PitchStep(const SPUVoice* v)
{
	return v->pitch > 0x3FFF ? 0x4000 : v->pitch;
}

// psx-spx's formula: the four latest samples (oldest, older, old, new) by the table at
// the counter's bits 4 to 11, each product shifted right by 15 on its own. Its output
// goes from `older` (index 0) towards `old`.
static inline int Interp_Gauss(const short* ring, u_int pos, u_int counter)
{
	const int i = (counter >> 4) & 0xFF;
	int out;

	out = (s_gauss[0x0FF - i] * ring[(pos - 3) & SPU_RING_MASK]) >> 15;
	out += (s_gauss[0x1FF - i] * ring[(pos - 2) & SPU_RING_MASK]) >> 15;
	out += (s_gauss[0x100 + i] * ring[(pos - 1) & SPU_RING_MASK]) >> 15;
	out += (s_gauss[0x000 + i] * ring[pos & SPU_RING_MASK]) >> 15;

	return out;
}

// between `older` and `old` by the counter's 12 bits: where the Gaussian's output is
static inline int Interp_Linear(const short* ring, u_int pos, u_int counter)
{
	const int a = ring[(pos - 2) & SPU_RING_MASK];
	const int b = ring[(pos - 1) & SPU_RING_MASK];

	return a + (((b - a) * (int)(counter & 0xFFF)) >> 12);
}

// the windowed sinc's half, |x| from 0 to SINC_HALF samples, SINC_RES entries a sample
static float s_sinc[SINC_HALF * SINC_RES + 2];

// and its taps at 256 places between two samples and the next sample's, each row
// normalised to a gain of 1: for a rate at or below the output's
#define SINC_PHASES			256
static float s_sincPoly[SINC_PHASES + 1][SINC_HALF * 2];

static double BesselI0(double x)
{
	double sum = 1.0, term = 1.0;

	for (int k = 1; k < 64; k++)
	{
		term *= (x / (2.0 * k)) * (x / (2.0 * k));
		sum += term;

		if (term < sum * 1e-17)
			break;
	}

	return sum;
}

static void Sinc_Init(void)
{
	static int done;

	if (done)
		return;

	done = 1;

	for (int j = 0; j <= SINC_HALF * SINC_RES; j++)
	{
		const double x = (double)j / SINC_RES;
		const double r = x / SINC_HALF;
		const double t = 2.0 * SINC_CUTOFF * x;
		const double sinc = j ? sin(M_PI * t) / (M_PI * t) : 1.0;
		const double window = BesselI0(SINC_BETA * sqrt(1.0 - r * r)) / BesselI0(SINC_BETA);

		s_sinc[j] = (float)(sinc * window);
	}

	s_sinc[SINC_HALF * SINC_RES + 1] = 0.0f;

	for (int p = 0; p <= SINC_PHASES; p++)
	{
		double sum = 0.0;

		for (int k = -SINC_HALF + 1; k <= SINC_HALF; k++)
		{
			const double x = fabs(k - (double)p / SINC_PHASES) * SINC_RES;
			const int j = (int)x;
			const double w = j >= SINC_HALF * SINC_RES ? 0.0 : s_sinc[j] + (x - j) * (s_sinc[j + 1] - s_sinc[j]);

			s_sincPoly[p][k + SINC_HALF - 1] = (float)w;
			sum += w;
		}

		for (int k = 0; k < SINC_HALF * 2; k++)
			s_sincPoly[p][k] = (float)(s_sincPoly[p][k] / sum);
	}
}

static inline float Sinc_At(float x)
{
	const float at = x * SINC_RES;
	int j = (int)at;

	if (j >= SINC_HALF * SINC_RES)
		return 0.0f;

	return s_sinc[j] + (at - j) * (s_sinc[j + 1] - s_sinc[j]);
}

// the taps on each side for a step of the counter: wider, and the cutoff lower, as the
// voice's rate goes past the output's
static inline int Sinc_Half(u_int step)
{
	return step > 0x1000 ? (int)((SINC_HALF * step + 0xFFF) >> 12) : SINC_HALF;
}

// the samples, at `at` (a place between `ring`'s, and its fraction), through the sinc
// scaled by `scale` (1 or less) and normalised to a gain of 1
static int Interp_Sinc(const short* ring, int mask, u_int at, float frac, float scale, int half)
{
	float acc = 0.0f, sum = 0.0f;

	if (scale >= 1.0f)
	{
		// the rows about the place, between them by what is left
		const float place = frac * SINC_PHASES;
		const int p = place < SINC_PHASES ? (int)place : SINC_PHASES - 1;	// a fraction rounded up to 1
		const float f = place - p;
		const float* r0 = s_sincPoly[p];
		const float* r1 = s_sincPoly[p + 1];

		for (int k = 0; k < SINC_HALF * 2; k++)
			acc += (r0[k] + f * (r1[k] - r0[k])) * ring[(at + k - SINC_HALF + 1) & mask];

		const int s = (int)lrintf(acc);

		return s > 32767 ? 32767 : (s < -32768 ? -32768 : s);
	}

	for (int k = -half + 1; k <= half; k++)
	{
		const float w = Sinc_At(fabsf((float)k - frac) * scale);

		acc += w * ring[(at + k) & mask];
		sum += w;
	}

	const int s = (int)lrintf(acc / sum);

	return s > 32767 ? 32767 : (s < -32768 ? -32768 : s);
}

// the voice's output at its place, by `kind`; the samples needed decoded first
static inline int Voice_Sample(SPUVoice* v, int kind)
{
	switch (kind)
	{
	case PSYX_SPU_RESAMPLE_LINEAR:
		return Interp_Linear(v->ring, v->pos, v->counter);
	case PSYX_SPU_RESAMPLE_SINC:
	{
		// centred where the Gaussian's output is: `older`, and the counter's fraction
		const u_int step = Voice_PitchStep(v);
		const int half = Sinc_Half(step);

		Voice_Decode(v, v->pos - 2 + half);
		return Interp_Sinc(v->ring, SPU_RING_MASK, v->pos - 2, (v->counter & 0xFFF) / 4096.0f,
			step > 0x1000 ? 4096.0f / step : 1.0f, half);
	}
	default:
		return Interp_Gauss(v->ring, v->pos, v->counter);
	}
}

// the counter moved on by the pitch, after the output: the samples it comes to
// decoded, and the voice silent once it is past an end without a loop
static inline void Voice_Step(SPUVoice* v)
{
	v->counter += Voice_PitchStep(v);
	v->pos += v->counter >> 12;
	v->counter &= 0xFFF;

	Voice_Decode(v, v->pos);

	if (v->ended && (int)(v->pos - v->endAt) >= 0)
	{
		v->phase = ENV_OFF;
		v->env = 0;
	}
}

//--------------------------------------------------------------------------------
// The mix

static inline int Clamp16(int v)
{
	return v > 32767 ? 32767 : (v < -32768 ? -32768 : v);
}

static void SDLCALL SPU_AudioCallback(void* userdata, Uint8* stream, int len)
{
	short* out = (short*)stream;
	const int frames = len / 4;
	const CdlATV atv = g_cdMixVolume;
	const int kind = s_resample;

	for (int n = 0; n < frames; n++)
	{
		int left = 0, right = 0;
		int cdL = 0, cdR = 0;

		for (int i = 0; i < SPU_VOICES; i++)
		{
			SPUVoice* v = &s_voices[i];
			int s;

			if (v->phase == ENV_OFF)
				continue;

			Voice_Envelope(v);

			s = Voice_Sample(v, kind);
			s = (s * v->env) >> 15;

			left += (s * v->volL) >> 14;
			right += (s * v->volR) >> 14;

			Voice_Step(v);
		}

		if (s_cdCount > 0)
		{
			const int l = s_cdQueue[s_cdRead * 2], r = s_cdQueue[s_cdRead * 2 + 1];

			s_cdRead = (s_cdRead + 1) % CD_QUEUE_FRAMES;
			s_cdCount--;

			if (s_cdMix)
			{
				// CdMix: left to left, left to right, right to right, right to left; 0x80 is all of it
				cdL = Clamp16((l * atv.val0 + r * atv.val3) >> 7);
				cdR = Clamp16((r * atv.val2 + l * atv.val1) >> 7);
				cdL = (cdL * s_cdVolL) >> 15;
				cdR = (cdR * s_cdVolR) >> 15;
			}
		}

		if (s_mute)
			left = right = 0;

		left = Clamp16(left);
		right = Clamp16(right);

		s_statVoiceSq += (double)left * left + (double)right * right;
		s_statCdSq += (double)cdL * cdL + (double)cdR * cdR;

		if (abs(left) > s_statVoicePeak) s_statVoicePeak = abs(left);
		if (abs(right) > s_statVoicePeak) s_statVoicePeak = abs(right);
		if (abs(cdL) > s_statCdPeak) s_statCdPeak = abs(cdL);
		if (abs(cdR) > s_statCdPeak) s_statCdPeak = abs(cdR);

		out[n * 2] = (short)Clamp16(((left + cdL) * s_mvolL) >> 14);
		out[n * 2 + 1] = (short)Clamp16(((right + cdR) * s_mvolR) >> 14);
	}

	s_statFrames += frames;

	if (s_tap)
		s_tap(out, frames, s_tapUser);
}

void PsyX_SPU_GetStats(PsyX_SPUStats* stats)
{
	SPU_LOCK();

	stats->frames = s_statFrames;
	stats->voicePeak = s_statVoicePeak;
	stats->cdPeak = s_statCdPeak;
	stats->voiceRms = s_statFrames ? (int)sqrt(s_statVoiceSq / (s_statFrames * 2.0)) : 0;
	stats->cdRms = s_statFrames ? (int)sqrt(s_statCdSq / (s_statFrames * 2.0)) : 0;
	stats->voicesOn = 0;

	for (int i = 0; i < SPU_VOICES; i++)
	{
		if (s_voices[i].phase != ENV_OFF)
			stats->voicesOn++;
	}

	s_statFrames = s_statVoicePeak = s_statCdPeak = 0;
	s_statVoiceSq = s_statCdSq = 0;

	SPU_UNLOCK();
}

//--------------------------------------------------------------------------------
// The CD input

static inline void CD_Push(int l, int r)
{
	int at;

	if (s_cdCount >= CD_QUEUE_FRAMES)
		return;

	at = (s_cdRead + s_cdCount) % CD_QUEUE_FRAMES;
	s_cdQueue[at * 2] = (short)l;
	s_cdQueue[at * 2 + 1] = (short)r;
	s_cdCount++;
}

// The console's CD decoder takes its XA sound from 37800 Hz to 44100 by seven tables of
// 29 taps, one for each of the seven outputs it makes for every six frames: psx-spx's
// "25-point Zigzag Interpolation" (CD-ROM XA audio ADPCM), Table1 to Table7 there.
static const short s_zigzag[7][29] =
{
	{ 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, -0x0002, 0x000A, -0x0022, 0x0041, -0x0054, 0x0034, 0x0009, -0x010A, 0x0400, -0x0A78, 0x234C, 0x6794, -0x1780, 0x0BCD, -0x0623, 0x0350, -0x016D, 0x006B, 0x000A, -0x0010, 0x0011, -0x0008, 0x0003, -0x0001 },
	{ 0x0000, 0x0000, 0x0000, -0x0002, 0x0000, 0x0003, -0x0013, 0x003C, -0x004B, 0x00A2, -0x00E3, 0x0132, -0x0043, -0x0267, 0x0C9D, 0x74BB, -0x11B4, 0x09B8, -0x05BF, 0x0372, -0x01A8, 0x00A6, -0x001B, 0x0005, 0x0006, -0x0008, 0x0003, -0x0001, 0x0000 },
	{ 0x0000, 0x0000, -0x0001, 0x0003, -0x0002, -0x0005, 0x001F, -0x004A, 0x00B3, -0x0192, 0x02B1, -0x039E, 0x04F8, -0x05A6, 0x7939, -0x05A6, 0x04F8, -0x039E, 0x02B1, -0x0192, 0x00B3, -0x004A, 0x001F, -0x0005, -0x0002, 0x0003, -0x0001, 0x0000, 0x0000 },
	{ 0x0000, -0x0001, 0x0003, -0x0008, 0x0006, 0x0005, -0x001B, 0x00A6, -0x01A8, 0x0372, -0x05BF, 0x09B8, -0x11B4, 0x74BB, 0x0C9D, -0x0267, -0x0043, 0x0132, -0x00E3, 0x00A2, -0x004B, 0x003C, -0x0013, 0x0003, 0x0000, -0x0002, 0x0000, 0x0000, 0x0000 },
	{ -0x0001, 0x0003, -0x0008, 0x0011, -0x0010, 0x000A, 0x006B, -0x016D, 0x0350, -0x0623, 0x0BCD, -0x1780, 0x6794, 0x234C, -0x0A78, 0x0400, -0x010A, 0x0009, 0x0034, -0x0054, 0x0041, -0x0022, 0x000A, -0x0001, 0x0000, 0x0001, 0x0000, 0x0000, 0x0000 },
	{ 0x0002, -0x0008, 0x0010, -0x0023, 0x002B, 0x001A, -0x00EB, 0x027B, -0x0548, 0x0AFA, -0x16FA, 0x53E0, 0x3C07, -0x1249, 0x080E, -0x0347, 0x015B, -0x0044, -0x0017, 0x0046, -0x0023, 0x0011, -0x0005, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000 },
	{ -0x0005, 0x0011, -0x0023, 0x0046, -0x0017, -0x0044, 0x015B, -0x0347, 0x080E, -0x1249, 0x3C07, 0x53E0, -0x16FA, 0x0AFA, -0x0548, 0x027B, -0x00EB, 0x001A, 0x002B, -0x0023, 0x0010, -0x0008, 0x0002, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000 },
};

// a frame at 37800 Hz into the zigzag; after each six, its seven outputs queued
static void CD_ZigZag(int l, int r)
{
	s_zzRing[0][s_zzPos & 31] = (short)l;
	s_zzRing[1][s_zzPos & 31] = (short)r;
	s_zzPos++;

	if (--s_zzSix > 0)
		return;

	s_zzSix = 6;

	for (int t = 0; t < 7; t++)
	{
		int sum[2] = { 0, 0 };

		for (int c = 0; c < 2; c++)
		{
			// psx-spx's: each tap's product divided by 8000h on its own
			for (int i = 1; i <= 29; i++)
				sum[c] += s_zzRing[c][(s_zzPos - i) & 31] * s_zigzag[t][i - 1] / 0x8000;
		}

		CD_Push(Clamp16(sum[0]), Clamp16(sum[1]));
	}
}

// a frame at `rate` into the sinc's ring; the outputs it completes queued
static void CD_Sinc(int l, int r, int rate)
{
	const double step = (double)rate / SPU_RATE;
	const float scale = rate > SPU_RATE ? (float)SPU_RATE / rate : 1.0f;
	const int half = rate > SPU_RATE ? (int)ceil(SINC_HALF / scale) : SINC_HALF;

	s_cdSincRing[0][s_cdSincIn % CD_SINC_RING] = (short)l;
	s_cdSincRing[1][s_cdSincIn % CD_SINC_RING] = (short)r;
	s_cdSincIn++;

	// an output at frame `at` needs the frames up to at + half
	while (s_cdSincAt + half < s_cdSincIn)
	{
		const u_int at = (u_int)s_cdSincAt;
		const float frac = (float)(s_cdSincAt - at);

		if (half * 2 >= CD_SINC_RING)
			break;

		CD_Push(Interp_Sinc(s_cdSincRing[0], CD_SINC_RING - 1, at, frac, scale, half),
			Interp_Sinc(s_cdSincRing[1], CD_SINC_RING - 1, at, frac, scale, half));
		s_cdSincAt += step;
	}

	// kept small, the same place
	if (s_cdSincAt > 1 << 20)
	{
		s_cdSincAt -= 1 << 20;
		s_cdSincIn -= 1 << 20;
	}
}

// the CD input's resamplers from the start: nothing before
static void CD_ResetResample(void)
{
	s_cdLast[0] = s_cdLast[1] = 0;
	s_cdFrac = 0;
	memset(s_zzRing, 0, sizeof(s_zzRing));
	s_zzPos = 0;
	s_zzSix = 6;
	memset(s_cdSincRing, 0, sizeof(s_cdSincRing));
	s_cdSincIn = CD_SINC_RING;		// a ring's worth of silence before
	s_cdSincAt = CD_SINC_RING;
	s_cdResample = s_resample;
}

int PsyX_SPU_CDAudioWrite(const short* samples, int frames, int rate, int stereo)
{
	int taken = 0;

	if (rate <= 0)
		return 0;

	SPU_LOCK();

	if (rate != s_cdRate || s_cdResample != s_resample)
	{
		s_cdRate = rate;
		CD_ResetResample();
	}

	// linear, between the frame before and each new one: s_cdFrac is how far past the
	// frame before the next output frame is
	const u_int step = (u_int)(((Uint64)rate << 16) / SPU_RATE);

	for (; taken < frames; taken++)
	{
		const int l = stereo ? samples[taken * 2] : samples[taken];
		const int r = stereo ? samples[taken * 2 + 1] : l;

		// room for what a frame makes at most
		if (s_cdCount >= CD_QUEUE_FRAMES - 16)
			break;

		if (s_resample == PSYX_SPU_RESAMPLE_SINC)
		{
			CD_Sinc(l, r, rate);
			continue;
		}

		// the console's for XA's rates: 18900 Hz is not in the documentation; here
		// each of its frames goes in twice, as 37800
		if (s_resample == PSYX_SPU_RESAMPLE_CONSOLE && (rate == 37800 || rate == 18900))
		{
			CD_ZigZag(l, r);

			if (rate == 18900)
				CD_ZigZag(l, r);
			continue;
		}

		while (s_cdFrac < 0x10000)
		{
			CD_Push(s_cdLast[0] + (int)(((Sint64)(l - s_cdLast[0]) * s_cdFrac) >> 16),
				s_cdLast[1] + (int)(((Sint64)(r - s_cdLast[1]) * s_cdFrac) >> 16));
			s_cdFrac += step;
		}

		s_cdFrac -= 0x10000;
		s_cdLast[0] = l;
		s_cdLast[1] = r;
	}

	SPU_UNLOCK();

	return taken;
}

void PsyX_SPU_Advance(int frames)
{
	static short scratch[1024 * 2];

	// what the device would have taken, mixed and dropped: voices end, the CD's
	// queue drains
	while (frames > 0)
	{
		const int n = frames > 1024 ? 1024 : frames;

		SPU_LOCK();
		SPU_AudioCallback(NULL, (Uint8*)scratch, n * 4);
		SPU_UNLOCK();
		frames -= n;
	}
}

int PsyX_SPU_CDAudioQueued(void)
{
	return (int)((Sint64)s_cdCount * 1000 / SPU_RATE);
}

void PsyX_SPU_CDAudioClear(void)
{
	SPU_LOCK();
	s_cdRead = s_cdCount = 0;
	CD_ResetResample();
	SPU_UNLOCK();
}

void PsyX_SPU_SetResample(int kind)
{
	if (kind != PSYX_SPU_RESAMPLE_LINEAR && kind != PSYX_SPU_RESAMPLE_SINC)
		kind = PSYX_SPU_RESAMPLE_CONSOLE;

	Sinc_Init();

	SPU_LOCK();
	s_resample = kind;
	SPU_UNLOCK();
}

int PsyX_SPU_GetResample(void)
{
	return s_resample;
}

const short* PsyX_SPU_GaussTable(void)
{
	return s_gauss;
}

void PsyX_SPU_Mix(short* out, int frames)
{
	SPU_LOCK();
	SPU_AudioCallback(NULL, (Uint8*)out, frames * 4);
	SPU_UNLOCK();
}

void PsyX_SPU_SetTap(PsyX_SPUTap tap, void* user)
{
	SPU_LOCK();
	s_tap = tap;
	s_tapUser = user;
	SPU_UNLOCK();
}

//--------------------------------------------------------------------------------
// libspu's backend (PsyX_SPUAL.h)

extern "C" {

int PsyX_SPUAL_InitSound()
{
	Sinc_Init();

	SPU_LOCK();
	memset(s_voices, 0, sizeof(s_voices));
	s_mute = 0;
	SPU_UNLOCK();

	if (!s_audioInit)
	{
		SDL_AudioSpec want, have;

		s_audioInit = 1;

		// virtual time: no device, the vblanks pull the samples (PsyX_SPU_Advance)
		if (g_virtualTime)
			return 1;

		if (SDL_InitSubSystem(SDL_INIT_AUDIO) != 0)
		{
			eprinterr("SPU: no audio: %s\n", SDL_GetError());
			return 0;
		}

		SDL_zero(want);
		want.freq = SPU_RATE;
		want.format = AUDIO_S16SYS;
		want.channels = 2;
		want.samples = 1024;
		want.callback = SPU_AudioCallback;

		// no changes allowed: SDL converts to the device's format
		s_device = SDL_OpenAudioDevice(NULL, 0, &want, &have, 0);

		if (!s_device)
		{
			eprinterr("SPU: no audio device: %s\n", SDL_GetError());
			return 0;
		}

		SDL_PauseAudioDevice(s_device, 0);
	}

	return 1;
}

// The device stays open for the next SpuInit; the voices stop.
void PsyX_SPUAL_ShutdownSound()
{
	SPU_LOCK();

	for (int i = 0; i < SPU_VOICES; i++)
	{
		s_voices[i].phase = ENV_OFF;
		s_voices[i].env = 0;
		s_voices[i].keyOn = 0;
	}

	SPU_UNLOCK();
}

int PsyX_SPUAL_Alloc(int size)
{
	int addr = s_spuMallocVal;

	if (size < 0 || s_spuMallocVal + size > SPU_MEMSIZE)
		return -1;

	s_spuMallocVal += size;
	return addr;
}

int PsyX_SPUAL_InitAlloc(int num, char* top)
{
	s_spuMallocVal = 0;
	return 0;
}

void PsyX_SPUAL_Free(u_int addr)
{
	s_spuMallocVal = 0;
}

u_int PsyX_SPUAL_SetTransferStartAddr(u_int addr)
{
	if (addr < 0x1010 || addr >= SPU_MEMSIZE)
		return 0;

	s_spuTransfer = addr;
	return 1;
}

u_int PsyX_SPUAL_Write(u_char* addr, u_int size)
{
	if (s_spuTransfer + size > SPU_MEMSIZE)
		size = SPU_MEMSIZE - s_spuTransfer;

	SPU_LOCK();
	memcpy(s_spuMemory + s_spuTransfer, addr, size);
	SPU_UNLOCK();

	return size;
}

u_int PsyX_SPUAL_Read(u_char* addr, u_int size)
{
	if (s_spuTransfer + size > SPU_MEMSIZE)
		size = SPU_MEMSIZE - s_spuTransfer;

	memcpy(addr, s_spuMemory + s_spuTransfer, size);
	return size;
}

void PsyX_SPUAL_GetVoiceVolume(int vNum, short* volL, short* volR)
{
	if (volL)
		*volL = s_voices[vNum % SPU_VOICES].volL;

	if (volR)
		*volR = s_voices[vNum % SPU_VOICES].volR;
}

void PsyX_SPUAL_GetVoicePitch(int vNum, u_short* pitch)
{
	*pitch = s_voices[vNum % SPU_VOICES].pitch;
}

void PsyX_SPUAL_SetVoiceAttr(SpuVoiceAttr* attr)
{
	const u_int mask = attr->mask ? attr->mask : 0xFFFFFFFF;	// the SDK's: no mask sets all

	SPU_LOCK();

	for (int i = 0; i < SPU_VOICES; i++)
	{
		SPUVoice* v = &s_voices[i];

		if (!(attr->voice & SPU_VOICECH(i)))
			continue;

		// volumes are 14 bits and a sign; the modes (sweeps) are not done
		if (mask & SPU_VOICE_VOLL)
			v->volL = attr->volume.left;
		if (mask & SPU_VOICE_VOLR)
			v->volR = attr->volume.right;

		if (mask & SPU_VOICE_SAMPLE_NOTE)
			v->sampleNote = attr->sample_note;

		if (mask & SPU_VOICE_PITCH)
			v->pitch = attr->pitch;

		if (mask & SPU_VOICE_NOTE)
		{
			v->note = attr->note;
			v->pitch = NoteToPitch(v->note, v->sampleNote);
		}

		if (mask & SPU_VOICE_WDSA)
			v->startAddr = attr->addr & ~7u;
		if (mask & SPU_VOICE_LSAX)
			v->loopAddr = attr->loop_addr & ~7u;

		// the envelope's two registers, whole or by their fields
		if (mask & SPU_VOICE_ADSR_ADSR1)
			v->adsr1 = attr->adsr1;
		if (mask & SPU_VOICE_ADSR_ADSR2)
			v->adsr2 = attr->adsr2;

		if (mask & SPU_VOICE_ADSR_AR)
			v->adsr1 = (v->adsr1 & ~0x7F00) | ((attr->ar & 0x7F) << 8);
		if (mask & SPU_VOICE_ADSR_AMODE)
			v->adsr1 = (v->adsr1 & ~0x8000) | (attr->a_mode == SPU_VOICE_EXPIncN ? 0x8000 : 0);
		if (mask & SPU_VOICE_ADSR_DR)
			v->adsr1 = (v->adsr1 & ~0x00F0) | ((attr->dr & 15) << 4);
		if (mask & SPU_VOICE_ADSR_SL)
			v->adsr1 = (v->adsr1 & ~0x000F) | (attr->sl & 15);
		if (mask & SPU_VOICE_ADSR_SR)
			v->adsr2 = (v->adsr2 & ~0x1FC0) | ((attr->sr & 0x7F) << 6);
		if (mask & SPU_VOICE_ADSR_SMODE)
		{
			int bits = 0;

			switch (attr->s_mode)
			{
			case SPU_VOICE_LINEARDecN:	bits = 0x4000; break;
			case SPU_VOICE_EXPIncN:		bits = 0x8000; break;
			case SPU_VOICE_EXPDec:		bits = 0xC000; break;
			}

			v->adsr2 = (v->adsr2 & ~0xE000) | bits;
		}
		if (mask & SPU_VOICE_ADSR_RR)
			v->adsr2 = (v->adsr2 & ~0x001F) | (attr->rr & 31);
		if (mask & SPU_VOICE_ADSR_RMODE)
			v->adsr2 = (v->adsr2 & ~0x0020) | (attr->r_mode == SPU_VOICE_EXPDec ? 0x20 : 0);
	}

	SPU_UNLOCK();
}

void PsyX_SPUAL_SetKey(int on_off, u_int voice_bit)
{
	SPU_LOCK();

	for (int i = 0; i < SPU_VOICES; i++)
	{
		if (!(voice_bit & SPU_VOICECH(i)))
			continue;

		if (on_off)
			Voice_KeyOn(&s_voices[i]);
		else
			Voice_KeyOff(&s_voices[i]);
	}

	SPU_UNLOCK();
}

// as libspu's: its own record of the key, and whether the envelope is above zero
static int Voice_KeyStatus(const SPUVoice* v)
{
	const int sounding = v->phase != ENV_OFF && v->env > 0;

	if (v->keyOn)
		return sounding ? SPU_ON : SPU_ON_ENV_OFF;

	return sounding ? SPU_OFF_ENV_ON : SPU_OFF;
}

int PsyX_SPUAL_GetKeyStatus(u_int voice_bit)
{
	for (int i = 0; i < SPU_VOICES; i++)
	{
		if (voice_bit & SPU_VOICECH(i))
			return Voice_KeyStatus(&s_voices[i]);
	}

	return -1;
}

void PsyX_SPUAL_GetAllKeysStatus(char* status)
{
	SPU_LOCK();

	for (int i = 0; i < SPU_VOICES; i++)
		status[i] = Voice_KeyStatus(&s_voices[i]);

	SPU_UNLOCK();
}

int PsyX_SPUAL_SetMute(int on_off)
{
	int old = s_mute;
	s_mute = on_off;
	return old;
}

int PsyX_SPUAL_SetReverb(int on_off)
{
	int old = s_reverb;
	s_reverb = on_off;
	return old;
}

int PsyX_SPUAL_GetReverbState()
{
	return s_reverb;
}

u_int PsyX_SPUAL_SetReverbVoice(int on_off, u_int voice_bit)
{
	if (on_off)
		s_reverbVoices |= voice_bit;
	else
		s_reverbVoices &= ~voice_bit;

	return s_reverbVoices;
}

u_int PsyX_SPUAL_GetReverbVoice()
{
	return s_reverbVoices;
}

void PsyX_SPUAL_SetCommonAttr(SpuCommonAttr* attr)
{
	const u_int mask = attr->mask ? attr->mask : 0xFFFFFFFF;

	SPU_LOCK();

	if (mask & SPU_COMMON_MVOLL)
		s_mvolL = attr->mvol.left;
	if (mask & SPU_COMMON_MVOLR)
		s_mvolR = attr->mvol.right;
	if (mask & SPU_COMMON_CDVOLL)
		s_cdVolL = attr->cd.volume.left;
	if (mask & SPU_COMMON_CDVOLR)
		s_cdVolR = attr->cd.volume.right;
	if (mask & SPU_COMMON_CDMIX)
		s_cdMix = attr->cd.mix != SPU_OFF;

	SPU_UNLOCK();
}

void PsyX_SPUAL_GetCommonAttr(SpuCommonAttr* attr)
{
	memset(attr, 0, sizeof(*attr));
	attr->mvol.left = attr->mvolx.left = s_mvolL;
	attr->mvol.right = attr->mvolx.right = s_mvolR;
	attr->cd.volume.left = s_cdVolL;
	attr->cd.volume.right = s_cdVolR;
	attr->cd.mix = s_cdMix;
}

} // extern "C"

#endif // PSYX_SPU_SDL
