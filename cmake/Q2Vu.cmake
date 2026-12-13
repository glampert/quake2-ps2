# ================================================================================================
# The VU1 microprograms, written in VUSL: oxide-vusl -> dvp-as.
#
#   q2_add_vu_programs(<target-name> SOURCES a.vusl b.vusl DEPENDS shared.vush ...)
#
# Makes a custom target <target-name> that builds, per program, into <build>/vu/:
#   <name>.vsm      the listing oxide-vusl writes (kept for reading)
#   <name>.vusl.h   the program's memory layout, which ps2/renderer/vu1.h includes by bare name
#                   and checks the host's structs and constants against
#   <name>.o        the assembled program, with <name>_CodeStart/_CodeEnd link symbols (see
#                   PS2_DECLARE_VU_MICROPROGRAM in ps2/renderer/vu1.h)
# and sets Q2_VU_OBJECTS in the caller's scope to the objects, for the link.
#
# oxide-vusl (https://github.com/glampert/oxide-vcl) compiles VUSL to VCL and hands that to
# oxide-vcl in the same process, in oxide mode with every fix and optimization. It isn't part of
# ps2dev: it comes in as the src/tools/oxide-vcl submodule and is built by cargo into
# build/tools/oxide-vcl/, shared by every build tree, so every VU build runs the pinned version.
# --warnings-as-errors fails the build on any warning, the preprocessor's or the compiler's.
# PS2_QUAKE_GPU_SAMPLER (cmake/Q2Config.cmake) adds the triangle program's counters, so it is
# passed to the programs too; each build tree compiles its own, so trees that differ on it don't
# share them.
#
# In oxide mode oxide-vcl rewrites or rejects an immediate that does not fit its field (its 'imm'
# fix) rather than leaving dvp-as to truncate it. An 'operand out of range' warning from dvp-as
# on a branch longer than 1023 instructions is harmless: VU1 micro memory is exactly 2048
# instructions and the PC wraps, so the low 11 bits dvp-as keeps reach the same instruction.
# ================================================================================================

include_guard(GLOBAL)

set(Q2_OXIDE_VCL_DIR   "${CMAKE_SOURCE_DIR}/src/tools/oxide-vcl")
set(Q2_OXIDE_VCL_BUILD "${CMAKE_SOURCE_DIR}/build/tools/oxide-vcl")
set(Q2_OXIDE_VUSL_CARGO "${Q2_OXIDE_VCL_BUILD}/release/oxide-vusl${CMAKE_HOST_EXECUTABLE_SUFFIX}")
set(Q2_OXIDE_VUSL       "${CMAKE_BINARY_DIR}/tools/oxide-vusl${CMAKE_HOST_EXECUTABLE_SUFFIX}")

if(NOT EXISTS "${Q2_OXIDE_VCL_DIR}/Cargo.toml")
    message(FATAL_ERROR "${Q2_OXIDE_VCL_DIR} is empty - run 'git submodule update --init'")
endif()

find_program(Q2_CARGO cargo HINTS "$ENV{HOME}/.cargo/bin" REQUIRED NO_CMAKE_FIND_ROOT_PATH)
find_program(Q2_DVP_AS dvp-as HINTS "${PS2DEV}/dvp/bin" REQUIRED NO_CMAKE_FIND_ROOT_PATH)

# cargo runs on every build. It decides itself whether anything changed and takes well under a
# second when nothing did. --target-dir keeps its output under build/tools/ rather than in the
# submodule's work tree, where git would report it as untracked. Each tree then copies the
# binary into its own build directory, only when it differs, and the programs below depend on
# that copy: they compile again when their sources or the compiler change, and a tree's clean
# target removes its own copy, never the binary the other trees share.
add_custom_target(q2_oxide_vusl
    COMMAND "${Q2_CARGO}" build --quiet --release --locked --bin oxide-vusl
            --manifest-path "${Q2_OXIDE_VCL_DIR}/Cargo.toml"
            --target-dir "${Q2_OXIDE_VCL_BUILD}"
    COMMAND "${CMAKE_COMMAND}" -E copy_if_different "${Q2_OXIDE_VUSL_CARGO}" "${Q2_OXIDE_VUSL}"
    BYPRODUCTS "${Q2_OXIDE_VUSL}"
    COMMENT "oxide-vusl (cargo)"
    VERBATIM USES_TERMINAL)

function(q2_add_vu_programs target)
    cmake_parse_arguments(PARSE_ARGV 1 ARG "" "" "SOURCES;DEPENDS")

    set(outputs "")
    set(objects "")
    foreach(src IN LISTS ARG_SOURCES)
        get_filename_component(name "${src}" NAME_WE)
        # Run from the repository root on a relative path: oxide-vusl names its sources in the
        # header it writes, so the header reads src/ps2/... rather than this checkout's path.
        file(RELATIVE_PATH src_rel "${CMAKE_SOURCE_DIR}" "${src}")
        set(vsm    "${Q2_VU_OUT_DIR}/${name}.vsm")
        set(header "${Q2_VU_OUT_DIR}/${name}.vusl.h")
        set(object "${Q2_VU_OUT_DIR}/${name}.o")

        # oxide-vusl writes the listing and the header together, or neither when the program
        # has an error.
        add_custom_command(
            OUTPUT "${vsm}" "${header}"
            COMMAND "${CMAKE_COMMAND}" -E make_directory "${Q2_VU_OUT_DIR}"
            COMMAND "${Q2_OXIDE_VUSL}" --warnings-as-errors "-DPS2_QUAKE_GPU_SAMPLER=${Q2_GPU_SAMPLER_VALUE}"
                    "--header=${header}" "-o${vsm}" "${src_rel}"
            DEPENDS "${src}" ${ARG_DEPENDS} "${Q2_OXIDE_VUSL}" q2_oxide_vusl
            WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}"
            COMMENT "VUSL ${name}.vusl"
            VERBATIM)
        add_custom_command(
            OUTPUT "${object}"
            COMMAND "${Q2_DVP_AS}" "${vsm}" -o "${object}"
            DEPENDS "${vsm}"
            COMMENT "dvp-as ${name}.vsm"
            VERBATIM)

        list(APPEND outputs "${vsm}" "${header}" "${object}")
        list(APPEND objects "${object}")
    endforeach()

    add_custom_target(${target} DEPENDS ${outputs})
    set_source_files_properties(${objects} PROPERTIES EXTERNAL_OBJECT TRUE GENERATED TRUE)
    set(Q2_VU_OBJECTS ${objects} PARENT_SCOPE)
endfunction()
