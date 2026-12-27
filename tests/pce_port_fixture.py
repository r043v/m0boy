"""Synthetic HuCard for the PC Engine true-port tests and measurements.

The program sets up the VDC (256-pixel display, one striped character), the
VCE palette and the PSG (channel 0 in DDA mode at constant level), then every
frame polls the VDC status port ($0000) for VBlank, calls a drawing subroutine
that rewrites a character pattern word from the frame counter, runs a register
compute loop and repeats.  No ROM or ROM-derived data: every byte is
assembled here."""
from __future__ import annotations
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from test_pce_e2e import assemble  # noqa: E402


def make_source(compute_iters: int = 250) -> str:
    def emit(lines, *bs):
        lines.append('    ' + ' '.join(f'${b:02X}' for b in bs) if False else '')
    out: list[str] = []
    def ins(op, *args):
        out.append('    ' + op + (' ' + ', '.join(str(a) for a in args) if args else ''))
    ins('sei')
    ins('csh')
    ins('cld')
    ins('ldx', '#$FF')
    ins('txs')
    ins('lda', '#$FF')
    ins('tam', '#$01')
    ins('lda', '#$F8')
    ins('tam', '#$02')

    def vdc_select(reg):
        ins('lda', f'#${reg:02X}')
        ins('sta', '$0000')

    def vdc_data(lo, hi):
        ins('lda', f'#${lo:02X}')
        ins('sta', '$0002')
        ins('lda', f'#${hi:02X}')
        ins('sta', '$0003')

    def mawr(addr):
        vdc_select(0x00)
        vdc_data(addr & 0xFF, addr >> 8)

    # 256-pixel display with 60 lines, background enabled
    vdc_select(0x0B); vdc_data(0x1F, 0x04)
    vdc_select(0x0A); vdc_data(0x02, 0x00)
    vdc_select(0x0D); vdc_data(0x3B, 0x00)
    vdc_select(0x0C); vdc_data(0x00, 0x00)
    vdc_select(0x0E); vdc_data(0x00, 0x00)
    vdc_select(0x09); vdc_data(0x10, 0x00)
    vdc_select(0x05); vdc_data(0x88, 0x00)
    # BAT entry (4,4) = character 1
    mawr(0x0104)
    vdc_select(0x02); vdc_data(0x01, 0x00)
    # character 1 planes: plane 0 all ones (colour 1), plane 1 zero
    mawr(0x0010)
    vdc_select(0x02)
    for _ in range(8):
        vdc_data(0xFF, 0x00)
    mawr(0x0018)
    vdc_select(0x02)
    for _ in range(8):
        vdc_data(0x00, 0x00)
    # VCE: backdrop (0) green, entry 1 red
    ins('lda', '#$00'); ins('sta', '$0402')
    ins('lda', '#$00'); ins('sta', '$0404')
    ins('lda', '#$01'); ins('sta', '$0405')
    ins('lda', '#$01'); ins('sta', '$0402')
    ins('lda', '#$38'); ins('sta', '$0404')
    ins('lda', '#$00'); ins('sta', '$0405')
    # PSG: channel 0 DDA at constant level (non-silent, no phase dependence)
    ins('lda', '#$00'); ins('sta', '$0800')   # select channel 0
    ins('lda', '#$FF'); ins('sta', '$0801')   # global balance L/R full
    ins('lda', '#$FF'); ins('sta', '$0805')   # channel 0 balance L/R full
    ins('lda', '#$DF'); ins('sta', '$0804')   # enable + DDA + volume 31
    ins('lda', '#$1F'); ins('sta', '$0806')   # DDA value -> +15 constant
    ins('lda', '#$00'); ins('sta', '$2000')   # frame counter in WRAM
    ins('lda', '#$5A'); ins('sta', '$2001')   # scratch
    out.append('main:')
    out.append('wait_vbl:')
    ins('lda', '$0000')
    ins('and', '#$20')
    ins('beq', 'wait_vbl')
    ins('jsr', 'draw')
    ins('lda', '#$3D')
    ins('ldx', f'${compute_iters & 0xFF:02X}')
    out.append('compute:')
    ins('clc')
    ins('adc', '#$5A')
    ins('eor', '#$A5')
    ins('rol', 'a')
    ins('dex')
    ins('bne', 'compute')
    ins('sta', '$2002')
    ins('jmp', 'main')
    out.append('draw:')
    ins('inc', '$2000')
    # rewrite character 1's first pattern word from the frame counter
    vdc_select(0x00); vdc_data(0x10, 0x00)
    vdc_select(0x02)
    ins('lda', '$2000')
    ins('eor', '#$A5')
    ins('sta', '$0002')
    ins('lda', '#$00')
    ins('sta', '$0003')
    ins('rts')
    return '\n'.join(out)


def fixture(compute_iters: int = 250) -> bytes:
    code, labels = assemble(make_source(compute_iters), 0xE000)
    rom = bytearray(0x8000)
    rom[0:len(code)] = code
    # RTI stubs for the vectors, reset to $E000
    rti = 0xE000 + len(code)
    if rti >= 0xFFF0:
        raise ValueError('fixture code too large')
    rom[rti - 0xE000] = 0x40
    for addr in (0x1FF6, 0x1FF8, 0x1FFA, 0x1FFC):
        rom[addr] = rti & 0xFF
        rom[addr + 1] = rti >> 8
    rom[0x1FFE] = 0x00
    rom[0x1FFF] = 0xE0
    return bytes(rom)


if __name__ == '__main__':
    r = fixture()
    print(len(r), hex(r[0x1FFE] | r[0x1FFF] << 8))
