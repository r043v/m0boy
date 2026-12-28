#ifndef M0BOY_M0_WINDOW_H
#define M0BOY_M0_WINDOW_H
/* The window of both M0+ boards, on the front end every m0boy program opens
 * (pc_frontend.c): pads and keys, input record and replay, snapshots, sound,
 * pacing.  Buttons, one bit each: down, left, right, up, A, B, then two more
 * (menu and home on the META, C and D on the Pokitto). */
#include "pc_frontend.h"
#include <stdint.h>

/* arrows, J = A, K = B, U, I; on a pad the A and B buttons, start and back */
static const PcButton m0_keys[] = {
    {SDL_SCANCODE_DOWN, SDL_CONTROLLER_BUTTON_DPAD_DOWN, 1}, {SDL_SCANCODE_LEFT, SDL_CONTROLLER_BUTTON_DPAD_LEFT, 2},
    {SDL_SCANCODE_RIGHT, SDL_CONTROLLER_BUTTON_DPAD_RIGHT, 4}, {SDL_SCANCODE_UP, SDL_CONTROLLER_BUTTON_DPAD_UP, 8},
    {SDL_SCANCODE_J, SDL_CONTROLLER_BUTTON_B, 16}, {SDL_SCANCODE_K, SDL_CONTROLLER_BUTTON_A, 32},
    {SDL_SCANCODE_U, SDL_CONTROLLER_BUTTON_START, 64}, {SDL_SCANCODE_I, SDL_CONTROLLER_BUTTON_BACK, 128}
};

typedef struct {
    PcFrontend pc;
    SDL_AudioDeviceID audio;
    unsigned rate;
} M0Window;

/* 0: no window. */
static int m0_window_open(M0Window *w, const char *title, int width, int height, double hz, unsigned rate) {
    if (!pc_frontend_open(&w->pc, title, width, height)) return 0;
    w->pc.nominal_hz = hz;
    w->rate = rate;
    w->audio = pc_audio_open(rate);
    return 1;
}
/* The pad for this frame: `held` is what a script already presses.  -1: quit. */
static int m0_window_input(M0Window *w, uint8_t held, uint64_t frame) {
    pc_frontend_poll(&w->pc, 1);
    if (w->pc.quit) return -1;
    if (pc_frontend_snapshot_asked(&w->pc)) pc_frontend_snapshot_start(&w->pc, frame, NULL, 0);
    uint16_t taped = held;
    if (!pc_tape_replay(&w->pc.tape, &taped, sizeof taped))
        taped = (uint16_t)(held | pc_frontend_layout(&w->pc, m0_keys, sizeof m0_keys / sizeof *m0_keys));
    pc_tape_record(&w->pc.tape, &taped, sizeof taped);
    return (uint8_t)taped;
}
/* A frame's picture (RGB565) and samples (unsigned 8 bits, at most 2048). */
static void m0_window_show(M0Window *w, const uint16_t *pixels, int width, int height,
                           const uint8_t *samples, unsigned n) {
    static int16_t stereo[4096];
    for (unsigned i = 0; i < n && i < 2048; ++i)
        stereo[2 * i] = stereo[2 * i + 1] = (int16_t)((samples[i] - 128) * 256);
    pc_audio_queue(w->audio, stereo, 2 * (n < 2048 ? n : 2048), w->rate);
    pc_frontend_present_as(&w->pc, pixels, PC_PIX_RGB565, width, height, width);
    pc_frontend_pace(&w->pc);
}
static void m0_window_close(M0Window *w) {
    if (w->audio) SDL_CloseAudioDevice(w->audio);
    pc_frontend_close(&w->pc);
    SDL_Quit();
}
#endif
