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

enum SegReg : uint8_t { SEG_ES = 0, SEG_CS = 1, SEG_SS = 2, SEG_DS = 3, SEG_FS = 4, SEG_GS = 5 };

/* A decoded instruction.  `len` covers the prefixes and the whole
 * instruction; `offset` is where its first prefix byte sits. */
struct Insn {
    uint32_t offset = 0;
    uint8_t len = 0;
    uint8_t op = 0;
    uint8_t rep = 0;              /* 0, 0xf2 or 0xf3 (the last one wins) */
    int8_t seg = -1;              /* segment override 0..5, -1 none */
    uint8_t seg_prefixes = 0;
    uint8_t lock_prefixes = 0;
    uint8_t op_prefixes = 0;      /* 0x66 operand-size overrides */
    uint8_t addr_prefixes = 0;    /* 0x67 address-size overrides */
    bool flat = false;            /* decoded for the 32-bit flat DOS mode */
    bool operand32 = false;       /* effective operand size (16 / 32) */
    bool address32 = false;       /* effective address size (16 / 32) */

    bool has_modrm = false;
    bool mod_is_reg = false;
    uint8_t modrm = 0, mod = 0, reg = 0, rm = 0;
    int32_t disp = 0;             /* ModRM memory displacement (signed or 0..UINT32_MAX) */
    bool direct = false;          /* mod 0 rm 6 (16-bit) / rm 5 (32-bit): absolute offset */
    bool has_sib = false;         /* 32-bit ModRM with SIB */
    uint8_t sib = 0, sib_scale = 0, sib_index = 0, sib_base = 0;

    uint8_t imm[8] = {0, 0, 0, 0, 0, 0, 0, 0};
    uint8_t imm_len = 0;
    uint32_t imm_val = 0;         /* little-endian imm bytes, up to 32 bits */
    uint16_t addr16 = 0;          /* 16-bit moffs address / absolute direct operand */
    uint32_t addr32 = 0;          /* 32-bit moffs / absolute direct operand */

    int32_t rel = 0;              /* relative branch/call displacement */
    uint16_t far_off = 0, far_seg = 0;   /* 16:16 far pointer */
    uint32_t far_offset32 = 0;    /* 16:32 far pointer */

    bool ext = false;             /* 0f-prefixed opcode */
    uint8_t ext_op = 0;           /* second opcode byte */

    bool valid = false;           /* a supported form whose bytes fit */
    bool string_op = false;       /* one of the string primitives */
};

/* What an instruction does to the control flow, shared by the translators.
 * RET/CALL/JMP are named by form; each translator decides what it follows. */
enum class Flow : uint8_t {
    Next, Jcc, Loop, Jmp, JmpFar, JmpInd, JmpFarInd, Call, CallFar, CallInd, CallFarInd,
    Ret, RetFar, Iret, Int, Halt
};
Flow flow(const Insn& x);

/* FLAGS bits that condition `code` of Jcc / SETcc reads. */
inline uint16_t cond_flags(unsigned code) {
    static const uint16_t reads[8] = {2048, 1, 64, 1 | 64, 128, 4, 128 | 2048, 64 | 128 | 2048};
    return reads[(code >> 1) & 7u];
}

/* `flat` selects the DOS 32-bit protected flat mode (prefixes 66/67/64/65,
 * 32-bit ModRM/SIB/displacements/immediates and the 0f subset); without it
 * the decoder keeps the V30MZ's 16-bit forms. */

/* Decode one instruction at `offset` in `image` (the image's bytes are
 * read at their offsets; an instruction never crosses a 64 KiB bank in
 * this decoder's caller). */
bool decode(const uint8_t* image, size_t size, uint32_t offset, Insn& out, bool flat = false);

} // namespace m0boy::x86
