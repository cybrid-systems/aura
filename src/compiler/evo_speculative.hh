#include "core/scale_constants.hh"
// evo_speculative.hh - Issue #6108 (I10): Agent/EDSL evolution canonical AST
// diff fingerprinting, content-addressed semantic memoization (#5621),
// speculative parallel precompilation via offload:* (#6028 cancellation),
// short-lived candidate routing via #6106 TierBanditRouter, and 100% ROLLBACK
// reclamation (#6034 + RequestArena).
#ifndef AURA_COMPILER_EVO_SPECULATIVE_HH
#define AURA_COMPILER_EVO_SPECULATIVE_HH

#include "offload/offload_pool.h"

#include <atomic>
#include <condition_variable>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace aura::compiler::rebind_rt {
class DualVersionTable;
}

namespace aura::compiler::evo_spec {

// Runtime switch: enabled by default (#5965 default = high performance).
// Set AURA_EVO_SPECULATIVE=0 to fall back for A/B comparison.
[[nodiscard]] bool speculative_enabled() noexcept;

struct DefinitionUnit {
    std::string name;
    std::string raw_source;
    std::string canonical_ast;
    std::uint64_t interface_hash = 0;
    std::uint64_t body_fingerprint = 0;
    std::uint32_t estimated_ir_ops = 0;
    std::uint32_t loop_depth = 0;
    bool is_pure = true;
};

// Canonicalizes an Aura S-expression by stripping comments, normalizing
// whitespace, and alpha-renaming local parameter/let bindings to $0, $1, ...
// so semantically equivalent variants produce identical canonical AST strings.
[[nodiscard]] std::string canonicalize_sexpr(std::string_view source);

// Computes a deterministic 64-bit fingerprint over canonicalized AST.
[[nodiscard]] std::uint64_t canonical_ast_fingerprint(std::string_view source);

// Extracts top-level definition units with per-definition canonical AST and
// interface/body fingerprints.
[[nodiscard]] std::vector<DefinitionUnit> extract_definition_units(std::string_view source);

struct CompiledDefArtifact {
    DefinitionUnit unit;
    std::uint64_t ir_digest = 0;
    std::uint64_t type_proof_hash = 0;
    std::uint64_t eval_digest = 0;
    std::uint64_t alloc_bytes = 0;
    bool from_parent_reuse = false;
    bool from_memo_cache = false;
    bool routed_to_llvm = false;
};

struct WorldlineSnapshot {
    std::uint64_t worldline_id = 0;
    std::uint64_t config_bits = 0;
    std::uint64_t revision_tag = 0;
    std::unordered_map<std::string, CompiledDefArtifact> definitions;
};

struct WorldlineDiff {
    std::vector<std::string> reused_names;
    std::vector<DefinitionUnit> changed_units;
    std::vector<std::string> removed_names;
};

[[nodiscard]] inline double worldline_diff_reuse_ratio(const WorldlineDiff& diff) noexcept {
    const std::size_t total = diff.reused_names.size() + diff.changed_units.size();
    if (total == 0)
        return 1.0;
    return static_cast<double>(diff.reused_names.size()) / static_cast<double>(total);
}

[[nodiscard]] WorldlineDiff diff_worldlines(const WorldlineSnapshot& parent,
                                            const std::vector<DefinitionUnit>& candidate_units);

// Deterministic pure lowering + type-proof digest for a single DefinitionUnit.
// Used as both the full-compilation reference and the incremental worker body
// to guarantee 0 deviation between differential reuse and full recompilation.
struct LowerContext {
    std::uint64_t dep_interface_hash = 0;
    std::uint64_t config_bits = 0;
};

[[nodiscard]] CompiledDefArtifact lower_definition_unit(const DefinitionUnit& unit,
                                                        const LowerContext& ctx);

// Content-addressed semantic memoization key (#5621).
struct MemoKey {
    std::uint64_t canonical_ast_fp = 0;
    std::uint64_t dep_interface_hash = 0;
    std::uint64_t config_bits = 0;
};

[[nodiscard]] inline bool operator==(const MemoKey& lhs, const MemoKey& rhs) noexcept {
    return lhs.canonical_ast_fp == rhs.canonical_ast_fp &&
           lhs.dep_interface_hash == rhs.dep_interface_hash && lhs.config_bits == rhs.config_bits;
}

struct MemoKeyHash {
    [[nodiscard]] std::size_t operator()(const MemoKey& key) const noexcept {
        std::uint64_t acc = key.canonical_ast_fp;
        acc ^= key.dep_interface_hash + 0x9e3779b97f4a7c15ull + (acc << 6u) + (acc >> 2u);
        acc ^= key.config_bits + 0x9e3779b97f4a7c15ull + (acc << 6u) + (acc >> 2u);
        return static_cast<std::size_t>(acc);
    }
};

struct MemoValue {
    std::uint64_t ir_digest = 0;
    std::uint64_t type_proof_hash = 0;
    std::uint64_t eval_digest = 0;
    std::uint32_t ir_ops = 0;
    std::uint32_t loop_depth = 0;
    bool pure_verified = false;
};

inline constexpr std::size_t kBuiltinPresetCount = 29;

class SemanticMemoCache {
public:
    explicit SemanticMemoCache(std::size_t max_entries = ::aura::scale::kFourK);

    [[nodiscard]] std::optional<MemoValue> lookup(const MemoKey& key) noexcept;
    void store(const MemoKey& key, const MemoValue& value);
    std::size_t seed_builtin_presets(std::uint64_t config_bits);
    void clear() noexcept;

    [[nodiscard]] std::size_t size() const noexcept;
    [[nodiscard]] std::uint64_t hits() const noexcept;
    [[nodiscard]] std::uint64_t misses() const noexcept;

private:
    mutable std::mutex mu_;
    std::size_t max_entries_ = ::aura::scale::kFourK;
    std::unordered_map<MemoKey, MemoValue, MemoKeyHash> entries_;
    std::atomic<std::uint64_t> hits_{0};
    std::atomic<std::uint64_t> misses_{0};
};

enum class CandidateState : std::uint8_t {
    Pending = 0,
    Compiling = 1,
    Ready = 2,
    Committed = 3,
    RolledBack = 4,
    Cancelled = 5,
    Failed = 6,
};

struct CandidateSpec {
    std::uint64_t candidate_id = 0;
    std::string source;
    std::uint64_t config_bits = 0;
    bool short_lived_trial = true;
    std::uint32_t expected_trial_calls = 1;
    std::function<CompiledDefArtifact(const DefinitionUnit&, std::stop_token)> custom_lower_fn;
};

struct CandidateResult {
    std::uint64_t candidate_id = 0;
    CandidateState state = CandidateState::Pending;
    std::unordered_map<std::string, CompiledDefArtifact> artifacts;
    std::size_t defs_reused = 0;
    std::size_t defs_memo_hits = 0;
    std::size_t defs_recompiled = 0;
    std::uint64_t temp_alloc_bytes = 0;
    std::uint64_t compile_us = 0;
    bool published = false;
    bool routed_baseline_only = true;
};

struct CandidateHandle {
    std::uint64_t candidate_id = 0;
    std::shared_ptr<aura::offload::Ticket> ticket;
    std::atomic<CandidateState> state{CandidateState::Pending};
    mutable std::mutex result_mu;
    CandidateResult result;
    // Candidate-owned temporary IR/code staging buffer, reclaimed 100% on rollback.
    std::vector<std::uint8_t> scratch_ir_buffer;
};

struct SpeculativeStats {
    std::uint64_t candidates_submitted = 0;
    std::uint64_t candidates_ready = 0;
    std::uint64_t candidates_committed = 0;
    std::uint64_t candidates_rolled_back = 0;
    std::uint64_t candidates_cancelled = 0;
    std::uint64_t defs_total = 0;
    std::uint64_t defs_reused_from_parent = 0;
    std::uint64_t defs_memo_hits = 0;
    std::uint64_t defs_recompiled = 0;
    std::uint64_t short_lived_kept_baseline = 0;
    std::uint64_t hot_promoted_llvm = 0;
    std::uint64_t rollback_bytes_allocated = 0;
    std::uint64_t rollback_bytes_reclaimed = 0;
    std::uint64_t live_candidate_bytes = 0;
};

struct EngineConfig {
    std::size_t worker_threads = 0; // 0 => OffloadPool default
    std::size_t queue_cap = ::aura::scale::kTwoHundredFiftySix;
    std::size_t memo_capacity = ::aura::scale::kFourK;
};

class SpeculativeEngine {
public:
    explicit SpeculativeEngine(EngineConfig cfg = {});
    ~SpeculativeEngine();

    SpeculativeEngine(const SpeculativeEngine&) = delete;
    SpeculativeEngine& operator=(const SpeculativeEngine&) = delete;

    // Full non-incremental compilation of a worldline (reference baseline).
    [[nodiscard]] WorldlineSnapshot compile_full_worldline(std::uint64_t worldline_id,
                                                           std::string_view source,
                                                           std::uint64_t config_bits);

    // Speculatively compiles a candidate against parent worldline on offload:*.
    [[nodiscard]] std::shared_ptr<CandidateHandle> submit_candidate(const WorldlineSnapshot& parent,
                                                                    CandidateSpec spec);

    bool wait_candidate(const std::shared_ptr<CandidateHandle>& handle,
                        std::chrono::milliseconds timeout = std::chrono::milliseconds{
                            ::aura::scale::kFiveThousand});

    void cancel_candidate(const std::shared_ptr<CandidateHandle>& handle);

    bool commit_candidate(const std::shared_ptr<CandidateHandle>& handle,
                          WorldlineSnapshot& target_worldline,
                          rebind_rt::DualVersionTable* dual_table = nullptr);

    void rollback_candidate(const std::shared_ptr<CandidateHandle>& handle,
                            rebind_rt::DualVersionTable* dual_table = nullptr);

    [[nodiscard]] SemanticMemoCache& memo_cache() noexcept { return memo_; }
    [[nodiscard]] SpeculativeStats stats() const noexcept;
    void reset_stats() noexcept;

    static SpeculativeEngine& global();

private:
    class EngineCompletionSink final : public aura::offload::CompletionSink {
    public:
        explicit EngineCompletionSink(SpeculativeEngine* owner) noexcept
            : owner_(owner) {}
        void on_complete(std::shared_ptr<aura::offload::Ticket>) noexcept override;

    private:
        SpeculativeEngine* owner_;
    };

    struct CachedParent {
        std::uint64_t revision_tag = 0;
        std::uint64_t worldline_id = 0;
        std::uint64_t config_bits = 0;
        WorldlineSnapshot snapshot;
        std::unordered_map<std::string_view, const CompiledDefArtifact*> raw_source_index;
    };

    [[nodiscard]] std::shared_ptr<const CachedParent>
    resolve_parent_cache(const WorldlineSnapshot& parent);

    EngineCompletionSink sink_;
    // Blocking completion wait for wait_candidate(): the sink wakes waiters
    // instead of a yield spin that steals cores from the offload workers.
    std::mutex done_mu_;
    std::condition_variable done_cv_;
    std::mutex parent_cache_mu_;
    std::shared_ptr<const CachedParent> cached_parent_;
    aura::offload::OffloadPool pool_;
    SemanticMemoCache memo_;

    std::atomic<std::uint64_t> candidates_submitted_{0};
    std::atomic<std::uint64_t> candidates_ready_{0};
    std::atomic<std::uint64_t> candidates_committed_{0};
    std::atomic<std::uint64_t> candidates_rolled_back_{0};
    std::atomic<std::uint64_t> candidates_cancelled_{0};
    std::atomic<std::uint64_t> defs_total_{0};
    std::atomic<std::uint64_t> defs_reused_from_parent_{0};
    std::atomic<std::uint64_t> defs_memo_hits_{0};
    std::atomic<std::uint64_t> defs_recompiled_{0};
    std::atomic<std::uint64_t> short_lived_kept_baseline_{0};
    std::atomic<std::uint64_t> hot_promoted_llvm_{0};
    std::atomic<std::uint64_t> rollback_bytes_allocated_{0};
    std::atomic<std::uint64_t> rollback_bytes_reclaimed_{0};
    std::atomic<std::uint64_t> live_candidate_bytes_{0};
};

} // namespace aura::compiler::evo_spec

#endif // AURA_COMPILER_EVO_SPECULATIVE_HH
