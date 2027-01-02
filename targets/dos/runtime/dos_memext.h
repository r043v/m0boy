#ifndef M0BOY_DOS_MEMEXT_H
#define M0BOY_DOS_MEMEXT_H

/* EMS (INT 67h, page frame E000h) and XMS (INT 2Fh 4300h/4310h and a far entry point) for real-mode programs,
 * shared by the m0boy runtime and the deepeel explorer.  The memory behind both is a pool the host places in
 * the guest RAM above what real mode can address, so saved states and snapshots carry it. */

#include <stdbool.h>
#include <stdint.h>

enum {
    DOS_MEMEXT_POOL = 0x110000,      /* linear address of the pool in the host's guest RAM */
    DOS_MEMEXT_POOL_SIZE = 0x200000, /* the same in every host, so that programs answer alike */
    DOS_MEMEXT_PAGE = 0x4000,
    DOS_MEMEXT_EMS_PAGES = 256,      /* at most: 4 MiB of expanded memory */
    DOS_MEMEXT_XMS_HANDLES = 32,
    DOS_MEMEXT_XMS_VECTOR = 0xfd,    /* taken from the entry stub only */
    DOS_MEMEXT_STUB_SEGMENT = 0xf000,
};

typedef struct {
    uint32_t pool_size;                                  /* 0: no extended or expanded memory */
    uint8_t ems_owner[DOS_MEMEXT_EMS_PAGES];             /* handle owning each page, 0 free */
    uint16_t ems_mapped[4], ems_saved[64][4];            /* pool page + 1 behind each frame page */
    struct { bool used; uint32_t base, size; } xms[DOS_MEMEXT_XMS_HANDLES];   /* in KiB */
} DosMemext;

typedef struct { uint16_t ax, bx, cx, dx, si, ds, es, cs; } DosMemextRegs;

typedef struct {
    uint8_t *ram;
    /* copy inside the guest RAM; NULL for a plain memmove */
    void (*move)(void *context, uint32_t destination, uint32_t source, uint32_t size);
    void *context;
} DosMemextHost;

/* pool_size: bytes of guest RAM at DOS_MEMEXT_POOL, shared equally by EMS and XMS.  Writes the EMS device name
 * and the XMS entry stub in the BIOS segment, and the INT 67h vector. */
void dos_memext_start(DosMemext *memory, uint8_t *ram, uint32_t pool_size);
/* false: not a call of this module */
bool dos_memext_interrupt(DosMemext *memory, const DosMemextHost *host, uint8_t vector, DosMemextRegs *regs);

#endif
