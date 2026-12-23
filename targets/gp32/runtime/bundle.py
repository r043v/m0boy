#!/usr/bin/env python3
"""Pack an application, and optionally its card, to be embedded in the frontend.

Format: magic, NUL padded 64-byte file name, application size, card size, the
application (PK4 inserts BIOS size, frame count, BIOS and uint16 masks before it),
then the card as an LZMA "alone" stream (empty without a card).
"""
import argparse
from pathlib import Path
import struct
import lzma


def compress(card):
    packed = bytearray(lzma.compress(card, lzma.FORMAT_ALONE, preset=9 | lzma.PRESET_EXTREME))
    packed[5:13] = struct.pack("<Q", len(card))   # state the size instead of "unknown"
    return bytes(packed)


def inputs(path):
    events = []
    names = {name: 1 << bit for bit, name in enumerate(
        ("LEFT", "DOWN", "RIGHT", "UP", "L", "B", "A", "R", "START", "SELECT"))}
    names["P"] = names["START"]
    for line in path.read_text(encoding="ascii").splitlines():
        line = line.split("#", 1)[0].strip()
        if not line:
            continue
        frame_text, command = line.split(":", 1)
        frame = int(frame_text.rstrip("fF"), 0)
        command = command.strip()
        if frame < 0 or not command:
            raise ValueError(f"invalid input: {line}")
        action = command[0] if command[0] in "+-=" else "tap"
        if action != "tap":
            command = command[1:]
        mask = 0
        for name in command.split("+"):
            mask |= names[name.strip().upper()]
        events.append((frame, action, mask))
    held = 0
    boot_inputs = []
    order = {"tap": 0, "+": 1, "-": 2, "=": 3}
    for frame, action, mask in sorted(events, key=lambda e: (e[0], order[e[1]])):
        if frame >= len(boot_inputs):
            boot_inputs.extend([held] * (frame - len(boot_inputs)))
            tap = 0
            boot_inputs.append(0)
        if action == "tap":
            tap |= mask
        elif action == "+":
            held |= mask
        elif action == "-":
            held &= ~mask
        else:
            held = mask
        boot_inputs[frame] = tap | held

    return struct.pack(f"<{len(boot_inputs)}H", *boot_inputs)


def pack(name, app, card, bios=b"", script=b""):
    if bios or script:
        header = struct.pack("<8s64sIIII", b"M0G32PK4", name.encode("ascii"), len(app),
                             len(card), len(bios), len(script) // 2)
        return header + bios + script + app + (compress(card) if card else b"")
    header = struct.pack("<8s64sII", b"M0G32PK3", name.encode("ascii"), len(app), len(card))
    return header + app + (compress(card) if card else b"")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("app", type=Path)
    parser.add_argument("output", type=Path)
    parser.add_argument("--bios", type=Path)
    parser.add_argument("--input", type=Path)
    parser.add_argument("--card", type=Path)
    parser.add_argument("--name", help="file name given to the application")
    args = parser.parse_args()
    name = args.name or args.app.name
    if not name.isascii() or len(name) > 63 or "/" in name or "\\" in name:
        parser.error("the application name must be a short ASCII file name")
    card = args.card.read_bytes() if args.card else b""
    bios = args.bios.read_bytes() if args.bios else b""
    if args.bios and len(bios) != 512 * 1024:
        parser.error("expected a 512 KiB BIOS")
    script = inputs(args.input) if args.input else b""
    args.output.write_bytes(pack(name, args.app.read_bytes(), card, bios, script))
