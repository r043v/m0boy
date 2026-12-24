#ifndef M0_SATURN_HLE_INTERNAL_H
#define M0_SATURN_HLE_INTERNAL_H

#include "saturn_hle.h"
#include "saturn_devices.h"
#include <stdint.h>

enum {
    HLE_RETURN_NORMAL = 1,
    HLE_RETURN_PC_SET = 2,
    HLE_RETURN_WAIT = 3,      /* not over: the same service is entered again at the next step */
};

typedef enum {
    HLE_CLASS_SERVICE = 1,
    HLE_CLASS_STUB,
    HLE_CLASS_DATA,
} HleSlotClass;

typedef struct HleService {
    uint32_t address;       /* canonical ROM/physical address or WRAM alias */
    const char *name;
    int (*handler)(Saturn *s, SaturnHle *h);
    uint32_t flags;         /* bit 0: counts as a trivial/documented helper */
} HleService;

struct SaturnHle {
    Saturn *runtime;
    const SaturnHleProfileDesc *profile;
    const SaturnImage *image;
    uint32_t service_calls, unknown_fetches, unknown_reads, trivial_calls, events;
    uint32_t unknown_at[16];   /* long words of the BIOS the game wanted and nothing publishes, reported once each */
    unsigned unknown_words;
    uint8_t active;
    uint8_t seeded;
    uint8_t profile_set;
    uint8_t mpeg_present;
    uint8_t booted;
    uint8_t shell_entered;
    uint8_t relaunch;     /* the program gave the console back: its disc starts again at the next frame */
    uint8_t warnings;
    uint32_t default_r5;
    uint32_t current_pc;
    int clock_wait;             /* SATURN_CLOCK_WAIT=1: a change of clock takes the three frames of the console */
    uint32_t wait_pc, wait_pr, wait_sp, wait_frame;   /* the disc service that waits for the drive, 0: none */
    unsigned wait_step;
    uint32_t file_size, file_done;
    const struct HleService *current;
    uint8_t boot_full;
    uint8_t boot_phase;
    uint8_t synth_mask;
    uint8_t game_sound;   /* the sound CPU started on a program that is not the one installed here: no synthesis */
    uint8_t synth_step[8];
    uint8_t synth_bank[8];
    uint8_t synth_song[8];
    uint8_t synth_tone_mixer[8];
    uint32_t synth_note_at[8];
    int16_t synth_delay_l[1024];
    int16_t synth_delay_r[1024];
    uint16_t synth_delay_at;
    int16_t synth_map;
    uint8_t seq_notes[8][32];
    uint8_t seq_vel[8][32];
    uint8_t seq_count[8];
    uint8_t seq_program[8];
    uint8_t tone_valid[8];
    uint8_t tone_mix_send[8];
    uint8_t tone_mix_pan[8];
    uint8_t tone_mix_route[8];
    uint8_t tone_direct_valid[8];
    uint8_t tone_direct_send[8];
    uint8_t tone_direct_pan[8];
    uint8_t tone_vl_present[8];
    uint8_t tone_vl_point[8][3];
    uint8_t tone_vl_level[8][3];
    uint8_t tone_base_note[8];
    int8_t tone_fine[8];
    uint8_t tone_wave_valid[8];
    uint32_t tone_wave_start[8];
    uint16_t tone_wave_lsa[8], tone_wave_lea[8];
    uint8_t tone_wave_ctrl[8];
    uint8_t tone_peg_present[8], tone_peg[8][10];
    uint8_t tone_plfo_present[8], tone_plfo[8][4];
    uint32_t boot_frame;
    /* saturn_hle_sound_mix: the sound RAM bytes it reads ($B120..$B153, $780..$78F) as last seen, and
       whether they hold: the same bytes and no voice on a timed change leave every slot as it was. */
    uint64_t mix_next_note;
    uint8_t mix_box_valid;
    uint8_t mix_box[0x34], mix_status[16];
    SaturnCpu boot_entry_cpu;
    uint8_t boot_saved_vdp2_regs[0x200];
};

/* Core service dispatch helpers. */
SaturnHle *saturn_hle_ensure(Saturn *s);
void saturn_hle_reset_state(Saturn *s);
uint32_t saturn_hle_read32(const Saturn *s, uint32_t addr);
void saturn_hle_write32(Saturn *s, uint32_t addr, uint32_t value);
void saturn_hle_fill(Saturn *s, uint32_t addr, uint32_t count, uint8_t value);

/* Profiles. */
typedef enum {
    HLE_ACC_NONE = 0,
    HLE_ACC_BUP,
    HLE_ACC_CD,
    HLE_ACC_SOUND,
} HleBootAccel;
struct SaturnHleProfileDesc {
    SaturnBiosProfile id;
    const char *name;
    char area;
    uint32_t area_mask;
    uint32_t version_marker[4];
    uint32_t hash[3];
    uint32_t helper_slots[12]; /* 0x270,274,284,298,2d0,2d8,2dc + spare */
    uint32_t scu_latch08;
    uint32_t vector_masks[9];
    uint32_t region_default;
    uint32_t mpeg_present;
    uint32_t boot_skips_trivial;
    uint16_t boot_dark_frames;
    uint16_t boot_intro_frames;
    uint16_t boot_security_frames;
    const char *evidence;
};

const SaturnHleProfileDesc *saturn_hle_profile_for(SaturnBiosProfile p);

/* Memory/work-area and ROM generation. */
#define HLE_WORK_BASE 0x06000000u
#define HLE_MASTER_VBR 0x06000000u
#define HLE_SLAVE_VBR 0x06000400u
#define HLE_ROM_DEFAULT_VECTORS 0x00000600u
#define HLE_ROM_PUBLIC_TABLE 0x000005d8u
#define HLE_DEFAULT_HANDLER 0x0600083cu
#define HLE_VECTOR_RTE 0x0600094au
#define HLE_FATAL_LOOP 0x0600094eu
#define HLE_DISPATCH 0x060008f4u
#define HLE_SLAVE_IDLE 0x06000646u
#define HLE_IST_CLEAR 0x06000664u
#define HLE_PRIORITY_TABLE 0x06000a00u
#define HLE_MASK_TABLE 0x06000a80u
#define HLE_HANDLER_TABLE 0x06000a00u

int saturn_hle_mem_seed(Saturn *s, SaturnHle *h);
uint32_t saturn_hle_default_vector_entry(SaturnBiosProfile profile, unsigned vector);
uint32_t saturn_hle_scu_vector_address(unsigned vector);
int saturn_hle_rom_init(Saturn *s, SaturnHle *h);
void saturn_hle_gen_vector_table(Saturn *s, uint32_t wram, const SaturnHleProfileDesc *p);
int saturn_hle_gen_interrupt_stubs(Saturn *s, SaturnHle *h);

/* Services by module. */
unsigned *saturn_hle_step(Saturn *s, SaturnHle *h);
int saturn_hle_sys_chgsysck(Saturn *s, SaturnHle *h);
int saturn_hle_sys_initscu(Saturn *s, SaturnHle *h);
int saturn_hle_sys_setscuim(Saturn *s, SaturnHle *h);
int saturn_hle_sys_chgscuim(Saturn *s, SaturnHle *h);
int saturn_hle_sys_fill(Saturn *s, SaturnHle *h);
int saturn_hle_sys_copy(Saturn *s, SaturnHle *h);
int saturn_hle_sys_clear_ist(Saturn *s, SaturnHle *h);
int saturn_hle_sys_chguipr(Saturn *s, SaturnHle *h);
int saturn_hle_sys_getuint(Saturn *s, SaturnHle *h);
int saturn_hle_sys_getuint_default(Saturn *s, SaturnHle *h);
int saturn_hle_sys_setuint(Saturn *s, SaturnHle *h);
int saturn_hle_sys_setuint_default(Saturn *s, SaturnHle *h);
int saturn_hle_sys_tassem(Saturn *s, SaturnHle *h);
int saturn_hle_sys_clrsem(Saturn *s, SaturnHle *h);
int saturn_hle_sys_trivial(Saturn *s, SaturnHle *h);
int saturn_hle_sys_region(Saturn *s, SaturnHle *h);
int saturn_hle_sys_getsysck(Saturn *s, SaturnHle *h);
int saturn_hle_sys_public_init(Saturn *s, SaturnHle *h);
int saturn_hle_sys_public_font(Saturn *s, SaturnHle *h);
int saturn_hle_sys_public_text(Saturn *s, SaturnHle *h);
int saturn_hle_sys_public_reset(Saturn *s, SaturnHle *h);
int saturn_hle_sys_execdmp(Saturn *s, SaturnHle *h);
int saturn_hle_sys_lzss(Saturn *s, SaturnHle *h);

int saturn_hle_sys_getscuim(Saturn *s, SaturnHle *h);
int saturn_hle_sys_reset_priority(Saturn *s, SaturnHle *h);
int saturn_hle_sys_init_helper(Saturn *s, SaturnHle *h);
int saturn_hle_svc_vblank(Saturn *s, SaturnHle *h);
int saturn_hle_per_init(Saturn *s, SaturnHle *h);
int saturn_hle_per_entry(Saturn *s, SaturnHle *h);
int saturn_hle_bup_entry(Saturn *s, SaturnHle *h);
int saturn_hle_sys_none(Saturn *s, SaturnHle *h);
int saturn_hle_cd_chkmpeg(Saturn *s, SaturnHle *h);
int saturn_hle_cd_disc_auth(Saturn *s, SaturnHle *h);
int saturn_hle_cd_disc_auth_wait(Saturn *s, SaturnHle *h);
int saturn_hle_cd_ip_start(Saturn *s, SaturnHle *h);
int saturn_hle_cd_ip_poll(Saturn *s, SaturnHle *h);
int saturn_hle_cd_ip_check(Saturn *s, SaturnHle *h);
int saturn_hle_cd_ip_ready(Saturn *s, SaturnHle *h);
int saturn_hle_cd_start_disc(Saturn *s, SaturnHle *h);
int saturn_hle_cd_first_file_start(Saturn *s, SaturnHle *h);
int saturn_hle_cd_first_file(Saturn *s, SaturnHle *h);
int saturn_hle_cd_load_first(Saturn *s, SaturnHle *h);
int saturn_hle_cd_drive_reset(Saturn *s, SaturnHle *h);
int saturn_hle_cd_mpeg_rom(Saturn *s, SaturnHle *h);

int saturn_hle_smpc_boot(Saturn *s, SaturnHle *h);
int saturn_hle_sound_boot_state(Saturn *s, SaturnHle *h);
int saturn_hle_devices_boot(Saturn *s, SaturnHle *h);
int saturn_hle_disc_starts(const SaturnImage *image);
int saturn_hle_boot_load_disc(Saturn *s, const SaturnImage *image, uint32_t *entry, uint32_t *stack);
void saturn_hle_boot_tick(Saturn *s);

/* Specific legacy service handler wrappers. */
int saturn_hle_svc_legacy_420(Saturn *s, SaturnHle *h);
int saturn_hle_svc_legacy_1cf4(Saturn *s, SaturnHle *h);
/* Address of the default VBlank-in handler (vector 64): it moved between the console areas. */
static inline uint32_t saturn_hle_vblank_handler(const SaturnHleProfileDesc *p) { return p->area == 'J' ? 0x1ca4u : 0x1cf4u; }
int saturn_hle_svc_legacy_wram_646(Saturn *s, SaturnHle *h);

uint8_t saturn_hle_glyph_row(unsigned c, unsigned row);   /* authored 8 x 16 font, bit 7 = left dot */

#endif
