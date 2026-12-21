# Shared C++ module (FILE_SET CXX_MODULES) lists for Aura targets.
# Issue #475: single source of truth — adding a module file edits one place.

set(AURA_CXX_MODULE_CORE
    # Issue #901/#905: numeric constants shared with .cpp consumers.
    # Module units cannot include hash_meta.h/basis_points.h in their GMF
    # when importers also include them textually, so this module carries the
    # same values under aura::core::consts (equality is tested).
    src/core/consts.ixx
    src/core/arena.ixx
    src/core/concepts.ixx
    # Issue #1885: layering / dependency DAG / cross-layer contracts
    # (after concepts — imports StableNodeRefLike + DirtyPropagator).
    src/core/module_boundary.ixx
    src/core/cxx26_invariants.ixx
    src/core/error.ixx
    # Issue #1579: multi-dimension ResourceQuota (after error for AuraError bridge).
    src/core/resource_quota.ixx
    src/core/mutation.ixx
    src/core/mutators.ixx
    src/core/ast.ixx
    # Issue #2922: FlatAST → source unparse (after ast.ixx; no Evaluator dep).
    src/core/ast_unparse.ixx
    # FlatAST decomp step 2: MutationVisitor pipeline (imports ast; after ast.ixx).
    src/core/ast_mutation_pipeline.ixx
    # Issue #2000 Phase 2: real LifetimePin RAII pinning + generation stamp
    # + FFI handoff + restamp/invalidate hooks (refines #1226 Phase 1 scaffold).
    src/core/lifetime_pin.ixx
    # Issue #2003: EnvFrame explicit lifetime protocol RAII + scan host
    # (closes the implicit-lifetime drift between MutationBoundary dtor,
    # fiber-steal probe, and compact_sweep paths).
    src/core/envframe_lifetime.ixx
    src/core/panic_checkpoint_raii.ixx
    # Issue #2555: real TransactionGuard type-erased host (before core.ixx re-export).
    src/core/transaction_guard.ixx
    src/core/core.ixx
    src/core/type_arena.ixx
    src/core/type.ixx
    src/parser/lexer.ixx
    src/parser/parser.ixx
)

set(AURA_CXX_MODULE_COMPILER
    # Issue #2294 / #2267: RootRemapPass before evaluator (evaluator imports it).
    src/compiler/root_remap_pass.ixx
    src/compiler/evaluator.ixx
    src/compiler/evaluator_pure.ixx
    src/compiler/macro_expansion.ixx
    src/compiler/adt_runtime.ixx
    src/compiler/cache.ixx
    src/compiler/value.ixx
    src/compiler/ir.ixx
    src/compiler/aot_c_emit.ixx
    # Issue #5574: statically typed subset -> plain C17 (no runtime).
    src/compiler/subset_c.ixx
    src/compiler/lowering.ixx
    src/compiler/ir_soa.ixx
    # Issue #1241 / #1517: SoAView helpers (before pass_manager which imports it).
    src/compiler/soa_view.ixx
    # Issue #1206 / #1575: dirty cascade engine (before pass_manager which imports it).
    src/compiler/dirty_propagation.ixx
    # Issue #1577: centralized Pass concepts (after ir; before pass_manager).
    src/core/concept_constraints.ixx
    src/compiler/ir_executor.ixx
    src/compiler/compute_kind.ixx
    src/compiler/hardware_backend.ixx
    src/compiler/arity.ixx
    src/compiler/constant_folding.ixx
    src/compiler/diag.ixx
    src/compiler/service.ixx
    # Issue #2524 Phase C: pass_manager split — pipeline core + pass impls + facade.
    src/compiler/pass_pipeline_core.ixx
    src/compiler/pass_impls.ixx
    src/compiler/pass_manager.ixx
    # Issue #1201 / #1576: concrete opt passes + contracts (imports pass_manager).
    src/compiler/optimization_passes.ixx
    src/compiler/query.ixx
    src/compiler/coercion_map.ixx
    src/compiler/ir_cache_pure.ixx
    src/compiler/lowering_linear_types.ixx
    src/compiler/ast_walkers.ixx
    src/compiler/ffi_primitives.ixx
    src/compiler/type_checker.ixx
    src/compiler/query_matcher.ixx
)

# Wire the common CXX module FILE_SET onto TARGET.
# Optional flags:
#   WITH_REPL          — include src/repl/repl.cppm (main aura binary)
#   WITH_REFLECT       — include src/reflect/reflect.ixx (issue tests)
#   WITH_TYPE_CONCEPTS — include src/compiler/type_concepts.ixx (issue tests)
#   WITH_TEST_STRATEGY — include src/test/test_strategy.ixx (#1887; issue tests)
function(aura_target_cxx_modules TARGET)
    set(options WITH_REPL WITH_REFLECT WITH_TYPE_CONCEPTS WITH_TEST_STRATEGY)
    cmake_parse_arguments(ARG "${options}" "" "" ${ARGN})

    set(_module_files ${AURA_CXX_MODULE_CORE} ${AURA_CXX_MODULE_COMPILER})
    if(ARG_WITH_REPL)
        list(APPEND _module_files src/repl/repl.cppm)
    endif()
    if(ARG_WITH_REFLECT)
        list(APPEND _module_files src/reflect/reflect.ixx)
    endif()
    if(ARG_WITH_TYPE_CONCEPTS)
        list(APPEND _module_files src/compiler/type_concepts.ixx)
    endif()
    if(ARG_WITH_TEST_STRATEGY)
        # Issue #1887: hot-path / AI self-mod strategy matrix module.
        list(APPEND _module_files src/test/test_strategy.ixx)
    endif()

    target_sources(${TARGET} PUBLIC FILE_SET CXX_MODULES BASE_DIRS src FILES ${_module_files})
    # Issue #6159: service.ixx (and main.cpp on aura) includes the build-time
    # generated git-sha header; make the generator run before any compile/scan.
    if(TARGET aura_build_info)
        add_dependencies(${TARGET} aura_build_info)
        target_include_directories(${TARGET} PRIVATE ${AURA_BUILD_INFO_DIR})
    endif()
endfunction()

# Shared -fcontracts flags for contract_handler / contract_stub.
function(aura_apply_contract_flags TARGET)
    target_sources(${TARGET} PRIVATE
        src/core/contract_handler.cpp
        src/core/contract_stub.cpp
    )
    set_source_files_properties(src/core/contract_handler.cpp PROPERTIES
        COMPILE_FLAGS "${AURA_CONTRACT_INCLUDE_FLAGS}")
    set_source_files_properties(src/core/contract_stub.cpp PROPERTIES
        COMPILE_FLAGS "${AURA_CONTRACT_INCLUDE_FLAGS}")
endfunction()