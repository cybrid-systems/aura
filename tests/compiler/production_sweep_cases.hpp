// Production sweep / hardening / safety field-list cases — Wave 2 consolidation.
// Schema + required fields; behavioral extras stay in EXCLUDE_FROM_ALL root binaries.
// Generated/maintained for tests/compiler/test_obs_schema_matrix.cpp
// (production field-list gates folded into the obs schema suite).
#pragma once
#include <cstddef>
#include <cstdint>

namespace aura::test::prod {

struct ProdCase {
    int schema;
    const char* query;
    const char* const* fields;
    std::size_t n_fields;
    const char* source_stem; // original root binary (EXCLUDE_FROM_ALL)
};

// clang-format off
inline constexpr const char* kProdFields_b[] = {"active", "http-shell-injection-fixed", "recovery-pct-clamped", "compaction-efficiency-clamped", "ast-ref-get-meta-tags", "mutate-string-bounds-bulk", "jit-fallback-status-defined", "signature-jit-fallback-status-defined-compat-a"};
inline constexpr const char* kProdFields_z[] = {"active", "specjit-null-placeholder-fixed", "thread-local-pressure-sample", "eda-strcat-helper", "feedback-metric-order-fixed", "set-marker-dead-ok-removed", "bounded-lru-active", "signature-set-marker-dead-ok-removed-compat", "quota-checks", "quota-rejects"};
inline constexpr const char* kProdFields_a[] = {"active", "hw-coercion-empty-str-fixed", "mutation-history-void-fixed", "query-where-dedup-fixed", "eval-string-bounds-fixed", "signature-ir-marker-hash-active-compat-a"};
inline constexpr const char* kProdFields_c[] = {"active", "eval-async-heap-result", "const-fold-bool-tag-fixed", "const-fold-block-clear", "reflect-bounds-checks", "cache-header-validate-ext", "open-cache-ir-bounds", "schema-unknown-is-object", "signature-open-cache-ir-bounds-compat-a"};
inline constexpr const char* kProdFields[] = {"active", "rebind-validation-honest", "sandbox-capability-gated", "dirty-subtree-bfs-fixed", "ir-marker-stats-hash", "defuse-string-bounds", "ir-cache-lru-active", "ir-cache-max", "signature-serve-health-slo-active-compat-a"};
inline constexpr const char* kProdFields_d[] = {"active", "equal-zero-nil-fixed", "format-void-on-error", "term-metric-double-count-fixed", "signature-env-parent-fallback-fixed-compat-a"};
inline constexpr const char* kProdFields_e[] = {"active", "flat-hash-insert-helper", "selfevo-hyg-dirty-wired", "per-fiber-ex-state-wired", "orch-telemetry-wired", "dead-bump-audit-script", "signature-dead-bump-audit-script-compat"};
inline constexpr const char* kProdFields_f[] = {"active", "math-int64-ub-fixed", "http-get-no-shell", "git-stage-no-shell", "signature-renderer-module-scaffold-compat", "file-path-deny-list", "renderer-module-scaffold"};
inline constexpr const char* kProdFields_g[] = {"active", "ffi-hot-path-scaffold", "zero-copy-framebuffer-supported", "security-core-modules-scaffold", "ansi-helper-supported", "instruction-dirty-short-circuit", "fiber-join-structured", "optimization-passes-registry", "signature-optimization-passes-registry-compat"};
inline constexpr const char* kProdFields_h[] = {"active", "parallel-orch-scaffold", "self-healing-hooks-active", "pure-analysis-pass-asserts", "agent-fiber-safepoint-wired", "dirty-propagation-module", "multi-fiber-mailbox-typed", "hot-path-primitives-module", "eda-parse-common-dedup", "issue-1228"};
inline constexpr const char* kProdFields_i[] = {"active", "agent-capability-gates", "synthesize-json-escape-fixed", "ffi-opaque-tracking-hardened", "value-tag-consteval-contracts", "signature-value-tag-consteval-contracts-compat"};
inline constexpr const char* kProdFields_j[] = {"active", "soa-view-concept-enforced", "arena-shrink-tier-hardened", "soa-view-eval-helpers", "hygiene-ir-marker-propagation", "macro-clone-concurrent-hygiene", "signature-macro-clone-concurrent-hygiene-compat"};
inline constexpr const char* kProdFields_k[] = {"active", "runtime-reflect-bridge-guard", "agent-string-heap-bounds-hardened", "stable-ref-full-path-enforced", "signature-stable-ref-full-path-enforced-compat"};
inline constexpr const char* kProdFields_l[] = {"active", "mark-dirty-bounds-enforced", "rollback-compaction-path", "steal-inner-boundary-hardened", "pattern-hygiene-strict-enforced", "signature-defuse-full-rebuild-fallbacks-compat", "mutation-boundary-primitives-wrapped", "mutation-hold-samples"};
inline constexpr const char* kProdFields_m[] = {"active", "gc-safepoint-mutation-metrics", "ir-soa-cache-consistency-enforced", "panic-checkpoint-steal-hardened", "signature-panic-checkpoint-steal-hardened-compat", "mutate-guard-enforced", "ir-soa-reset-epoch-bumps"};
inline constexpr const char* kProdFields_y[] = {"active", "aot-region-filter-enforced", "hot-update-epoch-fences", "signature-query-and-replace-parse-abort-compat"};
inline constexpr const char* kProdFields_n[] = {"active", "envframe-dualpath-enforced", "steal-starvation-mitigation", "signature-steal-starvation-mitigation-compat", "set-body-define-value-extracted"};
inline constexpr const char* kProdFields_o[] = {"active", "runtime-obs-export-ready", "ir-hygiene-macro-marker-enforced", "hygiene-edsl-awareness", "signature-hygiene-edsl-awareness-compat", "dirty-propagation-to-ir"};
inline constexpr const char* kProdFields_p[] = {"active", "reflect-nested-struct-scaffold", "hygiene-violation-stats-active", "inline-diamond-cfg-fixed", "stable-ref-auto-refresh-enforced", "pattern-hygiene-end-to-end", "signature-pattern-hygiene-default-exclude-compat"};
inline constexpr const char* kProdFields_q[] = {"active", "children-topology-rollback-fidelity", "generation-wrap-restamp-policy", "provenance-boundary-hooks-active", "tree-walker-fallback-reduction", "jit-exception-opcodes-covered", "signature-jit-exception-opcode-lowered-compat", "provenance-boundary-capture-count", "tree-walker-define-cache-hits"};
inline constexpr const char* kProdFields_r[] = {"active", "invalidate-per-block-dirty-active", "closure-bridge-epoch-safety-active", "guard-shape-linear-unified-active", "jit-unhandled-fail-fast-active", "ownership-lambda-params-fixed", "signature-ownership-lambda-params-fixed-compat", "invalidate-per-block-dirty-total"};
inline constexpr const char* kProdFields_s[] = {"active", "fiber-spawn-fid-holder-fixed", "workspace-delete-pointer-refresh", "capability-compile-gates-active", "capability-retrofit-scaffold-active", "capability-exception-control-active", "signature-capability-exception-control-denials-compat"};
inline constexpr const char* kProdFields_t[] = {"active", "custom-predicate-registry-mutex", "inline-max-slot-includes-params", "ghost-orphan-free-on-rollback", "signature-ghost-orphan-free-on-rollback-compat"};
inline constexpr const char* kProdFields_u[] = {"active", "mutation-log-compact-on-rollback", "jit-arena-env-bounds-check", "jit-closure-name-fallback-fixed", "jit-fns-overflow-map-active", "jit-closure-cache-write-lock", "signature-jit-closure-cache-write-lock-compat"};
inline constexpr const char* kProdFields_v[] = {"active", "jit-string-pool-mutex", "jit-float-pool-mutex", "jit-last-module-aot-lock", "jit-closure-is-arena-flag", "jit-arena-env-free-on-reset", "signature-jit-arena-env-free-on-reset-compat"};
inline constexpr const char* kProdFields_w[] = {"active", "cow-boundary-pins-mutex", "jit-runtime-setters-locked", "signature-render-frame-reset-total-compat", "terminal-buffer-creates", "render-hotpath-samples", "render-frame-reset-total"};
inline constexpr const char* kProdFields_x[] = {
    "active", "hotpath-contracts-expanded", "soa-view-bounds-contracts",
    "flatast-column-contracts"};

inline constexpr ProdCase kProdCases[] = {
    {1072, "query:production-hardening-1072-1096-stats", kProdFields_b, sizeof(kProdFields_b) / sizeof(kProdFields_b[0]), "test_production_hardening_1072_1096"},
    {985, "query:production-hardening-985-1013-stats", kProdFields_z, sizeof(kProdFields_z) / sizeof(kProdFields_z[0]), "test_production_hardening_985_1013"},
    {1047, "query:production-safety-1047-1071-stats", kProdFields_a, sizeof(kProdFields_a) / sizeof(kProdFields_a[0]), "test_production_safety_1047_1071"},
    {1097, "query:production-safety-1097-1122-stats", kProdFields_c, sizeof(kProdFields_c) / sizeof(kProdFields_c[0]), "test_production_safety_1097_1122"},
    {1014, "query:production-stability-1014-1046-stats", kProdFields, sizeof(kProdFields) / sizeof(kProdFields[0]), "test_production_stability_1014_1046"},
    {1123, "query:production-sweep-1123-1140-stats", kProdFields_d, sizeof(kProdFields_d) / sizeof(kProdFields_d[0]), "test_production_sweep_1123_1140"},
    {1144, "query:production-sweep-1144-1148-stats", kProdFields_e, sizeof(kProdFields_e) / sizeof(kProdFields_e[0]), "test_production_sweep_1144_1148"},
    {1158, "query:production-sweep-1158-1176-stats", kProdFields_f, sizeof(kProdFields_f) / sizeof(kProdFields_f[0]), "test_production_sweep_1158_1176"},
    {1177, "query:production-sweep-1177-1201-stats", kProdFields_g, sizeof(kProdFields_g) / sizeof(kProdFields_g[0]), "test_production_sweep_1177_1201"},
    {1202, "query:production-sweep-1202-1228-stats", kProdFields_h, sizeof(kProdFields_h) / sizeof(kProdFields_h[0]), "test_production_sweep_1202_1228"},
    {1229, "query:production-sweep-1229-1240-stats", kProdFields_i, sizeof(kProdFields_i) / sizeof(kProdFields_i[0]), "test_production_sweep_1229_1240"},
    {1241, "query:production-sweep-1241-1245-stats", kProdFields_j, sizeof(kProdFields_j) / sizeof(kProdFields_j[0]), "test_production_sweep_1241_1245"},
    {1246, "query:production-sweep-1246-1250-stats", kProdFields_k, sizeof(kProdFields_k) / sizeof(kProdFields_k[0]), "test_production_sweep_1246_1250"},
    {1251, "query:production-sweep-1251-1255-stats", kProdFields_l, sizeof(kProdFields_l) / sizeof(kProdFields_l[0]), "test_production_sweep_1251_1255"},
    {1256, "query:production-sweep-1256-1260-stats", kProdFields_m, sizeof(kProdFields_m) / sizeof(kProdFields_m[0]), "test_production_sweep_1256_1260"},
    {1625, "query:production-sweep-1261-1265-stats", kProdFields_y, sizeof(kProdFields_y) / sizeof(kProdFields_y[0]), "test_production_sweep_1261_1265"},
    {1266, "query:production-sweep-1266-1270-stats", kProdFields_n, sizeof(kProdFields_n) / sizeof(kProdFields_n[0]), "test_production_sweep_1266_1270"},
    {1271, "query:production-sweep-1271-1275-stats", kProdFields_o, sizeof(kProdFields_o) / sizeof(kProdFields_o[0]), "test_production_sweep_1271_1275"},
    {1276, "query:production-sweep-1276-1280-stats", kProdFields_p, sizeof(kProdFields_p) / sizeof(kProdFields_p[0]), "test_production_sweep_1276_1280"},
    {1281, "query:production-sweep-1281-1285-stats", kProdFields_q, sizeof(kProdFields_q) / sizeof(kProdFields_q[0]), "test_production_sweep_1281_1285"},
    {1286, "query:production-sweep-1286-1290-stats", kProdFields_r, sizeof(kProdFields_r) / sizeof(kProdFields_r[0]), "test_production_sweep_1286_1290"},
    {1291, "query:production-sweep-1291-1295-stats", kProdFields_s, sizeof(kProdFields_s) / sizeof(kProdFields_s[0]), "test_production_sweep_1291_1295"},
    {1296, "query:production-sweep-1296-1300-stats", kProdFields_t, sizeof(kProdFields_t) / sizeof(kProdFields_t[0]), "test_production_sweep_1296_1300"},
    {1301, "query:production-sweep-1301-1305-stats", kProdFields_u, sizeof(kProdFields_u) / sizeof(kProdFields_u[0]), "test_production_sweep_1301_1305"},
    {1306, "query:production-sweep-1306-1310-stats", kProdFields_v, sizeof(kProdFields_v) / sizeof(kProdFields_v[0]), "test_production_sweep_1306_1310"},
    {1311, "query:production-sweep-1311-1315-stats", kProdFields_w, sizeof(kProdFields_w) / sizeof(kProdFields_w[0]), "test_production_sweep_1311_1315"},
    {1321, "query:production-sweep-1321-1324-stats", kProdFields_x, sizeof(kProdFields_x) / sizeof(kProdFields_x[0]), "test_production_sweep_1321_1324"},
};
inline constexpr std::size_t kProdCasesCount = sizeof(kProdCases) / sizeof(kProdCases[0]);
// clang-format on

} // namespace aura::test::prod
