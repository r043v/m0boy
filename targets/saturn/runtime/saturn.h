#ifndef M0_SATURN_H
#define M0_SATURN_H

#include <stddef.h>
#include <stdint.h>

#define SATURN_WRAM_L 0x00200000u
#define SATURN_WRAM_H 0x06000000u
#define SATURN_WRAM_SIZE 0x100000u
#define SATURN_VDP1 0x05c00000u
#define SATURN_VDP2 0x05e00000u
#define SATURN_SMPC 0x00100000u
#define SATURN_SCU 0x05fe0000u
#define SATURN_VDP2_REGS 0x05f80000u
#define SATURN_BIOS_STUB 0x00000000u        /* BIOS stand-in: `rts; nop` answering a call to an unset BIOS pointer */
#define SATURN_BIOS_STUB_SIZE 4u
#define SATURN_IP 0x06002000u
#define SATURN_IP_ENTRY 0x06002e00u

typedef enum {
    SATURN_FETCH,
    SATURN_READ,
    SATURN_WRITE
} SaturnAccess;

typedef enum {
    SATURN_RUNNING,
    SATURN_SLEEP,
    SATURN_ILLEGAL,
    SATURN_SLOT_ILLEGAL,
    SATURN_BAD_FETCH,
    SATURN_ADDRESS_ERROR
} SaturnStop;

typedef struct {
    uint32_t r[16], pc, pr, sr, gbr, vbr, mach, macl;
    SaturnStop stop;
    uint32_t fault_pc;
    uint16_t fault_opcode;
} SaturnCpu;

typedef struct {
    SaturnCpu cpu;
    uint64_t memory_hash, frame;
    uint32_t video_phase;
    uint16_t irq_pending;
    uint8_t irq_hold;
    uint32_t dma_unsupported;
    uint8_t wram[2 * SATURN_WRAM_SIZE];
    uint8_t sound[0x80000], scsp[0x1000];
    uint8_t vdp1[0x80000], framebuffer[0x40000], vdp1_regs[0x20];
    uint8_t vdp2[0x80000], cram[0x1000], vdp2_regs[0x200];
    uint8_t smpc[0x80], scu[0x100], cd[0x40];
    uint8_t backup[0x10000], onchip[0x200];
    uint8_t bios[0x40];   // BIOS stand-in: the `rts; nop` stub the system vectors point at (no BIOS image is shipped)
} SaturnState;

typedef struct {
    SaturnState state;
    void (*observe)(void *user, SaturnAccess access, uint32_t addr, uint8_t value);
    void (*copy)(void *user, uint32_t src, uint32_t dst, unsigned width);
    void *user;
    const uint8_t *bios;   /* optional 512 KiB BIOS image (not part of the state: read-only, shared) */
    size_t bios_size;
} Saturn;

typedef enum {
    SATURN_SEQ, SATURN_BRANCH, SATURN_CONDITIONAL, SATURN_CALL,
    SATURN_INDIRECT, SATURN_RETURN, SATURN_TRAP, SATURN_HALT, SATURN_INVALID
} SaturnFlow;

typedef struct {
    SaturnFlow kind;
    uint8_t delay, reg, relative;
    int32_t displacement;
} SaturnInsn;

uint32_t saturn_physical(uint32_t addr);
void saturn_reset(Saturn *s, uint32_t pc, uint32_t sp);
int saturn_load(Saturn *s, uint32_t addr, const uint8_t *image, size_t size);
uint8_t saturn_peek(const Saturn *s, uint32_t addr);
void saturn_poke(Saturn *s, uint32_t addr, uint8_t value);
SaturnInsn saturn_decode(uint16_t op);
enum { SATURN_IRQ_COUNT = 13 };
int saturn_irq_ready(const Saturn *s);
int saturn_step(Saturn *s);
int saturn_step_branch(Saturn *s, int alternate);
const char *saturn_stop_name(SaturnStop stop);

#endif
