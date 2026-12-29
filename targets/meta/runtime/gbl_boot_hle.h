/*
 * gbl_boot_hle - the console's boot ROM, rewritten as native code.
 *
 * No boot ROM image is needed: the boot program runs as a timed sequence of
 * effects on the machine (a register write, a memory fill, a device wait),
 * each stamped with the cycle the real program reaches it.  Devices advance
 * to each stamp as the CPU would have brought them there, so at the cartridge's
 * first instruction the machine is the one the real boot ROM leaves.
 */
#ifndef GBL_BOOT_HLE_H
#define GBL_BOOT_HLE_H

#include <stdint.h>

/* The boot ROM variants, by console.  Same order as deepeel's DpGbBoot. */
typedef enum {
    GBL_BOOT_DMG0, GBL_BOOT_DMG1, GBL_BOOT_MGB,
    GBL_BOOT_CGB0, GBL_BOOT_CGB1, GBL_BOOT_AGB,
    GBL_BOOT_DMG_NOANIM,   /* BizHawk dmg_boot.bin: no scroll, no ding, one frame */
    GBL_BOOT_CGB_NOANIM,   /* BizHawk cgb_boot.bin: no animation */
    GBL_BOOT_SAMEBOY_DMG, GBL_BOOT_SAMEBOY_CGB, GBL_BOOT_SAMEBOY_AGB,
    GBL_BOOT_COUNT
} GblBootVariant;

/* How the boot is run.  The buttons are the machine's (gbl_set_buttons before). */
typedef struct {
    uint32_t lock_frame; /* a boot that locks spins to this frame, 0 = leaves it where it locks */
} GblBootInput;

/* What the boot did. */
typedef struct {
    uint32_t cycles;     /* cycle of the hand-off (or of the lock) */
    uint32_t frames;     /* frame counter there */
    uint32_t polls;      /* device polls the boot waited on */
} GblBootInfo;

/* Run the program of boot ROM `variant` on a machine at power-on (gbl_power_on done,
 * the cartridge in gbl_rom), up to the cartridge's first instruction.
 * The ROM is the machine's (gbl_rom): the boot reads its header.
 * 0 = hand-off reached, 1 = locked (logo or checksum failure: the machine is
 * left spinning there, as the console does), < 0 = this build does not run
 * this variant.  `out` may be NULL. */
int gbl_boot_hle(int variant, const GblBootInput *in, GblBootInfo *out);

/* 0 when this build runs `variant`, else why it does not. */
const char *gbl_boot_hle_reason(int variant);

#endif
