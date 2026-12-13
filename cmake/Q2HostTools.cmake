# ================================================================================================
# The host command line tools, built beside the game: the C++ ones from src/tools/host (their own
# CMake project, built with the HOST compiler, not the EE toolchain) and symbolize, a Python
# script copied into place. Everything lands in build/tools/, under the same extensionless names,
# so every tool there is invoked the same way.
#
# The tools don't depend on any EE flag, so every build tree shares one build of them:
# build/tools/host/ is the tools' CMake build tree, configured on the first build of any config.
# Their build then runs on every build of the game; it tracks their sources and headers itself
# (musenc shares spu_adpcm.h with the game, pakzip shares pkz_format.h, both see the miniz
# submodule) and does nothing when none of them changed.
#
# Q2_HOST_CC/Q2_HOST_CXX only take effect when build/tools/host/ is configured, so remove that
# directory after changing them.
# ================================================================================================

include_guard(GLOBAL)

include(ExternalProject)

set(Q2_TOOLS_DIR "${CMAKE_SOURCE_DIR}/build/tools")
set(Q2_HOST_CC  "cc"  CACHE STRING "C compiler for the host tools")
set(Q2_HOST_CXX "c++" CACHE STRING "C++ compiler for the host tools")

# No toolchain file is passed on, so the tools build for the machine running the build. No
# BUILD_BYPRODUCTS either: the clean target of one tree would delete what every tree shares.
# The targets that run a tool (music, pkz) depend on q2_host_tools itself.
ExternalProject_Add(q2_host_tools
    SOURCE_DIR "${CMAKE_SOURCE_DIR}/src/tools/host"
    BINARY_DIR "${Q2_TOOLS_DIR}/host"
    CMAKE_ARGS
        -DCMAKE_BUILD_TYPE=Release
        -DCMAKE_C_COMPILER=${Q2_HOST_CC}
        -DCMAKE_CXX_COMPILER=${Q2_HOST_CXX}
        -DCMAKE_RUNTIME_OUTPUT_DIRECTORY=${Q2_TOOLS_DIR}
        -DCMAKE_TARGET_MESSAGES=OFF
    BUILD_ALWAYS ON
    INSTALL_COMMAND ""
    USES_TERMINAL_CONFIGURE ON
    USES_TERMINAL_BUILD ON)

set(_symbolize_src "${CMAKE_SOURCE_DIR}/src/tools/scripts/symbolize.py")
set(_symbolize_out "${Q2_TOOLS_DIR}/symbolize")
add_custom_command(
    OUTPUT "${_symbolize_out}"
    COMMAND "${CMAKE_COMMAND}" -E copy "${_symbolize_src}" "${_symbolize_out}"
    COMMAND chmod +x "${_symbolize_out}"
    DEPENDS "${_symbolize_src}"
    COMMENT "symbolize -> build/tools/symbolize"
    VERBATIM)

add_custom_target(tools ALL DEPENDS q2_host_tools "${_symbolize_out}")
