# Quake II for the PlayStation 2

id's Quake II (3.19) ported to the PS2 with only the free ps2dev SDK. Two halves:

- **`src/client`, `src/common`, `src/game`, `src/server`**: id's original C, kept as close to
  untouched as possible. Every change is tagged `// [PS2_QUAKE]: <why>`.
- **`src/ps2`**: the console backend, all new C++20 (no exceptions, no RTTI, strict `-Werror`).
  It plugs into the engine at the old platform seams: `refexport_t`, `Sys_*`, `NET_*`, `IN_*`,
  `SNDDMA_*`, `CDAudio_*`, `Sys_Save*`. [src/ps2/common.h](src/ps2/common.h) is the one header
  that bridges to the C engine.

[README.md](README.md) is the architecture document: the renderer, VU1 path, sound, input,
memory, save games, debugging cvars and the PCSX2 setup. Read the section you need before
changing a subsystem, and keep it current when behaviour changes. [CVARS.md](CVARS.md) lists
every backend cvar. Add new ones there, with their debug/release defaults and flags.

## Toolchain

- EE compiler: `mips64r5900el-ps2-elf-gcc`/`g++` (GCC 15). There is no `ee-gcc`/`ee-g++`, so
  don't go looking for them. VU tools: oxide-vusl (from the oxide-vcl submodule, below) and
  `dvp-as`. Also `bin2c`. Building oxide-vusl needs a Rust toolchain (`cargo`, a recent stable
  release).
- `$PS2DEV` = `~/ps2dev`, `$PS2SDK` = `~/ps2dev/ps2sdk` (EE headers in `ee/include`). The
  SDK's C sources, for checking what a library really does, are under
  `~/ps2dev/src/ps2dev/build/ps2sdk/ee/<lib>/src/`. gsKit is at `~/ps2dev/gsKit`.
- Updating it: `cd ~/ps2dev/src/ps2dev && PATH="$(brew --prefix gnu-sed)/libexec/gnubin:$PATH" ./build-all.sh`
  (`./build-all.sh 3 4 5` reruns only those steps: 1 toolchain, 2 ps2sdk, 3 ports,
  4 ps2-packer, 5 ps2client). ps2sdk-ports needs Homebrew's `pkgconf`, and its install runs
  `sed -i` on symlinked `.pc` files, which BSD sed refuses. Then rebuild from empty trees
  (`rm -rf build/<preset>`): CMake sees a changed SDK header but not a changed library. `build-all.sh` builds ps2sdk's master; to match
  CI's pin, run the step with its commit instead, from `build/`:
  `../scripts/002-ps2sdk.sh <sha>`. Last rebuilt 2026-10-19 (toolchain, newlib `8881dc4`)
  and 2026-11-04 (ps2sdk `d41ea62`, CI's pin).
- Submodules: `src/tools/oxide-vcl` (oxide-vusl, the VUSL compiler the VU programs are written
  for, and the VCL compiler under it) and `src/tools/miniz`. The build uses the pinned
  oxide-vusl it builds into `build/tools/oxide-vcl/release/oxide-vusl`, never one on `PATH`.

## Build and verify

- CMake presets, Ninja. Each preset is a tree under `build/<preset>/`:
  `cmake --workflow --preset <preset>` configures (a no-op once done) and builds,
  `cmake --build build/<preset> [--target <t>]` builds a configured tree. Files: `CMakeLists.txt`
  (sources, targets), `CMakePresets.json`, `cmake/Q2Config.cmake` (every config's flags),
  `cmake/toolchains/ps2-ee.cmake`, `cmake/Q2{Vu,Irx,HostTools}.cmake`.
- **`cmake --workflow --preset debug` is the compile check.** It is fast, uses the real flags
  (the full GCC-only warning set, `-Werror`) and links the ELF. Don't build host-side stub
  harnesses just to see whether something compiles. ps2sdk headers shadow host libc++ ones, and
  the GCC-only warnings (`-Wlogical-op`, `-Wduplicated-*`) would be missed.
- **Check the build's exit status. Grepping its output for `error:` is not enough.** Not every
  tool's failure says `error:`, and a failed VU build leaves the previous run's `.vsm` and `.o`
  in `build/<preset>/vu/`, so what is there may not be what the sources say.
- The configs (README, "Build configurations"): `debug` (`-O2`, asserts, debug tools,
  profiler), `release` (`-O3`, none of them), `profile` (release plus
  `PS2_QUAKE_PROFILE`: the profiler, the frame log, `ps2_perftest`; what captures run),
  `profile_lto` and `release_lto` (the same with `-flto`). **`release_lto` and
  `iso_release_lto` are what ships** (`make_github_release.sh`, since 2026-12-13), so
  `profile_lto` is the capture that measures the shipped code. The symbols are in
  `quake2_unstripped.elf` next to each stripped ELF. `--target run` launches PCSX2.
- The disc builds are `iso_debug`, `iso_release`, `iso_release_lto`, `iso_profile` and
  `iso_profile_lto` (`PS2_QUAKE_ISO=1`): data off a CD/DVD image for Open PS2 Loader or PCSX2,
  saves to the card only. Their `<preset>-image` presets (and `run`) also make `quake2.iso` from
  `baseq2/` with `make_iso.py`; the plain preset builds the ELF alone. Code that differs tests
  `#if PS2_QUAKE_ISO`.
- The host tools (`src/tools/host`) are a CMake project of their own (host compiler), which the
  build configures into `build/tools/host/` and builds on every run (an ExternalProject). They
  and oxide-vusl live once in `build/tools/`, shared by every tree; a tree's `clean` target
  leaves them alone.
- CI: `.github/workflows/ps2.yml` builds all ten presets on Linux, in the ps2dev `ps2sdk` image
  pinned by digest, for every change but docs. It keeps no ELF, since releases are packaged
  from local builds. `tools.yml` builds the host tools alone, with GCC, Apple clang and MSVC.
  See [.claude/rules/ci.md](.claude/rules/ci.md).
- `PS2_QUAKE_DEBUG`, `PS2_QUAKE_ASSERTS`, `PS2_QUAKE_PROFILE` and `PS2_QUAKE_GPU_SAMPLER` are
  always defined to 0 or 1. Test them with `#if`, never `#ifdef` (`-Wundef` is on).
  `PS2_QUAKE_GPU_SAMPLER` (the GPU sampler, cmd_buffer.h) follows `PS2_QUAKE_PROFILE` unless
  `-DQ2_GPU_SAMPLER=ON/OFF` says otherwise, and reaches the VU programs too (each tree compiles
  its own).
- CMake rebuilds what a changed flag, CMake file or cache variable affects; no clean is needed.
  For an experimental define, configure a tree of its own:
  `cmake --preset debug -B build/<name> -DQ2_EXTRA_DEFINES=PS2_QUAKE_IO_LOG=1`.
- Source lists in `CMakeLists.txt` are explicit. Add a new `.cpp` to `PS2_CXX_SRC`, and to
  `SIZE_OPT_CXX_SRC` (built `-Os`) if it is load-time or debug-only rather than per-frame.
  Build the `compiledb` target after adding or removing files.
- Debug, release, iso_debug and iso_release built byte-identical ELFs to the old Makefile's
  when CMake replaced it (2026-12-13). Keeping the flags as ordered option lists, not
  `CMAKE_<LANG>_FLAGS`, is what keeps CMake's defaults out of them.
- Tests and runtime checks run in PCSX2 or in host harnesses: see
  [.claude/rules/testing-pcsx2.md](.claude/rules/testing-pcsx2.md).

## Git workflow

- One branch: commit directly on `main`. Don't create feature branches unless asked. Push
  only when asked.
- `git fetch` first. The user sometimes commits on GitHub directly, so fast-forward if
  behind.
- Push submodules before the repo that pins them: **oxide-vcl → quake2-ps2**. A gitlink that
  reaches GitHub before its submodule commit breaks recursive clones.
- Commit subjects are one sentence ending in a period, often prefixed with the area:
  `CD music: stream the soundtrack from loose SPU2 ADPCM files.`

## Things that bite (details in the rules)

- The EE FPU has no Inf/NaN (1/0 = FLT_MAX), and double is soft-float. Host and target
  silently disagree on degenerate math.
- ps2sdk stubs some libc calls to fail (`sysconf` → -1), and some of its register macros
  don't parenthesize their arguments. Verify before trusting either.
- SIF DMA target buffers need `alignas(64)`.
- A VU program that builds can still be wrong. Only the screen, a console capture or a VU1
  memory dump tells you (see vu-microprograms.md).
- GS alpha 1.0 is `0x80`. Normalized ST spans the power-of-two TEX0 extent, not the image.
- PCSX2 models neither the EE cache nor GS-internal cost. A capture only gates regressions
  for those.
- `baseq2/autoexec.cfg` never runs on this port. Scripted test sessions need another way in.

## Rules index (`.claude/rules/`)

When a finding is durable (a hardware fact, a toolchain trap, a measured baseline, a test
recipe), record it in the matching rule file below, so it travels with the repo.

| File | Loaded for | Covers |
| --- | --- | --- |
| [testing-pcsx2.md](.claude/rules/testing-pcsx2.md) | always | PCSX2 setup and logs, scripting a session and its traps, built-in tests, the known TLB flake; points to the four below |
| [testing-recipes.md](.claude/rules/testing-recipes.md) | `src/ps2/tests`, debug menu, menu.c | scripted screenshot sessions, driving menus without keys, building an older commit beside the tree |
| [testing-storage-boot.md](.claude/rules/testing-storage-boot.md) | iop_boot, `src/ps2/fs`, log_file, make_usb_image.py, make_iso.py | USB/HDD boot in PCSX2, disc builds and images, launcher states, the loader test, boot, log and disc harnesses |
| [crash-triage.md](.claude/rules/crash-triage.md) | `src/ps2/debug` | the pipeline hang report, VU1 dump forensics, the exception handler and testing it |
| [host-harnesses.md](.claude/rules/host-harnesses.md) | renderer, input, fs, audio, math | fake-header recipes per subsystem, ASan tricks, seeded mutants |
| [backend-cpp.md](.claude/rules/backend-cpp.md) | `src/ps2`, host tools | naming, types, file style, passing the strict `-Werror` set |
| [ps2-platform.md](.claude/rules/ps2-platform.md) | `src/ps2` | ps2sdk traps, EE FPU, SIF DMA, IOP modules, ROM FILEIO, memory card, libcdvd and OPL |
| [gs-renderer.md](.claude/rules/gs-renderer.md) | `src/ps2/renderer` | GS/libdraw facts, frame model, CLUTs, VRAM blocks, mipmaps, ST scaling |
| [vu-microprograms.md](.claude/rules/vu-microprograms.md) | VU sources | the oxide-vusl build and its generated headers, writing VUSL for these programs, dvp-as, VU0 inline asm, runtime probes |
| [performance.md](.claude/rules/performance.md) | `src/ps2`, frame-log scripts | EE codegen facts, what PCSX2 can measure, capture/A-B/asm-test recipes |
| [engine-c.md](.claude/rules/engine-c.md) | id's C | editing rules, engine quirks and bugs, registration, save-format duty |
| [memory-budget.md](.claude/rules/memory-budget.md) | heap, VRAM, assets, MapCycle | the 32 MB picture, map-transition peak, measured budgets |
| [audio.md](.claude/rules/audio.md) | `src/ps2/audio`, musenc | CD music format and pipeline decisions, costs |
| [save-games.md](.claude/rules/save-games.md) | `src/ps2/save`, g_save.c, sv_ccmds.c, menu.c | save design and devices, format, the save notice, failure messages, icon, config.cfg policy, how to test |
| [ci.md](.claude/rules/ci.md) | `.github` | the two workflows, the pinned ps2sdk image and moving it, checking a Linux build without Docker, runner traps |
