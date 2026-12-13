#include "psx/libcd.h"

#include "psx/libetc.h"

#include "../PsyX_main.h"
#include "../iso9660.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <ctype.h>
#include <stddef.h>

#ifdef USE_CHD
#include <libchdr/chd.h>

#define CHD_CD_FRAME_SIZE		(2352 + 96)	// a frame of a CD in a CHD image: the sector, then its subchannel
#define CHD_CD_TRACK_PADDING	4			// a track starts on a multiple of this many frames
#endif

#ifdef _WIN32
#include <direct.h>
#elif defined (__unix__)
#include <sys/stat.h>
#define _mkdir(str)				mkdir(str, S_IRWXU | S_IRWXG | S_IROTH | S_IXOTH)
#endif

#if defined(__ANDROID__)///@FIXME Android include order is messed up, includes SPEC_PSXPC_N MALLOC.H rather than NDK version!
#define malloc SDL_malloc
#define free SDL_free
#endif

//-------------------------------------------------------
// Virtual stdio.h implementation

typedef struct _VFILE
{
	FILE*		fp;
	u_char*		basePtr;
	u_char*		curPtr;
	size_t		size;
} VFILE;

size_t vfread(void* _Buffer, size_t _ElementSize, size_t _ElementCount, VFILE* _Stream)
{
	if (_Stream->fp)
		return fread(_Buffer, _ElementSize, _ElementCount, _Stream->fp);

	size_t num_to_read = _ElementSize * _ElementCount;

	if ((_Stream->curPtr + num_to_read) - _Stream->basePtr > _Stream->size)
	{
		// subtract difference
		num_to_read -= ((_Stream->curPtr + num_to_read) - (_Stream->basePtr + _Stream->size));
	}

	memcpy(_Buffer, _Stream->curPtr, num_to_read);

	// don't forget to advance
	_Stream->curPtr += num_to_read;

	return _ElementCount;
}

int vfseek(VFILE* _Stream, int  _Offset, int   _Origin)
{
	if (_Stream->fp)
		return fseek(_Stream->fp, _Offset, _Origin);

	if (_Origin == SEEK_SET)
		_Stream->curPtr = _Stream->basePtr + _Offset;
	else if (_Origin == SEEK_CUR)
		_Stream->curPtr += _Offset;
	else if (_Origin == SEEK_END)
		_Stream->curPtr = _Stream->basePtr + _Stream->size + _Offset;

	return 0;
}

int vftell(VFILE* _Stream)
{
	if (_Stream->fp)
		return ftell(_Stream->fp);

	return _Stream->curPtr - _Stream->basePtr;
}

//-------------------------------------------------------

enum ReadMode
{
	RM_DATA,
	RM_XA_AUDIO
};

enum ReadMode readMode = RM_DATA;

int CD_Debug = 0;
VFILE g_imageFile = { NULL };

typedef struct commandQueue
{
	u_int mode;
	u_char* p;
	u_int processed;
	u_int count;
	int sector;		// the next sector to read
}commandQueue_s, *commandQueue_p;


#define COMMAND_QUEUE_SIZE 128

struct commandQueue g_cdComQueue[COMMAND_QUEUE_SIZE];
int g_cdComQueueIndex = 0;
int g_cdComQueueCount = 0;

int g_cdCurrentSector = 0;
int g_cdSectorSize = 0;						// bytes a sector in the image: 2352 (raw) or 2048; 0 finds it from the image
int g_cdCurrentTrack = 1;					// default
int g_cdNumFrames = 0;
int g_CD_com = 0;
int g_cdHeadSector = 0;						// where CdlSetloc put the head: the sector the next read starts at

int g_cdReadDoneFlag = 1;

char g_cdImageBinaryFileName[2048] = { 0 };
char g_cdCueFileName[2048] = { 0 };
int g_UseCDImage = 0;

#ifdef USE_CHD
// A CHD image (MAME's compressed disc format, read with libchdr): the disc's frames
// in hunks, a frame being a sector's 2352 bytes (the data alone in a cooked track's)
// and 96 of subchannel, whether the image has them or not. Each track starts on a
// whole number of CHD_CD_TRACK_PADDING frames.
chd_file* g_cdChd = NULL;
static FILE* g_cdChdFile = NULL;	// the CHD image's file, where the host's opener opened it (libchdr leaves it open)
u_char* g_cdChdHunk = NULL;					// the hunk read last
int g_cdChdHunkNum = -1;
int g_cdChdFramesPerHunk = 0;
int g_cdChdFirstFrame = 0;					// the frame of the data track's first sector
#endif

int PsyX_IsCDImageInit()
{
#ifdef USE_CHD
	if (g_cdChd)
		return 1;
#endif
	return g_imageFile.fp != NULL || g_imageFile.basePtr != NULL;
}

#ifndef __EMSCRIPTEN__
// the image is read from the game's thread, the CD spooler's and the interrupts'
SDL_mutex* g_cdImageMutex = NULL;
#define CD_LOCK_IMAGE()		SDL_LockMutex(g_cdImageMutex)
#define CD_UNLOCK_IMAGE()	SDL_UnlockMutex(g_cdImageMutex)
#else
#define CD_LOCK_IMAGE()
#define CD_UNLOCK_IMAGE()
#endif

#ifdef USE_CHD
// copies the image's bytes of sector `lba` from its hunk, read if it is not the last one
static int CD_ReadChdSector(int lba, u_char* buf)
{
	int frame = g_cdChdFirstFrame + lba;
	int hunk = frame / g_cdChdFramesPerHunk;

	if (hunk != g_cdChdHunkNum)
	{
		if (chd_read(g_cdChd, hunk, g_cdChdHunk) != CHDERR_NONE)
		{
			g_cdChdHunkNum = -1;
			return 0;
		}

		g_cdChdHunkNum = hunk;
	}

	memcpy(buf, g_cdChdHunk + (frame % g_cdChdFramesPerHunk) * CHD_CD_FRAME_SIZE, g_cdSectorSize);
	return 1;
}
#endif

// Reads the image's g_cdSectorSize bytes of sector `lba` into buf.
static int CD_ReadImageSector(int lba, u_char* buf)
{
#ifdef USE_CHD
	if (g_cdChd)
		return CD_ReadChdSector(lba, buf);
#endif

	vfseek(&g_imageFile, lba * g_cdSectorSize, SEEK_SET);
	return vfread(buf, g_cdSectorSize, 1, &g_imageFile) == 1;
}

// Reads sector `lba` of the image as a raw 2352-byte Mode 2 sector. An image of
// 2048-byte sectors (.iso) keeps only the data: the sync, header and sub-header of
// a Form 1 data sector are made up around it, so that every reader sees one layout.
// A raw Mode 1 sector's data is moved to where Mode 2 has it. Returns 0 past the
// end of the image, or where it cannot be read.
static int CD_ReadSector(int lba, Sector* sector)
{
	int ok;

	if (lba < 0 || lba >= g_cdNumFrames)
		return 0;

	CD_LOCK_IMAGE();

	if (g_cdSectorSize == CD_SECTOR_SIZE)
	{
		CdlLOC loc;

		memset(sector, 0, sizeof(Sector));
		ok = CD_ReadImageSector(lba, sector->data);

		memset(sector->sync + 1, 0xFF, 10);
		CdIntToPos(lba, &loc);
		sector->addr[0] = loc.minute;
		sector->addr[1] = loc.second;
		sector->addr[2] = loc.sector;
		sector->mode = 2;
		sector->subHead[2] = sector->subHead[6] = 0x08;	// data, Form 1
	}
	else
	{
		ok = CD_ReadImageSector(lba, (u_char*)sector);

		if (sector->mode == 1)
		{
			memmove(sector->data, sector->subHead, CD_SECTOR_SIZE);
			memset(sector->subHead, 0, sizeof(sector->subHead));
			sector->subHead[2] = sector->subHead[6] = 0x08;
		}
	}

	CD_UNLOCK_IMAGE();

	return ok;
}

int PsyX_CD_ReadSectors(int lba, int count, void* buf)
{
	Sector sector;
	u_char* p = (u_char*)buf;
	int i;

	if (!PsyX_IsCDImageInit())
		return 0;

	for (i = 0; i < count; i++)
	{
		if (!CD_ReadSector(lba + i, &sector))
			break;

		memcpy(p, sector.data, sizeof(sector.data));
		p += sizeof(sector.data);
	}

	return i;
}

// a name ending in .cue (any case)
int PsyX_CD_ReadRawSectors(int lba, int count, void* buf)
{
	Sector sector;
	u_char* p = (u_char*)buf;
	int i;

	if (!PsyX_IsCDImageInit())
		return 0;

	for (i = 0; i < count; i++)
	{
		if (!CD_ReadSector(lba + i, &sector))
			break;

		// the sub-header, the data and what follows it: 2336 bytes
		memcpy(p, sector.subHead, 2336);
		p += 2336;
	}

	return i;
}

static int IsCueSheetName(const char* name)
{
	size_t len = strlen(name);

	return len >= 4 && name[len - 4] == '.' &&
		tolower((u_char)name[len - 3]) == 'c' &&
		tolower((u_char)name[len - 2]) == 'u' &&
		tolower((u_char)name[len - 1]) == 'e';
}

// a name ending in .chd (any case)
static int IsChdName(const char* name)
{
	size_t len = strlen(name);

	return len >= 4 && name[len - 4] == '.' &&
		tolower((u_char)name[len - 3]) == 'c' &&
		tolower((u_char)name[len - 2]) == 'h' &&
		tolower((u_char)name[len - 1]) == 'd';
}

// closes the image opened before, so that CdInit opens the one named next
static void CloseImage()
{
	CD_LOCK_IMAGE();

	if (g_imageFile.fp)
		fclose(g_imageFile.fp);

#ifdef USE_CHD
	if (g_cdChd)
		chd_close(g_cdChd);
	if (g_cdChdFile)
		fclose(g_cdChdFile);
	g_cdChdFile = NULL;

	free(g_cdChdHunk);
	g_cdChd = NULL;
	g_cdChdHunk = NULL;
	g_cdChdHunkNum = -1;
#endif

	g_imageFile.fp = NULL;
	g_imageFile.basePtr = g_imageFile.curPtr = NULL;
	g_imageFile.size = 0;
	g_cdNumFrames = 0;
	g_cdSectorSize = 0;

	CD_UNLOCK_IMAGE();
}

static void* (*g_cdOpener)(const char* name);

void PsyX_CDFS_SetOpener(void* (*opener)(const char* name))
{
	g_cdOpener = opener;
}

static FILE* CD_OpenFile(const char* name)
{
	return g_cdOpener ? (FILE*)g_cdOpener(name) : fopen(name, "rb");
}

void PsyX_CDFS_Init(const char* imageFileName, int track /*= 0*/, int sectorSize /*= 0*/)
{
	CloseImage();

	g_UseCDImage = 1;

	// a cue sheet names the image, read by CdInit
	if (IsCueSheetName(imageFileName))
	{
		strncpy(g_cdCueFileName, imageFileName, sizeof(g_cdCueFileName) - 1);
		g_cdImageBinaryFileName[0] = 0;
	}
	else
	{
		strncpy(g_cdImageBinaryFileName, imageFileName, sizeof(g_cdImageBinaryFileName) - 1);
		g_cdCueFileName[0] = 0;
	}

	if (track > 0)
		g_cdCurrentTrack = track;
	
	if (sectorSize > 0)
		g_cdSectorSize = sectorSize;
}

void PsyX_CDFS_Init_Mem(const u_int* data, int size, int track /*= 0*/, int sectorSize /*= 0*/)
{
	CloseImage();

	g_UseCDImage = 1;

	strcpy(g_cdImageBinaryFileName, "_MEMORY");
	g_cdCueFileName[0] = 0;

	g_imageFile.fp = NULL;
	g_imageFile.basePtr = g_imageFile.curPtr = (u_char*)data;
	g_imageFile.size = size;

	if (track > 0)
		g_cdCurrentTrack = track;

	if (sectorSize > 0)
		g_cdSectorSize = sectorSize;
}

//----------------------------------------------------------

typedef void(*CdlDataCB)(void);

CdlDataCB _eCdDataCallback(CdlDataCB cb);
CdlCB _eCdReadyCallback(CdlCB cb);

void _eCdControlF_ReadS(int sector);
void _eCdControlF_Pause();

static void CD_ResetDrive();

//----------------------------------------------------------

int PsyX_CD_CheckImageAvailable()
{
	if (g_UseCDImage)
	{
		if (!PsyX_IsCDImageInit())
			eprintwarn("WARNING - CD subsystem is not initialized yet!\n");
		else
			return 1;
	}

	return 0;
}

// The directory record (TOC) whose name is the `len` characters at `name`, in the
// directory at sector `dirSector` of `dirSize` bytes. Copies it to `found`.
static int CD_FindInDirectory(int dirSector, int dirSize, const char* name, int len, TOC* found)
{
	Sector sector;
	int s, ofs;

	for (s = 0; s * CD_SECTOR_SIZE < dirSize; s++)
	{
		if (!CD_ReadSector(dirSector + s, &sector))
			return 0;

		// records do not cross sectors: a zero length ends the sector's
		for (ofs = 0; ofs + (int)sizeof(TOC) <= CD_SECTOR_SIZE; )
		{
			TOC* toc = (TOC*)&sector.data[ofs];

			if (toc->tocEntryLength == 0)
				break;

			// the name is not terminated: compare its length too
			if (toc->nameLength == len && ofs + (int)sizeof(TOC) + len <= CD_SECTOR_SIZE &&
				!memcmp(&sector.data[ofs + sizeof(TOC)], name, len))
			{
				*found = *toc;
				return 1;
			}

			ofs += toc->tocEntryLength;
		}
	}

	return 0;
}

CdlFILE* CdSearchFile(CdlFILE* fp, char* name)
{
	Sector sector;
	TOC toc;
	int dirSector, dirSize, len;

	memset(fp, 0, sizeof(CdlFILE));

	if (!PsyX_CD_CheckImageAvailable())
		return NULL;

	if (!g_cdReadDoneFlag)
	{
		// deny request
		eprintwarn("CdSearchFile called while in 'CdlReadS'\n");
		return NULL;
	}

#ifdef _DEBUG
	eprintf("CdSearchFile: %s\n", name);
#endif

	// the root directory's record is in the primary volume descriptor (sector 16)
	if (!CD_ReadSector(16, &sector))
		return NULL;

	toc = *(TOC*)&sector.data[156];
	dirSector = toc.sectorPosition[0];
	dirSize = toc.fileSize[0];

	if (name[0] == '\\')
		name++;

	for (;;)
	{
		// the next part of the path
		for (len = 0; name[len] && name[len] != '\\'; len++)
			;

		if (!CD_FindInDirectory(dirSector, dirSize, name, len, &toc))
			return NULL;

		if (name[len] == 0)
			break;

		if (!(toc.flags & 2))	// not a directory
			return NULL;

		dirSector = toc.sectorPosition[0];
		dirSize = toc.fileSize[0];
		name += len + 1;
	}

	memcpy(fp->name, name, len < (int)sizeof(fp->name) ? len : sizeof(fp->name) - 1);
	fp->size = toc.fileSize[0];
	CdIntToPos(toc.sectorPosition[0], &fp->pos);

#if _DEBUG
	eprintf("Found\n");
#endif
	return fp;
}

int CdReadFile(char* file, u_long* addr, int nbyte)
{
	CdlFILE fp;

	if (CdSearchFile(&fp, file) != NULL)
	{
		int nSectors;
		nSectors = (fp.size / (SECTOR_SIZE * 4)) + 1;
		
		CdControlB(CdlSetloc, (u_char*)&fp.pos, NULL);
		CdRead(nSectors, (u_long*)addr, 0);

		if (nbyte == 0)
			nbyte = fp.size;

		return nbyte;
	}

	return -1;
}

CdlLOC* CdIntToPos(int i, CdlLOC* p)
{
	i += 150;
	p->sector = ENCODE_BCD(i % 75);
	int rem = i / 75;
	p->second = ENCODE_BCD(rem % 60);
	p->minute = ENCODE_BCD(rem / 60);
	return p;
}

int CdPosToInt(CdlLOC* p)
{
	return (75 * (60 * DECODE_BCD(p->minute) + DECODE_BCD(p->second))) + DECODE_BCD(p->sector) - 150;
}

int CdRead(int sectors, u_long* buf, int mode)
{
	int ret;

	ret = 0;

	for (int i = 0; i < COMMAND_QUEUE_SIZE; i++)
	{
		if (g_cdComQueue[i].processed == 1)
		{
			g_cdComQueue[i].mode = mode;	//  CdlMode*
			g_cdComQueue[i].p = (unsigned char*)buf;
			g_cdComQueue[i].processed = 0;
			g_cdComQueue[i].count = sectors;
			g_cdComQueue[i].sector = g_cdHeadSector;

			// from where CdlSetloc put the head, which moves past them
			g_cdHeadSector += sectors;

			ret = 1;
			break;
		}
	}

	if(ret == 0)
		eprinterr("out of command queue\n");

	return ret;
}

int CdReadSync(int mode, u_char* result)
{
	int i;

	for (i = 0; i < COMMAND_QUEUE_SIZE; i++)
	{
		if (g_cdComQueue[i].processed == 0)
		{
			do
			{
				Sector sector;

				if (!CD_ReadSector(g_cdComQueue[i].sector++, &sector))
					memset(&sector, 0, sizeof(sector));		// past the end of the disc

				if (readMode == RM_DATA)
				{
					memcpy(g_cdComQueue[i].p, &sector.data[0], sizeof(sector.data));
					g_cdComQueue[i].p += sizeof(sector.data);
				}
				else if (readMode == RM_XA_AUDIO)
				{
					AudioSector* audio = (AudioSector*)&sector;

					memcpy(g_cdComQueue[i].p, &audio->data[0], sizeof(audio->data));
					g_cdComQueue[i].p += sizeof(audio->data);
				}
				else
				{
					assert(0);
				}
				
				if (--g_cdComQueue[i].count == 0)
					g_cdComQueue[i].processed = 1;

				// in mode 1 it doesn't wait until read is completed
				if (mode == 1)
					break;
				
			} while (g_cdComQueue[i].count > 0);
			
			// returns number of sectors remaining
			// on mode == 0 it's always greater than 0
			return g_cdComQueue[i].count;
		}
	}

	// no read pending (finished, or none issued, e.g. CdReadFile did not find the file):
	// complete, as PsyQ; -1 made "while (CdReadSync(0, result) != 0)" loops spin forever
	return 0;
}

int CdSetDebug(int level)
{
	int lastLevel = CD_Debug;
	CD_Debug = level;
	return lastLevel;
}

#ifdef USE_CHD
// the text of the CHD image's metadata `index` of `tag` (a track's), 0 if it has none
static int ChdTrackMetadata(uint32_t tag, int index, char* meta, int size)
{
	uint32_t len;

	if (chd_get_metadata(g_cdChd, tag, index, meta, size - 1, &len, NULL, NULL) != CHDERR_NONE)
		return 0;

	meta[len < (uint32_t)size - 1 ? len : size - 1] = 0;
	return 1;
}

// Opens a CHD image at its first data track: a raw one (MODE1_RAW, MODE2_RAW) or one
// of 2048-byte sectors (MODE1, MODE2_FORM1). A track's pregap is in the image when its
// type starts with V, and its frames count it.
static int OpenChdImage()
{
	const chd_header* header;
	char meta[256];
	char type[32], subtype[32], pgtype[32], pgsub[32];
	int track, frames, pregap, postgap;
	int frame = 0;
	int i;

	chd_error opened;
	if (g_cdOpener)
	{
		g_cdChdFile = CD_OpenFile(g_cdImageBinaryFileName);
		opened = g_cdChdFile ? chd_open_file(g_cdChdFile, CHD_OPEN_READ, NULL, &g_cdChd) : CHDERR_FILE_NOT_FOUND;
	}
	else
		opened = chd_open(g_cdImageBinaryFileName, CHD_OPEN_READ, NULL, &g_cdChd);

	if (opened != CHDERR_NONE)
	{
		if (g_cdChdFile)
			fclose(g_cdChdFile);
		g_cdChdFile = NULL;
		g_cdChd = NULL;
		eprinterr("CD image '%s' not found or not a CHD image.\n", g_cdImageBinaryFileName);
		return 0;
	}

	header = chd_get_header(g_cdChd);

	if (header->unitbytes != CHD_CD_FRAME_SIZE || header->hunkbytes % CHD_CD_FRAME_SIZE != 0)
	{
		eprinterr("CHD image '%s' is not a CD.\n", g_cdImageBinaryFileName);
		CloseImage();
		return 0;
	}

	g_cdChdFramesPerHunk = header->hunkbytes / CHD_CD_FRAME_SIZE;
	g_cdChdHunk = (u_char*)malloc(header->hunkbytes);
	g_cdChdHunkNum = -1;

	for (i = 0; ; i++)
	{
		pregap = 0;
		pgtype[0] = 0;

		if (ChdTrackMetadata(CDROM_TRACK_METADATA2_TAG, i, meta, sizeof(meta)))
		{
			if (sscanf(meta, "TRACK:%d TYPE:%31s SUBTYPE:%31s FRAMES:%d PREGAP:%d PGTYPE:%31s PGSUB:%31s POSTGAP:%d",
				&track, type, subtype, &frames, &pregap, pgtype, pgsub, &postgap) != 8)
				break;
		}
		else if (ChdTrackMetadata(CDROM_TRACK_METADATA_TAG, i, meta, sizeof(meta)))
		{
			if (sscanf(meta, "TRACK:%d TYPE:%31s SUBTYPE:%31s FRAMES:%d", &track, type, subtype, &frames) != 4)
				break;
		}
		else
			break;

		if (pgtype[0] != 'V')
			pregap = 0;

		if (!strcmp(type, "MODE1_RAW") || !strcmp(type, "MODE2_RAW"))
			g_cdSectorSize = CD_SECTOR_SIZE_MODE2;
		else if (!strcmp(type, "MODE1") || !strcmp(type, "MODE2_FORM1"))
			g_cdSectorSize = CD_SECTOR_SIZE;

		if (g_cdSectorSize)
		{
			g_cdCurrentTrack = track;
			g_cdChdFirstFrame = frame + pregap;
			g_cdNumFrames = frames - pregap;

			if (!g_cdChdHunk || g_cdNumFrames <= 0)
				break;

			eprintinfo("Using '%s' CHD image, track %d (%s), sector size: %d, frames: %d\n", g_cdImageBinaryFileName, track, type, g_cdSectorSize, g_cdNumFrames);
			return 1;
		}

		if (strcmp(type, "AUDIO") != 0)
			break;

		frame += (frames + CHD_CD_TRACK_PADDING - 1) / CHD_CD_TRACK_PADDING * CHD_CD_TRACK_PADDING;
	}

	eprinterr("CHD image '%s' has no data track of 2352 or 2048-byte sectors.\n", g_cdImageBinaryFileName);
	CloseImage();
	return 0;
}
#endif

int OpenBinaryImageFile()
{
	static const u_char sync[12] = { 0x00, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x00 };
	u_char head[12];

	// already open: CdInit is called again (each program of a game calls it)
	if (PsyX_IsCDImageInit() && g_cdNumFrames > 0)
		return 1;

#ifndef __EMSCRIPTEN__
	if (!g_cdImageMutex)
		g_cdImageMutex = SDL_CreateMutex();
#endif

	if (IsChdName(g_cdImageBinaryFileName))
	{
#ifdef USE_CHD
		g_cdSectorSize = 0;
		return OpenChdImage();
#else
		eprinterr("CD image '%s' is a CHD image, which this build does not read (USE_CHD).\n", g_cdImageBinaryFileName);
		return 0;
#endif
	}

	if (!g_imageFile.basePtr)
	{
		// open Binary
		g_imageFile.fp = CD_OpenFile(g_cdImageBinaryFileName);

		if (!g_imageFile.fp)
		{
			eprinterr("CD image '%s' not found.\n", g_cdImageBinaryFileName);
			return 0;
		}
	}

	vfseek(&g_imageFile, 0, SEEK_END);
	unsigned int binFileLength = vftell(&g_imageFile);

	// a raw image's sectors start with the sync pattern; an .iso's with data
	if (g_cdSectorSize == 0)
	{
		vfseek(&g_imageFile, 0, SEEK_SET);

		if (binFileLength >= sizeof(head) && vfread(head, sizeof(head), 1, &g_imageFile) == 1 &&
			!memcmp(head, sync, sizeof(sync)))
			g_cdSectorSize = CD_SECTOR_SIZE_MODE2;
		else
			g_cdSectorSize = CD_SECTOR_SIZE;
	}

	g_cdNumFrames = binFileLength / g_cdSectorSize;

	vfseek(&g_imageFile, 0, SEEK_SET);

	if (g_cdNumFrames == 0)
	{
		eprinterr("CD image '%s' is empty.\n", g_cdImageBinaryFileName);
		return 0;
	}

	eprintinfo("Using '%s' image, sector size: %d, frames: %d\n", g_cdImageBinaryFileName, g_cdSectorSize, g_cdNumFrames);

	return 1;
}

// The next word of a cue sheet line, or a name in quotes, copied to `dest`
// (at most `size` - 1 characters). Returns where the line goes on.
static const char* CueNextWord(const char* str, char* dest, int size)
{
	int n = 0;

	while (*str == ' ' || *str == '\t')
		str++;

	if (*str == '"')
	{
		for (str++; *str && *str != '"' && *str != '\r' && *str != '\n'; str++)
		{
			if (n < size - 1)
				dest[n++] = *str;
		}

		if (*str == '"')
			str++;
	}
	else
	{
		for (; *str && !isspace((u_char)*str); str++)
		{
			if (n < size - 1)
				dest[n++] = *str;
		}
	}

	dest[n] = 0;
	return str;
}

// Reads a cue sheet: the image is the file of its first data track (MODE1/2048,
// MODE1/2352 or MODE2/2352), with that sector size. A file name that is not a full
// path is taken from the sheet's folder.
static int ReadCueSheet(const char* cueFileName)
{
	char fileName[1024] = { 0 };
	char word[1024];
	const char* str;
	int found = 0;

	FILE* cueFp = CD_OpenFile(cueFileName);

	if (cueFp == NULL)
	{
		eprinterr("%s not found.\n", cueFileName);
		return 0;
	}

	fseek(cueFp, 0, SEEK_END);
	long cueSheetFileLength = ftell(cueFp);
	fseek(cueFp, 0, SEEK_SET);

	char* cueSheet = (char*)malloc(cueSheetFileLength + 1);
	cueSheetFileLength = fread(cueSheet, 1, cueSheetFileLength, cueFp);
	cueSheet[cueSheetFileLength] = 0;
	fclose(cueFp);

	for (str = cueSheet; *str && !found; )
	{
		str = CueNextWord(str, word, sizeof(word));

		if (!strcmp(word, "FILE"))
		{
			str = CueNextWord(str, fileName, sizeof(fileName));
		}
		else if (!strcmp(word, "TRACK"))
		{
			int track, mode, size;

			str = CueNextWord(str, word, sizeof(word));
			track = atoi(word);

			str = CueNextWord(str, word, sizeof(word));

			if (sscanf(word, "MODE%d/%d", &mode, &size) == 2 && fileName[0] &&
				(size == CD_SECTOR_SIZE || size == CD_SECTOR_SIZE_MODE2))
			{
				g_cdCurrentTrack = track;
				g_cdSectorSize = size;
				found = 1;

				eprintinfo("CUE: '%s' is Mode %d image\n", fileName, mode);
			}
		}

		// on to the next line
		while (*str && *str != '\n')
			str++;

		if (*str)
			str++;
	}

	free(cueSheet);

	if (!found)
	{
		eprinterr("%s has no data track.\n", cueFileName);
		return 0;
	}

	// the sheet's folder, unless the name is a full path
	g_cdImageBinaryFileName[0] = 0;

	if (fileName[0] != '/' && fileName[0] != '\\' && fileName[1] != ':')
	{
		const char* slash = strrchr(cueFileName, '/');
		const char* backslash = strrchr(cueFileName, '\\');

		if (backslash > slash)
			slash = backslash;

		if (slash)
		{
			int len = slash + 1 - cueFileName;

			if (len >= (int)sizeof(g_cdImageBinaryFileName))
				return 0;

			memcpy(g_cdImageBinaryFileName, cueFileName, len);
			g_cdImageBinaryFileName[len] = 0;
		}
	}

	if (strlen(g_cdImageBinaryFileName) + strlen(fileName) >= sizeof(g_cdImageBinaryFileName))
		return 0;

	strcat(g_cdImageBinaryFileName, fileName);

	return 1;
}

// Opens the image: the one PsyX_CDFS_Init named, or the one its cue sheet names
// (IMAGE.CUE when it was given none).
int ParseCueSheet()
{
	if (g_imageFile.basePtr || strlen(g_cdImageBinaryFileName))
		return OpenBinaryImageFile();

	if (!ReadCueSheet(g_cdCueFileName[0] ? g_cdCueFileName : DISC_CUE_FILENAME))
		return 0;

	return OpenBinaryImageFile();
}

int CdInit(void)
{
	g_cdCurrentSector = 0;

	CD_ResetDrive();

	if(g_UseCDImage)
	{
		//Read the cue sheet and obtain properties from it.
		if (!ParseCueSheet())
			return 0;
	}
	else
	{
		// TODO: explicitly PC FS or CD DRIVE?
	}

	memset(&g_cdComQueue, 0, sizeof(g_cdComQueue));
	for (int i = 0; i < COMMAND_QUEUE_SIZE; i++)
		g_cdComQueue[i].processed = 1;

	return 1;
}

int CdLastCom(void)
{
	return g_CD_com;
}

CdlCB CdReadyCallback(CdlCB func)
{
	return _eCdReadyCallback(func);
}

void* CdDataCallback(void(*func)())
{
	return (void*)_eCdDataCallback(func);
}

int CdDiskReady(int mode)
{
	//PSYX_UNIMPLEMENTED();
	return CdlComplete;
}

void CdFlush(void)
{
	// the SDK's clears the drive's pending interrupts; commands here complete at once
}

// read by the SPU's mixer (audio/PsyX_SPUSDL.cpp): one name whichever language each file is built as
#if defined(__cplusplus)
extern "C" { extern CdlATV g_cdMixVolume; }
#endif

CdlATV g_cdMixVolume = { 0x80, 0x00, 0x80, 0x00 };

int CdMix(CdlATV* vol)
{
	// the SPU's mixer applies it to its CD input
	g_cdMixVolume = *vol;
	return 1;
}

//--------------------------------------------------------------------------------

CdlDataCB g_dataCallback = NULL;
CdlCB g_readyCallback = NULL;

//char g_cdSectorData[SECTOR_SIZE * 4] = { 0 };

Sector g_cdSectorData;

int g_isCdSectorDataRead = 0;

#ifndef __EMSCRIPTEN__
SDL_Thread* g_cdSpoolerPCThread = NULL;
SDL_mutex* g_cdSpoolerMutex = NULL;

#define CD_LOCK_MUTEX()			SDL_LockMutex(g_cdSpoolerMutex)
#define CD_UNLOCK_MUTEX()		SDL_UnlockMutex(g_cdSpoolerMutex)

#else

#define CD_LOCK_MUTEX()
#define CD_UNLOCK_MUTEX()

#endif // __EMSCRIPTEN__

volatile int g_cdSpoolerSeekCmd = 0;
int g_cdSectorGet = 0;			// where CdGetSector goes on in g_cdSectorData
u_char g_cdMode = 0;			// CdlSetmode's

// where a sector's bytes start for CdGetSector: the header with CdlModeSize1, the data without
static int CD_SectorStart()
{
	return (g_cdMode & CdlModeSize1) ? offsetof(Sector, addr) : offsetof(Sector, data);
}
int g_cdSpoolerSector = 0;		// the sector the spooler reads next

CdlDataCB _eCdDataCallback(CdlDataCB cb)
{
	CdlDataCB old = g_dataCallback;
	CD_LOCK_MUTEX();
	g_dataCallback = cb;
	CD_UNLOCK_MUTEX();
	return old;
}

CdlCB _eCdReadyCallback(CdlCB cb)
{
	CdlCB old = g_readyCallback;
	
	CD_LOCK_MUTEX();
	g_readyCallback = cb;
	CD_UNLOCK_MUTEX();

	return old;
}

int _eCdSpoolerFunc()
{
	static u_char zero_bytes[] = { 0x0, 0x0, 0x0, 0x0, 0x0, 0x0, 0x0, 0x0 };

	CdlCB readyCb;
	CdlDataCB dataCb;

	CD_LOCK_MUTEX();

	if (g_cdSpoolerSeekCmd != 0)
	{
		int sector = g_cdSpoolerSeekCmd;

		if (sector == -1)
		{
			eprintinfo("CD: 'CdlPause'\n");

			g_cdSpoolerSeekCmd = 0;
			g_cdReadDoneFlag = 1;
		}
		else
		{
			eprintinfo("CD: 'CdlReadS' at %d\n", sector);

			// seek
			g_cdSpoolerSector = sector;
			g_cdSpoolerSeekCmd = 0;
		}
	}

	dataCb = g_dataCallback;
	readyCb = g_readyCallback;

	CD_UNLOCK_MUTEX();

	// clear sector before proceed
	memset(&g_cdSectorData, 0, sizeof(g_cdSectorData));
	CD_ReadSector(g_cdSpoolerSector++, &g_cdSectorData);

	g_isCdSectorDataRead = 0;
	g_cdSectorGet = CD_SectorStart();

	if (readyCb)
	{
		readyCb(1, zero_bytes);

		if (g_isCdSectorDataRead && dataCb)
			dataCb();
	}
	else
		return 0;

	return 1;
}

// Main spooler thread function
int _eCdSpoolerThreadFunc(void* data)
{
	//Print incoming data
	eprintwarn("Running CD thread...\n");

	g_cdReadDoneFlag = 0;
	g_isCdSectorDataRead = 0;

	do
	{
		if (_eCdSpoolerFunc() == 0)
			break;
	} while (!g_cdReadDoneFlag);

	eprintinfo("CD thread work done.\n");

	return 0;
}

#ifdef __EMSCRIPTEN__
volatile int g_emCDSpoolerRunning = 0;

EM_BOOL emCDSpoolerCallback(double time, void* userData)
{
	int result;

	result = _eCdSpoolerFunc();

	if (result == 0)
	{
		eprintinfo("CD thread work done.\n");
		g_emCDSpoolerRunning = 0;
		return EM_FALSE;
	}

	return EM_TRUE;
}
#endif

//-----------------------------------------------------
// reads sector from LEV file
//-----------------------------------------------------
void _eCdControlF_ReadS(int sector)
{
#ifdef __EMSCRIPTEN__
	g_cdSpoolerSeekCmd = sector;

	if (g_cdReadDoneFlag)
	{
		while (g_emCDSpoolerRunning)
		{
			emscripten_sleep(0);
		}
	}

	//Print incoming data
	if (g_emCDSpoolerRunning == 0)
	{
		g_emCDSpoolerRunning = 1;
		eprintwarn("Running CD thread...\n");

		g_cdReadDoneFlag = 0;
		g_isCdSectorDataRead = 0;

		emscripten_set_timeout_loop(emCDSpoolerCallback, 1.0, NULL);
	}
#else
	if (!g_cdSpoolerMutex)
		g_cdSpoolerMutex = SDL_CreateMutex();

	CD_LOCK_MUTEX();
	g_cdSpoolerSeekCmd = sector;
	CD_UNLOCK_MUTEX();

	if (g_cdSpoolerPCThread && g_cdReadDoneFlag)
	{
		int returnValue;
		SDL_WaitThread(g_cdSpoolerPCThread, &returnValue);

		g_cdSpoolerPCThread = NULL;
	}

	if (!g_cdSpoolerPCThread)
	{
		g_cdSpoolerPCThread = SDL_CreateThread(_eCdSpoolerThreadFunc, "CDSpooler", NULL);

		if (NULL == g_cdSpoolerPCThread)
		{
			eprinterr("SDL_CreateThread failed: %s\n", SDL_GetError());
		}
	}
#endif // EMSCRIPTEN
}

void _eCdControlF_Pause()
{
	g_cdSpoolerSeekCmd = -1;
}

//--------------------------------------------------------------------------------
// The drive. CdControlF issues a command and returns: the command completes
// later, as the drive's interrupt, which PsyX_CD_Interrupts delivers from the
// vblank interrupt (one command an interrupt) to the CdSyncCallback. While
// CdlReadN reads, the sectors due at the drive's speed (75 a second, 150 at
// double speed) then go to the CdReadyCallback, which takes them with
// CdGetSector. CdControl and CdControlB complete their command before they
// return, without the callback. CdlReadS keeps its spooler (above).

#define CD_PENDING_MAX	16

typedef struct
{
	u_char com;
	u_char param[4];
	u_char hasParam;
} CdCommand;

static CdCommand	g_cdPending[CD_PENDING_MAX];	// issued by CdControlF, not complete yet
static volatile int	g_cdPendingCount = 0;
static CdlCB		g_syncCallback = NULL;
static volatile int	g_cdReadN = 0;		// CdlReadN is reading
static int			g_cdReadCredit = 0;	// sectors due, in 1/(vblanks a second) units
static volatile int	g_cdReadySectors = 0;	// sectors read since CdReady last looked
static u_char		g_cdSyncResult[8];
static u_char		g_cdReadyResult[8];

#ifndef __EMSCRIPTEN__
static SDL_mutex* g_cdDriveMutex = NULL;
#define CD_LOCK_DRIVE()		SDL_LockMutex(g_cdDriveMutex)	// SDL's mutexes are recursive: callbacks issue commands
#define CD_UNLOCK_DRIVE()	SDL_UnlockMutex(g_cdDriveMutex)
#else
#define CD_LOCK_DRIVE()
#define CD_UNLOCK_DRIVE()
#endif

// the drive's status byte
static u_char CD_Status()
{
	u_char status = CdlStatStandby;

	if (g_cdReadN || !g_cdReadDoneFlag)
		status |= CdlStatRead;

	return status;
}

// the bytes of a command's parameter
static int CD_ParamSize(u_char com)
{
	switch (com)
	{
	case CdlSetloc:
	case CdlReadN:
	case CdlReadS:
	case CdlSeekL:
	case CdlSeekP:
		return 3;
	case CdlSetfilter:
		return 2;
	case CdlSetmode:
	case CdlPlay:
	case CdlGetTD:
		return 1;
	}

	return 0;
}

// what a command does, its result in `result` (8 bytes); `issued`: CdControlF is
// issuing it now (position and mode, which the SDK keeps when it sends them, are
// set then), else it completes now
static void CD_Command(u_char com, u_char* param, u_char* result, int issued)
{
	memset(result, 0, 8);

	switch (com)
	{
	case CdlSetloc:
		if (issued)
			g_cdHeadSector = CdPosToInt((CdlLOC*)param);
		break;
	case CdlSetmode:
		if (issued)
			g_cdMode = param[0];
		break;
	case CdlReadN:
		if (issued)
		{
			if (param)
				g_cdHeadSector = CdPosToInt((CdlLOC*)param);
		}
		else
		{
			g_cdReadN = 1;
			g_cdReadCredit = 0;
		}
		break;
	case CdlReadS:
		// the spooler reads (CdControlF), or the next CdRead (CdControl)
		if (issued && param)
			g_cdHeadSector = CdPosToInt((CdlLOC*)param);
		g_cdCurrentSector = g_cdHeadSector;
		break;
	case CdlPause:
	case CdlStop:
		g_cdReadN = 0;
		break;
	case CdlGetlocP:
		readMode = RM_XA_AUDIO;
		break;
	case CdlGetTN:
		// one track
		result[1] = ENCODE_BCD(1);
		result[2] = ENCODE_BCD(g_cdCurrentTrack);
		break;
	case CdlNop:
	case CdlSetfilter:	// TODO: XA channel, for when XA audio plays
	case CdlSeekL:
	case CdlSeekP:
	case CdlStandby:
	case CdlMute:
	case CdlDemute:
		break;
	default:
		if (issued)
			eprinterr("Unhandled command 0x%02X!\n", com);
		break;
	}

	result[0] = CD_Status();
}

// CdControl and CdControlB: the command completes before they return
static int CD_ControlNow(u_char com, u_char* param, u_char* result)
{
	u_char res[8];

	g_CD_com = com;

	if (!PsyX_CD_CheckImageAvailable())
		return 0;

	if (CD_ParamSize(com) && !param && com != CdlReadN && com != CdlReadS)
		return 0;

	CD_LOCK_DRIVE();
	CD_Command(com, param, res, 1);
	CD_Command(com, param, res, 0);
	CD_UNLOCK_DRIVE();

	if (result)
		memcpy(result, res, com == CdlGetlocL || com == CdlGetlocP ? 8 : 1 + (com == CdlGetTN || com == CdlGetTD) * 2);

	return 1;
}

int CdControl(u_char com, u_char * param, u_char * result)
{
	return CD_ControlNow(com, param, result);
}

int CdControlB(u_char com, u_char* param, u_char* result)
{
	if (com == CdlSetloc)
		readMode = RM_DATA;

	return CD_ControlNow(com, param, result);
}

int CdControlF(u_char com, u_char * param)
{
	CdCommand* cmd;

	g_CD_com = com;

	if (!PsyX_CD_CheckImageAvailable())
		return 0;

	if (CD_ParamSize(com) && !param && com != CdlReadN && com != CdlReadS)
		return 0;

	// the spooler starts and stops at once, as before
	if (com == CdlReadS)
		_eCdControlF_ReadS(param ? CdPosToInt((CdlLOC*)param) : g_cdHeadSector);
	else if (com == CdlPause)
		_eCdControlF_Pause();

	CD_LOCK_DRIVE();

	if (g_cdPendingCount >= CD_PENDING_MAX)
	{
		CD_UNLOCK_DRIVE();
		eprinterr("too many commands pending\n");
		return 0;
	}

	cmd = &g_cdPending[g_cdPendingCount];
	cmd->com = com;
	cmd->hasParam = param != NULL;

	if (param)
		memcpy(cmd->param, param, CD_ParamSize(com));

	CD_Command(com, param, g_cdSyncResult, 1);

	g_cdPendingCount++;

	CD_UNLOCK_DRIVE();

	return 1;
}

// Delivers the drive's interrupts that are due, once a vblank: the next command
// issued by CdControlF completes, to the CdSyncCallback; or, while CdlReadN reads
// and no command waits, the sectors due go to the CdReadyCallback.
void PsyX_CD_Interrupts(void)
{
	CdlCB cb;

	if (!PsyX_IsCDImageInit())
		return;

	CD_LOCK_DRIVE();

	if (g_cdPendingCount > 0)
	{
		CdCommand cmd = g_cdPending[0];

		g_cdPendingCount--;
		memmove(&g_cdPending[0], &g_cdPending[1], g_cdPendingCount * sizeof(CdCommand));

		CD_Command(cmd.com, cmd.hasParam ? cmd.param : NULL, g_cdSyncResult, 0);

		cb = g_syncCallback;

		if (cb)
			cb(CdlComplete, g_cdSyncResult);
	}
	else if (g_cdReadN)
	{
		const int vblanks = g_vmode == MODE_PAL ? 50 : 60;

		g_cdReadCredit += (g_cdMode & CdlModeSpeed) ? 150 : 75;

		while (g_cdReadN && g_cdPendingCount == 0 && g_cdReadCredit >= vblanks)
		{
			g_cdReadCredit -= vblanks;

			if (!CD_ReadSector(g_cdHeadSector, &g_cdSectorData))
			{
				// the end of the disc
				g_cdReadN = 0;
				g_cdReadySectors++;

				cb = g_readyCallback;
				g_cdReadyResult[0] = CD_Status();

				if (cb)
					cb(CdlDataEnd, g_cdReadyResult);
				break;
			}

			g_cdHeadSector++;
			g_cdReadySectors++;

			// TODO: XA audio in real-time mode goes to the sound, not to the CPU
			if ((g_cdMode & CdlModeRT) && (g_cdSectorData.subHead[2] & 0x04))
				continue;

			g_cdSectorGet = CD_SectorStart();
			g_isCdSectorDataRead = 0;

			cb = g_readyCallback;
			g_cdReadyResult[0] = CD_Status();

			if (cb)
			{
				cb(CdlDataReady, g_cdReadyResult);

				if (g_isCdSectorDataRead && g_dataCallback)
					g_dataCallback();
			}
		}
	}

	CD_UNLOCK_DRIVE();
}

// resets the drive, as CdInit does
static void CD_ResetDrive()
{
#ifndef __EMSCRIPTEN__
	if (!g_cdDriveMutex)
		g_cdDriveMutex = SDL_CreateMutex();
#endif

	CD_LOCK_DRIVE();
	g_cdPendingCount = 0;
	g_cdReadN = 0;
	g_cdReadySectors = 0;
	g_cdMode = 0;
	g_syncCallback = NULL;
	g_readyCallback = NULL;
	CD_UNLOCK_DRIVE();
}

int CdSync(int mode, u_char * result)
{
	CdlLOC locP;

	if (mode == 0)
	{
		// wait for the commands CdControlF issued
		while (g_cdPendingCount > 0)
		{
#ifdef __EMSCRIPTEN__
			emscripten_sleep(1);
#else
			if (g_virtualTime)
				PsyX_Sys_StepVBlank();
			else
				SDL_Delay(1);
#endif
		}
	}
	else if (CdLastCom() == CdlGetlocP && result)
	{
		CdIntToPos(g_cdCurrentSector+=20, &locP);
		result[0] = g_cdCurrentTrack;
		result[1] = 1;//index, usually 1
		result[2] = locP.minute;
		result[3] = locP.second;
		result[4] = locP.sector;
		result[5] = locP.minute + ENCODE_BCD(g_cdNumFrames);
		result[6] = locP.second + ENCODE_BCD(g_cdNumFrames);
		result[7] = locP.sector + ENCODE_BCD(g_cdNumFrames);

		//Dirty, for now read the audio data
		if (readMode == RM_XA_AUDIO)
		{
			char xaAudioData[2336];
			CdRead(1, (u_long*)&xaAudioData[0], CdlReadS);
			CdReadSync(CdlReadS, NULL);

			//Sector should be read now
			xaAudioData[0] = 0;
		}

		return CdlComplete;
	}

	if (g_cdPendingCount > 0)
	{
		PsyX_Sys_Poll();
		return CdlNoIntr;
	}

	if (result)
		result[0] = CD_Status();

	return CdlComplete;
}

int CdReady(int mode, u_char* result)
{
	int ready;

	// mode 0 waits for a sector while the drive reads
	if (mode == 0)
	{
		while (g_cdReadN && g_cdReadySectors == 0)
		{
#ifdef __EMSCRIPTEN__
			emscripten_sleep(1);
#else
			if (g_virtualTime)
				PsyX_Sys_StepVBlank();
			else
				SDL_Delay(1);
#endif
		}
	}

	if (result)
		result[0] = CD_Status();

	// the sectors of a CdlReadS reach the CdReadyCallback as they are read, so none
	// waits for it here
	if (mode == 0 && !g_cdReadN)
		return CdlDataReady;

	CD_LOCK_DRIVE();
	ready = g_cdReadySectors > 0;
	g_cdReadySectors = 0;
	CD_UNLOCK_DRIVE();

	if (!ready)
		PsyX_Sys_Poll();

	return ready ? CdlDataReady : CdlNoIntr;
}

// copies `size` words of the sector the drive read last, on from where the last
// call stopped: with CdlModeSize1 from its header, else from its data
int CdGetSector(void *madr, int size)
{
	int bytes = size * 4;

	if (bytes > (int)sizeof(Sector) - g_cdSectorGet)
		bytes = (int)sizeof(Sector) - g_cdSectorGet;

	if (bytes > 0)
	{
		memcpy(madr, (u_char*)&g_cdSectorData + g_cdSectorGet, bytes);
		g_cdSectorGet += bytes;
	}

	g_isCdSectorDataRead = 1;
	return 1;
}

CdlCB CdSyncCallback(CdlCB func)
{
	CdlCB old;

	CD_LOCK_DRIVE();
	old = g_syncCallback;
	g_syncCallback = func;
	CD_UNLOCK_DRIVE();

	return old;
}

char* CdComstr(u_char com)
{
	PSYX_UNIMPLEMENTED();
	return 0;
}

CdlCB CdReadCallback(CdlCB func)
{
	PSYX_UNIMPLEMENTED();
	return 0;
}

//--------------------------------------------------------------------------------
// Streaming (CdRead2 and the St* functions) as a pull: StGetNext reads the next
// frame's sectors from the image when it is called, where the console's drive
// fills the ring from an interrupt as the sectors pass. Each sector of a frame
// starts with a 32-byte StHEADER; in the ring a frame is that header (of its
// first sector) followed by the data of all its sectors (2016 bytes each) in
// one piece. Frames are handed out one after another and freed in that order.
// Audio sectors interleaved with the frames (XA) are passed over.

#define ST_HEADER_BYTES		(HEADER_SIZE * 4)
#define ST_DATA_BYTES		(CD_SECTOR_SIZE - ST_HEADER_BYTES)
#define ST_SUBMODE_AUDIO	0x04

static u_char*	g_stRing = NULL;
static u_int	g_stRingBytes = 0;
static u_int	g_stStartFrame = 0;
static u_int	g_stEndFrame = 0xFFFFFFFF;
static void		(*g_stFrameCb)() = NULL;
static void		(*g_stEndCb)() = NULL;
static int		g_stSector = -1;	// the next sector to read; -1 when not streaming
static u_int	g_stWrite = 0;		// where the next frame goes in the ring
static int		g_stHeld = 0;		// frames handed out and not freed yet

// reads one sector's 2048 bytes of data; 0 past the end of the image
static int St_ReadSector(int sector, u_char* data, int* submode)
{
	Sector s;

	if (!CD_ReadSector(sector, &s))
		return 0;

	memcpy(data, s.data, CD_SECTOR_SIZE);

	// a 2048-byte image keeps no sub-header: every sector is data
	*submode = g_cdSectorSize == CD_SECTOR_SIZE ? 0 : s.subHead[2];

	return 1;
}

static void St_Reset()
{
	g_stWrite = 0;
	g_stHeld = 0;
}

void StSetRing(u_int* ring_addr, u_int ring_size)
{
	g_stRing = (u_char*)ring_addr;
	g_stRingBytes = ring_size * SECTOR_SIZE * 4;
	St_Reset();
}

void StClearRing(void)
{
	St_Reset();
}

void StUnSetRing(void)
{
	g_stRing = NULL;
	g_stRingBytes = 0;
	g_stSector = -1;
	St_Reset();
}

void StSetStream(u_int mode, u_int start_frame, u_int end_frame, void (*func1)(), void (*func2)())
{
	// mode (16- or 24-bit decoding) is for the MDEC, not for reading
	g_stStartFrame = start_frame;
	g_stEndFrame = end_frame;
	g_stFrameCb = func1;
	g_stEndCb = func2;
	St_Reset();
}

int CdRead2(int mode)
{
	if (!PsyX_CD_CheckImageAvailable())
		return 0;

	// from where CdlSetloc put the head
	g_stSector = g_cdHeadSector;
	St_Reset();

	return 1;
}

void StCdInterrupt(void)
{
	// the drive's sectors are read by StGetNext; nothing comes in between
}

u_int StGetNext(u_int** addr, u_int** header)
{
	u_char data[CD_SECTOR_SIZE];
	StHEADER* hdr = (StHEADER*)data;
	int submode;

	if (!g_stRing || g_stSector < 0 || !PsyX_CD_CheckImageAvailable())
		return 1;

	for (;;)
	{
		// the first sector of a frame
		int first = g_stSector;

		if (!St_ReadSector(g_stSector++, data, &submode))
		{
			g_stSector = -1;
			return 1;
		}

		if ((submode & ST_SUBMODE_AUDIO) || hdr->secCount != 0 || hdr->nSectors == 0)
			continue;

		if (hdr->frameCount < g_stStartFrame)
			continue;

		u_int need = (ST_HEADER_BYTES + hdr->nSectors * ST_DATA_BYTES + 3) & ~3u;

		if (need > g_stRingBytes)
			continue;	// can never fit

		u_int start = g_stHeld ? g_stWrite : 0;

		if (start + need > g_stRingBytes)
		{
			// no room until the frames handed out are freed
			g_stSector = first;
			return 1;
		}

		u_char* frame = g_stRing + start;
		u_int frameCount = hdr->frameCount;
		int nSectors = hdr->nSectors;
		int k = 1;

		memcpy(frame, data, ST_HEADER_BYTES);
		memcpy(frame + ST_HEADER_BYTES, data + ST_HEADER_BYTES, ST_DATA_BYTES);

		// the rest of its sectors
		while (k < nSectors)
		{
			if (!St_ReadSector(g_stSector++, data, &submode))
			{
				g_stSector = -1;
				return 1;
			}

			if (submode & ST_SUBMODE_AUDIO)
				continue;

			if (hdr->secCount != k || hdr->frameCount != frameCount)
				break;	// a sector is missing: look for the next frame from here

			memcpy(frame + ST_HEADER_BYTES + k * ST_DATA_BYTES, data + ST_HEADER_BYTES, ST_DATA_BYTES);
			k++;
		}

		if (k < nSectors)
		{
			g_stSector--;
			continue;
		}

		g_stWrite = start + need;
		g_stHeld++;

		*header = (u_int*)frame;
		*addr = (u_int*)(frame + ST_HEADER_BYTES);

		if (g_stFrameCb)
			g_stFrameCb();

		if (frameCount == g_stEndFrame && g_stEndCb)
			g_stEndCb();

		return 0;
	}
}

u_int StFreeRing(u_int* base)
{
	if (g_stHeld > 0 && --g_stHeld == 0)
		g_stWrite = 0;

	return 0;
}
