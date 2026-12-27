#ifndef M0BOY_DOS_HASH_H
#define M0BOY_DOS_HASH_H

#include "dos_services.h"
#include "dos_x86.h"

#include <stddef.h>
#include <stdint.h>

/* Deterministic fingerprints shared by the DOS harness and generated
 * projects.  They are observations of the tool's state, not hardware
 * measurements. */
static inline uint32_t dos_hash32(uint32_t h, const void *data, size_t bytes)
{
    const uint8_t *p = (const uint8_t *)data;
    for (size_t i = 0; i < bytes; ++i)
        h = (h ^ p[i]) * 16777619u;
    return h;
}

static inline uint64_t dos_hash64(uint64_t h, const void *data, size_t bytes)
{
    const uint8_t *p = (const uint8_t *)data;
    for (size_t i = 0; i < bytes; ++i)
        h = (h ^ p[i]) * UINT64_C(1099511628211);
    return h;
}

static inline uint64_t dos_hash_u32_64(uint64_t h, uint32_t v)
{
    uint8_t b[4] = { (uint8_t)v, (uint8_t)(v >> 8), (uint8_t)(v >> 16), (uint8_t)(v >> 24) };
    return dos_hash64(h, b, sizeof b);
}

static inline uint32_t dos_hash_u32_32(uint32_t h, uint32_t v)
{
    uint8_t b[4] = { (uint8_t)v, (uint8_t)(v >> 8), (uint8_t)(v >> 16), (uint8_t)(v >> 24) };
    return dos_hash32(h, b, sizeof b);
}

/* The image the game presents: mode 13h pixels and DAC palette when active,
 * otherwise only the DAC palette. */
static inline uint32_t dos_image_hash(const DosServices *services, const uint8_t *ram, size_t size)
{
    uint32_t h = 2166136261u;
    h = dos_hash32(h, services->dac, sizeof services->dac);
    h = dos_hash_u32_32(h, services->video_mode);
    if (services->video_mode == 0x13 && size >= 0xa0000u + 320u * 200u)
        h = dos_hash32(h, ram + 0xa0000u, 320u * 200u);
    return h;
}

/* The complete machine state: CPU, x87, segmentation and RAM. */
static inline uint64_t dos_state_hash(const DosX86 *cpu, const uint8_t *ram, size_t ram_size)
{
    uint64_t h = UINT64_C(14695981039346656037);
    h = dos_hash64(h, cpu->reg, sizeof cpu->reg);
    h = dos_hash_u32_64(h, cpu->eip);
    h = dos_hash_u32_64(h, cpu->eflags);
    h = dos_hash_u32_64(h, cpu->cr0);
    h = dos_hash_u32_64(h, cpu->gdtr_base);
    h = dos_hash_u32_64(h, cpu->ldtr_base);
    h = dos_hash_u32_64(h, cpu->idtr_base);
    h = dos_hash_u32_64(h, cpu->gdtr_limit);
    h = dos_hash_u32_64(h, cpu->ldtr_limit);
    h = dos_hash_u32_64(h, cpu->idtr_limit);
    for (unsigned i = 0; i < 6; ++i) {
        h = dos_hash_u32_64(h, cpu->seg[i].selector);
        h = dos_hash_u32_64(h, cpu->seg[i].base);
        h = dos_hash_u32_64(h, cpu->seg[i].limit);
        h = dos_hash_u32_64(h, cpu->seg[i].default32 ? 1u : 0u);
    }
    h = dos_hash_u32_64(h, cpu->x87_control);
    h = dos_hash_u32_64(h, cpu->x87_status);
    h = dos_hash_u32_64(h, cpu->x87_tags);
    h = dos_hash_u32_64(h, cpu->ticks);
    h = dos_hash_u32_64(h, cpu->repeated ? 1u : 0u);
    h = dos_hash_u32_64(h, cpu->halted ? 1u : 0u);
    h = dos_hash64(h, cpu->x87_registers, sizeof cpu->x87_registers);
    h = dos_hash64(h, ram, ram_size);
    return h;
}

#endif
