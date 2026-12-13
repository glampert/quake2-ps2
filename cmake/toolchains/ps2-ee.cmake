# ================================================================================================
# CMake toolchain for the PS2 Emotion Engine (mips64r5900el-ps2-elf, the ps2dev GCC).
#
# The presets in CMakePresets.json set this file, so a plain `cmake --preset debug` uses it.
# It replaces ps2sdk's own ps2dev.cmake, which relies on CMakeForceCompiler, a module CMake 4
# no longer has.
#
# Needs PS2DEV in the environment (PS2SDK defaults to $PS2DEV/ps2sdk), or -DPS2DEV=<path>. Both
# are cached on the first configure, so later re-configures and try_compile() runs work
# without them.
# ================================================================================================

set(CMAKE_SYSTEM_NAME Generic)
set(CMAKE_SYSTEM_PROCESSOR mips64r5900el)

if(NOT PS2DEV)
    if(DEFINED ENV{PS2DEV})
        set(PS2DEV "$ENV{PS2DEV}" CACHE PATH "ps2dev toolchain root")
    else()
        message(FATAL_ERROR "PS2DEV is not set. Export it (e.g. in ~/.zshenv) or pass -DPS2DEV=<path>.")
    endif()
endif()
if(NOT PS2SDK)
    if(DEFINED ENV{PS2SDK})
        set(PS2SDK "$ENV{PS2SDK}" CACHE PATH "ps2sdk root")
    else()
        set(PS2SDK "${PS2DEV}/ps2sdk" CACHE PATH "ps2sdk root")
    endif()
endif()

# try_compile() projects read this file again in a fresh scope: hand them the cached paths.
list(APPEND CMAKE_TRY_COMPILE_PLATFORM_VARIABLES PS2DEV PS2SDK)

set(_ee_prefix "${PS2DEV}/ee/bin/mips64r5900el-ps2-elf-")
set(CMAKE_C_COMPILER   "${_ee_prefix}gcc")
set(CMAKE_CXX_COMPILER "${_ee_prefix}g++")
# The gcc-* wrappers load the LTO plugin, so they can read -flto objects: an archive of them
# gets a symbol index, and nm lists their symbols (gen_save_tables.py runs it on the game's
# objects). On ordinary objects they do what the plain tools do.
set(CMAKE_AR     "${_ee_prefix}gcc-ar"     CACHE FILEPATH "")
set(CMAKE_RANLIB "${_ee_prefix}gcc-ranlib" CACHE FILEPATH "")
set(CMAKE_NM     "${_ee_prefix}gcc-nm"     CACHE FILEPATH "")
set(CMAKE_STRIP  "${_ee_prefix}strip"      CACHE FILEPATH "")

# The compiler checks build a static library instead of linking: a bare link needs the linkfile
# and the SDK's startup code.
set(CMAKE_TRY_COMPILE_TARGET_TYPE STATIC_LIBRARY)

set(CMAKE_FIND_ROOT_PATH "${PS2DEV}/ee" "${PS2SDK}")
set(CMAKE_FIND_ROOT_PATH_MODE_PROGRAM NEVER)
set(CMAKE_FIND_ROOT_PATH_MODE_LIBRARY ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_INCLUDE ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_PACKAGE ONLY)
