"""Synthetic WonderSwan cartridge for recompiler tests (no ROM data)."""
import struct

class Asm:
    def __init__(self):
        self.b = bytearray()
        self.labels = {}
        self.fix = []  # (pos, kind, label, extra)
        self.starts = []
    def here(self): return len(self.b)
    def label(self, name): self.labels[name] = len(self.b)
    def pad_to(self, at):
        if len(self.b) < at: self.b += b'\xFF' * (at - len(self.b))
    def e(self, *parts, start=True):
        for p in parts:
            if isinstance(p, int): p = bytes([p])
            if start:
                self.starts.append(len(self.b)); start = False
            self.b += p
    def w(self, v): return bytes([v & 0xFF, (v >> 8) & 0xFF])
    def lw(self, v): return bytes([v & 0xFF, (v >> 8) & 0xFF])
    def rel8(self, op, label, extra=b''):
        pos = len(self.b); self.starts.append(pos)
        self.b += bytes([op])
        self.b += extra
        self.fix.append((len(self.b), 'r8', label, None))
        self.b += b'\x00'
    def rel16(self, op, label):
        pos = len(self.b); self.starts.append(pos)
        self.b += bytes([op]); self.fix.append((len(self.b), 'r16', label, None)); self.b += b'\x00\x00'
    def imm_label16(self, op, modrm, disp, label, word=True):
        pos=len(self.b); self.starts.append(pos)
        self.b += bytes([op]) + (bytes([modrm]) if modrm is not None else b'') + self.w(disp)
        self.fix.append((len(self.b), 'w', label, None))
        self.b += b'\x00\x00'
    def far_label(self, label, off=0):
        # patch far offset with label, seg 0xF000
        pos=len(self.b)
        self.fix.append((pos, 'w', label, None))
        self.b += b'\x00\x00\x00\xF0'
    def resolve(self):
        for pos, kind, label, extra in self.fix:
            v = self.labels[label]
            if kind == 'r8':
                rel = v - (pos + 1)
                assert -128 <= rel <= 127, (label, rel, pos, v)
                self.b[pos] = rel & 0xFF
            elif kind == 'r16':
                rel = v - (pos + 2)
                self.b[pos:pos+2] = struct.pack('<h', rel)
            elif kind == 'w':
                self.b[pos:pos+2] = struct.pack('<H', v)


def fixture(color=False, av=False, halt=False, pad=False):
    """av: sound and color paths are compared too.  A PSG channel whose pitch
    the VBlank handler changes and, in color, a general DMA per VBlank; a
    software voice written by an HBlank-timer handler; a wave table and a
    stream buffer the program rewrites while the hardware plays them (sound
    DMA and Hyper Voice in color); a wait on the line counter port.
    halt: the main loop sleeps in HLT, woken by the VBlank and the VBlank-timer
    interrupts, and in color starts a general DMA after each wake."""
    a = Asm()
    STORE = 0x3000
    # ---------------- boot / init ----------------
    a.e(0xFA)                    # cli
    a.e(0x31, 0xC0)              # xor ax,ax
    a.e(0x8E, 0xD8)              # mov ds,ax
    a.e(0x8E, 0xC0)              # mov es,ax
    a.e(0x8E, 0xD0)              # mov ss,ax
    a.e(0xBC)                    # mov sp,0x1f00
    a.e(a.w(0x1F00))
    a.e(0xFC)                    # cld
    # RAM scratch initial values
    for addr, val in [(0x3100,0x1234),(0x3102,0x9ABC),(0x3104,0x00FF),(0x3106,0x0001),
                      (0x3200,0x1234),(0x3202,0x0000),(0x3204,0x5678),(0x3206,0x0000)]:
        a.e(0xC7, 0x06, a.w(addr), a.w(val))  # mov word [addr], imm16
    # vectors: RAM [v*4] = ip, [v*4+2] = cs=0xF000
    for vec, name in [(0xFE,'irq'), (3,'int3'), (0x20,'int20'), (4,'into'), (0,'div0')]:
        addr = vec * 4
        a.imm_label16(0xC7, 0x06, addr, name + '_ip')
        a.e(0xC7, 0x06, a.w(addr + 2), a.w(0xF000))
    # IRQ base 0xF8, enable VBlank bit6
    a.e(0xB0, 0xF8, 0xE6, 0xB0)  # mov al,0xF8; out 0xB0,al
    a.e(0xB0, 0x40, 0xE6, 0xB2)  # mov al,0x40; out 0xB2,al
    # display: screen1 on, map base 0x0800 (display[7]=1)
    a.e(0xB0, 0x01, 0xE6, 0x07)
    a.e(0xB0, 0x01, 0xE6, 0x00)
    # tile data at 0x2000: tile 0 blank, tile 1 all 0x55, tile 2 checker
    for i in range(16):
        a.e(0xC6, 0x06, a.w(0x2000 + i), 0x00)
        a.e(0xC6, 0x06, a.w(0x2010 + i), 0x55)
    for i in range(8):
        a.e(0xC6, 0x06, a.w(0x2020 + i * 2), 0xAA)
        a.e(0xC6, 0x06, a.w(0x2020 + i * 2 + 1), 0x55)
    for col in range(16):
        a.e(0xC7, 0x06, a.w(0x0800 + col * 2), a.w(1 + (col % 3)))
    if av:
        # wave table at 0x3800, channel 1 on the speaker and the headphones
        for i in range(16):
            a.e(0xC6, 0x06, a.w(0x3800 + i), (i * 0x21) & 0xFF)
        for port, value in ((0x8F, 0x3800 >> 6), (0x80, 0x00), (0x81, 0x06), (0x88, 0xFF),
                            (0x91, 0x0F), (0x90, 0x01)):
            a.e(0xB0, value, 0xE6, port)
        if color:
            a.e(0xB0, 0x80, 0xE6, 0x60)          # color, the fixture's 2bpp tiles
            for i, rgb in enumerate((0x0FFF, 0x0F00, 0x00F0, 0x000F)):
                a.e(0xC7, 0x06, a.w(0xFE00 + 2 * i), a.w(rgb))
        # channel 2 as a software voice; HBlank timer (every 2 lines) with its IRQ
        a.imm_label16(0xC7, 0x06, 0xFF * 4, 'pcm_ip')
        a.e(0xC7, 0x06, a.w(0xFF * 4 + 2), a.w(0xF000))
        a.e(0xC6, 0x06, a.w(0x3A00), 0x00)
        a.e(0xC6, 0x06, a.w(0x3A02), 0x00)
        for port, value in ((0x89, 0x80), (0x94, 0x0F), (0x90, 0x23), (0xA4, 0x02), (0xA5, 0x00),
                            (0xA2, 0x03), (0xB2, 0xC0)):
            a.e(0xB0, value, 0xE6, port)
        if color:
            for i in range(64):
                a.e(0xC6, 0x06, a.w(0x3900 + i), (i * 37) & 0xFF)
            # sound DMA: 64 bytes of work RAM, repeated, one byte per 128 clocks, to the voice
            for port, value in ((0x4A, 0x00), (0x4B, 0x39), (0x4C, 0x00), (0x4E, 0x40), (0x4F, 0x00),
                                (0x50, 0x00), (0x6A, 0x80), (0x6B, 0x00), (0x52, 0x8B)):
                a.e(0xB0, value, 0xE6, port)
    if halt:
        # VBlank timer: every 2 frames, repeating, with its IRQ (bit 5)
        a.imm_label16(0xC7, 0x06, 0xFD * 4, 'vtimer_ip')
        a.e(0xC7, 0x06, a.w(0xFD * 4 + 2), a.w(0xF000))
        for port, value in ((0xA6, 0x02), (0xA7, 0x00), (0xA2, 0x0C), (0xB2, 0x60)):
            a.e(0xB0, value, 0xE6, port)
    # clear counters
    for addr in (0x3600, 0x3602, 0x3604, 0x3606):
        a.e(0xC7, 0x06, a.w(addr), a.w(0))

    def save_regs(base):
        # mov [base+0], ax/cx/dx/bx/si/di/bp/sp ; pushf/pop ax -> [base+16]
        regs = [(0,0x06),(1,0x0E),(2,0x16),(3,0x1E),(6,0x36),(7,0x3E),(5,0x2E),(4,0x26)]
        for i, (_, modrm) in enumerate(regs):
            a.e(0x89, modrm, a.w(base + i * 2))
        a.e(0x9C)             # pushf
        a.e(0x58)             # pop ax
        a.e(0xA3, a.w(base + 16))
        a.e(0x9F)             # lahf (AH)
        a.e(0xA3, a.w(base + 18))

    # ---------------- moves / stack / xchg ----------------
    a.e(0xB8, a.w(0x1234))        # mov ax,1234
    a.e(0xB9, a.w(0x5678))        # mov cx,5678
    a.e(0xBA, a.w(0x9ABC))        # mov dx,9ABC
    a.e(0xBB, a.w(0xDEF0))        # mov bx,DEF0
    a.e(0xBD, a.w(0x0102))        # mov bp,0102
    a.e(0xBE, a.w(0x0304))        # mov si,0304
    a.e(0xBF, a.w(0x0506))        # mov di,0506
    a.e(0xB4, 0x12, 0xB5, 0x34, 0xB6, 0x56, 0xB7, 0x78) # mov ah/ch/dh/bh
    a.e(0x86, 0xE0)               # xchg al,ah
    a.e(0x87, 0xD9)               # xchg cx,bx (87 modrm mod3 reg3 rm1 -> D9)
    a.e(0x91)                     # xchg ax,cx
    a.e(0x97)                     # xchg ax,di
    a.e(0x50)                     # push ax
    a.e(0x53)                     # push bx
    a.e(0x56)                     # push si
    a.e(0x68, a.w(0x7788))        # push imm16
    a.e(0x6A, 0x80)               # push imm8 -128
    a.e(0x58, 0x5A, 0x5B)         # pop ax/dx/bx
    a.e(0x5F)                     # pop di
    a.e(0x06, 0x0E, 0x16, 0x1E)   # push es,cs,ss,ds
    a.e(0x07, 0x1F, 0x1F, 0x1F)   # pop es,ds,ds,ds (rebalance)
    a.e(0x60)                     # pusha
    a.e(0x61)                     # popa
    a.e(0x8F, 0x06, a.w(0x3300))  # pop word [0x3300]
    save_regs(STORE + 0x00)

    # ---------------- ALU register/memory/immediate ----------------
    a.e(0xB8, a.w(0x7FFF), 0xBB, a.w(0x0001))
    a.e(0x01, 0xD8)               # add ax,bx
    save_regs(STORE + 0x20)
    a.e(0x11, 0xD8)               # adc ax,bx
    a.e(0x19, 0xD8)               # sbb ax,bx
    a.e(0x29, 0xD8)               # sub ax,bx
    a.e(0x21, 0xD8)               # and ax,bx
    a.e(0x09, 0xD8)               # or ax,bx
    a.e(0x31, 0xD8)               # xor ax,bx
    a.e(0x39, 0xD8)               # cmp ax,bx
    save_regs(STORE + 0x40)
    # reg, r/m forms from memory and registers
    a.e(0x03, 0x06, a.w(0x3100))  # add ax,[5100]
    a.e(0x13, 0x06, a.w(0x3102))  # adc ax,[5102]
    a.e(0x1B, 0x06, a.w(0x3104))  # sbb ax,[5104]
    a.e(0x2B, 0x06, a.w(0x3106))  # sub ax,[5106]
    a.e(0x23, 0x06, a.w(0x3100))  # and ax,[5100]
    a.e(0x0B, 0x06, a.w(0x3102))  # or ax,[5102]
    a.e(0x33, 0x06, a.w(0x3104))  # xor ax,[5104]
    a.e(0x3B, 0x06, a.w(0x3106))  # cmp ax,[5106]
    # memory destination forms
    a.e(0x01, 0x06, a.w(0x3110))  # add [5110],ax
    a.e(0x11, 0x16, a.w(0x3112))  # adc [5112],dx
    a.e(0x19, 0x1E, a.w(0x3114))  # sbb [5114],bx
    a.e(0x29, 0x26, a.w(0x3116))  # sub [5116],sp
    a.e(0x09, 0x36, a.w(0x3118))  # or  [5118],si
    a.e(0x31, 0x3E, a.w(0x311A))  # xor [511A],di
    # immediate AL/AX forms
    a.e(0x04, 0x7F)               # add al,7f
    a.e(0x14, 0x01)               # adc al,1
    a.e(0x1C, 0x80)               # sbb al,80
    a.e(0x2C, 0x10)               # sub al,10
    a.e(0x24, 0x0F)               # and al,0f
    a.e(0x0C, 0xF0)               # or al,f0
    a.e(0x34, 0x55)               # xor al,55
    a.e(0x3C, 0x42)               # cmp al,42
    a.e(0x05, a.w(0x1234))        # add ax,1234
    a.e(0x15, a.w(0x0001))        # adc ax,1
    a.e(0x1D, a.w(0x4321))        # sbb ax,4321
    a.e(0x2D, a.w(0x1000))        # sub ax,1000
    a.e(0x25, a.w(0xFF00))        # and ax,ff00
    a.e(0x0D, a.w(0x00FF))        # or ax,00ff
    a.e(0x35, a.w(0x5A5A))        # xor ax,5a5a
    a.e(0x3D, a.w(0x1357))        # cmp ax,1357
    a.e(0xA8, 0x0F, 0xA9, a.w(0x0F0F)) # test al/ax,imm
    # group 80-83 on reg/mem (including mem read-modify-write)
    a.e(0x80, 0x06, a.w(0x3120), 0x05) # add byte [5120],5
    a.e(0x81, 0x0E, a.w(0x3122), a.w(0x1111)) # or word [5122],1111
    a.e(0x82, 0x16, a.w(0x3124), 0x03) # adc byte [5124],3 (82 is alias?)
    a.e(0x83, 0x26, a.w(0x3126), 0xFE) # and word [5126],-2
    a.e(0x80, 0xC0, 0x01)         # add al,1 (mod3 reg0)
    a.e(0x83, 0xEB, 0x02)         # sub bx,2 (mod3 reg5 rm3 -> EB)
    a.e(0x81, 0xFB, a.w(0x0100))  # cmp bx,0100
    # test/xchg/mov 84-8b reg/mem
    a.e(0x84, 0xC0)               # test al,al
    a.e(0x85, 0x06, a.w(0x3100))  # test [5100],ax
    a.e(0x86, 0x06, a.w(0x3128))  # xchg [5128],al
    a.e(0x87, 0x1E, a.w(0x312A))  # xchg [512A],bx
    a.e(0x8A, 0x06, a.w(0x3100))  # mov al,[5100]
    a.e(0x8B, 0x1E, a.w(0x3102))  # mov bx,[5102]
    a.e(0x88, 0x06, a.w(0x312C))  # mov [512C],al
    a.e(0x89, 0x1E, a.w(0x312E))  # mov [512E],bx
    a.e(0xC6, 0x06, a.w(0x3130), 0x5A) # mov byte [5130],5a
    a.e(0xC7, 0x06, a.w(0x3132), a.w(0xBEEF)) # mov word [5132],beef
    # inc/dec registers and rm
    a.e(0x40, 0x41, 0x42, 0x43, 0x44, 0x45, 0x46, 0x47)
    a.e(0x48, 0x49, 0x4A, 0x4B, 0x4C, 0x4D, 0x4E, 0x4F)
    a.e(0xFE, 0x06, a.w(0x3134))  # inc byte [5134]
    a.e(0xFE, 0x0E, a.w(0x3135))  # dec byte [5135]
    a.e(0xFF, 0x06, a.w(0x3136))  # inc word [5136]
    a.e(0xFF, 0x0E, a.w(0x3138))  # dec word [5138]
    # F6/F7 test/not/neg/mul/imul/div/idiv
    a.e(0xF6, 0xC0, 0x3C)         # test al,3c
    a.e(0xF7, 0xC3, a.w(0x00FF))  # test bx,00ff
    a.e(0xF6, 0x16, a.w(0x313A))  # not byte [513A]
    a.e(0xF7, 0x1E, a.w(0x313C))  # neg word [513C]
    a.e(0xF6, 0xE3)               # mul bl
    a.e(0xF7, 0xE3)               # mul bx
    a.e(0xF6, 0xEB)               # imul bl
    a.e(0xF7, 0xEB)               # imul bx
    # inputs for multiply/divide
    a.e(0xB8, a.w(0x0007), 0xB3, 0x03)
    a.e(0xF6, 0xF3)               # div bl (7/3)
    a.e(0xB8, a.w(0xFFF9), 0xB3, 0x03)
    a.e(0xF6, 0xFB)               # idiv bl (-7/3)
    a.e(0xBA, a.w(0x0000), 0xB8, a.w(0x0005), 0xBB, a.w(0x0003))
    a.e(0xF7, 0xF3)               # div bx
    a.e(0xBA, a.w(0xFFFF), 0xB8, a.w(0xFFF9), 0xBB, a.w(0x0003))
    a.e(0xF7, 0xFB)               # idiv bx (-7/3)
    # divide fault: divisor zero -> handler at vec 0 skips the 2-byte insn
    a.e(0xB8, a.w(0x1234), 0xB3, 0x00)
    a.e(0xF6, 0xF3)               # div bl -> fault
    save_regs(STORE + 0x60)

    # ---------------- shifts and rotates ----------------
    a.e(0xB8, a.w(0x8123), 0xB9, 0x0005)
    for op in range(8):
        if op == 6: continue
        # d0/d1 count 1 on ax
        a.e(0xD1, 0xC0 | op << 3) # mod3 rm0 AX with op
        a.e(0xD0, 0xC3 | op << 3) # mod3 rm3 BL count1
        # c0/c1 imm count
        a.e(0xC1, 0xC0 | op << 3, 0x03)
        # d2/d3 by CL
        a.e(0xD3, 0xC0 | op << 3)
        # memory
        a.e(0xD1, 0x06 | op << 3, a.w(0x3140))
        a.e(0xC1, 0x0E | op << 3, a.w(0x3142), 0x04)
    # count zero
    a.e(0xC1, 0xC0, 0x00)
    save_regs(STORE + 0x80)

    # ---------------- decimal / AAM / AAD / CBW / CWD ----------------
    a.e(0xB0, 0x99, 0x04, 0x01, 0x27) # add al,1; daa
    save_regs(STORE + 0xA0)
    a.e(0xB0, 0x20, 0x2C, 0x01, 0x2F) # sub al,1; das
    a.e(0xB0, 0x9A, 0x04, 0x09, 0x37) # aaa
    a.e(0xB0, 0x0F, 0xD4, 0x0A)       # aam (base ten anyway)
    a.e(0xB0, 0x17, 0xD5, 0x0A)       # aad
    a.e(0xB8, a.w(0x0080), 0x98)      # cbw
    a.e(0xB8, a.w(0x7FFF), 0x99)      # cwd
    a.e(0x9E)                         # sahf
    a.e(0x9F)                         # lahf
    save_regs(STORE + 0xB0)

    # ---------------- memory addressing / segments / lea / lds les ----------------
    a.e(0xBB, a.w(0x3200), 0xBE, a.w(0x0002), 0xBF, a.w(0x0004), 0xBD, a.w(0x3206))
    a.e(0x8B, 0x07)                 # mov ax,[bx]
    a.e(0x8B, 0x01)                 # mov ax,[bx+si]
    a.e(0x8B, 0x03)                 # mov ax,[bx+di]
    a.e(0x8B, 0x41, 0x02)           # mov ax,[bx+di+2]
    a.e(0x8B, 0x81, a.w(0x0002))    # mov ax,[bx+di+2]? mod2 rm0
    a.e(0x8B, 0x06, a.w(0x3200))    # mov ax,[disp16]
    a.e(0x8B, 0x44, 0x02)           # mov ax,[si+2]
    a.e(0x8B, 0x45, 0x02)           # mov ax,[di+2]
    a.e(0x8B, 0x46, 0x02)           # mov ax,[bp+2] (SS)
    a.e(0x8B, 0x42, 0x02)           # mov ax,[bp+si+2]
    a.e(0x8B, 0x43, 0x02)           # mov ax,[bp+di+2]
    a.e(0x8B, 0x02)                 # mov ax,[bp+si]
    a.e(0x8B, 0x04)                 # mov ax,[si]
    a.e(0x8B, 0x05)                 # mov ax,[di]
    # segment override prefixes
    a.e(0x2E, 0x8B, 0x06, a.w(0x3200)) # mov ax,cs:[5200]
    a.e(0x26, 0x8B, 0x07)              # mov ax,es:[bx]
    a.e(0x36, 0x8B, 0x46, 0x02)        # mov ax,ss:[bp+2]
    a.e(0x3E, 0x8B, 0x00)              # mov ax,ds:[bx+si]
    # writes with modrm addressing
    a.e(0x89, 0x07)                 # mov [bx],ax
    a.e(0x89, 0x01)                 # mov [bx+si],ax
    a.e(0x89, 0x43, 0x04)           # mov [bp+di+4],ax
    a.e(0x89, 0x46, 0x02)           # mov [bp+2],ax (SS)
    # lea / les / lds
    a.e(0x8D, 0x47, 0x10)           # lea ax,[bx+di+10]
    a.e(0x8D, 0x06, 0x00, 0x32)     # lea ax,[3200]
    a.e(0xC4, 0x3E, 0x00, 0x32)     # les di,[3200]
    a.e(0xC5, 0x36, 0x00, 0x32)     # lds si,[3200]
    a.e(0x8C, 0xD8)                 # mov ax,ds
    a.e(0x8E, 0xD8)                 # mov ds,ax
    save_regs(STORE + 0xC0)

    # ---------------- calls / returns / indirect transfers ----------------
    a.e(0xE8)
    a.fix.append((len(a.b), 'r16', 'subr', None)); a.b += b'\x00\x00'
    a.starts.append(len(a.b) - 3)
    # ret imm test: call subr_retimm (push 2 extra)
    a.e(0x68, a.w(0x0000))          # push 0
    a.e(0xE8); a.fix.append((len(a.b), 'r16', 'subr_retimm', None)); a.b += b'\x00\x00'; a.starts.append(len(a.b)-3)
    # far call
    a.e(0x9A)
    pos = len(a.b); a.starts.append(pos - 1); a.fix.append((pos, 'w', 'subr_far', None)); a.b += b'\x00\x00\x00\xF0'
    # indirect near call through memory [0x3210]
    a.e(0xC7, 0x06, a.w(0x3210)); a.fix.append((len(a.b), 'w', 'subr_ind', None)); a.b += b'\x00\x00'
    a.e(0xFF, 0x16, a.w(0x3210))    # call word [5210]
    # indirect far call through [0x3214]
    a.e(0xC7, 0x06, a.w(0x3214)); a.fix.append((len(a.b), 'w', 'subr_far', None)); a.b += b'\x00\x00'
    a.e(0xC7, 0x06, a.w(0x3216), a.w(0xF000))
    a.e(0xFF, 0x1E, a.w(0x3214))    # call far [5214]
    # indirect jmp to next instruction target
    a.e(0xFF, 0x26, a.w(0x3218))    # jmp word [5218]
    a.label('after_ind_jmp')
    a.e(0xC7, 0x06, a.w(0x3218)); a.fix.append((len(a.b), 'w', 'after_ind_jmp', None)); a.b += b'\x00\x00'
    # (the mov above is dead; better set before jmp - patched later manually below)
    save_regs(STORE + 0xE0)

    # ---------------- software interrupts ----------------
    a.e(0xCC)                       # int3
    a.e(0xCD, 0x20)                 # int 20
    a.e(0xB0, 0x7F, 0x04, 0x01)     # mov al,7f; add al,1 -> OF
    a.e(0xCE)                       # into (taken)
    a.e(0xBA, a.w(0x0000))
    a.e(0x9C, 0x58, 0x25, a.w(0x07FF), 0x50, 0x9D) # clear OF? use and ax,0x7FF disables OF; pushf
    a.e(0xCE)                       # into (not taken)

    # ---------------- strings (non-rep and rep) ----------------
    a.e(0xC7, 0x06, a.w(0x3400), a.w(0x1122))
    a.e(0xC7, 0x06, a.w(0x3402), a.w(0x3344))
    a.e(0xBE, a.w(0x3400), 0xBF, a.w(0x3410), 0xFC)
    a.e(0xA4)                       # movsb
    a.e(0xA5)                       # movsw
    a.e(0xAC)                       # lodsb
    a.e(0xAD)                       # lodsw
    a.e(0xAA)                       # stosb
    a.e(0xAB)                       # stosw
    a.e(0xA6, 0xA7)                 # cmpsb/cmpsw
    a.e(0xAE, 0xAF)                 # scasb/scasw
    # rep forms (fallback interpreter path)
    a.e(0xBE, a.w(0x3400), 0xBF, a.w(0x3420), 0xB9, a.w(4))
    a.e(0xF3, 0xA4)                 # rep movsb
    a.e(0xBF, a.w(0x3430), 0xB9, a.w(4))
    a.e(0xF3, 0xAB)                 # rep stosw
    a.e(0xBE, a.w(0x3400), 0xBF, a.w(0x3420), 0xB9, a.w(4))
    a.e(0xF3, 0xA6)                 # repe cmpsb
    a.e(0xBF, a.w(0x3420), 0xB9, a.w(4), 0x30, 0xC0, 0x89, 0xC0)
    a.e(0xF2, 0xAE)                 # repne scasb
    a.e(0xFD)                       # std
    a.e(0xBE, a.w(0x3404), 0xBF, a.w(0x3430), 0xB9, a.w(2))
    a.e(0xF3, 0xA4)                 # rep movsb backwards
    a.e(0xFC)                       # cld
    # INS/OUTS (port in DX) - read unused port 0xE0
    a.e(0xBA, a.w(0x00E0), 0xBF, a.w(0x3450), 0xB9, a.w(2))
    a.e(0x6C)                       # insb
    a.e(0x6D)                       # insw
    a.e(0xBE, a.w(0x3400), 0xBA, a.w(0x00E0))
    a.e(0x6E, 0x6F)                 # outsb/outsw

    # ---------------- IO / xlat / flag ops / popf ----------------
    a.e(0xE4, 0xE0, 0xE5, 0xE0)     # in al,0xe0; in ax,0xe0
    a.e(0xB0, 0x5A, 0xE6, 0xE0, 0xE7, 0xE0) # out 0xe0,al/ax
    a.e(0xBA, a.w(0x00E0), 0xEC, 0xED, 0xEE, 0xEF) # dx forms
    a.e(0xBB, a.w(0x3400), 0xB0, 0x02, 0xD7) # mov bx,5400; mov al,2; xlat (DS:bx+al)
    # clc/stc/cmc/cli/sti/cld/std and save flags
    a.e(0xF8, 0xF9, 0xF5)           # clc stc cmc
    a.e(0xFC, 0xFD)                 # cld std
    a.e(0xF8)                       # clc
    save_regs(STORE + 0x100)
    # popf: set flags with known value, push, popf
    a.e(0xB8, a.w(0x08D5))          # ax = writable bits all +? 0x0fd5 subset
    a.e(0x50, 0x9D)                 # push ax; popf (sets flags, maybe cli)
    save_regs(STORE + 0x120)
    a.e(0x9C, 0x58, 0x25, a.w(0x00FF), 0x50, 0x9D) # restore flags keeping IF off?
    a.e(0xFA)                       # cli

    # ---------------- extra coverage of rare / edge forms ----------------
    a.e(0x54, 0x5A)                 # push sp; pop dx
    a.e(0xA0, a.w(0x3100), 0xA1, a.w(0x3102), 0xA3, a.w(0x3238)) # mov al/ax moffs
    a.e(0xC7, 0x06, a.w(0x3230), a.w(0))
    a.e(0x8C, 0x1E, a.w(0x3230))    # mov [3230],ds
    a.e(0x8E, 0x1E, a.w(0x3230))    # mov ds,[3230]
    a.e(0x8C, 0xC8)                 # mov ax,cs
    a.e(0x8C, 0xC0)                 # mov ax,es
    a.e(0x9B)                       # wait (no-op)
    a.e(0xD6)                       # salc
    a.e(0xB0, 0x15, 0x2C, 0x01, 0x3F) # aas
    a.e(0xBB, a.w(0x0003))
    a.e(0x69, 0x1E, a.w(0x3100), a.w(0x0010)) # imul bx,[3100],16
    a.e(0x6B, 0xCB, 0xFE)           # imul cx,bx,-2
    a.e(0xC8, a.w(0x0004), 0x00)    # enter 4,0
    a.e(0x90)
    a.e(0xC9)                       # leave
    a.e(0xFF, 0x36, a.w(0x3100))    # push word [3100]
    a.e(0x58)                       # pop ax
    a.e(0xC7, 0x06, a.w(0x3240), a.w(0x0000))
    a.e(0xC7, 0x06, a.w(0x3242), a.w(0xFFFF))
    a.e(0xB8, a.w(0x1234), 0x62, 0x06, a.w(0x3240)) # bound ax,[3240]
    a.e(0xC7, 0x06, a.w(0x3244), a.w(0))
    a.e(0x8E, 0x16, a.w(0x3244))    # mov ss,[3244] (stack shadow)
    a.e(0x90)
    a.e(0x68, a.w(0x0000))
    a.e(0x9A)
    pos = len(a.b); a.starts.append(pos - 1); a.fix.append((pos, 'w', 'subr_retfimm', None)); a.b += b'\x00\x00\x00\xF0'
    a.e(0x68, a.w(0x0000))          # extra return stack word? retf imm discards after popping cs
    a.e(0x9A)
    pos = len(a.b); a.starts.append(pos - 1); a.fix.append((pos, 'w', 'subr_retfimm2', None)); a.b += b'\x00\x00\x00\xF0'

    # ---------------- conditional branches / loops ----------------
    a.e(0xB8, a.w(0x0005), 0x3D, a.w(0x0005)) # cmp ax,5 -> ZF
    a.e(0x74, 0x02)                 # je +2
    a.e(0x90, 0x90)
    # loop instructions
    a.e(0xB9, a.w(0x0003))
    a.label('loop_head')
    a.e(0x90)                       # nop
    a.rel8(0xE2, 'loop_head')       # loop
    a.e(0xB9, a.w(0x0003))
    a.label('loopz_head')
    a.e(0x90)
    a.rel8(0xE1, 'loopz_head')      # loope (ZF is set from cmp)
    a.e(0xB9, a.w(0x0003))
    a.label('loopnz_head')
    a.e(0x90)
    a.rel8(0xE0, 'loopnz_head')     # loopne (ZF clear after xor? set)
    a.e(0x31, 0xC0)                 # xor ax,ax (ZF=1)
    a.rel8(0xE3, 'jcxz_skip')       # jcxz with cx=0? cx from loopnz becomes0 -> taken
    a.e(0x90)
    a.label('jcxz_skip')
    # all jcc not-taken/taken over nops
    for cc in range(16):
        a.e(0x31, 0xC0)             # xor ax,ax -> ZF=1, CF=0, OF=0, SF=0, PF=1
        a.e(0x70 | cc, 0x02)        # jcc +2
        a.e(0x90, 0x90)
    # jmp rel8/rel16
    a.e(0xEB, 0x02, 0x90, 0x90)
    a.e(0xE9, a.w(0x0002), 0x90, 0x90)

    # ---------------- HLT wake by VBlank IRQ, then wait loop ----------------
    a.e(0xFB)                       # sti
    a.e(0xF4)                       # hlt (interpreter fallback until IRQ)
    a.e(0xFA)                       # cli
    a.e(0xFB)                       # sti (let wait loop take VBlank irq)
    a.label('wait_loop')
    a.e(0xA0, a.w(0x3600))          # mov al,[4000]
    a.e(0x3C, 0x03)                 # cmp al,3
    a.rel8(0x72, 'wait_loop')       # jb wait_loop
    if halt:
        a.label('sleep')
        a.e(0xFB, 0xF4)                 # sti; hlt
        a.e(0xFF, 0x06, a.w(0x3700))    # inc word [3700]: one per wake
        a.e(0xA1, a.w(0x3700))          # mov ax,[3700]
        a.e(0xA3, a.w(0x0802))          # mov [0802],ax: the picture follows
        if color:
            for port, value in ((0x40, 0x00), (0x41, 0x20), (0x42, 0x0F), (0x44, 0x00), (0x45, 0x39),
                                (0x46, 0x20), (0x47, 0x00), (0x48, 0x80)):
                a.e(0xB0, value, 0xE6, port)
        a.rel8(0xEB, 'sleep')
    elif av:
        # once per frame: rewrite the playing buffers, then wait for a line
        a.label('outer')
        if pad:
            a.e(0xB0, 0x40, 0xE6, 0xB5, 0xE4, 0xB5)  # select and read buttons
            a.e(0xB0, 0x20, 0xE6, 0xB5, 0xE4, 0xB5)  # select and read X
        a.e(0x8A, 0x1E, a.w(0x3600))    # mov bl,[3600]
        a.label('frame_wait')
        a.e(0xA0, a.w(0x3600))          # mov al,[3600]
        a.e(0x38, 0xD8)                 # cmp al,bl
        a.rel8(0x74, 'frame_wait')      # je frame_wait
        a.e(0xB9, a.w(0x0140))          # mov cx,320
        a.label('burst')
        a.e(0xFE, 0x06, a.w(0x3A02))    # inc byte [3A02]
        a.e(0xA0, a.w(0x3A02))          # mov al,[3A02]
        a.e(0x89, 0xCE)                 # mov si,cx
        a.e(0x83, 0xE6, 0x3F)           # and si,3F
        a.e(0x88, 0x84, a.w(0x3800))    # mov [si+3800],al: wave table
        a.e(0x88, 0x84, a.w(0x3900))    # mov [si+3900],al: stream buffer
        a.rel8(0xE2, 'burst')           # loop burst
        a.e(0xE6, 0x88)                 # out 0x88,al: channel 1 volume
        a.label('line_wait')
        a.e(0xE4, 0x02)                 # in al,2: line counter
        a.e(0x3C, 0x60)                 # cmp al,0x60
        a.rel8(0x75, 'line_wait')       # jne line_wait
        a.e(0xE4, 0xA8)                 # in al,0xA8: HBlank timer count
        a.e(0xA2, a.w(0x3A04))          # mov [3A04],al
        a.rel8(0xEB, 'outer')
    else:
        a.label('idle')
        a.rel8(0xEB, 'idle')            # jmp $ spin

    # ---------------- subroutines ----------------
    a.pad_to(0x0200)
    a.label('subr_entry')  # not used label offset 0x200? We'll put handlers later; subr before handlers
    a.label('subr')
    a.e(0x40)                       # inc ax
    a.e(0xC3)                       # ret
    a.label('subr_retimm')
    a.e(0x90, 0x41)                 # nop; inc cx
    a.e(0xC2, a.w(0x0002))          # ret 2
    a.label('subr_far')
    a.e(0x42)                       # inc dx
    a.e(0xCB)                       # retf
    a.label('subr_ind')
    a.e(0x43)                       # inc bx
    a.e(0xC3)                       # ret

    a.label('subr_retfimm')
    a.e(0x90, 0xCA, a.w(0x0002))    # nop; retf 2
    a.label('subr_retfimm2')
    a.e(0x90, 0xCA, a.w(0x0002))    # retf 2

    # handlers at fixed offsets named by vectors
    a.pad_to(0x2000)
    a.label('irq_ip')
    a.e(0xFF, 0x06, a.w(0x3600))    # inc word [3600]
    a.e(0xFF, 0x06, a.w(0x0800))    # inc word [0800] (tile index changes picture)
    if av:
        a.e(0x50)                   # push ax
        a.e(0xA0, a.w(0x3600))      # mov al,[3600]
        a.e(0xE6, 0x80)             # out 0x80,al: pitch follows the frame count
        if color:
            # general DMA: 32 bytes of the cartridge into work RAM
            a.e(0xC7, 0x06, a.w(0xFE04), a.w(0x00F0))
            for port, value in ((0x40, 0x00), (0x41, 0x20), (0x42, 0x0F), (0x44, 0x00), (0x45, 0x39),
                                (0x46, 0x20), (0x47, 0x00), (0x48, 0x80)):
                a.e(0xB0, value, 0xE6, port)
        a.e(0x58)                   # pop ax
    a.e(0xB0, 0x40, 0xE6, 0xB6)     # acknowledge VBlank IRQ (bit 6)
    a.e(0xCF)                       # iret
    a.pad_to(0x2100)
    a.label('int3_ip')
    a.e(0xFF, 0x06, a.w(0x3602), 0xCF)
    a.pad_to(0x2200)
    a.label('int20_ip')
    a.e(0xFF, 0x06, a.w(0x3604), 0xCF)
    a.pad_to(0x2300)
    a.label('div0_ip')
    a.e(0xFF, 0x06, a.w(0x3606))
    a.e(0x89, 0xE5)                 # mov bp,sp
    a.e(0x83, 0x46, 0x00, 0x02)     # add word [bp],2
    a.e(0xCF)
    if halt:
        a.pad_to(0x2380)
        a.label('vtimer_ip')
        a.e(0x50)                   # push ax
        a.e(0xFF, 0x06, a.w(0x3702))    # inc word [3702]
        a.e(0xB0, 0x20, 0xE6, 0xB6)     # acknowledge the VBlank timer IRQ (bit 5)
        a.e(0x58, 0xCF)             # pop ax; iret
    a.pad_to(0x2400)
    a.label('into_ip')
    a.e(0xFF, 0x06, a.w(0x3608), 0xCF)
    if av:
        a.pad_to(0x2500)
        a.label('pcm_ip')
        a.e(0x50)                   # push ax
        a.e(0xA0, a.w(0x3A00))      # mov al,[3A00]
        a.e(0x04, 0x1D)             # add al,0x1D
        a.e(0xA2, a.w(0x3A00))      # mov [3A00],al
        a.e(0xE6, 0x89)             # out 0x89,al: the next sample of the voice
        if color:
            a.e(0xE6, 0x69)         # out 0x69,al: Hyper Voice sample
        a.e(0xB0, 0x80, 0xE6, 0xB6) # acknowledge the HBlank timer IRQ (bit 7)
        a.e(0x58)                   # pop ax
        a.e(0xCF)                   # iret

    a.resolve()
    # fix the indirect jmp word to after_ind_jmp: need patch C7 operand. We wrote mov after jmp, so instead
    # set [5218] earlier? Patch each occurrence? The mov after jmp is never executed; the jmp at runtime
    # reads [5218] which is 0 initially! Fix: replace the jmp [5218] with jmp +0? Instead patch initial
    # memory value by locating the C7 06 18 52 imm after jmp and moving it before impossible now.
    # Simpler: set [5218] via a prior mov somewhere: change instruction before jmp by patching first
    # occurrence of C7 06 18 52? The only one is after jmp. Rewrite that region:
    data = bytearray(a.b)
    # locate sequence FF 26 18 52  C7 06 18 52 xx xx
    idx = data.find(bytes([0xFF,0x26,0x18,0x32,0xC7,0x06,0x18,0x32]))
    assert idx >= 0
    after_lbl = a.labels['after_ind_jmp']
    # the mov is at idx+4..idx+10, after label is idx+10. Put mov before jmp by swapping bytes:
    # replace jmp with mov, and replace mov with jmp. Lengths 4 and 7 differ; easier patch memory value
    # through a direct store added in init? write [5218] = after_lbl right before jmp using 3 bytes? need 7.
    # Instead change jmp instruction to "jmp short +0" (EB 00) and keep the mov as dead test of C7.
    data[idx:idx+4] = bytes([0xEB,0x00,0x90,0x90])
    a.b = data
    # ROM size 64 KiB; footer at 0xfff0
    rom = bytearray(b'\xFF' * 0x10000)
    rom[:len(a.b)] = a.b
    tail = bytearray(b'\xFF' * 16)
    tail[0] = 0xEA
    tail[1:3] = b'\x00\x00'
    tail[3:5] = b'\x00\xF0'
    tail[7] = 1 if color else 0
    tail[13] = 0
    rom[0xFFF0:0x10000] = tail
    return bytes(rom), a.starts, a.labels

if __name__ == '__main__':
    import sys
    rom, starts, labels = fixture()
    open(sys.argv[1] if len(sys.argv)>1 else 'fixture.ws','wb').write(rom)
