#ifndef M0BOY_PC_FRONTEND_H
#define M0BOY_PC_FRONTEND_H

#include <SDL.h>
#include <stdint.h>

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
    int headless; /* SDL's dummy video driver: nothing is composed */
    int quit;
    unsigned commands;  /* PC_CMD_* not taken yet */
    unsigned slot;      /* 0 .. PC_SLOTS-1 */
    unsigned shots;     /* screenshots taken */
    int paused;         /* present does not return while set */
    int takes_commands; /* the caller has save states */
    int step;           /* pictures to let through although paused */
    int shot_wanted;
    int fast;           /* Tab held: the caller should not wait between frames */
    int escape_quits;   /* as the last poll was told */
} PcFrontend;

/* SDL_Init must precede open. F8: none (default), pixel, DMG, LCD RGB,
 * scanlines, grid. F11: fullscreen. The picture always scales by whole
 * pixels (nearest neighbour): the PC never resamples it. */
int pc_frontend_open(PcFrontend *pc, const char *title, unsigned width, unsigned height);
void pc_frontend_poll(PcFrontend *pc, int escape_quits);
uint16_t pc_frontend_buttons(const PcFrontend *pc);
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
void pc_frontend_close(PcFrontend *pc);

#endif
