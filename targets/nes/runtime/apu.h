/* The APU's five voices: two pulses (sweep, envelope, length), the triangle
 * (linear counter), the noise (a 15-bit LFSR) and the DMC, whose bytes the
 * machine fetches for it (nes_apu_dmc_*).
 * Sound renders a frame at a time, nes_apu_render clocking every channel per
 * sample.  What the CPU can observe -- the length counters behind $4015, the
 * DMC and the two IRQs -- runs apart, on CPU time (nes_apu_line, a line at a
 * time), so it advances whether or not sound is rendered; the DMC's level is
 * noted each line for the render. */
#ifndef NES_APU_H
#define NES_APU_H

#ifdef __cplusplus
extern "C" {
#endif

#include <stdint.h>

typedef struct {
    uint16_t timer[4];    /* the loaded period (noise: in CPU cycles too) */
    uint16_t counter[4];  /* the running period countdown, in CPU cycles */
    uint8_t length[4];    /* the length counters */
    uint8_t seq[4];       /* duty position (pulses), step (triangle) */
    uint8_t enable;
    uint8_t duty[2];
    uint8_t envelope[2], envelope_vol[2]; /* the pulses' decay */
    uint8_t envelope_const[2], envelope_halt[2];
    uint8_t envelope3_const, envelope3_vol, envelope3, envelope3_halt;
    uint8_t sweep_on[2], sweep_period[2], sweep_negate[2], sweep_shift[2], sweep_reload[2];
    uint8_t sweep_div[2];
    uint8_t triangle_halt, triangle_reload, triangle_linear;
    uint8_t triangle_value;  /* $4008's reload value */
    uint8_t noise_short;     /* $400E bit 7: the 93-step sequence */
    uint8_t env_start;       /* bit v: voice v's envelope restarts */
    uint8_t env_count[4];    /* the envelopes' dividers (slot 2 unused) */
    uint16_t lfsr;
    uint32_t env_div, len_div, sample_frac;
    uint8_t pal; /* 2A07 clock and tables (nes_set_pal) */
    /* the CPU-time side */
    uint8_t cpu_length[4];   /* the length counters as $4015 reports them */
    uint8_t frame_mode;      /* $4017: bit 7 five steps, bit 6 no IRQ */
    uint8_t frame_irq;
    uint16_t seq_pos;        /* CPU cycles into the frame sequence */
    /* the DMC: $4010, the 7-bit level, $4012/$4013, the memory reader and
     * the output unit */
    uint8_t dmc_ctrl, dmc_level, dmc_start, dmc_length;
    uint8_t dmc_irq, dmc_full, dmc_buffer, dmc_shift, dmc_bits, dmc_silent;
    uint16_t dmc_at, dmc_left;
    int16_t dmc_timer;       /* CPU cycles to the next output bit */
} nes_apu_t;

void nes_apu_reset(nes_apu_t *apu);
void nes_apu_write(nes_apu_t *apu, unsigned reg, uint8_t value); /* $4000-$4017 */
uint8_t nes_apu_read(nes_apu_t *apu);                            /* $4015 */
void nes_apu_line(nes_apu_t *apu, unsigned cycles);              /* CPU time passing (under 14000) */
/* the memory reader: while dmc_wants, the machine reads the byte at
 * dmc_address and hands it over */
static inline int nes_apu_dmc_wants(const nes_apu_t *apu) { return !apu->dmc_full && apu->dmc_left; }
static inline uint16_t nes_apu_dmc_address(const nes_apu_t *apu) { return apu->dmc_at; }
void nes_apu_dmc_fill(nes_apu_t *apu, uint8_t byte);
void nes_apu_render(nes_apu_t *apu, uint8_t *dst, unsigned n, unsigned rate);

#endif


#ifdef __cplusplus
}
#endif