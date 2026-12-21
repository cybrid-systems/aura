# Issue #6159: configure the build-time AURA_BUILD_GIT_SHA header generator.
#
# Call once from the top-level project. Exposes AURA_BUILD_INFO_DIR /
# AURA_BUILD_INFO_HEADER and an always-run `aura_build_info` target whose
# script only rewrites the header when the resolved sha changes.

function(aura_setup_build_info)
    # An explicit -DAURA_BUILD_GIT_SHA applies to this configure only: read
    # it, clear the cache entry, and bake the value into the generator
    # command. A later plain reconfigure then tracks HEAD again instead of
    # reusing a stale cached sha.
    set(_explicit "")
    if(DEFINED AURA_BUILD_GIT_SHA AND NOT AURA_BUILD_GIT_SHA STREQUAL "")
        set(_explicit "${AURA_BUILD_GIT_SHA}")
        unset(AURA_BUILD_GIT_SHA CACHE)
    endif()

    set(_dir "${CMAKE_BINARY_DIR}/generated")
    set(_header "${_dir}/aura_build_info.h")
    add_custom_target(aura_build_info
        COMMAND ${CMAKE_COMMAND}
            "-DAURA_SOURCE_DIR=${CMAKE_SOURCE_DIR}"
            "-DAURA_OUTPUT_FILE=${_header}"
            "-DAURA_BUILD_GIT_SHA_EXPLICIT=${_explicit}"
            -P "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/AuraBuildInfo.cmake"
        BYPRODUCTS "${_header}"
        COMMENT "Resolving git sha for aura_build_info.h"
        VERBATIM)

    set(AURA_BUILD_INFO_DIR "${_dir}" PARENT_SCOPE)
    set(AURA_BUILD_INFO_HEADER "${_header}" PARENT_SCOPE)
endfunction()
