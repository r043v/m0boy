/* Table-driven tests for the shared 16-bit / flat-32-bit x86 decoder.
 * The 16-bit rows pin what the WonderSwan emitter already consumed; the
 * flat rows pin the DOS 386 forms (prefixes 66/67/64/65, SIB, disp32,
 * imm32, rel32, far 16:32 and the 0f subset of the runtime). */
#include "m0boy/cpu/x86.h"
#include <cstdint>
#include <iostream>
#include <stdexcept>
#include <vector>

using m0boy::x86::Insn;

static void require(bool value, const char* message) {
    if (!value) throw std::runtime_error(message);
}

static Insn decode(const std::vector<uint8_t>& bytes, bool flat, uint32_t offset = 0) {
    std::vector<uint8_t> image(offset + bytes.size(), 0x90);
    for (size_t i = 0; i < bytes.size(); i++) image[offset + i] = bytes[i];
    Insn out;
    const bool ok = m0boy::x86::decode(image.data(), image.size(), offset, out, flat);
    if (!ok || !out.valid) {
        std::cerr << "decode failed for flat=" << flat << " offset=" << offset << " bytes=";
        for (uint8_t b : bytes) std::cerr << std::hex << (unsigned)b << ' ';
        std::cerr << std::dec << '\n';
    }
    require(ok && out.valid, "x86 decoder refused a supported form");
    return out;
}

static void refuse(const std::vector<uint8_t>& bytes, bool flat, uint32_t offset = 0) {
    std::vector<uint8_t> image(offset + bytes.size(), 0x90);
    for (size_t i = 0; i < bytes.size(); i++) image[offset + i] = bytes[i];
    Insn out;
    require(!m0boy::x86::decode(image.data(), image.size(), offset, out, flat),
            "x86 decoder accepted an unsupported form");
}

int main() {
    try {
        /* ---- legacy 16-bit V30MZ forms (unchanged) ---- */
        Insn i = decode({0x8b, 0x46, 0x02}, false);
        require(i.len == 3 && !i.flat && !i.operand32 && !i.address32 &&
                    i.mod == 1 && i.reg == 0 && i.rm == 6 && i.disp == 2,
                "16-bit ModRM disp8");
        i = decode({0x8b, 0x06, 0x00, 0x32}, false);
        require(i.len == 4 && i.direct && i.disp == 0x3200 && i.addr16 == 0x3200,
                "16-bit direct disp16");
        i = decode({0xc7, 0x06, 0x00, 0x30, 0x34, 0x12}, false);
        require(i.len == 6 && i.imm_len == 2 && i.imm_val == 0x1234,
                "16-bit mov word [disp16],imm16");
        i = decode({0xe8, 0x02, 0x00}, false);
        require(i.len == 3 && i.rel == 2, "16-bit call rel16");
        i = decode({0x9a, 0x00, 0x00, 0x00, 0xf0}, false);
        require(i.len == 5 && i.far_off == 0 && i.far_seg == 0xf000, "16:16 far call");
        i = decode({0xf3, 0xa4}, false);
        require(i.len == 2 && i.rep == 0xf3 && i.string_op, "16-bit rep movsb");
        for (uint8_t p : {0x66, 0x67, 0x64, 0x65}) {
            refuse({p, 0xb8, 0x34, 0x12}, false);
        }
        refuse({0x0f, 0x84, 0, 0}, false);
        refuse({0xb8, 0x05, 0x00}, false, 0xffff); /* 64 KiB bank boundary kept */

        /* ---- flat 32-bit forms ---- */
        i = decode({0xb8, 0x78, 0x56, 0x34, 0x12}, true);
        require(i.len == 5 && i.operand32 && i.imm_len == 4 && i.imm_val == 0x12345678,
                "32-bit mov eax,imm32");
        i = decode({0x66, 0xb8, 0x34, 0x12}, true);
        require(i.len == 4 && !i.operand32 && i.op_prefixes == 1 && i.imm_len == 2 &&
                    i.imm_val == 0x1234, "66 mov ax,imm16");
        i = decode({0x67, 0x8d, 0x06, 0x34, 0x12}, true);
        require(i.len == 5 && i.operand32 && !i.address32 && i.addr_prefixes == 1 &&
                    i.direct && i.disp == 0x1234, "67 lea eax,[disp16]");
        i = decode({0x67, 0xb8, 0x34, 0x12, 0x00, 0x00}, true);
        require(i.len == 6 && i.operand32 && !i.address32, "67 does not change operand size");

        i = decode({0x8b, 0x5c, 0x8e, 0x08}, true);
        require(i.len == 4 && i.address32 && i.has_sib && i.sib_scale == 2 &&
                    i.sib_index == 1 && i.sib_base == 6 && i.mod == 1 && i.disp == 8,
                "mov ebx,[esi+ecx*4+8] SIB");
        i = decode({0x89, 0x5c, 0x48, 0x04}, true);
        require(i.len == 4 && i.mod == 1 && i.reg == 3 && i.rm == 4 && i.has_sib &&
                    i.sib == 0x48 && i.sib_scale == 1 && i.sib_index == 1 &&
                    i.sib_base == 0 && i.disp == 4, "mov [eax+ecx*2+4],ebx SIB");
        i = decode({0x8b, 0x05, 0x78, 0x56, 0x34, 0x12}, true);
        require(i.len == 6 && i.mod == 0 && i.rm == 5 && i.direct &&
                    (uint32_t)i.disp == 0x12345678 && i.addr32 == 0x12345678,
                "mov eax,[disp32]");
        i = decode({0xff, 0x04, 0x25, 0x00, 0x00, 0x02, 0x00}, true);
        require(i.len == 7 && i.has_sib && i.sib_base == 5 && i.mod == 0 &&
                    i.sib_index == 4 && i.sib_base == 5 && (uint32_t)i.disp == 0x20000,
                "inc dword [disp32] through SIB base5");
        i = decode({0x8b, 0x44, 0x24, 0x08}, true);
        require(i.len == 4 && i.has_sib && i.sib_base == 4 && i.disp == 8,
                "mov eax,[esp+8]");
        i = decode({0x8b, 0x84, 0x8d, 0x78, 0x56, 0x34, 0x12}, true);
        require(i.len == 7 && i.mod == 2 && i.has_sib && i.sib_scale == 2 &&
                    i.sib_index == 1 && i.sib_base == 5 && i.disp == 0x12345678,
                "mod2 SIB disp32");

        i = decode({0x81, 0xc0, 0x78, 0x56, 0x34, 0x12}, true);
        require(i.len == 6 && i.modrm == 0xc0 && i.reg == 0 && i.imm_len == 4 &&
                    i.imm_val == 0x12345678, "81 add eax,imm32");
        i = decode({0x66, 0x81, 0xc0, 0x34, 0x12}, true);
        require(i.len == 5 && !i.operand32 && i.imm_len == 2 && i.imm_val == 0x1234,
                "66 81 add ax,imm16");
        i = decode({0xc7, 0x05, 0x12, 0x00, 0x02, 0x00, 0xef, 0xbe, 0xad, 0xde}, true);
        require(i.len == 10 && i.direct && (uint32_t)i.disp == 0x20012 &&
                    i.imm_len == 4 && i.imm_val == 0xdeadbeef,
                "c7 mov dword [disp32],imm32");
        i = decode({0xf7, 0x05, 0x00, 0x00, 0x02, 0x00, 0x0f, 0x0f, 0x0f, 0x0f}, true);
        require(i.len == 10 && i.reg == 0 && (uint32_t)i.disp == 0x20000 &&
                    i.imm_val == 0x0f0f0f0f, "f7 /0 test dword [disp32],imm32");
        i = decode({0x69, 0x1d, 0x00, 0x31, 0x00, 0x00, 0x10, 0x00, 0x00, 0x00}, true);
        require(i.len == 10 && i.reg == 3 && (uint32_t)i.disp == 0x3100 &&
                    i.imm_val == 0x10, "69 imul ebx,[disp32],imm32");

        i = decode({0x0f, 0x84, 0x00, 0x01, 0x00, 0x00}, true);
        require(i.len == 6 && i.ext && i.ext_op == 0x84 && i.rel == 0x100,
                "0f 84 jz rel32");
        i = decode({0x66, 0x0f, 0x84, 0x10, 0x00}, true);
        require(i.len == 5 && i.ext && !i.operand32 && i.rel == 0x10, "66 0f 84 jz rel16");
        i = decode({0x0f, 0xb6, 0x06}, true);
        require(i.len == 3 && i.ext && i.ext_op == 0xb6 && i.modrm == 0x06 &&
                    i.mod == 0 && i.rm == 6, "0f b6 movzx eax,[esi]");
        i = decode({0x0f, 0xbf, 0x7e, 0x02}, true);
        require(i.len == 4 && i.ext_op == 0xbf && i.mod == 1 && i.reg == 7 &&
                    i.rm == 6 && i.disp == 2, "0f bf movsx edi,word [esi+2]");
        i = decode({0x0f, 0xaf, 0x1d, 0x00, 0x31, 0x00, 0x00}, true);
        require(i.len == 7 && i.ext_op == 0xaf && i.direct && i.disp == 0x3100,
                "0f af imul ebx,[disp32]");
        i = decode({0x0f, 0xba, 0xe3, 0x05}, true);
        require(i.len == 4 && i.ext_op == 0xba && i.reg == 4 && i.rm == 3 &&
                    i.imm_val == 5, "0f ba bt ebx,5");
        i = decode({0x0f, 0x94, 0xc0}, true);
        require(i.len == 3 && i.ext_op == 0x94 && i.modrm == 0xc0, "0f 94 setz al");
        i = decode({0x0f, 0x22, 0xc0}, true);
        require(i.len == 3 && i.ext_op == 0x22 && i.reg == 0 && i.rm == 0,
                "0f 22 mov cr0,eax");
        i = decode({0x0f, 0x01, 0x15, 0x50, 0x00, 0x00, 0x00}, true);
        require(i.len == 7 && i.ext_op == 0x01 && i.reg == 2 && i.direct &&
                    i.disp == 0x50, "0f 01 lgdt [disp32]");
        i = decode({0x0f, 0xa0}, true);
        require(i.len == 2 && i.ext_op == 0xa0, "0f a0 push fs");
        i = decode({0x0f, 0xa9}, true);
        require(i.len == 2 && i.ext_op == 0xa9, "0f a9 pop gs");
        i = decode({0x0f, 0x03, 0x06}, true);
        require(i.len == 3 && i.ext_op == 0x03 && i.mod == 0 && i.rm == 6,
                "0f 03 lar eax,[esi]");
        refuse({0x0f, 0x0b}, true);       /* ud2 stays with the interpreter */
        refuse({0x0f, 0x1f, 0x00}, true); /* nop r/m not in the runtime subset */

        i = decode({0x64, 0xa1, 0x10, 0x00, 0x00, 0x00}, true);
        require(i.len == 6 && i.seg == m0boy::x86::SEG_FS && i.imm_len == 4 &&
                    i.addr32 == 0x10, "64 mov eax,fs:[moffs32]");
        i = decode({0x65, 0x8b, 0x00}, true);
        require(i.len == 3 && i.seg == m0boy::x86::SEG_GS, "65 gs override");
        i = decode({0x9a, 0x00, 0x00, 0x00, 0x00, 0x08, 0x00}, true);
        require(i.len == 7 && i.operand32 && i.far_offset32 == 0 && i.far_seg == 8,
                "16:32 far call");
        i = decode({0x66, 0x9a, 0x34, 0x12, 0x08, 0x00}, true);
        require(i.len == 6 && !i.operand32 && i.far_off == 0x1234 && i.far_seg == 8,
                "66 16:16 far call");
        i = decode({0xe8, 0xf0, 0xff, 0xff, 0xff}, true);
        require(i.len == 5 && i.rel == -16, "call rel32 negative");
        i = decode({0x66, 0xe8, 0xf0, 0xff}, true);
        require(i.len == 4 && i.rel == -16, "66 call rel16 signed");
        i = decode({0xb8, 0x05, 0x00, 0x00, 0x00}, true, 0xffff);
        require(i.len == 5, "flat mode crosses the 64 KiB boundary");
        refuse({0x0f, 0x84, 0x00, 0x01, 0x00, 0x00}, false);
        std::cout << "x86 decoder ok\n";
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
