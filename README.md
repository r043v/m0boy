# m0boy

**Game Boy, SG-1000, Game Gear, Master System, MSX, NES, PICO-8, Vectrex, PC
Engine, Mega Drive, Neo Geo Pocket and SNES games compiled into native
firmwares for small handhelds (Gamebuino META, Pokitto, ESPboy, and, newer,
Gamebuino AKA and ODROID-GO) and into SDL2 programs for the PC.**

*Version française : [README.fr.md](README.fr.md).*

m0boy is the compiler half of a closed loop: **deepeel** plays a ROM to
discover what its code really is (fork exploration, TAS replays, played
sessions), **m0boy** consumes that coverage to recompile the proven code to C
and let a small interpreter carry the rest, and **gm0** is the test bench
that replays the firmwares and records the sessions that extend the next
build. The coverage is the contract between the three.

For the recompiled systems, m0boy translates a game's own code into C,
compiles it for the target's processor and links it with a compact runtime
standing in for the original hardware. Code the recompiler could not prove or
never saw running falls back to a small interpreter, so every game boots.
Saturn and Neo Geo MVS run through their own interpreters on the PC (see the
[Neo Geo notes](docs/NEOGEO.fr.md)). GP32 and Game Boy Advance share one
ARMv4T core, used both to execute and to recompile (see the
[GBA notes](docs/GBA.fr.md), in French).

| | Gamebuino META | Pokitto | ESPboy |
|---|---|---|---|
| Chip | SAMD21, Cortex-M0+ @ 70 MHz | LPC11U68, Cortex-M0+ @ 72 MHz | ESP8266 @ 80/160 MHz |
| Memory | 32 KiB RAM, 240 KiB flash for the game | 36 KiB RAM, 228 KiB flash | 80 KiB RAM, 4 MiB flash |
| Screen | 160×128 | 220×176 | 128×128 |
| Runtime version | 0.10.67 | 0.10.40 | 0.3.11 |

Newer targets on the shared ESP32 core (`targets/common/consoles/esp32/`,
PlatformIO) and the PC window: Gamebuino AKA (ESP32-S3, 320×240), ODROID-GO
(ESP32-WROVER) and PC (SDL2, native resolution, runtime 0.2.5). Which system
may generate for which console comes from the capability matrix
(`m0recomp --list-systems`).

## Quick start

```bash
build/bin/m0boy game.gb              # play it
deepeel game.gb                      # recompile it for this machine (explore, build, train)
build/bin/m0boy game.gb pokitto      # another console: project (+ firmware when the toolchain exists)
```

Playing needs nothing but the ROM: Game Boy (Color), NES (mappers 0 and 2),
PC Engine, Neo Geo Pocket, Game Gear, Master System, SG-1000, MSX
(first generation), Super NES, WonderSwan, Mega Drive and Neo Geo (MAME zip). Keys are
those of the PC window; `--frames N --ppm shot.ppm` runs without waiting and
saves the last picture.

Building takes a target (`pc`, `meta`, `pokitto`, `espboy`, `odroid`, `aka`).
Coverage is looked up beside the ROM (`<name>.deepeel/` or `<name>.cov`); when
absent, deepeel runs on the ROM and resumes an earlier analysis by itself
(`DEEPEEL=/path`, the `PATH` or the sibling `../memscan/build`). Output in
`<name>.m0boy/` (release archive + generated source archive).

The recompiler is also a library (`m0boy/build.h`, `m0recomp_build`): deepeel
links it, so `deepeel game.gb` alone goes from the ROM to the trained binary.

## What runs where

| Source | Desktop harness | META | Pokitto | ESPboy | AKA | ODROID-GO | PC (SDL2) |
|---|---|---|---|---|---|---|---|
| Game Boy (DMG) | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ |
| SG-1000 | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ |
| Game Gear | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ |
| Master System | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ |
| MSX1 (experimental) | ✅ | ✅ | ✅ | — | — | — | ✅ |
| PICO-8 | ✅ | ✅ | ✅ | ✅ | ✅ | — | ✅ |
| NES (experimental) | ✅ | ✅ | ✅ | — | — | — | ✅ |
| PC Engine (experimental) | ✅ | — | — | — | ✅ | — | ✅ |
| Vectrex (experimental) | — | ✅ | — | — | ✅ | — | ✅ |
| Mega Drive (experimental) | ✅ | — | — | — | ✅ | — | ✅ |
| Neo Geo Pocket / Color (experimental) | ✅ | — | — | — | — | — | ✅ |
| SNES (experimental) | ✅ | — | — | — | — | — | ✅ |
| Saturn (experimental, interpreter) | ✅ | — | — | — | — | — | ✅ |
| GP32 (experimental) | ✅ | — | — | — | — | — | ✅ |
| Game Boy Advance (experimental) | ✅ | — | — | — | — | — | ✅ |
| M0+ source: META / Pokitto firmware | — | — | — | — | ✅ | — | ✅ |

A check says the project generates, not that the game is fully playable; what
has been run, on what, and with which evidence label (**checked**, gm0,
**device**, **estimate**) is in each system's notes.

System notes: Game Boy (`docs/GB_CONFORMANCE.fr.md`), Sega 8-bit
(`docs/KOREAN150.fr.md`), MSX (`docs/MSX.fr.md`), PICO-8
(`docs/PICO8.fr.md`), NES / PCE / Vectrex / Mega Drive / SNES
(`docs/{NES,PCE,VECTREX,MEGADRIVE,SNES}.fr.md`), Neo Geo Pocket
(`docs/NGP.fr.md`), multi-system (`docs/MULTI_SYSTEM.fr.md`). The full
user guide is [docs/GUIDE.fr.md](docs/GUIDE.fr.md).

## How it works

- **Play-guided compilation**: before compiling, `compile.sh` plays the game
  on the host — random sessions, a no-input session, and coverage-guided
  exploration keeping a snapshot of every state where new code showed up. The
  sessions are kept per ROM in one store shared by every target
  (`profiles/<system>/<game>/`); a session you play yourself extends them.
- **Static sweep**: every byte is classified (padding, pointer tables), then
  speculative instruction runs count as code only when they reach an
  unconditional end without illegal opcodes. Flash gets compiled code, most
  executed first, then the swept code the sessions never reached.
- **Faithful fallback**: the generated C keeps the source CPU's semantics;
  a precise build (`--meta-precise`) is **checked** identical to the
  interpreter (Super Mario Land, all SG-1000 and Game Gear cartridges of the
  test collections).
- **Any ROM size**: compression of the cold sectors, then SD card streaming
  through an adaptive cache; cartridge RAM beyond the console lives in a
  `.SAV` on the card.

## Getting started

CMake 3.20+, Ninja, a host C/C++ compiler, Python 3, zlib; PlatformIO for the
META and the ESPboy. PICO-8 needs a [femto8](https://github.com/benbaker76/femto8)
checkout (`FEMTO8_DIR`, default `../femto8`).

```bash
cmake -G Ninja -B build .
ninja -C build
./compile.sh                 # asks for the console (META by default)
TARGET=pokitto ./compile.sh
# tests
cmake -G Ninja -B build . -DBUILD_TESTS=ON && ninja -C build
ctest --test-dir build --output-on-failure
```

Host binaries (m0recomp, players, runtimes, the linked deepeel) build with
LTO when the toolchain supports it; the firmwares generated by `compile.sh`
are not affected. A profile-guided build trains on the repository's own
CTest suite:

```bash
cmake -P cmake/pgo.cmake   # -> build-pgo/obj/bin (GCC required)
```

Each game lands in `roms/<console>/<system>/<Game>.zip` to unzip at the root
of the SD card. Useful `compile.sh` switches: `RELEASE=1`, `UPDATE=1`/`FORCE=1`,
`SOURCE=1`, `SRC_SYSTEM=gb|sg|gg|sms|pico8`, `REPLAY=1`/`PLAY=1`.

Without a console, [gm0](https://github.com/r043v/gm0) runs these firmwares
(`gm0 Game.zip`, `EMU_INPUT` scripts buttons).

## Limitations

- Game Boy Color is experimental (`--target pc --cgb`); console targets are
  DMG mode.
- Simplified GB timing; no link cable. SG-1000: unbanked ≤ 48 KiB, NTSC.
  Master System: no FM sound. PICO-8 cartridges must fit the heap.
- Code the sessions never reached runs in the interpreter, much slower.
- Performance figures marked **estimate** or **gm0** are not device
  measurements.

## Repository layout

- `recompiler/` — `m0recomp`: system registry, per-CPU emitters
  (`src/system/<system>/`), ROM storage planning.
- `targets/<system>/` — each system's runtime, platform frontends and host
  harnesses; `targets/common/platform/` is the frontend every console shares.
- `targets/consoles/` — bare-metal drivers and project templates per console;
  `targets/common/consoles/esp32/` the shared ESP32 core.
- `compile.sh`, `tools/` — batch conversion, flashing, profiles and play
  search.
- `tests/`, `docs/` — tests, French guide and development notes.

## Credits and licence

**m0boy is deliberately and massively vibe coded**, by GLM, Claude and GPT;
r043v guides the agents, tests on the consoles and makes the choices. No line
of what m0boy adds to its starting point was written by hand.

Started from [gbrecomp](https://github.com/arcanite24/gb-recompiled) by
arcanite24, a Game Boy recompiler for desktop computers;
[gm0](https://github.com/r043v/gm0) is the companion emulator. MIT, see
[LICENSE](LICENSE). No ROM and no built firmware are provided: convert only
games you own.
