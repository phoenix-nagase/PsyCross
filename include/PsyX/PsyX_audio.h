#ifndef PSYX_AUDIO_H
#define PSYX_AUDIO_H

// What the SDK has no call for: the sound of the disc. On the console the CD drive
// decodes XA ADPCM sectors and CD audio itself and feeds the SPU's CD input; a game
// that reads its streams from the image (PsyX_CD_ReadRawSectors) decodes them with
// PsyX_XA_DecodeSector and queues the samples on that input here. The SPU mixes them
// with CdMix's and SpuSetCommonAttr's CD volumes, as the console does.
//
// The CD input is there with the SPU on SDL's audio (PSYX_SPU_SDL, audio/PsyX_SPUSDL.cpp).

#if defined(_LANGUAGE_C_PLUS_PLUS)||defined(__cplusplus)||defined(c_plusplus)
extern "C" {
#endif

#define PSYX_XA_SECTOR_SIZE			2336	// a Mode 2 sector from its sub-header on
#define PSYX_XA_MAX_SAMPLES			4032	// samples a sector decodes to at most (2016 stereo frames)

// submode bits of a sector's sub-header (its third byte)
#define PSYX_XA_SUBMODE_EOR			0x01
#define PSYX_XA_SUBMODE_VIDEO		0x02
#define PSYX_XA_SUBMODE_AUDIO		0x04
#define PSYX_XA_SUBMODE_DATA		0x08
#define PSYX_XA_SUBMODE_TRIGGER		0x10
#define PSYX_XA_SUBMODE_FORM2		0x20
#define PSYX_XA_SUBMODE_REALTIME	0x40
#define PSYX_XA_SUBMODE_EOF			0x80

// The decoder's memory of one stream: the two samples before, of each side.
// Zero it (PsyX_XA_Reset) where a stream starts.
typedef struct
{
	int prev[2][2];
} PsyX_XAState;

extern void PsyX_XA_Reset(PsyX_XAState* state);

/* Decodes the XA ADPCM audio sector `sector` (PSYX_XA_SECTOR_SIZE bytes, from its
   sub-header on) into `out` (room for PSYX_XA_MAX_SAMPLES): 16-bit samples, left and
   right in turn when the sector is stereo. Returns the frames decoded (0 when the
   sector is not audio) and gives the sector's sample rate (37800 or 18900) and
   whether it is stereo. */
extern int PsyX_XA_DecodeSector(const unsigned char* sector, PsyX_XAState* state, short* out, int* rate, int* stereo);

/* Queues `frames` frames of 16-bit sound at `rate` Hz on the SPU's CD input, to play
   after what is queued: left and right in turn if `stereo`, else one sample a frame.
   Returns the frames taken, fewer when the queue (two seconds) is full. */
extern int PsyX_SPU_CDAudioWrite(const short* samples, int frames, int rate, int stereo);

/* The sound queued on the CD input and not played yet, in milliseconds. */
extern int PsyX_SPU_CDAudioQueued(void);

/* Virtual time: mixes frames samples, as the device would take them, and drops them */
extern void PsyX_SPU_Advance(int frames);

/* Drops what is queued on the CD input. */
extern void PsyX_SPU_CDAudioClear(void);

/* The level of what the SPU has put out since the last call: the peak (0 to 32767)
   and the mean square root of its voices' mix and of its CD input (after their
   volumes, before the master volume), and the frames put out. For a test to tell
   that sound plays without hearing it. */
typedef struct
{
	int frames;
	int voicePeak, voiceRms;
	int cdPeak, cdRms;
	int voicesOn;		// voices sounding at the end
} PsyX_SPUStats;

extern void PsyX_SPU_GetStats(PsyX_SPUStats* stats);

#if defined(_LANGUAGE_C_PLUS_PLUS)||defined(__cplusplus)||defined(c_plusplus)
}
#endif

#endif // PSYX_AUDIO_H
