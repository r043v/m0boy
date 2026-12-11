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
void pc_frontend_close(PcFrontend *pc);

#endif
