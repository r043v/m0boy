#ifndef M0BOY_DOS_SCOUT_HOST_H
#define M0BOY_DOS_SCOUT_HOST_H

#include "dos_services.h"

typedef struct {
    DosX86 *cpu;
    DosServices *services;
    const DosX86Bus *bus;
    uint8_t *ram;
    uint32_t *source;   /* file offset of each address, UINT32_MAX for none */
    uint32_t ram_size;
    /* runs one slice of at most `limit` instructions, reporting what it had to interpret */
    DosX86Result (*advance)(void *context, uint64_t limit, uint64_t *ran);
    void *context;
} DosScout;

/* Scouting for deepeel (m0_train.h): boot, then the explorer's machines, with
 * random keys.  Ends the program. */
void dos_scout_run(const DosScout *scout);
int dos_scouting(void);

#endif
