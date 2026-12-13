---
paths:
  - "src/ps2/system/**"
  - "src/ps2/renderer/vram.*"
  - "src/ps2/renderer/texture.*"
  - "src/ps2/renderer/model*"
  - "src/ps2/renderer/image_load.*"
  - "src/ps2/tests/map_cycle.*"
---

# Memory budget (32 MB EE RAM)

- A single program-wide dlmalloc heap (`system/heap.h`) carries per-tag accounting
  (`ps2::heap::MemTag`). Kernel, ELF image and stack are booked as `MemTag::ElfSys`, so the
  tags add up to the whole 32 MB. dlmalloc's page size is pinned to 4096 because ps2sdk's
  `sysconf` fails (see `ps2-platform.md`).
- **The worst moment is a map transition**, not any map. The outgoing level's data can
  overlap the incoming one's, and every out-of-memory failure in this port has happened there.
  Watch `PEAK`/`NEW PEAK` and the per-transition "load peak" line from `ps2_testmaps 1`.
- `MapCycle` prints a level's line after `EndRegistration`, plus a second "load peak" line
  with that transition's own heap-window peak and its per-tag split. Summaries from before
  that change hold mid-transition Tex/Mdl snapshots, so don't compare them to current ones.

## Measured history (MapCycle worst moment, of 32 MB)

- The view-weapon preload took it from 29.76 to 30.29 MB.
- **Free-before-load** (`CL_PrepRefresh` touch-only pass → `FreeUnregistered` → real pass;
  walls likewise in `LoadTexInfo`): 30.33 → **28.89 MB**. The textures+models overlap during
  power1's load had been 10.91 MB against a 7.76 MB steady max. The worst moment is now city3's
  own content (7.81 MB tex+mdl, 5.12 MB audio), with zero reloads.
- Wall mipmaps (WAL levels 1-3 on POT walls): 28.89 → 29.26 MB (max tex+mdl 7.81 → 8.17).
  `ps2_mipmaps 0` reproduces the old numbers.
- CD music: 29.31 MB (~25 KB static).
- CD music's WAV fallback moved the stream buffers to the heap (`MemTag::Music`, the `Mus`
  column), held only while a track plays: the loading plaque stops music, so transitions
  never carry them. Static dropped to ~12 KB. On the code of 2026-10-05 the worst moment is
  city3's steady state either way: **29.44 MB** with `.adp` tracks (2 × 8 KB buffers) and
  **29.54 MB** with every track falling back to a 44.1 kHz WAV (2 × 64 KB), 1.98 MB still
  free. Exactly the 112 KB of buffer difference.
- **The frame chain halves grew from 512 to 768 KB on 2026-10-11**, and the world arena (whose
  lump scratch holds both) from 7904 to 8416 KB. The worst moment rose to **30.08 MB**, city3
  again, ADPCM music, debug build. Every map's total rose 0.62-0.64 MB: the 0.5 MB arena plus
  ~0.13 MB of code added since 2026-10-05. The lowest free point fell from 1.96 to 1.12 MB, in
  the city3 -> strike load. All 39 maps still load, and the top chunk ended at 1.11 MB. An
  overflow no longer waits for the GS (see `performance.md`), so the halves can go back to
  512 KB if this headroom is ever needed: frames would overflow, cheaply, instead.
- **A compressed pack** (`baseq2/pak0.pkz`, MapCycle 2026-10-11, debug, against
  `mapcycle-chain768`):
  - All 39 maps load.
  - Every map's live total is +0.14 MB: tag `Pack`, 93 KB of directory tables (80 KB in
    release, which keeps no CRCs) plus the 40 KB whole-file workspace.
  - At a load peak `Pack` is 134 KB, or 206 KB with a deflated stream open (72 KB each, freed
    at close).
  - The worst moment rose from 30.08 to 30.26 MB (city3). The lowest sbrk headroom was 1.22 MB
    against 1.12 (strike).
  - The arena tracked the live increase, within ~0.07 MB apart from a transient bump. The
    end-of-pass top chunk was 55 KB against 1.11 MB, but arena-free plus headroom differed
    only by the 0.14 MB: where the free space lands is chaotic.
- **The 2026-10-19 SDK update** (ps2sdk `329e2bb`, newlib built with `HAVE_BLKSIZE`), same
  code, debug, pkz: the worst moment is 30.29 MB on both SDKs (city3's load; strike's load
  peak 30.24 MB), and every map's live total matches within the 0.01 MB the line shows. The
  end-of-pass layout differed (top chunk 819 KB against 161 KB, arena 24.54 against
  24.30 MB): a ~5 KB larger ELF moves where dlmalloc lands things.
- **The save devices, the menu work, the brightness curves and the screen offset** (12f2f9a to
  8d3d452 plus the menu config write, 2026-10-24, debug, pkz, `mapcycle-menu-gamma`): every
  map's live total and load peak rose 0.03-0.04 MB, the worst moment 30.29 to **30.33 MB**
  (city3), the lowest free point 0.92 to 0.86 MB (strike). All 39 maps load. The debug ELF grew
  20.7 KB of text (11.3 of it the save devices and notice) and 8.3 KB of bss, of which the
  brightness tables (`gamma.cpp`: two palettes, the light ramp and the light curve) are 3.3 KB
  and the video menu's slider and number rows about 2 KB. VRAM is unchanged: the fourth CLUT
  fits the CLUTs' page, so the texture heap stays 2408 KB.
- **Fixed segregated heaps for textures/models were rejected.** A partition must cover
  max(tex+mdl) + max(everything else), and those peak at different moments, so it costs about
  1.2 MB more than fragmentation does. Fragmentation (arena minus live peak) measured
  0.67-1.55 MB. If it ever matters, the follow-up is a top-down compacting tex/model region
  that shares the gap with dlmalloc.
- **The background loader** (tag `Aio`, 2026-10-26): ~20 KB static (its 16 KB stack, 32 request
  slots, the pending tables: 8 sounds, 16 textures, 16 models), a 44 KB inflate workspace on the
  heap from the first deflated request on, a 256-512 KB ring while a cinematic plays and a 64 KB
  one while a demo does (in place of the 64 KB stdio buffer), and file-sized staging for each
  sound, texture or model in flight (models over 768 KB load synchronously). Every drain site runs before a level's sweeps, so
  nothing of it survives into a load. **MapCycle 2026-10-28** (`mapcycle-aio`, debug, pkz, against
  `mapcycle-menu-gamma`): all 39 maps load; every map's live total and load peak are +0.04 MB
  through mine4 and +0.08-0.09 MB from fact2 on, the worst moment 30.33 → **30.41 MB** (city3),
  the lowest free point 1.30 → 1.20 MB. The first step is the code and statics of stages 1-6, the
  second the 40 KB inflate workspace, allocated by the first deflated mid-level request of the run
  (a dwell's sound or skin) and kept. Nothing else of the loader shows in a load.
  **MapCycle 2026-10-29** (`mapcycle-music-aio`, the music on the loader, plan §12.1): `Mus`
  16 → 64 KB on every level (two 32 KB ADPCM buffers while a track plays), so live totals
  +0.03-0.05 MB; load peaks -0.01 to +0.04 MB (the music opens while the plaque is still up, so a
  peak late in a load can include it); worst moment 30.41 → 30.40 MB, lowest free 1.20 → 1.19 MB.
- **Strip mode (720p/1080i, `experimental_hi-res` branch, MapCycle 2026-11-28, 1080i, debug):**
  all 39 maps load; the worst moment is **31.04 MB** (city3, against 30.41 in the other modes) and
  the unclaimed heap bottomed out at 260 KB. Strip mode's own: tag `HiRes`, 96 KB of ZBUF fixup
  lists and two 256 KB chain overflow blocks (gs-renderer.md), plus a loading screen's chain
  copy (a few KB) while a `.bsp` is parsed; every map's live total about +0.6 MB. It is the
  tightest the port has run: anything new held across a load in strip mode needs a cycle.
  `build/baselines/hires-1080i-mapcycle.emulog.txt`.
- **The `Debug` tag** (2026-12-13): the frame log's two 64 KB buffer halves and the background
  writer's 16 KB stack (system/appender.h), allocated when `ps2_frame_log` goes on and freed when
  it goes off, so 144 KB in a perf capture and nothing otherwise; a MapCycle doesn't turn the log
  on. Release builds without the profiler have none of it.
- `pics/*` are never freed. A stray key press that opens a menu shows up as extra Tex in a
  cycle (e.g. `pics/inventory.pcx`, 48 KB).
- Load-time and debug-only sources build `-Os` (`SIZE_OPT_CXX_SRC` in CMakeLists.txt), which
  saves ~9 KB of `.text` for level data.
- **The LTO builds' code is 93 KB larger** (2026-12-13: release `.text` 1435 → 1531 KB, data
  and bss ~2 KB smaller), from inlining across files; the `-Os` files keep their size
  optimization. That much less heap for a level. The MapCycle runs in the profiling builds
  too (since 2026-12-13; it was debug-only, and a `profile_lto` run with it set just played
  the attract loop), so `profile` against `profile_lto` measures what the larger code costs
  the worst moment, with release's code size give or take the profiler.
- **MapCycle, `profile` against `profile_lto` (2026-12-13, `39a5863`, pkz, PCSX2,
  `build/baselines/cmake-lto-2026-12-13/testmaps-*.emulog.txt`):** both loaded all 39 maps,
  none timed out. Every map's live total and load peak is +0.09-0.10 MB under LTO, the code's
  growth and nothing else; the worst moment **30.37 → 30.46 MB** (city3 and strike tie, as they
  do in both). The per-map FREE moved -0.53 to +0.35 MB with the heap's layout, its lowest
  0.63 → 0.98 MB (strike); after the pass the arena was 24.79 → 24.34 MB, the top chunk
  345 → 836 KB. So LTO costs the budget its code size, about 0.1 MB of the 1.5 MB left at the
  worst moment. The profiling builds' worst moment sits below the debug cycles' 30.41 MB above,
  their code being smaller.

Reference summaries live in `build/baselines/` (local, untracked): `mapcycle-fbl0` (before
free-before-load), `mapcycle-fbl1`, `mapcycle-mip0`/`mip1`, `mapcycle-vwep`,
`mapcycle-cdmusic`, `mapcycle-cdmusic2` (ADPCM, 512 KB chain halves), `mapcycle-cdwav` (WAV only),
`mapcycle-chain768` (ADPCM, 768 KB halves), `mapcycle-sdk-986ff32` and `mapcycle-sdk-329e2bb`
(pkz, the 2026-10-19 code on the old and new SDK), `mapcycle-menu-gamma` (the 2026-10-24 code),
`mapcycle-aio` (the background loader, 2026-10-28).
