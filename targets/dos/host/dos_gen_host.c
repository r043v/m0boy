/* Generated desktop harness for a DOS flat LE program.  The program is
 * embedded by the generator (src/dos_cart.c); with DOS_GEN_NATIVE the
 * translated regions run first, and anything they do not cover falls back to
 * the shared dos_x86 interpreter.  --interp forces the interpreter oracle and
 * --ram-dump/--ppm give the RAM and VGA mode 13h image.  M0_COVERAGE=... writes
 * the interpreted instruction heads in deepeel's coverage v1 format.
 * M0_RAMCODE=... writes the interpreted heads whose bytes are not the file's
 * (unpacked or rewritten code), with those bytes, for m0recomp --coverage.
 * --capture F records the machine (DRP1 stream, `desync ingest`) every
 * --capture-every instructions, in deepeel's DOS `cpu` and `ram` layout.
 * --video opens the common PC window (dos_window.c). */
#include "dos_config.h"
#include "dos_hash.h"
#include "dos_le.h"
#include "dos_services.h"
#include "dos_x86.h"
#ifdef DOS_GEN_NATIVE
#include "dos_gen.h"
#endif
#include "m0_partial_cov.h"
#include "dos_scout.h"
#ifdef DOS_HOST_SDL
#include "dos_window.h"
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

extern const uint8_t dos_program[];
extern const unsigned dos_program_size;
extern const char dos_program_name[];

#ifdef DOS_GEN_NATIVE
extern int dos_gen_step(DosX86 *cpu, const DosX86Bus *bus, uint64_t limit, uint64_t *executed);
static int dos_native = 1;
#endif

enum { RAM_SIZE = 16 << 20 };

typedef struct {
    uint8_t *ram;
    uint32_t *source;
    uint64_t audio_hash;
    uint64_t audio_frames;
#ifdef DOS_HOST_SDL
    SDL_AudioDeviceID audio;
#endif
} DosGenHost;

static uint8_t read_ram(void *context, uint32_t linear) {
    const DosGenHost *host = context;
    return linear < RAM_SIZE ? host->ram[linear] : 0;
}

static void write_ram(void *context, uint32_t linear, uint8_t value) {
    DosGenHost *host = context;
    if (linear < RAM_SIZE) host->ram[linear] = value;
}

static void host_audio(void *context, const int16_t *samples, unsigned frames) {
    DosGenHost *host = context;
    host->audio_hash = dos_hash64(host->audio_hash, samples, (size_t)frames * 4u);
    host->audio_frames += frames;
#ifdef DOS_HOST_SDL
    if (host->audio) pc_audio_queue(host->audio, samples, frames * 2, DOS_AUDIO_RATE);
#endif
}

/* One DRP1 frame: the registers, then the first MiB (deepeel's DOS RAM). */
enum { CAPTURE_RAM = 0x100000 };

static void put_le(FILE *f, uint32_t value, unsigned bytes) {
    for (unsigned i = 0; i < bytes; ++i) fputc((int)((value >> (8 * i)) & 0xff), f);
}

/* The CPU block is laid out as deepeel's machine declares it: for a real-mode program the fourteen words
 * ax cx dx bx sp bp si di ip cs ds es ss flags, otherwise the 32-bit registers. */
static void capture_frame(FILE *f, uint32_t step, const DosX86 *cpu, const uint8_t *ram, bool real_mode) {
    static const unsigned selectors[6] = { X86_ES, X86_CS, X86_SS, X86_DS, X86_FS, X86_GS };
    static const unsigned real[4] = { X86_CS, X86_DS, X86_ES, X86_SS };
    const uint32_t cpu_bytes = real_mode ? 14 * 2 : 8 * 4 + 4 + 4 + 6 * 2;
    put_le(f, step, 4);
    put_le(f, 2 + (1 + 3 + 4 + cpu_bytes) + (1 + 3 + 4 + CAPTURE_RAM), 4);
    put_le(f, 2, 2);
    put_le(f, 3, 1); fputs("cpu", f); put_le(f, cpu_bytes, 4);
    if (real_mode) {
        for (unsigned i = 0; i < 8; ++i) put_le(f, cpu->reg[i], 2);
        put_le(f, cpu->eip, 2);
        for (unsigned i = 0; i < 4; ++i) put_le(f, cpu->seg[real[i]].selector, 2);
        put_le(f, cpu->eflags & 0x0fd7, 2);
    } else {
        for (unsigned i = 0; i < 8; ++i) put_le(f, cpu->reg[i], 4);
        put_le(f, cpu->eip, 4);
        put_le(f, cpu->eflags, 4);
        for (unsigned i = 0; i < 6; ++i) put_le(f, cpu->seg[selectors[i]].selector, 2);
    }
    put_le(f, 3, 1); fputs("ram", f); put_le(f, CAPTURE_RAM, 4);
    fwrite(ram, 1, CAPTURE_RAM, f);
}

static void write_ppm(const char *path, const DosServices *services, const uint8_t *ram) {
    FILE *f = fopen(path, "wb");
    if (!f) return;
    fprintf(f, "P6\n320 200\n255\n");
    for (unsigned y = 0; y < 200; ++y) {
        for (unsigned x = 0; x < 320; ++x) {
            uint8_t px[3] = {0, 0, 0};
            if (services->video_mode == 0x13) {
                unsigned index = ram[0xa0000u + y * 320u + x];
                for (unsigned c = 0; c < 3; ++c)
                    px[c] = (uint8_t)((services->dac[index][c] << 2) |
                                      (services->dac[index][c] >> 4));
            }
            fwrite(px, 1, 3, f);
        }
    }
    fclose(f);
}

/* The interpreted instruction at the program counter, as a coverage line. */
static void report_head(const DosX86 *cpu, const uint32_t *source) {
    const uint32_t pc = cpu->seg[X86_CS].base + cpu->eip;
    if (pc < RAM_SIZE && source[pc] != UINT32_MAX) {
        const uint32_t off = source[pc];
        if (m0_cov_fresh(((uint64_t)off << 1) | 1u))
            /* the generic kernel's linear form: bank = index >> 14,
             * offset = the full physical index */
            m0_cov_add(off, "%x %x 21 1 1", (unsigned)(off >> 14), (unsigned)off);
    }
}

typedef struct {
    DosX86 *cpu;
    DosServices *services;
    const DosX86Bus *bus;
    const uint32_t *source;
    int cov_report;
} ScoutRun;

static DosX86Result scout_advance(void *context, uint64_t limit, uint64_t *ran) {
    const ScoutRun *run = context;
    DosX86 *cpu = run->cpu;
    dos_services_timer(run->bus, cpu);
#ifdef DOS_GEN_NATIVE
    if (dos_native && !cpu->halted) {
        const uint64_t slice = dos_services_timer_slice(run->services, cpu, limit);
        if (dos_gen_step(cpu, run->bus, slice, ran)) return DOS_X86_OK;
    }
#else
    (void)limit;
#endif
    if (!cpu->halted && run->cov_report) report_head(cpu, run->source);
    const DosX86Result result = dos_x86_execute(cpu, run->bus, NULL);
    *ran = 1;
    return result;
}

int main(int argc, char **argv) {
    uint64_t steps = 10000000ull;
    uint64_t clock_limit = UINT64_MAX;
    const char *ram_dump = NULL, *ppm_path = NULL, *capture_path = NULL;
    uint64_t capture_every = 1;
    int video = 0, bounded = 0;
    for (int i = 1; i < argc; ++i) {
        if (!strcmp(argv[i], "--steps") && i + 1 < argc) steps = strtoull(argv[++i], NULL, 0), bounded = 1;
        else if (!strcmp(argv[i], "--video")) video = 1;
        else if (!strcmp(argv[i], "--frames") && i + 1 < argc)
            clock_limit = strtoull(argv[++i], NULL, 0) * (uint64_t)DOS_FRAME_STEPS;
        else if (!strcmp(argv[i], "--ram-dump") && i + 1 < argc) ram_dump = argv[++i];
        else if (!strcmp(argv[i], "--ppm") && i + 1 < argc) ppm_path = argv[++i];
        else if (!strcmp(argv[i], "--capture") && i + 1 < argc) capture_path = argv[++i];
        else if (!strcmp(argv[i], "--capture-every") && i + 1 < argc) capture_every = strtoull(argv[++i], NULL, 0);
        else if (!strcmp(argv[i], "--interp")) {
#ifdef DOS_GEN_NATIVE
            dos_native = 0;
#endif
        } else {
            fprintf(stderr, "usage: %s [--steps N] [--frames N] [--video] [--interp] "
                            "[--ram-dump F] [--ppm F] [--capture F [--capture-every N]]\n", argv[0]);
            return 2;
        }
    }
    if (video && !bounded) steps = UINT64_MAX;
    if (clock_limit < steps) steps = clock_limit;
#ifndef DOS_HOST_SDL
    if (video) {
        fprintf(stderr, "dos_gen_host: SDL2 video is unavailable in this build\n");
        return 2;
    }
#endif
    uint8_t *ram = calloc(RAM_SIZE, 1);
    uint32_t *source = malloc((size_t)RAM_SIZE * sizeof *source);
    if (!ram || !source) return 2;
    memset(source, 0xff, (size_t)RAM_SIZE * sizeof *source);
    DosX86 cpu;
    DosServices services;
    DosLeEntry entry;
    const DosLeResult loaded = dos_le_load(dos_program, dos_program_size, ram, source, RAM_SIZE, &entry);
    if (loaded == DOS_LE_OK) {
        if (!dos_services_start(&services, &cpu, ram, RAM_SIZE, &entry, dos_program_name)) {
            fprintf(stderr, "dos_gen_host: no room for the DOS startup environment\n");
            free(ram);
            free(source);
            return 1;
        }
    } else {
        DosMzEntry mz;
#ifdef DOS_PROGRAM_COM
        const int com = 1;
#else
        const int com = 0;
#endif
        if (!dos_mz_load(dos_program, dos_program_size, com, ram, &mz)) {
            fprintf(stderr, "dos_gen_host: not a loadable LE, MZ or COM program\n");
            free(ram);
            free(source);
            return 1;
        }
        for (uint32_t i = 0; i < mz.load_size; ++i) source[DOS_MZ_BASE + i] = mz.file_base + i;
        dos_services_start_real(&services, &cpu, ram, &mz, dos_program_name);
        dos_memext_start(&services.memext, ram, DOS_MEMEXT_POOL_SIZE);
    }
    /* a scout is told where the program it was built from lies, for the files beside it */
    const char *scout_rom = dos_scouting() ? getenv("M0_SCOUT_ROM") : NULL;
    DosGenHost host = { .ram = ram, .source = source,
                        .audio_hash = UINT64_C(14695981039346656037) };
    const DosX86Bus bus = {
        .read = read_ram, .write = write_ram, .interrupt = dos_services_interrupt,
        .direct = ram, .direct_size = RAM_SIZE, .audio = host_audio,
        .port = dos_services_port, .clock = dos_services_clock,
        .program_path = scout_rom && *scout_rom ? scout_rom : dos_program_name, .context = &host, .device = &services
    };
    static const char cov_header[] =
        "# deepeel dos coverage v1: bank offset flags(1=exec,4=speculative,8=data,"
        "16=suspect,32=start) hits run\n";
    const int cov_report = m0_cov_on(cov_header);
    if (dos_scouting()) {
        ScoutRun run = { &cpu, &services, &bus, source, cov_report };
        const DosScout scout = { &cpu, &services, &bus, ram, source, RAM_SIZE, scout_advance, &run };
        dos_scout_run(&scout);
    }
    const char *ramcode_path = getenv("M0_RAMCODE");
    if (ramcode_path && !*ramcode_path) ramcode_path = NULL;
    FILE *ramcode = ramcode_path ? fopen(ramcode_path, "w") : NULL;
    uint8_t *ramcode_seen = ramcode ? calloc(RAM_SIZE / 8u, 1) : NULL;
    if (ramcode_path && !ramcode_seen) {
        fprintf(stderr, "dos_gen_host: cannot write %s\n", ramcode_path);
        return 1;
    }
    if (ramcode) fputs("# m0 dos ramcode v1: address bytes\n", ramcode);
    uint64_t step = 0, capture_at = 0;
    FILE *capture = NULL;
    if (capture_path) {
        capture = fopen(capture_path, "wb");
        if (!capture || !capture_every) {
            fprintf(stderr, "dos_gen_host: cannot capture to %s\n", capture_path);
            return 1;
        }
        fputs("DRP1", capture);
    }
    DosX86Result result = DOS_X86_OK;
#ifdef DOS_HOST_SDL
    static DosDisplay display;
    if (video) {
        if (!dos_window_open(&display)) {
            fprintf(stderr, "dos_gen_host: SDL2: %s\n", SDL_GetError());
            return 1;
        }
        host.audio = pc_audio_open(DOS_AUDIO_RATE);
    }
#endif
    while (step < steps && result == DOS_X86_OK) {
        dos_services_timer(&bus, &cpu); /* first: a capture sees the interrupt taken, as the explorer does */
        if (capture && step >= capture_at) {
            capture_frame(capture, (uint32_t)step + 1, &cpu, ram, services.real_mode); /* frames count from 1 */
            capture_at = step + capture_every;
        }
#ifdef DOS_GEN_NATIVE
        if (dos_native && !cpu.halted) {
            uint64_t ran = 0;
            /* a capture stops the translated code on its boundary */
            const uint64_t stop = capture && capture_at < steps ? capture_at : steps;
            uint64_t slice = dos_services_timer_slice(&services, &cpu, stop - step);
#ifdef DOS_HOST_SDL
            if (video) slice = dos_window_slice(&display, &cpu, slice);
#endif
            if (dos_gen_step(&cpu, &bus, slice, &ran)) {
                step += ran;
#ifdef DOS_HOST_SDL
                if (video && !dos_window_run(&display, &services, &bus, &cpu, ram)) break;
#endif
                continue;
            }
        }
#endif
        if (!cpu.halted && cov_report) report_head(&cpu, source);
        if (!cpu.halted && ramcode) {
            const uint32_t pc = cpu.seg[X86_CS].base + cpu.eip;
            if (pc <= RAM_SIZE - 15u && !(ramcode_seen[pc >> 3] & 1u << (pc & 7)) &&
                (source[pc] >= dos_program_size || ram[pc] != dos_program[source[pc]])) {
                ramcode_seen[pc >> 3] |= (uint8_t)(1u << (pc & 7));
                fprintf(ramcode, "%x ", (unsigned)pc);
                for (unsigned i = 0; i < 15; ++i) fprintf(ramcode, "%02x", ram[pc + i]); /* the longest x86 */
                fputc('\n', ramcode);
            }
        }
        result = dos_x86_execute(&cpu, &bus, NULL);
        if (result != DOS_X86_OK) break;
        ++step;
#ifdef DOS_HOST_SDL
        if (video && !dos_window_run(&display, &services, &bus, &cpu, ram)) break;
#endif
    }
    if (capture) fclose(capture);
    if (ramcode) fclose(ramcode);
    free(ramcode_seen);
#ifdef DOS_HOST_SDL
    if (host.audio) SDL_CloseAudioDevice(host.audio);
    host.audio = 0;
    if (video) dos_window_close(&display);
#endif
    const uint32_t run_hash = dos_hash_u32_32(dos_image_hash(&services, ram, RAM_SIZE),
                                              (uint32_t)host.audio_hash)
                              ^ (uint32_t)(host.audio_hash >> 32);
    printf("steps=%llu EIP=%08x opcode=%02x status=%d video=%02x run_hash=%08x "
           "state_hash=%016llx audio_hash=%016llx\n",
           (unsigned long long)step, cpu.eip, cpu.eip < RAM_SIZE ? ram[cpu.eip] : 0,
           (int)result, services.video_mode, run_hash,
           (unsigned long long)dos_state_hash(&cpu, ram, RAM_SIZE),
           (unsigned long long)host.audio_hash);
    if (ram_dump) {
        FILE *f = fopen(ram_dump, "wb");
        if (!f || fwrite(ram, 1, RAM_SIZE, f) != RAM_SIZE) {
            if (f) fclose(f);
            fprintf(stderr, "dos_gen_host: cannot write %s\n", ram_dump);
            free(ram);
            free(source);
            return 1;
        }
        fclose(f);
    }
    if (ppm_path) write_ppm(ppm_path, &services, ram);
    free(ram);
    free(source);
    return result != DOS_X86_OK && result != DOS_X86_HALTED;
}
