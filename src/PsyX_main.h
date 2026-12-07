#ifndef EMULATOR_SETUP_H
#define EMULATOR_SETUP_H

#include "platform.h"

//Disc image filename to load for disc image builds
#define DISC_CUE_FILENAME "IMAGE.CUE"

#if defined(_LANGUAGE_C_PLUS_PLUS)||defined(__cplusplus)||defined(c_plusplus)
extern "C" {
#endif

extern unsigned int g_swapTime;
extern int g_vmode;
extern int g_activeKeyboardControllers;

extern int PsyX_Sys_GetVBlankCount();

// virtual time (PsyX_SetVirtualTime): a poll of the counter or the drive that
// does not wait; every so many make a vblank
extern int g_virtualTime;
extern void PsyX_Sys_Poll(void);
extern void PsyX_Sys_StepVBlank(void);
extern int PsyX_Sys_SetVMode(int mode);

// the CD drive's interrupts that are due (LIBCD.C), from the vblank interrupt
extern void PsyX_CD_Interrupts(void);

#if defined(_LANGUAGE_C_PLUS_PLUS)||defined(__cplusplus)||defined(c_plusplus)
}
#endif

#endif