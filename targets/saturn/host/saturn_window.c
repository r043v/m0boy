#include "saturn_window.h"
#if __has_include("../host/pc_frontend.h")
#include "../host/pc_frontend.h"
#else
#include "../../consoles/pc/pc_frontend.h"
#endif
#include "saturn_vdp.h"
#include "saturn_devices.h"
#include "saturn_ticks.h"
#ifdef SATURN_HOST_VULKAN
#include "saturn_vulkan.h"
#endif

#include <SDL.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static uint64_t window_mono_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

// Diagnostic: DEEPEEL_SAT_VAUDIT=1 reports the host split of the play loop (emulation, presentation,
// per-frame averages) at exit, so the video front end can be audited against the emulator itself.
typedef struct {
    uint64_t emu_ns, present_ns, pump_ns, frames;
} WindowAudit;
static WindowAudit window_audit;

// DEEPEEL_SATURN_CAPTURE_FRAMES="300,600" with DEEPEEL_SATURN_CAPTURE_PREFIX=dir/name: at each listed
// frame write two PPMs, prefix-gpuNNN.ppm (the Vulkan composition, saturn_vulkan_capture) and
// prefix-swNNN.ppm (the software renderer over the same VBlank-in view), for pixel comparisons.
static unsigned capture_list[64], capture_n, capture_i;
static const char *capture_prefix;
static void capture_frames_init(void)
{
    capture_prefix = getenv("DEEPEEL_SATURN_CAPTURE_PREFIX");
    const char *e = getenv("DEEPEEL_SATURN_CAPTURE_FRAMES");
    while (e && *e && capture_n < sizeof capture_list / sizeof *capture_list) {
        char *end;
        const unsigned long v = strtoul(e, &end, 0);
        if (end == e) break;
        capture_list[capture_n++] = (unsigned)v;
        e = *end == ',' ? end + 1 : end;
    }
}

typedef struct {
    Saturn *saturn;
#ifdef SATURN_HOST_VULKAN
    SaturnVulkan *video;
#endif
    PcFrontend pc;   /* the window, its keys and pads, snapshot, record and replay (consoles/pc) */
    uint32_t *pixels;
    SDL_AudioDeviceID audio;
    unsigned audio_count;
    int16_t pcm[2048];
} Player;

static const PcButton layout[] = {   // pad bit order
    { SDL_SCANCODE_UP, SDL_CONTROLLER_BUTTON_DPAD_UP, 1u << 0 }, { SDL_SCANCODE_DOWN, SDL_CONTROLLER_BUTTON_DPAD_DOWN, 1u << 1 },
    { SDL_SCANCODE_LEFT, SDL_CONTROLLER_BUTTON_DPAD_LEFT, 1u << 2 }, { SDL_SCANCODE_RIGHT, SDL_CONTROLLER_BUTTON_DPAD_RIGHT, 1u << 3 },
    { SDL_SCANCODE_Z, SDL_CONTROLLER_BUTTON_A, 1u << 4 }, { SDL_SCANCODE_X, SDL_CONTROLLER_BUTTON_B, 1u << 5 },
    { SDL_SCANCODE_C, SDL_CONTROLLER_BUTTON_RIGHTSHOULDER, 1u << 6 }, { SDL_SCANCODE_RETURN, SDL_CONTROLLER_BUTTON_START, 1u << 7 },
    { SDL_SCANCODE_A, SDL_CONTROLLER_BUTTON_X, 1u << 8 }, { SDL_SCANCODE_S, SDL_CONTROLLER_BUTTON_Y, 1u << 9 },
    { SDL_SCANCODE_D, SDL_CONTROLLER_BUTTON_LEFTSHOULDER, 1u << 10 }, { SDL_SCANCODE_Q, PC_PAD_LEFT_TRIGGER, 1u << 11 },
    { SDL_SCANCODE_W, PC_PAD_RIGHT_TRIGGER, 1u << 12 },
};

static void audio_sample(void *user, int16_t left, int16_t right)
{
    Player *p = user;
    if (p->audio_count + 2 > sizeof p->pcm / sizeof *p->pcm) return;
    p->pcm[p->audio_count++] = left;
    p->pcm[p->audio_count++] = right;
}

static void capture_write_ppm(const char *path, const uint32_t *pixels, unsigned w, unsigned h)
{
    pc_write_ppm(path, pixels, PC_PIX_ARGB8888, w, h, w);
}

#ifdef SATURN_HOST_VULKAN
// the picture the GPU composes, at the size the game shows (320 x 224 up to 352 x 256 and above), as ARGB
static const uint32_t *vulkan_picture(Player *p, unsigned *width, unsigned *height)
{
    static uint32_t dots[SATURN_VDP_MAX_W * SATURN_VDP_MAX_H];
    return saturn_vulkan_render(p->video, p->saturn, NULL, dots, width, height) ? dots : NULL;
}
#endif

// F5: the state, and the pictures of the next frames
static void snapshot(Player *p)
{
    SaturnStateDump *dump = malloc(sizeof *dump);
    if (dump) saturn_state_dump(p->saturn, dump);
    capture_prefix = pc_frontend_snapshot_start(&p->pc, p->saturn->state.frame, dump, dump ? sizeof *dump : 0);
    free(dump);
    for (capture_n = 0, capture_i = 0; capture_n < PC_SNAPSHOT_FRAMES; capture_n++)
        capture_list[capture_n] = (unsigned)p->saturn->state.frame + 1 + capture_n;
}

static void capture_frames(Player *p, uint64_t frame)
{
    if (capture_i >= capture_n || (uint64_t)capture_list[capture_i] != frame) return;
    capture_i++;
    const char *prefix = capture_prefix;
    if (!prefix) return;
#ifdef SATURN_HOST_VULKAN
    if (p->video) {
        unsigned gw, gh;
        const uint32_t *dots = vulkan_picture(p, &gw, &gh);
        if (dots) {
            char path[1024];
            snprintf(path, sizeof path, "%s-gpu%u.ppm", prefix, (unsigned)frame);
            capture_write_ppm(path, dots, gw, gh);
        } else fprintf(stderr, "capture: vulkan frame %u failed\n", (unsigned)frame);
        const size_t scale = saturn_vulkan_scale(p->video);
        const size_t margin = saturn_vulkan_margin(p->video);
        uint32_t *large = scale > 1 || margin || saturn_vulkan_smooth(p->video) ? malloc(scale * scale * (SATURN_VDP_MAX_W + 4 * margin) * SATURN_VDP_MAX_H * sizeof *large) : NULL;
        unsigned w, h;
        if (large && saturn_vulkan_enlarged(p->video, p->saturn, large, NULL, &w, &h)) {
            char path[1024];
            snprintf(path, sizeof path, "%s-x%u-%u.ppm", prefix, saturn_vulkan_shown_scale(p->video), (unsigned)frame);
            capture_write_ppm(path, large, w, h);
        }
        free(large);
    }
#endif
    uint32_t *pixels = malloc(SATURN_VDP_MAX_W * SATURN_VDP_MAX_H * sizeof *pixels);
    if (pixels) {
        unsigned w = 320, h = 224;
        saturn_display_begin((Saturn *)p->saturn);   // the same VBlank-in view the Vulkan composition sees
        saturn_render(p->saturn, pixels, &w, &h);
        saturn_display_end((Saturn *)p->saturn);
        char path[1024];
        snprintf(path, sizeof path, "%s-sw%u.ppm", prefix, (unsigned)frame);
        capture_write_ppm(path, pixels, w, h);
        free(pixels);
    }
}

#ifdef SATURN_HOST_VULKAN
static int draw_vdp1(void *user, const uint8_t *vram, unsigned buffer)
{
    Player *p = user;
    if (p->video && saturn_vulkan_draw_vdp1(p->video, vram, buffer, p->saturn->state.vdp1_regs[3] & 0x10,
                                            p->saturn->state.framebuffer[buffer])) return 1;
    p->saturn->draw_vdp1 = NULL;
    return 0;
}

static void access_vdp1(void *user, unsigned buffer, SaturnVdp1Access access)
{
    Player *p = user;
    if (p->video && access == SATURN_VDP1_ERASE) {
        // The runtime is about to run the automatic erase on this buffer (saturn_devices.c): replay the same
        // window on the GPU slot.  Same latched parameters, same EWDR fill word, same do-while row quirk.
        const unsigned tvm = p->saturn->state.vdp1_erase_tvm ? p->saturn->state.vdp1_erase_tvm : (p->saturn->state.vdp1_erase_rot8 ? 3u : 0u);
        const unsigned unit = tvm == 1u || tvm == 3u ? 16u : 8u;
        const unsigned ewlr = p->saturn->state.vdp1_erase_ewlr, ewrr = p->saturn->state.vdp1_erase_ewrr;
        const unsigned fw = tvm == 1u ? 1024u : 512u, fh = tvm == 3u ? 512u : 256u;
        unsigned x_start = ((ewlr >> 9) & 0x3fu) * unit, x_bound = ((ewrr >> 9) & 0x7fu) * unit;
        unsigned y_start = ewlr & 0x1ffu, y_end = ewrr & 0x1ffu;
        const unsigned single = tvm == 2u || tvm == 3u || tvm == 4u ? 8u : 1u;
        if (x_start >= x_bound || y_start > y_end) { x_bound = x_start + single; y_end = y_start; }
        if (x_start > fw) x_start = fw;
        if (x_bound > fw) x_bound = fw;
        if (y_start > fh) y_start = fh;
        if (y_end > fh) y_end = fh - 1u;
        if (y_start <= y_end && x_start < x_bound)
            saturn_vulkan_erase_vdp1(p->video, buffer, y_start, y_end, x_start, x_bound, tvm,
                                     (unsigned)p->saturn->state.vdp1_regs[6] << 8 | p->saturn->state.vdp1_regs[7]);
    }
    if (p->video && !saturn_vulkan_access_vdp1(p->video, buffer, p->saturn->state.framebuffer[buffer], access))
        fprintf(stderr, "Saturn VDP1: Vulkan framebuffer readback failed\n");
}

// On a real GPU, "1" draws the same pixels at the same speed and takes a quarter of the CPU work away.
#ifndef SATURN_VDP1_VULKAN_DEFAULT
#define SATURN_VDP1_VULKAN_DEFAULT "1"
#endif

// Gives the screen back to the software path, the VDP1 buffers with it.
static void drop_vulkan(Player *p)
{
    if (!p->video) return;
    if (p->saturn->access_vdp1) {
        access_vdp1(p, 0, SATURN_VDP1_READ);
        access_vdp1(p, 1, SATURN_VDP1_READ);
    }
    saturn_vulkan_detach_vdp1(p->video, p->saturn);
    p->saturn->draw_vdp1 = NULL;
    p->saturn->access_vdp1 = NULL;
    saturn_vulkan_close(p->video);
    p->video = NULL;
    p->pc.redraw = NULL;
    pc_frontend_drop_window(&p->pc);   // the next one is SDL's renderer's
}
#endif

static int open_window(Player *p, const char *title, Uint32 flags)
{
    if (pc_frontend_window(&p->pc, title, 960, 720, flags)) return 1;
    fprintf(stderr, "SDL window: %s\n", SDL_GetError());
    return 0;
}

#ifdef SATURN_HOST_VULKAN
// shows the machine's picture as the front end has the window set; 0: the GPU would not
static int render(Player *p)
{
    unsigned w, h;
    const unsigned events = pc_frontend_events(&p->pc);
    saturn_vulkan_window_state(p->video, p->pc.display, events & PC_WINDOW_RESIZED, events & PC_WINDOW_EXPOSED);
    return saturn_vulkan_render(p->video, p->saturn, NULL, NULL, &w, &h);
}

// P: the paused window shows its picture again
static void redraw(void *context)
{
    Player *p = context;
    if (p->video) render(p);
}
#endif

static int present(Player *p, const char *title)
{
#ifdef SATURN_HOST_VULKAN
    if (p->video) {
        if (render(p)) {
            pc_frontend_count(&p->pc);
            if (p->pc.shot_wanted) {
                unsigned sw, sh;
                const uint32_t *dots = vulkan_picture(p, &sw, &sh);
                if (dots) pc_frontend_screenshot(&p->pc, dots, PC_PIX_ARGB8888, sw, sh, sw);
                else p->pc.shot_wanted = 0;
            }
            pc_frontend_hold(&p->pc);
            return 1;
        }
        fprintf(stderr, "Saturn video: Vulkan frame failed, using software\n");
        drop_vulkan(p);
        saturn_vdp1_thread(p->saturn, 1);
    }
#endif
    if (!p->pc.window && !open_window(p, title, 0)) return 0;
    if (!p->pixels && !(p->pixels = malloc(SATURN_VDP_MAX_W * SATURN_VDP_MAX_H * sizeof *p->pixels))) return 0;
    unsigned w = 320, h = 224;
    saturn_display_begin((Saturn *)p->saturn);   // the picture as it stood at VBlank-in, like the Vulkan composition
    saturn_render(p->saturn, p->pixels, &w, &h);
    saturn_display_end((Saturn *)p->saturn);
    if (pc_frontend_present(&p->pc, p->pixels, w, h, w)) return 1;
    fprintf(stderr, "SDL window: %s\n", SDL_GetError());
    return 0;
}

int saturn_window_play(Saturn *s, const char *title, int sound, void (*lid)(Saturn *s))
{
    if (SDL_Init(SDL_INIT_VIDEO)) { fprintf(stderr, "SDL: %s\n", SDL_GetError()); return 2; }
    Player p = { .saturn = s, .pc = { .display = pc_display_default(PC_DISPLAY_FIT), .aspect = 4.0 / 3.0 } };
    p.pc.nominal_hz = saturn_is_pal(s) ? 50.0 : 59.82;
    p.pc.takes_snapshots = 1;
    p.pc.takes_lid = lid != NULL;
    int on_device = 0;
#ifdef SATURN_HOST_VULKAN
    const char *backend = getenv("DEEPEEL_SATURN_VIDEO");
    // an observer already owns the runtime's user pointer: leave the GPU hooks off
    if (!s->observe && (!backend || strcmp(backend, "software")) &&
        pc_frontend_window(&p.pc, title, 960, 720, SDL_WINDOW_VULKAN | SDL_WINDOW_ALLOW_HIGHDPI) &&
        !(p.video = saturn_vulkan_create_window(p.pc.window))) pc_frontend_drop_window(&p.pc);
    if (p.video) {
        p.pc.redraw = redraw;
        p.pc.redraw_context = &p;
        s->user = &p;
        // who draws the VDP1: "0" the CPU, "1" the GPU behind the drawing thread, "list" the GPU reading the list itself
        const char *vdp1 = getenv("DEEPEEL_SATURN_VDP1_VULKAN");
        if (!vdp1) vdp1 = saturn_vulkan_scale(p.video) > 1 || saturn_vulkan_margin(p.video) || saturn_vulkan_smooth(p.video) ? "1" : saturn_vulkan_on_gpu(p.video) ? SATURN_VDP1_VULKAN_DEFAULT : "0";   // the enlarged picture needs the GPU
        if (!strcmp(vdp1, "list")) { s->draw_vdp1 = draw_vdp1; s->access_vdp1 = access_vdp1; }
        else if (strcmp(vdp1, "0")) on_device = saturn_vulkan_attach_vdp1(p.video, s);
#ifdef SATURN_PORT
        if (on_device) saturn_port_wide((int)saturn_vulkan_margin(p.video));
#endif
        fprintf(stderr, "Saturn video: Vulkan\n");
    }
#endif
    const char *vdp1_thread = getenv("SATURN_VDP1_THREAD");   // "0": the VDP1 draws on the machine's own thread
    if (!on_device) saturn_vdp1_thread(s, !vdp1_thread || strcmp(vdp1_thread, "0"));
    if (sound && !s->observe && (p.audio = pc_audio_open(44100))) {
        s->user = &p;
        s->audio = audio_sample;
    }
    // SATURN_PADS=file.p1: replays a movie (tools/saturn_bkm.py output: 2 bytes per frame, little-endian libretro
    // joypad bits) on pad 1
    FILE *movie = getenv("SATURN_PADS") ? fopen(getenv("SATURN_PADS"), "rb") : NULL;
    // M0BOY_RECORD=FILE keeps what is pressed, a --pads record a frame (8 bytes, 3D pad); M0BOY_REPLAY=FILE plays such a
    // timeline, then the player's own pad takes over (first names: SATURN_RECORD, SATURN_WINDOW_PADS)
    if (!pc_tape_open(&p.pc.tape, "SATURN_WINDOW_PADS", "SATURN_RECORD")) return 2;
    // SATURN_TICK_LOG works here as in a --pads run: what the window plays can be compared with it
    static Ticks ticks;
    if (!ticks_open(&ticks, s)) { fprintf(stderr, "SATURN_TICK_*: no time or scene address, or unreadable file\n"); return 2; }
    const int pace = getenv("DEEPEEL_NO_PACE") == NULL;
    // DEEPEEL_SATURN_MAX_FRAMES=N: leave the play loop after N frames (measured runs, state dumps).
    const uint64_t max_frames = getenv("DEEPEEL_SATURN_MAX_FRAMES") ? strtoull(getenv("DEEPEEL_SATURN_MAX_FRAMES"), NULL, 0) : 0;
    const int audit = getenv("DEEPEEL_SAT_VAUDIT") != NULL;
    const int trace = getenv("DEEPEEL_SAT_FRAME_AUDIT") != NULL;
    const int recover = getenv("DEEPEEL_SAT_RECOVER") != NULL;
    SDL_Window *focus = SDL_GetKeyboardFocus();
    capture_frames_init();
    const uint64_t loop_started = window_mono_ns();
    const uint64_t period = (uint64_t)(SDL_GetPerformanceFrequency() / p.pc.nominal_hz);
    uint64_t since = SDL_GetPerformanceCounter();
    uint64_t next = SDL_GetPerformanceCounter();
    unsigned long shown = 0;
    int status = 0;
#ifdef SATURN_DEVICE_PROFILE
    uint64_t last_wait = 0;
#endif
    int replaying = p.pc.tape.replay != NULL;
    while (!p.pc.quit) {
#ifdef SATURN_DEVICE_PROFILE
        memset(&s->device_stats, 0, sizeof s->device_stats);
#endif
        const uint64_t frame = s->state.frame;
        if (max_frames && s->state.frame >= max_frames) break;
        const unsigned draw_fb = s->state.vdp1_draw_fb;
        uint8_t r[8] = {0};
        const int replayed = pc_tape_replay(&p.pc.tape, r, sizeof r);
        if (replayed) {
            s->state.pad[0] = (uint16_t)((r[0] | r[1] << 8) & 0x7fff);
            s->state.pad[1] = 0;
            s->state.pad3d_enabled = !(r[1] & 0x80);   // bit 15 of a record: the plain pad
            memcpy(s->state.pad3d_axes, r + 2, 4);
            ticks_stall(s, r);
        } else if (replaying) {   // it has just ended
            replaying = 0;
            s->state.pad[0] = 0;
            s->state.pad3d_enabled = 0;
        }
        if (p.pc.tape.record) {
            uint8_t out[8] = {(uint8_t)s->state.pad[0], (uint8_t)((s->state.pad[0] >> 8 & 0x7f) | (s->state.pad3d_enabled ? 0 : 0x80))};
            memcpy(out + 2, s->state.pad3d_axes, 4);
            pc_tape_record(&p.pc.tape, out, sizeof out);
        }
        // F5: the state now, and the pictures of the next frames, in M0BOY_SNAPSHOT=DIR (else here)
        if (pc_frontend_snapshot_asked(&p.pc)) snapshot(&p);
        const uint64_t step_started = audit || trace ? window_mono_ns() : 0;
        if (saturn_run(s, 4000000u, frame + 1) < 4000000u && s->state.frame == frame) {
            fprintf(stderr, "stopped: %s pc=%08x\n", saturn_stop_name(s->state.sh2[0].cpu.stop), (unsigned)s->state.sh2[0].cpu.pc);
            break;
        }
        const uint64_t ran = audit || trace ? window_mono_ns() : 0;
        if (replayed) ticks_after(&ticks, s, r);
        if (audit) window_audit.emu_ns += ran - step_started;
        const unsigned queued = p.audio && trace ? SDL_GetQueuedAudioSize(p.audio) : 0;
        pc_audio_queue(p.audio, p.pcm, p.audio_count, 44100);
#ifdef SATURN_DEVICE_PROFILE
        uint64_t pcm = 14695981039346656037ull;
        for (unsigned i = 0; i < p.audio_count; i++)
            pcm = (pcm ^ (uint16_t)p.pcm[i]) * 1099511628211ull;
        unsigned words = p.audio_count;
#endif
        p.audio_count = 0;
        const uint64_t pump_started = audit ? window_mono_ns() : 0;
        pc_frontend_poll(&p.pc, 1);
        if (audit) window_audit.pump_ns += window_mono_ns() - pump_started;
        if (p.pc.lid_asked) { p.pc.lid_asked = 0; lid(s); }
        const uint64_t sampled = trace ? window_mono_ns() : 0;
        uint16_t pad = (uint16_t)pc_frontend_layout(&p.pc, layout, sizeof layout / sizeof *layout);
        if (movie) {
            static const unsigned char lr_to_pad[14] = { 4, 8, 0xff, 7, 0, 1, 2, 3, 5, 9, 10, 6, 11, 12 };   // libretro bit -> pad bit
            uint8_t b[2];
            pad = 0;
            if (fread(b, 1, 2, movie) == 2)
                for (unsigned i = 0; i < 14; i++)
                    if ((b[0] | b[1] << 8) & (1u << i) && lr_to_pad[i] != 0xff) pad |= (uint16_t)(1u << lr_to_pad[i]);
            if (++shown % 600 == 0) fprintf(stderr, "movie frame %lu\n", shown);
        }
        if (!replaying) s->state.pad[0] = pad;
        capture_frames(&p, s->state.frame);
        const uint64_t present_started = audit || trace ? window_mono_ns() : 0;
        if (!present(&p, title)) { status = 2; break; }
        const uint64_t presented = audit || trace ? window_mono_ns() : 0;
        if (audit) {
            window_audit.present_ns += presented - present_started;
            window_audit.frames++;
        }
        const uint64_t tick = SDL_GetPerformanceCounter();
        const double elapsed = (double)(tick - since) / SDL_GetPerformanceFrequency();
        if (elapsed >= 1.0) {
            saturn_code_flush();
            since = tick;
        }
        const uint64_t wait = trace ? window_mono_ns() : 0;
        if (pace && !p.pc.fast) {   // Tab: as fast as it goes
            next += period;
            const uint64_t now = SDL_GetPerformanceCounter();
            if (now < next) {
                pc_frontend_sleep(&p.pc, (Uint32)((next - now) * 1000 / SDL_GetPerformanceFrequency()));
            }
            else if (!recover) next = now;
            else {
                // Keep at most one frame of debt. Discard it after a long stall.
                if (now - next >= 4 * period) next = now;
                else if (now - next > period) next = now - period;
            }
            if (recover && focus != SDL_GetKeyboardFocus()) {
                focus = SDL_GetKeyboardFocus();
                next = SDL_GetPerformanceCounter();
            }
        }
#ifdef SATURN_DEVICE_PROFILE
        uint64_t waited = 0;
#ifdef SATURN_HOST_VULKAN
        waited = saturn_vulkan_wait_ns(p.video);
#endif
#define FIELD(name) (unsigned long long)s->device_stats.name
        fprintf(stderr, "device_audit %llu ticks=%llu slices=%llu samples=%llu timers=%llu commands=%llu lists=%llu"
                " cpu_ns=%llu slots_ns=%llu dsp_ns=%llu mix_ns=%llu timer_ns=%llu wait_ns=%llu words=%u pcm=%016llx\n",
                (unsigned long long)s->state.frame, FIELD(ticks), FIELD(slices), FIELD(samples), FIELD(timers),
                FIELD(commands), FIELD(lists), FIELD(cpu_ns), FIELD(slots_ns), FIELD(dsp_ns), FIELD(mix_ns),
                FIELD(timer_ns), (unsigned long long)(waited - last_wait), words, (unsigned long long)pcm);
#undef FIELD
        last_wait = waited;
#endif
        if (trace) {
            // Monotonic ns, queue bytes before enqueue, VDP1 buffer exchange.
            fprintf(stderr, "frame_audit %llu %llu %llu %llu %llu %llu %llu %llu %u %u %u\n",
                    (unsigned long long)s->state.frame, (unsigned long long)step_started,
                    (unsigned long long)ran, (unsigned long long)sampled,
                    (unsigned long long)present_started, (unsigned long long)presented,
                    (unsigned long long)wait, (unsigned long long)window_mono_ns(),
                    queued, draw_fb != s->state.vdp1_draw_fb, pad);
        }
    }
    if (movie) fclose(movie);
#ifdef SATURN_HOST_VULKAN
    drop_vulkan(&p);
#endif
    if (audit) {
        const double total_ms = (double)(window_mono_ns() - loop_started) / 1e6;
        fprintf(stderr, "audit window: total=%.1fms frames=%llu emu=%.1fms present=%.1fms pump=%.1fms"
                        " emu/frame=%.3fms present/frame=%.3fms\n",
                total_ms, (unsigned long long)window_audit.frames,
                (double)window_audit.emu_ns / 1e6, (double)window_audit.present_ns / 1e6,
                (double)window_audit.pump_ns / 1e6,
                window_audit.frames ? (double)window_audit.emu_ns / (double)window_audit.frames / 1e6 : 0.0,
                window_audit.frames ? (double)window_audit.present_ns / (double)window_audit.frames / 1e6 : 0.0);
    }
    if (getenv("SATURN_STATE_DUMP")) {   // windowed state dump: the same image the headless run writes (the exchange layout)
        FILE *o = fopen(getenv("SATURN_STATE_DUMP"), "wb");
        if (o) { SaturnStateDump *dump = malloc(sizeof *dump); if (dump) { saturn_state_dump(s, dump); fwrite(dump, 1, sizeof *dump, o); free(dump); } fclose(o); }
        else fprintf(stderr, "cannot write %s\n", getenv("SATURN_STATE_DUMP"));
    }
    saturn_vdp1_thread(s, 0);
    s->audio = NULL;
    if (p.audio) SDL_CloseAudioDevice(p.audio);
    free(p.pixels);
    pc_frontend_close(&p.pc);
    SDL_Quit();
    return status;
}
