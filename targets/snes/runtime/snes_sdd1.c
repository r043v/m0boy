/* S-DD1: the compression coprocessor of Star Ocean and Street Fighter
 * Alpha 2.  The chip decodes a Golomb/arithmetic stream on the fly while a
 * general DMA reads a fixed source address in banks $C0-$FF; the register
 * block at $4800-$4807 enables the channel and selects which 1 MiB banks
 * appear in those four 1 MiB windows.  The decompressor follows Andreas
 * Naive's published algorithm (as read in bsnes' sdd1 core), written here
 * over the machine's flat state so snapshots carry it. */
#include "snes.h"

#include <string.h>

static const uint8_t run_count[256] = {
  0x00, 0x00, 0x01, 0x00, 0x03, 0x01, 0x02, 0x00,
  0x07, 0x03, 0x05, 0x01, 0x06, 0x02, 0x04, 0x00,
  0x0f, 0x07, 0x0b, 0x03, 0x0d, 0x05, 0x09, 0x01,
  0x0e, 0x06, 0x0a, 0x02, 0x0c, 0x04, 0x08, 0x00,
  0x1f, 0x0f, 0x17, 0x07, 0x1b, 0x0b, 0x13, 0x03,
  0x1d, 0x0d, 0x15, 0x05, 0x19, 0x09, 0x11, 0x01,
  0x1e, 0x0e, 0x16, 0x06, 0x1a, 0x0a, 0x12, 0x02,
  0x1c, 0x0c, 0x14, 0x04, 0x18, 0x08, 0x10, 0x00,
  0x3f, 0x1f, 0x2f, 0x0f, 0x37, 0x17, 0x27, 0x07,
  0x3b, 0x1b, 0x2b, 0x0b, 0x33, 0x13, 0x23, 0x03,
  0x3d, 0x1d, 0x2d, 0x0d, 0x35, 0x15, 0x25, 0x05,
  0x39, 0x19, 0x29, 0x09, 0x31, 0x11, 0x21, 0x01,
  0x3e, 0x1e, 0x2e, 0x0e, 0x36, 0x16, 0x26, 0x06,
  0x3a, 0x1a, 0x2a, 0x0a, 0x32, 0x12, 0x22, 0x02,
  0x3c, 0x1c, 0x2c, 0x0c, 0x34, 0x14, 0x24, 0x04,
  0x38, 0x18, 0x28, 0x08, 0x30, 0x10, 0x20, 0x00,
  0x7f, 0x3f, 0x5f, 0x1f, 0x6f, 0x2f, 0x4f, 0x0f,
  0x77, 0x37, 0x57, 0x17, 0x67, 0x27, 0x47, 0x07,
  0x7b, 0x3b, 0x5b, 0x1b, 0x6b, 0x2b, 0x4b, 0x0b,
  0x73, 0x33, 0x53, 0x13, 0x63, 0x23, 0x43, 0x03,
  0x7d, 0x3d, 0x5d, 0x1d, 0x6d, 0x2d, 0x4d, 0x0d,
  0x75, 0x35, 0x55, 0x15, 0x65, 0x25, 0x45, 0x05,
  0x79, 0x39, 0x59, 0x19, 0x69, 0x29, 0x49, 0x09,
  0x71, 0x31, 0x51, 0x11, 0x61, 0x21, 0x41, 0x01,
  0x7e, 0x3e, 0x5e, 0x1e, 0x6e, 0x2e, 0x4e, 0x0e,
  0x76, 0x36, 0x56, 0x16, 0x66, 0x26, 0x46, 0x06,
  0x7a, 0x3a, 0x5a, 0x1a, 0x6a, 0x2a, 0x4a, 0x0a,
  0x72, 0x32, 0x52, 0x12, 0x62, 0x22, 0x42, 0x02,
  0x7c, 0x3c, 0x5c, 0x1c, 0x6c, 0x2c, 0x4c, 0x0c,
  0x74, 0x34, 0x54, 0x14, 0x64, 0x24, 0x44, 0x04,
  0x78, 0x38, 0x58, 0x18, 0x68, 0x28, 0x48, 0x08,
  0x70, 0x30, 0x50, 0x10, 0x60, 0x20, 0x40, 0x00,
};

typedef struct {
    uint8_t code_number, next_if_mps, next_if_lps;
} sdd1_state_t;

static const sdd1_state_t evolution_table[33] = {
  {0, 25, 25}, {0,  2,  1}, {0,  3,  1}, {0,  4,  2},
  {0,  5,  3}, {1,  6,  4}, {1,  7,  5}, {1,  8,  6},
  {1,  9,  7}, {2, 10,  8}, {2, 11,  9}, {2, 12, 10},
  {2, 13, 11}, {3, 14, 12}, {3, 15, 13}, {3, 16, 14},
  {3, 17, 15}, {4, 18, 16}, {4, 19, 17}, {5, 20, 18},
  {5, 21, 19}, {6, 22, 20}, {6, 23, 21}, {7, 24, 22},
  {7, 24, 23}, {0, 26,  1}, {1, 27,  2}, {2, 28,  4},
  {3, 29,  8}, {4, 30, 12}, {5, 31, 16}, {6, 32, 18},
  {7, 24, 22},
};

/* the MMC's view of the cartridge: the four 1 MiB banks C0-CF..F0-FF */
static uint32_t mmc_index(uint32_t at) {
    const unsigned quarter = (at >> 20) & 3u;
    return ((uint32_t)(machine.sdd1.bank[quarter] & 7u) << 20) | (at & 0xFFFFFu);
}

static uint8_t mmc_read(uint32_t at) {
    const uint32_t index = mmc_index(at);
    return index < machine.cpu.rom_bytes ? machine.cpu.rom[index] : 0xFFu;
}

static uint8_t input_codeword(uint8_t code_length) {
    snes_sdd1_t *s = &machine.sdd1;
    uint8_t codeword = (uint8_t)(mmc_read(s->im_offset) << s->im_bit_count);
    s->im_bit_count++;
    if (codeword & 0x80u) {
        codeword |= (uint8_t)(mmc_read(s->im_offset + 1u) >> (9 - s->im_bit_count));
        s->im_bit_count += code_length;
    }
    if (s->im_bit_count & 0x08u) {
        s->im_offset++;
        s->im_bit_count &= 0x07u;
    }
    return codeword;
}

static void run_count_for(uint8_t code_number, uint8_t *mps_count, uint8_t *lps_index) {
    const uint8_t codeword = input_codeword(code_number);
    if (codeword & 0x80u) {
        *lps_index = 1;
        *mps_count = run_count[codeword >> (code_number ^ 0x07u)];
    } else {
        *mps_count = (uint8_t)(1u << code_number);
    }
}

static uint8_t bg_get_bit(unsigned n, uint8_t *end_of_run) {
    snes_sdd1_t *s = &machine.sdd1;
    uint8_t *mps = &s->bg_mps_count[n];
    uint8_t *lps = &s->bg_lps_index[n];
    if (!(*mps || *lps)) run_count_for((uint8_t)n, mps, lps);
    uint8_t bit;
    if (*mps) {
        bit = 0;
        --*mps;
    } else {
        bit = 1;
        *lps = 0;
    }
    *end_of_run = (uint8_t)!(*mps || *lps);
    return bit;
}

static uint8_t pem_get_bit(uint8_t context) {
    snes_sdd1_t *s = &machine.sdd1;
    snes_sdd1_ctx_t *info = &s->ctx[context];
    const uint8_t status = info->status;
    const uint8_t mps = info->mps;
    const sdd1_state_t *e = &evolution_table[status];
    uint8_t end_of_run;
    const uint8_t bit = bg_get_bit(e->code_number, &end_of_run);
    if (end_of_run) {
        if (bit) {
            if (!(status & 0xfeu)) info->mps ^= 1u;
            info->status = e->next_if_lps;
        } else {
            info->status = e->next_if_mps;
        }
    }
    return (uint8_t)(bit ^ mps);
}

static uint8_t cm_get_bit(void) {
    snes_sdd1_t *s = &machine.sdd1;
    switch (s->cm_bitplanes_info) {
    case 0x00: s->cm_current_bitplane ^= 0x01u; break;
    case 0x40:
        s->cm_current_bitplane ^= 0x01u;
        if (!(s->cm_bit_number & 0x7fu))
            s->cm_current_bitplane = (uint8_t)((s->cm_current_bitplane + 2u) & 0x07u);
        break;
    case 0x80:
        s->cm_current_bitplane ^= 0x01u;
        if (!(s->cm_bit_number & 0x7fu)) s->cm_current_bitplane ^= 0x02u;
        break;
    case 0xc0:
        s->cm_current_bitplane = (uint8_t)(s->cm_bit_number & 0x07u);
        break;
    }
    const unsigned plane = s->cm_current_bitplane;
    uint16_t context_bits = s->cm_previous_bits[plane];
    uint8_t context = (uint8_t)((plane & 1u) << 4);
    switch (s->cm_context_bits_info) {
    case 0x00: context |= (uint8_t)(((context_bits & 0x01c0u) >> 5) | (context_bits & 0x0001u)); break;
    case 0x10: context |= (uint8_t)(((context_bits & 0x0180u) >> 5) | (context_bits & 0x0001u)); break;
    case 0x20: context |= (uint8_t)(((context_bits & 0x00c0u) >> 5) | (context_bits & 0x0001u)); break;
    case 0x30: context |= (uint8_t)(((context_bits & 0x0180u) >> 5) | (context_bits & 0x0003u)); break;
    }
    const uint8_t bit = pem_get_bit(context);
    context_bits = (uint16_t)((context_bits << 1) | bit);
    s->cm_previous_bits[plane] = context_bits;
    s->cm_bit_number++;
    return bit;
}

static uint8_t output_byte(void) {
    snes_sdd1_t *s = &machine.sdd1;
    switch (s->ol_bitplanes_info) {
    case 0x00: case 0x40: case 0x80:
        if (!s->ol_r0) {
            s->ol_r0 = (uint8_t)~s->ol_r0;
            return s->ol_r2;
        }
        s->ol_r1 = s->ol_r2 = 0;
        for (s->ol_r0 = 0x80; s->ol_r0; s->ol_r0 >>= 1) {
            if (cm_get_bit()) s->ol_r1 |= s->ol_r0;
            if (cm_get_bit()) s->ol_r2 |= s->ol_r0;
        }
        return s->ol_r1;
    case 0xc0:
        for (s->ol_r0 = 0x01, s->ol_r1 = 0; s->ol_r0; s->ol_r0 <<= 1) {
            if (cm_get_bit()) s->ol_r1 |= s->ol_r0;
        }
        return s->ol_r1;
    }
    return 0;
}

static void decompress_init(uint32_t offset) {
    snes_sdd1_t *s = &machine.sdd1;
    s->im_offset = offset;
    s->im_bit_count = 4;
    memset(s->bg_mps_count, 0, sizeof s->bg_mps_count);
    memset(s->bg_lps_index, 0, sizeof s->bg_lps_index);
    memset(s->ctx, 0, sizeof s->ctx);
    const uint8_t header = mmc_read(offset);
    s->cm_bitplanes_info = header & 0xc0u;
    s->cm_context_bits_info = header & 0x30u;
    s->cm_bit_number = 0;
    memset(s->cm_previous_bits, 0, sizeof s->cm_previous_bits);
    switch (s->cm_bitplanes_info) {
    case 0x00: s->cm_current_bitplane = 1; break;
    case 0x40: s->cm_current_bitplane = 7; break;
    case 0x80: s->cm_current_bitplane = 3; break;
    default: s->cm_current_bitplane = 0; break;
    }
    s->ol_bitplanes_info = header & 0xc0u;
    s->ol_r0 = 0x01;
    s->ol_r1 = s->ol_r2 = 0;
}

void snes_sdd1_reset(void) {
    memset(&machine.sdd1, 0, sizeof machine.sdd1);
    for (unsigned i = 0; i < 4; i++) machine.sdd1.bank[i] = (uint8_t)i;
}

uint8_t snes_sdd1_io_read(uint16_t off) {
    snes_sdd1_t *s = &machine.sdd1;
    switch (off) {
    case 0x4800: return s->r4800;
    case 0x4801: return s->r4801;
    case 0x4804: case 0x4805: case 0x4806: case 0x4807:
        return s->bank[off - 0x4804];
    default: return machine.cpu.mdr;
    }
}

void snes_sdd1_io_write(uint16_t off, uint8_t v) {
    snes_sdd1_t *s = &machine.sdd1;
    switch (off) {
    case 0x4800:
        s->r4800 = v;
        if (!v) s->decomp_active = 0;
        break;
    case 0x4801:
        s->r4801 = v;
        s->decomp_active = 0;
        break;
    case 0x4804: case 0x4805: case 0x4806: case 0x4807:
        s->bank[off - 0x4804] = v & 0x8fu;
        break;
    default: break;
    }
}

int snes_sdd1_dma_read(uint32_t at, uint8_t *out) {
    snes_sdd1_t *s = &machine.sdd1;
    if (!(s->r4800 & s->r4801) || !machine.mdma_mask) return 0;
    for (unsigned ch = 0; ch < 8; ch++) {
        if (!(machine.mdma_mask & (1u << ch))) continue;
        const uint8_t *d = machine.dma[ch];
        if (!(d[0] & 0x08u) || (d[0] & 0x80u)) continue; /* fixed source, A -> B */
        if (!(s->r4800 & s->r4801 & (1u << ch))) continue;
        const uint32_t addr = (uint32_t)d[4] << 16 | (uint32_t)d[3] << 8 | d[2];
        if (addr != at) continue;
        if (!s->decomp_active) {
            decompress_init(at);
            s->decomp_channel = (uint8_t)ch;
            s->decomp_remaining = machine.mdma_left;
            s->decomp_active = 1;
        }
        *out = output_byte();
        if (--s->decomp_remaining == 0) {
            s->decomp_active = 0;
            s->r4801 &= (uint8_t)~(1u << ch);
        }
        return 1;
    }
    return 0;
}
