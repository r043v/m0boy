/* The DOS side of m0_train.h: the program played from power-on, again and again
 * with other random keys.  The explorer's DOS machine has no frames and keeps no
 * snapshot, so there is no state to start from.  Coverage goes down the pipe as
 * the host finds it. */
#include "dos_scout.h"
#include "m0_train.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int dos_scouting(void) { return m0_training(); }

/* m0_train.h buttons as set 1 scan codes: a space, b control, select Y, start
 * Enter, then the arrows. */
static const uint8_t scan_codes[8] = { 0x39, 0x1d, 0x15, 0x1c, 0x4d, 0x4b, 0x48, 0x50 };

static void screen(const DosScout *s) {
    static uint32_t pixels[320 * 200];
    const int graphics = s->services->video_mode == 0x13;
    for (unsigned i = 0; i < 320u * 200u; ++i) {
        uint32_t argb = 0xff000000u;
        if (graphics) {
            const uint8_t *c = s->services->dac[s->ram[0xa0000u + i]];
            for (unsigned k = 0; k < 3; ++k)
                argb |= (uint32_t)((c[k] << 2 | c[k] >> 4) & 0xff) << (16 - 8 * k);
        }
        pixels[i] = argb;
    }
    m0_train_screen(320, 200, pixels);
}

void dos_scout_run(const DosScout *s) {
    uint8_t *boot_ram = malloc(s->ram_size);
    uint32_t *boot_source = malloc((size_t)s->ram_size * sizeof *boot_source);
    if (!boot_ram || !boot_source) exit(2);
    memcpy(boot_ram, s->ram, s->ram_size);
    memcpy(boot_source, s->source, (size_t)s->ram_size * sizeof *boot_source);
    const DosX86 boot_cpu = *s->cpu;
    const DosServices boot_services = *s->services;
    unsigned held = 0;
    for (;;) {
        FILE *f = m0_train_frame();
        int reboot = 0;
        if (f) fclose(f); /* a listed state: none is kept for DOS */
        if (m0_train_over) {
            m0_train_over = 0;
            reboot = 1;
        }
        DosX86Result result = DOS_X86_OK;
        for (unsigned part = 0; part < 8 && !reboot; ++part) {
            /* one key change at a time: a handler takes a scan code per interrupt */
            const unsigned change = held ^ m0_train_pad;
            if (change) {
                unsigned bit = 0;
                while (!(change >> bit & 1)) ++bit;
                if (dos_services_key(s->bus, s->cpu, (uint8_t)(scan_codes[bit] | (held >> bit & 1 ? 0x80 : 0))))
                    held ^= 1u << bit;
            }
            for (uint64_t done = 0, ran = 0; done < DOS_FRAME_STEPS / 8 && result == DOS_X86_OK; done += ran) {
                ran = 0;
                result = s->advance(s->context, DOS_FRAME_STEPS / 8 - done, &ran);
            }
            if (result != DOS_X86_OK) break;
        }
        if (m0_train_draw()) screen(s);
        if (reboot || result != DOS_X86_OK) { /* a program that ends or stops: play it again */
            memcpy(s->ram, boot_ram, s->ram_size);
            memcpy(s->source, boot_source, (size_t)s->ram_size * sizeof *boot_source);
            *s->cpu = boot_cpu;
            *s->services = boot_services;
            held = 0;
        }
    }
}
