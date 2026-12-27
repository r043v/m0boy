/* 16-bit x86 / V30MZ decoder shared by the recompilers.
 *
 * The WonderSwan (V30MZ) and a future DOS target execute the same 16-bit
 * real-mode encodings.  This decoder turns the bytes at a ROM/image offset
 * into the fields the emitter needs: prefixes, ModRM memory operand,
 * immediates, relative and far transfers, with the V30MZ's supported forms
 * (the raw x86 shape; the runtime's cycle counts and semantic restrictions
 * stay with the emitter).  It is deliberately independent of any cartridge
 * or bus. */
#pragma once

#include <cstddef>
#include <cstdint>

namespace m0boy::x86 {

enum SegReg : uint8_t { SEG_ES = 0, SEG_CS = 1, SEG_SS = 2, SEG_DS = 3 };

/* A decoded instruction.  `len` covers the prefixes and the whole
 * instruction; `offset` is where its first prefix byte sits. */
struct Insn {
    uint32_t offset = 0;
    uint8_t len = 0;
    uint8_t op = 0;
    uint8_t rep = 0;              /* 0, 0xf2 or 0xf3 (the last one wins) */
    int8_t seg = -1;              /* segment override 0..3, -1 none */
    uint8_t seg_prefixes = 0;
    uint8_t lock_prefixes = 0;

    bool has_modrm = false;
    bool mod_is_reg = false;
    uint8_t modrm = 0, mod = 0, reg = 0, rm = 0;
    int32_t disp = 0;             /* ModRM memory displacement (signed or 0..65535) */
    bool direct = false;          /* mod 0 rm 6: the disp is the absolute offset */

    uint8_t imm[4] = {0, 0, 0, 0};
    uint8_t imm_len = 0;
    uint32_t imm_val = 0;         /* little-endian imm bytes, up to 16 bits (or 3 raw for ENTER) */
    uint16_t addr16 = 0;          /* moffs address / absolute direct operand */

    int32_t rel = 0;              /* relative branch/call displacement */
    uint16_t far_off = 0, far_seg = 0;

    bool valid = false;           /* a supported V30MZ form whose bytes fit */
    bool string_op = false;       /* one of the string primitives */
};

/* Decode one instruction at `offset` in `image` (the image's bytes are
 * read at their offsets; an instruction never crosses a 64 KiB bank in
 * this decoder's caller). */
bool decode(const uint8_t* image, size_t size, uint32_t offset, Insn& out);

} // namespace m0boy::x86
