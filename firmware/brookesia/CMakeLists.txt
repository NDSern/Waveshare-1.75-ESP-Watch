cmake_minimum_required(VERSION 3.16)

# Reuse the board-tested Brookesia core and SquareLine demo from the ESP-IDF
# example.  The firmware keeps only its product-specific applications here so
# the large framework sources are not duplicated in the repository.
set(EXTRA_COMPONENT_DIRS
    "${CMAKE_CURRENT_LIST_DIR}/../../examples/esp-idf/03_esp-brookesia/components/brookesia_core"
    "${CMAKE_CURRENT_LIST_DIR}/../../examples/esp-idf/03_esp-brookesia/components/brookesia_app_squareline_demo"
)

# Some reusable components live outside this project's CMAKE_SOURCE_DIR. Map
# the repository root as well so __FILE__, diagnostics, and debug metadata do
# not embed the build machine's checkout path in released firmware images.
get_filename_component(REPOSITORY_ROOT "${CMAKE_CURRENT_LIST_DIR}/../.." ABSOLUTE)
file(TO_CMAKE_PATH "${REPOSITORY_ROOT}" REPOSITORY_ROOT)
add_compile_options(
    "-ffile-prefix-map=${REPOSITORY_ROOT}=."
    "-fmacro-prefix-map=${REPOSITORY_ROOT}=."
)

include($ENV{IDF_PATH}/tools/cmake/project.cmake)

# Enabling BLE pushes the generated compile/link command lines past the Windows
# 32 KB CreateProcess limit. Force ninja response files for every rule.
set(CMAKE_NINJA_FORCE_RESPONSE_FILE ON)

project(esp32-s3-touch-amoled-brookesia)

# mcp-c-sdk 2.0.1 contains bounded strncpy calls that GCC 14 cannot prove are
# terminated.  Keep the compatibility exception local to that managed target;
# project sources retain the normal warnings-as-errors policy.
if(TARGET __idf_espressif__mcp-c-sdk AND CMAKE_C_COMPILER_ID STREQUAL "GNU")
    target_compile_options(__idf_espressif__mcp-c-sdk PRIVATE
        -Wno-error=stringop-truncation
    )
endif()

# espressif__esp-boost contains Boost.Proto variadic templates without a comma
# before '...', which GCC 15 (-std=gnu++26) flags with -Wdeprecated-variadic-comma-omission.
if(TARGET __idf_espressif__esp-boost AND CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
    target_compile_options(__idf_espressif__esp-boost PRIVATE
        "$<$<COMPILE_LANGUAGE:CXX>:-Wno-deprecated-variadic-comma-omission>"
    )
endif()

# esp_audio_codec 2.4.1 adds a raw "-L <libdir>" entry to its link interface.
# CMake emits that entry as two argv tokens ("-L" and the unquoted directory),
# so a checkout path containing spaces truncates the -L argument and the link
# fails with "cannot find ...".  The prebuilt archives are already linked by
# absolute path, so the redundant -L entry can be dropped.
if(TARGET __idf_espressif__esp_audio_codec)
    get_target_property(_brookesia_audio_codec_link_libs
        __idf_espressif__esp_audio_codec INTERFACE_LINK_LIBRARIES)
    if(_brookesia_audio_codec_link_libs)
        set(_brookesia_audio_codec_filtered_link_libs "")
        foreach(_brookesia_link_item IN LISTS _brookesia_audio_codec_link_libs)
            if(NOT _brookesia_link_item MATCHES "^-L")
                list(APPEND _brookesia_audio_codec_filtered_link_libs "${_brookesia_link_item}")
            endif()
        endforeach()
        set_target_properties(__idf_espressif__esp_audio_codec PROPERTIES
            INTERFACE_LINK_LIBRARIES "${_brookesia_audio_codec_filtered_link_libs}")
        unset(_brookesia_audio_codec_filtered_link_libs)
    endif()
    unset(_brookesia_audio_codec_link_libs)
endif()
