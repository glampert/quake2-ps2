# ================================================================================================
# IOP modules embedded into the ELF, through ps2sdk's bin2c.
#
#   q2_embed_irx(<out-var> MODULES iomanX fileXio ...)
#
# Each $PS2SDK/iop/irx/<name>.irx becomes <build>/irx/<name>.c, an array <name>_irx and its size
# size_<name>_irx, compiled with the engine's C flags like any other C source. <out-var> gets the
# generated sources, in module order. ps2/system/iop_boot.cpp, ps2/input/keyboard.cpp and
# ps2/audio/audsrv_device.cpp declare and boot them.
# ================================================================================================

include_guard(GLOBAL)

find_program(Q2_BIN2C bin2c HINTS "${PS2SDK}/bin" REQUIRED NO_CMAKE_FIND_ROOT_PATH)

function(q2_embed_irx out_var)
    cmake_parse_arguments(PARSE_ARGV 1 ARG "" "" "MODULES")

    set(irx_dir "${PS2SDK}/iop/irx")
    set(out_dir "${CMAKE_BINARY_DIR}/irx")
    set(sources "")
    foreach(module IN LISTS ARG_MODULES)
        set(irx "${irx_dir}/${module}.irx")
        if(NOT EXISTS "${irx}")
            message(FATAL_ERROR "q2_embed_irx: ${irx} not found")
        endif()
        set(c_file "${out_dir}/${module}.c")
        add_custom_command(
            OUTPUT "${c_file}"
            COMMAND "${CMAKE_COMMAND}" -E make_directory "${out_dir}"
            COMMAND "${Q2_BIN2C}" "${irx}" "${c_file}" "${module}_irx"
            DEPENDS "${irx}"
            COMMENT "bin2c ${module}.irx"
            VERBATIM)
        list(APPEND sources "${c_file}")
    endforeach()
    set(${out_var} ${sources} PARENT_SCOPE)
endfunction()
