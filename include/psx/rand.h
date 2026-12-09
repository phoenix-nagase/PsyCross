#ifndef RAND_H
#define RAND_H

#include <stdint.h>
#include <stdlib.h>

/* rand/srand as the PSX BIOS A(2Fh)/A(30h). The host C library has another generator, so a game
   seeding with srand got other sequences than on the console (e.g. tables shuffled at start and
   replays going apart). stdlib.h is included first so its own declarations are not renamed. */
#define rand	psx_rand
#define srand	psx_srand

#if defined(_LANGUAGE_C_PLUS_PLUS)||defined(__cplusplus)||defined(c_plusplus)
extern "C" {
#endif

extern int psx_rand(void);
extern void psx_srand(unsigned int seed);
/* The generator's state, which psx_srand puts back: for a port that runs some of a game's code
   again (a frame drawn twice) without changing the sequence the game's own frames see. */
extern unsigned int psx_rand_seed(void);

#if defined(_LANGUAGE_C_PLUS_PLUS)||defined(__cplusplus)||defined(c_plusplus)
}
#endif

#endif