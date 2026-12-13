# ================================================================================================
# The pkz target (CMakeLists.txt): converts every pakN.pak in PAK_DIR into the pakN.pkz beside it
# with pakzip, skipping the ones already newer than both their .pak and the converter. The game
# loads a pkz instead of the pak with the same number, so the .pak needn't go onto the USB stick
# once its pkz exists.
#
#   cmake -DPAKZIP=<pakzip> -DPAK_DIR=<dir> "-DPKZ_FLAGS=<arg;arg>" -P pkz.cmake
# ================================================================================================

file(GLOB paks LIST_DIRECTORIES false "${PAK_DIR}/pak[0-9].pak")
if(NOT paks)
    message(FATAL_ERROR "No pakN.pak files in ${PAK_DIR}/")
endif()

foreach(pak IN LISTS paks)
    string(REGEX REPLACE "\\.pak$" ".pkz" pkz "${pak}")
    # IS_NEWER_THAN is also true for equal times and missing files, so "not older" reads as
    # "the .pkz is strictly newer", as make's -nt did.
    if(EXISTS "${pkz}" AND NOT "${pak}" IS_NEWER_THAN "${pkz}" AND NOT "${PAKZIP}" IS_NEWER_THAN "${pkz}")
        continue()
    endif()
    execute_process(COMMAND "${PAKZIP}" ${PKZ_FLAGS} "${pak}" "${pkz}" RESULT_VARIABLE result)
    if(NOT result EQUAL 0)
        message(FATAL_ERROR "pakzip failed on ${pak}")
    endif()
endforeach()
