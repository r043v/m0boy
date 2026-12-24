/* The GBA in the window every machine shares. */
#include "gba_play.h"
#include "pc_frontend.h"
#include <stddef.h>

static GbaBus *machine;

/* Everything but the images, which belong to the host. */
static void state_io(PcBlockIo io, void *context, int load)
{
    char *g = (char *)machine;
    size_t after = offsetof(GbaBus, rom_size) + sizeof machine->rom_size;
    (void)load;
    io(g, (uint32_t)offsetof(GbaBus, bios), context);
    io(g + after, (uint32_t)(sizeof *machine - after), context);
}

static unsigned pressed(unsigned b)
{
    static const uint16_t key[10] = {PC_A, PC_B, PC_SELECT, PC_START, PC_RIGHT,
                                     PC_LEFT, PC_UP, PC_DOWN, PC_R, PC_L};
    unsigned keys = 0;
    for (unsigned i = 0; i < 10; ++i) if (b & key[i]) keys |= 1u << i;
    return keys;
}

int gba_play(GbaBus *g, const char *title, const char *save, unsigned long frames,
             const uint8_t *movie, size_t movie_size)
{
    enum { WAITING = GBA_AUDIO_RATE / 15 }; /* sound kept ahead: four frames */
    static uint16_t picture[160][240];
    const double hz = 16777216.0 / GBA_FRAME;
    PcFrontend pc = {0};
    int ok = 1, sounding = 0;
    unsigned unsaved = 0;
    machine = g;
    SDL_SetMainReady();
    if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_TIMER)) {
        fprintf(stderr, "SDL: %s\n", SDL_GetError());
        return 0;
    }
    if (!pc_frontend_open(&pc, title, 240, 160)) {
        SDL_Quit();
        return 0;
    }
    pc.nominal_hz = hz;
    pc.takes_commands = 1;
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
        if (frame < movie_size / 2) /* the keyboard takes over at the end */
            keys = (movie[2 * frame] | movie[2 * frame + 1] << 8) & 1023;
        gba_keys(g, keys);
        gba_run_frame(g);
        Uint32 queued = device ? SDL_GetQueuedAudioSize(device) / sizeof *g->audio.out : 0;
        if (device && queued < 2 * WAITING)
            SDL_QueueAudio(device, g->audio.out, g->audio.count * (Uint32)sizeof *g->audio.out);
        g->audio.count = 0;
        if (device && !sounding && queued >= WAITING / 2) {
            SDL_PauseAudioDevice(device, 0);
            sounding = 1;
        }
        for (unsigned y = 0; y < 160; ++y)
            for (unsigned x = 0; x < 240; ++x) {
                unsigned c = g->pixels[y][x];
                picture[y][x] = (uint16_t)((c & 31) << 10 | (c & 0x3e0) | (c >> 10 & 31));
            }
        ok = pc_frontend_present_as(&pc, picture, PC_PIX_XRGB1555, 240, 160, 240);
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
    if (unsaved) g->save_dirty = 1; /* left to the caller */
    if (device) SDL_CloseAudioDevice(device);
    pc_frontend_close(&pc);
    SDL_Quit();
    return ok;
}
