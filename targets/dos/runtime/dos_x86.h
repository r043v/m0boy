#ifndef M0BOY_DOS_X86_H
#define M0BOY_DOS_X86_H

#include <stdbool.h>
#include <stdint.h>

enum { X86_EAX, X86_ECX, X86_EDX, X86_EBX, X86_ESP, X86_EBP, X86_ESI, X86_EDI };
enum { X86_ES, X86_CS, X86_SS, X86_DS, X86_FS, X86_GS };

typedef struct {
    uint16_t selector;
    uint32_t base, limit;
    bool default32;
} DosX86Segment;

typedef struct {
    uint32_t reg[8], eip, eflags, cr0, gdtr_base, ldtr_base, idtr_base;
    uint16_t gdtr_limit, ldtr_limit, idtr_limit;
    DosX86Segment seg[6];
    uint16_t x87_control, x87_status, x87_tags;
    uint32_t ticks;
    bool repeated, halted;
    /* Last: an instruction works on a copy of everything before this member and
     * takes the 80 register bytes along only when it is an x87 one. */
    uint8_t x87_registers[8][10];
} DosX86;

typedef uint8_t (*DosX86Read)(void *context, uint32_t linear);

typedef struct DosX86Bus DosX86Bus;

struct DosX86Bus {
    DosX86Read read, fetch;
    void (*write)(void *context, uint32_t linear, uint8_t value);
    bool (*interrupt)(const DosX86Bus *bus, DosX86 *cpu, uint8_t vector);
    bool (*port)(const DosX86Bus *bus, const DosX86 *cpu, uint16_t port, unsigned width, bool output, uint32_t *value);
    void (*clock)(const DosX86Bus *bus, const DosX86 *cpu);
    void (*audio)(void *context, const int16_t *stereo, unsigned frames);
    const char *program_path;
    void *context, *device;
    /* Optional plain RAM: linear addresses below direct_size are read, fetched
     * and written in place, without the callbacks.  Leave NULL when anything
     * observes accesses. */
    uint8_t *direct;
    uint32_t direct_size;
};

typedef enum {
    DOS_X86_OK,
    DOS_X86_HALTED,
    DOS_X86_UNSUPPORTED,
    DOS_X86_SEGMENT_FAULT,
    DOS_X86_DIVIDE_ERROR
} DosX86Result;

// Start at a DOS loader's real-mode entry point.
void dos_x86_init(DosX86 *cpu, uint16_t cs, uint16_t ip, uint16_t ss,
                  uint16_t sp, uint16_t psp);

// Start a flat 32-bit DOS extender guest after loading its LE objects.
void dos_x86_init_flat(DosX86 *cpu, uint32_t entry, uint32_t stack);

// Unsupported opcodes and segment errors leave CPU state at the faulting instruction.
DosX86Result dos_x86_load_segment(DosX86 *cpu, const DosX86Bus *bus, unsigned reg, uint16_t selector);
DosX86Result dos_x86_irq(DosX86 *cpu, const DosX86Bus *bus, uint16_t selector, uint32_t offset);
DosX86Result dos_x86_execute(DosX86 *cpu, const DosX86Bus *bus, unsigned *length);
DosX86Result dos_x86_step(DosX86 *cpu, DosX86Read read, void *context);

#endif
