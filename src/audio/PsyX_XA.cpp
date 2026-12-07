// CD-ROM XA ADPCM: the sound of a disc's audio sectors, which the console's drive
// decodes itself. A sector holds 18 sound groups of 128 bytes: 16 header bytes (the
// shift and filter of each of 8 sound units, the first four repeated) and 28 words
// of 8 nibbles, one of each unit (4 bits a sample; with 8 bits a sample, 4 units of
// bytes). Stereo keeps left in the even units and right in the odd ones.

#include <string.h>

#include "PsyX/PsyX_audio.h"

// the filters' two coefficients, in 1/64
static const int s_xaFilter[4][2] = { { 0, 0 }, { 60, 0 }, { 115, -52 }, { 98, -55 } };

void PsyX_XA_Reset(PsyX_XAState* state)
{
	memset(state, 0, sizeof(*state));
}

static inline short XA_Sample(int value, int shift, int filter, int* prev)
{
	// value is the sample in the top of 16 bits
	int s = (short)value >> shift;

	s += (prev[0] * s_xaFilter[filter][0] + prev[1] * s_xaFilter[filter][1] + 32) >> 6;

	if (s > 32767)
		s = 32767;
	else if (s < -32768)
		s = -32768;

	prev[1] = prev[0];
	prev[0] = s;

	return (short)s;
}

int PsyX_XA_DecodeSector(const unsigned char* sector, PsyX_XAState* state, short* out, int* rate, int* stereo)
{
	const unsigned char submode = sector[2];
	const unsigned char coding = sector[3];
	const int isStereo = (coding & 3) == 1;
	const int is8bit = ((coding >> 4) & 3) == 1;
	const int units = is8bit ? 4 : 8;
	const unsigned char* group = sector + 8;
	int frames = 0;

	if (!(submode & PSYX_XA_SUBMODE_AUDIO))
		return 0;

	if (rate)
		*rate = ((coding >> 2) & 3) == 1 ? 18900 : 37800;

	if (stereo)
		*stereo = isStereo;

	for (int g = 0; g < 18; g++, group += 128)
	{
		for (int u = 0; u < units; u++)
		{
			const int head = group[4 + u];
			int shift = head & 15;
			const int filter = (head >> 4) & 3;
			const int ch = isStereo ? (u & 1) : 0;
			int* prev = state->prev[ch];
			// where this unit's samples go: a stereo pair of units fills the same frames
			short* dst = out + (isStereo ? (frames + (u >> 1) * 28) * 2 + ch : frames + u * 28);

			if (shift > (is8bit ? 8 : 12))
				shift = 9;

			for (int i = 0; i < 28; i++)
			{
				int value;

				if (is8bit)
					value = group[16 + i * 4 + u] << 8;
				else
					value = ((group[16 + i * 4 + (u >> 1)] >> ((u & 1) * 4)) & 15) << 12;

				dst[isStereo ? i * 2 : i] = XA_Sample(value, shift, filter, prev);
			}
		}

		frames += isStereo ? (units / 2) * 28 : units * 28;
	}

	return frames;
}
