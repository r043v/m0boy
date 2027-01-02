# m0boy

*Version française : [README.fr.md](README.fr.md).*

**m0boy turns console games into native programs**: SDL2 programs for the PC, and firmwares for small handhelds
(Gamebuino META, Pokitto, ESPboy, Gamebuino AKA, ODROID-GO).

It is the compiler half of a closed loop. [deepeel](https://github.com/r043v/deepeel) plays a ROM to discover
what its code is; m0boy compiles that coverage to C and links it with a compact runtime standing in for the
original hardware; what was never proven or seen runs in a small interpreter, so the game still starts. The
coverage is the contract: m0boy looks for no code by itself.

## Recompilation: level and cost per platform

<!-- levels:begin (tools/readme_levels.py in deepeel) -->

These percentages are a **maturity grid**, not the share of a game's code that is found or compiled: that total is unknown and differs from game to game. Each criterion weighs the same. ● done, with a test or a documented replay · ◐ partial · ○ missing · — does not apply (left out).

| Source platform | Checked native code | Port mode | Watched cost | Vulkan | Handheld project | Recompilation |
|---|:---:|:---:|:---:|:---:|:---:|---:|
| Game Boy | ● | ● | ● | ● | ● | 100 % |
| Game Boy Color | ● | ◐ | ● | ● | ○ | 70 % |
| NES | ● | ● | ● | ● | ● | 100 % |
| SNES | ● | ● | ● | ● | ○ | 80 % |
| SG-1000 | ● | ● | ● | ● | ● | 100 % |
| Master System | ● | ● | ● | ● | ● | 100 % |
| Game Gear | ● | ● | ● | ● | ● | 100 % |
| MSX1 | ● | ● | ● | ● | ● | 100 % |
| PC Engine | ● | ● | ● | ● | ● | 100 % |
| PC Engine CD | ● | ○ | ● | ● | ○ | 60 % |
| Mega Drive (68000) | ● | ● | ● | ● | ● | 100 % |
| Neo Geo MVS (68000) | ● | ● | ● | ● | ○ | 80 % |
| Neo Geo Pocket | ● | ● | ● | ● | ○ | 80 % |
| WonderSwan | ● | ● | ● | ● | ○ | 80 % |
| Vectrex | ● | ○ | ● | ○ | ● | 60 % |
| Saturn (SH-2) | ● | ● | ◐ | ● | ○ | 70 % |
| Game Boy Advance | ● | ◐ | ○ | ● | ○ | 50 % |
| GP32 | ● | ◐ | ○ | ○ | ◐ | 40 % |
| DOS | ● | ○ | ● | ○ | ○ | 40 % |
| META firmware (Cortex-M0+) | ● | ○ | ● | ○ | ● | 60 % |
| Pokitto firmware (Cortex-M0+) | ● | ○ | ● | ○ | ○ | 40 % |
| PICO-8 (Lua) | ◐ | — | ● | ○ | ● | 62 % |
| **All platforms** | | | | | | **76 %** |

**Checked native code**: compared with the interpreter or a reference machine. **Port mode**: the game as a C program
rather than an emulated machine (◐: partial). **Watched cost**: a CTest (`bench_*`) fails when the cost rises.
**Handheld project**: the recompiler writes a project for a handheld; that does not say that every game fits, or that
it was tried on the console.

### Host instructions per source instruction

x86-64 instructions executed for one instruction of the original processor, measured on 29 December 2026 on small
generated loops, not on games (Saturn: 28 December, no CTest). Lower is better. The harnesses do not all include the
same share of the machine: compare the two columns of a row rather than two rows. — not measured.

| Source platform | Native | Interpreted | Gain |
|---|---:|---:|---:|
| Game Boy | 12.9 | 86.8 | × 6.7 |
| Game Boy Color | 53.2 | 158 | × 3.0 |
| NES | 8.6 | 64.2 | × 7.5 |
| SNES | 59.4 | 832 | × 14.0 |
| SG-1000 | 13.5 | 79.6 | × 5.9 |
| Master System | 16.2 | 86.5 | × 5.3 |
| Game Gear | 16.2 | 87.4 | × 5.4 |
| MSX1 | 17.6 | 81.5 | × 4.6 |
| PC Engine | 21.2 | 55.5 | × 2.6 |
| PC Engine CD | 14.5 | 58.8 | × 4.0 |
| Mega Drive (68000) | 29.5 | 275 | × 9.3 |
| Neo Geo MVS (68000) | 21.5 | 493 | × 23.0 |
| Neo Geo Pocket | 26.2 | 294 | × 11.2 |
| WonderSwan | 47.3 | 283 | × 6.0 |
| Vectrex | 18.2 | 143 | × 7.9 |
| Saturn (SH-2) | 104 | 352 | × 3.4 |
| Game Boy Advance | 32.2 | 393 | × 12.2 |
| GP32 | 33.3 | 453 | × 13.6 |
| DOS | 25.5 | 335 | × 13.2 |
| META firmware (Cortex-M0+) | 12.4 | 219 | × 17.6 |
| Pokitto firmware (Cortex-M0+) | 19.4 | 252 | × 13.0 |
| PICO-8 (Lua) | 30.9 | — | — |

How much of a game can be found: [coverage levels in deepeel](https://github.com/r043v/deepeel#readme).

<!-- levels:end -->

## Quick start

```bash
build/bin/m0boy game.gb              # play it
deepeel game.gb                      # recompile it for this computer (explore, build, train)
build/bin/m0boy game.gb pokitto      # another console: project, and firmware when the toolchain exists
```

Playing needs nothing but the ROM. Keys are those of the PC window; `--frames N --ppm shot.ppm` runs without
waiting and saves the last picture. Coverage is looked up beside the ROM (`<name>.deepeel/` or `<name>.cov`);
when it is missing, deepeel is run (`DEEPEEL=`, the `PATH` or `../memscan/build`). Output goes to
`<name>.m0boy/`.

## What runs where

| Source | Desktop harness | META | Pokitto | ESPboy | AKA | ODROID-GO | PC (SDL2) |
|---|---|---|---|---|---|---|---|
| Game Boy (DMG) | — | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ |
| SG-1000, Master System, Game Gear | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ |
| MSX1 | ✅ | ✅ | ✅ | — | — | — | ✅ |
| PICO-8 | ✅ | ✅ | ✅ | ✅ | ✅ | — | ✅ |
| NES | ✅ | ✅ | ✅ | — | — | — | ✅ |
| PC Engine | ✅ | — | — | — | ✅ | — | ✅ |
| Vectrex | — | ✅ | — | — | ✅ | — | ✅ |
| Mega Drive | ✅ | — | — | — | ✅ | — | ✅ |
| Neo Geo Pocket, SNES, WonderSwan, Neo Geo | ✅ | — | — | — | — | — | ✅ |
| Saturn, GP32, Game Boy Advance | ✅ | — | — | — | — | — | ✅ |
| DOS | ✅ | — | — | — | — | — | — |
| META / Pokitto firmware (META only on AKA) | — | — | — | — | ✅ | — | ✅ |

A check says that the project generates, not that every game is playable. The capability matrix is
`m0recomp --list-systems`.

| | Gamebuino META | Pokitto | ESPboy |
|---|---|---|---|
| Chip | SAMD21, Cortex-M0+ @ 70 MHz | LPC11U68, Cortex-M0+ @ 72 MHz | ESP8266 @ 80/160 MHz |
| Memory | 32 KiB RAM, 240 KiB flash for the game | 36 KiB RAM, 228 KiB flash | 80 KiB RAM, 4 MiB flash |
| Screen | 160×128 | 220×176 | 128×128 |

## How it works

- **Coverage-guided compilation**: what deepeel proved (exploration, TAS replays, played sessions) is compiled,
  most executed first.
- **Faithful mode and port mode**: the faithful build keeps the semantics of the source CPU and is compared with
  the interpreter; the port mode turns the game into a C program, with direct calls and native waits.
- **Any ROM size** on the consoles: cold sectors compressed, then streamed from the SD card through a cache;
  cartridge RAM beyond the console lives in a `.SAV`.

## Build and test

CMake 3.20+, Ninja, a C/C++ compiler, Python 3, zlib; PlatformIO for the META and the ESPboy. PICO-8 projects are
written by `p8n` (`--p8n`); a [femto8](https://github.com/benbaker76/femto8) checkout (`FEMTO8_DIR`, default
`../femto8`) adds the older `p8c` chain, which is then the default.

```bash
cmake -S . -B build -G Ninja -DBUILD_TESTS=ON
cmake --build build
ctest --test-dir build --output-on-failure
./compile.sh                   # asks for the console (META by default)
TARGET=pokitto ./compile.sh
cmake -P cmake/pgo.cmake       # profile-guided host build (GCC)
```

Each game lands in `roms/<console>/<system>/<Game>.zip`, to unzip at the root of the SD card.
[gm0](https://github.com/r043v/gm0) runs the META and Pokitto firmwares without a console.

## Limitations

- Game Boy Color is for the PC (`--target pc --cgb`); the consoles run DMG mode.
- Game Boy timing is simplified; no link cable. SG-1000: unbanked, up to 48 KiB. Master System: no FM sound.
  PICO-8 cartridges must fit the heap.
- Code the sessions never reached is interpreted, much slower.
- Performance figures marked **estimate** or **gm0** are not device measurements.

## Documentation

In French: [user guide](docs/GUIDE.fr.md), [multi-system](docs/MULTI_SYSTEM.fr.md), and per system
[GB](docs/GB_CONFORMANCE.fr.md), [Sega 8-bit](docs/KOREAN150.fr.md), [MSX](docs/MSX.fr.md),
[PICO-8](docs/PICO8.fr.md), [NES](docs/platform/nes/RECOMPILATION.fr.md), [PC Engine](docs/PCE.fr.md), [Vectrex](docs/VECTREX.fr.md),
[Mega Drive](docs/MEGADRIVE.fr.md), [SNES](docs/SNES.fr.md), [Neo Geo Pocket](docs/NGP.fr.md),
[Neo Geo](docs/NEOGEO.fr.md), [GBA](docs/GBA.fr.md).

## Repository layout

- `recompiler/` — `m0recomp`: system registry, one translator per processor (`src/cpu/`), system generators
  (`src/system/`).
- `targets/<system>/` — runtime, frontends and test hosts; `targets/common/` is shared by all.
- `targets/consoles/` — drivers and project templates of the consoles.
- `tools/`, `tests/`, `docs/` — tools, tests, French guides.

## Credits and licence

**m0boy is deliberately and massively vibe coded**, by GLM, Claude and GPT; r043v guides the agents, tests on the
consoles and makes the choices. No line of what m0boy adds to its starting point was written by hand. MIT, see
[LICENSE](LICENSE). No ROM or built firmware is provided: convert only games you own.
