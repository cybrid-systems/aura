# Shared compile options for Aura C++ test targets.
#
# Usage:
#   aura_test_compile_options(my_test_target)
#
# Wired into aura_add_domain_test() and the main test binaries
# (test_ir, test_concurrent, aura_test_objects, aura).

# Resolve test source (policy: tests/README.md · #1958 / #1959 / #1977 / #1957):
#   tests/issues/ removed (wave 59+): no new per-issue sources.
#   1. tests/domain/<NAME>.cpp           — domain suite at domain root
#   2. tests/domain/<theme>/<NAME>.cpp   — domain theme pilot dirs
#   3. tests/<theme>/<NAME>.cpp          — theme-organized root tests (#1977)
#   4. tests/<NAME>.cpp                  — root batches / fallback
function(aura_resolve_test_cpp NAME OUT_VAR)
    if(EXISTS "${CMAKE_SOURCE_DIR}/tests/domain/${NAME}.cpp")
        set(${OUT_VAR} "tests/domain/${NAME}.cpp" PARENT_SCOPE)
    else()
        # Also match tests/<area>/<theme>/<NAME>.cpp (e.g. tests/compiler/linear/)
        # after multi-level folds (#1977 / R3–R5).
        file(GLOB _aura_theme_hits
            "${CMAKE_SOURCE_DIR}/tests/domain/*/${NAME}.cpp"
            "${CMAKE_SOURCE_DIR}/tests/*/${NAME}.cpp"
            "${CMAKE_SOURCE_DIR}/tests/*/*/${NAME}.cpp")
        list(LENGTH _aura_theme_hits _aura_theme_n)
        if(_aura_theme_n GREATER 0)
            list(GET _aura_theme_hits 0 _aura_theme_abs)
            file(RELATIVE_PATH _aura_theme_rel "${CMAKE_SOURCE_DIR}" "${_aura_theme_abs}")
            set(${OUT_VAR} "${_aura_theme_rel}" PARENT_SCOPE)
        elseif(EXISTS "${CMAKE_SOURCE_DIR}/tests/${NAME}.cpp")
            set(${OUT_VAR} "tests/${NAME}.cpp" PARENT_SCOPE)
        else()
            message(FATAL_ERROR
                "aura_resolve_test_cpp(${NAME}): not found under "
                "tests/domain/, tests/domain/*/, tests/*/, or tests/")
        endif()
    endif()
endfunction()

 function(aura_test_compile_options TARGET)
 # Issue #3489: Soft/unit keep IRFunctionSoA::mark_block_dirty. The
 # production `aura` target also calls this helper, but sets
 # AURA_PRODUCTION_PACK which wins and deletes the symbol.
 target_compile_definitions(${TARGET} PRIVATE AURA_ALLOW_IR_SOA_SINGLE_MARK=1)
 # Issue #6140: test objects/executables get Hard lock-order audit by default.
 if(NOT "${TARGET}" STREQUAL "aura")
     target_compile_definitions(${TARGET} PRIVATE AURA_TEST_BUILD=1)
 endif()
    target_compile_options(${TARGET} PRIVATE
        -fPIC
        -Wall -Wextra -Wpedantic -Werror
        -Wno-missing-field-initializers
        -Wno-unused-variable -Wno-unused-function
        -Wno-unused-but-set-variable -Wno-unused-parameter
        -Wno-misleading-indentation -Wno-parentheses
        -Wno-sign-compare -Wno-unused-result -Wno-type-limits
        # Issue #1556: MutationBoundaryGuard legacy ctor is [[deprecated]]
        # in favor of try_acquire; ~30 residual call-sites migrate
        # incrementally. Attribute remains for IDEs / new code.
        -Wno-deprecated-declarations
    )
    # Issue #0 (CI fix 2026-06-30): libstdc++ 16's <regex> headers
    # (regex_automaton.h, regex_automaton.tcc) trigger
    # `-Werror=maybe-uninitialized` false positives inside
    # std::function's move ctor when imported via `import std` from
    # aura::parser. Suppressing here is safe — our own code is small
    # enough that maybe-uninitialized is genuinely an error we'd want to
    # catch, and the warning only fires from inside the libstdc++ regex
    # headers. GCC-only: Clang does not know this option, and passing it
    # to the Clang/BMI build only produced `unknown warning option`
    # diagnostics on every std-module scan.
    if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
        target_compile_options(${TARGET} PRIVATE
            -Wno-error=maybe-uninitialized -Wno-maybe-uninitialized)
    endif()
    if(CMAKE_CXX_COMPILER_ID MATCHES "Clang")
        # Issue #4837: the Clang build only exists to produce module BMIs +
        # a clang-tidy compile db. Do not fail it on GCC-only warning
        # classes (-Wreturn-type-c-linkage, -Wmismatched-tags, ...); this
        # call appends AFTER -Werror, so it wins over the list above.
        # Unknown warning options stay fatal (group-specific -Werror=
        # re-enables it after the blanket -Wno-error), so a GCC-only flag
        # cannot silently creep back into the Clang build.
        target_compile_options(${TARGET} PRIVATE -Wno-error
            -Werror=unknown-warning-option)
    endif()
endfunction()

# Issue #477: stricter compile options for production-quality test files.
#
# These are test files that should be held to production-quality
# standards because they are the canonical specification of behavior
# (e.g., test_ir.cpp) or because they are the main entry point for a
# test category (test_concurrent.cpp, test_contracts.cpp).
#
# Usage:
#   aura_strict_test_warnings(tests/test_ir.cpp)
#
# This uses set_source_files_properties(COMPILE_OPTIONS ...) so the
# stricter warnings apply ONLY to the named source file. The rest of
# the target (linked-in libraries like aura_test_objects) keep the
# lax `aura_test_compile_options` settings — the strictness is scoped
# to the test code itself.
#
# The 3 categories removed (per #477's analysis):
#   -Wno-unused-result  →  [[nodiscard]] violations hide real bugs
#                          (mutation ops + error checks not verified)
#   -Wno-unused-parameter  →  unused params indicate mismatched
#                              signatures / incomplete test logic
#   -Wno-sign-compare  →  signed/unsigned comparison bugs (silent
#                          wrap on negative values)
function(aura_strict_test_warnings SOURCE_FILE)
    set_source_files_properties(${SOURCE_FILE} PROPERTIES
        COMPILE_OPTIONS "-Werror=unused-result;-Werror=unused-parameter;-Werror=sign-compare"
    )
endfunction()

function(aura_test_compile_options_reflect TARGET)
    target_compile_options(${TARGET} PRIVATE -freflection)
    aura_test_compile_options(${TARGET})
endfunction()

function(aura_test_compile_options_reflect_minimal TARGET)
    target_compile_options(${TARGET} PRIVATE
        ${AURA_REFLECTION_FLAG} -Wall
        -Wno-sign-compare -Wno-unused-local-typedefs -Wno-switch
    )
endfunction()

# Extra observability header used by several issue tests.
function(aura_domain_test_observability TARGET)
    target_include_directories(${TARGET} PRIVATE src/compiler)
    target_sources(${TARGET} PRIVATE src/compiler/observability_metrics.h)
endfunction()

# Keep a JIT shared lib in the test binary's DT_NEEDED even when the
# test TU does not reference it (refs live in libaura_test_objects.so).
# CI x86_64 mold --as-needed otherwise strips it → rc=127
#   symbol lookup error: libaura_test_objects.so: undefined symbol: …
# Prepend so JIT strong defs win ELF search against weak stubs in
# libaura_test_objects.so. Do NOT put the JIT SO on aura_test_objects
# itself (light reemit stubs would bind before full-JIT strong defs).
function(aura_domain_test_keep_jit TARGET JIT_LIB)
    target_link_libraries(${TARGET} PRIVATE ${JIT_LIB})
    get_target_property(_aura_jit_link_libs ${TARGET} LINK_LIBRARIES)
    if(_aura_jit_link_libs)
        list(REMOVE_ITEM _aura_jit_link_libs ${JIT_LIB})
        list(INSERT _aura_jit_link_libs 0
            "$<LINK_LIBRARY:NEEDED_LIBRARY,${JIT_LIB}>")
        set_property(TARGET ${TARGET} PROPERTY LINK_LIBRARIES "${_aura_jit_link_libs}")
    endif()
endfunction()

# Light JIT/ABI via shared aura_jit_light_test_objects (no LLVM).
# Default for issue tests that only need CompilerService / AOT bridge
# symbols resolved — not real OrcJIT. See CMakeLists.txt comment on
# aura_jit_light_test_objects and tests/README.md · link profiles.
function(aura_domain_test_link_light TARGET)
    if(NOT TARGET aura_jit_light_test_objects)
        message(FATAL_ERROR
            "aura_domain_test_link_light(${TARGET}): aura_jit_light_test_objects missing")
    endif()
    target_include_directories(${TARGET} PRIVATE src/compiler)
    target_sources(${TARGET} PRIVATE
        src/compiler/observability_metrics.h
        src/compiler/observability_snapshot.h
    )
    aura_domain_test_keep_jit(${TARGET} aura_jit_light_test_objects)
endfunction()

# Issue #5343: LLVM is optional (CMakeLists.txt: "LLVM JIT (optional,
# skipped if not found)"), so configuring on a machine without LLVM must
# not die in the full-JIT link helpers. When LLVM is absent the target is
# excluded from the default build and its ctest entry is disabled (the
# binary cannot be built without the OrcJIT symbols). When LLVM WAS found
# but aura_jit_test_objects is missing, that is a build-system bug, not a
# missing prerequisite — keep it fatal.
function(aura_domain_test_full_jit_ready TARGET FN _out)
    if(TARGET aura_jit_test_objects)
        set(${_out} TRUE PARENT_SCOPE)
        return()
    endif()
    if(LLVM_FOUND)
        message(FATAL_ERROR
            "${FN}(${TARGET}): aura_jit_test_objects missing although LLVM "
            "${LLVM_PACKAGE_VERSION} was found (CMakeLists.txt defines it under "
            "if(LLVM_FOUND)); this is a build-system bug, not a missing prerequisite")
    endif()
    message(STATUS
        "${FN}(${TARGET}): LLVM not found — full-JIT test excluded from the default build")
    set_target_properties(${TARGET} PROPERTIES EXCLUDE_FROM_ALL TRUE)
    set_property(TARGET ${TARGET} PROPERTY AURA_FULL_JIT_SKIPPED TRUE)
    if(TEST ${TARGET}_verification)
        set_tests_properties(${TARGET}_verification PROPERTIES DISABLED TRUE)
    endif()
    set(${_out} FALSE PARENT_SCOPE)
endfunction()

# Full LLVM OrcJIT via shared aura_jit_test_objects (see CMakeLists.txt).
# Opt-in only: ~70MB per binary (PUBLIC llvm_libs). Use for tests that
# actually compile/emit/run native code through AuraJIT.
# Compiling aura_jit*.cpp once avoids 100+ concurrent GCC module
# dyndep scans that flaked CI with:
#   when writing output to ...aura_jit_bridge.cpp.o.ddi.i: Invalid argument
function(aura_domain_test_link_llvm_jit TARGET)
    aura_domain_test_full_jit_ready(${TARGET} aura_domain_test_link_llvm_jit _aura_jit_ready)
    if(NOT _aura_jit_ready)
        return()
    endif()
    target_include_directories(${TARGET} PRIVATE src/compiler)
    target_sources(${TARGET} PRIVATE
        src/compiler/observability_metrics.h
        src/compiler/observability_snapshot.h
    )
    # AURA_HAVE_LLVM + LLVM includes + llvm_libs come PUBLIC from the lib.
    aura_domain_test_keep_jit(${TARGET} aura_jit_test_objects)
endfunction()

# LLVM JIT without observability headers (light JIT API tests).
function(aura_domain_test_link_llvm_jit_minimal TARGET)
    aura_domain_test_full_jit_ready(${TARGET} aura_domain_test_link_llvm_jit_minimal _aura_jit_ready)
    if(NOT _aura_jit_ready)
        return()
    endif()
    target_include_directories(${TARGET} PRIVATE src/compiler)
    aura_domain_test_keep_jit(${TARGET} aura_jit_test_objects)
endfunction()

# LLVM JIT + observability + contract stub.
function(aura_domain_test_link_llvm_jit_contract TARGET)
    aura_domain_test_link_llvm_jit(${TARGET})
    target_sources(${TARGET} PRIVATE src/core/contract_stub.cpp)
endfunction()

# LLVM JIT + tests/ include (closure-bridge issue tests).
function(aura_domain_test_link_llvm_jit_tests TARGET)
    target_include_directories(${TARGET} PRIVATE tests)
    aura_domain_test_link_llvm_jit(${TARGET})
endfunction()

# Reflection-only standalone tests (no full aura-reflect link set).
function(aura_add_domain_test_reflect_standalone NAME)
    aura_resolve_test_cpp(${NAME} _src)
    add_executable(${NAME} ${_src})
    target_include_directories(${NAME} PRIVATE src)
    aura_test_compile_options_reflect_minimal(${NAME})
    target_compile_features(${NAME} PUBLIC cxx_std_26)
    target_link_libraries(${NAME} PRIVATE aura_test_objects stdc++ pthread)
    add_test(NAME ${NAME}_verification COMMAND ./${NAME})
endfunction()

# Header-only / gap-buffer style tests (no CXX modules).
function(aura_add_domain_test_standalone NAME)
    aura_resolve_test_cpp(${NAME} _src)
    # Header-only standalone tests do not directly reference aura_test_objects,
    # so mold --as-needed can drop libaura_test_objects.so while keeping
    # libaura_jit_light_test_objects.so (needed for C++26 contract stubs).
    # Provide test_concurrent_stubs.cpp weak fallbacks (e.g.
    # aura_production_defaults_active_probe) in the standalone executable.
    add_executable(${NAME} ${_src} ${CMAKE_SOURCE_DIR}/src/compiler/test_concurrent_stubs.cpp)
    target_include_directories(${NAME} PRIVATE src)
    target_compile_options(${NAME} PRIVATE -Wall -Wextra)
    target_compile_features(${NAME} PUBLIC cxx_std_26)
    target_link_libraries(${NAME} PRIVATE aura_test_objects stdc++ pthread)
    add_test(NAME ${NAME}_verification COMMAND ./${NAME})
endfunction()

# Fiber + JIT stub sources (GC / env_frames issue tests).
function(aura_domain_test_link_llvm_fiber_stubs TARGET)
    aura_domain_test_full_jit_ready(${TARGET} aura_domain_test_link_llvm_fiber_stubs _aura_jit_ready)
    if(NOT _aura_jit_ready)
        return()
    endif()
    target_include_directories(${TARGET} PRIVATE src/serve src/compiler)
    target_sources(${TARGET} PRIVATE
        src/core/contract_stub.cpp
        src/compiler/aura_jit_prim_dispatch_stub.cpp
    )
    aura_domain_test_keep_jit(${TARGET} aura_jit_test_objects)
endfunction()