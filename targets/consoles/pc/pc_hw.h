/* PC backend (SDL2): the console's drivers behind the shared m0_* interfaces,
 * like espboy_hw.h for the ESPboy.  The firmware is a plain executable; the
 * SD card is the file sd.img in the working directory (pc_sd.c). */
#ifndef PC_HW_H
#define PC_HW_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Pressed buttons in m0_menu.h's M0_MB_* order: arrows, X = A, Z = B,
 * Return = MENU (start), Escape or Backspace = HOME (select, held: menu). */
uint8_t pc_buttons(void);
/* The second pad's M0_MB_* bits, as the last pc_buttons read them; the first call turns the reading on (records
 * and replays then hold four pads a frame). */
uint8_t pc_buttons_second(void);
/* The MSX keyboard matrix (11 rows, bit set: held), as the last pc_buttons read it; the first call gives the PC
 * keyboard to the console.  A record then holds the matrix after the pads. */
const uint8_t *pc_keyboard_matrix(void);
/* Buttons held on top of the keyboard's (a profile training, m0_train.h):
 * a=1 b=2 select=4 start=8 right=16 left=32 up=64 down=128. */
void pc_set_pad(uint8_t pad);
/* The save state asked from the keyboard since the last call (F5, F7), and
 * the slot F6 picked.  The same bits as pc_frontend.h's PC_CMD_*. */
#define PC_STATE_SAVE 1u
#define PC_STATE_LOAD 2u
unsigned pc_state_command(unsigned *slot);
/* The outcome, for whoever pressed the key. */
void pc_state_report(const char *message, unsigned slot);
/* The shared frontend's console helpers (meta_hw.h and pokitto_hw.h have
 * theirs): the PC's watch has no dog and its waits do sleep. */
uint32_t millis(void);
void delay(uint32_t ms);
void m0_watchdog_feed(void);
/* PC front end options: --video sdl|vulkan (default: SDL, or M0BOY_VIDEO),
 * plus --frames N / --ppm file as aliases of M0_FRAMES / M0_PPM. */
void pc_hw_args(int argc, char **argv);
/* Cartridge battery: the bytes are read from --save FILE (or M0_SAVE) and
 * written back when they change.  A played session defaults to program.srm;
 * a bounded or scripted run starts blank and writes nothing without a name. */
void pc_battery(void *data, size_t bytes, const char *program);

#ifdef M0BOY_PC_VULKAN
struct M0VCapture;
/* A console compositor: the runtime's line capture feeds it, and frame end
 * composites and shows it instead of the CPU frame_in_pixels. */
typedef struct {
    struct M0VCapture *capture;
    const uint32_t *spirv;
    size_t spirv_size;
    unsigned width, height;
    uint32_t memory_size, reg_words;
    void (*activate)(int on); /* 1: capture runtime hook; 0: software fallback */
} PcGpuConfig;
int pc_hw_gpu_start(const PcGpuConfig *config);
#endif

#ifdef __cplusplus
}
#endif

#endif
