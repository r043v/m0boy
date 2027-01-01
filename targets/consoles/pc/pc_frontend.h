#ifndef M0BOY_PC_FRONTEND_H
#define M0BOY_PC_FRONTEND_H

#include <SDL.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* M0BOY_WINDOW=1280x720 opens the window at that size, M0BOY_WINDOW=full over the screen. */
static inline SDL_Window *pc_window_open(const char *title, int w, int h, Uint32 flags)
{
    const char *size = getenv("M0BOY_WINDOW");
    int width, height;
    if (size && !strcmp(size, "full")) flags |= SDL_WINDOW_FULLSCREEN_DESKTOP;
    else if (size && sscanf(size, "%dx%d", &width, &height) == 2 && width > 0 && height > 0) { w = width; h = height; }
    return SDL_CreateWindow(title, SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED, w, h, flags);
}

/* speed: how many times the real machine this one could run, its own waits left out; 0: unknown.  A machine always sends
 * its 50 or 60 video frames a second, whatever a game does with them: 600 a second is x10, for a game at 30 pictures too. */
static inline void pc_speed_title(char *out, size_t size, const char *title, double fps, double speed)
{
    if (speed > 0) snprintf(out, size, "%s | x%.1f | %.1f fps", title, speed, fps);
    else snprintf(out, size, "%s | %.1f fps", title, fps);
}

/* How the picture takes the window: F10 goes to the next one, M0BOY_DISPLAY
 * (or a program's --display) picks the first. */
typedef enum {
    PC_DISPLAY_FIT,     /* the machine's shape, as large as the window lets it */
    PC_DISPLAY_FILL,    /* the whole window, whatever its shape */
    PC_DISPLAY_CROP,    /* the machine's shape over the whole window, its edges cut */
    PC_DISPLAY_INTEGER, /* whole multiples of the machine's pixels */
    PC_DISPLAYS
} PcDisplay;

static inline const char *pc_display_name(PcDisplay mode)
{
    static const char *const names[PC_DISPLAYS] = { "fit", "fill", "crop", "integer" };
    return names[mode];
}

/* 0: no such mode. */
static inline int pc_display_parse(const char *name, PcDisplay *mode)
{
    for (int i = 0; name && i < PC_DISPLAYS; i++)
        if (!strcmp(name, pc_display_name((PcDisplay)i))) { *mode = (PcDisplay)i; return 1; }
    return 0;
}

static inline PcDisplay pc_display_default(PcDisplay mode)
{
    pc_display_parse(getenv("M0BOY_DISPLAY"), &mode);
    return mode;
}

/* The place of a w x h picture, `aspect` wide for one high, in a window. */
static inline SDL_Rect pc_display_place(PcDisplay mode, int window_w, int window_h, int w, int h, double aspect)
{
    SDL_Rect r = { 0, 0, window_w, window_h };
    const int wide = window_w > window_h * aspect;
    if (mode == PC_DISPLAY_FILL || window_w < 1 || window_h < 1) return r;
    if (mode == PC_DISPLAY_INTEGER && window_w >= w && window_h >= h) {
        const int zoom = SDL_min(window_w / w, window_h / h);
        r.w = w * zoom;
        r.h = h * zoom;
    } else if (wide != (mode == PC_DISPLAY_CROP)) r.w = SDL_max(1, (int)(window_h * aspect + 0.5));
    else r.h = SDL_max(1, (int)(window_w / aspect + 0.5));
    r.x = (window_w - r.w) / 2;
    r.y = (window_h - r.h) / 2;
    return r;
}

enum {
    PC_UP = 1u << 0, PC_DOWN = 1u << 1, PC_LEFT = 1u << 2,
    PC_RIGHT = 1u << 3, PC_A = 1u << 4, PC_B = 1u << 5,
    PC_C = 1u << 6, PC_START = 1u << 7, PC_SELECT = 1u << 8,
    PC_D = 1u << 9, PC_L = 1u << 10, PC_R = 1u << 11
};

/* What a machine hands over: its own pixels, converted by whoever shows them. */
typedef enum {
    PC_PIX_ARGB8888, /* uint32_t, the top byte ignored */
    PC_PIX_RGB565,   /* uint16_t */
    PC_PIX_XRGB1555  /* uint16_t, red high, the top bit ignored */
} PcPixelFormat;

/* The keys every window answers to.  F8 (filter), F11 (full screen), F12
 * (screenshot) and P (pause) are the front end's own business; the states are
 * the machine's, so those two come back as commands. */
enum {
    PC_CMD_SAVE = 1u << 0, /* F5, into pc->slot */
    PC_CMD_LOAD = 1u << 1  /* F7, from pc->slot; F6 picks the slot */
};
#define PC_SLOTS 10u

/* The next pictures a snapshot (F5) keeps. */
#define PC_SNAPSHOT_FRAMES 8u

/* Input record and replay: M0BOY_RECORD=FILE keeps what is pressed, one fixed-size record a frame;
 * M0BOY_REPLAY=FILE plays it again, then the player's own pad takes over. */
typedef struct { FILE *replay, *record; } PcTape;

/* What the window went through since the console last asked (pc_frontend_events). */
enum { PC_WINDOW_RESIZED = 1u << 0, PC_WINDOW_EXPOSED = 1u << 1 };

/* A console's pad: the key and the gamepad button (SDL_CONTROLLER_BUTTON_*, a trigger below, or -1) of each bit.
 * The D-pad buttons answer to the left stick too. */
#define PC_PAD_LEFT_TRIGGER 100
#define PC_PAD_RIGHT_TRIGGER 101
typedef struct { SDL_Scancode key; int button; uint32_t bit; } PcButton;

typedef struct {
    SDL_Window *window;
    SDL_Renderer *renderer;
    SDL_Texture *texture;
    SDL_GameController *pad;
    SDL_Joystick *joystick;
    uint32_t *filtered;
    uint32_t *widened; /* a 16-bit picture in ARGB, only for a filter */
    size_t widened_pixels;
    unsigned width, height, texture_width, texture_height;
    PcPixelFormat texture_format;
    unsigned filter;
    PcDisplay display;
    int headless; /* SDL's dummy video driver: nothing is composed */
    int quit;
    unsigned commands;  /* PC_CMD_* not taken yet */
    unsigned slot;      /* 0 .. PC_SLOTS-1 */
    unsigned shots;     /* screenshots taken */
    int paused;         /* present does not return while set */
    int takes_commands; /* the caller has save states */
    int takes_lid;      /* the console has a disc drive: F9 opens and closes it */
    int lid_asked;      /* F9 not taken yet */
    int step;           /* pictures to let through although paused */
    int shot_wanted;
    int fast;           /* Tab held: the caller should not wait between frames */
    int escape_quits;   /* as the last poll was told */
    /* The window title carries the real speed: "<title> | 59.9 fps | x1.00".
     * x is the emulation speed against the original machine (x20: twenty
     * times faster than the console), fps the frames emulated per real
     * second.  The caller says what the original is, one way or the other. */
    double nominal_hz;        /* the original machine's frame rate; or ... */
    uint32_t (*emu_us)(void); /* ... the machine's own clock, microseconds (wraps at 32 bits) */
    char title[96];
    uint64_t meter_start;     /* SDL performance counter at the window's start, 0: none */
    unsigned meter_frames;
    uint32_t meter_emu;
    uint64_t meter_idle;      /* spent in pc_frontend_sleep since then */
    double osd_fps, osd_speed; /* the last meter reading, drawn over the picture */
    int osd_off;               /* F3 */
    /* Built with M0BOY_PC_VULKAN only: "vulkan" asks for the Vulkan backend (set before open; else M0BOY_VIDEO).
     * SDL's renderer stays the default, and takes over when Vulkan is not there. */
    const char *video;
    struct M0Vk *vk;          /* the backend in use, NULL: SDL's renderer */
    double aspect;            /* the picture's width for one of height, 0: its pixels are square */
    /* A console that draws the window itself (its own GPU pipeline): how to show the last picture again. */
    void (*redraw)(void *context);
    void *redraw_context;
    unsigned events;          /* PC_WINDOW_* not taken yet */
    int keyboard;             /* the keyboard is the console's: Shift and Backspace no longer stand for SELECT */
    /* A console with a keyboard of its own sees each event first; 1: taken, the front end ignores it. */
    int (*event_sink)(void *context, const SDL_Event *event);
    void *event_context;
    uint64_t frames;          /* emulated frames counted */
    uint64_t pace_next;       /* pc_frontend_pace: when the next frame is due, 0: now */
    /* F5 */
    int takes_snapshots;      /* the console takes them itself: pc_frontend_snapshot_asked */
    int snapshot_asked;
    unsigned snapshot_left;   /* pictures still to write after one */
    char snapshot_prefix[1024];
    /* pc_frontend_buttons recorded or replayed (M0BOY_RECORD, M0BOY_REPLAY) */
    PcTape tape;
    uint64_t tape_frame;      /* 1 + the frame `taped` is for, 0: none */
    uint16_t taped;
    uint16_t taped_players[4];
} PcFrontend;

/* The window of every program, alone: a console with its own renderer draws into it; pc_frontend_open makes it
 * and an SDL renderer or the common Vulkan backend.  SDL_Init need not precede.  0: no window. */
int pc_frontend_window(PcFrontend *pc, const char *title, int width, int height, Uint32 flags);
/* Gives the window back (a renderer that would not work), the pads stay. */
void pc_frontend_drop_window(PcFrontend *pc);
/* The PC_WINDOW_* bits, once. */
unsigned pc_frontend_events(PcFrontend *pc);
/* A console with its own renderer: after each picture it shows, waits here while the player pauses (P). */
void pc_frontend_hold(PcFrontend *pc);
/* The pad in the console's layout: keyboard and gamepad (or joystick). */
uint32_t pc_frontend_layout(const PcFrontend *pc, const PcButton *layout, unsigned count);
/* Sound: a 16-bit stereo device playing, 0: none.  A tenth of a second stays queued at most. */
SDL_AudioDeviceID pc_audio_open(unsigned rate);
void pc_audio_queue(SDL_AudioDeviceID device, const int16_t *samples, unsigned count, unsigned rate);
/* Records and replays. alias_*: a console's older variable names, or NULL.  0: the file to replay cannot be read. */
int pc_tape_open(PcTape *tape, const char *alias_replay, const char *alias_record);
/* 1: record holds the next one; 0: nothing to replay (any more). */
int pc_tape_replay(PcTape *tape, void *record, size_t size);
void pc_tape_record(PcTape *tape, const void *record, size_t size);
void pc_tape_close(PcTape *tape);
/* Snapshots (F5): the state and the next PC_SNAPSHOT_FRAMES pictures in M0BOY_SNAPSHOT=DIR.  A console with save
 * states gets them from pc_frontend_states; one without calls these.  asked: 1 once. */
int pc_frontend_snapshot_asked(PcFrontend *pc);
/* Writes DIR/snapFRAME.state (none if state is NULL) and arms the pictures; DIR is "." when not said.  Returns
 * DIR/snapFRAME, what the picture names begin with. */
const char *pc_frontend_snapshot_start(PcFrontend *pc, uint64_t frame, const void *state, size_t size);
void pc_write_ppm(const char *path, const void *pixels, PcPixelFormat format,
                  unsigned width, unsigned height, unsigned stride);
/* What F12 asked, from a console with its own renderer: its picture, when shot_wanted. */
void pc_frontend_screenshot(PcFrontend *pc, const void *pixels, PcPixelFormat format,
                            unsigned width, unsigned height, unsigned stride);

/* SDL_Init must precede open. F10: PcDisplay, whole pixels at first. F8: none (default), pixel, DMG, LCD RGB,
 * scanlines, grid. F11: fullscreen. The picture is never filtered by the
 * window (nearest neighbour). */
int pc_frontend_open(PcFrontend *pc, const char *title, unsigned width, unsigned height);
void pc_frontend_poll(PcFrontend *pc, int escape_quits);
uint16_t pc_frontend_buttons(PcFrontend *pc); /* PC_UP ...; recorded and replayed (PcTape) */
/* The same for four players in one tape record: a program calls this one every
 * frame instead of pc_frontend_buttons.  Player 1 has the keyboard and the first
 * controller, players 2 to 4 the next controllers. */
void pc_frontend_players(PcFrontend *pc, uint16_t out[4]);
/* stride is in pixels. */
int pc_frontend_present_as(PcFrontend *pc, const void *pixels, PcPixelFormat format,
                           unsigned width, unsigned height, unsigned stride);
int pc_frontend_present(PcFrontend *pc, const uint32_t *pixels,
                        unsigned width, unsigned height, unsigned stride); /* ARGB8888 */
/* The same picture as ARGB8888, for a screenshot or a pipe. */
void pc_widen(uint32_t *dst, const void *pixels, PcPixelFormat format,
              unsigned width, unsigned height, unsigned stride);
/* The pending PC_CMD_* bits, once. */
unsigned pc_frontend_take_commands(PcFrontend *pc);
/* State files.  A machine streams itself through io: the same blocks in the
 * same order to save (load 0) and to load. */
typedef void (*PcBlockIo)(void *data, uint32_t bytes, void *ctx);
typedef void (*PcStateIo)(PcBlockIo io, void *ctx, int load);
/* A 16-byte header naming the machine, then its blocks.  A file that is not
 * a whole state of that machine leaves it untouched.  1: done. */
int pc_state_save(const char *path, const char *id, PcStateIo state_io);
int pc_state_load(const char *path, const char *id, PcStateIo state_io);
/* Between two frames: what F5 and F7 asked, in <base>.state (slot 0) or
 * <base>.stateN. */
void pc_frontend_states(PcFrontend *pc, const char *base, const char *id, PcStateIo state_io);
/* One emulated frame went by (present counts its own; call this for the
 * frames a caller emulates without showing).  Refreshes the title about once
 * a second. */
void pc_frontend_count(PcFrontend *pc);
/* The wait for the next frame's time: left out of the speed in the title. */
void pc_frontend_sleep(PcFrontend *pc, uint32_t ms);
/* After a picture, for a machine paced by the window: waits for the next frame's time at nominal_hz.  No wait
 * while Tab is held; a machine late by several frames starts over from now. */
void pc_frontend_pace(PcFrontend *pc);
void pc_frontend_close(PcFrontend *pc);

#ifdef M0BOY_PC_VULKAN
/* pc_vulkan.c: 1 with pc->vk and pc->window ready; 0 leaves the frontend as it was, for SDL's renderer. */
int pc_vulkan_open(PcFrontend *pc, const char *title, int width, int height);
/* Shows the picture the backend holds, width x height, placed and filtered as the front end is set. */
struct M0VCapture;
int pc_vulkan_frame(PcFrontend *pc, unsigned width, unsigned height, struct M0VCapture *capture);
void pc_vulkan_show(PcFrontend *pc, unsigned width, unsigned height);
void pc_vulkan_close(PcFrontend *pc);
/* A frame drawn by the console's compositor (m0_vk_compositor) instead of pc_frontend_present: draws the capture
 * and shows it.  0: the GPU would not; the capture is invalidated. */
struct M0VCapture;
int pc_frontend_present_gpu(PcFrontend *pc, struct M0VCapture *capture, unsigned width, unsigned height);
#endif

/* The MSX key of a PC key (scancode and keycode of its SDL event): 1, with its place in the matrix. */
int pc_msx_key(SDL_Scancode code, SDL_Keycode sym, unsigned *row, unsigned *bit);

#endif
