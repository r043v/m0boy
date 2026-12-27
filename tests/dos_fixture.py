"""Synthetic flat LE/DPMI DOS program for the DOS recompiler tests (no ROM data).

The program lives in one 32-bit code object (base 0x10000), one data object
(base 0x20000, 0x1000 bytes) and one stack object (base 0x30000, 0x1000 bytes).
It exercises 32-bit ModRM/SIB, calls, conditional branches, flags, a REP
string copy, real I/O ports and INT 10h/INT 21h services.  Nothing here comes
from a game: every byte is generated below."""
import struct


class Asm:
    def __init__(self, origin):
        self.origin = origin
        self.b = bytearray()
        self.labels = {}
        self.fix = []
        self.starts = []

    def here(self):
        return self.origin + len(self.b)

    def label(self, name):
        self.labels[name] = self.here()

    def e(self, *parts):
        self.starts.append(self.here())
        for p in parts:
            if isinstance(p, int):
                p = bytes([p])
            self.b += p

    def u32(self, v):
        return struct.pack("<I", v & 0xFFFFFFFF)

    def i32(self, v):
        return struct.pack("<i", v)

    def rel32(self, op, label):
        self.starts.append(self.here())
        self.b += bytes([op]) + b"\0\0\0\0"
        self.fix.append((self.here(), "rel32", label, len(self.b) - 4))

    def rel8(self, op, label):
        self.starts.append(self.here())
        self.b += bytes([op]) + b"\0"
        self.fix.append((self.here(), "rel8", label, len(self.b) - 1))

    def abs32(self, op, modrm, label):
        """opcode with mod=0 rm=5 disp32 pointing at a label"""
        self.starts.append(self.here())
        self.b += bytes([op, modrm]) + b"\0\0\0\0"
        self.fix.append((self.here(), "abs32", label, len(self.b) - 4))

    def resolve(self):
        for pos, kind, label, slot in self.fix:
            target = self.labels[label]
            if kind == "rel32":
                rel = target - (self.origin + slot + 4)
                self.b[slot:slot + 4] = struct.pack("<i", rel)
            elif kind == "rel8":
                rel = target - (self.origin + slot + 1)
                assert -128 <= rel <= 127, (label, rel)
                self.b[slot] = rel & 0xFF
            elif kind == "abs32":
                self.b[slot:slot + 4] = struct.pack("<I", target)
        return bytes(self.b)


def assemble(loop_count=100):
    """Clean assembly of the synthetic program."""
    a = Asm(0x10000)
    DATA = 0x20000
    VIDEO = 0xA0000

    a.e(0xB8, a.u32(0x0013), 0xCD, 0x10)             # mov eax,13h; int 10h
    a.e(0xBA, a.u32(0x3C8))                          # mov edx,3c8h
    a.e(0xB0, 0x01, 0xEE)                            # mov al,1; out dx,al (index)
    a.e(0xBA, a.u32(0x3C9))                          # mov edx,3c9h
    a.e(0xB0, 0x3F, 0xEE, 0xB0, 0x20, 0xEE, 0xB0, 0x00, 0xEE)
    a.e(0xC6, 0x05, a.u32(VIDEO), 0x01)              # mov byte [0xa0000],1
    a.e(0xC6, 0x05, a.u32(VIDEO + 321), 0x01)

    a.e(0xFC)                                        # cld
    a.e(0xB8, a.u32(0))                              # mov eax,0
    a.e(0xB9, a.u32(loop_count))                     # mov ecx,loop_count
    a.e(0xBE, a.u32(DATA))                           # mov esi,data
    a.label("loop")
    a.e(0x01, 0xC8)                                  # add eax,ecx
    a.e(0x89, 0x46, 0x04)                            # mov [esi+4],eax
    a.e(0x83, 0xE8, 0x03)                            # sub eax,3
    a.e(0xFF, 0x04, 0x25, a.u32(DATA))               # inc dword [DATA] (SIB abs, no index)
    a.e(0x49)                                        # dec ecx
    a.rel8(0x75, "loop")                             # jnz loop

    # call/ret, SIB indexed read, LEA, MOVZX/MOVSX, push/pop
    a.rel32(0xE8, "func")
    a.e(0xBB, a.u32(0x1234))
    a.e(0x8B, 0x5C, 0x8E, 0x08)                      # mov ebx,[esi+ecx*4+8]
    a.e(0x8D, 0x54, 0x5B, 0x01)                      # lea edx,[ebx+ebx*2+1]
    a.e(0x0F, 0xB6, 0x06)                            # movzx eax,byte [esi]
    a.e(0x0F, 0xBF, 0x7E, 0x02)                      # movsx edi,word [esi+2]
    a.e(0x52, 0x5D)                                  # push edx; pop ebp
    a.e(0x83, 0xFA, 0x2A)                            # cmp edx,42
    a.rel8(0x75, "alt")                              # jne alt
    a.e(0xC6, 0x05, a.u32(0x20010), 0x5A)            # mov byte [0x20010],0x5a
    a.label("alt")
    a.e(0xC7, 0x05, a.u32(0x20012), a.u32(0xDEADBEEF))  # mov dword [0x20012],imm32

    # REP MOVSB copy 8 bytes (fallback interpreter); load the flat data
    # selector into ES since dos_services_start leaves the PSP selector there.
    a.e(0x66, 0xB8, 0x10, 0x00, 0x8E, 0xC0)
    a.e(0xBE, a.u32(0x20020), 0xBF, a.u32(0x20030), 0xB9, a.u32(8))
    a.e(0xF3, 0xA4)

    # Test instructions the emitter intentionally leaves to the interpreter
    # through the shared decoder: 16-bit prefix, 0f Jcc, x87.  They run on
    # the oracle path and must keep the same state.
    a.e(0x66, 0xB8, 0x34, 0x12)                      # mov ax,1234h
    a.e(0x66, 0x83, 0xC0, 0x02)                      # add ax,2
    a.starts.append(a.here())
    a.b += bytes([0x0F, 0x84]) + b"\0\0\0\0"
    a.fix.append((a.here(), "rel32", "after_jz", len(a.b) - 4))
    a.label("after_jz")

    a.e(0xB8, a.u32(0x4C00), 0xCD, 0x21)             # mov eax,4c00h; int 21h
    a.label("func")
    a.e(0xB8, a.u32(0x01020304))
    a.e(0x31, 0xD2)                                  # xor edx,edx
    a.e(0xC3)                                        # ret
    return a.resolve(), a.labels, a.starts


def build_le(code, code_base=0x10000, data_base=0x20000, data_size=0x1000,
             stack_base=0x30000, stack_size=0x1000):
    """A minimal flat LE image accepted by targets/dos/runtime/dos_le.c."""
    page = 0x1000
    objs = [("code", code_base, bytes(code)),
            ("data", data_base, b"\0" * data_size),
            ("stack", stack_base, b"\0" * stack_size)]
    pages = []
    obj_entries = []
    for name, base, data in objs:
        assert len(data) % page == 0 or name == "code"
        size = (len(data) + page - 1) & ~(page - 1)
        payload = data + b"\0" * (size - len(data))
        first = len(pages) + 1
        count = size // page
        for i in range(count):
            pages.append(payload[i * page:(i + 1) * page])
        obj_entries.append((size, base, 1, first, count))
    header = 0x40
    obj_off = 0x100
    map_off = obj_off + 24 * len(objs)
    fixpages_off = map_off + 4 * len(pages)
    fixsize_off = fixpages_off + 4 * (len(pages) + 1)
    data_off = 0x300
    # fixup page table: every page empty; last entry = total fixup bytes = 0
    out = bytearray(data_off)
    # MZ stub
    out[0:2] = b"MZ"
    struct.pack_into("<I", out, 60, header)
    # LE header
    out[header:header + 4] = b"LE\0\0"
    struct.pack_into("<H", out, header + 8, 2)         # word at +8 must be 2
    struct.pack_into("<I", out, header + 0x14, len(pages))
    struct.pack_into("<I", out, header + 0x18, 1)      # code object
    struct.pack_into("<I", out, header + 0x1c, 0)      # IP = code base
    struct.pack_into("<I", out, header + 0x20, 3)      # stack object
    struct.pack_into("<I", out, header + 0x24, stack_size - 4)  # SP
    struct.pack_into("<I", out, header + 0x28, page)
    struct.pack_into("<I", out, header + 0x2c, 0)      # tail bytes (exact pages)
    struct.pack_into("<I", out, header + 0x40, obj_off - header)
    struct.pack_into("<I", out, header + 0x44, len(objs))
    struct.pack_into("<I", out, header + 0x48, map_off - header)
    struct.pack_into("<I", out, header + 0x68, fixpages_off - header)
    struct.pack_into("<I", out, header + 0x6c, fixsize_off - header)
    struct.pack_into("<I", out, header + 0x74, 0)
    struct.pack_into("<I", out, header + 0x80, data_off)
    for i, (size, base, flags, first, count) in enumerate(obj_entries):
        o = obj_off + 24 * i
        struct.pack_into("<6I", out, o, size, base, flags, first, count, 0)
    for i in range(len(pages)):
        disk = i + 1
        out[map_off + 4 * i:map_off + 4 * i + 4] = bytes(
            [(disk >> 16) & 0xFF, (disk >> 8) & 0xFF, disk & 0xFF, 0])
    for i in range(len(pages) + 1):
        struct.pack_into("<I", out, fixpages_off + 4 * i, 0)
    out += b"".join(pages)
    return bytes(out)


def fixture(loop_count=100):
    code, _, _ = assemble(loop_count)
    return build_le(code)


def fixture_with_starts(loop_count=100):
    """The LE image and the file offsets of its instruction heads."""
    code, _, starts = assemble(loop_count)
    le = build_le(code)
    file_starts = [0x300 + (s - 0x10000) for s in starts]
    return le, sorted(set(file_starts))


if __name__ == "__main__":
    import sys
    target = sys.argv[1] if len(sys.argv) > 1 else "DOSFIX.EXE"
    open(target, "wb").write(fixture())
