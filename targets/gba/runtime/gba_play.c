/* The GBA in the window every machine shares. */
#include "gba_play.h"
#include "pc_frontend.h"
#include <stddef.h>
#include <string.h>
#ifdef M0BOY_PC_VULKAN
#include "m0_vk.h"
#include "gba_capture.h"
#include "gba_ppu_spirv.h"
static M0VCapture gba_capture;
static int gpu_on, gpu_last, gpu_rearm;
#endif

static GbaBus *machine;

/* Everything but the images, which belong to the host. */
static void state_io(PcBlockIo io, void *context, int load)
{
    char *g = (char *)machine;
    size_t after = offsetof(GbaBus, rom_size) + sizeof machine->rom_size;
    io(g, (uint32_t)offsetof(GbaBus, bios), context);
    io(g + after, (uint32_t)(sizeof *machine - after), context);
#ifdef M0BOY_PC_VULKAN
    if (load && gpu_on) {
        gba_capture_detach();
        m0_vc_invalidate(&gba_capture);
        if (machine->vcount < 160) {
            /* A restore in the middle of a frame keeps the software renderer
               for the prefix; the next full frame goes back to the GPU. */
            gpu_rearm = 1;
        } else {
            gba_capture_attach(&gba_capture);
            gpu_rearm = 0;
        }
    }
#endif
}

static unsigned pressed(unsigned b)
{
    static const uint16_t key[10] = {PC_A, PC_B, PC_SELECT, PC_START, PC_RIGHT,
                                     PC_LEFT, PC_UP, PC_DOWN, PC_R, PC_L};
    unsigned keys = 0;
    for (unsigned i = 0; i < 10; ++i) if (b & key[i]) keys |= 1u << i;
    return keys;
}

static int write_ppm(const char *path, const GbaBus *g, const uint32_t *gpu, const PcFrontend *pc)
{
    FILE *f = fopen(path, "wb");
    if (!f) return 0;
    fputs("P6\n240 160\n255\n", f);
    if (gpu) {
        for (unsigned i = 0; i < 160 * 240; ++i) {
            const uint32_t c = gpu[i];
            fputc((int)((c >> 16) & 255), f);
            fputc((int)((c >> 8) & 255), f);
            fputc((int)(c & 255), f);
        }
    } else {
        for (unsigned i = 0; i < 160 * 240; ++i) {
            const unsigned c = g->pixels[i / 240][i % 240];
            fputc((int)((c & 31) << 3), f);
            fputc((int)(((c >> 5) & 31) << 3), f);
            fputc((int)(((c >> 10) & 31) << 3), f);
        }
    }
    (void)pc;
    return !fclose(f);
}

int gba_play(GbaBus *g, const char *title, const char *save, unsigned long frames,
             const uint8_t *movie, size_t movie_size, int lagless,
             const char *video, const char *ppm)
{
    enum { WAITING = GBA_AUDIO_RATE / 15 }; /* sound kept ahead: four frames */
    static uint16_t picture[160][240];
    const double hz = 16777216.0 / GBA_FRAME;
    PcFrontend pc = {0};
    int ok = 1, sounding = 0;
    size_t entry = 0; /* lag-less movie position */
    unsigned unsaved = 0;
    machine = g;
    SDL_SetMainReady();
    if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_TIMER)) {
        fprintf(stderr, "SDL: %s\n", SDL_GetError());
        return 0;
    }
    pc.video = video;
    if (!pc_frontend_open(&pc, title, 240, 160)) {
        SDL_Quit();
        return 0;
    }
    pc.nominal_hz = hz;
    pc.takes_commands = 1;
#ifdef M0BOY_PC_VULKAN
    const char *filter_option = getenv("M0_GBA_FILTER");
    const int filter_mode = filter_option && *filter_option && strcmp(filter_option, "0") &&
                            strcmp(filter_option, "off") ? M0_VC_SHADOW : 0;
    gpu_last = 0;
    gpu_rearm = 0;
    gpu_on = 0;
    if (pc.vk && gba_capture_init(&gba_capture) &&
        m0_vk_compositor(pc.vk, gba_ppu_spirv, sizeof gba_ppu_spirv, 240, 160,
                         GBA_CAPTURE_MEMORY, GBA_CAPTURE_REG_WORDS)) {
        m0_vk_compositor_bgr555(pc.vk);
        gba_capture_attach(&gba_capture);
        gpu_on = 1;
    } else if (pc.vk) {
        m0_vc_close(&gba_capture);
    }
#endif
    SDL_AudioDeviceID device = 0;
    if (!SDL_InitSubSystem(SDL_INIT_AUDIO)) {
        SDL_AudioSpec format = {.freq = GBA_AUDIO_RATE, .format = AUDIO_S16SYS,
                                .channels = 2, .samples = 512};
        device = SDL_OpenAudioDevice(NULL, 0, &format, NULL, 0);
    }
    if (!device) fprintf(stderr, "SDL audio: %s\n", SDL_GetError());
    const double tick = (double)SDL_GetPerformanceFrequency() / hz;
    double due = (double)SDL_GetPerformanceCounter();
    for (unsigned long frame = 0; ok && (!frames || frame < frames); ++frame) {
        pc_frontend_poll(&pc, 1);
        if (pc.quit) break;
        pc_frontend_states(&pc, save, g->bios ? "GBA-BIOS" : "GBA", state_io);
        unsigned keys = pressed(pc_frontend_buttons(&pc));
        const size_t at = lagless ? entry : frame;
        if (at < movie_size / 2) /* the keyboard takes over at the end */
            keys = (movie[2 * at] | movie[2 * at + 1] << 8) & 1023;
#ifdef M0BOY_PC_VULKAN
        if (gpu_on) gba_capture.filter_first_region = filter_mode;
#endif
        gba_keys(g, keys);
        gba_keys_read = 0;
        gba_run_frame(g);
        entry += gba_keys_read;
        Uint32 queued = device ? SDL_GetQueuedAudioSize(device) / sizeof *g->audio.out : 0;
        if (device && queued < 2 * WAITING)
            SDL_QueueAudio(device, g->audio.out, g->audio.count * (Uint32)sizeof *g->audio.out);
        g->audio.count = 0;
        if (device && !sounding && queued >= WAITING / 2) {
            SDL_PauseAudioDevice(device, 0);
            sounding = 1;
        }
        int on_gpu = 0;
#ifdef M0BOY_PC_VULKAN
        if (gpu_on && !gpu_rearm) {
            M0VCapture *ready = gba_capture_take();
            if (ready && !ready->failed && pc_frontend_present_gpu(&pc, ready, 240, 160)) {
                on_gpu = 1;
                gpu_last = 1;
            } else {
                fprintf(stderr, "video: compositor failed, software rendering\n");
                m0_vc_invalidate(&gba_capture);
                gba_capture_detach();
                gpu_on = 0;
                gpu_last = 0;
            }
        } else if (gpu_on && gpu_rearm) {
            gba_capture_attach(&gba_capture);
            gpu_rearm = 0;
            gpu_last = 0;
        }
#endif
        if (!on_gpu) {
            for (unsigned y = 0; y < 160; ++y)
                for (unsigned x = 0; x < 240; ++x) {
                    unsigned c = g->pixels[y][x];
                    picture[y][x] = (uint16_t)((c & 31) << 10 | (c & 0x3e0) | (c >> 10 & 31));
                }
            ok = pc_frontend_present_as(&pc, picture, PC_PIX_XRGB1555, 240, 160, 240);
        }
        /* Write the backup once the game has left it alone for a second. */
        if (g->save_dirty) {
            g->save_dirty = 0;
            unsaved = 60;
        } else if (unsaved && !--unsaved && !gba_write_file(save, g->save, gba_save_size(g))) {
            fprintf(stderr, "%s: not written\n", save);
        }
        due += tick;
        double now = (double)SDL_GetPerformanceCounter();
        if (pc.fast || now - due > 4 * tick) due = now;
        else if (now < due)
            pc_frontend_sleep(&pc, (uint32_t)((due - now) * 1000 / (double)SDL_GetPerformanceFrequency()));
    }
    if (ppm) {
        static uint32_t gpu_pixels[240 * 160];
        const uint32_t *use_gpu = NULL;
#ifdef M0BOY_PC_VULKAN
        if (gpu_last && pc.vk && m0_vk_read(pc.vk, gpu_pixels)) use_gpu = gpu_pixels;
#endif
        if (!write_ppm(ppm, g, use_gpu, &pc)) {
            fprintf(stderr, "%s: not written\n", ppm);
            ok = 0;
        }
    }
    if (unsaved) g->save_dirty = 1; /* left to the caller */
#ifdef M0BOY_PC_VULKAN
    if (gpu_on) {
        gba_capture_detach();
        m0_vc_close(&gba_capture);
        gpu_on = 0;
    }
#endif
    if (device) SDL_CloseAudioDevice(device);
    pc_frontend_close(&pc);
    SDL_Quit();
    return ok;
}
