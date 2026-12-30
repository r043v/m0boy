#ifndef DOS_WINDOW_H
#define DOS_WINDOW_H

#include "dos_services.h"
#include "dos_x86.h"
#include "pc_frontend.h"
#include <SDL.h>
#include <stdbool.h>

typedef struct {
    uint8_t count, mouse_moved, mouse_buttons, reserved;
    uint16_t mouse_x, mouse_y;
    uint8_t codes[24];
} DosInput;

typedef struct {
    PcFrontend pc;
    DosInput input;
    uint8_t keyboard[64];
    unsigned keyboard_read, keyboard_write;
    uint32_t mouse_buttons;
    uint32_t picture[200][320];
} DosDisplay;

bool dos_window_open(DosDisplay *display);
void dos_window_close(DosDisplay *display);
/* The instructions to run before the window is served again. */
uint64_t dos_window_slice(const DosDisplay *display, const DosX86 *cpu, uint64_t slice);
/* Presents a frame on its boundary and delivers a waiting key; false to quit. */
bool dos_window_run(DosDisplay *display, DosServices *services, const DosX86Bus *bus, DosX86 *cpu,
                    const uint8_t *ram);

#endif
