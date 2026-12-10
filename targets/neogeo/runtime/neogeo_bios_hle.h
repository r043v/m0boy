#ifndef M0BOY_NEOGEO_BIOS_HLE_H
#define M0BOY_NEOGEO_BIOS_HLE_H
#include "neogeo.h"

/* High-level emulation of the Neo Geo BIOS, on the Saturn model: no BIOS image
 * is shipped.  The boot behaviour of the real BIOS is frozen (per variant) into
 * the machine state the BIOS leaves when it jumps into the game, and the
 * services the game calls during play are modelled at the API boundary.  The
 * call table ($C00402-$C006FC) and its semantics are the same across all SNK
 * MVS/AES BIOSes; variants differ in caps (calendar on MVS only, CD-only
 * entries, language) and in the frozen boot state.  A real BIOS zip is still
 * accepted to calibrate and to validate: ng_bios_hle_boot must leave a state
 * bit-identical to the real BIOS at the game's first instruction, and the
 * services must keep every following frame identical. */

#include <stdint.h>
typedef struct {
    const char *name;    /* MAME bios short name (the TASVideos database key) */
    const char *entry;   /* security chip / BIOS program member in neogeo.zip */
    unsigned mvs;        /* MVS cab: coin/credits machine and calendar present */
    unsigned calendar;   /* READ_CALENDAR/SETUP_CALENDAR do real work */
    unsigned cd;         /* CD-only call-table entries are implemented */
    unsigned region;     /* BIOS region byte ($C00401): 0 Japan, 1 USA, 2 Europe/Asia; selects the cartridge title pointer ($116+4*region) */
    unsigned slots;      /* slot count the BIOS finds on the board ($47 of the battery RAM): 2 or 4 */
    const uint8_t *slotcfg; /* 13-byte cabinet/slot table the BIOS copies from its ROM ($C1F000/$C1F800) to SRAM $3A */
} NgBiosVariant;

/* The variants m0boy ships HLE for; NULL name means the default (euro). */
const NgBiosVariant *ng_bios_variant(const char *name);
unsigned ng_bios_variant_count(void);

/* Replace the BIOS ROM with the synthetic image and arm the interception. */
int ng_bios_hle_enable(NgMachine *m, const NgBiosVariant *v);
int ng_bios_hle_active(const NgMachine *m);
/* Arm the service hooks without replacing the BIOS ROM (differential test of
 * the C ports against the original ROM, on any cartridge/variant). */
int ng_bios_hle_arm(NgMachine *m, const NgBiosVariant *v);

/* Called from the instruction-start hook; returns 1 when the fetched BIOS
 * instruction was replaced (the caller must set its trace `handled` flag). */
int ng_bios_hle_step(NgMachine *m, uint32_t pc, uint16_t op);

/* Apply the variant's frozen post-BIOS state (the game's first instruction is
 * next).  Returns 0 when the variant ships no frozen state. */
int ng_bios_hle_boot(NgMachine *m);

/* Keep the reconstructed title/menu parked until the movie selects the game:
 * the machine refreshes the watchdog, credits the coin inputs and launches on
 * the start press exactly on the movie frame, instead of booting the cartridge
 * at the BIOS hand-off frame (Metal Slug's TAS inserts its coins and start
 * while the real BIOS is still on "PUSH P1 OR P2 START"). */
void ng_bios_hle_wait_start(NgMachine *m, int on);

/* Timing the HLE gained over the real BIOS boot: after ng_bios_hle_boot the
 * machine stands at the game's first instruction, but the reference timeline
 * (BizHawk, the TAS movie) spent boot_frames whole frames (plus `cycle`
 * main-clock cycles into the next one) getting there.  A runner replaying a
 * movie must schedule movie frame F on machine frame F - boot_frames: this is
 * the offset that keeps the TAS inputs, the watch pacing and the audio on the
 * BIOS timeline.  Returns 0 when the HLE is not armed/booted. */
int ng_bios_hle_offset(const NgMachine *m, uint32_t *boot_frames, uint64_t *cycle);

/* The variant actually serving the machine: ng_bios_hle_boot auto-detects it
 * from the cartridge CRC when the requested variant ships no frozen boot for
 * it.  NULL when the HLE is not armed. */
const char *ng_bios_hle_variant_name(const NgMachine *m);

#endif
