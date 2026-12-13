# ================================================================================================
# The music target (CMakeLists.txt): encodes every trackNN.wav in MUSIC_DIR, any case, into a
# lowercase trackNN.adp beside it with musenc, skipping the ones already newer than both their
# .wav and the encoder. The .wav files are only the source; the game never reads them, so they
# needn't go onto the USB stick.
#
#   cmake -DMUSENC=<musenc> -DMUSIC_DIR=<dir> -P music.cmake
# ================================================================================================

file(GLOB entries LIST_DIRECTORIES false "${MUSIC_DIR}/*")
set(found FALSE)
foreach(wav IN LISTS entries)
    get_filename_component(name "${wav}" NAME)
    string(TOLOWER "${name}" lower)
    if(NOT lower MATCHES "^track.*\\.wav$")
        continue()
    endif()
    set(found TRUE)
    string(REGEX REPLACE "\\.wav$" ".adp" adp_name "${lower}")
    set(adp "${MUSIC_DIR}/${adp_name}")
    # IS_NEWER_THAN is also true for equal times and missing files, so "not older" reads as
    # "the .adp is strictly newer", as make's -nt did.
    if(EXISTS "${adp}" AND NOT "${wav}" IS_NEWER_THAN "${adp}" AND NOT "${MUSENC}" IS_NEWER_THAN "${adp}")
        continue()
    endif()
    execute_process(COMMAND "${MUSENC}" "${wav}" "${adp}" RESULT_VARIABLE result)
    if(NOT result EQUAL 0)
        message(FATAL_ERROR "musenc failed on ${wav}")
    endif()
endforeach()

if(NOT found)
    message(FATAL_ERROR "No trackNN.wav files in ${MUSIC_DIR}/")
endif()
