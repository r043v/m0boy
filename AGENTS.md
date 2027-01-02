# Working on m0boy

m0boy recompiles the games of many old systems (Game Boy, Z80 consoles and
MSX, NES, PICO-8, Vectrex, PC Engine, Mega Drive, Neo Geo and Pocket,
WonderSwan, SNES, Saturn, GP32, GBA, M0+ firmwares) into small-handheld
firmwares and PC programs. deepeel supplies the coverage that says what is
code; the generator looks for none by itself on any platform. Start with `README.md`, then
`docs/GUIDE.fr.md` and the system's note in `docs/`. `--system` is the source
console, `--target` the destination; which pair may generate comes from the
capability matrix in `recompiler/src/system.cpp` (`m0recomp --list-systems`).

## Layout

- `recompiler/`: `m0recomp`. System registry (`include/m0boy/`,
  `src/system.cpp`), CPU decoders and emitters (`src/cpu/`, `src/system/<system>/`,
  `src/codegen/meta_emitter.cpp` for the Game Boy consoles).
- `targets/<system>/`: runtime, platform frontends, host harness of a system.
  `targets/common/` is what every console shares (common files are named
  `m0_*`); `targets/consoles/<console>/` the bare-metal drivers and templates.
- `compile.sh`, `tools/meta-compiler/` (Node port), `tools/profile/` (play
  profiles and search), `tools/gb-emu/` (firmware emulator used to profile).
- `tests/`, `docs/`.

## Build and test

CMake with the Ninja generator:

~~~sh
cmake -S . -B build -G Ninja -DBUILD_TESTS=ON && cmake --build build
ctest --test-dir build --output-on-failure
~~~

## Permanent context

- Pattern recognition (waits, delays, copies, fills) in any recompiler or runtime: read
  `docs/PLAN-MOTIFS-COMMUNS.fr.md` first and keep it current. One step at a time, pause at the end of each, commit and
  push every major advance.
  Add generic patterns once in the common base (recompiler/include/m0boy/pattern_loop.h
  and recompiler/src/patterns/loop.cpp). Keep machine-specific patterns and vetoes in
  the platform adapter. Report static decisions with m0::patterns::inspect or record.

## Rules

- **One window for every mode of every platform.** Recompiled, native port, interpreter, software or Vulkan: every PC
  program opens the same window from the common front end. Display, scaling, filters, fullscreen, pads, save states,
  snapshot (F5), input record and replay are written once there, never in one console's host. A console only provides
  its picture, its sound, its state and its pad layout. Today most consoles still create their own window
  (`SDL_CreateWindow` under `targets/*`): moving them to the common front end is required work, and no new host window
  is accepted.
  `docs/FENETRE.fr.md` says what the front end does and which consoles are moved.
- A precise build (`--meta-precise`) prints the same `run_hash` (and, where
  the harness has them, `image_hash`/`audio_hash`) as `--interp` for the same
  input, from the coverage and without it. Generated firmwares must still fit
  the RAM/flash report.
- A change to a shared frontend keeps every console building; if it is meant
  to leave one unchanged, compare `firmware.bin` with the previous build.
- Device assembly cannot run on the host: compare it with the C version on
  the estimator (`targets/meta/tools/m0bench/`, `--cflag=-DBENCH_PIXEL_HASH`)
  or with the self-test builds (`SG_SELFTEST`, `GG_SELFTEST`).
- SG-1000 also: `out_mismatch=0` (device renderer against the reference); an
  MSX change leaves the SG-1000 firmware identical byte for byte.
- NES: `out_mismatch=0` and `hit_mismatch=0`; APU changes keep `--wav`.
- Vectrex: VIA changes keep the `--interp` hash on the ROM collection and the
  `--wav`.
- The 68000 is shared by the Mega Drive, the Neo Geo and the Saturn sound CPU:
  `m68k_forms_md`, `m68k_forms_ng` and `saturn_sound` stay green.
  YM2612 changes keep `megadrive_ym2612_matches_ymfm` exact (ymfm in
  `output/deps/ymfm`, test oracle only).
- SNES: a PPU, DMA or APU change keeps the recorded hashes of `docs/SNES.fr.md`.
- PICO-8: `test_pico8_e2e` keeps its recorded screen hash, also with `-DP8_GC_STRESS`.
- Label `m0_estimate.py` and gm0 numbers as estimates, never as device
  measurements.
- Bump `targets/meta/VERSION` or `targets/consoles/<console>/VERSION` when a
  change alters what that console's firmwares do.
- Track every divergence (screen, state, sound, timing) with `deepeel desync`
  against a reference. When manual reverse engineering was needed (side script,
  reading dumps, comparing by eye), follow it with a change to desync so that it
  reports that unhandled case by itself, generically (no per-ROM case), tried on
  the case's capture and committed.

## GP32 — ARMv4T

- Write the CPU from scratch. Remove the legacy interpreter entirely,
  including generated projects and fallback paths. Use no external CPU
  code and reuse no code from previous engines. Transitional reference
  engines are for output comparison only. Use the original shared ARM920T
  and ARM7TDMI core for execution and AOT semantics.

## Commits

- The author of a commit stays the session's git user (r043v); an agent that
  did the work signs it with its own `Co-Authored-By:` trailer (for example
  `Co-Authored-By: GLM <noreply@z.ai>`). Never commit agent work anonymously.

## Hygiene

- No ROMs, BIOS files, built firmwares or ROM-derived data in the repository
  or in a release archive.
- Generated projects go to `out/` or `output/`, logs and captures to `logs/`
  (all ignored).
- Do not claim compatibility, accuracy or performance beyond the evidence
  actually collected.
