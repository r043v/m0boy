#include "saturn_hle_internal.h"
#include "saturn_devices.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define HLE_TRIVIAL 1u

/*
 * The complete published service map.  ROM addresses are low-memory entry
 * points; WRAM aliases are the small jump-table entries the BIOS leaves in the
 * work area.  Every published slot resolves to one of these records or to a
 * generated stub/data entry in saturn_hle_mem.c.
 */
static const HleService k_services[] = {
    { 0x00000000u, "rom_reset_vector", NULL, 0 },
    { 0x000002acu, "sub_02AC_fill", saturn_hle_sys_fill, 0 },
    { 0x000002bcu, "sub_02BC_copy", saturn_hle_sys_copy, 0 },
    { 0x00000350u, "sub_0350_ist_clear", saturn_hle_sys_clear_ist, 0 },
    { 0x00000354u, "SYS_GETSYSCK", saturn_hle_sys_getsysck, 0 },
    { 0x00000360u, "public_init", saturn_hle_sys_public_init, 0 },
    { 0x00000364u, "public_font", saturn_hle_sys_public_font, 0 },
    { 0x00000368u, "public_text", saturn_hle_sys_public_text, 0 },
    { 0x0000036cu, "public_soft_reset", saturn_hle_sys_public_reset, 0 },
    { 0x00000370u, "public_lzss", saturn_hle_sys_lzss, 0 },
    { 0x00000374u, "public_none", saturn_hle_sys_none, 0 },
    { 0x00000420u, "nmi_return", saturn_hle_svc_legacy_420, 0 },
    { 0x000004c8u, "SYS_CHGSYSCK", saturn_hle_sys_chgsysck, 0 },
    { 0x00001800u, "SYS_INITSCU", saturn_hle_sys_initscu, 0 },
    { 0x0000186cu, "SYS_EXECDMP", saturn_hle_sys_execdmp, 0 },
    { 0x00001874u, "sub_1874_ip_ready", saturn_hle_cd_ip_ready, 0 },
    { 0x000018a8u, "sub_18A8_start_disc", saturn_hle_cd_start_disc, 0 },
    { 0x000018feu, "sub_18FE_first_file_start", saturn_hle_cd_first_file_start, 0 },
    { 0x00001904u, "sub_1904_ip_start", saturn_hle_cd_ip_start, 0 },
    { 0x00001912u, "sub_1912_ip_poll", saturn_hle_cd_ip_poll, 0 },
    { 0x00001a18u, "sub_1A18_player", saturn_hle_sys_execdmp, 0 },
    { 0x00001a3cu, "sub_1A3C_ip_check", saturn_hle_cd_ip_check, 0 },
    { 0x00001c90u, "sub_1C90_load_first", saturn_hle_cd_load_first, 0 },
    { 0x00001c40u, "sub_1C40_load_first_jp", saturn_hle_cd_load_first, 0 },
    { 0x00001cf4u, "default_scu_handler", saturn_hle_svc_legacy_1cf4, 0 },
    { 0x00001ca4u, "default_scu_handler_jp", saturn_hle_svc_legacy_1cf4, 0 },
    { 0x00002650u, "sub_2650_drive_reset", saturn_hle_cd_drive_reset, 0 },
    { 0x00001da0u, "sub_1DA0_drive_reset_jp", saturn_hle_cd_drive_reset, 0 },
    { 0x00002f48u, "sub_2F48_first_file", saturn_hle_cd_first_file, 0 },
    { 0x000026a8u, "sub_26A8_first_file_jp", saturn_hle_cd_first_file, 0 },
    { 0x000030dcu, "sub_30DC_disc_auth", saturn_hle_cd_disc_auth, 0 },
    { 0x00002806u, "sub_2806_disc_auth_jp", saturn_hle_cd_disc_auth, 0 },
    { 0x00003126u, "sub_3126_disc_auth_wait", saturn_hle_cd_disc_auth_wait, 0 },
    { 0x0000284au, "sub_284A_disc_auth_wait_jp", saturn_hle_cd_disc_auth_wait, 0 },
    { 0x00003174u, "SYS_CHKMPEG", saturn_hle_cd_chkmpeg, 0 },
    { 0x00002898u, "SYS_CHKMPEG_jp", saturn_hle_cd_chkmpeg, 0 },
    { 0x000031f4u, "sub_31F4_mpeg_rom", saturn_hle_cd_mpeg_rom, 0 },
    { 0x00002924u, "sub_2924_mpeg_rom_jp", saturn_hle_cd_mpeg_rom, 0 },
    { 0x0007d600u, "PER_Init", saturn_hle_per_init, 0 },
    { 0x0007d660u, "PER_Entry", saturn_hle_per_entry, 0 },
    { 0x0007d700u, "BUP_entry0", saturn_hle_bup_entry, 0 },
    { 0x0007d702u, "BUP_SelPart", saturn_hle_bup_entry, 0 },
    { 0x0007d704u, "BUP_Format", saturn_hle_bup_entry, 0 },
    { 0x0007d706u, "BUP_Stat", saturn_hle_bup_entry, 0 },
    { 0x0007d708u, "BUP_Write", saturn_hle_bup_entry, 0 },
    { 0x0007d70au, "BUP_Read", saturn_hle_bup_entry, 0 },
    { 0x0007d70cu, "BUP_Delete", saturn_hle_bup_entry, 0 },
    { 0x0007d70eu, "BUP_Dir", saturn_hle_bup_entry, 0 },
    { 0x0007d710u, "BUP_Verify", saturn_hle_bup_entry, 0 },
    { 0x0007d712u, "BUP_GetDate", saturn_hle_bup_entry, 0 },
    { 0x0007d714u, "BUP_SetDate", saturn_hle_bup_entry, 0 },
    { 0x0007d716u, "BUP_entry11", saturn_hle_bup_entry, 0 },
    /* Work-area service aliases (the BIOS jump table points at these). */
    { 0x060006b0u, "work_06B0", saturn_hle_sys_init_helper, 0 },
    { 0x06000774u, "SYS_GETUINT", saturn_hle_sys_getuint, 0 },
    { 0x0600077cu, "SYS_GETSINT", saturn_hle_sys_getuint_default, 0 },
    { 0x06000784u, "SYS_SETSINT", saturn_hle_sys_setuint, 0 },
    { 0x06000794u, "SYS_SETUINT", saturn_hle_sys_setuint_default, 0 },
    { 0x060007b0u, "SYS_SETSCUIM", saturn_hle_sys_setscuim, 0 },
    { 0x060007c0u, "SYS_CHGSCUIM", saturn_hle_sys_chgscuim, 0 },
    { 0x060007f0u, "SYS_TASSEM", saturn_hle_sys_tassem, 0 },
    { 0x060007feu, "SYS_CLRSEM", saturn_hle_sys_clrsem, 0 },
    { 0x06000810u, "SYS_CHGUIPR", saturn_hle_sys_chguipr, 0 },
    { 0x0600082cu, "sub_082C_default_priority", saturn_hle_sys_reset_priority, 0 },
    { 0x060007a8u, "SYS_GETSCUIM", saturn_hle_sys_getscuim, 0 },
    { 0x06000900u, "sub_0900_scu_dispatch", NULL, 0 },
};

static const unsigned k_service_count = (unsigned)(sizeof k_services / sizeof k_services[0]);

static uint32_t canonical_pc(const Saturn *s, uint32_t pc)
{
    if (pc < 0x40000000u) return saturn_physical(pc);
    (void)s;
    return pc;
}

static const HleService *find_service(const Saturn *s, uint32_t pc)
{
    const uint32_t key = canonical_pc(s, pc);
    for (unsigned i = 0; i < k_service_count; i++) {
        if (k_services[i].address != key || !k_services[i].handler) continue;
        if (key < 0x80000u || (key >= 0x060006b0u && key <= 0x0600082cu))
            return &k_services[i];
    }
    return NULL;
}

SaturnHle *saturn_hle_ensure(Saturn *s)
{
    if (!s) return NULL;
    if (!s->hle) {
        s->hle = calloc(1, sizeof *s->hle);
        if (!s->hle) return NULL;
        s->hle->runtime = s;
        s->hle->profile = saturn_hle_profile_for(SATURN_BIOS_US_100A);
    }
    s->hle->runtime = s;
    if (!s->hle->profile) s->hle->profile = saturn_hle_profile_for(SATURN_BIOS_US_100A);
    return s->hle;
}

int saturn_hle_shell_entered(const Saturn *s)
{
    return s && s->hle && s->hle->shell_entered;
}

int saturn_hle_active(const Saturn *s)
{
    return s && s->hle && s->hle->active && !s->bios;
}

void saturn_hle_reset_state(Saturn *s)
{
    SaturnHle *h = saturn_hle_ensure(s);
    if (!h) return;
    const SaturnHleProfileDesc *p = h->profile_set ? h->profile : saturn_hle_profile_for(SATURN_BIOS_US_100A);
    h->profile = p;
    h->image = NULL;
    h->active = 1;
    h->seeded = 0;
    h->booted = 0;
    h->shell_entered = 0;
    h->relaunch = 0;
    h->profile_set = 0;
    h->warnings = 0;
    h->clock_wait = getenv("SATURN_CLOCK_WAIT") && atoi(getenv("SATURN_CLOCK_WAIT")) != 0;
    h->mpeg_present = p->mpeg_present || (getenv("DEEPEEL_HLE_MPEG") && atoi(getenv("DEEPEEL_HLE_MPEG")) != 0);
    h->current = NULL;
    h->current_pc = 0;
    h->unknown_words = 0;
    h->service_calls = h->unknown_fetches = h->unknown_reads = h->trivial_calls = h->events = 0;
    h->default_r5 = 0;
    h->wait_pc = 0;
    h->boot_full = 0;
    h->boot_phase = 0;
    h->boot_frame = 0;
    h->synth_mask = 0; h->mix_box_valid = 0;
    memset(h->synth_step, 0, sizeof h->synth_step);
    memset(h->synth_bank, 0, sizeof h->synth_bank);
    memset(h->synth_song, 0, sizeof h->synth_song);
    memset(h->synth_note_at, 0, sizeof h->synth_note_at);
    memset(h->synth_delay_l, 0, sizeof h->synth_delay_l);
    memset(h->synth_delay_r, 0, sizeof h->synth_delay_r);
    h->synth_delay_at = 0;
    h->synth_map = -1;
    memset(h->synth_tone_mixer, 0xff, sizeof h->synth_tone_mixer);
    memset(h->seq_notes, 0, sizeof h->seq_notes);
    memset(h->seq_vel, 0, sizeof h->seq_vel);
    memset(h->seq_count, 0, sizeof h->seq_count);
    memset(h->seq_program, 0, sizeof h->seq_program);
    memset(h->tone_valid, 0, sizeof h->tone_valid);
    memset(h->tone_mix_send, 0, sizeof h->tone_mix_send);
    memset(h->tone_mix_pan, 0, sizeof h->tone_mix_pan);
    memset(h->tone_mix_route, 0, sizeof h->tone_mix_route);
    memset(h->tone_direct_valid, 0, sizeof h->tone_direct_valid);
    memset(h->tone_direct_send, 0, sizeof h->tone_direct_send);
    memset(h->tone_direct_pan, 0, sizeof h->tone_direct_pan);
    memset(h->tone_vl_present, 0, sizeof h->tone_vl_present);
    memset(h->tone_vl_point, 0, sizeof h->tone_vl_point);
    memset(h->tone_vl_level, 0, sizeof h->tone_vl_level);
    memset(h->tone_base_note, 0, sizeof h->tone_base_note);
    memset(h->tone_fine, 0, sizeof h->tone_fine);
    memset(h->tone_wave_valid, 0, sizeof h->tone_wave_valid);
    memset(h->tone_wave_start, 0, sizeof h->tone_wave_start);
    memset(h->tone_wave_lsa, 0, sizeof h->tone_wave_lsa);
    memset(h->tone_wave_lea, 0, sizeof h->tone_wave_lea);
    memset(h->tone_wave_ctrl, 0, sizeof h->tone_wave_ctrl);
    memset(h->tone_peg_present, 0, sizeof h->tone_peg_present);
    memset(h->tone_peg, 0, sizeof h->tone_peg);
    memset(h->tone_plfo_present, 0, sizeof h->tone_plfo_present);
    memset(h->tone_plfo, 0, sizeof h->tone_plfo);
    memset(&h->boot_entry_cpu, 0, sizeof h->boot_entry_cpu);
}

void saturn_hle_destroy(Saturn *s)
{
    if (!s || !s->hle) return;
    free(s->hle);
    s->hle = NULL;
}

uint32_t saturn_hle_read32(const Saturn *s, uint32_t addr)
{
    return (uint32_t)saturn_peek(s, addr) << 24 | (uint32_t)saturn_peek(s, addr + 1) << 16 |
           (uint32_t)saturn_peek(s, addr + 2) << 8 | saturn_peek(s, addr + 3);
}

void saturn_hle_write32(Saturn *s, uint32_t addr, uint32_t value)
{
    for (unsigned i = 0; i < 4; i++) saturn_poke(s, addr + i, (uint8_t)(value >> (24 - 8 * i)));
}

void saturn_hle_fill(Saturn *s, uint32_t addr, uint32_t count, uint8_t value)
{
    for (uint32_t i = 0; i < count; i++) saturn_bus_write(s, addr + i, 1, value);
}

int saturn_hle_service_at(const Saturn *s, uint32_t pc)
{
    if (!s || !s->hle || !s->hle->active || s->bios) return 0;
    const uint32_t key = canonical_pc(s, pc);
    if (key >= 0x80000u && (key < 0x060006b0u || key > 0x0600082cu)) return 0;
    return find_service(s, pc) != NULL;
}

const char *saturn_hle_service_name(const Saturn *s, uint32_t pc)
{
    const HleService *svc = find_service(s, pc);
    return svc ? svc->name : NULL;
}

int saturn_hle_dispatch(Saturn *s, uint32_t pc)
{
    SaturnHle *h = saturn_hle_ensure(s);
    if (!h || !h->active || s->bios) return 0;
    const HleService *svc = find_service(s, pc);
    if (!svc || !svc->handler) return 0;
    SaturnCpu *c = &s->sh->cpu;
    h->current = svc;
    h->current_pc = canonical_pc(s, pc);
    h->service_calls++;
    if (svc->flags & HLE_TRIVIAL) h->trivial_calls++;
    if (s->owed) saturn_flush(s);
    int ret = svc->handler(s, h);
    if (ret == HLE_RETURN_NORMAL) c->pc = c->pr;
    /* Charge the bus transfers and the service step itself, preserving device events. */
    unsigned elapsed = 1u + s->extra_cycles;
    s->extra_cycles = 0;
    while (elapsed) {
        const unsigned next = saturn_next_event(s);
        const unsigned step = elapsed < next ? elapsed : next;
        saturn_devices_tick(s, step);
        elapsed -= step;
        h->events++;
    }
    s->deadline = 0;
    h->current = NULL;
    {
        static int log = -1;
        if (log < 0) log = getenv("DEEPEEL_SAT_HLELOG") != NULL;
        if (log && ret != HLE_RETURN_WAIT) fprintf(stderr, "hle svc=%s pc=%08x pr=%08x r0=%08x r4=%08x r5=%08x r6=%08x r7=%08x\n",
                         svc->name, h->current_pc, c->pr, c->r[0], c->r[4], c->r[5], c->r[6], c->r[7]);
    }
    return 1;
}

void saturn_hle_stats(const Saturn *s, SaturnHleStats *out)
{
    if (!out) return;
    memset(out, 0, sizeof *out);
    if (!s || !s->hle) return;
    out->service_calls = s->hle->service_calls;
    out->unknown_fetches = s->hle->unknown_fetches;
    out->unknown_reads = s->hle->unknown_reads;
    out->trivial_calls = s->hle->trivial_calls;
    out->events = s->hle->events;
}

unsigned saturn_hle_inventory_gaps(Saturn *s)
{
    SaturnHle *h = saturn_hle_ensure(s);
    if (!h || !h->seeded) return 1;
    unsigned gaps = 0;
    for (unsigned i = 0; i < k_service_count; i++) {
        if (k_services[i].address == 0 || k_services[i].address == 0x06000900u) continue;
        if (!k_services[i].handler) gaps++;
        else if (!saturn_hle_service_at(s, k_services[i].address)) gaps++;
    }
    return gaps;
}
