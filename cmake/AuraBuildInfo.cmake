# Issue #6159: build-time AURA_BUILD_GIT_SHA header generator.
#
# Run as a build step (`cmake -P cmake/AuraBuildInfo.cmake`) so the SHA always
# reflects the checkout being built instead of the configure-time CMakeCache.
#
# Inputs:
#   AURA_SOURCE_DIR              source tree root (for resolve_git_sha.sh)
#   AURA_OUTPUT_FILE             generated header path
#   AURA_BUILD_GIT_SHA_EXPLICIT  explicit -DAURA_BUILD_GIT_SHA value (wins)
#
# Resolution order matches scripts/tools/resolve_git_sha.sh:
#   explicit -D > $AURA_GIT_SHA > git rev-parse HEAD > unknown.
# A missing SHA fails only when the caller sets AURA_REQUIRE_GIT_SHA=1.
# The header is rewritten only when its content changes so unchanged HEADs
# do not recompile dependents.

if(NOT DEFINED AURA_SOURCE_DIR OR AURA_SOURCE_DIR STREQUAL "")
    message(FATAL_ERROR "AuraBuildInfo: AURA_SOURCE_DIR is required")
endif()
if(NOT DEFINED AURA_OUTPUT_FILE OR AURA_OUTPUT_FILE STREQUAL "")
    message(FATAL_ERROR "AuraBuildInfo: AURA_OUTPUT_FILE is required")
endif()

if(DEFINED AURA_BUILD_GIT_SHA_EXPLICIT AND NOT AURA_BUILD_GIT_SHA_EXPLICIT STREQUAL "")
    set(_aura_sha "${AURA_BUILD_GIT_SHA_EXPLICIT}")
else()
    find_program(AURA_BUILD_INFO_BASH bash)
    if(NOT AURA_BUILD_INFO_BASH)
        set(AURA_BUILD_INFO_BASH sh)
    endif()
    execute_process(
        COMMAND "${AURA_BUILD_INFO_BASH}"
                "${AURA_SOURCE_DIR}/scripts/tools/resolve_git_sha.sh"
                "${AURA_SOURCE_DIR}"
        OUTPUT_VARIABLE _aura_sha
        ERROR_VARIABLE _aura_sha_err
        RESULT_VARIABLE _aura_sha_rc
    )
    string(STRIP "${_aura_sha}" _aura_sha)
    if(NOT _aura_sha_rc EQUAL 0)
        message(FATAL_ERROR
            "AuraBuildInfo: resolve_git_sha.sh failed (${_aura_sha_rc}): ${_aura_sha_err}")
    endif()
endif()
if(_aura_sha STREQUAL "")
    set(_aura_sha "unknown")
endif()

# Escape for a C string literal.
string(REPLACE "\\" "\\\\" _aura_sha_esc "${_aura_sha}")
string(REPLACE "\"" "\\\"" _aura_sha_esc "${_aura_sha_esc}")

string(CONCAT _aura_content
    "// Generated at build time by cmake/AuraBuildInfo.cmake. Do not edit.\n"
    "#pragma once\n"
    "#define AURA_BUILD_GIT_SHA \"${_aura_sha_esc}\"\n")

set(_aura_existing "")
if(EXISTS "${AURA_OUTPUT_FILE}")
    file(READ "${AURA_OUTPUT_FILE}" _aura_existing)
endif()
if(NOT _aura_existing STREQUAL _aura_content)
    get_filename_component(_aura_dir "${AURA_OUTPUT_FILE}" DIRECTORY)
    file(MAKE_DIRECTORY "${_aura_dir}")
    set(_aura_tmp "${AURA_OUTPUT_FILE}.tmp")
    file(WRITE "${_aura_tmp}" "${_aura_content}")
    file(RENAME "${_aura_tmp}" "${AURA_OUTPUT_FILE}")
endif()
