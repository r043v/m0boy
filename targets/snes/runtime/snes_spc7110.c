/* SPC7110: the Hudson decompression/data-port/ALU/MMC coprocessor, plus
 * the Epson RTC-4513 on the boards that have one.  The semantics follow
 * the published documentation and the bsnes implementation, rewritten in
 * C over machine.spc7110 so snapshots carry the complete state. */
#include "snes.h"
#include <string.h>

static snes_spc7110_t *const s = &machine.spc7110;
static snes_epsonrtc_t *const rtc = &machine.epsonrtc;

/* ---- arithmetic helpers from the bus mapping ---- */
static uint32_t bus_reduce(uint32_t address, uint32_t mask) {
    while (mask) {
        const uint32_t bits = (mask & (0u - mask)) - 1u;
        address = ((address >> 1) & ~bits) | (address & bits);
        mask = (mask & (mask - 1u)) >> 1;
    }
    return address;
}
static uint32_t bus_mirror(uint32_t address, uint32_t size) {
    if (!size) return 0;
    uint32_t base = 0, mask = 1u << 23;
    while (address >= size) {
        while (!(address & mask)) mask >>= 1;
        address -= mask;
        if (size > mask) { size -= mask; base += mask; }
        mask >>= 1;
    }
    return base + address;
}

/* ---- data ROM / program ROM ---- */
static uint32_t drom_size(void) {
    return machine.cpu.rom_bytes > 0x100000u ? machine.cpu.rom_bytes - 0x100000u : 0;
}
static uint8_t dataromRead(uint32_t addr) {
    const uint32_t size = 1u << (s->r4834 & 3u);
    const uint32_t mask = 0x100000u * size - 1u;
    const uint32_t offset = addr & mask;
    if ((s->r4834 & 3u) != 3u && (addr & 0x400000u)) return 0;
    const uint32_t ds = drom_size();
    if (!ds) return 0;
    return machine.cpu.rom[0x100000u + bus_mirror(offset, ds)];
}
static uint8_t promRead(uint32_t addr) {
    const uint32_t ps = machine.cpu.rom_bytes < 0x100000u ? machine.cpu.rom_bytes : 0x100000u;
    if (!ps) return 0;
    return machine.cpu.rom[bus_mirror(addr, ps)];
}

/* The physical cartridge offset of an SPC7110 program/data ROM read, or -1
 * when the address is not backed by the image (the I/O and RAM windows are
 * handled before this). */
int32_t snes_spc7110_rom_index(uint32_t at) {
    const unsigned bank = at >> 16, off = at & 0xffff;
    uint32_t addr;
    if (bank <= 0x3f || (bank >= 0x80 && bank <= 0xbf)) {
        if (off < 0x8000) return -1;
        addr = bus_reduce(at, 0x800000u);
    } else if (bank >= 0xc0) {
        addr = bus_reduce(at, 0xc00000u);
    } else {
        return -1;
    }
    const uint32_t ps = machine.cpu.rom_bytes < 0x100000u ? machine.cpu.rom_bytes : 0x100000u;
    const uint32_t ds = drom_size();
    if (addr < 0x100000u) {
        addr &= 0x0fffffu;
        if (machine.cpu.rom_bytes >= 0x100000u) {
            const uint32_t i = bus_mirror(addr, ps);
            return i < ps ? (int32_t)i : -1;
        }
        addr |= 0x100000u * (s->r4830 & 7u);
    } else if (addr < 0x200000u) {
        addr &= 0x0fffffu;
        if (s->r4834 & 4u) {
            const uint32_t i = bus_mirror(0x100000u + addr, ps);
            return i < ps ? (int32_t)i : -1;
        }
        addr |= 0x100000u * (s->r4831 & 7u);
    } else if (addr < 0x300000u) {
        addr &= 0x0fffffu;
        addr |= 0x100000u * (s->r4832 & 7u);
    } else if (addr < 0x400000u) {
        addr &= 0x0fffffu;
        addr |= 0x100000u * (s->r4833 & 7u);
    } else {
        return -1;
    }
    if (!ds || ((s->r4834 & 3u) != 3u && (addr & 0x400000u))) return -1;
    const uint32_t i = 0x100000u + bus_mirror(addr & (0x100000u * (1u << (s->r4834 & 3u)) - 1u), ds);
    return i < machine.cpu.rom_bytes ? (int32_t)i : -1;
}
uint8_t snes_spc7110_rom_read(uint32_t at) {
    const unsigned bank = at >> 16, off = at & 0xffff;
    uint32_t addr;
    if (bank <= 0x3f || (bank >= 0x80 && bank <= 0xbf)) {
        if (off < 0x8000) return machine.cpu.mdr;
        addr = bus_reduce(at, 0x800000u);
    } else if (bank >= 0xc0) {
        addr = bus_reduce(at, 0xc00000u);
    } else {
        return machine.cpu.mdr;
    }
    if (addr < 0x100000u) {
        addr &= 0x0fffffu;
        if (machine.cpu.rom_bytes >= 0x100000u) return promRead(addr);
        addr |= 0x100000u * (s->r4830 & 7u);
        return dataromRead(addr);
    }
    if (addr < 0x200000u) {
        addr &= 0x0fffffu;
        if (s->r4834 & 4u) return promRead(0x100000u + addr);
        addr |= 0x100000u * (s->r4831 & 7u);
        return dataromRead(addr);
    }
    if (addr < 0x300000u) {
        addr &= 0x0fffffu;
        addr |= 0x100000u * (s->r4832 & 7u);
        return dataromRead(addr);
    }
    if (addr < 0x400000u) {
        addr &= 0x0fffffu;
        addr |= 0x100000u * (s->r4833 & 7u);
        return dataromRead(addr);
    }
    return machine.cpu.mdr;
}

/* ---- memory control unit RAM window ---- */
int snes_spc7110_window(uint32_t at) {
    if (!machine.spc7110_attached) return 0;
    const unsigned bank = at >> 16, off = at & 0xffff;
    if (bank <= 0x3f || (bank >= 0x80 && bank <= 0xbf)) {
        return (off >= 0x4800 && off < 0x4843) || (off >= 0x6000 && off < 0x8000) || off >= 0x8000;
    }
    if (bank == 0x50 || bank == 0x58) return 1;
    if (bank >= 0xc0) return 1;
    return 0;
}
int snes_spc7110_sram_window(uint32_t at) {
    if (!machine.spc7110_attached) return 0;
    const unsigned bank = at >> 16, off = at & 0xffff;
    return (bank <= 0x3f || (bank >= 0x80 && bank <= 0xbf)) && off >= 0x6000 && off < 0x8000;
}
static uint32_t spc_sram_index(uint32_t at) {
    return bus_reduce(at, 0xe000u) & 0x1fffu;
}
uint8_t snes_spc7110_sram_read(uint32_t at) {
    return machine.sram[spc_sram_index(at) & (machine.sram_bytes ? machine.sram_bytes - 1u : 0x1fffu)];
}
void snes_spc7110_sram_write(uint32_t at, uint8_t v) {
    if (!(s->r4830 & 0x80u)) return;
    machine.sram[spc_sram_index(at) & (machine.sram_bytes ? machine.sram_bytes - 1u : 0x1fffu)] = v;
    machine.sram_dirty = 1;
}

/* ---- decompressor (DCU) ---- */
typedef struct { uint8_t probability, next[2]; } spc_model_t;
static const spc_model_t evolution[53] = {
    {0x5a, { 1, 1}}, {0x25, { 2, 6}}, {0x11, { 3, 8}},
    {0x08, { 4,10}}, {0x03, { 5,12}}, {0x01, { 5,15}},
    {0x5a, { 7, 7}}, {0x3f, { 8,19}}, {0x2c, { 9,21}},
    {0x20, {10,22}}, {0x17, {11,23}}, {0x11, {12,25}},
    {0x0c, {13,26}}, {0x09, {14,28}}, {0x07, {15,29}},
    {0x05, {16,31}}, {0x04, {17,32}}, {0x03, {18,34}},
    {0x02, { 5,35}},
    {0x5a, {20,20}}, {0x48, {21,39}}, {0x3a, {22,40}},
    {0x2e, {23,42}}, {0x26, {24,44}}, {0x1f, {25,45}},
    {0x19, {26,46}}, {0x15, {27,25}}, {0x11, {28,26}},
    {0x0e, {29,26}}, {0x0b, {30,27}}, {0x09, {31,28}},
    {0x08, {32,29}}, {0x07, {33,30}}, {0x05, {34,31}},
    {0x04, {35,33}}, {0x04, {36,33}}, {0x03, {37,34}},
    {0x02, {38,35}}, {0x02, { 5,36}},
    {0x58, {40,39}}, {0x4d, {41,47}}, {0x43, {42,48}},
    {0x3b, {43,49}}, {0x34, {44,50}}, {0x2e, {45,51}},
    {0x29, {46,44}}, {0x25, {24,45}},
    {0x56, {48,47}}, {0x4f, {49,47}}, {0x47, {50,48}},
    {0x41, {51,49}}, {0x3c, {52,50}}, {0x37, {43,51}},
};
static uint8_t dec_read(void) { return dataromRead(s->dec_offset++); }
static uint32_t deinterleave(uint64_t data, unsigned bits) {
    data &= (1ull << bits) - 1;
    data = 0x5555555555555555ull & ((data << bits) | (data >> 1));
    data = 0x3333333333333333ull & (data | (data >> 1));
    data = 0x0f0f0f0f0f0f0f0full & (data | (data >> 2));
    data = 0x00ff00ff00ff00ffull & (data | (data >> 4));
    data = 0x0000ffff0000ffffull & (data | (data >> 8));
    return (uint32_t)(data | (data >> 16));
}
static uint64_t moveToFront(uint64_t list, unsigned nibble) {
    for (uint64_t n = 0, mask = ~15ull; n < 64; n += 4, mask <<= 4) {
        if (((list >> n) & 15) == nibble)
            return (list & mask) + ((list << 4) & ~mask) + nibble;
    }
    return list;
}
static void dec_initialize(unsigned mode, uint32_t origin) {
    memset(s->dec_ctx_pred, 0, sizeof s->dec_ctx_pred);
    memset(s->dec_ctx_swap, 0, sizeof s->dec_ctx_swap);
    s->dec_bpp = (uint8_t)(1u << mode);
    s->dec_offset = origin;
    s->dec_bits = 8;
    s->dec_range = 256;
    s->dec_input = (uint16_t)(dec_read() << 8);
    s->dec_input = (uint16_t)(s->dec_input | dec_read());
    s->dec_output = 0;
    s->dec_pixels = 0;
    s->dec_colormap = 0xfedcba9876543210ull;
}
static void dec_decode(void) {
    for (unsigned pixel = 0; pixel < 8; pixel++) {
        uint64_t map = s->dec_colormap;
        unsigned diff = 0;
        if (s->dec_bpp > 1) {
            const unsigned pa = (s->dec_bpp == 2 ? (unsigned)(s->dec_pixels >> 2 & 3) : (unsigned)(s->dec_pixels & 15));
            const unsigned pb = (s->dec_bpp == 2 ? (unsigned)(s->dec_pixels >> 14 & 3) : (unsigned)(s->dec_pixels >> 28 & 15));
            const unsigned pc = (s->dec_bpp == 2 ? (unsigned)(s->dec_pixels >> 16 & 3) : (unsigned)(s->dec_pixels >> 32 & 15));
            if (pa != pb || pb != pc) {
                const unsigned match = pa ^ pb ^ pc;
                diff = 4;
                if ((match ^ pc) == 0) diff = 3;
                if ((match ^ pb) == 0) diff = 2;
                if ((match ^ pa) == 0) diff = 1;
            }
            s->dec_colormap = moveToFront(s->dec_colormap, pa);
            map = moveToFront(map, pc);
            map = moveToFront(map, pb);
            map = moveToFront(map, pa);
        }
        for (unsigned plane = 0; plane < s->dec_bpp; plane++) {
            const unsigned bit = s->dec_bpp > 1 ? 1u << plane : 1u << (pixel & 3);
            const unsigned history = (bit - 1u) & s->dec_output;
            unsigned set = 0;
            if (s->dec_bpp == 1) set = pixel >= 4;
            if (s->dec_bpp == 2) set = diff;
            if (plane >= 2 && history <= 1) set = diff;
            const unsigned ctx_index = bit + history - 1;
            uint8_t *pred = &s->dec_ctx_pred[set][ctx_index];
            uint8_t *swap = &s->dec_ctx_swap[set][ctx_index];
            const spc_model_t *model = &evolution[*pred];
            const uint16_t lps_offset = (uint16_t)(s->dec_range - model->probability);
            const int symbol = s->dec_input >= (lps_offset << 8);
            s->dec_output = (uint8_t)((s->dec_output << 1) | (symbol ^ *swap));
            if (symbol == 0) {
                s->dec_range = lps_offset;
            } else {
                s->dec_range = (uint16_t)(s->dec_range - lps_offset);
                s->dec_input = (uint16_t)(s->dec_input - (lps_offset << 8));
            }
            while (s->dec_range <= 127) {
                *pred = model->next[symbol];
                s->dec_range <<= 1;
                s->dec_input <<= 1;
                if (--s->dec_bits == 0) {
                    s->dec_bits = 8;
                    s->dec_input = (uint16_t)(s->dec_input + dec_read());
                }
            }
            if (symbol == 1 && model->probability > 0x55) *swap ^= 1;
        }
        unsigned index = s->dec_output & ((1u << s->dec_bpp) - 1u);
        if (s->dec_bpp == 1) index ^= (unsigned)(s->dec_pixels >> 15 & 1);
        s->dec_pixels = (s->dec_pixels << s->dec_bpp) | ((map >> (4 * index)) & 15);
    }
    if (s->dec_bpp == 1) s->dec_result = (uint32_t)s->dec_pixels;
    if (s->dec_bpp == 2) s->dec_result = deinterleave(s->dec_pixels, 16);
    if (s->dec_bpp == 4) s->dec_result = deinterleave(deinterleave(s->dec_pixels, 32), 32);
}

static void dcuLoadAddress(void) {
    const uint32_t table = (uint32_t)s->r4801 | (uint32_t)s->r4802 << 8 | (uint32_t)s->r4803 << 16;
    const uint32_t address = table + ((uint32_t)s->r4804 << 2);
    s->dcu_mode = (uint8_t)(dataromRead(address) & 3u);
    s->dcu_address_hi = dataromRead(address + 1);
    s->dcu_address_mid = dataromRead(address + 2);
    s->dcu_address_lo = dataromRead(address + 3);
}
static void dcuBeginTransfer(void) {
    if (s->dcu_mode == 3) return;
    const uint32_t origin = (uint32_t)s->dcu_address_hi << 16 | (uint32_t)s->dcu_address_mid << 8 | s->dcu_address_lo;
    dec_initialize(s->dcu_mode, origin);
    dec_decode();
    unsigned seek = (s->r480b & 2u) ? ((unsigned)s->r4805 | (unsigned)s->r4806 << 8) : 0;
    while (seek--) dec_decode();
    s->r480c |= 0x80;
    s->dcu_offset = 0;
}
static uint8_t dcuRead(void) {
    if (!(s->r480c & 0x80u)) return 0;
    if (s->dcu_offset == 0) {
        for (unsigned row = 0; row < 8; row++) {
            switch (s->dec_bpp) {
            case 1: s->dcu_tile[row] = (uint8_t)s->dec_result; break;
            case 2: s->dcu_tile[row * 2 + 0] = (uint8_t)(s->dec_result >> 0);
                    s->dcu_tile[row * 2 + 1] = (uint8_t)(s->dec_result >> 8); break;
            case 4: s->dcu_tile[row * 2 + 0] = (uint8_t)(s->dec_result >> 0);
                    s->dcu_tile[row * 2 + 1] = (uint8_t)(s->dec_result >> 8);
                    s->dcu_tile[row * 2 + 16] = (uint8_t)(s->dec_result >> 16);
                    s->dcu_tile[row * 2 + 17] = (uint8_t)(s->dec_result >> 24); break;
            default: break;
            }
            unsigned seek = (s->r480b & 1u) ? s->r4807 : 1u;
            while (seek--) dec_decode();
        }
    }
    const uint8_t data = s->dcu_tile[s->dcu_offset++];
    s->dcu_offset &= (uint8_t)(8u * s->dec_bpp - 1u);
    return data;
}

/* ---- data port ---- */
static uint32_t dataOffset(void) { return (uint32_t)s->r4811 | (uint32_t)s->r4812 << 8 | (uint32_t)s->r4813 << 16; }
static uint32_t dataAdjust(void) { return (uint32_t)s->r4814 | (uint32_t)s->r4815 << 8; }
static uint32_t dataStride(void) { return (uint32_t)s->r4816 | (uint32_t)s->r4817 << 8; }
static void setDataOffset(uint32_t addr) { s->r4811 = (uint8_t)addr; s->r4812 = (uint8_t)(addr >> 8); s->r4813 = (uint8_t)(addr >> 16); }
static void setDataAdjust(uint32_t addr) { s->r4814 = (uint8_t)addr; s->r4815 = (uint8_t)(addr >> 8); }
static void dataPortRead(void) {
    const uint32_t offset = dataOffset();
    uint32_t adjust = (s->r4818 & 2u) ? dataAdjust() : 0;
    if (s->r4818 & 8u) adjust = (uint32_t)(int32_t)(int16_t)adjust;
    s->r4810 = dataromRead(offset + adjust);
}
static void dataPortIncrement4810(void) {
    const uint32_t offset = dataOffset();
    uint32_t stride = (s->r4818 & 1u) ? dataStride() : 1u;
    uint32_t adjust = dataAdjust();
    if (s->r4818 & 4u) stride = (uint32_t)(int32_t)(int16_t)stride;
    if (s->r4818 & 8u) adjust = (uint32_t)(int32_t)(int16_t)adjust;
    if (!(s->r4818 & 16u)) setDataOffset(offset + stride);
    else setDataAdjust(adjust + stride);
    dataPortRead();
}
static void dataPortIncrement4814(void) {
    if ((s->r4818 >> 5) != 1) return;
    uint32_t adjust = dataAdjust();
    if (s->r4818 & 8u) adjust = (uint32_t)(int32_t)(int16_t)adjust;
    setDataOffset(dataOffset() + adjust);
    dataPortRead();
}
static void dataPortIncrement4815(void) {
    if ((s->r4818 >> 5) != 2) return;
    uint32_t adjust = dataAdjust();
    if (s->r4818 & 8u) adjust = (uint32_t)(int32_t)(int16_t)adjust;
    setDataOffset(dataOffset() + adjust);
    dataPortRead();
}
static void dataPortIncrement481a(void) {
    if ((s->r4818 >> 5) != 3) return;
    uint32_t adjust = dataAdjust();
    if (s->r4818 & 8u) adjust = (uint32_t)(int32_t)(int16_t)adjust;
    setDataOffset(dataOffset() + adjust);
    dataPortRead();
}

/* ---- ALU ---- */
static void aluMultiply(void) {
    if (s->r482e & 1u) {
        const int16_t a = (int16_t)(int32_t)(int16_t)(s->r4824 | s->r4825 << 8);
        const int16_t b = (int16_t)(int32_t)(int16_t)(s->r4820 | s->r4821 << 8);
        const int32_t result = (int32_t)a * b;
        s->r4828 = (uint8_t)result; s->r4829 = (uint8_t)(result >> 8);
        s->r482a = (uint8_t)(result >> 16); s->r482b = (uint8_t)(result >> 24);
    } else {
        const uint16_t a = (uint16_t)(s->r4824 | s->r4825 << 8);
        const uint16_t b = (uint16_t)(s->r4820 | s->r4821 << 8);
        const uint32_t result = (uint32_t)a * b;
        s->r4828 = (uint8_t)result; s->r4829 = (uint8_t)(result >> 8);
        s->r482a = (uint8_t)(result >> 16); s->r482b = (uint8_t)(result >> 24);
    }
    s->r482f &= 0x7f;
}
static void aluDivide(void) {
    if (s->r482e & 1u) {
        const int32_t dividend = (int32_t)((uint32_t)s->r4820 | (uint32_t)s->r4821 << 8 |
                                           (uint32_t)s->r4822 << 16 | (uint32_t)s->r4823 << 24);
        const int16_t divisor = (int16_t)(int32_t)(int16_t)(s->r4826 | s->r4827 << 8);
        int32_t quotient = 0;
        int16_t remainder = 0;
        if (divisor) {
            if (dividend == INT32_MIN && divisor == -1) { quotient = INT32_MIN; remainder = 0; }
            else { quotient = dividend / divisor; remainder = (int16_t)(dividend % divisor); }
        } else { quotient = 0; remainder = (int16_t)dividend; }
        s->r4828 = (uint8_t)quotient; s->r4829 = (uint8_t)(quotient >> 8);
        s->r482a = (uint8_t)(quotient >> 16); s->r482b = (uint8_t)(quotient >> 24);
        s->r482c = (uint8_t)remainder; s->r482d = (uint8_t)((uint16_t)remainder >> 8);
    } else {
        const uint32_t dividend = (uint32_t)s->r4820 | (uint32_t)s->r4821 << 8 |
                                  (uint32_t)s->r4822 << 16 | (uint32_t)s->r4823 << 24;
        const uint16_t divisor = (uint16_t)(s->r4826 | s->r4827 << 8);
        uint32_t quotient = 0;
        uint16_t remainder = 0;
        if (divisor) { quotient = dividend / divisor; remainder = (uint16_t)(dividend % divisor); }
        else { quotient = 0; remainder = (uint16_t)dividend; }
        s->r4828 = (uint8_t)quotient; s->r4829 = (uint8_t)(quotient >> 8);
        s->r482a = (uint8_t)(quotient >> 16); s->r482b = (uint8_t)(quotient >> 24);
        s->r482c = (uint8_t)remainder; s->r482d = (uint8_t)(remainder >> 8);
    }
    s->r482f &= 0x7f;
}

/* ---- register interface ---- */
uint8_t snes_spc7110_io_read(uint16_t off) {
    switch (off & 0x3f) {
    case 0x00: {
        uint16_t counter = (uint16_t)(s->r4809 | s->r480a << 8);
        counter--;
        s->r4809 = (uint8_t)counter; s->r480a = (uint8_t)(counter >> 8);
        return dcuRead();
    }
    case 0x01: return s->r4801;
    case 0x02: return s->r4802;
    case 0x03: return s->r4803;
    case 0x04: return s->r4804;
    case 0x05: return s->r4805;
    case 0x06: return s->r4806;
    case 0x07: return s->r4807;
    case 0x08: return 0;
    case 0x09: return s->r4809;
    case 0x0a: return s->r480a;
    case 0x0b: return s->r480b;
    case 0x0c: return s->r480c;
    case 0x10: {
        const uint8_t data = s->r4810;
        dataPortIncrement4810();
        return data;
    }
    case 0x11: return s->r4811;
    case 0x12: return s->r4812;
    case 0x13: return s->r4813;
    case 0x14: return s->r4814;
    case 0x15: return s->r4815;
    case 0x16: return s->r4816;
    case 0x17: return s->r4817;
    case 0x18: return s->r4818;
    case 0x1a: dataPortIncrement481a(); return 0;
    case 0x20: return s->r4820;
    case 0x21: return s->r4821;
    case 0x22: return s->r4822;
    case 0x23: return s->r4823;
    case 0x24: return s->r4824;
    case 0x25: return s->r4825;
    case 0x26: return s->r4826;
    case 0x27: return s->r4827;
    case 0x28: return s->r4828;
    case 0x29: return s->r4829;
    case 0x2a: return s->r482a;
    case 0x2b: return s->r482b;
    case 0x2c: return s->r482c;
    case 0x2d: return s->r482d;
    case 0x2e: return s->r482e;
    case 0x2f: return s->r482f;
    case 0x30: return s->r4830;
    case 0x31: return s->r4831;
    case 0x32: return s->r4832;
    case 0x33: return s->r4833;
    case 0x34: return s->r4834;
    default: return machine.cpu.mdr;
    }
}

void snes_spc7110_io_write(uint16_t off, uint8_t data) {
    switch (off & 0x3f) {
    case 0x01: s->r4801 = data; break;
    case 0x02: s->r4802 = data; break;
    case 0x03: s->r4803 = data; break;
    case 0x04: s->r4804 = data; dcuLoadAddress(); break;
    case 0x05: s->r4805 = data; break;
    case 0x06: s->r4806 = data; s->r480c &= 0x7f; dcuBeginTransfer(); break;
    case 0x07: s->r4807 = data; break;
    case 0x08: break;
    case 0x09: s->r4809 = data; break;
    case 0x0a: s->r480a = data; break;
    case 0x0b: s->r480b = data & 3; break;
    case 0x11: s->r4811 = data; break;
    case 0x12: s->r4812 = data; break;
    case 0x13: s->r4813 = data; dataPortRead(); break;
    case 0x14: s->r4814 = data; dataPortIncrement4814(); break;
    case 0x15: s->r4815 = data; if (s->r4818 & 2) dataPortRead(); dataPortIncrement4815(); break;
    case 0x16: s->r4816 = data; break;
    case 0x17: s->r4817 = data; break;
    case 0x18: s->r4818 = data & 0x7f; dataPortRead(); break;
    case 0x20: s->r4820 = data; break;
    case 0x21: s->r4821 = data; break;
    case 0x22: s->r4822 = data; break;
    case 0x23: s->r4823 = data; break;
    case 0x24: s->r4824 = data; break;
    case 0x25: s->r4825 = data; s->r482f |= 0x81; aluMultiply(); break;
    case 0x26: s->r4826 = data; break;
    case 0x27: s->r4827 = data; s->r482f |= 0x80; aluDivide(); break;
    case 0x2e: s->r482e = data & 1; break;
    case 0x30: s->r4830 = data & 0x87; break;
    case 0x31: s->r4831 = data & 0x07; break;
    case 0x32: s->r4832 = data & 0x07; break;
    case 0x33: s->r4833 = data & 0x07; break;
    case 0x34: s->r4834 = data & 0x07; break;
    default: break;
    }
}

/* ---- Epson RTC-4513 ---- */
static void epson_rtc_tick(void) {
    if (rtc->wait && --rtc->wait == 0) rtc->ready = 1;
    rtc->clocks = (rtc->clocks + 1) & 0x1fffffu;
    if ((rtc->clocks & ~0xffu) == 0) {
        if (rtc->roundseconds) {
            rtc->roundseconds = 0;
            if (rtc->secondhi >= 3) { /* tickMinute via inline logic below */ }
            rtc->secondlo = rtc->secondhi = 0;
        }
    }
    if ((rtc->clocks & ~0x3fffu) == 0) {
        if (rtc->irqduty) rtc->irqflag = 0;
    }
    if ((rtc->clocks & ~0x7fffu) == 0) {
        if (!rtc->stop && !rtc->pause && rtc->irqperiod == 0) rtc->irqflag = 1;
    }
    if (rtc->clocks == 0) {
        rtc->seconds++;
        if (!rtc->stop && !rtc->pause) {
            if (rtc->irqperiod == 1) rtc->irqflag = 1;
            if (rtc->seconds % 60 == 0 && rtc->irqperiod == 2) rtc->irqflag = 1;
            if (rtc->seconds % 1440 == 0) {
                if (rtc->irqperiod == 3) rtc->irqflag = 1;
                rtc->seconds = 0;
            }
        }
        if (!rtc->stop && !rtc->pause) {
            if (rtc->hold) rtc->holdtick = 1;
            else {
                rtc->resync = 1;
                /* tickSecond and the BCD calendar chain (bsnes RTC-4513 behaviour) */
                if (rtc->secondlo <= 8 || rtc->secondlo == 12) rtc->secondlo++;
                else {
                    rtc->secondlo = 0;
                    if (rtc->secondhi < 5) rtc->secondhi++;
                    else {
                        rtc->secondhi = 0;
                        if (rtc->minutelo <= 8 || rtc->minutelo == 12) rtc->minutelo++;
                        else {
                            rtc->minutelo = 0;
                            if (rtc->minutehi < 5) rtc->minutehi++;
                            else {
                                rtc->minutehi = 0;
                                /* hour */
                                if (rtc->atime) {
                                    if (rtc->hourhi < 2) {
                                        if (rtc->hourlo <= 8 || rtc->hourlo == 12) rtc->hourlo++;
                                        else { rtc->hourlo = !(rtc->hourlo & 1); rtc->hourhi++; }
                                    } else {
                                        if (rtc->hourlo != 3 && !(rtc->hourlo & 4)) {
                                            if (rtc->hourlo <= 8 || rtc->hourlo >= 12) rtc->hourlo++;
                                            else { rtc->hourlo = !(rtc->hourlo & 1); rtc->hourhi++; }
                                        } else {
                                            rtc->hourlo = !(rtc->hourlo & 1); rtc->hourhi = 0;
                                            goto tick_day;
                                        }
                                    }
                                } else {
                                    if (rtc->hourhi == 0) {
                                        if (rtc->hourlo <= 8 || rtc->hourlo == 12) rtc->hourlo++;
                                        else { rtc->hourlo = !(rtc->hourlo & 1); rtc->hourhi ^= 1; }
                                    } else {
                                        if (rtc->hourlo & 1) rtc->meridian ^= 1;
                                        if (rtc->hourlo < 2 || rtc->hourlo == 4 || rtc->hourlo == 5 || rtc->hourlo == 8 || rtc->hourlo == 12) rtc->hourlo++;
                                        else { rtc->hourlo = !(rtc->hourlo & 1); rtc->hourhi ^= 1; }
                                        if (rtc->meridian == 0 && !(rtc->hourlo & 1)) goto tick_day;
                                    }
                                }
                                goto hour_done;
tick_day:
                                if (rtc->calendar) {
                                    rtc->weekday = (uint8_t)((rtc->weekday + 1) + (rtc->weekday == 6));
                                    static const uint8_t dim[32] = {
                                        30,31,28,31,30,31,30,31,31,30,31,30,31,30,31,30,
                                        31,30,31,30,31,30,31,30,31,30,31,30,31,30,31,30 };
                                    uint16_t days = dim[(rtc->monthhi << 4) | rtc->monthlo];
                                    if (days == 28) {
                                        if ((rtc->yearhi & 1) == 0 && ((rtc->yearlo - 0) & 3) == 0) days++;
                                        if ((rtc->yearhi & 1) == 1 && ((rtc->yearlo - 2) & 3) == 0) days++;
                                    }
                                    int roll = 0;
                                    if (days == 28 && (rtc->dayhi == 3 || (rtc->dayhi == 2 && rtc->daylo >= 8))) roll = 1;
                                    else if (days == 29 && (rtc->dayhi == 3 || (rtc->dayhi == 2 && (rtc->daylo > 8 && rtc->daylo != 12)))) roll = 1;
                                    else if (days == 30 && (rtc->dayhi == 3 || (rtc->dayhi == 2 && (rtc->daylo == 10 || rtc->daylo == 14)))) roll = 1;
                                    else if (days == 31 && (rtc->dayhi == 3 && (rtc->daylo & 3))) roll = 1;
                                    if (roll) {
                                        rtc->daylo = 1; rtc->dayhi = 0;
                                        if (rtc->monthhi == 0 || !(rtc->monthlo & 2)) {
                                            if (rtc->monthlo <= 8 || rtc->monthlo == 12) rtc->monthlo++;
                                            else { rtc->monthlo = !(rtc->monthlo & 1); rtc->monthhi ^= 1; }
                                        } else {
                                            rtc->monthlo = !(rtc->monthlo & 1); rtc->monthhi = 0;
                                            if (rtc->yearlo <= 8 || rtc->yearlo == 12) rtc->yearlo++;
                                            else {
                                                rtc->yearlo = !(rtc->yearlo & 1);
                                                if (rtc->yearhi <= 8 || rtc->yearhi == 12) rtc->yearhi++;
                                                else rtc->yearhi = !(rtc->yearhi & 1);
                                            }
                                        }
                                    } else if (rtc->daylo <= 8 || rtc->daylo == 12) rtc->daylo++;
                                    else { rtc->daylo = !(rtc->daylo & 1); rtc->dayhi++; }
                                }
hour_done:
                                ;
                            }
                        }
                    }
                }
            }
        }
    }
}
void snes_spc7110_tick(uint32_t master_clocks) {
    if (!machine.spc7110_rtc_attached) return;
    rtc->tick_acc += (uint64_t)master_clocks * 2097152u;
    while (rtc->tick_acc >= 21477272u) {
        rtc->tick_acc -= 21477272u;
        epson_rtc_tick();
    }
}

static uint8_t epson_rtc_read_reg(uint16_t addr) {
    addr &= 3;
    if (addr == 0) return rtc->chipselect;
    if (addr == 1) {
        if (rtc->chipselect != 1 || !rtc->ready || rtc->state == 3 || rtc->state != 2) return 0;
        rtc->ready = 0; rtc->wait = 8;
        uint8_t v = 0;
        switch (rtc->offset & 15) {
        case 0: v = rtc->secondlo; break;
        case 1: v = (uint8_t)(rtc->secondhi | rtc->batteryfailure << 3); break;
        case 2: v = rtc->minutelo; break;
        case 3: v = (uint8_t)(rtc->minutehi | rtc->resync << 3); break;
        case 4: v = rtc->hourlo; break;
        case 5: v = (uint8_t)(rtc->hourhi | rtc->meridian << 2 | rtc->resync << 3); break;
        case 6: v = rtc->daylo; break;
        case 7: v = (uint8_t)(rtc->dayhi | rtc->dayram << 2 | rtc->resync << 3); break;
        case 8: v = rtc->monthlo; break;
        case 9: v = (uint8_t)(rtc->monthhi | rtc->monthram << 1 | rtc->resync << 3); break;
        case 10: v = rtc->yearlo; break;
        case 11: v = rtc->yearhi; break;
        case 12: v = (uint8_t)(rtc->weekday | rtc->resync << 3); break;
        case 13: {
            const uint8_t readflag = (rtc->irqflag & !rtc->irqmask);
            rtc->irqflag = 0;
            v = (uint8_t)(rtc->hold | rtc->calendar << 1 | readflag << 2 | rtc->roundseconds << 3);
            break;
        }
        case 14: v = (uint8_t)(rtc->irqmask | rtc->irqduty << 1 | rtc->irqperiod << 2); break;
        case 15: v = (uint8_t)(rtc->pause | rtc->stop << 1 | rtc->atime << 2 | rtc->test << 3); break;
        }
        rtc->offset = (uint8_t)((rtc->offset + 1) & 15);
        return v;
    }
    if (addr == 2) return (uint8_t)(rtc->ready << 7);
    return machine.cpu.mdr;
}
static void epson_rtc_write_reg(uint16_t addr, uint8_t data) {
    addr &= 3; data &= 15;
    if (addr == 0) {
        rtc->chipselect = data;
        if (rtc->chipselect != 1) { rtc->state = 0; rtc->offset = 0; rtc->resync = rtc->pause = rtc->test = 0; }
        rtc->ready = 1;
        return;
    }
    if (addr == 1) {
        if (rtc->chipselect != 1 || !rtc->ready) return;
        if (rtc->state == 0) {
            if (data != 0x03 && data != 0x0c) return;
            rtc->state = 1; rtc->ready = 0; rtc->wait = 8; rtc->mdr = data;
        } else if (rtc->state == 1) {
            if (rtc->mdr == 0x03) rtc->state = 3;
            if (rtc->mdr == 0x0c) rtc->state = 2;
            rtc->offset = data; rtc->ready = 0; rtc->wait = 8; rtc->mdr = data;
        } else if (rtc->state == 3) {
            const uint8_t a = rtc->offset & 15;
            switch (a) {
            case 0: rtc->secondlo = data; break;
            case 1: rtc->secondhi = data & 7; rtc->batteryfailure = data >> 3; break;
            case 2: rtc->minutelo = data; break;
            case 3: rtc->minutehi = data & 7; break;
            case 4: rtc->hourlo = data; break;
            case 5: rtc->hourhi = data & 3; rtc->meridian = data >> 2;
                    if (rtc->atime == 1) rtc->meridian = 0;
                    if (rtc->atime == 0) rtc->hourhi &= 1; break;
            case 6: rtc->daylo = data; break;
            case 7: rtc->dayhi = data & 3; rtc->dayram = data >> 2; break;
            case 8: rtc->monthlo = data; break;
            case 9: rtc->monthhi = data & 1; rtc->monthram = data >> 1; break;
            case 10: rtc->yearlo = data; break;
            case 11: rtc->yearhi = data; break;
            case 12: rtc->weekday = data & 7; break;
            case 13: {
                const uint8_t held = rtc->hold;
                rtc->hold = data & 1; rtc->calendar = (data >> 1) & 1; rtc->roundseconds = data >> 3;
                if (held == 1 && rtc->hold == 0 && rtc->holdtick == 1) {
                    rtc->holdtick = 0;
                    rtc->secondlo = (rtc->secondlo + 1) & 15;
                }
                break;
            }
            case 14: rtc->irqmask = data & 1; rtc->irqduty = (data >> 1) & 1; rtc->irqperiod = data >> 2; break;
            case 15:
                rtc->pause = data & 1; rtc->stop = (data >> 1) & 1; rtc->atime = (data >> 2) & 1; rtc->test = data >> 3;
                if (rtc->atime == 1) rtc->meridian = 0;
                if (rtc->atime == 0) rtc->hourhi &= 1;
                if (rtc->pause) rtc->secondlo = rtc->secondhi = 0;
                break;
            }
            rtc->offset = (uint8_t)((rtc->offset + 1) & 15);
            rtc->ready = 0; rtc->wait = 8; rtc->mdr = data;
        }
    }
}
uint8_t snes_epsonrtc_read(uint16_t off) { return epson_rtc_read_reg(off); }
void snes_epsonrtc_write(uint16_t off, uint8_t v) { epson_rtc_write_reg(off, v); }

void snes_spc7110_reset(void) {
    memset(s, 0, sizeof *s);
    s->r4832 = 1; s->r4833 = 2;
    s->dec_bits = 8; s->dec_range = 0; s->dec_input = 0;
    memset(rtc, 0, sizeof *rtc);
    rtc->batteryfailure = 1;
}
