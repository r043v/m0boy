/* Generated desktop harness for a WonderSwan project: the cartridge is
 * embedded in ws_cart.c (or loaded at run time with --rom-external), the
 * machine boots as the PC window does (BizHawk timing and start IO), and
 * the run prints the image and state fingerprints.  With WS_GEN_NATIVE the
 * same binary can play the interpreter oracle: --interp switches ws_native
 * off. */
#include "ws.h"
#if defined(WS_INSTRUMENT) && defined(WS_GEN_NATIVE)
#include "ws_config.h"
#include "ws_gen.h"
#endif
#include "ws_bizhawk_boot.h"
#include "m0_state_io.h"
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef M0_ROM_EXTERNAL
#include "m0_rom_ext.h"
#include "ws_rom_id.h"
extern const uint8_t *ws_rom_data;
extern const unsigned ws_rom_size;
#else
extern const uint8_t ws_rom_data[];
extern const unsigned ws_rom_size;
#endif
#ifdef WS_GEN_NATIVE
extern int ws_native;
#endif

static uint8_t read_rom(void *context, uint32_t offset)
{
    (void)context;
    return ws_rom_data[offset];
}

static uint32_t pixels[WS_HEIGHT * WS_WIDTH];

static void capture_line(void *context, const Ws *ws, unsigned line)
{
    (void)context;
    uint16_t row[WS_WIDTH];
    ws_render_line_rgb(ws, line, row);
    for (unsigned x = 0; x < WS_WIDTH; ++x)
        pixels[line * WS_WIDTH + x] = 0xff000000u |
            (((uint32_t)(row[x] >> 8) & 15u) * 17u) << 16 |
            (((uint32_t)(row[x] >> 4) & 15u) * 17u) << 8 |
            ((uint32_t)(row[x] & 15u) * 17u);
}

#ifdef WS_INSTRUMENT
/* --trace: one DRP1 frame record per video frame (deepeel `desync ingest`),
 * with the work RAM, the picture, the frame's sound samples and the ordered
 * interrupts and port writes, so that two modes are compared by desync. */
enum { TRACE_BLOCK = 16384 };
static uint8_t trace_audio[TRACE_BLOCK], trace_events[TRACE_BLOCK];
static uint32_t audio_fill, events_fill, trace_lost;
static uint32_t audio_hash = 2166136261u;

static void put32(uint8_t *p, uint32_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24); }

static void append(uint8_t *block, uint32_t *fill, const uint8_t *data, unsigned n)
{
    if (*fill + n > TRACE_BLOCK) { ++trace_lost; return; }
    memcpy(block + *fill, data, n);
    *fill += n;
}

static void capture_audio(void *context, uint8_t speaker, int16_t left, int16_t right)
{
    (void)context;
    const uint8_t s[6] = {speaker, 0, (uint8_t)left, (uint8_t)((uint16_t)left >> 8),
                          (uint8_t)right, (uint8_t)((uint16_t)right >> 8)};
    for (unsigned i = 0; i < sizeof s; ++i) audio_hash = (audio_hash ^ s[i]) * 16777619u;
    append(trace_audio, &audio_fill, s, sizeof s);
}

/* desync's event records: clock, kind | argument << 16, pc, value.  The clock
 * and the pc stay zero: the true port keeps neither, and the order is what
 * the two sides must share. */
static void capture_event(unsigned kind, unsigned a, unsigned b)
{
    uint8_t e[16] = {0};
    put32(e + 4, (kind == WS_TRACE_IRQ ? 1u : 4u) | (uint32_t)a << 16);
    put32(e + 12, b);
    append(trace_events, &events_fill, e, sizeof e);
}

static void trace_block(FILE *f, const char *name, const void *data, uint32_t bytes)
{
    uint8_t head[4];
    fputc((int)strlen(name), f);
    fputs(name, f);
    put32(head, bytes);
    fwrite(head, 1, 4, f);
    fwrite(data, 1, bytes, f);
}

/* The bytes state_hash covers (ws_state_io), with a `.map` sidecar naming the
 * fields so that desync reports "state +off (field)". */
static uint8_t trace_state[sizeof(Ws) + 1u];
static uint32_t state_fill;

static void collect_state(void *data, uint32_t bytes, void *ctx)
{
    (void)ctx;
    if (state_fill + bytes <= sizeof(Ws)) {
        memcpy(trace_state + state_fill, data, bytes);
        state_fill += bytes;
    }
}

static int write_state_map(const char *path)
{
    FILE *f = fopen(path, "w");
    if (!f) return 0;
#define F(member) fprintf(f, "state\t%u\t%u\t%s\n", (unsigned)offsetof(Ws, member), (unsigned)sizeof(((Ws *)0)->member), #member)
    F(system_control);
#if WS_ENABLE_COLOR
    F(video_mode); F(dma_control); F(dma_source); F(dma_target); F(dma_length);
    F(audio.dma_source); F(audio.dma_length); F(audio.dma_clocks); F(audio.dma_control); F(audio.pcm_output);
#endif
    F(flash); F(rtc); F(audio.sweep_clock); F(audio.pending); F(audio.due); F(audio.phase); F(audio.noise);
    F(audio.index); F(audio.io); F(audio.sample_clock); F(uart_tx_clocks); F(internal_eeprom); F(cart_eeprom);
    F(internal_nv); F(cart_nv); F(sram_bank); F(ram); F(display); F(sprites); F(line); F(line_clock); F(line_shown);
    F(line_override); F(frames); F(keys); F(key_select); F(rom_linear); F(rom_bank); F(rom_window);
    F(reg); F(cs); F(ip); F(ds); F(es); F(ss); F(flags); F(timer_reload); F(timer_count); F(timer_control);
    F(irq_base); F(irq_enable); F(irq_pending); F(halted); F(irq_shadow); F(stack_shadow); F(nmi_enabled);
    F(nmi_pending); F(low_battery);
#undef F
    return !fclose(f);
}

static void trace_frame(FILE *f, Ws *ws, unsigned frame)
{
    uint8_t regs[28], head[10];
    const uint16_t values[14] = {ws->reg[0], ws->reg[1], ws->reg[2], ws->reg[3], ws->reg[4], ws->reg[5],
                                 ws->reg[6], ws->reg[7], ws->cs, ws->ip, ws->ds, ws->es, ws->ss, ws->flags};
    for (unsigned i = 0; i < 14; ++i) { regs[2 * i] = (uint8_t)values[i]; regs[2 * i + 1] = (uint8_t)(values[i] >> 8); }
    const struct { const char *name; const void *data; uint32_t bytes; } blocks[] = {
        {"wram", ws->ram, sizeof ws->ram}, {"screen", pixels, sizeof pixels}, {"audio", trace_audio, audio_fill},
        {"events", trace_events, events_fill}, {"regs", regs, sizeof regs}, {"state", trace_state, sizeof(Ws)},
    };
    state_fill = 0;
    ws_state_io(ws, collect_state, NULL, 0);
    uint32_t size = 2;
    for (unsigned i = 0; i < 6; ++i) size += 5 + (uint32_t)strlen(blocks[i].name) + blocks[i].bytes;
    put32(head, frame);
    put32(head + 4, size);
    head[8] = 6;
    head[9] = 0;
    fwrite(head, 1, sizeof head, f);
    for (unsigned i = 0; i < 6; ++i) trace_block(f, blocks[i].name, blocks[i].data, blocks[i].bytes);
    audio_fill = events_fill = 0;
}

/* --sync-log: `sp <clock> <linear pc>` lines for `desync syncpoints`. */
static FILE *sync_log;

static void log_sync(const void *machine)
{
    const Ws *ws = machine;
    fprintf(sync_log, "sp %llu %05x\n", (unsigned long long)ws_stats.clocks, (unsigned)ws_address(ws->cs, ws->ip));
}

static void print_stats(void)
{
    static const char *const why[WS_WHY_COUNT] = {"off", "no_entry", "event", "shadow", "trap", "pending", "observer"};
    unsigned regions = 0;
    for (unsigned i = 0; i < sizeof ws_stats.region_seen; ++i)
        for (unsigned b = 0; b < 8; ++b) regions += (ws_stats.region_seen[i] >> b) & 1;
    printf("stats regions_entered=%u entries=%llu waits=%llu interpreted:", regions,
           (unsigned long long)ws_stats.entered, (unsigned long long)ws_stats.waits);
    for (unsigned i = 0; i < WS_WHY_COUNT; ++i) printf(" %s=%llu", why[i], (unsigned long long)ws_stats.interpreted[i]);
    printf("\n");
}
#endif

static void state_write(void *data, uint32_t bytes, void *ctx) { fwrite(data, 1, bytes, (FILE *)ctx); }
static void state_read(void *data, uint32_t bytes, void *ctx)
{
    if (fread(data, 1, bytes, (FILE *)ctx) != bytes) {
        fprintf(stderr, "short state file\n");
        exit(2);
    }
}

#ifdef WS_INSTRUMENT
/* A schedule contains no buttons. Only the movie supplies those. Include
 * reads so a replay can end between a row selection and its first read. */
static struct {
    FILE *schedule, *movie, *reads, *ram;
    unsigned frame, selector, writes, count, input_frame, dump_at;
    const char *dump_path;
    unsigned irq_frame, pc, mask, active;
    char op;
    int replay, finished, failed;
} pad;

static void pad_next(void)
{
    char line[80], extra;
    unsigned frame, selector;
    char op;
    if (!fgets(line, sizeof line, pad.schedule)) goto invalid;
    if (line[0] == 'I') {
        if (!ws_irq_shadow_trace ||
            sscanf(line, "I %u %x %x %x %c", &pad.irq_frame, &pad.pc, &pad.mask, &pad.active, &extra) != 4 ||
            pad.mask > 255 || (pad.active & ~pad.mask)) goto invalid;
        pad.op = 'I';
        return;
    }
    if (sscanf(line, "%c %u %x %c", &op, &frame, &selector, &extra) == 3) {
        if (op == 'E' && frame == pad.writes && selector == pad.count &&
            fgetc(pad.schedule) == EOF && !ferror(pad.schedule)) {
            pad.finished = 1;
            return;
        }
        if ((op == 'W' || op == 'R') && frame && frame >= pad.frame && !(selector & ~0x70u)) {
            pad.op = op;
            pad.frame = frame;
            pad.selector = selector;
            return;
        }
    }
invalid:
    fprintf(stderr, "invalid or incomplete pad schedule after %u writes and %u reads\n", pad.writes, pad.count);
    pad.failed = 1;
}

/* Observe the first transition to enabled interrupts before dispatch.
 * Older schedules have only W/R events and need no start-up rendezvous. */
static void pad_irq(Ws *ws, WsLineSink sink, void *context)
{
    ws_irq_shadow_trace = NULL;
    if (pad.failed || pad.finished) return;
    unsigned pc = ((unsigned)ws->cs << 16) | ws->ip;
    unsigned mask = ws->irq_enable;
    if (!pad.replay) {
        fprintf(pad.schedule, "I %u %08x %x %x\n", ws->frames, pc, mask, ws->irq_pending & mask);
        return;
    }
    if (pad.op != 'I') return;
#ifdef WS_GEN_NATIVE
    if (pc == pad.pc && mask == pad.mask && ws_native && ws_gen_port && pad.active) {
        for (unsigned i = 0; i < 512 && ws->frames <= pad.irq_frame && !(ws->irq_pending & mask); ++i)
            ws_gen_port_wait(ws, sink, context);
    }
#else
    (void)sink;
    (void)context;
#endif
    if (pc != pad.pc || mask != pad.mask || (ws->irq_pending & mask) != pad.active) {
        fprintf(stderr, "pad IRQ: expected PC/mask/active %08x/%02x/%02x at frame %u, "
                        "got %08x/%02x/%02x at frame %u\n",
                pad.pc, pad.mask, pad.active, pad.irq_frame, pc, mask, ws->irq_pending & mask, ws->frames);
        pad.failed = 1;
        return;
    }
    pad_next();
}

static int pad_event(const Ws *ws, char op)
{
    if (pad.failed || pad.finished) return 0;
    if (!pad.replay)
        fprintf(pad.schedule, "%c %u %x\n", op, ws->frames + 1, ws->key_select);
    else if (pad.op != op || pad.selector != ws->key_select) {
        fprintf(stderr, "pad event %u: expected %c %02x, got %c %02x\n",
                pad.writes + pad.count + 1, pad.op, pad.selector, op, ws->key_select);
        pad.failed = 1;
        return 0;
    }
    return 1;
}

static void pad_write(Ws *ws)
{
    if (!pad_event(ws, 'W')) return;
    ++pad.writes;
    if (!pad.replay) return;
    while (pad.input_frame < pad.frame) {
        unsigned keys;
        if (fscanf(pad.movie, "%x", &keys) != 1 || (keys & ~0xffeu)) {
            fprintf(stderr, "invalid input at frame %u\n", pad.input_frame + 1);
            pad.failed = 1;
            return;
        }
        ws_set_keys(ws, (uint16_t)keys);
        ++pad.input_frame;
    }
    pad_next();
}

static void pad_read(const Ws *ws, unsigned value)
{
    if (!pad_event(ws, 'R')) return;
    ++pad.count;
    if (pad.reads) fputc(value, pad.reads);
    if (pad.dump_at == pad.count) {
        FILE *f = fopen(pad.dump_path, "wb");
        if (!f) { perror(pad.dump_path); pad.failed = 1; return; }
        size_t bytes = fwrite(ws->ram, 1, sizeof ws->ram, f);
        if (fclose(f) || bytes != sizeof ws->ram) { pad.failed = 1; return; }
    }
    if (pad.ram) {
        uint64_t hash = UINT64_C(14695981039346656037);
        for (size_t i = 0; i < sizeof ws->ram; ++i)
            hash = (hash ^ ws->ram[i]) * UINT64_C(1099511628211);
        for (unsigned i = 0; i < 8; ++i) fputc((int)(hash >> (8 * i) & 255), pad.ram);
    }
    if (pad.replay) pad_next();
}

#endif

int main(int argc, char **argv)
{
#ifdef M0_ROM_EXTERNAL
    m0_romx_args(&argc, argv);
    if (!(ws_rom_data = m0_romx_load(WS_ROM_EXPECT_SIZE, WS_ROM_EXPECT_CRC32, WS_ROM_NAME))) return 2;
#endif
    unsigned limit = 60, done = 0;
    const char *ppm_path = NULL, *ram_path = NULL, *save_path = NULL, *load_path = NULL;
    const char *input_path = NULL;
#ifdef WS_INSTRUMENT
    const char *trace_path = NULL, *sync_path = NULL;
    int stats = 0, trace_lines = 0; /* a record per scanline instead of per frame */
    unsigned records = 0;
    const char *record = NULL, *replay = NULL, *reads = NULL, *ram_hash = NULL;
    int legacy = 0;
#endif
    for (int i = 1; i < argc; ++i) {
        if (!strcmp(argv[i], "--frames") && i + 1 < argc) limit = (unsigned)strtoul(argv[++i], NULL, 10);
        else if (!strcmp(argv[i], "--ppm") && i + 1 < argc) ppm_path = argv[++i];
        else if (!strcmp(argv[i], "--ram-dump") && i + 1 < argc) ram_path = argv[++i];
        else if (!strcmp(argv[i], "--save-state") && i + 1 < argc) save_path = argv[++i];
        else if (!strcmp(argv[i], "--load-state") && i + 1 < argc) load_path = argv[++i];
        else if (!strcmp(argv[i], "--input") && i + 1 < argc) input_path = argv[++i];
#ifdef WS_INSTRUMENT
        else if (!strcmp(argv[i], "--trace") && i + 1 < argc) trace_path = argv[++i];
        else if (!strcmp(argv[i], "--trace-lines")) trace_lines = 1;
        else if (!strcmp(argv[i], "--sync-log") && i + 1 < argc) sync_path = argv[++i];
        else if (!strcmp(argv[i], "--pad-record") && i + 1 < argc) record = argv[++i];
        else if (!strcmp(argv[i], "--pad-replay") && i + 1 < argc) replay = argv[++i];
        else if (!strcmp(argv[i], "--pad-reads") && i + 1 < argc) reads = argv[++i];
        else if (!strcmp(argv[i], "--pad-ram") && i + 1 < argc) ram_hash = argv[++i];
        else if (!strcmp(argv[i], "--pad-dump") && i + 2 < argc) {
            pad.dump_at = (unsigned)strtoul(argv[++i], NULL, 10);
            if (!pad.dump_at) { fprintf(stderr, "pad read numbers start at 1\n"); return 2; }
            pad.dump_path = argv[++i];
        }
        else if (!strcmp(argv[i], "--legacy-cygne")) legacy = 1;
        else if (!strcmp(argv[i], "--stats")) stats = 1;
#endif
        else if (!strcmp(argv[i], "--interp")) {
#ifdef WS_GEN_NATIVE
            ws_native = 0;
#endif
        } else {
            fprintf(stderr, "usage: %s [--frames N] [--ppm f] [--ram-dump f] [--save-state f] [--load-state f] [--input f] [--interp] [--trace f.drp] [--trace-lines] [--sync-log f] [--stats] [--legacy-cygne] [--pad-record f | --pad-replay f] [--pad-reads f] [--pad-ram f] [--pad-dump N f]\n", argv[0]);
            return 2;
        }
    }
    static Ws ws;
    if (!ws_boot_model(&ws, (WsRom){read_rom, NULL, ws_rom_size, ws_rom_data}, true, NULL)) {
        fprintf(stderr, "not a WonderSwan cartridge the runtime can map\n");
        return 2;
    }
    ws.bizhawk_timing = true;
    ws.line = WS_HEIGHT + 1;
#ifdef WS_INSTRUMENT
    if (legacy) {
        ws.bizhawk_legacy = true;
#if WS_ENABLE_COLOR
        memcpy(ws.ram + 0x75ac, "A_C1n_c1", 8);
#endif
    }
#endif
    ws_boot_bizhawk(&ws);
    FILE *input = input_path ? fopen(input_path, "r") : NULL;
    if (input_path && !input) { perror(input_path); return 2; }
    if (load_path) {
        FILE *f = fopen(load_path, "rb");
        if (!f) { perror(load_path); return 2; }
        ws_state_io(&ws, state_read, f, 1);
        fclose(f);
    }
    uint8_t *sram = NULL;
    if (ws.cart_sram_size) {
        sram = calloc(1, ws.cart_sram_size);
        if (!sram || !ws_attach_sram(&ws, sram, ws.cart_sram_size)) return 2;
    }
    unsigned input_frame = 0;
#ifdef WS_INSTRUMENT
    if ((record && replay) || ((record || replay) && (!input || load_path)) ||
        ((reads || ram_hash || pad.dump_at) && !record && !replay)) {
        fprintf(stderr, "pad recording/replay requires --input, one schedule and a fresh boot\n");
        return 2;
    }
    if (record || replay) {
        pad.replay = replay != NULL;
        pad.schedule = fopen(record ? record : replay, record ? "w" : "r");
        if (!pad.schedule) { perror(record ? record : replay); return 2; }
        if (reads && !(pad.reads = fopen(reads, "wb"))) { perror(reads); return 2; }
        if (ram_hash && !(pad.ram = fopen(ram_hash, "wb"))) { perror(ram_hash); return 2; }
        ws_irq_shadow_trace = pad_irq;
        ws_key_write_trace = pad_write;
        ws_key_read_trace = pad_read;
        if (replay) {
            pad.movie = input;
            input = NULL;
            pad_next();
        }
    }
    FILE *trace = NULL;
    if (sync_path) {
        if (!(sync_log = fopen(sync_path, "w"))) { perror(sync_path); return 2; }
        ws_sync_trace = log_sync;
    }
    if (trace_path) {
        if (!(trace = fopen(trace_path, "wb"))) { perror(trace_path); return 2; }
        fwrite("DRP1", 1, 4, trace);
        char map[4096];
        snprintf(map, sizeof map, "%s.fields", trace_path);
        if (!write_state_map(map)) { perror(map); return 2; }
        ws.audio.sink = capture_audio;
        ws_event_trace = capture_event;
    }
#endif
    WsStep result = WS_STEP_OK;
    uint64_t steps = 0;
    while (result == WS_STEP_OK && done < limit) {
#ifdef WS_INSTRUMENT
        if (pad.finished || pad.failed) break;
#endif
        if (input) {
            unsigned keys;
            while (input_frame <= ws.frames) {
                int valid = fscanf(input, "%x", &keys) == 1;
#ifdef WS_INSTRUMENT
                if (record && valid && (keys & ~0xffeu)) valid = 0;
#endif
                if (!valid) {
#ifdef WS_INSTRUMENT
                    if (record) { fprintf(stderr, "invalid input at frame %u\n", input_frame + 1); return 2; }
#endif
                    fclose(input); input = NULL; break;
                }
                ws_set_keys(&ws, (uint16_t)keys);
                ++input_frame;
            }
        }
        const unsigned target = ws.frames + 1;
        while (ws.frames != target && result == WS_STEP_OK) {
#ifdef WS_INSTRUMENT
            const unsigned line = ws.line;
#endif
            result = ws_step_with_video(&ws, capture_line, NULL);
            ++steps;
#ifdef WS_INSTRUMENT
            if (pad.finished || pad.failed) break;
            if (trace && trace_lines && ws.line != line) trace_frame(trace, &ws, ++records);
#endif
        }
#ifdef WS_INSTRUMENT
        if (pad.finished || pad.failed) break;
#endif
        ++done;
#ifdef WS_INSTRUMENT
        if (trace && !trace_lines) trace_frame(trace, &ws, done);
#endif
    }
#ifdef WS_INSTRUMENT
    if (pad.schedule) {
        if (record && done == limit && ws.frames == limit)
            fprintf(pad.schedule, "E %u %x\n", pad.writes, pad.count);
        else if (!pad.finished) pad.failed = 1;
        if (pad.dump_at > pad.count) pad.failed = 1;
        FILE *files[] = {pad.schedule, pad.movie, pad.reads, pad.ram};
        for (unsigned i = 0; i < 4; ++i)
            if (files[i] && (ferror(files[i]) || fclose(files[i]))) pad.failed = 1;
        fprintf(stderr, "pad: %u writes, %u reads%s\n", pad.writes, pad.count,
                pad.failed ? " (incomplete or I/O error)" : "");
        if (pad.failed) return 2;
    }
    if (trace) {
        if (ferror(trace) || fclose(trace) || trace_lost) {
            fprintf(stderr, "trace: write error or %u events/samples lost\n", trace_lost);
            return 2;
        }
        printf("audio_hash=%08x\n", audio_hash);
    }
    if (sync_log && fclose(sync_log)) { perror(sync_path); return 2; }
    if (stats) print_stats();
#endif
    if (input) fclose(input);
    uint32_t hash = 2166136261u;
    for (unsigned i = 0; i < WS_WIDTH * WS_HEIGHT; ++i) hash = (hash ^ pixels[i]) * 16777619u;
    printf("frames=%u pc=%04x:%04x run_hash=%08x state_hash=%016llx steps=%llu\n",
           done, ws.cs, ws.ip, hash, (unsigned long long)ws_state_hash(&ws),
           (unsigned long long)steps);
    if (ppm_path) {
        FILE *f = fopen(ppm_path, "wb");
        if (!f) return 2;
        fprintf(f, "P6\n%u %u\n255\n", WS_WIDTH, WS_HEIGHT);
        for (unsigned i = 0; i < WS_WIDTH * WS_HEIGHT; ++i) {
            const uint8_t px[3] = {(uint8_t)(pixels[i] >> 16), (uint8_t)(pixels[i] >> 8), (uint8_t)pixels[i]};
            fwrite(px, 1, 3, f);
        }
        fclose(f);
    }
    if (ram_path) {
        FILE *f = fopen(ram_path, "wb");
        if (!f || fwrite(ws.ram, 1, sizeof ws.ram, f) != sizeof ws.ram) return 2;
        fclose(f);
    }
    if (save_path) {
        FILE *f = fopen(save_path, "wb");
        if (!f) return 2;
        ws_state_io(&ws, state_write, f, 0);
        fclose(f);
    }
    free(sram);
#ifdef WS_INSTRUMENT
    if (pad.finished) return 0;
#endif
    return result == WS_STEP_HALTED || (limit && done >= limit) ? 0 : 1;
}
