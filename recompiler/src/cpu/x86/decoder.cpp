#include "m0boy/cpu/x86.h"

namespace m0boy::x86 {
namespace {

struct Cursor {
    const uint8_t* image;
    size_t size;
    uint32_t at;
    bool ok = true;
    uint8_t next() {
        if (at >= size) { ok = false; return 0; }
        return image[at++];
    }
    uint16_t word() {
        uint8_t lo = next();
        uint8_t hi = next();
        return (uint16_t)(lo | (hi << 8));
    }
    uint32_t long_word() {
        uint32_t lo = word();
        uint32_t hi = word();
        return lo | (hi << 16);
    }
};

bool string_primitive(uint8_t op) {
    return (op >= 0x6c && op <= 0x6f) ||
           (op >= 0xa4 && op <= 0xaf && op != 0xa8 && op != 0xa9);
}

} // namespace

Flow flow(const Insn& x) {
    if (x.ext) return x.ext_op >= 0x80 && x.ext_op <= 0x8f ? Flow::Jcc : Flow::Next;
    const uint8_t op = x.op;
    if (op >= 0x70 && op <= 0x7f) return Flow::Jcc;
    if (op >= 0xe0 && op <= 0xe3) return Flow::Loop;
    switch (op) {
    case 0xe9: case 0xeb: return Flow::Jmp;
    case 0xea: return Flow::JmpFar;
    case 0xe8: return Flow::Call;
    case 0x9a: return Flow::CallFar;
    case 0xc2: case 0xc3: return Flow::Ret;
    case 0xca: case 0xcb: return Flow::RetFar;
    case 0xcf: return Flow::Iret;
    case 0xcc: case 0xcd: case 0xce: return Flow::Int;
    case 0xf4: return Flow::Halt;
    case 0xff:
        if (x.reg == 2) return Flow::CallInd;
        if (x.reg == 3) return Flow::CallFarInd;
        if (x.reg == 4) return Flow::JmpInd;
        if (x.reg == 5) return Flow::JmpFarInd;
        return Flow::Next;
    default: return Flow::Next;
    }
}

bool decode(const uint8_t* image, size_t size, uint32_t offset, Insn& out, bool flat) {
    out = Insn{};
    out.offset = offset;
    out.flat = flat;
    Cursor c{image, size, offset};
    if (offset >= size) return false;
    unsigned prefixes = 0;
    bool p66 = false, p67 = false;
    for (;;) {
        uint8_t p = c.next();
        if (!c.ok) return false;
        switch (p) {
        case 0x26: out.seg = SEG_ES; ++out.seg_prefixes; break;
        case 0x2e: out.seg = SEG_CS; ++out.seg_prefixes; break;
        case 0x36: out.seg = SEG_SS; ++out.seg_prefixes; break;
        case 0x3e: out.seg = SEG_DS; ++out.seg_prefixes; break;
        case 0x64:
            if (!flat) return false;
            out.seg = SEG_FS; ++out.seg_prefixes; break;
        case 0x65:
            if (!flat) return false;
            out.seg = SEG_GS; ++out.seg_prefixes; break;
        case 0x66:
            if (!flat) return false;
            p66 = true; ++out.op_prefixes; break;
        case 0x67:
            if (!flat) return false;
            p67 = true; ++out.addr_prefixes; break;
        case 0xf0: ++out.lock_prefixes; break;
        case 0xf2: case 0xf3: out.rep = p; break;
        default: out.op = p; goto have_op;
        }
        if (++prefixes == 15) return false;
    }
have_op:;
    if (flat && out.op == 0x0f) {
        uint8_t second = c.next();
        if (!c.ok) return false;
        out.ext = true;
        out.ext_op = second;
    }
    const uint8_t op = out.ext ? out.ext_op : out.op;
    const uint32_t start = offset;
    out.operand32 = flat && !p66;
    out.address32 = flat && !p67;

    if (out.rep && (!out.ext && !string_primitive(out.op))) return false;
    if (!out.ext && string_primitive(out.op)) out.string_op = true;

    auto set_len = [&](unsigned extra) {
        const uint32_t end = c.at + extra;
        if (!c.ok || end > size) return false;
        if (!out.flat && (start & 0xffffu) + (end - start) > 0x10000u) return false;
        out.len = (uint8_t)(end - start);
        return true;
    };
    auto read_bytes = [&](unsigned n) -> bool {
        for (unsigned i = 0; i < n; i++) {
            uint8_t b = c.next();
            if (!c.ok) return false;
            if (out.imm_len < sizeof out.imm) out.imm[out.imm_len++] = b;
        }
        return true;
    };
    auto parse_imm = [&](unsigned n) {
        if (!read_bytes(n)) return false;
        uint32_t v = 0;
        for (unsigned i = 0; i < n && i < 4; i++) v |= (uint32_t)out.imm[i] << (8 * i);
        out.imm_val = v;
        return true;
    };
    auto imm_for = [&](unsigned bytes16) -> unsigned {
        return (out.operand32 && bytes16 == 2) ? 4u : bytes16;
    };

    auto modrm = [&](unsigned imm_n) -> bool {
        out.has_modrm = true;
        out.modrm = c.next();
        if (!c.ok) return false;
        out.mod = out.modrm >> 6;
        out.reg = (out.modrm >> 3) & 7;
        out.rm = out.modrm & 7;
        out.mod_is_reg = out.mod == 3;
        out.direct = false;
        out.has_sib = false;
        if (!out.mod_is_reg) {
            if (out.address32) {
                if (out.rm == 4) {
                    out.has_sib = true;
                    out.sib = c.next();
                    if (!c.ok) return false;
                    out.sib_scale = out.sib >> 6;
                    out.sib_index = (out.sib >> 3) & 7;
                    out.sib_base = out.sib & 7;
                    if (out.mod == 0 && out.sib_base == 5) {
                        uint32_t d = c.long_word();
                        if (!c.ok) return false;
                        out.disp = (int32_t)d;
                    }
                } else if (out.mod == 0 && out.rm == 5) {
                    uint32_t d = c.long_word();
                    if (!c.ok) return false;
                    out.direct = true;
                    out.disp = (int32_t)d;
                    out.addr32 = d;
                    out.addr16 = (uint16_t)d;
                }
                if (out.mod == 1) {
                    uint8_t d = c.next();
                    if (!c.ok) return false;
                    out.disp = (int8_t)d;
                } else if (out.mod == 2) {
                    uint32_t d = c.long_word();
                    if (!c.ok) return false;
                    out.disp = (int32_t)d;
                }
            } else {
                out.direct = out.mod == 0 && out.rm == 6;
                if (out.mod == 1) {
                    uint8_t d = c.next();
                    if (!c.ok) return false;
                    out.disp = (int8_t)d;
                } else if (out.mod == 2 || out.direct) {
                    uint16_t w = c.word();
                    if (!c.ok) return false;
                    out.disp = out.direct ? (int32_t)w : (int32_t)(int16_t)w;
                    if (out.direct) {
                        out.addr16 = w;
                        out.addr32 = w;
                    }
                }
            }
        }
        if (imm_n && !parse_imm(imm_n)) return false;
        return set_len(0);
    };

    /* The 0f map: only the forms the DOS runtime implements. */
    if (out.ext) {
        if (!flat) return false;
        switch (op) {
        case 0x80: case 0x81: case 0x82: case 0x83:
        case 0x84: case 0x85: case 0x86: case 0x87:
        case 0x88: case 0x89: case 0x8a: case 0x8b:
        case 0x8c: case 0x8d: case 0x8e: case 0x8f: {
            unsigned n = imm_for(2);
            if (!parse_imm(n)) return false;
            out.rel = out.operand32 ? (int32_t)out.imm_val : (int32_t)(int16_t)out.imm_val;
            if (!set_len(0)) return false;
            break;
        }
        case 0xa0: case 0xa1: case 0xa8: case 0xa9:
            if (!set_len(0)) return false;
            break;
        case 0xba:
            if (!modrm(1)) return false;
            break;
        case 0x02: case 0x03: case 0x20: case 0x22: case 0x90: case 0x91:
        case 0x92: case 0x93: case 0x94: case 0x95: case 0x96: case 0x97:
        case 0x98: case 0x99: case 0x9a: case 0x9b: case 0x9c: case 0x9d:
        case 0x9e: case 0x9f: case 0xa3: case 0xab: case 0xaf: case 0xb3:
        case 0xb6: case 0xb7: case 0xbb: case 0xbc: case 0xbd: case 0xbe:
        case 0xbf: case 0x01:
            if (!modrm(0)) return false;
            break;
        default:
            return false;
        }
        out.valid = true;
        return true;
    }

    switch (op) {
    /* ALU r/m, r and r, r/m, MOV r/m, TEST, XCHG (00-3b, 84-8b) */
    case 0x00: case 0x01: case 0x02: case 0x03:
    case 0x08: case 0x09: case 0x0a: case 0x0b:
    case 0x10: case 0x11: case 0x12: case 0x13:
    case 0x18: case 0x19: case 0x1a: case 0x1b:
    case 0x20: case 0x21: case 0x22: case 0x23:
    case 0x28: case 0x29: case 0x2a: case 0x2b:
    case 0x30: case 0x31: case 0x32: case 0x33:
    case 0x38: case 0x39: case 0x3a: case 0x3b:
        if (!modrm(0)) return false;
        break;
    case 0x84: case 0x85: case 0x86: case 0x87:
    case 0x88: case 0x89: case 0x8a: case 0x8b:
        if (!modrm(0)) return false;
        break;
    case 0x8c: case 0x8e:
        if (!modrm(0)) return false;
        if (out.reg >= (flat ? 6u : 4u) || (op == 0x8e && out.reg == 1)) return false;
        break;
    case 0x8d: case 0xc4: case 0xc5:
        if (!modrm(0)) return false;
        if (out.mod_is_reg) return false;
        break;
    case 0x8f:
        if (!modrm(0)) return false;
        if (out.reg != 0) return false;
        break;
    case 0xc6: case 0xc7:
        if (!modrm(op == 0xc7 ? imm_for(2) : 1)) return false;
        if (out.reg != 0) return false;
        break;
    case 0x80: case 0x82:
        if (!modrm(1)) return false;
        break;
    case 0x81:
        if (!modrm(imm_for(2))) return false;
        break;
    case 0x83:
        if (!modrm(1)) return false;
        break;
    case 0xd0: case 0xd1: case 0xd2: case 0xd3:
        if (!modrm(0)) return false;
        if (((out.modrm >> 3) & 7) == 6) return false;
        break;
    case 0xc0: case 0xc1:
        if (!modrm(1)) return false;
        if (((out.modrm >> 3) & 7) == 6) return false;
        break;
    case 0xf6: case 0xf7:
        if (!modrm(0)) return false;
        if (out.reg == 1) return false;
        if (out.reg == 0 && !parse_imm(op == 0xf7 ? imm_for(2) : 1)) return false;
        if (!set_len(0)) return false;
        break;
    case 0xfe:
        if (!modrm(0)) return false;
        if (out.reg > 1) return false;
        break;
    case 0xff:
        if (!modrm(0)) return false;
        if (out.reg == 7) return false;
        if ((out.reg == 3 || out.reg == 5) && out.mod_is_reg) return false;
        break;
    case 0x62:
        if (!modrm(0)) return false;
        if (out.mod_is_reg) return false;
        break;
    case 0x69:
        if (!modrm(op == 0x69 ? imm_for(2) : 1)) return false;
        break;
    case 0x6b:
        if (!modrm(1)) return false;
        break;

    /* ALU AL/AX, imm and TEST AL/AX, imm */
    case 0x04: case 0x0c: case 0x14: case 0x1c:
    case 0x24: case 0x2c: case 0x34: case 0x3c:
    case 0xa8:
        if (!parse_imm(1) || !set_len(0)) return false;
        break;
    case 0x05: case 0x0d: case 0x15: case 0x1d:
    case 0x25: case 0x2d: case 0x35: case 0x3d:
    case 0xa9:
        if (!parse_imm(imm_for(2)) || !set_len(0)) return false;
        break;

    /* segment pushes/pops, decimal adjusts, inc/dec, push/pop, xchg ax,
     * cbw/cwd, pushf/popf/sahf/lahf, flag ops, simple string ops,
     * xlat/salc, wait, leave, int3/into, iret/ret/retf */
    case 0x06: case 0x07: case 0x0e: case 0x16: case 0x17:
    case 0x1e: case 0x1f:
    case 0x27: case 0x2f: case 0x37: case 0x3f:
    case 0x40: case 0x41: case 0x42: case 0x43:
    case 0x44: case 0x45: case 0x46: case 0x47:
    case 0x48: case 0x49: case 0x4a: case 0x4b:
    case 0x4c: case 0x4d: case 0x4e: case 0x4f:
    case 0x50: case 0x51: case 0x52: case 0x53:
    case 0x54: case 0x55: case 0x56: case 0x57:
    case 0x58: case 0x59: case 0x5a: case 0x5b:
    case 0x5c: case 0x5d: case 0x5e: case 0x5f:
    case 0x60: case 0x61:
    case 0x6c: case 0x6d: case 0x6e: case 0x6f:
    case 0x90: case 0x91: case 0x92: case 0x93:
    case 0x94: case 0x95: case 0x96: case 0x97:
    case 0x98: case 0x99: case 0x9b:
    case 0x9c: case 0x9d: case 0x9e: case 0x9f:
    case 0xa4: case 0xa5: case 0xa6: case 0xa7:
    case 0xaa: case 0xab: case 0xac: case 0xad:
    case 0xae: case 0xaf:
    case 0xc3: case 0xcb: case 0xcf: case 0xc9:
    case 0xcc: case 0xce:
    case 0xd6: case 0xd7:
    case 0xec: case 0xed: case 0xee: case 0xef:
    case 0xf4: case 0xf5:
    case 0xf8: case 0xf9: case 0xfa: case 0xfb:
    case 0xfc: case 0xfd:
        if (!set_len(0)) return false;
        break;
    case 0x64: case 0x65: case 0x66: case 0x67:
        return false;

    /* push imm, relative branches, moffs, mov immediates, enter, int,
     * aam/aad, loop/jcxz, port imm, call/jmp rel, far transfers */
    case 0x68: if (!parse_imm(imm_for(2)) || !set_len(0)) return false; break;
    case 0x6a: if (!parse_imm(1) || !set_len(0)) return false; break;
    case 0x70: case 0x71: case 0x72: case 0x73:
    case 0x74: case 0x75: case 0x76: case 0x77:
    case 0x78: case 0x79: case 0x7a: case 0x7b:
    case 0x7c: case 0x7d: case 0x7e: case 0x7f:
    case 0xe0: case 0xe1: case 0xe2: case 0xe3:
    case 0xeb: {
        if (!parse_imm(1) || !set_len(0)) return false;
        out.rel = (int8_t)out.imm[0];
        break;
    }
    case 0xa0: case 0xa1: case 0xa2: case 0xa3: {
        unsigned n = out.address32 ? 4u : 2u;
        if (!parse_imm(n) || !set_len(0)) return false;
        out.addr16 = (uint16_t)out.imm_val;
        out.addr32 = out.imm_val;
        break;
    }
    case 0xb0: case 0xb1: case 0xb2: case 0xb3:
    case 0xb4: case 0xb5: case 0xb6: case 0xb7:
        if (!parse_imm(1) || !set_len(0)) return false;
        break;
    case 0xb8: case 0xb9: case 0xba: case 0xbb:
    case 0xbc: case 0xbd: case 0xbe: case 0xbf:
        if (!parse_imm(imm_for(2)) || !set_len(0)) return false;
        break;
    case 0xc2: case 0xca:
        if (!parse_imm(2) || !set_len(0)) return false;
        break;
    case 0xc8:
        if (!parse_imm(3) || !set_len(0)) return false;
        break;
    case 0xcd:
        if (!parse_imm(1) || !set_len(0)) return false;
        break;
    case 0xd4: case 0xd5:
        if (!parse_imm(1) || !set_len(0)) return false;
        break;
    case 0xe4: case 0xe5: case 0xe6: case 0xe7:
        if (!parse_imm(1) || !set_len(0)) return false;
        break;
    case 0xe8: case 0xe9: {
        if (!parse_imm(imm_for(2)) || !set_len(0)) return false;
        out.rel = out.operand32 ? (int32_t)out.imm_val : (int32_t)(int16_t)out.imm_val;
        break;
    }
    case 0x9a: case 0xea: {
        unsigned n = out.operand32 ? 6u : 4u;
        if (!parse_imm(n) || !set_len(0)) return false;
        if (out.operand32) {
            out.far_offset32 = out.imm_val;
            out.far_off = (uint16_t)out.far_offset32;
            out.far_seg = (uint16_t)(out.imm[4] | (out.imm[5] << 8));
        } else {
            out.far_off = (uint16_t)(out.imm[0] | (out.imm[1] << 8));
            out.far_seg = (uint16_t)(out.imm[2] | (out.imm[3] << 8));
        }
        out.addr16 = out.far_off;
        break;
    }
    default:
        return false;
    }
    out.valid = true;
    return true;
}

} // namespace m0boy::x86
