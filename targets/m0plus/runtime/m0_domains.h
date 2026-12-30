#ifndef M0BOY_M0_DOMAINS_H
#define M0BOY_M0_DOMAINS_H
/* The state `desync` compares, named once for deepeel's machine and for the
 * capture of a recompiled program: CPU, interrupt controller and the board's
 * device spans that hold no host pointer. */
#include "lpc11u68.h"
#include "samd21.h"
#include <stddef.h>
#include <stdio.h>
#include <string.h>

enum { M0_DOMAINS_MAX = 8 };
typedef struct { const char *name; const void *data; size_t len; } M0Domain;

#define M0_SPAN(type, first, end) offsetof(type, first), offsetof(type, end) - offsetof(type, first)

/* `pk` for the Pokitto, else `meta`; returns the number of domains. */
static inline unsigned m0_board_domains(const M0Machine *m, const Lpc11u68 *pk, const Samd21 *meta,
                                        M0Domain out[M0_DOMAINS_MAX]) {
    unsigned n = 0;
    out[n++] = (M0Domain){"wram", m->ram, m->ram_size};
    out[n++] = (M0Domain){"cpu_regs", m->cpu.r, sizeof m->cpu.r};
    /* n z c v primask fault exception */
    out[n++] = (M0Domain){"cpu_flags", &m->cpu.n, offsetof(M0Cpu, exception) + 1 - offsetof(M0Cpu, n)};
    out[n++] = (M0Domain){"irq", &m->systick_ctrl,
                          offsetof(M0Machine, svcall_priority) + 1 - offsetof(M0Machine, systick_ctrl)};
    if (pk) {
        const struct { const char *name; size_t at, size; } spans[] = {
            {"sram1", offsetof(Lpc11u68, sram1), sizeof pk->sram1},
            {"usbsram", offsetof(Lpc11u68, usbsram), sizeof pk->usbsram},
            {"devices", M0_SPAN(Lpc11u68, syscon, flash_rw)},
            {"eeprom", offsetof(Lpc11u68, eeprom), sizeof pk->eeprom},
        };
        for (unsigned i = 0; i < sizeof spans / sizeof *spans; ++i)
            out[n++] = (M0Domain){spans[i].name, (const uint8_t *)pk + spans[i].at, spans[i].size};
    } else {
        const struct { const char *name; size_t at, size; } spans[] = {
            {"devices", M0_SPAN(Samd21, next_event, pix)},
            {"nvm", M0_SPAN(Samd21, page_buffer, step_hook)},
        };
        for (unsigned i = 0; i < sizeof spans / sizeof *spans; ++i)
            out[n++] = (M0Domain){spans[i].name, (const uint8_t *)meta + spans[i].at, spans[i].size};
    }
    return n;
}
static inline void m0_drp_u32(FILE *f, uint32_t v) {
    for (unsigned i = 0; i < 4; ++i) fputc((int)((v >> (8 * i)) & 255u), f);
}
/* One DRP1 frame of the domains, after the "DRP1" magic; frames count from 1
 * (`deepeel desync ingest` skips frame 0). */
static inline void m0_drp_frame(FILE *f, uint32_t frame, const M0Domain *d, unsigned n) {
    uint32_t size = 2;
    for (unsigned i = 0; i < n; ++i) size += 1u + (uint32_t)strlen(d[i].name) + 4u + (uint32_t)d[i].len;
    m0_drp_u32(f, frame); m0_drp_u32(f, size);
    fputc((int)n, f); fputc(0, f);
    for (unsigned i = 0; i < n; ++i) {
        fputc((int)strlen(d[i].name), f); fputs(d[i].name, f);
        m0_drp_u32(f, (uint32_t)d[i].len); fwrite(d[i].data, 1, d[i].len, f);
    }
}
#endif
