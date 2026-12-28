#!/usr/bin/env python3
"""Save states of the player: written by one process, loaded by another."""
import os
import subprocess
import sys
import tempfile
from pathlib import Path

from gb_port_fixture import NINTENDO_LOGO

PLAYER = sys.argv[1]
ENV = dict(os.environ, SDL_VIDEODRIVER="dummy", SDL_AUDIODRIVER="dummy")


def play(*args):
    return subprocess.run([PLAYER, *map(str, args)], env=ENV, capture_output=True, timeout=60)


def blank_roms():
    """Cartridges of zeroes (NOPs) with the little header each loader needs."""
    gb = bytearray(0x8000)
    gb[0x100:0x104] = bytes((0x00, 0xC3, 0x50, 0x01))  # nop; jp $0150
    gb[0x150:0x152] = bytes((0x18, 0xFE))              # jr $
    locked = bytes(gb)              # no logo: the boot program refuses it, frames go on
    gb[0x104:0x134] = NINTENDO_LOGO
    gb[0x14D] = (-sum(gb[0x134:0x14D]) - 25) & 0xFF    # header checksum
    nes = bytearray(16 + 0x4000 + 0x2000)
    nes[:6] = b"NES\x1a\x01\x01"
    nes[16:19] = bytes((0x4C, 0x00, 0x80))             # jmp $8000
    nes[16 + 0x3FFC:16 + 0x3FFE] = bytes((0x00, 0x80))
    return {"a.gb": gb, "b.nes": nes, "c.gg": bytes(0x8000), "d.sms": bytes(0x8000), "e.sg": bytes(0x8000),
            "f.gb": locked}


with tempfile.TemporaryDirectory() as tmp:
    tmp = Path(tmp)
    states = []
    for name, data in blank_roms().items():
        rom, state = tmp / name, tmp / (name + ".st")
        rom.write_bytes(bytes(data))
        straight, resumed = tmp / "straight.ppm", tmp / "resumed.ppm"
        for run in ([rom, "--frames", 60, "--ppm", straight],
                    [rom, "--frames", 30, "--save-state", state],
                    [rom, "--load-state", state, "--frames", 30, "--ppm", resumed]):
            r = play(*run)
            assert r.returncode == 0, (name, run, r.returncode, r.stderr)
        assert straight.read_bytes() == resumed.read_bytes(), name + ": picture differs after loading"
        states.append((rom, state))
    # another console's state, and a truncated one, are refused
    assert play(states[0][0], "--load-state", states[1][1], "--frames", 1).returncode == 1
    states[0][1].write_bytes(states[0][1].read_bytes()[:-1])
    assert play(states[0][0], "--load-state", states[0][1], "--frames", 1).returncode == 1
print("ok")
