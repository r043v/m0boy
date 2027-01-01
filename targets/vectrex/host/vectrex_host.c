#include "vectrex.h"
#include "pc_frontend.h"
#ifndef VX_SCALE
#define VX_SCALE 1 /* the video bench rasterises larger pictures */
#endif
#define VX_W (VX_GRID * VX_SCALE)
#define VX_H (VX_GRID * VX_SCALE)
#include <SDL.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "m0_explore_host.h"
#define M0_TRAIN_NO_TAIL /* the explorer's snapshots are the machine state alone */
#include "m0_train.h"
static uint8_t pixels[VX_W * VX_H];
static uint8_t bios_image[8192];
static m0xh_t xh;      /* --explore: the coverage-guided player (needs --coverage) */
static Vectrex *explore_v;
/* every stroke the core draws, hashed: the run's fingerprint */
static uint32_t run_hash = 2166136261u;
static void state_read(void *data, uint32_t bytes, void *ctx) {
  if (fread(data, 1, bytes, (FILE *)ctx) != bytes) {
    fprintf(stderr, "state file too short\n");
    exit(2);
  }
}
static void state_write(void *data, uint32_t bytes, void *ctx) {
  if (fwrite(data, 1, bytes, (FILE *)ctx) != bytes) {
    fprintf(stderr, "cannot write state\n");
    exit(2);
  }
}
static void hash32(uint32_t x) {
  for (int i = 0; i < 4; i++) {
    run_hash ^= (x >> (i * 8)) & 255;
    run_hash *= 16777619u;
  }
}
/* the phosphor fades to 3/4 each frame: p - ceil(p / 4), 64 pixels at a
 * time, and most of a vector screen is black */
typedef uint8_t Px16 __attribute__((vector_size(16)));
static void decay(void) {
  unsigned i = 0;
  for (; i + 64 <= VX_W * VX_H; i += 64) {
    Px16 w[4];
    memcpy(w, pixels + i, 64);
    const Px16 any = w[0] | w[1] | w[2] | w[3];
    uint64_t lit[2];
    memcpy(lit, &any, 16);
    if (!(lit[0] | lit[1]))
      continue;
    for (int k = 0; k < 4; k++) /* a true comparison is all ones: -1 */
      w[k] = w[k] - (w[k] >> 2) + (Px16)((w[k] & 3) != 0);
    memcpy(pixels + i, w, 64);
  }
  for (; i < VX_W * VX_H; i++)
    pixels[i] = (uint8_t)(pixels[i] * 3u / 4u);
}
static void plot(int x, int y, unsigned z) {
  uint8_t *p = &pixels[(unsigned)y * VX_W + (unsigned)x];
  if (*p < z)
    *p = (uint8_t)z;
}
void vx_draw(Vectrex *v, int32_t x0, int32_t y0, int32_t x1, int32_t y1,
             unsigned z, unsigned cycles) {
  (void)v;
  hash32((uint32_t)x0);
  hash32((uint32_t)y0);
  hash32((uint32_t)x1);
  hash32((uint32_t)y1);
  hash32(z << 16 | cycles);
  x0 >>= 8;
  y0 >>= 8;
  x1 >>= 8;
  y1 >>= 8;
  if (xh.on)
    return; /* the explorer hashes the strokes, it does not draw them */
  if (!vx_clip(&x0, &y0, &x1, &y1, VX_W, VX_H))
    return;
  int dx = abs(x1 - x0), sx = x0 < x1 ? 1 : -1, dy = -abs(y1 - y0),
      sy = y0 < y1 ? 1 : -1, err = dx + dy;
  /* the beam's dwell: a dot lit for long is brighter than a stroke */
  unsigned bright = z * 2;
  if (!dx && !dy)
    bright = z * (2 + cycles / 4);
  if (bright > 255)
    bright = 255;
  for (;;) {
    plot(x0, y0, bright);
    if (x0 == x1 && y0 == y1)
      break;
    int e = err * 2;
    if (e >= dy) {
      err += dy;
      x0 += sx;
    }
    if (e <= dx) {
      err += dx;
      y0 += sy;
    }
  }
}
/* the phosphor's green, for the window */
static void show(uint32_t *rgb) {
  for (unsigned i = 0; i < VX_W * VX_H; ++i) {
    uint8_t z = pixels[i];
    rgb[i] = 0xff000000u | ((uint32_t)(z / 6) << 16) | ((uint32_t)z << 8) | (z / 5);
  }
}
static int load_bios(Vectrex *v, const char *path) {
  FILE *f = fopen(path, "rb");
  if (!f) {
    perror(path);
    return 0;
  }
  uint8_t data[8192];
  size_t n = fread(data, 1, 8192, f);
  int extra = fgetc(f);
  fclose(f);
  if ((n != 4096 && n != 8192) || extra != EOF) {
    fprintf(stderr, "Vectrex BIOS must be exactly 4096 or 8192 bytes\n");
    return 0;
  }
  memset(bios_image, 0xff, 8192);
  memcpy(bios_image + 8192 - n, data, n);
  v->bios = bios_image;
  return 1;
}
static int save_ppm(const char *path) {
  FILE *f = fopen(path, "wb");
  if (!f)
    return 0;
  fprintf(f, "P6\n%d %d\n255\n", VX_W, VX_H);
  for (unsigned i = 0; i < VX_W * VX_H; i++) {
    uint8_t z = pixels[i];
    uint8_t rgb[] = {(uint8_t)(z / 6), z, (uint8_t)(z / 5)};
    fwrite(rgb, 1, 3, f);
  }
  fclose(f);
  return 1;
}
static void le16(FILE *f, unsigned n) {
  fputc(n & 255, f);
  fputc((n >> 8) & 255, f);
}
static void le32(FILE *f, unsigned n) {
  le16(f, n);
  le16(f, n >> 16);
}
static void wav_header(FILE *f, unsigned samples) {
  rewind(f);
  fwrite("RIFF", 1, 4, f);
  le32(f, 36 + samples * 2);
  fwrite("WAVEfmt ", 1, 8, f);
  le32(f, 16);
  le16(f, 1);
  le16(f, 1);
  le32(f, 44100);
  le32(f, 88200);
  le16(f, 2);
  le16(f, 16);
  fwrite("data", 1, 4, f);
  le32(f, samples * 2);
}
static uint32_t ram_hash(const Vectrex *v) {
  uint32_t h = 2166136261u;
  for (unsigned i = 0; i < sizeof v->ram; i++)
    h = (h ^ v->ram[i]) * 16777619u;
  return h;
}
/* the second controller's buttons sit 16 bits up */
static void input(Vectrex *v, uint32_t k) {
  v->joy_x = k & PC_LEFT ? 0 : k & PC_RIGHT ? 255 : 128;
  v->joy_y = k & PC_UP ? 255 : k & PC_DOWN ? 0 : 128;
  v->buttons = (k & PC_A ? 1 : 0) | (k & PC_B ? 2 : 0) |
               (k & PC_C ? 4 : 0) | (k & PC_D ? 8 : 0);
  const uint16_t k2 = (uint16_t)(k >> 16);
  v->joy2_x = k2 & PC_LEFT ? 0 : k2 & PC_RIGHT ? 255 : 128;
  v->joy2_y = k2 & PC_UP ? 255 : k2 & PC_DOWN ? 0 : 128;
  v->buttons |= (uint8_t)((k2 & PC_A ? 0x10 : 0) | (k2 & PC_B ? 0x20 : 0) |
                          (k2 & PC_C ? 0x40 : 0) | (k2 & PC_D ? 0x80 : 0));
  v->via.ay[14] = ~v->buttons;
}
/* a held-input script: "frame buttons" lines, buttons by name (none,
 * up down left right a b c d), held from that frame on — the shape the
 * Game Boy harness records and m0search.py generates and converts */
static const char *const key_names[] = {"up",  "down",  "left",  "right",  "a",  "b",  "c",  "d",
                                        "up2", "down2", "left2", "right2", "a2", "b2", "c2", "d2"};
static const uint32_t key_bits[] = {PC_UP, PC_DOWN, PC_LEFT, PC_RIGHT, PC_A, PC_B, PC_C, PC_D,
                                    PC_UP << 16, PC_DOWN << 16, PC_LEFT << 16, PC_RIGHT << 16,
                                    PC_A << 16, PC_B << 16, PC_C << 16, PC_D << 16};
static struct { unsigned frame; uint32_t keys; } *script;
static unsigned script_n, script_pos;
static uint32_t script_held;
static FILE *record_file;
static uint32_t record_last;
static uint32_t script_keys(unsigned frame) {
  while (script_pos < script_n && script[script_pos].frame <= frame)
    script_held = script[script_pos++].keys;
  return script_held;
}
static void record_keys(unsigned frame, uint32_t k) {
  if (!record_file || k == record_last)
    return;
  record_last = k;
  fprintf(record_file, "%u ", frame);
  if (!k)
    fputs("none", record_file);
  for (unsigned i = 0, first = 1; i < 16; i++)
    if (k & key_bits[i]) {
      fprintf(record_file, "%s%s", first ? "" : "+", key_names[i]);
      first = 0;
    }
  fputc('\n', record_file);
}
/* m0_train_pad: a b select start are the four buttons, then the stick */
static uint32_t explore_buttons(unsigned p) {
  return (p & 1 ? PC_A : 0) | (p & 2 ? PC_B : 0) | (p & 4 ? PC_C : 0) | (p & 8 ? PC_D : 0) |
         (p & 16 ? PC_RIGHT : 0) | (p & 32 ? PC_LEFT : 0) | (p & 64 ? PC_UP : 0) | (p & 128 ? PC_DOWN : 0);
}
#ifdef VX_NATIVE
#include "vx_gen.h"
#ifdef VX_GEN_STATS
extern uint32_t vx_gen_calls, vx_gen_steps;
#endif
#endif
#ifdef VX_COVERAGE
extern uint32_t vx_coverage_hits[65536];
extern uint32_t vx_coverage_locations; /* distinct addresses played */
static int save_coverage(const char *path) {
  FILE *f = fopen(path, "w");
  if (!f)
    return 0;
  fprintf(f, "# deepeel vectrex coverage v1: bank offset flags hits @address ~context\n");
  for (unsigned pc = 0; pc < 65536; pc++)
    if (vx_coverage_hits[pc])
      fprintf(f, "%02x %04x 21 %u @%04x ~0\n", pc >> 14, pc & 0x3fff,
              vx_coverage_hits[pc], pc);
  return fclose(f) == 0;
}
/* --explore frames (m0_explore.h through m0_explore_host.h): the
 * coverage-guided player, from the start or from snapshots that reached
 * code never seen; needs --coverage, plays with no --input, no sound and
 * no picture (the strokes' hash stays).  A snapshot is the machine's own
 * state stream (vx_machine_state_io) through the snapshot's bytes; the
 * bus maps and the BIOS pointer go untouched across a load. */
static uint8_t *snap_buf;
static uint32_t snap_pos;
static int snap_load;
static void snap_io(void *data, uint32_t bytes, void *ctx) {
  (void)ctx;
  if (snap_load)
    memcpy(data, snap_buf + snap_pos, bytes);
  else
    memcpy(snap_buf + snap_pos, data, bytes);
  snap_pos += bytes;
}
static void snapshot_save(void *ctx, void *state) {
  (void)ctx;
  snap_buf = (uint8_t *)state;
  snap_pos = 0;
  snap_load = 0;
  vx_machine_state_io(explore_v, snap_io, 0, 0);
}
static void snapshot_load(void *ctx, const void *state) {
  (void)ctx;
  snap_buf = (void *)state;
  snap_pos = 0;
  snap_load = 1;
  vx_machine_state_io(explore_v, snap_io, 0, 1);
}
static unsigned explore_keys(unsigned k) {
  unsigned keys = 0;
  if (k & M0X_RIGHT) keys |= PC_RIGHT;
  if (k & M0X_LEFT) keys |= PC_LEFT;
  if (k & M0X_UP) keys |= PC_UP;
  if (k & M0X_DOWN) keys |= PC_DOWN;
  if (k & M0X_B1) keys |= PC_A;
  if (k & M0X_B2) keys |= PC_B;
  return keys;
}
static uint32_t explore_locations(void) { return vx_coverage_locations; }
static void explore_play(unsigned count) {
  (void)count; /* the segments bound themselves: m0x_keys ends them */
  while (!xh.stop) {
    input(explore_v, explore_keys(m0xh_keys(&xh, explore_keys)));
    decay();
    vx_frame(explore_v);
    /* a discovery stops the frame run at this boundary: the machine is
     * checkpointed with the observation, the segment goes on */
    m0xh_seen(&xh, vx_coverage_locations);
  }
}
static int explore_again(void) { return 1; }
static void explore(void) {
  const m0x_machine_t m = {0, vx_machine_state_bytes(), snapshot_save, snapshot_load, 0};
  m0xh_run(&xh, &m, explore_locations, explore_play, explore_again);
}
#endif
#ifdef M0_ROM_EXTERNAL
#include "m0_rom_ext.h"
#include "vx_rom_id.h"
#endif
static Vectrex *quick_v; /* F5/F7: the machine and the picture on its screen */
static void quick_state(PcBlockIo io, void *ctx, int load) {
  vx_machine_state_io(quick_v, io, ctx, load);
  io(pixels, (uint32_t)sizeof pixels, ctx);
}

int main(int argc, char **argv) {
#ifdef M0_ROM_EXTERNAL
  m0_romx_args(&argc, argv);
  if (!(vectrex_cart = m0_romx_load(VX_ROM_EXPECT_SIZE, VX_ROM_EXPECT_CRC32, VX_ROM_NAME))) return 2;
#endif
  const char *bios = 0, *ppm = 0, *wav = 0, *coverage = 0, *input_path = 0,
             *record_path = 0, *save_state = 0, *load_state = 0;
  int frames = 0, full_boot = 0, interp = 0;
  for (int i = 1; i < argc; i++) {
    if (!strcmp(argv[i], "--bios") && i + 1 < argc)
      bios = argv[++i];
    else if (!strcmp(argv[i], "--frames") && i + 1 < argc)
      frames = atoi(argv[++i]);
    else if (!strcmp(argv[i], "--ppm") && i + 1 < argc)
      ppm = argv[++i];
    else if (!strcmp(argv[i], "--wav") && i + 1 < argc)
      wav = argv[++i];
    else if (!strcmp(argv[i], "--input") && i + 1 < argc)
      input_path = argv[++i];
    else if (!strcmp(argv[i], "--record-input") && i + 1 < argc)
      record_path = argv[++i];
    else if (!strcmp(argv[i], "--full-boot"))
      full_boot = 1;
    else if (!strcmp(argv[i], "--interp"))
      interp = 1;
    else if (!strcmp(argv[i], "--coverage") && i + 1 < argc)
      coverage = argv[++i];
    // axis 9: this host no longer discovers code on its own — deepeel
        // explores and the recompiler consumes its maps
    else if (!strcmp(argv[i], "--explore") && i + 1 < argc) {
        fprintf(stderr, "vectrex_host: --explore is retired: deepeel explores and the recompiler consumes its maps; this host records coverage by playing (--input, --coverage).\n");
        return 2;
        }
    else if (m0xh_arg(&xh, argc, argv, &i)) { /* --explore, --random */ }
    else if (!strcmp(argv[i], "--save-state") && i + 1 < argc)
      save_state = argv[++i];
    else if (!strcmp(argv[i], "--load-state") && i + 1 < argc)
      load_state = argv[++i];
    else {
      fprintf(stderr,
              "usage: %s --bios BIOS.vec [--frames N] [--ppm shot.ppm] [--wav "
              "sound.wav] "
              "[--input buttons.input] [--record-input play.input] "
              "[--full-boot] [--interp] [--coverage profile.cov] "
              "[--explore frames --random seed] "
              "[--save-state file] [--load-state file]\n",
              argv[0]);
      return 2;
    }
  }
  /* a scout (deepeel explores with this build): snapshots and pad come from
   * m0_train.h, no window, until its seconds are up */
  const int training = m0_training();
  if (!bios)
    bios = getenv("M0_SCOUT_BIOS");
  if (!bios) {
    fprintf(stderr, "--bios is required\n");
    return 2;
  }
  if (xh.total && !coverage) {
    fprintf(stderr, "--explore needs --coverage: the explorer's novelty is the trace\n");
    return 2;
  }
#ifndef VX_COVERAGE
  if (xh.total) {
    fprintf(stderr, "--explore: this build does not record coverage\n");
    return 2;
  }
#endif
  Vectrex *v = calloc(1, sizeof *v);
  if (!v)
    return 1;
  explore_v = v;
  if (!load_bios(v, bios)) {
    free(v);
    return 1;
  }
#ifdef VX_NATIVE
  /* the recompiled code folds the system ROM it was built with */
  if (interp)
    vx_native = 0;
  else if (vx_gen_bios_sum && vx_gen_bios_sum != vx_bios_sum(v->bios)) {
    fprintf(stderr, "this BIOS is not the one the code was recompiled with: "
                    "interpreting\n");
    vx_native = 0;
  }
#else
  (void)interp;
#endif
#ifndef VX_COVERAGE
  if (coverage) {
    fprintf(stderr, "--coverage: this build does not record it\n");
    return 2;
  }
#endif
  if (input_path) {
    FILE *in = fopen(input_path, "r");
    char line[256];
    unsigned cap = 0;
    if (!in) {
      perror(input_path);
      return 2;
    }
    while (fgets(line, sizeof line, in)) {
      char buttons[128];
      unsigned at, keys = 0;
      if (line[0] == '#' || sscanf(line, "%u %127s", &at, buttons) != 2)
        continue;
      for (char *tok = strtok(buttons, "+"); tok; tok = strtok(0, "+")) {
        unsigned i = 0;
        while (i < 16 && strcmp(tok, key_names[i]))
          i++;
        if (i == 16 && strcmp(tok, "none")) {
          fprintf(stderr, "%s: unknown button '%s'\n", input_path, tok);
          fclose(in);
          return 2;
        }
        if (i < 16)
          keys |= key_bits[i];
      }
      if (script_n == cap) {
        cap = cap ? cap * 2 : 256;
        script = realloc(script, cap * sizeof *script);
        if (!script)
          return 1;
      }
      script[script_n].frame = at;
      script[script_n++].keys = keys;
    }
    fclose(in);
  }
  vx_reset(v);
  if (full_boot)
    v->fast_boot = 0;
  int frame = 0;
  uint64_t audio_fraction = 0;
  if (load_state) {
    FILE *in = fopen(load_state, "rb");
    char magic[8];
    if (!in) { perror(load_state); return 2; }
    if (fread(magic, 1, 8, in) != 8 || memcmp(magic, "VXSTATE1", 8)) {
      fprintf(stderr, "invalid Vectrex state\n");
      fclose(in);
      return 2;
    }
    vx_machine_state_io(v, state_read, in, 1);
    state_read(pixels, (uint32_t)sizeof pixels, in);
    state_read(&run_hash, (uint32_t)sizeof run_hash, in);
    state_read(&frame, (uint32_t)sizeof frame, in);
    state_read(&audio_fraction, (uint32_t)sizeof audio_fraction, in);
    fclose(in);
  }
  int headless = frames > 0 || xh.total != 0 || training;
  if (SDL_Init(headless ? SDL_INIT_TIMER
                        : SDL_INIT_VIDEO | SDL_INIT_EVENTS | SDL_INIT_AUDIO)) {
    fprintf(stderr, "SDL: %s\n", SDL_GetError());
    return 1;
  }
  PcFrontend pc = {0};
  SDL_AudioDeviceID audio_device = 0;
  FILE *wav_file = 0;
  unsigned wav_samples = 0;
  if (wav) {
    wav_file = fopen(wav, "wb+");
    if (!wav_file) {
      perror(wav);
      return 1;
    }
    wav_header(wav_file, 0);
  }
  if (!headless) {
    if (!pc_frontend_open(&pc, "m0boy Vectrex", VX_W, VX_H)) return 1;
    pc.nominal_hz = 50.0; /* the 20 ms frame */
    audio_device = pc_audio_open(44100);
  }
  if (record_path && !headless) {
    record_file = fopen(record_path, "w");
    if (!record_file) {
      perror(record_path);
      return 1;
    }
  }
  const int stop_frame = frames > 0 ? frame + frames : 0;
  if (xh.total) {
    explore();
    frame = (int)xh.x.frames; /* the snapshots rewound it */
  } else
  while (frames <= 0 || frame < stop_frame) {
    if (!headless) {
      pc_frontend_poll(&pc, 1);
      if (pc.quit) break;
      quick_v = v;
      pc_frontend_states(&pc, argv[0], "vectrex", quick_state);
      const uint16_t k = pc_frontend_buttons(&pc);
      record_keys((unsigned)frame, k);
      input(v, k);
    } else if (training) {
      FILE *t = m0_train_frame();
      if (t) {
        vx_machine_state_io(v, m0_train_read, t, 1);
        m0_train_loaded(t);
      } else if (m0_train_over) { /* no snapshot: from power on, other buttons */
        m0_train_over = 0;
        vx_reset(v);
      }
      input(v, explore_buttons(m0_train_pad));
    } else if (script) {
      input(v, script_keys((unsigned)frame));
    }
    decay();
    audio_fraction += 44100u * VX_FRAME_CYCLES;
    unsigned sample_count = (unsigned)(audio_fraction / 1500000u);
    audio_fraction %= 1500000u;
    int16_t audio_samples[1024];
    if (sample_count > 1024)
      sample_count = 1024;
    vx_frame_audio(v, audio_samples, sample_count, 44100);
    frame++;
    if (audio_device) { /* the common device is stereo */
      int16_t both[2 * 1024];
      for (unsigned i = 0; i < sample_count; i++)
        both[2 * i] = both[2 * i + 1] = audio_samples[i];
      pc_audio_queue(audio_device, both, sample_count * 2, 44100);
    }
    if (wav_file) {
      fwrite(audio_samples, sizeof(int16_t), sample_count, wav_file);
      wav_samples += sample_count;
    }
    if (training) {
      FILE *kept = m0_scout_due();
      if (kept) {
        vx_machine_state_io(v, m0_train_write, kept, 0);
        m0_scout_saved(kept);
      }
      if (m0_train_draw()) {
        static uint32_t seen[VX_W * VX_H];
        show(seen);
        m0_train_screen(VX_W, VX_H, seen);
      }
    }
    if (!headless) {
      static uint32_t rgb[VX_W * VX_H];
      show(rgb);
      pc_frontend_present(&pc, rgb, VX_W, VX_H, VX_W);
      pc_frontend_pace(&pc);
    }
  }
  if (save_state) {
    FILE *out = fopen(save_state, "wb");
    if (!out) { perror(save_state); return 2; }
    state_write("VXSTATE1", 8, out);
    vx_machine_state_io(v, state_write, out, 0);
    state_write(pixels, (uint32_t)sizeof pixels, out);
    state_write(&run_hash, (uint32_t)sizeof run_hash, out);
    state_write(&frame, (uint32_t)sizeof frame, out);
    state_write(&audio_fraction, (uint32_t)sizeof audio_fraction, out);
    if (fclose(out)) { perror(save_state); return 2; }
  }
  if (ppm && !save_ppm(ppm)) {
    perror(ppm);
    return 1;
  }
  if (wav_file) {
    wav_header(wav_file, wav_samples);
    fclose(wav_file);
  }
  if (record_file && fclose(record_file))
    perror(record_path);
#ifdef VX_COVERAGE
  if (coverage && !save_coverage(coverage)) {
    perror(coverage);
    return 1;
  }
#endif
#if defined(VX_NATIVE) && defined(VX_GEN_STATS)
  if (vx_native)
    printf("native calls=%u interpreted=%u\n", vx_gen_calls, vx_gen_steps);
#endif
  printf("frames=%d pc=%04x cycles=%llu illegal=%u segments=%u "
         "a=%02x b=%02x x=%04x y=%04x u=%04x s=%04x dp=%02x cc=%02x "
         "via=%02x,%02x t1=%04x t2=%04x ifr=%02x c825=%02x%02x ram=%08x\n"
         "run_hash=%08x\n",
         frame, v->cpu.pc, (unsigned long long)v->cpu.cycles, v->cpu.illegal,
         v->via.segments, v->cpu.a, v->cpu.b,
         v->cpu.x, v->cpu.y, v->cpu.u, v->cpu.s, v->cpu.dp, v->cpu.cc,
         v->via.ora, v->via.orb, v->via.t1, v->via.t2, v->via.ifr, v->ram[0x25],
         v->ram[0x26], ram_hash(v), run_hash);
  pc_frontend_close(&pc);
  if (audio_device)
    SDL_CloseAudioDevice(audio_device);
  SDL_Quit();
  free(v);
  return 0;
}
