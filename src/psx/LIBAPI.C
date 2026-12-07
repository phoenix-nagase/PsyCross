#include "psx/libapi.h"

#include <stdio.h>
#include "../PsyX_main.h"
#include "../pad/PsyX_pad.h"
#include "psx/libpad.h"
#include "psx/libmcrd.h"
#include "psx/kernel.h"

long sp = 0;

int dword_300[] = { 0x20, 0xD,  0x0,  0x0 };
int dword_308[] = { 0x10, 0x20, 0x40, 0x1 };

#define CTR_RUNNING (0)
#define CTR_STOPPED (1)

#define CTR_MODE_TO_FFFF (0)
#define CTR_MODE_TO_TARG (1)

#define CTR_CLOCK_SYS (0)
#define CTR_CLOCK_PIXEL (1)
#define CTR_HORIZ_RETRACE (1)

#define CTR_CLOCK_SYS_ONE (0)
#define CTR_CLOCK_SYS_ONE_EIGHTH (1)

typedef struct
{
	unsigned int i_cycle;

	union
	{
		unsigned short cycle;
		unsigned short unk00;
	};

	unsigned int i_value;

	union
	{
		unsigned short value;
		unsigned short unk01;
	};

	unsigned int i_target;

	union
	{
		unsigned short target;
		unsigned short unk02;
	};


	unsigned int padding00;
	unsigned int padding01;
} SysCounter;

extern SysCounter counters[3];

SysCounter counters[3] = { 0 };

int SetRCnt(int spec, unsigned short target, int mode)//(F)
{
	int value = 0x48;

	spec &= 0xFFFF;
	if (spec > 2)
	{
		return 0;
	}

	counters[spec].value = 0;
	counters[spec].target = target;

	if (spec < 2)
	{
		if ((mode & 0x10))
		{
			value = 0x49;
		}
		else if ((mode & 0x1))//loc_148
		{
			value |= 0x100;
		}
	}
	else
	{
		//loc_158
		if (spec == 2 && !(mode & 1))
		{
			value = 0x248;
		}//loc_174
	}
	//loc_174
	if ((mode & 0x1000))
	{
		value |= 0x10;
	}//loc_180

	counters[spec].value = value;

	return 1;
}

int GetRCnt(int spec)//(F)
{
	spec &= 0xFFFF;

	if (spec > 2)
	{
		return 0;
	}

	return counters[spec].cycle;
}

int ResetRCnt(int spec)//(F)
{
	spec &= 0xFFFF;

	if (spec > 2)
	{
		return 0;
	}

	counters[spec].cycle = 0;

	return 1;
}

int StartRCnt(int spec)//(F)
{
	spec &= 0xFFFF;
	dword_300[1] |= dword_308[spec];
	return spec < 3 ? 1 : 0;
}

int StopRCnt(int spec)//TODO
{
	return 0;
}
//--------------------------------------------------------------------------------
// Events, as the BIOS keeps them: OpenEvent gives a descriptor for a cause (its class,
// DescHW or DescSW and a number, and its spec, EvSp*); DeliverEvent, called where the
// cause happens, marks the enabled events of that class and spec ready (EvMdNOINTR), or
// calls their function (EvMdINTR); TestEvent says whether an event is ready and clears it.

#define EVENT_MAX		32
#define EVENT_DESC		0xF1000000

typedef struct
{
	unsigned int cls;
	int spec;
	int mode;
	long (*func)();
	int status;			// EvStUNUSED, EvStWAIT (disabled), EvStACTIVE, EvStALREADY (ready)
} PsyXEvent;

static PsyXEvent g_events[EVENT_MAX];

static PsyXEvent* Event_Get(unsigned int event)
{
	unsigned int i = event - EVENT_DESC;

	if ((event & 0xFF000000) != EVENT_DESC || i >= EVENT_MAX || g_events[i].status == EvStUNUSED)
		return NULL;

	return &g_events[i];
}

#undef OpenEvent
int OpenEvent(unsigned int event, int unk01, int unk02, long(*func)())
{
	for (int i = 0; i < EVENT_MAX; i++)
	{
		if (g_events[i].status == EvStUNUSED)
		{
			g_events[i].cls = event;
			g_events[i].spec = unk01;
			g_events[i].mode = unk02;
			g_events[i].func = func;
			g_events[i].status = EvStWAIT;
			return EVENT_DESC | i;
		}
	}

	return -1;
}

int CloseEvent(unsigned int event)
{
	PsyXEvent* ev = Event_Get(event);

	if (!ev)
		return 0;

	ev->status = EvStUNUSED;
	return 1;
}

int EnableEvent(unsigned int event)
{
	PsyXEvent* ev = Event_Get(event);

	if (!ev)
		return 0;

	if (ev->status == EvStWAIT)
		ev->status = EvStACTIVE;

	return 1;
}

int DisableEvent(unsigned int event)
{
	PsyXEvent* ev = Event_Get(event);

	if (!ev)
		return 0;

	ev->status = EvStWAIT;
	return 1;
}

int WaitEvent(unsigned int event)
{
	// what delivers events here runs on the caller's thread: either it is ready, or never
	return TestEvent(event);
}

int TestEvent(unsigned int event)
{
	PsyXEvent* ev = Event_Get(event);

	if (!ev || ev->status != EvStALREADY)
		return 0;

	ev->status = EvStACTIVE;
	return 1;
}

void DeliverEvent(unsigned int ev1, int ev2)
{
	for (int i = 0; i < EVENT_MAX; i++)
	{
		PsyXEvent* ev = &g_events[i];

		if (ev->cls != ev1 || ev->spec != ev2 || (ev->status != EvStACTIVE && ev->status != EvStALREADY))
			continue;

		if (ev->mode == EvMdINTR)
		{
			if (ev->func)
				ev->func();
		}
		else
		{
			ev->status = EvStALREADY;
		}
	}
}

void UnDeliverEvent(unsigned int ev1, int ev2)
{
	for (int i = 0; i < EVENT_MAX; i++)
	{
		PsyXEvent* ev = &g_events[i];

		if (ev->cls == ev1 && ev->spec == ev2 && ev->status == EvStALREADY)
			ev->status = EvStACTIVE;
	}
}

int OpenTh(int(*func)(), unsigned int unk01, unsigned int unk02)
{
	PSYX_UNIMPLEMENTED();
	return 0;
}

int CloseTh(int unk00)
{
	PSYX_UNIMPLEMENTED();
	return 0;
}

int ChangeTh(int unk00)
{
	PSYX_UNIMPLEMENTED();
	return 0;
}

/*
int open(char* unk00, unsigned int unk01)
{
	PSYX_UNIMPLEMENTED();
	return 0;
}

int close(int unk00)
{
	PSYX_UNIMPLEMENTED();
	return 0;
}

int lseek(int unk00, int unk01, int unk02)
{
	PSYX_UNIMPLEMENTED();
	return 0;
}

int read(int unk00, void* unk01, int unk02)
{
	PSYX_UNIMPLEMENTED();
	return 0;
}

int write(int unk00, void* unk01, int unk02)
{
	PSYX_UNIMPLEMENTED();
	return 0;
}

int ioctl(int unk00, int unk01, int unk02)
{
	PSYX_UNIMPLEMENTED();
	return 0;
}

struct DIRENTRY* firstfile(char* unk00, struct DIRENTRY* unk01)
{
	PSYX_UNIMPLEMENTED();
	return 0;
}

struct DIRENTRY* nextfile(struct DIRENTRY* unk00)
{
	PSYX_UNIMPLEMENTED();
	return 0;
}

int erase(char* unk00)
{
	PSYX_UNIMPLEMENTED();
	return 0;
}

int undelete(char* unk00)
{
	PSYX_UNIMPLEMENTED();
	return 0;
}

int format(char* unk00)
{
	PSYX_UNIMPLEMENTED();
	return 0;
}
int rename(char* unk00, char* unk01)
{
	PSYX_UNIMPLEMENTED();
	return 0;
}

int cd(char* unk00)
{
	PSYX_UNIMPLEMENTED();
	return 0;
}
*/

int LoadTest(char*  unk00, struct EXEC* unk01)
{
	PSYX_UNIMPLEMENTED();
	return 0;
}

int Load(char * unk00, struct EXEC* unk01)
{
	PSYX_UNIMPLEMENTED();
	return 0;
}

int Exec(struct EXEC * unk00, int unk01, char** unk02)
{
	PSYX_UNIMPLEMENTED();
	return 0;
}

int LoadExec(char * unk00, unsigned int unk01, unsigned int unk02)
{
	PSYX_UNIMPLEMENTED();
	return 0;
}

// The BIOS's pad buffers have the layout of libpad's direct ones (status, id,
// buttons, analog), so they are filled as those are.
int InitPAD(char * bufA, int lenA, char* bufB, int lenB)
{
	PsyX_Pad_InitPad(0, lenA >= (int)sizeof(struct PADRAW) ? (u_char*)bufA : NULL);
	PsyX_Pad_InitPad(1, lenB >= (int)sizeof(struct PADRAW) ? (u_char*)bufB : NULL);
	return 1;
}

int StartPAD()
{
	g_padCommEnable = 1;
	return 1;
}

void StopPAD()
{
	g_padCommEnable = 0;
}

void SendPAD(char* bufA, int lenA, char* bufB, int lenB)
{
	// what the BIOS sends to each pad (its actuators) is not sent here;
	// vibration goes through libpad's PadSetAct
}

void EnablePAD()
{
	PSYX_UNIMPLEMENTED();
}

void DisablePAD()
{
	PSYX_UNIMPLEMENTED();
}

void InitHeap(unsigned long* head, unsigned long size)
{
	// the BIOS's malloc heap; the host's malloc needs none
}

void FlushCache()
{
	PSYX_UNIMPLEMENTED();
}

void ReturnFromException()
{
	PSYX_UNIMPLEMENTED();
}
/*
int EnterCriticalSection()
{
	PSYX_UNIMPLEMENTED();
	return 0;
}

void ExitCriticalSection()
{
	PSYX_UNIMPLEMENTED();
}
*/
void Exception()
{
	PSYX_UNIMPLEMENTED();
}

void SwEnterCriticalSection()
{
	PSYX_UNIMPLEMENTED();
}
void SwExitCriticalSection()
{
	PSYX_UNIMPLEMENTED();
}

unsigned long SetSp(unsigned long newsp)//(F)
{
	unsigned long old_sp = sp;
	sp = newsp;
	return old_sp;
}

unsigned long GetSp()
{
	PSYX_UNIMPLEMENTED();
	return 0;
}

unsigned long GetGp()
{
	PSYX_UNIMPLEMENTED();
	return 0;
}

unsigned long GetCr()
{
	PSYX_UNIMPLEMENTED();
	return 0;
}

unsigned long GetSr()
{
	PSYX_UNIMPLEMENTED();
	return 0;
}

unsigned long GetSysSp()
{
	PSYX_UNIMPLEMENTED();
	return 0;
}

int SetConf(unsigned int unk00, unsigned int unk01, unsigned int unk02)
{
	PSYX_UNIMPLEMENTED();
	return 0;
}

void GetConf(unsigned int* unk00, unsigned int* unk01, unsigned int* unk02)
{
	PSYX_UNIMPLEMENTED();
}

/*
int _get_errno(void)
{
	PSYX_UNIMPLEMENTED();
	return 0;
}

int _get_error(int unk00)
{
	PSYX_UNIMPLEMENTED();
	return 0;
}
*/
void SystemError(char unk00, int unk01)
{
	PSYX_UNIMPLEMENTED();
}

void SetMem(int unk00)
{
	PSYX_UNIMPLEMENTED();
}

int Krom2RawAdd(unsigned int unk00)
{
	PSYX_UNIMPLEMENTED();
	return 0;
}

int Krom2RawAdd2(unsigned short unk00)
{
	PSYX_UNIMPLEMENTED();
	return 0;
}

void _96_init(void)
{
	PSYX_UNIMPLEMENTED();
}

void _96_remove(void)
{
	PSYX_UNIMPLEMENTED();
}

void _boot(void)
{
	PSYX_UNIMPLEMENTED();
}

void ChangeClearPAD(int unk00)
{
	PSYX_UNIMPLEMENTED();
}

// The BIOS's card calls on libmcrd's card images. They finish at once and deliver
// their events as the BIOS does when the card answers: SwCARD for _card_info and
// _card_load (EvSpIOE done, EvSpTIMOUT no card, EvSpNEW a new card or, for
// _card_load, an unformatted one, EvSpERROR), HwCARD for _card_clear.

void InitCARD(int val)
{
	MemCardInit(val);
}

int StartCARD()
{
	MemCardStart();
	return 1;
}

int StopCARD()
{
	MemCardStop();
	return 1;
}

void _bu_init()
{
	// the card file system needs no set-up here
}

// the libmcrd command just issued, as a SwCARD event
static void Card_DeliverResult(int newSpec)
{
	int cmds, result;

	if (MemCardSync(0, &cmds, &result) != 1)
		result = McErrCardNotExist;

	switch (result)
	{
	case McErrNone:
		DeliverEvent(SwCARD, EvSpIOE);
		break;
	case McErrCardNotExist:
		DeliverEvent(SwCARD, EvSpTIMOUT);
		break;
	case McErrNewCard:
		DeliverEvent(SwCARD, newSpec);
		break;
	case McErrNotFormat:
		DeliverEvent(SwCARD, EvSpNEW);
		break;
	default:
		DeliverEvent(SwCARD, EvSpERROR);
		break;
	}
}

int _card_info(int chan)
{
	if (!MemCardExist(chan))
	{
		DeliverEvent(SwCARD, EvSpTIMOUT);
		return 1;
	}

	Card_DeliverResult(EvSpNEW);
	return 1;
}

int _card_clear(int chan)
{
	int cmds, result;

	// accepting the card clears its "new" flag
	if (MemCardAccept(chan))
		MemCardSync(0, &cmds, &result);

	DeliverEvent(HwCARD, EvSpIOE);
	return 1;
}

int _card_load(int chan)
{
	if (!MemCardAccept(chan))
	{
		DeliverEvent(SwCARD, EvSpTIMOUT);
		return 1;
	}

	// a new card that is formatted is ready
	Card_DeliverResult(EvSpIOE);
	return 1;
}

int _card_auto(int val)
{
	PSYX_UNIMPLEMENTED();
	return 0;
}

void _new_card()
{
	PSYX_UNIMPLEMENTED();
}

int _card_status(int drv)
{
	PSYX_UNIMPLEMENTED();
	return 0;
}

int _card_wait(int drv)
{
	PSYX_UNIMPLEMENTED();
	return 0;
}

unsigned int _card_chan(void)
{
	PSYX_UNIMPLEMENTED();
	return 0;
}

int _card_write(int chan, int block, unsigned char *buf)
{
	PSYX_UNIMPLEMENTED();
	return 0;
}

int _card_read(int chan, int block, unsigned char *buf)
{
	PSYX_UNIMPLEMENTED();
	return 0;
}

int _card_format(int chan)
{
	PSYX_UNIMPLEMENTED();
	return 0;
}
