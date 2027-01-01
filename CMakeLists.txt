cmake_minimum_required(VERSION 4.5)
# Issue #5201: CMake 4.5 makes "import std" available to every C++20+ source
# with CXX_SCAN_FOR_MODULES, so the experimental UUID gate is gone.  The
# toolchain image provides CMake 4.5.0; older local CMake cannot configure.
project(aura LANGUAGES CXX C SPDX_LICENSE "Apache-2.0")

# Issue #5409: release/nightly/CI builds must keep a frame pointer so external
# perf -g and eBPF ustack() can walk native stacks. Debug/sanitizer presets
# already pass -fno-omit-frame-pointer; this makes the production face match.
# The leaf-frame-pointer flag is x86-specific; probe it so arm64/other GCC
# targets do not fail configure. Probe-only builds can disable with
# -DAURA_FRAME_POINTERS=OFF.
option(AURA_FRAME_POINTERS "Keep frame pointers in release builds (Issue #5409)" ON)
if(AURA_FRAME_POINTERS AND CMAKE_BUILD_TYPE MATCHES "Release|RelWithDebInfo|MinSizeRel")
    # Directory add_compile_options trips cmake -Wnon-target-directive.
    # CMAKE_C_FLAGS / CMAKE_CXX_FLAGS still reach every later target.
    include(CheckCXXCompilerFlag)
    check_cxx_compiler_flag("-mno-omit-leaf-frame-pointer" AURA_HAVE_NO_OMIT_LEAF_FP)
    string(APPEND CMAKE_C_FLAGS " -fno-omit-frame-pointer")
    string(APPEND CMAKE_CXX_FLAGS " -fno-omit-frame-pointer")
    if(AURA_HAVE_NO_OMIT_LEAF_FP AND CMAKE_SYSTEM_PROCESSOR MATCHES "x86_64|amd64|AMD64|i.86")
        string(APPEND CMAKE_C_FLAGS " -mno-omit-leaf-frame-pointer")
        string(APPEND CMAKE_CXX_FLAGS " -mno-omit-leaf-frame-pointer")
    endif()
endif()

# Issue #5202: make fast linking a property of the CMake build, not only of
# build.py. Raw cmake / presets / dist.yml previously fell back to ld.bfd.
# The probe is required: GCC 16's libatomic_asneeded.so breaks some mold.
option(AURA_USE_MOLD "Use mold/lld when the linker probe succeeds" ON)
if(AURA_USE_MOLD AND CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
    include(CheckLinkerFlag)
    check_linker_flag(CXX "-fuse-ld=mold" AURA_HAVE_MOLD)
    if(AURA_HAVE_MOLD)
        # add_link_options is a non-target directive under -Wnon-target-directive.
        foreach(_aura_link_var CMAKE_EXE_LINKER_FLAGS CMAKE_SHARED_LINKER_FLAGS CMAKE_MODULE_LINKER_FLAGS)
            string(APPEND ${_aura_link_var} " -fuse-ld=mold")
        endforeach()
    else()
        check_linker_flag(CXX "-fuse-ld=lld" AURA_HAVE_LLD)
        if(AURA_HAVE_LLD)
            foreach(_aura_link_var CMAKE_EXE_LINKER_FLAGS CMAKE_SHARED_LINKER_FLAGS CMAKE_MODULE_LINKER_FLAGS)
                string(APPEND ${_aura_link_var} " -fuse-ld=lld")
            endforeach()
        endif()
    endif()
    unset(_aura_link_var)
endif()
# Issue #4837: Clang has no -fcontracts / -freflection (GCC 16 features).
# The GCC build is unchanged. The Clang build exists to produce module BMIs
# and a compile_commands.json for clang-tidy, so it drops the GCC-only
# feature flags and maps contract_assert to assert via the shim header.
if(CMAKE_CXX_COMPILER_ID MATCHES "Clang")
    set(AURA_CONTRACT_FLAG "")
    set(AURA_CONTRACT_INCLUDE_FLAGS "")
    set(AURA_REFLECTION_FLAG "")
    # Clang-only warning classes that this codebase trips but GCC does not.
    add_compile_options(-Wno-mismatched-tags -Wno-unused-private-field)
    # extern "C" accessors that return C++ types are intentional here (GCC
    # does not warn); Clang's -Wreturn-type-c-linkage is fatal under -Werror.
    add_compile_options(-Wno-return-type-c-linkage)
    # contract_assert is used across module interfaces, not only in
    # contract_handler/stub: force-include the shim for every TU.
    add_compile_options(-include ${CMAKE_SOURCE_DIR}/cmake/clang_contract_shim.h)
else()
    set(AURA_CONTRACT_FLAG "-fcontracts")
    set(AURA_CONTRACT_INCLUDE_FLAGS "-include contracts -fcontracts")
    set(AURA_REFLECTION_FLAG "-freflection")
endif()
# P2: shared test libs (libaura_*.so) live in the build tree; every
# test executable must find them without LD_LIBRARY_PATH.
set(CMAKE_BUILD_RPATH "${CMAKE_BINARY_DIR}")
set(CMAKE_BUILD_RPATH_USE_ORIGIN TRUE)
include(${CMAKE_SOURCE_DIR}/cmake/AuraCoverage.cmake) # Issue #1933 llvm-cov
include(${CMAKE_SOURCE_DIR}/cmake/AuraTest.cmake)
include(${CMAKE_SOURCE_DIR}/cmake/AuraModules.cmake)
include(${CMAKE_SOURCE_DIR}/cmake/AuraTestBundles.cmake)

# Issue #5202: opt-in CMake 4.5 instrumentation (configure/build/test wall +
# processMetrics for each command). Off by default: it is a measurement
# tool, not a build-speed change.
option(AURA_BUILD_INSTRUMENTATION "Emit CMake instrumentation data" OFF)
if(AURA_BUILD_INSTRUMENTATION)
    cmake_instrumentation(
        API_VERSION 1
        DATA_VERSION 1.2
        HOOKS postCMakeBuild
        OPTIONS processMetrics trace
    )
endif()

# aarch64 PIE + C++-module inlines that touch SHARED-lib globals need -fPIC.
set(CMAKE_POSITION_INDEPENDENT_CODE ON)


# P0: evaluator implementation partitions (same module: aura.compiler.evaluator).
set(AURA_EVALUATOR_SOURCE_FILES
    src/compiler/evaluator_ctor.cpp
    src/compiler/evaluator_adt.cpp
    src/compiler/evaluator_defuse_index.cpp
    src/compiler/evaluator_eval_flat.cpp
    src/compiler/macro_expansion.cpp
    src/compiler/evaluator_primitives_registry.cpp
    src/compiler/evaluator_env.cpp
    src/compiler/evaluator_module_loader.cpp
    src/compiler/evaluator_workspace_tree.cpp
 src/compiler/evaluator_gc.cpp
 src/compiler/gc_marker.cpp
 src/compiler/gc_roots.cpp
 src/compiler/hotness.cpp
    src/compiler/adaptive_jit.cpp
    src/compiler/jit_disk_cache.cpp
    src/compiler/tier1_stencil.cpp
    src/compiler/stackmap.cpp
    src/compiler/pure_init_snapshot.cpp
    src/compiler/module_fingerprint.cpp
    src/compiler/super_bundle.cpp
    src/compiler/dual_version_table.cpp
    src/compiler/tier_bandit.cpp
    src/compiler/evo_speculative.cpp
    src/compiler/evaluator_pure_init.cpp
    src/offload/offload_pool.cpp # Issue #6028: compile queue uses offload pool
 src/offload/offload_quota.cpp # Issue #4885: offload ResourceQuota adapter
    src/compiler/evaluator_typecheck.cpp
    src/compiler/evaluator_primitives_builtins.cpp
    src/compiler/evaluator_fiber_mutation.cpp
    src/compiler/evaluator_mutation_boundary.cpp
    src/compiler/evaluator_query_index.cpp
    src/compiler/evaluator_primitives_core.cpp
    src/compiler/evaluator_primitives_pair.cpp
    src/compiler/evaluator_primitives_list.cpp
    src/compiler/evaluator_primitives_json.cpp
    src/compiler/evaluator_primitives_vector.cpp
    src/compiler/evaluator_primitives_math.cpp
    src/compiler/evaluator_primitives_reflect.cpp
    src/compiler/evaluator_primitives_query.cpp
    src/compiler/evaluator_primitives_query_obs_mid.cpp
    src/compiler/evaluator_primitives_query_type_stats.cpp
    src/compiler/evaluator_primitives_query_reflect.cpp
    src/compiler/evaluator_primitives_query_lifecycle.cpp
    src/compiler/evaluator_primitives_query_tail.cpp
    src/compiler/evaluator_primitives_query_workspace.cpp
    src/compiler/evaluator_primitives_query_defuse.cpp
    src/compiler/evaluator_primitives_mutate.cpp
    src/compiler/ownership_rebind.cpp
    src/compiler/query_matcher.cpp
    src/compiler/evaluator_primitives_workspace.cpp
    src/compiler/evaluator_primitives_persist.cpp
    src/compiler/evaluator_primitives_ast.cpp
    src/compiler/evaluator_primitives_compile.cpp
    src/compiler/evaluator_primitives_observability.cpp
    src/compiler/evaluator_primitives_stdlib_review.cpp
    src/compiler/evaluator_primitives_obs_eval.cpp
    src/compiler/evaluator_primitives_obs_jit.cpp
    src/compiler/verify_tool.cpp
    src/compiler/evaluator_primitives_messaging.cpp
    src/compiler/evaluator_primitives_io.cpp
    src/compiler/evaluator_primitives_agent.cpp
    src/compiler/evaluator_primitives_memory.cpp
    src/compiler/evaluator_primitives_policy.cpp
    src/compiler/evaluator_security.cpp
    src/compiler/evaluator_primitives_security.cpp
    src/compiler/evaluator_primitives_eval.cpp
    src/compiler/evaluator_primitives_types.cpp
    src/compiler/evaluator_primitives_diagnostic.cpp
    src/compiler/evaluator_primitives_module.cpp
    src/compiler/evaluator_primitives_file.cpp
    src/compiler/evaluator_primitives_runtime.cpp
    src/compiler/evaluator_primitives_test.cpp
    src/compiler/evaluator_primitives_misc.cpp
    src/compiler/evaluator_primitives_control.cpp
    src/compiler/evaluator_primitives_char.cpp
    src/compiler/evaluator_primitives_bytes.cpp
    src/compiler/evaluator_primitives_crypto.cpp
    src/core/crypto.cpp
    src/core/simd_kernels.cpp # Issue #6176: non-module SIMD kernels
    src/compiler/evaluator_primitives_mutation.cpp
    src/compiler/package_roots.cpp
    src/compiler/package_fetch_guard.cpp # Issue #5816: fetch transport guard
    src/compiler/package_native.cpp
    src/compiler/package_caps.cpp
    src/compiler/package_lint.cpp
    src/compiler/ed25519_verify.cpp
    # Issue #4715: per-fiber COW overlay primitives (fiber:overlay-*).
    src/compiler/evaluator_primitives_fiber_cow.cpp
    # Issue #5723: native Aho-Corasick & f32/f64 batch vector top-k C17 core.
    lib/rt/hot_prims_core.c
    # Issue #5699: aura_ext loader (also compiled into --emit-binary images).
    lib/rt/ext.c
    # Issue #2078: AgentNameTable is header-only with inline methods
    # (src/compiler/agent_name_table.h). Not compiled separately to
    # avoid C++20 modules "declarations in both fragments" conflict.
    # The .h is included from evaluator_ctor.cpp /
    # evaluator_primitives_agent.cpp / the test file (not from
    # evaluator.ixx's global fragment).
)
set_source_files_properties(lib/rt/hot_prims_core.c PROPERTIES COMPILE_FLAGS "-std=c17 -O2")
set_source_files_properties(lib/rt/ext.c PROPERTIES COMPILE_FLAGS "-std=c17 -O2")
# Wave 5: service implementation partitions (same module: aura.compiler.service).
set(AURA_SERVICE_SOURCE_FILES
    src/compiler/service_ctor.cpp
    src/compiler/service_cache_define.cpp
    src/compiler/service_dispatch_define.cpp
    src/compiler/service_module_io.cpp
    src/compiler/service_fallback_decide.cpp
    src/compiler/service_workspace_lambda.cpp
    src/compiler/service_while_tier.cpp
    src/compiler/service_typecheck.cpp
    src/compiler/service_soft_parity.cpp
    src/compiler/service_dirty.cpp
    src/compiler/service_eval.cpp
    src/compiler/service_eval_ir.cpp
    src/compiler/service_exec_jit.cpp
    src/compiler/service_jit.cpp
    src/compiler/service_relower.cpp
    src/compiler/service_snapshot.cpp
    src/compiler/service_typed_mutate.cpp
)

set(CMAKE_CXX_STANDARD 26)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# Fix #2: shared BMI cache. The launcher wraps every C++ compile,
# runs g++ normally, then post-processes the cwd to copy newly
# produced .gcm files into $BUILD_DIR/module_cache/ and symlink
# them into every per-target dir. Test targets that DON'T include
# the .ixx in their FILE_SET (and thus don't re-compile modules)
# can still `import` them because their own CMakeFiles/<t>.dir/
# has a symlink to the shared .gcm.
set(CMAKE_CXX_COMPILER_LAUNCHER "${CMAKE_SOURCE_DIR}/cmake/aura_module_launcher.sh")

# Issue #873/#874: limit concurrent links. Each test binary links
# aura_test_objects + (often) aura_jit_test_objects + LLVM — parallel
# mold/lld of many ~70MB LLVM test bins thrashs RAM and can SIGBUS /
# "Disk full?" on GitHub Actions. Compiles stay unbounded via ninja -j.
# Default: the link pool is sized from the probed host CPU count (no
# fixed constant), so local/dev builds get full link parallelism. CI
# pins 2 (some jobs 1) explicitly via AURA_LINK_JOBS, and build.py
# forwards that env to -DAURA_LINK_JOBS=N, so this default only governs
# local/dev builds. If the core count cannot be probed, 0 disables the
# pool entirely, leaving links bounded only by ninja -j. Dial it back
# with -DAURA_LINK_JOBS=N or AURA_LINK_JOBS=N if links thrash RAM (the
# historic SIGBUS / "Disk full?" failure mode).
if(NOT DEFINED AURA_LINK_JOBS)
    include(ProcessorCount)
    ProcessorCount(_aura_link_cpu)
    # 0 = no link pool at all: links are then bounded only by ninja's -j,
    # which is the right degradation when the core count cannot be probed.
    if(_aura_link_cpu EQUAL 0)
        set(_aura_link_cpu 0)
    endif()
    # Issue #5881: memory-aware default. Each test binary links
    # aura_test_objects (+ LLVM); parallel mold of those peaks at ~3 GiB each.
    # 15 GiB hosts used to SIGBUS with the full core count.
    set(_aura_link_auto ${_aura_link_cpu})
    set(_aura_per_link_gb 3)
    set(_aura_mem_gb 0)
    if(EXISTS "/proc/meminfo")
        file(READ "/proc/meminfo" _aura_meminfo LIMIT 4096)
        string(REGEX MATCH "MemTotal:[ \t]*([0-9]+) kB" _aura_mem_match "${_aura_meminfo}")
        if(CMAKE_MATCH_1)
            math(EXPR _aura_mem_gb "${CMAKE_MATCH_1} / 1048576")
        endif()
        unset(CMAKE_MATCH_1)
    endif()
    # Containers report the host MemTotal; the cgroup limit is the real bound.
    foreach(_aura_cgroup "/sys/fs/cgroup/memory.max"
            "/sys/fs/cgroup/memory/memory.limit_in_bytes")
        if(EXISTS "${_aura_cgroup}")
            file(READ "${_aura_cgroup}" _aura_cg LIMIT 64)
            if(_aura_cg MATCHES "^[0-9]+$")
                math(EXPR _aura_cg_gb "${_aura_cg} / 1073741824")
                if(_aura_cg_gb GREATER 0 AND
                   (_aura_mem_gb EQUAL 0 OR _aura_cg_gb LESS _aura_mem_gb))
                    set(_aura_mem_gb ${_aura_cg_gb})
                endif()
            endif()
        endif()
    endforeach()
    if(_aura_mem_gb GREATER 0 AND _aura_link_auto GREATER 0)
        math(EXPR _aura_mem_links "${_aura_mem_gb} / ${_aura_per_link_gb}")
        if(_aura_mem_links LESS 1)
            set(_aura_mem_links 1)
        endif()
        if(_aura_mem_links LESS _aura_link_auto)
            set(_aura_link_auto ${_aura_mem_links})
        endif()
    endif()
    set(AURA_LINK_JOBS ${_aura_link_auto})
    if(_aura_mem_gb GREATER 0)
        message(STATUS "Link job pool: ${AURA_LINK_JOBS} (auto: cores=${_aura_link_cpu} mem=${_aura_mem_gb}G)")
    endif()
endif()
if(AURA_LINK_JOBS GREATER 0)
    set_property(GLOBAL PROPERTY JOB_POOLS "link_pool=${AURA_LINK_JOBS}")
    set(CMAKE_JOB_POOL_LINK link_pool)
    message(STATUS "Link job pool: ${AURA_LINK_JOBS} (AURA_LINK_JOBS)")
endif()

# macOS: ucontext.h functions (getcontext/makecontext/swapcontext) are
# deprecated but still functional. Suppress the deprecation warnings
# globally so the fiber scheduler compiles cleanly.
#
# Two macros are needed together:
#  - _XOPEN_SOURCE: <ucontext.h> #errors out without it ("The deprecated
#    ucontext routines require _XOPEN_SOURCE to be defined").
#  - _DARWIN_C_SOURCE: keeps all Darwin/POSIX extensions visible that
#    _XOPEN_SOURCE alone would hide (at_quick_exit in <cstdlib>,
#    strcasecmp in <strings.h>, etc.).
# Using _XOPEN_SOURCE=700 alone breaks cstdlib/linenoise; using
# _DARWIN_C_SOURCE alone doesn't satisfy ucontext.h's #ifdef check.
if(APPLE)
    add_compile_options(-Wno-deprecated-declarations)
    add_compile_definitions(_XOPEN_SOURCE _DARWIN_C_SOURCE)
endif()

add_executable(aura)
# Issue #4934: `aura --version`. AURA_BUILD_VERSION: -D or $AURA_VERSION
# (bundle/release set it to `nightly` or `X.Y.Z`), else "dev". The sha is read
# at configure time (fresh in CI/release builds).
if(NOT DEFINED AURA_BUILD_VERSION)
    if(DEFINED ENV{AURA_VERSION} AND NOT "$ENV{AURA_VERSION}" STREQUAL "")
        set(AURA_BUILD_VERSION "$ENV{AURA_VERSION}")
    else()
        set(AURA_BUILD_VERSION "dev")
    endif()
endif()
# #5067/#6159: the git sha is resolved at BUILD time into a generated header
# (cmake/AuraBuildInfo.cmake), not baked into CMakeCache at configure time.
# Priority stays explicit -D > $AURA_GIT_SHA > git rev-parse HEAD > unknown.
# An explicit -D applies to this configure only; the cache entry is cleared so
# a later plain reconfigure tracks HEAD again (pass -D again to pin a sha).
include(${CMAKE_SOURCE_DIR}/cmake/AuraBuildInfoTarget.cmake)
aura_setup_build_info()

# SHA header must rebuild service_module_io.cpp (keeps BMI out of service.ixx).
if(DEFINED AURA_BUILD_INFO_HEADER)
  set_source_files_properties(src/compiler/service_module_io.cpp PROPERTIES
    OBJECT_DEPENDS "${AURA_BUILD_INFO_HEADER}")
endif()
set_property(SOURCE src/main.cpp APPEND PROPERTY COMPILE_DEFINITIONS
    "AURA_BUILD_VERSION=\"${AURA_BUILD_VERSION}\"")
# Issue #5213: module disk-cache keys must change with the binary; both
# main.cpp and service.ixx include the build-time generated SHA header.
# Issue #5036: the REPL banner prints the same version token as
# `aura --version`, so the REPL TU needs the same definition.
set_property(SOURCE src/repl/repl.ixx APPEND PROPERTY COMPILE_DEFINITIONS
    "AURA_BUILD_VERSION=\"${AURA_BUILD_VERSION}\"")

aura_target_cxx_modules(aura WITH_REPL)

target_sources(aura PRIVATE
    src/core/contract_handler.cpp
    src/core/contract_stub.cpp
    src/core/ast_impl.cpp
    src/core/ast_stability.cpp
    src/core/mutation_impl.cpp
    src/core/type_impl.cpp
    src/core/fiber_context.cpp
    src/parser/lexer_impl.cpp src/parser/parser_impl.cpp
    src/compiler/value_impl.cpp
    # Issue #1559: present_batch / draw_batch engine (header-based, non-module).
    # Issue #1980 / Epic #1979: half-block pixel framebuffer for 3D TUI base.
    ${AURA_EVALUATOR_SOURCE_FILES}
    ${AURA_SERVICE_SOURCE_FILES}
    src/compiler/ffi_primitives_impl.cpp
    src/compiler/adt_runtime_impl.cpp  # ADT extraction (FFI pattern, hygiene 3.2)
    src/compiler/lowering_linear_types_impl.cpp
    src/compiler/cache_impl.cpp
    src/compiler/lowering_impl.cpp
    src/compiler/ir_executor_impl.cpp
    src/compiler/constant_folding_impl.cpp
    src/compiler/compute_kind_impl.cpp
    src/compiler/hardware_backend_impl.cpp
    src/compiler/query_impl.cpp
    src/compiler/shape_profiler.cpp
    src/compiler/type_checker_impl.cpp
    src/compiler/type_checker_ownership.cpp
    # Issue #1884: C hooks for TypedMutationAudit correlation (non-module)
    src/compiler/typed_mutation_audit_hooks.cpp
    src/compiler/arity_impl.cpp
    # Issue #3343: production aura must compile the strong JIT bridge
    # (typed-entry commit_readiness / linear elision / post-mutate enforce).
    # Do not substitute aura_jit_bridge_stub.cpp here — its weak Soft-allow
    # is fail-closed under production_defaults but is not the real ABI.
    src/compiler/aura_jit_bridge.cpp
    # Issue #1956: HotUpdateRegistry coordination center (non-module).
    src/compiler/hot_update_registry.cpp
    src/compiler/aot_host_abi.cpp # Issue #5561: host-mode AOT frame / .so ABI
    src/compiler/spec_jit_controller.cpp
    src/compiler/messaging_bridge_impl.cpp
    # Issue #439 / #451: fiber_bridge.cpp provides the
    # C-linkage shims (aura_evaluator_*,
    # aura_fiber_static_gc_pause_attributed_to_mutation)
    # used by Fiber::check_gc_safepoint + the
    # (query:orchestration-metrics) primitive. The
    # module-side counterparts live in
    # evaluator_fiber_mutation.cpp (compiled into
    # the module's binary); the standalone .cpp
    # version is needed because the module side
    # can't be linked from a module TU directly
    # (the link order prefers the module symbol,
    # so both binaries get the module version).
    src/compiler/fiber_bridge.cpp
    src/serve/fiber.cpp
    src/serve/worker.cpp
    src/serve/steal_safety.cpp
    src/serve/runtime_production_abi.cpp # Issue #2955 production ABI self-check
    src/offload/offload_service.cpp # Issue #4883: scheduler completion bridge
    # Issue #4887/#4888: private-compiler job bodies + offload:* bridge.
    src/offload/offload_job.cpp
    src/offload/offload_eval_bridge.cpp # Issue #4887: eval:async adapter (aura only)
    src/offload/ext_offload_bridge.cpp # Issue #5702: BLOCKING aura_ext park (aura only)
    src/offload/offload_primitives.cpp
    src/serve/scheduler.cpp
    src/serve/gc_coordinator.cpp
    src/serve/serve_async.cpp
    src/serve/http_health.cpp
    src/exec/execution_adapter.cpp
    src/exec/combinators.cpp
    src/cli/package_manifest.cpp
    src/cli/package_lock.cpp
    src/cli/package_index.cpp
    src/cli/package_commands.cpp
    src/cli/package_trial.cpp
    src/cli/package_doctor.cpp # Issue #5818: aura pkg doctor
    src/main.cpp)

set_source_files_properties(src/core/contract_handler.cpp PROPERTIES COMPILE_FLAGS "${AURA_CONTRACT_INCLUDE_FLAGS}")
set_source_files_properties(src/core/contract_stub.cpp PROPERTIES COMPILE_FLAGS "${AURA_CONTRACT_INCLUDE_FLAGS}")

# Issue #4774: aura::core — the embeddable runtime core as ONE static target.
# The header-only pieces an embedder wants (core/persistent_child_vector.hh,
# compiler/fiber_cow_overlay.hh, core/fiber_context.hh) need two .cpp files
# at link time: the C++26 contract violation handler (PCV uses pre(), so a
# -fcontracts consumer must link a handle_contract_violation) and the single
# process-wide fiber_ctx thread_local. Linking aura::core supplies both, sets
# -fcontracts on the consumer, and pulls no Evaluator / reflect / serve code.
# Override hook: aura_set_contract_violation_hook() (see docs/embedding.md).
add_library(aura_core STATIC
    src/core/contract_handler.cpp
    src/core/fiber_context.cpp)
add_library(aura::core ALIAS aura_core)
target_include_directories(aura_core PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/src>)
target_compile_features(aura_core PUBLIC cxx_std_26)
target_compile_options(aura_core PUBLIC ${AURA_CONTRACT_FLAG})
target_link_libraries(aura_core PUBLIC stdc++exp pthread)

# Issue #4774: install(EXPORT) so an out-of-tree host finds aura::core with
#   find_package(aura CONFIG REQUIRED)
#   target_link_libraries(my_app PRIVATE aura::core)
# Installs libaura_core.a, the embeddable headers (self-contained: they only
# include each other and the standard library) and aura-config.cmake.
include(GNUInstallDirs)
include(CMakePackageConfigHelpers)
target_include_directories(aura_core PUBLIC
    $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}/aura>)
set_target_properties(aura_core PROPERTIES EXPORT_NAME core)
install(TARGETS aura_core EXPORT aura-targets
    ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
    COMPONENT aura_core)
install(FILES src/core/persistent_child_vector.hh src/core/fiber_context.hh
    DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/aura/core COMPONENT aura_core)
install(FILES src/compiler/fiber_cow_overlay.hh
    DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/aura/compiler COMPONENT aura_core)
install(EXPORT aura-targets NAMESPACE aura::
    FILE aura-targets.cmake
    DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/aura COMPONENT aura_core)
file(WRITE ${CMAKE_CURRENT_BINARY_DIR}/aura-config.cmake.in
"@PACKAGE_INIT@\ninclude(\"\${CMAKE_CURRENT_LIST_DIR}/aura-targets.cmake\")\ncheck_required_components(aura)\n")
configure_package_config_file(${CMAKE_CURRENT_BINARY_DIR}/aura-config.cmake.in
    ${CMAKE_CURRENT_BINARY_DIR}/aura-config.cmake
    INSTALL_DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/aura)
install(FILES ${CMAKE_CURRENT_BINARY_DIR}/aura-config.cmake
    DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/aura COMPONENT aura_core)
 


# Issue #2626: AURA_ENABLE_TUI retired (tui:* surface removed).


# Issue #2627: AURA_ENABLE_AUTO_EVOLVE retired (auto-evolve-* removed).

# Issue #1970: git-* integration vertical (deferred). Default ON for
# production-sweep / git tooling tests; slim builds: -DAURA_ENABLE_GIT=OFF
# (see docs/git-integration.md). Independent of AURA_HAVE_LIBGIT2 (backend).
option(AURA_ENABLE_GIT "Register git-* domain primitives (integration, #1970)" ON)

# Issue #2626: AURA_ENABLE_TERMINAL retired (terminal:* surface removed).

# Issue #2627: AURA_ENABLE_SEVA retired (seva:* demo wrappers removed).

# Issue #1974: synthesize:* synthesis commercial vertical (deferred).
# Default ON for synthesize/PRNG/workspace-swap tests; slim:
# -DAURA_ENABLE_SYNTHESIZE=OFF (see docs/synthesize.md).
option(AURA_ENABLE_SYNTHESIZE
       "Register synthesize:* domain primitives (commercial, #1974)" ON)

# Issue #1975: tcp-* TCP networking integration vertical (deferred).
# Default ON; slim: -DAURA_ENABLE_TCP=OFF (see docs/tcp.md).
# Independent of http-get/http-post/getenv in the same register_network_primitives.
option(AURA_ENABLE_TCP "Register tcp-* domain primitives (integration, #1975)" ON)

# Issue #1973: strategy:* evolution controller commercial vertical (deferred).
# Default ON for strategy/intend tests; slim: -DAURA_ENABLE_STRATEGY=OFF
# (see docs/strategy.md). Only the 4 strategy:* names are gated; intend /
# define-strategy / query:strategy-evolution-stats stay always on.
option(AURA_ENABLE_STRATEGY
       "Register strategy:* domain primitives (commercial, #1973)" ON)

# Issue #1976: m4-* linear-type stubs (Issue #108 M4; deferred domain prefix).
# Default ON for regression linear/borrow tests; slim: -DAURA_ENABLE_M4=OFF
# (see docs/m4.md). Only m4-move/borrow/return!; define-linear + math/regex stay on.
option(AURA_ENABLE_M4 "Register m4-* domain primitives (linear stubs, #1976)" ON)

# GCC 16 ICE workaround (Issue #475): ealias pass ICE on memcpy-heavy TUs at
# -O2/-O3 (tree-ssa-structalias / nonnull_arg_p). Track:
#   https://gcc.gnu.org/bugzilla/show_bug.cgi?id=122051
# Remove when GCC >= fixed-version builds cleanly without -O0 overrides.
option(AURA_ENABLE_GCC_ICE_WORKAROUND "Per-file -O0 for cache_impl.cpp (+ ast.ixx on GCC < 16.2) on GCC 16+" ON)
option(AURA_AST_IXX_FORCE_O0 "Issue #4558: force ast.ixx to -O0 on GCC >= 16.2 too (#475 ICE override)" OFF)
if(AURA_ENABLE_GCC_ICE_WORKAROUND
   AND CMAKE_CXX_COMPILER_ID STREQUAL "GNU"
   AND CMAKE_CXX_COMPILER_VERSION VERSION_GREATER_EQUAL "16")
    set_source_files_properties(src/compiler/cache_impl.cpp PROPERTIES COMPILE_FLAGS "-O0")
    # Issue #4558: ast.ixx (FlatAST / StringPool / PersistentChildVector) is
    # on every interpreter step — at -O0 its accessors held the eval loop
    # to ~2.3x its optimized cost. GCC 16.2.0 (dev:v1.0.9) compiles ast.ixx
    # cleanly at -O2, -O3, -O2/-O3 + ASan, -O2 + UBSan and TSan, so the
    # override stays only for earlier GCC 16 releases (where the #475 ICE
    # was observed) or when forced. cache_impl.cpp keeps the override.
    if(AURA_AST_IXX_FORCE_O0 OR CMAKE_CXX_COMPILER_VERSION VERSION_LESS "16.2")
        set_source_files_properties(src/core/ast.ixx PROPERTIES COMPILE_FLAGS "-O0")
    endif()
endif()

target_include_directories(aura PRIVATE ${CMAKE_SOURCE_DIR} ${CMAKE_SOURCE_DIR}/src)
aura_test_compile_options(aura)
# Issue #3489: production pack deletes IRFunctionSoA::mark_block_dirty.
# Issue #4167: the production CMake face DEFAULTS to AURA_PRODUCTION_PACK.
# Without the define, an NDEBUG binary compiles the #3501 OFF expansion:
# every hot AURA_HOT_CONTRACT (value.ixx as_* / ir_soa.ixx view_at) pays a
# relaxed hot_contract_harden_armed_cache load per call, and with defaults
# inactive the predicate is NOT evaluated — the Quiet OOB ship-without-arm
# window (#3866 Ready refuses it at runtime; the face default closes it at
# configure time). With the define, the #3666/#3702 pack face compiles the
# bounds predicate unconditionally (const-armed Harden, [[unlikely]] abort
# only — no happy-path sampled RECORD, no armed-cache load). Soft/unit test
# targets never receive the define (#3666 AC2 / #3313 AC2 runtime-cache
# semantics kept). -DAURA_PRODUCTION_PACK=OFF is the explicit Soft-
# production escape hatch; test_pack_pipeline_strict keeps its own
# unconditional define as the pack-face mirror fixture (#3627).
option(AURA_PRODUCTION_PACK
       "Production face: compile hot contracts const-armed Harden (default ON, #4167)" ON)
if(AURA_PRODUCTION_PACK)
    target_compile_definitions(aura PRIVATE AURA_PRODUCTION_PACK=1)
endif()

# Issue #1967–#1976: per-source commercial/integration vertical flags
# (avoids PUBLIC recompile of the entire aura_test_objects graph when a flag flips).
if(AURA_ENABLE_GIT)
    set(_AURA_ENABLE_GIT_VAL 1)
else()
    set(_AURA_ENABLE_GIT_VAL 0)
endif()
if(AURA_ENABLE_SYNTHESIZE)
    set(_AURA_ENABLE_SYNTHESIZE_VAL 1)
else()
    set(_AURA_ENABLE_SYNTHESIZE_VAL 0)
endif()
if(AURA_ENABLE_TCP)
    set(_AURA_ENABLE_TCP_VAL 1)
else()
    set(_AURA_ENABLE_TCP_VAL 0)
endif()
if(AURA_ENABLE_STRATEGY)
    set(_AURA_ENABLE_STRATEGY_VAL 1)
else()
    set(_AURA_ENABLE_STRATEGY_VAL 0)
endif()
if(AURA_ENABLE_M4)
    set(_AURA_ENABLE_M4_VAL 1)
else()
    set(_AURA_ENABLE_M4_VAL 0)
endif()
# agent.cpp: synthesize (#1974) + strategy: (#1973).
# agent:/intend/define-strategy co-registered stay always on.
set_source_files_properties(
    src/compiler/evaluator_primitives_agent.cpp
    PROPERTIES
        COMPILE_DEFINITIONS
        "AURA_ENABLE_SYNTHESIZE=${_AURA_ENABLE_SYNTHESIZE_VAL};AURA_ENABLE_STRATEGY=${_AURA_ENABLE_STRATEGY_VAL}")
# io.cpp: git-* (#1970) + tcp-* (#1975). getenv/http/sys stay on.
set_source_files_properties(
    src/compiler/evaluator_primitives_io.cpp
    PROPERTIES COMPILE_DEFINITIONS
               "AURA_ENABLE_GIT=${_AURA_ENABLE_GIT_VAL};AURA_ENABLE_TCP=${_AURA_ENABLE_TCP_VAL}")
# m4-* linear stubs in evaluator_primitives_math.cpp (#1976); math/regex stay on.
set_source_files_properties(
    src/compiler/evaluator_primitives_math.cpp
    PROPERTIES COMPILE_DEFINITIONS "AURA_ENABLE_M4=${_AURA_ENABLE_M4_VAL}")
message(STATUS "git-* domain: AURA_ENABLE_GIT=${_AURA_ENABLE_GIT_VAL} (#1970)")
message(STATUS
        "strategy:* domain: AURA_ENABLE_STRATEGY=${_AURA_ENABLE_STRATEGY_VAL} (#1973)")
message(STATUS
        "synthesize:* domain: AURA_ENABLE_SYNTHESIZE=${_AURA_ENABLE_SYNTHESIZE_VAL} (#1974)")
message(STATUS "tcp-* domain: AURA_ENABLE_TCP=${_AURA_ENABLE_TCP_VAL} (#1975)")
message(STATUS "m4-* domain: AURA_ENABLE_M4=${_AURA_ENABLE_M4_VAL} (#1976)")

# C++26 Contracts — use the native trailing `pre`/`post` function specifiers
# and the `contract_assert()` statement. GCC 16.1 supports all three (and the
# <contracts> header + handle_contract_violation hook in
# src/core/contract_handler.cpp). The function-level attribute syntax
# `[[pre: expr]]` / `[[post: expr]]` is not yet parsed by GCC 16.1 — trailing
# syntax works on every compiler that supports -fcontracts.
target_compile_options(aura PRIVATE $<$<COMPILE_LANGUAGE:CXX>:${AURA_CONTRACT_FLAG}>)

# LLVM JIT (optional, skipped if not found)
# Issue #5491: a JIT variant asset must not silently degrade to an
# interpreter-only binary when the toolchain image lacks LLVM. Set
# AURA_REQUIRE_LLVM=ON for that build; the default stays optional so a
# source checkout without LLVM still builds.
option(AURA_REQUIRE_LLVM "Fail the configure when LLVM is not found (#5491)" OFF)
find_package(LLVM QUIET CONFIG)
if(LLVM_FOUND)
    message(STATUS "LLVM JIT: ${LLVM_PACKAGE_VERSION}")
    file(WRITE "${CMAKE_BINARY_DIR}/aura-jit-info.txt" "jit: llvm ${LLVM_PACKAGE_VERSION}
")
    llvm_map_components_to_libnames(llvm_libs core orcjit native nativecodegen mc)
    target_sources(aura PRIVATE src/compiler/aura_jit.cpp src/compiler/aura_jit_runtime.cpp)
    target_include_directories(aura PRIVATE ${LLVM_INCLUDE_DIRS})
    set_source_files_properties(src/compiler/aura_jit.cpp PROPERTIES COMPILE_FLAGS "-fno-rtti")
    set_source_files_properties(src/compiler/aura_jit_runtime.cpp PROPERTIES COMPILE_FLAGS "-fno-rtti")
    target_link_libraries(aura PRIVATE ${llvm_libs})
    target_compile_definitions(aura PRIVATE AURA_HAVE_LLVM=1)
    # -rdynamic: export all symbols (not just public ABI) so that the
    # crash handler in src/main.cpp can resolve internal function names
    # via backtrace_symbols(3) / dladdr(3). Without this, only the
    # handful of public dynamic symbols are visible and we get just
    # hex addresses, not source locations. Cost: ~5-10% binary size,
    # worth it for a Debug build with crash diagnostics.
else()
    if(AURA_REQUIRE_LLVM)
        message(FATAL_ERROR
            "AURA_REQUIRE_LLVM=ON but find_package(LLVM CONFIG) failed. "
            "Install llvm-dev and pass -DLLVM_DIR=$(llvm-config --cmakedir).")
    endif()
    message(STATUS "LLVM JIT: disabled (not found)")
    file(WRITE "${CMAKE_BINARY_DIR}/aura-jit-info.txt" "jit: none (no LLVM at configure time)
")
    target_sources(aura PRIVATE src/compiler/aura_jit.cpp src/compiler/aura_jit_runtime.cpp)
    set_source_files_properties(src/compiler/aura_jit.cpp PROPERTIES COMPILE_FLAGS "-fno-rtti")
    set_source_files_properties(src/compiler/aura_jit_runtime.cpp PROPERTIES COMPILE_FLAGS "-fno-rtti")
endif()

# Issue #5409: export the interpreter / runtime symbols even when LLVM is not
# found. The crash handler and external profilers (perf, eBPF) need the ELF
# symbol table, and JIT frames follow the same convention. macOS uses
# -export_dynamic instead.
if(NOT APPLE)
    target_link_options(aura PRIVATE -rdynamic)
endif()

# Issue #5709: libgit2 is not linked into aura. It backs the aura-git
# package's native library (lib/contrib/aura-git/native/git_ext.c, an
# aura_ext ABI 1 module) built here as ext/libaura_git.so beside the binary
# and installed as lib/aura/ext/libaura_git.so. git-native loads it from
# there. AURA_ENABLE_GIT=OFF (#1970) builds neither the module nor the
# git-jail / git-native prims.
find_package(libgit2 QUIET)
if(AURA_ENABLE_GIT AND libgit2_FOUND)
    message(STATUS "libgit2: ${libgit2_VERSION} (aura-git native backend)")
    add_library(aura_git_ext MODULE lib/contrib/aura-git/native/git_ext.c)
    set_target_properties(aura_git_ext PROPERTIES
        OUTPUT_NAME aura_git
        PREFIX "lib"
        LIBRARY_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/ext
        C_STANDARD 11)
    target_include_directories(aura_git_ext PRIVATE include)
    target_link_libraries(aura_git_ext PRIVATE libgit2::libgit2package)
    add_dependencies(aura aura_git_ext)
    install(TARGETS aura_git_ext LIBRARY DESTINATION lib/aura/ext)
elseif(AURA_ENABLE_GIT)
    message(STATUS "libgit2: not found; aura-git has no native backend (git-native errors)")
endif()

target_link_libraries(aura PRIVATE stdc++ stdc++exp)

# ── aura-reflect: P2996 placement (Issue #2290, g++ 16.1.0) ─────
# Hard limit is NOT "any module file cannot touch <meta>". Measured:
#   PASS  non-module (or non-std) + -freflection
#         + #include <meta> / reflect.hh
#   PASS  module GMF includes <meta> + -freflection → object builds
#         (e.g. src/reflect/reflect.ixx)
#   FAIL  same TU mixes `import std` with #include <meta>/reflect.hh
#         (either order) → std redefinition / pthread header conflicts
#         (hard errors, not a silent ICE)
#   FAIL  consumer uses meta-bearing module exports that need BMI
#         consteval / reflect templates (BMI "Bad file data"); pure
#         runtime exports from such a module can still link
# Policy: Aura business partitions all `import std`, so P2996 bodies
# live here (aura-reflect) or other non-import-std -freflection TUs.
# Call from module code via C ABI / split TU. Do not put non-meta
# sources in this library. hygiene_validate.hh is meta-free and may
# be included from import-std TUs.
# P2: SHARED so issue-test binaries do not each embed reflect (~264K).
add_library(aura-reflect SHARED
    src/reflect/cache_reflect.cpp
    src/compiler/ir_reflect_serialize.cpp
    # Wave A1: snapshot JSON via to_json (needs -freflection)
    src/compiler/observability_json.cpp
)
set_target_properties(aura-reflect PROPERTIES
    POSITION_INDEPENDENT_CODE ON
    LIBRARY_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}
    BUILD_RPATH "${CMAKE_BINARY_DIR}"
)
target_include_directories(aura-reflect PUBLIC ${CMAKE_SOURCE_DIR}/src)
target_compile_options(aura-reflect PRIVATE ${AURA_REFLECTION_FLAG})
# Issue #5201: this library deliberately does not import std (P2996 + <meta>
# cannot share a TU with import std).  Do not let CMake 4.5's automatic std
# module scanning build a second, -freflection-flavoured std BMI for it.
set_property(TARGET aura-reflect PROPERTY CXX_SCAN_FOR_MODULES OFF)
target_compile_features(aura-reflect PUBLIC cxx_std_26)
target_link_libraries(aura-reflect PRIVATE stdc++)

# GCC at -O2 -g emits "variable tracking size limit exceeded with
# '-fvar-tracking-assignments'" notes for these two very large TUs (the
# ubsan-smoke log carried them). Variable-level debug info there is not
# needed and stack traces stay symbolized, so scope the opt-out to the TUs
# instead of weakening the whole build.
if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
    set_property(SOURCE src/compiler/observability_json.cpp
        APPEND PROPERTY COMPILE_OPTIONS -fno-var-tracking-assignments)
    set_property(SOURCE src/compiler/evaluator_primitives_obs_jit.cpp
        APPEND PROPERTY COMPILE_OPTIONS -fno-var-tracking-assignments)
endif()

# Link reflect into aura
target_link_libraries(aura PRIVATE aura-reflect)





enable_testing()
macro(AT N I E)
    add_test(NAME ${N}
        COMMAND sh -c "test \"\$(printf '${I}' | ./aura)\" = ${E}"
        WORKING_DIRECTORY ${CMAKE_BINARY_DIR})
endmacro()
AT(step09_int_42 42 42)
AT(step09_int_neg5 "(- 5 10)" -5)
add_test(NAME step10_var_error
    COMMAND sh -c "echo x | ./aura 2>&1 | grep -F 'unbound variable'"
    WORKING_DIRECTORY ${CMAKE_BINARY_DIR})
AT(step10_let "(let ((x 10)) x)" 10)
AT(step10_let_nested "(let ((x 10)) (let ((x 20)) x))" 20)
AT(step11_add "(+ 1 2)" 3)
AT(step11_sub "(- 5 3)" 2)
AT(step11_mul "(* 2 3)" 6)
AT(step11_nested "(+ 1 (* 2 3))" 7)
AT(step12_if_true "(if 1 42 0)" 42)
AT(step12_if_false "(if 0 0 99)" 99)
AT(step15_letrec_fact5
    "(letrec ((fact (lambda (n) (if (= n 0) 1 (* n (fact (- n 1))))))) (fact 5))" 120)
AT(step15_letrec_fact10
    "(letrec ((fact (lambda (n) (if (= n 0) 1 (* n (fact (- n 1))))))) (fact 10))" 3628800)

# Shared serve/exec .cpp for test_ir + test_concurrent (compiled once).
# OBJECT, not FILE_SET: aura / test_ir still cannot share a ninja
# (GCC 16 ealias ICE on ast.ixx). These TUs only `import std`.
add_library(aura_serve_fiber_objects OBJECT
    src/serve/fiber.cpp
    src/serve/worker.cpp
    src/serve/steal_safety.cpp
    src/serve/runtime_production_abi.cpp # Issue #2955
    src/serve/scheduler.cpp
    src/serve/gc_coordinator.cpp
    src/compiler/fiber_bridge.cpp
    src/compiler/messaging_bridge_impl.cpp
    src/core/fiber_context.cpp # Issue #4716: fiber.cpp references aura_fiber_ctx_*
    src/exec/execution_adapter.cpp
    src/exec/combinators.cpp
)
set_target_properties(aura_serve_fiber_objects PROPERTIES POSITION_INDEPENDENT_CODE ON)
target_include_directories(aura_serve_fiber_objects PRIVATE src src/compiler)
aura_test_compile_options(aura_serve_fiber_objects)
target_compile_definitions(aura_serve_fiber_objects PRIVATE AURA_ALLOW_IR_SOA_SINGLE_MARK=1)

# Issue #4774: aura::fiber_rt - the serve Fiber + Scheduler runtime as a
# standalone static library, with NO Evaluator / JIT / reflect dependency.
# fiber.cpp / scheduler.cpp reach the evaluator only through C-ABI hooks;
# fiber_bridge.cpp carries their weak no-op defaults and fiber_rt_defaults.cpp
# the two remaining setters (kept out of aura_serve_fiber_objects on purpose,
# see that file). A host does
#   target_link_libraries(my_app PRIVATE aura::fiber_rt)   # pulls aura::core
# and gets aura::serve::Scheduler / Fiber, fiber_ctx and the contract handler.
# See docs/embedding.md.
add_library(aura_fiber_rt STATIC
    $<TARGET_OBJECTS:aura_serve_fiber_objects>
    src/serve/fiber_rt_defaults.cpp)
add_library(aura::fiber_rt ALIAS aura_fiber_rt)
set_target_properties(aura_fiber_rt PROPERTIES POSITION_INDEPENDENT_CODE ON EXPORT_NAME fiber_rt)
target_include_directories(aura_fiber_rt PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/src>)
target_link_libraries(aura_fiber_rt PUBLIC aura_core)
# Installs into the aura::core export set (install(EXPORT) above; export sets
# are resolved at generate time). Public headers are the serve
# fiber/scheduler closure (scheduler.h -> fiber.h, worker.h, ws_deque.h,
# metrics.h, core/atomic_fence_port.h, compiler/lock_order_audit.h), which
# include only each other and the standard library.
target_include_directories(aura_fiber_rt PUBLIC
    $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}/aura>)
install(TARGETS aura_fiber_rt EXPORT aura-targets
    ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
    COMPONENT aura_core)
install(FILES src/serve/scheduler.h src/serve/fiber.h src/serve/worker.h src/serve/ws_deque.h
    src/serve/metrics.h
    DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/aura/serve COMPONENT aura_core)
install(FILES src/core/atomic_fence_port.h
    DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/aura/core COMPONENT aura_core)
install(FILES src/compiler/lock_order_audit.h
    DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/aura/compiler COMPONENT aura_core)

# ── IR tests ─────────────────────────────────────────────────────
add_executable(test_ir tests/compiler/test_ir.cpp)
aura_target_cxx_modules(test_ir)
target_sources(test_ir PRIVATE
    src/core/contract_handler.cpp
    src/core/contract_stub.cpp
    src/core/mutation_impl.cpp
    $<TARGET_OBJECTS:aura_serve_fiber_objects>
    # Issue #4717: src/core/fiber_context.cpp is provided by
    # aura_serve_fiber_objects above. Listing it here as well compiled a
    # SECOND definition into test_ir and the link failed with "multiple
    # definition of aura_fiber_ctx_*" (TSan tree, #4716 follow-up) - and
    # would have split the one process-wide t_ctx_cur if it had linked.
    src/core/ast_impl.cpp
    src/core/ast_stability.cpp
    src/core/type_impl.cpp
    src/parser/lexer_impl.cpp src/parser/parser_impl.cpp
    src/compiler/value_impl.cpp
    ${AURA_EVALUATOR_SOURCE_FILES}
    # package_lint.cpp calls aura::cli::parse_manifest. The aura binary
    # already compiles package_manifest.cpp, so it stays off
    # AURA_EVALUATOR_SOURCE_FILES (a second copy would duplicate the symbol).
    src/cli/package_manifest.cpp
    ${AURA_SERVICE_SOURCE_FILES}
    src/compiler/ffi_primitives_impl.cpp
    src/compiler/adt_runtime_impl.cpp  # ADT extraction (FFI pattern, hygiene 3.2)
    src/compiler/lowering_linear_types_impl.cpp
    src/compiler/cache_impl.cpp
    src/compiler/lowering_impl.cpp
    src/compiler/ir_executor_impl.cpp
    src/compiler/constant_folding_impl.cpp
    src/compiler/compute_kind_impl.cpp
    src/compiler/hardware_backend_impl.cpp
    src/compiler/query_impl.cpp
    src/compiler/shape_profiler.cpp
    src/compiler/spec_jit_controller.cpp
    src/compiler/type_checker_impl.cpp
    src/compiler/type_checker_ownership.cpp
    # Issue #1884: C hooks for TypedMutationAudit correlation (non-module)
    src/compiler/typed_mutation_audit_hooks.cpp
    src/compiler/arity_impl.cpp
    # Issue #461: aura_jit_bridge.cpp provides
    # aura_jit_fallback_count_v_read (used by
    # query:jit-fallback-stats in evaluator_primitives_query.cpp).
    # Without this the test_ir link fails with
    # "undefined reference to aura_jit_fallback_count_v_read".
    src/compiler/aura_jit.cpp
    src/compiler/aura_jit_runtime.cpp
    src/compiler/tl_arena_tls.cpp
    src/compiler/runtime_ssot.cpp # g_pair_slots / g_use_arena / g_hash_tables SSOT
    src/compiler/aura_jit_bridge.cpp
    src/compiler/hot_update_registry.cpp # Issue #1956
    src/compiler/aot_host_abi.cpp # Issue #5561
    # Issue #675 follow-up: http_health.cpp provides
    # aura::serve::http::port_from_env (used by
    # evaluator_primitives_security.cpp's
    # (query:security-stats) primitive). Without this
    # the test_ir link fails with "undefined reference
    # to aura::serve::http::port_from_env".
    src/serve/http_health.cpp)

set_source_files_properties(src/core/contract_handler.cpp PROPERTIES COMPILE_FLAGS "${AURA_CONTRACT_INCLUDE_FLAGS}")
set_source_files_properties(src/core/contract_stub.cpp PROPERTIES COMPILE_FLAGS "${AURA_CONTRACT_INCLUDE_FLAGS}")
# Issue #477: production-quality test file — enforce [[nodiscard]],
# unused-parameter, and sign-compare warnings on test_ir.cpp itself.
# The linked-in production sources (aura_test_objects, the per-target
# source list above) keep the lax `aura_test_compile_options` settings.
aura_strict_test_warnings(tests/compiler/test_ir.cpp)
aura_test_compile_options(test_ir)
# Issue #5723: the evaluator sources compiled directly into test_ir include
# lib/rt/hot_prims_core.h root-relative, like the main target and
# aura_test_objects; keep the source root on this target's include path.
target_include_directories(test_ir PRIVATE src src/compiler ${CMAKE_SOURCE_DIR})
target_link_libraries(test_ir PRIVATE stdc++ stdc++exp aura-reflect)

# ── Concurrent model tests ────────────────────────────
# Tests fiber lifecycle, worker scheduling, and eventfd wakeup
add_executable(test_concurrent tests/serve/test_concurrent.cpp)
target_include_directories(test_concurrent PRIVATE src)
target_sources(test_concurrent PRIVATE
    src/compiler/test_concurrent_stubs.cpp # Issue #2858 / #2370: steal + storm TLS stubs
    # #6312 moved non-template typed_audit bodies (apply_proof_goal_truth,
    # capture_aot_hotupdate_audit, ...) out of typed_mutation_audit.h into
    # typed_mutation_audit_hooks.cpp. aura_jit_runtime.cpp / aura_jit_bridge.cpp
    # reference them, and this standalone binary links neither
    # aura_test_objects nor the hooks TU.
    src/compiler/typed_mutation_audit_hooks.cpp
    $<TARGET_OBJECTS:aura_serve_fiber_objects>
    # Issue #195: fiber.cpp has a static initializer that
    # calls aura_set_current_fiber_id_fn (defined in
    # aura_jit_runtime.cpp) to install the per-fiber id
    # hook. Without this dependency, the linker fails with
    # "undefined reference to aura_set_current_fiber_id_fn".
    src/compiler/aura_jit_runtime.cpp
    src/compiler/tl_arena_tls.cpp
    src/compiler/runtime_ssot.cpp # g_pair_slots / g_use_arena / g_hash_tables SSOT
    src/core/simd_kernels.cpp # Issue #6176: runtime_ssot calls simd::fill_zero_bytes
    src/compiler/aura_jit_bridge.cpp
    src/compiler/hot_update_registry.cpp # Issue #1956
    # aura_jit.cpp is the JIT translation unit. Standalone
    # --emit-binary does not call it (#5562).
    # contract_handler.cpp provides the global
    # __tu_has_violation symbol for C++26 contract checks
    # (aura_jit.cpp is built with -fcontracts).
    src/compiler/aura_jit.cpp
    src/core/contract_handler.cpp
    src/core/contract_stub.cpp
    # Stub for aura_jit_prim_dispatch (real one in service.ixx).
    # test_concurrent has no CompilerService context; the stub
    # returns 0 (no primitive found). See
    # src/compiler/aura_jit_prim_dispatch_stub.cpp for details.
    src/compiler/aura_jit_prim_dispatch_stub.cpp
    # Issue #4883: scheduler completion channel integration test.
    src/offload/offload_pool.cpp
    src/offload/offload_service.cpp
    src/offload/offload_quota.cpp
)
set_source_files_properties(src/compiler/aura_jit.cpp PROPERTIES COMPILE_FLAGS "-fno-rtti")
set_source_files_properties(src/compiler/aura_jit_runtime.cpp PROPERTIES COMPILE_FLAGS "-fno-rtti")
target_include_directories(test_concurrent PRIVATE src src/compiler)
target_compile_definitions(test_concurrent PRIVATE AURA_HAVE_LLVM=1)
target_include_directories(test_concurrent PRIVATE ${LLVM_INCLUDE_DIRS})
target_link_libraries(test_concurrent PRIVATE ${llvm_libs})
# Issue #477: test_concurrent.cpp is the main concurrency specification;
# opt the test source itself into strict warnings.
aura_strict_test_warnings(tests/serve/test_concurrent.cpp)
# Debug -O0 does not define _FORTIFY_SOURCE, so glibc write() is not
# __wur and local gate misses CI RelWithDebInfo -Werror=unused-result
# on (void)::write (ci/concurrent). Keep this TU fortified in Debug.
if(NOT CMAKE_BUILD_TYPE MATCHES "RelWithDebInfo|Release|MinSizeRel")
    set_property(SOURCE tests/serve/test_concurrent.cpp APPEND PROPERTY
        COMPILE_OPTIONS "-O1" "-U_FORTIFY_SOURCE" "-D_FORTIFY_SOURCE=2")
endif()
aura_test_compile_options(test_concurrent)
target_link_libraries(test_concurrent PRIVATE pthread)
add_test(NAME concurrent_basic COMMAND ./test_concurrent)

# ── Offload pool core (#4881/#4882) ──────────────────────────
add_executable(test_offload_pool tests/serve/test_offload_pool.cpp
    src/offload/offload_pool.cpp src/offload/offload_quota.cpp
    src/core/fiber_context.cpp)
target_include_directories(test_offload_pool PRIVATE src)
aura_test_compile_options(test_offload_pool)
target_link_libraries(test_offload_pool PRIVATE pthread stdc++exp)
add_test(NAME offload_pool COMMAND ./test_offload_pool)

# ─────────────────────────────────────────────────────────────────
# Test build architecture (Anqi 2026-07-20 "ship in order" + 07:04 directives)
# ─────────────────────────────────────────────────────────────────
#
# Test layout policy (#1958): tests/README.md · tests/domain/README.md
# Legacy inventory / migration waves (#1957): tests/legacy_test_inventory.md
#
# Preferred new ACs live under tests/domain/ (and cases/*.hpp tables).
# tests/issues/ removed (#1957); do not reintroduce per-issue test_issue_N.cpp.
#
# Layers still present:
#   1. Domain suites — tests/domain/test_obs_schema_matrix,
#      test_domain_gates_batch, arena/* (registered below via
#      aura_add_domain_test; resolved via aura_resolve_test_cpp).
#   2. Bundle executables — tests/bundles/test_bundle_<profile>_main.cpp
#      + members from tests/issues/ (link profiles in fixtures/).
#   3. Family batch drivers — domain/arena/*_batch + compiler_core batches
#      (EXCLUDE_FROM_ALL for on-demand ninja).
#   4. aura_test_objects — shared static lib for test link units.
#
# Source resolution (aura_resolve_test_cpp): issues/ → domain/ → tests/.
# Pre-commit soft-nudges new test_issue_*.cpp toward domain/ suites.
# ─────────────────────────────────────────────────────────────────

# Shared object library for test_issue_* binaries.
#
# Why: 40-44 of 55 test_issue_* binaries list the same ~25 .cpp
# source files (ast_impl/type_impl/value_impl + serve/* + parser/*
# + evaluator partition TUs + cache/lowering/ir_executor + type_checker/arity/
# messaging_bridge + ffi_primitives/adt_runtime/lowering_linear_types).
# Pre-Fix #1, each test_issue_* binary compiled these sources
# independently, generating ~1950 MB of duplicated .o files (the
# largest — evaluator partition .o (~12.7 MB) — alone duplicated 45
# times, wasting 544 MB of compile work and ~5 min of CI build time
# on a 2-vCPU runner).
#
# This static lib compiles each source ONCE, links the resulting
# libaura_test_objects.a into every test_issue_* binary. Net effect:
#   - Cold build time: ~75 min → ~25 min on CI 2-core
#   - Object file footprint: 1950 MB → ~80 MB
#   - Incremental build (one .cpp changed): rebuilds only that .o,
#     re-links all binaries that use it
#
# What's NOT in here:
#   - .ixx modules (C++ modules don't share BMIs cleanly across
#     targets in CMake's FILE_SET model; module dep chain is
#     compiled per-binary. This is a known limitation; see
#     https://gitlab.kitware.com/cmake/cmake/-/issues/25845).
#     CMake 4.4+ sharpens this: each module provider gets synthetic
#     BMI-only targets (CMakeFiles/<tgt>@synth_<n>.dir) per compatible
#     usage, because a BMI "cannot be shared between arbitrary import
#     instances" (cmake-cxxmodules(7), CMake 4.5). 4.5 did not remove
#     the need for the producer-keyed launcher below.
#   - aura_jit.cpp / aura_jit_runtime.cpp / aura_jit_bridge.cpp
#     (need -fno-rtti + LLVM; shared via aura_jit_test_objects below)
#   - Per-test observability headers (h-only; not compiled)
#   - LLVM link / AURA_HAVE_LLVM defines (via aura_jit_test_objects)
# Fix #2: shared BMI cache. aura_test_objects emits each .ixx once
# into ${CMAKE_BINARY_DIR}/module_cache/<name>.gcm. Test targets
# (and `aura`) consume the prebuilt BMIs via the symlinks the
# launcher installs in their per-target dirs, eliminating the
# per-binary re-emission that previously made every test_issue_*
# re-compile the full set of .ixx modules.
set(AURA_MODULE_BMI_DIR ${CMAKE_BINARY_DIR}/module_cache)
file(MAKE_DIRECTORY ${AURA_MODULE_BMI_DIR})
# Runtime SSOT SO (kept name libaura_tl_arena.so for DT_NEEDED stability):
# g_tl_arena TLS + g_pair_slots / g_owned_pair_slots_ / g_use_arena /
# g_hash_tables. aura_test_objects + light/full JIT must share one definition
# (x86_64 load-time data resolve; see tl_arena_tls.cpp / runtime_ssot.cpp).
add_library(aura_tl_arena SHARED
    src/compiler/tl_arena_tls.cpp
    src/compiler/runtime_ssot.cpp
    src/core/simd_kernels.cpp # Issue #6176: runtime_ssot calls simd::fill_zero_bytes
)
set_target_properties(aura_tl_arena PROPERTIES
    POSITION_INDEPENDENT_CODE ON
    LIBRARY_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}
    BUILD_RPATH "${CMAKE_BINARY_DIR}"
)
target_include_directories(aura_tl_arena PUBLIC ${CMAKE_SOURCE_DIR}/src)
target_compile_features(aura_tl_arena PUBLIC cxx_std_26)
# Issue #5269: runtime_ssot.cpp now imports std, so scanning is required.
# (Was CXX_SCAN_FOR_MODULES OFF under #5202; the scan cost is two TUs.)
# runtime_ssot.cpp uses std::vector — need libstdc++.
target_link_libraries(aura_tl_arena PUBLIC stdc++)

# P2: SHARED — one libaura_test_objects.so (~tens of MB) instead of
# embedding the 30MB archive into every issue-test binary. Tests
# resolve via BUILD_RPATH=$BUILD_DIR. Static archives allowed dead
# strip of unused .o; shared trades that for disk/link thrash wins.
add_library(aura_test_objects SHARED
    src/core/contract_stub.cpp
    src/core/ast_impl.cpp
    src/core/ast_stability.cpp
    src/core/contract_handler.cpp
    src/core/mutation_impl.cpp
    src/core/type_impl.cpp
    src/core/fiber_context.cpp
    src/compiler/value_impl.cpp
    src/parser/lexer_impl.cpp
    src/parser/parser_impl.cpp
    src/serve/fiber.cpp
    src/serve/worker.cpp
    # Issue #2699 / #2752: unified steal safety transaction (worker Ok path).
    src/serve/steal_safety.cpp
    src/serve/runtime_production_abi.cpp # Issue #2955 production ABI self-check
    src/serve/scheduler.cpp
    src/serve/gc_coordinator.cpp
    src/serve/http_health.cpp
    # Issue #439 / #451: C-linkage shims (non-module)
    # for Fiber::check_gc_safepoint + the
    # (query:orchestration-metrics) primitive.
    src/compiler/fiber_bridge.cpp
    # Issue #1559: present_batch / draw_batch engine.
    # Issue #1980 / Epic #1979: half-block pixel framebuffer.
    ${AURA_EVALUATOR_SOURCE_FILES}
    # package_lint.cpp calls aura::cli::parse_manifest. Same reason as test_ir:
    # this SO needs the definition, and the aura binary already has its own copy.
    src/cli/package_manifest.cpp
    ${AURA_SERVICE_SOURCE_FILES}
    src/compiler/cache_impl.cpp
    src/compiler/lowering_impl.cpp
    src/compiler/ir_executor_impl.cpp
    src/compiler/constant_folding_impl.cpp
    src/compiler/compute_kind_impl.cpp
    src/compiler/hardware_backend_impl.cpp
    src/compiler/query_impl.cpp
    src/compiler/shape_profiler.cpp
    src/compiler/spec_jit_controller.cpp
    src/compiler/type_checker_impl.cpp
    src/compiler/type_checker_ownership.cpp
    # Issue #1884: C hooks for TypedMutationAudit correlation (non-module)
    src/compiler/typed_mutation_audit_hooks.cpp
    # HotUpdateRegistry SSOT in this SO so mold --as-needed cannot leave
    # instance() undefined. Do NOT PUBLIC-link the light JIT archive
    # (its weak aura_reemit_* stubs would bind first and no-op full-JIT tests).
    src/compiler/hot_update_registry.cpp
    src/compiler/aot_host_abi.cpp # Issue #5561
    # CI build-test (x86_64 mold --as-needed): weak bridge-hook stubs so
    # libaura_test_objects.so resolves AuraJIT ctor / run_escape_analysis /
    # aura_cleanup_aot_state / aura_set_long_mutation_scheduler_hook /
    # aura_macro_provenance_repin_on_steal at load time even when the JIT
    # libs are stripped (same class as g_current_fiber_id_fn in
    # runtime_ssot.cpp; JIT strong defs interpose). Table-epoch / live
    # env-frame / linear-fp / FlatHashTable::create live in runtime_ssot.cpp.
    src/compiler/runtime_bridge_stub.cpp
    src/compiler/arity_impl.cpp
    src/compiler/messaging_bridge_impl.cpp
    src/compiler/ffi_primitives_impl.cpp
    src/compiler/adt_runtime_impl.cpp
    src/compiler/lowering_linear_types_impl.cpp
    # Full-tree link-rot closure (lane16, at bda315cef): the evaluator TUs in
    # AURA_EVALUATOR_SOURCE_FILES call the JIT C bridges (aura_1637_*,
    # reemit_*, epoch_invariant_*, aot_*, cross_eval_*, residual_remount_*,
    # tl_arena_*, ... ~160 symbols) whose ONLY strong definitions live in
    # aura_jit.cpp / aura_jit_runtime.cpp / aura_jit_bridge.cpp — none of
    # which this SO compiled. Latent rot the incremental gate never saw
    # (CTest on existing binaries; a full fanout rebuild is the only reveal).
    # runtime_bridge_stub.cpp weak stubs cover a small subset only; the
    # closure is the bridge surface itself, so compile the strong definers
    # here (same set test_ir links; -fno-rtti property for
    # aura_jit_runtime.cpp is already set directory-wide above).
    src/compiler/aura_jit.cpp
    src/compiler/aura_jit_runtime.cpp
    src/compiler/aura_jit_bridge.cpp
    # Issue #4946: in-process evaluation ABI (aura_eval_*). Lives in this
    # shared runtime so an embedder links the evaluator it already drives
    # instead of forking `aura --serve`.
    src/eval/aura_eval.cpp)
set_target_properties(aura_test_objects PROPERTIES
    POSITION_INDEPENDENT_CODE ON
    LIBRARY_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}
    BUILD_RPATH "${CMAKE_BINARY_DIR}"
)
# .cpp impls require .ixx BMIs from the same module set the helper
# wires for each test_issue_* target. Add them here so the shared
# lib can compile its sources standalone. Each module is still
# ALSO re-emitted per-test-binary (CMake FILE_SET doesn't share
# BMIs across targets yet) — this is the duplicate work Fix #2
# (sccache) will eliminate. For now, modules in both places are
# necessary to make aura_test_objects compile.
aura_target_cxx_modules(aura_test_objects WITH_REFLECT WITH_TYPE_CONCEPTS WITH_TEST_STRATEGY)
set_source_files_properties(src/reflect/reflect.ixx PROPERTIES COMPILE_FLAGS "${AURA_REFLECTION_FLAG}")
# Issue #5723: evaluator_primitives_vector.cpp includes lib/rt/hot_prims_core.h
# root-relative, so the shared test objects need the source root too (the main
# target already has it; unit / issue-farm builds compile through this lib).
target_include_directories(aura_test_objects PUBLIC ${CMAKE_SOURCE_DIR}/src ${CMAKE_SOURCE_DIR})
target_compile_features(aura_test_objects PUBLIC cxx_std_26)
aura_test_compile_options(aura_test_objects)
# Issue #273: enforce FlatAST hot-path contracts in issue tests.
target_compile_options(aura_test_objects PRIVATE $<$<COMPILE_LANGUAGE:CXX>:${AURA_CONTRACT_FLAG}>)
# PUBLIC aura_tl_arena: DT_NEEDED so x86_64 resolves g_tl_arena at load.
target_link_libraries(aura_test_objects PUBLIC stdc++ stdc++exp aura-reflect aura_tl_arena)
# Production binary also compiles aura_jit_runtime.cpp (no longer defines g_tl_arena).
target_link_libraries(aura PRIVATE aura_tl_arena)

# Issue #4946: aura::eval — the in-process evaluation ABI (src/eval/aura_eval.h).
# A host links this to run Aura source in its own process:
#   target_link_libraries(my_app PRIVATE aura::eval)
#   aura_eval_session* s = aura_eval_session_create("app");
# The C entry points live in the shared runtime library aura::eval points at
# (libaura_test_objects.so, i.e. the evaluated runtime the test suite drives);
# that library is not installed yet, so aura::eval is a build-tree target.
# Migrating it behind a dedicated production .so means one more compile of the
# whole evaluator graph — that split is not part of #4946.
add_library(aura_eval INTERFACE)
add_library(aura::eval ALIAS aura_eval)
target_link_libraries(aura_eval INTERFACE aura_test_objects)
target_include_directories(aura_eval INTERFACE ${CMAKE_CURRENT_SOURCE_DIR}/src)
install(FILES src/eval/aura_eval.h
    DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/aura/eval COMPONENT aura_core)

# Shared LLVM JIT objects for issue tests (and similar binaries).
# Previously every aura_domain_test_link_llvm_jit() consumer recompiled
# aura_jit{,_runtime,_bridge}.cpp under its own CMakeFiles/<target>.dir/
# tree. With 100+ issue tests that means 100+ concurrent GCC module
# dyndep scans of the same TUs — CI has hit:
#   fatal error: when writing output to ...aura_jit_bridge.cpp.o.ddi.i:
#   Invalid argument
# Compiling once into aura_jit_test_objects eliminates that storm
# (same pattern as aura_test_objects for non-JIT sources).
# -fno-rtti is required by LLVM headers; applied once on this target.
if(LLVM_FOUND)
    # Issue #1527: self-contained JIT test archive —
    #   aura_jit.cpp needs aura_jit_prim_dispatch (weak stub) and
    #   handle_contract_violation (contract_handler) so minimal
    #   unit tests (e.g. test_issue_1477) link without service.ixx.
    # Do NOT add aura_jit_bridge_stub.cpp here — real bridge is already
    # in the library (duplicate symbols). Issue #3343: production / full
    # JIT binaries must resolve strong aura_jit_ir_typed_entry_commit_readiness_ok
    # (and linear elision / post-mutate enforce), not the light-link stub.
    # P2: SHARED so LLVM is mapped once (~50–70MB .so) instead of
    # baked into each full-JIT test binary.
    add_library(aura_jit_test_objects SHARED
        src/compiler/aura_jit.cpp
        src/compiler/aura_jit_runtime.cpp
        src/compiler/aura_jit_bridge.cpp
        # HotUpdateRegistry lives in aura_test_objects (SSOT). Do not
        # compile it here — a second copy would ODR-clash with the
        # test-objects SO. Light/full JIT resolve instance() from
        # libaura_test_objects.so.
        src/compiler/aura_jit_prim_dispatch_stub.cpp
        src/core/contract_handler.cpp
        src/core/contract_stub.cpp
    )
    set_target_properties(aura_jit_test_objects PROPERTIES
        POSITION_INDEPENDENT_CODE ON
        LIBRARY_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}
        BUILD_RPATH "${CMAKE_BINARY_DIR}"
    )
    target_include_directories(aura_jit_test_objects PUBLIC
        ${CMAKE_SOURCE_DIR}/src
        ${CMAKE_SOURCE_DIR}/src/compiler
        ${LLVM_INCLUDE_DIRS}
    )
    target_compile_definitions(aura_jit_test_objects PUBLIC AURA_HAVE_LLVM=1)
    target_compile_features(aura_jit_test_objects PUBLIC cxx_std_26)
    aura_test_compile_options(aura_jit_test_objects)
    # Issue #1527: C++26 contracts for aura_jit.cpp pre/post + handlers.
    target_compile_options(aura_jit_test_objects PRIVATE ${AURA_CONTRACT_FLAG})
    set_source_files_properties(
        src/core/contract_handler.cpp
        src/core/contract_stub.cpp
        PROPERTIES COMPILE_FLAGS "${AURA_CONTRACT_INCLUDE_FLAGS}")
    # -fno-rtti only on LLVM-facing TUs. Do NOT put it on the whole
    # target: aura_jit_bridge.cpp does `import std`, and GCC 16 module
    # BMIs encode the dialect (C++26/contracts vs C++26/no-rtti/contracts).
    # A target-wide -fno-rtti makes bridge fail to load std.gcm.
    set_source_files_properties(
        src/compiler/aura_jit.cpp
        src/compiler/aura_jit_runtime.cpp
        PROPERTIES COMPILE_FLAGS "-fno-rtti ${AURA_CONTRACT_FLAG}")
    # g_tl_arena SSOT (removed from aura_jit_runtime.cpp).
    target_link_libraries(aura_jit_test_objects PUBLIC ${llvm_libs} ${CMAKE_DL_LIBS} aura_tl_arena)
endif()

# Light JIT/ABI objects for issue tests that do NOT need real LLVM OrcJIT.
# ~99% of aura_issue_test targets only pull CompilerService / AOT bridge
# symbols via aura_test_objects; linking full aura_jit_test_objects (PUBLIC
# llvm_libs) balloons each binary to ~70MB and drives ~19GB of build/
# test_* disk. Light profile reuses the same sources as tests/bundles light
# extras: aura_jit.cpp without AURA_HAVE_LLVM + bridge stub + runtime +
# HotUpdateRegistry — no PUBLIC LLVM, median binary drops to ~MB scale.
#
# Prefer aura_domain_test_link_light() (default for non-JIT issue tests).
# Keep aura_domain_test_link_llvm_jit() only for targets that exercise real
# OrcJIT / SpecJIT paths (see
# cmake/domain_tests_need_full_llvm.txt or tests/README.md · link profiles).
# P2: SHARED — one light ABI .so for all non-JIT issue tests.
add_library(aura_jit_light_test_objects SHARED
    src/compiler/aura_jit.cpp
    src/compiler/aura_jit_runtime.cpp
    src/compiler/aura_jit_bridge_stub.cpp
    src/compiler/aura_jit_prim_dispatch_stub.cpp
    src/core/contract_handler.cpp
    src/core/contract_stub.cpp
)
set_target_properties(aura_jit_light_test_objects PROPERTIES
    POSITION_INDEPENDENT_CODE ON
    LIBRARY_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}
    BUILD_RPATH "${CMAKE_BINARY_DIR}"
)
target_include_directories(aura_jit_light_test_objects PUBLIC
    ${CMAKE_SOURCE_DIR}/src
    ${CMAKE_SOURCE_DIR}/src/compiler
)
# Explicitly no AURA_HAVE_LLVM — aura_jit.cpp uses the #else stubs.
target_compile_features(aura_jit_light_test_objects PUBLIC cxx_std_26)
aura_test_compile_options(aura_jit_light_test_objects)
target_compile_options(aura_jit_light_test_objects PRIVATE ${AURA_CONTRACT_FLAG})
set_source_files_properties(
    src/core/contract_handler.cpp
    src/core/contract_stub.cpp
    PROPERTIES COMPILE_FLAGS "${AURA_CONTRACT_INCLUDE_FLAGS}")
# -fno-rtti only on aura_jit TUs that match the full JIT archive dialect
# when LLVM headers are present; light path has no LLVM headers, but keep
# the flag for consistent ABI with light bundle objects.
set_source_files_properties(
    src/compiler/aura_jit.cpp
    src/compiler/aura_jit_runtime.cpp
    PROPERTIES COMPILE_FLAGS "-fno-rtti ${AURA_CONTRACT_FLAG}")
# g_tl_arena SSOT (removed from aura_jit_runtime.cpp).
target_link_libraries(aura_jit_light_test_objects PUBLIC ${CMAKE_DL_LIBS} aura_tl_arena)
# Do NOT PUBLIC-link light from aura_test_objects. Light's weak
# aura_reemit_* stubs would sit first in DT_NEEDED and bind before
# the full-JIT strong defs (split-brain: set_reemit_candidate_fn
# from full JIT, aura_reemit_aot_for_dirty from the stub that
# returns 0). HotUpdateRegistry lives in aura_test_objects; tests
# that need light/full JIT must link those SOs themselves.

# Phase 2 dedup helper (definition placed early so it precedes all
# test_issue_* and pilot calls in this file). See also the pilots section
# comment for history.
#
# Fix #1 refactor: the helper used to inline `target_sources(PRIVATE ...)
# ast_impl/type_impl/value_impl` into every test_issue_* target. This
# caused each target to compile those sources independently. Now they
# come from the aura_test_objects static lib (see above), so the helper
# only wires modules + the per-test sources a few callers still need
# (observability headers; JIT is aura_jit_test_objects).
function(aura_add_domain_test NAME)
    # Source resolution: issues/ → domain/ → domain/<theme>/ → tests/
    # (see aura_resolve_test_cpp in cmake/AuraTest.cmake).
    # Policy: tests/README.md (#1958) · domain/arena pilot (#1959)
    # Inventory: tests/legacy_test_inventory.md (#1957)
    aura_resolve_test_cpp(${NAME} _aura_test_src)
    add_executable(${NAME} ${_aura_test_src})
    # tests/ for test_harness.hpp and domain/cases/* includes
    target_include_directories(${NAME} PRIVATE src tests)
    # Source-cite ACs (e.g. #2340/#2360/#2342 wave) resolve repo-root
    # relative paths via AURA_SOURCE_DIR (std::filesystem::path(AURA_SOURCE_DIR)
    # / "src/..."). Define it for every issue test target so those
    # ACs compile regardless of build dir location.
    target_compile_definitions(${NAME} PRIVATE AURA_SOURCE_DIR="${CMAKE_SOURCE_DIR}"
                                               AURA_ALLOW_IR_SOA_SINGLE_MARK=1)
    # Fix #2: no FILE_SET .ixx here. The prebuilt BMIs in
    # AURA_MODULE_BMI_DIR (built by aura_test_objects) are made
    # visible in the per-target dir via the launcher-installed
    # symlinks, so test_issue_* binaries can `import` modules
    # without re-compiling the .ixx themselves.
    aura_test_compile_options(${NAME})
    # Fix #1: link the shared test object lib (P2: .so, not .a).
    # BUILD_RPATH so ctest/ninja runs find libaura_*.so in build/.
    target_link_libraries(${NAME} PRIVATE aura_test_objects pthread stdc++ stdc++exp aura-reflect)
    set_target_properties(${NAME} PROPERTIES
        BUILD_RPATH "${CMAKE_BINARY_DIR}"
        INSTALL_RPATH "$ORIGIN"
    )
    add_test(NAME ${NAME}_verification COMMAND ./${NAME})
    # Issue #871: 减法原则 — CTest LABELS for fast filtering.
    # Each issue test gets the "issue" label so that
    # `ctest -L issue` runs ALL issue_* tests; CTest LABELS
    # must be set on the test (via set_tests_properties) — not
    # on the target — to be picked up by `ctest --print-labels`
    # and `ctest -L <label>` filtering. Bundle-specific labels
    # (light / jit / fiber) can be added per-call as a third
    # arg: aura_add_domain_test(test_issue_N "" bundle_name).
    set_tests_properties(${NAME}_verification PROPERTIES LABELS "issue")
endfunction()

# Issue #115 verification tests (criterion #1 multi-core speedup
# + criterion #3 long-running stability). Standalone binary so it
# can be run independently of test_concurrent's other suites.
# Phase 2 pilot-43: converted using early helper. Light serve-only (4 files; helper base + small delta for include and serve sources).


# Issue #184 verification: MutationBoundaryGuard RAII + atomic
# defuse_version_ + Fiber + Mutation Concurrency Safety. Cycle 1
# scope: single-threaded verification that the guard wraps the
# mutation effect correctly, RAII releases the lock on every exit
# path (success, parse error, type error), and defuse_version_ is
# monotonic under typed_mutate. Cycles 2-5 will extend with
# multi-threaded smoke, fiber yield integration, and stress tests.

# Issue #138 verification: incremental dirty propagation and
# fine-grained type checking for EDSL mutations. The work was
# completed across earlier sub-issues (#97, #98, #107, #32b,
# #72). This binary verifies the infrastructure works end-to-end:
#   - FlatAST dirty-bit tracking (mark_dirty, has_dirty_subtree,
#     clear_all_dirty, is_dirty)
#   - mark_dirty_upward propagation from mutate primitives
#   - TypeChecker incremental cache (cache_hits, cache_misses,
#     stale_cache with TYPE_VAR validation)
#   - Stress test: 100 mutate+typecheck cycles
#   - Performance: incremental vs full typecheck cache behavior
add_executable(test_gc_evaluator_integration tests/core/test_gc_evaluator_integration.cpp)
# Issue #278 follow-up: pre-existing build fix. Without this
# FILE_SET, the C++ module scanner produces empty modmap files
# (e.g. `ast_impl.cpp.o.modmap` has only `$root .`), causing
# "unknown compiled module interface" errors for every source
# that uses `module aura.core.ast;` etc. Same set as test_ir
# (line ~249). The launcher then symlinks the aura_test_objects
# BMIs into this per-target dir, so the actual compilation
# succeeds.
aura_target_cxx_modules(test_gc_evaluator_integration WITH_REFLECT WITH_TYPE_CONCEPTS)
set_source_files_properties(src/reflect/reflect.ixx PROPERTIES COMPILE_FLAGS "${AURA_REFLECTION_FLAG}")
# Issue #5723: this target compiles the evaluator sources directly; the
# vector primitives include lib/rt/hot_prims_core.h root-relative.
target_include_directories(test_gc_evaluator_integration PRIVATE src ${CMAKE_SOURCE_DIR})
target_sources(test_gc_evaluator_integration PRIVATE
    src/core/mutation_impl.cpp
    src/serve/fiber.cpp
    src/serve/worker.cpp
    src/serve/steal_safety.cpp
    src/serve/runtime_production_abi.cpp # Issue #2955
    src/serve/scheduler.cpp
    src/serve/gc_coordinator.cpp
    src/exec/execution_adapter.cpp
    src/exec/combinators.cpp
    src/core/ast_impl.cpp
    src/core/ast_stability.cpp
    src/core/type_impl.cpp
    src/core/fiber_context.cpp
    src/parser/lexer_impl.cpp src/parser/parser_impl.cpp
    src/compiler/value_impl.cpp
    ${AURA_EVALUATOR_SOURCE_FILES}
    # package_lint.cpp calls aura::cli::parse_manifest. Same reason as test_ir.
    src/cli/package_manifest.cpp
    ${AURA_SERVICE_SOURCE_FILES}
    src/compiler/ffi_primitives_impl.cpp
    src/compiler/adt_runtime_impl.cpp  # ADT extraction (FFI pattern, hygiene 3.2)
    src/compiler/lowering_linear_types_impl.cpp
    src/compiler/cache_impl.cpp
    src/compiler/lowering_impl.cpp
    src/compiler/ir_executor_impl.cpp
    src/compiler/constant_folding_impl.cpp
    src/compiler/compute_kind_impl.cpp
    src/compiler/hardware_backend_impl.cpp
    src/compiler/query_impl.cpp
    src/compiler/shape_profiler.cpp
    src/compiler/spec_jit_controller.cpp
    src/compiler/type_checker_impl.cpp
    src/compiler/type_checker_ownership.cpp
    # Issue #1884: C hooks for TypedMutationAudit correlation (non-module)
    src/compiler/typed_mutation_audit_hooks.cpp
    src/compiler/arity_impl.cpp
    src/compiler/messaging_bridge_impl.cpp
    # Issue #675 follow-up: http_health.cpp provides
    # aura::serve::http::port_from_env (used by
    # evaluator_primitives_security.cpp's
    # (query:security-stats) primitive). Without this
    # the test_gc_evaluator_integration link fails
    # with "undefined reference to
    # aura::serve::http::port_from_env".
    src/serve/http_health.cpp
    src/compiler/aot_host_abi.cpp # Issue #5561: unconditional, not only under LLVM
)
aura_test_compile_options(test_gc_evaluator_integration)
# Issue #278 follow-up: pre-existing build fix. The C++26 contract
# violation handler (`__tu_has_violation`) lives in contract_handler.cpp
# and was missing from the test_gc_evaluator_integration sources. Same
# pattern as test_shape / test_spec_jit / test_jit_metrics.
target_sources(test_gc_evaluator_integration PRIVATE src/core/contract_handler.cpp src/core/contract_stub.cpp)
set_source_files_properties(src/core/contract_handler.cpp PROPERTIES COMPILE_FLAGS "${AURA_CONTRACT_INCLUDE_FLAGS}")
set_source_files_properties(src/core/contract_stub.cpp PROPERTIES COMPILE_FLAGS "${AURA_CONTRACT_INCLUDE_FLAGS}")
target_link_libraries(test_gc_evaluator_integration PRIVATE pthread stdc++ stdc++exp aura-reflect)
add_test(NAME gc_evaluator_integration COMMAND ./test_gc_evaluator_integration)

# Issue #5041: key-by-key tests of the REPL line editor's state machine.
# Header-only core, no modules: the test compiles in seconds and needs no
# terminal.
add_executable(test_linenoise_core tests/core/test_linenoise_core.cpp)
aura_test_compile_options(test_linenoise_core)
target_include_directories(test_linenoise_core PRIVATE src)
add_test(NAME linenoise_core COMMAND ./test_linenoise_core)

# Issue #5701: src/core/crypto against FIPS 180-4 / RFC 4231 / RFC 7914 /
# RFC 5869 / RFC 8032 vectors. Standalone (no modules). The _san twin runs
# the same vectors under ASan + UBSan (any report aborts the test).
add_executable(test_crypto_vectors tests/core/test_crypto_vectors.cpp src/core/crypto.cpp)
aura_test_compile_options(test_crypto_vectors)
target_include_directories(test_crypto_vectors PRIVATE src)
add_test(NAME crypto_vectors COMMAND ./test_crypto_vectors)
add_executable(test_crypto_vectors_san tests/core/test_crypto_vectors.cpp src/core/crypto.cpp)
aura_test_compile_options(test_crypto_vectors_san)
target_include_directories(test_crypto_vectors_san PRIVATE src)
set(_aura_crypto_san -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer)
target_compile_options(test_crypto_vectors_san PRIVATE ${_aura_crypto_san})
target_link_options(test_crypto_vectors_san PRIVATE ${_aura_crypto_san})
add_test(NAME crypto_vectors_san COMMAND ./test_crypto_vectors_san)

# Link JIT for test_gc_evaluator_integration when LLVM is available
if(LLVM_FOUND)
    target_sources(test_gc_evaluator_integration PRIVATE
        src/compiler/aura_jit.cpp
        src/compiler/aura_jit_runtime.cpp
        src/compiler/tl_arena_tls.cpp
        src/compiler/runtime_ssot.cpp
        src/compiler/aura_jit_bridge.cpp
        src/compiler/hot_update_registry.cpp)
    # Issue #278 follow-up: aura_jit_prim_dispatch lives in
    # service.ixx (which IS in our FILE_SET above) — no stub
    # needed, unlike test_concurrent / test_spec_jit which don't
    # compile service.ixx.
    target_include_directories(test_gc_evaluator_integration PRIVATE ${LLVM_INCLUDE_DIRS})
    set_source_files_properties(src/compiler/aura_jit.cpp PROPERTIES COMPILE_FLAGS "-fno-rtti")
    set_source_files_properties(src/compiler/aura_jit_runtime.cpp PROPERTIES COMPILE_FLAGS "-fno-rtti")
    target_link_libraries(test_gc_evaluator_integration PRIVATE ${llvm_libs})
    target_compile_definitions(test_gc_evaluator_integration PRIVATE AURA_HAVE_LLVM=1)
endif()

# ── C++26 contracts test ─────────────────────────────────
# Verifies that the C++26 `pre`/`post`/`contract_assert` machinery is
# actually enforced at runtime. Two phases:
#   1. test_contracts holds — pre-condition holds, no violation (exit 0)
#   2. test_contracts fires — pre-condition violated, handler fires (exit 42)
add_executable(test_contracts tests/compiler/test_contracts.cpp)
set_source_files_properties(tests/compiler/test_contracts.cpp PROPERTIES COMPILE_FLAGS "-include contracts")
target_compile_options(test_contracts PRIVATE -fcontracts)
# Issue #4717: contract_handler.cpp includes core/cpp26_contract_stats.h, whose
# sharded-counter include is spelled "core/sharded_counter.h". Every other test
# target gets `src` from aura_add_test / its own target_include_directories;
# this bespoke target had none, so the module scan (and the build) failed with
# "core/sharded_counter.h: No such file or directory".
target_include_directories(test_contracts PRIVATE src)
# Issue #477: contract test is small + production-quality; opt into strict
# warnings for the test source itself.
aura_strict_test_warnings(tests/compiler/test_contracts.cpp)
# Issue #278 follow-up: pre-existing build fix. contract_handler.cpp
# provides `handle_contract_violation` for C++26 contract checks.
target_sources(test_contracts PRIVATE src/core/contract_handler.cpp)
set_source_files_properties(src/core/contract_handler.cpp PROPERTIES COMPILE_FLAGS "${AURA_CONTRACT_INCLUDE_FLAGS}")
add_test(NAME contracts_holds
         COMMAND test_contracts holds)
add_test(NAME contracts_fires
         COMMAND test_contracts fires)
# `fires` is expected to exit with non-zero (handler _Exits 42).
# Mark success when the violation handler message is printed.
set_tests_properties(contracts_fires PROPERTIES
    PASS_REGULAR_EXPRESSION "test_handler: contract violation"
    FAIL_REGULAR_EXPRESSION "FAIL:")


# ── EDSL IR cache V2 test (Phase 2) ───────────────────────
# Verifies the FNV-1a source-hash function used by ir_cache_v2_.
# Full integration is covered by tests/edsl_ir_cache_test.aura
# (see tests/run-tests.sh).
add_executable(test_ir_cache_v2 tests/reflect/test_ir_cache_v2.cpp)
add_test(NAME ir_cache_v2_fnv1a
         COMMAND test_ir_cache_v2)

# Link JIT for test_ir when LLVM is available (service.ixx references JIT types)
if(LLVM_FOUND)
    # aura_jit_runtime.cpp (+ tl_arena_tls.cpp) already in base test_ir sources.
    target_sources(test_ir PRIVATE src/compiler/aura_jit.cpp src/compiler/aura_jit_runtime.cpp)
    target_include_directories(test_ir PRIVATE ${LLVM_INCLUDE_DIRS})
    set_source_files_properties(src/compiler/aura_jit.cpp PROPERTIES COMPILE_FLAGS "-fno-rtti")
    set_source_files_properties(src/compiler/aura_jit_runtime.cpp PROPERTIES COMPILE_FLAGS "-fno-rtti")
    target_link_libraries(test_ir PRIVATE ${llvm_libs})
    target_compile_definitions(test_ir PRIVATE AURA_HAVE_LLVM=1)
    # ORC JIT resolves aura_jit_frame_enter/leave and aura_pair_roots_*
    # from the process symbol table; without -rdynamic the sanitizer
    # test_ir builds fail with "Symbols not found".
    target_link_options(test_ir PRIVATE -rdynamic)
endif()

add_test(NAME ir_basic COMMAND ./test_ir
    WORKING_DIRECTORY ${CMAKE_BINARY_DIR})

# Phase-2 empty root stubs (test_fiber / test_mutation / test_observability /
# test_persist) removed — coverage lives in core/arena + serve/gc + orch test suites
# (see tests/root_test_classification.md Wave 0, scripts/tools/classify_root_tests.py).

# IR mode tests via --ir flag
macro(IRT N I E)
    add_test(NAME ir_${N}
        COMMAND sh -c "test \"\$(printf '${I}' | ./aura --ir)\" = ${E}"
        WORKING_DIRECTORY ${CMAKE_BINARY_DIR})
endmacro()
IRT(int_42 42 42)
IRT(add_1_2 "(+ 1 2)" 3)
IRT(mul_2_3 "(* 2 3)" 6)
IRT(if_true "(if 1 42 0)" 42)
IRT(if_false "(if 0 0 99)" 99)
IRT(let_x "(let ((x 10)) x)" 10)
IRT(lambda_call "((lambda (x) (* x 2)) 5)" 10)
IRT(lambda_closure "(let ((x 10)) ((lambda (y) (+ x y)) 5))" 15)

# ── CLI mode tests ─────────────────────────────────────────────
# Query: node-type Call on (+ 1 2) → 1 call node
add_test(NAME cli_query_call
    COMMAND sh -c "printf '(+ 1 2)' | ./aura --query '(node-type Call)' | grep -q '1 matches'"
    WORKING_DIRECTORY ${CMAKE_BINARY_DIR})

# Query: (callee "+") on (+ 1 2) → 1 match
add_test(NAME cli_query_callee
    COMMAND sh -c "printf '(+ 1 2)' | ./aura --query '(callee \"+\")' | grep -q '1 matches'"
    WORKING_DIRECTORY ${CMAKE_BINARY_DIR})

# Query-and-fix: replace LiteralInt with 99 → should succeed
add_test(NAME cli_query_and_fix
    COMMAND sh -c "printf '(+ 1 2)' | ./aura --query-and-fix '(node-type LiteralInt)' '(LiteralInt 99)' | grep -q 'applied=true'"
    WORKING_DIRECTORY ${CMAKE_BINARY_DIR})

# Auto-fix: runs optimizations on (+ 1 2)
add_test(NAME cli_auto_fix
    COMMAND sh -c "printf '(+ 1 2)' | timeout 10 ./aura --auto-fix | grep -q 'auto-fix'"
    WORKING_DIRECTORY ${CMAKE_BINARY_DIR})

# Serve mode: error detection on unbound variable
add_test(NAME cli_serve_error COMMAND sh -c "printf '(+ x 1)' | timeout 5 ./aura --serve | grep -q -F 'kind'" WORKING_DIRECTORY ${CMAKE_BINARY_DIR})

# Serve mode: ok result on valid code
add_test(NAME cli_serve_ok COMMAND sh -c "printf '(+ 1 2)' | timeout 5 ./aura --serve | grep -q -F 'ok'" WORKING_DIRECTORY ${CMAKE_BINARY_DIR})

# ── TypeChecker tests (L6.x) ──────────────────────────────────
add_test(NAME tc_int
    COMMAND sh -c "printf '42' | timeout 5 ./aura --typecheck | grep -q 'type: Int'"
    WORKING_DIRECTORY ${CMAKE_BINARY_DIR})
add_test(NAME tc_lambda
    COMMAND sh -c "printf '(lambda (x) x)' | timeout 5 ./aura --typecheck | grep -q -e '->'"
    WORKING_DIRECTORY ${CMAKE_BINARY_DIR})
add_test(NAME tc_let
    COMMAND sh -c "printf '(let ((x 10)) x)' | timeout 5 ./aura --typecheck | grep -q 'type: Int'"
    WORKING_DIRECTORY ${CMAKE_BINARY_DIR})


# ── Shape profiler tests (Phase 1, #53) ─────────────────────
add_executable(test_shape tests/compiler/test_shape.cpp src/compiler/shape_profiler.cpp)
target_include_directories(test_shape PRIVATE src)
# Issue #5518 follow-up: runtime_ssot.cpp (compiled into this standalone
# target below) now references g_tl_arena / tl_arena_alloc for pair-id
# recycling. The TLS/SSOT globals live in libaura_tl_arena.so, but
# tl_arena_alloc itself is in aura_jit_runtime.cpp, so the hand-picked
# closure cannot link them on its own. Same rot test_spec_jit hit (#3868):
# link the full shared test-objects lib — in-target strong defs preempt
# it and it fills every remaining undefined symbol.
target_link_libraries(test_shape PRIVATE stdc++ aura_test_objects)
# Issue #278 follow-up: pre-existing build fix. shape_profiler.cpp
# uses C++26 contracts whose violation handler is in
# contract_handler.cpp. Without this, the link fails with
# `undefined reference to handle_contract_violation`. Same pattern
# as test_jit_metrics (line ~695).
# Issue #2433 follow-up: shape_profiler's storm-active hook
# (aura_hot_update_set_shape_storm_active) lives in runtime_ssot.cpp —
# the standalone link broke when #2433 added the call. Surfaced by the
# #3868 full-tree rebuild.
target_sources(test_shape PRIVATE src/core/contract_handler.cpp src/compiler/runtime_ssot.cpp src/core/simd_kernels.cpp src/compiler/test_concurrent_stubs.cpp)
set_source_files_properties(src/core/contract_handler.cpp PROPERTIES COMPILE_FLAGS "${AURA_CONTRACT_INCLUDE_FLAGS}")
add_test(NAME test_shape COMMAND test_shape
    WORKING_DIRECTORY ${CMAKE_BINARY_DIR})

# Issue #2141: ShapeProfiler shared_mutex multi-fiber concurrency.
add_executable(test_shape_profiler_concurrency
    tests/compiler/test_shape_profiler_concurrency.cpp
    src/compiler/shape_profiler.cpp)
target_include_directories(test_shape_profiler_concurrency PRIVATE src tests)
target_link_libraries(test_shape_profiler_concurrency PRIVATE stdc++ pthread)
target_sources(test_shape_profiler_concurrency PRIVATE src/core/contract_handler.cpp src/compiler/test_concurrent_stubs.cpp)
add_test(NAME test_shape_profiler_concurrency COMMAND test_shape_profiler_concurrency
    WORKING_DIRECTORY ${CMAKE_BINARY_DIR})

# ── Speculative JIT tests (Phase 2, #53) ─────────────────────
add_executable(test_spec_jit tests/compiler/test_spec_jit.cpp
    src/compiler/spec_jit_controller.cpp
    src/compiler/shape_profiler.cpp)
target_include_directories(test_spec_jit PRIVATE src)
# Issue #2433-era rot, surfaced by the #3868 full-tree rebuild: the
# hand-picked subset closure of this light target cannot be kept in
# sync with the typed_audit / hot_update / fiber SSOT web. Link the
# full shared lib — in-target strong defs preempt it, the .so fills
# every remaining undefined.
target_link_libraries(test_spec_jit PRIVATE stdc++ aura_test_objects)
# Issue #278 follow-up: same contract_handler link fix as test_shape.
# Issue #2433 follow-up: same runtime_ssot link fix as test_shape —
# shape_profiler.cpp references aura_hot_update_set_shape_storm_active.
target_sources(test_spec_jit PRIVATE src/core/contract_handler.cpp src/compiler/runtime_ssot.cpp src/core/simd_kernels.cpp)
set_source_files_properties(src/core/contract_handler.cpp PROPERTIES COMPILE_FLAGS "${AURA_CONTRACT_INCLUDE_FLAGS}")
# Issue #278 follow-up: spec_jit_controller.cpp calls
# AuraJIT::unhandled_opcode_count_for_function, which lives in
# aura_jit.cpp. Link the JIT sources when LLVM is available
# (same pattern as test_gc_evaluator_integration / test_ir).
if(LLVM_FOUND)
    target_sources(test_spec_jit PRIVATE src/compiler/aura_jit.cpp src/compiler/aura_jit_runtime.cpp
                   src/compiler/aura_jit_bridge_stub.cpp src/compiler/tl_arena_tls.cpp
                   src/compiler/runtime_ssot.cpp)
    # Issue #278 follow-up: aura_jit.cpp references
    # aura_jit_prim_dispatch which lives in service.ixx. The
    # per-test binary can't import service.ixx cleanly (the
    # module is tied to CompilerService), so use the stub.
    # See test_concurrent's identical pattern (~line 350).
    target_sources(test_spec_jit PRIVATE src/compiler/aura_jit_prim_dispatch_stub.cpp)
    target_include_directories(test_spec_jit PRIVATE ${LLVM_INCLUDE_DIRS})
    set_source_files_properties(src/compiler/aura_jit.cpp PROPERTIES COMPILE_FLAGS "-fno-rtti")
    set_source_files_properties(src/compiler/aura_jit_runtime.cpp PROPERTIES COMPILE_FLAGS "-fno-rtti")
    target_link_libraries(test_spec_jit PRIVATE ${llvm_libs})
    target_compile_definitions(test_spec_jit PRIVATE AURA_HAVE_LLVM=1)
endif()
add_test(NAME test_spec_jit COMMAND test_spec_jit
    WORKING_DIRECTORY ${CMAKE_BINARY_DIR})

# ── JIT metrics tests (Issue #114) ─────────────────────
# Verifies the AuraJIT::Metrics struct (default state, atomic
# concurrent increments, format() output, edge cases). Doesn't
# need a full LLVM stack — exercises the counter paths directly.
add_executable(test_jit_metrics tests/compiler/test_jit_metrics.cpp
    tests/compiler/test_jit_metrics_stub.cpp
    src/compiler/aura_jit.cpp
    src/compiler/aura_jit_runtime.cpp
    src/compiler/aura_jit_bridge_stub.cpp
    src/compiler/tl_arena_tls.cpp
    src/compiler/runtime_ssot.cpp
    src/core/simd_kernels.cpp # Issue #6176: runtime_ssot calls simd::fill_zero_bytes
    src/compiler/hot_update_registry.cpp)
target_include_directories(test_jit_metrics PRIVATE src)
set_source_files_properties(src/compiler/aura_jit.cpp PROPERTIES COMPILE_FLAGS "-fno-rtti")
set_source_files_properties(src/compiler/aura_jit_runtime.cpp PROPERTIES COMPILE_FLAGS "-fno-rtti")
set_source_files_properties(src/core/contract_handler.cpp PROPERTIES COMPILE_FLAGS "${AURA_CONTRACT_INCLUDE_FLAGS}")
set_source_files_properties(src/core/contract_stub.cpp PROPERTIES COMPILE_FLAGS "${AURA_CONTRACT_INCLUDE_FLAGS}")
target_sources(test_jit_metrics PRIVATE src/core/contract_handler.cpp)
# Same #3868-surfaced rot as test_spec_jit: full shared-lib link
# closes the typed_audit / hot_update / fiber symbol web.
target_link_libraries(test_jit_metrics PRIVATE stdc++ stdc++exp pthread aura-reflect aura_test_objects)
if(LLVM_FOUND)
    target_include_directories(test_jit_metrics PRIVATE ${LLVM_INCLUDE_DIRS})
    target_link_libraries(test_jit_metrics PRIVATE ${llvm_libs})
    target_compile_definitions(test_jit_metrics PRIVATE AURA_HAVE_LLVM=1)
endif()
add_test(NAME jit_metrics COMMAND test_jit_metrics
    WORKING_DIRECTORY ${CMAKE_BINARY_DIR})

# ── JIT concurrent compile stress tests (Issue #114) ─────────
# Verifies the per-function compile cache and metrics counters
# under concurrent access. Doesn't need a full LLVM stack —
# exercises the counter paths directly.
add_executable(test_jit_concurrent_compile tests/compiler/test_jit_concurrent_compile.cpp
    tests/compiler/test_jit_metrics_stub.cpp
    src/compiler/aura_jit.cpp
    src/compiler/aura_jit_runtime.cpp
    src/compiler/aura_jit_bridge_stub.cpp
    src/compiler/tl_arena_tls.cpp
    src/core/simd_kernels.cpp # Issue #6176: test_simd_kernels links the real kernels
    # Issue #4128 asan-build: weak stubs for the C bridges the JIT TUs
    # (compiled into aura_test_objects) reference — no-arena /
    # no-principal fallbacks, overridden by the strong definitions in
    # the same library.
    src/compiler/test_concurrent_stubs.cpp)
target_include_directories(test_jit_concurrent_compile PRIVATE src)
# Issue #4128 asan-build: link the shared test-objects library (same as
# test_jit_metrics above) so the C bridges these TUs reference resolve
# against their strong definitions; the weak stubs in
# test_concurrent_stubs.cpp stay as fallback for any not covered there.
target_link_libraries(test_jit_concurrent_compile PRIVATE aura_test_objects)
set_source_files_properties(src/compiler/aura_jit.cpp PROPERTIES COMPILE_FLAGS "-fno-rtti")
set_source_files_properties(src/compiler/aura_jit_runtime.cpp PROPERTIES COMPILE_FLAGS "-fno-rtti")
set_source_files_properties(src/core/contract_handler.cpp PROPERTIES COMPILE_FLAGS "${AURA_CONTRACT_INCLUDE_FLAGS}")
set_source_files_properties(src/core/contract_stub.cpp PROPERTIES COMPILE_FLAGS "${AURA_CONTRACT_INCLUDE_FLAGS}")
target_sources(test_jit_concurrent_compile PRIVATE src/core/contract_handler.cpp)
target_link_libraries(test_jit_concurrent_compile PRIVATE stdc++ stdc++exp pthread aura-reflect)
if(LLVM_FOUND)
    target_include_directories(test_jit_concurrent_compile PRIVATE ${LLVM_INCLUDE_DIRS})
    target_link_libraries(test_jit_concurrent_compile PRIVATE ${llvm_libs})
    target_compile_definitions(test_jit_concurrent_compile PRIVATE AURA_HAVE_LLVM=1)
endif()
add_test(NAME jit_concurrent_compile COMMAND test_jit_concurrent_compile
    WORKING_DIRECTORY ${CMAKE_BINARY_DIR})

# ── JIT consistency / observability tests (Issue #427) ─────────
# Verifies the (query:jit-stats) surface (format() includes
# all 12 documented fields), unhandled_opcode_count atomicity
# under concurrent bumps, observability-counter independence,
# and fresh-instance zero baseline. Doesn't need a full LLVM
# pipeline — exercises the public metrics + per-function
# accessors directly. Same build pattern as test_jit_metrics.
add_executable(test_jit_consistency tests/compiler/test_jit_consistency.cpp
    tests/compiler/test_jit_metrics_stub.cpp
    src/compiler/aura_jit.cpp
    src/compiler/aura_jit_runtime.cpp
    src/compiler/aura_jit_bridge_stub.cpp
    src/compiler/tl_arena_tls.cpp
    src/compiler/runtime_ssot.cpp
    src/core/simd_kernels.cpp # Issue #6176: runtime_ssot calls simd::fill_zero_bytes
    # Issue #4128 asan-build: weak stubs for C bridges whose strong
    # definitions live in TUs this target does not compile.
    src/compiler/test_concurrent_stubs.cpp)
target_include_directories(test_jit_consistency PRIVATE src)
set_source_files_properties(src/compiler/aura_jit.cpp PROPERTIES COMPILE_FLAGS "-fno-rtti")
set_source_files_properties(src/compiler/aura_jit_runtime.cpp PROPERTIES COMPILE_FLAGS "-fno-rtti")
set_source_files_properties(src/core/contract_handler.cpp PROPERTIES COMPILE_FLAGS "${AURA_CONTRACT_INCLUDE_FLAGS}")
set_source_files_properties(src/core/contract_stub.cpp PROPERTIES COMPILE_FLAGS "${AURA_CONTRACT_INCLUDE_FLAGS}")
target_sources(test_jit_consistency PRIVATE src/core/contract_handler.cpp)
target_link_libraries(test_jit_consistency PRIVATE stdc++ stdc++exp pthread aura-reflect aura_test_objects)
if(LLVM_FOUND)
    target_include_directories(test_jit_consistency PRIVATE ${LLVM_INCLUDE_DIRS})
    target_link_libraries(test_jit_consistency PRIVATE ${llvm_libs})
    target_compile_definitions(test_jit_consistency PRIVATE AURA_HAVE_LLVM=1)
endif()
add_test(NAME jit_consistency COMMAND test_jit_consistency
    WORKING_DIRECTORY ${CMAKE_BINARY_DIR})

# ── Speculative JIT runtime tests (Phase 3, #53) ────────────
add_executable(test_spec_runtime tests/stdlib/test_spec_runtime.cpp)
target_include_directories(test_spec_runtime PRIVATE src)
target_link_libraries(test_spec_runtime PRIVATE stdc++)
add_test(NAME test_spec_runtime COMMAND test_spec_runtime
    WORKING_DIRECTORY ${CMAKE_BINARY_DIR})

# linenoise — single-file line editing library
add_library(linenoise STATIC
    src/linenoise/linenoise.c)
target_include_directories(linenoise PUBLIC src/linenoise)
target_link_libraries(aura PRIVATE linenoise)



# Issue #143 verification (partial close): the only piece of the
# 3-workstream roadmap that fits in a verify+close cycle is
# escape analysis. escape_analysis.h has been in the tree for
# a while but was never integrated into pass_manager. This test
# wires it up via a new EscapeAnalysisWrap class and verifies
# the basic analysis correctness on hand-crafted IRFunctions.
# Phase 2 pilot-24: converted using early helper. Base covers core + value/diag/value_impl; append heavy parser/serve/evaluator/JIT/LLVM + observability headers + rtti/LLVM bits.
add_executable(bench_refactor_surfaces tests/compiler/bench_refactor_surfaces.cpp)
# Issue #278 follow-up: contract_handler.cpp link fix.
target_sources(bench_refactor_surfaces PRIVATE src/core/contract_handler.cpp)
set_source_files_properties(src/core/contract_handler.cpp PROPERTIES COMPILE_FLAGS "${AURA_CONTRACT_INCLUDE_FLAGS}")

# Issue #508 quantitative benchmark: CastOp reduction ratio
# on a synthetic gradual workload. Validates the AC ">=40%
# coercion reduction in gradual workloads" without needing
# a full benchmark suite. Returns 0 iff the AC is met.
add_executable(bench_dead_coercion_elim tests/compiler/bench_dead_coercion_elim.cpp)
target_include_directories(bench_dead_coercion_elim PRIVATE src)
aura_test_compile_options(bench_dead_coercion_elim)
target_link_libraries(bench_dead_coercion_elim PRIVATE stdc++ aura_test_objects aura-reflect
    aura_jit_test_objects)

# Issue #307: quantitative benchmark for fine-grained
# incremental type checking + IR re-lower pipeline at EDA
# scale. Builds a 10k-node hardware-like AST, runs full
# infer_flat, applies a 1% mutation, runs infer_flat_partial,
# and validates AC1 (partial/full <10%), AC2 (correctness
# after chained mutations), AC4 (cache hit rate >80%), and
# AC5 (no perf regression on full recompile). AC3 (this
# benchmark file) is the deliverable.
add_executable(bench_ir_relower tests/compiler/bench_ir_relower.cpp)
target_include_directories(bench_ir_relower PRIVATE src)
aura_test_compile_options(bench_ir_relower)
target_link_libraries(bench_ir_relower PRIVATE stdc++ aura_test_objects aura-reflect
    aura_jit_test_objects)

# Consolidated FlatAST hot-path benches (#393/#398/#399):
#   stable-ref (1k + 10k), children-stable, mark-dirty
# Formerly four near-duplicate drivers under tests/bench/.
add_executable(ast_hotpath_bench tests/bench/ast_hotpath_bench.cpp)
target_include_directories(ast_hotpath_bench PRIVATE src)
aura_test_compile_options(ast_hotpath_bench)
target_link_libraries(ast_hotpath_bench PRIVATE stdc++ aura_test_objects aura-reflect
    aura_jit_test_objects)
add_test(NAME ast_hotpath_bench COMMAND ./ast_hotpath_bench)
# Legacy ctest names (argv selects scenario / scale).
add_test(NAME stable_ref_bench COMMAND ./ast_hotpath_bench stable-ref 1k)
add_test(NAME stable_ref_bench_10k COMMAND ./ast_hotpath_bench stable-ref 10k)
add_test(NAME children_stable_bench COMMAND ./ast_hotpath_bench children-stable)
add_test(NAME mark_dirty_bench COMMAND ./ast_hotpath_bench mark-dirty)
# Issue #4719 (P6 of #4707): sharded hot-path counter AC1 -- the counter bump
# must cost within 5% with 8 parallel fibers of the 1-fiber cost.
add_test(NAME counter_shard_bench COMMAND ./ast_hotpath_bench counter-shard)

# Issue #217 Cycle 14 P4: benchmark suite for the C++26 P2996
# reflection + auto_serialize/auto_deserialize path. Measures
# throughput across 4 dimensions (FlatAST SoA, NodeView
# roundtrip, vector<string> serialize, columnar scan vs AoS)
# and outputs JSON to tests/bench_results/cycle14_reflect_bench.json
# for data-driven design decisions.
add_executable(cycle14_reflect_bench tests/reflect/bench_reflect.cpp)
target_include_directories(cycle14_reflect_bench PRIVATE src)
target_compile_options(cycle14_reflect_bench PRIVATE ${AURA_REFLECTION_FLAG} -Wall
    -Wno-missing-field-initializers -Wno-unused-variable -Wno-unused-function
    -Wno-unused-but-set-variable -Wno-unused-parameter)
target_link_libraries(cycle14_reflect_bench PRIVATE stdc++ aura-reflect)
add_test(NAME cycle14_reflect_bench COMMAND ./cycle14_reflect_bench)

# Issue #221 Cycle 14 P5: benchmark suite for PersistentChildVector
# (slice 5/5 — the ship gate for #221). Measures throughput across
# 4 dimensions (PCV ops perf vs std::vector, COW back-reference
# refcount growth, simulated #177 rollback flow, persistence
# stress with the AC of < 2µs/op) and outputs JSON to
# tests/bench_results/pcv_bench.json for data-driven
# design decisions. Standalone TU (no module imports — avoids the
# GCC 16.1 std module + P2996 reflection conflict). The PCV header
# is header-only.
add_executable(pcv_bench tests/bench/pcv_bench.cpp)
target_include_directories(pcv_bench PRIVATE src)
aura_test_compile_options(pcv_bench)
target_compile_features(pcv_bench PUBLIC cxx_std_26)
# Issue #278 follow-up: contract_handler.cpp link fix.
target_sources(pcv_bench PRIVATE src/core/contract_handler.cpp)
set_source_files_properties(src/core/contract_handler.cpp PROPERTIES COMPILE_FLAGS "${AURA_CONTRACT_INCLUDE_FLAGS}")
target_link_libraries(pcv_bench PRIVATE stdc++ pthread)
add_test(NAME pcv_bench COMMAND ./pcv_bench)
target_include_directories(bench_refactor_surfaces PRIVATE src)
target_sources(bench_refactor_surfaces PRIVATE
    src/core/ast_impl.cpp
    src/core/ast_stability.cpp
    src/core/type_impl.cpp
    src/core/fiber_context.cpp
    src/compiler/value_impl.cpp
    src/compiler/constant_folding_impl.cpp
    src/compiler/type_checker_impl.cpp
    src/compiler/type_checker_ownership.cpp
    src/compiler/arity_impl.cpp
    src/compiler/compute_kind_impl.cpp
    src/compiler/hardware_backend_impl.cpp)
# Match aura_test_objects's compile flags so the prebuilt BMIs
# in module_cache/aura_test_objects.dir/ (produced by the .ixx
# compile) have the same identity the .cpp imports expect.
aura_test_compile_options(bench_refactor_surfaces)
target_link_libraries(bench_refactor_surfaces PRIVATE aura_test_objects pthread stdc++ stdc++exp aura-reflect
    aura_jit_test_objects)

# Issue #213 verification: rollback mechanism for the mutation
# boundary API (Cycle 1). Verifies that
# `Evaluator::exit_mutation_boundary(false)` actually rolls
# back the mutations recorded between enter and exit, via
# the new `FlatAST::rollback_to_size(checkpoint_size)` helper.
#
# Heavy target (full evaluator + serve + parser + JIT runtime)
# so the MutationBoundaryGuard + workspace_flat_ + workspace_pool_
# are available, matching the test_issue_210 / 211 pattern.
# Issue #214 folded into test_edsl_macro_hygiene_batch (wave 52 / #1957).

# Issue #215: auto_deserialize for containers + nested struct
# (Issue #178 Cycle 2).
#
# Standalone C++ test because the test exercises the reflect.hh
# header directly with the -freflection compile flag.
# test_issue_215 folded into edsl batch (wave 57 / #1957)
# aura_add_domain_test_reflect_standalone(test_issue_215)

# Issue #216 folded into test_edsl_macro_hygiene_batch (wave 52 / #1957)
# — query:schema soft smoke.

# Issue #217: AST/IR migration to reflect_members +
# auto_serialize (Issue #178 Cycle 4). The full scope is
# 1 week of focused work; this test is the Cycle 1 pilot
# that verifies the reflection infrastructure works for
# IR-shaped types (OpcodeInfo, IRInstruction).
# test_issue_217 folded into edsl batch (wave 57 / #1957)
# aura_add_domain_test_reflect_standalone(test_issue_217)

# Issue #2289: GCC 16.1 early-snapshot reflection workaround cleanup.
# Header-only smoke (opcode_reflect + to_json); no module / aura_test_objects.
add_executable(test_opcode_reflect tests/reflect/test_opcode_reflect.cpp)
# Issue #4936: constexpr hygiene table + metrics std::print. No JIT.
aura_add_domain_test(test_slot_type_column)
aura_add_domain_test(test_hygiene_metrics)
# Issue #4936: std::array file chunks. No JIT.
aura_add_domain_test(test_chunk_io)
# Issue #4936: handoff stash insert/take. No JIT.
aura_add_domain_test(test_handoff_stash)
# Issue #4936: linear walks and pre_scan quote hygiene actually run.
aura_add_domain_test(test_walk_runtime)
# Issue #4936: function_ref registration does not store the callback.
aura_add_domain_test(test_prim_registrar_ref)
# Issue #4936: replace-subtree capture walk and rollback printer actually run.
aura_add_domain_test(test_replace_subtree_capture)
# Issue #4936: Evaluator boot and mutate:replace-subtree itself run.
aura_add_domain_test(test_boot_replace_subtree)
# Issue #4936: real PrimFn, constexpr arith names, fiber overlay scoped_lock.
aura_add_domain_test(test_primfn_arith_overlay)
# Issue #4936: pin registry locks and the evolution log's local format buffers.
aura_add_domain_test(test_pin_lock_evo_log)
# Issue #5141: add_hidden is dispatch-only (the #5138 Batch 0 seam).
aura_add_domain_test(test_prim_add_hidden)
# Issue #5147: same-body rebind must not walk every JIT closure.
aura_add_domain_test(test_rebind_same_body)
aura_domain_test_link_light(test_rebind_same_body)
# Issue #5148: restore of a forward reference must not invert Mutate
# under the Workspace lock, and AUDIT=soft must stay soft.
aura_add_domain_test(test_restore_forward_ref)
aura_domain_test_link_light(test_restore_forward_ref)
target_include_directories(test_opcode_reflect PRIVATE src)
target_compile_options(test_opcode_reflect PRIVATE ${AURA_REFLECTION_FLAG} -Wall
                       -Wno-sign-compare -Wno-unused-local-typedefs)
target_compile_features(test_opcode_reflect PUBLIC cxx_std_26)
target_link_libraries(test_opcode_reflect PRIVATE stdc++)
add_test(NAME test_opcode_reflect_verification COMMAND ./test_opcode_reflect)

# Issue #2290: document + exercise aura-reflect isolation (non-module -freflection).
add_executable(test_reflect_isolation tests/reflect/test_reflect_isolation.cpp)
target_include_directories(test_reflect_isolation PRIVATE src)
target_compile_options(test_reflect_isolation PRIVATE ${AURA_REFLECTION_FLAG} -Wall
                       -Wno-sign-compare -Wno-unused-local-typedefs)
target_compile_features(test_reflect_isolation PUBLIC cxx_std_26)
target_link_libraries(test_reflect_isolation PRIVATE stdc++)
add_test(NAME test_reflect_isolation_verification COMMAND ./test_reflect_isolation)

# Issue #2291: Phase 4 pure-POD IR types (auto_serialize / validate).
add_executable(test_ir_pod_phase4 tests/reflect/test_ir_pod_phase4.cpp)
target_include_directories(test_ir_pod_phase4 PRIVATE src)
target_compile_options(test_ir_pod_phase4 PRIVATE ${AURA_REFLECTION_FLAG} -Wall
                       -Wno-sign-compare -Wno-unused-local-typedefs)
target_compile_features(test_ir_pod_phase4 PUBLIC cxx_std_26)
target_link_libraries(test_ir_pod_phase4 PRIVATE aura-reflect stdc++)
add_test(NAME test_ir_pod_phase4_verification COMMAND ./test_ir_pod_phase4)

# Wave A1: observability snapshot JSON via to_json (links aura-reflect).
add_executable(test_obs_json_to_json_a1 tests/reflect/test_obs_json_to_json_a1.cpp)
target_include_directories(test_obs_json_to_json_a1 PRIVATE src)
target_compile_features(test_obs_json_to_json_a1 PUBLIC cxx_std_26)
target_link_libraries(test_obs_json_to_json_a1 PRIVATE aura-reflect stdc++)
add_test(NAME test_obs_json_to_json_a1_verification COMMAND ./test_obs_json_to_json_a1)

# Wave A2: CacheHeader magic[8] C-array reflection + 72-byte wire.
add_executable(test_cache_header_magic_a2 tests/reflect/test_cache_header_magic_a2.cpp)
target_include_directories(test_cache_header_magic_a2 PRIVATE src)
target_compile_options(test_cache_header_magic_a2 PRIVATE ${AURA_REFLECTION_FLAG} -Wall
                       -Wno-sign-compare -Wno-unused-local-typedefs)
target_compile_features(test_cache_header_magic_a2 PUBLIC cxx_std_26)
target_link_libraries(test_cache_header_magic_a2 PRIVATE aura-reflect stdc++)
add_test(NAME test_cache_header_magic_a2_verification COMMAND ./test_cache_header_magic_a2)

# Wave A3: IROpcode P2996 idents ↔ kIrOpcodeDisplayNames / kOpcodeInfo.
add_executable(test_opcode_info_align_a3 tests/reflect/test_opcode_info_align_a3.cpp)
target_include_directories(test_opcode_info_align_a3 PRIVATE src)
target_compile_options(test_opcode_info_align_a3 PRIVATE ${AURA_REFLECTION_FLAG} -Wall
                       -Wno-sign-compare -Wno-unused-local-typedefs)
target_compile_features(test_opcode_info_align_a3 PUBLIC cxx_std_26)
target_link_libraries(test_opcode_info_align_a3 PRIVATE stdc++)
add_test(NAME test_opcode_info_align_a3_verification COMMAND ./test_opcode_info_align_a3)

# Wave B1: NodeTag P2996 idents ↔ kNodeTagNames / kNodeMeta.
add_executable(test_node_tag_align_b1 tests/reflect/test_node_tag_align_b1.cpp)
target_include_directories(test_node_tag_align_b1 PRIVATE src)
target_compile_options(test_node_tag_align_b1 PRIVATE ${AURA_REFLECTION_FLAG} -Wall
                       -Wno-sign-compare -Wno-unused-local-typedefs)
target_compile_features(test_node_tag_align_b1 PUBLIC cxx_std_26)
target_link_libraries(test_node_tag_align_b1 PRIVATE stdc++)
add_test(NAME test_node_tag_align_b1_verification COMMAND ./test_node_tag_align_b1)

# Wave B2: FlatInstruction auto_serialize + IR overlap mapping.
add_executable(test_flat_instr_reflect_b2 tests/reflect/test_flat_instr_reflect_b2.cpp)
target_include_directories(test_flat_instr_reflect_b2 PRIVATE src)
target_compile_options(test_flat_instr_reflect_b2 PRIVATE ${AURA_REFLECTION_FLAG} -Wall
                       -Wno-sign-compare -Wno-unused-local-typedefs)
target_compile_features(test_flat_instr_reflect_b2 PUBLIC cxx_std_26)
target_link_libraries(test_flat_instr_reflect_b2 PRIVATE stdc++)
add_test(NAME test_flat_instr_reflect_b2_verification COMMAND ./test_flat_instr_reflect_b2)

# Wave B3: small AST public PODs (SourceLocation, Patch, MatchClauseInfo, …).
add_executable(test_ast_pod_reflect_b3 tests/reflect/test_ast_pod_reflect_b3.cpp)
target_include_directories(test_ast_pod_reflect_b3 PRIVATE src)
target_compile_options(test_ast_pod_reflect_b3 PRIVATE ${AURA_REFLECTION_FLAG} -Wall
                       -Wno-sign-compare -Wno-unused-local-typedefs)
target_compile_features(test_ast_pod_reflect_b3 PUBLIC cxx_std_26)
target_link_libraries(test_ast_pod_reflect_b3 PRIVATE stdc++)
add_test(NAME test_ast_pod_reflect_b3_verification COMMAND ./test_ast_pod_reflect_b3)

# Wave C1: generic enum_name_table across domain enums.
add_executable(test_enum_name_table_c1 tests/reflect/test_enum_name_table_c1.cpp)
target_include_directories(test_enum_name_table_c1 PRIVATE src)
target_compile_options(test_enum_name_table_c1 PRIVATE ${AURA_REFLECTION_FLAG} -Wall
                       -Wno-sign-compare -Wno-unused-local-typedefs)
target_compile_features(test_enum_name_table_c1 PUBLIC cxx_std_26)
target_link_libraries(test_enum_name_table_c1 PRIVATE stdc++)
add_test(NAME test_enum_name_table_c1_verification COMMAND ./test_enum_name_table_c1)

# C1 business wire: AuraErrorKind / diag ErrorKind name tables vs P2996.
add_executable(test_error_kind_names_wire tests/reflect/test_error_kind_names_wire.cpp)
target_include_directories(test_error_kind_names_wire PRIVATE src)
target_compile_options(test_error_kind_names_wire PRIVATE ${AURA_REFLECTION_FLAG} -Wall
                       -Wno-sign-compare -Wno-unused-local-typedefs)
target_compile_features(test_error_kind_names_wire PUBLIC cxx_std_26)
target_link_libraries(test_error_kind_names_wire PRIVATE stdc++)
add_test(NAME test_error_kind_names_wire_verification COMMAND ./test_error_kind_names_wire)

# Issue #5122: bus image protocol — reflection schema ids, untrusted-input
# validation and the golden two-process traversal. P2996 lives in
# image_schema.cpp (non-import-std); the validator and test are meta-free.
add_library(aura-bus STATIC src/bus/image.cpp src/bus/image_schema.cpp src/bus/transport.cpp
                                 src/bus/capability.cpp src/bus/channel.cpp src/bus/constraint.cpp
                                 src/bus/query.cpp src/bus/host.cpp src/bus/gate.cpp src/bus/replay.cpp
                                 src/bus/round.cpp src/bus/degrade.cpp src/bus/slo.cpp src/bus/tasks.cpp
                                 src/bus/approval.cpp src/bus/contract.cpp src/bus/budget.cpp
                                 src/bus/supervisor.cpp)
target_include_directories(aura-bus PUBLIC ${CMAKE_SOURCE_DIR}/src)
target_link_libraries(aura PRIVATE aura-bus)
# Issue #5127/#5122: evaluator_primitives_misc.cpp's bus-call bridge
# references aura-bus symbols. Every target that compiles the evaluator
# sources must link the archive, or shared-lib dependents fail with
# --no-allow-shlib-undefined (test_ir / aura_test_objects / issue farm).
target_link_libraries(test_ir PRIVATE aura-bus)
target_link_libraries(aura_test_objects PUBLIC aura-bus)
target_link_libraries(test_gc_evaluator_integration PRIVATE aura-bus)
target_compile_features(aura-bus PUBLIC cxx_std_26)
target_compile_options(aura-bus PRIVATE ${AURA_REFLECTION_FLAG} -Wall -Wextra)
target_link_libraries(aura-bus PRIVATE stdc++)
add_executable(test_bus_image tests/compiler/test_bus_image.cpp)
target_include_directories(test_bus_image PRIVATE src)
target_compile_features(test_bus_image PUBLIC cxx_std_26)
target_link_libraries(test_bus_image PRIVATE aura-bus)
aura_strict_test_warnings(tests/compiler/test_bus_image.cpp)
add_test(NAME test_bus_image COMMAND ./test_bus_image)

# Issue #5123: local transport — Unix socket control plane, SCM_RIGHTS image,
# seal checks, loan cap and peer-death reclaim.
add_executable(test_bus_transport tests/compiler/test_bus_transport.cpp)
target_include_directories(test_bus_transport PRIVATE src)
target_compile_features(test_bus_transport PUBLIC cxx_std_26)
target_link_libraries(test_bus_transport PRIVATE aura-bus)
aura_strict_test_warnings(tests/compiler/test_bus_transport.cpp)
add_test(NAME test_bus_transport COMMAND ./test_bus_transport)

# Issue #5122: committed golden image fixture (byte-for-byte builder check,
# two-process shared mapping, in-place immutability, audit-tail append).
add_executable(test_bus_golden tests/compiler/test_bus_golden.cpp)
target_include_directories(test_bus_golden PRIVATE src)
target_compile_features(test_bus_golden PUBLIC cxx_std_26)
target_link_libraries(test_bus_golden PRIVATE aura-bus)
aura_strict_test_warnings(tests/compiler/test_bus_golden.cpp)
add_test(NAME test_bus_golden COMMAND ./test_bus_golden)

# Issue #5124: capability bits, attenuation, grant tree, workspace policy
# and worldline ownership.
add_executable(test_bus_capability tests/compiler/test_bus_capability.cpp)
target_include_directories(test_bus_capability PRIVATE src)
target_compile_features(test_bus_capability PUBLIC cxx_std_26)
target_link_libraries(test_bus_capability PRIVATE aura-bus)
aura_strict_test_warnings(tests/compiler/test_bus_capability.cpp)
add_test(NAME test_bus_capability COMMAND ./test_bus_capability)

# Issue #5125: four incremental channels over a committed image.
add_executable(test_bus_channels tests/compiler/test_bus_channels.cpp)
target_include_directories(test_bus_channels PRIVATE src)
target_compile_features(test_bus_channels PUBLIC cxx_std_26)
target_link_libraries(test_bus_channels PRIVATE aura-bus)
aura_strict_test_warnings(tests/compiler/test_bus_channels.cpp)
add_test(NAME test_bus_channels COMMAND ./test_bus_channels)

# Issue #5125: channel Subscribe/Reserve/Publish/CatchUp over the socket.
add_executable(test_bus_channel_transport tests/compiler/test_bus_channel_transport.cpp)
target_include_directories(test_bus_channel_transport PRIVATE src)
target_compile_features(test_bus_channel_transport PUBLIC cxx_std_26)
target_link_libraries(test_bus_channel_transport PRIVATE aura-bus)
aura_strict_test_warnings(tests/compiler/test_bus_channel_transport.cpp)
add_test(NAME test_bus_channel_transport COMMAND ./test_bus_channel_transport)

# Issue #5126: constraint gate on KEEP, versioned sets and audit.
add_executable(test_bus_constraints tests/compiler/test_bus_constraints.cpp)
target_include_directories(test_bus_constraints PRIVATE src)
target_compile_features(test_bus_constraints PUBLIC cxx_std_26)
target_link_libraries(test_bus_constraints PRIVATE aura-bus)
aura_strict_test_warnings(tests/compiler/test_bus_constraints.cpp)
add_test(NAME test_bus_constraints COMMAND ./test_bus_constraints)

# Issue #5127: std/bus surface, exercised by a real aura child process.
add_executable(test_bus_stdlib tests/compiler/test_bus_stdlib.cpp)
target_include_directories(test_bus_stdlib PRIVATE src)
target_compile_features(test_bus_stdlib PUBLIC cxx_std_26)
target_link_libraries(test_bus_stdlib PRIVATE aura-bus)
aura_strict_test_warnings(tests/compiler/test_bus_stdlib.cpp)
add_test(NAME test_bus_stdlib COMMAND ./test_bus_stdlib)

# Issue #5128: the workspace owner hosts the bus from Aura (bus:host);
# two real aura processes, std/bus only — no C++ coordinator harness.
add_executable(test_bus_host tests/compiler/test_bus_host.cpp)
target_include_directories(test_bus_host PRIVATE src)
target_compile_features(test_bus_host PUBLIC cxx_std_26)
target_link_libraries(test_bus_host PRIVATE aura-bus)
aura_strict_test_warnings(tests/compiler/test_bus_host.cpp)
add_test(NAME test_bus_host COMMAND ./test_bus_host)

# Issue #5377: bus:host multi-peer concurrent service + session isolation.
# Three real aura processes attach at once; proposer SIGKILL mid-trial
# rolls back only its worldline; unscoped KEEP is refused.
add_executable(test_bus_multi_peer tests/compiler/test_bus_multi_peer.cpp)
target_include_directories(test_bus_multi_peer PRIVATE src)
target_compile_features(test_bus_multi_peer PUBLIC cxx_std_26)
target_link_libraries(test_bus_multi_peer PRIVATE aura-bus)
aura_strict_test_warnings(tests/compiler/test_bus_multi_peer.cpp)
add_test(NAME test_bus_multi_peer COMMAND ./test_bus_multi_peer)

# Issue #5378: KEEP atomically applies PatchRecord to the live workspace.
# Valid pure patch rebinds + re-evals; invalid syntax / stale baseline
# refused with the workspace byte-identical.
add_executable(test_bus_keep_apply tests/compiler/test_bus_keep_apply.cpp)
target_include_directories(test_bus_keep_apply PRIVATE src)
target_compile_features(test_bus_keep_apply PUBLIC cxx_std_26)
target_link_libraries(test_bus_keep_apply PRIVATE aura-bus)
aura_strict_test_warnings(tests/compiler/test_bus_keep_apply.cpp)
add_test(NAME test_bus_keep_apply COMMAND ./test_bus_keep_apply)

# Issue #5379: candidate evidence five-tuple binding + stale-submit
# rejection; v1 (48-byte worldline) image stays readable by the v2 reader.
add_executable(test_bus_evidence_binding tests/compiler/test_bus_evidence_binding.cpp)
target_include_directories(test_bus_evidence_binding PRIVATE src)
target_compile_features(test_bus_evidence_binding PUBLIC cxx_std_26)
target_link_libraries(test_bus_evidence_binding PRIVATE aura-bus)
aura_strict_test_warnings(tests/compiler/test_bus_evidence_binding.cpp)
add_test(NAME test_bus_evidence_binding COMMAND ./test_bus_evidence_binding)

# Issue #5380: bus constraint minimal safe subset — protection set mirror,
# pure-define-only purity gate, constraint-write permission isolation.
add_executable(test_bus_constraints_subset tests/compiler/test_bus_constraints_subset.cpp)
target_include_directories(test_bus_constraints_subset PRIVATE src)
target_compile_features(test_bus_constraints_subset PUBLIC cxx_std_26)
target_link_libraries(test_bus_constraints_subset PRIVATE aura-bus)
aura_strict_test_warnings(tests/compiler/test_bus_constraints_subset.cpp)
add_test(NAME test_bus_constraints_subset COMMAND ./test_bus_constraints_subset)

# Issue #5401: target-allowlist and metric-floor-bound are fail-closed,
# parameterized by the install source.
add_executable(test_bus_constraint_defaults tests/compiler/test_bus_constraint_defaults.cpp)
target_include_directories(test_bus_constraint_defaults PRIVATE src)
target_compile_features(test_bus_constraint_defaults PUBLIC cxx_std_26)
target_link_libraries(test_bus_constraint_defaults PRIVATE aura-bus)
aura_strict_test_warnings(tests/compiler/test_bus_constraint_defaults.cpp)
add_test(NAME test_bus_constraint_defaults COMMAND ./test_bus_constraint_defaults)

# Issue #5381: canary two-phase commit + automatic degradation revert.
# Below-floor metrics auto-revert; at-floor window seals; concurrent
# canary KEEP refused.
add_executable(test_bus_canary_rollback tests/compiler/test_bus_canary_rollback.cpp)
target_include_directories(test_bus_canary_rollback PRIVATE src)
target_compile_features(test_bus_canary_rollback PUBLIC cxx_std_26)
target_link_libraries(test_bus_canary_rollback PRIVATE aura-bus)
aura_strict_test_warnings(tests/compiler/test_bus_canary_rollback.cpp)
add_test(NAME test_bus_canary_rollback COMMAND ./test_bus_canary_rollback)

# Issue #5382: three-process closed-loop e2e + fault-injection matrix.
# Normal path (grant delegation, canary seal) plus proposer SIGKILL,
# judge crash fail-closed, permission violation, backpressure probe.
add_executable(test_bus_closed_loop_e2e tests/compiler/test_bus_closed_loop_e2e.cpp)
target_include_directories(test_bus_closed_loop_e2e PRIVATE src)
target_compile_features(test_bus_closed_loop_e2e PUBLIC cxx_std_26)
target_link_libraries(test_bus_closed_loop_e2e PRIVATE aura-bus)
aura_strict_test_warnings(tests/compiler/test_bus_closed_loop_e2e.cpp)
add_test(NAME test_bus_closed_loop_e2e COMMAND ./test_bus_closed_loop_e2e)

# Issue #5391: the statistical admission contract, busified. The
# coordinator recomputes the judge's held-out windows, corrects them
# for the round family and refuses what does not clear the bar; a round
# without a negative control, or with a control the statistics accept,
# is refused; the negative-KEEP budget tightens the admission.
add_executable(test_bus_stat_gate tests/compiler/test_bus_stat_gate.cpp)
target_include_directories(test_bus_stat_gate PRIVATE src)
target_compile_features(test_bus_stat_gate PUBLIC cxx_std_26)
target_link_libraries(test_bus_stat_gate PRIVATE aura-bus)
aura_strict_test_warnings(tests/compiler/test_bus_stat_gate.cpp)
add_test(NAME test_bus_stat_gate COMMAND ./test_bus_stat_gate)

# Issue #5392: audit replay and deterministic reproduction. The
# coordinator reconstructs the worldline lineage from the audit log
# and the image, checks its integrity (no orphan event, no broken
# parent, monotonic sequence, every KEEP with its evidence) and
# reproduces the admission verdicts byte for byte.
add_executable(test_bus_audit_replay tests/compiler/test_bus_audit_replay.cpp)
target_include_directories(test_bus_audit_replay PRIVATE src)
target_compile_features(test_bus_audit_replay PUBLIC cxx_std_26)
target_link_libraries(test_bus_audit_replay PRIVATE aura-bus)
aura_strict_test_warnings(tests/compiler/test_bus_audit_replay.cpp)
add_test(NAME test_bus_audit_replay COMMAND ./test_bus_audit_replay)

# Issue #5393: the admission round state machine. One round at a time,
# host-driven; a judge or proposer that dies, or a round that runs out
# of budget, rolls the pending candidate back; a restarted host resumes
# from its checkpoint.
add_executable(test_bus_round_orchestration tests/compiler/test_bus_round_orchestration.cpp)
target_include_directories(test_bus_round_orchestration PRIVATE src)
target_compile_features(test_bus_round_orchestration PUBLIC cxx_std_26)
target_link_libraries(test_bus_round_orchestration PRIVATE aura-bus)
aura_strict_test_warnings(tests/compiler/test_bus_round_orchestration.cpp)
add_test(NAME test_bus_round_orchestration COMMAND ./test_bus_round_orchestration)

# Issue #5394: the host's degradation detector. A sustained degradation
# on a watched metric opens a round on its own; a stationary load never
# does; the configuration is versioned and audited.
add_executable(test_bus_degradation_trigger tests/compiler/test_bus_degradation_trigger.cpp)
target_include_directories(test_bus_degradation_trigger PRIVATE src)
target_compile_features(test_bus_degradation_trigger PUBLIC cxx_std_26)
target_link_libraries(test_bus_degradation_trigger PRIVATE aura-bus)
aura_strict_test_warnings(tests/compiler/test_bus_degradation_trigger.cpp)
add_test(NAME test_bus_degradation_trigger COMMAND ./test_bus_degradation_trigger)

# Issue #5395: the bus's own performance counters (CPU time, #5324) and
# the capacity plan — the room left in the image and the rounds it still
# supports.
add_executable(test_bus_repro tests/compiler/test_bus_repro.cpp)
target_include_directories(test_bus_repro PRIVATE src)
target_compile_features(test_bus_repro PUBLIC cxx_std_26)
target_link_libraries(test_bus_repro PRIVATE aura-bus)
aura_strict_test_warnings(tests/compiler/test_bus_repro.cpp)
add_test(NAME test_bus_repro COMMAND ${CMAKE_CURRENT_BINARY_DIR}/test_bus_repro)
# #5422: the #5408 source checks read src/ relative to the repo root.
set_tests_properties(test_bus_repro PROPERTIES WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})

add_executable(test_bus_multi_target tests/compiler/test_bus_multi_target.cpp)
target_include_directories(test_bus_multi_target PRIVATE src)
target_compile_features(test_bus_multi_target PUBLIC cxx_std_26)
target_link_libraries(test_bus_multi_target PRIVATE aura-bus)
aura_strict_test_warnings(tests/compiler/test_bus_multi_target.cpp)
add_test(NAME test_bus_multi_target COMMAND ./test_bus_multi_target)

add_executable(test_bus_adversarial_peer tests/compiler/test_bus_adversarial_peer.cpp)
target_include_directories(test_bus_adversarial_peer PRIVATE src)
target_compile_features(test_bus_adversarial_peer PUBLIC cxx_std_26)
target_link_libraries(test_bus_adversarial_peer PRIVATE aura-bus)
aura_strict_test_warnings(tests/compiler/test_bus_adversarial_peer.cpp)
add_test(NAME test_bus_adversarial_peer COMMAND ./test_bus_adversarial_peer)

# Issue #5469: the env-pinned peer burst (20000 is a real value, not "unset").
add_executable(test_bus_peer_burst_env tests/compiler/test_bus_peer_burst_env.cpp)
target_include_directories(test_bus_peer_burst_env PRIVATE src)
target_compile_features(test_bus_peer_burst_env PUBLIC cxx_std_26)
target_link_libraries(test_bus_peer_burst_env PRIVATE aura-bus)
aura_strict_test_warnings(tests/compiler/test_bus_peer_burst_env.cpp)
add_test(NAME test_bus_peer_burst_env COMMAND ./test_bus_peer_burst_env)

add_executable(test_bus_slo tests/compiler/test_bus_slo.cpp)
target_include_directories(test_bus_slo PRIVATE src)
target_compile_features(test_bus_slo PUBLIC cxx_std_26)
target_link_libraries(test_bus_slo PRIVATE aura-bus)
aura_strict_test_warnings(tests/compiler/test_bus_slo.cpp)
add_test(NAME test_bus_slo COMMAND ./test_bus_slo)

# Issue #5399: the task board channel, claims and leases, host restart.
add_executable(test_bus_tasks tests/compiler/test_bus_tasks.cpp)
target_include_directories(test_bus_tasks PRIVATE src)
target_compile_features(test_bus_tasks PUBLIC cxx_std_26)
target_link_libraries(test_bus_tasks PRIVATE aura-bus)
aura_strict_test_warnings(tests/compiler/test_bus_tasks.cpp)
add_test(NAME test_bus_tasks COMMAND ./test_bus_tasks)

# Issue #5460: bounded task/approval windows and compact checkpoints.
add_executable(test_bus_retention tests/compiler/test_bus_retention.cpp)
target_include_directories(test_bus_retention PRIVATE src)
target_compile_features(test_bus_retention PUBLIC cxx_std_26)
target_link_libraries(test_bus_retention PRIVATE aura-bus)
aura_strict_test_warnings(tests/compiler/test_bus_retention.cpp)
add_test(NAME test_bus_retention COMMAND ./test_bus_retention)

# Issue #5400: the supervisor's scaling decision from real/fixture slack.
add_executable(test_bus_supervisor tests/compiler/test_bus_supervisor.cpp)
target_include_directories(test_bus_supervisor PRIVATE src)
target_compile_features(test_bus_supervisor PUBLIC cxx_std_26)
target_link_libraries(test_bus_supervisor PRIVATE aura-bus)
aura_strict_test_warnings(tests/compiler/test_bus_supervisor.cpp)
add_test(NAME test_bus_supervisor COMMAND ./test_bus_supervisor)

# Issue #5406: the multi-agent e2e lane (mock LLM) and its four fault paths.
add_executable(test_bus_agents_e2e tests/compiler/test_bus_agents_e2e.cpp)
target_include_directories(test_bus_agents_e2e PRIVATE src)
target_compile_features(test_bus_agents_e2e PUBLIC cxx_std_26)
target_link_libraries(test_bus_agents_e2e PRIVATE aura-bus)
aura_strict_test_warnings(tests/compiler/test_bus_agents_e2e.cpp)
add_test(NAME test_bus_agents_e2e COMMAND ./test_bus_agents_e2e)

# Issue #5422: the supervisor's --spawn execution layer and its audit.
add_executable(test_bus_agent_spawn tests/compiler/test_bus_agent_spawn.cpp)
target_include_directories(test_bus_agent_spawn PRIVATE src)
target_compile_features(test_bus_agent_spawn PUBLIC cxx_std_26)
target_link_libraries(test_bus_agent_spawn PRIVATE aura-bus)
aura_strict_test_warnings(tests/compiler/test_bus_agent_spawn.cpp)
add_test(NAME test_bus_agent_spawn COMMAND ./test_bus_agent_spawn)

# Issue #5404: the approval point and its fail-closed timeout.
add_executable(test_bus_approval tests/compiler/test_bus_approval.cpp)
target_include_directories(test_bus_approval PRIVATE src)
target_compile_features(test_bus_approval PUBLIC cxx_std_26)
target_link_libraries(test_bus_approval PRIVATE aura-bus)
aura_strict_test_warnings(tests/compiler/test_bus_approval.cpp)
add_test(NAME test_bus_approval COMMAND ./test_bus_approval)

# Issue #5402: executable acceptance contracts and the terminal gate.
add_executable(test_bus_contract tests/compiler/test_bus_contract.cpp)
target_include_directories(test_bus_contract PRIVATE src)
target_compile_features(test_bus_contract PUBLIC cxx_std_26)
target_link_libraries(test_bus_contract PRIVATE aura-bus)
aura_strict_test_warnings(tests/compiler/test_bus_contract.cpp)
add_test(NAME test_bus_contract COMMAND ./test_bus_contract)

# Issue #5403: task/global budget quotas and the circuit breaker.
add_executable(test_bus_budget tests/compiler/test_bus_budget.cpp)
target_include_directories(test_bus_budget PRIVATE src)
target_compile_features(test_bus_budget PUBLIC cxx_std_26)
target_link_libraries(test_bus_budget PRIVATE aura-bus)
aura_strict_test_warnings(tests/compiler/test_bus_budget.cpp)
add_test(NAME test_bus_budget COMMAND ./test_bus_budget)

# Issue #5373: a stale short-circuit name-cache row must not hijack a
# later form whose pool-local SymId collides; display output was dropped.
add_executable(test_display_cache tests/compiler/test_display_cache.cpp)
target_compile_features(test_display_cache PUBLIC cxx_std_26)
aura_strict_test_warnings(tests/compiler/test_display_cache.cpp)
add_test(NAME test_display_cache COMMAND ./test_display_cache)
# Issue #268 / #178: NodeView roundtrip (split TU). Full AC needs -freflection
# on the reflect TU only — import std / aura.core.ast must not mix with <meta>
# (g++ 16.1.0; hard errors, not silent ICE). Bridge: test_nodeview_roundtrip_bridge.h
add_executable(test_nodeview_roundtrip tests/reflect/test_nodeview_roundtrip.cpp tests/reflect/test_nodeview_roundtrip_reflect.cpp)
target_include_directories(test_nodeview_roundtrip PRIVATE src tests)
aura_test_compile_options(test_nodeview_roundtrip)
set_source_files_properties(tests/reflect/test_nodeview_roundtrip_reflect.cpp
                            PROPERTIES COMPILE_OPTIONS "-freflection")
target_compile_features(test_nodeview_roundtrip PUBLIC cxx_std_26)
target_link_libraries(test_nodeview_roundtrip PRIVATE aura_test_objects stdc++ pthread)

# Issue #218: reflection integration (Cycle 5) — query:schema +
# hygienic macro composition (#140 + #248). The 1000+ reflect
# stress loop is in test_nodeview_roundtrip; TSan/ASan:
# tests/run_reflect_tsan.sh

# Issue #219 migrated to tests/domain/arena/test_arena_batch.cpp
# (run_gap_buffer_child_data) — Wave 6 (#1957). Standalone
# test entry removed; gap-buffer tests run via the arena batch.

# Issue #220: per-node children linked list (Issue #179 Cycle 2).
# Replaces FlatAST's std::pmr::vector<NodeId> child_data_ (with
# child_begin_/child_count_ SoA columns) with a per-node
# std::pmr::vector<std::pmr::vector<NodeId>> children_ field.
# The per-node list gives O(1) amortized insert/erase at a
# specific node (just std::pmr::vector ops on that node's list;
# no more shifting of "all subsequent child_begin_ entries").
# Standalone test (no module imports — avoids the GCC 16.1
# std module + P2996 reflection conflict).
# Issue #220 folded into test_shape_soa_unit_batch (wave 55 / #1957).

# Issue #221: persistent child vectors (Issue #179 Cycle 3,
# slice 1/5). Tests the PersistentChildVector<T> data
# structure defined in src/core/persistent_child_vector.hh.
# Standalone test (no module imports — avoids the GCC 16.1
# std module + P2996 reflection conflict).
# test_issue_221 folded into theme batch (wave 56 / #1957)
# aura_add_domain_test_standalone(test_issue_221)

# Issue #222: structural mutation concurrency safety (Issue #179
# Cycle 4, slice 1/3). Tests the begin_structural_mutation() /
# end_structural_mutation() RAII guard + set_child / insert_child
# / remove_child routing + try_acquire_reader_lock() reader-side
# API. Standalone test (no module imports — avoids the GCC 16.1
# std module + P2996 reflection conflict). Uses a TestFlatAST
# stub that mirrors the production API for testing purposes.
# test_issue_222 folded into theme batch (wave 56 / #1957)
# aura_add_domain_test_standalone(test_issue_222)

# Issue #223 migrated to tests/domain/test_compact_batch.cpp
# (run_223_bridge_epoch_tracking) — Wave 6 (#1957). Standalone
# test entry removed; closure-bridge epoch tests run via the
# compact batch.

# Issue #224 cycle 2: shared_ptr-based bridge ownership.
# Tests verify the new std::shared_ptr<const T> fields
# in ClosureBridgeData and IRClosure. The shared_ptr
# keeps the FlatAST alive as long as the bridge exists
# — even after the lowering arena is reset.

# Issue #227: Occurrence Typing narrowing + ADT exhaustiveness
# after Typed Mutations (post #168 epoch fix). Cycle 1 of the
# per-node epoch tracking roadmap. This test captures the
# *current* coarse epoch gate state (Phase 1 of #168) and
# verifies the existing infrastructure works end-to-end.
# Full per-node epoch tracking + recursive free_vars staleness
# check is a separate follow-up (the issue's Recommended Fix #1-2).

# Issue #400: sym_id/structural rollback coverage closed loop.
# 7 ACs: mutation-rollback-coverage-stats, sym_id + structural +
# field_offset rollbacks, structural counter, multi-round monotonic
# + regression. Non-duplicative with #266/#369/#553/#213.
aura_add_domain_test(test_mutation_rollback_coverage)
aura_add_domain_test(test_region_rollback_isolation)
aura_domain_test_link_light(test_mutation_rollback_coverage)
# Issue #4936: mutation-record wire bytes through the memcpy helpers.
# Imports aura.core.mutation only; no JIT.
aura_add_domain_test(test_mutation_wire)
# Issue #4936: address bits, moving pointer slots, std::array scratch.
# Header-only; no JIT.
aura_add_domain_test(test_address_bits_scratch)
# Issue #3018: engine:metrics :all / :prefix fail-soft on hash insert miss.
aura_add_domain_test(test_engine_metrics_facade)
aura_domain_test_link_light(test_engine_metrics_facade)
# Issue #5117: (engine:metrics) after set-code / mutate:rebind must not
# SIGABRT under the restricted sandbox (--preset dev / --preset ci).
# Spawns the aura CLI only — do not link aura_test_objects.
add_executable(test_engine_metrics_after_mutate
               tests/compiler/test_engine_metrics_after_mutate.cpp)
target_compile_features(test_engine_metrics_after_mutate PUBLIC cxx_std_26)
target_compile_options(test_engine_metrics_after_mutate PRIVATE -Wall -Wextra -Werror)
add_test(NAME test_engine_metrics_after_mutate_verification
         COMMAND test_engine_metrics_after_mutate)
set_tests_properties(test_engine_metrics_after_mutate_verification PROPERTIES LABELS "issue")
# Issue #2315: production chaos soak for steal × mutate × GC × mailbox.
# Runtime-gated by AURA_CHAOS_STEAL_GC=1; production binaries / default test
# runs unaffected when unset. CI opt-in: set AURA_CHAOS_DURATION_S=60+
# to satisfy AC1 ≥ 60s CI soak spec.
aura_add_domain_test(test_chaos_steal_mutation_gc)
aura_domain_test_link_light(test_chaos_steal_mutation_gc)
# EXCLUDE_FROM_ALL: opt-in chaos soak (AURA_CHAOS_STEAL_GC); still wired to
# all_domain_test_targets below after that aggregate target is created (#2315).
set_target_properties(test_chaos_steal_mutation_gc PROPERTIES EXCLUDE_FROM_ALL TRUE)
# Issue #1987: wait_for_safepoint actually blocks until signaled (B-001).
aura_add_domain_test(test_safepoint_mutation)
aura_domain_test_link_light(test_safepoint_mutation)
# Issue #1988: ArenaGroup::arenas_ protected by shared_mutex (A-001).
aura_add_domain_test(test_arena_concurrent_mutex)
aura_domain_test_link_light(test_arena_concurrent_mutex)
# Issue #1989: ASTArena::on_compact_hook_ protected by mutex (A-003).
aura_add_domain_test(test_arena_compact_hook_concurrent)
aura_domain_test_link_light(test_arena_compact_hook_concurrent)

# Issue #2463: summary_flags_ converted to std::atomic<uint32_t> + clear()
# acquires flatast_mutex_. Concurrent reader (summary_flags() / summary_has())
# + writer (clear() / summary_add_flags() / summary_recompute()) must not
# observe a torn mid-write. Pattern family #1 (SoA column race); sibling
# of #2444/#2445/#2446/#2447/#2449/#2450/#2451/#2452/#2453.
aura_add_domain_test(test_ast_concurrency)
aura_domain_test_link_light(test_ast_concurrency)
# Issue #2089: live_compact non-moving contract + LiveCompactResult.moved_live_objects
# + optional on_layout_change callback (fires only on gen bumps). Schema bump on
# (arena:live-compact) hash: 2004 → 2009 + new moved-live-objects field. AC1..AC4
# (primitive layer) + AC5..AC6 (direct C++ ASTArena address-stability + callback
# firing). Lives in tests/core/ per #81934/#81967.
aura_add_domain_test(test_arena_auto_compact_intelligent)
aura_domain_test_link_light(test_arena_auto_compact_intelligent)



# Issue #1994: (workspace-state) and (workspace-tree-*) primitives take
# workspace_mtx_ lock (shared_lock for read-only, unique_lock for
# read+write) to gate against concurrent set_workspace_flat (#1729)
# mid-construction rollback — racy NULL-check-then-dereference
# pattern (F-004, sibling of B-010 / D-001).
aura_add_domain_test(test_workspace_state_lock)
aura_domain_test_link_light(test_workspace_state_lock)
# Issue #1566 / #2659 / #2687 / #2705: WorkspaceIsolationPolicy enforcement +
# per-Evaluator capture tenant + production hard-close of FlatAST global
# capture fallback. Lives in tests/core/ per #81934/#81967.
aura_add_domain_test(test_tenant_isolation_enforcement)
aura_domain_test_link_light(test_tenant_isolation_enforcement)
# Issue #4965: display/write list-spine depth must match the printer.
aura_add_domain_test(test_display_list_spine_tenant)
aura_domain_test_link_light(test_display_list_spine_tenant)
# Issue #3597: grant_cross_tenant TA fence + cross_grants write must be one
# ordered critical section (isolation → registry, never reverse). Behavior
# oracle — two threads, one shared registry, revoke vs grant_cross_tenant
# (not a source-string scan). Lives in tests/core/ per #81934/#81967.
aura_add_domain_test(test_cross_tenant_grant_toctou)
aura_domain_test_link_light(test_cross_tenant_grant_toctou)
# Wave1 B-03/B-09: eval-current short pin + WorkspaceFlatPin adopt under Guard
aura_add_domain_test(test_workspace_lock_reentrancy)
aura_domain_test_link_llvm_jit(test_workspace_lock_reentrancy)
# Issue #1996: g_batch_deopt_jit file-scope pointer nulled in
# ~CompilerService via aura_clear_jit_batch_deopt_target(&jit_) —
# prevents UAF on late batch_deopt_for / deopt_pending_count after
# CompilerService destruction (B-003, sibling of B-012/B-020).
aura_add_domain_test(test_jit_batch_deopt_clear)
aura_domain_test_link_llvm_jit(test_jit_batch_deopt_clear)
# Issue #1997: shell-wrapper C-source escape loop (aura_jit_bridge.cpp
# ~2535) now handles all C0 control chars (\t \r \0 \a \b \f \v) +
# backslash + double-quote via switch-statement. Without \0 escaping,
# the literal '\0' would prematurely terminate the generated "..."
# literal and corrupt all subsequent emitted C source (B-002).
aura_add_domain_test(test_aot_shell_c0_escape)
aura_domain_test_link_llvm_jit(test_aot_shell_c0_escape)
# Issue #1998: IR-executor MakePair path (ir_executor_impl.cpp ~1012)
# now holds aura_lock_workspace_write() / aura_unlock_workspace_write()
# around the g_owned_pair_slots_.push_back(slot) call. Without the
# lock, vector reallocation races the static PairSlotCleanup destructor
# (aura_jit_runtime.cpp:425, UAF) and concurrent sibling bridge-hook
# writes (aura_make_pair at line 1330+, lost slots / host accounting
# leak). Forward decls for the lock fns added to runtime_shared.h so
# other TUs can call them (B-024, sibling of B-002/B-003/B-012/B-020).
aura_add_domain_test(test_pair_slot_lock)
aura_domain_test_link_llvm_jit(test_pair_slot_lock)
# Issue #415: DirtyReason verification categories +
# mark_dirty_upward propagation metrics synthesis.
aura_add_domain_test(test_dirty_reason_verification_propagation)
aura_domain_test_link_light(test_dirty_reason_verification_propagation)
# Issue #508 slice: dead-coercion-zerooverhead-stats hash observability.
# Issue #510 slice: eda-verification-stats hash observability.
# Issue #511 slice: workspace-snapshot-stats hash observability.
# Issue #512 slice: runtime-orchestration-stats hash observability.
# Issue #513 slice: aot-hot-reload-stats hash observability.
# Issue #515 slice: consolidated-p0-production-stats hash observability.
# Issue #516 slice: prompt6-memory-safety-stats hash observability.
# Issue #519 slice: edsl-eda-sv-closedloop-stats hash observability.
# Issue #521 slice: multi-fiber-orchestration-stats hash observability.
# Issue #522 slice: aot-production-reload-stats hash observability.
# Issue #523 slice: envframe-production-safety-stats hash observability.
# Issue #524 slice: macro-production-hygiene-stats hash observability.
# Issue #525 slice: guard-production-impact-stats hash observability.
# Issue #528 slice: pattern-production-index-stats hash observability.
# Issue #530 slice: incremental-production-relower-stats hash observability.
# Issue #532 slice: jit-consistency-stats hash observability.
# Issue #533 slice: soa-production-columnar-stats hash observability.
# Issue #534 slice: arena-production-compaction-stats hash observability.
# Issue #535 slice: contracts-production-hotpath-stats hash observability.
# Issue #539 slice: sv-production-verification-stats hash observability.
# Issue #540 slice: eda-stability-stats hash observability.
# Issue #541 slice: pattern-sv-verification-stats hash observability.
# Issue #557 slice: top5-commercial-coverage-stats hash observability.
# Issue #567 slice: primitives-governance-stats hash observability.
# Issue #568 slice: soa-children-columnar-migration-stats hash observability.
# Issue #569 slice: arena-auto-compact-defrag-stats hash observability.
# Issue #572 slice: pass-pipeline-dirtyaware-stats hash observability.
# Issue #578 slice: sv-structured-edsl-stats hash observability.
# Issue #579 slice: verification-feedback-loop-stats hash observability.
# Issue #580 slice: hardware-backend-stats hash observability.
# Issue #581 slice: stable-ref-sv-scale-stats hash observability.
# Issue #582 slice: eda-concurrency-stats hash observability.
# Issue #583 slice: primitives-registry-core-stats hash observability.
# Issue #584 slice: primitives-hotpath-stats AI-agent stress observability.
# Issue #585 slice: primitives-error-stats unified recovery observability.
# Issue #586 slice: eda-primitives-stats infra registry observability.
# Issue #587 slice: primitives-ai-native-stats development observability.
# Issue #591 slice: scheduler-mutation-coord-stats steal/GC observability.
# Issue #401: invalidate_function BFS determinism + dep_graph_
# integrity (vector-as-stack → std::deque, sort dependents).
# Uses CompilerService::public_invalidate_function +
# public_dep_graph_* hooks. Same link profile as test_issue_225
# / test_issue_226 (jit_tests bundle).
# Issue #611: CoercionMap deferred + DCE + CastOp type_tag zero-overhead flow
aura_add_domain_test(test_coercion_dead_elim_castop_flow_zerooverhead)
aura_domain_test_link_light(test_coercion_dead_elim_castop_flow_zerooverhead)
# Issue #3102: CoercionMap + DeadCoercion not atomic with AST abort restore.
# production/Full abort rewind (cone truncate + forced-dirty + decision
# invalidate gen + commit_readiness clear). Soft/Quiet zero-cost.
aura_add_domain_test(test_coercion_map_abort_rewind)
aura_domain_test_link_light(test_coercion_map_abort_rewind)
# Issue #3103: QueryResult full-provenance path (schema-2). QueryResultMatch
# extended with tenant_id / fiber_id / mutation_id_at_capture / wrap_epoch /
# cow_epoch_at_capture / boundary_pinned. push_match_full overload +
# has_full_provenance discriminator + query_result_is_fresh_with_refs
# validator (multi-tenant / COW / wrap / concurrent-fiber checks). Soft/Quiet
# stays at schema-1 (no ref stamp).
aura_add_domain_test(test_query_result_full_provenance)
aura_domain_test_link_light(test_query_result_full_provenance)
aura_add_domain_test(test_query_find_by_define)
aura_domain_test_link_light(test_query_find_by_define)
# Issue #3104: restamp-budget hard-gate under production defaults.
# unified_restamp_after_boundary sets restamp_last_budget_exceeded_ +
# bumps g_unified_restamp_torn_visible_total + calls
# force_query_epoch_stale_from_restamp_budget under production_defaults_active
# when budget exceeded. Evaluator::allow_query_stable_ref_export +
# stamp_query_stable_ref_export + query_stable_hard_reject_torn short-circuit
# query:*-stable / as-stable-ref / ensure-ref export under production + torn.
# Soft / unlimited budget / sandbox=off paths keep current degrade behavior
# (metrics only).
aura_add_domain_test(test_restamp_budget_hard_gate)
aura_domain_test_link_light(test_restamp_budget_hard_gate)
# Issue #3387 — PR-level short soak label (covers torn-probe / export face split).
set_tests_properties(test_restamp_budget_hard_gate_verification PROPERTIES LABELS "issue;soak-pr-short")
# Issue #495: Task2 refinement closed-loop integration matrix.
aura_add_domain_test(test_refinement_closed_loop)
aura_domain_test_link_light(test_refinement_closed_loop)
# Issue #1413 / #2992 / #3202 / #3430: bidirectional annotation +
# gradual ground unify fixture (test_bidirectional_annotation.cpp).
aura_add_domain_test(test_bidirectional_annotation)
aura_domain_test_link_light(test_bidirectional_annotation)
# Issue #2348 / #3044 / #3330 / #3432: bidirectional match + tag
# coverage + empty Pair no-Dynamic fixture.
aura_add_domain_test(test_bidirectional_match_check)
aura_domain_test_link_light(test_bidirectional_match_check)
# Issue #384: Bidirectional inference engine — first slice.
# Additive check-mode plumbing in synthesize_flat_lambda (the
# caller hands an expected function type when the arg is a
# lambda, so params + return are constrained directly instead of
# synthesizing fresh vars and unifying post-hoc at the call
# site). No LLVM JIT needed — pure type-checker exercise.
# Issue #389: follow-up #247 — (compile:snapshot) Aura primitive +
# JSON schema docs (scope-limited slice). The test exercises
# CompilerService + marker observability, which depends on the
# JIT-linked service object files.
# Issue #392: scoped / per-subtree generation bumping for
# precise StableRef invalidation. The test exercises
# FlatAST's per-top-level-Define subtree_gen_ tracking +
# is_valid_subtree() + 3 Aura primitives
# ((compile:subtree-bump), (compile:subtree-generation),
# (compile:subtree-bump-count)). Pure AST-level — no
# compiler service or JIT linkage needed.

# Issue #393: C++ API for explicit (id, gen) pair
# construction + flat-style validity check. Validates the
# two new FlatAST helpers:
#   - make_ref_from_gen(NodeId, uint16_t gen)
#   - is_valid_id_gen(NodeId, uint16_t gen, uint32_t wrap_epoch = 0)
# Pure AST-level — same shape as test_issue_392.
# Issue #393 AC10/AC11 add (query:ref-valid?) Aura primitive
# tests via CompilerService; needs the minimal LLVM JIT link
# (the original 9 ACs are pure FlatAST and don't, but the new
# ones import aura.compiler.evaluator which transitively
# pulls in JIT).

# Issue #396: atomic-batch fiber safety + lockless helpers
# (remove-node / insert-child) + new stats fields. Uses
# CompilerService and the messaging bridge (for the
# g_fiber_set_yield_reason_mutation_boundary mock setter in
# AC1). Same link requirements as test_issue_393.

# Issue #1900: refine #1698 — strengthen mutate:atomic-batch
# strong atomicity + expand dispatch table 5 → 14 ops.
# Validates: (a) all 14 sub-ops work in batch; (b)
# atomic_batch_unsupported_op_total + interleaved_mutation_prevented
# metrics bump correctly; (c) 1000+ iter concurrent fiber stress
# runs clean. Pure CompilerService tests.


# Issue #398: optimize children_stable via zero-alloc
# callback. Pure FlatAST tests + a single CompilerService
# regression test for the Aura primitive. Minimal LLVM
# JIT link (uses aura.compiler.service in AC6).

# Issue #399: pre-reserve dirty side-table columns in
# add_node to avoid the resize() in mark_dirty's hot
# path. Pure AST-level tests (no CompilerService).

# Issue #326: Hygienic macros + EDSL integration coverage.
# 8 scenarios extending test_issue_120/121 to integration
# (CompilerService path, not parser-only). See
# tests/issues/test_issue_326.cpp for per-scenario docs.
# Issue #331: targeted dirty bitmask + query:pattern
# integration under mutate. 8 scenarios extending the
# basic dirty-API coverage from test_issue_138.
# Issue #330: dedicated unit tests for StructuralMutationGuard
# + ReaderLockGuard. 11 scenarios covering ctor/dtor, move
# semantics, exception unwind, generation monotonicity,
# multiple concurrent readers.
# Issue #327: incremental compilation e2e + epoch gate.
# 7 scenarios extending #326 + #331 with the
# (compile:relower-strategy) axis — pipeline decides
# 'none / 'incremental / 'full / 'unknown based on
# dirty-block count.
# Issue #322: dual-path SoA/EnvId invariants + arena
# compaction tests. 8 scenarios covering lookup
# consistency under mutations, compaction safety,
# observability primitives.
# Issue #324: Arena yield-safe compaction + observability.
# 5 scenarios covering existing compaction surface +
# new ArenaStats.compaction_yield_checks field placeholder.
# The actual fiber-yield hook is deferred (cross-module
# TLS + WorkerContext plumbing).
# Issue #345: stress testing for StructuralMutationGuard +
# generation_ stability. 5 scenarios covering long-iteration
# loop (configurable via AURA_345_ITERATIONS), concurrent
# readers + mutators, generation wrap-around, perf bench,
# rollback consistency.
# Issue #306: EDA — Extend Linear Ownership (OwnershipEnv +
# lowering_linear_types) to hardware resources (wires, regs,
# memories, ports) (P0 EDA track). 8 scenarios validating:
# 4 new hw_resource_* counters (wire/reg/mem/double-drive)
# + (query:linear-ownership-stats) primitive + OwnershipEnv
# 4 OwnershipState enum verification + bump helpers +
# 100-iter cycle + 8-thread concurrent + (gc-heap) integration
# + regression for #556 + #555 + #549.
aura_add_domain_test(test_hardware_resource_linear_ownership)
aura_domain_test_link_light(test_hardware_resource_linear_ownership)
# Issue #599: Compiler root epoch/version + GC synergy post-invalidate_function.
# 7 ACs: compiler-root-stats (schema 599), root-refresh on invalidate,
# stale/env-mismatch/dangling counters, multi-round monotonic + regression.
# Non-duplicative with #531 (closure-env-safety), #598 (linear-runtime).
aura_add_domain_test(test_root_epoch_gc_safety_post_invalidate)
aura_domain_test_link_light(test_root_epoch_gc_safety_post_invalidate)
# Issue #600: Per-block dirty + impact scope + closure bridge synergy for
# minimal re-lower in AI self-mod. 7 ACs: incremental-closure-stats
# (schema 600), blocks-relowered/bridge-hits/min-scope-win/jit-sync,
# multi-round monotonic + regression. Non-duplicative with #530/#429/#531.
aura_add_domain_test(test_incremental_perblock_closure_bridge_safety)
aura_domain_test_link_light(test_incremental_perblock_closure_bridge_safety)
# Issue #305: Propagate rich TypeId/TypeScheme from TypeChecker
# to IR for hardware optimization & synthesis (P0 EDA track).
# Issue #304: Aura -> Agentic EDA Roadmap (roadmap/vision,
# NOT a shipping task). 4 scenarios verifying the canonical
# roadmap doc (docs/ROADMAP-HARDWARE.md) is present + has
# all 3 phase sections + Issue #304 reference + decision
# doc cross-references + Status table. Future child issues
# will be filed per Phase 0/1/2 milestone.
# test_hardware_roadmap_acknowledged was deleted as part of the
# docs/ removal wave (Anqi 2026-07-19 directive — aura philosophy,
# no per-issue plan docs); the source-driven ACs above remain
# authoritative via future child issues.
# Issue #566: First batch of primitives demotion + full
# validation (P2, capstone of the primitives-demotion epic).
# 6 scenarios validating: primitive count, stdlib module
# consistency (7 modules), INDEX reachability, surface item
# reduction (>=20), decision doc presence (removed per Anqi
# 2026-07-19 directive — see test_issue_1650/1645/1651/1647.cpp
# check_design_doc_present rewrites for pattern), discoverability
# regression. Non-duplicative with #558-#565.
# test_primitives_demotion_batch1 was deleted as part of the
# docs/design/ removal commit (aura philosophy, no per-issue plan
# docs); the source-driven ACs above remain authoritative via the
# CMake-driven test wiring.
# Issue #565: Stdlib Infrastructure improvements (P1,
# parallel-safe). 5 scenarios validating: stdlib-organization
# spec doc + lib/std/INDEX.aura (5 discovery functions) +
# stdlib module consistency (.aura + .aura-type) + (export)
# coverage + consistency check. Non-duplicative with
# #558-#564.
aura_add_domain_test(test_stdlib_infrastructure)
aura_domain_test_link_light(test_stdlib_infrastructure)
# Issue #564: Core Builtins Selective Review (P3, long-term).
# 5 scenarios validating: lib/std/core.aura (new, 10 stdlib
# wrappers) + decision doc with STAY+DEMOTE tables + reusable
# review process + regression on engine core primitives.
# Non-duplicative with #558-#563.
aura_add_domain_test(test_core_builtins_review)
aura_domain_test_link_light(test_core_builtins_review)
# Issue #563: New/enhanced std/ast + std/workspace high-level
# modules (P2). 5 scenarios validating: lib/std/ast.aura
# (new, 6 stdlib functions) + lib/std/workspace.aura enhanced
# (+5 stdlib functions) + >= 12 engine primitives wrapped +
# decision doc + regression. Non-duplicative with
# #558-#562.
aura_add_domain_test(test_ast_workspace_modules)
aura_domain_test_link_light(test_ast_workspace_modules)
# Issue #2784: workspace:sync-from must rebind actual source body
# (never hardcoded identity lambda). tests/compiler/test_workspace_sync_from.cpp
aura_add_domain_test(test_workspace_sync_from)
aura_domain_test_link_light(test_workspace_sync_from)
# Issue #2785: workspace:switch single bind + COW epoch (no duplicate assign).
aura_add_domain_test(test_workspace_switch)
aura_domain_test_link_light(test_workspace_switch)
# Issue #2786: workspace:lock only updates active quick flag (symmetric unlock).
aura_add_domain_test(test_workspace_lock_unlock)
aura_domain_test_link_light(test_workspace_lock_unlock)
# Issue #2787: workspace:rollback-latest single walk (no O(N) mutation_id re-search).
aura_add_domain_test(test_workspace_rollback_latest)
aura_domain_test_link_light(test_workspace_rollback_latest)
# Issue #2788: workspace:rollback-to typed resolve (locked names_/sources_ pair).
aura_add_domain_test(test_workspace_rollback_to)
aura_domain_test_link_light(test_workspace_rollback_to)
# Issue #2789: workspace:delete recursive subtree (no orphan layers).
aura_add_domain_test(test_workspace_delete_subtree)
aura_domain_test_link_light(test_workspace_delete_subtree)
# Issue #2790: atomic-batch sub-op failure sets guard_ok (no partial commit).
aura_add_domain_test(test_atomic_batch_partial_failure)
aura_domain_test_link_light(test_atomic_batch_partial_failure)
# Issue #2791: rebind parse-error frees orphan parse appends (no flat leak).
aura_add_domain_test(test_rebind_parse_failure_no_leak)
aura_domain_test_link_light(test_rebind_parse_failure_no_leak)
# Issue #2792: rebind new-body MacroIntroduced hygiene (not only old_define).
aura_add_domain_test(test_rebind_new_body_hygiene)
aura_domain_test_link_light(test_rebind_new_body_hygiene)
# Issue #3374: lockless rebind (eval_flat_apply_mutate_rebind) new-body
# MacroIntroduced hygiene — #2792 twin for the atomic-batch path.
aura_add_domain_test(test_atomic_batch_rebind_hygiene_lockless)
aura_domain_test_link_light(test_atomic_batch_rebind_hygiene_lockless)
# Issue #4476: two-op atomic-batch in a top-level Soft file form — batch +
# ast:restore + eval-current runs the file once; a define with a batch RHS binds.
aura_add_domain_test(test_compiler_atomic_batch_file_mode)
aura_domain_test_link_light(test_compiler_atomic_batch_file_mode)
# Issue #3374 wire-up moved below to live alongside all_domain_test_targets
# (the add_custom_target for all_domain_test_targets comes after the early
# add_dependencies block; calling add_dependencies before the target
# exists errors out at cmake configure time).
# Issue #2793: replace-value Guard abort marks mutation_log RolledBack (no torn audit).
aura_add_domain_test(test_replace_value_audit_consistency)
aura_domain_test_link_light(test_replace_value_audit_consistency)
# Issue #2794: atomic-batch treats move-node same-pos / #f as soft no-op (not fail).
aura_add_domain_test(test_atomic_batch_move_noop)
aura_domain_test_link_light(test_atomic_batch_move_noop)
# Issue #2795: rebind old body NodeId captured post-parse; rollback rejects free slots.
aura_add_domain_test(test_rebind_rollback_nodeid_validity)
aura_domain_test_link_light(test_rebind_rollback_nodeid_validity)
# Issue #2796: atomic-batch abort skips linear_post_mutate_enforce_all (no metric noise).
aura_add_domain_test(test_atomic_batch_rollback_metric_noise)
aura_domain_test_link_light(test_atomic_batch_rollback_metric_noise)
# Issue #2797: replace-subtree new-body MacroIntroduced hygiene (not only target).
aura_add_domain_test(test_replace_subtree_new_body_hygiene)
aura_domain_test_link_light(test_replace_subtree_new_body_hygiene)
# Issue #2798: replace-pattern frees parse orphans on skip / zero-replace.
aura_add_domain_test(test_replace_pattern_no_match_no_leak)
aura_domain_test_link_light(test_replace_pattern_no_match_no_leak)
# Issue #2799: tweak-literal Guard/batch abort marks mutation_log RolledBack.
aura_add_domain_test(test_tweak_literal_audit_consistency)
aura_domain_test_link_light(test_tweak_literal_audit_consistency)
# Issue #2800: replace-pattern multi-match StableNodeRef two-phase NodeId stability.
aura_add_domain_test(test_replace_pattern_multi_match_nodeid_stability)
aura_domain_test_link_light(test_replace_pattern_multi_match_nodeid_stability)
# Issue #2801: move-node MacroIntroduced hygiene (#142 parity with replace-subtree).
aura_add_domain_test(test_move_node_hygiene)
aura_domain_test_link_light(test_move_node_hygiene)
# Issue #2802: replace-pattern local ASTArena isolates pattern from temp_arena_.
aura_add_domain_test(test_atomic_batch_replace_pattern_sibling)
aura_domain_test_link_light(test_atomic_batch_replace_pattern_sibling)
# Issue #2803: move-node reattaches on insert failure (no NULL_NODE dangling hole).
aura_add_domain_test(test_move_node_partial_failure_no_dangling)
aura_domain_test_link_light(test_move_node_partial_failure_no_dangling)
# Issue #2804: clone-walk rename_binding gensym-map-size ceiling (parity pre-scan).
aura_add_domain_test(test_clone_walk_gensym_ceiling)
aura_domain_test_link_light(test_clone_walk_gensym_ceiling)
# Issue #2805: dotted-rest fallback must not rename hygiene_builtins via name_map.
aura_add_domain_test(test_dotted_rest_builtin_rename)
aura_domain_test_link_light(test_dotted_rest_builtin_rename)
# Issue #2806: clone_macro_body recursion depth is explicit (concurrent-safe).
aura_add_domain_test(test_concurrent_clone_hygiene_depth)
aura_domain_test_link_light(test_concurrent_clone_hygiene_depth)
# Issue #3303: ConcurrentCloneGuard nested steal visibility + stable
# agent-facing reason on steal-abort (depth==0-only arm left a residual
# race window; old store(3,...) used kHygieneLimitReasonPassLimit which
# was semantically wrong for steal-abort).
aura_add_domain_test(test_concurrent_clone_steal_abort_visibility)
aura_domain_test_link_light(test_concurrent_clone_steal_abort_visibility)
# Issue #3304: unify Agent-stable reject reasons + harden lightweight /
# fine_rollback MacroIntroduced restore (MacroSelfEvo deny uses parallel
# kCapabilityDenyReason* family; refactored direct store(2,...) / store(3,...)
# sites to public note_hygiene_last_limit_reason API).
aura_add_domain_test(test_capability_macro_self_evo_reason_uniformity)
aura_domain_test_link_light(test_capability_macro_self_evo_reason_uniformity)
# Issue #3305: dual-authority close — ir_typed_entry_commit_readiness_ok
# must also consult the last TypeLinearCommitProof face (same SSOT as
# linear_fast_path_ok / linear_move_drop_elision_ok). P0 typed-mutation
# residual: commit_readiness_live_policy() doesn't fill solve_status /
# linear_ok from the last proof, so mid-boundary IR entry could return
# true after a Reject proof was stamped while Move/Drop correctly blocks.
aura_add_domain_test(test_ir_typed_entry_proof_authority)
aura_domain_test_link_light(test_ir_typed_entry_proof_authority)
# Issue #3379: commit_readiness_live_policy fills solve_status / linear_ok
# / blame_ok / cs_has_work / truncated_reverify from the current commit
# TypeChecker (via TLS evaluator + C bridge in evaluator_mutation_boundary.cpp).
# IR/JIT Production entry now consults last_proof_outcome + invalidate_gen
# before depth==0 short-circuit (closes half-green residual after #2553 /
# #3130 / #3224). Quiet (no live TC) keeps today's face-only fill.
aura_add_domain_test(test_typed_audit_commit_readiness_live_policy)
aura_domain_test_link_light(test_typed_audit_commit_readiness_live_policy)
# Issue #3380: occurrence full-solve recover bound to live commit TypeChecker
# (no process-global last-TC-wins slot — half-green close of #2962 under
# steal × dual-Evaluator). C ABI in evaluator_mutation_boundary.cpp walks
# g_tls_audit_commit_readiness_evaluator → commit_type_checker_handle →
# TypeChecker::try_occurrence_hard_face_full_solve_recover. Ctor no longer
# installs a process-global recover hook; nullptr / no TLS → recover fail.
# Test-only override (aura_typed_audit_test_install_recover_override) lets
# hermetic tests drive recover scenarios without a real Evaluator.
aura_add_domain_test(test_typed_audit_commit_readiness_recover_acl)
aura_domain_test_link_light(test_typed_audit_commit_readiness_recover_acl)
# Issue #3558: linear_fast_path_ok depth OR-semantics race-window fix.
# Three sites (typed_mutation_audit.h linear_fast_path_ok mid-boundary arm,
# linear_ir_fastpath_try_skip #3238 re-sample, typed_mutation_audit_hooks.cpp
# aura_linear_fast_path_depth_or_densify_block) replace max-style pick
# (`override >= 0 ? override : depth`) with independent OR checks. Mid-boundary
# override=0 flip no longer lets MoveOp elision slip through while actual
# depth > 0. Source-cite only — full runtime needs live evaluator with
# enter_mutation_boundary() + concurrent fiber flipping override mid-boundary;
# covered by existing #3006 (depth-or-densify block) and #3085 (rehydrate-miss)
# regression tests through the full mutate flow. Linter:
# scripts/coverage/modules/linear_fast_path_or_semantics.py.
aura_add_domain_test(test_linear_fast_path_or_semantics)
# Issue #3559: ADT exhaustiveness production/Full hard-reject after variant
# mutate. evaluator_eval_flat.cpp match-check path (tree-walker) consults
# `production_hard_face_active()` (#3556 centralized hard-face gate) and
# hard-rejects (returns error EvalValue) on non-exhaustive match under
# Production/Full. Soft / Sampled / audit-only keeps observe-only behavior
# (counter bumps, no reject). New `adt_exhaustiveness_hard_reject_face`
# atomic (sibling of `adt_exhaustiveness_hard_gate_wired{1}`, NOT inserted
# in metrics middle). Source-cite only — full runtime needs live evaluator
# with ADT registry + match expression + soft→Production strategy switch
# mid-eval; covered by existing #2223 ADT exhaustiveness invariant tests.
# Linter: scripts/coverage/modules/adt_exhaustiveness_production_hard.py.
aura_add_domain_test(test_adt_exhaustiveness_production_hard)
# Issue #3560: DeadCoercion decision cache doesn't sense type_id /
# narrow_evidence drift. `current_narrow_evidence(NodeId)` read API in
# castop_typed_meta.h reads from existing flat.provenance +
# g_dead_coercion_ir_narrow_evidence_hits atomic (no new storage).
# DeadCoercionPass::run re-verify consults the read API + bumps sibling
# mismatch atomic on drift. coercion_map.ixx apply_coercion_map identity-
# elision branch also writes to narrow_evidence cache (sibling, NOT in
# metrics middle). Source-cite only — full runtime needs live evaluator +
# typed_mutate mid-castop + ADT/type registry for type_id drift; covered
# by existing #3102 AC4 + #3440 persist-reject regression tests through
# the full mutate flow. Linter:
# scripts/coverage/checks/check_dead_coercion_decision_invalidate.py.
aura_add_domain_test(test_dead_coercion_decision_invalidate)
# Issue #3382: lightweight / render abort clears type/linear + coercion +
# occurrence persist authority. Full abort body already has the ordered
# restore (#3281: IR force-dirty → proof clear → coercion rewind →
# occurrence restore → dual-clear → persist clear). Lightweight failure
# branch (render hot path / region-mode Guards / #1355 #2121) only did
# rollback_render_lightweight_checkpoint + rollback_to_size +
# defuse_index_ = nullptr — left last_proof_outcome + last_coercions_ +
# TLS coerced nodes + occurrence persist buffer live while the log was
# rolled back (half-green close of #3030/#3102/#3158). Fix: reuse the
# same helpers as the full abort body — but without the dual-topology
# walk (that's why lightweight exists: no children_ snapshot, no parent_
# rebuild). Production/Full: helpers run. Soft/Off: helpers early-out /
# observe-only (no extra structural writes, AC5). No new query key; no
# new proof schema. AC1-AC5 source-cite in the test.
aura_add_domain_test(test_type_linear_lightweight_abort_clear)
aura_domain_test_link_light(test_type_linear_lightweight_abort_clear)
# Issue #2807: pre_scan treats unquote-splicing as caller-scope (like unquote).
aura_add_domain_test(test_unquote_splicing_hygiene)
aura_domain_test_link_light(test_unquote_splicing_hygiene)
# Issue #2808: stamp_rest_param_hygiene sets SyntaxMarker::MacroIntroduced.
aura_add_domain_test(test_stamp_rest_param_hygiene_marker)
aura_domain_test_link_light(test_stamp_rest_param_hygiene_marker)
# Issue #2809: expand_inner_macros qq-unwrap uses targeted restamp (not full O(N)).
aura_add_domain_test(test_qq_unwrap_targeted_restamp)
aura_domain_test_link_light(test_qq_unwrap_targeted_restamp)
# Issue #2810: clone_macro_body provenance repin dual-writes per-CompilerMetrics.
aura_add_domain_test(test_clone_provenance_per_evaluator)
aura_domain_test_link_light(test_clone_provenance_per_evaluator)
# Issue #2811: rename_binding_pre ceiling deny must not advance hyg_ctr (serial drift).
aura_add_domain_test(test_gensym_ceiling_serial_drift)
aura_domain_test_link_light(test_gensym_ceiling_serial_drift)
# Issue #2812: post-mutate cascade BFS invalidate after Guard unlock (closure capture).
aura_add_domain_test(test_cascade_bfs_invalidate_after_guard)
aura_domain_test_link_light(test_cascade_bfs_invalidate_after_guard)
# Issue #2813: cascade must not silently skip ir_cache_v2 re-lower when fn null.
aura_add_domain_test(test_cascade_relower_silent_skip)
aura_domain_test_link_light(test_cascade_relower_silent_skip)
# Issue #2814 M7: capture_audit_event_forced linked to invariant enforcement.
aura_add_domain_test(test_capture_audit_event_forced_enforcement_link)
aura_domain_test_link_light(test_capture_audit_event_forced_enforcement_link)
# Issue #2815: cascade marks all Define NodeIds for a name (not first-wins).
aura_add_domain_test(test_cascade_multi_define_stale)
aura_domain_test_link_light(test_cascade_multi_define_stale)
# Issue #2816: cascade path2 O(N+M) define-by-sym index (not O(N×M)).
aura_add_domain_test(test_cascade_path2_define_index)
aura_domain_test_link_light(test_cascade_path2_define_index)
# Issue #2817: cascade skips defuse_touch for ghost names (no live Define).
aura_add_domain_test(test_cascade_defuse_touch_null_define)
aura_domain_test_link_light(test_cascade_defuse_touch_null_define)
aura_add_domain_test(test_should_audit_sampled_default)
aura_domain_test_link_light(test_should_audit_sampled_default)
aura_add_domain_test(test_audit_trail_lockfree)
aura_domain_test_link_light(test_audit_trail_lockfree)
# Issue #3465: mutation WAL → SE rebuild reason stability (standalone;
# also covered in test_security_event_wal_replay).
aura_add_domain_test(test_mutation_audit_wal)
aura_domain_test_link_light(test_mutation_audit_wal)
aura_add_domain_test(test_alloc_block_seal_last)
aura_domain_test_link_light(test_alloc_block_seal_last)
aura_add_domain_test(test_enable_soa_dual_emit_no_reset)
aura_domain_test_link_light(test_enable_soa_dual_emit_no_reset)
aura_add_domain_test(test_run_one_epoch_default)
aura_domain_test_link_light(test_run_one_epoch_default)
aura_add_domain_test(test_run_one_yield_hook_actual)
aura_domain_test_link_light(test_run_one_yield_hook_actual)
aura_add_domain_test(test_dirty_pipeline_counter_isolation)
aura_domain_test_link_light(test_dirty_pipeline_counter_isolation)
aura_add_domain_test(test_emit_soa_source_marker_propagation)
aura_domain_test_link_light(test_emit_soa_source_marker_propagation)
aura_add_domain_test(test_self_func_active_invariant)
aura_domain_test_link_light(test_self_func_active_invariant)
aura_add_domain_test(test_run_one_requires_expression_partial)
aura_domain_test_link_light(test_run_one_requires_expression_partial)
aura_add_domain_test(test_linear_ownership_branch_cellget)
aura_domain_test_link_light(test_linear_ownership_branch_cellget)
aura_add_domain_test(test_linear_ownership_refcount_inc)
aura_domain_test_link_light(test_linear_ownership_refcount_inc)
aura_add_domain_test(test_dce_pass_variable_args)
aura_domain_test_link_light(test_dce_pass_variable_args)
aura_add_domain_test(test_tco_dead_block_accumulation)
aura_domain_test_link_light(test_tco_dead_block_accumulation)
aura_add_domain_test(test_tco_arg_base_oob)
aura_domain_test_link_light(test_tco_arg_base_oob)
aura_add_domain_test(test_tco_jump_terminator_emitted)
aura_domain_test_link_light(test_tco_jump_terminator_emitted)
aura_add_domain_test(test_dce_branch_block_id_overprotect)
aura_domain_test_link_light(test_dce_branch_block_id_overprotect)
# Issue #562: Audit + demote query: namespace primitives
# (P1). 8 scenarios validating: lib/std/query.aura (high-
# level Agent API with 5 stdlib functions) + 12 demotion
# candidates identified in decision doc (Tier 1 + Tier 2) +
# stdlib wrapper safety + regression for core primitives.
# Non-duplicative with #558 + #559 + #560 + #561.
aura_add_domain_test(test_query_namespace_audit)
aura_domain_test_link_light(test_query_namespace_audit)
# Issue #561: Review and demote synthesize: namespace
# primitives (P1). 9 scenarios validating: (query:templates)
# engine-level accessor (replaces demoted primitive) +
# 3 remaining synthesize:* primitives still registerable +
# stdlib wrapper file + decision doc + lint hint removal +
# regression. Non-duplicative with #558 (decision framework)
# + #559 (classification) + #560 (stats unification).
aura_add_domain_test(test_synthesize_namespace_demotion)
aura_domain_test_link_light(test_synthesize_namespace_demotion)
# Issue #560: Unify *-stats primitives via std/stats.aura +
# (stats:list) + (stats:count) meta-primitives (P1). 10
# scenarios validating: (stats:list) returns 39+ entries,
# (stats:count) returns integer, std/stats wrappers route
# correctly to existing primitives, prefix filter works,
# (stats:get "all") bundles every counter, regression
# covers #543-#531 + define/eval. Non-duplicative with
# #543-#556 + #531.
aura_add_domain_test(test_stats_module_unification)
aura_domain_test_link_light(test_stats_module_unification)
# Issue #531: Live IRClosure/EnvFrame/bridge_epoch +
# linear_ownership_state safety post-invalidate_function +
# GC synergy (Memory-Safety Core, Prompt6 review). 10
# scenarios validating: 4 new closure-env-safety counters
# on CompilerMetrics + 4 CompilerService accessors + bump
# helpers + new (query:closure-env-safety-stats) primitive
# + recursive closure + invalidate cycle + 100-iter cycle +
# (gc-heap) integration + regression. Non-duplicative
# production memory-safety surface.
aura_add_domain_test(test_compiler_closure_env_safety_post_invalidate)
aura_domain_test_link_light(test_compiler_closure_env_safety_post_invalidate)
# Issue #556: Concurrency Safety of workspace_mtx_ +
# Fiber Yield + Per-Fiber MutationBoundaryGuard Stack
# in Multi-Agent EDSL Orchestration (P0). 9 scenarios
# validating: 2 new Task1 EDSL concurrency counters
# (unsafe_boundary_attempts + lock_contention_us) + new
# (query:edsl-concurrency-stats) primitive + 8-thread ×
# 100 concurrent mutate+query + Scheduler + 8 fibers ×
# 50 yields + 1000-iter stress + (gc-heap) + bump helper
# test + regression. Non-duplicative refinement of
# #546/#332 focused on Task1 EDSL locking + Guard/fiber
# paths.
aura_add_domain_test(test_edsl_concurrent_fiber_boundary_task1)
aura_domain_test_link_light(test_edsl_concurrent_fiber_boundary_task1)
# Issue #555: MutationBoundaryGuard + mark_dirty_upward +
# defuse_version_ + Incremental Type/Occurrence Narrowing
# Post-Mutate for Reliable Typed AI Self-Mod (P0). 9
# scenarios validating: 4 new Task1 typed-mod counters +
# new (query:typed-mutation-stats-task1) primitive +
# guard_dirty_epoch under mutate + 200-iter cycle +
# dirty_propagation under mark_dirty_upward + 8-thread
# concurrent + (gc-heap) + regression. Non-duplicative
# refinement of #550 (Task6 review) focused on Task1
# EDSL mutate + Guard + dirty propagation paths.
aura_add_domain_test(test_incremental_typed_selfmod_dirty_narrowing)
aura_domain_test_link_light(test_incremental_typed_selfmod_dirty_narrowing)
# Issue #3381 / #3474: production facade + dirty_names snapshot — FIFO
# called_by cone at peel entry (and after facade success). After
# production facade early-return, #3345 dirties direct called_by only;
# #3381 one-hop union left transitive h clean. #3474 snapshots the same
# FIFO called_by walk Soft already uses and mark_caller_body_dirty each
# reachable caller. Shared dep_graph_mtx_ only — no erase, no generation
# bump. If deferred_hybrid_gen moved since gen0, the #3283 fail-closed
# shape takes full for the cone. Soft/Off + clean (armed==0) skips the
# block. Existing Strict force-dirty of ALL callers (#3165/#3187) at
# fail_closed_soft_dual_graph_parity_before_partial_ remains
# authoritative. Non-duplicative to #3345 (depth-1 hybrid visibility).
# No new query schema; reuses partial_forced_full_by_impact_total /
# should_relower_total / incremental_soundness_mismatch_prod_total.
aura_add_domain_test(test_incremental_facade_dirty_names_snapshot)
aura_domain_test_link_light(test_incremental_facade_dirty_names_snapshot)
# Issue #554: query:pattern + tag_arity_index Incremental
# Issue #553: End-to-End Atomic Batch Mutate + Full
# mutation_log_ Rollback + MutationBoundaryGuard + Fiber
# Safety for Reliable AI Multi-Step Self-Evolution (P0).
# 9 scenarios validating: new (query:mutation-log-stats)
# primitive + atomic_batch happy/rollback paths +
# 50-iter stress + 8-thread concurrent + (gc-heap) +
# regression. Non-duplicative refinement of #529 focused
# on Task1 EDSL primitives + Guard/fiber paths.
aura_add_domain_test(test_atomic_batch_rollback_fiber_task1)
aura_domain_test_link_light(test_atomic_batch_rollback_fiber_task1)
# Issue #529: Atomic batch + Guard rollback closed-loop observability.
aura_add_domain_test(test_atomic_batch_rollback_closed_loop)
aura_domain_test_link_light(test_atomic_batch_rollback_closed_loop)
# Issue #552: StableNodeRef + generation_ + COW/Fiber/
# Provenance Safety for Reliable Long-Running AI
# Multi-Round Query → Mutate → Eval Loops (P0). 9
# scenarios validating: 5 EDSL stability counters + new
# (query:edsl-stability-stats) primitive + cross_cow
# under mutate:* + validate loop + 500-iter heavy EDSL
# cycle + query:*-stable primitive integration + 8-thread
# concurrent + (gc-heap) + regression. Non-duplicative
# refinement of #549 (Task6 review) focused on Task1 EDSL
# primitives (mutate:* + query:*-stable).
aura_add_domain_test(test_stable_ref_provenance_fiber_cow)
aura_domain_test_link_light(test_stable_ref_provenance_fiber_cow)
# Issue #551: Post-Mutation Reflection/auto_validate +
# Guard Impact Snapshot + Schema Validation Hook for
# Code-as-Data Closed Loop (P0). 9 scenarios validating:
# 4 new reflect/snapshot counters + new
# (query:reflect-postmutate-stats) primitive +
# impact_snapshot_count under mutate load + 200-iter
# cycle + schema_validation setters + 8-thread concurrent
# + (gc-heap) integration + regression. Non-duplicative
# with #535/#525/#504/#502/#514 (prior reflect/Guard work).
# Issue #454: Reflection-to-EDSL bridge closed loop (FlatAST/marker/mutate).

# Issue #594: Static reflection self-mod validation hook (Task6).
aura_add_domain_test(test_static_reflect_selfmod_validation_task6)
aura_domain_test_link_light(test_static_reflect_selfmod_validation_task6)
# Issue #550: Dirty/Epoch Propagation + Incremental
# solve_delta + Occurrence Re-Narrowing + Pass Short-Circuit
# for reliable typed self-mod (P0). 9 scenarios validating:
# 4 new dirty/narrowing counters + 2 new query primitives
# (typed-mutation-stats + dirty-impact) + narrowing refresh
# under mutate load + 200-iter typed mutate cycle + 8-thread
# concurrent typed mutate + (gc-heap) + regression.
# Non-duplicative with #536/#537/#526/#509/#518 (impl).
# ── Issue test bundles (restored; accidentally dropped in wave 8 #1978) ──
# One fat executable per link profile — see scripts/tools/gen_test_bundles.py
# and tests/bundles/test_bundle_runner.{hh,cpp}.
aura_add_test_bundle(light)
aura_add_test_bundle(jit_late1)
# DISABLED (#5247, 65643af85): jit_late2 / jit_late3 mains call
# aura_test_*_run() entry points the member TUs do not define
# (gen_test_bundles.py emitted aura_test_dead_coercion_elision_narrow_evidence_run
# and the same shape for the other members). Do not add these bundles to
# all_domain_test_targets until each member defines its entry.
# aura_add_test_bundle(jit_late2)
# aura_add_test_bundle(jit_late3)
aura_add_test_bundle(light_late)

# Default issue-suite build: the 12 profile bundles (not 200+ standalones).
add_custom_target(all_domain_test_targets ALL)
# Issue #5147: the same-body rebind suite is created above, before this
# aggregate exists. Attach it here.
add_dependencies(all_domain_test_targets test_rebind_same_body)
# #5429/#5430: the long-red LLVM spec-JIT test and the ast hotpath bench
# join the issue farm so they are built/run on every main push (and the
# nightly arm64 job records the platform-specific #398 timing).
if(LLVM_FOUND)
    add_dependencies(all_domain_test_targets test_spec_jit)
endif()
add_dependencies(all_domain_test_targets ast_hotpath_bench)
# Issue #5148: created above, before this aggregate exists.
add_dependencies(all_domain_test_targets test_restore_forward_ref)
# Issue #3374 (was previously above — moved here so the add_dependencies
# target exists when called).
add_dependencies(all_domain_test_targets test_atomic_batch_rebind_hygiene_lockless)
# Issue #2315: chaos soak registered above with EXCLUDE_FROM_ALL; opt-in
# via AURA_CHAOS_STEAL_GC but still buildable under the aggregate target.
add_dependencies(all_domain_test_targets test_chaos_steal_mutation_gc)
# Issue #2381: concurrent compact_hook shape_inval atomic stress.
# Issue #2382: ASTArena dtor clears hooks before teardown.
# Issue #2383: has_on_compact_hook lock parity.
# DISABLED (#5247): same missing aura_test_*_run entry points as the
# jit_late2 / jit_late3 bundles above. Not dependencies of the PR issue-farm.
# add_dependencies(all_domain_test_targets test_bundle_jit_late2)
# add_dependencies(all_domain_test_targets test_bundle_jit_late3)


aura_add_domain_test(test_envframe_epoch_batch)
aura_domain_test_link_llvm_jit(test_envframe_epoch_batch)
add_dependencies(all_domain_test_targets test_envframe_epoch_batch)
aura_add_domain_test(test_envframe_truncate_epoch)
aura_domain_test_link_llvm_jit(test_envframe_truncate_epoch)
add_dependencies(all_domain_test_targets test_envframe_truncate_epoch)

# tests/reflect/ hygiene consolidation (R3 renamed edsl → reflect).
# Prefer extending these over new test_edsl_* / test_reflect_* singles.
aura_add_domain_test(test_reflect_pattern_hygiene_batch)
aura_domain_test_link_light(test_reflect_pattern_hygiene_batch)
add_dependencies(all_domain_test_targets test_reflect_pattern_hygiene_batch)

aura_add_domain_test(test_reflect_macro_hygiene_batch)
aura_domain_test_link_light(test_reflect_macro_hygiene_batch)
add_dependencies(all_domain_test_targets test_reflect_macro_hygiene_batch)

# Issue #2018: rest-param hygiene in clone_macro_body + hygienic rest expand.
aura_add_domain_test(test_rest_param_hygiene_self_evo)
aura_domain_test_link_light(test_rest_param_hygiene_self_evo)
add_dependencies(all_domain_test_targets test_rest_param_hygiene_self_evo)


# Issue #2239: complete rest-param + nested quasiquote hygiene + schema_cache
# stamping visibility (qq-aware pre_scan + stamp_rest_param_hygiene helper
# at both rest-list allocation sites + per-rest + per-qq metrics + query
# primitive hash upgrade).
# Standalone target stays off (#5247). The TU is a source of
# test_macro_hygiene_batch, which is on all_domain_test_targets.
# 65643af85 dropped the standalone link: extern decls were in
# aura::compiler::macro_exp while the definitions lived in
# aura::compiler::macro_expansion. Do not register a second binary.
# aura_add_domain_test(test_rest_param_nested_qq_hygiene)
# aura_domain_test_link_llvm_jit(test_rest_param_nested_qq_hygiene)
# add_dependencies(all_domain_test_targets test_rest_param_nested_qq_hygiene)

# Issue #2019: MacroIntroduced restamp after expand → FlatAST.
aura_add_domain_test(test_macro_restamp_after_flat)
aura_domain_test_link_light(test_macro_restamp_after_flat)
add_dependencies(all_domain_test_targets test_macro_restamp_after_flat)
# Issue #2235: production-grade cross-FlatAST clone_macro_body
# hygiene gate (always-on validate + sandbox-strict forced restamp;
# Issue #2096: per-cloned-subtree MacroIntroduced restamp stability
# after expand in mutate paths (NodeId-rooted helper + counter + query surface).
aura_add_domain_test(test_macro_intro_restamp)
aura_domain_test_link_light(test_macro_intro_restamp)
add_dependencies(all_domain_test_targets test_macro_intro_restamp)
# Issue #3151: expand_inner_macros must pass SyntaxMarker::MacroIntroduced
# to clone_macro_body (call-site gap; top-level eval_flat + macro_expand_all_body
# already pass MacroIntroduced; inner expand was dropping to default User).
aura_add_domain_test(test_macro_inner_expand_marker)
aura_domain_test_link_light(test_macro_inner_expand_marker)
add_dependencies(all_domain_test_targets test_macro_inner_expand_marker)
# Issue #3152: query:evolution-audit-decision must surface additive
# forensic-source enum (typed-trail-miss -> next-step guidance). Pure
# loads only — no WAL scan, no mutate, single-handler additive change.
# Parallel residual with #3149 last-se-reason (both in same handler).
aura_add_domain_test(test_evolution_audit_decision_forensic)
aura_domain_test_link_light(test_evolution_audit_decision_forensic)
add_dependencies(all_domain_test_targets test_evolution_audit_decision_forensic)
# Issue #3153: eval_flat dotted-rest + reexpand_call pair-spine call
# sites skipped stamp_rest_param_hygiene (helper dropped MacroIntroduced
# marker on rest-list spine). Helper already existed; this is a
# call-site residual only. Rest spine is now stamped parity with
# macro_expand_all / expand_inner_macros (single shared helper).
aura_add_domain_test(test_rest_param_hygiene_eval_flat)
aura_domain_test_link_light(test_rest_param_hygiene_eval_flat)
add_dependencies(all_domain_test_targets test_rest_param_hygiene_eval_flat)
# Issue #3154: pre_scan treated NodeTag::Quote as code, gensym'ing bindings
# under (quote (let ((x 1)) x)). Adjacent to closed #2807 (qq / unquote /
# unquote-splicing); residual is Quote node tag only. Quote is a first-class
# NodeTag — must be a data boundary, not template scope. Minimal early-return.
aura_add_domain_test(test_pre_scan_quote_boundary)
aura_domain_test_link_light(test_pre_scan_quote_boundary)
add_dependencies(all_domain_test_targets test_pre_scan_quote_boundary)
# Issue #4743: the operand of quote / ' is data — the parser no longer
# desugars special-form heads inside it ((quote (cond (a 1))) evaluated to 1,
# (quote (if a b c)) hung). Issue #4749: eval of a datum (list / symbol /
# number) runs the string path instead of silently returning ().
aura_add_domain_test(test_quote_datum_forms)
aura_domain_test_link_light(test_quote_datum_forms)
add_dependencies(all_domain_test_targets test_quote_datum_forms)
aura_add_domain_test(test_eval_quoted_datum)
aura_domain_test_link_light(test_eval_quoted_datum)
add_dependencies(all_domain_test_targets test_eval_quoted_datum)
# Issue #3155: FlatAST::compact_nodes() rebuilt live columns and remapped
# marker / macro_dirty / type_id / topology, but did NOT rebuild/remap
# provenance_ or schema_cache_. After ID remap, MacroIntroduced markers
# may still look present, but provenance / schema columns were indexed
# by OLD NodeIds → homology break for blame, type-cache hits, Agent
# closed-loop tracking. Residual of #3095 (abort×densify marker restore)
# and densify remap work. compact_nodes column set incompleteness only.
aura_add_domain_test(test_compact_nodes_provenance_schema_remap)
aura_domain_test_link_light(test_compact_nodes_provenance_schema_remap)
add_dependencies(all_domain_test_targets test_compact_nodes_provenance_schema_remap)
# Issue #3156: close value-only dual-track under production required
# (residual #3017 / #3093). `maybe_note_allocate_intermediate_` and
# `note_intermediate_create_with_cover_` both-null branch now fail-closed
# under required_active — inventory into intermediate_creates_ (pre-densify
# scan) + bump new g_intermediate_create_uncovered_under_required_total,
# NOT value_only_total. Soft / Off / render-hotpath single-load zero-cost
# contract preserved. No LifetimePin SSOT change. Lives in tests/core/
# per #81934/#81967.
aura_add_domain_test(test_arena_required_cover_no_value_only)
aura_domain_test_link_light(test_arena_required_cover_no_value_only)
add_dependencies(all_domain_test_targets test_arena_required_cover_no_value_only)
# Issue #3157: clone_macro_body depth/steal fail under production surface
# now rolls back target FlatAST additions (target.add_*) via the existing
# ExpandCheckpointGuard machinery from #3062 family (same helpers used by
# macro_expand_all_body pass-limit rollback). Closes the residual where
# NameMapCheckpoint only rolled back name_map, leaving orphan
# MacroIntroduced nodes reachable via size growth / free-list gaps.
# g_macro_clone_steal_abort_total + last_reject_reason=3 still fire (issue
# invariant). Soft / Off keeps historical half-write (zero-cost contract).
# Lives in tests/compiler/ per #81934/#81967.
aura_add_domain_test(test_macro_clone_target_atomicity)
aura_domain_test_link_light(test_macro_clone_target_atomicity)
add_dependencies(all_domain_test_targets test_macro_clone_target_atomicity)
# Issue #3158: abort must restore or clear CS occurrence_goals_ to entry
# authority under production/Full. Captures occurrence_entry_size at
# boundary enter + truncates occurrence_goals_ back to that size on
# abort (after dual-topology restore + proof + coercion clear, before
# any post-abort IR/JIT lookup). Soft / Off bumps observe counter only
# (zero-cost contract preserved). Closes residual half-green after
# failed high-freq mutate — non-duplicative of #3030 / #3102 / #2910
# / #2608 / #3082 (those close proof, coercion, persist, nested discard).
# Lives in tests/compiler/ per #81934/#81967.
aura_add_domain_test(test_occurrence_abort_restore)
aura_domain_test_link_light(test_occurrence_abort_restore)
add_dependencies(all_domain_test_targets test_occurrence_abort_restore)
# Issue #3376: outermost persist fail-closed (no half-green exits on
# fingerprint mismatch / ensure_occurrence_commit_or_recover return).
aura_add_domain_test(test_outermost_persist_fail_closed)
aura_domain_test_link_light(test_outermost_persist_fail_closed)
add_dependencies(all_domain_test_targets test_outermost_persist_fail_closed)
# Issue #3556: production hard-reject expected_fp==0 unstaged persist
# (residual #G1, typed-mutation x typed-system). Test in tests/compiler/
# (src/-aligned suite per #81934 / 2026-07-24 agent-repo rule).
aura_add_domain_test(test_occurrence_persist_rehydrate)
aura_domain_test_link_light(test_occurrence_persist_rehydrate)
add_dependencies(all_domain_test_targets test_occurrence_persist_rehydrate)
# Issue #3159: close residual half-green window where concurrent
# lookup_define_v2 during dual-topology restore could observe pre-abort
# IR if abort-force fence is published after topology restore starts
# (post-#3117 / #3069 residual). All 3 abort entry points in
# evaluator_mutation_boundary.cpp (MutationBoundary abort + typed_mutate
# fail path + dual-topology restore hook) publish
# begin_abort_ir_cache_force_fence() BEFORE topology mutation and run
# force_ir_cache_dirty_after_abort() AFTER. Soft / Off zero-cost
# preserved (fence only in abort path). Uses existing
# abort_ir_cache_force_dirty_total counter (no new middle-of-metrics
# per issue AC4). abort_force_hold_ test-only mechanism present for
# concurrent lookup injection. Lives in tests/compiler/ per
# #81934/#81967.
aura_add_domain_test(test_abort_ir_cache_fence_first)
aura_domain_test_link_llvm_jit(test_abort_ir_cache_fence_first)
add_dependencies(all_domain_test_targets test_abort_ir_cache_fence_first)
# Issue #2236: optional per-region / per-eval deopt-storm isolation
# in HotUpdateRegistry (per-AC2 cap 64 regions, overflow → global;
# Issue #2237: expose mutate:rollback-macro-introduced + query:by-marker
# primitives as first-class Agent-visible surface (build on existing
# #2176 unstamp C-linkage + #1914 by-marker query). Verifies:
#   - AC1: existing primitives registered + reachable
#   - AC2: unstamp + rollback + strict-audit counters visible via
#          query:macro-hygiene-stats (7 new keys)
#   - AC3: per-op counter monotonic
#   - AC4: Strict sandbox → MacroHygieneRollbackOnStrict audit emit
#   - AC5: back-compat of existing #1914 query surface
# Issue #2238: alloc-time / set_name-time policy for anonymous /
# sid=0 AOT-bound closures. Default permissive (today's behavior);
# opt-in via AURA_REQUIRE_STABLE_ID_FOR_AOT=1 or
# aura_set_require_stable_id_for_aot(1). When ON, anonymous closures
# get MustDeopt set at aura_closure_set_name time
# Issue #2098: clone_macro_body schema_cache + dirty/provenance
# propagation for rest-param + nested paths (metrics layer + tests).
aura_add_domain_test(test_macro_schema_dirty_propagate)
aura_domain_test_link_light(test_macro_schema_dirty_propagate)
add_dependencies(all_domain_test_targets test_macro_schema_dirty_propagate)
# Issue #2097: per-fiber hygiene metrics for Agent query under
# concurrent self-evo / fiber-steal (refine Macro Hygiene review §7.2).
aura_add_domain_test(test_macro_fiber_hygiene)
aura_domain_test_link_llvm_jit(test_macro_fiber_hygiene)
add_dependencies(all_domain_test_targets test_macro_fiber_hygiene)

# Issue #2020: Agent-visible reflect:hygiene-stats + provenance-blame.
aura_add_domain_test(test_reflect_hygiene_agent_diagnostics)
aura_domain_test_link_light(test_reflect_hygiene_agent_diagnostics)
add_dependencies(all_domain_test_targets test_reflect_hygiene_agent_diagnostics)


# Issue #2021: macro hygiene depth + concurrent peak observability.
aura_add_domain_test(test_macro_hygiene_depth_concurrent_obs)
aura_domain_test_link_light(test_macro_hygiene_depth_concurrent_obs)
add_dependencies(all_domain_test_targets test_macro_hygiene_depth_concurrent_obs)

# Issue #2022: MacroIntroduced preserved across JIT/AOT native metadata.
aura_add_domain_test(test_jit_macro_introduced_preserve)
aura_domain_test_link_llvm_jit(test_jit_macro_introduced_preserve)
add_dependencies(all_domain_test_targets test_jit_macro_introduced_preserve)

# Issue #2023: MacroSelfEvo capability boundary for agent macro expansion.
aura_add_domain_test(test_macro_self_evo_capability)
aura_domain_test_link_light(test_macro_self_evo_capability)
add_dependencies(all_domain_test_targets test_macro_self_evo_capability)
# Issue #3378: check_macro_self_evo at clone/expand-all uses Evaluator
# principal (caller_principal) instead of process default_tenant. Grants
# path already does this (#3145 AC4); this closes the check-path residual.
aura_add_domain_test(test_macro_self_evo_check_evaluator_principal)
aura_domain_test_link_light(test_macro_self_evo_check_evaluator_principal)
add_dependencies(all_domain_test_targets test_macro_self_evo_check_evaluator_principal)

# Issue #2024: occurrence narrowing provenance chain completeness.
aura_add_domain_test(test_occurrence_provenance_chain_completeness)
aura_domain_test_link_light(test_occurrence_provenance_chain_completeness)
add_dependencies(all_domain_test_targets test_occurrence_provenance_chain_completeness)

# Issue #2025: DeadCoercionEliminationPass default pipeline + AST/IR synergy.
aura_add_domain_test(test_dead_coercion_pipeline_wire)
aura_domain_test_link_light(test_dead_coercion_pipeline_wire)
add_dependencies(all_domain_test_targets test_dead_coercion_pipeline_wire)

# Issue #2026: linear ownership + provenance consistency post-steal / GC.
aura_add_domain_test(test_linear_provenance_steal_gc_closed_loop)
aura_domain_test_link_light(test_linear_provenance_steal_gc_closed_loop)
add_dependencies(all_domain_test_targets test_linear_provenance_steal_gc_closed_loop)

# Issue #2027: composite / nested txn typed + linear invariant audit.
aura_add_domain_test(test_composite_nested_txn_invariant_audit)
aura_domain_test_link_light(test_composite_nested_txn_invariant_audit)
add_dependencies(all_domain_test_targets test_composite_nested_txn_invariant_audit)

# Issue #2028: constraint solver surface + cross-delta occurrence/Let-Poly/ADT.
aura_add_domain_test(test_constraint_solver_surface_cross_delta)
aura_domain_test_link_light(test_constraint_solver_surface_cross_delta)
add_dependencies(all_domain_test_targets test_constraint_solver_surface_cross_delta)

# Issue #2029: Full-strategy per-category partial recovery before structural rollback.
aura_add_domain_test(test_full_strategy_partial_recovery)
aura_domain_test_link_light(test_full_strategy_partial_recovery)
add_dependencies(all_domain_test_targets test_full_strategy_partial_recovery)

# Issue #2030: blame completeness + occurrence hit-rate agent query surface.
aura_add_domain_test(test_blame_occurrence_agent_ratios)
aura_domain_test_link_light(test_blame_occurrence_agent_ratios)
add_dependencies(all_domain_test_targets test_blame_occurrence_agent_ratios)

# Issue #2031: instruction-level impact scope + selective dirty.
aura_add_domain_test(test_instr_level_impact_scope)
aura_domain_test_link_light(test_instr_level_impact_scope)
add_dependencies(all_domain_test_targets test_instr_level_impact_scope)

# Issue #2032: dep_graph stale-edge reject + configurable partial-relower threshold.
aura_add_domain_test(test_dep_graph_partial_relower_threshold)
aura_domain_test_link_light(test_dep_graph_partial_relower_threshold)
add_dependencies(all_domain_test_targets test_dep_graph_partial_relower_threshold)

# Issue #2033: CacheEntryVersionStamp + bridge_epoch in should_relower.
aura_add_domain_test(test_cache_entry_version_stamp)
aura_domain_test_link_light(test_cache_entry_version_stamp)
add_dependencies(all_domain_test_targets test_cache_entry_version_stamp)


# Issue #2034: force instruction_dirty_ sync after cascade block dirty marks.
aura_add_domain_test(test_soa_cascade_instr_dirty_sync)
aura_domain_test_link_light(test_soa_cascade_instr_dirty_sync)
add_dependencies(all_domain_test_targets test_soa_cascade_instr_dirty_sync)


# Issue #2035: HotUpdateRegistry dirty notify + region-mask reemit from cascade.
aura_add_domain_test(test_hot_update_cascade_dirty_reemit)
aura_domain_test_link_llvm_jit(test_hot_update_cascade_dirty_reemit)
add_dependencies(all_domain_test_targets test_hot_update_cascade_dirty_reemit)

# Issue #2036: PCV children_ migration complete + SafePCVSpan default APIs.
aura_add_domain_test(test_pcv_children_safe_default_migration)
aura_domain_test_link_light(test_pcv_children_safe_default_migration)
add_dependencies(all_domain_test_targets test_pcv_children_safe_default_migration)

# Issue #2037: MacroIntroduced FailOnStale + stamp on mutate hotpaths.
aura_add_domain_test(test_hygiene_mutate_closed_loop)
aura_domain_test_link_light(test_hygiene_mutate_closed_loop)
add_dependencies(all_domain_test_targets test_hygiene_mutate_closed_loop)

# Issue #3793: replace-pattern macro keyword unify (:allow-macro? primary,
# old query-side spellings as compat aliases; one include + gate bool).
aura_add_domain_test(test_replace_pattern_allow_macro_unify)
aura_domain_test_link_light(test_replace_pattern_allow_macro_unify)
add_dependencies(all_domain_test_targets test_replace_pattern_allow_macro_unify)

# Issue #3131: scalar/metadata mutate MacroIntroduced hygiene (record-patch
# closed-loop). replace-type / replace-value / tweak-literal guards preserved
# (#3115 / #373); record-patch body adds reject_structural_macro_hygiene +
# propagate_macro_introduced_marker. No tests/issues/test_issue_3131.cpp.
aura_add_domain_test(test_scalar_mutate_record_patch_hygiene)
aura_domain_test_link_light(test_scalar_mutate_record_patch_hygiene)
add_dependencies(all_domain_test_targets test_scalar_mutate_record_patch_hygiene)

# Issue #3132: MacroSelfEvo chokepoint at outermost post_mutation_macro_reexpand
# entry. macro_expand_all + clone_macro_body #2023 chokepoints preserved;
# post_mutation_macro_reexpand now routes through check_macro_self_evo at the
# entry (existing #2023 deny counter + #3028 reason surface). No new query
# keys. No tests/issues/test_issue_3132.cpp (#81967).
aura_add_domain_test(test_macro_self_evo_reexpand_chokepoint)
aura_domain_test_link_light(test_macro_self_evo_reexpand_chokepoint)
add_dependencies(all_domain_test_targets test_macro_self_evo_reexpand_chokepoint)

# Issue #3133: hold-budget synthetic YieldReason::MutationBoundary injection
# on non-yielding holders (close #3071/#3035 residual). Fiber::inject_
# synthetic_mutation_boundary_yield() sets force_safepoint_requested_ +
# last_yield_reason_ synthetically; poll caller replaces request_force_
# safepoint() with inject() on subsequent polls. Existing #3035 + #3071
# counters reused. No tests/issues/test_issue_3133.cpp (#81967).
aura_add_domain_test(test_hold_budget_synthetic_yield_injection)
aura_domain_test_link_light(test_hold_budget_synthetic_yield_injection)
add_dependencies(all_domain_test_targets test_hold_budget_synthetic_yield_injection)
# Issue #3387 — PR-level short soak label (covers hold-after-cancel > 2×SLO).
set_tests_properties(test_hold_budget_synthetic_yield_injection_verification PROPERTIES LABELS "issue;soak-pr-short")

# Issue #3134: production-readiness residual-zero check fail-closed under
# production multi-worker (chaos soak gate). steal_safety_production_
# residual_zero_v_read() returns 1 iff production_defaults_active() is 0
# (Soft) OR both named residual counters (#2901/#3038 + #2957) are 0.
# Wired into schema-3073 production-readiness-soak-gate-wired + additive
# schema-3134 / issue-3134. Hot path steal_safety_transaction unchanged.
# No tests/issues/test_issue_3134.cpp (#81967).
aura_add_domain_test(test_steal_safety_production_residual_zero)
aura_domain_test_link_light(test_steal_safety_production_residual_zero)
add_dependencies(all_domain_test_targets test_steal_safety_production_residual_zero)
# Issue #3387 — PR-level short soak label (covers steal residual-zero + sticky-fail).
set_tests_properties(test_steal_safety_production_residual_zero_verification PROPERTIES LABELS "issue;soak-pr-short")

# Issue #3135: cascade-decision residual atomic — relower_dirty_defines
# drain + impact_ub + partial peel atomic vs concurrent record_dependency
# re-arm (residual of #3067/#3097). cascade_decision_mtx_ (std::mutex,
# ordered after dep_graph_mtx_ + mutate_mtx_) acquired by record_dependency
# reject path + relower_dirty_defines_from_workspace critical section +
# re-check immediately before peel. Soft + clean (armed==0) skips lock
# for zero cost. Existing #3067 drain + #3097 impact_ub consult +
# partial_forced_full_by_impact_total counter preserved.
# No tests/issues/test_issue_3135.cpp (#81967).
aura_add_domain_test(test_cascade_decision_residual_atomic)
aura_domain_test_link_light(test_cascade_decision_residual_atomic)
add_dependencies(all_domain_test_targets test_cascade_decision_residual_atomic)

# Issue #3136: relower-success-path bitmap coherence — stamp
# last_reemit_success_region_mask_ on each successful restamp so
# residual_force_mask = force & ~last_success shrinks for the
# just-covered region (closes success-path authority split between IR
# cache stamp and registry residual force; orthogonal to #3129
# entry-path completion). Service.ixx has 4 sites (store_ir_cache_v2 /
# partial peel / per-fn partial / test helper) gated by
# aura_production_defaults_active_probe() != 0 with fnv1a_64(name) & 63.
# Service_dirty.cpp has 2 sites (cascade-reemit root + dependent) gated
# with std::hash<std::string_view>{}(name_or_d) & 63 (cross-TU
# deterministic hash, libstdc++ _Hash_bytes process-stable). Soft / Off
# path is zero-cost (gate inline before the hash).
aura_add_domain_test(test_hot_update_relower_success_coverage)
aura_domain_test_link_light(test_hot_update_relower_success_coverage)
add_dependencies(all_domain_test_targets test_hot_update_relower_success_coverage)

# Issue #3095: post-restore macro hygiene invariant enforcement
# (refine #2959 / #3033 / #2099). After every successful
# abort_restore_dual_topology / restore_metadata_columns on the
# production surface, validate_macro_hygiene_invariants() must run
# and either pass (== 0) or hard-fail the mutation boundary with
# a stable reason (last_mutate_error_ + 3 orthogonal counters).
aura_add_domain_test(test_post_restore_macro_hygiene)
aura_domain_test_link_light(test_post_restore_macro_hygiene)
add_dependencies(all_domain_test_targets test_post_restore_macro_hygiene)

# Issue #3096: production-only bounded auto-heal when residual force
# bits age past threshold with exhausted retry budget (refine #3026
# / #2952 / #2601 / #2895). After 256 BoundaryExits with
# residual_force_mask != 0 + exhausted_min_dirty_retry_attempts_left == 0
# + not storm active, observe_residual_force_stale() drives one bounded
# min-dirty / coverage-verify pass via maybe_coverage_verify_min_dirty.
# Soft / Off is zero-cost (early-returned before auto-heal check).
aura_add_domain_test(test_residual_force_auto_heal)
aura_domain_test_link_light(test_residual_force_auto_heal)
add_dependencies(all_domain_test_targets test_residual_force_auto_heal)

# Issue #3097: hybrid deferred edges lag impact_upper_bound
# (refine #3067 / #2034 / #2110 / dual DepGraph). Production partial
# decision (impact_upper_bound_for_entry_) folds pending deferred hybrid
# edges contribution before should_partial_relower_impact_checked —
# closes the dual-DepGraph race lag under concurrent fiber / lockless
# mutate. Soft / Off is zero-cost (early exit on armed == 0).
aura_add_domain_test(test_hybrid_deferred_edges_impact)
aura_domain_test_link_light(test_hybrid_deferred_edges_impact)
add_dependencies(all_domain_test_targets test_hybrid_deferred_edges_impact)

# Issue #3310: production fail-closed on unknown ImpactScope (refine
# #3034 / #3068 / #3097). impact_upper_bound_for_entry_ returns 0 for
# no-flat / no-root windows; under production defaults that 0 must be
# treated as unknown impact → force full. Soft / Off keeps zero-cost
# threshold partial. The new helper
# `should_partial_relower_impact_checked_prod` lives in ir_cache_pure
# (pure, testable); service.ixx relower_dirty_defines_from_workspace
# partial branch consults it with production_consult derived from
# production_defaults_active() || AuditStrategy::Full. Reuses
# partial_forced_full_by_impact_total (no new query key); -1 sentinel
# path through should_partial_relower_impact_checked untouched.
# Test home: tests/compiler/test_issue_3310_impact_ub_production.cpp
# (helper unit tests + production_consult strategy matrix).
aura_add_domain_test(test_partial_relower_impact_production)
aura_domain_test_link_light(test_partial_relower_impact_production)
add_dependencies(all_domain_test_targets test_partial_relower_impact_production)

# Issue #3112: production invalidate/reemit must route through
# HotUpdateRegistry facade (owner-scope + AotReloadConsistencyProof stamp).
# Audit linter + regression test pins the dual-track closure: facade is
# atomic, race-free under concurrent threads, callable in any state,
# linter --strict stays clean post-ship. Soft / Off zero-cost preserved.
# Test home: tests/compiler/test_compiler_hot_update_facade.cpp (issue
# number in banner + scripts/coverage/manifests/compiler.json per HOMES.md).
aura_add_domain_test(test_compiler_hot_update_facade)
aura_domain_test_link_light(test_compiler_hot_update_facade)
add_dependencies(all_domain_test_targets test_compiler_hot_update_facade)

# Issue #596 / #2765: Guard + panic + reflect closed-loop + Guard success-path
# auto_validate / hygiene_validate (#2765 residual). Prefer-existing suite.
aura_add_domain_test(test_guard_panic_reflect_fiber_resume_task6)
aura_domain_test_link_light(test_guard_panic_reflect_fiber_resume_task6)
add_dependencies(all_domain_test_targets test_guard_panic_reflect_fiber_resume_task6)

# Issue #2038: push-automatic post-mutate DefUse/IR/JIT cascade + latency.
aura_add_domain_test(test_post_mutate_push_cascade)
aura_domain_test_link_light(test_post_mutate_push_cascade)
add_dependencies(all_domain_test_targets test_post_mutate_push_cascade)

aura_add_domain_test(test_reflect_hygiene_unit_batch)
aura_domain_test_link_light(test_reflect_hygiene_unit_batch)
add_dependencies(all_domain_test_targets test_reflect_hygiene_unit_batch)

# tests/fiber/ consolidation — strategy/evolve, synthesize, orch, concurrent units.
# Keep test_concurrent + test_jit_concurrent_compile (custom targets) and
# test_per_fiber_stack_pool_high_concurrency (jit_late1 bundle member).
aura_add_domain_test(test_fiber_strategy_evolve_batch)
aura_domain_test_link_light(test_fiber_strategy_evolve_batch)
add_dependencies(all_domain_test_targets test_fiber_strategy_evolve_batch)

aura_add_domain_test(test_fiber_synthesize_batch)
aura_domain_test_link_light(test_fiber_synthesize_batch)
add_dependencies(all_domain_test_targets test_fiber_synthesize_batch)

# Orch batches: EXCLUDE_FROM_ALL — Scheduler/fiber stress can SIGSEGV under
# co-linked load; on-demand via ninja test_fiber_orch_*_batch.
aura_add_domain_test(test_fiber_orch_core_batch)
aura_domain_test_link_light(test_fiber_orch_core_batch)
set_target_properties(test_fiber_orch_core_batch PROPERTIES EXCLUDE_FROM_ALL TRUE)

aura_add_domain_test(test_fiber_orch_parallel_quota_batch)
aura_domain_test_link_light(test_fiber_orch_parallel_quota_batch)
set_target_properties(test_fiber_orch_parallel_quota_batch PROPERTIES EXCLUDE_FROM_ALL TRUE)




# Issue #1664 / #4542: closures shards → env shards → env_frames_mtx_ lock
# order (scan / probes / truncate / compact). TSan face for #4542.
aura_add_domain_test(test_lock_order_closures_env)
aura_domain_test_link_llvm_jit(test_lock_order_closures_env)
add_dependencies(all_domain_test_targets test_lock_order_closures_env)

# Issue #1665 / #2164: scan_skip_freed + EnvFrameLifetimeGuard hold-pin.
# Source: tests/compiler/test_scan_skip_freed_closures.cpp (resolved by name).
aura_add_domain_test(test_scan_skip_freed_closures)
aura_domain_test_link_llvm_jit(test_scan_skip_freed_closures)
add_dependencies(all_domain_test_targets test_scan_skip_freed_closures)
# Issue #6068: global Tier JIT ineligible cache across worker threads.
aura_add_domain_test(test_tier_ineligible_cache)
aura_domain_test_link_light(test_tier_ineligible_cache)
add_dependencies(all_domain_test_targets test_tier_ineligible_cache)

# Issue #6299: is_workspace_lambda_define complete-set cache (seed livelock).
aura_add_domain_test(test_workspace_lambda_define_cache)
aura_domain_test_link_light(test_workspace_lambda_define_cache)
add_dependencies(all_domain_test_targets test_workspace_lambda_define_cache)
aura_add_domain_test(test_type_system_soundness_hardening)
aura_domain_test_link_light(test_type_system_soundness_hardening)
add_dependencies(all_domain_test_targets test_type_system_soundness_hardening)

# Issue #6025: unified hotness counters (saturation, decay, LRU, threads).
aura_add_domain_test(test_hotness_counters)
aura_domain_test_link_light(test_hotness_counters)
add_dependencies(all_domain_test_targets test_hotness_counters)

# Issue #6026: type/value feedback profile widening + call target versions.
aura_add_domain_test(test_feedback_profile)
aura_domain_test_link_light(test_feedback_profile)
add_dependencies(all_domain_test_targets test_feedback_profile)

# Issue #6027: adaptive compiled units + reverse dependency graph.
aura_add_domain_test(test_adaptive_units)
aura_domain_test_link_light(test_adaptive_units)
add_dependencies(all_domain_test_targets test_adaptive_units)

# Issue #6028: offload-backed adaptive compile queue.
aura_add_domain_test(test_adaptive_compile_queue)
aura_domain_test_link_light(test_adaptive_compile_queue)
add_dependencies(all_domain_test_targets test_adaptive_compile_queue)

# Issue #6029: tier promotion policy thresholds + cost model.
aura_add_domain_test(test_tier_policy)
aura_domain_test_link_light(test_tier_policy)
add_dependencies(all_domain_test_targets test_tier_policy)

# Issue #6032-#6035: adaptive invalidation, storm, budget, trace/stats.
aura_add_domain_test(test_adaptive_runtime)
aura_domain_test_link_light(test_adaptive_runtime)
add_dependencies(all_domain_test_targets test_adaptive_runtime)

# Issue #6036/#6037: persistent JIT disk cache key/format/validation/seed.
aura_add_domain_test(test_jit_disk_cache)
aura_domain_test_link_light(test_jit_disk_cache)
add_dependencies(all_domain_test_targets test_jit_disk_cache)
aura_add_domain_test(test_tier1_stencil)
aura_domain_test_link_light(test_tier1_stencil)
add_dependencies(all_domain_test_targets test_tier1_stencil)

# Issue #6102 (I4): Pure-Init value snapshot & unified #6037 profile seed prewarm.
aura_add_domain_test(test_pure_init_snapshot)
aura_domain_test_link_light(test_pure_init_snapshot)
add_dependencies(all_domain_test_targets test_pure_init_snapshot)

aura_add_domain_test(test_red_green_early_cutoff)
aura_domain_test_link_light(test_red_green_early_cutoff)
add_dependencies(all_domain_test_targets test_red_green_early_cutoff)
aura_add_domain_test(test_super_bundle)
aura_domain_test_link_light(test_super_bundle)
add_dependencies(all_domain_test_targets test_super_bundle)
aura_add_domain_test(test_rebind_dual_version)
aura_domain_test_link_light(test_rebind_dual_version)
add_dependencies(all_domain_test_targets test_rebind_dual_version)
if(LLVM_FOUND)
    # Issue #6330: multi-worker JIT deferred code-page reclamation regression.
    aura_add_domain_test(test_jit_deferred_reclaim_concurrent)
    aura_domain_test_link_llvm_jit(test_jit_deferred_reclaim_concurrent)
    if(NOT "$ENV{AURA_SKIP_AURA_BUILD}" STREQUAL "1")
        add_dependencies(test_jit_deferred_reclaim_concurrent aura)
    endif()
    add_dependencies(all_domain_test_targets test_jit_deferred_reclaim_concurrent)
endif()
if(LLVM_FOUND)
    # Issue #6331: unified JIT + interpreter hash shard-lock concurrency regression.
    aura_add_domain_test(test_hash_jit_interpreter_lock_domain)
    aura_domain_test_link_llvm_jit(test_hash_jit_interpreter_lock_domain)
    if(NOT "$ENV{AURA_SKIP_AURA_BUILD}" STREQUAL "1")
        add_dependencies(test_hash_jit_interpreter_lock_domain aura)
    endif()
    add_dependencies(all_domain_test_targets test_hash_jit_interpreter_lock_domain)
endif()
# Issue #6332: concurrent FlatAST scalar column reads x rebind/rollback regression.
aura_add_domain_test(test_flatast_scalar_concurrent_read)
aura_domain_test_link_light(test_flatast_scalar_concurrent_read)
if(NOT "$ENV{AURA_SKIP_AURA_BUILD}" STREQUAL "1")
    add_dependencies(test_flatast_scalar_concurrent_read aura)
endif()
add_dependencies(all_domain_test_targets test_flatast_scalar_concurrent_read)
# Issue #6333: fiber:join inside real MutationBoundary releases hold & fails closed.
aura_add_domain_test(test_fiber_join_mutation_boundary)
aura_domain_test_link_light(test_fiber_join_mutation_boundary)
add_dependencies(all_domain_test_targets test_fiber_join_mutation_boundary)
aura_add_domain_test(test_eventfd_wake_mutation_boundary)
aura_domain_test_link_light(test_eventfd_wake_mutation_boundary)
add_dependencies(all_domain_test_targets test_eventfd_wake_mutation_boundary)
aura_add_domain_test(test_tier_bandit)
aura_domain_test_link_light(test_tier_bandit)
add_dependencies(all_domain_test_targets test_tier_bandit)
aura_add_domain_test(test_evo_speculative)
aura_domain_test_link_light(test_evo_speculative)
add_dependencies(all_domain_test_targets test_evo_speculative)

# Issue #6069: linear invariant audit fast-path & sharded hash-set! concurrency.
aura_add_domain_test(test_mutation_audit_fastpath)
aura_domain_test_link_light(test_mutation_audit_fastpath)
add_dependencies(all_domain_test_targets test_mutation_audit_fastpath)


# Issue #2527: mutate:query-and-replace-batch sugar primitive (single Guard
# + atomic-batch wrapping, structured result hash, source-cited in
# evaluator_primitives_mutate.cpp). Tests under tests/compiler/ per


aura_add_domain_test(test_fiber_concurrent_unit_batch)
aura_domain_test_link_light(test_fiber_concurrent_unit_batch)
add_dependencies(all_domain_test_targets test_fiber_concurrent_unit_batch)

# Issue #4704: the evaluator's pinned-closure watermark (gc_safe_closure_id_)
# must be atomic and CAS-guarded - the serve-async worker releases the
# pending-body pin while the parent reclaim reads the watermark, and a
# (gc-freeze) raise must never be clobbered by that release. Lives in
# tests/compiler/ per #81934/#81967.
aura_add_domain_test(test_gc_watermark_atomic)
aura_domain_test_link_light(test_gc_watermark_atomic)
add_dependencies(all_domain_test_targets test_gc_watermark_atomic)

# Issue #5926: an open incremental cycle advances on allocated bytes, not
# only object counts (large-object workloads stalled the slice).
aura_add_domain_test(test_gc_byte_paced_slices)
aura_domain_test_link_light(test_gc_byte_paced_slices)
add_dependencies(all_domain_test_targets test_gc_byte_paced_slices)

# Issue #5928: a registered codec decode no longer makes the whole process's
# collector stand down; the hash-slot protection set is growable.
aura_add_domain_test(test_gc_codec_inflight)
aura_domain_test_link_light(test_gc_codec_inflight)
add_dependencies(all_domain_test_targets test_gc_codec_inflight)

# Issue #5927: native memory is outside the Aura heap budget; the sample is
# shared by walker/IR/scheduler/JIT; the forced-reclaim flag is RAII.
aura_add_domain_test(test_gc_budget_native)
aura_domain_test_link_light(test_gc_budget_native)
add_dependencies(all_domain_test_targets test_gc_budget_native)

# Issue #5929: the TLAB fast path is off from the start of the incremental
# root snapshot until the cycle is active (drain/activation window).
aura_add_domain_test(test_gc_tlab_cycle_start)
aura_domain_test_link_light(test_gc_tlab_cycle_start)
add_dependencies(all_domain_test_targets test_gc_tlab_cycle_start)

# Issue #5931: dead pair/string compact movers removed; parse_bytes,
# cgroup v2 path and the parallel-mark naming boundaries.
aura_add_domain_test(test_gc_cleanup_boundaries)
aura_domain_test_link_light(test_gc_cleanup_boundaries)
add_dependencies(all_domain_test_targets test_gc_cleanup_boundaries)

# Issue #5930: a pending request inside an active incremental cycle escalates
# from one slice per safepoint to a bounded burst.
aura_add_domain_test(test_gc_pending_escalation)
aura_domain_test_link_light(test_gc_pending_escalation)
add_dependencies(all_domain_test_targets test_gc_pending_escalation)

# Issue #6129: independent full-liveness verifier + GC matrix stress.
aura_add_domain_test(test_gc_liveness_verify)
aura_domain_test_link_light(test_gc_liveness_verify)
add_dependencies(all_domain_test_targets test_gc_liveness_verify)

# Issue #6134: HeapKind + GcHeapTraits registry & Mark tri-state contracts.
aura_add_domain_test(test_gc_heap_registry)
target_sources(test_gc_heap_registry PRIVATE src/core/simd_kernels.cpp) # Issue #6176: mark table SIMD fill
aura_domain_test_link_light(test_gc_heap_registry)
add_dependencies(all_domain_test_targets test_gc_heap_registry)

# Issue #6133: capacity exhaustion explicit errors + narrow packing boundaries.
aura_add_domain_test(test_capacity_exhaustion_explicit_errors)
aura_domain_test_link_light(test_capacity_exhaustion_explicit_errors)
add_dependencies(all_domain_test_targets test_capacity_exhaustion_explicit_errors)
# Issue #6137: owner-bound TLS caches + cross-Evaluator reuse regression.
aura_add_domain_test(test_tls_context_isolation)
aura_domain_test_link_light(test_tls_context_isolation)
add_dependencies(all_domain_test_targets test_tls_context_isolation)
# Issue #6139: memory pressure tiers, GC watchdog, switch grading.
aura_add_domain_test(test_memory_pressure_levels)
aura_domain_test_link_light(test_memory_pressure_levels)
add_dependencies(all_domain_test_targets test_memory_pressure_levels)
# Issue #6141: TSAN EnvFrame/ExportView/GC concurrency coverage.
aura_add_domain_test(test_env_export_gc_concurrent)
aura_domain_test_link_light(test_env_export_gc_concurrent)
add_dependencies(all_domain_test_targets test_env_export_gc_concurrent)
# Issue #6132: EnvFrameLookupCache & lookup_export_views_entry concurrent reader lifetime.
aura_add_domain_test(test_env_frame_lookup_cache_race)
aura_domain_test_link_light(test_env_frame_lookup_cache_race)
add_dependencies(all_domain_test_targets test_env_frame_lookup_cache_race)
# Issue #6136: PublishedSnapshot<T> RCU deferred reclamation, hot indexes & GenerationalHandle.
aura_add_domain_test(test_published_snapshot)
aura_domain_test_link_light(test_published_snapshot)
add_dependencies(all_domain_test_targets test_published_snapshot)

# Issue #6161: top-level/fiber while loop native tier.
aura_add_domain_test(test_while_loop_tier)
aura_domain_test_link_light(test_while_loop_tier)
# Same #4819 guard as test_aot_c_emit below: CI issue shards set
# AURA_SKIP_AURA_BUILD=1 and install build/aura from the aura-bin artifact
# before running tests. Local/full builds keep the dependency.
if(NOT "$ENV{AURA_SKIP_AURA_BUILD}" STREQUAL "1")
  add_dependencies(test_while_loop_tier aura)
endif()
add_dependencies(all_domain_test_targets test_while_loop_tier)

# Issue #6162: high-survival adaptive reclaim trigger window.
aura_add_domain_test(test_gc_survival_window)
aura_domain_test_link_light(test_gc_survival_window)
add_dependencies(all_domain_test_targets test_gc_survival_window)

# Issue #6163: lock-free PairTlab fast path.
aura_add_domain_test(test_pair_tlab_lockfree)
aura_domain_test_link_light(test_pair_tlab_lockfree)
add_dependencies(all_domain_test_targets test_pair_tlab_lockfree)

# Issue #6140: JIT safepoint root handle, AOT-C write barrier hook, lock audit.
aura_add_domain_test(test_gc_safepoint_contract)
aura_domain_test_link_light(test_gc_safepoint_contract)
add_dependencies(all_domain_test_targets test_gc_safepoint_contract)
# Issue #6131: JIT pair root stack overflow visibility + conservative fallback.
aura_add_domain_test(test_pair_roots_overflow)
aura_domain_test_link_light(test_pair_roots_overflow)
add_dependencies(all_domain_test_targets test_pair_roots_overflow)
# Issue #6130: Self-managed heap (RegionHeap / slab / RequestArena) ASan poison/unpoison.
aura_add_domain_test(test_region_heap_poison)
aura_domain_test_link_light(test_region_heap_poison)
add_dependencies(all_domain_test_targets test_region_heap_poison)
# Issue #6166: High-concurrency multi-fiber STW Dekker handshake & sticky minor pair sweep.
aura_add_domain_test(test_fiber_stw_sticky_concurrency)
aura_domain_test_link_light(test_fiber_stw_sticky_concurrency)
add_dependencies(all_domain_test_targets test_fiber_stw_sticky_concurrency)
# Issue #6135: GC RootProvider registry + RAII Rooted<EvalValue>/RootSpan.
aura_add_domain_test(test_gc_root_providers)
aura_domain_test_link_light(test_gc_root_providers)
add_dependencies(all_domain_test_targets test_gc_root_providers)

# tests/compiler/jit/ AOT hot-update consolidation (#1640/#544/#1370/#1480/#1641).
# Keep test_jit_metrics (+ stub) as custom non-module LLVM target above.
aura_add_domain_test(test_jit_aot_hot_update_unit_batch)
aura_domain_test_link_llvm_jit(test_jit_aot_hot_update_unit_batch)
add_dependencies(all_domain_test_targets test_jit_aot_hot_update_unit_batch)

# Issue #1366 / #2012: (aot:reload) primitive + atomic func_table staging/rollback.
# -rdynamic: test .so constructors resolve aura_register_fn_tracked via dlsym.
aura_add_domain_test(test_aot_reload_primitive)
aura_domain_test_link_llvm_jit(test_aot_reload_primitive)
target_link_options(test_aot_reload_primitive PRIVATE -Wl,--export-dynamic)
add_dependencies(all_domain_test_targets test_aot_reload_primitive)

# Issue #5549: IRModule to one C17 translation unit (--emit-c).
aura_add_domain_test(test_aot_c_emit)
add_dependencies(all_domain_test_targets test_aot_c_emit)
# Issue #4819 follow-up: the CI issue shards (AURA_SKIP_AURA_BUILD=1) install
# build/aura from the aura-bin artifact before their test step, so a shard that
# owns this target must not compile the whole compiler for it. Without the
# guard the owning shard paid ~200 extra objects and ran 42-55 min against
# 18-26 min for the other shards. Local/full builds keep the dependency.
if(NOT "$ENV{AURA_SKIP_AURA_BUILD}" STREQUAL "1")
  add_dependencies(test_aot_c_emit aura)
endif()






# Issue #2499: unify RootRemapPass fail with pin_contract_held (single Moving
# success gate). Closes "pin ok + root_remap fail cumulative" mixed-signal
# gap from 2026-07-31 production review 建议 5. AdaptiveCompactResult
# aggregates per-call fail totals; Phase 5 ANDs them into pin_contract_held











# Issue #1930 / #1952 / #2013: incremental reemit + stable func_id + live remap.
aura_add_domain_test(test_aot_incremental_reemit)
aura_domain_test_link_llvm_jit(test_aot_incremental_reemit)
add_dependencies(all_domain_test_targets test_aot_incremental_reemit)
# Issue #3383: shared fnv1a_64 region-bit helper for note_relower_success_
# coverage. The cascade restamp path (service_dirty.cpp::
# notify_hot_update_after_cascade_) used std::hash<std::string_view>
# while the store path (service.ixx::store_define_v2) used fnv1a_64 —
# the same define stamped two different bits, so residual_force_mask =
# force_mask & ~last_success could not clear the same define across a
# store + cascade-restamp pair (half-cover / sticky force-JIT /
# missed re-promote). Fix: one shared helper
# `relower_success_region_bit(string_view)` in hot_update_registry.hh
# inlining fnv1a_64 (same constants as CompilerService::fnv1a_64);
# both call sites now stamp the same bit. #3229 define-id side set
# kept (collision insurance, not hash unification). No new query key;
# no new proof schema. AC1-AC5 source-cite in the test.
# (target already registered above — duplicate aura_add_domain_test removed)
# Issue #3377: owner-scoped hard invalidate physically clears owner AOT
# slot (generation-behind predicate is vacuous when table epoch is not
# bumped). Full link so the production aura_aot_invalidate_owner_slot
# helper is the strong definition, not the light stub.
aura_add_domain_test(test_owner_scoped_hard_invalidate_slot_clear)
aura_domain_test_link_llvm_jit(test_owner_scoped_hard_invalidate_slot_clear)
add_dependencies(all_domain_test_targets test_owner_scoped_hard_invalidate_slot_clear)

# Issue #1369 / #2015: AOT mangle _vN/_eN_lN parse + stale probes.
aura_add_domain_test(test_aot_mangle_top)
aura_domain_test_link_llvm_jit(test_aot_mangle_top)
add_dependencies(all_domain_test_targets test_aot_mangle_top)

# tests/issues/ removed (wave 58–60 / #1957): range batches + #178 folded into
# theme suites (domain/arena, mutation, obs, edsl, fiber, shape, linear).

# tests/mutation/ unit consolidations (unregistered standalones → theme batches).
# Existing large family batches (mutate/linear/boundary/…) stay separate.
aura_add_domain_test(test_mutation_guard_unit_batch)
aura_domain_test_link_light(test_mutation_guard_unit_batch)
add_dependencies(all_domain_test_targets test_mutation_guard_unit_batch)

aura_add_domain_test(test_mutation_occurrence_dirty_batch)
aura_domain_test_link_light(test_mutation_occurrence_dirty_batch)
add_dependencies(all_domain_test_targets test_mutation_occurrence_dirty_batch)

aura_add_domain_test(test_mutation_aot_unit_batch)
aura_domain_test_link_llvm_jit(test_mutation_aot_unit_batch)
target_link_options(test_mutation_aot_unit_batch PRIVATE -Wl,--export-dynamic) # #2012 dlsym
add_dependencies(all_domain_test_targets test_mutation_aot_unit_batch)

# Wave 36 (#1957): shape_soa unit batch (Env version / SoA walk smokes)
aura_add_domain_test(test_shape_soa_unit_batch)
aura_domain_test_link_light(test_shape_soa_unit_batch)
add_dependencies(all_domain_test_targets test_shape_soa_unit_batch)

aura_add_domain_test(test_mutation_typed_audit_batch)

# Issue #4689: mutate family batch driver (legacy EXCLUDE_FROM_ALL batch;
# on-demand `ninja test_mutate_batch`). The driver kept the pre-#1958 batch
# shape and had no target, so its runtime ACs were never executable; register
# it here so the #4689 rollback-since ACs actually run.
aura_add_domain_test(test_mutate_batch)
aura_domain_test_link_light(test_mutate_batch)
set_target_properties(test_mutate_batch PROPERTIES EXCLUDE_FROM_ALL TRUE)
add_dependencies(all_domain_test_targets test_mutate_batch)

# Wave 20 (#1957): linear ownership family batch (tests/observability/)
aura_add_domain_test(test_linear_ownership_batch)
aura_domain_test_link_light(test_linear_ownership_batch)
set_target_properties(test_linear_ownership_batch PROPERTIES EXCLUDE_FROM_ALL TRUE)
add_dependencies(all_domain_test_targets test_linear_ownership_batch)

# Wave 26 (#1957): thin observability metrics / schema smokes
aura_add_domain_test(test_obs_metrics_smoke_batch)
aura_domain_test_link_llvm_jit(test_obs_metrics_smoke_batch)
add_dependencies(all_domain_test_targets test_obs_metrics_smoke_batch)








# Issue #2054: unify capability / mutation / TypedMutationAudit into





# Issue #2058: folded into test_misc_issue_fold_batch (W_other).













# Issue #2088: unified GcDeferReason bitmask (panic + FFI pin + reserved render).
# Extends #1581/#2002/#2005 scheduler GC defer suite with AC9–AC14.
aura_add_domain_test(test_scheduler_gc_defer_pending_panic_steal)
aura_domain_test_link_light(test_scheduler_gc_defer_pending_panic_steal)
add_dependencies(all_domain_test_targets test_scheduler_gc_defer_pending_panic_steal)

# Issue #3570: PanicCheckpoint discriminator generation tag — void* ABA close
# (address-only #1393 residual across aot:reload destroy/realloc).
aura_add_domain_test(test_panic_checkpoint_aba)
aura_domain_test_link_light(test_panic_checkpoint_aba)
add_dependencies(all_domain_test_targets test_panic_checkpoint_aba)
add_test(NAME test_panic_checkpoint_aba COMMAND ./test_panic_checkpoint_aba)














# Issue #2280: epoch-scoped linear pin contract (linear alloc pins;
# Drop/Move consume unpins; verify_pins_under_moving_compact extends
# Issue #2298: general object pin-or-remap (registered near #2166 above).
# Issue #2294: RootRemapPass real rewrite (registered near #2166 above).

# Issue #2109: instruction-level impact + partial re-emit.
# Standalone target stays off (#5247). The TU is a source of
# test_cascade_impact_batch, which is on all_domain_test_targets.
# 65643af85 had disabled the standalone after a crash or missing symbol.
# Do not register a second binary.
# aura_add_domain_test(test_instruction_level_impact_partial)
# aura_domain_test_link_llvm_jit(test_instruction_level_impact_partial)
# add_dependencies(all_domain_test_targets test_instruction_level_impact_partial)

# Issue #2110: hybrid string dep_graph_ ↔ NodeId DepGraph cascade.
# Standalone target stays off (#5247). The TU is a source of
# test_cascade_impact_batch, which is on all_domain_test_targets.
# 65643af85 had disabled the standalone after a crash or missing symbol.
# aura_add_domain_test(test_dep_graph_hybrid_cascade)










# Issue #2200: hard-block Fiber::yield while MutationBoundary held/depth.
# Re-enabled after #2324 (SIGABRT fix to src/serve/fiber.cpp:459 —
# removed debug-mode assert(false) that test #2200 deliberately
# triggers; counter bump + env-var-gated hard abort retained for



# Issue #2202 / #6334: chaos multi-worker mutate × steal × GC × mailbox × panic.
aura_add_domain_test(test_chaos_fiber_mutation_gc_mailbox)
aura_domain_test_link_llvm_jit(test_chaos_fiber_mutation_gc_mailbox)
set_tests_properties(test_chaos_fiber_mutation_gc_mailbox_verification PROPERTIES TIMEOUT 180)
add_dependencies(all_domain_test_targets test_chaos_fiber_mutation_gc_mailbox)
























# Issue #2223: ADT match exhaustiveness in TypedMutationAudit (adt_ok).
# Standalone target stays off (#5247). The TU is a source of
# test_occurrence_coercion_batch, which is on all_domain_test_targets.
# 65643af85 had disabled the standalone after a crash or hang.
# aura_add_domain_test(test_adt_exhaustiveness_audit)

# aura_domain_test_link_llvm_jit(test_adt_exhaustiveness_audit)

# add_dependencies(all_domain_test_targets test_adt_exhaustiveness_audit)
















# Link lines for the standalone stay off (#5247). The TU is compiled
# by test_cascade_impact_batch. Do not add a second link.
# aura_domain_test_link_llvm_jit(test_dep_graph_hybrid_cascade)
# add_dependencies(all_domain_test_targets test_dep_graph_hybrid_cascade)





# Issue #2115: unify is_at_safe_mutation_boundary with depth-safe steal API.
# Standalone target stays off (#5247). The TU is a source of
# test_mutation_hold_boundary_batch, which is on all_domain_test_targets.
# 65643af85 had disabled the standalone after a crash or hang.
# aura_add_domain_test(test_depth_safe_mutation_boundary_steal)

# aura_domain_test_link_llvm_jit(test_depth_safe_mutation_boundary_steal)

# add_dependencies(all_domain_test_targets test_depth_safe_mutation_boundary_steal)


# Issue #2184: MutationSafetySnapshot for steal decisions.
# Standalone target stays off (#5247). The TU is a source of
# test_mutation_hold_boundary_batch, which is on all_domain_test_targets.
# 65643af85 had disabled the standalone after a crash or hang.
# aura_add_domain_test(test_mutation_safety_snapshot_steal)

# aura_domain_test_link_llvm_jit(test_mutation_safety_snapshot_steal)

# add_dependencies(all_domain_test_targets test_mutation_safety_snapshot_steal)

# Issue #2346: resume MutationSafetySnapshot hard-invariant (fail-closed canary).












# Issue #2352: chaos mutate × steal × GC × mailbox production gate.


# Issue #2354: folded into test_misc_issue_fold_batch (W_other).










# Issue #2497: densify ownership-scan fail delta hard-binds envframe_ok
# suppression (no path where scan fail is metrics-only — same fail-closed

# Issue #2362: EnvFrameRef ownership protocol under fiber steal + densify









# Issue #2515: Soft orch-agent boundary 提升为轻量 Guard 子集, 统一 depth/held
# 语义. orch_soft_boundary_enter/exit now call publish_mutation_safety_mirrors
# (same shape as full Guard) so steal / GC / is_at_mutation_boundary_safe
# see the soft window consistently. Closes long-term depth-drift risk vs



# Issue #2119: MutationBoundary yield hold + steal starvation metrics + adaptive.
# Standalone target stays off (#5247). The TU is a source of
# test_mutation_hold_boundary_batch, which is on all_domain_test_targets.
# 65643af85 had disabled the standalone after a crash or hang.
# aura_add_domain_test(test_boundary_yield_steal_metrics)

# aura_domain_test_link_llvm_jit(test_boundary_yield_steal_metrics)

# add_dependencies(all_domain_test_targets test_boundary_yield_steal_metrics)







# Issue #2625/#2626: render3d:* / tui:* / terminal:* / voxel / TUI stack removed (camera, volume, raycast,
# shade, frame, demo_voxel_3d, test_render3d_primitives, src/tui, lib/std/eda).

aura_domain_test_link_light(test_mutation_typed_audit_batch)
add_dependencies(all_domain_test_targets test_mutation_typed_audit_batch)

# ── tests/domain/ suites (restored after AuraDomainTests.cmake removal) ──
# Default-build: schema matrix + behavioral gates + concurrent defrag.
# On-demand (EXCLUDE_FROM_ALL): arena family batches.

aura_add_domain_test(test_obs_schema_matrix)
aura_domain_test_link_light(test_obs_schema_matrix)
add_dependencies(all_domain_test_targets test_obs_schema_matrix)

# DISABLED (#5247, 65643af85): taken off the issue-farm after segfault,
# double-free, or hang. #2324 re-enabled the yield-under-mutation tests
# and did not re-enable this target. Listed in cmake/AuraUnbuiltTests.cmake.
# Do not add it to all_domain_test_targets without a timeout.
# aura_add_domain_test(test_hotpath_matrix_batch)

# aura_domain_test_link_llvm_jit(test_hotpath_matrix_batch)

# add_dependencies(all_domain_test_targets test_hotpath_matrix_batch)


aura_add_domain_test(test_arena_defrag)
aura_domain_test_link_llvm_jit_minimal(test_arena_defrag)
add_dependencies(all_domain_test_targets test_arena_defrag)

aura_add_domain_test(test_raw_pointer_safety)
aura_domain_test_link_llvm_jit_minimal(test_raw_pointer_safety)
add_dependencies(all_domain_test_targets test_raw_pointer_safety)





# ── Issue-test registration policy (S5) ─────────────────────────────
# Do not reintroduce per-issue aura_add_domain_test for test_*_NNNN.
# Members live in thematic multi-TU batches (tests/CONSOLIDATION_PLAN.md).
# Coverage contracts require the member .cpp path to appear as a batch source.
# Issue #5247: a tests/**/*.cpp with no enabled target is listed in
# cmake/AuraUnbuiltTests.cmake and omitted from test-registry.json.
include(cmake/AuraUnbuiltTests.cmake)

# Domain batch: FlatAST / SoA atomic + lock ACs (36 members + driver).
add_executable(test_flatast_atomic_lock_batch
    tests/core/test_flatast_atomic_lock_batch.cpp
    tests/core/test_add_node_builder_contract.cpp
    tests/core/test_binding_gens_atomic.cpp
    tests/core/test_clear_macro_dirty_concurrent.cpp
    tests/core/test_defines_referencing_sym.cpp
    tests/core/test_dirty_column_lock.cpp
    tests/core/test_flatast_add_node_lock.cpp
    tests/core/test_flatast_soa_read_guard.cpp
    tests/core/test_gc_defer_arm_fetch_or.cpp
    tests/core/test_gc_defer_overflow_policy_atomic.cpp
    tests/core/test_gc_defer_reconcile_cas.cpp
    tests/core/test_get_nodeview_snapshot.cpp
    tests/core/test_incoming_parent_dirty_atomic.cpp
    tests/core/test_last_validated_generation_atomic.cpp
    tests/core/test_macro_dirty_bits_lock.cpp
    tests/core/test_mutation_log_cow_copy.cpp
    tests/core/test_node_meta_bounds.cpp
    tests/core/test_node_meta_gap.cpp
    tests/core/test_param_annot_mutation_contract.cpp
    tests/core/test_param_begin_count_publish.cpp
    tests/core/test_param_data_mutation_contract.cpp
    tests/core/test_raii_guard_flatast_lifetime.cpp
    tests/core/test_region_dense_atomic.cpp
    tests/core/test_restamp_lazy_align_atomic.cpp
    tests/core/test_restore_children_structural_lock.cpp
    tests/core/test_sandbox_mode_atomic.cpp
    tests/core/test_soa_column_atomic.cpp
    tests/core/test_stringpool_buf_fragmentation_lock.cpp
    tests/core/test_stringpool_bytes_total_lock.cpp
    tests/core/test_structural_metadata_lock_order.cpp
    tests/core/test_subtree_gen_atomic.cpp
    tests/core/test_subtree_uses_sym_template_bloat.cpp
    tests/core/test_summary_flags_guard.cpp
    tests/core/test_summary_recompute_sym.cpp
    tests/core/test_tag_arity_index_lock.cpp
    tests/core/test_tag_arity_key_hash.cpp
    tests/core/test_verification_dirty_bits_lock.cpp
)
target_include_directories(test_flatast_atomic_lock_batch PRIVATE src tests)
target_compile_definitions(test_flatast_atomic_lock_batch PRIVATE
    AURA_SOURCE_DIR="${CMAKE_SOURCE_DIR}"
    AURA_ISSUE_BATCH_MEMBER=1)
aura_test_compile_options(test_flatast_atomic_lock_batch)
target_link_libraries(test_flatast_atomic_lock_batch PRIVATE
    aura_test_objects pthread stdc++ stdc++exp aura-reflect)
aura_domain_test_link_light(test_flatast_atomic_lock_batch)
add_test(NAME test_flatast_atomic_lock_batch_verification COMMAND ./test_flatast_atomic_lock_batch)
if(TARGET all_domain_test_targets)
    add_dependencies(all_domain_test_targets test_flatast_atomic_lock_batch)
endif()


# Domain batch: Security / capability / grant / Restricted / audit (34 members + driver).
add_executable(test_security_capability_batch
    tests/compiler/test_security_capability_batch.cpp
    tests/compiler/test_audit_mid_fallback_slo.cpp
    tests/compiler/test_isolation_audit_mid.cpp
    tests/compiler/test_audit_mutation_id_unify.cpp
    tests/compiler/test_audit_ring_publish.cpp
    tests/core/test_audit_replay_join.cpp
    tests/compiler/test_cap_write_effect_matrix.cpp
    tests/compiler/test_capability_effect_force.cpp
    tests/compiler/test_capability_high_risk_promote.cpp
    tests/compiler/test_capability_string_matrix_unify.cpp
    tests/compiler/test_capability_unified.cpp
    tests/compiler/test_grant_bound_mid_force.cpp
    tests/compiler/test_grant_epoch_fiber_bind.cpp
    tests/compiler/test_grant_epoch_invalidation.cpp
    tests/compiler/test_grant_epoch_retain_restricted.cpp
    tests/compiler/test_grant_epoch_retain_window.cpp
    tests/compiler/test_grant_macro_self_evo_stamp.cpp
    tests/compiler/test_hard_fiber_isolation.cpp
    tests/compiler/test_hard_fiber_restricted.cpp
    tests/compiler/test_jit_prim_dispatch_telemetry.cpp
    tests/compiler/test_require_effect_auto_isolation.cpp
    tests/compiler/test_require_effect_live_mid.cpp
    tests/compiler/test_security_audit_fold.cpp
    tests/compiler/test_security_audit_trail.cpp
    tests/compiler/test_security_audit_unify.cpp
    tests/compiler/test_security_audit_wal_force_restricted.cpp
    tests/compiler/test_security_event_wal_replay.cpp
    tests/compiler/test_audit_durable_gap_force_wal.cpp
    tests/compiler/test_security_health.cpp
    tests/compiler/test_security_posture_trail.cpp
    tests/compiler/test_security_schedule_mutate_admit.cpp
    tests/compiler/test_side_effect_inherit.cpp
    tests/compiler/test_side_effect_security_gate_hardfail.cpp
    tests/compiler/test_sandbox_mode_authority.cpp
    tests/compiler/test_tenant_scope_fiber_mandate.cpp
    tests/compiler/test_typed_summary_full_gate.cpp
    tests/core/test_capability_audit_publish.cpp
    tests/core/test_capability_effect_stats_snapshot.cpp
    tests/core/test_capability_registry_snapshot.cpp
    tests/core/test_capability_single_use_consume.cpp
    tests/core/test_check_and_record_wildcard_strip.cpp
    tests/core/test_grant_effect_wildcard_write_fence.cpp
    tests/core/test_restricted_unset_principal.cpp
)
target_include_directories(test_security_capability_batch PRIVATE src tests)
target_compile_definitions(test_security_capability_batch PRIVATE
    AURA_SOURCE_DIR="${CMAKE_SOURCE_DIR}"
    AURA_ISSUE_BATCH_MEMBER=1)
aura_test_compile_options(test_security_capability_batch)
target_link_libraries(test_security_capability_batch PRIVATE
    aura_test_objects pthread stdc++ stdc++exp aura-reflect)
aura_domain_test_link_light(test_security_capability_batch)
add_test(NAME test_security_capability_batch_verification COMMAND ./test_security_capability_batch)
if(TARGET all_domain_test_targets)
    add_dependencies(all_domain_test_targets test_security_capability_batch)
endif()


# Domain batch: Densify / pin / Moving / envframe ownership (21 members + driver).
add_executable(test_densify_pin_batch
    tests/core/test_densify_pin_batch.cpp
    tests/compiler/test_arena_moving_densify_health.cpp
    tests/compiler/test_densify_envframe_ok.cpp
    tests/compiler/test_densify_last_call_axes.cpp
    tests/compiler/test_densify_ownership_scan_fail_gate.cpp
    tests/compiler/test_densify_remap_pairing.cpp
    tests/compiler/test_densify_root_closure_closed_loop.cpp
    tests/compiler/test_envframe_ownership_steal_densify.cpp
    tests/compiler/test_escape_gate_steal_densify_clear.cpp
    tests/compiler/test_lifetime_contract_snapshot.cpp
    tests/compiler/test_linear_pin_moving_compact.cpp
    tests/compiler/test_panic_defer_after_densify.cpp
    tests/compiler/test_post_densify_linear_type_revalidate.cpp
    tests/compiler/test_root_remap_pass.cpp
    tests/compiler/test_root_remap_pin_contract_unified.cpp
    tests/compiler/test_stable_ref_pin_lifecycle.cpp
    tests/compiler/test_type_freshness_steal_densify.cpp
    tests/core/test_general_object_pin.cpp
    tests/core/test_general_object_pin_adopt.cpp
    tests/core/test_general_object_pin_coverage_gate.cpp
    tests/core/test_moving_compact.cpp
    tests/core/test_moving_densify_fail_closed.cpp
)
target_include_directories(test_densify_pin_batch PRIVATE src tests)
target_compile_definitions(test_densify_pin_batch PRIVATE
    AURA_SOURCE_DIR="${CMAKE_SOURCE_DIR}"
    AURA_ISSUE_BATCH_MEMBER=1)
aura_test_compile_options(test_densify_pin_batch)
target_link_libraries(test_densify_pin_batch PRIVATE
    aura_test_objects pthread stdc++ stdc++exp aura-reflect)
aura_domain_test_link_light(test_densify_pin_batch)
add_test(NAME test_densify_pin_batch_verification COMMAND ./test_densify_pin_batch)
if(TARGET all_domain_test_targets)
    add_dependencies(all_domain_test_targets test_densify_pin_batch)
endif()


# Domain batch: AOT / SpecJIT / stamp / relower / reload (28 members + driver).
add_executable(test_aot_jit_stamp_batch
    tests/compiler/test_aot_jit_stamp_batch.cpp
    tests/compiler/test_adaptive_partial_relower_threshold.cpp
    tests/compiler/test_aot_anonymous_closure_policy.cpp
    tests/compiler/test_aot_hot_update_health.cpp
    tests/compiler/test_aot_jit_joint_versioning.cpp
    tests/compiler/test_aot_version_triple.cpp
    tests/compiler/test_cache_stamp_restamp_contract.cpp
    tests/compiler/test_closure_cow_gen_stamp.cpp
    tests/compiler/test_coercion_stamp_at_add.cpp
    tests/compiler/test_exhausted_min_dirty_reemit.cpp
    tests/compiler/test_instr_level_relower_pass.cpp
    tests/compiler/test_ir_soa_layout_stamp.cpp
    tests/compiler/test_isolation_stamp_resolve.cpp
    tests/compiler/test_layout_stamp.cpp
    tests/compiler/test_layout_stamp_equality_8field.cpp
    tests/compiler/test_linear_state_stamp_apply.cpp
    tests/compiler/test_live_closure_full_restamp.cpp
    tests/compiler/test_partial_relower_cascade.cpp
    tests/compiler/test_partial_relower_storm_gate.cpp
    tests/compiler/test_pereval_reemit_region_independence.cpp
    tests/compiler/test_reemit_mutation_boundary_handshake.cpp
    tests/compiler/test_reload_recovery_query.cpp
    tests/compiler/test_relower_fallback_reason.cpp
    tests/compiler/test_shape_storm_partial_relower.cpp
    tests/compiler/test_specjit_per_eval_storm_isolation.cpp
    tests/compiler/test_specjit_pereval_storm_e2e.cpp
    tests/compiler/test_workload_adaptive_relower.cpp
)
target_include_directories(test_aot_jit_stamp_batch PRIVATE src tests)
target_compile_definitions(test_aot_jit_stamp_batch PRIVATE
    AURA_SOURCE_DIR="${CMAKE_SOURCE_DIR}"
    AURA_ISSUE_BATCH_MEMBER=1)
aura_test_compile_options(test_aot_jit_stamp_batch)
target_link_libraries(test_aot_jit_stamp_batch PRIVATE
    aura_test_objects pthread stdc++ stdc++exp aura-reflect)
aura_domain_test_link_llvm_jit(test_aot_jit_stamp_batch)
add_test(NAME test_aot_jit_stamp_batch_verification COMMAND ./test_aot_jit_stamp_batch)
if(TARGET all_domain_test_targets)
    add_dependencies(all_domain_test_targets test_aot_jit_stamp_batch)
endif()


# Domain batch: Mailbox / fiber / residual / steal / chaos (24 members + driver).

# Gate runtime exception: #2352/#2554 chaos PR hard-fail needs a dedicated
# binary (build.py gate). Also kept as member of test_mailbox_fiber_batch.
aura_add_domain_test(test_chaos_mutate_steal_gc_mailbox)
aura_domain_test_link_light(test_chaos_mutate_steal_gc_mailbox)
add_dependencies(all_domain_test_targets test_chaos_mutate_steal_gc_mailbox)

add_executable(test_mailbox_fiber_batch
    tests/serve/test_mailbox_fiber_batch.cpp
    tests/compiler/test_residual_gc_defer_assert.cpp
    tests/orch/test_fiber_native_keepalive.cpp
    tests/orch/test_join_drain_reclaim.cpp
    tests/orch/test_mailbox_bp_admit.cpp
    tests/orch/test_mailbox_bp_admit_default.cpp
    tests/serve/test_chaos_mutate_steal_gc_mailbox.cpp
    tests/serve/test_fiber_migration_refresh.cpp
    tests/serve/test_fiber_reclaim_orphan_release.cpp
    tests/serve/test_is_stealable_snapshot_gate.cpp
    tests/serve/test_join_drain_timeout.cpp
    tests/serve/test_mailbox_hold_exit_drain.cpp
    tests/serve/test_mailbox_hold_starvation_hard.cpp
    tests/serve/test_mailbox_recv_mutation_boundary.cpp
    tests/serve/test_mailbox_tenant_principal.cpp
    tests/serve/test_residual_defer_steal_hard_and.cpp
    tests/serve/test_residual_force_safepoint.cpp
    tests/serve/test_resume_session_revoke.cpp
    tests/serve/test_steal_complete_gc_defer.cpp
    tests/serve/test_steal_complete_restamp_txn.cpp
    tests/serve/test_steal_complete_strong_entry.cpp
    tests/serve/test_steal_densify_linear_type_hard_and.cpp
    tests/serve/test_steal_layout_stamp.cpp
    tests/serve/test_steal_safety_ticket.cpp
    tests/serve/test_steal_snapshot_hard_invariant.cpp
    tests/serve/test_steal_snapshot_soft_production_lock.cpp
    tests/serve/chaos_soak_production_gate.cpp
)
target_include_directories(test_mailbox_fiber_batch PRIVATE src tests)
target_compile_definitions(test_mailbox_fiber_batch PRIVATE
    AURA_SOURCE_DIR="${CMAKE_SOURCE_DIR}"
    AURA_ISSUE_BATCH_MEMBER=1)
aura_test_compile_options(test_mailbox_fiber_batch)
target_link_libraries(test_mailbox_fiber_batch PRIVATE
    aura_test_objects pthread stdc++ stdc++exp aura-reflect)
aura_domain_test_link_light(test_mailbox_fiber_batch)
add_test(NAME test_mailbox_fiber_batch_verification COMMAND ./test_mailbox_fiber_batch)
if(TARGET all_domain_test_targets)
    add_dependencies(all_domain_test_targets test_mailbox_fiber_batch)
endif()


# Domain batch: Occurrence / cone / coercion / type gates (41 members + driver).
add_executable(test_occurrence_coercion_batch
    tests/compiler/test_occurrence_coercion_batch.cpp
    tests/compiler/test_adt_exhaustiveness_audit.cpp
    tests/compiler/test_adt_hard_gate_exhaustiveness.cpp
    tests/compiler/test_adt_match_goal_table.cpp
    tests/compiler/test_batch_dirty_cascade.cpp
    tests/compiler/test_batch_dirty_discipline.cpp
    tests/compiler/test_bidirectional_match_check.cpp
    tests/compiler/test_blame_complete_commit_gate.cpp
    tests/compiler/test_blame_soft_recover.cpp
    tests/compiler/test_boundary_solve_hard_gate.cpp
    tests/compiler/test_castop_density_closed_loop.cpp
    tests/compiler/test_castop_density_hard.cpp
    tests/compiler/test_castop_typed_meta.cpp
    tests/compiler/test_coercion_ban_weak_ir.cpp
    tests/compiler/test_coercion_dual_require.cpp
    tests/compiler/test_coercion_evidence_loss_slo.cpp
    tests/compiler/test_coercion_prov_slo.cpp
    tests/compiler/test_coercion_provenance_fast_strict.cpp
    tests/compiler/test_coercion_provenance_miss_force_audit.cpp
    tests/compiler/test_coercion_reject_production_defaults.cpp
    tests/compiler/test_coercion_unify_incomplete_skip.cpp
    tests/compiler/test_composite_auto_partial_from_cone.cpp
    tests/compiler/test_composite_commit_cs_reuse.cpp
    tests/compiler/test_composite_cs_signature_matrix.cpp
    tests/compiler/test_composite_txn_commit.cpp
    tests/compiler/test_dead_coercion_columnar.cpp
    tests/compiler/test_dead_coercion_dirty_cone.cpp
    tests/compiler/test_dead_coercion_layered.cpp
    tests/compiler/test_instance_constraint_depth_cap.cpp
    tests/compiler/test_occurrence_cache_key.cpp
    tests/compiler/test_occurrence_dirty_key_authority.cpp
    tests/compiler/test_occurrence_goal_epoch_table.cpp
    tests/compiler/test_occurrence_goal_persist_rehydrate.cpp
    tests/compiler/test_occurrence_goal_vacuous_solve_prevent.cpp
    tests/compiler/test_partial_cone_cap.cpp
    tests/compiler/test_partial_cone_commit_gate.cpp
    tests/compiler/test_solve_delta_unresolved_export.cpp
    tests/compiler/test_type_dep_epoch_prune.cpp
    tests/compiler/test_type_dep_partial_merge.cpp
    tests/compiler/test_type_dirty_cone_dep_graph.cpp
    tests/compiler/test_type_linear_commit_health.cpp
    tests/compiler/test_type_system_health.cpp
    tests/compiler/test_type_system_health_next_action.cpp
    tests/compiler/test_type_timeout_repair.cpp
)
target_include_directories(test_occurrence_coercion_batch PRIVATE src tests)
target_compile_definitions(test_occurrence_coercion_batch PRIVATE
    AURA_SOURCE_DIR="${CMAKE_SOURCE_DIR}"
    AURA_ISSUE_BATCH_MEMBER=1)
aura_test_compile_options(test_occurrence_coercion_batch)
target_link_libraries(test_occurrence_coercion_batch PRIVATE
    aura_test_objects pthread stdc++ stdc++exp aura-reflect)
aura_domain_test_link_light(test_occurrence_coercion_batch)
add_test(NAME test_occurrence_coercion_batch_verification COMMAND ./test_occurrence_coercion_batch)
if(TARGET all_domain_test_targets)
    add_dependencies(all_domain_test_targets test_occurrence_coercion_batch)
endif()


# Domain batch: Linear ownership residual (non cross-closure) (11 members + driver).
add_executable(test_linear_misc_batch
    tests/compiler/test_linear_misc_batch.cpp
    tests/compiler/test_linear_enforce_boundary_align.cpp
    tests/compiler/test_linear_enforce_production_defaults.cpp
    tests/compiler/test_linear_enforce_strict.cpp
    tests/compiler/test_linear_enforce_strict_default.cpp
    tests/compiler/test_linear_escape_commit_hardblock.cpp
    tests/compiler/test_linear_force_unified.cpp
    tests/compiler/test_linear_gc_window.cpp
    tests/compiler/test_linear_partial_revalidate.cpp
    tests/compiler/test_linear_synth_boundary_authority.cpp
    tests/compiler/test_linear_synth_violation.cpp
    tests/compiler/test_linear_three_layer_wire.cpp
)
target_include_directories(test_linear_misc_batch PRIVATE src tests)
target_compile_definitions(test_linear_misc_batch PRIVATE
    AURA_SOURCE_DIR="${CMAKE_SOURCE_DIR}"
    AURA_ISSUE_BATCH_MEMBER=1)
aura_test_compile_options(test_linear_misc_batch)
target_link_libraries(test_linear_misc_batch PRIVATE
    aura_test_objects pthread stdc++ stdc++exp aura-reflect)
aura_domain_test_link_light(test_linear_misc_batch)
add_test(NAME test_linear_misc_batch_verification COMMAND ./test_linear_misc_batch)
if(TARGET all_domain_test_targets)
    add_dependencies(all_domain_test_targets test_linear_misc_batch)
endif()


# Domain batch: Orch / agent / parallel-intend (16 members + driver).
add_executable(test_orch_agent_batch
    tests/orch/test_orch_agent_batch.cpp
    tests/orch/test_agent_apply_mutex.cpp
    tests/orch/test_agent_ask.cpp
    tests/orch/test_agent_ask_typed_corr.cpp
    tests/orch/test_agent_failure_policy.cpp
    tests/orch/test_agent_max_no_yield.cpp
    tests/orch/test_agent_name_table_isolation.cpp
    tests/orch/test_agent_scope.cpp
    tests/orch/test_agent_scope_hierarchy.cpp
    tests/orch/test_failure_policy_bridge.cpp
    tests/orch/test_orch_obs_facade.cpp
    tests/orch/test_orch_scope.cpp
    tests/orch/test_parallel_intend_pure.cpp
    tests/orch/test_parallel_intend_pure_contract.cpp
    tests/orch/test_per_scope_bp_admit.cpp
    tests/orch/test_bare_bp_resolve.cpp
    tests/orch/test_security_schedule_gate.cpp
    tests/orch/test_scope_join_tree_visibility.cpp
)
target_include_directories(test_orch_agent_batch PRIVATE src tests)
target_compile_definitions(test_orch_agent_batch PRIVATE
    AURA_SOURCE_DIR="${CMAKE_SOURCE_DIR}"
    AURA_ISSUE_BATCH_MEMBER=1)
aura_test_compile_options(test_orch_agent_batch)
target_link_libraries(test_orch_agent_batch PRIVATE
    aura_test_objects pthread stdc++ stdc++exp aura-reflect)
aura_domain_test_link_light(test_orch_agent_batch)
add_test(NAME test_orch_agent_batch_verification COMMAND ./test_orch_agent_batch)
if(TARGET all_domain_test_targets)
    add_dependencies(all_domain_test_targets test_orch_agent_batch)
endif()


# Domain batch: Obs / health / epoch invariant leftovers (3 members + driver).
add_executable(test_obs_misc_batch
    tests/compiler/test_obs_misc_batch.cpp
    tests/compiler/test_memo_goal_epoch_health.cpp
    tests/compiler/test_mutation_concurrency_health.cpp
    tests/compiler/test_orch_hot_update_health_throttle.cpp
)
target_include_directories(test_obs_misc_batch PRIVATE src tests)
target_compile_definitions(test_obs_misc_batch PRIVATE
    AURA_SOURCE_DIR="${CMAKE_SOURCE_DIR}"
    AURA_ISSUE_BATCH_MEMBER=1)
aura_test_compile_options(test_obs_misc_batch)
target_link_libraries(test_obs_misc_batch PRIVATE
    aura_test_objects pthread stdc++ stdc++exp aura-reflect)
aura_domain_test_link_light(test_obs_misc_batch)
add_test(NAME test_obs_misc_batch_verification COMMAND ./test_obs_misc_batch)
if(TARGET all_domain_test_targets)
    add_dependencies(all_domain_test_targets test_obs_misc_batch)
endif()


# Domain batch: Leftover issue-suffixed tests (191 members + driver).

# Domain batch: Mutation hold / boundary / guard / steal×mutation (21 members + driver). Stream A1.
add_executable(test_mutation_hold_boundary_batch
    tests/compiler/test_mutation_hold_boundary_batch.cpp
    tests/compiler/test_effect_epoch_mutation_unify.cpp
    tests/compiler/test_guard_exit_occurrence_refresh.cpp
    tests/compiler/test_mutation_contention.cpp
    tests/compiler/test_mutation_guard_try_acquire_unit.cpp
    tests/compiler/test_mutation_hold_estimate.cpp
    tests/compiler/test_mutation_hold_hard_timeout.cpp
    tests/compiler/test_mutation_hold_live.cpp
    tests/compiler/test_mutation_hold_slo.cpp
    tests/compiler/test_linear_frame_sweep_budget.cpp
    tests/compiler/test_mutation_log_pressure.cpp
    tests/compiler/test_mutation_memory_blame.cpp
    tests/compiler/test_outermost_exit_order.cpp
    tests/compiler/test_post_steal_linear_revalidate.cpp
    tests/compiler/test_predicate_memo_boundary_selective.cpp
    tests/compiler/test_typed_mutation_audit_decision.cpp
    tests/core/test_gc_defer_mutation_hold.cpp
    tests/serve/test_boundary_yield_steal_metrics.cpp
    tests/serve/test_depth_safe_mutation_boundary_steal.cpp
    tests/serve/test_mutation_safety_snapshot_steal.cpp
    tests/serve/test_orch_agent_mutation_boundary.cpp
    tests/serve/test_orch_soft_boundary_unified.cpp
    tests/serve/test_yield_while_mutation_held.cpp
)
target_include_directories(test_mutation_hold_boundary_batch PRIVATE src tests)
target_compile_definitions(test_mutation_hold_boundary_batch PRIVATE
    AURA_SOURCE_DIR="${CMAKE_SOURCE_DIR}"
    AURA_ISSUE_BATCH_MEMBER=1)
aura_test_compile_options(test_mutation_hold_boundary_batch)
target_link_libraries(test_mutation_hold_boundary_batch PRIVATE
    aura_test_objects pthread stdc++ stdc++exp aura-reflect)
aura_domain_test_link_light(test_mutation_hold_boundary_batch)
add_test(NAME test_mutation_hold_boundary_batch_verification COMMAND ./test_mutation_hold_boundary_batch)
if(TARGET all_domain_test_targets)
    add_dependencies(all_domain_test_targets test_mutation_hold_boundary_batch)
endif()


# Domain batch: Shape / SoA / storm isolation (14 members + driver). Stream A2.
add_executable(test_shape_soa_storm_batch
    tests/compiler/test_shape_soa_storm_batch.cpp
    tests/compiler/test_dirty_aware_shape_linear_passes.cpp
    tests/compiler/test_hot_pass_dirty_soa.cpp
    tests/compiler/test_shape_compact_storm_isolation.cpp
    tests/compiler/test_shape_high_mutation_storm.cpp
    tests/compiler/test_shape_storm_adaptive.cpp
    tests/compiler/test_soa_ban_residual_aos_bridge.cpp
    tests/compiler/test_soa_dirty_aware_pipeline.cpp
    tests/compiler/test_soa_generation_fence.cpp
    tests/compiler/test_soa_partial_desync_gate.cpp
    tests/compiler/test_soa_residual_production_smoke.cpp
    tests/compiler/test_soa_single_entry_dirty_sync.cpp
    tests/compiler/test_storm_isolation.cpp
    tests/core/test_hot_children_columnar.cpp
    tests/core/test_validate_post_restore_soa.cpp
)
target_include_directories(test_shape_soa_storm_batch PRIVATE src tests)
target_compile_definitions(test_shape_soa_storm_batch PRIVATE
    AURA_SOURCE_DIR="${CMAKE_SOURCE_DIR}"
    AURA_ISSUE_BATCH_MEMBER=1)
aura_test_compile_options(test_shape_soa_storm_batch)
target_link_libraries(test_shape_soa_storm_batch PRIVATE
    aura_test_objects pthread stdc++ stdc++exp aura-reflect)
aura_domain_test_link_light(test_shape_soa_storm_batch)
add_test(NAME test_shape_soa_storm_batch_verification COMMAND ./test_shape_soa_storm_batch)
if(TARGET all_domain_test_targets)
    add_dependencies(all_domain_test_targets test_shape_soa_storm_batch)
endif()


# Domain batch: IR / closure / JIT / deopt / DCE / PrimCall (24 members + driver). Stream A3.
add_executable(test_ir_closure_jit_misc_batch
    tests/compiler/test_ir_closure_jit_misc_batch.cpp
    tests/compiler/test_anonymous_residual_stable_id_policy.cpp
    tests/compiler/test_apply_closure_envframe_soa.cpp
    tests/compiler/test_aura_jit_unused_fn_lock.cpp
    tests/compiler/test_closure_call_must_deopt_toctou.cpp
    tests/compiler/test_comprehensive_live_closure_expire.cpp
    tests/compiler/test_dce_elided_deopt_meta.cpp
    tests/compiler/test_emit_object_deprecated.cpp
    tests/compiler/test_env_lookup_soa_shadow_reverse.cpp
    tests/compiler/test_force_jit_repromote.cpp
    tests/compiler/test_ir_const_string_intern.cpp
    tests/compiler/test_ir_optimize_type_info_chain.cpp
    tests/compiler/test_jit_dual_string_heap.cpp
    tests/compiler/test_jit_interpreter_equivalence_oracle.cpp
    tests/compiler/test_jit_macro_deopt_hygiene.cpp
    tests/compiler/test_live_closure_stable_id_only.cpp
    tests/compiler/test_must_deopt_before_next_call.cpp
    tests/compiler/test_named_closure_stable_id_at_create.cpp
    tests/compiler/test_partial_recompile_single_evict.cpp
    tests/compiler/test_peer_jit_name_soft_stale.cpp
    tests/compiler/test_primcall_narg.cpp
    tests/compiler/test_primcall_str_intern.cpp
    tests/compiler/test_region_priority_deopt_throttle.cpp
    tests/compiler/test_remount_force_deopt.cpp
    tests/compiler/test_source_to_ir_desync_recovery.cpp
    tests/compiler/test_source_to_ir_map_consistency.cpp
    tests/compiler/test_tree_walker_fallback_strict.cpp
)
target_include_directories(test_ir_closure_jit_misc_batch PRIVATE src tests)
target_compile_definitions(test_ir_closure_jit_misc_batch PRIVATE
    AURA_SOURCE_DIR="${CMAKE_SOURCE_DIR}"
    AURA_ISSUE_BATCH_MEMBER=1)
aura_test_compile_options(test_ir_closure_jit_misc_batch)
target_link_libraries(test_ir_closure_jit_misc_batch PRIVATE
    aura_test_objects pthread stdc++ stdc++exp aura-reflect)
aura_domain_test_link_light(test_ir_closure_jit_misc_batch)
add_test(NAME test_ir_closure_jit_misc_batch_verification COMMAND ./test_ir_closure_jit_misc_batch)
if(TARGET all_domain_test_targets)
    add_dependencies(all_domain_test_targets test_ir_closure_jit_misc_batch)
endif()

# Issue #3627: pack-binary binding fixture — compiled with the SAME
# AURA_PRODUCTION_PACK=1 define as the production `aura` target so
# apply_pipeline_strict_defaults is exercised through the pack arm:
# env unset → Forbidden (sandbox=off or not), AURA_PIPELINE_STRICT wins.
# Self-contained (header-only pipeline_policy.hh, no aura_test_objects
# link) so the fixture binary carries exactly one instantiation of the
# inline policy chain. Non-pack Soft face:
# test_tree_walker_fallback_strict.cpp (test_ir_closure_jit_misc_batch).
# Issue #4929: pipeline_policy.hh's inline tree_walker_fallback_policy()
# calls aura::messaging::offload_private_eval_active(), whose definition
# lives in messaging_bridge_impl.cpp. This fixture links no object library,
# so carry that TU (the header-only claim predates #4888).
add_executable(test_pack_pipeline_strict
    tests/compiler/test_pack_pipeline_strict.cpp
    src/compiler/messaging_bridge_impl.cpp)
target_include_directories(test_pack_pipeline_strict PRIVATE src)
target_compile_definitions(test_pack_pipeline_strict PRIVATE AURA_PRODUCTION_PACK=1)
aura_test_compile_options(test_pack_pipeline_strict)
target_link_libraries(test_pack_pipeline_strict PRIVATE pthread stdc++ stdc++exp)
add_test(NAME test_pack_pipeline_strict_verification COMMAND ./test_pack_pipeline_strict)
if(TARGET all_domain_test_targets)
    add_dependencies(all_domain_test_targets test_pack_pipeline_strict)
endif()

# Issue #5876: type->IR mirror narrows to cone nodes whose cached type
# moved. A same-signature rebind of a fan-in define no longer re-lowers every
# caller (measured: 2000 callers 4.3 s -> target < 150 ms).
add_executable(test_rebind_fanin_sig_stable tests/compiler/test_rebind_fanin_sig_stable.cpp)
target_include_directories(test_rebind_fanin_sig_stable PRIVATE src tests)
target_compile_definitions(test_rebind_fanin_sig_stable PRIVATE
    AURA_SOURCE_DIR="${CMAKE_SOURCE_DIR}")
aura_test_compile_options(test_rebind_fanin_sig_stable)
target_link_libraries(test_rebind_fanin_sig_stable PRIVATE
    aura_test_objects pthread stdc++ stdc++exp aura-reflect)
aura_domain_test_link_light(test_rebind_fanin_sig_stable)
add_test(NAME test_rebind_fanin_sig_stable_verification COMMAND ./test_rebind_fanin_sig_stable)
if(TARGET all_domain_test_targets)
    add_dependencies(all_domain_test_targets test_rebind_fanin_sig_stable)
endif()

# Issue #5877: Hard-gate full re-infer is skipped for body-only mutates whose
# SOLVED selective delta needs no second whole-workspace walk.
add_executable(test_mutate_full_infer_skip tests/compiler/test_mutate_full_infer_skip.cpp)
target_include_directories(test_mutate_full_infer_skip PRIVATE src tests)
target_compile_definitions(test_mutate_full_infer_skip PRIVATE
    AURA_SOURCE_DIR="${CMAKE_SOURCE_DIR}")
aura_test_compile_options(test_mutate_full_infer_skip)
target_link_libraries(test_mutate_full_infer_skip PRIVATE
    aura_test_objects pthread stdc++ stdc++exp aura-reflect)
aura_domain_test_link_light(test_mutate_full_infer_skip)
add_test(NAME test_mutate_full_infer_skip_verification COMMAND ./test_mutate_full_infer_skip)
if(TARGET all_domain_test_targets)
    add_dependencies(all_domain_test_targets test_mutate_full_infer_skip)
endif()

# Issue #5878: unexplained out-of-scope TypeError counter + production deny.
add_executable(test_delta_scope_unexplained tests/compiler/test_delta_scope_unexplained.cpp)
target_include_directories(test_delta_scope_unexplained PRIVATE src tests)
target_compile_definitions(test_delta_scope_unexplained PRIVATE
    AURA_SOURCE_DIR="${CMAKE_SOURCE_DIR}")
aura_test_compile_options(test_delta_scope_unexplained)
target_link_libraries(test_delta_scope_unexplained PRIVATE
    aura_test_objects pthread stdc++ stdc++exp aura-reflect)
aura_domain_test_link_light(test_delta_scope_unexplained)
add_test(NAME test_delta_scope_unexplained_verification COMMAND ./test_delta_scope_unexplained)
if(TARGET all_domain_test_targets)
    add_dependencies(all_domain_test_targets test_delta_scope_unexplained)
endif()

# Issue #5879: per-Evaluator mutate type gate override.
add_executable(test_mutate_gate_override tests/compiler/test_mutate_gate_override.cpp)
target_include_directories(test_mutate_gate_override PRIVATE src tests)
target_compile_definitions(test_mutate_gate_override PRIVATE
    AURA_SOURCE_DIR="${CMAKE_SOURCE_DIR}")
aura_test_compile_options(test_mutate_gate_override)
target_link_libraries(test_mutate_gate_override PRIVATE
    aura_test_objects pthread stdc++ stdc++exp aura-reflect)
aura_domain_test_link_light(test_mutate_gate_override)
add_test(NAME test_mutate_gate_override_verification COMMAND ./test_mutate_gate_override)
if(TARGET all_domain_test_targets)
    add_dependencies(all_domain_test_targets test_mutate_gate_override)
endif()

# Review 2026-12-10: tenant scope for a stamped fiber under sandbox=off.
aura_add_domain_test(test_tenant_scope_soft)
add_dependencies(all_domain_test_targets test_tenant_scope_soft)

# Review 2026-12-10: Guard enter/exit bookkeeping (quota refund on a refused
# entry, host-only depth slot pairing).
aura_add_domain_test(test_mutate_guard_accounting)
aura_domain_test_link_light(test_mutate_guard_accounting)

# Review 2026-12-10: heap slot reject accounting — fail-closed stores used to
# drop the write silently; the counters make the loss observable.
add_executable(test_heap_slot_reject tests/compiler/test_heap_slot_reject.cpp)
target_include_directories(test_heap_slot_reject PRIVATE src tests)
aura_test_compile_options(test_heap_slot_reject)
target_link_libraries(test_heap_slot_reject PRIVATE
    aura_test_objects pthread stdc++ stdc++exp aura-reflect)
aura_domain_test_link_light(test_heap_slot_reject)

# Issue #5879 (limit): the #2279 production lock / soft-override pair and its
# alarm are per workspace.
aura_add_domain_test(test_mutate_gate_per_eval_lock)
aura_domain_test_link_light(test_mutate_gate_per_eval_lock)

# Issue #5880: linear bindings in the post-mutate cone force the full walk.
add_executable(test_linear_cone_full_walk tests/compiler/test_linear_cone_full_walk.cpp)
target_include_directories(test_linear_cone_full_walk PRIVATE src tests)
target_compile_definitions(test_linear_cone_full_walk PRIVATE
    AURA_SOURCE_DIR="${CMAKE_SOURCE_DIR}")
aura_test_compile_options(test_linear_cone_full_walk)
target_link_libraries(test_linear_cone_full_walk PRIVATE
    aura_test_objects pthread stdc++ stdc++exp aura-reflect)
aura_domain_test_link_light(test_linear_cone_full_walk)
add_test(NAME test_linear_cone_full_walk_verification COMMAND ./test_linear_cone_full_walk)
if(TARGET all_domain_test_targets)
    add_dependencies(all_domain_test_targets test_linear_cone_full_walk)
endif()

# Issue #4461: float `/` by zero is IEEE; integer `/` by zero is an error value.
aura_add_domain_test(test_and_or_error_value)
aura_domain_test_link_light(test_and_or_error_value)
add_dependencies(all_domain_test_targets test_and_or_error_value)

aura_add_domain_test(test_eval_parse_error_face)
aura_domain_test_link_light(test_eval_parse_error_face)
add_dependencies(all_domain_test_targets test_eval_parse_error_face)

aura_add_domain_test(test_arithmetic_int64_safety)
aura_domain_test_link_light(test_arithmetic_int64_safety)
if(TARGET all_domain_test_targets)
    add_dependencies(all_domain_test_targets test_arithmetic_int64_safety)
endif()


# Domain batch: Module load/rebind/export + query hygiene/index (15 members + driver). Stream A4.
add_executable(test_module_query_batch
    tests/compiler/test_module_query_batch.cpp
    tests/compiler/test_module_export_display.cpp
    tests/compiler/test_module_disk_cache.cpp
    tests/compiler/test_module_load_tail_export.cpp
    tests/compiler/test_module_partition_map.cpp
    tests/compiler/test_module_rebind_residual.cpp
    tests/compiler/test_module_require_freevar.cpp
    tests/compiler/test_module_workspace_source_clobber.cpp
    tests/compiler/test_query_and_replace_batch.cpp
    tests/compiler/test_query_by_marker_provenance.cpp
    tests/compiler/test_query_epoch_contract.cpp
    tests/compiler/test_query_find_by_define.cpp
    tests/compiler/test_query_hygiene_default.cpp
    tests/compiler/test_query_index_composite.cpp
    tests/compiler/test_query_pattern_default_hygiene.cpp
    tests/compiler/test_setcode_rebind_survive.cpp
)
target_include_directories(test_module_query_batch PRIVATE src tests)
target_compile_definitions(test_module_query_batch PRIVATE
    AURA_SOURCE_DIR="${CMAKE_SOURCE_DIR}"
    AURA_ISSUE_BATCH_MEMBER=1)
aura_test_compile_options(test_module_query_batch)
target_link_libraries(test_module_query_batch PRIVATE
    aura_test_objects pthread stdc++ stdc++exp aura-reflect)
aura_domain_test_link_light(test_module_query_batch)
add_test(NAME test_module_query_batch_verification COMMAND ./test_module_query_batch)
if(TARGET all_domain_test_targets)
    add_dependencies(all_domain_test_targets test_module_query_batch)
endif()


# Domain batch: JSON / IO / cap / regex / channel / string escape / TCP listen
# (12 members + driver). Stream A5. #2771 tcp-listen/accept member.
add_executable(test_json_io_cap_batch
    tests/compiler/test_json_io_cap_batch.cpp
    tests/compiler/test_channel_rendezvous.cpp
    tests/compiler/test_command_line_cap_io_read.cpp
    tests/compiler/test_eval_current_no_auto_fix.cpp
    tests/compiler/test_json_parse_number_exception.cpp
    tests/compiler/test_json_parse_object_grow.cpp
    tests/compiler/test_list_end_of_list_void.cpp
    tests/compiler/test_list_walk_jit_pairs.cpp
    tests/compiler/test_load_cap_io_read.cpp
    tests/compiler/test_regex_redos_timeout.cpp
    tests/compiler/test_sys_open_path_harden.cpp
    tests/compiler/test_write_string_escape.cpp
    tests/compiler/test_tcp_listen_accept.cpp
)
target_include_directories(test_json_io_cap_batch PRIVATE src tests)
target_compile_definitions(test_json_io_cap_batch PRIVATE
    AURA_SOURCE_DIR="${CMAKE_SOURCE_DIR}"
    AURA_ISSUE_BATCH_MEMBER=1)
aura_test_compile_options(test_json_io_cap_batch)
target_link_libraries(test_json_io_cap_batch PRIVATE
    aura_test_objects pthread stdc++ stdc++exp aura-reflect)
aura_domain_test_link_light(test_json_io_cap_batch)
add_test(NAME test_json_io_cap_batch_verification COMMAND ./test_json_io_cap_batch)
if(TARGET all_domain_test_targets)
    add_dependencies(all_domain_test_targets test_json_io_cap_batch)
endif()

# Issue #4747 GAP 2: the collector rule needs a body class the plain-walker
# count does not cover. Serve-scheduled bodies own an attached tree-walker
# segment (#4713), so aura_tw_plain_walkers_other() is 0 for them and only
# aura_ir_active_drains_total() (bde9e33cd) stands the file-heap sweeps down
# while a sibling body sits inside its IR drain. tests/compiler/
# test_fibers_serve_ir_sibling_collector.cpp starts both bodies through
# aura::serve::Scheduler and reproduces the #4747 hold-vs-mint shape.
aura_add_domain_test(test_fibers_serve_ir_sibling_collector)
aura_domain_test_link_light(test_fibers_serve_ir_sibling_collector)
if(TARGET all_domain_test_targets)
    add_dependencies(all_domain_test_targets test_fibers_serve_ir_sibling_collector)
endif()

# Issue #5274: the CLI thread-backend body class (no attached tree-walker
# segment) that sits parked in a channel wait forever in a --serve-async game.
# tests/compiler/test_tw_plain_park_reclaim.cpp parks that body, then proves a
# sweep from the main thread runs (query:tw-root-reclaims grows) while the park
# bracket (query:tw-plain-parks) is engaged, and that the parked body's frames
# survive it.
aura_add_domain_test(test_tw_plain_park_reclaim)
aura_domain_test_link_light(test_tw_plain_park_reclaim)
if(TARGET all_domain_test_targets)
    add_dependencies(all_domain_test_targets test_tw_plain_park_reclaim)
endif()


# Domain batch: StableNodeRef / validate / tenant / wire ACs (Stream A6) (8 members + driver). Stream S2.
add_executable(test_stable_ref_validate_batch
    tests/compiler/test_stable_ref_validate_batch.cpp
    tests/compiler/test_edsl_validate_or_refresh.cpp
    tests/compiler/test_stable_ref_cow_refresh_failclosed.cpp
    tests/compiler/test_stable_ref_export_validate.cpp
    tests/compiler/test_stable_ref_tenant_mandate.cpp
    tests/compiler/test_stable_ref_wire_v2.cpp
    tests/core/test_stable_ref_tenant_capture.cpp
    tests/core/test_stable_ref_wire_endian.cpp
    tests/core/test_validate_node_no_abort.cpp
)
target_include_directories(test_stable_ref_validate_batch PRIVATE src tests)
target_compile_definitions(test_stable_ref_validate_batch PRIVATE
    AURA_SOURCE_DIR="${CMAKE_SOURCE_DIR}"
    AURA_ISSUE_BATCH_MEMBER=1)
aura_test_compile_options(test_stable_ref_validate_batch)
target_link_libraries(test_stable_ref_validate_batch PRIVATE
    aura_test_objects pthread stdc++ stdc++exp aura-reflect)
aura_domain_test_link_light(test_stable_ref_validate_batch)
add_test(NAME test_stable_ref_validate_batch_verification COMMAND ./test_stable_ref_validate_batch)
if(TARGET all_domain_test_targets)
    add_dependencies(all_domain_test_targets test_stable_ref_validate_batch)
endif()

# Domain batch: Production hardening / safety / readiness ACs (Stream A7) (8 members + driver). Stream S2.
add_executable(test_production_hardening_batch
    tests/compiler/test_production_hardening_batch.cpp
    tests/compiler/test_commit_readiness_score.cpp
    tests/compiler/test_lock_order_production_soft.cpp
    tests/compiler/test_production_hardening.cpp
    tests/compiler/test_production_safety_p1.cpp
    tests/compiler/test_production_safety_p2.cpp
    tests/compiler/test_production_security_defaults.cpp
    tests/compiler/test_production_stability.cpp
    tests/compiler/test_stdlib_production_review.cpp
)
target_include_directories(test_production_hardening_batch PRIVATE src tests)
target_compile_definitions(test_production_hardening_batch PRIVATE
    AURA_SOURCE_DIR="${CMAKE_SOURCE_DIR}"
    AURA_ISSUE_BATCH_MEMBER=1)
aura_test_compile_options(test_production_hardening_batch)
target_link_libraries(test_production_hardening_batch PRIVATE
    aura_test_objects pthread stdc++ stdc++exp aura-reflect)
aura_domain_test_link_light(test_production_hardening_batch)
add_test(NAME test_production_hardening_batch_verification COMMAND ./test_production_hardening_batch)
if(TARGET all_domain_test_targets)
    add_dependencies(all_domain_test_targets test_production_hardening_batch)
endif()

# Domain batch: PCV / workspace isolation & contention ACs (Stream A8) (7 members + driver). Stream S2.
add_executable(test_pcv_workspace_batch
    tests/core/test_pcv_workspace_batch.cpp
    tests/compiler/test_workspace_mtx_contention.cpp
    tests/compiler/test_workspace_region_concurrency.cpp
    tests/core/test_pcv_exclusive_with_set.cpp
    tests/core/test_pcv_tls_default_on.cpp
    tests/core/test_pcv_tls_scratch.cpp
    tests/core/test_pcv_unique_hotpath.cpp
    tests/core/test_workspace_isolation_wire.cpp
)
target_include_directories(test_pcv_workspace_batch PRIVATE src tests)
target_compile_definitions(test_pcv_workspace_batch PRIVATE
    AURA_SOURCE_DIR="${CMAKE_SOURCE_DIR}"
    AURA_ISSUE_BATCH_MEMBER=1)
aura_test_compile_options(test_pcv_workspace_batch)
target_link_libraries(test_pcv_workspace_batch PRIVATE
    aura_test_objects pthread stdc++ stdc++exp aura-reflect)
aura_domain_test_link_light(test_pcv_workspace_batch)
add_test(NAME test_pcv_workspace_batch_verification COMMAND ./test_pcv_workspace_batch)
if(TARGET all_domain_test_targets)
    add_dependencies(all_domain_test_targets test_pcv_workspace_batch)
endif()

# Issue #4774: links ONLY aura::fiber_rt (-> aura::core): the serve Fiber +
# Scheduler run on worker threads with no Evaluator / JIT in the binary.
add_executable(test_aura_fiber_rt_embed tests/core/test_aura_fiber_rt_embed.cpp)
target_compile_options(test_aura_fiber_rt_embed PRIVATE -Wall -Wextra)
target_link_libraries(test_aura_fiber_rt_embed PRIVATE aura::fiber_rt)
add_test(NAME test_aura_fiber_rt_embed_verification COMMAND ./test_aura_fiber_rt_embed)
if(TARGET all_domain_test_targets)
    add_dependencies(all_domain_test_targets test_aura_fiber_rt_embed)
endif()

# Issue #4774: links ONLY aura::core (no aura_test_objects / evaluator) —
# proves the core headers + contract handler embed with a single target.
add_executable(test_aura_core_embed tests/core/test_aura_core_embed.cpp)
target_compile_options(test_aura_core_embed PRIVATE -Wall -Wextra)
target_link_libraries(test_aura_core_embed PRIVATE aura::core)
add_test(NAME test_aura_core_embed_verification COMMAND ./test_aura_core_embed)
if(TARGET all_domain_test_targets)
    add_dependencies(all_domain_test_targets test_aura_core_embed)
endif()

# Issue #4946: links ONLY aura::eval (the in-process evaluation ABI) and
# includes nothing but eval/aura_eval.h — no module import, no
# aura_test_objects source, no "aura --serve" child. Proves a host can
# create a session, eval source, require std/moead, and read errors back.
add_executable(test_aura_eval_embed tests/core/test_aura_eval_embed.cpp)
target_compile_options(test_aura_eval_embed PRIVATE -Wall -Wextra)
target_compile_definitions(test_aura_eval_embed PRIVATE
    AURA_SOURCE_DIR="${CMAKE_SOURCE_DIR}")
target_link_libraries(test_aura_eval_embed PRIVATE aura::eval)
add_test(NAME test_aura_eval_embed_verification COMMAND ./test_aura_eval_embed)
set_tests_properties(test_aura_eval_embed_verification PROPERTIES
    ENVIRONMENT "AURA_PATH=${CMAKE_SOURCE_DIR}/lib;AURA_SANDBOX=off;AURA_STDLIB_DIR=${CMAKE_SOURCE_DIR}/lib/std;AURA_PIPELINE_STRICT=0"
    TIMEOUT 300)
if(TARGET all_domain_test_targets)
    add_dependencies(all_domain_test_targets test_aura_eval_embed)
endif()

# Domain batch: Arena compact hooks / dtor / force compact ACs (Stream A9) (7 members + driver). Stream S2.
add_executable(test_arena_compact_hooks_batch
    tests/core/test_arena_compact_hooks_batch.cpp
    tests/core/test_arena_adaptive_compact.cpp
    tests/core/test_arena_compact_hook_stats.cpp
    tests/core/test_arena_compact_notify_lifecycle.cpp
    tests/core/test_arena_dtor_clears_hooks.cpp
    tests/core/test_force_compact_hard_mutex.cpp
    tests/core/test_has_on_compact_hook_lock.cpp
    tests/core/test_incremental_restamp.cpp
)
target_include_directories(test_arena_compact_hooks_batch PRIVATE src tests)
target_compile_definitions(test_arena_compact_hooks_batch PRIVATE
    AURA_SOURCE_DIR="${CMAKE_SOURCE_DIR}"
    AURA_ISSUE_BATCH_MEMBER=1)
aura_test_compile_options(test_arena_compact_hooks_batch)
target_link_libraries(test_arena_compact_hooks_batch PRIVATE
    aura_test_objects pthread stdc++ stdc++exp aura-reflect)
aura_domain_test_link_light(test_arena_compact_hooks_batch)
add_test(NAME test_arena_compact_hooks_batch_verification COMMAND ./test_arena_compact_hooks_batch)
if(TARGET all_domain_test_targets)
    add_dependencies(all_domain_test_targets test_arena_compact_hooks_batch)
endif()

# Domain batch: Epoch invariant walk / soft-prod / complete ACs (Stream A10a) (4 members + driver). Stream S2.
add_executable(test_epoch_invariant_misc_batch
    tests/compiler/test_epoch_invariant_misc_batch.cpp
    tests/compiler/test_epoch_bump_invariant.cpp
    tests/compiler/test_epoch_invariant_complete.cpp
    tests/compiler/test_epoch_invariant_soft_prod.cpp
    tests/compiler/test_epoch_invariant_walk.cpp
)
target_include_directories(test_epoch_invariant_misc_batch PRIVATE src tests)
target_compile_definitions(test_epoch_invariant_misc_batch PRIVATE
    AURA_SOURCE_DIR="${CMAKE_SOURCE_DIR}"
    AURA_ISSUE_BATCH_MEMBER=1)
aura_test_compile_options(test_epoch_invariant_misc_batch)
target_link_libraries(test_epoch_invariant_misc_batch PRIVATE
    aura_test_objects pthread stdc++ stdc++exp aura-reflect)
aura_domain_test_link_llvm_jit(test_epoch_invariant_misc_batch)
add_test(NAME test_epoch_invariant_misc_batch_verification COMMAND ./test_epoch_invariant_misc_batch)
if(TARGET all_domain_test_targets)
    add_dependencies(all_domain_test_targets test_epoch_invariant_misc_batch)
endif()

# Domain batch: GC heap/closures/coord leftover ACs (Stream A10b) (7 members + driver). Stream S2.
# Review R2/R3/R4 (2026-12-09): + test_gc_card_table_sticky (sticky
# remembered-set drain invariants and card-span ranges) and
# test_gc_phase_contracts (work-packet capacity + incremental phase graph).
add_executable(test_gc_misc_batch
    tests/compiler/test_gc_misc_batch.cpp
    tests/compiler/test_gc_closures_mtx_flush_sweep.cpp
    tests/compiler/test_gc_coord_scope.cpp
    tests/compiler/test_gc_heap_cells_clear.cpp
    tests/compiler/test_gc_pin_cell.cpp
    tests/compiler/test_gc_card_table_sticky.cpp
    tests/compiler/test_gc_phase_contracts.cpp
    src/core/simd_kernels.cpp # Issue #6176: GC card/mark tables call SIMD fill
    tests/compiler/test_gc_slo_pacer.cpp
    tests/compiler/test_sticky_duty_cycle.cpp
    tests/compiler/test_gc_mark_block.cpp
    tests/compiler/test_request_arena_isolation.cpp
    tests/compiler/test_gc_bounded_pause.cpp
    tests/serve/test_atomic_mark_bitvector.cpp
    tests/serve/test_gc_mark_size_inject.cpp
)
target_include_directories(test_gc_misc_batch PRIVATE src tests)
target_compile_definitions(test_gc_misc_batch PRIVATE
    AURA_SOURCE_DIR="${CMAKE_SOURCE_DIR}"
    AURA_ISSUE_BATCH_MEMBER=1)
aura_test_compile_options(test_gc_misc_batch)
target_link_libraries(test_gc_misc_batch PRIVATE
    aura_test_objects pthread stdc++ stdc++exp aura-reflect)
aura_domain_test_link_light(test_gc_misc_batch)
add_test(NAME test_gc_misc_batch_verification COMMAND ./test_gc_misc_batch)
if(TARGET all_domain_test_targets)
    add_dependencies(all_domain_test_targets test_gc_misc_batch)
endif()

# Domain batch: Hot-pass / hot-contract / strategy ACs (Stream A10c) (5 members + driver). Stream S2.
add_executable(test_hot_pass_contract_batch
    tests/compiler/test_hot_pass_contract_batch.cpp
    tests/compiler/test_hot_contract_placement.cpp
    tests/compiler/test_hot_contract_unify.cpp
    tests/compiler/test_hot_pass_hard_dod.cpp
    tests/compiler/test_hot_pass_pure_wrap.cpp
    tests/compiler/test_hot_strategy.cpp
)
target_include_directories(test_hot_pass_contract_batch PRIVATE src tests)
target_compile_definitions(test_hot_pass_contract_batch PRIVATE
    AURA_SOURCE_DIR="${CMAKE_SOURCE_DIR}"
    AURA_ISSUE_BATCH_MEMBER=1)
aura_test_compile_options(test_hot_pass_contract_batch)
target_link_libraries(test_hot_pass_contract_batch PRIVATE
    aura_test_objects pthread stdc++ stdc++exp aura-reflect)
aura_domain_test_link_light(test_hot_pass_contract_batch)
add_test(NAME test_hot_pass_contract_batch_verification COMMAND ./test_hot_pass_contract_batch)
if(TARGET all_domain_test_targets)
    add_dependencies(all_domain_test_targets test_hot_pass_contract_batch)
endif()

# Domain batch: Macro hygiene / checkpoint ACs (Stream A10d) (4 members + driver). Stream S2.
add_executable(test_macro_hygiene_batch
    tests/compiler/test_macro_hygiene_batch.cpp
    tests/compiler/test_hygiene_checkpoint.cpp
    tests/compiler/test_macro_cross_flat_hygiene.cpp
    tests/compiler/test_macro_hygiene_limits.cpp
    tests/reflect/test_hygiene_diagnostic.cpp
    tests/compiler/test_rest_param_hygiene.cpp
    tests/compiler/test_rest_param_nested_qq_hygiene.cpp
)
target_include_directories(test_macro_hygiene_batch PRIVATE src tests)
target_compile_definitions(test_macro_hygiene_batch PRIVATE
    AURA_SOURCE_DIR="${CMAKE_SOURCE_DIR}"
    AURA_ISSUE_BATCH_MEMBER=1)
aura_test_compile_options(test_macro_hygiene_batch)
target_link_libraries(test_macro_hygiene_batch PRIVATE
    aura_test_objects pthread stdc++ stdc++exp aura-reflect)
aura_domain_test_link_light(test_macro_hygiene_batch)
add_test(NAME test_macro_hygiene_batch_verification COMMAND ./test_macro_hygiene_batch)
if(TARGET all_domain_test_targets)
    add_dependencies(all_domain_test_targets test_macro_hygiene_batch)
endif()

# Domain batch: Cascade / adaptive thr / instr impact ACs (Stream A10e) (8 members + driver). Stream S2.
add_executable(test_cascade_impact_batch
    tests/compiler/test_cascade_impact_batch.cpp
    tests/compiler/test_adaptive_cascade_depth_partial_thr.cpp
    tests/compiler/test_adaptive_reverify_limit.cpp
    tests/compiler/test_cascade_incremental_pass_suite.cpp
    tests/compiler/test_cascade_skip_metrics.cpp
    tests/compiler/test_dep_graph_hybrid_cascade.cpp
    tests/compiler/test_frame_budget_cascade_isolation.cpp
    tests/compiler/test_instr_impact_minimal_dirty.cpp
    tests/compiler/test_instruction_level_impact_partial.cpp
)
target_include_directories(test_cascade_impact_batch PRIVATE src tests)
target_compile_definitions(test_cascade_impact_batch PRIVATE
    AURA_SOURCE_DIR="${CMAKE_SOURCE_DIR}"
    AURA_ISSUE_BATCH_MEMBER=1)
aura_test_compile_options(test_cascade_impact_batch)
target_link_libraries(test_cascade_impact_batch PRIVATE
    aura_test_objects pthread stdc++ stdc++exp aura-reflect)
aura_domain_test_link_light(test_cascade_impact_batch)
add_test(NAME test_cascade_impact_batch_verification COMMAND ./test_cascade_impact_batch)
if(TARGET all_domain_test_targets)
    add_dependencies(all_domain_test_targets test_cascade_impact_batch)
endif()

# Domain batch: Cross-COW soft migrate / drift contract (Stream A10f) (2 members + driver). Stream S2.
add_executable(test_cross_cow_batch
    tests/compiler/test_cross_cow_batch.cpp
    tests/compiler/test_cross_cow_drift_contract.cpp
    tests/compiler/test_cross_cow_soft_migrate.cpp
)
target_include_directories(test_cross_cow_batch PRIVATE src tests)
target_compile_definitions(test_cross_cow_batch PRIVATE
    AURA_SOURCE_DIR="${CMAKE_SOURCE_DIR}"
    AURA_ISSUE_BATCH_MEMBER=1)
aura_test_compile_options(test_cross_cow_batch)
target_link_libraries(test_cross_cow_batch PRIVATE
    aura_test_objects pthread stdc++ stdc++exp aura-reflect)
aura_domain_test_link_light(test_cross_cow_batch)
add_test(NAME test_cross_cow_batch_verification COMMAND ./test_cross_cow_batch)
if(TARGET all_domain_test_targets)
    add_dependencies(all_domain_test_targets test_cross_cow_batch)
endif()

# Domain batch: Lock-order audit ACs (Stream C soft-home for 2316/2354) (2 members + driver). Stream S2.
add_executable(test_lock_order_audit_batch
    tests/compiler/test_lock_order_audit_batch.cpp
    tests/compiler/test_lock_order_audit.cpp
    tests/compiler/test_lock_order_audit_hard.cpp
)
target_include_directories(test_lock_order_audit_batch PRIVATE src tests)
target_compile_definitions(test_lock_order_audit_batch PRIVATE
    AURA_SOURCE_DIR="${CMAKE_SOURCE_DIR}"
    AURA_ISSUE_BATCH_MEMBER=1)
aura_test_compile_options(test_lock_order_audit_batch)
target_link_libraries(test_lock_order_audit_batch PRIVATE
    aura_test_objects pthread stdc++ stdc++exp aura-reflect)
aura_domain_test_link_light(test_lock_order_audit_batch)
add_test(NAME test_lock_order_audit_batch_verification COMMAND ./test_lock_order_audit_batch)
if(TARGET all_domain_test_targets)
    add_dependencies(all_domain_test_targets test_lock_order_audit_batch)
endif()

# Domain batch: Reemit production default defer (Stream C soft-home for 2205/2208) (3 members + driver). Stream S2.
#   #3373: production CompilerService wires aura_set_reemit_candidate_fn
#   so decide_and_reemit is no longer a skeleton no-op under production.
add_executable(test_reemit_defer_batch
    tests/compiler/test_reemit_defer_batch.cpp
    tests/compiler/test_reemit_production_default_defer.cpp
    tests/compiler/test_reemit_production_default_defer_v2.cpp
    tests/compiler/test_reemit_production_provider_wired.cpp
)
target_include_directories(test_reemit_defer_batch PRIVATE src tests)
target_compile_definitions(test_reemit_defer_batch PRIVATE
    AURA_SOURCE_DIR="${CMAKE_SOURCE_DIR}"
    AURA_ISSUE_BATCH_MEMBER=1)
aura_test_compile_options(test_reemit_defer_batch)
target_link_libraries(test_reemit_defer_batch PRIVATE
    aura_test_objects pthread stdc++ stdc++exp aura-reflect)
aura_domain_test_link_llvm_jit(test_reemit_defer_batch)
add_test(NAME test_reemit_defer_batch_verification COMMAND ./test_reemit_defer_batch)
if(TARGET all_domain_test_targets)
    add_dependencies(all_domain_test_targets test_reemit_defer_batch)
endif()


# Domain batch: Type/txn/predicate leftover ACs (Stream A10g) (9 members + driver). Stream S2.
add_executable(test_type_txn_misc_batch
    tests/compiler/test_type_txn_misc_batch.cpp
    tests/compiler/test_dispatch_required_effects.cpp
    tests/compiler/test_hard_gate_full_strict.cpp
    tests/compiler/test_mutate_type_gate.cpp
    tests/compiler/test_partial_cs_single_source.cpp
    tests/compiler/test_persistent_typechecker.cpp
    tests/compiler/test_predicate_meet_join_lattice.cpp
    tests/compiler/test_subtype_constraint_meet.cpp
    tests/compiler/test_timeout_repair_rich_roots.cpp
    tests/compiler/test_type_dirty_txn_order.cpp
)
target_include_directories(test_type_txn_misc_batch PRIVATE src tests)
target_compile_definitions(test_type_txn_misc_batch PRIVATE
    AURA_SOURCE_DIR="${CMAKE_SOURCE_DIR}"
    AURA_ISSUE_BATCH_MEMBER=1)
aura_test_compile_options(test_type_txn_misc_batch)
target_link_libraries(test_type_txn_misc_batch PRIVATE
    aura_test_objects pthread stdc++ stdc++exp aura-reflect)
aura_domain_test_link_light(test_type_txn_misc_batch)
add_test(NAME test_type_txn_misc_batch_verification COMMAND ./test_type_txn_misc_batch)
if(TARGET all_domain_test_targets)
    add_dependencies(all_domain_test_targets test_type_txn_misc_batch)
endif()

# Domain batch: Serve legacy issue_199x + spawn/mailbox leftovers (Stream A10h) (6 members + driver). Stream S2.
add_executable(test_serve_legacy_issue_batch
    tests/serve/test_serve_legacy_issue_batch.cpp
    tests/serve/test_gc_closure_iteration_race.cpp
    tests/serve/test_gc_module_lock_race.cpp
    tests/serve/test_fiber_stack_cas_init.cpp
    tests/serve/test_gc_heap_direct_clear.cpp
    tests/serve/test_mutate_mailbox_starvation_throttle.cpp
    tests/serve/test_spawn_quota_no_leak.cpp
)
target_include_directories(test_serve_legacy_issue_batch PRIVATE src tests)
target_compile_definitions(test_serve_legacy_issue_batch PRIVATE
    AURA_SOURCE_DIR="${CMAKE_SOURCE_DIR}"
    AURA_ISSUE_BATCH_MEMBER=1)
aura_test_compile_options(test_serve_legacy_issue_batch)
target_link_libraries(test_serve_legacy_issue_batch PRIVATE
    aura_test_objects pthread stdc++ stdc++exp aura-reflect)
aura_domain_test_link_light(test_serve_legacy_issue_batch)
add_test(NAME test_serve_legacy_issue_batch_verification COMMAND ./test_serve_legacy_issue_batch)
if(TARGET all_domain_test_targets)
    add_dependencies(all_domain_test_targets test_serve_legacy_issue_batch)
endif()

# Domain batch: Value-tag hotpath ban/path ACs (Stream A10i) (2 members + driver). Stream S2.
# Issue #2616 / #3391: hot-path classify_eval_value_tag ban gate is wired
# via build.py (check_domain_misc) — comment-fold alias kept
# here for the #3391 AC3 source-cite needle (batch-rename wave safe).
add_executable(test_value_tag_hotpath_batch
    tests/compiler/test_value_tag_hotpath_batch.cpp
    tests/compiler/test_value_tag_hot_path.cpp
    tests/compiler/test_value_tag_hotpath_ban.cpp
)
target_include_directories(test_value_tag_hotpath_batch PRIVATE src tests)
target_compile_definitions(test_value_tag_hotpath_batch PRIVATE
    AURA_SOURCE_DIR="${CMAKE_SOURCE_DIR}"
    AURA_ISSUE_BATCH_MEMBER=1)
aura_test_compile_options(test_value_tag_hotpath_batch)
target_link_libraries(test_value_tag_hotpath_batch PRIVATE
    aura_test_objects pthread stdc++ stdc++exp aura-reflect)
aura_domain_test_link_light(test_value_tag_hotpath_batch)
add_test(NAME test_value_tag_hotpath_batch_verification COMMAND ./test_value_tag_hotpath_batch)
if(TARGET all_domain_test_targets)
    add_dependencies(all_domain_test_targets test_value_tag_hotpath_batch)
endif()

add_executable(test_misc_issue_fold_batch
    tests/compiler/test_misc_issue_fold_batch.cpp
    tests/compiler/test_aether_denseness_residual.cpp
    tests/compiler/test_audit_wal_force_multi_tenant.cpp
    tests/compiler/test_aura_sandbox_env.cpp
    tests/compiler/test_bugfix.cpp
    tests/compiler/test_commercial_tenant_profile.cpp
    tests/compiler/test_compact_policy.cpp
    tests/compiler/test_delta_truncate_goal_priority.cpp
    tests/compiler/test_dual_path_desync_hard_fail.cpp
    tests/compiler/test_escape_move_elision_gate.cpp
    tests/compiler/test_incremental_soundness_oracle.cpp
    tests/compiler/test_mutate_capability_force.cpp
    tests/compiler/test_orch_scope_child.cpp
    tests/compiler/test_post_compact_lifecycle.cpp
    tests/compiler/test_reverify_expand.cpp
    tests/compiler/test_rollback_by_marker.cpp
    tests/compiler/test_selfevo_bugfix.cpp
    tests/compiler/test_shape_profiler_concurrency.cpp
    tests/compiler/test_symbol_eq.cpp
    tests/compiler/test_truncate_commit_gate.cpp
    tests/compiler/test_try_catch_bind.cpp
    tests/compiler/test_while_define_oneshot.cpp
    tests/core/test_fixup_deltas.cpp
    tests/core/test_reset_slot_parent_edges.cpp
    tests/core/test_restamp_sla_observability.cpp
    tests/core/test_subtree_dirty_bounds.cpp
    tests/core/test_transaction_guard.cpp
    # Reflect TUs stay on standalone -freflection targets (test_ir_pod_phase4 /
    # test_opcode_reflect / test_reflect_isolation). Folding them into this
    # std-module batch compiles without -freflection and breaks P2996.
)
target_include_directories(test_misc_issue_fold_batch PRIVATE src tests)
target_compile_definitions(test_misc_issue_fold_batch PRIVATE
    AURA_SOURCE_DIR="${CMAKE_SOURCE_DIR}"
    AURA_ISSUE_BATCH_MEMBER=1)
aura_test_compile_options(test_misc_issue_fold_batch)
target_link_libraries(test_misc_issue_fold_batch PRIVATE
    aura_test_objects pthread stdc++ stdc++exp aura-reflect)
aura_domain_test_link_light(test_misc_issue_fold_batch)
add_test(NAME test_misc_issue_fold_batch_verification COMMAND ./test_misc_issue_fold_batch)
if(TARGET all_domain_test_targets)
    add_dependencies(all_domain_test_targets test_misc_issue_fold_batch)
endif()

aura_add_domain_test(test_arena_batch)
aura_domain_test_link_llvm_jit(test_arena_batch)
set_target_properties(test_arena_batch PROPERTIES EXCLUDE_FROM_ALL TRUE)

# Issue #2067: Linear Ownership runtime enforcement + post-mutate revalidate.
aura_add_domain_test(test_linear_runtime_violation)
aura_domain_test_link_light(test_linear_runtime_violation)

# Issue #5885: narrow mutate:rebind grant (not the Mutate bit).
aura_add_domain_test(test_rebind_grant)
aura_domain_test_link_light(test_rebind_grant)

# Issues #5894 / #5893 / #5897: file workspace, nested-literal rebind, hash data.
aura_add_domain_test(test_prod_rebind_hash)
aura_domain_test_link_light(test_prod_rebind_hash)

# Issue #2066: DeadCoercionElimination IR-layer CastOp elision (CastOp after narrow).
aura_add_domain_test(test_dead_coercion_elim)
aura_domain_test_link_light(test_dead_coercion_elim)

# Issue #2065: solve_delta epoch filter — skip already-processed roots in current epoch.
aura_add_domain_test(test_solve_delta_epoch_filter)
aura_domain_test_link_light(test_solve_delta_epoch_filter)
# Issue #3557: production force-escalate solve_delta cap-hit to full
# (residual #G2, type-checker x type-system). Test in tests/compiler/
# (src/-aligned suite per #81934 / 2026-07-24 agent-repo rule).
aura_add_domain_test(test_solve_delta_after_mutate)
aura_domain_test_link_light(test_solve_delta_after_mutate)
add_dependencies(all_domain_test_targets test_solve_delta_after_mutate)


# Issue #2064: blame/provenance stamping on Dynamic degrade + CoercionMap fallback paths.
aura_add_domain_test(test_blame_stamp_on_degrade)
aura_domain_test_link_light(test_blame_stamp_on_degrade)

# Issue #2063: Dirty cascade subtree-skip (summary-dirty early-exit) optimization.
aura_add_domain_test(test_dirty_cascade_optimize)
aura_domain_test_link_light(test_dirty_cascade_optimize)

# Issue #1575 / #3417: DirtyPropagation BFS cascade + full-cone skip gate.
aura_add_domain_test(test_dirty_propagation_cascade)
aura_domain_test_link_light(test_dirty_propagation_cascade)

# Issue #2062: StringPool thread-safe intern + ASTArena integration (concurrent fibers).
aura_add_domain_test(test_stringpool_concurrent_intern)
aura_domain_test_link_light(test_stringpool_concurrent_intern)

















# Issue #2528: long-session SLA surface for generation-wrap restamp.
# Additive observability on top of #2402/#2122/#2394 (#2061 lineage).
# Exposes restamp-us-p99 / restamp-us-last / restamp-slo-breach-total +
# AURA_REStamp_SLO_US env-resolved budget via query:stable-ref-sv-scale-stats.









































# Issue #2472: close TOCTOU in aura_closure_call MustDeopt lock-downgrade

# Issue #2473: flush_gc_roots / compact_sweep take closures_mtx_ when


# Issue #2475: remove unused default-constructed fn_lock in

# Issue #2476: partial_recompile single-pass eviction (invalidate_prefix




















































# Issue #2281: Agent-visible TypedMutationAudit decision query (Sampled

# Issue #2282: unified dead-coercion layered counter (AST elide + IR DCE + dirty-cone skip).

# Issue #2283: wire type_dep_graph_ into infer_flat_partial primary affected set
# via touched_type_ids (CS touched_roots + occurrence vars + rebinding type change).

# Issue #2284: Agent-first-class TIMEOUT repair surface (structured unresolved_affected_nodes).
# Publish site on every TIMEOUT / hard-reject (#2277 parity) + 8 new atomics + 1 additive























# Linear cross-closure family (#2563 / #2612 / #2623) — one thematic suite.
# Prefer extending test_linear_cross_closure.cpp; do not re-add per-issue files.
aura_add_domain_test(test_linear_cross_closure)
aura_domain_test_link_light(test_linear_cross_closure)
add_dependencies(all_domain_test_targets test_linear_cross_closure)

# Issue #3361: note_densify_entry_under_live_mutation immediate revalidate —
# closes the I6 residual where the dirty-root walk was deferred to Guard exit.
# src-aligned with src/compiler/typed_mutation_audit.h (per #81934 constraint).
aura_add_domain_test(test_linear_densify_immediate_revalidate)
aura_domain_test_link_light(test_linear_densify_immediate_revalidate)
add_dependencies(all_domain_test_targets test_linear_densify_immediate_revalidate)


























































# Issue #2224: mandate StableNodeRef tenant stamp on export (Phase A
# export_ref / export_ref_safe) + resolve-time isolation gate (Phase B

# Issue #2225: durable side-car SecurityEvent WAL + expand ring to
# 1024 + wrap counter, for forensic replay after process restart.
# Phase A ring capacity + Phase B side-car WAL + Phase C replay +

# Issue #2227: hard reclaim path for join drain residual fibers
# (no leak after cancel+drain under non-yielding bodies). Fiber
# back-pointer + Scheduler orphan tracking + orch/parallel wire-up +

# Issue #2228: backpressure-driven spawn admission control
# (soft-reject when process-wide mailbox BP rate is at/above the
# configured threshold). closes the producer/consumer feedback loop



# Issue #2584: AURA_COMMERCIAL_TENANT config profile (Restricted default
# hard-fiber isolation for commercial deployments; AURA_HARD_FIBER_ISOLATION=0
# still wins as explicit override). Active profile exposed via


# Issue #2465: decay window on mailbox_bp_recent_total so the #2228 admission
# gate doesn't permanently deny every spawn_agent_with_mailbox after the first
# BP event. Default 30s (matches kJoinDrainResidualHardMsDefault); env override
# AURA_ORCH_BP_DECAY_MS (0 disables decay; counter then truly monotonic).
aura_add_domain_test(test_orch_admission_decay)
aura_domain_test_link_light(test_orch_admission_decay)
add_dependencies(all_domain_test_targets test_orch_admission_decay)



# Issue #2229: lift FailurePolicy / RestartPolicy onto AgentScope
# supervision. AgentFailureAction (ReportOnly / Cancel / RestartN)
# + AgentFailurePolicy + RestartN path in AgentScope::watch_all
# (re-spawn under same AgentSpec + max_restarts cap +



# Issue #2230: harden pure-parallel contract tests + document
# isolation boundaries. Locks the three metric paths
# (pure_unlocked_applies / pure_fallback_locked /
# pure_contract_violated) with explicit ACs in
# tests/orch/test_parallel_intend_pure_contract.cpp and adds a
# "Pitfalls" sub-section to the README pure contract warning

# Issue #2231 / #2401: agent-ask + agent-reply (standard response path).
# Re-enabled after #2401 pending-ask table + agent_reply closed the



aura_add_domain_test(test_gc_compact_batch)
aura_domain_test_link_llvm_jit(test_gc_compact_batch)
set_target_properties(test_gc_compact_batch PROPERTIES EXCLUDE_FROM_ALL TRUE)

aura_add_domain_test(test_gc_compact_sweep_batch)
aura_domain_test_link_light(test_gc_compact_sweep_batch)
set_target_properties(test_gc_compact_sweep_batch PROPERTIES EXCLUDE_FROM_ALL TRUE)
aura_add_domain_test(test_moving_densify_recovery_due)
aura_domain_test_link_light(test_moving_densify_recovery_due)
set_target_properties(test_moving_densify_recovery_due PROPERTIES EXCLUDE_FROM_ALL TRUE)

# Issue #5915: compact_sweep must fail closed on partial pair/string marks.
aura_add_domain_test(test_gc_compact_sweep_partial_marks)
aura_domain_test_link_light(test_gc_compact_sweep_partial_marks)
set_target_properties(test_gc_compact_sweep_partial_marks PROPERTIES EXCLUDE_FROM_ALL TRUE)

aura_add_domain_test(test_gc_batch)
aura_domain_test_link_light(test_gc_batch)
set_target_properties(test_gc_batch PROPERTIES EXCLUDE_FROM_ALL TRUE)

# ── Wave 8 (#1957): tests/domain/test_fiber_integration_batch (Issue #226) ──
# Closure-bridge Cycle-4 integration tests (raw Scheduler + std::thread +
# many fibers). On-demand build; default-build skips.
aura_add_domain_test(test_fiber_integration_batch)
aura_domain_test_link_light(test_fiber_integration_batch)
set_target_properties(test_fiber_integration_batch PROPERTIES EXCLUDE_FROM_ALL TRUE)
add_dependencies(all_domain_test_targets test_fiber_integration_batch)

# Issue #5211: fiber guard sizing, mprotect failure, worker altstack.
aura_add_domain_test(test_fiber_guard_hardening)
aura_domain_test_link_light(test_fiber_guard_hardening)
set_target_properties(test_fiber_guard_hardening PROPERTIES EXCLUDE_FROM_ALL TRUE)
add_dependencies(all_domain_test_targets test_fiber_guard_hardening)

# Issue #2467: Fiber::is_done() strictly requires state_==Done (was
# conflated with reclaimed_ — let joiners call cleanup hook while body
# was still executing = UAF). JoinStatus::Readded for the
# reclaimed-but-body-still-running path (joiner defers cleanup).
aura_add_domain_test(test_fiber_reclaim_safety)
aura_domain_test_link_light(test_fiber_reclaim_safety)
add_dependencies(all_domain_test_targets test_fiber_reclaim_safety)

# Issue #2498: epoch-scoped off-stack orphan-root table. Non-yielding
# body + hard reclaim → Fiber::release_orphan_roots() drops the global
# table entries (EnvFrame/mailbox refs) without touching the body's
# running stack (Option A — no UAF regression vs #2467/#2468/#2469).
# Fiber::join Reclaimed path + ~Fiber safety net + register on

# Issue #2468: Fiber::resume() pre-check for state_==Done + reclaimed_
# (was: no pre-check, swapcontext on freed stack = UB). Early-return
# with stderr message so misuse is visible in logs but doesn't crash.
aura_add_domain_test(test_fiber_resume_state)
aura_domain_test_link_light(test_fiber_resume_state)
add_dependencies(all_domain_test_targets test_fiber_resume_state)

# Issue #2650 / #2649 H11: fiber-local eval C-stack depth (not TLS sum).
aura_add_domain_test(test_fiber_eval_depth_isolation)
aura_domain_test_link_light(test_fiber_eval_depth_isolation)
add_dependencies(all_domain_test_targets test_fiber_eval_depth_isolation)

# Issue #2653 / #2649 H10: load_module_file refuse non-module paths + own path.
aura_add_domain_test(test_module_path_refuse)
aura_domain_test_link_light(test_module_path_refuse)
add_dependencies(all_domain_test_targets test_module_path_refuse)

# Issue #2651 / #2649 H9: concurrent PMR / string_heap / ASTArena allocate.
aura_add_domain_test(test_pmr_alloc_fiber_safe)
aura_domain_test_link_light(test_pmr_alloc_fiber_safe)
add_dependencies(all_domain_test_targets test_pmr_alloc_fiber_safe)

# Issue #2652 / #2649 H12: empty stats keys / NUL display / hash races.
# Issue #3400: fixture registered (was registry-only, never built) so the
# check-stable-ref node-gen domain probe rows actually compile + run.
# Lives in tests/core/ per #81934/#81967.
aura_add_domain_test(test_string_heap_corruption_guard)
aura_domain_test_link_light(test_string_heap_corruption_guard)
add_dependencies(all_domain_test_targets test_string_heap_corruption_guard)

# Issue #4631: the hash CONSTRUCTOR and hash-set! silently dropped the
# empty string as a key (the #2652 guard treated "" as a corruption
# sentinel). The empty string is an ordinary key; a corrupt string index
# must RAISE, never no-op.
aura_add_domain_test(test_hash_empty_string_key)
aura_domain_test_link_light(test_hash_empty_string_key)
add_dependencies(all_domain_test_targets test_hash_empty_string_key)

aura_add_domain_test(test_stale_ref_string_heap)
aura_domain_test_link_light(test_stale_ref_string_heap)
add_dependencies(all_domain_test_targets test_stale_ref_string_heap)

# Issue #4543: string_heap_ grows only through LockedStringHeap::mint
# (compile-time no push_back; concurrent mint + shared-Evaluator prim stress;
# run under --sanitizer=tsan for the race face).
aura_add_domain_test(test_locked_string_heap)
aura_domain_test_link_light(test_locked_string_heap)
add_dependencies(all_domain_test_targets test_locked_string_heap)

# RegionHeap (#6110) lock-free TCache + cross-thread remote-free chaos test.
aura_add_domain_test_standalone(test_region_heap_alloc)
aura_domain_test_link_light(test_region_heap_alloc)
add_dependencies(all_domain_test_targets test_region_heap_alloc)

# Issue #5722: CellHeap must reject the 16M-cell cap with length_error before
# ensure_block indexes blocks_[kMaxBlocks] (the soak's 0x1000000 SIGSEGV).
aura_add_domain_test_standalone(test_cell_heap_capacity)
aura_domain_test_link_light(test_cell_heap_capacity)
add_dependencies(all_domain_test_targets test_cell_heap_capacity)

# Issue #5722: stale reason bits with zero per-reason depth must not gate GC.
aura_add_domain_test(test_gc_defer_reconcile)
aura_domain_test_link_light(test_gc_defer_reconcile)
add_dependencies(all_domain_test_targets test_gc_defer_reconcile)
aura_add_domain_test(test_pair_heap_capacity)
aura_domain_test_link_light(test_pair_heap_capacity)
add_dependencies(all_domain_test_targets test_pair_heap_capacity)

# Issue #6272: PairHeap owner-block bitmap avoids O(blocks^2) arena-pair shade scans.
aura_add_domain_test(test_pair_heap_owned_bitmap)
aura_domain_test_link_light(test_pair_heap_owned_bitmap)
add_dependencies(all_domain_test_targets test_pair_heap_owned_bitmap)

# Issue #2654: language (hash) / hash-set! grow past fixed capacity 8.
aura_add_domain_test(test_hash_table_grow)
aura_domain_test_link_light(test_hash_table_grow)
add_dependencies(all_domain_test_targets test_hash_table_grow)

# Issue #2655: sub-second denseness clocks (current-time-ms / monotonic-ms).
aura_add_domain_test(test_subsecond_clock)
aura_domain_test_link_light(test_subsecond_clock)
add_dependencies(all_domain_test_targets test_subsecond_clock)

# Issue #2921: current-source / snapshot roundtrip matrix (#2918–#2920 lock)
aura_add_domain_test(test_current_source_roundtrip)
aura_domain_test_link_light(test_current_source_roundtrip)
add_dependencies(all_domain_test_targets test_current_source_roundtrip)

# Issue #4772: chunk-tracked COW columns (header-only unit test).
add_executable(test_cow_column tests/core/test_cow_column.cpp)
target_include_directories(test_cow_column PRIVATE src)
target_compile_features(test_cow_column PUBLIC cxx_std_26)
target_sources(test_cow_column PRIVATE src/core/contract_handler.cpp)
set_source_files_properties(src/core/contract_handler.cpp PROPERTIES COMPILE_FLAGS "${AURA_CONTRACT_INCLUDE_FLAGS}")
add_test(NAME test_cow_column_verification COMMAND ./test_cow_column)
add_dependencies(all_domain_test_targets test_cow_column)

# Issue #2922: extract ast_unparse library + pretty options (no Evaluator)
aura_add_domain_test(test_ast_unparse)
aura_domain_test_link_light(test_ast_unparse)
add_dependencies(all_domain_test_targets test_ast_unparse)

# Issue #2656: CLI denseness fiber:spawn positive ids (not -1).
aura_add_domain_test(test_fiber_spawn_cli)
aura_domain_test_link_light(test_fiber_spawn_cli)
add_dependencies(all_domain_test_targets test_fiber_spawn_cli)

# Issue #2469: Scheduler::reap_orphans_now() two-phase extraction —
# orphan_mutex_ released before per-fiber cleanup (wait_map_mutex_,
# joiner_map_mutex_, owned_fibers_mutex_ acquisitions). Minimizes
# lock-held window under cancel storms (N=100 parallel timeouts).
aura_add_domain_test(test_orphan_reap_stress)
aura_domain_test_link_light(test_orphan_reap_stress)
add_dependencies(all_domain_test_targets test_orphan_reap_stress)

# Issue #4607: --jit must report an unbound variable like eval. The
# lowering records the names it could not resolve (the unbound-global
# sink) and exec_jit refuses to compile such a program — it takes the
# tree walker (the eval face), which raises the canonical
# "unbound variable: <name>" diagnostic. Door: the sink in TAIL /
# NON-TAIL / HIGHER-ORDER callee position, the no-false-positive
# controls and the source-cite rows.
aura_add_domain_test(test_jit_unbound_callee)
aura_domain_test_link_light(test_jit_unbound_callee)
add_dependencies(all_domain_test_targets test_jit_unbound_callee)

# Issue #4612: hash-ref / hash-has-key? probe by hash (open addressing)
# instead of scanning every slot of the table -- a miss used to cost
# O(table size). Source-cite in
# src/compiler/evaluator_primitives_vector.cpp (the eval_hash_probe
# helper + the four lookup prims) and src/compiler/hash_meta.h (the
# shared tombstone marker). Test in tests/compiler/test_hash_probe.cpp
# (src-aligned per #81934).
aura_add_domain_test(test_hash_probe)
aura_domain_test_link_light(test_hash_probe)
add_dependencies(all_domain_test_targets test_hash_probe)

# IR late-bound globals: a runtime require inside a function binds a name the
# lowering could not resolve, and IR must call it (top-ref) instead of 0.
aura_add_domain_test(test_ir_runtime_require)
aura_domain_test_link_light(test_ir_runtime_require)
add_dependencies(all_domain_test_targets test_ir_runtime_require)

# Issue #2586: single-use / mutation-bound grant (auto-revoke after first
# successful check_and_record_effect that uses the grant's bits; deny path
# does NOT consume). Source-cite in capability_model.hh (CapabilityGrant
# .single_use field, grant() extended signature, grant_once sugar,
# check_and_record_effect consume block, CapabilityEffectMetrics +
# Snapshot) + evaluator_security.cpp / evaluator.ixx (grant_effect_
# capability single_use param) + evaluator_primitives_security.cpp
# (query:capability-effect-stats surfaces capability-single-use-consumed-

# Issue #2587: mutate admission honors agent_throttle_for_mailbox_starvation
# on every entry path (P0, closes BP→admission loop with #2551). Source-cite
# in multi_fiber_mailbox.h (agent_throttle_for_mailbox_starvation atomic +
# mutate_rejected_mailbox_starvation_total counter + aura_orch_mailbox_
# starvation_throttled helper [gnu::always_inline single relaxed load, AC5] +
# note_mutate_rejected_mailbox_starvation bumper) + evaluator_mutation_
# boundary.cpp (try_acquire + try_acquire_for_region throttle gate at top
# covers host + fiber soft path + TransactionGuard host callback
# transitively) + evaluator_primitives_messaging.cpp (query:mf-mailbox-
# stats surfaces mutate-rejected-mailbox-starvation-total / schema-2587 /
# issue-2587 parallel #2551 / #2511 / #2347 issue surface). No docs/design/

# Issue #2588: Aura language surface for AgentScope supervision
# (orch:scope-spawn / orch:scope-watch / orch:scope-join-all /
# orch:scope-cancel-all). Per-Evaluator scope (not process-static —
# g_evaluator_agent_scopes map in src/orch/agent_scope.h is storage;
# AgentScope objects themselves are per-Evaluator). NO global registry
# (MVP linter scripts/coverage/modules/orch_mvp_scope.py still rejects
# AgentRegistry / global_agent_registry / conduct_parallel). Source-cite
# in src/orch/agent_scope.h (per-Evaluator map + helpers) /
# src/orch/agent_spawn.h (OrchModuleStats 6 new metrics) /
# src/compiler/evaluator_primitives_agent.cpp (4 new prims + query:
# orch-module-stats surfaces scope-*-total keys) / src/orch/README.md
# (orch:scope-* section explicit "not a global registry; bound to
# Issue #2589 — observability facade: parallel_orch residual/reclaim
# surfaced via query:orch-module-stats (live read; no double-bookkeeping).
# Test in tests/orch/test_orch_obs_facade.cpp (src-aligned per #81934).
# Issue #2590 — security schedule gate: pure decide_security_schedule
# synthesizes commit_readiness (#2553) + deny rate (#2534) +
# mid-fallback SLO + posture wal_off (#2076). Production denies new
# mutate when gate flips false; soft / sandbox=off is observe-only.
# Test in tests/orch/test_security_schedule_gate.cpp
# Issue #2591 — per-spec mailbox BP admit threshold override
# (multi-tenant / multi-scope isolation). AgentSpec.bp_admit_threshold
# (optional) overrides the process default (#2535) for one spawn;
# nullopt → process default; 0 → admit off for THIS spawn; N > 0 →
# local threshold. Wire surface: Aura :bp-admit-threshold n kwarg on
# (orch:spawn-agent ...). Test in tests/orch/test_per_scope_bp_admit.cpp
# Issue #2592 — mailbox deliver / cross-fiber principal verify at the
# receive site (try_pop + recv). Re-calls
# aura_fiber_install_tenant_scope_for_resume (idempotent; bumps
# tenant_scope_mismatch_total on forged ambient). Closes the
# #2491 residual: ambient principal must match target fiber's
# assigned_tenant_id before handler runs. Test in
# tests/serve/test_mailbox_tenant_principal.cpp

# Issue #5662 P0-3 PR1: TypeRegistry checkpoint / reclaim_to.
aura_add_domain_test(test_type_registry_checkpoint)
add_dependencies(all_domain_test_targets test_type_registry_checkpoint)

# Issue #5844: overlapping offload jobs must not leave the process-wide
# scheduler-hook evaluator on a destroyed private Evaluator.
aura_add_domain_test(test_offload_query_evaluator)
add_dependencies(all_domain_test_targets test_offload_query_evaluator)

# Issue #6346: FlatAST soa_write_epoch_ seqlock read/write fences.
aura_add_domain_test(test_ast_seqlock_memory_order)
aura_domain_test_link_light(test_ast_seqlock_memory_order)
add_dependencies(all_domain_test_targets test_ast_seqlock_memory_order)

# Issue #6347: JIT FFI fast-slot descriptor seqlock + atomic payload.
aura_add_domain_test(test_jit_ffi_fast_desc_concurrency)
aura_domain_test_link_light(test_jit_ffi_fast_desc_concurrency)
add_dependencies(all_domain_test_targets test_jit_ffi_fast_desc_concurrency)

# Issue #6348: park/wake Dekker fences + offload early-break Running restore.
aura_add_domain_test(test_park_handoff_memory_order)
target_sources(test_park_handoff_memory_order PRIVATE
    src/offload/offload_pool.cpp
    src/offload/offload_service.cpp
    src/offload/offload_quota.cpp)
aura_domain_test_link_light(test_park_handoff_memory_order)
add_dependencies(all_domain_test_targets test_park_handoff_memory_order)

# Issue #6349: provenance occupancy ring multi-writer seqlock.
aura_add_domain_test(test_provenance_occupancy_ring_concurrency)
aura_domain_test_link_light(test_provenance_occupancy_ring_concurrency)
add_dependencies(all_domain_test_targets test_provenance_occupancy_ring_concurrency)

# Issue #6350: bus shared-memory image seqlock.
aura_add_domain_test(test_bus_image_seqlock_concurrency)
aura_domain_test_link_light(test_bus_image_seqlock_concurrency)
add_dependencies(all_domain_test_targets test_bus_image_seqlock_concurrency)

# Issue #6351: occurrence persist seqlock multi-writer + rehydrate copy.
aura_add_domain_test(test_occurrence_persist_seqlock_concurrency)
aura_domain_test_link_light(test_occurrence_persist_seqlock_concurrency)
add_dependencies(all_domain_test_targets test_occurrence_persist_seqlock_concurrency)

# Issue #6352: Evaluator raw back-pointer atomic pins + acquire fence.
aura_add_domain_test(test_evaluator_pin_seqlock)
aura_domain_test_link_light(test_evaluator_pin_seqlock)
add_dependencies(all_domain_test_targets test_evaluator_pin_seqlock)

# Issue #6344: closure cache seqlock payload atomics, writer CAS, fences.
aura_add_domain_test(test_jit_closure_cache_race)
aura_domain_test_link_light(test_jit_closure_cache_race)
add_dependencies(all_domain_test_targets test_jit_closure_cache_race)
