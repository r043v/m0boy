// Service-level Saturn BIOS HLE: no BIOS image is required, no BIOS bytes are embedded.
#ifndef M0_SATURN_HLE_H
#define M0_SATURN_HLE_H

#include <stdint.h>
#include "saturn.h"
#include "saturn_image.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    SATURN_BIOS_DEFAULT = 0,
    SATURN_BIOS_JP_100 = 1,
    SATURN_BIOS_US_100A = 2,
    SATURN_BIOS_JP_101 = 3,
    SATURN_BIOS_US_100 = 4,
    SATURN_BIOS_EU_100 = 5,
    SATURN_BIOS_EU_101 = 6,
    SATURN_BIOS_US_101 = 7,
} SaturnBiosProfile;

typedef struct SaturnHleProfileDesc SaturnHleProfileDesc;
typedef struct SaturnHleStats {
    uint64_t service_calls;
    uint64_t unknown_fetches;
    uint64_t unknown_reads;
    uint64_t trivial_calls;
    uint64_t events;
} SaturnHleStats;

/* Profile registry: each revision is a declarative descriptor, never a BIOS dump. */
unsigned saturn_hle_profile_count(void);
const SaturnHleProfileDesc *saturn_hle_profile_at(unsigned index);
SaturnBiosProfile saturn_hle_profile_desc_id(const SaturnHleProfileDesc *desc);
const char *saturn_hle_profile_desc_name(const SaturnHleProfileDesc *desc);
const SaturnHleProfileDesc *saturn_hle_profile_descriptor(SaturnBiosProfile profile);
const char *saturn_hle_profile_name(SaturnBiosProfile profile);
SaturnBiosProfile saturn_hle_profile_parse(const char *name);
int saturn_hle_profile_exists(const char *name);
/* Explicit name, else disc area/IDs, else an explicitly reported family default. */
SaturnBiosProfile saturn_hle_select_profile(const SaturnImage *image, const char *name,
                                            const char **chosen_name, int *warning);

/* Public entry points kept for the host/tests. */
int saturn_hle_seed_profile(Saturn *runtime, const SaturnImage *image, SaturnBiosProfile profile);
void saturn_hle_seed(void *context, void (*write32)(void *context, uint32_t address, uint32_t value));
typedef enum {
    SATURN_HLE_BOOT_DIRECT = 0,   /* IP at frame 0 (quick boot) */
    SATURN_HLE_BOOT_FULL = 1,     /* generated intro + security screen, then IP */
} SaturnHleBootMode;
typedef enum {
    SATURN_HLE_BOOT_PHASE_NONE = 0,
    SATURN_HLE_BOOT_PHASE_DARK = 1,
    SATURN_HLE_BOOT_PHASE_INTRO = 2,
    SATURN_HLE_BOOT_PHASE_SECURITY = 3,
} SaturnHleBootPhase;

/* Full HLE boot from the raw disc (or the synthetic image fixtures): no BIOS image is read. */
int saturn_hle_boot(Saturn *runtime, const SaturnImage *image, SaturnBiosProfile profile);
int saturn_hle_boot_mode(Saturn *runtime, const SaturnImage *image, SaturnBiosProfile profile,
                         SaturnHleBootMode mode);
/* Map the generated sequence status area and the command mailbox onto the
   SCSP PCM slots/mixer (internal synthesis path). */
void saturn_hle_sound_mix(Saturn *runtime);
/* Generated single-tap delay effect applied to the SCSP mix when effect
   mailbox bit 3 is set; returns 1 when it modified the stereo frame. */
/* The sound CPU starts: whose program is it?  The synthesis stands in for the driver of the BIOS only; the mailboxes it
 * reads are plain data of any other program. */
void saturn_hle_sound_started(Saturn *runtime);
/* 1 while the synthesis plays: it then writes the voices between any two samples. */
int saturn_hle_sound_synthesis(const Saturn *runtime);
int saturn_hle_sound_dsp(Saturn *runtime, int *left, int *right);
/* 0 once the guest entry has started; otherwise the current generated boot phase. */
SaturnHleBootPhase saturn_hle_boot_phase(const Saturn *runtime);
unsigned saturn_hle_boot_frame(const Saturn *runtime);
void saturn_hle_boot_tick(Saturn *runtime);
int saturn_hle_load_game(Saturn *runtime, const SaturnImage *image);
int saturn_hle_valid_state(const Saturn *runtime);
int saturn_hle_shell_entered(const Saturn *runtime);

/* Dispatch hook called by the SH-2 core before every fetch. */
int saturn_hle_service_at(const Saturn *s, uint32_t pc);
int saturn_hle_dispatch(Saturn *s, uint32_t pc);
int saturn_hle_rom_read_byte(const Saturn *s, uint32_t physical, uint8_t *out);
int saturn_hle_active(const Saturn *s);

const char *saturn_hle_service_name(const Saturn *s, uint32_t pc);
void saturn_hle_stats(const Saturn *s, SaturnHleStats *out);
void saturn_hle_destroy(Saturn *s);
/* Inventory check: returns the number of published work-area entries with no service/stub/data classification. */
unsigned saturn_hle_inventory_gaps(Saturn *s);

#ifdef __cplusplus
}
#endif
#endif
