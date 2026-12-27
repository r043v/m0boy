#include "saturn_hle_internal.h"

#include <string.h>

/*
 * Generated sound-driver state at the BIOS hand-off.  The memory map follows
 * the published Sound Driver System Interface:
 *   $400 system interface table (points at $440, $400..$40F, $500, $600)
 *   $412 system interface work pointer ($480)
 *   $440 system information table (program/map/work regions)
 *   $480 system interface work (timing flag at $4A0, control at $4A1)
 *   $700 host interface work (8 command blocks of 16 bytes, status at $780)
 * The MC68EC000 runs a small program generated here from the documented
 * command contract; no byte of a BIOS sound driver is embedded.
 */
#define SND_SYSINFO_TABLE 0x440u
#define SND_SYSIF_WORK 0x480u
#define SND_HOST_WORK 0x700u
#define SND_HOST_STATUS 0x780u
#define SND_PROGRAM_START 0x1000u
#define SND_TIMING_FLAG 0x4a0u
#define SND_CONTROL_WORD 0x4a1u

static void sound_put32(uint8_t *ram, unsigned at, uint32_t value)
{
    for (unsigned i = 0; i < 4; i++)
        ram[at + i] = (uint8_t)(value >> (24 - 8 * i));
}

/* Tiny symbolic emitter for the generated 68000 program. */
typedef struct SoundAsm {
    uint8_t bytes[1024];
    unsigned length;
    struct { unsigned at; } fix[64];
    unsigned fixes;
} SoundAsm;

static void asm16(SoundAsm *a, uint16_t value)
{
    a->bytes[a->length++] = (uint8_t)(value >> 8);
    a->bytes[a->length++] = (uint8_t)value;
}

static void asm32(SoundAsm *a, uint32_t value)
{
    asm16(a, (uint16_t)(value >> 16));
    asm16(a, (uint16_t)value);
}

/* 16-bit displacement branch whose target is already known (backward). */
static void asm_branch(SoundAsm *a, uint16_t opcode, unsigned target)
{
    const unsigned at = a->length;
    asm16(a, opcode);
    const int disp = (int)target - (int)(at + 2u);
    asm16(a, (uint16_t)disp);
}

/* 16-bit displacement branch with a forward target to patch later. */
static unsigned asm_branch_forward(SoundAsm *a, uint16_t opcode)
{
    asm16(a, opcode);
    const unsigned fix = a->fixes++;
    a->fix[fix].at = a->length;
    asm16(a, 0);
    return fix;
}

static void asm_resolve(SoundAsm *a, unsigned fix, unsigned target)
{
    const unsigned at = a->fix[fix].at;
    const int disp = (int)target - (int)at;
    a->bytes[at] = (uint8_t)((uint16_t)disp >> 8);
    a->bytes[at + 1] = (uint8_t)disp;
}

static void asm_voice_call(SoundAsm *a, uint8_t mode, unsigned set_voice, unsigned done)
{
    asm16(a, 0x122e); asm16(a, 0x0002);      /* move.b 2(a6),d1 */
    asm16(a, (uint16_t)(0x7400u | mode));    /* moveq #mode,d2 */
    asm_branch(a, 0x6100, set_voice);        /* bsr.w set_voice */
    asm_branch(a, 0x6000, done);             /* bra.w done */
}

/* Build the 68000 driver program; returns its length, 0 on overflow. */
static unsigned sound_program_build(uint8_t *out, unsigned cap)
{
    SoundAsm a;
    memset(&a, 0, sizeof a);

    const unsigned l_scan = a.length;
    asm16(&a, 0x4df9); asm32(&a, SND_HOST_WORK);        /* lea $700.l,a6 */
    asm16(&a, 0x7e07);                                  /* moveq #7,d7 */
    const unsigned l_block = a.length;
    asm16(&a, 0x1016);                                  /* move.b (a6),d0 */
    const unsigned f_zero = asm_branch_forward(&a, 0x6700); /* beq.w advance */
    /* Dispatch documented commands; unknown codes are acknowledged and cleared. */
    static const struct { uint8_t command; uint8_t handler; } dispatch[] = {
        { 0x01, 0 }, { 0x02, 1 }, { 0x03, 2 }, { 0x04, 3 },
        { 0x06, 4 }, { 0x10, 4 }, { 0x0d, 4 }, { 0x08, 5 }, { 0x05, 10 },
        { 0x0e, 11 }, { 0x83, 12 }, { 0x87, 13 }, { 0x88, 14 },
        { 0x80, 6 }, { 0x81, 7 }, { 0x82, 8 }, { 0x89, 9 },
    };
    unsigned fix_dispatch[sizeof dispatch / sizeof dispatch[0]];
    for (unsigned i = 0; i < sizeof dispatch / sizeof dispatch[0]; i++) {
        asm16(&a, 0x0c00); asm16(&a, dispatch[i].command); /* cmpi.b #code,d0 */
        fix_dispatch[i] = asm_branch_forward(&a, 0x6700);
    }
    const unsigned f_default = asm_branch_forward(&a, 0x6000); /* default: done_block */
    const unsigned l_done = a.length;
    asm_resolve(&a, f_default, l_done);
    asm16(&a, 0x4216);                                  /* clr.b (a6) */
    const unsigned l_advance = a.length;
    asm16(&a, 0x4dee); asm16(&a, 0x0010);               /* lea 16(a6),a6 */
    asm_branch(&a, 0x51cf, l_block);                    /* dbra d7, block loop */
    /* Timing-flag handshake: after scanning blocks 1..8 return the flag to 0. */
    asm16(&a, 0x1238); asm16(&a, SND_TIMING_FLAG);      /* move.b $4a0.w,d1 */
    asm16(&a, 0x0241); asm16(&a, 0x007f);               /* andi.w #$7f,d1 */
    asm16(&a, 0x11c1); asm16(&a, SND_TIMING_FLAG);      /* move.b d1,$4a0.w */
    asm_branch(&a, 0x6000, l_scan);                     /* bra.w scan */
    asm_resolve(&a, f_zero, l_advance);

    const unsigned l_set_voice = a.length;
    asm16(&a, 0x0241); asm16(&a, 0x0007);               /* andi.w #7,d1 */
    asm16(&a, 0xd241);                                  /* add.w d1,d1 */
    asm16(&a, 0x45f8); asm16(&a, SND_HOST_STATUS);      /* lea $780.w,a2 */
    asm16(&a, 0xd4c1);                                  /* adda.w d1,a2 */
    asm16(&a, 0x1482);                                  /* move.b d2,(a2) */
    asm16(&a, 0x422a); asm16(&a, 0x0001);               /* clr.b 1(a2) */
    asm16(&a, 0x4e75);                                  /* rts */

    const unsigned l_play = a.length;
    asm16(&a, 0x122e); asm16(&a, 0x0002);      /* move.b 2(a6),d1 */
    asm16(&a, 0x7401);                          /* moveq #1,d2 */
    asm_branch(&a, 0x6100, l_set_voice);       /* bsr.w set_voice */
    asm16(&a, 0x122e); asm16(&a, 0x0002);      /* move.b 2(a6),d1 */
    asm16(&a, 0x0241); asm16(&a, 0x0007);      /* andi.w #7,d1 */
    asm16(&a, 0xd241); asm16(&a, 0xd241);      /* add.w d1,d1 twice */
    asm16(&a, 0x45f9); asm32(&a, 0x0000b128u); /* lea $b128.l,a2 */
    asm16(&a, 0xd4c1);                          /* adda.w d1,a2 */
    asm16(&a, 0x142e); asm16(&a, 0x0003);      /* move.b 3(a6),d2 */
    asm16(&a, 0x1542); asm16(&a, 0x0000);      /* move.b d2,(a2) */
    asm16(&a, 0x142e); asm16(&a, 0x0004);      /* move.b 4(a6),d2 */
    asm16(&a, 0x1542); asm16(&a, 0x0001);      /* move.b d2,1(a2) */
    asm16(&a, 0x142e); asm16(&a, 0x0005);      /* move.b 5(a6),d2 */
    asm16(&a, 0x1542); asm16(&a, 0x0002);      /* move.b d2,2(a2) */
    asm_branch(&a, 0x6000, l_done);
    const unsigned l_stop = a.length;
    asm_voice_call(&a, 0x00, l_set_voice, l_done);
    const unsigned l_pause = a.length;
    asm_voice_call(&a, 0x04, l_set_voice, l_done);
    const unsigned l_continue = a.length;
    asm_voice_call(&a, 0x01, l_set_voice, l_done);

    const unsigned l_stopall = a.length;
    asm16(&a, 0x45f8); asm16(&a, SND_HOST_STATUS);      /* lea $780.w,a2 */
    asm16(&a, 0x7407);                                  /* moveq #7,d2 */
    const unsigned l_stoploop = a.length;
    asm16(&a, 0x4252);                                  /* clr.w (a2) */
    asm16(&a, 0x548a);                                  /* addq.l #2,a2 */
    asm_branch(&a, 0x51ca, l_stoploop);                 /* dbra d2, stoploop */
    asm_branch(&a, 0x6000, l_done);

    /* 08 map change: P1 area-map number goes to the $B153 mailbox; the HLE
       parses the documented 8-byte map-info units into CRNT work $500. */
    const unsigned l_map = a.length;
    asm16(&a, 0x122e); asm16(&a, 0x0002);               /* move.b 2(a6),d1 */
    asm16(&a, 0x45f9); asm32(&a, 0x0000b153u);          /* lea $b153.l,a2 */
    asm16(&a, 0x1481);                                  /* move.b d1,(a2) */
    asm_branch(&a, 0x6000, l_done);

    /* 80 CD-DA level: EFSDL[7:5] of SCSP slots 16/17 at $100217/$100237. */
    const unsigned l_cdda_level = a.length;
    for (unsigned slot = 0; slot < 2; slot++) {
        asm16(&a, 0x45f9); asm32(&a, 0x00100217u + slot * 0x20u); /* lea slot.l,a2 */
        asm16(&a, 0x1612);                              /* move.b (a2),d3 */
        asm16(&a, 0x0243); asm16(&a, 0x001f);           /* andi.w #$1f,d3 */
        asm16(&a, 0x122e); asm16(&a, (uint16_t)(2 + slot)); /* move.b P(a6),d1 */
        asm16(&a, 0x0241); asm16(&a, 0x00e0);           /* andi.w #$e0,d1 */
        asm16(&a, 0x8641);                              /* or.w d1,d3 */
        asm16(&a, 0x1483);                              /* move.b d3,(a2) */
    }
    asm_branch(&a, 0x6000, l_done);

    /* 81 CD-DA pan: EFPAN[4:0] of the same slots. */
    const unsigned l_cdda_pan = a.length;
    for (unsigned slot = 0; slot < 2; slot++) {
        asm16(&a, 0x45f9); asm32(&a, 0x00100217u + slot * 0x20u);
        asm16(&a, 0x1612);
        asm16(&a, 0x0243); asm16(&a, 0x00e0);
        asm16(&a, 0x122e); asm16(&a, (uint16_t)(2 + slot));
        asm16(&a, 0x0241); asm16(&a, 0x001f);
        asm16(&a, 0x8641);
        asm16(&a, 0x1483);
    }
    asm_branch(&a, 0x6000, l_done);

    /* 82 total volume: master level low nibble at SCSP $100401. */
    const unsigned l_volume = a.length;
    asm16(&a, 0x45f9); asm32(&a, 0x00100401u);
    asm16(&a, 0x1612);
    asm16(&a, 0x0243); asm16(&a, 0x00f0);
    asm16(&a, 0x122e); asm16(&a, 0x0002);
    asm16(&a, 0x0241); asm16(&a, 0x000f);
    asm16(&a, 0x8641);
    asm16(&a, 0x1483);
    asm_branch(&a, 0x6000, l_done);

    /* 05 sequence volume: mailbox at $B120 + P1 (0..7) receives P2 (0..127). */
    const unsigned l_seqvol = a.length;
    asm16(&a, 0x122e); asm16(&a, 0x0002);               /* move.b 2(a6),d1 */
    asm16(&a, 0x0241); asm16(&a, 0x0007);               /* andi.w #7,d1 */
    asm16(&a, 0x45f9); asm32(&a, 0x0000b120u);          /* lea $b120.l,a2 */
    asm16(&a, 0xd4c1);                                  /* adda.w d1,a2 */
    asm16(&a, 0x142e); asm16(&a, 0x0003);               /* move.b 3(a6),d2 */
    asm16(&a, 0x1482);                                  /* move.b d2,(a2) */
    asm_branch(&a, 0x6000, l_done);

    /* 0E sequence pan: $B148 + P1 receives P2. */
    const unsigned l_seqpan = a.length;
    asm16(&a, 0x122e); asm16(&a, 0x0002);      /* move.b 2(a6),d1 */
    asm16(&a, 0x0241); asm16(&a, 0x0007);      /* andi.w #7,d1 */
    asm16(&a, 0x45f9); asm32(&a, 0x0000b148u); /* lea $b148.l,a2 */
    asm16(&a, 0xd4c1);                          /* adda.w d1,a2 */
    asm16(&a, 0x142e); asm16(&a, 0x0003);      /* move.b 3(a6),d2 */
    asm16(&a, 0x1482);                          /* move.b d2,(a2) */
    asm_branch(&a, 0x6000, l_done);

    /* 83/87/88 effect/mixer/mixer parameter: P1 stored in $B151/$B150/$B152. */
    static const struct { unsigned addr; } global_cmds[] = { {0x0000b151u}, {0x0000b150u}, {0x0000b152u} };
    unsigned l_gcmd[3];
    for (unsigned g = 0; g < 3u; g++) {
        l_gcmd[g] = a.length;
        asm16(&a, 0x122e); asm16(&a, 0x0002);  /* move.b 2(a6),d1 */
        asm16(&a, 0x45f9); asm32(&a, global_cmds[g].addr); /* lea addr.l,a2 */
        asm16(&a, 0x1481);                      /* move.b d1,(a2) */
        asm_branch(&a, 0x6000, l_done);
    }

    /* 89 hardware check: memory check result word at $418. */
    const unsigned l_check = a.length;
    asm16(&a, 0x122e); asm16(&a, 0x0002);               /* move.b 2(a6),d1 */
    asm16(&a, 0x0c01); asm16(&a, 0x0001);               /* cmpi.b #1,d1 */
    const unsigned f_fail = asm_branch_forward(&a, 0x6200); /* bhi.w fail */
    asm16(&a, 0x31fc); asm16(&a, 0x8000); asm16(&a, 0x0418); /* move.w #$8000,$418.w */
    asm_branch(&a, 0x6000, l_done);
    const unsigned l_fail = a.length;
    asm16(&a, 0x31fc); asm16(&a, 0x7fff); asm16(&a, 0x0418);
    asm_branch(&a, 0x6000, l_done);
    asm_resolve(&a, f_fail, l_fail);

    const unsigned labels[15] = {
        l_play, l_stop, l_pause, l_continue, l_stopall, l_map,
        l_cdda_level, l_cdda_pan, l_volume, l_check, l_seqvol,
        l_seqpan, l_gcmd[0], l_gcmd[1], l_gcmd[2],
    };
    for (unsigned i = 0; i < sizeof dispatch / sizeof dispatch[0]; i++)
        asm_resolve(&a, fix_dispatch[i], labels[dispatch[i].handler]);

    if (a.fixes > sizeof a.fix / sizeof a.fix[0] || a.length > cap) return 0;
    memcpy(out, a.bytes, a.length);
    return a.length;
}

void saturn_hle_sound_started(Saturn *s)
{
    SaturnHle *h = s ? s->hle : NULL;
    if (!h) return;
    uint8_t program[1024];
    const unsigned size = sound_program_build(program, sizeof program);
    const uint8_t *entry = s->state.sound + 4;
    h->game_sound = !size || ((uint32_t)entry[0] << 24 | (uint32_t)entry[1] << 16 | (uint32_t)entry[2] << 8 | entry[3]) != SND_PROGRAM_START ||
                    memcmp(s->state.sound + SND_PROGRAM_START, program, size) != 0;
    if (!h->game_sound) return;
    for (unsigned voice = 0; voice < 8u; voice++)   /* its voices stop with it */
        if (h->synth_mask >> voice & 1u) {
            s->state.scsp[voice * 0x20u] &= (uint8_t)~0x08u;
            s->state.snd.slot_on &= ~(1u << voice);
        }
    h->synth_mask = 0;
}

int saturn_hle_sound_synthesis(const Saturn *s)
{
    return s->hle && !s->hle->game_sound && saturn_hle_active(s);
}

int saturn_hle_sound_boot_state(Saturn *s, SaturnHle *h)
{
    uint8_t *ram = s->state.sound;
    memset(ram + SND_SYSINFO_TABLE, 0, 0x1000u - SND_SYSINFO_TABLE);

    uint8_t program[1024];
    const unsigned program_size = sound_program_build(program, sizeof program);
    if (!program_size) return 0;
    memcpy(ram + SND_PROGRAM_START, program, program_size);

    /* 68000 reset vectors: stack in sound RAM, entry in the declared program
       area ($1000). */
    sound_put32(ram, 0x00, 0x0000a000u);
    sound_put32(ram, 0x04, SND_PROGRAM_START);

    /* System interface table pointers, observed on US 1.00a (frame 73). */
    sound_put32(ram, 0x400, SND_SYSINFO_TABLE);
    sound_put32(ram, 0x404, SND_HOST_WORK);
    sound_put32(ram, 0x408, 0x00000500u);
    sound_put32(ram, 0x40c, 0x00000600u);
    sound_put32(ram, 0x412, SND_SYSIF_WORK);
    sound_put32(ram, SND_SYSINFO_TABLE + 0x00, 0x00001000u);
    sound_put32(ram, SND_SYSINFO_TABLE + 0x04, 0x00005000u);
    sound_put32(ram, SND_SYSINFO_TABLE + 0x08, 0x0000a000u);
    sound_put32(ram, SND_SYSINFO_TABLE + 0x0c, 0x00001000u);
    sound_put32(ram, SND_SYSINFO_TABLE + 0x10, 0x00006000u);
    sound_put32(ram, SND_SYSINFO_TABLE + 0x14, 0x00004000u);

    /* Host interface starts idle. */
    ram[SND_TIMING_FLAG] = 0;
    ram[SND_CONTROL_WORD] = 0;
    memset(ram + SND_HOST_WORK, 0, 0x100u);

    /* Eight generated 32-sample waveforms at $B200, volume mailbox $B120,
       bank/song/priority $B128.., pan $B148.., effect/mixer $B150.. and the
       SCSP master level ($401 low nibble). */
    for (unsigned wave = 0; wave < 8u; wave++) {
        unsigned lcg = 0x12345u + wave * 0x9e37u;
        for (unsigned i = 0; i < 32u; i++) {
            const int tri = ((i < 16u ? (int)i : 31 - (int)i) - 8) * 0x1000;
            int sample;
            switch (wave) {
            case 0: sample = tri; break;
            case 1: sample = i < 16u ? 0x6000 : -0x6000; break;
            case 2: sample = (int)(i * 0x4000u / 31u) - 0x8000; break;
            case 3: sample = i < 8u ? 0x7000 : -0x2000; break;
            case 4: sample = (int)((tri * 3) / 4) + (i < 16u ? 0x1000 : -0x1000); break;
            case 5: lcg = lcg * 1664525u + 1013904223u; sample = (int)(int16_t)(lcg >> 16); break;
            case 6: sample = ((i / 4u) & 1u) ? 0x5000 : -0x5000; break;
            default: sample = (int)(0x8000u - i * 0x4000u / 31u); break;
            }
            const uint32_t at = 0xb200u + (wave * 32u + i) * 2u;
            ram[at] = (uint8_t)((uint16_t)sample >> 8);
            ram[at + 1u] = (uint8_t)(uint16_t)sample;
        }
    }
    /* Generated sequence bank table at $C000: 16 banks x 16 songs x 4 steps
       of semitone indices, deterministically derived (no BIOS data). */
    for (unsigned bank = 0; bank < 16u; bank++)
        for (unsigned song = 0; song < 16u; song++)
            for (unsigned step = 0; step < 4u; step++)
                ram[0xc000u + (bank * 16u + song) * 4u + step] =
                    (uint8_t)((bank * 5u + song * 3u + step * 7u) % 24u);
    memset(ram + 0xb120u, 0x70, 8u);
    memset(ram + 0xb148u, 0, 8u);
    memset(ram + 0xb128u, 0, 0x28u);
    ram[0xb153u] = 0xffu;
    s->state.scsp[0x401] = 0x0f;
    if (h) {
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
    }
    if (h) { h->synth_mask = 0; h->mix_box_valid = 0; }

    /* The real BIOS leaves the sound CPU running at hand-off. */
    saturn_snd_command(s, 1);
    return 1;
}

/* Documented Saturn sound area map format: 8-byte map-info units
   {data ID: E(bit7) type(bits4-6) number(bits0-3), start[3],
    load mark(bit7), size[3]}, one 0xFF end code per area map and a final
    all-end 0xFF code.  CRNT work at $500 holds the active map's units. */
#define HLE_SOUND_MAP 0x0000a000u
#define HLE_SOUND_MAP_END 0x0000b000u
#define HLE_SOUND_CRNT 0x00000500u
#define HLE_SOUND_CRNT_SIZE 0x100u

static int sound_crnt_find(const Saturn *s, unsigned type, unsigned number,
                           uint32_t *start, uint32_t *size, int *loaded);

static void sound_crnt_clear(Saturn *s)
{
    for (unsigned i = 0; i < HLE_SOUND_CRNT_SIZE; i++)
        saturn_poke(s, 0x05a00000u + HLE_SOUND_CRNT + i, 0);
}

static unsigned seq_word(const uint8_t *r, uint32_t at)
{
    return (uint32_t)r[at] << 8 | r[at + 1];
}

static uint32_t seq_long(const uint8_t *r, uint32_t at)
{
    return (uint32_t)r[at] << 24 | (uint32_t)r[at + 1] << 16 |
           (uint32_t)r[at + 2] << 8 | r[at + 3];
}

/* Decode a documented Saturn converter sequence (ST-066) regular tracks into
   note/velocity pairs.  Sequence bank: 16-bit song count, 4-byte big-endian
   offsets from bank start; song header: resolution, track count, flags, size,
   track offset table from +8 (offset 0 is the tempo track).  The stream reader
   handles Note On omission bits, Rest, Reserve, Reference, Loop Start, End,
   poly/channel pressure, Program Change, pitch bend, Control Change and the
   one-byte Extend Gate/Step commands. */
typedef struct SeqCtx {
    const uint8_t *r;
    uint8_t *notes, *vels, *program;
    unsigned *out, max;
    unsigned prev_int, prev_vel, prev_gate, prev_step;
    int program_seen;
} SeqCtx;

static unsigned seq_gate_ext(const uint8_t *r, uint32_t *p, uint32_t end, unsigned cur)
{
    /* B0..B7 are Extend Gate Time commands: the command byte itself carries
       the extension.  They are not counted as events by Reference. */
    (void)r; (void)p; (void)end; return cur;
}

static unsigned seq_step_ext(const uint8_t *r, uint32_t *p, uint32_t end, unsigned cur)
{
    (void)r; (void)p; (void)end; return cur;
}

static void seq_emit(SeqCtx *c, unsigned note, unsigned vel)
{
    if (*c->out < c->max) {
        c->notes[*c->out] = (uint8_t)(note & 0x7fu);
        c->vels[*c->out] = (uint8_t)(vel & 0x7fu);
    }
    (*c->out)++;
}

static int seq_decode_events(SeqCtx *c, uint32_t start, uint32_t end,
                             unsigned limit, int depth, int allow_reserve);

static int seq_decode_range(SeqCtx *c, uint32_t start, uint32_t end,
                            unsigned limit, int depth, int allow_reserve)
{
    const uint8_t *r = c->r;
    uint32_t p = start;
    unsigned last_status = 0, reserve = 0, done = 0;
    if (depth > 4) return 0;
    while (p < end && (!limit || done < limit)) {
        unsigned op, reserved = 0;
        if (allow_reserve && reserve && !(r[p] >= 0xb0u && r[p] <= 0xbfu)) {
            op = last_status;
            reserved = 1;
            reserve--;
        } else {
            op = r[p++];
        }
        if (op == 0x82u) {                  /* Reserve N events */
            if (p >= end) return 0;
            reserve = r[p++];
            continue;
        }
        if (op == 0x83u) {                  /* Reference event group */
            if (p + 3u > end) return 0;
            uint32_t target = start + seq_word(r, p);
            p += 2u;
            const unsigned count = r[p++];
            if (target >= end || target < start) return 0;
            SeqCtx sub = *c;
            if (!seq_decode_range(&sub, target, end, count, depth + 1, 0)) return 0;
            *c = sub;
            c->prev_int = sub.prev_int; c->prev_vel = sub.prev_vel;
            c->prev_gate = sub.prev_gate; c->prev_step = sub.prev_step;
            *c->out = *sub.out;
            done++;
            continue;
        }
        if (!reserved && (op <= 0x7fu || (op >= 0x91u && op <= 0x95u) ||
                          (op >= 0xa0u && op <= 0xa6u)))
            last_status = op;
        if (op <= 0x7fu) {                  /* Note On */
            if (!(op & 1u)) { if (p >= end) return 0; c->prev_int = r[p++]; }
            if (!(op & 2u)) { if (p >= end) return 0; c->prev_vel = r[p++]; }
            if (!(op & 4u)) { if (p >= end) return 0; c->prev_gate = r[p++]; }
            const unsigned gate = ((op >> 3) & 1u) << 8 | (c->prev_gate & 0x7fu);
            if (!(op & 0x10u)) { if (p >= end) return 0; c->prev_step = r[p++]; }
            const unsigned step = ((op >> 5) & 3u) << 8 | c->prev_step;
            (void)gate; (void)step;
            seq_emit(c, c->prev_int, c->prev_vel);
            done++;
        } else if (op == 0x81u || op == 0x84u) {   /* Rest / Loop Start */
            if (p >= end) return 0;
            c->prev_step = r[p++];
            done++;
        } else if (op == 0x8eu) {                  /* End of Track */
            return 1;
        } else if (op == 0x91u) {                  /* Poly-key pressure */
            if (p + 1u >= end) return 0;
            const unsigned iv = r[p++];
            (void)r[p++];
            if (!(iv & 0x80u)) { if (p >= end) return 0; c->prev_step = r[p++]; }
            done++;
        } else if (op == 0x92u || op == 0x93u || op == 0x95u) {
            if (p >= end) return 0;
            const unsigned v = r[p++];
            if (op == 0x92u && !c->program_seen) {
                *c->program = (uint8_t)(v & 0x7fu);
                c->program_seen = 1;
            }
            if (!(v & 0x80u)) { if (p >= end) return 0; c->prev_step = r[p++]; }
            done++;
        } else if (op == 0x94u) {                  /* 14-bit pitch bend */
            if (p + 1u >= end) return 0;
            const unsigned hi = r[p++];
            (void)r[p++];
            if (!(hi & 0x80u)) { if (p >= end) return 0; c->prev_step = r[p++]; }
            done++;
        } else if (op == 0xa0u) {                  /* Control Change */
            if (p + 1u >= end) return 0;
            const unsigned ctrl = r[p++];
            (void)r[p++];
            if (!(ctrl & 0x80u)) { if (p >= end) return 0; c->prev_step = r[p++]; }
            done++;
        } else if (op >= 0xa1u && op <= 0xa6u) {
            if (p >= end) return 0;
            const unsigned v = r[p++];
            if (!(v & 0x80u)) { if (p >= end) return 0; c->prev_step = r[p++]; }
            done++;
        } else if (op >= 0xb0u && op <= 0xb7u) {
            c->prev_gate = seq_gate_ext(r, &p, end, c->prev_gate);
        } else if (op >= 0xb8u && op <= 0xbfu) {
            c->prev_step = seq_step_ext(r, &p, end, c->prev_step);
        } else {
            return 0;                            /* unknown/reserved status */
        }
    }
    return 1;
}

static int seq_decode_events(SeqCtx *c, uint32_t start, uint32_t end,
                             unsigned limit, int depth, int allow_reserve)
{
    return seq_decode_range(c, start, end, limit, depth, allow_reserve);
}

static unsigned sound_sequence_decode(const Saturn *s, unsigned bank, unsigned song,
                                      uint8_t *notes, uint8_t *vels, unsigned max,
                                      uint8_t *program_out)
{
    const uint8_t *r = s->state.sound;
    uint32_t seq_addr = 0, seq_size = 0;
    int loaded = 0;
    if (!sound_crnt_find(s, 1u, bank, &seq_addr, &seq_size, &loaded) ||
        !loaded || seq_size < 4u || seq_addr >= 0x80000u) return 0;
    const uint32_t bank_end = seq_addr + (seq_size > 0x80000u - seq_addr ? 0x80000u - seq_addr : seq_size);
    const unsigned count = seq_word(r, seq_addr);
    if (song >= count || 2u + count * 4u > bank_end - seq_addr) return 0;
    const uint32_t so = seq_long(r, seq_addr + 2u + song * 4u);
    if (so >= bank_end - seq_addr) return 0;
    const uint32_t sb = seq_addr + so;
    if (sb + 12u > bank_end) return 0;
    const unsigned tracks = r[sb + 2u];
    if (tracks < 2u || 8u + tracks * 2u > bank_end - sb) return 0;
    const uint32_t song_total = seq_word(r, sb + 6u);
    if (song_total < 8u + tracks * 2u || sb + song_total > bank_end) return 0;

    unsigned out = 0;
    uint8_t program = 0;
    int program_seen = 0;
    for (unsigned track = 1u; track < tracks; track++) {
        const uint32_t ts = seq_word(r, sb + 8u + track * 2u);
        const uint32_t te = track + 1u < tracks ? seq_word(r, sb + 8u + (track + 1u) * 2u) : song_total;
        if (ts >= te || te > song_total || sb + ts >= bank_end) continue;
        SeqCtx c;
        memset(&c, 0, sizeof c);
        c.r = r; c.notes = notes; c.vels = vels; c.program = &program;
        c.out = &out; c.max = max; c.program_seen = program_seen;
        unsigned before = *c.out;
        if (!seq_decode_range(&c, sb + ts, sb + te, 0, 0, 1)) {
            /* keep notes decoded before a malformed tail */
        }
        (void)before;
        program_seen = c.program_seen;
    }
    if (program_out) *program_out = program;
    return out > max ? max : out;
}

typedef struct HleTone {
    uint8_t direct_valid, direct_send, direct_pan;
    uint8_t mix_route[18];
    uint8_t base_note;
    int8_t fine_tune;
    int8_t volume_bias;
    uint8_t vl_present, vl_slope[4], vl_point[3], vl_level[3];
    uint8_t peg_present, peg[10];
    uint8_t plfo_present, plfo[4];
    uint8_t wave_present, wave_valid, wave_ctrl;
    uint32_t wave_start;
    uint16_t wave_lsa, wave_lea;
} HleTone;

/* Public SCSPBIN tone-bank layout (Tone Editor Addendum): 2-byte offsets
   for mixer/VL/PEG/PLFO data, then a 2-byte voice-offset table up to the
   mixer offset; mixer data is 18 channels of EFSDL (bits7-5)/EFPAN (bits4-0);
   VL entries are 10 bytes (four slopes, three velocity points and levels);
   PEG entries are 10 bytes, PLFO entries 4 bytes; each voice has
   bend/porta/layers-1/signed volume-bias then layers of 32 bytes (start/end
   MIDI note, 23 SCSP registers, base note, signed fine tune, two GN bytes,
   VL/PEG/PLFO numbers).  Wave data follows the last voice. */
static int sound_tone_bank_parse(const Saturn *s, unsigned bank, unsigned program,
                                 unsigned mixer_index, HleTone *out)
{
    const uint8_t *r = s->state.sound;
    uint32_t addr = 0, size = 0;
    int loaded = 0;
    if (!out || !sound_crnt_find(s, 0u, bank, &addr, &size, &loaded) ||
        !loaded || size < 12u || addr >= 0x80000u) return 0;
    memset(out, 0, sizeof *out);
    const uint32_t lim = addr + (size > 0x80000u - addr ? 0x80000u - addr : size);
    const unsigned mixer_off = seq_word(r, addr);
    const unsigned vl_off = seq_word(r, addr + 2u);
    const unsigned peg_off = seq_word(r, addr + 4u);
    const unsigned plfo_off = seq_word(r, addr + 6u);
    if (mixer_off < 10u || mixer_off > size || addr + mixer_off > lim ||
        ((mixer_off - 8u) & 1u)) return 0;
    const unsigned voices = (mixer_off - 8u) / 2u;
    if (!voices || voices > 128u) return 0;
    if (vl_off < mixer_off || vl_off > size || addr + vl_off > lim ||
        (vl_off - mixer_off) % 18u) return 0;
    const unsigned mixers = (vl_off - mixer_off) / 18u;
    if (!mixers) return 0;
    if (peg_off < vl_off || peg_off > size || addr + peg_off > lim ||
        (peg_off - vl_off) % 10u) return 0;
    const unsigned vl_count = (peg_off - vl_off) / 10u;
    if (plfo_off < peg_off || plfo_off > size || addr + plfo_off > lim ||
        (plfo_off - peg_off) % 10u) return 0;
    const unsigned peg_count = (plfo_off - peg_off) / 10u;

    unsigned first_voice = 0, max_voice_end = 0;
    for (unsigned vi = 0; vi < voices; vi++) {
        const unsigned voff = seq_word(r, addr + 8u + vi * 2u);
        if (voff < plfo_off || voff + 4u > size || addr + voff + 4u > lim) return 0;
        if (!vi || voff < first_voice) first_voice = voff;
        const unsigned layers = r[addr + voff + 2u] + 1u;
        if (layers > 32u || voff + 4u + layers * 32u > size ||
            addr + voff + 4u + layers * 32u > lim) return 0;
        const unsigned end = voff + 4u + layers * 32u;
        if (end > max_voice_end) max_voice_end = end;
    }
    if (first_voice < plfo_off || (first_voice - plfo_off) % 4u) return 0;
    const unsigned plfo_count = (first_voice - plfo_off) / 4u;
    if (!plfo_count) return 0;
    if (max_voice_end > size) return 0;
    out->wave_present = max_voice_end < size;

    if (program >= voices) program = 0u;
    const unsigned voff = seq_word(r, addr + 8u + program * 2u);
    const uint32_t vb = addr + voff;
    const unsigned layer_count = r[vb + 2u] + 1u;
    out->volume_bias = (int8_t)r[vb + 3u];
    const uint8_t *layer = r + vb + 4u;
    if (layer[0] > layer[1]) return 0;
    const unsigned vl_num = layer[29], peg_num = layer[30], plfo_num = layer[31];
    if (vl_num >= vl_count || peg_num >= peg_count || plfo_num >= plfo_count) return 0;
    out->base_note = layer[25];
    out->fine_tune = (int8_t)layer[26];
    const uint8_t *scsp_regs = layer + 2;   /* 23 bytes: slot register $00..$16 */
    const uint32_t sa = ((uint32_t)(scsp_regs[1] & 0x0fu) << 16) |
                        ((uint32_t)scsp_regs[2] << 8) | scsp_regs[3];
    const uint16_t lsa = (uint16_t)((uint16_t)scsp_regs[4] << 8 | scsp_regs[5]);
    const uint16_t lea = (uint16_t)((uint16_t)scsp_regs[6] << 8 | scsp_regs[7]);
    if (lea && lsa < lea && sa < size && (uint32_t)lea * 2u <= size - sa &&
        addr + sa + (uint32_t)lea * 2u <= lim) {
        out->wave_valid = 1;
        out->wave_start = addr + sa;
        out->wave_lsa = lsa;
        out->wave_lea = lea;
        out->wave_ctrl = scsp_regs[1] & 0x70u;
    }
    const uint8_t direct = layer[24];       /* SCSP slot register $16: DISDL/DIPAN */
    if (direct) {
        out->direct_valid = 1;
        out->direct_send = (direct >> 5) & 7u;
        out->direct_pan = direct & 0x1fu;
    }
    const uint32_t mb = addr + mixer_off + (mixer_index % mixers) * 18u;
    memcpy(out->mix_route, r + mb, 18u);
    const uint32_t vl = addr + vl_off + vl_num * 10u;
    out->vl_present = 1;
    out->vl_slope[0] = r[vl]; out->vl_point[0] = r[vl + 1u]; out->vl_level[0] = r[vl + 2u] & 0x7fu;
    out->vl_slope[1] = r[vl + 3u]; out->vl_point[1] = r[vl + 4u]; out->vl_level[1] = r[vl + 5u] & 0x7fu;
    out->vl_slope[2] = r[vl + 6u]; out->vl_point[2] = r[vl + 7u]; out->vl_level[2] = r[vl + 8u] & 0x7fu;
    out->vl_slope[3] = r[vl + 9u];
    memcpy(out->peg, r + addr + peg_off + peg_num * 10u, 10u);
    memcpy(out->plfo, r + addr + plfo_off + plfo_num * 4u, 4u);
    for (unsigned i = 0; i < 10u; i++)
        if (out->peg[i]) { out->peg_present = 1; break; }
    for (unsigned i = 0; i < 4u; i++)
        if (out->plfo[i]) { out->plfo_present = 1; break; }
    (void)layer_count;
    return 1;
}

/* HLE interpretation of the public PEG/VL/PLFO tone data.  The time-table
   indices are scaled deterministically to note time in cycles; levels are
   mapped around 0x40 (no offset). */
static int sound_peg_delta(const uint8_t *p, uint32_t age)
{
    const int l0 = p[1], l1 = p[3], l2 = p[5], l3 = p[7], l4 = p[9];
    const uint32_t d0 = ((uint32_t)p[0] + 1u) * 1000u;
    const uint32_t da = ((uint32_t)p[2] + 1u) * 1000u;
    const uint32_t dd = ((uint32_t)p[4] + 1u) * 1000u;
    const uint32_t ds = ((uint32_t)p[6] + 1u) * 1000u;
    const uint32_t dr = ((uint32_t)p[8] + 1u) * 1000u;
    int level;
    if (age < d0) level = l0;
    else if (age < d0 + da) level = l0 + (l1 - l0) * (int)(age - d0) / (int)da;
    else if (age < d0 + da + dd) level = l1 + (l2 - l1) * (int)(age - d0 - da) / (int)dd;
    else if (age < d0 + da + dd + ds) level = l2 + (l3 - l2) * (int)(age - d0 - da - dd) / (int)ds;
    else {
        const uint32_t t = age - d0 - da - dd - ds;
        level = t < dr ? l3 + (l4 - l3) * (int)t / (int)dr : l4;
    }
    return level - 0x40;
}

static int sound_plfo_delta(const uint8_t *p, uint32_t age)
{
    if (!p[1] && !p[2] && !p[3]) return 0;
    const uint32_t delay = (uint32_t)p[0] * 1000u;
    if (age < delay) return 0;
    age -= delay;
    const int depth = (int)(p[1] & 0x3fu);
    if (!depth) return 0;
    const uint32_t period = ((uint32_t)(p[3] & 0x1fu) + 1u) * 8000u;
    const uint32_t phase = age % period;
    const uint32_t half = period / 2u;
    if (phase < half)
        return (int)(phase * 2u * (uint32_t)depth / half) - depth;
    return (int)((period - phase) * 2u * (uint32_t)depth / half) - depth;
}

static unsigned sound_vl_level(const HleTone *t, unsigned vel)
{
    if (vel > 127u) vel = 127u;
    if (!t->vl_present) return 127u;
    const unsigned p0 = t->vl_point[0], p1 = t->vl_point[1], p2 = t->vl_point[2];
    const unsigned l0 = t->vl_level[0], l1 = t->vl_level[1], l2 = t->vl_level[2];
    unsigned level;
    if (vel <= p0) {
        level = p0 ? l0 * vel / p0 : l0;
    } else if (vel <= p1) {
        level = l0 + (p1 > p0 ? (l1 - l0) * (vel - p0) / (p1 - p0) : 0);
    } else if (vel <= p2) {
        level = l1 + (p2 > p1 ? (l2 - l1) * (vel - p1) / (p2 - p1) : 0);
    } else {
        level = l2 + (p2 < 127u ? (127u - l2) * (vel - p2) / (127u - p2) : 0);
    }
    return level > 127u ? 127u : level;
}

static int sound_area_map_select(Saturn *s, unsigned index)
{
    const uint8_t *ram = s->state.sound;
    unsigned off = HLE_SOUND_MAP, found = 0;
    while (off < HLE_SOUND_MAP_END && ram[off] != 0xffu) {
        const unsigned start = off;
        while (off < HLE_SOUND_MAP_END && ram[off] != 0xffu) off += 8u;
        if (off >= HLE_SOUND_MAP_END) break;
        if (found == index) {
            sound_crnt_clear(s);
            unsigned n = 0;
            for (unsigned p = start; p < off && n < 32u; p += 8u, n++)
                for (unsigned i = 0; i < 8u; i++)
                    saturn_poke(s, 0x05a00000u + HLE_SOUND_CRNT + n * 8u + i, ram[p + i]);
            if (n < 32u) saturn_poke(s, 0x05a00000u + HLE_SOUND_CRNT + n * 8u, 0xffu);
            return 1;
        }
        off++;                      /* area-map end code */
        if (off < HLE_SOUND_MAP_END && ram[off] == 0xffu) break;   /* all-end */
        found++;
    }
    sound_crnt_clear(s);
    return 0;
}

static int sound_crnt_find(const Saturn *s, unsigned type, unsigned number,
                           uint32_t *start, uint32_t *size, int *loaded)
{
    const uint8_t *r = s->state.sound + HLE_SOUND_CRNT;
    for (unsigned off = 0; off + 8u <= HLE_SOUND_CRNT_SIZE; off += 8u) {
        if (r[off] == 0xffu) return 0;
        const unsigned id = r[off];
        const unsigned t = (id >> 4) & 7u, n = id & 15u;
        if (t != (type & 7u) || n != (number & 15u)) continue;
        if (start) *start = ((uint32_t)r[off + 1] << 16) | ((uint32_t)r[off + 2] << 8) | r[off + 3];
        if (size) *size = ((uint32_t)r[off + 5] << 16) | ((uint32_t)r[off + 6] << 8) | r[off + 7];
        if (loaded) *loaded = (r[off + 4] & 0x80u) != 0;
        return 1;
    }
    return 0;
}

/* Internal sequence synthesis: active voice statuses in $780..$78F drive
   SCSP PCM slots 0..7 with the generated wavetable; the $B120 mailbox scales
   each voice send level (mixer), and $100401 is the master level. */
void saturn_hle_sound_mix(Saturn *s)
{
    if (!s || !s->hle || !s->hle->booted || s->hle->game_sound || !saturn_hle_active(s) || !s->state.snd.on) return;
    SaturnHle *h = s->hle;
    uint8_t *ram = s->state.sound;
    uint8_t *scsp = s->state.scsp;
    /* Called by every device tick: with the bytes it reads unchanged and no voice whose note is due or whose
       pitch follows the age of its note (PEG, PLFO), it writes what is already in the slots. */
    {
        // Only the mixer changes note deadlines and modulation flags.
        // Both reset paths invalidate the snapshot.
        if (h->mix_box_valid && s->state.cycles < h->mix_next_note &&
            !memcmp(h->mix_status, ram + SND_HOST_STATUS, sizeof h->mix_status) &&
            !memcmp(h->mix_box, ram + 0xb120u, sizeof h->mix_box)) return;
        h->mix_next_note = UINT64_MAX;
        memcpy(h->mix_box, ram + 0xb120u, sizeof h->mix_box);
        memcpy(h->mix_status, ram + SND_HOST_STATUS, sizeof h->mix_status);
        h->mix_box_valid = 1;
    }
    if (h->synth_map != (int16_t)(ram[0xb153u] & 0xffu)) {
        h->synth_map = (int16_t)(ram[0xb153u] & 0xffu);
        sound_area_map_select(s, ram[0xb153u] & 0xffu);
    }
    for (unsigned voice = 0; voice < 8u; voice++) {
        const int play = ram[SND_HOST_STATUS + voice * 2u] == 1u;
        const int owned = (h->synth_mask >> voice) & 1u;
        uint8_t *slot = scsp + voice * 0x20u;
        if (play && !owned) {
            memset(slot, 0, 0x20u);
            slot[0] = 0x08;              /* KYONB (bit 0 clear selects PCM) */
            slot[1] = 0x20;              /* loop mode 1, 16-bit PCM */
            slot[6] = 0x00; slot[7] = 32;   /* 32-sample loop end */
            slot[8] = 0x00; slot[9] = 0x1f; /* D1R=0, EGHOLD=0, AR=31 */
            slot[10] = 0x3c; slot[11] = 0x1f; /* KRS=15 off, DL=0, RR=31 */
            slot[0x0c] = 0x00; slot[0x0d] = 0x00; /* SDIR=0, TL=0: EG active */
            s->state.snd.slot_on |= 1u << voice;
            s->state.snd.slot_pos[voice] = 0;
            h->synth_mask |= (uint8_t)(1u << voice);
            h->synth_bank[voice] = 0xffu;
            h->synth_song[voice] = 0xffu;
        } else if (!play && owned) {
            slot[0] &= (uint8_t)~0x08u;  /* clear KYONB */
            s->state.snd.slot_on &= ~(1u << voice);
            h->synth_mask &= (uint8_t)~(1u << voice);
            continue;
        }
        if (!play) continue;
        const unsigned bank = ram[0xb128u + voice * 4u] & 15u;
        const unsigned song = ram[0xb129u + voice * 4u] & 0x7fu;
        const unsigned pan = ram[0xb148u + voice] & 0x1fu;
        const unsigned effect = ram[0xb151u] & 15u;
        const unsigned mixer = ram[0xb150u] & 15u;
        const unsigned trim = ram[0xb152u] & 15u;
        const unsigned wave = (bank + (song >> 3) + effect) & 7u;
        const unsigned wave_addr = 0xb200u + wave * 64u;
        if (h->synth_bank[voice] != bank || h->synth_song[voice] != song ||
            h->synth_tone_mixer[voice] != (mixer & 15u)) {
            h->synth_bank[voice] = (uint8_t)bank;
            h->synth_song[voice] = (uint8_t)song;
            h->synth_tone_mixer[voice] = (uint8_t)(mixer & 15u);
            h->synth_step[voice] = 0;
            s->state.snd.slot_pos[voice] = 0;
            h->synth_note_at[voice] = s->state.cycles + 400000u;
            uint8_t prog = 0;
            h->seq_count[voice] = (uint8_t)sound_sequence_decode(s, bank, song,
                h->seq_notes[voice], h->seq_vel[voice], 32u, &prog);
            h->seq_program[voice] = prog;
            HleTone tone;
            const unsigned tone_mixer = ram[0xb150u] & 15u;
            h->tone_valid[voice] = (uint8_t)sound_tone_bank_parse(s, 0u, prog, tone_mixer, &tone);
            if (h->tone_valid[voice]) {
                h->tone_mix_route[voice] = voice < 18u ? tone.mix_route[voice] : 0u;
                h->tone_mix_send[voice] = (h->tone_mix_route[voice] >> 5) & 7u;
                h->tone_mix_pan[voice] = h->tone_mix_route[voice] & 0x1fu;
                h->tone_direct_valid[voice] = tone.direct_valid;
                h->tone_direct_send[voice] = tone.direct_send;
                h->tone_direct_pan[voice] = tone.direct_pan;
                h->tone_vl_present[voice] = tone.vl_present;
                for (unsigned i = 0; i < 3u; i++) {
                    h->tone_vl_point[voice][i] = tone.vl_point[i];
                    h->tone_vl_level[voice][i] = tone.vl_level[i];
                }
                h->tone_base_note[voice] = tone.base_note;
                h->tone_fine[voice] = tone.fine_tune;
                h->tone_wave_valid[voice] = tone.wave_valid;
                h->tone_wave_start[voice] = tone.wave_start;
                h->tone_wave_lsa[voice] = tone.wave_lsa;
                h->tone_wave_lea[voice] = tone.wave_lea;
                h->tone_wave_ctrl[voice] = tone.wave_ctrl;
                h->tone_peg_present[voice] = tone.peg_present;
                h->tone_plfo_present[voice] = tone.plfo_present;
                memcpy(h->tone_peg[voice], tone.peg, 10u);
                memcpy(h->tone_plfo[voice], tone.plfo, 4u);
            } else {
                h->tone_mix_route[voice] = h->tone_direct_valid[voice] = 0;
                h->tone_vl_present[voice] = 0;
                h->tone_wave_valid[voice] = 0;
                h->tone_peg_present[voice] = 0;
                h->tone_plfo_present[voice] = 0;
            }
        }
        if (h->tone_valid[voice] && h->tone_wave_valid[voice]) {
            const uint32_t start = h->tone_wave_start[voice] & 0x7ffffu;
            slot[1] = (uint8_t)(h->tone_wave_ctrl[voice] & 0x70u);
            slot[1] |= (uint8_t)((start >> 16) & 0x0fu);
            slot[2] = (uint8_t)(start >> 8);
            slot[3] = (uint8_t)start;
            slot[4] = (uint8_t)(h->tone_wave_lsa[voice] >> 8);
            slot[5] = (uint8_t)h->tone_wave_lsa[voice];
            slot[6] = (uint8_t)(h->tone_wave_lea[voice] >> 8);
            slot[7] = (uint8_t)h->tone_wave_lea[voice];
        } else {
            slot[1] = 0x20;
            slot[2] = (uint8_t)(wave_addr >> 8);
            slot[3] = (uint8_t)wave_addr;
            slot[4] = 0; slot[5] = 0;
            slot[6] = 0; slot[7] = 32;
        }
        if (s->state.cycles >= h->synth_note_at[voice]) {
            h->synth_step[voice] = (uint8_t)(h->seq_count[voice]
                ? (h->synth_step[voice] + 1u) % h->seq_count[voice]
                : ((h->synth_step[voice] + 1u) & 3u));
            h->synth_note_at[voice] = s->state.cycles + 400000u;
        }
        uint32_t seq_addr = 0, seq_size = 0;
        int seq_loaded = 0;
        unsigned note;
        if (h->seq_count[voice]) {
            note = h->seq_notes[voice][h->synth_step[voice] % h->seq_count[voice]] & 0x7fu;
        } else if (sound_crnt_find(s, 1u, bank, &seq_addr, &seq_size, &seq_loaded) &&
                   seq_size && seq_addr < 0x80000u) {
            const uint32_t at = (seq_addr + song * 4u + h->synth_step[voice]) & 0x7ffffu;
            note = ram[at] % 24u;
        } else {
            note = ram[0xc000u + ((bank * 16u + (song & 15u)) * 4u) + h->synth_step[voice]] & 31u;
        }
        int pitch = (int)note * 40 + (int)bank * 19 + (int)voice * 64;
        if (h->tone_valid[voice]) {
            pitch += ((int)h->tone_base_note[voice] - 60) * 8 + h->tone_fine[voice];
            const uint32_t note_at = h->synth_note_at[voice] > 400000u
                ? h->synth_note_at[voice] - 400000u : 0u;
            uint32_t age = s->state.cycles > note_at ? (uint32_t)(s->state.cycles - note_at) : 0u;
            if (age > 399999u) age = 399999u;
            if (h->tone_peg_present[voice]) pitch += sound_peg_delta(h->tone_peg[voice], age);
            if (h->tone_plfo_present[voice]) pitch += sound_plfo_delta(h->tone_plfo[voice], age);
        }
        const unsigned base_add = (unsigned)pitch & 0x3ffu;
        slot[0x10] = (uint8_t)((base_add >> 8) & 3u);
        slot[0x11] = (uint8_t)base_add;
        unsigned send = (ram[0xb120u + voice] & 0x7fu) >> 4;
        if (send > trim) send -= trim; else send = 0;
        if (send > 7u) send = 7u;
        unsigned pan_field = (pan <= 15u ? pan : pan - 16u) & 15u;
        unsigned swap = pan > 15u;
        slot[0x17] = 0;
        if (h->tone_valid[voice]) {
            if (h->tone_direct_valid[voice]) {
                send = h->tone_direct_send[voice];
                pan_field = h->tone_direct_pan[voice] & 15u;
                swap = (h->tone_direct_pan[voice] >> 4) & 1u;
            }
            if (h->tone_vl_present[voice]) {
                HleTone vl;
                memset(&vl, 0, sizeof vl);
                vl.vl_present = 1;
                for (unsigned i = 0; i < 3u; i++) {
                    vl.vl_point[i] = h->tone_vl_point[voice][i];
                    vl.vl_level[i] = h->tone_vl_level[voice][i];
                }
                const unsigned vel = h->seq_count[voice]
                    ? h->seq_vel[voice][h->synth_step[voice] % h->seq_count[voice]] : 127u;
                const unsigned vls = sound_vl_level(&vl, vel) * 8u / 128u;
                if (vls < send) send = vls;
            }
            slot[0x17] = h->tone_mix_route[voice];
        }
        if ((mixer & 1u) && !h->tone_valid[voice]) swap ^= 1u;
        slot[0x16] = (uint8_t)((send << 5) | (swap ? 0x10u : 0u) | pan_field);
        // Pitch modulation needs every tick, even between notes.
        if (h->tone_peg_present[voice] || h->tone_plfo_present[voice])
            h->mix_next_note = 0;
        else if (h->synth_note_at[voice] < h->mix_next_note)
            h->mix_next_note = h->synth_note_at[voice];
    }
}


int saturn_hle_sound_dsp(Saturn *s, int *left, int *right)
{
    if (!s || !s->hle || s->hle->game_sound || !saturn_hle_active(s)) return 0;
    SaturnHle *h = s->hle;
    if (!(s->state.sound[0xb151u] & 0x08u)) return 0;
    const unsigned at = h->synth_delay_at & 1023u;
    int dl = h->synth_delay_l[at], dr = h->synth_delay_r[at];
    h->synth_delay_l[at] = (int16_t)*left;
    h->synth_delay_r[at] = (int16_t)*right;
    h->synth_delay_at++;
    int l = *left + (dl >> 1), r = *right + (dr >> 1);
    if (l > 32767) l = 32767; else if (l < -32768) l = -32768;
    if (r > 32767) r = 32767; else if (r < -32768) r = -32768;
    *left = l; *right = r;
    return 1;
}
