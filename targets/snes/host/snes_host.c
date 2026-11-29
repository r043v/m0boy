/* SNES host harness: a cartridge image in the machine, N frames out, and
 * the run's fingerprint (CPU, the 128 KiB of WRAM, the frame counter — the
 * same contract shape as the other runtimes).  Built with the recompiled
 * code (SNES_NATIVE), --interp runs the interpreter instead: the reference
 * a precise project must match.  --coverage writes the interpreter's
 * executions per address, the contexts (K, DBR, the direct page, the M/X/E
 * flags) they ran under, and the addresses a dynamic transfer (RTS, RTL,
 * RTI, a jump through a pointer, an interrupt) landed on.  --explore FRAMES
 * --random SEED (needs --coverage) plays the cartridge with the shared
 * explorer (m0_explore.h): segments from the start or from a snapshot of the
 * machine that reached code never seen.  --rom-trace-out FILE records the
 * ROM and cartridge RAM accesses (m0_rom_trace.h). */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "pc_input.h"
#include "m0_explore_host.h"
#include "m0_rom_trace.h"

#include "../runtime/snes.h"
#include "../runtime/snes_header.h"
#include "snes_hash.h"
#ifdef SNES_EMBEDDED
#include "snes_config.h"
extern const uint8_t snes_rom[];
#endif

#ifdef SNES_NATIVE
extern int snes_native;
#endif

/* the 65816 interpreter calls these every instruction when the build
 * defines SNES_TRACE (the generated host projects do); --coverage dumps
 * them.  The context bytes of the instruction (up to four an address) and
 * the dynamic landings go with it: the recompiler keys its instances by
 * both.  The addresses land in an open-addressing table, half full at
 * most: a 24-bit K:PC would need 16 Mi entries flat. */
#define COV_BITS 20
#define COV_SLOTS (1u << COV_BITS)
#define SNES_CTX_MAX 4
typedef struct {
    uint32_t pc;
    uint32_t hits;
    uint64_t ctx[SNES_CTX_MAX];
    uint8_t ctx_n;
    uint8_t dyn;
} cov_ent;
static cov_ent *cov;
#ifdef SNES_LIVE_COVERAGE
static int live;
#endif
static uint32_t locations; /* addresses and contexts played: the explorer's novelty */

static cov_ent *cov_at(uint32_t pc) {
    if (!cov) cov = calloc(COV_SLOTS, sizeof *cov);
    uint32_t h = (pc * 0x9E3779B1u) >> (32 - COV_BITS);
    for (;;) {
        if (!cov[h].pc) { cov[h].pc = pc; return &cov[h]; }
        if (cov[h].pc == pc) return &cov[h];
        h = (h + 1) & (COV_SLOTS - 1);
    }
}

/* the recompiler's profile is the S-CPU's: the SA-1 has no recompiled code */
void snes_trace_step(const snes_cpu_t *cpu, uint32_t pc24, uint64_t ctx) {
#ifdef SNES_LIVE_COVERAGE
    if (live) return;
#endif
    if (cpu != &machine.cpu) return;
    cov_ent *e = cov_at(pc24 & 0xFFFFFFu);
    if (e->hits < 0xFFFFFFFFu) e->hits++;
    for (uint8_t i = 0; i < e->ctx_n; i++)
        if (e->ctx[i] == ctx) return;
    if (e->ctx_n < SNES_CTX_MAX) {
        e->ctx[e->ctx_n++] = ctx;
        locations++;
    }
}
void snes_trace_dyn(const snes_cpu_t *cpu, uint32_t pc24) {
#ifdef SNES_LIVE_COVERAGE
    if (live) return;
#endif
    if (cpu == &machine.cpu) cov_at(pc24 & 0xFFFFFFu)->dyn = 1;
}

static FILE *sa1_trace;
static int sa1_exploring;
static uint8_t *sa1_rom_seen;
static uint8_t sa1_iram_seen[0x800], sa1_bwram_seen[0x40000], sa1_reg_seen[0x200];
static uint64_t sa1_transfer_seen;


static void sa1_step(void *ctx, uint32_t pc, uint64_t cpu_context) {
    (void)ctx;
    if (sa1_trace) fprintf(sa1_trace, "step %06x %010llx\n", pc, (unsigned long long)cpu_context);
    if (!sa1_exploring) return;
    cov_ent *e = cov_at(0x1000000u | pc);
    for (unsigned i = 0; i < e->ctx_n; ++i)
        if (e->ctx[i] == cpu_context) return;
    if (e->ctx_n < SNES_CTX_MAX) {
        e->ctx[e->ctx_n++] = cpu_context;
        ++locations;
    }
}

static const char *const sa1_spaces[] = {"ROM", "IRAM", "BWRAM", "REG"};

static void sa1_access(void *ctx, snes_sa1_space_t space, uint32_t addr,
                       snes_sa1_access_t access, uint8_t value) {
    (void)ctx;
    static const char *const actions[] = {"read", "fetch", "write"};
    if (sa1_trace) fprintf(sa1_trace, "%s %s %06x %02x\n", actions[access], sa1_spaces[space], addr, value);
    if (!sa1_exploring) return;
    uint8_t *const regions[] = {sa1_rom_seen, sa1_iram_seen, sa1_bwram_seen, sa1_reg_seen};
    uint8_t *const seen = &regions[space][space == SNES_SA1_REG ? addr - 0x2200 : addr];
    const uint8_t bit = 1u << access;
    if (!(*seen & bit)) { *seen |= bit; ++locations; }
}

static void sa1_transfer(void *ctx, snes_sa1_transfer_t kind,
                         snes_sa1_space_t source, uint32_t from,
                         snes_sa1_space_t target, uint32_t to,
                         unsigned bytes, unsigned bpp) {
    (void)ctx;
    static const char *const names[] = {"dma", "char1", "char2"};
    if (sa1_trace) fprintf(sa1_trace, "%s %s %06x %s %06x %u %u\n",
            names[kind], sa1_spaces[source], from, sa1_spaces[target], to, bytes, bpp);
    if (!sa1_exploring) return;
    const uint64_t bit = UINT64_C(1) << (kind * 16 + source * 4 + target);
    if (!(sa1_transfer_seen & bit)) { sa1_transfer_seen |= bit; ++locations; }
}

/* the header's map nibble, as the generator reads it: a paired checksum
 * complement or a known map byte, HiROM's $21/$25 winning over LoROM's
 * only when LoROM's own header does not answer */
static int header_map(const uint8_t *rom, uint32_t bytes, size_t at) {
    if (at + 0x40 > bytes) return -1;
    const unsigned comp = rom[at + 0x3C] | rom[at + 0x3D] << 8;
    const unsigned cksum = rom[at + 0x3E] | rom[at + 0x3F] << 8;
    const unsigned map = rom[at + 0x15] & 0x0F;
    if ((comp ^ cksum) == 0xFFFF && (comp != 0 || cksum != 0xFFFF)) return (int)map;
    if (map == 0 || map == 1 || map == 2 || map == 3 || map == 5) return (int)map;
    return -1;
}
static int detect_hirom(const uint8_t *rom, uint32_t bytes) {
    /* ExHiROM: the header at $40FFC0, a paired checksum and a map nibble 5 */
    if (bytes > 0x40FFC0u + 0x40) {
        const int ex = header_map(rom, bytes, 0x40FFC0);
        if (ex >= 0 && (ex & 0x0F) == 5) return 2;
    }
    const int hi = header_map(rom, bytes, 0xFFC0);
    const int lo = header_map(rom, bytes, 0x7FC0);
    if (hi == 1 || hi == 5) return 1;
    if (lo == 0 || lo == 2 || lo == 3) return 0;
    return hi >= 0 && lo < 0 ? 1 : 0;
}
/* the header's RAM byte, as the generator reads it: $01-$03 are 2/8/32 KiB,
 * the runtime's window mirrors 32 KiB at most */
static uint32_t header_sram(const uint8_t *rom, uint32_t bytes, int map) {
    static const uint32_t table[4] = {0, 2048, 8192, 32768};
    const size_t at = (size_t)(map == 0 ? 0x7FC0u : (map == 1 ? 0xFFC0u : 0x40FFC0u)) + 0x18;
    if (at >= bytes) return 0;
    return rom[at] < 4 ? table[rom[at]] : 0;
}
/* --rom-trace-out: every ROM and cartridge RAM access, for m0romsim */
static m0_rom_trace_t rom_trace;
static void trace_rom(void *ctx, uint32_t offset, unsigned kind) {
    (void)ctx;
    m0_rom_trace_access(&rom_trace, offset, kind == SNES_ROM_FETCH);
}
static void trace_cart(void *ctx, uint32_t offset, unsigned write) {
    (void)ctx;
    m0_rom_trace_cart(&rom_trace, offset, write);
}

/* the DSP's ring drained once per frame: the samples the S-DSP rendered,
 * 32000 Hz stereo, for --wav and the audio_hash */
static int16_t *audio;
static size_t audio_n, audio_cap;
static void run_frame(uint16_t report) {
    snes_set_joypad(report);
    snes_frame();
    m0_rom_trace_frame(&rom_trace);
    const unsigned fill = (unsigned)((machine.dsp.ring_w - machine.dsp.ring_r) & 8191);
    if (audio_n + fill > audio_cap) {
        audio_cap = (audio_n + fill + 8192u) * 2u;
        audio = realloc(audio, audio_cap * sizeof *audio);
        if (!audio) { fprintf(stderr, "cannot keep the audio\n"); exit(2); }
    }
    for (unsigned i = 0; i < fill; i++) {
        audio[audio_n++] = machine.dsp.ring[machine.dsp.ring_r];
        machine.dsp.ring_r = (machine.dsp.ring_r + 1) & 8191;
    }
}

/* a script's key bits to the pad's serial order */
static uint16_t pad_report(unsigned keys) {
    uint16_t report = 0;
    for (unsigned i = 0; i < 12; i++) if (keys & (1u << i)) report |= (uint16_t)(0x8000u >> i);
    return report;
}

/* --explore: the whole machine is one struct (its pointers, into the ROM,
 * hold for the run), so a snapshot is the struct itself */
static m0xh_t xh;
static void snapshot_save(void *ctx, void *state) {
    (void)ctx;
    memcpy(state, &machine, sizeof machine);
}
static void snapshot_load(void *ctx, const void *state) {
    (void)ctx;
    memcpy(&machine, state, sizeof machine);
}
/* the explorer's two buttons stand for another pair of the pad's from one
 * segment to the next, so the face and shoulder buttons and Select all play */
static unsigned explore_keys(unsigned k) {
    static const uint16_t pairs[8][2] = {
        { 0x8000, 0x4000 }, { 0x0080, 0x0040 }, { 0x8000, 0x0080 }, { 0x0020, 0x0010 },
        { 0x8000, 0x4000 }, { 0x0080, 0x0040 }, { 0x2000, 0x4000 }, { 0x8000, 0x0080 },
    }; /* B Y, A X, B A, L R, Select Y */
    const uint16_t *pair = pairs[xh.x.segments & 7u];
    unsigned report = 0;
    if (k & M0X_UP) report |= 0x0800;
    if (k & M0X_DOWN) report |= 0x0400;
    if (k & M0X_LEFT) report |= 0x0200;
    if (k & M0X_RIGHT) report |= 0x0100;
    if (k & M0X_START) report |= 0x1000;
    if (k & M0X_B1) report |= pair[0];
    if (k & M0X_B2) report |= pair[1];
    return report;
}
static uint32_t explore_locations(void) { return locations; }
static void explore_play(unsigned count) {
    (void)count;
    while (!xh.stop) {
        const unsigned report = m0xh_keys(&xh, explore_keys);
        if (xh.stop) break;
        run_frame((uint16_t)report);
        audio_n = 0; /* restored snapshots: no single sound track to keep */
        m0xh_seen(&xh, locations);
    }
}

#ifdef SNES_LIVE_COVERAGE
int snes_live_coverage(const char *name, uint32_t rom_bytes, unsigned frame_limit,
                       void (*advance)(uint16_t), uint16_t (*input)(void *, unsigned), void *user);
static void live_frame(uint16_t report) {
    snes_set_joypad(report);
    snes_frame();
    m0_rom_trace_frame(&rom_trace);
    machine.dsp.ring_r = machine.dsp.ring_w;
}
static uint16_t scripted_pad(void *user, unsigned frame) {
    return pad_report(pc_input_keys(user, frame));
}
#endif

int main(int argc, char **argv) {
    const char *rom_path = 0, *input_path = 0, *input2_path = 0, *coverage = 0, *capture = 0, *wav_path = 0;
    const char *sa1_trace_path = 0;
    unsigned frames = 60;
#ifdef SNES_LIVE_COVERAGE
    int frames_given = 0;
#endif
    const char *rom_trace_path = 0;
    int interp = 0, dump_ppu = 0; const char *vram_out = 0; unsigned wram_dump = 0xFFFFFFFFu;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--frames") && i + 1 < argc) {
            frames = atoi(argv[++i]);
#ifdef SNES_LIVE_COVERAGE
            frames_given = 1;
#endif
        }
#ifdef SNES_LIVE_COVERAGE
        else if (!strcmp(argv[i], "--live-coverage")) live = 1;
#endif
        else if (!strcmp(argv[i], "--input") && i + 1 < argc) input_path = argv[++i];
        else if (!strcmp(argv[i], "--input2") && i + 1 < argc) input2_path = argv[++i];
        else if (!strcmp(argv[i], "--sa1-trace-out") && i + 1 < argc) sa1_trace_path = argv[++i];
        else if (!strcmp(argv[i], "--coverage") && i + 1 < argc) coverage = argv[++i];
        else if (!strcmp(argv[i], "--capture") && i + 1 < argc) capture = argv[++i];
        else if (!strcmp(argv[i], "--wav") && i + 1 < argc) wav_path = argv[++i];
        else if (!strcmp(argv[i], "--interp")) interp = 1;
        else if (!strcmp(argv[i], "--ppu")) dump_ppu = 1;
        else if (!strcmp(argv[i], "--vram") && i + 1 < argc) vram_out = argv[++i];
        else if (!strcmp(argv[i], "--wram") && i + 1 < argc) wram_dump = (unsigned)strtoul(argv[++i], 0, 16);
        else if (!strcmp(argv[i], "--rom-trace-out") && i + 1 < argc) rom_trace_path = argv[++i];
        else if (m0xh_arg(&xh, argc, argv, &i)) { /* --explore, --random */ }
        else rom_path = argv[i];
    }
#ifdef SNES_LIVE_COVERAGE
    if (live && (xh.total || coverage || capture || wav_path || input2_path || dump_ppu ||
                 vram_out || wram_dump < 0x20000u)) {
        fprintf(stderr, "--live-coverage accepts one input log, a frame limit and trace outputs\n");
        return 2;
    }
#endif
    if (xh.total && !coverage) {
        fprintf(stderr, "--explore needs --coverage: the explorer's novelty is the trace's addresses\n");
        return 2;
    }
#ifdef SNES_NATIVE
    /* the profile and the ROM trace see the interpreter's steps and
     * fetches: every instruction then */
    snes_native = !(interp || coverage || rom_trace_path);
#endif
    (void)interp;
    const uint8_t *rom;
    uint32_t rom_bytes;
    int hirom = 0;
    uint32_t sram_bytes = 0;
    if (!rom_path) {
#ifdef SNES_EMBEDDED
        rom = snes_rom;
        rom_bytes = SNES_ROM_SIZE;
        hirom = SNES_MAP;
        sram_bytes = SNES_SRAM_BYTES;
#else
#ifdef SNES_LIVE_COVERAGE
        fprintf(stderr, "usage: snes_live rom.sfc --live-coverage [--input f] [--frames n]\n");
#endif
        fprintf(stderr, "usage: snes_host rom.sfc [--frames n] [--input f] [--input2 f] [--coverage f] [--explore frames --random seed] [--rom-trace-out f] [--sa1-trace-out f] [--interp]\n");
        return 2;
#endif
    } else {
        FILE *file = fopen(rom_path, "rb");
        if (!file) { fprintf(stderr, "cannot read %s\n", rom_path); return 2; }
        fseek(file, 0, SEEK_END);
        const long size = ftell(file);
        fseek(file, size % 32768 == 512 ? 512 : 0, SEEK_SET); /* a 512-byte header, some collections carry one */
        rom_bytes = (uint32_t)(size - (size % 32768 == 512 ? 512 : 0));
        uint8_t *bytes = malloc(rom_bytes);
        if (!bytes || fread(bytes, 1, (size_t)rom_bytes, file) != rom_bytes) {
            fprintf(stderr, "truncated image: %s\n", rom_path);
            return 2;
        }
        fclose(file);
        rom = bytes;
        hirom = detect_hirom(rom, rom_bytes);
        sram_bytes = header_sram(rom, rom_bytes, hirom);
    }

    snes_init(rom, rom_bytes, hirom, sram_bytes, snes_header_dsp1(rom, rom_bytes, hirom),
              snes_header_sa1(rom, rom_bytes, hirom), snes_header_fx(rom, rom_bytes, hirom));
    if (rom_trace_path) {
        /* after the reset: the vectors' read is not a frame's */
        const uint32_t cart_bytes = machine.sa1_attached ? 0x40000u : machine.fx_attached ? 0x10000u : sram_bytes;
        if (!m0_rom_trace_open(&rom_trace, rom_trace_path, rom_bytes, cart_bytes)) {
            fprintf(stderr, "cannot write %s\n", rom_trace_path);
            return 2;
        }
        snes_sinks.rom = trace_rom;
        snes_sinks.cart = trace_cart;
    }
    if (sa1_trace_path) {
        sa1_trace = fopen(sa1_trace_path, "w");
        if (!sa1_trace) { fprintf(stderr, "cannot write %s\n", sa1_trace_path); return 2; }
        snes_sa1_sinks.step = sa1_step;
        snes_sa1_sinks.access = sa1_access;
        snes_sa1_sinks.transfer = sa1_transfer;
    }
    sa1_exploring = xh.total && machine.sa1_attached;
    if (sa1_exploring) {
        sa1_rom_seen = calloc(rom_bytes, 1);
        if (!sa1_rom_seen) { fprintf(stderr, "cannot allocate SA-1 coverage\n"); return 2; }
        snes_sa1_sinks.step = sa1_step;
        snes_sa1_sinks.access = sa1_access;
        snes_sa1_sinks.transfer = sa1_transfer;
    }
    static const char *const names[12] = {
        "b", "y", "select", "start", "up", "down", "left", "right", "a", "x", "l", "r"
    };
    pc_input_t script = {0};
    if (input_path && !pc_input_load(&script, input_path, names, 12)) return 2;
    pc_input_t script2 = {0}; /* the second port's pad, plugged by --input2 */
    if (input2_path && !pc_input_load(&script2, input2_path, names, 12)) return 2;
#ifdef SNES_LIVE_COVERAGE
    if (live) {
        int rc = snes_live_coverage(rom_path, rom_bytes, frames_given ? frames : 0,
                                   live_frame, input_path ? scripted_pad : NULL, &script);
        pc_input_free(&script);
        pc_input_free(&script2);
        if (sa1_trace && fclose(sa1_trace)) {
            fprintf(stderr, "cannot write %s\n", sa1_trace_path);
            rc = 2;
        }
        if (rom_trace_path && m0_rom_trace_close(&rom_trace)) {
            fprintf(stderr, "cannot write %s\n", rom_trace_path);
            rc = 2;
        }
        return rc;
    }
#endif
    if (xh.total) {
        const m0x_machine_t m = {0, sizeof(snes_t), snapshot_save, snapshot_load, 0};
        if (!m0xh_run(&xh, &m, explore_locations, explore_play, 0)) {
            fprintf(stderr, "explore: no memory for the first snapshot\n");
            return 2;
        }
        machine.frames = xh.x.frames; /* the snapshots rewound it */
    } else {
        for (unsigned f = 0; f < frames; f++) {
            if (input2_path) snes_set_joypad2(pad_report(pc_input_keys(&script2, f)));
            run_frame(pad_report(pc_input_keys(&script, f)));
        }
    }
    pc_input_free(&script);
    pc_input_free(&script2);
    if (rom_trace_path && m0_rom_trace_close(&rom_trace)) {
        fprintf(stderr, "cannot write %s\n", rom_trace_path);
        return 2;
    }
    if (dump_ppu) { /* the PPU's registers $2100-$213F as the game left them */
        for (unsigned r = 0; r < 0x40; r++)
            {
            if (!(r & 15)) fprintf(stderr, "\n21%02x:", r);
            fprintf(stderr, " %02x", machine.ppu_regs[r]);
        }
        fprintf(stderr, "\n");
    }
    if (vram_out) { /* VRAM (64 KiB), CGRAM (512 bytes), OAM (544 bytes), for inspection */
        FILE *vf = fopen(vram_out, "wb");
        if (vf) {
            fwrite(machine.vram, 1, sizeof machine.vram, vf);
            fwrite(machine.cgram, 1, sizeof machine.cgram, vf);
            fwrite(machine.oam, 1, sizeof machine.oam, vf);
            fclose(vf);
        }
    }
    if (wram_dump < 0x20000u) {
        for (unsigned a = wram_dump; a < wram_dump + 64 && a < 0x20000u; a++)
            fprintf(stderr, "%s%02x", (a & 15) ? " " : "\nwram ", machine.wram[a]);
        fprintf(stderr, "\n");
    }
    uint8_t *image = malloc(256u * 224u * 3u);
    if (!image) { fprintf(stderr, "cannot allocate image\n"); return 2; }
    memcpy(image, machine.screen, 256u * 224u * 3u); /* the frame as displayed */
    if (capture) {
        FILE *out = fopen(capture, "wb");
        if (!out) { fprintf(stderr, "cannot write %s\n", capture); free(image); return 2; }
        fprintf(out, "P6\n256 224\n255\n");
        if (fwrite(image, 1, 256u * 224u * 3u, out) != 256u * 224u * 3u || fclose(out)) {
            fprintf(stderr, "cannot write capture\n"); free(image); return 2;
        }
    }
    free(image);

    const uint32_t h = snes_run_hash();
    const uint32_t image_hash = snes_image_hash();
    const uint32_t audio_hash = snes_audio_hash(audio, audio_n);
    if (wav_path && audio_n) { /* 32000 Hz, 16-bit stereo */
        FILE *out = fopen(wav_path, "wb");
        if (!out) { fprintf(stderr, "cannot write %s\n", wav_path); return 2; }
        const uint32_t data_bytes = (uint32_t)(audio_n * sizeof *audio);
        const uint8_t header[] = {
            'R','I','F','F', 0,0,0,0, 'W','A','V','E', 'f','m','t',' ',
            16,0,0,0, 1,0, 2,0, 0x80,0x7d,0,0, 0,0x25,3,0, 4,0, 16,0,
            'd','a','t','a', (uint8_t)data_bytes, (uint8_t)(data_bytes >> 8),
            (uint8_t)(data_bytes >> 16), (uint8_t)(data_bytes >> 24),
        };
        uint8_t hdr[44];
        memcpy(hdr, header, sizeof header);
        const uint32_t riff = data_bytes + 36;
        hdr[4] = (uint8_t)riff; hdr[5] = (uint8_t)(riff >> 8);
        hdr[6] = (uint8_t)(riff >> 16); hdr[7] = (uint8_t)(riff >> 24);
        if (fwrite(hdr, 1, 44, out) != 44 ||
            fwrite(audio, sizeof *audio, audio_n, out) != audio_n || fclose(out)) {
            fprintf(stderr, "cannot write the wav\n");
            return 2;
        }
    }
    free(audio);
    if (coverage) {
        FILE *out = fopen(coverage, "w");
        if (!out) { fprintf(stderr, "cannot write %s\n", coverage); return 2; }
        fprintf(out, "# m0boy SNES coverage: K:PC address, the contexts it ran under"
                     " (K, DBR, direct page, M/X/E flags; K lowest, up to %d),"
                     " 65816 instructions started,"
                     " d = reached by RTS/RTL/RTI/a jump through a pointer/an interrupt\n", SNES_CTX_MAX);
        for (uint32_t i = 0; i < COV_SLOTS; i++) {
            if (!cov || !cov[i].pc || cov[i].pc > 0xFFFFFFu) continue;
            fprintf(out, "%06x", cov[i].pc);
            for (unsigned c = 0; c < cov[i].ctx_n; c++)
                fprintf(out, " %010llx", (unsigned long long)cov[i].ctx[c]);
            fprintf(out, " %u%s\n", (unsigned)cov[i].hits, cov[i].dyn ? " d" : "");
        }
        fclose(out);
    }
    if (sa1_trace && fclose(sa1_trace)) {
        fprintf(stderr, "cannot write %s\n", sa1_trace_path);
        return 2;
    }
    printf("frames=%u cycles=%u k=%02x pc=%04x run_hash=%08x image_hash=%08x audio_hash=%08x sram_dirty=%u\n",
           machine.frames, (unsigned)machine.cpu.cycles, machine.cpu.k, machine.cpu.pc, h, image_hash,
           audio_hash, machine.sram_dirty);
    return 0;
}
