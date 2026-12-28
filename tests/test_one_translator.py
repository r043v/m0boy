#!/usr/bin/env python3
"""One translator per processor (platform conventions, docs/CONVENTIONS in deepeel).

For every processor: the file that turns its instructions into C is unique, and
every platform with that processor goes through it.  The check is on the
sources: the translator is defined once, and each platform's generator calls it.
"""
import pathlib
import re
import sys

SRC = pathlib.Path(__file__).resolve().parent.parent / "recompiler" / "src"

# processor: (translator file, its entry point, {platform generator: call})
PROCESSORS = {
    "sm83": ("codegen/meta_emitter.cpp", r"\bGenerator::emit_region\(",
             {"main.cpp": r"\brun_meta_target\("}),
    "z80": ("cpu/z80/translate.cpp", r"\bEmitter::emit_region\(",
            {"system/sg1000/emitter.cpp": r"z80tr::translate\(",
             "system/neogeo/z80_emitter.cpp": r"z80tr::translate\(",
             "system/megadrive/generator.cpp": r"z80tr::emit_ram_code\(",
             "system/ngp/generator.cpp": r"z80tr::emit_ram_code\("}),
    "6502": ("cpu/m6502/translator.cpp", r"\bauto emit_region = ",
             {"system/nes/emitter.cpp": r"m6502tr::",
              "system/pce/emitter.cpp": r"m6502tr::"}),
    "6809": ("system/vectrex/emitter.cpp", r"\bEmitter::emit_region\(", {}),
    "68000": ("cpu/m68k/emitter.cpp", r"\bstd::string emit_m68k\(",
              {"system/megadrive/generator.cpp": r"m68k::emit_m68k\(",
               "system/neogeo/generator.cpp": r"m68k::emit_m68k_banked\(",
               "saturn_sound.h": r"m68k::emit_m68k_ram\("}),
    "65c816": ("system/snes/emitter.cpp", r"\bEmitter::emit_region\(", {}),
    "tlcs900h": ("system/ngp/emitter.cpp", None, {}),
    "v30mz": ("system/wonderswan/emitter.cpp", r"\bEmitter::emit_region\(", {}),
    "x86-32": ("system/dos/emitter.cpp", None, {}),
    "m0plus": ("system/m0plus/generator.cpp", None, {}),
    "pico8": ("system/pico8/p8c.c", r"\bint p8c_main\(", {"system/pico8/generator.cpp": r"\bp8c_main\("}),
}


def main():
    texts = {p.relative_to(SRC).as_posix(): p.read_text(errors="replace")
             for p in SRC.rglob("*") if p.suffix in (".cpp", ".h", ".c")}
    errors = []
    for cpu, (translator, entry, users) in PROCESSORS.items():
        if translator not in texts:
            errors.append(f"{cpu}: {translator} is missing")
            continue
        for user, call in users.items():
            if not re.search(call, texts.get(user, "")):
                errors.append(f"{cpu}: {user} does not call the shared translator ({call})")
        if entry and not re.search(entry, texts[translator]):
            errors.append(f"{cpu}: {translator} does not define {entry}")
    # a second translator would need its own per-region or per-opcode emitter:
    # the only files that define one are the translators above (Saturn's
    # fidelity and port emitters share the SH-2 decoder, ARMv4T has its own)
    known = {t for t, _, _ in PROCESSORS.values()} | {"saturn_port.h", "saturn_code.h"}
    emitters = re.compile(r"\b(?:Emitter|Generator)::emit_region\(|\binline Emitted emit_region\(")
    for name, text in texts.items():
        if emitters.search(text) and name not in known and not name.startswith("cpu/armv4t/"):
            errors.append(f"unlisted translator: {name}")
    # A local instruction decoder in a platform file is a second translator
    # even when it does not define emit_region (the compact Mega Drive subset
    # did this with its own 68000 Instruction decode()).
    local_decoder = re.compile(
        r"(?m)^[ \t]*(?:static\s+)?(?:Instruction|Insn|Ins|bool)\s+"
        r"(?:[A-Za-z_]\w*::)?decode\w*\s*\([^;{}]*\)\s*(?:const\s*)?\{")
    m68k_ref = re.compile(r"\b(?:m68k|68k|68000)\b", re.I)
    # Explicit dated exception (2026-12-28, manque 12 of the conformance
    # survey): the compact Mega Drive profile still carries its own subset
    # 68000 decoder in system/megadrive/generator.cpp. Remove this exception
    # once that generator routes every target through cpu/m68k/emitter.cpp.
    dated_exceptions = {"system/megadrive/generator.cpp": "2026-12-28 (manque 12)"}
    found_exceptions = set()
    translator_files = {t for t, _, _ in PROCESSORS.values()}
    for name, text in texts.items():
        if name in translator_files:
            continue
        if local_decoder.search(text) and m68k_ref.search(text):
            if name in dated_exceptions:
                found_exceptions.add(name)
                print(f"known second 68000 decoder in {name}: "
                      f"dated exception {dated_exceptions[name]}")
                continue
            errors.append(f"68000: local opcode decoder in {name} (shared translator is cpu/m68k/emitter.cpp)")
    for name, stamp in dated_exceptions.items():
        if name not in found_exceptions:
            errors.append(f"stale dated exception for {name} ({stamp}): remove it")
    if errors:
        print("\n".join(errors))
        return 1
    print(f"one translator per processor: {len(PROCESSORS)} processors checked")
    return 0


if __name__ == "__main__":
    sys.exit(main())
