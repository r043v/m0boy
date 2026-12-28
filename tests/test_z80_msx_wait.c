/* MSX inserts one wait state in every M1 cycle (MSX Technical Data Book:
 * "1 WAIT in M1 CYCLE"): one extra T-state, two for CB/ED/DD/FD-prefixed
 * instructions.  Runs the shared reference and fast paths built with
 * SG_MSX=1 and checks the documented examples and prefixed forms. */
#define SG_MSX 1
#include "z80.h"
#include <stdio.h>
#include <string.h>

static uint8_t mem[65536];
static uint8_t rd(void *u, uint16_t a) { return ((uint8_t *)u)[a]; }
static void wr(void *u, uint16_t a, uint8_t v) { ((uint8_t *)u)[a] = v; }
static uint8_t io_in(void *u, uint16_t p) { (void)u; (void)p; return 0xff; }
static void io_out(void *u, uint16_t p, uint8_t v) { (void)u; (void)p; (void)v; }
static inline uint8_t fast_read(z80_t *c, uint16_t a) { (void)c; return mem[a]; }
static inline void fast_write(z80_t *c, uint16_t a, uint8_t v) { (void)c; mem[a] = v; }
#define Z80_NATIVE_READ fast_read
#define Z80_NATIVE_WRITE fast_write
#define Z80_FAST_FETCH(a) (mem[(uint16_t)(a)])
#include "z80_ops.h"
#include "z80_fast.h"

static int failures;
static void expect(const char *what, unsigned got, unsigned want) {
    if (got != want) { failures++; printf("%s: got %u, want %u\n", what, got, want); }
}
static unsigned ref_cycles(const uint8_t *code, size_t n) {
    memset(mem, 0, sizeof mem);
    memcpy(mem, code, n);
    z80_t c;
    memset(&c, 0, sizeof c);
    c.user = mem; c.read = rd; c.write = wr; c.in = io_in; c.out = io_out;
    c.sp = 0xf000; c.hl = 0x8000; c.ix = 0x8000;
    z80_decoded_t d;
    if (!z80_decode(&c, &d)) return 0;
    return z80_execute(&c, &d);
}
static unsigned fast_cycles(const uint8_t *code, size_t n) {
    memset(mem, 0, sizeof mem);
    memcpy(mem, code, n);
    z80_t c;
    memset(&c, 0, sizeof c);
    c.user = mem; c.read = rd; c.write = wr; c.in = io_in; c.out = io_out;
    c.sp = 0xf000; c.hl = 0x8000; c.ix = 0x8000;
    int jumped = 0;
    return (unsigned)z80_fast(&c, &jumped);
}
int main(void) {
    const uint8_t nop[] = {0x00};
    const uint8_t ld_n[] = {0x3e, 0x12};
    const uint8_t bit_a[] = {0xcb, 0x47};
    const uint8_t ld_ai[] = {0xed, 0x57};
    const uint8_t ld_ix[] = {0xdd, 0x21, 0x34, 0x12};
    const uint8_t bit_ix[] = {0xdd, 0xcb, 0x01, 0x46};
    const uint8_t srl_ix[] = {0xdd, 0xcb, 0x01, 0x3e};
    expect("XOR A (4+1)", ref_cycles((const uint8_t[]){0xaf}, 1), 5);
    expect("NOP (4+1)", ref_cycles(nop, 1), 5);
    expect("LD A,n (7+1)", ref_cycles(ld_n, 2), 8);
    expect("BIT 0,A (8+2)", ref_cycles(bit_a, 2), 10);
    expect("LD A,I (9+2)", ref_cycles(ld_ai, 2), 11);
    expect("LD IX,nn (14+2)", ref_cycles(ld_ix, 4), 16);
    expect("BIT 0,(IX+1) (20+2)", ref_cycles(bit_ix, 4), 22);
    expect("SRL (IX+1) (23+2)", ref_cycles(srl_ix, 4), 25);
    expect("fast LD r,r' (4+1)", fast_cycles((const uint8_t[]){0x78}, 1), 5);
    expect("fast BIT 0,A (8+2)", fast_cycles(bit_a, 2), 10);
    expect("fast LD IX,nn (14+2)", fast_cycles(ld_ix, 4), 16);
    expect("fast JR (12+1)", fast_cycles((const uint8_t[]){0x18, 0x02}, 2), 13);
    printf("z80 MSX M1 waits: %s\n", failures ? "FAIL" : "ok");
    return failures != 0;
}
