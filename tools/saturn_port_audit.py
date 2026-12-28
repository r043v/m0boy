#!/usr/bin/env python3
"""Is a SATURN_PORT build a translation, or an interpreter in disguise?

saturn_port_audit.py GENERATED [EXECUTABLE]      GENERATED: the directory, or one port_code_N.c

Reads the C of the regions (port_code_*.c): how many SH-2 instructions it holds, and every function or macro it uses.
Only memory accesses, arithmetic and calls between regions are expected: anything else is an error.  Then reads the machine
code of these regions in the executable (not stripped): host instructions per SH-2 instruction, and what they call; the
interpreter must not be there.  Exit status 1 when one of these does not hold."""
import collections, pathlib, re, subprocess, sys

MEMORY = {"P_RB", "P_RW", "P_RL", "P_WB", "P_WW", "P_WL"}
CONSTANT = {"P_LITW", "P_LITL", "P_ROMW", "P_ROML", "memcmp"}      # memcmp: is the code in RAM still the translated one
ARITHMETIC = {"P_DIV1", "P_MACL", "P_MACW", "P_SET_SR", "P_GET_SR", "port_mac", "__builtin_add_overflow", "__builtin_sub_overflow"}
FLOW = {"port_call", "P_IDLE", "P_COST", "P_SPENT", "P_SPENT_WORK", "P_WAIT", "P_DELAY", "P_LIKELY", "P_UNLIKELY", "__builtin_expect", "P_BLOCK"}
WORDS = {"if", "switch", "while", "for", "return", "sizeof", "defined"}
INTERPRETER = re.compile(r"port_exec|port_interp|port_run|sh2_(step|run|exec)")

def region_bodies(text):
    """(name, body) of each region: `void fN(...)`, static or not, `{` alone, up to a `}` alone."""
    for m in re.finditer(r"^(?:static )?void (f\d+)\(Saturn \*s, SaturnCpu \*c, unsigned entry\)\n\{\n(.*?)^\}\n", text, re.M | re.S):
        yield m.group(1), m.group(2)

def main():
    if len(sys.argv) not in (2, 3): sys.exit(__doc__)
    source = pathlib.Path(sys.argv[1])
    files = sorted(source.glob("port_code_*.c")) if source.is_dir() else [source]
    guest, uses, rewritten, bad = {}, collections.Counter(), 0, []
    for path in files:
        for name, body in region_bodies(path.read_text()):
            guest[name] = sum(int(n) for n in re.findall(r"\bP_BLOCK\(0x[0-9a-fA-F]+u?,\s*(\d+)\)", body))
            rewritten += body.count("s->port.unknown = 1")
            code = re.sub(r"/\*.*?\*/|\"[^\"\n]*\"", "", body, flags=re.S)
            for word in re.findall(r"\b([A-Za-z_]\w*)\s*\(", code):
                if word in WORDS: continue
                uses[word] += 1
                if word not in MEMORY | CONSTANT | ARITHMETIC | FLOW: bad.append(f"{path.name}: {name} uses {word}()")
    total = sum(guest.values())
    if not total: sys.exit("no translated region in " + sys.argv[1])
    print(f"C: {len(guest)} regions, {total} SH-2 instructions, {rewritten} of them with several forms (code the game rewrites)")
    for title, names in (("memory", MEMORY), ("constants", CONSTANT), ("arithmetic helpers", ARITHMETIC), ("calls and waits", FLOW - {"P_BLOCK", "P_UNLIKELY", "P_LIKELY"})):
        print(f"  {title}: {sum(uses[n] for n in names)}")
    if len(sys.argv) == 3:
        machine, calls, seen, name, size = collections.Counter(), collections.Counter(), set(), None, collections.Counter()
        with subprocess.Popen(["objdump", "-d", "--no-show-raw-insn", sys.argv[2]], stdout=subprocess.PIPE, text=True) as dump:
            for line in dump.stdout:
                if line[0] in "0123456789abcdef" and line.rstrip().endswith(">:"):
                    m = re.match(r"[0-9a-f]+ <(f\d+)[.>]", line)
                    name = m.group(1) if m and m.group(1) in guest else None
                    if name: seen.add(name)
                elif name and line.startswith(" "):
                    machine[name] += 1
                    m = re.search(r"\b(?:call|jmp)q?\s+[0-9a-f]+ <([\w]+)[^+>]*>", line)
                    if m and not re.fullmatch(r"f\d+", m.group(1)):
                        calls[m.group(1)] += 1
                        if INTERPRETER.match(m.group(1)): bad.append(f"machine code: {name} reaches {m.group(1)}")
        known = sum(guest[n] for n in seen)
        if not known: bad.append("no region found in the executable (stripped?)")
        else:
            host = sum(machine.values())
            print(f"Machine code: {len(seen)} regions, {known} SH-2 instructions, {host} host instructions: {host / known:.1f} for one, cold paths included")
            print("  calls: " + ", ".join(f"{n} {k}" for n, k in calls.most_common(12)))
    for line in bad[:20]: print("ERROR " + line)
    print("interpreter in the regions: " + ("see the errors" if bad else "none"))
    return 1 if bad else 0

sys.exit(main())
