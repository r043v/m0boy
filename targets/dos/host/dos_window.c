/* The DOS programs' side of the common PC window: keyboard, mouse, the mode 13h
 * picture and their recording.  dos_host and the generated hosts share it. */
#define SDL_MAIN_HANDLED
#include "dos_window.h"
#include <string.h>

/* One video frame of input: the unit M0BOY_RECORD and M0BOY_REPLAY keep. */
static void queue_key(DosDisplay *display, uint8_t code) {
    unsigned next = (display->keyboard_write + 1) % sizeof display->keyboard;
    if (next == display->keyboard_read) return;
    display->keyboard[display->keyboard_write] = code;
    display->keyboard_write = next;
}

static void input_code(DosDisplay *display, uint8_t code) {
    if (display->input.count < sizeof display->input.codes)
        display->input.codes[display->input.count++] = code;
}

static void display_key(DosDisplay *display, SDL_Scancode key, bool pressed) {
    static const uint8_t codes[SDL_NUM_SCANCODES] = {
        [SDL_SCANCODE_A] = 0x1e, [SDL_SCANCODE_B] = 0x30, [SDL_SCANCODE_C] = 0x2e,
        [SDL_SCANCODE_D] = 0x20, [SDL_SCANCODE_E] = 0x12, [SDL_SCANCODE_F] = 0x21,
        [SDL_SCANCODE_G] = 0x22, [SDL_SCANCODE_H] = 0x23, [SDL_SCANCODE_I] = 0x17,
        [SDL_SCANCODE_J] = 0x24, [SDL_SCANCODE_K] = 0x25, [SDL_SCANCODE_L] = 0x26,
        [SDL_SCANCODE_M] = 0x32, [SDL_SCANCODE_N] = 0x31, [SDL_SCANCODE_O] = 0x18,
        [SDL_SCANCODE_P] = 0x19, [SDL_SCANCODE_Q] = 0x10, [SDL_SCANCODE_R] = 0x13,
        [SDL_SCANCODE_S] = 0x1f, [SDL_SCANCODE_T] = 0x14, [SDL_SCANCODE_U] = 0x16,
        [SDL_SCANCODE_V] = 0x2f, [SDL_SCANCODE_W] = 0x11, [SDL_SCANCODE_X] = 0x2d,
        [SDL_SCANCODE_Y] = 0x15, [SDL_SCANCODE_Z] = 0x2c,
        [SDL_SCANCODE_1] = 0x02, [SDL_SCANCODE_2] = 0x03, [SDL_SCANCODE_3] = 0x04,
        [SDL_SCANCODE_4] = 0x05, [SDL_SCANCODE_5] = 0x06, [SDL_SCANCODE_6] = 0x07,
        [SDL_SCANCODE_7] = 0x08, [SDL_SCANCODE_8] = 0x09, [SDL_SCANCODE_9] = 0x0a,
        [SDL_SCANCODE_0] = 0x0b, [SDL_SCANCODE_ESCAPE] = 0x01, [SDL_SCANCODE_TAB] = 0x0f,
        [SDL_SCANCODE_SPACE] = 0x39, [SDL_SCANCODE_RETURN] = 0x1c, [SDL_SCANCODE_BACKSPACE] = 0x0e,
        [SDL_SCANCODE_LCTRL] = 0x1d, [SDL_SCANCODE_RCTRL] = 0x9d,
        [SDL_SCANCODE_LSHIFT] = 0x2a, [SDL_SCANCODE_RSHIFT] = 0x36,
        [SDL_SCANCODE_LALT] = 0x38, [SDL_SCANCODE_RALT] = 0xb8,
        [SDL_SCANCODE_UP] = 0xc8, [SDL_SCANCODE_DOWN] = 0xd0,
        [SDL_SCANCODE_LEFT] = 0xcb, [SDL_SCANCODE_RIGHT] = 0xcd,
        [SDL_SCANCODE_F1] = 0x3b, [SDL_SCANCODE_F2] = 0x3c, [SDL_SCANCODE_F3] = 0x3d,
        [SDL_SCANCODE_F4] = 0x3e, [SDL_SCANCODE_F5] = 0x3f, [SDL_SCANCODE_F6] = 0x40,
        [SDL_SCANCODE_F7] = 0x41, [SDL_SCANCODE_F8] = 0x42, [SDL_SCANCODE_F9] = 0x43,
        [SDL_SCANCODE_F10] = 0x44, [SDL_SCANCODE_F11] = 0x57, [SDL_SCANCODE_F12] = 0x58
    };
    if ((unsigned)key >= SDL_NUM_SCANCODES || !codes[key]) return;
    uint8_t code = codes[key];
    if (code & 0x80) input_code(display, 0xe0);
    input_code(display, (code & 0x7f) | (pressed ? 0 : 0x80));
}

/* The keyboard and the mouse are the program's; quit, the states (F5 F6 F7),
 * F8, F11, F12 and Pause stay the window's. */
static int display_event(void *context, const SDL_Event *event) {
    DosDisplay *display = context;
    if (event->type == SDL_KEYDOWN || event->type == SDL_KEYUP) {
        SDL_Scancode key = event->key.keysym.scancode;
        if ((key >= SDL_SCANCODE_F5 && key <= SDL_SCANCODE_F8) || key == SDL_SCANCODE_F11 || key == SDL_SCANCODE_F12 ||
            key == SDL_SCANCODE_PAUSE) return 0;
        if (!event->key.repeat) display_key(display, key, event->type == SDL_KEYDOWN);
        return 1;
    }
    if (event->type != SDL_MOUSEMOTION && event->type != SDL_MOUSEBUTTONDOWN &&
        event->type != SDL_MOUSEBUTTONUP) return 0;
    int x = event->type == SDL_MOUSEMOTION ? event->motion.x : event->button.x;
    int y = event->type == SDL_MOUSEMOTION ? event->motion.y : event->button.y;
    if (event->type == SDL_MOUSEMOTION) display->mouse_buttons = event->motion.state;
    else if (event->button.button >= 1 && event->button.button <= SDL_BUTTON_X2) {
        unsigned mask = SDL_BUTTON(event->button.button);
        if (event->type == SDL_MOUSEBUTTONDOWN) display->mouse_buttons |= mask;
        else display->mouse_buttons &= ~mask;
    }
    int width, height;
    SDL_GetWindowSize(display->pc.window, &width, &height);
    SDL_Rect place = pc_display_place(display->pc.display, width, height, 320, 200, 320.0 / 200.0);
    x = place.w > 0 ? (x - place.x) * 640 / place.w : 0;
    y = place.h > 0 ? (y - place.y) * 200 / place.h : 0;
    uint32_t buttons = display->mouse_buttons;
    display->input.mouse_moved = 1;
    display->input.mouse_x = x < 0 ? 0 : x > 639 ? 639 : x;
    display->input.mouse_y = y < 0 ? 0 : y > 199 ? 199 : y;
    display->input.mouse_buttons = (buttons & SDL_BUTTON_LMASK ? 1 : 0) |
        (buttons & SDL_BUTTON_RMASK ? 2 : 0) | (buttons & SDL_BUTTON_MMASK ? 4 : 0);
    return 1;
}

/* A state is the CPU, the DOS services, the RAM and the keys still queued. */
static struct {
    DosDisplay *display;
    DosServices *services;
    DosX86 *cpu;
    uint8_t *ram;
    uint32_t ram_size;
} machine;

static void state_io(PcBlockIo io, void *context, int load) {
    (void)load;
    io(machine.cpu, sizeof *machine.cpu, context);
    io(machine.services, sizeof *machine.services, context);
    io(machine.ram, machine.ram_size, context);
    io(machine.display->keyboard, sizeof machine.display->keyboard, context);
    io(&machine.display->keyboard_read, sizeof machine.display->keyboard_read, context);
    io(&machine.display->keyboard_write, sizeof machine.display->keyboard_write, context);
    io(&machine.display->mouse_buttons, sizeof machine.display->mouse_buttons, context);
}

bool dos_window_open(DosDisplay *display) {
    SDL_SetMainReady();
    if (SDL_Init(SDL_INIT_VIDEO) != 0 || !pc_frontend_open(&display->pc, "m0boy DOS", 320, 200)) return false;
    display->pc.nominal_hz = DOS_VGA_MILLIHZ / 1000.0;
    display->pc.event_sink = display_event;
    display->pc.event_context = display;
    display->pc.takes_commands = 1;
    return true;
}

void dos_window_close(DosDisplay *display) {
    pc_frontend_close(&display->pc);
    SDL_Quit();
}

static bool display_frame(DosDisplay *display, DosServices *services, const DosX86Bus *bus, DosX86 *cpu,
                          uint8_t *ram) {
    display->input = (DosInput){0};
    pc_frontend_poll(&display->pc, 0);
    if (display->pc.quit) return false;
    machine.display = display;
    machine.services = services;
    machine.cpu = cpu;
    machine.ram = ram;
    machine.ram_size = bus->direct_size;
    pc_frontend_states(&display->pc, bus->program_path ? bus->program_path : "dos", "DOS", state_io);
    DosInput taped;
    if (pc_tape_replay(&display->pc.tape, &taped, sizeof taped)) display->input = taped;
    else pc_tape_record(&display->pc.tape, &display->input, sizeof display->input);
    for (unsigned i = 0; i < display->input.count && i < sizeof display->input.codes; ++i)
        queue_key(display, display->input.codes[i]);
    if (display->input.mouse_moved)
        dos_services_mouse(services, display->input.mouse_x, display->input.mouse_y,
                           display->input.mouse_buttons);
    if (services->video_mode == 0x13) {
        uint32_t palette[256];
        for (unsigned i = 0; i < 256; ++i) {
            uint32_t color = 0xff000000;
            for (unsigned channel = 0; channel < 3; ++channel) {
                unsigned value = services->dac[i][channel];
                color |= ((value << 2) | (value >> 4)) << (16 - 8 * channel);
            }
            palette[i] = color;
        }
        for (unsigned y = 0; y < 200; ++y)
            for (unsigned x = 0; x < 320; ++x) display->picture[y][x] = palette[ram[0xa0000 + y * 320 + x]];
    } else memset(display->picture, 0, sizeof display->picture);
    if (!pc_frontend_present(&display->pc, &display->picture[0][0], 320, 200, 320)) return false;
    pc_frontend_pace(&display->pc);
    return true;
}
uint64_t dos_window_slice(const DosDisplay *display, const DosX86 *cpu, uint64_t slice) {
    const uint64_t left = DOS_FRAME_STEPS - (cpu->ticks & (DOS_FRAME_STEPS - 1));
    if (left < slice) slice = left;
    return display->keyboard_read != display->keyboard_write ? 1 : slice;
}

bool dos_window_run(DosDisplay *display, DosServices *services, const DosX86Bus *bus, DosX86 *cpu,
                    uint8_t *ram) {
    if ((cpu->ticks & (DOS_FRAME_STEPS - 1)) == 0 && !display_frame(display, services, bus, cpu, ram)) return false;
    if (display->keyboard_read != display->keyboard_write &&
        dos_services_key(bus, cpu, display->keyboard[display->keyboard_read]))
        display->keyboard_read = (display->keyboard_read + 1) % sizeof display->keyboard;
    return true;
}
