#ifndef M0BOY_DOS_SERVICES_H
#define M0BOY_DOS_SERVICES_H

#include "dos_x86.h"
#include "dos_le.h"
#include "dos_mz.h"
#include "dos_stk.h"
#include "dos_memext.h"

enum { DOS_MEMORY_BLOCKS = 128, DOS_FILES = 16 };

typedef struct {
    uint32_t base, size;
} DosMemoryBlock;

typedef struct {
    char name[13];
    uint32_t size, offset;
} DosFile;

typedef struct {
    uint32_t heap_start, heap_end, conventional_start;
    DosMemoryBlock conventional[32];
    DosStk stk;
    uint32_t bios_fraction;
    bool stk_present;
    DosMemoryBlock heap[DOS_MEMORY_BLOCKS];
    uint32_t real_vector[256], interrupt_offset[256];
    uint16_t interrupt_selector[256];
    uint8_t video_mode, dac_read, dac_write, dac_read_component, dac_write_component;
    uint8_t dac[256][3];
    DosFile files[DOS_FILES];
    uint16_t mouse_x, mouse_y, mouse_buttons;
    uint16_t mouse_min_x, mouse_max_x, mouse_min_y, mouse_max_y;
    int16_t mouse_visibility;
    uint8_t keyboard_data, keyboard_control;
    bool keyboard_full, keyboard_irq;
    bool timer_pending, timer_irq; /* IRQ0: waiting for IF, then in service until its EOI */
    uint8_t pit_byte, pit_low;     /* channel 0 reload, written low byte first */
    uint16_t pit_reload;           /* 0 is 65536, the BIOS rate (18.2 Hz) */
    uint32_t timer_next;           /* ticks of the next IRQ0, 0 before the first */
    bool real_mode;          /* MZ/COM: IVT and paragraph services */
    uint16_t dta_segment, dta_offset;
    struct { uint16_t segment, paragraphs; } blocks[32]; /* real-mode arena, one MCB paragraph apart */
    DosMemext memext; /* EMS and XMS, real mode; the host starts it if its RAM has room for a pool */
} DosServices;

bool dos_services_start(DosServices *services, DosX86 *cpu, uint8_t *ram, uint32_t ram_size, const DosLeEntry *entry, const char *path);
/* after dos_mz_load: PSP, environment and the real-mode CPU */
void dos_services_start_real(DosServices *services, DosX86 *cpu, uint8_t *ram, const DosMzEntry *entry, const char *path);

enum {
    DOS_FRAME_STEPS = 262144,
    DOS_VGA_MILLIHZ = 70086,
    DOS_AUDIO_CHUNK_STEPS = DOS_FRAME_STEPS / 4
};

bool dos_services_key(const DosX86Bus *bus, DosX86 *cpu, uint8_t scan_code);
void dos_services_mouse(DosServices *services, uint16_t x, uint16_t y, uint16_t buttons);
void dos_services_clock(const DosX86Bus *bus, const DosX86 *cpu);
/* IRQ0 for a program that installed an INT 08h or INT 1Ch handler, in real or protected mode.  Hosts call it between slices and
 * never run past dos_services_timer_slice, so native and --interp take it at the same instruction. */
void dos_services_timer(const DosX86Bus *bus, DosX86 *cpu);
/* The default INT 08h and INT 1Ch handlers of a real-mode machine, and whether a program replaced one. */
void dos_services_timer_vectors(uint8_t *ram);
bool dos_services_timer_hooked(const uint8_t *ram);
uint64_t dos_services_timer_slice(const DosServices *services, const DosX86 *cpu, uint64_t slice);
bool dos_services_port(const DosX86Bus *bus, const DosX86 *cpu, uint16_t port, unsigned width, bool output, uint32_t *value);
bool dos_services_interrupt(const DosX86Bus *bus, DosX86 *cpu, uint8_t vector);

#endif
