# Experimental: HD texture and model pack (branch `experimental_hd-assets`)

Status: plan, drafted 2026-12-16 from a survey of `main` at `8bfc5ed`, doom3-bfg-ps2 and the
Yamagi pack. Nothing below is implemented yet. Mark phases done here as they land.

## Context

Yamagi's Quake II texture pack (`textures.zip`, 374 MB) and model pack (`models.zip`, 34 MB) are
the goal. Today the port loads raw `.wal`/`.pcx`/`.tga`/`.md2` and converts them at load time. Its
textures are PSMT8 on one shared palette and stay resident in EE RAM, and they upload synchronously
into a 2.4 MB VRAM heap. A frame is one big DMA chain in two 768 KB halves, with world vertices
copied into it.

The aim is an offline bake tool that turns the pack into GS-ready textures (each with its own
CLUT, after doom3-bfg-ps2's GSTX v2) and VIF-ready meshes inside a pkz. The renderer then only
REFs that data into DMA chains. The plan also keeps:

- 60/50 fps on NTSC/PAL;
- the classic assets, with no bake step for them.

### What the survey found (it shapes everything below)

**The pack.** Read from the zips' central directories with HTTP ranges, nothing downloaded.

- `textures/` holds 2291 TGAs, 716 MB uncompressed, at 4× the originals. Most are 256² (24- and
  32-bit), then 128² and 512²; ten are 1024². It has no `env/` (sky) and no `pics/`.
- The skyboxes in HD mode come from pak0 instead: it ships every sky twice. The `env/*.pcx`
  faces are what `sky.cpp:446` loads today. The 60 `env/*.tga` files are 256² at 24-bit, six
  faces for each of the 10 skies (`unit1_`-`unit9_`, `space1`).
- The models pack has 43 new `tris.md2`, for weapons, items and objects only. View weapons have
  2-4× the geometry: v_machn is 395 KB, v_bfg 338 KB.
- Monsters keep their geometry and get new **JPG** skins; others get TGA or PNG skins. The new
  MD2s name new skins (`skin_new.pcx`), with the `.pcx` shipped beside the `.tga`.
- So the bake tool must decode TGA, JPG and PNG.

**EE RAM is the binding limit.** MapCycle's worst moment is 30.46 of 32 MB (city3, profile_lto):
Tex 4.70 MB, Mdl 3.47 MB, World arena 8.22 MB fixed, Audio 5.12 MB, 1.12 MB free. HD texels
can't be resident. Hence the chosen design: **classic-size mips stay resident, and HD top
levels stream into an elastic EE cache.**

**VRAM.** The texture heap is 2408 KB on NTSC and 2168 KB on PAL. It is shared with up to
768 KB of lightmap atlases, and city3's walls already take 1391 KB. A 256² PSMT8 texture with
its mips and CLUT is 88 KB, and a 512² one 350 KB. HD top levels must be capped (256² by
default) and paced.

**Uploads are synchronous today.** `gs::UploadTexture` (`src/ps2/renderer/gs.cpp:779`) waits
for the GS (`WaitIdle`) and then uses PATH3. Streaming promotions mid-frame would stall it, which
is the strongest reason to do the submission rework first.

**doom3-bfg-ps2's submission model is not small bursts.**

- It builds the list in two 8 KB scratchpad halves and drains them with fromSPR (DMA ch8) into
  a 128 KB ring per frame. It still kicks once per frame, pipelined.
- The chain is small because vertex packets, GSTX upload streams and state blocks are REF'd in
  place.
- Uploads are inline in the chain over PATH2: a VIF FLUSH, BITBLTBUF, a REF of the file's
  stream, then TEXFLUSH.
- Here, MD2 attributes are already REF'd, but world triangles are copied (`view.cpp:1059-1155`).

**Memory gained from the rework.**

- The chain halves live in the world lump scratch (`model_load.cpp:95-103`), whose real need is
  0.91 MB (lab.bsp). The rework frees about 0.55 MB, and the per-kick `FlushCache(0)` goes away.
- This model replays a whole-frame chain, so `experimental_hi-res`'s strip replay stays
  compatible if the two branches are merged later.

**Size assumptions to keep.**

- Wall ST is normalized by `Texture::srcWidth/srcHeight` (`model_load.cpp:1059-1069`), and the
  warp uses `1/srcWidth` (`render_system.cpp:932`). An HD wall keeps reporting the WAL's size.
- No engine C code reads image sizes. Engine names are always `.wal`/`.pcx`, so the hook belongs
  in the backend's lookups (`TextureCache::LoadFromFile`, `texture.cpp:525`; `mod::Find`).

**CLUT and gamma.**

- Indexed binds use CLD=4 against CBP0 today. Brightness, contrast and `ps2_intensity` live in
  the four shared CLUTs (`gamma.h`).
- Per-texture CLUTs need a new load policy, and a rewrite of their CLUTs when gamma or intensity
  changes.

**Reusable code in doom3-bfg-ps2** (same author, so copy it with attribution):

| What | Files |
| --- | --- |
| GSTX v2 | `src/tools/assets/gstx_v2.{h,cpp}`, `gs_memory.{h,cpp}` |
| Palette and quantizer (variance split + Lloyd, PSMT4-if-RMSE≤3 else PSMT8) | `palette.cpp` |
| Area resampler | `image.cpp` (ResampleArea) |
| Cook policy | `texture_pack.cpp` (CookTexture) |
| Runtime validator and relocation | `src/ps2/renderer/texture_format.{h,cpp}` |
| VIF encoders | `vif.h` |
| Display list | `dma_list.{h,cpp}` (UploadImage, Drain) |
| Format rules | `docs/plans/RENDERING_ARCHITECTURE.md` §10.4, §12.1, §15.1 |

## Approach

The work is in six phases, each gated by a measurement against the Phase 0 baselines. The
classic path stays the default (`ps2_hd_assets 0`) at every phase, and it must not regress.

### Phase 0: Branch and baselines

- Branch `experimental_hd-assets` from `main` after `git fetch`, and push only when asked.
- Record baselines on `profile_lto`:
  - a PCSX2 MapCycle (`ps2_testmaps 1`);
  - PCSX2 `ps2_perftest 1` and `2` (the GPU sampler);
  - console NTSC and PAL perf captures (59.9 / 50.1 fps today).
- Back up `config.cfg` and `Mcd001.ps2` first (testing-pcsx2.md).

### Phase 1: Submission rework (SPR list → ring, REF'd data, inline uploads)

The rework stays in `src/ps2/renderer/cmd_buffer.*` and `render_system.*`, and is used from
`view.cpp`, `md2.cpp`, `sky.cpp` and `gs.cpp`. Each step lands and gets measured on its own:

1. **SPR builder.**
   - Writers emit into two 8 KB scratchpad halves (`0x70000000`).
   - `Drain()` copies a full half by fromSPR into the frame's ring and keeps filling the other.
     That means `EE_SYNCL` and a wait on the previous fromSPR.
   - At first the ring is the existing 768 KB halves, so the step can be A/B'd with no content
     change.
   - Keep `KickBuilt` (the world-pass kick), the overflow carry-on and `ps2_gs_latency`.
   - The `FlushCache(0)` per kick goes away for ring data, but CPU-written REF targets still
     need `SyncDCache`.
2. **World vertices REF'd in place.**
   - Store each surface's vertices in the world hunk already in the VIF unpack layout (the hunk
     is qword-aligned for this, `model_load.cpp:78-81`).
   - A VU chunk becomes several `UNPACK`-by-REF tags at rising VU addresses, then one `MSCAL`:
     about 1 qword per surface instead of its vertices.
   - Surfaces whose packed colour changes per frame (light styles, dlights) still copy into the
     ring, so the GS never reads a hunk the EE is rewriting.
   - Recheck `bspinfo`'s hunk sizing if the layout grows.
3. **Inline uploads.**
   - Replace synchronous `gs::UploadTexture` mid-frame with chain uploads over PATH2: FLUSH,
     BITBLTBUF, a REF of the pixels behind prebuilt TRXPOS/TRXREG/TRXDIR + IMAGE tags, then
     TEXFLUSH.
   - Extend VRAM pins to the frames in flight (as `experimental_hi-res` did, with two frames of
     pins).
   - Out-of-memory recovery keeps its drain-and-defragment fallback.
4. **Shrink.**
   - Size the ring from the frame log's chain bytes. D3 uses 128 KB; start at 2 × 256 KB. The
     rings get their own allocation and leave the lump scratch.
   - **The world arena is sized at startup from the pack that loaded**, not from constants.
     `ReserveWorldArena` runs after the file system is up.
     - The classic BSP path keeps bspinfo's worst case (6.72 MB hunk + 0.91 MB scratch + margin).
     - A baked world (Phase 2's `.wdb`, VIF-ready, no lump decode) needs far less scratch, maybe
       none. The bake writes the set's worst hunk and scratch needs into the pack's manifest, and
       the arena takes those.
     - A map without a baked world in an HD session still loads classic. So when the manifest
       doesn't cover every map, the arena takes the larger of the two needs. Either way an
       overrun stays loud.
   - Rerun the MapCycle on both packs.
   - **Gate:** no console fps or drop regression on NTSC or PAL, and every 39 maps load.

Document it in README "Frame chain", `performance.md` and `memory-budget.md`.

### Phase 2: Bake tool `q2bake` (host, `src/tools/host/q2bake/`)

**Build.**

- A multi-file host tool in the host CMake project, held to the host tools' warning set and the
  Clang/GCC/MSVC CI (`tools.yml`).
- stb_image (the header-only library, vendored under `src/tools/host/q2bake/third_party/`, with
  its license) for TGA, JPG and PNG. stb_image_resize isn't needed, since the area resampler comes
  from D3.
- miniz (already a submodule) to read the Yamagi zips and `pak0.pak`/pkz directly.

**Inputs.**

- `baseq2/pak0.pak`, for WAL sizes, the classic MD2s and BSP texinfo.
- The user's `textures.zip` and `models.zip`.
- Optional: a JSON policy (caps, PSMT4 thresholds).

**Shared format header.** `src/ps2/renderer/baked_formats.h`, `<cstdint>` only:

- the GSTX v2 header, as in D3, plus Quake's logical (WAL) width and height and a usage;
- an HD-tier header;
- a baked MD2 header;
- converter versions and FNVs, per D3 §15.1 (canonical output, byte-identical across hosts).

**Texture cook**, per texture name:

- A **base tier**: a GSTX v2 image whose level 0 is the classic size, area-resampled from the HD
  source with mips to 8×8. It gets its own CLUT, PSMT4 or PSMT8.
- An **HD tier**: a GSTX v2 image of the full chain, from the HD level 0 (capped at 256²,
  configurable to 512²) down. It **shares the base tier's palette**, so swapping tiers never
  changes colours.
- One palette per texture, built from the HD source.
- Non-POT skins are resampled to POT (ST scale 1). Tiling non-POT walls are resampled as today.
- Every output runs the target's validator.

**Sky cook** (`env/<sky><face>.tga` from pak0 → `env/<sky><face>.gtb`):

- Base tier only, at the TGA's full 256². A sky is always on screen whole, so there is nothing
  to stream.
- **One palette for all six faces of a sky.** Per-face palettes would quantize a face's edge
  differently from its neighbour's, and the cube's seams would show.
- PSMT8 by default, so its VRAM and EE cost matches today's PCX faces (6 × 64 KB). Sky
  gradients are where 256 colours band the most:
  - the report gives each sky's error;
  - the policy can pick PSMCT16 per sky (128 KB a face) if a console look says the banding
    shows, priced against the VRAM heap.
- No mips, as today. Half-size faces, which `ps2_skymip` or a rotating sky ask for
  (`tex::SetSkyDownsample`), come from a bake-time variant (`.gtb` at 128²) in HD mode, not a
  runtime downsample, since `DownsampleIndexed2x` is classic-only.
- A sky whose six TGAs aren't all present keeps the classic PCX faces.

**Model cook.** Baked MD2 packets (Phase 5's format) for every MD2 the pack replaces, plus
optional classic ones.

**World cook** (`maps/*.bsp` → `maps/*.wdb`):

- The surfaces' vertices go into Phase 1's VIF unpack layout, with the rest of the hunk's tables
  precomputed, so the runtime loads the hunk image with no lump decode and little or no scratch.
- The cook runs the same layout code as the runtime BSP loader: shared code, or a byte-compared
  host test. That keeps the two paths identical.
- The manifest records each map's hunk and scratch needs.
- Collision still loads id's `.bsp` (`CM_LoadMap`). Only the renderer's world comes from `.wdb`.

**Output: `baseq2/pak1-hd.pkz`.**

- Members are **stored**, 64-byte-aligned through a local extra field, so the loader can read a
  member straight into its slot.
- Names follow the source stems: `textures/e1u1/floor1_3.gtb` (base), `.gth` (HD tier),
  `models/.../tris.mdb`.
- Writing reuses `pakzip.cpp`'s writer, factored into a shared header.
- **Entries are laid out in load order, to cut seeks** (USB pays ~5 ms a command; HDD and DVD
  pay for seeks):
  - per map, in registration order: the `.wdb`, then its walls' base tiers in BSP texinfo order;
  - then each model the map's entity lump names, followed directly by its skins' base tiers;
  - shared assets (view weapons, common items, HUD-adjacent models) go in a common block placed
    before the maps;
  - each asset is placed once, at its first use in the order maps are played; later maps just
    seek back to it;
  - the HD tiers (streamed, read one at a time, in an order the camera decides) go in a separate
    region after the map blocks, grouped by map.
- The order comes from a manifest q2bake builds by walking `maps/*.bsp` entities and texinfo, in
  the game's unit order (`maps.lst` / the episode order). This is a heuristic, kept "within
  reason".
- `ps2_io_log` reads of a base1 load show the result: seek count and gaps, before and after.
- Also write a `.report.json` with per-format counts, bytes and error stats.

**Tests.**

- Host tests that hold the cook's reader to the runtime validator (after D3's
  `texture_format_tests.cpp`), plus seeded mutants.
- `ps2_hd_assets 1` with no pk1 falls back to classic.

### Phase 3: Runtime baked textures, base tier only (no streaming)

**Detection and lookup.**

- Latched cvar `ps2_hd_assets`, plus the presence of the pack. A change releases the world the
  way `ps2_mipmaps` does (`PS2_BeginRegistration`, `ref.cpp:687`).
- `TextureCache::LoadFromFile` looks for the sibling `.gtb` first and falls back to the classic
  decode, so engine C is untouched.
- `LoadBrushModel` looks for the map's `.wdb` the same way. It reads the hunk image into the
  arena and fixes up its pointers, the same layout Phase 1 step 2 builds from a `.bsp`. A baked
  world is gated on its screenshot matching the classic load's, before any HD texture.

**The `Texture` record.**

- Add a `Baked` format: the pointer to the GSTX image, the relocated TEX0/TEX1/MIPTBP.
- `srcWidth`/`srcHeight` keep the logical size from the header; `width`/`height` take the image's.
- Ports of D3's validator and `RelocateTex0` go into `src/ps2/renderer/texture_format.*`.
- **Validation is debug-only.** `PS2_QUAKE_DEBUG` builds run the full check: header FNV, register
  fields, footprint bounds, canonical tags, payload FNV. Release builds check only the header:
  magic, version, converter version, sizes in range. The same split applies to `.mdb` and `.wdb`.
  The host tests hold q2bake's output to the full validator, so the trust rests on the bake.

**CLUT policy.**

- A baked bind loads its CLUT with **CLD=2** (load, CBP0=CBP), so the classic CLD=4 compare stays
  correct when the two are mixed. D3's CLD=1 doesn't update CBP0 and would leave a classic
  texture with a stale buffer.
- Check CLD=2 on a console; PCSX2 doesn't charge CLUT loads.
- Sort draws by texture as now.

**Sky.** `sky.cpp`'s face loader (`env/%s%s.pcx`, line 446) asks for the sibling `.gtb` first
in HD mode and falls back to the PCX set; a sky never mixes the two.

- The half-texel inset (`sky.cpp:369`) reads `face.width`, which is the baked size, so it
  stays right.
- Sky faces sample unlit, with no intensity, the same usage as today.
- Gate: screenshots of base1's and space's skies against the PCX faces, with the seams
  checked.

**Gamma and intensity.**

- Keep each baked texture's pristine palette (1 KB for T8, 64 B for T4).
- `gamma::ApplyPendingChange` rewrites the CSM1-swizzled CLUT words inside each resident image
  (the intensity variant for Wall/Skin usage), between frames, and invalidates their VRAM copies.

**Gate.**

- Bake **the classic assets themselves** (WAL/PCX → base tier) and A/B against the classic path:
  - screenshots match up to the palette change;
  - MapCycle Tex is ≤ classic (PSMT4 wins);
  - console fps holds with the per-bind CLUT loads.
- Then the HD pack's base tier: better downsamples at the same memory.

### Phase 4: HD top-mip streaming

**Cache.**

- An elastic EE cache (tag `TexHd`). Its budget is what's free after registration minus a
  contiguous headroom (D3's `LargeHeadroom` idea, 256 KB), capped by `ps2_hd_cache_kb`.
- It is **emptied before every level load**, so it never adds to the transition peak, which is
  the worst moment.

**Desire.**

- During the world walk (`view.cpp`), keep the minimum view depth per texture. Entities do the
  same per skin.
- Desired level = the GS LOD from that depth (`K = -log2(f)`, gs-renderer.md "LOD") plus
  `ps2_mip_bias`.
- A texture whose desired level is finer than its base tier's level 0 becomes a candidate.

**Loading.**

- Candidates are ranked by (how much finer) × screen presence, then requested through the `aio`
  loader.
- A stored member means a direct ranged read into the 64-byte-aligned cache slot, with no
  inflate and no staging copy.
- A request that can't fit evicts the least recently wanted HD entries.

**Promotion and demotion.**

- A finished load switches the texture's bind to the HD image, which uploads inline over PATH2.
- The upload is budgeted per frame by `ps2_hd_upload_kb` (start about 192 KB/frame; that is
  about 1.5 ms at the 125 MB/s D3 measured).
- VRAM pressure demotes HD binds back to the base tier before it evicts base textures.
- Pop-in is visible by design. Base tiers are always drawable, so there is never a hole.

**Debug.**

- Cvars `ps2_hd_debug` (tint by tier) and `ps2_hd_freeze`.
- Frame log columns `hdCacheKB`, `hdWanted`, `hdLoads`, `hdUpKB`, `hdDemote`, plus the
  `summarize_flog.py` columns.

**Gate.**

- Console NTSC/PAL captures from HDD and USB stay at 60/50 fps.
- MapCycle worst moment ≤ baseline, with the cache empty at loads.
- The loader self-test (`ps2_testaio`) passes, and `ps2_aio_throttle_kbps` covers the USB rate.

### Phase 5: Baked models

**Format `.mdb`.**

- Indexed batches after D3WD: unique vertices ≤ the VU limit, with a u16 index stream.
- Per keyframe, each batch's positions are stored contiguously (V4-8 xyz + normal index), so
  frame A and frame B are two REF unpacks. This removes `md2.cpp`'s per-vertex EE gather
  (`LerpVertexBytes`). The ST/attributes are one REF.

**Shade.**

- The per-entity `dots` row is currently written per vertex on the EE. Move it to VU1: either a
  normal-index table, or baked byte normals and a dot product.
- Choose by VU memory: the layout is full, so this is a variant of `textured_triangles.vusl`,
  or a new program with its own `.vusl.h` checks (vu-microprograms.md).
- Ship it only after a VU1 dump check and a console look.

**Loading.**

- `mod::Find`/`PumpLoads` prefer a sibling `.mdb`.
- HD skins go through Phase 3/4 (base tier resident, HD streamed).

**Memory.**

- HD view weapons are 2-4× larger. Measure the view-weapon preload (29.76 → 30.29 MB when added)
  under HD, and make it preload only the current weapon if needed.
- Recheck the 768 KB synchronous-load threshold (`model.cpp:97`) against v_machn.

**Gate.** MapCycle with the HD pack; a console capture of the weapon-heavy demos.

### Phase 6: Tuning and docs

- Tune the caps (256² vs 512²), the PSMT4 threshold, the upload and cache budgets and the LOD
  bias from console captures.
- README:
  - Rendering;
  - Host tools: q2bake usage ("bake your own pack"; releases ship the tool, never the pack);
  - a correction: VRAM heap ~1.27 MB is stale, it is 2408 KB.
- New cvars in `CVARS.md`.
- Durable findings in `gs-renderer.md`, `memory-budget.md` and `performance.md`.
- Optionally a `bake-hd` CMake target that runs q2bake when the user points `Q2_HD_PACK_DIR` at
  the zips.

## Critical files

- **Submission:** `src/ps2/renderer/cmd_buffer.{h,cpp}`, `render_system.{h,cpp}`, `view.cpp`,
  `md2.cpp`, `sky.cpp`, `gs.cpp` (UploadTexture, MakeTex0), `vram.{h,cpp}` (pins), and
  `model_load.cpp` (arena sizes, world vertex layout).
- **Sky:** `sky.cpp` (face loading, `ps2_skymip`).
- **Textures:** `texture.{h,cpp}` (LoadFromFile, Texture record, StScaleFor), `gamma.cpp`,
  `scrap_atlas.cpp` (stays classic and Palette8-only), new `texture_format.*` and
  `hd_stream.{h,cpp}`, `fs/async_io.*` (ranged reads of stored pkz members).
- **Models:** `model.{h,cpp}`, `model_load.cpp` (MD2 loaders), `vu1.h`, `vu1progs/*.vusl`.
- **World:** `model_load.cpp` (`ReserveWorldArena`, a `.wdb` loader beside `LoadBrushModel`),
  `src/tools/host/bspinfo.cpp` (sizing for both formats).
- **Tools:** `src/tools/host/CMakeLists.txt`, new `src/tools/host/q2bake/`, `pakzip.cpp` (shared
  writer), new `src/ps2/renderer/baked_formats.h`.
- **Build and docs:** `CMakeLists.txt` (`PS2_CXX_SRC`; `SIZE_OPT_CXX_SRC` for load-time code;
  then the `compiledb` target), `README.md`, `CVARS.md`, `.claude/rules/*`.

## Verification (every phase)

- `cmake --workflow --preset debug` with its exit status checked, then `profile_lto` for
  captures. CI builds all ten presets and the host tools on all three compilers.
- Host harnesses (host-harnesses.md): q2bake round-trips, cook/validator agreement, the pkz
  stored-member alignment, seeded mutants. Emulate the EE FPU in any math harness.
- PCSX2:
  - scripted screenshot sessions (testing-recipes.md) comparing classic, baked-classic and HD,
    with `ps2_hd_debug` tints;
  - `ps2_testmaps 1` for memory and transitions;
  - `ps2_testaio 1`;
  - `ps2_testsaves 1` (nothing should change it).
- Console, which PCSX2 can't stand in for (GS cost, CLUT loads, the EE cache, uploads):
  - NTSC and PAL frame-log captures against the Phase 0 baselines, from HDD and USB;
  - the frame log's GPU split (`gpu_split.py`) to see where the inline uploads and CLUT loads
    land.

## Risks to watch

- **VRAM thrash.** 2.4 MB, shared with lightmaps, against HD tiers.
  - Mitigation: the 256² cap, demotion before eviction, the per-frame upload budget.
- **USB throughput** (~900 KB/s, ~5 ms per command) makes pop-in slow.
  - Mitigation: rank requests well and batch small ones. HDD and DVD are fine.
- **CLUT load cost** per bind on hardware.
  - Mitigation: texture-sorted draws; PSMT4's 16-entry CLUT is cheap.
- **REF'd data mutated while in flight** (dynamic surfaces, the gamma CLUT rewrite, cache
  eviction of an image a chain still REFs).
  - Mitigation: rewrite and evict only behind the frames-in-flight fence.
