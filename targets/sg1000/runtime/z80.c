#include "z80_ops.h"
#include <stddef.h>
#include <string.h>

/* Flags of z80_szp by value (z80_ops.h): S, then Z at zero, X/Y copied,
 * PV for even parity.  One byte of flash per value buys the parity XOR
 * chain back on every flagged ALU operation. */
const uint8_t z80_szp_tab[256] = {
    0x44, 0x00, 0x00, 0x04, 0x00, 0x04, 0x04, 0x00,
    0x08, 0x0c, 0x0c, 0x08, 0x0c, 0x08, 0x08, 0x0c,
    0x00, 0x04, 0x04, 0x00, 0x04, 0x00, 0x00, 0x04,
    0x0c, 0x08, 0x08, 0x0c, 0x08, 0x0c, 0x0c, 0x08,
    0x20, 0x24, 0x24, 0x20, 0x24, 0x20, 0x20, 0x24,
    0x2c, 0x28, 0x28, 0x2c, 0x28, 0x2c, 0x2c, 0x28,
    0x24, 0x20, 0x20, 0x24, 0x20, 0x24, 0x24, 0x20,
    0x28, 0x2c, 0x2c, 0x28, 0x2c, 0x28, 0x28, 0x2c,
    0x00, 0x04, 0x04, 0x00, 0x04, 0x00, 0x00, 0x04,
    0x0c, 0x08, 0x08, 0x0c, 0x08, 0x0c, 0x0c, 0x08,
    0x04, 0x00, 0x00, 0x04, 0x00, 0x04, 0x04, 0x00,
    0x08, 0x0c, 0x0c, 0x08, 0x0c, 0x08, 0x08, 0x0c,
    0x24, 0x20, 0x20, 0x24, 0x20, 0x24, 0x24, 0x20,
    0x28, 0x2c, 0x2c, 0x28, 0x2c, 0x28, 0x28, 0x2c,
    0x20, 0x24, 0x24, 0x20, 0x24, 0x20, 0x20, 0x24,
    0x2c, 0x28, 0x28, 0x2c, 0x28, 0x2c, 0x2c, 0x28,
    0x80, 0x84, 0x84, 0x80, 0x84, 0x80, 0x80, 0x84,
    0x8c, 0x88, 0x88, 0x8c, 0x88, 0x8c, 0x8c, 0x88,
    0x84, 0x80, 0x80, 0x84, 0x80, 0x84, 0x84, 0x80,
    0x88, 0x8c, 0x8c, 0x88, 0x8c, 0x88, 0x88, 0x8c,
    0xa4, 0xa0, 0xa0, 0xa4, 0xa0, 0xa4, 0xa4, 0xa0,
    0xa8, 0xac, 0xac, 0xa8, 0xac, 0xa8, 0xa8, 0xac,
    0xa0, 0xa4, 0xa4, 0xa0, 0xa4, 0xa0, 0xa0, 0xa4,
    0xac, 0xa8, 0xa8, 0xac, 0xa8, 0xac, 0xac, 0xa8,
    0x84, 0x80, 0x80, 0x84, 0x80, 0x84, 0x84, 0x80,
    0x88, 0x8c, 0x8c, 0x88, 0x8c, 0x88, 0x88, 0x8c,
    0x80, 0x84, 0x84, 0x80, 0x84, 0x80, 0x80, 0x84,
    0x8c, 0x88, 0x88, 0x8c, 0x88, 0x8c, 0x8c, 0x88,
    0xa0, 0xa4, 0xa4, 0xa0, 0xa4, 0xa0, 0xa0, 0xa4,
    0xac, 0xa8, 0xa8, 0xac, 0xa8, 0xac, 0xac, 0xa8,
    0xa4, 0xa0, 0xa0, 0xa4, 0xa0, 0xa4, 0xa4, 0xa0,
    0xa8, 0xac, 0xac, 0xa8, 0xac, 0xa8, 0xa8, 0xac,
};
void z80_reset(z80_t *c) {
    memset(c,0,offsetof(z80_t,user));c->sp=0xffff;c->irq_vector=0xff;
}
int z80_decode(const z80_t *c,z80_decoded_t *d) {
    d->immediate=0;d->index=0;d->group=0;d->displacement=0;d->extra_cycles=0; /* no memset call */
    uint32_t pos=0,prefixes=0;
#define BYTE() c->read(c->user,(uint16_t)(c->pc+pos++))
    unsigned op=BYTE();
    while(op==0xdd||op==0xfd) {
        if(++prefixes>=65536)return 0;
        d->index=op==0xdd?1:2;op=BYTE();
    }
    d->refresh=(uint8_t)(prefixes+1);
    if(op==0xcb){d->group=1;
        if(d->index){d->displacement=BYTE();d->extra_cycles=4*(prefixes-1);}
        else {d->refresh++;}
        op=BYTE();
    } else if(op==0xed){d->group=2;d->index=0;d->extra_cycles=4*prefixes;d->refresh++;op=BYTE();
    } else d->extra_cycles=4*prefixes;
    d->opcode=(uint8_t)op;
    unsigned x=op>>6,y=(op>>3)&7,z=op&7,p=y>>1,q=y&1,n=0;
    if(d->group==2) {if(x==1&&z==3)n=2;}
    else if(d->group==0) {
        unsigned memory=(x==0&&(z==4||z==5||z==6)&&y==6)||
            (x==1&&op!=0x76&&(y==6||z==6))||(x==2&&z==6);
        if(d->index&&memory)d->displacement=BYTE();
        if(x==0){if(z==0&&y>=2)n=1;else if(z==1&&!q)n=2;
            else if(z==2&&p>=2)n=2;else if(z==6)n=1;}
        else if(x==3){if(z==2||z==4||(z==3&&y==0)||(z==5&&q&&p==0))n=2;
            else if(z==6||(z==3&&(y==2||y==3)))n=1;}
    }
    if(n){d->immediate=BYTE();if(n==2){uint8_t hi=BYTE();d->immediate|=(uint16_t)hi<<8;}}
    if(pos>=65536)return 0;
    d->length=(uint16_t)pos;
#undef BYTE
    return 1;
}
void z80_finish(z80_t *c,unsigned cycles) {c->cycles+=cycles;if(c->ei_delay)c->ei_delay--;}
/* IM 0: the interrupting device supplies the opcode on the data bus.  A
 * prefixed/multi-byte opcode fetches its operands at PC (the opaque M1 does
 * not advance PC); the extra two T-states of the acknowledge cycle are
 * added to the instruction's own timing. */
typedef struct { z80_t *cpu; uint8_t opcode; unsigned reads; } Z80Im0Bus;
static uint8_t im0_read(void *u, uint16_t a) {
    Z80Im0Bus *b = (Z80Im0Bus *)u;
    if (b->reads++ == 0) return b->opcode;
    return b->cpu->read(b->cpu->user, a);
}
static void im0_write(void *u, uint16_t a, uint8_t v) {
    Z80Im0Bus *b = (Z80Im0Bus *)u;
    b->cpu->write(b->cpu->user, a, v);
}
static uint8_t im0_in(void *u, uint16_t a) {
    Z80Im0Bus *b = (Z80Im0Bus *)u;
    return b->cpu->in(b->cpu->user, a);
}
static void im0_out(void *u, uint16_t a, uint8_t v) {
    Z80Im0Bus *b = (Z80Im0Bus *)u;
    b->cpu->out(b->cpu->user, a, v);
}
unsigned z80_im0(z80_t *c, uint8_t opcode) {
    Z80Im0Bus bus = { c, opcode, 0 };
    z80_t tmp = *c;
    tmp.user = &bus; tmp.read = im0_read; tmp.write = im0_write; tmp.in = im0_in; tmp.out = im0_out;
    tmp.pc = (uint16_t)(c->pc - 1);
    z80_decoded_t d;
    if (!z80_decode(&tmp, &d)) { c->fault = 1; return 0; }
    const unsigned cycles = z80_execute(&tmp, &d);
    const uint8_t old_r = c->r;
    void *user = c->user;
    z80_read_fn rd = c->read, in = c->in;
    z80_write_fn wr = c->write, out = c->out;
    *c = tmp;
    c->user = user; c->read = rd; c->write = wr; c->in = in; c->out = out;
    c->r = old_r; /* z80_service / irq_enter count the M1 refresh once */
    return cycles + 2;
}
unsigned z80_service(z80_t *c) {
    unsigned cycles=0;
    if(c->nmi){c->nmi=0;c->li=0;c->halted=0;c->iff2=c->iff1;c->iff1=0;z80_push(c,c->pc);c->pc=0x66;c->wz=0x66;cycles=11;}
    else if(c->irq&&c->iff1&&!c->ei_delay){c->halted=0;c->iff1=c->iff2=0;
        if(c->li)c->f&=~Z80_PV;
        c->li=0;
        if(c->im==0){cycles=z80_im0(c,c->irq_vector);if(c->fault)return 0;}
        else{z80_push(c,c->pc);
            c->pc=c->im==2?z80_word(c,(uint16_t)((c->i<<8)|c->irq_vector)):0x38;
            c->wz=c->pc;
            cycles=c->im==2?19:13;}
    } else if(c->halted){cycles=4;c->q=0;c->li=0;}
    if(cycles){c->r=(c->r&128)|((c->r+1)&127);z80_finish(c,cycles);}
    return cycles;
}
unsigned z80_step(z80_t *c) {
    unsigned cycles=z80_service(c);
    if(cycles||c->fault)return cycles;
    z80_decoded_t d;if(!z80_decode(c,&d)){c->fault=1;return 0;}
    cycles=z80_execute(c,&d);z80_finish(c,cycles);return cycles;
}
/* Generic instance for tools (callbacks): the recompiler measures cycles and
 * flow of each instruction with it. */
unsigned z80_execute_decoded(z80_t *c, const z80_decoded_t *d) { return z80_execute(c, d); }
