# ================================================================================================
#  Quake II PS2: the build.
#
#  Produces build/<preset>/quake2.elf for the PS2 EE with the ps2dev toolchain
#  (mips64r5900el-ps2-elf-*), and the host tools in build/tools/. Every build goes through a
#  preset (CMakePresets.json), which names the build directory, the config and the toolchain:
#
#    cmake --workflow --preset debug          configure + build -> build/debug/quake2.elf
#    cmake --workflow --preset release        the same, optimized -> build/release/quake2.elf
#    cmake --build build/debug --target run   build, then launch it in PCSX2 (VSCode: F5)
#    cmake --workflow --preset iso_release-image   a disc build and its image, quake2.iso
#
#  The configs: debug, release, profile, profile_lto, release_lto, and the disc builds
#  iso_debug, iso_release, iso_release_lto, iso_profile and iso_profile_lto. README.md,
#  "Building", has what each is for and every target (run, iso, music, pkz, compiledb).
#
#  CMake tracks header dependencies and its own flags, so editing a header or changing a cache
#  variable rebuilds just what it affects; no clean is needed after either.
# ================================================================================================

cmake_minimum_required(VERSION 3.25)

if(NOT CMAKE_TOOLCHAIN_FILE)
    message(FATAL_ERROR "Configure through a preset (cmake --preset debug), or pass "
                        "-DCMAKE_TOOLCHAIN_FILE=cmake/toolchains/ps2-ee.cmake")
endif()

project(quake2_ps2 LANGUAGES C CXX)

list(APPEND CMAKE_MODULE_PATH "${CMAKE_SOURCE_DIR}/cmake")
include(Q2Config)
include(Q2Vu)
include(Q2Irx)
include(Q2HostTools)

find_package(Python3 REQUIRED COMPONENTS Interpreter)

# ------------------------------------------------------------------------------------------------
#  Source files
# ------------------------------------------------------------------------------------------------

# The PS2 backend, modern C++.
set(PS2_CXX_SRC
    ps2/system/main.cpp
    ps2/system/sys.cpp
    ps2/system/iop_boot.cpp
    ps2/system/video_mode.cpp
    ps2/system/heap.cpp
    ps2/system/appender.cpp
    ps2/system/background_writer.cpp
    ps2/system/file_target.cpp
    ps2/math/vec_mat.cpp
    ps2/net/net.cpp
    ps2/input/input.cpp
    ps2/input/keyboard.cpp
    ps2/input/pad.cpp
    ps2/input/rumble.cpp
    ps2/audio/snd.cpp
    ps2/audio/audsrv_device.cpp
    ps2/audio/mix_ring.cpp
    ps2/audio/submit_thread.cpp
    ps2/audio/music_stream.cpp
    ps2/audio/sound_load.cpp
    ps2/audio/cd_audio.cpp
    ps2/save/save_api.cpp
    ps2/save/working_set.cpp
    ps2/save/slot_archive.cpp
    ps2/save/save_device.cpp
    ps2/save/memcard.cpp
    ps2/save/drive.cpp
    ps2/save/mc_icon.cpp
    ps2/save/save_notice.cpp
    ps2/fs/pkz_pack.cpp
    ps2/fs/async_io.cpp
    ps2/fs/readahead_stream.cpp
    ps2/fs/aio_pump.cpp
    ps2/renderer/gs.cpp
    ps2/renderer/hi_res.cpp
    ps2/renderer/gamma.cpp
    ps2/renderer/vram.cpp
    ps2/renderer/texture.cpp
    ps2/renderer/image_load.cpp
    ps2/renderer/model.cpp
    ps2/renderer/model_load.cpp
    ps2/renderer/lightmap.cpp
    ps2/renderer/scrap_atlas.cpp
    ps2/renderer/cinematic.cpp
    ps2/renderer/view.cpp
    ps2/renderer/md2.cpp
    ps2/renderer/sky.cpp
    ps2/renderer/profile.cpp
    ps2/renderer/vid.cpp
    ps2/renderer/ref.cpp
    ps2/renderer/vu1.cpp
    ps2/renderer/cmd_buffer.cpp
    ps2/renderer/render_system.cpp
    ps2/renderer/clip.cpp
    ps2/renderer/loading_screen.cpp
    ps2/renderer/splash_screen.cpp
    ps2/renderer/screenshot.cpp
    ps2/tests/draw_cube.cpp
    ps2/tests/cinematics.cpp
    ps2/tests/map_cycle.cpp
    ps2/tests/perf_run.cpp
    ps2/tests/save_test.cpp
    ps2/tests/test_quit.cpp
    ps2/tests/aio_test.cpp
    ps2/debug/scr_print.cpp
    ps2/debug/stack_trace.cpp
    ps2/debug/pipeline_dump.cpp
    ps2/debug/exception_handler.cpp
    ps2/debug/profile.cpp
    ps2/debug/frame_log.cpp
    ps2/debug/log_file.cpp
    ps2/debug/load_trace.cpp
    ps2/debug/io_log.cpp
    ps2/debug/debug_menu.cpp
    ps2/builtin/palette.cpp
    ps2/builtin/conchars.cpp
    ps2/builtin/conback.cpp
    ps2/builtin/backtile.cpp
    ps2/builtin/m_main_logo.cpp)

# The disc builds' game data device: a read-only ISO9660 file system over the CD/DVD drive.
if(Q2_ISO)
    list(APPEND PS2_CXX_SRC ps2/fs/cdvd_device.cpp)
endif()

# Doug Lea's allocator: vendored third-party C, left as C on purpose (see the note at the top of
# dlmalloc.c). Everything else of ours is C++.
set(PS2_C_SRC ps2/system/dlmalloc/dlmalloc.c)

# Stock Quake II engine, game and server: untouched C, statically linked. Sound output and the
# CD audio module are implemented in the backend, see ps2/audio/: the CD tracks are streamed
# from baseq2/music/trackNN.adp files instead (cd_audio.cpp).
set(ENGINE_C_SRC
    client/cl_cin.c    client/cl_ents.c   client/cl_fx.c     client/cl_input.c
    client/cl_inv.c    client/cl_main.c   client/cl_newfx.c  client/cl_parse.c
    client/cl_pred.c   client/cl_scrn.c   client/cl_tent.c   client/cl_view.c
    client/console.c   client/keys.c      client/menu.c      client/qmenu.c
    client/snd_dma.c   client/snd_mem.c   client/snd_mix.c
    common/cmd.c       common/cmodel.c    common/common.c    common/crc.c
    common/cvar.c      common/filesys.c   common/md4.c       common/net_chan.c
    common/pmove.c
    game/g_ai.c        game/g_chase.c     game/g_cmds.c      game/g_combat.c
    game/g_func.c      game/g_items.c     game/g_main.c      game/g_misc.c
    game/g_monster.c   game/g_phys.c      game/g_save.c      game/g_spawn.c
    game/g_svcmds.c    game/g_target.c    game/g_trigger.c   game/g_turret.c
    game/g_utils.c     game/g_weapon.c    game/q_shared.c    game/p_weapon.c
    game/m_actor.c     game/m_berserk.c   game/m_boss2.c     game/m_boss3.c
    game/m_boss31.c    game/m_boss32.c    game/m_brain.c     game/m_chick.c
    game/m_flash.c     game/m_flipper.c   game/m_float.c     game/m_flyer.c
    game/m_gladiator.c game/m_gunner.c    game/m_hover.c     game/m_infantry.c
    game/m_insane.c    game/m_medic.c     game/m_move.c      game/m_mutant.c
    game/m_parasite.c  game/m_soldier.c   game/m_supertank.c game/m_tank.c
    game/p_client.c    game/p_hud.c       game/p_trail.c     game/p_view.c
    server/sv_ccmds.c  server/sv_ents.c   server/sv_game.c   server/sv_init.c
    server/sv_main.c   server/sv_send.c   server/sv_user.c   server/sv_world.c)

# Backend sources that run at load time or not at all in a normal frame: asset parsing, IOP
# module boot, device setup, the debug screen printer. None of them are on the per-frame path,
# so they are built for size instead of speed, worth ~9 KB of .text, which is RAM the levels
# get to use instead. The hot renderer (view/md2/sky/gs/vu1/vram/lightmap/ref), the math
# backend and the whole stock engine keep the config's optimization. Under LTO, GCC keeps -Os
# on these files' functions through the link.
set(SIZE_OPT_CXX_SRC
    ps2/renderer/model_load.cpp
    ps2/renderer/image_load.cpp
    ps2/renderer/texture.cpp
    ps2/renderer/model.cpp
    ps2/renderer/scrap_atlas.cpp
    ps2/system/iop_boot.cpp
    ps2/system/video_mode.cpp
    ps2/system/background_writer.cpp
    ps2/system/file_target.cpp
    ps2/audio/audsrv_device.cpp
    ps2/input/keyboard.cpp
    ps2/input/pad.cpp
    ps2/input/rumble.cpp
    ps2/renderer/vid.cpp
    ps2/renderer/loading_screen.cpp
    ps2/renderer/splash_screen.cpp
    ps2/renderer/screenshot.cpp
    ps2/save/save_api.cpp
    ps2/save/slot_archive.cpp
    ps2/save/save_device.cpp
    ps2/save/memcard.cpp
    ps2/save/drive.cpp
    ps2/save/mc_icon.cpp
    ps2/save/save_notice.cpp
    ps2/fs/pkz_pack.cpp
    ps2/tests/draw_cube.cpp
    ps2/tests/cinematics.cpp
    ps2/tests/map_cycle.cpp
    ps2/tests/perf_run.cpp
    ps2/tests/save_test.cpp
    ps2/tests/test_quit.cpp
    ps2/tests/aio_test.cpp
    ps2/debug/scr_print.cpp
    ps2/debug/stack_trace.cpp
    ps2/debug/pipeline_dump.cpp
    ps2/debug/exception_handler.cpp
    ps2/debug/profile.cpp
    ps2/debug/log_file.cpp
    ps2/debug/load_trace.cpp
    ps2/debug/io_log.cpp
    ps2/debug/debug_menu.cpp)

list(TRANSFORM PS2_CXX_SRC      PREPEND "${Q2_SRC_DIR}/")
list(TRANSFORM PS2_C_SRC        PREPEND "${Q2_SRC_DIR}/")
list(TRANSFORM ENGINE_C_SRC     PREPEND "${Q2_SRC_DIR}/")
list(TRANSFORM SIZE_OPT_CXX_SRC PREPEND "${Q2_SRC_DIR}/")

# The last -O on the command line is the one GCC applies, and a source's own options come after
# its target's, so this -Os wins over the config's -O2/-O3.
set_source_files_properties(${SIZE_OPT_CXX_SRC} PROPERTIES COMPILE_OPTIONS -Os)

# ------------------------------------------------------------------------------------------------
#  VU microprograms (cmake/Q2Vu.cmake)
# ------------------------------------------------------------------------------------------------

set(VUSL_DIR "${Q2_SRC_DIR}/ps2/renderer/vu1progs")
# The shared include files (frame.vush). The programs include them by bare name, which the
# preprocessor finds next to the including file; they are listed so a change rebuilds them.
file(GLOB VUSL_INCS CONFIGURE_DEPENDS "${VUSL_DIR}/*.vush")

q2_add_vu_programs(q2_vu
    SOURCES "${VUSL_DIR}/textured_triangles.vusl" "${VUSL_DIR}/particles.vusl"
    DEPENDS ${VUSL_INCS})

# ------------------------------------------------------------------------------------------------
#  IOP modules (cmake/Q2Irx.cmake)
# ------------------------------------------------------------------------------------------------

# HDD/PFS and BDM USB storage, booted by ps2/system/iop_boot.cpp when the game data isn't on
# host:; the USB keyboard driver, started on demand by ps2/input/keyboard.cpp; and the sound
# driver pair (libsd under audsrv), started by ps2/audio/audsrv_device.cpp. A disc build reads
# its data through the IOP's own CD drivers (the boot ROM's, or OPL's) and has no keyboard, so it
# carries only the sound driver pair.
if(Q2_ISO)
    set(IRX_MODULES libsd audsrv)
else()
    set(IRX_MODULES
        iomanX fileXio
        ps2dev9 ps2atad ps2hdd ps2fs
        bdm bdmfs_fatfs usbd usbmass_bd
        ps2kbd libsd audsrv)
endif()
q2_embed_irx(IRX_SOURCES MODULES ${IRX_MODULES})

# ------------------------------------------------------------------------------------------------
#  Object groups
# ------------------------------------------------------------------------------------------------
#
# The objects come in groups because each group has its own command line (the Makefile's rules),
# and the ELF links them in the Makefile's order: dlmalloc and the engine C, the backend C++,
# the VU programs, the IRX blobs, miniz, then the save tables. That keeps the image's layout,
# and Debug and Release byte-identical to the Makefile's.

# id's engine, game and server, and dlmalloc.
add_library(q2_c OBJECT ${PS2_C_SRC} ${ENGINE_C_SRC})
target_compile_options(q2_c PRIVATE ${Q2_C_FLAGS} ${Q2_INCS})

# The backend. vu1.h includes the VU programs' generated headers, so none of it can build before
# them; after the first build, the depfiles name the headers each object really includes.
add_library(q2_cxx OBJECT ${PS2_CXX_SRC})
target_compile_options(q2_cxx PRIVATE ${Q2_CXX_FLAGS} ${Q2_INCS})
add_dependencies(q2_cxx q2_vu)

# The bin2c'd IOP modules, as engine C.
add_library(q2_irx OBJECT ${IRX_SOURCES})
target_compile_options(q2_irx PRIVATE ${Q2_C_FLAGS} ${Q2_INCS})

# miniz (https://github.com/richgel999/miniz), the deflate codec the save games are compressed
# with (ps2/save/working_set.cpp). A git submodule; only the raw deflate/inflate and CRC-32
# sources are built, straight from it. Its headers include a miniz_export.h that miniz's own
# CMake would generate: the one in ps2/save/miniz_cfg/ stands in for it and carries the build
# configuration, so the library and every file including miniz.h agree on it (struct sizes
# depend on TDEFL_LESS_MEMORY). Always -O3, in the debug config too: deflating a level's state
# is a few hundred KB of work on a slow CPU, done while the player waits. It is C99 (the
# engine's C is built as C89), and its warnings are not ours to fix.
if(NOT EXISTS "${Q2_MINIZ_DIR}/miniz.c")
    message(FATAL_ERROR "${Q2_MINIZ_DIR} is empty - run 'git submodule update --init'")
endif()
add_library(q2_miniz OBJECT
    "${Q2_MINIZ_DIR}/miniz.c" "${Q2_MINIZ_DIR}/miniz_tdef.c" "${Q2_MINIZ_DIR}/miniz_tinfl.c")
target_compile_options(q2_miniz PRIVATE
    ${Q2_C_FLAGS} -std=gnu11 -O3 -w "-I${Q2_MINIZ_DIR}" "-I${Q2_MINIZ_CFG_DIR}")

# The name tables the game saves function and mmove_t pointers through (game/g_save.c),
# generated from the compiled game objects: see the script for the details. They list every
# function and mmove_t the game defines, so they are made again whenever a game object changes.
# They include no game headers, so they build with the engine's C flags and no include path.
#
# Under LTO they are compiled without it: they declare every symbol with a placeholder type
# (only the addresses are used), which LTO would check against the real declarations, 933
# -Wlto-type-mismatch warnings. As an ordinary object they refer to the game's symbols by name
# only, which also keeps every listed function global, as the tables need.
set(SAVE_TABLES_GEN "${Q2_SRC_DIR}/tools/scripts/gen_save_tables.py")
set(SAVE_TABLES_C   "${CMAKE_BINARY_DIR}/gen/g_save_tables.c")
set(GAME_OBJECTS    "$<FILTER:$<TARGET_OBJECTS:q2_c>,INCLUDE,/src/game/>")
add_custom_command(
    OUTPUT "${SAVE_TABLES_C}"
    COMMAND "${CMAKE_COMMAND}" -E make_directory "${CMAKE_BINARY_DIR}/gen"
    COMMAND "${Python3_EXECUTABLE}" "${SAVE_TABLES_GEN}" --nm "${CMAKE_NM}"
            --src "${Q2_SRC_DIR}/game" -o "${SAVE_TABLES_C}" "${GAME_OBJECTS}"
    DEPENDS "${GAME_OBJECTS}" "${SAVE_TABLES_GEN}" q2_c
    COMMENT "gen_save_tables -> gen/g_save_tables.c"
    COMMAND_EXPAND_LISTS VERBATIM)
add_library(q2_gen OBJECT "${SAVE_TABLES_C}")
target_compile_options(q2_gen PRIVATE ${Q2_C_FLAGS})
if(Q2_LTO)
    target_compile_options(q2_gen PRIVATE -fno-lto)
endif()

# ------------------------------------------------------------------------------------------------
#  The ELF
# ------------------------------------------------------------------------------------------------

# The link (CMAKE_CXX_LINK_EXECUTABLE, set in cmake/Q2Config.cmake) makes quake2_unstripped.elf,
# with full symbols; quake2.elf, the binary that runs, is stripped out of it below.
add_executable(quake2
    $<TARGET_OBJECTS:q2_c>
    $<TARGET_OBJECTS:q2_cxx>
    ${Q2_VU_OBJECTS}
    $<TARGET_OBJECTS:q2_irx>
    $<TARGET_OBJECTS:q2_miniz>
    $<TARGET_OBJECTS:q2_gen>)
set_target_properties(quake2 PROPERTIES
    OUTPUT_NAME quake2_unstripped
    SUFFIX ".elf"
    LINKER_LANGUAGE CXX
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}"
    LINK_DEPENDS "${Q2_LINKFILE}")
target_link_libraries(quake2 PRIVATE ${Q2_LIBS})
add_dependencies(quake2 q2_vu)

set(GAME_ELF       "${CMAKE_BINARY_DIR}/quake2.elf")
set(UNSTRIPPED_ELF "${CMAKE_BINARY_DIR}/quake2_unstripped.elf")

# Stripped in every config, since the debug build is what gets iterated on and DWARF dominates
# its size (7.7 MB -> 1.7 MB). It costs nothing at runtime: the PS2 loader only reads program
# headers, which strip leaves alone. The symbols are not lost, they stay in
# quake2_unstripped.elf beside it (feed that one to addr2line to resolve a crash address).
# Q2_STRIP_ELF=OFF ships the unstripped ELF as quake2.elf instead.
if(Q2_STRIP_ELF)
    add_custom_command(TARGET quake2 POST_BUILD
        COMMAND "${CMAKE_STRIP}" --strip-all -o "${GAME_ELF}" "${UNSTRIPPED_ELF}"
        BYPRODUCTS "${GAME_ELF}"
        VERBATIM)
else()
    add_custom_command(TARGET quake2 POST_BUILD
        COMMAND "${CMAKE_COMMAND}" -E copy "${UNSTRIPPED_ELF}" "${GAME_ELF}"
        BYPRODUCTS "${GAME_ELF}"
        VERBATIM)
endif()

# ------------------------------------------------------------------------------------------------
#  Running it, and the disc image
# ------------------------------------------------------------------------------------------------

set(PCSX2 "/Applications/PCSX2.app/Contents/MacOS/PCSX2" CACHE FILEPATH "PCSX2 executable, for the run target")

# PCSX2 exposes the ELF's directory as host:, so the game data must be reachable as
# build/<preset>/baseq2. A symlink back to the repo's baseq2/ does it. A disc build boots its
# image as a disc; PCSX2 then serves host: from the image's directory, where a disc build writes
# quake2.log, and the link takes its frame and I/O logs and screenshots to the repo's baseq2/,
# as on the other builds.
file(CREATE_LINK "${CMAKE_SOURCE_DIR}/baseq2" "${CMAKE_BINARY_DIR}/baseq2" SYMBOLIC)

if(Q2_ISO)
    # The disc image, from your own game data: make_iso.py picks what goes on it (the pkz over
    # its pak, the music's .adp tracks, no saves or logs) and copies it, ~0.5 s for 290 MB. It
    # runs whenever the target is built, since CMake can't see a change in Q2_ISO_DATA. Not part
    # of the default build (CI and the release script have no game data): the <preset>-image
    # presets build it, and so does run.
    set(Q2_ISO_DATA "${CMAKE_SOURCE_DIR}/baseq2" CACHE PATH "Game data directory the disc image is made from")
    set(Q2_ISO_FLAGS "" CACHE STRING "More make_iso.py arguments, e.g. --uncompressed-paks")
    set(ISO_IMAGE "${CMAKE_BINARY_DIR}/quake2.iso")
    add_custom_target(iso
        COMMAND "${Python3_EXECUTABLE}" "${Q2_SRC_DIR}/tools/scripts/make_iso.py" --force
                --elf "${GAME_ELF}" --data "${Q2_ISO_DATA}" -o "${ISO_IMAGE}" ${Q2_ISO_FLAGS}
        DEPENDS quake2
        COMMENT "make_iso -> quake2.iso"
        VERBATIM USES_TERMINAL)

    add_custom_target(run
        COMMAND "${PCSX2}" -batch -- "${ISO_IMAGE}"
        DEPENDS iso
        VERBATIM USES_TERMINAL)
else()
    add_custom_target(run
        COMMAND "${PCSX2}" -batch -elf "${GAME_ELF}"
        DEPENDS quake2 tools
        VERBATIM USES_TERMINAL)
endif()

# ------------------------------------------------------------------------------------------------
#  Game data conversion, with the host tools
# ------------------------------------------------------------------------------------------------

# The soundtrack for the CD audio module (ps2/audio/cd_audio.cpp): every trackNN.wav in
# Q2_MUSIC_DIR, any case, is encoded to a lowercase trackNN.adp beside it, skipping the ones
# already newer than both their .wav and the encoder.
set(Q2_MUSIC_DIR "${CMAKE_SOURCE_DIR}/baseq2/music" CACHE PATH "Where the music target finds trackNN.wav")
add_custom_target(music
    COMMAND "${CMAKE_COMMAND}" "-DMUSENC=${Q2_TOOLS_DIR}/musenc" "-DMUSIC_DIR=${Q2_MUSIC_DIR}"
            -P "${CMAKE_SOURCE_DIR}/cmake/scripts/music.cmake"
    DEPENDS q2_host_tools
    VERBATIM USES_TERMINAL)

# The compressed game packs (ps2/fs/pkz_format.h): every pakN.pak in Q2_PAK_DIR is converted to
# the pakN.pkz beside it, skipping the ones already newer than both their .pak and the
# converter. Demos stay stored (--store-ext .dm2), so the game streams them through its
# read-ahead ring (ps2/fs/readahead_stream.h): a deflated one is read on the main thread, a
# 64 KB refill at a time, which froze a frame for 80 ms from the HDD.
set(Q2_PAK_DIR "${CMAKE_SOURCE_DIR}/baseq2" CACHE PATH "Where the pkz target finds pakN.pak")
set(Q2_PKZ_FLAGS "--store-ext;.dm2" CACHE STRING "pakzip arguments for the pkz target")
add_custom_target(pkz
    COMMAND "${CMAKE_COMMAND}" "-DPAKZIP=${Q2_TOOLS_DIR}/pakzip" "-DPAK_DIR=${Q2_PAK_DIR}"
            "-DPKZ_FLAGS=${Q2_PKZ_FLAGS}"
            -P "${CMAKE_SOURCE_DIR}/cmake/scripts/pkz.cmake"
    DEPENDS q2_host_tools
    VERBATIM USES_TERMINAL)

# The repository's compile_commands.json, for IntelliSense/clangd: the debug build's entries,
# then the disc debug build's for the sources only it has. Configures both trees if needed.
add_custom_target(compiledb
    COMMAND "${Python3_EXECUTABLE}" "${Q2_SRC_DIR}/tools/scripts/gen_compile_commands.py"
    WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}"
    VERBATIM USES_TERMINAL)
