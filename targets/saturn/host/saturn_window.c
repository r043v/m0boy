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
static void capture_frames_init(void)
{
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
    SDL_Window *window;
    SDL_Renderer *renderer;
    SDL_Texture *texture;
    uint32_t *pixels;
    SDL_GameController *controller;
    SDL_AudioDeviceID audio;
    unsigned audio_count;
    int16_t pcm[2048];
    int closed;
    PcDisplay mode;   /* the software window's; the Vulkan one keeps its own */
} Player;

static const SDL_Scancode keys[] = {   // pad bit order
    SDL_SCANCODE_UP, SDL_SCANCODE_DOWN, SDL_SCANCODE_LEFT, SDL_SCANCODE_RIGHT,
    SDL_SCANCODE_Z, SDL_SCANCODE_X, SDL_SCANCODE_C, SDL_SCANCODE_RETURN,
    SDL_SCANCODE_A, SDL_SCANCODE_S, SDL_SCANCODE_D, SDL_SCANCODE_Q, SDL_SCANCODE_W,
};

static uint16_t gamepad(Player *p)
{
    if (p->controller && !SDL_GameControllerGetAttached(p->controller)) {
        SDL_GameControllerClose(p->controller);
        p->controller = NULL;
    }
    for (int i = 0, n = p->controller ? 0 : SDL_NumJoysticks(); i < n; i++)
        if (SDL_IsGameController(i) && (p->controller = SDL_GameControllerOpen(i))) break;
    if (!p->controller) return 0;
    static const SDL_GameControllerButton buttons[] = {
        SDL_CONTROLLER_BUTTON_DPAD_UP, SDL_CONTROLLER_BUTTON_DPAD_DOWN,
        SDL_CONTROLLER_BUTTON_DPAD_LEFT, SDL_CONTROLLER_BUTTON_DPAD_RIGHT,
        SDL_CONTROLLER_BUTTON_A, SDL_CONTROLLER_BUTTON_B, SDL_CONTROLLER_BUTTON_RIGHTSHOULDER,
        SDL_CONTROLLER_BUTTON_START, SDL_CONTROLLER_BUTTON_X, SDL_CONTROLLER_BUTTON_Y,
        SDL_CONTROLLER_BUTTON_LEFTSHOULDER,
    };
    uint16_t pad = 0;
    for (unsigned bit = 0; bit < sizeof buttons / sizeof *buttons; bit++)
        if (SDL_GameControllerGetButton(p->controller, buttons[bit])) pad |= (uint16_t)(1u << bit);
    const int x = SDL_GameControllerGetAxis(p->controller, SDL_CONTROLLER_AXIS_LEFTX);
    const int y = SDL_GameControllerGetAxis(p->controller, SDL_CONTROLLER_AXIS_LEFTY);
    if (y < -16000) pad |= 1u;
    if (y > 16000) pad |= 2u;
    if (x < -16000) pad |= 4u;
    if (x > 16000) pad |= 8u;
    if (SDL_GameControllerGetAxis(p->controller, SDL_CONTROLLER_AXIS_TRIGGERLEFT) > 16000) pad |= 1u << 11;
    if (SDL_GameControllerGetAxis(p->controller, SDL_CONTROLLER_AXIS_TRIGGERRIGHT) > 16000) pad |= 1u << 12;
    return pad;
}

static void audio_sample(void *user, int16_t left, int16_t right)
{
    Player *p = user;
    if (p->audio_count + 2 > sizeof p->pcm / sizeof *p->pcm) return;
    p->pcm[p->audio_count++] = left;
    p->pcm[p->audio_count++] = right;
}

static void capture_write_ppm(const char *path, const uint8_t *rgb, unsigned w, unsigned h)
{
    FILE *o = fopen(path, "wb");
    if (!o) {
        fprintf(stderr, "capture: cannot write %s\n", path);
        return;
    }
    fprintf(o, "P6\n%u %u\n255\n", w, h);
    fwrite(rgb, 1, (size_t)w * h * 3, o);
    fclose(o);
}

static void snapshot(const Saturn *s, const char *directory)
{
    const unsigned frame = (unsigned)s->state.frame;
    char path[1024];
    snprintf(path, sizeof path, "%s/snap%u", directory, frame);
    SDL_setenv("DEEPEEL_SATURN_CAPTURE_PREFIX", path, 1);
    for (capture_n = 0, capture_i = 0; capture_n < 8; capture_n++) capture_list[capture_n] = frame + 1 + capture_n;
    snprintf(path, sizeof path, "%s/snap%u.state", directory, frame);
    FILE *o = fopen(path, "wb");
    SaturnStateDump *dump = malloc(sizeof *dump);
    if (o && dump) {
        saturn_state_dump(s, dump);
        fwrite(dump, 1, sizeof *dump, o);
    }
    free(dump);
    if (o) fclose(o);
    fprintf(stderr, "snapshot at frame %u (F5)\n", frame);
}

static void capture_frames(Player *p, uint64_t frame)
{
    if (capture_i >= capture_n || (uint64_t)capture_list[capture_i] != frame) return;
    capture_i++;
    const char *prefix = getenv("DEEPEEL_SATURN_CAPTURE_PREFIX");
    if (!prefix) return;
#ifdef SATURN_HOST_VULKAN
    if (p->video) {
        static uint8_t rgb[SATURN_VULKAN_CAPTURE_BYTES];
        if (saturn_vulkan_capture(p->video, p->saturn, rgb)) {
            char path[1024];
            snprintf(path, sizeof path, "%s-gpu%u.ppm", prefix, (unsigned)frame);
            capture_write_ppm(path, rgb, 320, 224);
        } else fprintf(stderr, "capture: vulkan frame %u failed\n", (unsigned)frame);
        const size_t scale = saturn_vulkan_scale(p->video);
        const size_t margin = saturn_vulkan_margin(p->video);
        uint32_t *large = scale > 1 || margin || saturn_vulkan_smooth(p->video) ? malloc(scale * scale * (SATURN_VDP_MAX_W + 4 * margin) * SATURN_VDP_MAX_H * sizeof *large) : NULL;
        unsigned w, h;
        if (large && saturn_vulkan_enlarged(p->video, p->saturn, large, NULL, &w, &h)) {
            uint8_t *bytes = (uint8_t *)large;
            for (size_t i = 0; i < (size_t)w * h; i++) {
                const uint32_t dot = large[i];
                bytes[i * 3] = (uint8_t)(dot >> 16); bytes[i * 3 + 1] = (uint8_t)(dot >> 8); bytes[i * 3 + 2] = (uint8_t)dot;
            }
            char path[1024];
            snprintf(path, sizeof path, "%s-x%u-%u.ppm", prefix, saturn_vulkan_shown_scale(p->video), (unsigned)frame);
            capture_write_ppm(path, bytes, w, h);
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
        uint8_t *rgb = malloc((size_t)w * h * 3);
        if (rgb) {
            for (unsigned i = 0; i < w * h; i++) {
                rgb[i * 3] = (uint8_t)(pixels[i] >> 16);
                rgb[i * 3 + 1] = (uint8_t)(pixels[i] >> 8);
                rgb[i * 3 + 2] = (uint8_t)pixels[i];
            }
            char path[1024];
            snprintf(path, sizeof path, "%s-sw%u.ppm", prefix, (unsigned)frame);
            capture_write_ppm(path, rgb, w, h);
            free(rgb);
        }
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
        const unsigned rot8 = p->saturn->state.vdp1_erase_rot8;
        const unsigned ewlr = p->saturn->state.vdp1_erase_ewlr, ewrr = p->saturn->state.vdp1_erase_ewrr;
        const unsigned x_start = ((ewlr >> 9) & 0x3fu) << 3, x_bound = ((ewrr >> 9) & 0x7fu) << 3;
        saturn_vulkan_erase_vdp1(p->video, buffer, ewlr & 0x1ffu, ewrr & 0x1ffu,
                                 x_start, x_start >= x_bound ? x_start + 8 : x_bound, rot8,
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
}
#endif

static int open_software(Player *p, const char *title)
{
    p->window = pc_window_open(title, 960, 720, SDL_WINDOW_RESIZABLE);
    p->renderer = p->window ? SDL_CreateRenderer(p->window, -1, SDL_RENDERER_ACCELERATED) : NULL;
    if (p->window && !p->renderer) p->renderer = SDL_CreateRenderer(p->window, -1, SDL_RENDERER_SOFTWARE);
    p->texture = p->renderer ? SDL_CreateTexture(p->renderer, SDL_PIXELFORMAT_ARGB8888, SDL_TEXTUREACCESS_STREAMING,
                                                 SATURN_VDP_MAX_W, SATURN_VDP_MAX_H) : NULL;
    p->pixels = malloc(SATURN_VDP_MAX_W * SATURN_VDP_MAX_H * sizeof *p->pixels);
    if (p->texture && p->pixels) return 1;
    fprintf(stderr, "SDL window: %s\n", SDL_GetError());
    return 0;
}

static int present(Player *p, const char *title)
{
#ifdef SATURN_HOST_VULKAN
    if (p->video) {
        unsigned w, h;
        if (saturn_vulkan_render(p->video, p->saturn, NULL, NULL, &w, &h)) return 1;
        fprintf(stderr, "Saturn video: Vulkan frame failed, using software\n");
        drop_vulkan(p);
        saturn_vdp1_thread(p->saturn, 1);
    }
#endif
    if (!p->window && !open_software(p, title)) return 0;
    unsigned w = 320, h = 224;
    saturn_display_begin((Saturn *)p->saturn);   // the picture as it stood at VBlank-in, like the Vulkan composition
    saturn_render(p->saturn, p->pixels, &w, &h);
    saturn_display_end((Saturn *)p->saturn);
    const SDL_Rect source = { 0, 0, (int)w, (int)h };
    SDL_UpdateTexture(p->texture, &source, p->pixels, w * sizeof *p->pixels);
    SDL_RenderClear(p->renderer);
    int window_w = 0, window_h = 0;
    SDL_GetRendererOutputSize(p->renderer, &window_w, &window_h);
    const SDL_Rect place = pc_display_place(p->mode, window_w, window_h, (int)w, (int)h, 4.0 / 3.0);
    SDL_RenderCopy(p->renderer, p->texture, &source, &place);
    SDL_RenderPresent(p->renderer);
    return 1;
}

static void pump(Player *p)
{
#ifdef SATURN_HOST_VULKAN
    if (p->video) { p->closed |= saturn_vulkan_window_closed(p->video); return; }
#endif
    SDL_Event event;
    while (SDL_PollEvent(&event))
        if (event.type == SDL_QUIT || (event.type == SDL_KEYDOWN && event.key.keysym.sym == SDLK_ESCAPE)) p->closed = 1;
        else if (event.type == SDL_KEYDOWN && !event.key.repeat && event.key.keysym.sym == SDLK_F10) {
            p->mode = (PcDisplay)((p->mode + 1) % PC_DISPLAYS);
            fprintf(stderr, "display: %s (F10)\n", pc_display_name(p->mode));
        } else if (event.type == SDL_KEYDOWN && !event.key.repeat && event.key.keysym.sym == SDLK_F11 && p->window)
            SDL_SetWindowFullscreen(p->window, SDL_GetWindowFlags(p->window) & SDL_WINDOW_FULLSCREEN_DESKTOP ? 0 : SDL_WINDOW_FULLSCREEN_DESKTOP);
}

int saturn_window_play(Saturn *s, const char *title, int sound)
{
    if (SDL_Init(SDL_INIT_VIDEO)) { fprintf(stderr, "SDL: %s\n", SDL_GetError()); return 2; }
    Player p = { .saturn = s, .mode = pc_display_default(PC_DISPLAY_FIT) };
    int on_device = 0;
#ifdef SATURN_HOST_VULKAN
    const char *backend = getenv("DEEPEEL_SATURN_VIDEO");
    // an observer already owns the runtime's user pointer: leave the GPU hooks off
    if (!s->observe && (!backend || strcmp(backend, "software"))) p.video = saturn_vulkan_create_window(title);
    if (p.video) {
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
    if (sound && !s->observe && SDL_InitSubSystem(SDL_INIT_AUDIO) == 0) {
        const SDL_AudioSpec format = { .freq = 44100, .format = AUDIO_S16SYS, .channels = 2, .samples = 512 };
        p.audio = SDL_OpenAudioDevice(NULL, 0, &format, NULL, 0);
        if (p.audio) {
            s->user = &p;
            s->audio = audio_sample;
            SDL_PauseAudioDevice(p.audio, 0);
        }
    }
    SDL_InitSubSystem(SDL_INIT_GAMECONTROLLER);
    // SATURN_PADS=file.p1: replays a movie (tools/saturn_bkm.py output: 2 bytes per frame, little-endian libretro
    // joypad bits) on pad 1
    FILE *movie = getenv("SATURN_PADS") ? fopen(getenv("SATURN_PADS"), "rb") : NULL;
    // SATURN_WINDOW_PADS=FILE.pads: a --pads timeline (8 bytes per frame, 3D pad) played in the window; the player's own
    // pad takes over when it ends
    const char *timeline_path = getenv("SATURN_WINDOW_PADS");
    if (timeline_path && !*timeline_path) timeline_path = NULL;
    FILE *timeline = timeline_path ? fopen(timeline_path, "rb") : NULL;
    if (timeline_path && !timeline) { perror(timeline_path); return 2; }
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
    const double hz = saturn_is_pal(s) ? 50.0 : 59.82;
    const uint64_t period = (uint64_t)(SDL_GetPerformanceFrequency() / hz);
    uint64_t idle = 0;   // spent waiting for the next frame's time since the title was set
    uint64_t since = SDL_GetPerformanceCounter(), start_frame = s->state.frame;
    uint64_t next = SDL_GetPerformanceCounter();
    unsigned long shown = 0;
    int status = 0;
#ifdef SATURN_DEVICE_PROFILE
    uint64_t last_wait = 0;
#endif
    // SATURN_RECORD=FILE: what the player presses, a --pads record a frame, to play the same game again
    FILE *record = getenv("SATURN_RECORD") && !timeline_path ? fopen(getenv("SATURN_RECORD"), "wb") : NULL;
    while (!p.closed) {
#ifdef SATURN_DEVICE_PROFILE
        memset(&s->device_stats, 0, sizeof s->device_stats);
#endif
        const uint64_t frame = s->state.frame;
        if (max_frames && s->state.frame >= max_frames) break;
        const unsigned draw_fb = s->state.vdp1_draw_fb;
        uint8_t r[8] = {0};
        if (timeline) {
            if (fread(r, 1, sizeof r, timeline) == sizeof r) {
                s->state.pad[0] = (uint16_t)((r[0] | r[1] << 8) & 0x7fff);
                s->state.pad[1] = 0;
                s->state.pad3d_enabled = !(r[1] & 0x80);   // bit 15 of a record: the plain pad
                memcpy(s->state.pad3d_axes, r + 2, 4);
                ticks_stall(s, r);
            } else {
                fprintf(stderr, "pad timeline ended at frame %llu\n", (unsigned long long)s->state.frame);
                fclose(timeline);
                timeline = NULL;
                s->state.pad[0] = 0;
                s->state.pad3d_enabled = 0;
            }
        }
        if (record) {
            uint8_t out[8] = {(uint8_t)s->state.pad[0], (uint8_t)((s->state.pad[0] >> 8 & 0x7f) | (s->state.pad3d_enabled ? 0 : 0x80))};
            memcpy(out + 2, s->state.pad3d_axes, 4);
            fwrite(out, 1, sizeof out, record);
            fflush(record);
        }
#ifdef SATURN_HOST_VULKAN
        // F5, with SATURN_SNAPSHOT=DIR: the state now, and the pictures of the next frames
        if (p.video && saturn_vulkan_snapshot_asked() && getenv("SATURN_SNAPSHOT")) snapshot(s, getenv("SATURN_SNAPSHOT"));
#endif
        const uint64_t step_started = audit || trace ? window_mono_ns() : 0;
        if (saturn_run(s, 4000000u, frame + 1) < 4000000u && s->state.frame == frame) {
            fprintf(stderr, "stopped: %s pc=%08x\n", saturn_stop_name(s->state.sh2[0].cpu.stop), (unsigned)s->state.sh2[0].cpu.pc);
            break;
        }
        const uint64_t ran = audit || trace ? window_mono_ns() : 0;
        if (timeline) ticks_after(&ticks, s, r);
        if (audit) window_audit.emu_ns += ran - step_started;
        const unsigned queued = p.audio && (trace || p.audio_count) ? SDL_GetQueuedAudioSize(p.audio) : 0;
        // keep a tenth of a second queued at most
        if (p.audio_count && queued < 44100 * 4 / 10)
            SDL_QueueAudio(p.audio, p.pcm, p.audio_count * sizeof *p.pcm);
#ifdef SATURN_DEVICE_PROFILE
        uint64_t pcm = 14695981039346656037ull;
        for (unsigned i = 0; i < p.audio_count; i++)
            pcm = (pcm ^ (uint16_t)p.pcm[i]) * 1099511628211ull;
        unsigned words = p.audio_count;
#endif
        p.audio_count = 0;
        const uint64_t pump_started = audit ? window_mono_ns() : 0;
        pump(&p);
        if (audit) window_audit.pump_ns += window_mono_ns() - pump_started;
        const uint64_t sampled = trace ? window_mono_ns() : 0;
        const Uint8 *k = SDL_GetKeyboardState(NULL);
        uint16_t pad = gamepad(&p);
        for (unsigned bit = 0; bit < sizeof keys / sizeof *keys; bit++)
            if (k[keys[bit]]) pad |= (uint16_t)(1u << bit);
        if (movie) {
            static const unsigned char lr_to_pad[14] = { 4, 8, 0xff, 7, 0, 1, 2, 3, 5, 9, 10, 6, 11, 12 };   // libretro bit -> pad bit
            uint8_t b[2];
            pad = 0;
            if (fread(b, 1, 2, movie) == 2)
                for (unsigned i = 0; i < 14; i++)
                    if ((b[0] | b[1] << 8) & (1u << i) && lr_to_pad[i] != 0xff) pad |= (uint16_t)(1u << lr_to_pad[i]);
            if (++shown % 600 == 0) fprintf(stderr, "movie frame %lu\n", shown);
        }
        if (!timeline) s->state.pad[0] = pad;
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
            char caption[512];
            const double fps = (s->state.frame - start_frame) / elapsed;
            const double busy = elapsed - (double)idle / SDL_GetPerformanceFrequency();
            pc_speed_title(caption, sizeof caption, title, fps, busy > 0 ? (s->state.frame - start_frame) / busy / hz : 0);
            idle = 0;
#ifdef SATURN_HOST_VULKAN
            if (p.video) saturn_vulkan_window_title(p.video, caption);
#endif
            if (p.window) SDL_SetWindowTitle(p.window, caption);
            saturn_code_flush();
            since = tick;
            start_frame = s->state.frame;
        }
        const uint64_t wait = trace ? window_mono_ns() : 0;
        if (pace) {
            next += period;
            const uint64_t now = SDL_GetPerformanceCounter();
            if (now < next) {
                SDL_Delay((Uint32)((next - now) * 1000 / SDL_GetPerformanceFrequency()));
                idle += SDL_GetPerformanceCounter() - now;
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
    if (p.controller) SDL_GameControllerClose(p.controller);
    free(p.pixels);
    if (p.texture) SDL_DestroyTexture(p.texture);
    if (p.renderer) SDL_DestroyRenderer(p.renderer);
    if (p.window) SDL_DestroyWindow(p.window);
    SDL_Quit();
    return status;
}
