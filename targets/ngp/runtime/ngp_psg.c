/* The T6W28, the Neo Geo Pocket's PSG: three square channels with separate
 * left/right volumes plus a 15-bit LFSR noise channel, and the two direct
 * DACs the sound CPU drives for PCM.  Register writes follow the SN76489
 * latch/data scheme through the two ports (the left port carries the left
 * volumes and the tone periods, the right one the right volumes and the
 * noise).  The chip runs at 3.072 MHz, half the colour pocket's CPU clock;
 * a period is stored shifted four bits left, exactly as the reference
 * model keeps it. */
#ifndef M0_TL
#define M0_TL
#endif
#include "ngp.h"
#include <string.h>

static const uint8_t volumes[16] = { 64, 50, 39, 31, 24, 19, 15, 12, 9, 7, 5, 4, 3, 2, 1, 0 };
static const uint16_t noise_periods[3] = { 0x100, 0x200, 0x400 };

void ngp_psg_reset(void) {
    memset(machine.sq_period, 0, sizeof machine.sq_period);
    memset(machine.sq_phase, 0, sizeof machine.sq_phase);
    memset(machine.sq_volume_left, 0, sizeof machine.sq_volume_left);
    memset(machine.sq_volume_right, 0, sizeof machine.sq_volume_right);
    memset(machine.sq_acc, 0, sizeof machine.sq_acc);
    machine.noise_acc = 0;
    machine.psg_runtime = 0;
    machine.noise_period_select = 0;
    machine.noise_tap = 13;
    machine.noise_shifter = 0x40;
    machine.noise_phase = 0;
    machine.noise_period_extra = 0;
    machine.latch_left = machine.latch_right = 0;
    machine.dac_left = machine.dac_right = 0;
}

void ngp_psg_write_left(uint8_t v) {
    ngp_psg_sync();
    unsigned index;
    if (v & 0x80) machine.latch_left = v;
    index = (machine.latch_left >> 5) & 3;
    if (machine.latch_left & 0x10)
        machine.sq_volume_left[index] = volumes[v & 15];
    else if (index < 3) {
        if (v & 0x80) machine.sq_period[index] = (uint16_t)((machine.sq_period[index] & 0xFF00) | ((v << 4) & 0x00FF));
        else machine.sq_period[index] = (uint16_t)((machine.sq_period[index] & 0x00FF) | ((v << 8) & 0x3F00));
    }
}

void ngp_psg_write_right(uint8_t v) {
    ngp_psg_sync();
    unsigned index;
    if (v & 0x80) machine.latch_right = v;
    index = (machine.latch_right >> 5) & 3;
    if (machine.latch_right & 0x10)
        machine.sq_volume_right[index] = volumes[v & 15];
    else if (index == 2) {
        if (v & 0x80) machine.noise_period_extra = (uint16_t)((machine.noise_period_extra & 0xFF00) | ((v << 4) & 0x00FF));
        else machine.noise_period_extra = (uint16_t)((machine.noise_period_extra & 0x00FF) | ((v << 8) & 0x3F00));
    }
    else if (index == 3) {
        const unsigned select = v & 3;
        machine.noise_period_select = (uint8_t)(select < 3 ? select : 3);
        machine.noise_tap = (v & 0x04) ? 13 : 16;
        machine.noise_shifter = 0x40;
        machine.noise_phase = 0;
    }
}

uint8_t ngp_psg_read_left(void)  { return machine.latch_left; }
uint8_t ngp_psg_read_right(void) { return machine.latch_right; }

void ngp_dac_write_left(uint8_t v)  { ngp_psg_sync(); machine.dac_left = v; }
void ngp_dac_write_right(uint8_t v) { ngp_psg_sync(); machine.dac_right = v; }

/* the noise LFSR's next shift */
static uint16_t noise_feedback(uint16_t shifter, unsigned tap) {
    /* bit 14 <- bit 0 ^ bit (14 - tap); tap 16 (disabled) leaves only bit 0 */
    const unsigned a = (shifter >> 0) & 1;
    const unsigned b = tap < 15 ? (shifter >> (14 - tap)) & 1 : 0;
    return (uint16_t)(((a ^ b) << 14) | (shifter >> 1));
}

/* one chip tick: the squares toggle every stored period, the noise shifts
 * every period*2.  The phases live on the machine's clock (ngp_tick drives
 * this at half the CPU rate), so what a session hashes does not depend on
 * whether anyone listened. */
/* The ticks a counter at `acc` needs to reach its period: it resets there, and
 * a period just written below the counter fires at once. */
static inline uint32_t until_fire(uint32_t acc, uint32_t period) {
    return acc < period ? period - acc : 1;
}

static void advance(uint32_t ticks) {
    for (unsigned ch = 0; ch < 3; ch++) {
        const uint32_t period = machine.sq_period[ch];
        if (period <= 128) continue;
        uint32_t left = ticks, need = until_fire(machine.sq_acc[ch], period);
        if (left < need) { machine.sq_acc[ch] += left; continue; }
        left -= need;
        machine.sq_phase[ch] ^= 1;
        while (left >= period) { left -= period; machine.sq_phase[ch] ^= 1; }
        machine.sq_acc[ch] = left;
    }
    uint16_t period = machine.noise_period_select < 3 ? noise_periods[machine.noise_period_select] : machine.noise_period_extra;
    period = (uint16_t)(period * 2);
    if (!period) period = 16;
    uint32_t left = ticks, need = until_fire(machine.noise_acc, period);
    while (left >= need) {
        left -= need;
        need = period;
        machine.noise_acc = 0;
        if (machine.noise_shifter & 1) machine.noise_phase ^= 1;
        machine.noise_shifter = noise_feedback(machine.noise_shifter, machine.noise_tap);
    }
    machine.noise_acc += left;
}

/* The samples not yet read: the host's, not the machine's (no state). */
enum { CHIP_HZ = 3072000, FIFO = 4096 };
static M0_TL struct { int16_t data[FIFO * 2]; unsigned count, rate; uint32_t phase; } out_fifo = { .rate = 44100 };

/* the instantaneous mix of the phases, the noise and the two DACs */
static void mix(int16_t *sample) {
    int32_t l = 0, r = 0;
    for (unsigned ch = 0; ch < 4; ch++) {
        if (ch < 3 && machine.sq_period[ch] <= 128) continue;
        const int up = ch < 3 ? machine.sq_phase[ch] : machine.noise_phase;
        l += up ? machine.sq_volume_left[ch] : -(int32_t)machine.sq_volume_left[ch];
        r += up ? machine.sq_volume_right[ch] : -(int32_t)machine.sq_volume_right[ch];
    }
    l = l * 86 + (machine.dac_left - 128) * 115;
    r = r * 86 + (machine.dac_right - 128) * 115;
    sample[0] = (int16_t)(l < -32768 ? -32768 : l > 32767 ? 32767 : l);
    sample[1] = (int16_t)(r < -32768 ? -32768 : r > 32767 ? 32767 : r);
}

/* Run the ticks the machine's clock has accumulated: called before a register
 * changes, before the phases are read and at the frame's end, sampling the
 * output on the way. */
void ngp_psg_sync(void) {
    if (machine.psg_runtime < 2) return;
    uint32_t ticks = (uint32_t)machine.psg_runtime >> 1;
    machine.psg_runtime &= 1;
    while (ticks) {
        const uint32_t due = (CHIP_HZ - out_fifo.phase + out_fifo.rate - 1) / out_fifo.rate;
        const uint32_t step = ticks < due ? ticks : due;
        advance(step);
        ticks -= step;
        out_fifo.phase += step * out_fifo.rate;
        if (out_fifo.phase >= CHIP_HZ) {
            out_fifo.phase -= CHIP_HZ;
            if (out_fifo.count == FIFO) {   /* nobody listens: keep the latest half */
                memmove(out_fifo.data, out_fifo.data + FIFO, FIFO * sizeof *out_fifo.data);
                out_fifo.count = FIFO / 2;
            }
            mix(out_fifo.data + 2 * out_fifo.count++);
        }
    }
}

/* the read side: `frames` stereo pairs at `rate`; a short FIFO repeats its
 * last level, and more than a buffer of backlog is dropped */
unsigned ngp_audio(int16_t *out, unsigned frames, unsigned rate) {
    if (rate && rate != out_fifo.rate) {
        out_fifo.rate = rate;
        out_fifo.count = 0;
        out_fifo.phase = 0;
    }
    ngp_psg_sync();
    const unsigned n = out_fifo.count < frames ? out_fifo.count : frames;
    memcpy(out, out_fifo.data, n * 2 * sizeof *out);
    for (unsigned f = n; f < frames; f++) {
        if (f) memcpy(out + 2 * f, out + 2 * f - 2, 2 * sizeof *out);
        else mix(out);
    }
    unsigned rest = out_fifo.count - n;
    if (rest > frames) rest = frames;
    memmove(out_fifo.data, out_fifo.data + 2 * (out_fifo.count - rest), rest * 2 * sizeof *out);
    out_fifo.count = rest;
    return frames;
}
