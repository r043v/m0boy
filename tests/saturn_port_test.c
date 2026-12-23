/* The port's generated code against its interpreter: each routine of saturn_port_rows.py from the same random state. */
#include "saturn_port.h"
#include <stdio.h>
#include <stdlib.h>
static uint32_t seed = 12345;
static uint32_t rnd(void) { seed ^= seed << 13; seed ^= seed >> 17; return seed ^= seed << 5; }
int main(void)
{
    static uint8_t image[0x40000], rom[0x80000];
    Saturn *a = calloc(1, sizeof *a), *b = calloc(1, sizeof *b);
    if (!a || !b) return 2;
    a->bios = b->bios = rom; a->bios_size = b->bios_size = sizeof rom;
    unsigned failures = 0, cases = 0, translated = 0;
    for (uint32_t i = 0; i < port_entry_count; i++) {
        const PortEntry *e = &port_entries[i];
        if (e->pc & 31u) continue;
        const PortRegion *r = &port_regions[e->region];
        uint8_t code[8] = {0};
        const uint8_t *bytes = port_bytes + r->bytes;
        for (uint32_t k = 0; k < r->ranges; bytes += port_ranges[r->range + k++].bytes)
            for (uint32_t b = 0; b < 8; b++) if (e->pc + b - port_ranges[r->range + k].pc < port_ranges[r->range + k].bytes) code[b] = bytes[e->pc + b - port_ranges[r->range + k].pc];
        unsigned forms = 0;
        while (forms < port_patch_count && port_patches[forms].pc != e->pc) forms++;
        const int patched = forms < port_patch_count;
        for (unsigned round = 0; round < 40; round++) {
            if (patched) {   /* each form of the profile in turn, and one it does not have */
                const unsigned at = forms + round % 4;
                const uint32_t form = at < port_patch_count && port_patches[at].pc == e->pc ? port_patches[at].op : 0x4629u;
                code[0] = (uint8_t)(form >> 8); code[1] = (uint8_t)form;
            }
            for (unsigned k = 0; k < sizeof image; k++) image[k] = (uint8_t)rnd();
            for (int side = 0; side < 2; side++) {
                Saturn *s = side ? b : a;
                memset(s->state.wram, 0, sizeof s->state.wram);
                memcpy(s->state.wram + SATURN_WRAM_SIZE + 0x40000, image, sizeof image);
                uint8_t *at = (e->pc >> 24 == 6 ? s->state.wram + SATURN_WRAM_SIZE : rom) + (e->pc & 0xfffffu);
                memcpy(at, code, 8);
                memcpy(at + 8, "\x12\x34\x87\x65\xfe\xdc\x43\x21", 8);
                saturn_select(s, 0);
                s->port.map[SATURN_WRAM_H >> 20] = (uintptr_t)s->state.wram + SATURN_WRAM_SIZE - SATURN_WRAM_H;
            }
            SaturnCpu *c = &a->sh->cpu;
            for (unsigned k = 0; k < 16; k++) {   /* addresses in the data, or small values, or anything */
                const unsigned kind = rnd() % 4;
                c->r[k] = kind < 3 ? 0x06050000u + (rnd() & 0x1fffcu) : rnd();
            }
            const unsigned op = code[0] << 8 | code[1];
            const int memory = saturn_op_uses_bus(op);
            if (memory) for (unsigned k = 0; k < 16; k++) c->r[k] = 0x06050000u + (rnd() & 0x1fffcu);
            if (memory && ((op >> 12) == 0 || (op >> 12) == 12)) c->r[0] = rnd() & 0xfcu;   /* @(R0,Rn) */
            if (!memory && rnd() % 3 == 0) c->r[(op >> 4) & 15] = c->r[(op >> 8) & 15];
            c->sr = rnd() & 0x303u; c->gbr = 0x06060000u; c->vbr = rnd(); c->mach = rnd(); c->macl = rnd(); c->pr = 0x06050000u; c->pc = e->pc;
            c->sr |= 0xf0;
            b->sh->cpu = *c;
            memset(image, 0, 0);
            saturn_port_test(a, 0); saturn_port_test(b, 1);
            cases++;
            translated += a->sh->cpu.pc != e->pc;
            const SaturnCpu *x = &a->sh->cpu, *y = &b->sh->cpu;
            if (memcmp(x->r, y->r, sizeof x->r) || x->pc != y->pc || x->pr != y->pr || x->sr != y->sr || x->gbr != y->gbr || x->vbr != y->vbr ||
                x->mach != y->mach || x->macl != y->macl || memcmp(a->state.wram, b->state.wram, sizeof a->state.wram) || a->port.left != b->port.left) {
                if (failures++ < 20) printf("op %04x pc %08x: pc %08x/%08x sr %x/%x mac %08x:%08x/%08x:%08x time %d/%d\n", op, e->pc, x->pc, y->pc, x->sr, y->sr, x->mach, x->macl, y->mach, y->macl, (int)a->port.left, (int)b->port.left);
            }
            if (round >= 4 && memory && !patched) break;
        }
    }
    printf("%u cases, %u failures\n", cases, failures);
    return failures || !cases || translated != cases;
}
