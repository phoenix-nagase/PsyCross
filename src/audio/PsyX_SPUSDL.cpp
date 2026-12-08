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
// Not here: reverb, noise, pitch modulation, volume sweeps, the SPU's interrupt, and
// the console's 4-point Gaussian interpolation (linear here).

#ifdef PSYX_SPU_SDL

#include "../PsyX_main.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "PsyX_SPUAL.h"
#include "PsyX/PsyX_audio.h"
#include "psx/libcd.h"

#define SPU_MEMSIZE			(512 * 1024)
#define SPU_VOICES			24
#define SPU_RATE			44100
#define SPU_ENV_MAX			0x7FFF

#define CD_QUEUE_FRAMES		(SPU_RATE * 2)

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
	int		blockFlags;		// of the block being played
	short	block[28];
	int		blockPos;		// the next sample of `block`
	int		prev[2];		// the decoder's two samples before
	int		s0, s1;			// the two samples the output is between
	u_int	frac;			// position between them, in 1/4096
} SPUVoice;

static u_char		s_spuMemory[SPU_MEMSIZE];
static u_int		s_spuTransfer;
static int			s_spuMallocVal;

static SPUVoice		s_voices[SPU_VOICES];
static int			s_mute;
static int			s_reverb;
static u_int		s_reverbVoices;

static short		s_mvolL = 0x3FFF, s_mvolR = 0x3FFF;
static short		s_cdVolL = 0x7FFF, s_cdVolR = 0x7FFF;
static int			s_cdMix = 1;

// the CD input: a ring of stereo frames at SPU_RATE
static short		s_cdQueue[CD_QUEUE_FRAMES * 2];
static int			s_cdRead, s_cdCount;
static int			s_cdLast[2];	// the last frame written, for the resampler
static u_int		s_cdFrac;		// the resampler's position after it, in 1/65536 of an input frame
static int			s_cdRate;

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

// decodes the block at the voice's address and moves the address on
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
			// an end without a loop: the voice is silent at once, still keyed on
			v->phase = ENV_OFF;
			v->env = 0;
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

static inline int Voice_NextSample(SPUVoice* v)
{
	if (v->blockPos >= 28)
		Voice_DecodeBlock(v);

	return v->block[v->blockPos++];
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
	v->s0 = v->s1 = 0;
	v->frac = 0x1000;		// the first output sample takes the first decoded one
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

			v->frac += v->pitch > 0x3FFF ? 0x3FFF : v->pitch;

			while (v->frac >= 0x1000)
			{
				v->frac -= 0x1000;
				v->s0 = v->s1;
				v->s1 = Voice_NextSample(v);
			}

			if (v->phase == ENV_OFF)	// its sample ended
				continue;

			Voice_Envelope(v);

			s = v->s0 + (((v->s1 - v->s0) * (int)v->frac) >> 12);
			s = (s * v->env) >> 15;

			left += (s * v->volL) >> 14;
			right += (s * v->volR) >> 14;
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

int PsyX_SPU_CDAudioWrite(const short* samples, int frames, int rate, int stereo)
{
	int taken = 0;

	if (rate <= 0)
		return 0;

	SPU_LOCK();

	if (rate != s_cdRate)
	{
		s_cdRate = rate;
		s_cdFrac = 0;
	}

	// linear, between the frame before and each new one: s_cdFrac is how far past the
	// frame before the next output frame is
	const u_int step = (u_int)(((Uint64)rate << 16) / SPU_RATE);

	for (; taken < frames; taken++)
	{
		const int l = stereo ? samples[taken * 2] : samples[taken];
		const int r = stereo ? samples[taken * 2 + 1] : l;

		if (s_cdCount >= CD_QUEUE_FRAMES - 4)
			break;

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
	s_cdLast[0] = s_cdLast[1] = 0;
	s_cdFrac = 0;
	SPU_UNLOCK();
}

//--------------------------------------------------------------------------------
// libspu's backend (PsyX_SPUAL.h)

extern "C" {

int PsyX_SPUAL_InitSound()
{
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
