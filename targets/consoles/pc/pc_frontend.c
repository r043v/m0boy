#include "pc_frontend.h"
#ifdef M0BOY_PC_VULKAN
#include "m0_vk.h"
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { RAW, PIXEL, DMG, LCD, SCAN, GRID, FILTER_COUNT };
static const char *const filter_name[FILTER_COUNT] = {
    "none", "pixel", "Game Boy DMG", "LCD RGB", "scanlines", "grid"
};

static void open_pad(PcFrontend *pc, int index) {
    const char *video = SDL_GetCurrentVideoDriver();
    if (video && !SDL_strcmp(video, "dummy")) return; /* nobody plays a headless run */
    if (!pc->pad && SDL_IsGameController(index))
        pc->pad = SDL_GameControllerOpen(index);
    else if (!pc->pad && !pc->joystick && !SDL_IsGameController(index))
        pc->joystick = SDL_JoystickOpen(index);
}

/* what every window has, once it is there */
/* "30 FPS  X137" in the top left corner: frames a second and how many times
 * faster than the real machine this one could run. 3x5 glyphs, one row an octal digit. */
static void draw_osd(PcFrontend *pc, int height) {
    static const struct { char c; unsigned short rows; } glyphs[] = {
        {'0', 075557}, {'1', 026227}, {'2', 071747}, {'3', 071717}, {'4', 055711},
        {'5', 074717}, {'6', 074757}, {'7', 071111}, {'8', 075757}, {'9', 075717},
        {'F', 074644}, {'P', 075744}, {'S', 034216}, {'X', 055255}, {'.', 000002},
    };
    if (pc->osd_off || pc->osd_fps <= 0) return;
    char text[48];
    if (pc->osd_speed > 0) snprintf(text, sizeof text, "%.0f FPS  X%.*f", pc->osd_fps, pc->osd_speed < 10 ? 1 : 0, pc->osd_speed);
    else snprintf(text, sizeof text, "%.0f FPS", pc->osd_fps);
    const int dot = height >= 720 ? height / 240 : 2;
    const SDL_Rect back = { 0, 0, ((int)strlen(text) * 4 + 1) * dot, 7 * dot };
    SDL_SetRenderDrawColor(pc->renderer, 0, 0, 0, 255);
    SDL_RenderFillRect(pc->renderer, &back);
    SDL_SetRenderDrawColor(pc->renderer, 255, 255, 255, 255);
    for (int i = 0; text[i]; i++)
        for (unsigned g = 0; g < sizeof glyphs / sizeof *glyphs; g++) {
            if (glyphs[g].c != text[i]) continue;
            for (int bit = 0; bit < 15; bit++) {
                if (!(glyphs[g].rows >> (14 - bit) & 1)) continue;
                const SDL_Rect r = { (i * 4 + 1 + bit % 3) * dot, (1 + bit / 3) * dot, dot, dot };
                SDL_RenderFillRect(pc->renderer, &r);
            }
        }
    SDL_SetRenderDrawColor(pc->renderer, 0, 0, 0, 255);
}

static void window_ready(PcFrontend *pc, const char *title) {
    snprintf(pc->title, sizeof pc->title, "%s", title);
    const char *video = SDL_GetCurrentVideoDriver();
    pc->headless = video && !SDL_strcmp(video, "dummy");
    for (int i = 0; i < SDL_NumJoysticks(); ++i) open_pad(pc, i);
}

static int init_pads(void) {
    if (SDL_InitSubSystem(SDL_INIT_JOYSTICK | SDL_INIT_GAMECONTROLLER) == 0) return 1;
    fprintf(stderr, "SDL gamepad: %s\n", SDL_GetError());
    return 0;
}

int pc_frontend_window(PcFrontend *pc, const char *title, int width, int height, Uint32 flags) {
    if (SDL_InitSubSystem(SDL_INIT_VIDEO) != 0 || !init_pads()) return 0;
    pc->window = pc_window_open(title, width, height, flags | SDL_WINDOW_RESIZABLE);
    if (!pc->window) return 0;
    window_ready(pc, title);
    return 1;
}

void pc_frontend_drop_window(PcFrontend *pc) {
    if (pc->texture) SDL_DestroyTexture(pc->texture);
    if (pc->renderer) SDL_DestroyRenderer(pc->renderer);
    if (pc->window) SDL_DestroyWindow(pc->window);
    pc->texture = NULL;
    pc->renderer = NULL;
    pc->window = NULL;
}

int pc_frontend_open(PcFrontend *pc, const char *title, unsigned width, unsigned height) {
    if (!init_pads()) return 0;
#ifdef M0BOY_PC_VULKAN
    if (pc_vulkan_open(pc, title, (int)width * 3, (int)height * 3)) window_ready(pc, title);
    else
#endif
    if (pc_frontend_window(pc, title, (int)width * 3, (int)height * 3, 0))
        pc->renderer = SDL_CreateRenderer(pc->window, -1, 0);
    if ((!pc->renderer && !pc->vk) || !pc_tape_open(&pc->tape, NULL, NULL)) {
        fprintf(stderr, "SDL window: %s\n", SDL_GetError());
        pc_frontend_close(pc);
        return 0;
    }
    pc->display = pc_display_default(PC_DISPLAY_FIT);
    pc->osd_off = 1; /* F3 shows the figures */
    return 1;
}

static const char *snapshot_directory(void);

void pc_frontend_poll(PcFrontend *pc, int escape_quits) {
    SDL_Event ev;
    pc->escape_quits = escape_quits;
    while (SDL_PollEvent(&ev)) {
        if (pc->event_sink && pc->event_sink(pc->event_context, &ev))
            continue;
        if (ev.type == SDL_QUIT ||
            (escape_quits && ev.type == SDL_KEYDOWN && ev.key.keysym.sym == SDLK_ESCAPE))
            pc->quit = 1;
        else if (ev.type == SDL_KEYUP &&
                 (ev.key.keysym.sym == SDLK_F5 || ev.key.keysym.sym == SDLK_F7)) {
            if (pc->takes_commands)
                pc->commands |= ev.key.keysym.sym == SDLK_F5 ? PC_CMD_SAVE : PC_CMD_LOAD;
            else if (ev.key.keysym.sym == SDLK_F5 && (pc->takes_snapshots || snapshot_directory()))
                pc->snapshot_asked = 1;
            else fprintf(stderr, "no save states in this window yet\n");
        }
        else if (ev.type == SDL_KEYUP && ev.key.keysym.sym == SDLK_F3)
            pc->osd_off = !pc->osd_off;
        else if (ev.type == SDL_KEYUP && ev.key.keysym.sym == SDLK_F9 && pc->takes_lid)
            pc->lid_asked = 1;
        else if (ev.type == SDL_KEYUP && ev.key.keysym.sym == SDLK_F6) {
            pc->slot = (pc->slot + 1u) % PC_SLOTS;
            fprintf(stderr, "state slot: %u (F6)\n", pc->slot);
        } else if (ev.type == SDL_KEYUP && ev.key.keysym.sym == SDLK_F12)
            pc->shot_wanted = 1;
        else if (ev.type == SDL_KEYUP &&
                 (ev.key.keysym.sym == SDLK_p || ev.key.keysym.sym == SDLK_PAUSE))
            pc->paused = !pc->paused;
        else if (ev.type == SDL_KEYUP && ev.key.keysym.sym == SDLK_F8 && !pc->redraw) {
            pc->filter = (pc->filter + 1u) % FILTER_COUNT;
            fprintf(stderr, "filter: %s (F8)\n", filter_name[pc->filter]);
        } else if (ev.type == SDL_KEYUP && ev.key.keysym.sym == SDLK_F10) {
            pc->display = (PcDisplay)((pc->display + 1) % PC_DISPLAYS);
            fprintf(stderr, "display: %s (F10)\n", pc_display_name(pc->display));
        } else if (ev.type == SDL_KEYUP && ev.key.keysym.sym == SDLK_F11 && pc->window) {
            SDL_SetWindowFullscreen(pc->window, SDL_GetWindowFlags(pc->window) & SDL_WINDOW_FULLSCREEN_DESKTOP ?
                                    0 : SDL_WINDOW_FULLSCREEN_DESKTOP);
        } else if (ev.type == SDL_WINDOWEVENT && ev.window.event == SDL_WINDOWEVENT_SIZE_CHANGED) {
            pc->events |= PC_WINDOW_RESIZED;
#ifdef M0BOY_PC_VULKAN
            if (pc->vk) m0_vk_resized(pc->vk);
#endif
        } else if (ev.type == SDL_WINDOWEVENT && (ev.window.event == SDL_WINDOWEVENT_EXPOSED ||
                                                 ev.window.event == SDL_WINDOWEVENT_RESTORED)) {
            pc->events |= PC_WINDOW_EXPOSED;
        } else if (ev.type == SDL_CONTROLLERDEVICEADDED || ev.type == SDL_JOYDEVICEADDED)
            open_pad(pc, ev.jdevice.which);
        else if (ev.type == SDL_CONTROLLERDEVICEREMOVED && pc->pad && !SDL_GameControllerGetAttached(pc->pad)) {
            SDL_GameControllerClose(pc->pad);
            pc->pad = NULL;
            for (int i = 0; i < SDL_NumJoysticks() && !pc->pad; ++i) open_pad(pc, i);
        } else if (ev.type == SDL_JOYDEVICEREMOVED && pc->joystick && !SDL_JoystickGetAttached(pc->joystick)) {
            SDL_JoystickClose(pc->joystick);
            pc->joystick = NULL;
            for (int i = 0; i < SDL_NumJoysticks() && !pc->joystick && !pc->pad; ++i) open_pad(pc, i);
        }
    }
    pc->fast = !pc->event_sink && SDL_GetKeyboardState(NULL)[SDL_SCANCODE_TAB];
}

unsigned pc_frontend_events(PcFrontend *pc) {
    const unsigned events = pc->events;
    pc->events = 0;
    return events;
}

int pc_tape_open(PcTape *tape, const char *alias_replay, const char *alias_record) {
    const char *replay = getenv("M0BOY_REPLAY"), *record = getenv("M0BOY_RECORD");
    if ((!replay || !*replay) && alias_replay) replay = getenv(alias_replay);
    if ((!record || !*record) && alias_record) record = getenv(alias_record);
    tape->replay = tape->record = NULL;
    if (replay && *replay) {
        if (!(tape->replay = fopen(replay, "rb"))) { perror(replay); return 0; }
    } else if (record && *record && !(tape->record = fopen(record, "wb"))) perror(record);
    return 1;
}

int pc_tape_replay(PcTape *tape, void *record, size_t size) {
    if (!tape->replay) return 0;
    if (fread(record, 1, size, tape->replay) == size) return 1;
    fclose(tape->replay);
    tape->replay = NULL;
    fprintf(stderr, "replay ended\n");
    return 0;
}

void pc_tape_record(PcTape *tape, const void *record, size_t size) {
    if (!tape->record) return;
    fwrite(record, 1, size, tape->record);
    fflush(tape->record); /* a killed window keeps its session */
}

void pc_tape_close(PcTape *tape) {
    if (tape->replay) fclose(tape->replay);
    if (tape->record) fclose(tape->record);
    tape->replay = tape->record = NULL;
}

SDL_AudioDeviceID pc_audio_open(unsigned rate) {
    if (SDL_InitSubSystem(SDL_INIT_AUDIO) != 0) return 0;
    const SDL_AudioSpec format = { .freq = (int)rate, .format = AUDIO_S16SYS, .channels = 2, .samples = 512 };
    const SDL_AudioDeviceID device = SDL_OpenAudioDevice(NULL, 0, &format, NULL, 0);
    if (device) SDL_PauseAudioDevice(device, 0);
    return device;
}

void pc_audio_queue(SDL_AudioDeviceID device, const int16_t *samples, unsigned count, unsigned rate) {
    if (device && count && SDL_GetQueuedAudioSize(device) < rate * 4 / 10)
        SDL_QueueAudio(device, samples, count * sizeof *samples);
}

static const char *snapshot_directory(void) {
    const char *directory = getenv("M0BOY_SNAPSHOT");
    if (!directory || !*directory) directory = getenv("SATURN_SNAPSHOT"); /* its first name */
    return directory && *directory ? directory : NULL;
}

int pc_frontend_snapshot_asked(PcFrontend *pc) {
    const int asked = pc->snapshot_asked;
    pc->takes_snapshots = 1;
    pc->snapshot_asked = 0;
    return asked;
}

const char *pc_frontend_snapshot_start(PcFrontend *pc, uint64_t frame, const void *state, size_t size) {
    const char *directory = snapshot_directory();
    snprintf(pc->snapshot_prefix, sizeof pc->snapshot_prefix, "%s/snap%llu", directory ? directory : ".",
             (unsigned long long)frame);
    if (state) {
        char path[sizeof pc->snapshot_prefix + 8];
        snprintf(path, sizeof path, "%s.state", pc->snapshot_prefix);
        FILE *o = fopen(path, "wb");
        if (!o || fwrite(state, 1, size, o) != size) perror(path);
        if (o) fclose(o);
    }
    pc->snapshot_left = PC_SNAPSHOT_FRAMES;
    fprintf(stderr, "snapshot: %s (F5)\n", pc->snapshot_prefix);
    return pc->snapshot_prefix;
}

void pc_write_ppm(const char *path, const void *pixels, PcPixelFormat format,
                  unsigned width, unsigned height, unsigned stride) {
    uint32_t *row = malloc((size_t)width * sizeof *row);
    FILE *o = row ? fopen(path, "wb") : NULL;
    if (!o) { perror(path); free(row); return; }
    fprintf(o, "P6\n%u %u\n255\n", width, height);
    const size_t pitch = (size_t)stride * (format == PC_PIX_ARGB8888 ? 4u : 2u);
    for (unsigned y = 0; y < height; ++y) {
        pc_widen(row, (const uint8_t *)pixels + y * pitch, format, width, 1, stride);
        for (unsigned x = 0; x < width; ++x) {
            const uint8_t dot[3] = { (uint8_t)(row[x] >> 16), (uint8_t)(row[x] >> 8), (uint8_t)row[x] };
            fwrite(dot, 1, 3, o);
        }
    }
    fclose(o);
    free(row);
}

/* a picture the front end shows: F12's and F5's copies of it */
static void screenshot(PcFrontend *pc, const void *pixels, PcPixelFormat format,
                       unsigned width, unsigned height, unsigned stride);
static void keep_picture(PcFrontend *pc, const void *pixels, PcPixelFormat format,
                         unsigned width, unsigned height, unsigned stride) {
    if (pc->shot_wanted) pc_frontend_screenshot(pc, pixels, format, width, height, stride);
    if (pc->takes_snapshots) return; /* the console's own */
    if (pc->snapshot_asked) { /* no save state here: the pictures alone */
        pc->snapshot_asked = 0;
        pc_frontend_snapshot_start(pc, pc->frames, NULL, 0);
    }
    if (pc->snapshot_left) {
        char path[sizeof pc->snapshot_prefix + 32];
        pc->snapshot_left--;
        snprintf(path, sizeof path, "%s-%llu.ppm", pc->snapshot_prefix, (unsigned long long)pc->frames);
        pc_write_ppm(path, pixels, format, width, height, stride);
    }
}

void pc_frontend_screenshot(PcFrontend *pc, const void *pixels, PcPixelFormat format,
                            unsigned width, unsigned height, unsigned stride) {
    if (!pc->shot_wanted) return;
    pc->shot_wanted = 0;
    screenshot(pc, pixels, format, width, height, stride);
}

unsigned pc_frontend_take_commands(PcFrontend *pc) {
    const unsigned commands = pc->commands;
    pc->commands = 0;
    pc->takes_commands = 1;
    /* while paused: run just enough to do it and show the result */
    if (commands && pc->paused) pc->step = 2;
    return commands;
}

typedef struct { FILE *f; size_t bytes; int failed; } StateFile;

static void state_count(void *data, uint32_t bytes, void *ctx) {
    (void)data;
    ((StateFile *)ctx)->bytes += bytes;
}
static void state_write(void *data, uint32_t bytes, void *ctx) {
    StateFile *s = ctx;
    s->failed |= fwrite(data, 1, bytes, s->f) != bytes;
}
static void state_read(void *data, uint32_t bytes, void *ctx) {
    StateFile *s = ctx;
    s->failed |= fread(data, 1, bytes, s->f) != bytes;
}

static void state_header(const char *id, char header[16]) {
    memset(header, 0, 16);
    snprintf(header, 16, "M0ST %s", id);
}

int pc_state_save(const char *path, const char *id, PcStateIo state_io) {
    StateFile s = {state_io ? fopen(path, "wb") : NULL, 0, 0};
    if (!s.f) return 0;
    char header[16];
    state_header(id, header);
    state_write(header, sizeof header, &s);
    state_io(state_write, &s, 0);
    return !(fclose(s.f) | s.failed);
}

/* the file is checked whole before the machine is touched */
int pc_state_load(const char *path, const char *id, PcStateIo state_io) {
    StateFile s = {state_io ? fopen(path, "rb") : NULL, 0, 0};
    if (!s.f) return 0;
    char header[16], found[16];
    state_header(id, header);
    state_io(state_count, &s, 0);
    const int ok = !fseek(s.f, 0, SEEK_END) && ftell(s.f) == (long)(sizeof header + s.bytes) &&
                   !fseek(s.f, 0, SEEK_SET) && fread(found, 1, sizeof found, s.f) == sizeof found &&
                   !memcmp(found, header, sizeof header);
    if (ok) state_io(state_read, &s, 1);
    fclose(s.f);
    return ok && !s.failed;
}

void pc_frontend_states(PcFrontend *pc, const char *base, const char *id, PcStateIo state_io) {
    const unsigned commands = pc_frontend_take_commands(pc);
    if (!commands) return;
    char path[4096];
    snprintf(path, sizeof path, pc->slot ? "%s.state%u" : "%s.state", base, pc->slot);
    if (commands & PC_CMD_SAVE) {
        fprintf(stderr, "m0boy: %s %s\n", pc_state_save(path, id, state_io) ? "saved" : "cannot save", path);
        if (snapshot_directory()) { /* and F5 keeps a snapshot there */
            pc_frontend_snapshot_start(pc, pc->frames, NULL, 0);
            snprintf(path, sizeof path, "%s.state", pc->snapshot_prefix);
            pc_state_save(path, id, state_io);
        }
    }
    if (commands & PC_CMD_LOAD)
        fprintf(stderr, "m0boy: %s %s\n", pc_state_load(path, id, state_io) ? "loaded" : "cannot load", path);
}

/* paused: the machine waits here, the window stays alive */
static void compose(PcFrontend *pc);
static int hold(PcFrontend *pc) {
    if (pc->step) {
        pc->step--;
        return 1;
    }
    if (!pc->paused) return 1; /* the meter runs on */
    while (pc->paused && !pc->quit && !pc->commands && !pc->snapshot_asked) {
        pc_frontend_poll(pc, pc->escape_quits);
        compose(pc);
        SDL_Delay(16);
    }
    pc->meter_start = 0; /* the pause is not slowness */
    return 1;
}

void pc_frontend_hold(PcFrontend *pc) { hold(pc); }

/* The picture as the machine made it, before any filter. */
static void screenshot(PcFrontend *pc, const void *pixels, PcPixelFormat format,
                       unsigned width, unsigned height, unsigned stride) {
    uint32_t *wide = malloc((size_t)width * height * sizeof *wide);
    if (!wide) return;
    pc_widen(wide, pixels, format, width, height, stride);
    SDL_Surface *s = SDL_CreateRGBSurfaceWithFormatFrom(wide, (int)width, (int)height, 32,
                                                        (int)width * 4, SDL_PIXELFORMAT_ARGB8888);
    char name[32];
    FILE *taken;
    do { /* never over an earlier one */
        snprintf(name, sizeof name, "m0boy-%03u.bmp", pc->shots++);
        if ((taken = fopen(name, "rb"))) fclose(taken);
    } while (taken && pc->shots < 1000u);
    if (s && !SDL_SaveBMP(s, name)) fprintf(stderr, "screenshot: %s (F12)\n", name);
    else fprintf(stderr, "screenshot: %s\n", SDL_GetError());
    SDL_FreeSurface(s);
    free(wide);
}

/* The PC keyboard as the MSX key matrix (international layout, 11 rows of 8, MSX Technical Data Book):
 * letters by the character the PC keyboard types (an AZERTY player types what is written on the key), everything
 * else by its place.  Escape, Pause, F3 and F5 stay the front end's: End is the MSX ESC, Scroll Lock its STOP,
 * PageUp and PageDown its F3 and F5, the menu key its SELECT. */
int pc_msx_key(SDL_Scancode code, SDL_Keycode sym, unsigned *row, unsigned *bit) {
    static const struct { SDL_Scancode code; uint8_t row, bit; } places[] = {
        { SDL_SCANCODE_0, 0, 0 }, { SDL_SCANCODE_1, 0, 1 }, { SDL_SCANCODE_2, 0, 2 }, { SDL_SCANCODE_3, 0, 3 },
        { SDL_SCANCODE_4, 0, 4 }, { SDL_SCANCODE_5, 0, 5 }, { SDL_SCANCODE_6, 0, 6 }, { SDL_SCANCODE_7, 0, 7 },
        { SDL_SCANCODE_8, 1, 0 }, { SDL_SCANCODE_9, 1, 1 }, { SDL_SCANCODE_MINUS, 1, 2 },
        { SDL_SCANCODE_EQUALS, 1, 3 }, { SDL_SCANCODE_BACKSLASH, 1, 4 }, { SDL_SCANCODE_LEFTBRACKET, 1, 5 },
        { SDL_SCANCODE_RIGHTBRACKET, 1, 6 }, { SDL_SCANCODE_SEMICOLON, 1, 7 },
        { SDL_SCANCODE_APOSTROPHE, 2, 0 }, { SDL_SCANCODE_GRAVE, 2, 1 }, { SDL_SCANCODE_COMMA, 2, 2 },
        { SDL_SCANCODE_PERIOD, 2, 3 }, { SDL_SCANCODE_SLASH, 2, 4 }, { SDL_SCANCODE_NONUSBACKSLASH, 2, 5 },
        { SDL_SCANCODE_LSHIFT, 6, 0 }, { SDL_SCANCODE_RSHIFT, 6, 0 }, { SDL_SCANCODE_LCTRL, 6, 1 },
        { SDL_SCANCODE_RCTRL, 6, 1 }, { SDL_SCANCODE_LALT, 6, 2 }, { SDL_SCANCODE_CAPSLOCK, 6, 3 },
        { SDL_SCANCODE_RALT, 6, 4 }, { SDL_SCANCODE_F1, 6, 5 }, { SDL_SCANCODE_F2, 6, 6 },
        { SDL_SCANCODE_PAGEUP, 6, 7 }, { SDL_SCANCODE_F4, 7, 0 }, { SDL_SCANCODE_PAGEDOWN, 7, 1 },
        { SDL_SCANCODE_END, 7, 2 }, { SDL_SCANCODE_TAB, 7, 3 }, { SDL_SCANCODE_SCROLLLOCK, 7, 4 },
        { SDL_SCANCODE_BACKSPACE, 7, 5 }, { SDL_SCANCODE_APPLICATION, 7, 6 }, { SDL_SCANCODE_RETURN, 7, 7 },
        { SDL_SCANCODE_SPACE, 8, 0 }, { SDL_SCANCODE_HOME, 8, 1 }, { SDL_SCANCODE_INSERT, 8, 2 },
        { SDL_SCANCODE_DELETE, 8, 3 }, { SDL_SCANCODE_LEFT, 8, 4 }, { SDL_SCANCODE_UP, 8, 5 },
        { SDL_SCANCODE_DOWN, 8, 6 }, { SDL_SCANCODE_RIGHT, 8, 7 },
        { SDL_SCANCODE_KP_MULTIPLY, 9, 0 }, { SDL_SCANCODE_KP_PLUS, 9, 1 }, { SDL_SCANCODE_KP_DIVIDE, 9, 2 },
        { SDL_SCANCODE_KP_0, 9, 3 }, { SDL_SCANCODE_KP_1, 9, 4 }, { SDL_SCANCODE_KP_2, 9, 5 },
        { SDL_SCANCODE_KP_3, 9, 6 }, { SDL_SCANCODE_KP_4, 9, 7 }, { SDL_SCANCODE_KP_5, 10, 0 },
        { SDL_SCANCODE_KP_6, 10, 1 }, { SDL_SCANCODE_KP_7, 10, 2 }, { SDL_SCANCODE_KP_8, 10, 3 },
        { SDL_SCANCODE_KP_9, 10, 4 }, { SDL_SCANCODE_KP_MINUS, 10, 5 }, { SDL_SCANCODE_KP_COMMA, 10, 6 },
        { SDL_SCANCODE_KP_PERIOD, 10, 7 },
    };
    if (sym >= SDLK_a && sym <= SDLK_z) { /* A and B close row 2, then C-J, K-R, S-Z */
        const unsigned letter = (unsigned)(sym - SDLK_a);
        *row = letter < 2 ? 2u : 3u + (letter - 2u) / 8u;
        *bit = letter < 2 ? 6u + letter : (letter - 2u) % 8u;
        return 1;
    }
    for (unsigned i = 0; i < sizeof places / sizeof places[0]; ++i)
        if (places[i].code == code) { *row = places[i].row; *bit = places[i].bit; return 1; }
    return 0;
}

static uint16_t controller_buttons(SDL_GameController *pad) {
    uint16_t b = 0;
    const int x = SDL_GameControllerGetAxis(pad, SDL_CONTROLLER_AXIS_LEFTX);
    const int y = SDL_GameControllerGetAxis(pad, SDL_CONTROLLER_AXIS_LEFTY);
    if (x < -6000 || SDL_GameControllerGetButton(pad, SDL_CONTROLLER_BUTTON_DPAD_LEFT)) b |= PC_LEFT;
    if (x > 6000 || SDL_GameControllerGetButton(pad, SDL_CONTROLLER_BUTTON_DPAD_RIGHT)) b |= PC_RIGHT;
    if (y < -6000 || SDL_GameControllerGetButton(pad, SDL_CONTROLLER_BUTTON_DPAD_UP)) b |= PC_UP;
    if (y > 6000 || SDL_GameControllerGetButton(pad, SDL_CONTROLLER_BUTTON_DPAD_DOWN)) b |= PC_DOWN;
    if (SDL_GameControllerGetButton(pad, SDL_CONTROLLER_BUTTON_B)) b |= PC_A;
    if (SDL_GameControllerGetButton(pad, SDL_CONTROLLER_BUTTON_A)) b |= PC_B;
    if (SDL_GameControllerGetButton(pad, SDL_CONTROLLER_BUTTON_X)) b |= PC_C;
    if (SDL_GameControllerGetButton(pad, SDL_CONTROLLER_BUTTON_Y)) b |= PC_D;
    if (SDL_GameControllerGetButton(pad, SDL_CONTROLLER_BUTTON_LEFTSHOULDER)) b |= PC_L;
    if (SDL_GameControllerGetButton(pad, SDL_CONTROLLER_BUTTON_RIGHTSHOULDER)) b |= PC_R;
    if (SDL_GameControllerGetButton(pad, SDL_CONTROLLER_BUTTON_START)) b |= PC_START;
    if (SDL_GameControllerGetButton(pad, SDL_CONTROLLER_BUTTON_BACK) ||
        SDL_GameControllerGetButton(pad, SDL_CONTROLLER_BUTTON_GUIDE)) b |= PC_SELECT;
    return b;
}

static uint16_t live_buttons(const PcFrontend *pc) {
    const Uint8 *k = SDL_GetKeyboardState(NULL);
    uint16_t b = (k[SDL_SCANCODE_UP] ? PC_UP : 0) |
        (k[SDL_SCANCODE_DOWN] ? PC_DOWN : 0) |
        (k[SDL_SCANCODE_LEFT] ? PC_LEFT : 0) |
        (k[SDL_SCANCODE_RIGHT] ? PC_RIGHT : 0) |
        (k[SDL_SCANCODE_X] ? PC_A : 0) | (k[SDL_SCANCODE_Z] ? PC_B : 0) |
        (k[SDL_SCANCODE_C] || k[SDL_SCANCODE_A] ? PC_C : 0) | (k[SDL_SCANCODE_S] ? PC_D : 0) |
        (k[SDL_SCANCODE_Q] ? PC_L : 0) | (k[SDL_SCANCODE_E] ? PC_R : 0) |
        (k[SDL_SCANCODE_RETURN] ? PC_START : 0) |
        ((!pc->keyboard && (k[SDL_SCANCODE_LSHIFT] || k[SDL_SCANCODE_RSHIFT] || k[SDL_SCANCODE_BACKSPACE])) ||
         k[SDL_SCANCODE_ESCAPE] ? PC_SELECT : 0);
    if (pc->pad && SDL_GameControllerGetAttached(pc->pad)) {
        b |= controller_buttons(pc->pad);
    } else if (pc->joystick && SDL_JoystickGetAttached(pc->joystick)) {
        const int x = SDL_JoystickNumAxes(pc->joystick) ? SDL_JoystickGetAxis(pc->joystick, 0) : 0;
        const int y = SDL_JoystickNumAxes(pc->joystick) > 1 ? SDL_JoystickGetAxis(pc->joystick, 1) : 0;
        const Uint8 hat = SDL_JoystickNumHats(pc->joystick) ? SDL_JoystickGetHat(pc->joystick, 0) : 0;
        if (x < -6000 || (hat & SDL_HAT_LEFT)) b |= PC_LEFT;
        if (x > 6000 || (hat & SDL_HAT_RIGHT)) b |= PC_RIGHT;
        if (y < -6000 || (hat & SDL_HAT_UP)) b |= PC_UP;
        if (y > 6000 || (hat & SDL_HAT_DOWN)) b |= PC_DOWN;
        const uint16_t button_bits[] = {PC_A, PC_B, PC_C, PC_START | PC_D, PC_SELECT, PC_D};
        for (unsigned i = 0; i < sizeof button_bits / sizeof button_bits[0] &&
                             i < (unsigned)SDL_JoystickNumButtons(pc->joystick); ++i)
            if (SDL_JoystickGetButton(pc->joystick, i)) b |= button_bits[i];
    }
    return b;
}

uint16_t pc_frontend_buttons(PcFrontend *pc) {
    if (!pc->tape.replay && !pc->tape.record) return live_buttons(pc);
    if (pc->tape_frame != pc->frames + 1u) {
        uint16_t b;
        pc->tape_frame = pc->frames + 1u;
        if (!pc_tape_replay(&pc->tape, &b, sizeof b)) b = live_buttons(pc);
        pc_tape_record(&pc->tape, &b, sizeof b);
        pc->taped = b;
    }
    return pc->taped;
}

static void live_players(PcFrontend *pc, uint16_t out[4]) {
    out[0] = live_buttons(pc);
    const char *video = SDL_GetCurrentVideoDriver();
    SDL_GameController *others[3];
    unsigned n = 0;
    for (int i = 0; i < SDL_NumJoysticks() && n < 3 && !(video && !SDL_strcmp(video, "dummy")); ++i) {
        if (!SDL_IsGameController(i)) continue;
        SDL_GameController *pad = SDL_GameControllerFromInstanceID(SDL_JoystickGetDeviceInstanceID(i));
        if (pad && pad == pc->pad) continue;
        if (!pad) pad = SDL_GameControllerOpen(i);
        if (pad) others[n++] = pad;
    }
    for (unsigned k = 0; k < 3; ++k) out[k + 1] = k < n ? controller_buttons(others[k]) : 0;
}

void pc_frontend_players(PcFrontend *pc, uint16_t out[4]) {
    if (!pc->tape.replay && !pc->tape.record) { live_players(pc, out); return; }
    if (pc->tape_frame != pc->frames + 1u) {
        uint16_t b[4];
        pc->tape_frame = pc->frames + 1u;
        if (!pc_tape_replay(&pc->tape, b, sizeof b)) live_players(pc, b);
        pc_tape_record(&pc->tape, b, sizeof b);
        for (unsigned k = 0; k < 4; ++k) pc->taped_players[k] = b[k];
    }
    for (unsigned k = 0; k < 4; ++k) out[k] = pc->taped_players[k];
}

uint32_t pc_frontend_layout(const PcFrontend *pc, const PcButton *layout, unsigned count) {
    const Uint8 *k = SDL_GetKeyboardState(NULL);
    SDL_GameController *pad = pc->pad && SDL_GameControllerGetAttached(pc->pad) ? pc->pad : NULL;
    SDL_Joystick *stick = !pad && pc->joystick && SDL_JoystickGetAttached(pc->joystick) ? pc->joystick : NULL;
    int x = 0, y = 0;
    Uint8 hat = 0;
    if (pad) {
        x = SDL_GameControllerGetAxis(pad, SDL_CONTROLLER_AXIS_LEFTX);
        y = SDL_GameControllerGetAxis(pad, SDL_CONTROLLER_AXIS_LEFTY);
    } else if (stick) {
        x = SDL_JoystickNumAxes(stick) ? SDL_JoystickGetAxis(stick, 0) : 0;
        y = SDL_JoystickNumAxes(stick) > 1 ? SDL_JoystickGetAxis(stick, 1) : 0;
        hat = SDL_JoystickNumHats(stick) ? SDL_JoystickGetHat(stick, 0) : 0;
    }
    uint32_t pressed = 0;
    for (unsigned i = 0; i < count; ++i) {
        const int button = layout[i].button;
        int down = layout[i].key != SDL_SCANCODE_UNKNOWN && k[layout[i].key];
        if (button == SDL_CONTROLLER_BUTTON_DPAD_UP) down |= y < -16000 || (hat & SDL_HAT_UP);
        else if (button == SDL_CONTROLLER_BUTTON_DPAD_DOWN) down |= y > 16000 || (hat & SDL_HAT_DOWN);
        else if (button == SDL_CONTROLLER_BUTTON_DPAD_LEFT) down |= x < -16000 || (hat & SDL_HAT_LEFT);
        else if (button == SDL_CONTROLLER_BUTTON_DPAD_RIGHT) down |= x > 16000 || (hat & SDL_HAT_RIGHT);
        if (pad && button >= 0) {
            if (button == PC_PAD_LEFT_TRIGGER) down |= SDL_GameControllerGetAxis(pad, SDL_CONTROLLER_AXIS_TRIGGERLEFT) > 16000;
            else if (button == PC_PAD_RIGHT_TRIGGER) down |= SDL_GameControllerGetAxis(pad, SDL_CONTROLLER_AXIS_TRIGGERRIGHT) > 16000;
            else down |= SDL_GameControllerGetButton(pad, (SDL_GameControllerButton)button);
        } else if (stick && button >= 0 && button < SDL_CONTROLLER_BUTTON_DPAD_UP && button < SDL_JoystickNumButtons(stick))
            down |= SDL_JoystickGetButton(stick, button);
        if (down) pressed |= layout[i].bit;
    }
    return pressed;
}

static uint32_t shade(uint32_t c, unsigned percent) {
    return 0xff000000u | (((((c >> 16) & 255u) * percent / 100u) << 16) |
        ((((c >> 8) & 255u) * percent / 100u) << 8) | ((c & 255u) * percent / 100u));
}

static void filter_frame(const uint32_t *src, unsigned stride, uint32_t *dst,
                         unsigned width, unsigned height, unsigned filter) {
    static const uint32_t dmg[4] = {0xff0f380f, 0xff306230, 0xff8bac0f, 0xff9bbc0f};
    for (unsigned y = 0; y < height; ++y) for (unsigned x = 0; x < width; ++x) {
        const uint32_t c = src[y * stride + x] | 0xff000000u;
        uint32_t body = c, edge = shade(c, 60);
        if (filter == DMG) {
            const unsigned lum = (((c >> 16) & 255u) * 616u + ((c >> 8) & 255u) * 604u +
                                  (c & 255u) * 224u) >> 11;
            body = dmg[lum >= 176u ? 3 : lum >= 120u ? 2 : lum >= 64u ? 1 : 0];
            edge = shade(body, 74);
        }
        for (unsigned j = 0; j < 3; ++j) for (unsigned i = 0; i < 3; ++i) {
            uint32_t v = body;
            if (filter == PIXEL || filter == DMG) v = i == 1 && j == 1 ? body : edge;
            else if (filter == GRID) v = i == 2 || j == 2 ? 0xff000000u : body;
            else if (filter == SCAN) v = j == 1 ? body : shade(body, 55);
            else if (filter == LCD) {
                const unsigned shift = 16u - 8u * i, mask = 255u << shift;
                const uint32_t dim = shade(body, j == 2 ? 11 : 25);
                const uint32_t full = shade(body, j == 2 ? 45 : 100);
                v = (full & mask) | (dim & ~mask) | 0xff000000u;
            }
            dst[(y * 3u + j) * (width * 3u) + x * 3u + i] = v;
        }
    }
}

void pc_widen(uint32_t *dst, const void *pixels, PcPixelFormat format,
              unsigned width, unsigned height, unsigned stride) {
    for (unsigned y = 0; y < height; ++y, dst += width) {
        if (format == PC_PIX_ARGB8888) {
            const uint32_t *p = (const uint32_t *)pixels + (size_t)y * stride;
            for (unsigned x = 0; x < width; ++x) dst[x] = p[x] | 0xff000000u;
            continue;
        }
        const uint16_t *p = (const uint16_t *)pixels + (size_t)y * stride;
        if (format == PC_PIX_RGB565)
            for (unsigned x = 0; x < width; ++x) {
                const uint32_t c = p[x];
                dst[x] = 0xff000000u | (c & 0xf800u) << 8 | (c & 0x07e0u) << 5 | (c & 0x001fu) << 3;
            }
        else
            for (unsigned x = 0; x < width; ++x) {
                const uint32_t c = p[x];
                dst[x] = 0xff000000u | (c & 0x7c00u) << 9 | (c & 0x03e0u) << 6 | (c & 0x001fu) << 3;
            }
    }
}

int pc_frontend_present(PcFrontend *pc, const uint32_t *pixels,
                        unsigned width, unsigned height, unsigned stride) {
    return pc_frontend_present_as(pc, pixels, PC_PIX_ARGB8888, width, height, stride);
}

void pc_frontend_sleep(PcFrontend *pc, uint32_t ms) {
    const uint64_t start = SDL_GetPerformanceCounter();
    SDL_Delay(ms);
    pc->meter_idle += SDL_GetPerformanceCounter() - start;
}

void pc_frontend_pace(PcFrontend *pc) {
    if (pc->fast || pc->nominal_hz <= 0) {
        pc->pace_next = 0;
        return;
    }
    const uint64_t second = SDL_GetPerformanceFrequency(), now = SDL_GetPerformanceCounter();
    const uint64_t frame = (uint64_t)((double)second / pc->nominal_hz);
    pc->pace_next = (pc->pace_next ? pc->pace_next : now) + frame;
    if (pc->pace_next > now) pc_frontend_sleep(pc, (uint32_t)((pc->pace_next - now) * 1000u / second));
    else if (now - pc->pace_next > 6u * frame) pc->pace_next = now;
}

void pc_frontend_count(PcFrontend *pc) {
    pc->frames++;
    if (!pc->window) return;
    const uint64_t now = SDL_GetPerformanceCounter();
    if (!pc->meter_start) {
        pc->meter_start = now;
        pc->meter_frames = 0;
        pc->meter_idle = 0;
        pc->meter_emu = pc->emu_us ? pc->emu_us() : 0;
        return;
    }
    pc->meter_frames++;
    const double seconds = (double)(now - pc->meter_start) / (double)SDL_GetPerformanceFrequency();
    if (seconds < 1.0) return;
    const double fps = pc->meter_frames / seconds;
    const double busy = seconds - (double)pc->meter_idle / (double)SDL_GetPerformanceFrequency();
    double x = 0.0;
    if (busy <= 0.0) x = 0.0;
    else if (pc->nominal_hz > 0.0) x = pc->meter_frames / pc->nominal_hz / busy;
    else if (pc->emu_us) x = (double)(uint32_t)(pc->emu_us() - pc->meter_emu) / 1e6 / busy;
    char title[160];
    pc_speed_title(title, sizeof title, pc->title, fps, x);
    pc->osd_fps = fps;
    pc->osd_speed = x;
    SDL_SetWindowTitle(pc->window, title);
    pc->meter_start = now;
    pc->meter_frames = 0;
    pc->meter_idle = 0;
    pc->meter_emu = pc->emu_us ? pc->emu_us() : 0;
}

static void compose(PcFrontend *pc) {
    if (pc->redraw) {
        pc->redraw(pc->redraw_context);
        return;
    }
#ifdef M0BOY_PC_VULKAN
    if (pc->vk) {
        pc_vulkan_show(pc, pc->width, pc->height);
        return;
    }
#endif
    int w = 0, h = 0;
    SDL_GetRendererOutputSize(pc->renderer, &w, &h);
    const int pw = (int)pc->texture_width, ph = (int)pc->texture_height;
    const SDL_Rect place = pc_display_place(pc->display, w, h, pw, ph,
                                            pc->aspect > 0 ? pc->aspect : (double)pw / ph);
    SDL_RenderClear(pc->renderer);
    SDL_RenderCopy(pc->renderer, pc->texture, NULL, &place);
    draw_osd(pc, h);
    SDL_RenderPresent(pc->renderer);
}

int pc_frontend_present_as(PcFrontend *pc, const void *pixels, PcPixelFormat format,
                           unsigned width, unsigned height, unsigned stride) {
    if (!pc->renderer && !pc->vk && pc->window) pc->renderer = SDL_CreateRenderer(pc->window, -1, 0);
    if ((!pc->renderer && !pc->vk) || !width || !height) return 0;
    pc_frontend_count(pc);
    keep_picture(pc, pixels, format, width, height, stride);
    if (pc->headless) return 1;
#ifdef M0BOY_PC_VULKAN
    if (pc->vk) { /* the filters are the backend's */
        if (format != PC_PIX_ARGB8888) {
            const size_t count = (size_t)width * height;
            if (count > pc->widened_pixels) {
                uint32_t *buffer = realloc(pc->widened, count * sizeof *buffer);
                if (!buffer) return 0;
                pc->widened = buffer;
                pc->widened_pixels = count;
            }
            pc_widen(pc->widened, pixels, format, width, height, stride);
            pixels = pc->widened;
            stride = width;
        }
        if (!m0_vk_upload(pc->vk, pixels, width, height, stride)) return 0;
        pc->width = width;
        pc->height = height;
        compose(pc);
        return hold(pc);
    }
#endif
    if (pc->filter != RAW && format != PC_PIX_ARGB8888) { /* the filters read ARGB */
        const size_t count = (size_t)width * height;
        if (count > pc->widened_pixels) {
            uint32_t *buffer = realloc(pc->widened, count * sizeof *buffer);
            if (!buffer) return 0;
            pc->widened = buffer;
            pc->widened_pixels = count;
        }
        pc_widen(pc->widened, pixels, format, width, height, stride);
        pixels = pc->widened;
        stride = width;
        format = PC_PIX_ARGB8888;
    }
    const unsigned factor = pc->filter == RAW ? 1u : 3u;
    const unsigned tw = width * factor, th = height * factor;
    if (!pc->texture || tw != pc->texture_width || th != pc->texture_height ||
        format != pc->texture_format) {
        if (pc->texture) SDL_DestroyTexture(pc->texture);
        pc->texture = SDL_CreateTexture(pc->renderer,
                                        format == PC_PIX_RGB565 ? SDL_PIXELFORMAT_RGB565 :
                                        format == PC_PIX_XRGB1555 ? SDL_PIXELFORMAT_RGB555 :
                                        SDL_PIXELFORMAT_ARGB8888,
                                        SDL_TEXTUREACCESS_STREAMING, (int)tw, (int)th);
        pc->texture_width = tw;
        pc->texture_height = th;
        pc->texture_format = format;
        if (!pc->texture) return 0;
        SDL_SetTextureScaleMode(pc->texture, SDL_ScaleModeNearest);
    }
    if (pc->filter == RAW)
        SDL_UpdateTexture(pc->texture, NULL, pixels,
                          (int)(stride * (format == PC_PIX_ARGB8888 ? 4u : 2u)));
    else {
        const size_t bytes = (size_t)tw * th * sizeof *pc->filtered;
        if (width != pc->width || height != pc->height || !pc->filtered) {
            uint32_t *buffer = realloc(pc->filtered, bytes);
            if (!buffer) return 0;
            pc->filtered = buffer;
            pc->width = width;
            pc->height = height;
        }
        filter_frame(pixels, stride, pc->filtered, width, height, pc->filter);
        SDL_UpdateTexture(pc->texture, NULL, pc->filtered, (int)(tw * sizeof *pc->filtered));
    }
    compose(pc);
    return hold(pc);
}

#ifdef M0BOY_PC_VULKAN
int pc_frontend_present_gpu(PcFrontend *pc, M0VCapture *capture, unsigned width, unsigned height) {
    if (!pc->vk) return 0;
    pc_frontend_count(pc);
    if (!pc->headless && !pc->shot_wanted) {
        pc->width = width;
        pc->height = height;
        return pc_vulkan_frame(pc, width, height, capture) && hold(pc);
    }
    if (!m0_vk_composite(pc->vk, capture)) return 0;
    pc->width = width;
    pc->height = height;
    if (pc->shot_wanted || pc->snapshot_asked || pc->snapshot_left) { /* the only times the picture is read back */
        uint32_t *pixels = malloc((size_t)width * height * sizeof *pixels);
        if (pixels && m0_vk_read(pc->vk, pixels)) keep_picture(pc, pixels, PC_PIX_ARGB8888, width, height, width);
        else pc->shot_wanted = 0;
        free(pixels);
    }
    if (pc->headless) return 1;
    compose(pc);
    return hold(pc);
}
#endif

void pc_frontend_close(PcFrontend *pc) {
    pc_tape_close(&pc->tape);
    if (pc->joystick) SDL_JoystickClose(pc->joystick);
    if (pc->pad) SDL_GameControllerClose(pc->pad);
    if (pc->texture) SDL_DestroyTexture(pc->texture);
    if (pc->renderer) SDL_DestroyRenderer(pc->renderer);
#ifdef M0BOY_PC_VULKAN
    pc_vulkan_close(pc);
#endif
    if (pc->window) SDL_DestroyWindow(pc->window);
    free(pc->filtered);
    free(pc->widened);
    pc->widened = NULL;
    pc->widened_pixels = 0;
    pc->joystick = NULL;
    pc->pad = NULL;
    pc->texture = NULL;
    pc->renderer = NULL;
    pc->window = NULL;
    pc->filtered = NULL;
}
