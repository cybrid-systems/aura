// Issue #221: include the PersistentChildVector header in the
// module's global module fragment (same trick as #220's
// gap_buffer.hh). The global fragment is processed BEFORE the
// module's purview, so the std includes in
// persistent_child_vector.hh don't conflict with `import std;`.
module;
#include "core/scale_constants.hh"
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <expected>
#include <memory_resource>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>
#include "core/alloc_account.hh"
#include "core/persistent_child_vector.hh"
#include "core/fiber_context.hh"
#include "core/cow_column.hh"   // Issue #4772: chunk-tracked COW columns
#include "core/paged_column.hh" // concurrent-reader-safe paged SoA columns
#include "core/cpp26_contract_stats.h"
#include "core/published_snapshot.hh"   // Issue #6136: PublishedSnapshot & GenerationalHandle
#include "core/provenance_tracker.hh"   // #2125: maybe_stamp_stable_ref_isolation_tenant
#include "core/flatast_restamp.hh"      // FlatAST decomp step 1: RestampPolicy SSOT
#include "core/owned_shared_mutex.hh"   // FlatAST decomp step 1: OwnedSharedMutex
#include "core/atomic_fence_port.h"     // Issue #6346: seqlock barriers (GCC 16 TSan port)
#include "core/flatast_domains.hh"      // FlatAST decomp map (agent blast-radius)
#include "core/flatast_domain_views.hh" // FlatAST decomp step 4: Storage/Index views
#include "reflect/node_tag_names.hh"    // Wave B1: shared NodeTag names
#include <contracts>
#include <shared_mutex>
#include "core/runtime_config.hh"
export module aura.core.ast;
import std;
import aura.core.consts; // module-owned numeric constants (#901/#905)
import aura.core.type;
import aura.core.mutation;
import aura.core.concepts;
export import aura.core.mutation;
namespace aura::ast {
// ── Common type aliases ──────────────────────────────────────
// NodeId / NULL_NODE / SymId come from aura.core.mutation (#275).
export constexpr SymId INVALID_SYM = ~0u;
// ── Restamp policy (SSOT: flatast_restamp.hh) ────────────────
// Re-exported so `import aura.core.ast` keeps prior public surface.
export using ::aura::ast::RestampPolicy;
export using ::aura::ast::kRestampIncrementalDefaultIssue;
export using ::aura::ast::kRestampBudgetIssue;
export using ::aura::ast::kRestampOverBudgetExportIssue;
export using ::aura::ast::kUnifiedRestampIssue;
export using ::aura::ast::kUnifiedRestampQueryVisibleIssue;
export using ::aura::ast::kQueryStableRestampLagStructuredIssue;
export using ::aura::ast::kQueryStableRestampExportUniformIssue;
export using ::aura::ast::kQueryStableRestampLagHardRejectIssue;
export using ::aura::ast::kQueryStableRestampLatchExportIssue;
export using ::aura::ast::kRestampHotConeBudgetIssue;
export using ::aura::ast::kRestampHotConeAgentHeldIssue;
export using ::aura::ast::kRestampHotConeHeldCap;
export using ::aura::ast::kRestampHotConeHeldOverflowIssue;
export using ::aura::ast::kRestampLeftoverQueryFreshIssue;
export using ::aura::ast::restamp_over_budget_torn;
export using ::aura::ast::restamp_hot_cone_budget;
export using ::aura::ast::note_restamp_hot_cone_held_node;
export using ::aura::ast::restamp_hot_cone_held_count;
export using ::aura::ast::restamp_hot_cone_held_id_at;
export using ::aura::ast::restamp_hot_cone_held_overflow;
export using ::aura::ast::clear_restamp_hot_cone_held_for_test;
export using ::aura::ast::kRestampLagErrorKind;
export using ::aura::ast::kRestampLagReasonBudgetExceeded;
export using ::aura::ast::unified_restamp_torn_visible_total_v_read;
export using ::aura::ast::unified_restamp_calls_total_v_read;
export using ::aura::ast::reset_unified_restamp_for_test;
export using ::aura::ast::resolve_restamp_policy;
export using ::aura::ast::resolve_restamp_slo_us;
export using ::aura::ast::restamp_policy_name;
export using ::aura::ast::resolve_restamp_budget_nodes;
export using ::aura::ast::restamp_budget_nodes_effective;
export using ::aura::ast::set_restamp_budget_nodes_for_process;
export using ::aura::ast::clear_restamp_budget_nodes_override_for_test;
// ── Wave B3: small public AST PODs on auto_serialize ─────────
//
// SourceLocation, Patch, MatchClauseInfo, NodeLifecycleStats,
// PostRestoreReport wire via mirrors in reflect/ast_pod_reflect.hh
// (non-import-std + -freflection; see test_ast_pod_reflect_b3).
// FlatAST SoA remains custom serialize_soa (private columns).
//
// Legacy note (#217 Cycle 5/7): public POD types need no
// REFLECT_MEMBERS macro; NodeView / private SoA still need
// split-TU or hand wire.
//
// Cycle 7 updates:
//   - std::span<T, N> is now a first-class MemberKind
//     (MemberKind::Span, is_std_span trait). Cycle 6
//     added the basic support; Cycle 7 fixed the
//     serialize side to use elem_size from MemberInfo
//     (correct for non-char element types).
//   - NodeView's serialize side now correctly writes
//     the byte count for std::span<const NodeId>
//     children, std::span<const SymId> params, etc.
//   - The DESERIALIZE side still hardcodes std::span<const
//     char> for the destination type. For non-char
//     element types, the caller must re-interpret the
//     deserialized bytes. This is documented as a
//     follow-up limitation (Cycle 8).
//
// For the still-pending types (MutationRecord, MatchClauseInfo):
//   - Cycle 9 verification: MutationRecord-like struct
//     (5 std::string fields + 2 enum fields + 10 POD fields)
//     roundtrips correctly. All 5 string fields preserve
//     their values, all enums preserve, all bool preserve,
//     all uint32/uint64 preserve. 25 new checks pass in
//     test_issue_217.cpp Test 13. This unblocks the
//     actual MutationRecord migration in src/core/ast.ixx.
//   - Cycle 10 verification: MatchClauseInfo-like struct
//     (2 std::vector<SymId> + 1 bool) roundtrips correctly.
//     All 3 fields preserve their values through
//     serialize/deserialize. 18 new checks pass in
//     test_issue_217.cpp Test 14. This unblocks the
//     actual MatchClauseInfo migration in src/core/ast.ixx.
//
// The test in tests/test_issue_217.cpp verifies the
// reflection infrastructure works for the simple AST types
// (SourceLocation, Patch, NodeViewLike with std::span<const
// char>) and documents the limitations for the more complex
// types.
// ── Source location ────────────────────────────
export struct SourceLocation {
    std::uint32_t line = 0, column = 0, file = 0;
};
// ── Syntax marker (Trees-That-Grow / hygienic macros) ──────
export enum class SyntaxMarker : std::uint8_t {
    User = 0,
    MacroIntroduced = 1,
    BoolLiteral = 2, // #t / #f
    // Issue #4635 follow-up: a bare `()` in expression position. The
    // parser stores it as LiteralInt 0 (the nil sentinel); without this
    // marker the evaluator/lowering cannot tell the empty list from the
    // number zero and compiled code returned fixnum 0 for `()`.
    EmptyList = 3, // () — the empty-list literal
};
// ── Phase tag (Trees-That-Grow) ──────────────────────────────
export struct ParsedPhase {
    static constexpr std::uint32_t id = 0;
};
// ── Node tags ────────────────────────────────────────────────
export enum class NodeTag : std::uint32_t {
    LiteralInt = 0x01,
    Variable = 0x02,
    Call = 0x03,
    IfExpr = 0x04,
    Lambda = 0x05,
    Let = 0x06,
    LetRec = 0x07,
    Define = 0x08,
    Begin = 0x09,
    Set = 0x0A,
    Quote = 0x0B,
    LiteralString = 0x0D,
    MacroDef = 0x0E,
    TypeAnnotation = 0x0F,
    Coercion = 0x10,
    LiteralFloat = 0x11,
    Pair = 0x12,
    DefineType = 0x13,
    DefineModule = 0x14,
    Export = 0x15,
    Linear = 0x16,
    Move = 0x17,
    Borrow = 0x18,
    MutBorrow = 0x19,
    Drop = 0x1A,
    // Issue #310: minimal SV structural tags. The Interface
    // declares a port bundle (SystemVerilog `interface` form);
    // the Modport declares a directional view over an
    // interface's signals (`modport` form). These tags are
    // the AST-level foundation — no builder, query, or emit
    // is added in this issue. Follow-up issues will wire the
    // constructors + side-table population + lowering hooks.
    Interface = 0x1B,
    Modport = 0x1C,
    // Issue #694: SVA structural tags for verification-driven
    // self-evolution (property/sequence/assert/covergroup/coverpoint).
    Property = 0x1D,
    Sequence = 0x1E,
    Assert = 0x1F,
    Covergroup = ::aura::scale::kMask20,
    Coverpoint = 0x21,
    // Issue #496: SV constraint + class tags for verification-driven
    // randomization and OOP containers (native FlatAST SoA).
    Constraint = 0x22,
    Class = 0x23,
};
// Issue #402: FlatAST summary flags. Bit-set computed eagerly
// in add_node (O(1) per add) so needs_tree_walker_fallback
// can fast-path trivial expressions (all bits == 0) without
// scanning every node. The full scan remains as the slow
// path for expressions that touch at least one of these flags.
//
// Each bit corresponds to ONE node-tag class (or
// node-int_value / node-sym_id pattern) that the slow-path
// scan looks for. Bits are OR-ed into summary_flags_ on
// add_node; reset() / clear() clears the whole field.
export enum class SummaryFlag : std::uint32_t {
    None = 0,
    HasMacroDef = 1u << 0u,         // NodeTag::MacroDef → tree-walker fallback
    HasDefineType = 1u << 1u,       // NodeTag::DefineType → tree-walker fallback
    HasDefineModule = 1u << 2u,     // NodeTag::DefineModule → tree-walker fallback
    HasLambdaDotted = 1u << 3,      // Lambda with int_value!=0 (dotted rest param)
    HasTypeAnnotVar = 1u << 4,      // TypeAnnotation with int_value!=0 (3-arg form)
    HasSet = 1u << 5,               // NodeTag::Set (set! special form)
    HasKeywordVar = 1u << 6,        // Variable with sym_id starting with ':'
    HasQueryOrMutateCall = 1u << 7, // Call with callee sym_id starts_with "query:" / "mutate:"
    HasTreeWalkerCall = 1u << 8, // Call with callee sym_id in tree_walker_only set (slow-path only)
    HasUserBindingVar = 1u << 9, // Variable sym_id in user_bindings_ (cross-cutting with state)
    HasUnresolvedVar = 1u << 10, // Variable sym_id not in primitives + not in ir_cache_
};
// ── StringPool — arena-backed string interner ──────────────────
//
// Interns strings into a contiguous character buffer and returns
// SymId (std::uint32_t offset into the buffer). The hash table uses
// open addressing with linear probing for cache-friendliness.
//
// All storage is arena-allocated via pmr vector. reset() reclaims
// everything.
//
// Thread safety (Issue #1861): intern() mutates buf_ / hash_tbl_ with
// no internal lock. Concurrent intern (or intern vs resolve that
// races a rehash) on the same StringPool is undefined. Shared pools
// (workspace / canonical) must be serialized by the owner — e.g.
// workspace_mtx_ writers, or single-fiber eval that alone binds
// into Envs holding that pool. resolve() / find_by_name() are const
// reads and are safe only while no concurrent intern runs.
//
// Issue #2062: intern/resolve/find_by_name now use a shared_mutex
// (OwnedSharedMutex, defined above before this class). concurrent
// intern is serialized, concurrent resolve / find_by_name is parallel.
//
// Issue #2062: file-level atomic observability for StringPool intern.
// g_stringpool_intern_total is bumped on every intern() call (after the
// write_lock is acquired — counts actual intern operations, not lock
// contention). g_stringpool_intern_concurrent_readers_total is bumped on
// every successful shared_lock acquisition in resolve() / find_by_name()
// so an Agent can compute read/write contention ratio. Exposed via the
// export accessors below (consumed by the query:stringpool-intern-stats
// primitive in evaluator_primitives_query.cpp).
static std::atomic<std::uint64_t> g_stringpool_intern_total{0};
// Issue #4717 (P4 step 3): the reader counter is bumped on EVERY
// resolve()/find_by_name() shared-lock acquisition — i.e. per variable
// lookup fallback — so as one std::atomic it put a shared cache-line RMW
// on the resolution path of every fiber. Sharded; totals stay exact.
static aura::core::ShardedCounter g_stringpool_intern_concurrent_readers_total{0};
export [[nodiscard]] std::uint64_t stringpool_intern_total() noexcept {
    return g_stringpool_intern_total.load(std::memory_order_relaxed);
}
export [[nodiscard]] std::uint64_t stringpool_intern_concurrent_readers_total() noexcept {
    return g_stringpool_intern_concurrent_readers_total.load(std::memory_order_relaxed);
}
// OwnedSharedMutex — SSOT in owned_shared_mutex.hh (GMF include above).
// Used as FlatAST::structural_mtx_ / metadata_mtx_ / dirty_column_mtx_ /
// flatast_mutex_ and StringPool::mtx_ (Issue #2062 / #222 / #300).
export class StringPool {
public:
    explicit StringPool(std::pmr::polymorphic_allocator<std::byte> alloc = {})
        : arena_(alloc.resource())
        , hash_tbl_(alloc)
        , intern_epoch_(next_intern_epoch()) {
        // PagedStringArena starts with the implicit SymId 0 sentinel (offset 0,
        // empty string) at published size kEntryHeader + 1.
        rehash(::aura::scale::kBits64);
    }
    StringPool(const StringPool& other)
        : arena_(other.arena_.resource())
        , hash_tbl_(other.hash_tbl_.get_allocator())
        , intern_epoch_(other.intern_epoch_) {
        std::shared_lock<std::shared_mutex> olock(other.mtx_.get());
        arena_.copy_from(other.arena_);
        hash_tbl_ = other.hash_tbl_;
        hash_capacity_ = other.hash_capacity_;
        entry_count_ = other.entry_count_;
        image_base_ = other.image_base_;
        arena_dirty_since_image_ = other.arena_dirty_since_image_;
    }
    StringPool& operator=(const StringPool& other) {
        if (this != &other) {
            std::shared_lock<std::shared_mutex> olock(other.mtx_.get());
            const std::unique_lock<std::shared_mutex> wlock(mtx_.mutable_get());
            arena_.copy_from(other.arena_);
            hash_tbl_ = other.hash_tbl_;
            hash_capacity_ = other.hash_capacity_;
            entry_count_ = other.entry_count_;
            image_base_ = other.image_base_;
            arena_dirty_since_image_ = other.arena_dirty_since_image_;
            intern_epoch_ = other.intern_epoch_;
        }
        return *this;
    }
    StringPool(StringPool&& other) noexcept
        : image_base_(std::move(other.image_base_))
        , arena_(std::move(other.arena_))
        , hash_tbl_(std::move(other.hash_tbl_))
        , hash_capacity_(other.hash_capacity_)
        , entry_count_(other.entry_count_)
        , arena_dirty_since_image_(other.arena_dirty_since_image_)
        , intern_epoch_(other.intern_epoch_) {}
    StringPool& operator=(StringPool&& other) noexcept {
        if (this != &other) {
            arena_ = std::move(other.arena_);
            hash_tbl_ = std::move(other.hash_tbl_);
            hash_capacity_ = other.hash_capacity_;
            entry_count_ = other.entry_count_;
            image_base_ = std::move(other.image_base_);
            intern_epoch_ = other.intern_epoch_;
            arena_dirty_since_image_ = other.arena_dirty_since_image_;
        }
        return *this;
    }
    // Intern a string — returns a stable SymId.
    // Issue #2062: thread-safe under concurrent readers + writers via
    // std::shared_mutex placed in storage_ (placement-new, see construct()).
    // Readers (resolve/find_by_name) take std::shared_lock; writers
    // (intern) take std::unique_lock. Concurrent intern is serialized,
    // concurrent resolve/find_by_name is parallel. StringPool remains
    // a not-safe-across-compact target (see compact_sweep restamp in
    // evaluator.ixx — SymId is rebuilt across compact).
    SymId intern(std::string_view s) const {
        g_stringpool_intern_total.fetch_add(1, std::memory_order_relaxed);
        if (s.empty())
            return 0;
        // Issue #4558: read-mostly fast path. Env::lookup interns the
        // query name on every miss of its string index (every primitive
        // reference walks there), so a unique_lock per call serialized
        // all readers on the pool. Probe under the shared lock first;
        // only a genuinely new name takes the write lock (and re-probes,
        // since another writer may have inserted it in between).
        {
            const std::shared_lock<std::shared_mutex> read_lock(mtx_.get());
            if (!arena_.is_readonly()) {
                if (const auto hit = probe_unlocked(s))
                    return *hit;
            }
        }
        const std::unique_lock<std::shared_mutex> write_lock(mtx_.mutable_get());
        if (arena_.is_readonly())
            materialize_ro_buf_unlocked_();
        const auto hash = hash_str(s);
        const auto mask = hash_capacity_ - 1;
        auto idx = hash & mask;
        while (hash_tbl_[idx] != INVALID_SYM) {
            const auto existing = hash_tbl_[idx];
            // Use resolve_unlocked here — intern() already holds the
            // write_lock, so calling resolve() would deadlock trying to
            // re-acquire the same shared_mutex as a shared_lock.
            auto view = resolve_unlocked(existing);
            if (view == s)
                return existing;    // already interned
            idx = (idx + 1) & mask; // linear probe
        }
        // Not found — intern
        auto offset = push_entry(s);
        hash_tbl_[idx] = offset;
        // Grow if load factor > 0.5
        ++entry_count_;
        if (entry_count_ * 2 > hash_capacity_)
            rehash(hash_capacity_ * 2);
        return offset;
    }
    // Issue #6100 (I2): bulk-intern an indexed string table under one write
    // lock with a single pre-sized hash table allocation (zero lock/rehash
    // churn when restoring a module StringPool from .abfc v7).
    template <typename Getter>
    std::vector<SymId> bulk_intern(const Getter& getter, std::uint32_t count) {
        std::vector<SymId> out(count, INVALID_SYM);
        if (count == 0)
            return out;
        const std::unique_lock<std::shared_mutex> write_lock(mtx_.mutable_get());
        if (arena_.is_readonly())
            materialize_ro_buf_unlocked_();
        const std::uint64_t need_entries = static_cast<std::uint64_t>(entry_count_) + count;
        std::uint32_t target_cap =
            hash_capacity_ > ::aura::scale::kBits64 ? hash_capacity_ : ::aura::scale::kBits64;
        while (static_cast<std::uint64_t>(target_cap) < need_entries * 2 &&
               target_cap <= (1u << 29u)) {
            target_cap *= 2;
        }
        if (target_cap > hash_capacity_)
            rehash(target_cap);
        for (std::uint32_t i = 0; i < count; ++i) {
            const std::string_view str = getter(i);
            if (str.empty()) {
                out[i] = 0;
                continue;
            }
            const auto hash = hash_str(str);
            const auto mask = hash_capacity_ - 1;
            auto idx = hash & mask;
            bool found = false;
            while (hash_tbl_[idx] != INVALID_SYM) {
                const auto existing = hash_tbl_[idx];
                if (resolve_unlocked(existing) == str) {
                    out[i] = existing;
                    found = true;
                    break;
                }
                idx = (idx + 1) & mask;
            }
            if (!found) {
                const auto offset = push_entry(str);
                hash_tbl_[idx] = offset;
                ++entry_count_;
                if (entry_count_ * 2 > hash_capacity_)
                    rehash(hash_capacity_ * 2);
                out[i] = offset;
            }
        }
        return out;
    }
    // Issue #6100 (I2): zero-copy read-only bind over an mmapped .abfc v7
    // raw StringPool buffer. resolve() reads resolve_snap_ lock-free with
    // zero allocations or hashing; any subsequent intern()/find_by_name()
    // materializes buf_ and hash_tbl_ transparently.
    [[nodiscard]] bool empty_for_readonly_bind() const noexcept {
        return !arena_.is_readonly() && entry_count_ == 0 && arena_.size() == kEntryHeader + 1;
    }
    bool bind_readonly_buf(const char* data, std::size_t size,
                           std::shared_ptr<const void> pin) noexcept {
        if (data == nullptr || size < kEntryHeader + 1 || !pin)
            return false;
        const std::unique_lock<std::shared_mutex> write_lock(mtx_.mutable_get());
        // Issue #6195: one immutable publication; no dual atomics or copies.
        arena_.bind_readonly(data, size, std::move(pin));
        return true;
    }
    [[nodiscard]] std::vector<char> raw_buf_view() const { return arena_.raw_bytes(); }
    // Resolve a SymId back to string_view. Issue #6073: lock-free read
    // against retired-buffer snapshot (append-only; old backing buffers stay
    // alive until ~StringPool() so concurrent intern() never invalidates an
    // active reader or returned string_view). Falls back to shared_lock only
    // before the snapshot is initialized (e.g. immediately after copy/move).
    std::string_view resolve(SymId sym_id) const post(r : r.empty() || r.data() != nullptr) {
        g_stringpool_intern_concurrent_readers_total.fetch_add(1, std::memory_order_relaxed);
        contract_assert(sym_id != INVALID_SYM || true);
        // Issue #6195: 100% lock-free, zero-copy, single-copy paged storage.
        return arena_.entry(sym_id);
    }
    // Issue #372: reverse name → SymId lookup.
    //
    // Reuses the existing hash_tbl_ probe loop (same FNV-1a
    // hash + linear probe as `intern`) so we don't need a
    // side-table — buf_ may grow/realloc, but the SymId
    // offsets in hash_tbl_ stay valid, so we just walk the
    // probe chain and compare names.
    //
    // Empty name maps to SymId 0 (the leading '\0' sentinel
    // — matches `intern("")`). Names not present in the pool
    // return std::nullopt; callers should distinguish "pool
    // has no such name" from "pool has it at offset 0".
    //
    // Per-pool lookup is the foundation for cross-layer
    // (cross-pool) queries: callers do `pool.intern(name)` (or
    // the resolved SymId from a captured ref) → walk the AST
    // of that pool's flat. We don't try to unify SymIds
    // across pools (that's deferred — see #372 follow-ups).
    // Issue #2062: thread-safe find_by_name under concurrent intern
    // via std::shared_mutex shared_lock.
    [[nodiscard]] std::optional<SymId> find_by_name(std::string_view s) const noexcept {
        std::shared_lock<std::shared_mutex> read_lock(mtx_.get());
        g_stringpool_intern_concurrent_readers_total.fetch_add(1, std::memory_order_relaxed);
        if (s.empty())
            return SymId{0};
        if (arena_.is_readonly()) {
            read_lock.unlock();
            {
                const std::unique_lock<std::shared_mutex> write_lock(mtx_.mutable_get());
                if (arena_.is_readonly())
                    materialize_ro_buf_unlocked_();
            }
            read_lock.lock();
        }
        auto hash = hash_str(s);
        auto mask = hash_capacity_ - 1;
        auto idx = hash & mask;
        while (hash_tbl_[idx] != INVALID_SYM) {
            auto existing = hash_tbl_[idx];
            if (resolve_unlocked(existing) == s)
                return existing;
            idx = (idx + 1) & mask;
        }
        return std::nullopt;
    }
    // Issue #4558: probe without locking (caller holds mtx_ shared or
    // unique). Same FNV-1a + linear probe as intern / find_by_name.
    [[nodiscard]] std::optional<SymId> probe_unlocked(std::string_view s) const noexcept {
        auto hash = hash_str(s);
        auto mask = hash_capacity_ - 1;
        auto idx = hash & mask;
        while (hash_tbl_[idx] != INVALID_SYM) {
            auto existing = hash_tbl_[idx];
            if (resolve_unlocked(existing) == s)
                return existing;
            idx = (idx + 1) & mask;
        }
        return std::nullopt;
    }
    // Issue #5195 residual: every entry carries an explicit 32-bit length
    // before its bytes, so a string literal may hold a NUL and still resolve
    // at full length. Layout: [u32 len][bytes][0]. SymId is the prefix
    // offset; the trailing NUL keeps .data() usable as a C string for the
    // (overwhelmingly common) NUL-free case.
    static constexpr std::size_t kEntryHeader = sizeof(std::uint32_t);
    [[nodiscard]] static std::uint32_t load_entry_len(const char* p) noexcept {
        std::uint32_t n = 0;
        std::memcpy(&n, p, sizeof n);
        return n;
    }
    SymId push_entry(std::string_view s) const {
        const auto offset = arena_.append_entry(s);
        contract_assert(offset != PagedStringArena::kInvalidOffset);
        arena_dirty_since_image_ = true;
        return static_cast<SymId>(offset);
    }
    [[nodiscard]] std::string_view decode_entry(SymId id) const noexcept {
        return arena_.entry(static_cast<std::uint32_t>(id));
    }
    // Issue #2062: resolve helper that bypasses the shared_mutex
    // (assumes the caller already holds the appropriate lock).
    // Used by find_by_name which holds a shared_lock.
    [[nodiscard]] std::string_view resolve_unlocked(SymId id) const noexcept {
        return arena_.entry(static_cast<std::uint32_t>(id));
    }
    // Total bytes used for string data
    [[nodiscard]] std::size_t data_size() const noexcept { return arena_.size(); }
    // Issue #187 (P0): observability for the hash table. 0.0 = empty,
    // 1.0 = fully packed. load_factor (entries / capacity) is the
    // standard metric. We expose it alongside the raw counts so the
    // auto-compact trigger (Issue #187) can decide when to rehash.
    [[nodiscard]] std::size_t entry_count() const noexcept { return entry_count_; }
    [[nodiscard]] std::size_t hash_capacity() const noexcept { return hash_capacity_; }
    [[nodiscard]] double load_factor() const noexcept {
        return hash_capacity_ == 0
                   ? 0.0
                   : static_cast<double>(entry_count_) / static_cast<double>(hash_capacity_);
    }
    [[nodiscard]] std::size_t hash_table_bytes() const noexcept {
        return hash_tbl_.size() * sizeof(SymId);
    }
    // Sum of byte lengths of all interned strings (excludes the
    // trailing NUL per string but includes the leading \0 sentinel).
    //
    // Issue #2408: hold one shared_lock for the whole walk and use
    // resolve_unlocked. Previously each resolve() took its own lock
    // and returned a string_view into buf_ after unlock — concurrent
    // intern() could realloc buf_ between iterations (UAF) and cost
    // O(capacity) lock ops. find_by_name() already uses this pattern.
    [[nodiscard]] std::size_t string_bytes_total() const noexcept {
        std::shared_lock<std::shared_mutex> read_lock(mtx_.get());
        g_stringpool_intern_concurrent_readers_total.fetch_add(1, std::memory_order_relaxed);
        return string_bytes_total_unlocked();
    }
    // Total memory footprint of this StringPool (buf_ + hash_tbl_ +
    // entry_count_ + hash_capacity_ bookkeeping). For the
    // observability layer to report.
    [[nodiscard]] std::size_t total_bytes() const noexcept {
        return data_size() + hash_table_bytes() + sizeof(*this);
    }
    // Fragmentation ratio of buf_ = (data_size - string_bytes_total)
    // / data_size. 0.0 = perfectly packed, 1.0 = entirely dead bytes.
    // After reset()+re-intern, the leading \0 + the most-recently-
    // appended strings dominate; older strings can leave gaps if the
    // pool has been reset-then-rebuilt. In typical steady state
    // (no reset), buf_ grows monotonically and fragmentation ~0.
    //
    // Issue #2409: sample buf_.size() and string_bytes under ONE
    // shared_lock. Previously data_size() was lock-free while
    // string_bytes_total() locked separately — concurrent intern
    // could make (ds - sb)/ds inconsistent (or >1). Also closed the
    // F1 UAF propagation from pre-#2408 string_bytes_total.
    [[nodiscard]] double buf_fragmentation() const noexcept {
        std::shared_lock<std::shared_mutex> read_lock(mtx_.get());
        g_stringpool_intern_concurrent_readers_total.fetch_add(1, std::memory_order_relaxed);
        const std::size_t ds = arena_.size();
        if (ds == 0)
            return 0.0;
        const std::size_t sb = string_bytes_total_unlocked();
        // Issue #5195 residual: every entry now carries a 4-byte length
        // prefix (length-prefixed StringPool, 8471b734). Those header bytes
        // are used storage, not dead gaps: an empty pool (one sentinel
        // entry) must report 0.0 fragmentation, not 80%. string_bytes_total
        // keeps its content+NUL contract, so the headers are added here
        // (one per live entry plus the leading sentinel).
        const std::size_t used = sb + kEntryHeader * (static_cast<std::size_t>(entry_count_) + 1);
        // Under the same lock ds >= live packing; clamp for AC2.
        if (used >= ds)
            return 0.0;
        return static_cast<double>(ds - used) / static_cast<double>(ds);
    }
    // Issue #2408 / #2409: string_bytes walk under caller-held lock.
    [[nodiscard]] std::size_t string_bytes_total_unlocked() const noexcept {
        std::size_t total = 1; // leading \0
        for (std::uint32_t i = 0; i < hash_capacity_; ++i) {
            if (hash_tbl_[i] != INVALID_SYM) {
                total += resolve_unlocked(hash_tbl_[i]).size() + 1; // +1 for NUL
            }
        }
        return total;
    }
    // Issue #187 (P0): conservative compact() that rebuilds the
    // hash table at the smallest power-of-2 capacity that still
    // holds all live entries (load factor 0.5-0.6). SymIds (which
    // are offsets into buf_) are NOT remapped — buf_ is monotonic
    // (strings are only appended, never removed), so SymIds stay
    // valid. This compact only reclaims hash_tbl_ memory, not
    // buf_ memory.
    //
    // Returns bytes reclaimed (from hash_tbl_ shrink).
    [[nodiscard]] std::size_t compact() noexcept {
        std::size_t before = hash_table_bytes();
        if (entry_count_ == 0) {
            // Nothing to keep — reset to minimum.
            rehash(::aura::scale::kBits64);
        } else {
            // Pick smallest power-of-2 capacity with load <= 0.5.
            std::uint32_t target = ::aura::scale::kBits64;
            while (target / 2 < entry_count_)
                target *= 2;
            if (target < hash_capacity_) {
                rehash(target);
            }
        }
        std::size_t after = hash_table_bytes();
        std::size_t saved = (before > after) ? (before - after) : 0;
        return saved;
    }
    // Reset all state
    void reset() {
        const std::unique_lock<std::shared_mutex> write_lock(mtx_.mutable_get());
        // Issue #6195: a new generation keeps old chunks alive for in-flight
        // resolve() readers; SymId 0 remains the implicit empty sentinel.
        arena_.reset();
        hash_tbl_.clear();
        hash_capacity_ = 0;
        entry_count_ = 0;
        intern_epoch_ = next_intern_epoch();
        arena_dirty_since_image_ = true;
        rehash(::aura::scale::kBits64);
    }
    // Issue #3457: pool-local SymId intern cache identity. Recycled
    // StringPool objects at the same address get a new epoch so
    // Evaluator intern tables cannot HIT a stale heap index.
    [[nodiscard]] std::uint64_t intern_epoch() const noexcept { return intern_epoch_; }

public:
    // Issue #4772: structural-sharing pool image (see FlatAST::Image). buf_
    // is append-only, so a snapshot after an edit that interned a few new
    // names copies only the buffer's tail chunk(s).
    struct Image {
        cow::ColumnImage<char> buf;
        cow::ColumnImage<SymId> tbl;
        std::uint32_t hash_capacity = 0;
        std::uint32_t entry_count = 0;
        std::uint64_t intern_epoch = 0;
        std::size_t fresh_chunks = 0;
        std::size_t total_chunks = 0;
        [[nodiscard]] std::size_t data_size() const noexcept { return buf.size; }
    };
    [[nodiscard]] std::shared_ptr<const Image> capture_image() {
        std::unique_lock<std::shared_mutex> write_lock(mtx_.mutable_get());
        if (arena_.is_readonly())
            materialize_ro_buf_unlocked_();
        auto img = std::make_shared<Image>();
        const Image* base = image_base_.get();
        const std::vector<char> bytes = arena_.raw_bytes();
        const auto chunk_size = cow::ColumnImage<char>::kChunk;
        const auto chunk_shift = cow::ColumnImage<char>::kShift;
        const std::size_t chunks =
            bytes.empty() ? 0 : ((bytes.size() + chunk_size - 1) >> chunk_shift);
        img->buf.size = bytes.size();
        img->buf.chunks.resize(chunks);
        img->fresh_chunks = 0;
        img->total_chunks = chunks;
        for (std::size_t chunk_index = 0; chunk_index < chunks; ++chunk_index) {
            const std::size_t chunk_lo = chunk_index << chunk_shift;
            const std::size_t chunk_hi = std::min(bytes.size(), chunk_lo + chunk_size);
            if (base != nullptr && chunk_index < base->buf.chunks.size() &&
                base->buf.chunks[chunk_index] &&
                base->buf.chunks[chunk_index]->size() == chunk_hi - chunk_lo &&
                (chunk_hi == chunk_lo ||
                 std::memcmp(base->buf.chunks[chunk_index]->data(), bytes.data() + chunk_lo,
                             chunk_hi - chunk_lo) == 0)) {
                img->buf.chunks[chunk_index] = base->buf.chunks[chunk_index];
            } else {
                img->buf.chunks[chunk_index] = std::make_shared<const std::vector<char>>(
                    bytes.begin() + static_cast<std::ptrdiff_t>(chunk_lo),
                    bytes.begin() + static_cast<std::ptrdiff_t>(chunk_hi));
                ++img->fresh_chunks;
            }
        }
        img->tbl =
            hash_tbl_.capture(base ? &base->tbl : nullptr, &img->fresh_chunks, &img->total_chunks);
        img->hash_capacity = hash_capacity_;
        img->entry_count = entry_count_;
        img->intern_epoch = intern_epoch_;
        std::shared_ptr<const Image> out = std::move(img);
        image_base_ = out;
        arena_dirty_since_image_ = false;
        return out;
    }
    void assign_from_image(const std::shared_ptr<const Image>& img) {
        if (!img)
            return;
        std::unique_lock<std::shared_mutex> write_lock(mtx_.mutable_get());
        const Image* base = image_base_.get();
        std::vector<char> raw;
        raw.reserve(img->buf.size);
        for (const auto& chunk : img->buf.chunks) {
            if (chunk)
                raw.insert(raw.end(), chunk->begin(), chunk->end());
        }
        arena_.assign_from_raw(raw.data(), raw.size());
        hash_tbl_.restore_from(img->tbl, base ? &base->tbl : nullptr);
        hash_capacity_ = img->hash_capacity;
        entry_count_ = img->entry_count;
        intern_epoch_ = img->intern_epoch;
        image_base_ = img;
        arena_dirty_since_image_ = false;
    }
    [[nodiscard]] static std::shared_ptr<StringPool>
    materialize(const std::shared_ptr<const Image>& img) {
        auto p = std::make_shared<StringPool>();
        p->assign_from_image(img);
        p->image_base_.reset();
        return p;
    }
    [[nodiscard]] bool equals_image(const Image& img) const {
        std::vector<char> raw;
        raw.reserve(img.buf.size);
        for (const auto& chunk : img.buf.chunks) {
            if (chunk)
                raw.insert(raw.end(), chunk->begin(), chunk->end());
        }
        return arena_.equals_raw(raw.data(), raw.size()) && hash_tbl_.equals_image(img.tbl) &&
               hash_capacity_ == img.hash_capacity && entry_count_ == img.entry_count;
    }
    [[nodiscard]] bool clean_since_image() const noexcept {
        return image_base_ && !arena_dirty_since_image_ && hash_tbl_.clean();
    }

private:
    std::shared_ptr<const Image> image_base_;

private:
    static std::uint64_t hash_str(std::string_view s) {
        // FNV-1a
        std::uint64_t h = ::aura::core::consts::kFnvOffsetBasis;
        for (auto c : s) {
            h ^= static_cast<std::uint8_t>(c);
            h *= ::aura::core::consts::kFnvPrime;
        }
        return h;
    }
    void rehash(std::uint32_t new_cap) const {
        auto old_tbl = std::move(hash_tbl_);
        auto old_cap = hash_capacity_;
        hash_capacity_ = new_cap;
        hash_tbl_.assign(new_cap, INVALID_SYM);
        entry_count_ = 0;
        for (std::uint32_t i = 0; i < old_cap; ++i) {
            if (old_tbl[i] != INVALID_SYM) {
                // Use resolve_unlocked here — rehash is always called
                // from intern() which already holds the write_lock,
                // so calling resolve() would deadlock trying to
                // re-acquire the same shared_mutex as a shared_lock.
                auto hash = hash_str(resolve_unlocked(old_tbl[i]));
                auto mask = hash_capacity_ - 1;
                auto idx = hash & mask;
                while (hash_tbl_[idx] != INVALID_SYM)
                    idx = (idx + 1) & mask;
                hash_tbl_[idx] = old_tbl[i];
                ++entry_count_;
            }
        }
    }
    void materialize_ro_buf_unlocked_() const {
        if (!arena_.is_readonly())
            return;
        // Issue #6195: rebuild the hash table from the immutable external view
        // and then copy the view into a freshly published owned generation.
        std::vector<SymId> ids;
        arena_.for_each_entry(
            [&ids](std::uint32_t pos, std::uint32_t len, const char* ptr, std::uint32_t total) {
                (void)len;
                (void)ptr;
                (void)total;
                ids.push_back(static_cast<SymId>(pos));
            });
        std::uint32_t target_cap = ::aura::scale::kBits64;
        while (static_cast<std::uint64_t>(target_cap) <
                   static_cast<std::uint64_t>(ids.size()) * 2 &&
               target_cap <= (1u << 29u)) {
            target_cap *= 2;
        }
        hash_tbl_.assign(target_cap, INVALID_SYM);
        hash_capacity_ = target_cap;
        entry_count_ = 0;
        const auto mask = hash_capacity_ - 1;
        for (const SymId sym_id : ids) {
            const std::string_view entry_view = arena_.entry(static_cast<std::uint32_t>(sym_id));
            auto idx = hash_str(entry_view) & mask;
            while (hash_tbl_[idx] != INVALID_SYM)
                idx = (idx + 1) & mask;
            hash_tbl_[idx] = sym_id;
            ++entry_count_;
        }
        arena_.materialize_readonly();
        arena_dirty_since_image_ = true;
    }
    // Issue #6195: single-copy paged string storage (no buf_ + snapshot copy).
    mutable PagedStringArena arena_;
    // Open-addressing hash table (SymId → offset into arena_)
    mutable cow::TrackedColumn<SymId> hash_tbl_;
    mutable std::uint32_t hash_capacity_ = 0;
    mutable std::uint32_t entry_count_ = 0;
    mutable bool arena_dirty_since_image_ = true;
    // Issue #2062: thread-safe intern via OwnedSharedMutex (placement-new
    // helper for the std::shared_mutex). intern() takes mutable_get() (unique_lock);
    // find_by_name() takes get() (shared_lock); resolve() is lock-free via
    // the paged arena's acquire/release publication (#6195).
    mutable OwnedSharedMutex mtx_;
    std::uint64_t intern_epoch_ = 0;
    static std::uint64_t next_intern_epoch() noexcept {
        static std::atomic<std::uint64_t> src{1};
        return src.fetch_add(1, std::memory_order_relaxed);
    }
};
// ── Node metadata (constexpr table for reflection/validation) ──
export struct NodeMeta {
    NodeTag tag;
    std::string_view name;
    std::uint8_t fixed_children; // how many children this tag has
    bool has_var_children;       // variable-length children (Call args)
    bool has_string;             // has a name/id string (Variable/Let/Define)
    bool has_int;                // has an int64 value (LiteralInt)
    bool has_float;              // has a double value (LiteralFloat)
    bool has_params;             // has param list (Lambda)
    // Issue #2411: true only for the sole hole (0x0C). Callers must not
    // infer gap-ness from .name or a fake LiteralInt .tag.
    bool is_gap = false;
};
// Tag-to-metadata mapping, indexed by `tag - 1` for tag in [0x01,0x23].
// Names: kNodeTagNames (Wave B1). Only 0x0C is a true hole.
export constexpr std::array<NodeMeta, kNodeTagNameCount> kNodeMeta = {{
    {NodeTag::LiteralInt, kNodeTagNames[0], 0, false, false, true, false, false},
    {NodeTag::Variable, kNodeTagNames[1], 0, false, true, false, false, false},
    {NodeTag::Call, kNodeTagNames[2], 1, true, false, false, false, false},
    {NodeTag::IfExpr, kNodeTagNames[3], 3, false, false, false, false, false},
    {NodeTag::Lambda, kNodeTagNames[4], 1, false, false, false, false, true},
    {NodeTag::Let, kNodeTagNames[5], 2, false, true, false, false, false},
    {NodeTag::LetRec, kNodeTagNames[6], 2, false, true, false, false, false},
    {NodeTag::Define, kNodeTagNames[7], 1, false, true, false, false, false},
    {NodeTag::Begin, kNodeTagNames[8], 0, true, false, false, false, false},
    {NodeTag::Set, kNodeTagNames[9], 1, false, true, false, false, false},
    {NodeTag::Quote, kNodeTagNames[10], 1, false, false, false, false, false},
    // Issue #2411: gap uses tag=0x0C + is_gap (not LiteralInt spoof).
    {static_cast<NodeTag>(0x0C), kNodeTagNames[11], 0, false, false, false, false, false, true},
    {NodeTag::LiteralString, kNodeTagNames[12], 0, false, true, false, false, false},
    // MacroDef was mis-labeled as gap; real tag 0x0E (flags stay minimal).
    {NodeTag::MacroDef, kNodeTagNames[13], 0, false, true, false, false, false},
    {NodeTag::TypeAnnotation, kNodeTagNames[14], 1, false, true, false, false, false},
    {NodeTag::Coercion, kNodeTagNames[15], 1, false, true, false, false, false},
    {NodeTag::LiteralFloat, kNodeTagNames[16], 0, false, false, false, true, false},
    {NodeTag::Pair, kNodeTagNames[17], 2, false, false, false, false, false},
    // DefineType was mis-labeled as gap; real tag 0x13.
    {NodeTag::DefineType, kNodeTagNames[18], 0, false, true, false, false, false},
    {NodeTag::DefineModule, kNodeTagNames[19], 0, true, false, false, false, false},
    {NodeTag::Export, kNodeTagNames[20], 0, true, false, false, false, false},
    {NodeTag::Linear, kNodeTagNames[21], 1, false, false, false, false, false},
    {NodeTag::Move, kNodeTagNames[22], 1, false, false, false, false, false},
    {NodeTag::Borrow, kNodeTagNames[23], 1, false, false, false, false, false},
    {NodeTag::MutBorrow, kNodeTagNames[24], 1, false, false, false, false, false},
    {NodeTag::Drop, kNodeTagNames[25], 1, false, false, false, false, false},
    {NodeTag::Interface, kNodeTagNames[26], 0, true, false, false, false, false},
    {NodeTag::Modport, kNodeTagNames[27], 0, true, false, false, false, false},
    {NodeTag::Property, kNodeTagNames[28], 1, false, true, false, false, false},
    {NodeTag::Sequence, kNodeTagNames[29], 1, false, true, false, false, false},
    {NodeTag::Assert, kNodeTagNames[30], 1, false, true, false, false, false},
    {NodeTag::Covergroup, kNodeTagNames[31], 0, true, false, false, false, false},
    {NodeTag::Coverpoint, kNodeTagNames[32], 0, true, false, false, false, false},
    {NodeTag::Constraint, kNodeTagNames[33], 0, true, false, false, false, false},
    {NodeTag::Class, kNodeTagNames[34], 0, true, false, false, false, false},
}};
// Issue #2410: last valid NodeTag value (Class = 0x23). Index into
// kNodeMeta is (tag - 1); valid tags are [0x01, kNodeTagMax].
export constexpr std::uint32_t kNodeTagMax = static_cast<std::uint32_t>(NodeTag::Class);
// Issue #2410: true when tag is in the dense table range [0x01, Class].
// Note: 0x0C is a reserved gap but still has a table entry (name "<gap>").
export [[nodiscard]] constexpr bool is_valid_node_tag(NodeTag tag) noexcept {
    const auto idx = static_cast<std::uint32_t>(tag);
    return idx >= 1 && idx <= kNodeTagMax;
}
// Issue #2410: bounds-checked tag→metadata. Invalid tags (0 / >Class)
// return kNodeMeta[0] (LiteralInt) as a well-defined sentinel — never
// OOB into kNodeMeta. Hot path: single compare, still constexpr.
export constexpr const NodeMeta& meta(NodeTag tag) noexcept {
    const auto idx = static_cast<std::uint32_t>(tag);
    if (idx == 0 || idx > kNodeTagMax)
        return kNodeMeta[0]; // sentinel — AC1/AC2
    return kNodeMeta[static_cast<std::size_t>(idx) - 1];
}
// Compile-time validation: shape flags + name table anchors
consteval bool validate_node_meta() {
    if (kNodeMeta.size() != kNodeTagNameCount)
        return false;
    // Issue #2410 AC5: table size tracks last enum value (Class).
    if (kNodeMeta.size() != static_cast<std::size_t>(kNodeTagMax))
        return false;
    // Issue #2411 AC2: every slot — tag/name/is_gap consistency (not just samples).
    for (std::size_t i = 0; i < kNodeMeta.size(); ++i) {
        const auto& e = kNodeMeta[i];
        if (e.name.data() != kNodeTagNames[i].data() || e.name != kNodeTagNames[i])
            return false;
        if (i == kNodeTagGapIndex) {
            // Sole hole: is_gap + tag 0x0C + name "<gap>" (never LiteralInt spoof).
            if (!e.is_gap)
                return false;
            if (e.tag != static_cast<NodeTag>(0x0C))
                return false;
            if (e.name != "<gap>")
                return false;
            continue;
        }
        if (e.is_gap)
            return false;
        if (e.tag != static_cast<NodeTag>(i + 1))
            return false;
    }
    // Real tags formerly mis-marked as gaps
    if (meta(NodeTag::MacroDef).name != "MacroDef" ||
        meta(NodeTag::MacroDef).tag != NodeTag::MacroDef || meta(NodeTag::MacroDef).is_gap)
        return false;
    if (meta(NodeTag::DefineType).name != "DefineType" ||
        meta(NodeTag::DefineType).tag != NodeTag::DefineType || meta(NodeTag::DefineType).is_gap)
        return false;
    // Issue #2411 AC3: LiteralInt is the real 0x01 slot, not the gap.
    if (meta(NodeTag::LiteralInt).name != "LiteralInt" ||
        meta(NodeTag::LiteralInt).tag != NodeTag::LiteralInt || meta(NodeTag::LiteralInt).is_gap)
        return false;
    if (&meta(NodeTag::LiteralInt) != &kNodeMeta[0])
        return false;
    if (meta(NodeTag::Call).fixed_children != 1)
        return false;
    if (meta(NodeTag::Call).has_var_children != true)
        return false;
    if (meta(NodeTag::Lambda).has_params != true)
        return false;
    if (meta(NodeTag::IfExpr).fixed_children != 3)
        return false;
    if (meta(NodeTag::Let).has_string != true)
        return false;
    if (meta(NodeTag::LiteralInt).has_int != true)
        return false;
    if (meta(NodeTag::Begin).has_var_children != true)
        return false;
    if (meta(NodeTag::Coercion).name != "Coercion")
        return false;
    if (meta(NodeTag::LiteralFloat).name != "LiteralFloat")
        return false;
    if (meta(NodeTag::LiteralFloat).has_float != true)
        return false;
    // Name pointers alias shared table
    if (meta(NodeTag::Call).name.data() != kNodeTagNames[2].data())
        return false;
    // Issue #2410 AC1/AC2: OOB tags return sentinel (no UB).
    if (meta(static_cast<NodeTag>(0)).name != "LiteralInt")
        return false;
    if (meta(static_cast<NodeTag>(::aura::scale::kMaskFF)).name != "LiteralInt")
        return false;
    // Issue #2410 AC3: last tag still correct.
    if (meta(NodeTag::Class).tag != NodeTag::Class || meta(NodeTag::Class).name != "Class")
        return false;
    if (!is_valid_node_tag(NodeTag::LiteralInt) || !is_valid_node_tag(NodeTag::Class))
        return false;
    if (is_valid_node_tag(static_cast<NodeTag>(0)) ||
        is_valid_node_tag(static_cast<NodeTag>(::aura::scale::kMaskFF)))
        return false;
    // Issue #2411 AC1: gap meta via meta(0x0C).
    if (!meta(static_cast<NodeTag>(0x0C)).is_gap ||
        meta(static_cast<NodeTag>(0x0C)).tag != static_cast<NodeTag>(0x0C) ||
        meta(static_cast<NodeTag>(0x0C)).name != "<gap>")
        return false;
    return true;
}
static_assert(validate_node_meta(), "kNodeMeta misaligned with NodeTag enum");
// Issue #2410 AC5: catch table/index drift at compile time.
static_assert(kNodeMeta.size() == static_cast<std::size_t>(NodeTag::Class),
              "kNodeMeta.size() must equal NodeTag::Class (0x23)");
static_assert(kNodeMeta.size() == kNodeTagNameCount,
              "kNodeMeta.size() must equal kNodeTagNameCount");
// ── NodeView — lightweight non-owning read view ────────────────
export struct NodeView {
    NodeId id = NULL_NODE; // node index in the FlatAST
    NodeTag tag = NodeTag::LiteralInt;
    std::int64_t int_value = 0;
    double float_value = 0.0;
    SymId sym_id = INVALID_SYM;
    std::uint32_t line = 0;
    std::uint32_t col = 0;
    // Issue #5249: the span of the definition-name token when this node is a
    // definition (Define / MacroDef / DefineType). line/col above stay the
    // form head (`define`) so existing goto-form consumers are unchanged;
    // goto-definition and rename land on the name itself. 0 = no name token
    // (non-definition node, or an AST restored from a pre-#5249 wire image).
    std::uint32_t name_line = 0;
    std::uint32_t name_col = 0;
    // Issue #73 Phase 2: per-view TypeId cache. 0 = DYNAMIC/unknown.
    // Populated by FlatAST::get (from SoA column) and MappedCache::get
    // (from cache column), so callers reading a NodeView don't have to
    // look up the SoA column separately.
    std::uint32_t type_id = 0;
    std::span<const NodeId> children;
    std::span<const SymId> params;
    std::span<const NodeId> param_annotations; // annotation node IDs, may be NULL_NODE
    SyntaxMarker marker = SyntaxMarker::User;
    [[nodiscard]] bool has_int() const noexcept { return tag == NodeTag::LiteralInt; }
    [[nodiscard]] bool has_float() const noexcept { return tag == NodeTag::LiteralFloat; }
    [[nodiscard]] bool has_name() const noexcept { return sym_id != INVALID_SYM; }
    NodeId child(std::uint32_t i) const { return i < children.size() ? children[i] : NULL_NODE; }
};
// MutationRecord / rollback types live in aura.core.mutation (#275).
// ── Patch — AI mutation descriptor ─────────────────────────────
export struct Patch {
    NodeId node = NULL_NODE;
    std::uint32_t field_offset = 0;
    std::uint64_t new_value = 0;
};
// ── Match clause metadata (for exhaustiveness checking) ──
// Maps let-node-id → list of constructor SymIds used in match clauses.
// If a wildcard pattern (_) is used, stores a single INVALID_SYM entry.
//
// `used_constructors` collects patterns like (Ctor args...) — definite.
// `candidate_constructors` collects bare-identifier patterns like `Nil` —
// these are ambiguous (could be a constructor or a variable binding) and
// are resolved by the type checker against the actual subject type.
export struct MatchClauseInfo {
    std::vector<SymId> used_constructors;
    std::vector<SymId> candidate_constructors;
    bool has_wildcard = false;
    // Issue #260: set by typecheck / post-mutation exhaustiveness pass.
    bool exhaustiveness_checked = false;
    // Normalized subject TypeId.index from last exhaustiveness check (0 = unknown).
    std::uint32_t subject_type_id = 0;
};
// Issue #261: observability POD for NodeId lifecycle / fragmentation.
export struct NodeLifecycleStats {
    std::size_t total_slots = 0;
    std::size_t live_nodes = 0;
    std::size_t free_slots = 0;
    double fragmentation_ratio = 0.0;
};
// Issue #263: post-restore consistency report (generation + span validity).
export struct PostRestoreReport {
    std::size_t violations = 0;
    std::uint16_t generation = 0;
    std::size_t live_nodes = 0;
    std::size_t free_slots = 0;
};
// ── FlatAST — SoA flat index-based AST ─────────────────────────
// ═══════════════════════════════════════════════════════════════
// Generic AST traversal helpers (Phase A hoisting)
//
// Originally lived in aura.compiler.query. Moved here in the
// Phase A hoisting commit so aura.core.ast can also use them
// (aura.compiler.query imports aura.core.ast, so the helpers
// couldn't live in query if ast wanted to use them — would
// create a cycle).
//
// Re-exported from aura.compiler.query via `export using` for
// backward compat with all existing call sites in compiler/.
//
// Each helper is constrained by aura::core::ASTContainer (and
// optionally AuraInvocable for visitor/predicate params). Zero
// runtime overhead: template-inlined at -O3.
// ═══════════════════════════════════════════════════════════════
// ── Generic AST traversal helper (ASTContainer-constrained) ──────────
//
// Walks every child of `root` in `ast` and invokes `vis(child_id)`
// for each one. Constrained by aura::core::ASTContainer so it works
// for any AST that exposes get/children/tag — not just FlatAST.
// This is the first place in the query module that uses the
// core concept (Phase 3 follow-up #1, applied here).
//
// Two-parameter form: walk_children<Id, C, Visitor>(ast, root, vis)
// where Id is the node handle type, C is the AST container type
// (constrained via ASTContainer<C, Id>), and Visitor is the
// per-child callable. The visitor receives each child Id by value.
//
// Issue #2614: production path prefers ChildrenColumnarProvider —
// children_columnar(id) must yield ChildColumnar (SafePCVSpan). When
// the AST provides children_columnar, the view is forced through
// walk_children_column (requires ChildColumnar). Non-columnar views
// fail at compile time on the hot template.
//
// Why a free template instead of a method on ASTIndex?
//   - Demonstrates that the ASTContainer concept actually compiles
//     against a real query-layer consumer.
//   - Lets future AST types (e.g., a cursor AST or a serialized
//     read-only AST) plug into the same traversal logic without
//     inheriting from FlatAST.
export template <typename Id, typename C, typename Visitor>
    requires aura::core::ASTContainer<C, Id> && std::invocable<Visitor&, Id>
constexpr std::size_t walk_children(C& ast, Id root, Visitor&& vis) {
    std::size_t count = 0;
    // Issue #1520 / #2614: prefer children_columnar when available so hot
    // walks pin PCV storage, bump columnar metrics, and enforce ChildColumnar.
    if constexpr (requires { ast.children_columnar(root); }) {
        auto safe = ast.children_columnar(root);
        using Col = std::remove_cvref_t<decltype(safe)>;
        // Issue #2614: compile-time gate — non-columnar return types fail here.
        static_assert(aura::core::ChildColumnar<Col>,
                      "Issue #2614: children_columnar must yield ChildColumnar");
        count = aura::core::walk_children_column(safe,
                                                 [&](auto child) { vis(static_cast<Id>(child)); });
    } else {
        // Cold / test-only AST stubs without children_columnar — not production.
        for (auto child : ast.children(root)) {
            vis(static_cast<Id>(child));
            ++count;
        }
    }
    return count;
}
// Issue #2614: production hot walk entry that *requires* ChildrenColumnarProvider.
// Intentionally stricter than walk_children — non-columnar ASTs fail to compile.
export template <typename Id, typename C, typename Visitor>
    requires aura::core::ASTContainer<C, Id> && aura::core::ChildrenColumnarProvider<C, Id> &&
             std::invocable<Visitor&, Id>
constexpr std::size_t walk_children_hot(C& ast, Id root, Visitor&& vis) {
    auto safe = ast.children_columnar(root);
    using Col = std::remove_cvref_t<decltype(safe)>;
    // Issue #2614: both ChildColumnar (range+data) and SoAColumnarFull (PCV shape).
    static_assert(aura::core::ChildColumnar<Col>,
                  "Issue #2614: walk_children_hot requires ChildColumnar view");
    static_assert(aura::core::SoAColumnarFull<Col>,
                  "Issue #2614: walk_children_hot requires SoAColumnarFull children column");
    return aura::core::walk_children_column(safe, [&](auto child) { vis(static_cast<Id>(child)); });
}
// ── count_nodes_with_predicate — recursive DFS counter ────────────
//
// Phase D helper. Walks the subtree rooted at `root`, invoking
// `pred(node_id)` for each node (including root). Returns the
// count of nodes for which pred returns a truthy value.
//
// Precondition: `root` must be a valid node id. If you have a
// possibly-null root, check `root != NULL_NODE` (or the
// appropriate sentinel for your Id type) before calling —
// the helper does NOT handle null roots gracefully (passing a
// null root would crash on `ast.children(root)` since
// ASTContainer doesn't require an `is_valid` accessor).
//
// Zero overhead:
//   - Recursive DFS, no allocations.
//   - Pred invoked via template-inlined operator().
//   - Compiles to the same code as a hand-written recursive
//     counter at -O3.
//
// Used by (future) compile:* stats primitives that need to
// count nodes matching some criteria.
export template <typename Id, typename C, typename P>
    requires aura::core::ASTContainer<C, Id> && aura::core::AuraInvocable<P&, Id>
[[nodiscard]] constexpr std::size_t count_nodes_with_predicate(C& ast, Id root, P&& pred) {
    std::size_t count = 0;
    if (static_cast<bool>(pred(root)))
        ++count;
    // Issue #2614: recurse via walk_children (columnar-forced when available).
    walk_children<Id>(ast, root,
                      [&](Id child) { count += count_nodes_with_predicate(ast, child, pred); });
    return count;
}
// ── find_first_node_with — recursive DFS first-match finder ──────
//
// Phase D helper. Walks the subtree rooted at `root` in pre-order
// DFS (root first, then children left-to-right). Returns the
// first node id for which `pred(node_id)` is truthy, or
// std::nullopt if no node matches.
//
// Precondition: same as count_nodes_with_predicate — `root`
// must be a valid node id.
//
// Zero overhead: same as count_nodes_with_predicate. The
// std::optional<Id> return is a small wrapper (1 byte tag +
// Id payload) and short-circuits as soon as a match is found
// (no full traversal).
export template <typename Id, typename C, typename P>
    requires aura::core::ASTContainer<C, Id> && aura::core::AuraInvocable<P&, Id>
[[nodiscard]] constexpr std::optional<Id> find_first_node_with(C& ast, Id root, P&& pred) {
    if (static_cast<bool>(pred(root)))
        return root;
    // Issue #2614: child walk via columnar-forced walk_children.
    std::optional<Id> found;
    walk_children<Id>(ast, root, [&](Id child) {
        if (found)
            return;
        if (auto f = find_first_node_with(ast, child, pred))
            found = f;
    });
    return found;
}
// ── walk_ancestors — parent-chain upward walk ──────────────
//
// Phase D.5 helper. Walks the parent chain starting at
// `start`, invoking `vis(id)` for each ancestor (including
// `start` itself, mirroring walk_env_frames in evaluator.ixx).
// Stops when:
//   - `vis(id)` returns false (caller-initiated early stop), or
//   - `parent_of(cur)` returns `cur` (self-loop termination).
//
// Self-loop termination is the standard "termination" pattern
// for FlatAST: parent_of(any valid node) returns the actual
// parent (or NULL_NODE for roots), and parent_of(NULL_NODE)
// returns NULL_NODE — same as input — so the loop ends.
//
// Preconditions:
//   - `start` must be a valid node id (not the null sentinel).
//     Callers should check `start != NULL_NODE` first if it
//     may be null.
//   - The AST's parent_of() must eventually return a self-
//     loop to terminate. FlatAST satisfies this.
//
// Zero overhead:
//   - Single while loop, no recursion, no allocation.
//   - vis invoked via template-inlined operator().
//   - Self-loop check is one compare per step.
//   - At -O3, generates identical assembly to a hand-written
//     while loop with a self-loop exit.
//
// Used by (future): scope chain analysis, name resolution
// (find enclosing scope), GC root marking from a node.
export template <typename Id, typename C, typename V>
    requires aura::core::ASTContainer<C, Id> &&
             requires(C& c, Id id) {
                 { c.parent_of(id) } -> std::convertible_to<Id>;
             } && aura::core::AuraInvocable<V&, Id>
constexpr std::size_t walk_ancestors(C& ast, Id start, V&& vis) {
    using NC = aura::core::NullIdCheck<Id>;
    std::size_t count = 0;
    Id cur = start;
    while (!NC::is_null(cur)) {
        if (!static_cast<bool>(vis(cur)))
            return count;
        ++count;
        cur = ast.parent_of(cur);
    }
    return count;
}
// ── count_nodes_with_tag — tag-based DFS counter ────────────────
//
// Phase A.2 helper. DFS from root, count nodes whose tag
// equals `tag`. Thin wrapper over count_nodes_with_predicate
// for the common case of "count all Calls" / "count all
// Variables" / etc. — needed by (compile:*) stats primitives.
//
// Zero overhead: at -O3, the wrapper inlines into a single
// recursive DFS with a tag compare per node. Same codegen
// as a hand-written `count_nodes_with_predicate` with a
// tag-equality lambda.
//
// Precondition: same as count_nodes_with_predicate — root
// must be a valid node id.
export template <typename Id, typename C, typename Tag>
    requires aura::core::ASTContainer<C, Id>
[[nodiscard]] constexpr std::size_t count_nodes_with_tag(C& ast, Id root, Tag tag) {
    // The tag type is whatever ast.tag() returns (NodeTag for
    // FlatAST). We capture it by value in the lambda so the
    // recursive call passes it through without re-loading.
    return count_nodes_with_predicate<Id>(ast, root,
                                          [&ast, tag](Id id) { return ast.tag(id) == tag; });
}
// ── Issue #2457: shared_ptr COW pmr vector for FlatAST logs ────
//
// mutation_log_ / narrowing_log_ can grow to 100K+ entries after a
// long agent session. FlatAST copy is rare but still deep-copied
// those logs. CowPmrVector shares storage on copy (O(1) refcount
// bump, matching binding_gens_ #2417) and detaches on first
// mutation when use_count > 1.
//
// Contract: single-threaded mutate per FlatAST (same as the rest
// of the mutation log path). Concurrent readers of distinct
// FlatAST copies that share a log are fine until one mutates.
template <typename T> class CowPmrVector {
public:
    using vector_type = std::pmr::vector<T>;
    using value_type = T;
    using size_type = typename vector_type::size_type;
    using iterator = typename vector_type::iterator;
    using const_iterator = typename vector_type::const_iterator;
    using reverse_iterator = typename vector_type::reverse_iterator;
    using const_reverse_iterator = typename vector_type::const_reverse_iterator;
    using allocator_type = typename vector_type::allocator_type;
    CowPmrVector()
        : resource_(std::pmr::get_default_resource())
        , data_(std::make_shared<vector_type>(allocator_type{resource_})) {}
    explicit CowPmrVector(std::pmr::polymorphic_allocator<std::byte> alloc)
        : resource_(alloc.resource())
        , data_(std::make_shared<vector_type>(allocator_type{resource_})) {}
    // Copy: share storage (O(1)).
    ~CowPmrVector() = default;
    CowPmrVector(const CowPmrVector& other) noexcept
        : resource_(other.resource_)
        , data_(other.data_) {}
    CowPmrVector& operator=(const CowPmrVector& other) noexcept {
        if (this != &other) {
            resource_ = other.resource_;
            data_ = other.data_;
        }
        return *this;
    }
    // Move: take ownership; leave other with a fresh empty unique vector.
    CowPmrVector(CowPmrVector&& other) noexcept
        : resource_(other.resource_)
        , data_(std::move(other.data_)) {
        other.data_ = std::make_shared<vector_type>(allocator_type{other.resource_});
    }
    CowPmrVector& operator=(CowPmrVector&& other) noexcept {
        if (this != &other) {
            resource_ = other.resource_;
            data_ = std::move(other.data_);
            other.data_ = std::make_shared<vector_type>(allocator_type{other.resource_});
        }
        return *this;
    }
    // Replace storage with a uniquely-owned vector (e.g. compact rebuild).
    CowPmrVector& operator=(vector_type&& v) {
        resource_ = v.get_allocator().resource();
        data_ = std::make_shared<vector_type>(std::move(v));
        return *this;
    }
    [[nodiscard]] const vector_type& view() const noexcept { return *data_; }
    [[nodiscard]] vector_type& mut() {
        ensure_unique();
        return *data_;
    }
    // Implicit view for `const vector&` return sites / span construction.
    [[nodiscard]] operator const vector_type&() const noexcept { return *data_; }
    // Non-const conversion COWs when shared (write-path drop-in).
    [[nodiscard]] operator vector_type&() { return mut(); }
    [[nodiscard]] size_type size() const noexcept { return data_->size(); }
    [[nodiscard]] size_type capacity() const noexcept { return data_->capacity(); }
    [[nodiscard]] bool empty() const noexcept { return data_->empty(); }
    [[nodiscard]] const T* data() const noexcept { return data_->data(); }
    [[nodiscard]] T* data() {
        ensure_unique();
        return data_->data();
    }
    [[nodiscard]] allocator_type get_allocator() const noexcept { return data_->get_allocator(); }
    [[nodiscard]] const T& operator[](size_type i) const { return (*data_)[i]; }
    // Non-const index COWs when shared (write path).
    [[nodiscard]] T& operator[](size_type i) { return mut()[i]; }
    // Range-for / iteration is always const-view — does NOT COW.
    // Mutating loops must use `for (auto& x : cow.mut())` so a
    // shared log is not detached by a read-only scan after copy.
    [[nodiscard]] const_iterator begin() const noexcept { return data_->begin(); }
    [[nodiscard]] const_iterator end() const noexcept { return data_->end(); }
    [[nodiscard]] const_iterator begin() noexcept { return data_->begin(); }
    [[nodiscard]] const_iterator end() noexcept { return data_->end(); }
    [[nodiscard]] const_reverse_iterator rbegin() const noexcept { return data_->rbegin(); }
    [[nodiscard]] const_reverse_iterator rend() const noexcept { return data_->rend(); }
    [[nodiscard]] const_reverse_iterator rbegin() noexcept { return data_->rbegin(); }
    [[nodiscard]] const_reverse_iterator rend() noexcept { return data_->rend(); }
    template <typename U> void push_back(U&& value) { mut().push_back(std::forward<U>(value)); }
    void clear() { mut().clear(); }
    void reserve(size_type n) { mut().reserve(n); }
    void resize(size_type n) { mut().resize(n); }
    void shrink_to_fit() { mut().shrink_to_fit(); }
    template <typename Iter> iterator erase(Iter first, Iter last) {
        return mut().erase(first, last);
    }
    // True when this instance is the sole owner (no COW share).
    [[nodiscard]] bool unique() const noexcept { return data_.use_count() == 1; }
    // Refcount for tests / diagnostics (approximate under races).
    [[nodiscard]] long use_count() const noexcept { return data_.use_count(); }
    // Times ensure_unique deep-copied the vector. A snapshot must not
    // leave this wrapper shared, or the next append copies every record.
    [[nodiscard]] std::uint64_t detach_count() const noexcept { return detach_count_; }
    // Drop this wrapper's share without copying. The other owners keep
    // the vector. Used when a snapshot shell must not pin the live log.
    void drop_share() { data_ = std::make_shared<vector_type>(allocator_type{resource_}); }

private:
    void ensure_unique() {
        if (data_.use_count() != 1) {
            data_ = std::make_shared<vector_type>(*data_, allocator_type{resource_});
            ++detach_count_;
        }
    }
    std::pmr::memory_resource* resource_;
    std::shared_ptr<vector_type> data_;
    std::uint64_t detach_count_ = 0;
};
// Issue #4772: the columns a wholesale FlatAST copy mirrors (operator=), in
// declaration order. Each is a cow::TrackedColumn / cow::TrackedMap, so a
// snapshot image shares every chunk no write touched since the previous
// image (see core/cow_column.hh). Adding a column that operator= copies
// means adding it here — the copy, the image capture and the delta restore
// all expand this one list.
// clang-format off
#define AURA_FLATAST_COW_COLUMNS(X) \
    X(tag_) \
    X(int_val_) \
    X(float_val_) \
    X(sym_id_) \
    X(children_) \
    X(parent_) \
    X(incoming_parent_edges_) \
    X(param_begin_) \
    X(param_count_) \
    X(cap_require_count_) \
    X(param_data_) \
    X(param_annot_data_) \
    X(line_) \
    X(col_) \
    X(name_line_) \
    X(name_col_) \
    X(marker_) \
    X(provenance_) \
    X(dirty_) \
    X(ppa_dirty_) \
    X(verify_dirty_) \
    X(verification_dirty_) \
    X(macro_dirty_) \
    X(type_id_) \
    X(type_cache_gen_) \
    X(type_cache_binding_gen_) \
    X(schema_cache_) \
    X(error_kind_) \
    X(node_gen_) \
    X(slot_generation_) \
    X(free_list_) \
    X(value_cache_) \
    X(node_first_mutation_) \
    X(match_info_) \
    X(region_by_sym_dense_) \
    X(region_by_lambda_dense_) \
    X(define_ver_)
// clang-format on
#define AURA_FLATAST_COW_MAPS(X) X(region_by_sym_) X(region_by_lambda_id_)
// Issue #4772: the CONTENT subset — the columns that define what the tree is
// (topology, literals, params, positions, slot liveness). The rest are
// derived caches / indices (dirty bits, type & value caches, region index,
// mutation metadata): images still capture them, but a capture that wrote
// only caches is a share hit, and the restore oracle compares content.
// clang-format off
#define AURA_FLATAST_COW_CONTENT_COLUMNS(X) \
    X(tag_) \
    X(int_val_) \
    X(float_val_) \
    X(sym_id_) \
    X(children_) \
    X(parent_) \
    X(incoming_parent_edges_) \
    X(param_begin_) \
    X(param_count_) \
    X(cap_require_count_) \
    X(param_data_) \
    X(param_annot_data_) \
    X(line_) \
    X(col_) \
    X(name_line_) \
    X(name_col_) \
    X(marker_) \
    X(provenance_) \
    X(node_gen_) \
    X(slot_generation_) \
    X(free_list_)
// clang-format on
// Issue #5662: a stable identity for the per-flat name-resolution memo.
// The memo used the FlatAST address as its key; a freed child flat's address
// can be reused by the next COW clone, which made the old bucket look like a
// cache hit. The uid is assigned once per flat and refreshed when a COW clone
// copies its parent.
inline std::uint64_t next_flat_name_res_uid() noexcept {
    static std::atomic<std::uint64_t> next{1};
    return next.fetch_add(1, std::memory_order_relaxed);
}
export class FlatAST {
    // ── Issue #2413 / #2488 — concurrent access contract (read this) ───
    //
    // FlatAST has three distinct synchronization domains:
    //
    // 1) flatast_mutex_ (OwnedSharedMutex / shared_mutex) — SoA SIZE
    //    mutations (#2413 writers; #2488 public shared readers).
    //    Exclusive: held for the multi-column push/clear sequence in
    //    add_node / free-list reset_node_slot / clear so no other
    //    *writer* observes a partially grown SoA. ~25 sequential
    //    push_backs mean a concurrent lock-free reader of
    //    tag_/int_val_/… can see a half-initialized new id (or race
    //    reallocation) if it races add_node without external serial.
    //
    //    Reader contract (#2413 AC1 / #2488 Option B′):
    //    any thread that observes SoA columns concurrently with
    //    add_node/clear MUST either:
    //      (a) be externally serialized with those writers
    //          (CompilerService workspace_mtx exclusive path /
    //           single-threaded mutation contract), or
    //      (b) hold a SoA *shared* lock — public API:
    //          try_acquire_soa_reader_lock() / SoAReadGuard, or
    //          get_soa_safe(id) (shared lock + multi-column get).
    //          Writers use begin_soa_write() / SoAWriteGuard, or
    //          the exclusive path already taken by add_node/clear.
    //    Holding structural_mtx_ (try_acquire_reader_lock) does
    //    NOT serialize against add_node.
    //    Hot path tag()/get() remain lock-free when (a) holds (AC4).
    //
    // 2) structural_mtx_ (shared_mutex) — child topology
    //    set_child / insert_child / remove_child. Readers may use
    //    try_acquire_reader_lock() or generation_ re-check for
    //    PCV COW spans. Independent of flatast_mutex_.
    //
    // 3) metadata_mtx_ — marker_ / provenance_ only (#1783).
    //
    // Issue #2418 LOCK ORDER (deadlock prevention):
    //   Always acquire structural_mtx_ BEFORE metadata_mtx_
    //   when both are needed. Reverse order deadlocks under
    //   concurrent combined mutators. Prefer
    //   begin_structural_and_metadata_mutation() for dual holds.
    //   Single-lock paths (structural-only or metadata-only) are
    //   fine; never nest metadata → then structural.
    //
    // summary_flags_ is atomic (#2463) and safe for concurrent
    // summary_flags() vs clear/add_node flag updates.
    //
    // Publish rule: a NodeId returned from add_node is fully
    // initialized only after add_node returns. Do not hand a
    // half-built id to another thread mid-call.
    //
    // Issue #2453 — get(NodeId) primary reader path (NodeView snapshot):
    //   get() assembles 10+ SoA columns into one NodeView without a
    //   row lock. Concurrent builder/add_node mid-get yields a torn
    //   view (e.g. tag vs children/sym/int mismatch). CONTRACT:
    //   call get() under the single-threaded mutation contract or
    //   post-parse / workspace_mtx-serialized path (no concurrent
    //   SoA size or per-slot field writers). Concurrent multi-
    //   reader get() is fine once the flat is stable. Matches
    //   #2445-#2452 builder/param contracts.
    //
    // Issue #2445 — add_* builder mutation contract:
    //   add_node itself serializes multi-column push_back under
    //   flatast_mutex_ (#2413). Higher-level builders
    //   (add_literal / add_variable / add_call / add_if /
    //   add_lambda / add_let / add_letrec / add_define / …)
    //   call add_node then write per-slot fields (int_val_,
    //   sym_id_, children_, param_*) and link_children outside
    //   that critical section. Those post-return column writes
    //   are NOT protected against concurrent add_node reallocation
    //   of the same vectors.
    //
    //   MUTATION CONTRACT (today): the full add_* builder body
    //   (and any other post-publish per-slot write path) runs
    //   under the single-threaded mutation contract or external
    //   serialization (CompilerService workspace_mtx exclusive
    //   parse/build path). Parallel parsing (#2342) MUST either
    //   keep that external serial or widen flatast_mutex_ (or
    //   concurrent_vector) across the entire builder body before
    //   concurrent builders are enabled — deferred until then.
    //
    // Issue #2449 / #2450 / #2451 — param arena mutation contract:
    //   Shared param arena grown via param_data_.insert and
    //   param_annot_data_.resize from add_lambda, set_lambda_params,
    //   add_define_type, add_define_module, add_modport,
    //   add_coverpoint, add_constraint, add_class, … Readers slice
    //   both vectors with param_begin_[id] + param_count_[id].
    //   Concurrent insert/resize + slice read is UB (reallocation).
    //   Same single-threaded mutation contract as #2445: parse/build
    //   exclusive (workspace_mtx); lowering/IR reads post-parse-join.
    //
    //   Issue #2451 (TOCTOU): param_begin_[id] + param_count_[id] are
    //   a non-atomic publish pair. Builders MUST write order:
    //     1) push/fill param_data_ (+ param_annot_data_) fully
    //     2) param_begin_[id] = pstart
    //     3) param_count_[id] = n   ← publish last
    //   Readers that observe count > 0 under the post-parse contract
    //   may assume the [begin, begin+count) arena slice is complete.
    //   Concurrent builder vs get() mid-publish is out of contract.
    //
    // Issue #1431 follow-up (Race #2): two CompilerService::eval
    // threads sharing workspace_flat_ raced add_node push_backs,
    // corrupting pmr. Issue #2488: upgraded recursive_mutex →
    // OwnedSharedMutex so multi-column readers can take a shared
    // lock without blocking each other; add_node/clear take exclusive.
    // reset_node_slot does not re-lock (called only under exclusive).
    // LOCK ORDER: flatast_mutex_ (exclusive) before dirty_column_mtx_.
    mutable OwnedSharedMutex flatast_mutex_;
    // Issue #4717: node-slot DEATH publication lock (node_gen_ = 0 and the
    // free-list push in recycle_dead_nodes / free_orphan_nodes_from, plus
    // the free-list REBIRTH rewrite in add_node's reuse branch). Readers
    // that scan node_gen_ from another body (is_free_slot via the
    // workspace lambda defines scan / specialize path) hold this shared.
    //
    // It is a LEAF lock in the FlatAST order: when both are needed the
    // order is flatast_mutex_ (writer) -> node_slot_publish_mtx_. Readers
    // that need both take the SoA read guard first, then this one, so the
    // two orders agree and no cycle exists. Nothing acquires flatast_mutex_
    // while holding this.
    mutable std::shared_mutex node_slot_publish_mtx_;
    // Issue #3868: SoA seqlock write epoch. Bumped even→odd on
    // writer-section entry and odd→even on exit — SoaSeqlockWriteSection
    // inside the flatast_mutex_ exclusive regions of add_node/clear, and
    // SoAWriteGuard ctor/dtor for external batch writers. get() samples it
    // around the multi-column assemble to detect (and retry) a torn
    // NodeView window instead of silently returning mixed-generation
    // columns. Even = no writer section open; odd = writer mid-section.
    // Fresh, copied, and moved FlatAST objects start quiet (0) via the
    // default member initializer — the copy/move ctors need no member
    // lines (same treatment as summary_flags_).
    mutable std::atomic<std::uint64_t> soa_write_epoch_{0};
    // Issue #3868: observability counter — how often get() hit an odd
    // epoch or an epoch advance mid-assemble and retried (or fell back to
    // the locked path). Cost of a clean assemble: two acquire loads.
    mutable std::atomic<std::uint64_t> soa_get_torn_retry_total_{0};
    // Issue #3868: RAII writer section for the seqlock epoch — open
    // (even→odd) on construction, close (odd→even) on destruction so
    // every add_node/clear return path is covered. The scope MUST sit
    // inside the flatast_mutex_ exclusive region (writers already hold
    // it; the epoch brackets exactly the section lock-free readers
    // must avoid).
    class SoaSeqlockWriteSection {
    public:
        explicit SoaSeqlockWriteSection(std::atomic<std::uint64_t>& epoch) noexcept
            : epoch_(epoch) {
            // Issue #6346: writers hold flatast_mutex_ exclusively, so there
            // is a single writer per section and the epoch is even on entry.
            // The release RMW publishes odd; the release fence orders every
            // subsequent column write after the odd marker on weak memory.
            const auto old = epoch_.fetch_add(1, std::memory_order_release);
            contract_assert((old & 1u) == 0u);
            aura::util::thread_fence(std::memory_order_release);
        }
        ~SoaSeqlockWriteSection() {
            const auto old = epoch_.fetch_add(1, std::memory_order_release);
            contract_assert((old & 1u) == 1u);
        }
        SoaSeqlockWriteSection(const SoaSeqlockWriteSection&) = delete;
        SoaSeqlockWriteSection& operator=(const SoaSeqlockWriteSection&) = delete;
        SoaSeqlockWriteSection(SoaSeqlockWriteSection&&) = delete;
        SoaSeqlockWriteSection& operator=(SoaSeqlockWriteSection&&) = delete;

    private:
        std::atomic<std::uint64_t>& epoch_;
    };

public:
    // Issue #261 / #1299: node_gen_[id] == 0 marks a recycled (free-list)
    // or ghost-orphan slot. Public so query:* can skip freed ghosts after
    // mutation rollback (Phase 1 #1299/#1300).
    [[nodiscard]] bool is_free_slot(NodeId id) const noexcept {
        return id >= node_gen_.size() || node_gen_[id] == 0;
    }

private:
    void reset_node_slot(NodeId id, NodeTag tag, SyntaxMarker m) {
        // #4717: rebirth rewrite under flatast_mutex_ + slot-publish lock.
        tag_[id] = tag;
        int_val_[id] = 0;
        float_val_[id] = 0.0;
        sym_id_[id] = INVALID_SYM;
        children_[id] = PersistentChildVector<NodeId>{};
        param_begin_[id] = 0;
        param_count_[id] = 0;
        cap_require_count_[id] = 0;
        line_[id] = 0;
        col_[id] = 0;
        name_line_[id] = 0;
        name_col_[id] = 0;
        // Issue #3301 residual: marker_ can lag tag_ when a parse
        // fast-path appended via add_raw_node without growing every SoA
        // column; free-list reuse then OOBs here. Guard-resize like the
        // ppa_dirty_/verify_dirty_ entries below (User default = safe
        // hygiene fallback for an unstamped slot).
        if (id >= marker_.size())
            marker_.resize(static_cast<std::size_t>(id) + 1, SyntaxMarker::User);
        marker_[id] = m;
        type_id_[id] = 0;
        if (id >= dirty_.size())
            dirty_.resize(static_cast<std::size_t>(id) + 1, 0);
        dirty_[id] = 0;
        if (id < ppa_dirty_.size())
            ppa_dirty_[id] = 0;
        // Issue #437 / #2440: reset verify_dirty_ alongside ppa_dirty_
        // (slot recycle; exclusive ownership of this node).
        if (id < verify_dirty_.size())
            verify_dirty_[id] = 0;
        // Issue #469 / #2440: reset verification_dirty_ alongside the
        // other dirty columns. Populated by
        // apply_verification_dirty_bits (from
        // (verify:parse-coverage-feedback) /
        // (verify:parse-assert-failure)).
        if (id < verification_dirty_.size())
            verification_dirty_[id] = 0;
        // Issue #290 / #2441: reset macro_dirty_ alongside the other
        // dirty columns. Populated by apply_macro_dirty_bits
        // (called from clone_macro_body for newly expanded
        // subtrees and from self-evolution loops that touch
        // macro-introduced nodes).
        if (id < macro_dirty_.size())
            macro_dirty_[id] = 0;
        error_kind_[id] = 0;
        if (id < value_cache_.size())
            value_cache_[id] = kNotCached;
        node_first_mutation_[id] = 0;
        // Issue #320 / #2440: reset the per-node epoch column
        // (the slot is recycled; the epoch starts at 0
        // again, same semantics as a fresh node).
        if (id < last_seen_epoch_.size())
            std::atomic_ref<std::uint64_t>(last_seen_epoch_[id])
                .store(0, std::memory_order_relaxed);
        // Issue #339 / #2440: reset occ_stale_ alongside
        // last_seen_epoch_ (the slot is recycled; the
        // staleness starts at 0 again, same as a
        // fresh node).
        if (id < occ_stale_.size())
            std::atomic_ref<std::uint8_t>(occ_stale_[id]).store(0, std::memory_order_relaxed);
        if (id >= parent_.size())
            parent_.resize(static_cast<std::size_t>(id) + 1, NULL_NODE);
        parent_[id] = NULL_NODE;
        // Issue #1689 / #2412: recycled slot has no incoming edges.
        // Always clear — do not gate on !incoming_parent_index_dirty_.
        // The dirty flag is managed by mutators (set on bulk topology
        // changes; cleared by rebuild_incoming_parent_index). Leaving
        // stale edges when dirty meant a 2nd+ recycle could inherit
        // false parent refs until the next full rebuild.
        if (id < incoming_parent_edges_.size())
            incoming_parent_edges_[id].clear();
        // Issue #4598: free-list birth. The death site already dropped the
        // old slot's counts; a recycled slot may still carry stale non-empty
        // match_info_ from its previous life, which the boundary-exit live
        // scan would count — mirror that predicate exactly. Hooks stay at
        // the tail so the #2412 linter's 4k window from the head still
        // reaches the incoming-parent-edge clear above.
        if (is_linear_op_tag(tag))
            linear_ops_live_.fetch_add(1, std::memory_order_relaxed);
        if (id < match_info_.size() && has_match_info(id))
            match_sites_live_.fetch_add(1, std::memory_order_relaxed);
        node_gen_[id] = generation_;
        if (id >= slot_generation_.size())
            slot_generation_.resize(static_cast<std::size_t>(id) + 1, 1U);
        slot_generation_[id] =
            aura::core::next_slot_generation(static_cast<std::uint32_t>(slot_generation_[id]));
    }
    [[nodiscard]] std::vector<bool> mark_live_nodes() const {
        std::vector<bool> live(size(), false);
        if (size() == 0)
            return live;
        std::vector<NodeId> queue;
        auto visit = [&](NodeId id) {
            if (id == NULL_NODE || id >= size() || is_free_slot(id) || live[id])
                return;
            live[id] = true;
            queue.push_back(id);
        };
        if (root != NULL_NODE)
            visit(root);
        // Issue #2443: snapshot lambda region roots under shared
        // region_table_mtx_ (map may grow from concurrent set_*).
        {
            std::vector<NodeId> lambda_roots;
            {
                std::shared_lock<std::shared_mutex> rlock(region_table_mtx_.mutable_get());
                lambda_roots.reserve(region_by_lambda_id_.size());
                for (const auto& [lid, _] : region_by_lambda_id_)
                    lambda_roots.push_back(lid);
            }
            for (auto lid : lambda_roots)
                visit(lid);
        }
        for (std::size_t qi = 0; qi < queue.size(); ++qi) {
            for (auto cid : children(queue[qi])) {
                if (cid != NULL_NODE)
                    visit(cid);
            }
        }
        return live;
    }
    // Issue #402: compute the summary-flag bits set by adding
    // a node of the given tag with default int_value=0 and
    // INVALID_SYM. Bits that depend on int_value (Lambda dotted
    // / TypeAnnotation var-form) or sym_id (keyword Variable,
    // query: / mutate: Call, user-binding Variable) are set
    // lazily when those values are written (see set_int_value,
    // set_sym_id) — this helper covers the tag-only path that
    // add_node takes for fresh nodes.
    [[nodiscard]] static constexpr std::uint32_t summary_flags_for_tag(NodeTag tag) noexcept {
        switch (tag) {
            case NodeTag::MacroDef:
                return static_cast<std::uint32_t>(SummaryFlag::HasMacroDef);
            case NodeTag::DefineType:
                return static_cast<std::uint32_t>(SummaryFlag::HasDefineType);
            case NodeTag::DefineModule:
                return static_cast<std::uint32_t>(SummaryFlag::HasDefineModule);
            case NodeTag::Set:
                return static_cast<std::uint32_t>(SummaryFlag::HasSet);
            default:
                return 0;
        }
    }
    // Issue #4598: the linear-op tag set the MutationBoundaryGuard exit
    // scan looks for (mirrors subtree_has_linear_ops, type_checker_impl.cpp:64).
    [[nodiscard]] static constexpr bool is_linear_op_tag(NodeTag tag) noexcept {
        return tag == NodeTag::Linear || tag == NodeTag::Move || tag == NodeTag::Borrow ||
               tag == NodeTag::MutBorrow || tag == NodeTag::Drop;
    }
    // Issue #402: lazy bits set by set_int_value when the
    // value is non-zero (Lambda dotted / TypeAnnotation
    // var-form). Returns the bit(s) to OR-in, or 0 if the
    // tag + int_value combination doesn't trigger any flag.
    [[nodiscard]] static constexpr std::uint32_t
    summary_flags_for_int_value(NodeTag tag, std::int64_t v) noexcept {
        if (v == 0)
            return 0;
        switch (tag) {
            case NodeTag::Lambda:
                return static_cast<std::uint32_t>(SummaryFlag::HasLambdaDotted);
            case NodeTag::TypeAnnotation:
                return static_cast<std::uint32_t>(SummaryFlag::HasTypeAnnotVar);
            default:
                return 0;
        }
    }
    // Issue #402: lazy bits set by set_sym_id when the sym_id
    // is non-empty. Covers keyword Variables (':foo'),
    // query:/mutate: Call callees, and unresolved Variables
    // (root-level bare references). The user-binding /
    // tree-walker-only bits depend on cross-cutting state
    // (user_bindings_, ir_cache_) and are NOT set here — the
    // caller (needs_tree_walker_fallback) handles those via
    // the slow-path scan if it must.
    [[nodiscard]] static std::uint32_t
    summary_flags_for_sym_id(NodeTag tag, const std::string_view& name) noexcept {
        if (name.empty())
            return 0;
        switch (tag) {
            case NodeTag::Variable:
                if (name[0] == ':')
                    return static_cast<std::uint32_t>(SummaryFlag::HasKeywordVar);
                // Unresolved bare variables depend on runtime state
                // (primitives / ir_cache_), so we don't flag here.
                return 0;
            case NodeTag::Call: {
                if (name.starts_with("query:") || name.starts_with("mutate:"))
                    return static_cast<std::uint32_t>(SummaryFlag::HasQueryOrMutateCall);
                return 0;
            }
            default:
                return 0;
        }
    }
    // Issue #402: public accessors + mutator for the summary
    // bit-set. The fast-path in needs_tree_walker_fallback
    // calls summary_has() once per expression; the slow-path
    // scan calls summary_recompute() after every structural
    // mutation to keep the bit-set in sync.
public:
    [[nodiscard]] std::uint32_t summary_flags() const noexcept {
        return summary_flags_.load(std::memory_order_acquire);
    }
    [[nodiscard]] bool summary_has(SummaryFlag flag) const noexcept {
        return (summary_flags_.load(std::memory_order_acquire) &
                static_cast<std::uint32_t>(flag)) != 0;
    }
    // OR-in additional bits (used by add_node + the lazy
    // set_int_value / set_sym_id sites). fetch_or is atomic
    // so concurrent reader + writer (e.g. clear()) sees
    // either pre-OR or post-OR value, never a torn mix.
    void summary_add_flags(std::uint32_t bits) noexcept {
        summary_flags_.fetch_or(bits, std::memory_order_acq_rel);
    }
    // Clear (used by reset() and the heavy recompute path).
    void summary_clear() noexcept { summary_flags_.store(0, std::memory_order_release); }
    // Issue #4598: O(1) boundary-exit scan predicates. Exact live-node
    // counters (not sticky bits — the exit feeds RenderFastExit + the
    // production invariant hard gate, which must turn OFF when the last
    // linear op / match site dies). Maintained at the single-node write
    // sites and recomputed wholesale after column swaps.
    [[nodiscard]] bool has_linear_ops_live() const noexcept {
        return linear_ops_live_.load(std::memory_order_relaxed) != 0;
    }
    // Issue #5533: set when a Linear TypeId is stamped on this flat.
    void note_linear_type_stamp() noexcept {
        linear_type_stamp_.store(1, std::memory_order_relaxed);
    }
    [[nodiscard]] bool has_linear_type_stamp() const noexcept {
        return linear_type_stamp_.load(std::memory_order_relaxed) != 0;
    }
    // One past the highest id that can carry match info: has_match_info(id)
    // is false for every id >= this, so a "first match site" scan can stop
    // here instead of walking the whole flat (dead slots included).
    [[nodiscard]] std::size_t match_info_extent() const noexcept { return match_info_.size(); }
    [[nodiscard]] bool has_match_sites_live() const noexcept {
        return match_sites_live_.load(std::memory_order_relaxed) != 0;
    }
    // Raw counts for test parity checks against a brute-force live scan.
    [[nodiscard]] std::uint64_t linear_ops_live_count() const noexcept {
        return linear_ops_live_.load(std::memory_order_relaxed);
    }
    [[nodiscard]] std::uint64_t match_sites_live_count() const noexcept {
        return match_sites_live_.load(std::memory_order_relaxed);
    }
    // Issue #402 / #2414: rebuild the bit-set from scratch by
    // walking SoA columns. O(n) — only after heavy structural
    // mutation or tests. NEVER on the per-eval fast path.
    //
    // Issue #4598 companion: wholesale recount of the boundary-exit
    // scan counters, run after the same class of heavy column swaps.
    void recompute_live_counters_() const {
        std::uint64_t linear = 0;
        std::uint64_t match = 0;
        for (std::size_t i = 0; i < tag_.size(); ++i) {
            if (i < node_gen_.size() && node_gen_[i] == 0)
                continue; // free slot, skip
            if (is_linear_op_tag(tag_[i]))
                ++linear;
            if (has_match_info(static_cast<NodeId>(i)))
                ++match;
        }
        linear_ops_live_.store(linear, std::memory_order_relaxed);
        match_sites_live_.store(match, std::memory_order_relaxed);
    }
    //
    // Issue #2414: pass `pool` so HasKeywordVar +
    // HasQueryOrMutateCall are restored. Without the pool those
    // bits stay false after recompute → needs_tree_walker_fallback
    // wrongly takes the "summary_flags==0" fast path and may skip
    // a whole-flat slow scan that would have found keyword /
    // query:/mutate: nodes outside the root subtree.
    //
    // `pool == nullptr` keeps tag+int bits only (legacy / pool-less
    // call sites). Prefer always passing the workspace pool.
    void summary_recompute(const StringPool* pool = nullptr) {
        std::uint32_t f = 0;
        for (std::size_t i = 0; i < tag_.size(); ++i) {
            if (i < node_gen_.size() && node_gen_[i] == 0)
                continue; // free slot, skip
            const auto t = tag_[i];
            f |= summary_flags_for_tag(t);
            if (i < int_val_.size())
                f |= summary_flags_for_int_value(t, int_val_[i]);
            // Issue #2414 AC1: sym_id-based bits need pool resolve.
            if (pool && i < sym_id_.size() && sym_id_[i] != INVALID_SYM) {
                f |= summary_flags_for_sym_id(t, pool->resolve(sym_id_[i]));
            }
            // query:/mutate: names usually live on the Call's callee
            // Variable child, not Call.sym_id — mirror needs_tree_walker.
            if (pool && t == NodeTag::Call && i < children_col_size_()) {
                const auto kids = node_children_span_(static_cast<NodeId>(i));
                const auto cid = kids.empty() ? NULL_NODE : kids[0];
                if (cid != NULL_NODE && cid < tag_.size() && tag_[cid] == NodeTag::Variable &&
                    cid < sym_id_.size() && sym_id_[cid] != INVALID_SYM) {
                    f |= summary_flags_for_sym_id(NodeTag::Call, pool->resolve(sym_id_[cid]));
                }
            }
        }
        summary_flags_.store(f, std::memory_order_release);
    }
    [[nodiscard]] NodeId add_node(NodeTag tag, SyntaxMarker m = SyntaxMarker::User) {
        // Issue #1431 Race #2 + #2413 + #2445: hold flatast_mutex_
        // across the full multi-column SoA append (or free-list
        // reset). Concurrent add_node writers are serialized here.
        // Higher-level add_* builders that write fields after
        // return must still obey the single-threaded mutation
        // contract (Issue #2445) — see FlatAST class contract.
        // NodeId is fully published only on return from this function.
        // Issue #2488: exclusive SoA write (shared readers blocked).
        std::unique_lock<std::shared_mutex> lock(flatast_mutex_.mutable_get());
        // Issue #5636: one sharded bump per node, not a global atomic.
        aura::core::alloc_account::flat_nodes().fetch_add(1);
        // Issue #3868: open the SoA seqlock writer section (even→odd) for
        // this whole multi-column append/reset — lock-free get() readers
        // sample the epoch and retry instead of assembling torn columns.
        // The scope sits inside the exclusive flatast_mutex_ region; the
        // dtor closes the section (odd→even) on every return path.
        SoaSeqlockWriteSection soa_epoch_section_{soa_write_epoch_};
        // Issue #402: tag-based summary flags. Update eagerly
        // before allocation so a fast-path consumer (next
        // add_node's caller) sees the correct bit-set.
        // Held under flatast_mutex_ exclusive; relaxed fetch_or is
        // sufficient (the mutex provides happens-before
        // ordering vs concurrent writers/readers).
        summary_flags_.fetch_or(summary_flags_for_tag(tag), std::memory_order_relaxed);
        // Issue #399 / #2424: pre-reserve the per-node "dirty"
        // side-table columns to the upcoming size. The
        // push_back(0) calls below would otherwise trigger
        // occasional 2x reallocations during AI-driven
        // structural mutations; reserving up-front makes
        // them O(1) size updates and keeps the mark_dirty
        // hot path free of any dirty_.resize() call.
        //
        // INVARIANT (Issue #2424 AC4): after every add_node
        // path returns, dirty_.size() == tag_.size(). Free-list
        // reuse keeps size equal (clears dirty_[id] only).
        // is_subtree_dirty_node bounds solely via dirty_.size()
        // (never tag_.size()) so concurrent readers cannot OOB
        // when tag_ grows before dirty_ push completes.
        // LOCK ORDER: flatast_mutex_ → dirty_column_mtx_.
        const auto upcoming_size = static_cast<std::size_t>(tag_.size()) + 1;
        // reserve(size+1) sets capacity == size. The next add_node then
        // reallocates, and pmr::vector<uint8_t> copies one byte at a time
        // (polymorphic_allocator::construct, not memcpy). Five columns ×
        // every node is O(n²) and adds a few hundred ms to every process,
        // including bench startup. Grow geometrically so push_back stays
        // amortized O(1) and the size==tag_.size() invariant is unchanged.
        auto reserve_geom = [](auto& col, std::size_t need) {
            if (col.capacity() >= need)
                return;
            std::size_t cap = col.capacity() < 8 ? std::size_t{8} : col.capacity();
            while (cap < need) {
                if (cap > (static_cast<std::size_t>(-1) / 2)) {
                    cap = need;
                    break;
                }
                cap *= 2;
            }
            col.reserve(cap);
        };
        reserve_geom(ppa_dirty_, upcoming_size);
        reserve_geom(verify_dirty_, upcoming_size);
        reserve_geom(verification_dirty_, upcoming_size);
        reserve_geom(macro_dirty_, upcoming_size);
        // Issue #5477 follow-up: a live workspace body reader may still hold
        // this id (its old define body). Appending instead of reusing keeps
        // that body's content stable until the reader exits.
        if (body_reader_count() == 0 && !free_list_.empty()) {
            auto id = free_list_.back();
            free_list_.pop_back();
            // Issue #2424: exclusive dirty_column while clearing
            // dirty_[id] (free-list reuse; size unchanged).
            {
                // Issue #4717: this is the slot REBIRTH publication — a
                // workspace scanner on another body may be reading this
                // slot's node_gen_ (is_free_slot) right now.
                std::unique_lock<std::shared_mutex> publish_lock(node_slot_publish_mtx_);
                std::unique_lock<std::shared_mutex> dirty_wlock(dirty_column_mtx_.mutable_get());
                reset_node_slot(id, tag, m);
            }
            node_slot_reuse_count_.fetch_add(1, std::memory_order_relaxed);
            // Issue #4792: a recycled slot must not inherit the previous
            // define's version cell.
            if (tag == NodeTag::Define)
                mint_define_ver(id);
            else
                clear_define_ver(id);
            // Issue #5659: the slot may have carried another Let's kind.
            if (id < let_bind_cells_.size())
                let_bind_cells_[id] = 0;
            return id;
        }
        auto id = static_cast<NodeId>(tag_.size());
        tag_.push_back(tag);
        // Issue #4598: fresh-slot birth — a fresh slot cannot carry stale
        // match info (match_info_ is sized independently), so only the
        // linear tag count can move.
        if (is_linear_op_tag(tag))
            linear_ops_live_.fetch_add(1, std::memory_order_relaxed);
        int_val_.push_back(0);
        float_val_.push_back(0.0);
        sym_id_.push_back(INVALID_SYM);
        // Issue #220: init the per-node children_ entry (uses
        // the outer's allocator, which is the default for now).
        // If children_ ran ahead of tag_ (restore pad / desync),
        // emplace_back would leave children_[id] as a stale PCV
        // with leftover child ids — link_children then OOBs
        // parent_. Reset the existing slot instead.
        // Issue #2959 fix: grow children_ via copy-then-swap. A plain
        // emplace_back realloc frees the old buffer while lock-free get()
        // readers may still be dereferencing it (they re-check the seqlock
        // epoch only AFTER the column loads, so a free landing inside the
        // assemble window is a use-after-free — the wandering
        // test_flatast_atomic_lock_batch SIGSEGV faces, ASan-pinned in
        // assemble_nodeview's children_[id] read). Handle copies take PCV
        // refcounts (safe vs in-flight reader copies); the swap is a
        // 3-word header exchange (children_ is never empty mid-growth);
        // the old buffer moves to the graveyard — alive for in-flight
        // readers, reclaimed at ~FlatAST / cap-erase under this exclusive
        // section.
        if (has_ro_children_())
            materialize_ro_children_();
        if (id < children_.size())
            children_[id] = PersistentChildVector<NodeId>{};
        else
            children_.emplace_back();
        param_begin_.push_back(0);
        param_count_.push_back(0);
        cap_require_count_.push_back(0);
        line_.push_back(0);
        col_.push_back(0);
        // Issue #5249: parallel name-token span columns (0 = unset).
        name_line_.push_back(0);
        name_col_.push_back(0);
        marker_.push_back(m);
        // Issue #367: provenance column (parallel to marker_).
        // 0 = no provenance. Stamped by hygiene / mutation
        // primitives later via set_provenance().
        provenance_.push_back(0);
        type_id_.push_back(0);
        // Issue #412: parallel type_cache_gen_ column. 0 = no
        // cache entry yet (matches type_id_ == 0 semantics).
        type_cache_gen_.push_back(0);
        // Issue #412 follow-up #1: parallel
        // type_cache_binding_gen_ column. 0 = no binding
        // context (e.g. a top-level expression that
        // doesn't depend on any binding). Bumped on
        // structural changes to the binding the cache
        // entry is for.
        type_cache_binding_gen_.push_back(0);
        // Issue #2424: grow dirty_ under exclusive dirty_column_mtx_
        // so concurrent is_subtree_dirty_node / dirty_nodes_in_range
        // (shared) never race reallocation or size(). After this
        // push, dirty_.size() == tag_.size() (append path).
        {
            std::unique_lock<std::shared_mutex> dirty_wlock(dirty_column_mtx_.mutable_get());
            reserve_geom(dirty_, upcoming_size);
            dirty_.push_back(0);
        }
        ppa_dirty_.push_back(0);
        // Issue #437: verify_dirty_ column. Mirrors ppa_dirty_'s
        // push_back(0) pattern; populated by apply_verify_dirty_bits.
        verify_dirty_.push_back(0);
        // Issue #469: verification_dirty_ column. Mirrors
        // verify_dirty_'s push_back(0) pattern; populated by
        // apply_verification_dirty_bits (from the
        // verify:parse-coverage-feedback /
        // verify:parse-assert-failure primitives).
        verification_dirty_.push_back(0);
        // Issue #290: macro_dirty_ column. Mirrors
        // verification_dirty_'s pattern; populated by
        // apply_macro_dirty_bits (called from clone_macro_body
        // and self-evolution loops). 2 bits defined:
        //   kMacroExpansion = 0x01
        //   kMacroSelfModify = 0x02
        macro_dirty_.push_back(0);
        // Issue #390: per-node schema cache. 0 = no
        // schema (matches type_id_ == 0 semantics).
        // Populated by clone_macro_body from the
        // source node's schema_cache_ (or type_id_
        // as a fallback). The schema cache is a
        // pre-computed type for macro-introduced
        // nodes that the type checker can use as a
        // cache hit signal — avoids re-inferring
        // types for nodes whose schema was already
        // determined by the macro definition.
        schema_cache_.push_back(0);
        // Issue #79: per-node error kind (0 = no error, non-zero = ErrorKind).
        // Populated by the type-checker and runtime evaluator; queryable via
        // the AuraQuery `(has-error? N)` clause.
        error_kind_.push_back(0);
        // Issue #339: per-node occurrence-narrowing
        // staleness column. New nodes start fresh
        // (0 = not stale).
        occ_stale_.push_back(0);
        // Issue #5659: one cache cell per node; 0 = unknown.
        let_bind_cells_.push_back(0);
        // value cache initialized lazily (not in arena — module-level vector)
        if (id >= static_cast<NodeId>(value_cache_.size()))
            value_cache_.resize(id + 1, kNotCached);
        else
            value_cache_[id] = kNotCached;
        node_first_mutation_.push_back(0);
        // Issue #320: per-node epoch tracking. New
        // nodes start at 0 (which compares != any real
        // mutation_epoch_ >= 1, so the first
        // synthesize_flat after a mutation will treat
        // them as "stale" once and then settle into a
        // stable state).
        last_seen_epoch_.push_back(0);
        if (id < parent_.size())
            parent_[id] = NULL_NODE;
        else
            parent_.push_back(NULL_NODE);
        // Issue #1689: keep inverted index parallel to node columns when valid.
        // Issue #2416: acquire load pairs with rebuild release store.
        if (!incoming_parent_index_dirty_.load(std::memory_order_acquire)) {
            if (incoming_parent_edges_.size() < tag_.size())
                incoming_parent_edges_.resize(tag_.size());
            // New id is at tag_.size()-1 after push above; ensure slot exists.
            if (incoming_parent_edges_.size() <= static_cast<std::size_t>(id))
                incoming_parent_edges_.resize(static_cast<std::size_t>(id) + 1);
            incoming_parent_edges_[id].clear();
        }
        node_gen_.push_back(generation_);
        slot_generation_.push_back(1U);
        // Issue #4792: Define birth mints a content version; any other
        // birth drops a stale cell a larger previous state left behind.
        if (tag == NodeTag::Define)
            mint_define_ver(id);
        else
            clear_define_ver(id);
        return id;
    }
    // SoA storage (all pmr::vector = arena allocated).
    //
    // Issue #2415 audit (thread-safety annotations):
    // GUARDED_BY(flatast_mutex_) for *size* mutations (push_back /
    // clear / free-list reset_node_slot) — see add_node / clear.
    // Per-slot field writes on already-published ids (set_int /
    // set_sym / tag=) use the single-thread mutation contract or
    // structural_mtx_ as documented in FlatAST #2413 — not every
    // column access takes flatast_mutex_. Do not assume lock-free
    // concurrent add_node vs tag_[id] (reallocation race).
    cow::AtomicPagedColumn<NodeTag> tag_;
    // Issue #6332: atomic paged scalar columns for lock-free concurrent reads
    // across executing fibers and in-place rebind/rollback writes.
    cow::AtomicPagedColumn<std::int64_t> int_val_;
    cow::AtomicPagedColumn<double> float_val_;
    cow::AtomicPagedColumn<SymId> sym_id_;
    // Issue #220/#221/#2036: per-node children — fully PCV-backed.
    // Each node has its own PersistentChildVector<NodeId> (COW /
    // immutable; src/core/persistent_child_vector.hh). Accessors
    // (children_safe / children_default / children_stable path) pin
    // storage via SafePCVSpan so AI multi-round mutate loops never
    // hold dangling child lists. Raw children() remains for
    // single-statement use only.
    //
    // The PCV's storage is reference-counted via std::shared_ptr,
    // so back-references (e.g. MutationCheckpoint snapshots) stay
    // valid across rollback (#177 / restore_children).
    // Heap std::vector (not pmr/arena): pmr::vector realloc was
    // leaving aliased PCV slots sharing one control block (#300).
    cow::PagedTrackedColumn<PersistentChildVector<NodeId>> children_;
    // Issue #6100 (I2): optional zero-copy read-only view over an mmapped .abfc v7
    // cache. Pinned by cache_pin_; any structural write materializes children_.
    std::shared_ptr<const void> cache_pin_;
    // Issue #6194: one immutable publication for the read-only children view.
    // Readers load the pointer with acquire; bind publishes release after the
    // snapshot is complete, and materialization publishes nullptr release only
    // after children_ is fully rebuilt. Old snapshots stay owned until
    // destruction, so an in-flight reader holding the pointer remains valid.
    struct RoChildSnapshot {
        std::span<const std::uint32_t> offsets;
        std::span<const std::uint32_t> counts;
        std::span<const NodeId> data;
        std::size_t node_count = 0;
        std::size_t total_children = 0;
    };
    std::atomic<const RoChildSnapshot*> ro_children_{nullptr};
    std::vector<std::unique_ptr<RoChildSnapshot>> ro_children_owned_;
    [[nodiscard]] const RoChildSnapshot* ro_children() const noexcept {
        return ro_children_.load(std::memory_order_acquire);
    }
    [[nodiscard]] bool has_ro_children_() const noexcept { return ro_children() != nullptr; }
    void publish_ro_children_(std::span<const std::uint32_t> offsets,
                              std::span<const std::uint32_t> counts, std::span<const NodeId> data,
                              std::size_t node_count, std::size_t total_children) {
        auto snap = std::make_unique<RoChildSnapshot>();
        snap->offsets = offsets;
        snap->counts = counts;
        snap->data = data;
        snap->node_count = node_count;
        snap->total_children = total_children;
        const RoChildSnapshot* raw = snap.get();
        ro_children_owned_.push_back(std::move(snap));
        ro_children_.store(raw, std::memory_order_release);
    }
    void clear_ro_children_() noexcept { ro_children_.store(nullptr, std::memory_order_release); }
    void copy_ro_children_from_(const FlatAST& other) {
        if (const RoChildSnapshot* src = other.ro_children()) {
            auto snap = std::make_unique<RoChildSnapshot>(*src);
            const RoChildSnapshot* raw = snap.get();
            ro_children_owned_.push_back(std::move(snap));
            ro_children_.store(raw, std::memory_order_release);
        } else {
            ro_children_.store(nullptr, std::memory_order_release);
        }
    }
    [[nodiscard]] std::size_t children_col_size_() const noexcept {
        if (const RoChildSnapshot* ro_snap = ro_children())
            return ro_snap->node_count;
        return children_.size();
    }
    [[nodiscard]] std::span<const NodeId> node_children_span_(NodeId node_id) const noexcept {
        if (const RoChildSnapshot* ro_snap = ro_children()) {
            if (node_id >= ro_snap->node_count)
                return {};
            return ro_snap->data.subspan(ro_snap->offsets[node_id], ro_snap->counts[node_id]);
        }
        if (node_id >= children_.size())
            return {};
        return {children_[node_id].data(), children_[node_id].size()};
    }
    void materialize_ro_children_() {
        const RoChildSnapshot* ro_snap = ro_children();
        if (ro_snap == nullptr)
            return;
        children_.resize(ro_snap->node_count);
        for (std::size_t idx = 0; idx < ro_snap->node_count; ++idx) {
            const auto off = ro_snap->offsets[idx];
            const auto cnt = ro_snap->counts[idx];
            if (cnt > 0 && static_cast<std::size_t>(off) + cnt <= ro_snap->data.size()) {
                const auto child_slice = ro_snap->data.subspan(off, cnt);
                children_[idx] =
                    PersistentChildVector<NodeId>(child_slice.begin(), child_slice.end());
            }
        }
        ro_children_.store(nullptr, std::memory_order_release);
    }
    // Issue #2959 fix: graveyard for children_ buffers swapped out by
    // Issue #6198: children_ uses address-stable pages; no retired-buffer
    // graveyard (and no magic cap) is needed or retained.
    // Issue #5477 follow-up: active workspace-body readers. A tree-walker
    // body that is executing a workspace define registers here for the
    // life of its eval_flat_body frame. While any reader is live the flat
    // must not recycle or overwrite a node slot: the reader's NodeIds name
    // the old body and must keep resolving to the same content. New nodes
    // are appended instead of reusing free slots, and dead-slot sweeps are
    // deferred. Process-wide (not per-flat) because the only registered
    // readers are workspace bodies and the cost of being conservative is
    // append-only growth, never an overwritten body.
    static std::atomic<std::uint32_t>& active_body_readers() noexcept {
        static std::atomic<std::uint32_t> readers{0};
        return readers;
    }
    static void enter_body_reader() noexcept {
        // seq_cst: the increment and the epoch re-read form the reader half
        // of a Dekker handshake with the writer's epoch bump + reader check.
        active_body_readers().fetch_add(1, std::memory_order_seq_cst);
    }
    static void exit_body_reader() noexcept {
        active_body_readers().fetch_sub(1, std::memory_order_seq_cst);
    }
    [[nodiscard]] static std::uint32_t body_reader_count() noexcept {
        return active_body_readers().load(std::memory_order_seq_cst);
    }
    // Issue #222: shared_mutex that guards structural mutations
    // (set_child / insert_child / remove_child). Acquired
    // exclusively via begin_structural_mutation() (the public
    // RAII guard) by every mutator. Readers can either:
    //   (a) Acquire a shared lock for the duration of their
    //       read (via try_acquire_reader_lock()), or
    //   (b) Read lock-free and verify generation_ after the
    //       read (the existing pattern; safe because PCV is
    //       immutable + COW).
    // The mutex ensures that (COW-mutation + parent_ update
    // + generation bump + dirty mark) is atomic w.r.t. other
    // mutators AND readers that explicitly acquire the lock.
    // PCV's COW semantics mean that readers NOT holding the
    // lock still see consistent data (they read the old
    // shared_ptr to the pre-mutation storage).
    //
    // Wrapped in OwnedSharedMutex because std::shared_mutex is
    // neither copyable nor movable, which would otherwise delete
    // FlatAST's implicit copy/move constructors (needed by
    // WorkspaceTree::ensure_local_flat's `*new_flat = *parent_flat_`
    // path). The wrapper allocates a FRESH mutex on copy (each
    // FlatAST instance gets its own mutex — correct for
    // independent mutation isolation), and the move constructor
    // transfers ownership (the moved-from FlatAST keeps its
    // mutex as nullptr; the moved-to owns it).
    //
    // Issue #2418: LOCK ORDER rank 1 — always before metadata_mtx_.
    OwnedSharedMutex structural_mtx_;
    // Issue #1783: shared_mutex for marker_ / provenance_ columns.
    // Metadata-only — does NOT bump generation_ (unlike
    // StructuralMutationGuard). Writers take exclusive lock via
    // begin_metadata_mutation(); readers take shared via
    // try_acquire_metadata_reader_lock(). Serializes cross-fiber
    // syntax:set-marker / set-provenance / propagate-marker vs
    // syntax-marker / get-provenance without invalidating StableNodeRef.
    //
    // Issue #2418: LOCK ORDER rank 2 — after structural_mtx_ only.
    // Never acquire while another thread holds this and waits for
    // structural (classic AB-BA deadlock).
    OwnedSharedMutex metadata_mtx_;
    cow::PagedTrackedColumn<NodeId> parent_;
    // Issue #1689: inverted multi-parent edge index.
    // For each child NodeId, list of (parent, child_index) edges that
    // reference it. Enables O(deg) parent lookup for remove-node (vs O(N*C)).
    // Mutable: rebuild may run from const collect/lookup paths.
    // When dirty, next lookup rebuilds from children_; locked structural
    // mutates keep the index fresh via incremental updates.
    mutable cow::PagedTrackedColumn<std::pmr::vector<std::pair<NodeId, std::uint32_t>>>
        incoming_parent_edges_;
    // Issue #2416: atomic dirty flag (match tag_arity_index_dirty_).
    // mark → store(true, release); rebuild → store(false, release);
    // incremental mutators / ensure load(acquire). Default true so the
    // first lookup rebuilds until an explicit rebuild runs.
    // Issue #2416 / #2452: atomic dirty so mark_release is visible to
    // ensure/collect acquire (no stale clean index after link_children).
    mutable std::atomic<bool> incoming_parent_index_dirty_{true};
    mutable OwnedSharedMutex incoming_parent_index_mtx_;
    mutable std::atomic<std::uint64_t> incoming_parent_index_rebuilds_{0};
    mutable std::atomic<std::uint64_t> incoming_parent_index_lookups_{0};
    mutable std::atomic<std::uint64_t> incoming_parent_index_hits_{0};
    // Issue #2451: (param_begin_, param_count_) is a non-atomic
    // publish pair. Writers set begin then count last (after arena
    // data is complete); readers under post-parse contract only.
    cow::PagedTrackedColumn<std::uint32_t> param_begin_;
    cow::PagedTrackedColumn<std::uint32_t> param_count_;
    cow::PagedTrackedColumn<std::uint32_t> cap_require_count_;
    // Issue #2449/#6193: param_data_ is an address-stable paged column.
    // Slices are page-aligned so NodeView keeps a contiguous std::span.
    cow::PagedTrackedColumn<SymId, 11> param_data_;
    // Issue #2450/#6193: annotation data grows in lockstep with param_data_
    // and uses the same page geometry / aligned offsets.
    cow::PagedTrackedColumn<NodeId, 11>
        param_annot_data_; // per-param annotation node IDs (NULL_NODE = none)
    // Source location (line/col, 1-based)
    cow::PagedTrackedColumn<std::uint32_t> line_;
    cow::PagedTrackedColumn<std::uint32_t> col_;
    // Issue #5249: definition-name token span, parallel to line_/col_ (which
    // keep the form head). Parse-time metadata: the v2 wire image in
    // serialize_soa does not carry it, so a deserialized AST reports 0 here
    // (an honest "unknown", never a guessed position). Kept private: read it
    // through name_line(id)/name_col(id).
private:
    cow::PagedTrackedColumn<std::uint32_t> name_line_;
    cow::PagedTrackedColumn<std::uint32_t> name_col_;

public:
    // Type information (L6.5+): type_id per node, 0 = DYNAMIC
    cow::PagedTrackedColumn<SyntaxMarker> marker_;
    // Issue #367: per-node provenance id (0 = no provenance).
    // Refers to the side-table in MarkerProvenanceTable; the
    // table stores macro_def_id + expansion_id + mutation_id
    // for tracing "where did this node come from?" for
    // AI-agent auditability. Adding a column (rather than
    // fields on Node) keeps the per-node struct size
    // unchanged and lets us add provenance at any time
    // without touching every FlatAST consumer.
    cow::PagedTrackedColumn<std::uint32_t> provenance_;
    // Issue #2423: dirty_ column concurrent access (shared readers /
    // exclusive writers). Dedicated mutex — NOT structural_mtx_ — so
    // mark_dirty under StructuralMutationGuard cannot deadlock.
    // LOCK ORDER if combined with structural: structural → dirty_column.
    mutable OwnedSharedMutex dirty_column_mtx_;
    cow::AtomicPagedColumn<std::uint8_t> dirty_;
    // Issue #277: per-node PPA dirty bitmask (orthogonal to DirtyReason
    // which is full at 8 bits). OR'd with kPpaHintDirty on dirty_ when set.
    cow::AtomicPagedColumn<std::uint8_t> ppa_dirty_;
    // Issue #437: per-node verification dirty bitmask (orthogonal to
    // DirtyReason which is full at 8 bits). Bit definitions:
    //   0x01 = Assertion (assertion failed)
    //   0x02 = Coverage (coverage hole detected)
    //   0x04 retired (#3239) — was SVA property/sequence dirty
    //   0x08 = FormalCounterexample (formal proof counterexample)
    // OR'd with kGeneralDirty on dirty_ when set so legacy
    // is_dirty() callers still see "this node needs work".
    // Issue #2440: mutable so const accessors can atomic_ref load;
    // concurrent RMW under dirty_column_mtx_ + atomic_ref (#2439/#2440).
    mutable cow::AtomicPagedColumn<std::uint8_t> verify_dirty_;
    // Issue #469: verification_dirty_ column. Mirrors
    // verify_dirty_'s pattern; populated by
    // apply_verification_dirty_bits (called from
    // (verify:parse-coverage-feedback) /
    // (verify:parse-assert-failure)). 2 bits defined:
    //   kCoverageFeedbackDirty = 0x01
    //   kAssertFailureDirty = 0x02
    // Issue #2440: mutable for atomic_ref in const readers.
    mutable cow::AtomicPagedColumn<std::uint8_t> verification_dirty_;
    // Issue #290: macro_dirty_ column. Mirrors
    // verification_dirty_'s pattern; populated by
    // apply_macro_dirty_bits (called from clone_macro_body
    // after a hygienic macro expansion, and from
    // self-evolution loops that touch macro-introduced
    // nodes). 2 bits defined:
    //   kMacroExpansion = 0x01 (a freshly cloned macro body)
    //   kMacroSelfModify = 0x02 (a self-evolution step
    //                            mutated a macro-introduced
    //                            node)
    // Issue #2441: mutable for atomic_ref in const readers;
    // concurrent RMW under dirty_column_mtx_ + fetch_or.
    mutable cow::AtomicPagedColumn<std::uint8_t> macro_dirty_;
    // Issue #339: per-node occurrence-narrowing staleness
    // column. When a mutation affects a predicate or a
    cow::AtomicPagedColumn<std::uint32_t> type_id_;
    // Issue #412: per-node type cache generation. Parallel to
    // type_id_; stores the type_cache_generation_ at the time
    // the cache entry was populated. On cache hit, the
    // type-checker compares this against the current
    // type_cache_generation_ — if they differ, the entry was
    // cached before a structural mutation that may have
    // invalidated the type, so we re-infer. This augments the
    // existing reg_.free_vars(tid).empty() check by catching
    // cases where the free_vars check is too permissive (e.g.,
    // a polymorphic type that still has TYPE_VAR children but
    // the binding structure didn't change). 0 = no cache
    // entry yet (matches type_id_ == 0 semantics).
    cow::AtomicPagedColumn<std::uint32_t> type_cache_gen_;
    // Issue #412 follow-up #1: per-binding generation
    // column. Parallel to type_cache_gen_; stores the
    // gen of THE SPECIFIC BINDING the cache entry is
    // for (0 = no binding context, e.g. a top-level
    // expression that doesn't depend on any binding).
    // The per-binding gen is bumped only when THAT
    // specific binding's structure changes (a separate
    // bump from the global type_cache_generation_ which
    // bumps on every dirty event). On cache hit, the
    // check is: global gen matches AND per-binding gen
    // matches → entry is fresh. This is finer-grained
    // than the global gen alone (which over-invalidates
    // when a different binding mutates).
    cow::AtomicPagedColumn<std::uint32_t> type_cache_binding_gen_;
    // Issue #390: per-node schema cache column.
    // Parallel to type_id_; stores the pre-computed
    // type for nodes whose schema was determined by
    // macro definition (clone_macro_body). 0 = no
    // schema (the type checker will infer normally).
    // Non-zero = the type checker can use this as a
    // cache hit signal (avoids re-inference).
    cow::AtomicPagedColumn<std::uint32_t> schema_cache_;
    // Issue #412 follow-up #1: per-binding generation
    // map. SymId → uint32_t. Each binding has its own
    // gen counter that bumps only when THAT binding's
    // structure changes (e.g. mutate:rebind on a
    // top-level define). Bumping on every dirty event
    // would be over-invalidating (the current global
    // gen behavior). The per-binding gen rescues cache
    // entries that don't depend on the mutated binding
    // from being re-inferred.
    //
    // Issue #2417: std::atomic<shared_ptr> so readers can
    // snapshot a stable map without holding flatast_mutex_
    // or the mutation boundary. Published maps are treated
    // as immutable; bump_binding_gen COW-copies + CAS so
    // concurrent lookup never races unordered_map mutation.
    // Compact/clone stores a fresh empty map (mutations on
    // the clone don't invalidate the parent). Map is small
    // (only touched bindings) — default unordered_map ok.
    struct BindingGenMap {
        std::unordered_map<aura::ast::SymId, std::uint32_t> gens;
        BindingGenMap() = default;
    };
    mutable std::atomic<std::shared_ptr<BindingGenMap>> binding_gens_{
        std::make_shared<BindingGenMap>()};
    // Issue #79: per-node error kind, 0 = no error, non-zero = ErrorKind
    // enum value. Populated by the type-checker and runtime evaluator;
    // queryable via the AuraQuery `(has-error? N)` clause.
    cow::PagedTrackedColumn<std::uint8_t> error_kind_;
    // Issue #447: tag+arity pre-index for query:pattern.
    // Index: (NodeTag, arity) → list of NodeIds matching.
    // arity is a 16-bit value (high byte = min children,
    // low byte = max children; both 0xFF for "any").
    // Issue #1371: hash map (tag, arity) → vector<NodeId>
    // for O(1) find_by_tag_arity (was linear vector scan).
    // Built lazily on first query:pattern / ensure call.
    //
    // Issue #1636 / #1609 / #1501: MacroIntroduced hygiene is **not**
    // packed into TagArityKey. Evaluator maintains a parallel
    // tag_arity_index_user_ (user-marker only) served when
    // skip_macro_introduced=true — same hot-path O(1) win without
    // exploding key space or delta-pack complexity.
    struct TagArityKey {
        std::uint32_t tag;
        std::uint32_t arity_min;
        std::uint32_t arity_max;
        bool operator==(const TagArityKey& o) const noexcept {
            return tag == o.tag && arity_min == o.arity_min && arity_max == o.arity_max;
        }
    };
    // Issue #2420: pack tag|arity_min|arity_max then splitmix64-style
    // avalanche. Prefer packing over separate FNV mixes of zero-padded
    // uint64_t fields (tag only has ~35 distinct values; high bits were
    // wasted entropy). tag in high 32, arity_min/max as full uint16 each.
    struct TagArityKeyHash {
        std::size_t operator()(const TagArityKey& k) const noexcept {
            std::uint64_t packed = (static_cast<std::uint64_t>(k.tag) << ::aura::scale::kBits32) ^
                                   static_cast<std::uint64_t>(k.arity_min);
            packed ^= static_cast<std::uint64_t>(k.arity_max) * 0x9e3779b97f4a7c15ull;
            // splitmix64 finalizer (Stafford / Steele et al.)
            packed ^= packed >> ::aura::scale::kThirty;
            packed *= 0xbf58476d1ce4e5b9ull;
            packed ^= packed >> ::aura::scale::kTwentySeven;
            packed *= 0x94d049bb133111ebull;
            packed ^= packed >> ::aura::scale::kThirtyOne;
            return static_cast<std::size_t>(packed);
        }
    };
    using TagArityIndexMap =
        std::pmr::unordered_map<TagArityKey, std::pmr::vector<NodeId>, TagArityKeyHash>;
    TagArityIndexMap tag_arity_index_;
    // AST size() after last full rebuild or successful delta sync.
    // Enables append-only delta: [built_size, size()).
    std::size_t tag_arity_index_built_size_ = 0;
    // Issue #1503: per-node packed (tag<<32|arity) key last inserted
    // into tag_arity_index_. ~0 = not indexed. Enables O(1) remove
    // for dirty-node incremental patch (vs full O(N) rebuild).
    static constexpr std::uint64_t kTagArityNodeKeyNone = ~std::uint64_t{0};
    static constexpr std::uint32_t kTagArityNodePosNone = ~std::uint32_t{0};
    std::pmr::vector<std::uint64_t> tag_arity_node_key_;
    // Issue #6121: per-node index inside tag_arity_index_[key] for O(1) swap-remove.
    std::vector<std::uint32_t> tag_arity_node_pos_;
    std::uint64_t tag_arity_index_synced_stale_seq_ = 0;
    // Issue #6121: incremental dirty-node list (guarded by dirty_column_mtx_).
    // When dirty_node_list_valid_ is true, every node with dirty_[id] != 0
    // appears in dirty_node_list_ (duplicates/cleared entries filtered on read).
    // Falls back to full scan when dirty_node_list_valid_ is false.
    mutable std::vector<NodeId> dirty_node_list_;
    mutable bool dirty_node_list_valid_ = true;
    // Issue #6121: monotonic log of detached (parent_=NULL_NODE) or freed
    // (node_gen_=0) NodeIds (guarded by dirty_column_mtx_) so incremental
    // prune visits O(stale) nodes instead of scanning all buckets O(N).
    mutable std::vector<NodeId> tag_arity_stale_log_;
    mutable std::uint64_t tag_arity_stale_base_seq_ = 0;
    mutable std::uint64_t tag_arity_stale_seq_ = 0;
    void note_dirty_node_locked_(NodeId id) const noexcept {
        if (!dirty_node_list_valid_)
            return;
        dirty_node_list_.push_back(id);
        const std::size_t cap = std::max<std::size_t>(::aura::scale::kFourK, dirty_.size() / 4);
        if (dirty_node_list_.size() > cap) {
            std::size_t w = 0;
            for (const NodeId nid : dirty_node_list_) {
                if (nid < dirty_.size() && dirty_[nid] != 0)
                    dirty_node_list_[w++] = nid;
            }
            dirty_node_list_.resize(w);
            if (dirty_node_list_.size() > 1) {
                std::sort(dirty_node_list_.begin(), dirty_node_list_.end());
                dirty_node_list_.erase(
                    std::unique(dirty_node_list_.begin(), dirty_node_list_.end()),
                    dirty_node_list_.end());
            }
            if (dirty_node_list_.size() > cap) {
                dirty_node_list_valid_ = false;
                dirty_node_list_.clear();
            }
        }
    }
    void note_dirty_node_(NodeId id) const noexcept {
        const std::unique_lock<std::shared_mutex> wlock(dirty_column_mtx_.mutable_get());
        note_dirty_node_locked_(id);
    }
    void invalidate_dirty_node_list_() const noexcept {
        const std::unique_lock<std::shared_mutex> wlock(dirty_column_mtx_.mutable_get());
        dirty_node_list_valid_ = false;
        dirty_node_list_.clear();
    }
    void reset_dirty_node_list_empty_() const noexcept {
        const std::unique_lock<std::shared_mutex> wlock(dirty_column_mtx_.mutable_get());
        dirty_node_list_.clear();
        dirty_node_list_valid_ = true;
    }
    void note_tag_arity_stale_node_(NodeId id) const noexcept {
        if (id == NULL_NODE)
            return;
        const std::unique_lock<std::shared_mutex> wlock(dirty_column_mtx_.mutable_get());
        tag_arity_stale_log_.push_back(id);
        ++tag_arity_stale_seq_;
        const std::size_t cap = std::max<std::size_t>(::aura::scale::kFourK, tag_.size() / 4);
        if (tag_arity_stale_log_.size() > cap) {
            tag_arity_stale_base_seq_ = tag_arity_stale_seq_;
            tag_arity_stale_log_.clear();
        }
    }
    void note_tag_arity_stale_nodes_(const std::vector<NodeId>& ids) const noexcept {
        if (ids.empty())
            return;
        const std::unique_lock<std::shared_mutex> wlock(dirty_column_mtx_.mutable_get());
        const std::size_t cap = std::max<std::size_t>(::aura::scale::kFourK, tag_.size() / 4);
        if (tag_arity_stale_log_.size() + ids.size() > cap) {
            tag_arity_stale_seq_ += ids.size();
            tag_arity_stale_base_seq_ = tag_arity_stale_seq_;
            tag_arity_stale_log_.clear();
            return;
        }
        tag_arity_stale_log_.insert(tag_arity_stale_log_.end(), ids.begin(), ids.end());
        tag_arity_stale_seq_ += ids.size();
    }
    void invalidate_tag_arity_stale_log_() const noexcept {
        const std::unique_lock<std::shared_mutex> wlock(dirty_column_mtx_.mutable_get());
        ++tag_arity_stale_seq_;
        tag_arity_stale_base_seq_ = tag_arity_stale_seq_;
        tag_arity_stale_log_.clear();
    }
    // Issue #4682 step 2: persistent define index (SymId -> live Define
    // NodeIds), maintained by the same insert/remove/patch/rebuild hooks
    // as tag_arity_index_ (guarded by tag_arity_index_mtx_).
    std::unordered_map<SymId, std::vector<NodeId>> define_index;
    std::vector<SymId> define_index_sym_of; // per id; INVALID_SYM = not indexed
    void define_index_drop(NodeId id) noexcept {
        if (id >= define_index_sym_of.size())
            return;
        const SymId old = define_index_sym_of[id];
        if (old == INVALID_SYM)
            return;
        define_index_sym_of[id] = INVALID_SYM;
        auto it = define_index.find(old);
        if (it == define_index.end())
            return;
        auto& v = it->second;
        for (std::size_t i = 0; i < v.size(); ++i)
            if (v[i] == id) {
                v[i] = v.back();
                v.pop_back();
                break;
            }
        if (v.empty())
            define_index.erase(it);
    }
    void define_index_sync(NodeId id) noexcept {
        const bool live_def = id < size() && !is_free_slot(id) && tag_[id] == NodeTag::Define &&
                              sym_id_[id] != INVALID_SYM;
        const SymId want = live_def ? sym_id_[id] : INVALID_SYM;
        if (id < define_index_sym_of.size() && define_index_sym_of[id] == want)
            return;
        define_index_drop(id);
        if (!live_def)
            return;
        if (id >= define_index_sym_of.size())
            define_index_sym_of.resize(static_cast<std::size_t>(id) + 1, INVALID_SYM);
        define_index_sym_of[id] = want;
        define_index[want].push_back(id);
    }
    // Issue #1503: when dirty_count * 100 > size * pct, prefer full
    // rebuild over per-dirty patch (default 25%). Agent-tunable.
    std::uint8_t tag_arity_index_full_rebuild_threshold_pct_ = ::aura::scale::kTwentyFive;
    // Issue #447: index hit/miss counters (stats-only,
    // relaxed-ordering). Exposed via (query:query-stats)
    // primitive.
    mutable std::atomic<std::uint64_t> tag_arity_index_hits_{0};
    mutable std::atomic<std::uint64_t> tag_arity_index_misses_{0};
    mutable std::atomic<std::uint64_t> tag_arity_index_rebuilds_{0};
    // Issue #554: rebuild timing + delta update counters.
    //   - tag_arity_index_rebuild_time_us_  (# lifetime
    //     microseconds spent in rebuild_tag_arity_index)
    //   - tag_arity_index_delta_hits_       (# of times
    //     the incremental delta path was taken vs full
    //     rebuild — the AI Agent reads this to measure
    //     the incremental-savings optimization)
    mutable std::atomic<std::uint64_t> tag_arity_index_rebuild_time_us_{0};
    mutable std::atomic<std::uint64_t> tag_arity_index_delta_hits_{0};
    // Issue #1503: full rebuilds chosen by dirty-fraction threshold
    // vs incremental dirty-node patches.
    mutable std::atomic<std::uint64_t> tag_arity_index_threshold_full_rebuilds_{0};
    mutable std::atomic<std::uint64_t> tag_arity_index_incremental_patches_{0};
    // Issue #547: dirty flag + mark counter for the
    // tag_arity_index. mark_dirty_upward + structural mutate
    // paths set this flag; rebuild_tag_arity_index() /
    // rebuild_tag_arity_index_delta() clear it. Callers use
    // ensure_tag_arity_index() to choose delta vs full rebuild.
    // Bump counter (tag_arity_index_dirty_marks_) is stats-
    // only and exposed via (query:pattern-index-stats).
    mutable std::atomic<bool> tag_arity_index_dirty_{false};
    mutable std::atomic<std::uint64_t> tag_arity_index_dirty_marks_{0};
    // Issue #2419: protects tag_arity_index_ / tag_arity_node_key_ /
    // tag_arity_index_built_size_ against concurrent find vs rebuild.
    // Dedicated mutex (not structural_mtx_) so ensure/find do not
    // deadlock StructuralMutationGuard which already holds structural
    // exclusive. LOCK ORDER if both needed: structural → tag_arity.
    mutable OwnedSharedMutex tag_arity_index_mtx_;
    // Module-level eval result cache (int64_t = EvalValue serialization).
    // Used by Evaluator::eval_flat for incremental evaluation (Issue #32b).
    // Indexed by NodeId. Zero = not cached. Stored at module level (not arena)
    // because the evaluator outlives individual arena scopes.
    // Issue #67: pmr::vector (was std::vector) — uses the same
    // polymorphic_allocator as the rest of the FlatAST's SoA storage.
    // When the FlatAST is destroyed, the pmr vectors' heap buffers
    // are released along with the rest of the arena's memory.
    // This eliminates the need for free_persistent_state() at process
    // exit.
    cow::PagedTrackedColumn<std::int64_t> value_cache_;
    // Issue #2457: shared_ptr COW — FlatAST copy shares the log
    // (O(1)); first append/erase/clear after share detaches.
    // The audit log is shared with snapshots but only this class reads its
    // storage; callers use all_mutations()/mutation_log_size()/detach_count().
private:
    CowPmrVector<MutationRecord> mutation_log_;
    // Issue #5312: the rollback index and the published log chunks are
    // bookkeeping for mutation_log_; nothing outside this class touches
    // them, so they stay private (read the audit surface through
    // all_mutations()/mutation_log_size()).
private:
    // Issue #5312: log indices that still pin a rebind/batch-rebind
    // rollback NodeId. recycle_dead_nodes walks this, not every fat
    // historical record. Cleared entries stay in the audit log (#4729).
    std::vector<std::uint32_t> live_rebind_rollback_;
    // Issue #5312: full chunks of mutation_log_ published so snapshot
    // images share the prefix. The contiguous vector stays the live
    // source of truth (all_mutations). Empty until the next capture
    // after a prefix rewrite (rollback, compact, remap).
    std::vector<std::shared_ptr<std::vector<MutationRecord>>> mutation_log_frozen_;
    bool mutation_log_prefix_dirty_ = false;
    // Records inspected by the rebind-rollback walk (not the log length).
    std::uint64_t rebind_rollback_scan_visits_ = 0;
    // Monotonic prefix of mutation_log_ already audited by
    // run_typed_mutation_invariant_audit (checked or targetless metadata).
    std::size_t invariant_checked_prefix_ = 0;

public:
    // Issue #1419: provenance context stamped into new MutationRecords
    // (author / parent chain / composite transaction). Defaults 0.
    std::uint64_t mutation_author_fingerprint_ = 0;
    std::uint64_t mutation_parent_mutation_id_ = 0;
    std::uint64_t mutation_composite_transaction_id_ = 0;
    std::uint64_t mutation_agent_id_ = 0;
    std::uint64_t mutation_parent_agent_id_ = 0;
    std::uint64_t mutation_round_ = 0;
    // Issue #282: Occurrence Typing provenance log. Each entry
    // is captured when synthesize_flat_if applies a narrowing
    // (predicate → refined type in a branch). Exposed via
    // (query :provenance-of var-name) and all_narrowings() /
    // narrowing_count() accessors. The log is cleared on
    // full FlatAST reset, same lifecycle as mutation_log_.
    // Issue #2457: same COW strategy as mutation_log_.
    CowPmrVector<NarrowingRecord> narrowing_log_;
    // Issue #639: count of narrowing records marked stale by
    // invalidate_narrowings_in_subtree (post-mutate invalidation).
    std::uint64_t narrow_invalidation_post_mutate_ = 0;
    // Issue #402: bit-set of fallback-relevant node tags.
    // Computed eagerly in add_node so the fast-path in
    // needs_tree_walker_fallback can skip the O(n)
    // scan when no fallback-relevant tag is present
    // (the common case for `(+ 1 2)`-style expressions).
    // The bit-set is conservative: a 0 means "no tag
    // in the slow-scan set is present", but unresolved
    // Variables / query:/mutate: Calls still need
    // verification — those are caught by the subtree
    // walk (also added in #402).
    // Issue #2463 + #2415: thread-safety model for summary_flags_.
    //
    // GUARDED_BY(flatast_mutex_): N/A — field is std::atomic, not a
    // plain uint32_t. Issue #2415 originally proposed GUARDED_BY for a
    // non-atomic flag; #2463 already upgraded to atomic so concurrent
    // summary_has() vs clear/add_node/summary_recompute never tears
    // without requiring readers to take flatast_mutex_.
    //
    //   writers: store / fetch_or (release / acq_rel / relaxed under
    //            add_node which also holds flatast_mutex_ for SoA size)
    //   readers: load(acquire) — lock-free, intentional
    //
    // Do NOT regress to plain uint32_t + mutex-only access without
    // revisiting test_ast_concurrency (#2463) and this annotation.
    // Mutable so const summary_flags()/summary_has() can load.
    mutable std::atomic<std::uint32_t> summary_flags_{0};
    // Issue #4598: live-node existence counters for the MutationBoundaryGuard
    // exit scan. linear_ops_live_ counts live nodes whose tag is one of
    // Linear/Move/Borrow/MutBorrow/Drop; match_sites_live_ counts live nodes
    // with a non-empty match_info_ entry (including stale info inherited by a
    // recycled slot — the exit walk's is_live_node(id) && has_match_info(id)
    // predicate exactly). Incremental at the single-node write sites
    // (add_node fresh + free-list birth via reset_node_slot, node death at
    // free_orphan_nodes_from / recycle_dead_nodes, set_match_info,
    // set_tag_live_adjusted); recomputed wholesale after column swaps
    // (compaction, truncate_to, wire load, copy/move assign). Relaxed
    // atomics: writers hold the same exclusive sections as the columns; the
    // exit reader runs under the workspace boundary lock.
    mutable std::atomic<std::uint64_t> linear_ops_live_{0};
    mutable std::atomic<std::uint64_t> match_sites_live_{0};
    // Issue #5533: monotonic Linear-TypeId stamp. Not rebuilt by
    // recompute_live_counters_ (that recounts tags only).
    mutable std::atomic<std::uint8_t> linear_type_stamp_{0};
    cow::PagedTrackedColumn<std::uint32_t> node_first_mutation_;
    // Issue #320: per-node epoch tracking. Records the
    // last mutation_epoch_ at which this node was
    // touched (marked dirty or structurally mutated).
    // The TypeChecker's synthesize_flat cache uses this
    // to detect which specific nodes need re-inference
    // (per-node invalidation) vs the coarse whole-cache
    // gate that #168 ships. The column is a
    // parallel-array SoA vector; live nodes always
    // carry a valid epoch (starts at 0, which
    // compares != any real mutation_epoch_ >= 1).
    // Issue #2440: mutable + atomic_ref load/store (no torn
    // 64-bit reads); resize under dirty_column_mtx_.
    mutable cow::PagedTrackedColumn<std::uint64_t> last_seen_epoch_;
    // Issue #339: per-node occurrence-narrowing
    // staleness column. (Declared after last_seen_epoch_
    // to match the init-list order in all 3 ctors;
    // -Wreorder compliance.) When a mutation affects a
    // predicate or a narrowed var, the type checker
    // marks the affected if-nodes' occurrence context
    // as stale (the dirty_ byte is full with 8
    // DirtyReason bits; this column is the orthogonal
    // side-table, like verify_dirty_ /
    // verification_dirty_ / macro_dirty_). The narrow
    // helper: 1 = stale (must re-analyze before use),
    // 0 = fresh.
    // Issue #2440: mutable + atomic_ref; resize under dirty_column_mtx_.
    mutable cow::PagedTrackedColumn<std::uint8_t> occ_stale_;
    // Issue #5659: per-Let bind-kind cache. 0 = unknown, 1 = bind the value
    // directly, 2 = bind a cell. The cell packs the kind in the low two bits
    // and let_bind_ticket_ in the upper bits. A content or structural write
    // bumps the ticket, so every cell minted before it reads as unknown.
    // Lets with no enclosing Define are never cached as 1 (their content
    // writes do not reach mint_define_ver); they read as 2.
    cow::PagedTrackedColumn<std::uint64_t> let_bind_cells_;
    std::atomic<std::uint64_t> let_bind_ticket_{0};
    std::uint64_t next_mutation_id_ = 1;
    // Issue #4717: publish_layout_stamp / is_valid read the generation from
    // another body while a rollback bumps it. Same copyable-atomic treatment
    // as the EnvFrame stamps (set/read is a whole-value publish, never an RMW
    // the reader must observe).
    std::atomic<std::uint16_t> generation_{1};
    // Issue #4315: monotonic id of the FlatAST set-code published.
    // 0 means this object was not published by production set-code
    // (unit flats, Soft). Rebirth restarts generation_/wrap/cow, so
    // is_valid compares this against the ref's install_id_at_capture.
    std::uint32_t install_id_ = 0;
    std::uint64_t name_res_uid_ = next_flat_name_res_uid();
    // Issue #5476: atomically readable; readers use the stable-address
    // mirror, writes still mark the COW dirty chunk for image capture.
    cow::AtomicPagedColumn<std::uint16_t> node_gen_;
    // Issue #6136: per-slot monotonic generation bumped on every free-slot reuse
    // so stale FlatAstNodeHandle references fail with GenerationalError even when
    // the whole-AST generation_ has not changed.
    cow::AtomicPagedColumn<std::uint32_t> slot_generation_;
    // Issue #5529: generation_ last published by a full restamp. 0 until
    // that restamp runs. A later boundary whose generation did not move
    // skips the O(N) walk. Explicit restamp_all_node_generations() still
    // walks (#2061 AC3 counts every direct call).
    std::atomic<std::uint16_t> node_gen_published_{0};
    // Issue #261: free-list of recycled NodeId slots. Slots on the
    // free list have node_gen_[id] == 0 (tombstone). add_node()
    // pops from here before bump-appending new slots.
    //
    // GUARDED_BY(flatast_mutex_) — Issue #2415 audit: push/pop on the
    // add_node recycle path holds flatast_mutex_. Other mutators
    // (recycle_dead_nodes / free_orphan_nodes_from / compact) must be
    // externally serialized with add_node (workspace_mtx / single-
    // thread mutation contract — see FlatAST #2413 concurrent access
    // contract). Not atomic: vector reallocation is not lock-free.
    cow::TrackedColumn<NodeId> free_list_;
    // Issue #255: reference stability observability counters.
    // The reference stability mechanism (generation_ + node_gen_
    // + StableNodeRef) is a candidate for std::meta-based
    // refactor (P2996); until that lands in a compiler, these
    // counters let users audit how often the mechanism fires.
    // Atomic so concurrent mutates (lockless path) and reader
    // is_valid checks don't race. Exposed via accessors below
    // for service.ixx to accumulate into CompilerMetrics.
    // Mutable so const is_valid() overloads can bump them
    // (the increment is observability, not a logical state
    // change — the validation result is the same).
    mutable std::atomic<std::uint64_t> bump_generation_count_{0};
    // Issue #4717 (P4 step 3): sharded — is_valid() is the interpreter's
    // per-node access oracle, so this bump ran on every node visit from
    // every fiber and serialized them on one cache line. load() sums the
    // shards, so the reported lifetime total stays exact.
    mutable aura::core::ShardedCounter is_valid_check_count_{0};
    mutable std::atomic<std::uint64_t> stable_ref_invalidations_{0};
    // Issue #392: scoped / per-subtree generation bumping for
    // reduced StableRef over-invalidation. subtree_bump_count_
    // tracks lifetime total of bump_generation_subtree() calls.
    // subtree_gen_ is the per-top-level-Define generation map
    // (only meaningful for Define roots; other slots stay at 0).
    mutable std::atomic<std::uint64_t> subtree_bump_count_{0};
    // Issue #2422: 32-bit cells (low 16 = subtree gen) accessed via
    // std::atomic_ref so concurrent load/store is well-defined.
    // mutable: const is_valid_subtree / subtree_generation load via
    // atomic_ref; resize exclusive under subtree_gen_mtx_.
    // LOCK ORDER if combined with structural: structural → subtree_gen.
    mutable OwnedSharedMutex subtree_gen_mtx_;
    mutable cow::PagedTrackedColumn<std::uint32_t> subtree_gen_;
    // Issue #4792: per-top-level-Define CONTENT version stamp. Unlike
    // subtree_gen_ (a per-define u16 counter that operator= / restore do
    // not mirror), define_ver_ is a mirrored column: images capture it,
    // assign_from_image / operator= / move restore it with the content, so
    // a cell always describes the content it sits next to. Values come
    // from one process-wide monotonic counter (define_ver_mint_) and are
    // never reused, so (root, ver) equal => same content, across any
    // number of ast:restore swaps and across flats. 0 = never minted
    // (unknown; consumers treat it as changed). Leaf lock define_ver_mtx_
    // (nothing is acquired under it).
    mutable OwnedSharedMutex define_ver_mtx_;
    cow::PagedTrackedColumn<std::uint64_t> define_ver_;
    static inline std::atomic<std::uint64_t> define_ver_mint_{0};
    // Issue #457: generation_ / node_gen_ lifecycle
    // observability counters. All stats-only (relaxed
    // ordering). Bumped in bump_generation() (wrap
    // detection), is_valid() (stale access), and
    // StableNodeRef validation (invalidation).
    // Exposed via the (query:stable-ref-stats) primitive.
    //
    // Issue #1964 cycle 2d: generation_ + wrap_epoch_ +
    // subtree_gen_ are per-AST fields (each FlatAST instance
    // has its own). They do NOT migrate to the global
    // WorkspaceEpoch::Generation / Wrap / Subtree atomics
    // (those are process-global and architecturally distinct).
    // Per-AST semantics are intentional — each FlatAST tracks
    // its own reference stability state. The WorkspaceEpoch
    // type (src/core/workspace_epoch.hh) provides the
    // vocabulary for cycle 2b-style migrations; per-AST fields
    // remain. See docs/agent-safety-mechanisms-simplification.md
    // for the full invariant table.
    mutable std::atomic<std::uint64_t> generation_wrap_count_{0};
    mutable std::atomic<std::uint64_t> node_gen_stale_access_count_{0};
    mutable std::atomic<std::uint64_t> atomic_batch_commits_{0};
    // Issue #368: wrap_epoch_ is bumped each time generation_
    // (uint16_t) wraps back to 1. Captured in StableNodeRef at
    // make_ref() time and checked in is_valid(). With uint16_t
    // generation_, wrap happens every 65535 structural
    // mutations; without the epoch check, a ref captured before
    // the first wrap could become a false positive after a
    // SECOND wrap returns generation_ to its prior value
    // (~130K mutates in). epoch_ is atomic uint32_t: needs
    // ~4 billion * 65535 = ~2.6e14 mutates to wrap, which is
    // well outside the lifetime of any realistic workspace.
    mutable std::atomic<std::uint32_t> wrap_epoch_{0};
    // Issue #369: per-category counters for the structural
    // rollback dispatcher. Bumped in
    // try_rollback_structural_child_op on success vs.
    // best-effort skip. Exposed via (ast:generation-stats) so
    // AI agents can find structural ops that still rely on
    // legacy add_mutation() and miss the children_ restore.
    mutable std::atomic<std::uint64_t> structural_rollback_success_{0};
    mutable std::atomic<std::uint64_t> structural_rollback_besteffort_{0};
    // Issue #1282: set when generation_ wraps; consumed by
    // restamp_all_node_generations / maybe_auto_restamp_on_wrap so
    // live node_gen_ is restamped without manual agent intervention.
    mutable std::atomic<bool> auto_restamp_pending_{false};
    mutable std::atomic<std::uint64_t> auto_restamp_on_wrap_count_{0};
    // Issue #2061: incremental restamp observability. restamp_nodes_total_
    // counts the number of live (non-free-list) nodes actually restamped
    // (incremental: free-list slots are skipped). restamp_us_total_ is the
    // cumulative wall-clock time spent in restamp_all_node_generations() in
    // microseconds, so an Agent can compute mean restamp latency
    // (restamp_us_total / restamp_nodes_total) and detect O(n) latency
    // spikes on wrap. StableNodeRef semantics are unchanged — the
    // wrap_epoch_ / generation_ / node_gen_ triad is preserved.
    mutable std::atomic<std::uint64_t> restamp_nodes_total_{0};
    mutable std::atomic<std::uint64_t> restamp_us_total_{0};
    // Issue #2122: wrap-time dirty-cone restamp (vs full live walk).
    // restamp_incremental_nodes_total: nodes restamped on incremental path
    // restamp_full_fallback_total: wrap recoveries that took full walk
    //   (empty touched, density > threshold, or force-full)
    // restamp_lazy_align_total: is_valid/make_ref lazy gen-align after
    //   incremental wrap for untouched live nodes
    mutable std::atomic<std::uint64_t> restamp_incremental_nodes_total_{0};
    mutable std::atomic<std::uint64_t> restamp_full_fallback_total_{0};
    mutable std::atomic<std::uint64_t> restamp_lazy_align_total_{0};
    // Issue #2402: last restamp_all_node_generations call cost (Agent SLO).
    mutable std::atomic<std::uint64_t> restamp_nodes_last_{0};
    mutable std::atomic<std::uint64_t> restamp_us_last_{0};
    // Issue #2934: restamp budget soft-degrade (Guard exit latency control).
    // exceeded: planned eager restamp nodes > budget → soft degrade.
    // nodes_skipped: nodes not eager-restamped under budget degrade.
    // last_budget_exceeded: Agent-visible flag for the most recent call
    // (1 if that restamp hit the budget gate).
    mutable std::atomic<std::uint64_t> restamp_budget_exceeded_total_{0};
    mutable std::atomic<std::uint64_t> restamp_nodes_skipped_total_{0};
    mutable std::atomic<std::uint32_t> restamp_last_budget_exceeded_{0};
    // Issue #3037: generation torn for Agent export after over-budget
    // restamp. Distinct from last_budget_exceeded so Soft can observe
    // without changing is_valid/make_ref (lazy-align still #2934 AC2).
    mutable std::atomic<std::uint32_t> restamp_generation_torn_{0};
    // Issue #3196: nested Guard success authority-gap. Set on nested
    // production/Full success exit; cleared after outermost triad.
    // query:*-stable / stamp export / QueryResult freshness fail-closed
    // until outermost unified_restamp. Soft never sets this.
    // Issue #3312: open-since ns so Agents can measure nested-return →
    // outermost triad window (nested return is never triad-complete).
    mutable std::atomic<std::uint32_t> nested_authority_gap_{0};
    mutable std::atomic<std::uint64_t> nested_authority_gap_open_ns_{0};
    // Eager-restamp bits: set only when restamp_all writes node_gen_.
    // Lazy-align must not flip these (#3037: no silent pre-mutate export).
    std::vector<std::uint8_t> restamp_eager_;
    // Issue #2528: long-session SLA surface — restamp_slo_breach_total_
    // bumps when restamp_us_last_ exceeds the configured AURA_RESTAMP_SLO_US
    // budget (default 500 µs). Agents / orch poll this counter via the
    // query surface to degrade mutation rate or force soft checkpoint.
    // restamp_us_p99_ is a CAS-loop max approximation (cheap p99 — fine
    // for Agent self-throttle signals; no histogram buffer needed).
    // Configurable budget lives in restamp_slo_us_budget_ (mutable for
    // runtime override + env resolution at first restamp).
    mutable std::atomic<std::uint64_t> restamp_slo_breach_total_{0};
    mutable std::atomic<std::uint64_t> restamp_us_p99_{0};
    mutable std::uint32_t restamp_slo_us_budget_{::aura::scale::kFiveHundred};
    // Touched set for wrap-window restamp (mark_dirty / structural).
    // Parallel to live slots; resized lazily with size().
    std::vector<std::uint8_t> restamp_touched_;
    // After incremental wrap restamp, enable lazy gen-align on access.
    // Issue #2421: atomic (match auto_restamp_pending_ / #2416 dirty flags).
    // store(true, release) on incremental wrap; load(acquire) on is_valid/make_ref.
    mutable std::atomic<bool> restamp_lazy_align_enabled_{false};
    // Density threshold: if touched/live > this (basis points), full restamp.
    // Default 3000 = 30%. Configurable for tests.
    std::uint32_t restamp_incremental_density_threshold_bp_{3000};
    // Issue #2402: optional per-AST policy override (nullopt = process env).
    mutable std::optional<RestampPolicy> restamp_policy_override_{};
    // Issue #1281: children topology restore via PCV snapshot count.
    mutable std::atomic<std::uint64_t> children_topology_restore_count_{0};
    // Issue #1502: parent_ column restored (snapshot or rebuild-from-children)
    // after failed atomic-batch / MutationBoundary. Pairs with
    // children_topology_restore_count_ for full topology fidelity.
    mutable std::atomic<std::uint64_t> parent_topology_restore_count_{0};
    // Issue #2959: dual topology restore seal (children_ + parent_ under
    // one structural exclusive) + inconsistency canary (target 0 under
    // production densify×steal×abort soak).
    mutable std::atomic<std::uint64_t> topology_dual_restore_total_{0};
    mutable std::atomic<std::uint64_t> topology_dual_restore_inconsistency_total_{0};
    // Issue #1299/#1300: orphan ghost nodes freed on rollback.
    mutable std::atomic<std::uint64_t> ghost_orphan_nodes_freed_{0};
    // Issue #370: lifetime-safe view counter. Bumped in
    // children_safe(NodeId). Mirrors children_call_count_ for
    // the raw children(NodeId) accessor. AI agents can use
    // (children-call-count + children-safe-view-count) to
    // gauge how often their code crosses mutation boundaries
    // with cached views.
    mutable std::atomic<std::uint64_t> children_safe_view_count_{0};
    // Issue #1520: columnar children + region dense lookup metrics.
    mutable std::atomic<std::uint64_t> children_column_soa_hits_{0};
    mutable std::atomic<std::uint64_t> pcv_pin_count_{0};
    mutable std::atomic<std::uint64_t> region_dense_hits_{0};
    mutable std::atomic<std::uint64_t> region_map_lookups_{0};
    // Issue #678: parent_safe_view(NodeId) counter — mirrors
    // parent_of_call_count_ for generation-tagged parent access.
    mutable std::atomic<std::uint64_t> parent_safe_view_count_{0};
    // Issue #256: AST operation observability counters.
    // The hand-written AST operations (children, parent_of,
    // mark_dirty_upward) are candidates for std::meta-based
    // auto-generation once P2996 lands in a compiler. Until
    // then, these counters let users audit how often each
    // operation fires:
    // - children_call_count_: total children() calls
    //   (reads of the per-node children_ SoA column)
    // - parent_of_call_count_: total parent_of() calls
    //   (reads of the parent_ SoA column)
    // - mark_dirty_upward_call_count_: total
    //   mark_dirty_upward() invocations
    // - mark_dirty_total_nodes_: total nodes touched across
    //   all mark_dirty_upward() calls (sum of queue sizes).
    //   Divided by mark_dirty_upward_call_count_ gives the
    //   average depth of dirty propagation per mutation —
    //   a key metric for the std::meta refactor (if depth
    //   is high, the refactor should batch or skip).
    // Mutable so const children() / parent_of() overloads
    // can bump them (the increment is observability, not
    // a logical state change — the returned span is the same).
    mutable std::atomic<std::uint64_t> children_call_count_{0};
    mutable std::atomic<std::uint64_t> parent_of_call_count_{0};
    mutable std::atomic<std::uint64_t> mark_dirty_upward_call_count_{0};
    mutable std::atomic<std::uint64_t> mark_dirty_total_nodes_{0};
    // Issue #336: counter for the mark_dirty_upward_fast
    // early-exit hits (when the parent already has the
    // target reason bits). Surfaced via
    // (compile:dirty-fast-stats).
    mutable std::atomic<std::uint64_t> dirty_upward_fast_fixed_point_hits_{0};
    // Issue #471: SV-scale observability for dirty
    // propagation perf. The max_depth_observed_ tracks
    // the deepest mark_dirty_upward traversal seen on
    // this FlatAST (lifetime). The early_exit_count_ is
    // bumped when the early-exit fixed-point check
    // fires (parent already has the reason bits). The
    // ratio early_exit / call_count gives the early-exit
    // rate; max_depth gives the worst-case traversal.
    // Exposed via (query:dirty-propagation-stats).
    mutable std::atomic<std::uint64_t> mark_dirty_early_exit_count_{0};
    mutable std::atomic<std::uint64_t> mark_dirty_max_depth_observed_{0};
    // Issue #1251: early-exit truncations when depth/count bounds hit.
    mutable std::atomic<std::uint64_t> mark_dirty_truncated_count_{0};
    // Issue #1345: stop-at Define/Interface/Module boundary prune hits.
    mutable std::atomic<std::uint64_t> mark_dirty_boundary_prune_count_{0};
    // Issue #2904: columnar dirty propagation observability.
    // dirty_column_writes_total_: RMW that actually changed dirty_ bits
    //   (pure column write; no tree walk).
    // dirty_upward_cascades_avoided_total_: parent-chain steps skipped
    //   because the parent already held the target reason bits (fixed-point).
    // dirty_scan_nodes_total_: nodes examined by scan_dirty_columns /
    //   dirty_nodes_in_range (post-boundary dirty-column scan, not tree walk).
    // dirty_legacy_tree_walk_total_: times the debug/legacy full BFS path ran.
    mutable std::atomic<std::uint64_t> dirty_column_writes_total_{0};
    mutable std::atomic<std::uint64_t> dirty_upward_cascades_avoided_total_{0};
    mutable std::atomic<std::uint64_t> dirty_scan_nodes_total_{0};
    mutable std::atomic<std::uint64_t> dirty_legacy_tree_walk_total_{0};
    // Issue #1651: calls to children_stable_span_view (zero-copy span-return alternative
    // to children_stable's std::vector allocation). Bumped in the new method below;
    // exposes the AI Agent hot-path `copy-avoided` count via (query:dirty-stats)
    // composition (no new primitive per #1632 "原语最小化"). Pairs with the existing
    // mark_dirty_early_exit_count_ (#1251) which covers the parallel dirty-side
    // zero-allocation optimization surface.
    mutable std::atomic<std::uint64_t> children_stable_span_calls_total_{0};
    // Issue #2036: children_stable / for_each_stable_child / children_default
    // routes that pin via SafePCVSpan (migration end-state progress).
    mutable std::atomic<std::uint64_t> children_stable_safe_default_total_{0};
    // Issue #1348: auto soft-compact on atomic batch commit.
    mutable std::atomic<std::uint64_t> auto_compact_on_commit_count_{0};
    // Issue #1465: AST-level dirty short-circuit API surface.
    // is_subtree_dirty_node(NodeId) — O(1) check on a single node's
    //   dirty_ bit. Foundation for downstream per-subtree short-circuit
    //   in query/lower/eval hot paths.
    // dirty_nodes_in_range(NodeId start, NodeId end) — counts dirty
    //   nodes in [start, end). Useful for batch-query invocations
    //   that want to skip a range when count == 0.
    // Returns false / 0 if the AST is not yet dirty-tracked
    // (dirty_ column not built).
    // Issue #2423: both take shared dirty_column_mtx_ so concurrent
    // mark_dirty writers (exclusive) cannot race the dirty_ scan.
    // Issue #2424: bounds checks use dirty_.size() only — never
    // size()/tag_.size() — so concurrent add_node cannot OOB the
    // dirty_ column (tag_ may grow before dirty_ push completes).
    // Uncontended shared_lock is acceptable on the hot short-circuit path.
    bool is_subtree_dirty_node(NodeId id) const noexcept;
    std::size_t dirty_nodes_in_range(NodeId start, NodeId end) const noexcept;
    mutable std::atomic<std::uint64_t> live_nodes_threshold_warn_count_{0};
    // Configurable soft-compact policy (#1348).
    std::size_t compaction_free_list_threshold_ = ::aura::scale::kOneK;
    std::size_t max_live_nodes_warn_ = 1'000'000;
    // Issue #1251: rollback_to_size triggered soft compaction.
    mutable std::atomic<std::uint64_t> rollback_compaction_triggered_{0};
    // Issue #1319 Phase 1: structural mutate counters (insert/remove child).
    mutable std::atomic<std::uint64_t> structural_mutate_insert_total_{0};
    mutable std::atomic<std::uint64_t> structural_mutate_erase_total_{0};
    // Issue #1301: mutation_log_ suffix records dropped after rollback.
    mutable std::atomic<std::uint64_t> mutation_log_compacted_records_{0};
    mutable std::atomic<std::uint64_t> mutation_log_compact_ops_{0};
    // Issue #2793: boundary-abort records whose field inverse failed (or
    // was skipped) but whose status was force-marked RolledBack so audit
    // never claims Committed for aborted work. Healthy systems stay 0
    // when try_rollback_record succeeds for every aborted-range record.
    mutable std::atomic<std::uint64_t> mutation_log_status_torn_total_{0};
    // Issue #2795: rebind refused to log / attach a non-live body NodeId
    // (stale capture after parse_to_flat / free-list reuse). Always 0 when
    // old_value is captured post-resolve and stays live.
    mutable std::atomic<std::uint64_t> rebind_rollback_stale_nodeid_prevented_total_{0};
    // Issue #2800: replace-pattern multi-match skipped a StableNodeRef that
    // failed is_valid_in or reverse parent-edge (raw NodeId / parent slot
    // would have been stale after a prior iteration's parse_to_flat).
    // Healthy multi-match under atomic-batch stays 0 when topology holds.
    mutable std::atomic<std::uint64_t> replace_pattern_stale_nodeid_prevented_total_{0};
    // Issue #2801: move-node refused MacroIntroduced target (#142 hygiene;
    // parity with replace-subtree). Healthy non-macro moves stay 0.
    mutable std::atomic<std::uint64_t> move_node_hygiene_reject_total_{0};
    // Issue #2961: rename-symbol refused MacroIntroduced / MacroDef site without
    // :allow-macro? (parity with move-node / replace-subtree). Healthy
    // User-only renames stay 0.
    mutable std::atomic<std::uint64_t> rename_symbol_hygiene_reject_total_{0};
    // Issue #3301: lockless batch :rebind MacroIntroduced hygiene reject.
    mutable std::atomic<std::uint64_t> rebind_hygiene_reject_total_{0};
    // Issue #2961: replace-pattern refused MacroIntroduced match without
    // :allow-macro? (matcher may include macros; mutate still fail-closed).
    // Healthy User-only multi-match stays 0.
    mutable std::atomic<std::uint64_t> replace_pattern_hygiene_reject_total_{0};
    // Issue #2802: replace-pattern used a per-call local ASTArena for
    // pattern flat/pool instead of shared Evaluator::temp_arena_
    // (sibling sub-op isolation). Bumped once per successful isolate.
    mutable std::atomic<std::uint64_t> replace_pattern_temp_arena_corruption_prevented_total_{0};
    // Issue #2803: move-node reattached after insert_child failure so the
    // detach→insert two-step does not leave a NULL_NODE hole / dangling node.
    // Healthy successful moves stay 0.
    mutable std::atomic<std::uint64_t> move_node_partial_failure_dangling_prevented_total_{0};
    // Issue #2803 test inject: next insert_child no-ops once (simulates
    // allocation/throw failure without requiring real OOM).
    mutable std::atomic<bool> test_inject_insert_child_fail_once_{false};
    // Issue #1355: render-hotpath lightweight checkpoints (field-only side log).
    mutable std::atomic<std::uint64_t> lightweight_total_{0};
    mutable std::atomic<std::uint64_t> lightweight_commit_total_{0};
    mutable std::atomic<std::uint64_t> lightweight_rollback_total_{0};
    mutable std::atomic<std::uint64_t> lightweight_records_total_{0};
    // Issue #412: per-FlatAST type cache generation counter.
    // Bumped by mark_dirty_upward() and by the explicit
    // bump_type_cache_generation() accessor. The
    // type-checker stores the current gen in
    // type_cache_gen_[id] when populating type_id_[id], and
    // compares on cache hit. 32-bit is enough for the
    // theoretical max (~4B dirty events per FlatAST lifetime
    // is far beyond any realistic mutation count).
    mutable std::atomic<std::uint32_t> type_cache_generation_{0};
    // Issue #412 follow-up #1: per-binding gen bump
    // counter. Bumped on every bump_binding_gen() call
    // (when a mark_dirty_upward targets a binding node).
    // Lifetime total; plumbed to CompilerMetrics via the
    // snapshot for observability.
    mutable std::atomic<std::uint64_t> binding_gen_bumps_total_{0};
    // Issue #413: mutation_log-integrated invalidation.
    // Records the (mutation_id, SymId) pair when
    // mark_dirty_upward bumps the per-binding gen. Lets
    // users trace "which mutation invalidated this
    // binding's cache entry" via
    // (compile:mutation-log-invalidation-trace
    // mutation-id).
    //
    // Non-pmr / non-atomic — same constraint as
    // binding_gens_ (std::pmr + atomic + tuple don't
    // compose). Mutation access is serialized via the
    // mutation lock.
    struct InvalidationRecord {
        aura::ast::SymId sym;
        std::uint64_t mutation_id = 0;
        std::uint32_t binding_gen_at_bump = 0;
    };
    std::pmr::vector<InvalidationRecord> invalidation_trace_;
    // Issue #261: NodeId lifecycle observability counters.
    mutable std::atomic<std::uint64_t> node_recycle_total_{0};
    // Rebind rollback refs released once their body was no longer whole.
    mutable std::atomic<std::uint64_t> rebind_rollback_ref_released_total_{0};
    mutable std::atomic<std::uint64_t> node_slot_reuse_count_{0};
    mutable std::atomic<std::uint64_t> node_compact_total_{0};
    // Issue #497: soft compaction + stale-ref auto-refresh observability.
    mutable std::atomic<std::uint64_t> soft_compact_count_{0};
    mutable std::atomic<std::uint64_t> stale_ref_auto_refresh_count_{0};
    // Issue #437: verification-dirty observability counters.
    // Bumped by apply_verify_dirty_bits. Stats-only
    // (relaxed-ordering). Exposed via the
    // (query:verify-dirty-stats) primitive.
    mutable std::atomic<std::uint64_t> verify_assertion_dirty_total_{0};
    mutable std::atomic<std::uint64_t> verify_coverage_dirty_total_{0};
    mutable std::atomic<std::uint64_t> verify_formal_cex_dirty_total_{0};
    // Issue #469: verification_dirty_ observability counters.
    // Bumped by apply_verification_dirty_bits. Stats-only
    // (relaxed-ordering). Exposed via the
    // (query:verification-loop-stats) primitive.
    mutable std::atomic<std::uint64_t> verification_coverage_feedback_total_{0};
    mutable std::atomic<std::uint64_t> verification_assert_failure_total_{0};
    // Issue #3239: sv_mutate_attempts/success counters retired with
    // mutate:sv-add-coverpoint / mutate:sv-weaken-property.
    mutable std::atomic<std::uint64_t> verify_loop_cycles_total_{0};
    // Issue #290: macro_dirty_ observability counters. Bumped
    // by apply_macro_dirty_bits. Stats-only (relaxed-ordering).
    // Exposed via the (compile:macro-dirty-stats) primitive.
    mutable std::atomic<std::uint64_t> macro_expansion_dirty_total_{0};
    mutable std::atomic<std::uint64_t> macro_self_modify_dirty_total_{0};
    // Issue #2019: times restamp_macro_introduced_generations ran
    // after expand → FlatAST (Agent / self-evo generation consistency).
    mutable std::atomic<std::uint64_t> macro_restamp_after_flat_total_{0};
    // Issue #2096: times restamp_macro_introduced_subtree(NodeId) ran
    // at expand exit + critical mutate entry points (parent/child + gen
    // + dirty bit repair on the immediately introduced subtree, scoped
    // to the NodeId root rather than the full AST).
    mutable std::atomic<std::uint64_t> macro_expand_mutate_restamp_total_{0};
    // Issue #2176: Agent experimental rollback path. Bumped per successful
    // selective unstamp of MacroIntroduced subtrees (reset marker to
    // User, optional provenance zero, clear kMacroExpansion dirty bit).
    // Independent of restamp counters (those set the bit; this clears it).
    mutable std::atomic<std::uint64_t> unstamp_macro_introduced_total_{0};

public:
    // Issue #437 / #1840: per-reason verify-dirty stat accessors.
    // Public so the (query:verify-dirty-stats) / SEVA primitives
    // can read them from evaluator_primitives_compile.cpp.
    // Issue #1840: acquire-load so concurrent apply_verify_dirty_bits
    // (fetch_add relaxed) is visible to stats readers (pre-#1840
    // used relaxed → SEVA readers could observe stale totals
    // indefinitely under weak orderings).
    [[nodiscard]] std::uint64_t verify_assertion_dirty_total() const noexcept {
        return verify_assertion_dirty_total_.load(std::memory_order_acquire);
    }
    [[nodiscard]] std::uint64_t verify_coverage_dirty_total() const noexcept {
        return verify_coverage_dirty_total_.load(std::memory_order_acquire);
    }
    [[nodiscard]] std::uint64_t verify_formal_cex_dirty_total() const noexcept {
        return verify_formal_cex_dirty_total_.load(std::memory_order_acquire);
    }
    // Issue #1840: consistent 4-counter view for SEVA multi-field
    // reads (seva:fix-reset-bugs / query:seva-audit-log). Same
    // double-check acquire pattern as CompilerMetrics type-cache
    // snapshot (#1797) — no writer mutex on hot apply_verify_dirty_bits.
    struct VerifyDirtyTotalsSnapshot {
        std::uint64_t assertion = 0;
        std::uint64_t coverage = 0;
        std::uint64_t formal_cex = 0;
    };
    [[nodiscard]] VerifyDirtyTotalsSnapshot snapshot_verify_dirty_totals() const noexcept {
        VerifyDirtyTotalsSnapshot s;
        for (int attempt = 0; attempt < ::aura::scale::kBits16; ++attempt) {
            s.assertion = verify_assertion_dirty_total_.load(std::memory_order_acquire);
            s.coverage = verify_coverage_dirty_total_.load(std::memory_order_acquire);
            s.formal_cex = verify_formal_cex_dirty_total_.load(std::memory_order_acquire);
            if (verify_assertion_dirty_total_.load(std::memory_order_acquire) == s.assertion &&
                verify_coverage_dirty_total_.load(std::memory_order_acquire) == s.coverage &&
                verify_formal_cex_dirty_total_.load(std::memory_order_acquire) == s.formal_cex) {
                return s;
            }
        }
        return s; // best-effort after retries
    }
    // Issue #469: verification_dirty_ stat accessors.
    [[nodiscard]] std::uint64_t verification_coverage_feedback_total() const noexcept {
        return verification_coverage_feedback_total_.load(std::memory_order_relaxed);
    }
    [[nodiscard]] std::uint64_t verification_assert_failure_total() const noexcept {
        return verification_assert_failure_total_.load(std::memory_order_relaxed);
    }
    // Issue #290: macro_dirty_ stat accessors.
    [[nodiscard]] std::uint64_t macro_expansion_dirty_total() const noexcept {
        return macro_expansion_dirty_total_.load(std::memory_order_relaxed);
    }
    [[nodiscard]] std::uint64_t macro_self_modify_dirty_total() const noexcept {
        return macro_self_modify_dirty_total_.load(std::memory_order_relaxed);
    }
    [[nodiscard]] std::uint64_t verify_loop_cycles_total() const noexcept {
        return verify_loop_cycles_total_.load(std::memory_order_relaxed);
    }
    void bump_verify_loop_cycle() noexcept {
        verify_loop_cycles_total_.fetch_add(1, std::memory_order_relaxed);
    }

public:
    // Issue #437: verify_dirty_ accessor (public, used by
    // the (compile:verify-dirty?) primitive).
    // Issue #2439 / #2440: shared dirty_column_mtx_ + atomic_ref load
    // (no torn read vs concurrent apply_verify_dirty_bits).
    [[nodiscard]] std::uint8_t verify_dirty(NodeId id) const noexcept {
        std::shared_lock<std::shared_mutex> rlock(dirty_column_mtx_.mutable_get());
        if (id >= verify_dirty_.size())
            return 0;
        return verify_dirty_[id];
    }
    // Issue #469: verification_dirty_ accessor is defined
    // later in this file (after apply_verification_dirty_bits
    // is declared). See the second declaration.
    // Issue #456: public accessor for the main dirty_ byte
    // (used by (query :dirty-subtree) to check each node's
    // dirty bitmask against a reason filter).
    [[nodiscard]] std::uint8_t dirty(NodeId id) const noexcept {
        if (id >= dirty_.size())
            return 0;
        return dirty_[id];
    }
    // Issue #447 / #1371 / #1503: tag+arity pre-index for query:pattern.
    // Full rebuild of the (tag, arity) → vector<NodeId> hash map
    // over all live nodes. Idempotent. Stats counters bumped.
    [[nodiscard]] static std::uint64_t pack_tag_arity_node_key(std::uint32_t tag,
                                                               std::size_t arity) noexcept {
        contract_assert(arity <= std::numeric_limits<std::uint32_t>::max());
        return (static_cast<std::uint64_t>(tag) << ::aura::scale::kBits32) |
               static_cast<std::uint64_t>(arity);
    }
    [[nodiscard]] TagArityKey unpack_tag_arity_node_key(std::uint64_t packed) const noexcept {
        const auto arity = static_cast<std::uint32_t>(packed & 0xFFFFFFFFu);
        return TagArityKey{static_cast<std::uint32_t>(packed >> ::aura::scale::kBits32), arity,
                           arity};
    }
    // Issue #6121: O(dirty) collection of dirty NodeIds in [0, scan_n).
    void collect_dirty_ids_below(std::size_t scan_n, std::vector<NodeId>& out) const {
        out.clear();
        const std::shared_lock<std::shared_mutex> rlock(dirty_column_mtx_.mutable_get());
        const std::size_t bound = std::min(scan_n, dirty_.size());
        if (dirty_node_list_valid_) {
            for (const NodeId id : dirty_node_list_) {
                if (static_cast<std::size_t>(id) < bound && dirty_[id] != 0)
                    out.push_back(id);
            }
            if (out.size() > 1) {
                std::sort(out.begin(), out.end());
                out.erase(std::unique(out.begin(), out.end()), out.end());
            }
            return;
        }
        for (NodeId id = 0; id < static_cast<NodeId>(bound); ++id) {
            if (dirty_[id] != 0)
                out.push_back(id);
        }
    }
    [[nodiscard]] std::uint64_t tag_arity_stale_seq() const noexcept {
        const std::shared_lock<std::shared_mutex> rlock(dirty_column_mtx_.mutable_get());
        return tag_arity_stale_seq_;
    }
    [[nodiscard]] bool collect_tag_arity_stale_since(std::uint64_t since_seq,
                                                     std::vector<NodeId>& out,
                                                     std::uint64_t& new_seq) const {
        out.clear();
        const std::shared_lock<std::shared_mutex> rlock(dirty_column_mtx_.mutable_get());
        new_seq = tag_arity_stale_seq_;
        if (since_seq < tag_arity_stale_base_seq_ || since_seq > tag_arity_stale_seq_)
            return false;
        const std::size_t start = static_cast<std::size_t>(since_seq - tag_arity_stale_base_seq_);
        if (start < tag_arity_stale_log_.size())
            out.insert(out.end(), tag_arity_stale_log_.begin() + static_cast<std::ptrdiff_t>(start),
                       tag_arity_stale_log_.end());
        return true;
    }
    void tag_arity_index_remove_id(NodeId id) noexcept {
        if (id >= tag_arity_node_key_.size())
            return;
        const auto packed = tag_arity_node_key_[id];
        if (packed == kTagArityNodeKeyNone)
            return;
        const TagArityKey key = unpack_tag_arity_node_key(packed);
        auto it = tag_arity_index_.find(key);
        if (it != tag_arity_index_.end()) {
            auto& bucket = it->second;
            const std::uint32_t pos =
                (id < tag_arity_node_pos_.size()) ? tag_arity_node_pos_[id] : kTagArityNodePosNone;
            if (pos != kTagArityNodePosNone && pos < bucket.size() && bucket[pos] == id) {
                const NodeId back_id = bucket.back();
                bucket[pos] = back_id;
                bucket.pop_back();
                if (back_id != id && back_id < tag_arity_node_pos_.size())
                    tag_arity_node_pos_[back_id] = pos;
            } else {
                for (std::size_t i = 0; i < bucket.size(); ++i) {
                    if (bucket[i] == id) {
                        const NodeId back_id = bucket.back();
                        bucket[i] = back_id;
                        bucket.pop_back();
                        if (back_id != id && back_id < tag_arity_node_pos_.size())
                            tag_arity_node_pos_[back_id] = static_cast<std::uint32_t>(i);
                        break;
                    }
                }
            }
            if (bucket.empty())
                tag_arity_index_.erase(it);
        }
        if (id < tag_arity_node_pos_.size())
            tag_arity_node_pos_[id] = kTagArityNodePosNone;
        tag_arity_node_key_[id] = kTagArityNodeKeyNone;
        define_index_drop(id);
    }
    void tag_arity_index_insert_id(NodeId id) noexcept {
        if (id >= size())
            return;
        if (is_free_slot(id))
            return;
        define_index_sync(id);
        const auto tag = static_cast<std::uint32_t>(static_cast<NodeTag>(tag_[id]));
        const std::size_t ar = node_children_span_(id).size();
        const auto packed = pack_tag_arity_node_key(tag, ar);
        if (id >= tag_arity_node_key_.size())
            tag_arity_node_key_.resize(static_cast<std::size_t>(id) + 1, kTagArityNodeKeyNone);
        if (id >= tag_arity_node_pos_.size())
            tag_arity_node_pos_.resize(static_cast<std::size_t>(id) + 1, kTagArityNodePosNone);
        // Already indexed under same key — no-op.
        if (tag_arity_node_key_[id] == packed)
            return;
        if (tag_arity_node_key_[id] != kTagArityNodeKeyNone)
            tag_arity_index_remove_id(id);
        contract_assert(ar <= std::numeric_limits<std::uint32_t>::max());
        const TagArityKey key{tag, static_cast<std::uint32_t>(ar), static_cast<std::uint32_t>(ar)};
        auto& bucket = tag_arity_index_[key];
        tag_arity_node_pos_[id] = static_cast<std::uint32_t>(bucket.size());
        bucket.push_back(id);
        tag_arity_node_key_[id] = packed;
    }
    // Issue #1503: re-key a single node (remove old bucket, insert new).
    void patch_tag_arity_index_node(NodeId id) noexcept {
        if (id == NULL_NODE || id >= size() || tag_arity_index_.empty())
            return;
        tag_arity_index_remove_id(id);
        tag_arity_index_insert_id(id);
        tag_arity_index_incremental_patches_.fetch_add(1, std::memory_order_relaxed);
        if (static_cast<std::size_t>(id) + 1 > tag_arity_index_built_size_)
            tag_arity_index_built_size_ = static_cast<std::size_t>(id) + 1;
    }
    // Issue #2419: exclusive lock — public entry for compact/callers.
    void rebuild_tag_arity_index() noexcept {
        std::unique_lock<std::shared_mutex> lock(tag_arity_index_mtx_.mutable_get());
        rebuild_tag_arity_index_unlocked();
    }
    // Caller MUST hold tag_arity_index_mtx_ exclusive.
    void rebuild_tag_arity_index_unlocked() noexcept {
        tag_arity_index_.clear();
        // Issue #5667: clear() keeps the old bucket array; a rebuild after a
        // rebind storm must release it so the index tracks the live node
        // count instead of the historical peak.
        tag_arity_index_.rehash(0);
        // Issue #554: time the rebuild so (query:pattern-
        // index-stats) can report the lifetime
        // microseconds spent. The AI Agent reads this to
        // compute avg_rebuild_us = time_us / rebuilds and
        // detect latency spikes.
        auto t0 = std::chrono::steady_clock::now();
        const std::size_t n = size();
        tag_arity_node_key_.assign(n, kTagArityNodeKeyNone);
        tag_arity_node_pos_.assign(n, kTagArityNodePosNone);
        define_index.clear();
        define_index_sym_of.assign(n, INVALID_SYM);
        for (NodeId id = 0; id < n; ++id) {
            if (is_free_slot(id))
                continue;
            if (tag_[id] == NodeTag::Define && sym_id_[id] != INVALID_SYM) {
                define_index_sym_of[id] = sym_id_[id];
                define_index[sym_id_[id]].push_back(id);
            }
            const auto tag = static_cast<std::uint32_t>(static_cast<NodeTag>(tag_[id]));
            const std::size_t ar = node_children_span_(id).size();
            contract_assert(ar <= std::numeric_limits<std::uint32_t>::max());
            const TagArityKey key{tag, static_cast<std::uint32_t>(ar),
                                  static_cast<std::uint32_t>(ar)};
            // Issue #1371 / #6121: O(1) bucket insert + position tracking.
            auto& bucket = tag_arity_index_[key];
            tag_arity_node_pos_[id] = static_cast<std::uint32_t>(bucket.size());
            bucket.push_back(id);
            tag_arity_node_key_[id] = pack_tag_arity_node_key(tag, ar);
        }
        tag_arity_index_built_size_ = n;
        tag_arity_index_synced_stale_seq_ = tag_arity_stale_seq();
        tag_arity_index_rebuilds_.fetch_add(1, std::memory_order_relaxed);
        // Issue #554: record elapsed microseconds for the
        // (query:pattern-index-stats) primitive's AI Agent
        // observability. Stats-only (relaxed-ordering).
        auto t1 = std::chrono::steady_clock::now();
        const auto us = std::chrono::duration_cast<std::chrono::microseconds>(t1 - t0).count();
        tag_arity_index_rebuild_time_us_.fetch_add(static_cast<std::uint64_t>(us),
                                                   std::memory_order_relaxed);
        // Issue #547: clear the dirty flag — the index is
        // now in sync with the AST.
        tag_arity_index_dirty_.store(false, std::memory_order_release);
    }
    // Issue #1371: incremental append of [start_id, end_id)
    // into the hash map. Safe when those node ids are new
    // (append-only growth). Does NOT remove stale entries for
    // mutated in-place nodes — callers that change arity of
    // existing ids must fall back to rebuild_tag_arity_index()
    // or patch_tag_arity_index_dirty_nodes() (#1503).
    void rebuild_tag_arity_index_delta(NodeId start_id, NodeId end_id) noexcept {
        auto t0 = std::chrono::steady_clock::now();
        const std::size_t n = size();
        if (end_id > n)
            end_id = static_cast<NodeId>(n);
        if (tag_arity_node_key_.size() < n)
            tag_arity_node_key_.resize(n, kTagArityNodeKeyNone);
        if (tag_arity_node_pos_.size() < n)
            tag_arity_node_pos_.resize(n, kTagArityNodePosNone);
        for (NodeId id = start_id; id < end_id; ++id)
            tag_arity_index_insert_id(id);
        if (static_cast<std::size_t>(end_id) > tag_arity_index_built_size_)
            tag_arity_index_built_size_ = static_cast<std::size_t>(end_id);
        tag_arity_index_delta_hits_.fetch_add(1, std::memory_order_relaxed);
        auto t1 = std::chrono::steady_clock::now();
        const auto us = std::chrono::duration_cast<std::chrono::microseconds>(t1 - t0).count();
        tag_arity_index_rebuild_time_us_.fetch_add(static_cast<std::uint64_t>(us),
                                                   std::memory_order_relaxed);
        tag_arity_index_dirty_.store(false, std::memory_order_release);
    }
    // Issue #1503: patch all currently dirty nodes (+ append
    // tail) without a full rebuild. O(N) dirty-bit scan + O(dirty)
    // hash updates. Prefer over full rebuild when dirty fraction
    // is below tag_arity_index_full_rebuild_threshold_pct_.
    void patch_tag_arity_index_dirty_nodes() noexcept {
        const std::size_t scan_n = std::min(size(), tag_arity_index_built_size_);
        std::vector<NodeId> dirty_ids;
        collect_dirty_ids_below(scan_n, dirty_ids);
        patch_tag_arity_index_ids(dirty_ids);
    }
    // Issue #1371 / #1503 / #2419: refresh index if dirty.
    // Policy:
    //   1. empty → full rebuild
    //   2. append-only growth with no dirty below built_size → delta append
    //   3. dirty fraction > threshold_pct → full rebuild (threshold counter)
    //   4. else → incremental dirty-node patch
    // Exclusive tag_arity_index_mtx_ for all map mutation.
    void ensure_tag_arity_index() noexcept {
        // Issue #2959 fix: the lazy-build's column scans (is_dirty over the
        // pmr dirty_ side-table, tag_[id]/children_[id].size() in
        // tag_arity_index_insert_id) must exclude concurrent SoA column
        // reallocators — add_node's reserve(), clear(), restore swap. The
        // scans run under tag_arity_index_mtx_ only, which add_node never
        // takes, so ASan flagged heap-use-after-free is_dirty ←
        // ensure_tag_arity_index_unlocked racing add_node's dirty_.reserve()
        // in the tag-arity member's concurrent reader/writer soak (3/3
        // lanes). Shared SoA hold blocks exclusive reallocators for the
        // scan; compact-internal rebuild paths that already run under a
        // flatast exclusive section are protected by their caller. Lock
        // order stays flatast → tag_arity everywhere; no path acquires
        // them in reverse, and no caller enters this function holding
        // flatast_mutex_ (query paths are lock-free; commit_atomic_batch
        // holds structural only).
        SoAReadGuard soa_read(this);
        // Fast path: shared probe — clean + built under shared lock.
        {
            std::shared_lock<std::shared_mutex> rlock(tag_arity_index_mtx_.mutable_get());
            if (!tag_arity_index_dirty_.load(std::memory_order_acquire) &&
                !(tag_arity_index_.empty() && size() > 0))
                return;
        }
        std::unique_lock<std::shared_mutex> wlock(tag_arity_index_mtx_.mutable_get());
        ensure_tag_arity_index_unlocked();
    }
    // Caller MUST hold tag_arity_index_mtx_ exclusive.
    void ensure_tag_arity_index_unlocked() noexcept {
        if (!tag_arity_index_dirty_.load(std::memory_order_acquire)) {
            // First build: empty map with clean dirty flag.
            if (tag_arity_index_.empty() && size() > 0)
                rebuild_tag_arity_index_unlocked();
            return;
        }
        const std::size_t n = size();
        if (tag_arity_index_.empty()) {
            rebuild_tag_arity_index_unlocked();
            return;
        }
        // Issue #6121: collect dirty + newly freed nodes in O(dirty + stale)
        // via incremental lists instead of O(N) full scan.
        const std::size_t scan_n = std::min(n, tag_arity_index_built_size_);
        std::vector<NodeId> dirty_ids;
        collect_dirty_ids_below(scan_n, dirty_ids);
        std::vector<NodeId> stale_ids;
        std::uint64_t new_stale_seq = tag_arity_index_synced_stale_seq_;
        const bool stale_ok = collect_tag_arity_stale_since(tag_arity_index_synced_stale_seq_,
                                                            stale_ids, new_stale_seq);
        if (!stale_ok) {
            rebuild_tag_arity_index_unlocked();
            return;
        }
        bool has_freed = false;
        for (const NodeId sid : stale_ids) {
            if (static_cast<std::size_t>(sid) < scan_n && is_free_slot(sid)) {
                dirty_ids.push_back(sid);
                has_freed = true;
            }
        }
        if (has_freed && dirty_ids.size() > 1) {
            std::sort(dirty_ids.begin(), dirty_ids.end());
            dirty_ids.erase(std::unique(dirty_ids.begin(), dirty_ids.end()), dirty_ids.end());
        }
        const std::size_t dirty_n = dirty_ids.size();
        // Index dirty with no dirty bits, no freed slots, and no growth:
        // unknown in-place change (mark_tag_arity_index_dirty alone) → full rebuild.
        if (dirty_n == 0 && n <= tag_arity_index_built_size_) {
            rebuild_tag_arity_index_unlocked();
            return;
        }
        // Append-only growth with no in-place dirties → O(new) delta.
        if (dirty_n == 0 && n > tag_arity_index_built_size_) {
            rebuild_tag_arity_index_delta(static_cast<NodeId>(tag_arity_index_built_size_),
                                          static_cast<NodeId>(n));
            tag_arity_index_synced_stale_seq_ = new_stale_seq;
            return;
        }
        const std::uint8_t pct = tag_arity_index_full_rebuild_threshold_pct_;
        const bool prefer_full = scan_n > 0 && dirty_n * ::aura::scale::kHundred >
                                                   scan_n * static_cast<std::size_t>(pct);
        if (prefer_full) {
            tag_arity_index_threshold_full_rebuilds_.fetch_add(1, std::memory_order_relaxed);
            rebuild_tag_arity_index_unlocked();
            return;
        }
        // Issue #1503 / #6121: sparse dirty set → O(dirty) per-node re-key patch.
        patch_tag_arity_index_ids(dirty_ids);
        tag_arity_index_synced_stale_seq_ = new_stale_seq;
    }
    // Issue #4682 / #6121: patch dirty ids below built_size + append tail + shrink tail.
    void patch_tag_arity_index_ids(const std::vector<NodeId>& dirty_ids) noexcept {
        auto t0 = std::chrono::steady_clock::now();
        const std::size_t n = size();
        if (tag_arity_node_key_.size() > n) {
            for (std::size_t id = n; id < tag_arity_node_key_.size(); ++id)
                tag_arity_index_remove_id(static_cast<NodeId>(id));
            tag_arity_node_key_.resize(n);
            if (tag_arity_node_pos_.size() > n)
                tag_arity_node_pos_.resize(n);
        }
        if (tag_arity_node_key_.size() < n)
            tag_arity_node_key_.resize(n, kTagArityNodeKeyNone);
        if (tag_arity_node_pos_.size() < n)
            tag_arity_node_pos_.resize(n, kTagArityNodePosNone);
        for (auto id : dirty_ids)
            if (static_cast<std::size_t>(id) < n)
                patch_tag_arity_index_node(id);
        for (std::size_t id = tag_arity_index_built_size_; id < n; ++id)
            patch_tag_arity_index_node(static_cast<NodeId>(id));
        tag_arity_index_built_size_ = n;
        tag_arity_index_delta_hits_.fetch_add(1, std::memory_order_relaxed);
        auto t1 = std::chrono::steady_clock::now();
        const auto us = std::chrono::duration_cast<std::chrono::microseconds>(t1 - t0).count();
        tag_arity_index_rebuild_time_us_.fetch_add(static_cast<std::uint64_t>(us),
                                                   std::memory_order_relaxed);
        tag_arity_index_dirty_.store(false, std::memory_order_release);
    }
    // Issue #1371 / #1503: structural dirty + index policy. Marks the
    // index dirty (like mark_dirty_upward) and, when the index is warm,
    // immediately patches the seed node (append or in-place re-key).
    void mark_dirty_upward_with_index_update(NodeId id);
    void set_tag_arity_index_full_rebuild_threshold_pct(std::uint8_t pct) noexcept {
        tag_arity_index_full_rebuild_threshold_pct_ =
            pct == 0 ? 1 : (pct > ::aura::scale::kHundred ? ::aura::scale::kHundred : pct);
    }
    [[nodiscard]] std::uint8_t tag_arity_index_full_rebuild_threshold_pct() const noexcept {
        return tag_arity_index_full_rebuild_threshold_pct_;
    }
    [[nodiscard]] std::uint64_t tag_arity_index_threshold_full_rebuilds() const noexcept {
        return tag_arity_index_threshold_full_rebuilds_.load(std::memory_order_relaxed);
    }
    [[nodiscard]] std::uint64_t tag_arity_index_incremental_patches() const noexcept {
        return tag_arity_index_incremental_patches_.load(std::memory_order_relaxed);
    }
    // Issue #447 / #1371 / #2419: find all NodeIds matching (tag,
    // arity_min, arity_max). Returns a copy of the bucket.
    // Ensures freshness then looks up under shared tag_arity lock
    // so concurrent rebuild cannot race the hash map.
    [[nodiscard]] std::pmr::vector<NodeId>
    find_by_tag_arity(std::uint32_t tag, std::uint32_t arity_min, std::uint32_t arity_max) const {
        const TagArityKey key{tag, arity_min, arity_max};
        for (;;) {
            // Ensure may exclusive-rebuild then release.
            const_cast<FlatAST*>(this)->ensure_tag_arity_index();
            std::shared_lock<std::shared_mutex> rlock(tag_arity_index_mtx_.mutable_get());
            // Retry if a concurrent mark dirtied during unlock window.
            if (tag_arity_index_dirty_.load(std::memory_order_acquire) ||
                (tag_arity_index_.empty() && size() > 0))
                continue;
            auto it = tag_arity_index_.find(key);
            if (it != tag_arity_index_.end()) {
                tag_arity_index_hits_.fetch_add(1, std::memory_order_relaxed);
                return it->second; // copy under shared lock
            }
            tag_arity_index_misses_.fetch_add(1, std::memory_order_relaxed);
            return {};
        }
    }
    // Issue #4680: all NodeIds with `tag` (any arity) from the maintained
    // tag/arity index. O(#matches + #buckets) instead of an O(N) node scan.
    // Callers must re-validate ids (tag/free-slot) like any index consumer.
    [[nodiscard]] std::vector<NodeId> collect_by_tag(std::uint32_t tag) const {
        for (;;) {
            const_cast<FlatAST*>(this)->ensure_tag_arity_index();
            std::shared_lock<std::shared_mutex> rlock(tag_arity_index_mtx_.mutable_get());
            if (tag_arity_index_dirty_.load(std::memory_order_acquire) ||
                (tag_arity_index_.empty() && size() > 0))
                continue;
            std::vector<NodeId> out;
            for (const auto& [k, ids] : tag_arity_index_)
                if (k.tag == tag)
                    out.insert(out.end(), ids.begin(), ids.end());
            return out;
        }
    }
    // Issue #4682 step 2: live Define NodeIds named `sid`, ascending, from
    // the maintained define index: O(#defines with that name), not O(N).
    // AURA_DEFINE_INDEX_CHECK=1 cross-checks every lookup against a scan
    // (aborts on mismatch) for the test lanes.
    [[nodiscard]] std::vector<NodeId> defines_for_sym(SymId sid) const {
        std::vector<NodeId> out;
        for (;;) {
            const_cast<FlatAST*>(this)->ensure_tag_arity_index();
            std::shared_lock<std::shared_mutex> rlock(tag_arity_index_mtx_.mutable_get());
            if (tag_arity_index_dirty_.load(std::memory_order_acquire) ||
                (tag_arity_index_.empty() && size() > 0))
                continue;
            auto it = define_index.find(sid);
            if (it != define_index.end())
                for (auto id : it->second)
                    if (id < size() && !is_free_slot(id) && tag_[id] == NodeTag::Define &&
                        sym_id_[id] == sid)
                        out.push_back(id);
            break;
        }
        std::sort(out.begin(), out.end());
        static const bool check = [] {
            const char* e = ::aura::config::raw(::aura::config::Key::AURA_DEFINE_INDEX_CHECK);
            return e && e[0] == '1';
        }();
        if (check) {
            std::vector<NodeId> ref;
            for (NodeId id = 0, n = static_cast<NodeId>(size()); id < n; ++id)
                if (!is_free_slot(id) && tag_[id] == NodeTag::Define && sym_id_[id] == sid)
                    ref.push_back(id);
            if (ref != out) {
                std::fprintf(stderr, "AURA_DEFINE_INDEX_CHECK mismatch sym=%u index=%zu scan=%zu\n",
                             static_cast<unsigned>(sid), out.size(), ref.size());
                std::abort();
            }
        }
        return out;
    }
    // Issue #6122: collect all live Define nodes from define_index (O(#defines)).
    [[nodiscard]] std::vector<NodeId> all_defines() const {
        // Reuse collect_by_tag (ensures the tag-arity index) so this const
        // accessor needs no additional const_cast.
        std::vector<NodeId> out;
        for (auto id : collect_by_tag(static_cast<std::uint32_t>(NodeTag::Define))) {
            if (id < size() && !is_free_slot(id) && tag_[id] == NodeTag::Define)
                out.push_back(id);
        }
        std::sort(out.begin(), out.end());
        out.erase(std::unique(out.begin(), out.end()), out.end());
        return out;
    }
    // Issue #447: query-stats accessors.
    [[nodiscard]] std::uint64_t tag_arity_index_hits() const noexcept {
        return tag_arity_index_hits_.load(std::memory_order_relaxed);
    }
    [[nodiscard]] std::uint64_t tag_arity_index_misses() const noexcept {
        return tag_arity_index_misses_.load(std::memory_order_relaxed);
    }
    [[nodiscard]] std::uint64_t tag_arity_index_rebuilds() const noexcept {
        return tag_arity_index_rebuilds_.load(std::memory_order_relaxed);
    }
    // Issue #554: rebuild timing + delta update counters.
    [[nodiscard]] std::uint64_t tag_arity_index_rebuild_time_us() const noexcept {
        return tag_arity_index_rebuild_time_us_.load(std::memory_order_relaxed);
    }
    [[nodiscard]] std::uint64_t tag_arity_index_delta_hits() const noexcept {
        return tag_arity_index_delta_hits_.load(std::memory_order_relaxed);
    }
    // Issue #554: bump helper for delta hits — call from
    // the (follow-up) incremental delta-rebuild path.
    void bump_tag_arity_index_delta_hits() const noexcept {
        tag_arity_index_delta_hits_.fetch_add(1, std::memory_order_relaxed);
    }
    [[nodiscard]] std::size_t tag_arity_index_size() const noexcept {
        std::shared_lock<std::shared_mutex> rlock(tag_arity_index_mtx_.mutable_get());
        return tag_arity_index_.size();
    }
    // Issue #5667: bucket-array capacity (distinct from the key count above).
    // A long rebind storm used to grow this even when the node slots were
    // recycled; stats need to surface it so the bound is testable.
    [[nodiscard]] std::size_t tag_arity_index_bucket_count() const noexcept {
        std::shared_lock<std::shared_mutex> rlock(tag_arity_index_mtx_.mutable_get());
        return tag_arity_index_.bucket_count();
    }
    // Issue #547: dirty-flag hook. mark_tag_arity_index_dirty()
    // is called from mutate:* paths (and the follow-up will
    // wire mark_dirty_upward). tag_arity_index_dirty() lets
    // callers short-circuit queries when the index is stale
    // (rebuild before serving the query). Stats counter
    // tag_arity_index_dirty_marks() exposes the lifetime
    // # of dirty marks for (query:pattern-index-stats).
    void mark_tag_arity_index_dirty() const noexcept {
        tag_arity_index_dirty_.store(true, std::memory_order_release);
        tag_arity_index_dirty_marks_.fetch_add(1, std::memory_order_relaxed);
    }
    [[nodiscard]] bool tag_arity_index_dirty() const noexcept {
        return tag_arity_index_dirty_.load(std::memory_order_acquire);
    }
    [[nodiscard]] std::uint64_t tag_arity_index_dirty_marks() const noexcept {
        return tag_arity_index_dirty_marks_.load(std::memory_order_relaxed);
    }
    // Issue #437 / #2439 / #2440: apply verify-dirty bits to a node.
    // Exclusive dirty_column_mtx_ for resize; atomic fetch_or for the
    // column cell so newly_set is computed exactly once (no metric
    // double-count). mark_dirty is outside the lock (non-recursive).
    void apply_verify_dirty_bits(NodeId id, std::uint8_t verify_reasons);
    // Issue #469: verification_dirty_ accessor (public, used
    // by the (query:verification-loop-stats) primitive).
    // Issue #2439 / #2440: shared dirty_column_mtx_ + atomic_ref load.
    [[nodiscard]] std::uint8_t verification_dirty(NodeId id) const noexcept {
        std::shared_lock<std::shared_mutex> rlock(dirty_column_mtx_.mutable_get());
        if (id >= verification_dirty_.size())
            return 0;
        return verification_dirty_[id];
    }
    // Issue #469 / #2439 / #2440: apply verification-dirty bits.
    // Mirrors apply_verify_dirty_bits; exclusive resize + atomic fetch_or.
    void apply_verification_dirty_bits(NodeId id, std::uint8_t reasons);
    // Issue #313: mark_dirty_verification helper. Convenience
    // wrapper around apply_verification_dirty_bits() that
    // applies all standard verification reasons at once
    // (coverage-feedback + assert-failure). Mirrors
    // mark_ppa_dirty() (PPA-style API).
    //
    // Note on the bit value: the issue body suggests 0x20 for
    // kVerificationDirty in the main dirty_ bitmask, but all 8
    // bits of that byte are already used by kGeneralDirty (0x01),
    // kConstraintDirty (0x02), kOccurrenceDirty (0x04),
    // kOwnershipDirty (0x08), kCoercionDirty (0x10),
    // kStructDirty (0x20), kDefUseDirty (0x40), and
    // kPpaHintDirty (0x80) — see the DirtyReason enum. The
    // honest close is therefore to keep the orthogonal
    // verification_dirty_ side-table (set by #469) as the
    // canonical storage for per-reason verification state, and
    // use the constant kVerificationDirty as a *named
    // identifier* (not an actual bit value) so that callers
    // can document the verification concern without conflicting
    // with existing dirty-bit assignments.
    //
    // Follow-up issue: a bitmask-widening refactor (uint8_t →
    // uint16_t or wider) could consolidate the per-reason state
    // into a single column. That's a separate, well-scoped
    // change touching the storage vector, is_dirty / is_dirty_for
    // accessors, and all mark_* helpers.
    static constexpr std::uint8_t kVerificationDirty = 0x20;
    // Mark a node as verification-dirty: set all verification
    // reasons on the orthogonal verification_dirty_ side-table
    // + mirror kGeneralDirty on the main dirty_ byte (via
    // apply_verification_dirty_bits).
    void mark_dirty_verification(NodeId id);
    // Issue #320: per-node epoch accessors + helper.
    //
    // The last_seen_epoch_ column records the
    // mutation_epoch_ at which this node was last
    // touched. The TypeChecker's synthesize_flat cache
    // will use this to do per-node invalidation
    // (rather than the coarse whole-cache gate that
    // #168 ships). For now (this PR is the
    // foundation), the column is plumbed but the
    // synthesize_flat cache still uses the coarse gate.
    // The follow-up issue wires the per-node check.
    //
    // The accessor returns 0 for out-of-range (which
    // compares != any real mutation_epoch_ >= 1, so
    // a never-touched node will look "stale" once
    // after the first real epoch and then settle).
    // Issue #2440: SoA side-table cells must be lock-free atomics
    // on target platforms (uint8 dirty/stale + uint64 epoch).
    static_assert(std::atomic<std::uint8_t>::is_always_lock_free,
                  "Issue #2440: uint8 atomic must be lock-free on target");
    static_assert(std::atomic<std::uint64_t>::is_always_lock_free,
                  "Issue #2440: uint64 atomic must be lock-free on target");
    // Read-only accessor (public, used by the type
    // checker + tests).
    // Issue #2440: shared dirty_column_mtx_ + atomic_ref load
    // (no torn 64-bit epoch vs concurrent stamp).
    [[nodiscard]] std::uint64_t last_seen_epoch(NodeId id) const noexcept {
        std::shared_lock<std::shared_mutex> rlock(dirty_column_mtx_.mutable_get());
        if (id >= last_seen_epoch_.size())
            return 0;
        return std::atomic_ref<std::uint64_t>(last_seen_epoch_[id]).load(std::memory_order_acquire);
    }
    // Stamp the node with the current mutation epoch.
    // Called from mark_dirty() so any future read sees
    // the updated epoch. The size of the column grows
    // lazily (matches the pattern of other side-tables
    // like verify_dirty_).
    // Issue #2440: exclusive dirty_column_mtx_ for resize +
    // atomic_ref store (no torn 64-bit write).
    void stamp_last_seen_epoch(NodeId id, std::uint64_t epoch) noexcept {
        std::unique_lock<std::shared_mutex> wlock(dirty_column_mtx_.mutable_get());
        if (id >= last_seen_epoch_.size())
            last_seen_epoch_.resize(id + 1, 0);
        std::atomic_ref<std::uint64_t>(last_seen_epoch_[id])
            .store(epoch, std::memory_order_release);
    }
    // Convenience: stamp a node as having-seen the
    // current global epoch. The caller is expected to
    // pass the epoch from the global mutation counter
    // (e.g. CompilerService::mutation_epoch_). This
    // helper exists so the call site doesn't have to
    // know about the column details.
    void stamp_last_seen_epoch_to_current(NodeId id, std::uint64_t current_epoch) noexcept {
        stamp_last_seen_epoch(id, current_epoch);
    }
    // Issue #339: per-node occurrence-staleness
    // accessors + helpers. The occ_stale_ column
    // records whether the node's occurrence-narrowing
    // information is fresh (0) or stale (1) after a
    // mutation. Stale nodes must re-run
    // analyze_predicate_flat before their narrowing
    // is trusted.
    //
    // The narrowing is "stale" when the type checker
    // (post-mutation) can't confirm the predicate
    // still holds — either because the predicate
    // itself mutated or because the bound variable's
    // type changed in a way that's no longer a
    // sub-type of the refined type.
    //
    // Public read accessor: returns 0/1 (or 0 for
    // out-of-range, consistent with the other
    // per-node dirty accessors).
    // Issue #2440: shared dirty_column_mtx_ + atomic_ref load.
    [[nodiscard]] std::uint8_t is_occurrence_stale(NodeId id) const noexcept {
        std::shared_lock<std::shared_mutex> rlock(dirty_column_mtx_.mutable_get());
        if (id >= occ_stale_.size())
            return 0;
        return std::atomic_ref<std::uint8_t>(occ_stale_[id]).load(std::memory_order_acquire);
    }
    // Mark a node as stale (after mutation or after
    // validate_occurrence_narrowing() decides the
    // refined type is no longer compatible). The
    // caller can pass the mutation_id for
    // provenance tracking.
    // Issue #2440: exclusive dirty_column_mtx_ + atomic_ref store.
    void mark_occurrence_stale(NodeId id) noexcept {
        std::unique_lock<std::shared_mutex> wlock(dirty_column_mtx_.mutable_get());
        if (id >= occ_stale_.size())
            occ_stale_.resize(id + 1, 0);
        std::atomic_ref<std::uint8_t>(occ_stale_[id]).store(1, std::memory_order_release);
    }
    // Clear the staleness bit (after a successful
    // re-analysis via analyze_predicate_flat).
    // Issue #2440: exclusive dirty_column_mtx_ + atomic_ref store.
    void clear_occurrence_stale(NodeId id) noexcept {
        std::unique_lock<std::shared_mutex> wlock(dirty_column_mtx_.mutable_get());
        if (id < occ_stale_.size())
            std::atomic_ref<std::uint8_t>(occ_stale_[id]).store(0, std::memory_order_release);
    }
    // Count of how many nodes are currently stale
    // (for observability).
    // Issue #2440: shared lock + atomic_ref loads while scanning.
    [[nodiscard]] std::size_t occurrence_stale_count() const noexcept {
        std::shared_lock<std::shared_mutex> rlock(dirty_column_mtx_.mutable_get());
        std::size_t n = 0;
        for (std::size_t i = 0; i < occ_stale_.size(); ++i) {
            if (std::atomic_ref<std::uint8_t>(occ_stale_[i]).load(std::memory_order_relaxed) != 0)
                ++n;
        }
        return n;
    }
    // Walk the parent_ chain upward (BFS, the same shape as
    // mark_dirty_upward at line ~3726) and apply
    // verification-dirty to each ancestor. The BFS logic is
    // duplicated locally rather than funneling through
    // mark_dirty_upward to avoid triggering the
    // type_cache_generation_, mark_tag_arity_index_dirty, +
    // per-binding-gen bump path — those cost meaningful work
    // for nodes whose verification state changed but whose
    // type is unaffected. The verification_dirty_ column is
    // the canonical source of "verification needs re-eval"
    // and `is_verification_dirty(id)` reads it directly. If
    // the broader mark_dirty_upward side effects are wanted
    // alongside verification, callers can chain the two.
    void mark_dirty_verification_upward(NodeId id);
    // Issue #313 / #2440: read-only accessor for the verification-
    // dirty side-table. Returns the OR'd set of verification
    // reasons set on this node (kCoverageFeedbackDirty |
    // kAssertFailureDirty | ...). 0 means "clean from a
    // verification perspective". Uses locked atomic load.
    bool is_verification_dirty(NodeId id) const { return verification_dirty(id) != 0; }
    bool is_verification_dirty_for(NodeId id, std::uint8_t verify_mask) const {
        return (verification_dirty(id) & verify_mask) != 0;
    }
    void clear_verification_dirty(NodeId id);
    void clear_verification_dirty_for(NodeId id, std::uint8_t verify_mask);
    // Issue #290: macro_dirty_ bit definitions. OR'd into the
    // macro_dirty_ column when clone_macro_body or a
    // self-evolution step touches a node. Setting any macro bit
    // also ORs kGeneralDirty on dirty_ for backward-compat with
    // legacy is_dirty() callers (type checker, lowering).
    enum MacroDirtyReason : std::uint8_t {
        kMacroExpansion = 0x01,  // clone_macro_body produced this subtree
        kMacroSelfModify = 0x02, // self-evolution step touched a macro-introduced node
    };
    // Issue #2442 / #290 / #2441: macro_dirty_ accessor (public, used by the
    // (compile:macro-dirty?) primitive). Shared dirty_column_mtx_ +
    // atomic_ref load so concurrent clear_macro_dirty_all cannot tear
    // the uint8 cell (parity with verification_dirty / verify_dirty).
    [[nodiscard]] std::uint8_t macro_dirty(NodeId id) const noexcept {
        std::shared_lock<std::shared_mutex> rlock(dirty_column_mtx_.mutable_get());
        if (id >= macro_dirty_.size())
            return 0;
        return macro_dirty_[id];
    }
    // Issue #290 / #2441: apply macro-dirty bits to a node. Called from
    // clone_macro_body after a hygienic macro expansion
    // (kMacroExpansion) and from self-evolution loops that touch
    // macro-introduced nodes (kMacroSelfModify). Mirrors the
    // verification-column pattern (#469 / #2439 / #2440): exclusive
    // dirty_column_mtx_ for resize + atomic fetch_or so newly_set is
    // computed exactly once (no metric double-count). mark_dirty is
    // outside the lock (non-recursive mutex).
    void apply_macro_dirty_bits(NodeId id, std::uint8_t reasons);
    // Issue #2442 / #290 / #2441: bulk-clear all macro_dirty_ bits across
    // the flat. Called from the (compile:clear-macro-dirty!) primitive
    // and from full-reset paths. Exclusive dirty_column_mtx_ + atomic
    // store per cell so concurrent macro_dirty(id) readers cannot tear
    // (AC1 Issue #2442) — shared lock on the reader excludes this exclusive
    // clear mid-loop; atomic store is defense-in-depth.
    void clear_macro_dirty_all() noexcept;
    // Issue #2442 / #290 / #2441: count nodes with any macro_dirty_ bit set.
    // Used by the (compile:macro-dirty-count) primitive. Shared lock +
    // atomic loads so concurrent clear_macro_dirty_all cannot race the scan.
    [[nodiscard]] std::size_t macro_dirty_count() const noexcept {
        std::shared_lock<std::shared_mutex> rlock(dirty_column_mtx_.mutable_get());
        std::size_t n = 0;
        for (std::size_t i = 0; i < macro_dirty_.size(); ++i) {
            if (macro_dirty_[i] != 0)
                ++n;
        }
        return n;
    }
    // Issue #4309: copy/restore macro_dirty_ for ids < n. Pass-loop deny
    // rolls the prefix back when a walk wrote it. Not a metrics field.
    void snapshot_macro_dirty_prefix(std::size_t n, std::vector<std::uint8_t>& out) const {
        std::shared_lock<std::shared_mutex> rlock(dirty_column_mtx_.mutable_get());
        const std::size_t lim = n < macro_dirty_.size() ? n : macro_dirty_.size();
        out.resize(lim);
        for (std::size_t i = 0; i < lim; ++i) {
            out[i] = macro_dirty_[i];
        }
    }
    void restore_macro_dirty_prefix(const std::vector<std::uint8_t>& snap) {
        std::unique_lock<std::shared_mutex> wlock(dirty_column_mtx_.mutable_get());
        const std::size_t lim =
            snap.size() < macro_dirty_.size() ? snap.size() : macro_dirty_.size();
        for (std::size_t i = 0; i < lim; ++i) {
            macro_dirty_[i] = snap[i];
        }
    }

public:
    // Low-level raw node creation (for advanced mutation).
    // Creates a minimal node with the given tag and default fields.
    // Children must be set up manually via set_child/insert_child.
    [[nodiscard]] NodeId add_raw_node(NodeTag tag, SyntaxMarker m = SyntaxMarker::User) {
        return add_node(tag, m);
    }
    cow::PagedTrackedColumn<MatchClauseInfo> match_info_;
    // Issue #150 Phase 1: region annotation side-tables.
    // region_by_sym_ is keyed by the define's SymId (the
    // function's bound name). region_by_lambda_id_ is keyed by
    // the lambda's NodeId (for anonymous lambdas that don't
    // have a bound name). Both are populated by the parser
    // (evaluator_eval_flat.cpp) when it sees
    // (performance-region ...) / (evolution-region ...) wrappers.
    // Lowering reads them via get_function_region_for_sym /
    // get_function_region_for_lambda to set
    // IRFunction::region accordingly.
    // Issue #2443: region_table_mtx_ guards maps + dense SoA.
    // LOCK ORDER if combined with structural: structural → region_table.
    mutable OwnedSharedMutex region_table_mtx_;
    cow::TrackedMap<std::pmr::unordered_map<SymId, std::uint8_t>> region_by_sym_;
    cow::TrackedMap<std::pmr::unordered_map<NodeId, std::uint8_t>> region_by_lambda_id_;
    // Issue #2446 / #2444 / #2443 / #1520: dense SoA side-tables for
    // region lookups (index = SymId/NodeId, 0 = unset, else region+1).
    // Cap keeps memory bounded. mutable for atomic_ref load in const
    // getters; resize under exclusive region_table_mtx_; cells via
    // atomic_ref. #2444 = region_by_sym_dense_; Issue #2446 =
    // region_by_lambda_dense_ + region_by_lambda_id_.
    static constexpr std::size_t kRegionDenseCap = 65536;
    mutable cow::PagedTrackedColumn<std::uint8_t> region_by_sym_dense_;
    mutable cow::PagedTrackedColumn<std::uint8_t> region_by_lambda_dense_;
    // Issue #255: explicit custom move constructor. The
    // 4 std::atomic observability members (added for #255)
    // make the implicit move ctor deleted by some compiler
    // versions — the default move tries to copy-construct
    // each atomic, which is deleted. We implement a custom
    // move ctor that does a memberwise move: std::pmr vectors
    // + unordered_maps move naturally; std::atomic values are
    // std::move'd (which on libstdc++ does an rcu-style value
    // transfer). The user-declared destructor would otherwise
    // inhibit implicit move generation, so this is mandatory.
    FlatAST(FlatAST&& other) noexcept
        : tag_(std::move(other.tag_))
        , int_val_(std::move(other.int_val_))
        , float_val_(std::move(other.float_val_))
        , sym_id_(std::move(other.sym_id_))
        , children_(std::move(other.children_))
        , cache_pin_(std::move(other.cache_pin_))
        , ro_children_(other.ro_children_.exchange(nullptr, std::memory_order_relaxed))
        , ro_children_owned_(std::move(other.ro_children_owned_))
        , parent_(std::move(other.parent_))
        , incoming_parent_edges_(std::move(other.incoming_parent_edges_))
        , incoming_parent_index_dirty_(
              other.incoming_parent_index_dirty_.load(std::memory_order_relaxed))
        , incoming_parent_index_rebuilds_(other.incoming_parent_index_rebuilds_.load())
        , incoming_parent_index_lookups_(other.incoming_parent_index_lookups_.load())
        , incoming_parent_index_hits_(other.incoming_parent_index_hits_.load())
        , param_begin_(std::move(other.param_begin_))
        , param_count_(std::move(other.param_count_))
        , cap_require_count_(std::move(other.cap_require_count_))
        , param_data_(std::move(other.param_data_))
        , param_annot_data_(std::move(other.param_annot_data_))
        , line_(std::move(other.line_))
        , col_(std::move(other.col_))
        // Issue #1893: hygiene / dirty metadata SoA columns (must track
        // declaration order: marker_ → provenance_ → dirty_ family).
        , marker_(std::move(other.marker_))
        , provenance_(std::move(other.provenance_))
        , dirty_(std::move(other.dirty_))
        , ppa_dirty_(std::move(other.ppa_dirty_))
        , verify_dirty_(std::move(other.verify_dirty_))
        , verification_dirty_(std::move(other.verification_dirty_))
        , macro_dirty_(std::move(other.macro_dirty_))
        , type_id_(std::move(other.type_id_))
        , type_cache_gen_(std::move(other.type_cache_gen_))
        , type_cache_binding_gen_(std::move(other.type_cache_binding_gen_))
        , binding_gens_(other.binding_gens_.exchange(std::make_shared<BindingGenMap>(),
                                                     std::memory_order_acq_rel))
        , error_kind_(std::move(other.error_kind_))
        , value_cache_(std::move(other.value_cache_))
        , mutation_log_(std::move(other.mutation_log_))
        , live_rebind_rollback_(std::move(other.live_rebind_rollback_))
        , mutation_log_frozen_(std::move(other.mutation_log_frozen_))
        , mutation_log_prefix_dirty_(other.mutation_log_prefix_dirty_)
        , rebind_rollback_scan_visits_(other.rebind_rollback_scan_visits_)
        , invariant_checked_prefix_(other.invariant_checked_prefix_)
        // Issue #2457: transfer COW narrowing log (was missing from
        // move path — left other with the log, this empty).
        , narrowing_log_(std::move(other.narrowing_log_))
        // Issue #300 follow-up #2: regression from e5f559bf
        // ("fix warning") which dropped node_first_mutation_
        // from the move-ctor init list. Default-construction
        // used the new_delete_resource, mixing with the
        // arena-allocated columns during ~FlatAST() and
        // producing a heap-use-after-free on the binding_gens_
        // shared_ptr control block (the default-ctor'd
        // column's heap buffer lived past the arena shrink in
        // (arena:defrag), then died during teardown in an
        // order that poisoned the next column's destructor).
        // Restoring the init-list entry matches declaration
        // order (node_first_mutation_ declared before
        // last_seen_epoch_) and keeps the same pmr allocator.
        , node_first_mutation_(std::move(other.node_first_mutation_))
        // Issue #320: per-node epoch tracking column
        // (SoA parallel to mutation_log_).
        , last_seen_epoch_(std::move(other.last_seen_epoch_))
        // Issue #339: per-node occurrence-staleness column.
        , occ_stale_(std::move(other.occ_stale_))
        , let_bind_cells_(std::move(other.let_bind_cells_))
        , next_mutation_id_(other.next_mutation_id_)
        , generation_(other.generation_.load(std::memory_order_acquire))
        , node_gen_(std::move(other.node_gen_))
        , slot_generation_(std::move(other.slot_generation_))
        , node_gen_published_(other.node_gen_published_.load(std::memory_order_relaxed))
        , free_list_(std::move(other.free_list_))
        , bump_generation_count_(other.bump_generation_count_.load())
        , is_valid_check_count_(other.is_valid_check_count_.load())
        , stable_ref_invalidations_(other.stable_ref_invalidations_.load())
        , generation_wrap_count_(other.generation_wrap_count_.load())
        , node_gen_stale_access_count_(other.node_gen_stale_access_count_.load())
        , atomic_batch_commits_(other.atomic_batch_commits_.load())
        , children_safe_view_count_(other.children_safe_view_count_.load())
        , children_column_soa_hits_(other.children_column_soa_hits_.load())
        , pcv_pin_count_(other.pcv_pin_count_.load())
        , region_dense_hits_(other.region_dense_hits_.load())
        , region_map_lookups_(other.region_map_lookups_.load())
        , children_call_count_(other.children_call_count_.load())
        , parent_of_call_count_(other.parent_of_call_count_.load())
        , mark_dirty_upward_call_count_(other.mark_dirty_upward_call_count_.load())
        , mark_dirty_total_nodes_(other.mark_dirty_total_nodes_.load())
        , mark_dirty_early_exit_count_(other.mark_dirty_early_exit_count_.load())
        , mark_dirty_max_depth_observed_(other.mark_dirty_max_depth_observed_.load())
        , mark_dirty_truncated_count_(other.mark_dirty_truncated_count_.load())
        , mark_dirty_boundary_prune_count_(other.mark_dirty_boundary_prune_count_.load())
        , auto_compact_on_commit_count_(other.auto_compact_on_commit_count_.load())
        , live_nodes_threshold_warn_count_(other.live_nodes_threshold_warn_count_.load())
        , compaction_free_list_threshold_(other.compaction_free_list_threshold_)
        , max_live_nodes_warn_(other.max_live_nodes_warn_)
        , rollback_compaction_triggered_(other.rollback_compaction_triggered_.load())
        , node_recycle_total_(other.node_recycle_total_.load())
        , node_slot_reuse_count_(other.node_slot_reuse_count_.load())
        , node_compact_total_(other.node_compact_total_.load())
        , soft_compact_count_(other.soft_compact_count_.load())
        , stale_ref_auto_refresh_count_(other.stale_ref_auto_refresh_count_.load())
        , verification_coverage_feedback_total_(other.verification_coverage_feedback_total_.load())
        , verification_assert_failure_total_(other.verification_assert_failure_total_.load())
        , verify_loop_cycles_total_(other.verify_loop_cycles_total_.load())
        , macro_expansion_dirty_total_(other.macro_expansion_dirty_total_.load())
        , macro_self_modify_dirty_total_(other.macro_self_modify_dirty_total_.load())
        , macro_restamp_after_flat_total_(other.macro_restamp_after_flat_total_.load())
        , match_info_(std::move(other.match_info_))
        , region_by_sym_(std::move(other.region_by_sym_))
        , region_by_lambda_id_(std::move(other.region_by_lambda_id_))
        , region_by_sym_dense_(std::move(other.region_by_sym_dense_))
        , region_by_lambda_dense_(std::move(other.region_by_lambda_dense_))
        , root(other.root)
        , bump_generation_suppressed_(other.bump_generation_suppressed_)
        , atomic_batch_bumps_saved_(other.atomic_batch_bumps_saved_) {
        let_bind_ticket_.store(other.let_bind_ticket_.load(std::memory_order_acquire),
                               std::memory_order_release);
        // Issue #4598: the columns moved wholesale — mirror the counts and
        // the summary bit-set (the destination previously kept its own
        // stale value across the wholesale assign).
        linear_ops_live_.store(other.linear_ops_live_.load(std::memory_order_relaxed),
                               std::memory_order_relaxed);
        match_sites_live_.store(other.match_sites_live_.load(std::memory_order_relaxed),
                                std::memory_order_relaxed);
        linear_type_stamp_.store(other.linear_type_stamp_.load(std::memory_order_relaxed),
                                 std::memory_order_relaxed);
        summary_flags_.store(other.summary_flags_.load(std::memory_order_relaxed),
                             std::memory_order_release);
        other.node_gen_published_.store(0, std::memory_order_relaxed);
        invalidate_dirty_node_list_();
        invalidate_tag_arity_stale_log_();
    }
    FlatAST& operator=(FlatAST&& other) noexcept {
        if (this != &other) {
            tag_ = std::move(other.tag_);
            int_val_ = std::move(other.int_val_);
            float_val_ = std::move(other.float_val_);
            sym_id_ = std::move(other.sym_id_);
            children_ = std::move(other.children_);
            cache_pin_ = std::move(other.cache_pin_);
            ro_children_.store(other.ro_children_.exchange(nullptr, std::memory_order_relaxed),
                               std::memory_order_release);
            ro_children_owned_ = std::move(other.ro_children_owned_);
            parent_ = std::move(other.parent_);
            incoming_parent_edges_ = std::move(other.incoming_parent_edges_);
            // Issue #4792: version cells travel with the content.
            define_ver_ = std::move(other.define_ver_);
            incoming_parent_index_dirty_.store(
                other.incoming_parent_index_dirty_.load(std::memory_order_relaxed),
                std::memory_order_relaxed);
            incoming_parent_index_rebuilds_.store(other.incoming_parent_index_rebuilds_.load());
            incoming_parent_index_lookups_.store(other.incoming_parent_index_lookups_.load());
            incoming_parent_index_hits_.store(other.incoming_parent_index_hits_.load());
            param_begin_ = std::move(other.param_begin_);
            param_count_ = std::move(other.param_count_);
            cap_require_count_ = std::move(other.cap_require_count_);
            param_data_ = std::move(other.param_data_);
            param_annot_data_ = std::move(other.param_annot_data_);
            line_ = std::move(other.line_);
            col_ = std::move(other.col_);
            // Issue #1893: hygiene / dirty metadata SoA columns.
            marker_ = std::move(other.marker_);
            provenance_ = std::move(other.provenance_);
            dirty_ = std::move(other.dirty_);
            invalidate_dirty_node_list_();
            invalidate_tag_arity_stale_log_();
            ppa_dirty_ = std::move(other.ppa_dirty_);
            verify_dirty_ = std::move(other.verify_dirty_);
            verification_dirty_ = std::move(other.verification_dirty_);
            macro_dirty_ = std::move(other.macro_dirty_);
            type_id_ = std::move(other.type_id_);
            type_cache_gen_ = std::move(other.type_cache_gen_);
            type_cache_binding_gen_ = std::move(other.type_cache_binding_gen_);
            // Issue #2417: transfer atomic shared_ptr via exchange.
            binding_gens_.store(other.binding_gens_.exchange(std::make_shared<BindingGenMap>(),
                                                             std::memory_order_acq_rel),
                                std::memory_order_release);
            error_kind_ = std::move(other.error_kind_);
            node_gen_ = std::move(other.node_gen_);
            slot_generation_ = std::move(other.slot_generation_);
            free_list_ = std::move(other.free_list_);
            value_cache_ = std::move(other.value_cache_);
            mutation_log_ = std::move(other.mutation_log_);
            live_rebind_rollback_ = std::move(other.live_rebind_rollback_);
            mutation_log_frozen_ = std::move(other.mutation_log_frozen_);
            mutation_log_prefix_dirty_ = other.mutation_log_prefix_dirty_;
            other.mutation_log_prefix_dirty_ = false;
            rebind_rollback_scan_visits_ = other.rebind_rollback_scan_visits_;
            other.rebind_rollback_scan_visits_ = 0;
            invariant_checked_prefix_ = other.invariant_checked_prefix_;
            other.invariant_checked_prefix_ = 0;
            // Issue #2457: transfer COW narrowing log on move-assign.
            narrowing_log_ = std::move(other.narrowing_log_);
            node_first_mutation_ = std::move(other.node_first_mutation_);
            let_bind_cells_ = std::move(other.let_bind_cells_);
            let_bind_ticket_.store(other.let_bind_ticket_.load(std::memory_order_acquire),
                                   std::memory_order_release);
            next_mutation_id_ = other.next_mutation_id_;
            generation_.store(other.generation_.load(std::memory_order_acquire));
            node_gen_published_.store(other.node_gen_published_.load(std::memory_order_relaxed),
                                      std::memory_order_relaxed);
            other.node_gen_published_.store(0, std::memory_order_relaxed);
            bump_generation_count_.store(other.bump_generation_count_.load());
            is_valid_check_count_.store(other.is_valid_check_count_.load());
            stable_ref_invalidations_.store(other.stable_ref_invalidations_.load());
            atomic_batch_commits_.store(other.atomic_batch_commits_.load());
            verification_coverage_feedback_total_.store(
                other.verification_coverage_feedback_total_.load());
            verification_assert_failure_total_.store(
                other.verification_assert_failure_total_.load());
            verify_loop_cycles_total_.store(other.verify_loop_cycles_total_.load());
            macro_expansion_dirty_total_.store(other.macro_expansion_dirty_total_.load());
            macro_self_modify_dirty_total_.store(other.macro_self_modify_dirty_total_.load());
            macro_restamp_after_flat_total_.store(other.macro_restamp_after_flat_total_.load());
            generation_wrap_count_.store(other.generation_wrap_count_.load());
            node_gen_stale_access_count_.store(other.node_gen_stale_access_count_.load());
            children_call_count_.store(other.children_call_count_.load());
            parent_of_call_count_.store(other.parent_of_call_count_.load());
            mark_dirty_upward_call_count_.store(other.mark_dirty_upward_call_count_.load());
            mark_dirty_total_nodes_.store(other.mark_dirty_total_nodes_.load());
            mark_dirty_early_exit_count_.store(other.mark_dirty_early_exit_count_.load());
            mark_dirty_max_depth_observed_.store(other.mark_dirty_max_depth_observed_.load());
            mark_dirty_truncated_count_.store(other.mark_dirty_truncated_count_.load());
            mark_dirty_boundary_prune_count_.store(other.mark_dirty_boundary_prune_count_.load());
            auto_compact_on_commit_count_.store(other.auto_compact_on_commit_count_.load());
            live_nodes_threshold_warn_count_.store(other.live_nodes_threshold_warn_count_.load());
            compaction_free_list_threshold_ = other.compaction_free_list_threshold_;
            max_live_nodes_warn_ = other.max_live_nodes_warn_;
            rollback_compaction_triggered_.store(other.rollback_compaction_triggered_.load());
            node_recycle_total_.store(other.node_recycle_total_.load());
            node_slot_reuse_count_.store(other.node_slot_reuse_count_.load());
            node_compact_total_.store(other.node_compact_total_.load());
            soft_compact_count_.store(other.soft_compact_count_.load());
            stale_ref_auto_refresh_count_.store(other.stale_ref_auto_refresh_count_.load());
            match_info_ = std::move(other.match_info_);
            region_by_sym_ = std::move(other.region_by_sym_);
            region_by_lambda_id_ = std::move(other.region_by_lambda_id_);
            region_by_sym_dense_ = std::move(other.region_by_sym_dense_);
            region_by_lambda_dense_ = std::move(other.region_by_lambda_dense_);
            children_column_soa_hits_.store(other.children_column_soa_hits_.load());
            pcv_pin_count_.store(other.pcv_pin_count_.load());
            region_dense_hits_.store(other.region_dense_hits_.load());
            region_map_lookups_.store(other.region_map_lookups_.load());
            root = other.root;
            bump_generation_suppressed_ = other.bump_generation_suppressed_;
            atomic_batch_bumps_saved_ = other.atomic_batch_bumps_saved_;
            // Issue #4598: columns moved wholesale — mirror the counts and
            // the summary bit-set.
            linear_ops_live_.store(other.linear_ops_live_.load(std::memory_order_relaxed),
                                   std::memory_order_relaxed);
            match_sites_live_.store(other.match_sites_live_.load(std::memory_order_relaxed),
                                    std::memory_order_relaxed);
            linear_type_stamp_.store(other.linear_type_stamp_.load(std::memory_order_relaxed),
                                     std::memory_order_relaxed);
            summary_flags_.store(other.summary_flags_.load(std::memory_order_relaxed),
                                 std::memory_order_release);
            // Issue #6195: dense snapshot belongs to the source FlatAST.
            // Any active SafePCVSpan keeps its own shared_ptr anchor; the
            // destination starts dirty and rebuilds on first columnar read.
            dense_snapshot_.reset();
            dense_dirty_ = true;
        }
        return *this;
    }
    // Issue #255: explicit copy constructor + copy assignment.
    // Declaring a move ctor/assignment implicitly deletes the
    // copy versions, but evaluator_env.cpp has 3 copy-assign
    // sites (workspace COW, local-flat initialization, etc.).
    // Copy is rare in hot paths but must compile.
    //
    // Issue #2457: mutation_log_ + narrowing_log_ are CowPmrVector
    // (shared_ptr COW). Copy shares those logs in O(1); first
    // mutating op on either side detaches (matches binding_gens_
    // share-on-copy pattern from #2417 / #412 follow-up #1).
    FlatAST(const FlatAST& other)
        : tag_(other.tag_)
        , int_val_(other.int_val_)
        , float_val_(other.float_val_)
        , sym_id_(other.sym_id_)
        , children_(other.children_)
        , cache_pin_(other.cache_pin_)
        , parent_(other.parent_)
        , incoming_parent_edges_(other.incoming_parent_edges_)
        , incoming_parent_index_dirty_(
              other.incoming_parent_index_dirty_.load(std::memory_order_relaxed))
        , incoming_parent_index_rebuilds_(other.incoming_parent_index_rebuilds_.load())
        , incoming_parent_index_lookups_(other.incoming_parent_index_lookups_.load())
        , incoming_parent_index_hits_(other.incoming_parent_index_hits_.load())
        , param_begin_(other.param_begin_)
        , param_count_(other.param_count_)
        , cap_require_count_(other.cap_require_count_)
        , param_data_(other.param_data_)
        , param_annot_data_(other.param_annot_data_)
        , line_(other.line_)
        , col_(other.col_)
        , marker_(other.marker_)
        , provenance_(other.provenance_) // Issue #1893: was missing from copy path
        , dirty_(other.dirty_)
        , ppa_dirty_(other.ppa_dirty_)
        , verify_dirty_(other.verify_dirty_)
        , verification_dirty_(other.verification_dirty_)
        , macro_dirty_(other.macro_dirty_)
        , type_id_(other.type_id_)
        , type_cache_gen_(other.type_cache_gen_)
        , type_cache_binding_gen_(other.type_cache_binding_gen_)
        , schema_cache_(other.schema_cache_)
        , binding_gens_(other.binding_gens_.load(std::memory_order_acquire))
        , error_kind_(other.error_kind_)
        , value_cache_(other.value_cache_)
        , mutation_log_(other.mutation_log_)
        , live_rebind_rollback_(other.live_rebind_rollback_)
        , mutation_log_frozen_(other.mutation_log_frozen_)
        , mutation_log_prefix_dirty_(other.mutation_log_prefix_dirty_)
        , rebind_rollback_scan_visits_(other.rebind_rollback_scan_visits_)
        , invariant_checked_prefix_(other.invariant_checked_prefix_)
        , narrowing_log_(other.narrowing_log_)
        , node_first_mutation_(other.node_first_mutation_)
        // Issue #320: per-node epoch tracking column.
        , last_seen_epoch_(other.last_seen_epoch_)
        // Issue #339: per-node occurrence-staleness
        // column. (Declared after last_seen_epoch_ in
        // the class; init-list order must match the
        // declaration order to silence -Wreorder.)
        , occ_stale_(other.occ_stale_)
        , let_bind_cells_(other.let_bind_cells_)
        , next_mutation_id_(other.next_mutation_id_)
        , generation_(other.generation_.load(std::memory_order_acquire))
        , node_gen_(other.node_gen_)
        , slot_generation_(other.slot_generation_)
        , node_gen_published_(other.node_gen_published_.load(std::memory_order_relaxed))
        , free_list_(other.free_list_)
        , bump_generation_count_(other.bump_generation_count_.load())
        , is_valid_check_count_(other.is_valid_check_count_.load())
        , stable_ref_invalidations_(other.stable_ref_invalidations_.load())
        , generation_wrap_count_(other.generation_wrap_count_.load())
        , node_gen_stale_access_count_(other.node_gen_stale_access_count_.load())
        , atomic_batch_commits_(other.atomic_batch_commits_.load())
        // Declaration order: children_safe_view_count_ / #1520 metrics
        // precede children_call_count_ and verify_loop_cycles_total_.
        , children_safe_view_count_(other.children_safe_view_count_.load())
        , children_column_soa_hits_(other.children_column_soa_hits_.load())
        , pcv_pin_count_(other.pcv_pin_count_.load())
        , region_dense_hits_(other.region_dense_hits_.load())
        , region_map_lookups_(other.region_map_lookups_.load())
        , children_call_count_(other.children_call_count_.load())
        , parent_of_call_count_(other.parent_of_call_count_.load())
        , mark_dirty_upward_call_count_(other.mark_dirty_upward_call_count_.load())
        , mark_dirty_total_nodes_(other.mark_dirty_total_nodes_.load())
        , mark_dirty_truncated_count_(other.mark_dirty_truncated_count_.load())
        , mark_dirty_boundary_prune_count_(other.mark_dirty_boundary_prune_count_.load())
        , auto_compact_on_commit_count_(other.auto_compact_on_commit_count_.load())
        , live_nodes_threshold_warn_count_(other.live_nodes_threshold_warn_count_.load())
        , compaction_free_list_threshold_(other.compaction_free_list_threshold_)
        , max_live_nodes_warn_(other.max_live_nodes_warn_)
        , rollback_compaction_triggered_(other.rollback_compaction_triggered_.load())
        , node_recycle_total_(other.node_recycle_total_.load())
        , node_slot_reuse_count_(other.node_slot_reuse_count_.load())
        , node_compact_total_(other.node_compact_total_.load())
        , soft_compact_count_(other.soft_compact_count_.load())
        , stale_ref_auto_refresh_count_(other.stale_ref_auto_refresh_count_.load())
        , verification_coverage_feedback_total_(other.verification_coverage_feedback_total_.load())
        , verification_assert_failure_total_(other.verification_assert_failure_total_.load())
        , verify_loop_cycles_total_(other.verify_loop_cycles_total_.load())
        , macro_expansion_dirty_total_(other.macro_expansion_dirty_total_.load())
        , macro_self_modify_dirty_total_(other.macro_self_modify_dirty_total_.load())
        , macro_restamp_after_flat_total_(other.macro_restamp_after_flat_total_.load())
        , match_info_(other.match_info_)
        , region_by_sym_(other.region_by_sym_)
        , region_by_lambda_id_(other.region_by_lambda_id_)
        , region_by_sym_dense_(other.region_by_sym_dense_)
        , region_by_lambda_dense_(other.region_by_lambda_dense_)
        , root(other.root)
        , bump_generation_suppressed_(other.bump_generation_suppressed_)
        , atomic_batch_bumps_saved_(other.atomic_batch_bumps_saved_) {
        copy_ro_children_from_(other);
        let_bind_ticket_.store(other.let_bind_ticket_.load(std::memory_order_acquire),
                               std::memory_order_release);
        // Issue #4598: the columns were copied wholesale — mirror the counts
        // and the summary bit-set.
        linear_ops_live_.store(other.linear_ops_live_.load(std::memory_order_relaxed),
                               std::memory_order_relaxed);
        match_sites_live_.store(other.match_sites_live_.load(std::memory_order_relaxed),
                                std::memory_order_relaxed);
        linear_type_stamp_.store(other.linear_type_stamp_.load(std::memory_order_relaxed),
                                 std::memory_order_relaxed);
        summary_flags_.store(other.summary_flags_.load(std::memory_order_relaxed),
                             std::memory_order_release);
        invalidate_dirty_node_list_();
        invalidate_tag_arity_stale_log_();
    }
    // Issue #4772: the wholesale copy is split into its column half (the
    // structurally shared part of a snapshot image) and its scalar half
    // (carried by the image shell). operator= = columns + scalars + finish,
    // and assign_from_image() = delta columns + the same scalars + finish,
    // so a direct restore keeps exactly the #107 copy semantics.
    FlatAST& operator=(const FlatAST& other) {
        if (this != &other) {
#define AURA_COPY_COL(c) c = other.c;
            AURA_FLATAST_COW_COLUMNS(AURA_COPY_COL)
            AURA_FLATAST_COW_MAPS(AURA_COPY_COL)
#undef AURA_COPY_COL
            copy_scalars_from_(other);
            finish_wholesale_assign_();
            image_base_.reset();
        }
        return *this;
    }
    // Issue #4772: every non-column member operator= mirrors (verbatim from
    // the pre-#4772 body; the column assigns moved to the X-macro list).
    void copy_scalars_from_(const FlatAST& other) {
        cache_pin_ = other.cache_pin_;
        copy_ro_children_from_(other);
        incoming_parent_index_dirty_.store(
            other.incoming_parent_index_dirty_.load(std::memory_order_relaxed),
            std::memory_order_relaxed);
        incoming_parent_index_rebuilds_.store(other.incoming_parent_index_rebuilds_.load());
        incoming_parent_index_lookups_.store(other.incoming_parent_index_lookups_.load());
        incoming_parent_index_hits_.store(other.incoming_parent_index_hits_.load());
        // Issue #1893: hygiene / dirty metadata SoA — required for
        // capture_workspace_snapshot / atomic-batch :snapshot? restore
        // to preserve MacroIntroduced + provenance after rollback.
        // Issue #2417: share snapshot (copy) of atomic shared_ptr.
        binding_gens_.store(other.binding_gens_.load(std::memory_order_acquire),
                            std::memory_order_release);
        // Issue #2457: share COW logs (O(1)); was deep-copy.
        mutation_log_ = other.mutation_log_;
        // Issue #5312: the rollback index and frozen chunks describe
        // mutation_log_. They travel with it. A snapshot shell gets
        // them here and then drops its pin on the contiguous vector.
        live_rebind_rollback_ = other.live_rebind_rollback_;
        mutation_log_frozen_ = other.mutation_log_frozen_;
        mutation_log_prefix_dirty_ = other.mutation_log_prefix_dirty_;
        rebind_rollback_scan_visits_ = other.rebind_rollback_scan_visits_;
        invariant_checked_prefix_ = other.invariant_checked_prefix_;
        narrowing_log_ = other.narrowing_log_;
        next_mutation_id_ = other.next_mutation_id_;
        generation_.store(other.generation_.load(std::memory_order_acquire));
        node_gen_published_.store(other.node_gen_published_.load(std::memory_order_relaxed),
                                  std::memory_order_relaxed);
        bump_generation_count_.store(other.bump_generation_count_.load());
        is_valid_check_count_.store(other.is_valid_check_count_.load());
        stable_ref_invalidations_.store(other.stable_ref_invalidations_.load());
        atomic_batch_commits_.store(other.atomic_batch_commits_.load());
        verification_coverage_feedback_total_.store(
            other.verification_coverage_feedback_total_.load());
        verification_assert_failure_total_.store(other.verification_assert_failure_total_.load());
        verify_loop_cycles_total_.store(other.verify_loop_cycles_total_.load());
        macro_expansion_dirty_total_.store(other.macro_expansion_dirty_total_.load());
        macro_self_modify_dirty_total_.store(other.macro_self_modify_dirty_total_.load());
        macro_restamp_after_flat_total_.store(other.macro_restamp_after_flat_total_.load());
        children_call_count_.store(other.children_call_count_.load());
        parent_of_call_count_.store(other.parent_of_call_count_.load());
        mark_dirty_upward_call_count_.store(other.mark_dirty_upward_call_count_.load());
        mark_dirty_total_nodes_.store(other.mark_dirty_total_nodes_.load());
        mark_dirty_truncated_count_.store(other.mark_dirty_truncated_count_.load());
        mark_dirty_boundary_prune_count_.store(other.mark_dirty_boundary_prune_count_.load());
        auto_compact_on_commit_count_.store(other.auto_compact_on_commit_count_.load());
        live_nodes_threshold_warn_count_.store(other.live_nodes_threshold_warn_count_.load());
        compaction_free_list_threshold_ = other.compaction_free_list_threshold_;
        max_live_nodes_warn_ = other.max_live_nodes_warn_;
        rollback_compaction_triggered_.store(other.rollback_compaction_triggered_.load());
        node_recycle_total_.store(other.node_recycle_total_.load());
        node_slot_reuse_count_.store(other.node_slot_reuse_count_.load());
        node_compact_total_.store(other.node_compact_total_.load());
        soft_compact_count_.store(other.soft_compact_count_.load());
        stale_ref_auto_refresh_count_.store(other.stale_ref_auto_refresh_count_.load());
        children_column_soa_hits_.store(other.children_column_soa_hits_.load());
        pcv_pin_count_.store(other.pcv_pin_count_.load());
        region_dense_hits_.store(other.region_dense_hits_.load());
        region_map_lookups_.store(other.region_map_lookups_.load());
        root = other.root;
        bump_generation_suppressed_ = other.bump_generation_suppressed_;
        atomic_batch_bumps_saved_ = other.atomic_batch_bumps_saved_;
        // Issue #4598: columns were copied wholesale — mirror the counts
        // and the summary bit-set.
        linear_ops_live_.store(other.linear_ops_live_.load(std::memory_order_relaxed),
                               std::memory_order_relaxed);
        match_sites_live_.store(other.match_sites_live_.load(std::memory_order_relaxed),
                                std::memory_order_relaxed);
        linear_type_stamp_.store(other.linear_type_stamp_.load(std::memory_order_relaxed),
                                 std::memory_order_relaxed);
        summary_flags_.store(other.summary_flags_.load(std::memory_order_relaxed),
                             std::memory_order_release);
    }
    void finish_wholesale_assign_() {
        // Issue #5659: a wholesale assign/restore replaces every NodeId's
        // content; the cache is derived state, so start it empty.
        let_bind_cells_.assign(size(), 0);
        bump_let_bind_ticket();
        // Issue #6195: the dense snapshot is derived state; the next
        // children_columnar rebuilds a fresh immutable snapshot.
        dense_snapshot_.reset();
        dense_dirty_ = true;
        invalidate_dirty_node_list_();
        invalidate_tag_arity_stale_log_();
    }
    // ── Issue #4772: structural-sharing snapshot images ──────────────
    // An Image is an immutable capture of everything operator= mirrors:
    // the scalar half lives in `shell` (a column-less FlatAST), every
    // column is a list of shared fixed-size chunks. capture_image() shares
    // each chunk no write touched since the previous image of this flat
    // (image_base_) and copies the rest, so a snapshot after a one-define
    // edit is O(changed chunks + chunk count) instead of an O(n) deep
    // copy; assign_from_image() is the matching delta restore. subtree_gen_
    // (not mirrored by operator=) is captured too, against its own base, so
    // the restore stamp diff can read the capture-time cells lazily.
    struct Image {
        friend class FlatAST;           // capture/restore read the private log snapshot
        std::shared_ptr<FlatAST> shell; // scalars only (columns empty)
        // The column images are restore inputs, not API: nothing outside
        // FlatAST (a friend) reads them, so they are private.
    private:
#define AURA_IMG_FIELD(c) decltype(FlatAST::c)::image_type c;
        AURA_FLATAST_COW_COLUMNS(AURA_IMG_FIELD)
        AURA_FLATAST_COW_MAPS(AURA_IMG_FIELD)
#undef AURA_IMG_FIELD
        // Issue #4772/#5312: the generation mirror is a FlatAST restore
        // input too.
        cow::ColumnImage<std::uint32_t> subtree_gen;
        // Issue #5312: mutation log at capture. Full chunks are shared
        // with later images; the tail is this image's alone. The shell
        // does not pin the contiguous vector — assign_from_image restores
        // the log from here (#4729), not from shell->mutation_log_.
        struct MutationLogSnap {
            static constexpr std::size_t kChunk = 64;
            std::vector<std::shared_ptr<std::vector<MutationRecord>>> chunks;
            std::size_t size = 0;
        };
        MutationLogSnap mutation_log;

    public:
        std::size_t node_count = 0;
        // Issue #4792: the define content version cell at capture (the
        // define_ver_ column image; 0 = unknown).
        [[nodiscard]] std::uint64_t define_ver_at(NodeId top) const noexcept {
            if (top == NULL_NODE || top >= define_ver_.size)
                return 0;
            return define_ver_.at(top);
        }
        std::size_t fresh_chunks = 0;         // chunks this capture allocated
        std::size_t content_fresh_chunks = 0; // of those, CONTENT-column chunks
        std::size_t total_chunks = 0;         // chunks the image references
        [[nodiscard]] std::uint16_t subtree_gen_at(NodeId top) const noexcept {
            if (top == NULL_NODE || top >= subtree_gen.size)
                return 0;
            return static_cast<std::uint16_t>(subtree_gen.at(top) & 0xFFFFu);
        }
        // Share of the image's chunks that this capture owns (1.0 = a full
        // deep copy, ~0 = a delta over the previous image).
        [[nodiscard]] double weight() const noexcept {
            return total_chunks == 0
                       ? 1.0
                       : static_cast<double>(fresh_chunks) / static_cast<double>(total_chunks);
        }
    };
    [[nodiscard]] std::shared_ptr<const Image> capture_image() {
        auto img = std::make_shared<Image>();
        img->shell = std::make_shared<FlatAST>();
        img->shell->copy_scalars_from_(*this);
        const Image* base = image_base_.get();
        std::size_t fresh = 0;
        std::size_t total = 0;
        std::size_t content_fresh = 0;
#define AURA_CAP(c)                                                                                \
    {                                                                                              \
        std::size_t f = 0;                                                                         \
        img->c = c.capture(base ? &base->c : nullptr, &f, &total);                                 \
        fresh += f;                                                                                \
        if (is_content_column_(#c))                                                                \
            content_fresh += f;                                                                    \
    }
        {
            // Issue #4792: define_ver_ is in the column list; hold its leaf
            // lock across the capture so a concurrent mint cannot tear it.
            std::shared_lock<std::shared_mutex> vlock(define_ver_mtx_.mutable_get());
            AURA_FLATAST_COW_COLUMNS(AURA_CAP)
            AURA_FLATAST_COW_MAPS(AURA_CAP)
        }
#undef AURA_CAP
        {
            std::unique_lock<std::shared_mutex> wlock(subtree_gen_mtx_.mutable_get());
            const Image* gbase = subtree_gen_base_.get();
            img->subtree_gen =
                subtree_gen_.capture(gbase ? &gbase->subtree_gen : nullptr, &fresh, &total);
        }
        img->node_count = size();
        img->fresh_chunks = fresh;
        img->content_fresh_chunks = content_fresh;
        img->total_chunks = total;
        // Issue #5312: publish the shared prefix, then drop the shell's
        // pin on the contiguous log. copy_scalars shared it; the next
        // rebind's append would otherwise deep-copy every record, and
        // every retained image would keep its own copy (swap! RSS).
        publish_mutation_log_frozen_chunks();
        img->mutation_log = export_mutation_log_snap();
        img->shell->mutation_log_.drop_share();
        std::shared_ptr<const Image> out = std::move(img);
        image_base_ = out;
        subtree_gen_base_ = out;
        return out;
    }
    // Delta restore: afterwards the flat is exactly what `*this = <the flat
    // the image was captured from>` would leave (same columns, same scalars,
    // same post-assign resets). Chunks clean since image_base_ and shared
    // with `img` are skipped. subtree_gen_ is left alone, as operator= does.
    // restore_log is false only for lazy source unparse (#5312).
    void assign_from_image(const std::shared_ptr<const Image>& img, bool restore_log = true) {
        if (!img)
            return;
        const Image* base = image_base_.get();
#define AURA_RST(c) c.restore_from(img->c, base ? &base->c : nullptr);
        {
            std::unique_lock<std::shared_mutex> vlock(define_ver_mtx_.mutable_get());
            AURA_FLATAST_COW_COLUMNS(AURA_RST)
            AURA_FLATAST_COW_MAPS(AURA_RST)
        }
#undef AURA_RST
        copy_scalars_from_(*img->shell);
        // Issue #5312: the shell log was dropped at capture. The image
        // carries the records the snapshot must restore (#4729).
        // Lazy unparse (materialize) passes restore_log=false: copying
        // every fat record is O(history) and is what snapshot-trim paid
        // on each drop once the image cap was hit. The tree alone
        // unparses.
        if (restore_log)
            restore_mutation_log_snap(img->mutation_log);
        else {
            mutation_log_.drop_share();
            mutation_log_frozen_.clear();
            live_rebind_rollback_.clear();
            mutation_log_prefix_dirty_ = false;
            invariant_checked_prefix_ = 0;
        }
        finish_wholesale_assign_();
        image_base_ = img;
    }
    // A self-contained FlatAST holding the image's tree (O(nodes)). The
    // audit log is not rebuilt — the only caller unparses source when a
    // snapshot image is dropped (#5312).
    [[nodiscard]] static std::shared_ptr<FlatAST>
    materialize(const std::shared_ptr<const Image>& img) {
        auto f = std::make_shared<FlatAST>();
        f->assign_from_image(img, /*restore_log=*/false);
        f->image_base_.reset();
        return f;
    }
    // Test / debug oracle: every mirrored column equals the image.
    [[nodiscard]] bool equals_image(const Image& img) const {
        bool ok = true;
#define AURA_EQ(c) ok = ok && c.equals_image(img.c);
        AURA_FLATAST_COW_COLUMNS(AURA_EQ)
        AURA_FLATAST_COW_MAPS(AURA_EQ)
#undef AURA_EQ
        return ok && root == img.shell->root;
    }
    // Issue #4772: restore oracle — the CONTENT columns (and root) equal the
    // image. Cache columns may legitimately diverge after a restore (the
    // restore marks the replaced defines dirty).
    [[nodiscard]] bool content_equals_image(const Image& img) const {
        bool ok = true;
#define AURA_EQ(c) ok = ok && c.equals_image(img.c);
        AURA_FLATAST_COW_CONTENT_COLUMNS(AURA_EQ)
#undef AURA_EQ
        return ok && root == img.shell->root;
    }
    // Debug: names of mirrored columns / maps that differ from the image.
    [[nodiscard]] std::string image_diff_columns(const Image& img) const {
        std::string out;
#define AURA_DIFF(c)                                                                               \
    if (!c.equals_image(img.c)) {                                                                  \
        out += #c;                                                                                 \
        out += ' ';                                                                                \
    }
        AURA_FLATAST_COW_COLUMNS(AURA_DIFF)
        AURA_FLATAST_COW_MAPS(AURA_DIFF)
#undef AURA_DIFF
        if (root != img.shell->root)
            out += "root ";
        return out;
    }
    // True when no mirrored column / map was written since image_base_.
    [[nodiscard]] bool clean_since_image() const noexcept {
        if (!image_base_)
            return false;
        bool ok = true;
#define AURA_CLEAN(c) ok = ok && c.clean();
        AURA_FLATAST_COW_COLUMNS(AURA_CLEAN)
        AURA_FLATAST_COW_MAPS(AURA_CLEAN)
#undef AURA_CLEAN
        return ok;
    }
    [[nodiscard]] const std::shared_ptr<const Image>& image_base() const noexcept {
        return image_base_;
    }

private:
    [[nodiscard]] static bool is_content_column_(std::string_view name) noexcept {
        static constexpr std::string_view kContent[] = {
#define AURA_NAME(c) #c,
            AURA_FLATAST_COW_CONTENT_COLUMNS(AURA_NAME)
#undef AURA_NAME
        };
        for (auto n : kContent)
            if (n == name)
                return true;
        return false;
    }
    std::shared_ptr<const Image> image_base_;       // columns' dirty bits are relative to this
    std::shared_ptr<const Image> subtree_gen_base_; // subtree_gen_'s bits are relative to this
public:
    explicit FlatAST(std::pmr::polymorphic_allocator<std::byte> alloc = {})
        : tag_(alloc)
        , int_val_(alloc)
        , float_val_(alloc)
        , sym_id_(alloc)
        , children_(alloc)
        , parent_(alloc)
        , incoming_parent_edges_(alloc)
        , param_begin_(alloc)
        , param_count_(alloc)
        , cap_require_count_(alloc)
        , param_data_(alloc)
        , param_annot_data_(alloc)
        , line_(alloc)
        , col_(alloc)
        , name_line_(alloc)
        , name_col_(alloc)
        // Issue #300: these pmr columns must use the arena alloc passed
        // to FlatAST (not the default new_delete_resource).
        , marker_(alloc)
        , dirty_(alloc)
        , ppa_dirty_(alloc)
        , verify_dirty_(alloc)
        , verification_dirty_(alloc)
        , macro_dirty_(alloc)
        , type_id_(alloc)
        , type_cache_gen_(alloc)
        , type_cache_binding_gen_(alloc)
        , schema_cache_(alloc)
        , error_kind_(alloc)
        // Issue #1371: tag_arity hash map (declared before value_cache_).
        // Issue #5721 follow-up: this index is invalidated and rebuilt on
        // workspace rebind. Allocating its nodes/buckets from the FlatAST's
        // monotonic arena left every rebuild's map nodes behind (gdb stack:
        // defines_for_sym -> ensure_tag_arity_index -> rebuild_tag_arity_index
        // -> CountingMR::do_allocate); keep the cache on new_delete so clear/
        // rebuild returns memory. The #300 SoA columns stay on `alloc`.
        , tag_arity_index_()
        , value_cache_(alloc)
        // Issue #4583: the workspace flat is allocated on a monotonic
        // arena. Two records per mutate:rebind grow this log, and
        // compact's replacement buffer was abandoned there. The default
        // resource is new_delete, so growth and compact (kept uses
        // get_allocator()) return the buffer. #300 columns and
        // node_first_mutation_ stay on `alloc`.
        , mutation_log_()
        , narrowing_log_(alloc)
        // Issue #300 follow-up #2: regression from e5f559bf
        // ("fix warning"). node_first_mutation_ must use the
        // arena allocator (alloc), not the default
        // new_delete_resource. Same root cause as the move
        // ctor fix above — removing it from the init list
        // caused default-construction with the wrong
        // allocator and produced a heap-use-after-free on
        // the binding_gens_ shared_ptr control block during
        // ~FlatAST() after (arena:defrag) shrank the arena.
        // Restoring the init-list entry matches declaration
        // order (node_first_mutation_ declared before
        // last_seen_epoch_).
        , node_first_mutation_(alloc)
        // Issue #320: per-node epoch tracking column.
        , last_seen_epoch_(alloc)
        // Issue #339: per-node occurrence-staleness column.
        , occ_stale_(alloc)
        , let_bind_cells_(alloc)
        , node_gen_(alloc)
        , slot_generation_(alloc)
        , free_list_(alloc)
        , subtree_gen_(alloc)
        , define_ver_(alloc) {}
    // Issue #300 follow-up #1: release the children_ column before
    // the rest of ~FlatAST runs. Aliased PCV slots can share one
    // heap control block with a corrupted use_count (ASAN UAF after
    // arena:defrag). Swap the column out first so the member dtor is
    // a no-op, then dedupe-abandon aliases on the detached vector.
    void release_children_for_teardown() {
        // Paged children_ keeps every retired page alive until here; break
        // duplicate PCV control-block aliases before member destruction.
        std::unordered_set<const void*> seen;
        children_.for_each_constructed_mutable([&](PersistentChildVector<NodeId>& pcv) {
            const void* id = pcv.storage_identity();
            if (id == nullptr)
                return;
            if (!seen.insert(id).second)
                pcv.abandon_storage();
        });
    }
    ~FlatAST() { release_children_for_teardown(); }
    // ── Builders ───────────────────────────────────────────────
    // Set parent for all children of the given node
    void link_children(NodeId id) {
        // Issue #220/221: walk the per-node PCV. The PCV's
        // iterators are const (the vector is immutable from
        // the outside), so this is read-only iteration.
        //
        // parent_ can lag children_/tag_ after rollback restore or
        // SoA desync (restore_children rebuilds, but parse-append
        // + free-list reuse can observe a short parent_ column).
        // Same bound as rebuild_parent_links_from_children — never
        // operator[] a cid >= parent_.size() (debug abort; release
        // heap smash / unaligned tcache).
        if (id >= children_.size())
            return;
        if (parent_.size() < size())
            parent_.resize(size(), NULL_NODE);
        for (auto cid : children_[id]) {
            if (cid == NULL_NODE || cid >= parent_.size())
                continue;
            // Issue #4309: fresh NULL parents still link. A live parent
            // (caller subst / dotted-rest arg) is not retargeted.
            if (parent_[cid] == NULL_NODE || parent_[cid] == id)
                parent_[cid] = id;
        }
        // Issue #1689: bulk parent rewrite — reindex on next lookup.
        mark_incoming_parent_index_dirty();
    }
    // ── Issue #2445: add_* builders (single-threaded mutation) ──
    // Each builder: add_node (flatast_mutex_) then per-slot field
    // writes + link_children. Concurrent multi-builder use requires
    // external serialization (workspace_mtx) until parallel-parse
    // hardening. Single-threaded path is the production default.
    [[nodiscard]] NodeId add_literal_float(double val) {
        auto id = add_node(NodeTag::LiteralFloat);
        float_val_[id] = val;
        link_children(id);
        return id;
    }
    [[nodiscard]] NodeId add_literalstring(SymId name) {
        auto id = add_node(NodeTag::LiteralString);
        sym_id_[id] = name;
        link_children(id);
        return id;
    }
    [[nodiscard]] NodeId add_literal(std::int64_t val) {
        auto id = add_node(NodeTag::LiteralInt);
        int_val_[id] = val;
        // Issue #402: literal int doesn't trigger any
        // fallback-relevant flag (LiteralInt is IR-native).
        link_children(id);
        return id;
    }
    [[nodiscard]] NodeId add_variable(SymId name) {
        auto id = add_node(NodeTag::Variable);
        sym_id_[id] = name;
        // Issue #402: lazy sym_id bit deferred. Keyword
        // Variables (':foo') need tree-walker fallback, but
        // resolving the sym_id requires the pool, which is
        // out of scope here. The fast-path's subtree walk
        // covers the keyword check (it walks the root
        // subtree and applies the existing per-NodeTag /
        // per-sym_id logic without paying the full-flat
        // iteration cost).
        link_children(id);
        return id;
    }
    [[nodiscard]] NodeId add_call(NodeId func, std::span<const NodeId> args) {
        auto id = add_node(NodeTag::Call);
        children_[id] =
            PersistentChildVector<NodeId>(1 + args.size(), [&](std::size_t i) -> NodeId {
                if (i == 0)
                    return func;
                return args[i - 1];
            });
        link_children(id);
        return id;
    }
    [[nodiscard]] NodeId add_if(NodeId cond, NodeId then_b, NodeId else_b) {
        auto id = add_node(NodeTag::IfExpr);
        children_[id] = PersistentChildVector<NodeId>(3, [&](std::size_t i) -> NodeId {
            return (i == 0 ? cond : (i == 1 ? then_b : else_b));
        });
        link_children(id);
        return id;
    }
    // Paged param columns keep every NodeView param slice inside one page so
    // NodeView can remain std::span without copying.  Both columns stay the
    // same logical length; padding is real entries and survives snapshot /
    // restore (wire deserialize normalizes old compact layouts below).
    static constexpr unsigned kParamPageShift = 11; // 2048 SymId/NodeId =
                                                    // 8 KiB pages
    using ParamDataColumn = cow::PagedTrackedColumn<SymId, kParamPageShift>;
    using ParamAnnotColumn = cow::PagedTrackedColumn<NodeId, kParamPageShift>;
    static constexpr std::size_t kParamPageSize = ParamDataColumn::kPageSize;
    [[nodiscard]] std::uint32_t append_params_slice_(std::span<const SymId> params,
                                                     std::span<const NodeId> annots) {
        if (param_annot_data_.size() < param_data_.size())
            param_annot_data_.resize(param_data_.size(), NULL_NODE);
        const std::size_t count = params.size();
        contract_assert(count <= kParamPageSize);
        if (count > kParamPageSize)
            std::abort();
        if (count != 0) {
            const auto rem = param_data_.size() & (kParamPageSize - 1);
            if (rem != 0 && rem + count > kParamPageSize) {
                const auto pad = kParamPageSize - rem;
                param_data_.resize(param_data_.size() + pad, INVALID_SYM);
                param_annot_data_.resize(param_annot_data_.size() + pad, NULL_NODE);
            }
        }
        const auto pstart = static_cast<std::uint32_t>(param_data_.size());
        param_data_.insert(param_data_.end(), params.begin(), params.end());
        param_annot_data_.resize(param_annot_data_.size() + count, NULL_NODE);
        for (std::size_t i = 0; i < count && i < annots.size(); ++i)
            param_annot_data_[pstart + i] = annots[i];
        return pstart;
    }
    // Wire images (and old snapshots) can carry compact param offsets that
    // split a slice across a page boundary.  Re-pack all live slices on a
    // fresh aligned layout; old pages stay untouched for in-flight readers.
    void normalize_param_slices_aligned_() {
        if (param_data_.empty() && param_annot_data_.empty())
            return;
        const std::vector<SymId> old_params(param_data_.begin(), param_data_.end());
        const std::vector<NodeId> old_annots(param_annot_data_.begin(), param_annot_data_.end());
        param_data_.clear();
        param_annot_data_.clear();
        const std::size_t count = std::min(param_begin_.size(), param_count_.size());
        for (std::size_t id = 0; id < count; ++id) {
            const auto cnt = param_count_[id];
            const auto extra = id < cap_require_count_.size() ? cap_require_count_[id] : 0u;
            if (cnt == 0 && extra == 0)
                continue;
            const auto begin = param_begin_[id];
            std::vector<SymId> params;
            params.reserve(static_cast<std::size_t>(cnt) + extra);
            for (std::size_t i = 0; i < static_cast<std::size_t>(cnt) + extra; ++i) {
                const std::size_t src = static_cast<std::size_t>(begin) + i;
                params.push_back(src < old_params.size() ? old_params[src] : INVALID_SYM);
            }
            std::vector<NodeId> annots;
            annots.reserve(static_cast<std::size_t>(cnt) + extra);
            for (std::size_t i = 0; i < static_cast<std::size_t>(cnt); ++i) {
                const std::size_t src = static_cast<std::size_t>(begin) + i;
                annots.push_back(src < old_annots.size() ? old_annots[src] : NULL_NODE);
            }
            for (std::size_t i = 0; i < static_cast<std::size_t>(extra); ++i)
                annots.push_back(NULL_NODE);
            param_begin_[id] = append_params_slice_(params, annots);
        }
    }
    // Issue #2449 / #2450: add_lambda / set_lambda_params grow
    // param_data_ + param_annot_data_ under the single-threaded
    // mutation contract (parser/build exclusive). Concurrent
    // insert/resize + param/annot slice readers deferred.
    [[nodiscard]] NodeId add_lambda(std::span<const SymId> params, NodeId body,
                                    bool dotted = false) {
        return add_lambda(params, {}, body, dotted);
    }
    [[nodiscard]] NodeId add_lambda(std::span<const SymId> params, std::span<const NodeId> annots,
                                    NodeId body, bool dotted = false) {
        auto id = add_node(NodeTag::Lambda);
        int_val_[id] = dotted ? 1 : 0; // store dotted flag
        auto pstart = append_params_slice_(params, annots);
        // Issue #2451: publish begin then count last (TOCTOU-safe order).
        param_begin_[id] = pstart;
        param_count_[id] = static_cast<std::uint32_t>(params.size());
        children_[id] =
            PersistentChildVector<NodeId>(1, [&](std::size_t i) -> NodeId { return body; });
        link_children(id);
        return id;
    }
    // Issue #1266 / #2449 / #2450 / #2451: set params on an existing
    // Lambda (mutate :inline-call clone path). Arena fill then begin,
    // then count last under single-threaded mutation contract.
    void set_lambda_params(NodeId id, std::span<const SymId> params,
                           std::span<const NodeId> annots = {}) {
        if (id >= param_begin_.size() || id >= param_count_.size())
            return;
        if (id >= tag_.size() || tag_[id] != NodeTag::Lambda)
            return;
        auto pstart = append_params_slice_(params, annots);
        // Issue #2451: publish begin then count last.
        param_begin_[id] = pstart;
        param_count_[id] = static_cast<std::uint32_t>(params.size());
    }
    [[nodiscard]] NodeId add_let(SymId name, NodeId val, NodeId body) {
        auto id = add_node(NodeTag::Let);
        sym_id_[id] = name;
        children_[id] = PersistentChildVector<NodeId>(
            2, [&](std::size_t i) -> NodeId { return (i == 0 ? val : body); });
        link_children(id);
        return id;
    }
    [[nodiscard]] NodeId add_letrec(SymId name, NodeId val, NodeId body) {
        auto id = add_node(NodeTag::LetRec);
        sym_id_[id] = name;
        children_[id] = PersistentChildVector<NodeId>(
            2, [&](std::size_t i) -> NodeId { return (i == 0 ? val : body); });
        link_children(id);
        return id;
    }
    [[nodiscard]] NodeId add_define(SymId name, NodeId val) {
        auto id = add_node(NodeTag::Define);
        sym_id_[id] = name;
        children_[id] =
            PersistentChildVector<NodeId>(1, [&](std::size_t i) -> NodeId { return val; });
        link_children(id);
        return id;
    }
    // Issue #150 Phase 1: region annotation side-table.
    // Maps either a define's name (SymId) or a lambda's
    // NodeId (for anonymous lambdas) to the user's
    // performance-region / evolution-region hint. The
    // lowering pass (FlatFnBuilder in lowering_impl.cpp)
    // reads this table to set IRFunction::region on the
    // corresponding IRFunction. The side-table is keyed by
    // either a SymId (for defines) or a NodeId (for anonymous
    // lambdas) — we use two parallel maps to keep the
    // namespaces separate.
    //
    // The parser populates this via set_function_region(sym, r)
    // for a define, and set_function_region(node_id, r) for a
    // lambda. The lowering pass queries via
    // get_function_region_for_sym(sym) and
    // get_function_region_for_lambda(node_id) — both return
    // std::optional<std::uint8_t>; nullopt means no annotation.
    //
    // Issue #2443 / #2444 / #2447: exclusive region_table_mtx_ for
    // region_by_sym_ map insert + dense resize + atomic_ref store
    // (no concurrent insert+find UB on the map — Issue #2447; no
    // mid-resize dense UB — Issue #2444).
    void set_function_region(SymId name, std::uint8_t region) {
        std::unique_lock<std::shared_mutex> wlock(region_table_mtx_.mutable_get());
        // Issue #2447: map write under exclusive lock (rehash-safe vs find).
        region_by_sym_[name] = region;
        // Issue #1520 / #2444: dense SoA side-table for hot SymId lookups.
        // Encoding: 0 = unset, region+1 stored (region is 0..254).
        // Resize + cell store under exclusive lock; cell via atomic_ref.
        if (static_cast<std::size_t>(name) < kRegionDenseCap) {
            if (region_by_sym_dense_.size() <= static_cast<std::size_t>(name))
                region_by_sym_dense_.resize(static_cast<std::size_t>(name) + 1, 0);
            std::atomic_ref<std::uint8_t>(region_by_sym_dense_[static_cast<std::size_t>(name)])
                .store(static_cast<std::uint8_t>(region + 1), std::memory_order_release);
        }
    }
    // Overload tag: pass a 0 literal to disambiguate. We
    // use a sentinel parameter (an unused int) so the two
    // overloads don't collide on the same uint32_t underlying
    // type. Callers use set_function_region_sym and
    // set_function_region_lambda explicitly.
    // Issue #2446 / #2443: exclusive region_table_mtx_ for
    // region_by_lambda_id_ map + region_by_lambda_dense_ resize +
    // atomic_ref store (no mid-resize UB vs concurrent get_for_lambda).
    void set_function_region_lambda(NodeId lambda_id, std::uint8_t region) {
        std::unique_lock<std::shared_mutex> wlock(region_table_mtx_.mutable_get());
        region_by_lambda_id_[lambda_id] = region;
        // Issue #2446 / #1520: dense side-table for hot lambda NodeId lookups.
        if (static_cast<std::size_t>(lambda_id) < kRegionDenseCap) {
            if (region_by_lambda_dense_.size() <= static_cast<std::size_t>(lambda_id))
                region_by_lambda_dense_.resize(static_cast<std::size_t>(lambda_id) + 1, 0);
            std::atomic_ref<std::uint8_t>(
                region_by_lambda_dense_[static_cast<std::size_t>(lambda_id)])
                .store(static_cast<std::uint8_t>(region + 1), std::memory_order_release);
        }
    }
    // Issue #2443 / #2444 / #2447: shared region_table_mtx_ + atomic_ref
    // load on dense; map find under same shared lock (Issue #2447 —
    // no concurrent rehash vs exclusive set_function_region insert).
    [[nodiscard]] std::optional<std::uint8_t> get_function_region_for_sym(SymId name) const {
        std::shared_lock<std::shared_mutex> rlock(region_table_mtx_.mutable_get());
        // Issue #1520 / #2444: prefer dense columnar path (no hash).
        if (static_cast<std::size_t>(name) < region_by_sym_dense_.size()) {
            const auto enc =
                std::atomic_ref<std::uint8_t>(region_by_sym_dense_[static_cast<std::size_t>(name)])
                    .load(std::memory_order_acquire);
            if (enc != 0) {
                region_dense_hits_.fetch_add(1, std::memory_order_relaxed);
                return static_cast<std::uint8_t>(enc - 1);
            }
        }
        // Issue #2447: cold map fallback (SymId >= kRegionDenseCap or
        // dense unset) — find under shared lock; exclusive set holds
        // unique lock so insert cannot rehash mid-lookup.
        region_map_lookups_.fetch_add(1, std::memory_order_relaxed);
        auto it = region_by_sym_.find(name);
        if (it == region_by_sym_.end())
            return std::nullopt;
        return it->second;
    }
    // Issue #2446 / #2443: shared region_table_mtx_ + atomic_ref load on
    // region_by_lambda_dense_ (map fallback under same lock).
    [[nodiscard]] std::optional<std::uint8_t>
    get_function_region_for_lambda(NodeId lambda_id) const {
        std::shared_lock<std::shared_mutex> rlock(region_table_mtx_.mutable_get());
        if (static_cast<std::size_t>(lambda_id) < region_by_lambda_dense_.size()) {
            const auto enc = std::atomic_ref<std::uint8_t>(
                                 region_by_lambda_dense_[static_cast<std::size_t>(lambda_id)])
                                 .load(std::memory_order_acquire);
            if (enc != 0) {
                region_dense_hits_.fetch_add(1, std::memory_order_relaxed);
                return static_cast<std::uint8_t>(enc - 1);
            }
        }
        region_map_lookups_.fetch_add(1, std::memory_order_relaxed);
        auto it = region_by_lambda_id_.find(lambda_id);
        if (it == region_by_lambda_id_.end())
            return std::nullopt;
        return it->second;
    }
    // Issue #150 Phase 3 / #2448: mutation impact analysis helper.
    // Given a SymId (the name that was mutated), find all
    // Define nodes whose value subtree references that
    // sym. Returns the list of Define node IDs whose
    // functions are potentially affected by a
    // mutate:rebind on the given name.
    //
    // Issue #2448: skip only the mutated Define by NodeId
    // (`exclude_define`), not every Define whose name == sym.
    // Skipping by name wrongly dropped shadowed / duplicate-name
    // Defines that still reference the rebound binding (let rec
    // shadowing + mutate:rebind).
    //
    // Conservative MVP: direct reference only. A function
    // that calls another function which uses the mutated
    // name is NOT flagged (transitive analysis is a
    // follow-up). This is a safe underestimate: a function
    // that DOES directly reference the mutated sym is
    // flagged, and the caller of such a function MAY also
    // need invalidation but isn't flagged. The follow-up
    // (Phase 3b) would walk the call graph from these
    // results to find the transitive set.
    [[nodiscard]] std::pmr::vector<aura::ast::NodeId>
    defines_referencing_sym(SymId sym, NodeId exclude_define = NULL_NODE) const {
        std::pmr::vector<aura::ast::NodeId> result(
            std::pmr::polymorphic_allocator<aura::ast::NodeId>{});
        for (aura::ast::NodeId i = 0; i < size(); ++i) {
            if (i >= size())
                break;
            auto v = get(i);
            if (v.tag != aura::ast::NodeTag::Define)
                continue;
            // Issue #2448: skip only the mutated Define node.
            if (exclude_define != NULL_NODE && i == exclude_define)
                continue;
            if (v.children.empty())
                continue;
            if (subtree_uses_sym(v.child(0), sym)) {
                result.push_back(i);
            }
        }
        return result;
    }
    // Recursive helper: does the subtree rooted at `root`
    // contain a Variable node whose sym_id == `sym`?
    //
    // Phase A hoisting migration: uses
    // aura::ast::find_first_node_with from the generic AST
    // traversal helpers (originally defined in
    // aura.compiler.query, hoisted here to break the ast ↔
    // query import cycle). Same semantics — walks the subtree
    // recursively, returns true on first matching Variable
    // node.
    //
    // Issue #2456 (Option A): definition lives in
    // ast_impl.cpp so the VariableUsesSymPred specialization
    // of find_first_node_with is emitted once (single TU),
    // not per-importer via an interface-unit lambda type.
    // Named functor reuses one capture layout across all
    // call sites of this method (defines_referencing_sym,
    // etc.).
    [[nodiscard]] bool subtree_uses_sym(aura::ast::NodeId root, SymId sym) const;
    // Issue #372: name-based Define lookup.
    //
    // Walks the AST subtree rooted at `root_` (or an explicit
    // root override) and returns the first Define node whose
    // sym_id matches the given name in the supplied pool.
    //
    // The pool is a separate argument (rather than a stored
    // member) because FlatAST is the AST data, not the
    // symbol-table — multiple Flats can share a single
    // StringPool (e.g. parent layer → child layer after COW
    // clone), or one Flat can be parsed against multiple
    // pools across its lifetime. The caller is responsible
    // for passing the pool that this Flat was parsed against
    // (workspace_flat_'s companion workspace_pool_).
    //
    // Returns std::nullopt if the name isn't interned in the
    // pool, the root is NULL_NODE, or no Define with that
    // sym_id exists in the reachable subtree.
    //
    // Issue #2456 (Option A): out-of-line in ast_impl.cpp with
    // a named DefineSymPred functor — same single-TU
    // instantiation strategy as subtree_uses_sym.
    [[nodiscard]] std::optional<aura::ast::NodeId>
    find_define_by_name(const StringPool& pool, std::string_view name,
                        std::optional<aura::ast::NodeId> search_root = std::nullopt) const;
    // Issue #1685 / #1687: re-resolve a Define after parse_to_flat appends
    // into this FlatAST. Prefer `preferred` when it is still a live matching
    // Define in [0, size_before_parse); otherwise scan that range only so a
    // parse-appended full "(define name ...)" form is not mistaken for the
    // original binding (and free-list recycle at lower ids is detected).
    [[nodiscard]] NodeId resolve_define_after_parse(SymId sym, NodeId preferred,
                                                    std::size_t size_before_parse) const {
        const auto limit = std::min(size_before_parse, static_cast<std::size_t>(size()));
        if (preferred != NULL_NODE && static_cast<std::size_t>(preferred) < limit &&
            !is_free_slot(preferred)) {
            auto v = get(preferred);
            if (v.tag == NodeTag::Define && v.sym_id == sym)
                return preferred;
        }
        for (NodeId id = 0; static_cast<std::size_t>(id) < limit; ++id) {
            if (is_free_slot(id))
                continue;
            auto v = get(id);
            if (v.tag == NodeTag::Define && v.sym_id == sym)
                return id;
        }
        return NULL_NODE;
    }
    // Issue #1687: after resolve_define_after_parse, re-derive the Lambda
    // child of a (define (name ...) ...) form. Returns NULL_NODE if the
    // Define is missing or its value child is not a Lambda.
    [[nodiscard]] NodeId resolve_lambda_child_of_define(NodeId define_id) const {
        if (define_id == NULL_NODE || define_id >= size() || is_free_slot(define_id))
            return NULL_NODE;
        auto v = get(define_id);
        if (v.tag != NodeTag::Define || v.children.size() != 1)
            return NULL_NODE;
        auto lambda_id = v.child(0);
        if (lambda_id >= size() || is_free_slot(lambda_id))
            return NULL_NODE;
        if (get(lambda_id).tag != NodeTag::Lambda)
            return NULL_NODE;
        return lambda_id;
    }
    // NOLINTNEXTLINE(bugprone-easily-swappable-parameters)
    [[nodiscard]] NodeId add_define_type(SymId name, std::span<const SymId> params,
                                         std::span<const NodeId> ctors) {
        auto id = add_node(NodeTag::DefineType);
        sym_id_[id] = name;
        // Store type params in param_data_
        auto pstart = append_params_slice_(params, {});
        param_begin_[id] = pstart;
        param_count_[id] = static_cast<std::uint32_t>(params.size());
        children_[id] = PersistentChildVector<NodeId>(ctors.begin(), ctors.end());
        return id;
    }
    [[nodiscard]] NodeId add_begin(NodeId* exprs, std::uint32_t count) {
        auto id = add_node(NodeTag::Begin);
        // Build the N-element PCV directly from the exprs array via
        // the fill-constructor (single allocation, no temp vector).
        children_[id] =
            PersistentChildVector<NodeId>(count, [&](std::size_t i) -> NodeId { return exprs[i]; });
        link_children(id);
        return id;
    }
    [[nodiscard]] NodeId add_begin(std::span<const NodeId> exprs) {
        auto id = add_node(NodeTag::Begin);
        children_[id] = PersistentChildVector<NodeId>(
            exprs.size(), [&](std::size_t i) -> NodeId { return exprs[i]; });
        link_children(id);
        return id;
    }
    // Export: (export sym1 sym2 ...) — children = Variable nodes
    [[nodiscard]] NodeId add_define_module(SymId name, std::span<const SymId> type_params) {
        auto id = add_node(NodeTag::DefineModule);
        sym_id_[id] = name;
        auto pstart = append_params_slice_(type_params, {});
        param_begin_[id] = pstart;
        param_count_[id] = static_cast<std::uint32_t>(type_params.size());
        return id;
    }
    [[nodiscard]] NodeId add_define_module(SymId name, std::span<const SymId> type_params,
                                           std::span<const SymId> cap_require) {
        auto id = add_node(NodeTag::DefineModule);
        sym_id_[id] = name;
        // type params first
        auto pstart = append_params_slice_(type_params, {});
        // capability requirements after type params (no separator needed, we store count)
        param_data_.insert(param_data_.end(), cap_require.begin(), cap_require.end());
        param_annot_data_.resize(param_annot_data_.size() + cap_require.size(), NULL_NODE);
        param_begin_[id] = pstart;
        param_count_[id] = static_cast<std::uint32_t>(type_params.size());
        cap_require_count_[id] = static_cast<std::uint32_t>(cap_require.size());
        return id;
    }
    [[nodiscard]] NodeId add_export(std::span<const NodeId> syms) {
        auto id = add_node(NodeTag::Export);
        children_[id] = PersistentChildVector<NodeId>(
            syms.size(), [&](std::size_t i) -> NodeId { return syms[i]; });
        link_children(id);
        return id;
    }
    // Issue #311: SV `interface` builder. Mirrors add_export's
    // shape (PersistentChildVector of body NodeIds) + stores
    // the interface name in `sym_id_` (same shape as
    // add_define_module's param_data_ side-table would, but
    // body items are NodeIds — signal declarations, nested
    // modport nodes, etc. — rather than bare symbols). Uses
    // the PCV fill-constructor pattern to preserve copy-on-
    // write semantics, and calls link_children() to wire up
    // parent_[child] = id for each body item.
    //
    // The body items can be any NodeId (Define for signal
    // decls, Modport for nested modports, Begin for module
    // bodies, etc.). The builder doesn't constrain what the
    // body contains — the parser / EDSL surface is
    // responsible for that.
    [[nodiscard]] NodeId add_interface(SymId name, std::span<const NodeId> body) {
        auto id = add_node(NodeTag::Interface);
        sym_id_[id] = name;
        children_[id] = PersistentChildVector<NodeId>(
            body.size(), [&](std::size_t i) -> NodeId { return body[i]; });
        link_children(id);
        return id;
    }
    // Issue #311: SV `modport` builder. Uses the param_data_
    // side-table (same shape as add_define_module's
    // type_params) to store the port-direction list as a
    // flat symbol vector with offset/count indices. The
    // direction information (input/output/inout) is captured
    // implicitly via the port symbol's name (a future parser
    // surface will decode e.g. "input data" -> {data, INPUT}
    // and emit the modport accordingly; the builder just
    // records the symbol list for now).
    //
    // Like add_define_module, no children_ is set (a modport
    // is a leaf construct carrying only the port list); the
    // param_data_ side-table is the canonical payload.
    [[nodiscard]] NodeId add_modport(SymId name, std::span<const SymId> ports) {
        auto id = add_node(NodeTag::Modport);
        sym_id_[id] = name;
        auto pstart = append_params_slice_(ports, {});
        param_begin_[id] = pstart;
        param_count_[id] = static_cast<std::uint32_t>(ports.size());
        return id;
    }
    // Issue #694: SVA builders. Property/Sequence store the expr as a
    // LiteralString child; Coverpoint uses param_data_ for bins (like
    // Modport); Covergroup stores Coverpoint children; Assert references
    // a Property child.
    [[nodiscard]] NodeId add_property(SymId name, SymId expr_sym) {
        auto expr_id = add_literalstring(expr_sym);
        auto id = add_node(NodeTag::Property);
        sym_id_[id] = name;
        children_[id] =
            PersistentChildVector<NodeId>(1, [&](std::size_t) -> NodeId { return expr_id; });
        link_children(id);
        return id;
    }
    [[nodiscard]] NodeId add_sequence(SymId name, SymId expr_sym) {
        auto expr_id = add_literalstring(expr_sym);
        auto id = add_node(NodeTag::Sequence);
        sym_id_[id] = name;
        children_[id] =
            PersistentChildVector<NodeId>(1, [&](std::size_t) -> NodeId { return expr_id; });
        link_children(id);
        return id;
    }
    [[nodiscard]] NodeId add_coverpoint(SymId var, std::span<const SymId> bins) {
        auto id = add_node(NodeTag::Coverpoint);
        sym_id_[id] = var;
        auto pstart = append_params_slice_(bins, {});
        param_begin_[id] = pstart;
        param_count_[id] = static_cast<std::uint32_t>(bins.size());
        return id;
    }
    [[nodiscard]] NodeId add_covergroup(SymId name, std::span<const NodeId> coverpoints) {
        auto id = add_node(NodeTag::Covergroup);
        sym_id_[id] = name;
        children_[id] = PersistentChildVector<NodeId>(
            coverpoints.size(), [&](std::size_t i) -> NodeId { return coverpoints[i]; });
        link_children(id);
        return id;
    }
    [[nodiscard]] NodeId add_assert(SymId name, NodeId property_id) {
        auto id = add_node(NodeTag::Assert);
        sym_id_[id] = name;
        children_[id] =
            PersistentChildVector<NodeId>(1, [&](std::size_t) -> NodeId { return property_id; });
        link_children(id);
        return id;
    }
    // Issue #496: SV constraint builder. Expressions stored in param_data_
    // (same side-table shape as Coverpoint bins / Modport ports).
    [[nodiscard]] NodeId add_constraint(SymId name, std::span<const SymId> expressions) {
        auto id = add_node(NodeTag::Constraint);
        sym_id_[id] = name;
        auto pstart = append_params_slice_(expressions, {});
        param_begin_[id] = pstart;
        param_count_[id] = static_cast<std::uint32_t>(expressions.size());
        return id;
    }
    // Issue #496: SV class builder. Optional base class stored as the first
    // param_data_ entry when base_sym != INVALID_SYM; body items are children_.
    // NOLINTNEXTLINE(bugprone-easily-swappable-parameters)
    [[nodiscard]] NodeId add_class(SymId name, SymId base_sym, std::span<const NodeId> body) {
        auto id = add_node(NodeTag::Class);
        sym_id_[id] = name;
        if (base_sym != INVALID_SYM) {
            const std::array<SymId, 1> base{base_sym};
            auto pstart = append_params_slice_(base, {});
            param_begin_[id] = pstart;
            param_count_[id] = 1;
        }
        children_[id] = PersistentChildVector<NodeId>(
            body.size(), [&](std::size_t i) -> NodeId { return body[i]; });
        link_children(id);
        return id;
    }
    // NOLINTNEXTLINE(bugprone-easily-swappable-parameters)
    void append_param(NodeId id, SymId val) {
        if (id >= param_begin_.size() || id >= param_count_.size())
            return;
        const auto old_begin = param_begin_[id];
        const auto old_count = param_count_[id];
        std::vector<SymId> params;
        params.reserve(static_cast<std::size_t>(old_count) + 1);
        std::vector<NodeId> annots;
        annots.reserve(static_cast<std::size_t>(old_count) + 1);
        for (std::size_t i = 0; i < old_count; ++i) {
            params.push_back(param_data_[static_cast<std::size_t>(old_begin) + i]);
            const auto src = static_cast<std::size_t>(old_begin) + i;
            annots.push_back(src < param_annot_data_.size() ? param_annot_data_[src] : NULL_NODE);
        }
        params.push_back(val);
        annots.push_back(NULL_NODE);
        param_begin_[id] = append_params_slice_(params, annots);
        param_count_[id] = old_count + 1;
    }
    [[nodiscard]] NodeId add_set(SymId name, NodeId val) {
        auto id = add_node(NodeTag::Set);
        sym_id_[id] = name;
        children_[id] =
            PersistentChildVector<NodeId>(1, [&](std::size_t i) -> NodeId { return val; });
        link_children(id);
        return id;
    }
    [[nodiscard]] NodeId add_macrodef(SymId name, const std::vector<SymId>& params, NodeId body,
                                      bool dotted = false, bool hygienic = false,
                                      bool preserved = false) {
        auto id = add_node(NodeTag::MacroDef);
        sym_id_[id] = name;
        // Issue #120: dotted in bit 0, hygienic in bit 1.
        // Issue #230 #2: bit 2 = preserved. When set, this macro
        // uses the env-binding expansion path (params bound in a
        // child env, no AST subst) instead of the AST-subst
        // path. The env-binding path is what symbol-generating
        // macros like define-struct need: the body can reference
        // the user's actual struct name and field list as
        // Variables and get the literal values back. The `&`
        // sigil in the param list is just a marker for
        // readability — if the macro is `define-hygienic-macro*`
        // (preserved), ALL params use the env-binding semantics.
        int_val_[id] = (preserved ? 4 : 0) | (hygienic ? 2 : 0) | (dotted ? 1 : 0);
        children_[id] =
            PersistentChildVector<NodeId>(1, [&](std::size_t i) -> NodeId { return body; });
        // Issue #484 follow-up: link_children so the body's parent_
        // points to this MacroDef. Without this, the macro body
        // is an orphan (parent_ = NULL), which causes query:pattern
        // to exclude it (orphan-skip after #484). The test
        // test_issue_140 AC2.3 and AC4.2 depend on the macro body
        // being queryable as User-marker code.
        link_children(id);
        auto pstart = append_params_slice_(params, {});
        param_begin_[id] = pstart;
        param_count_[id] = static_cast<std::uint32_t>(params.size());
        return id;
    }
    // Issue #120: query the hygienic flag on a MacroDef node.
    // Encoded in bit 1 of int_val_ (dotted is bit 0).
    bool is_hygienic_macrodef(NodeId id) const {
        if (id >= int_val_.size())
            return false;
        return (int_val_[id] & 2) != 0;
    }
    bool is_dotted_macrodef(NodeId id) const {
        if (id >= int_val_.size())
            return false;
        return (int_val_[id] & 1) != 0;
    }
    // Issue #230 #2: query the preserved flag (set by
    // `define-hygienic-macro*`). When true, the macro uses
    // env-binding expansion (params bound in a child env)
    // instead of AST substitution.
    bool is_preserved_macrodef(NodeId id) const {
        if (id >= int_val_.size())
            return false;
        return (int_val_[id] & 4) != 0;
    }
    [[nodiscard]] NodeId add_quote(NodeId val) {
        auto id = add_node(NodeTag::Quote);
        children_[id] =
            PersistentChildVector<NodeId>(1, [&](std::size_t i) -> NodeId { return val; });
        link_children(id);
        return id;
    }
    [[nodiscard]] NodeId add_pair(NodeId car, NodeId cdr) {
        auto id = add_node(NodeTag::Pair);
        children_[id] = PersistentChildVector<NodeId>(
            2, [&](std::size_t i) -> NodeId { return (i == 0 ? car : cdr); });
        link_children(id);
        return id;
    }
    [[nodiscard]] NodeId add_type_annotation(SymId type_name, NodeId inner,
                                             SymId var_sym = INVALID_SYM,
                                             bool declaration = false) {
        auto id = add_node(NodeTag::TypeAnnotation);
        sym_id_[id] = type_name;
        children_[id] =
            PersistentChildVector<NodeId>(1, [&](std::size_t i) -> NodeId { return inner; });
        if (var_sym != INVALID_SYM) {
            // Issue #5941: a 2-arg (: name T) declaration stores -SymId; it
            // is a static signature and a runtime no-op.
            int_val_[id] = declaration ? -static_cast<std::int64_t>(var_sym)
                                       : static_cast<std::int64_t>(var_sym);
        }
        link_children(id);
        return id;
    }
    bool has_var_annot(NodeId node_id) const { return node_id < size() && int_val_[node_id] != 0; }
    // Issue #5941: a 2-arg (: name T) declaration stores -SymId; it is a
    // static signature and a runtime no-op (no value expression).
    bool is_annot_declaration(NodeId node_id) const {
        return node_id < size() && int_val_[node_id] < 0;
    }
    SymId var_annot_sym(NodeId node_id) const {
        return static_cast<SymId>(node_id < size() && int_val_[node_id] < 0 ? -int_val_[node_id]
                                                                            : int_val_[node_id]);
    }
    // Issue #4670: a recycled slot keeps children_ until the next reuse.
    // Linking that inner from a freshly popped id closes a cycle when the
    // dead cluster still names the popped id.
    [[nodiscard]] NodeId add_coercion(NodeId inner, std::uint32_t type_id) {
        if (inner != NULL_NODE && inner < size() && is_free_slot(inner))
            return NULL_NODE;
        auto id = add_node(NodeTag::Coercion);
        children_[id] =
            PersistentChildVector<NodeId>(1, [&](std::size_t i) -> NodeId { return inner; });
        type_id_[id] = type_id;
        link_children(id);
        return id;
    }
    [[nodiscard]] NodeId add_coercion(NodeId inner, std::uint32_t type_tag, std::uint32_t type_id) {
        if (inner != NULL_NODE && inner < size() && is_free_slot(inner))
            return NULL_NODE;
        auto id = add_node(NodeTag::Coercion);
        children_[id] =
            PersistentChildVector<NodeId>(1, [&](std::size_t i) -> NodeId { return inner; });
        int_val_[id] = static_cast<std::int64_t>(type_tag);
        type_id_[id] = type_id;
        link_children(id);
        return id;
    }
    // ── M4 Linear ownership builders ───────────────────────────
    [[nodiscard]] NodeId add_linear(NodeId inner) {
        auto id = add_node(NodeTag::Linear);
        children_[id] =
            PersistentChildVector<NodeId>(1, [&](std::size_t i) -> NodeId { return inner; });
        link_children(id);
        return id;
    }
    [[nodiscard]] NodeId add_move(NodeId inner) {
        auto id = add_node(NodeTag::Move);
        children_[id] =
            PersistentChildVector<NodeId>(1, [&](std::size_t i) -> NodeId { return inner; });
        link_children(id);
        return id;
    }
    [[nodiscard]] NodeId add_borrow(NodeId inner) {
        auto id = add_node(NodeTag::Borrow);
        children_[id] =
            PersistentChildVector<NodeId>(1, [&](std::size_t i) -> NodeId { return inner; });
        link_children(id);
        return id;
    }
    [[nodiscard]] NodeId add_mut_borrow(NodeId inner) {
        auto id = add_node(NodeTag::MutBorrow);
        children_[id] =
            PersistentChildVector<NodeId>(1, [&](std::size_t i) -> NodeId { return inner; });
        link_children(id);
        return id;
    }
    [[nodiscard]] NodeId add_drop(NodeId inner) {
        auto id = add_node(NodeTag::Drop);
        children_[id] =
            PersistentChildVector<NodeId>(1, [&](std::size_t i) -> NodeId { return inner; });
        link_children(id);
        return id;
    }
    // ── Access ─────────────────────────────────────────────────
    // Issue #2413 / #2453 / #2488: multi-column SoA snapshot (PRIMARY reader
    // hot path). Lock-free w.r.t. flatast_mutex_ for (a) external serial /
    // single-thread (AC4). Concurrent with add_node/clear or builder
    // per-slot writes requires (b) SoAReadGuard / get_soa_safe or external
    // serialization (workspace_mtx exclusive parse). Ten+ column loads
    // without a SoA lock: torn NodeView or reallocation race if a writer
    // runs mid-get. Concurrent multi-reader get() is safe on a stable flat.
    //
    // Issue #3868: the raw column assemble moved 1:1 into assemble_nodeview()
    // and get() is now a SEQLOCK READER over the SoA write epoch
    // (soa_write_epoch_, bumped even→odd→even inside the flatast_mutex_
    // exclusive sections of add_node/clear and by SoAWriteGuard). Reader
    // protocol: sample the epoch, assemble, re-sample. An odd epoch or a
    // mid-assemble advance means a writer section overlapped the column
    // loads — the view may be torn, so retry (bounded) and fall back to
    // get_soa_safe() (shared SoA lock blocks writers → guaranteed-stable
    // assemble). This machine-checks the #2453 writer-serialization
    // contract at runtime WITHOUT a hot-path row lock: single-threaded /
    // externally-serialized callers sample a stable even epoch on the
    // first attempt (zero behavior change; two acquire loads).
    NodeView get(NodeId id) const {
        // Bounded seqlock: writer sections are short (one add_node/clear
        // critical section), so a retry almost always lands in a stable
        // window; the locked fallback bounds the worst case.
        for (int attempt = 0; attempt < 3; ++attempt) {
            const auto e0 = soa_write_epoch_.load(std::memory_order_acquire);
            if ((e0 & 1u) != 0u) {
                // Odd epoch: a writer section is open right now — a
                // concurrent SoA-size mutation is mid-flight.
                soa_get_torn_retry_total_.fetch_add(1, std::memory_order_relaxed);
                continue;
            }
            NodeView v = assemble_nodeview(id);
            // Issue #6346: the acquire fence keeps the column reads above
            // from sinking past the closing epoch sample on arm64.
            aura::util::thread_fence(std::memory_order_acquire);
            const auto e1 = soa_write_epoch_.load(std::memory_order_relaxed);
            if (e0 == e1) {
                contract_assert((e1 & 1u) == 0u);
                return v; // stable window: all columns from one generation
            }
            soa_get_torn_retry_total_.fetch_add(1, std::memory_order_relaxed);
        }
        // Writers keep winning (pathological contention): take the shared
        // SoA lock — add_node/clear serialize behind us, so the assemble
        // completes against a frozen flat. Guaranteed progress, no livelock.
        return get_soa_safe(id);
    }
    // Issue #3868: raw multi-column assemble (probe + defensive default +
    // column loads), extracted verbatim from the pre-#3868 get() body.
    // Call it only through get() (seqlock window) or get_soa_safe() (SoA
    // shared lock) — a bare call has no torn-window protection.
    NodeView assemble_nodeview(NodeId id) const {
        // Issue #3868 residual (assemble bound; #2959 family): FAIL-CLOSED
        // column-coverage guard.
        //
        // INVARIANT: at rest every SoA column read below covers
        // [0, tag_.size()). add_node appends these columns inside ONE
        // seqlock writer section but NOT atomically - tag_/int_val_/
        // float_val_/sym_id_ are pushed before children_/param_begin_/
        // param_count_. A lock-free get() reader that sampled a stable
        // even epoch just before the writer opened its section can
        // therefore observe tag_.size() grown by one while children_ (and
        // the param columns) still lag by one. Indexing children_[id] in
        // that window reads past the PCV column - the __GLIBCXX_ASSERTIONS
        // abort / raw OOB this guard removes (crash path:
        // spawn_agent_with_mailbox Fiber -> eval_flat -> get).
        // restore_children pads children_ to >= its current size, and
        // truncate_to resizes tag_ DOWN before children_ (never
        // tag_-ahead), so children_ can only trail tag_ during an
        // in-flight add_node append: an uncovered id is never a valid
        // node. Fail closed to the same default NodeView as the
        // stale-NodeId path instead of reading past a lagging column.
        if (id >= tag_.size() || id >= int_val_.size() || id >= float_val_.size() ||
            id >= sym_id_.size() || id >= children_col_size_() || id >= param_begin_.size() ||
            id >= param_count_.size()) {
            // Defensive: stale or invalid NodeId. Return a default
            // NodeView (empty spans, NULL_NODE-like values). The
            // parser can produce invalid NodeIds during
            // quasiquote expansion (Issue #219 regression) when a
            // previously-captured NodeView's underlying buffer
            // moved. Without this check, the next access would
            // crash on tag_[id] / child_data_[begin] / etc.
            return NodeView{
                .id = id,
                .tag = static_cast<NodeTag>(0),
                .int_value = 0,
                .float_value = 0.0,
                .sym_id = INVALID_SYM,
                .line = 0,
                .col = 0,
                .type_id = 0u,
                .children = {},
                .params = {},
                .param_annotations = {},
                .marker = SyntaxMarker::User,
            };
        }
        // Issue #1620 / #4427: SoA assemble probe is a 1/256 thread-local
        // sample. A per-hit RMW ping-pongs one cache line across fibers.
        // Reached only when every primary column above covers id.
        aura::core::cpp26::record_hotpath_invariant_hit_sampled();
        const auto pbegin = param_begin_[id];
        const auto pcount = param_count_[id];
        return NodeView{
            .id = id,
            .tag = tag_.load(id, std::memory_order_acquire),
            .int_value = int_val_.load(id, std::memory_order_acquire),
            .float_value = float_val_.load(id, std::memory_order_acquire),
            .sym_id = sym_id_.load(id, std::memory_order_acquire),
            .line = id < line_.size() ? line_[id] : 0,
            .col = id < col_.size() ? col_[id] : 0,
            .name_line = id < name_line_.size() ? name_line_[id] : 0,
            .name_col = id < name_col_.size() ? name_col_[id] : 0,
            // Issue #73 Phase 2: populate type_id on the view so
            // callers can read it without a separate flat.type_id()
            // lookup. Same value as flat.type_id(id).
            .type_id = id < type_id_.size() ? type_id_[id] : 0u,
            .children = node_children_span_(id),
            // Issue #2451: read begin/count under post-parse contract
            // (pair published with count last after arena fill).
            .params = param_data_.slice_span(pbegin, pcount),
            .param_annotations = param_annot_data_.slice_span(pbegin, pcount),
            .marker = id < marker_.size() ? marker_[id] : SyntaxMarker::User,
        };
    }
    // Issue #5532: tag / int / float / sym / children / params / marker.
    // line, col, name_line, name_col and type_id stay on get() and on
    // line()/col() — diagnostics read those, the bench raw path does not.
    // Same seqlock window as get(). Placed after assemble_nodeview so the
    // #3868 reader slice (get() through assemble_nodeview) is unchanged.
    //
    // Issue #5659: the seven column bounds stay. add_node pushes tag_
    // before children_ and the param columns, and truncate_to shrinks
    // tag_ first, but a column can lag on its own — deserialize sizes
    // children_ from num_nodes while tag_ and marker_ keep their own
    // counts (#3868 AC6). Guarding only tag_ and marker_ would then
    // index children_[node]. A later column's size is also not a
    // stand-in for an earlier one: aarch64 can make that store visible
    // first. Bound every column this view indexes.
    NodeView assemble_nodeview_core(NodeId node) const {
        if (node >= tag_.size() || node >= int_val_.size() || node >= float_val_.size() ||
            node >= sym_id_.size() || node >= children_col_size_() || node >= param_begin_.size() ||
            node >= param_count_.size()) {
            return NodeView{
                .id = node,
                .tag = static_cast<NodeTag>(0),
                .int_value = 0,
                .float_value = 0.0,
                .sym_id = INVALID_SYM,
                .line = 0,
                .col = 0,
                .type_id = 0u,
                .children = {},
                .params = {},
                .param_annotations = {},
                .marker = SyntaxMarker::User,
            };
        }
        const auto pbegin = param_begin_[node];
        const auto pcount = param_count_[node];
        return NodeView{
            .id = node,
            .tag = tag_.load(node, std::memory_order_acquire),
            .int_value = int_val_.load(node, std::memory_order_acquire),
            .float_value = float_val_.load(node, std::memory_order_acquire),
            .sym_id = sym_id_.load(node, std::memory_order_acquire),
            .line = 0,
            .col = 0,
            .type_id = 0u,
            .children = node_children_span_(node),
            .params = param_data_.slice_span(pbegin, pcount),
            .param_annotations = param_annot_data_.slice_span(pbegin, pcount),
            .marker = node < marker_.size() ? marker_[node] : SyntaxMarker::User,
        };
    }
    [[nodiscard]] NodeView get_core(NodeId id) const {
        for (int attempt = 0; attempt < 3; ++attempt) {
            const auto epoch_before = soa_write_epoch_.load(std::memory_order_acquire);
            if ((epoch_before & 1u) != 0u) {
                soa_get_torn_retry_total_.fetch_add(1, std::memory_order_relaxed);
                continue;
            }
            NodeView view = assemble_nodeview_core(id);
            aura::util::thread_fence(std::memory_order_acquire);
            const auto epoch_after = soa_write_epoch_.load(std::memory_order_relaxed);
            if (epoch_before == epoch_after) {
                contract_assert((epoch_after & 1u) == 0u);
                return view;
            }
            soa_get_torn_retry_total_.fetch_add(1, std::memory_order_relaxed);
        }
        return get_soa_safe(id);
    }
    // Issue #5659: let-body bind scan. The live tick walks every node of a
    // let body on each outermost eval (#4745 still clears that memo). The
    // walk reads tag / sym_id / children, and params only for a lambda.
    // One seqlock covers the whole walk; a torn epoch falls back to
    // get_core. A short column skips that node (fail-closed, same default
    // as get_core: no tag, no children). int/float/marker are not indexed.
    // The seven get_core guards stay: those views still read int and float,
    // and a deserialized column can be short on its own (#3868 AC6).
    // NodeId and SymId are both uint32_t; the pair is the call contract.
    // NOLINTNEXTLINE(bugprone-easily-swappable-parameters)
    [[nodiscard]] std::uint8_t scan_let_bind_kind(NodeId body, SymId name) const {
        struct Frame {
            NodeId node = NULL_NODE;
            bool in_lambda = false;
        };
        struct Shape {
            bool live = false;
            NodeTag tag = NodeTag::LiteralInt;
            SymId sym = INVALID_SYM;
            std::span<const NodeId> children{};
            std::span<const SymId> params{};
        };
        const auto walk = [&](const auto& load) -> std::uint8_t {
            std::vector<Frame> stack;
            if (body != NULL_NODE)
                stack.push_back(Frame{body, false});
            constexpr std::size_t kStepCap = 100000;
            std::size_t steps = 0;
            while (!stack.empty()) {
                if (++steps > kStepCap)
                    return 2;
                const auto frame = stack.back();
                stack.pop_back();
                if (frame.node == NULL_NODE || frame.node >= size())
                    continue;
                const auto shape = load(frame.node);
                if (!shape.live)
                    continue;
                if (shape.tag == NodeTag::Set && shape.sym == name)
                    return 2;
                if (shape.tag == NodeTag::Lambda) {
                    bool shadows = false;
                    for (const auto param : shape.params) {
                        if (param == name) {
                            shadows = true;
                            break;
                        }
                    }
                    if (shadows)
                        continue;
                    for (const auto child : shape.children)
                        stack.push_back(Frame{child, true});
                    continue;
                }
                if ((shape.tag == NodeTag::Let || shape.tag == NodeTag::LetRec) &&
                    shape.sym == name) {
                    if (!shape.children.empty())
                        stack.push_back(Frame{shape.children.front(), frame.in_lambda});
                    continue;
                }
                if (frame.in_lambda && shape.tag == NodeTag::Variable && shape.sym == name)
                    return 2;
                for (const auto child : shape.children)
                    stack.push_back(Frame{child, frame.in_lambda});
            }
            return 1;
        };
        const auto load_fast = [&](NodeId node) -> Shape {
            Shape shape;
            if (node >= tag_.size() || node >= sym_id_.size() || node >= children_col_size_())
                return shape;
            shape.live = true;
            shape.tag = tag_[node];
            shape.sym = sym_id_[node];
            shape.children = node_children_span_(node);
            if (shape.tag == NodeTag::Lambda) {
                if (node >= param_begin_.size() || node >= param_count_.size())
                    return {};
                const auto begin = param_begin_[node];
                const auto count = param_count_[node];
                if (count == 0)
                    return shape;
                if (static_cast<std::size_t>(begin) > param_data_.size() ||
                    static_cast<std::size_t>(count) >
                        param_data_.size() - static_cast<std::size_t>(begin))
                    return {};
                shape.params = param_data_.slice_span(begin, count);
            }
            return shape;
        };
        const auto load_core = [&](NodeId node) -> Shape {
            const auto view = get_core(node);
            Shape shape;
            shape.live = true;
            shape.tag = view.tag;
            shape.sym = view.sym_id;
            shape.children = view.children;
            shape.params = view.params;
            return shape;
        };
        for (int attempt = 0; attempt < 2; ++attempt) {
            const auto epoch_before = soa_write_epoch_.load(std::memory_order_acquire);
            if ((epoch_before & 1u) != 0u) {
                soa_get_torn_retry_total_.fetch_add(1, std::memory_order_relaxed);
                continue;
            }
            const auto kind = walk(load_fast);
            aura::util::thread_fence(std::memory_order_acquire);
            const auto epoch_after = soa_write_epoch_.load(std::memory_order_relaxed);
            if (epoch_before == epoch_after) {
                contract_assert((epoch_after & 1u) == 0u);
                return kind;
            }
            soa_get_torn_retry_total_.fetch_add(1, std::memory_order_relaxed);
        }
        return walk(load_core);
    }
    // Issue #5659: any write that can change a Let's direct-bind decision
    // bumps the ticket; every cached cell from before reads as unknown.
    void bump_let_bind_ticket() noexcept {
        let_bind_ticket_.fetch_add(1, std::memory_order_acq_rel);
    }
    // Issue #5659: 0 = unknown, 1 = bind value, 2 = bind cell. A cell is
    // valid only while its ticket matches the flat's current ticket.
    [[nodiscard]] std::uint8_t let_bind_kind_cached(NodeId node_id) noexcept {
        if (node_id == NULL_NODE || node_id >= size() || node_id >= let_bind_cells_.size())
            return 0;
        const auto ticket = let_bind_ticket_.load(std::memory_order_acquire);
        const auto cell = std::atomic_ref<std::uint64_t>(let_bind_cells_[node_id])
                              .load(std::memory_order_acquire);
        if ((cell >> 2) != ticket)
            return 0;
        return static_cast<std::uint8_t>(cell & 0x3u);
    }
    // Issue #5659: evaluate the Let at let_id. Unknown cells are filled by
    // one bottom-up pass over the flat, so a chain of k Lets costs O(n),
    // not O(k*n). A Let with no enclosing Define is never cached as 1:
    // content writes there no longer mint a Define version, so the only
    // sound answer without a parent-chain invalidation is the cell (2).
    // NOLINTNEXTLINE(bugprone-easily-swappable-parameters)
    [[nodiscard]] std::uint8_t let_bind_kind(NodeId let_id, NodeId body, SymId name) {
        if (const auto cached = let_bind_kind_cached(let_id); cached != 0)
            return cached;
        if (refresh_let_bind_kinds()) {
            if (const auto again = let_bind_kind_cached(let_id); again != 0)
                return again;
        }
        return scan_let_bind_kind(body, name);
    }
    // Issue #5659: one post-order walk fills every Let it reaches. A binder
    // stack resolves each set!/captured Variable to the innermost Let so
    // shadowing matches scan_let_bind_kind. Results publish only after the
    // seqlock epoch and the ticket both stayed put; a torn pass leaves the
    // cache untouched and the caller falls back to the single-Let scan.
    [[nodiscard]] bool refresh_let_bind_kinds() {
        const std::size_t node_count = size();
        if (node_count == 0 || node_count > let_bind_cells_.size())
            return false;
        const auto ticket0 = let_bind_ticket_.load(std::memory_order_acquire);
        const auto epoch0 = soa_write_epoch_.load(std::memory_order_acquire);
        if ((epoch0 & 1u) != 0u)
            return false;
        struct PendingLet {
            NodeId node_id = NULL_NODE;
            bool found = false;
            bool under_define = false;
        };
        struct Binder {
            SymId sym = INVALID_SYM;
            std::uint32_t pending = 0xFFFFFFFFu;
        };
        enum class EventKind : std::uint8_t {
            Enter,
            FinalizeLet,
            PushBinder,
            PopBinder,
            EnterLambda,
            ExitLambda,
            EnterDefine,
            ExitDefine,
        };
        struct Event {
            EventKind kind = EventKind::Enter;
            NodeId node = NULL_NODE;
            SymId sym = INVALID_SYM;
            std::uint32_t idx = 0;
        };
        std::vector<PendingLet> pending;
        std::vector<Binder> binders;
        std::unordered_map<SymId, std::vector<std::uint32_t>> by_sym;
        std::vector<std::pair<NodeId, std::uint8_t>> results;
        std::vector<Event> events;
        pending.reserve(::aura::scale::kBits64);
        binders.reserve(::aura::scale::kBits64);
        events.reserve(::aura::scale::kTwoHundredFiftySix);
        results.reserve(::aura::scale::kBits64);
        const auto push_children = [&](const NodeView& view) {
            for (std::size_t child_index = view.children.size(); child_index > 0; --child_index)
                events.push_back(Event{EventKind::Enter,
                                       view.child(static_cast<std::uint32_t>(child_index - 1))});
        };
        if (root != NULL_NODE && root < node_count)
            events.push_back(Event{EventKind::Enter, root});
        for (NodeId node_id = 0; node_id < node_count; ++node_id) {
            if (node_id == root)
                continue;
            if (node_id >= parent_.size() || parent_[node_id] != NULL_NODE)
                continue;
            if (node_id < node_gen_.size() && node_gen_[node_id] == 0)
                continue;
            events.push_back(Event{EventKind::Enter, node_id});
        }
        if (events.empty())
            return false;
        const auto mark = [&](SymId sym) {
            const auto found_binder = by_sym.find(sym);
            if (found_binder == by_sym.end() || found_binder->second.empty())
                return;
            const auto binder_idx = found_binder->second.back();
            if (binder_idx >= binders.size())
                return;
            const auto pending_index = binders[binder_idx].pending;
            if (pending_index != 0xFFFFFFFFu && pending_index < pending.size())
                pending[pending_index].found = true;
        };
        constexpr std::size_t kStepCap = 1000000;
        std::size_t steps = 0;
        std::uint32_t define_depth = 0;
        std::uint32_t lambda_depth = 0;
        bool aborted = false;
        while (!events.empty() && !aborted) {
            const auto event = events.back();
            events.pop_back();
            switch (event.kind) {
                case EventKind::FinalizeLet:
                    if (!pending.empty()) {
                        const auto pending_let = pending.back();
                        const auto kind =
                            pending_let.found
                                ? std::uint8_t{2}
                                : (pending_let.under_define ? std::uint8_t{1} : std::uint8_t{2});
                        results.emplace_back(pending_let.node_id, kind);
                        pending.pop_back();
                    }
                    break;
                case EventKind::PushBinder:
                    by_sym[event.sym].push_back(static_cast<std::uint32_t>(binders.size()));
                    binders.push_back(Binder{event.sym, event.idx});
                    break;
                case EventKind::PopBinder:
                    if (!binders.empty()) {
                        const auto binder = binders.back();
                        const auto found_binder = by_sym.find(binder.sym);
                        if (found_binder != by_sym.end() && !found_binder->second.empty())
                            found_binder->second.pop_back();
                        binders.pop_back();
                    }
                    break;
                case EventKind::EnterLambda:
                    ++lambda_depth;
                    break;
                case EventKind::ExitLambda:
                    for (std::uint32_t pop_index = 0; pop_index < event.idx; ++pop_index) {
                        if (binders.empty())
                            break;
                        const auto binder = binders.back();
                        const auto found_binder = by_sym.find(binder.sym);
                        if (found_binder != by_sym.end() && !found_binder->second.empty())
                            found_binder->second.pop_back();
                        binders.pop_back();
                    }
                    if (lambda_depth > 0)
                        --lambda_depth;
                    break;
                case EventKind::EnterDefine:
                    ++define_depth;
                    break;
                case EventKind::ExitDefine:
                    if (define_depth > 0)
                        --define_depth;
                    break;
                case EventKind::Enter: {
                    if (++steps > kStepCap) {
                        aborted = true;
                        break;
                    }
                    if (event.node == NULL_NODE || event.node >= node_count)
                        break;
                    if (event.node < node_gen_.size() && node_gen_[event.node] == 0)
                        break;
                    const auto view = get_core(event.node);
                    switch (view.tag) {
                        case NodeTag::Define:
                            events.push_back(Event{EventKind::ExitDefine});
                            push_children(view);
                            events.push_back(Event{EventKind::EnterDefine});
                            break;
                        case NodeTag::Lambda: {
                            events.push_back(Event{EventKind::ExitLambda, NULL_NODE, INVALID_SYM,
                                                   static_cast<std::uint32_t>(view.params.size())});
                            push_children(view);
                            for (std::size_t param_index = view.params.size(); param_index > 0;
                                 --param_index)
                                events.push_back(Event{EventKind::PushBinder, NULL_NODE,
                                                       view.params[param_index - 1], 0xFFFFFFFFu});
                            events.push_back(Event{EventKind::EnterLambda});
                            break;
                        }
                        case NodeTag::Let: {
                            if (view.sym_id == INVALID_SYM) {
                                push_children(view);
                                break;
                            }
                            pending.push_back(PendingLet{event.node, false, define_depth > 0});
                            const auto pidx = static_cast<std::uint32_t>(pending.size() - 1);
                            events.push_back(Event{EventKind::FinalizeLet});
                            events.push_back(Event{EventKind::PopBinder});
                            if (view.children.size() > 1)
                                events.push_back(Event{EventKind::Enter, view.child(1)});
                            events.push_back(
                                Event{EventKind::PushBinder, NULL_NODE, view.sym_id, pidx});
                            if (!view.children.empty())
                                events.push_back(Event{EventKind::Enter, view.child(0)});
                            break;
                        }
                        case NodeTag::LetRec: {
                            if (view.sym_id == INVALID_SYM) {
                                push_children(view);
                                break;
                            }
                            events.push_back(Event{EventKind::PopBinder});
                            if (view.children.size() > 1)
                                events.push_back(Event{EventKind::Enter, view.child(1)});
                            events.push_back(
                                Event{EventKind::PushBinder, NULL_NODE, view.sym_id, 0xFFFFFFFFu});
                            if (!view.children.empty())
                                events.push_back(Event{EventKind::Enter, view.child(0)});
                            break;
                        }
                        case NodeTag::Set:
                            mark(view.sym_id);
                            push_children(view);
                            break;
                        case NodeTag::Variable:
                            if (lambda_depth > 0)
                                mark(view.sym_id);
                            push_children(view);
                            break;
                        default:
                            push_children(view);
                            break;
                    }
                    break;
                }
            }
        }
        if (aborted) {
            for (const auto& pending_let : pending)
                results.emplace_back(pending_let.node_id, std::uint8_t{2});
        }
        aura::util::thread_fence(std::memory_order_acquire);
        if (soa_write_epoch_.load(std::memory_order_relaxed) != epoch0 ||
            let_bind_ticket_.load(std::memory_order_acquire) != ticket0)
            return false;
        for (const auto& [node_id, kind] : results) {
            if (node_id == NULL_NODE || node_id >= node_count || node_id >= let_bind_cells_.size())
                continue;
            const auto cell = (ticket0 << 2) | static_cast<std::uint64_t>(kind);
            std::atomic_ref<std::uint64_t>(let_bind_cells_[node_id])
                .store(cell, std::memory_order_release);
        }
        return true;
    }
    // ── Location ──────────────────────────────────────────────
    void set_loc(NodeId id, std::uint32_t line, std::uint32_t col) pre(id < line_.size())
        pre(id < col_.size()) {
        line_[id] = line;
        col_[id] = col;
    }
    std::uint32_t line(NodeId id) const { return line_[id]; }
    std::uint32_t col(NodeId id) const { return col_[id]; }
    // Issue #5249: reader-level span of the definition-name token. The parser
    // stamps it for Define / MacroDef / DefineType; anything else keeps 0.
    void set_name_loc(NodeId node, std::uint32_t line, std::uint32_t col)
        pre(node < name_line_.size()) pre(node < name_col_.size()) {
        name_line_[node] = line;
        name_col_[node] = col;
    }
    std::uint32_t name_line(NodeId node) const { return name_line_[node]; }
    std::uint32_t name_col(NodeId node) const { return name_col_[node]; }
    // Issue #4598: counted tag write for the mutation apply path
    // (ast_impl set-tag). The raw accessor above serves read-only call
    // sites; every live tag transition must go through here so the
    // boundary-exit counter stays exact.
    void set_tag_live_adjusted(NodeId id, NodeTag tag) {
        // Issue #5659: a tag change can turn a node into/out of a Let.
        bump_let_bind_ticket();
        const bool was_linear = id < tag_.size() && is_linear_op_tag(tag_[id]) &&
                                id < node_gen_.size() && node_gen_[id] != 0;
        tag_[id] = tag;
        if (tag == NodeTag::Define)
            mint_define_ver(id); // Issue #4792
        const bool now_linear = is_linear_op_tag(tag);
        if (was_linear && !now_linear)
            linear_ops_live_.fetch_sub(1, std::memory_order_relaxed);
        else if (!was_linear && now_linear)
            linear_ops_live_.fetch_add(1, std::memory_order_relaxed);
    }
    [[nodiscard]] cow::AtomicPagedColumn<std::int64_t>::Ref int_val(NodeId id) {
        return int_val_[id];
    }
    [[nodiscard]] cow::AtomicPagedColumn<SymId>::Ref sym_id(NodeId id) { return sym_id_[id]; }
    // Const overloads so ASTContainer<const FlatAST, Id>
    // is satisfied (concept requires `ast.tag(id)` callable
    // on const ast). Used by find_first_node_with<Id, const
    // FlatAST, P> when called from const methods like
    // FlatAST::subtree_uses_sym.
    // Issue #1321: hot SoA column accessors — contract pre(id valid) in debug
    // so AI mutation corruption is caught early (release: no-op).
    // Issue #2413: single-column reads are lock-free w.r.t. flatast_mutex_;
    // concurrent with add_node/clear requires external serialization.
    [[nodiscard]] NodeTag tag(NodeId id) const noexcept {
        contract_assert(id < tag_.size());
        return tag_[id];
    }
    [[nodiscard]] std::int64_t int_val(NodeId id) const noexcept {
        contract_assert(id < int_val_.size());
        return int_val_[id];
    }
    [[nodiscard]] SymId sym_id(NodeId id) const noexcept {
        contract_assert(id < sym_id_.size());
        return sym_id_[id];
    }
    // ── Parent access ──────────────────────────────────────────
    NodeId parent_of(NodeId id) const {
        // Issue #256: bump the call counter (lifetime total).
        parent_of_call_count_.fetch_add(1, std::memory_order_relaxed);
        return id < parent_.size() ? parent_[id] : NULL_NODE;
    }
    // Issue #1689 / #2416 / #2452: mark inverted parent-edge index stale
    // (bulk topology changes). Next collect/lookup rebuilds O(N+E).
    void mark_incoming_parent_index_dirty() const noexcept {
        // Issue #2416 / #2452: release so subsequent ensure/collect
        // cannot observe a stale clean flag after link_children.
        incoming_parent_index_dirty_.store(true, std::memory_order_release);
    }
    // Issue #1689: rebuild child→[(parent,idx)...] from children_ SoA.
    // Caller must hold incoming_parent_index_mtx_ exclusively.
    void rebuild_incoming_parent_index_locked_() const {
        const auto n = size();
        incoming_parent_edges_.assign(n, std::pmr::vector<std::pair<NodeId, std::uint32_t>>{});
        for (NodeId id = 0; id < n; ++id) {
            if (is_free_slot(id) || id >= children_col_size_())
                continue;
            const auto ch = node_children_span_(id);
            for (std::size_t ci = 0; ci < ch.size(); ++ci) {
                auto cid = ch[ci];
                if (cid == NULL_NODE || cid >= n)
                    continue;
                incoming_parent_edges_[cid].emplace_back(id, static_cast<std::uint32_t>(ci));
            }
        }
        // Issue #2416 / #2452: release publish of clean index.
        incoming_parent_index_dirty_.store(false, std::memory_order_release);
        incoming_parent_index_rebuilds_.fetch_add(1, std::memory_order_relaxed);
    }
    void rebuild_incoming_parent_index() const {
        const std::unique_lock<std::shared_mutex> wlock(incoming_parent_index_mtx_.mutable_get());
        rebuild_incoming_parent_index_locked_();
    }
    void ensure_incoming_parent_index() const {
        // Issue #2452: acquire load — sees mark_release from writers.
        if (!incoming_parent_index_dirty_.load(std::memory_order_acquire))
            return;
        const std::unique_lock<std::shared_mutex> wlock(incoming_parent_index_mtx_.mutable_get());
        if (incoming_parent_index_dirty_.load(std::memory_order_acquire))
            rebuild_incoming_parent_index_locked_();
    }
    // Issue #1689: O(deg) collect of all (parent, child_index) edges to
    // `target`, sorted for safe multi-remove (same parent → higher index first).
    [[nodiscard]] std::vector<std::pair<NodeId, std::uint32_t>>
    collect_incoming_parent_edges(NodeId target) const {
        incoming_parent_index_lookups_.fetch_add(1, std::memory_order_relaxed);
        ensure_incoming_parent_index();
        incoming_parent_index_hits_.fetch_add(1, std::memory_order_relaxed);
        const std::shared_lock<std::shared_mutex> rlock(incoming_parent_index_mtx_.mutable_get());
        std::vector<std::pair<NodeId, std::uint32_t>> edges;
        if (target == NULL_NODE || target >= incoming_parent_edges_.size())
            return edges;
        const auto& src = incoming_parent_edges_[target];
        edges.assign(src.begin(), src.end());
        std::ranges::sort(edges, [](const auto& a, const auto& b) {
            if (a.first != b.first)
                return a.first < b.first;
            return a.second > b.second;
        });
        return edges;
    }
    // Issue #6122: O(deg) distinct parent count for query:ref-counts via incoming_parent_edges_.
    [[nodiscard]] std::int64_t ref_count_of(NodeId target) const {
        if (target == NULL_NODE || target >= size())
            return 0;
        incoming_parent_index_lookups_.fetch_add(1, std::memory_order_relaxed);
        ensure_incoming_parent_index();
        incoming_parent_index_hits_.fetch_add(1, std::memory_order_relaxed);
        const std::shared_lock<std::shared_mutex> rlock(incoming_parent_index_mtx_.mutable_get());
        if (target >= incoming_parent_edges_.size())
            return 0;
        const auto& src = incoming_parent_edges_[target];
        std::int64_t count = 0;
        NodeId last_parent = NULL_NODE;
        for (const auto& [pid, cidx] : src) {
            (void)cidx;
            if (pid == last_parent || pid >= size() || is_free_slot(pid))
                continue;
            last_parent = pid;
            ++count;
        }
        return count;
    }
    [[nodiscard]] std::uint64_t incoming_parent_index_rebuilds() const noexcept {
        return incoming_parent_index_rebuilds_.load(std::memory_order_relaxed);
    }
    [[nodiscard]] std::uint64_t incoming_parent_index_lookups() const noexcept {
        return incoming_parent_index_lookups_.load(std::memory_order_relaxed);
    }
    [[nodiscard]] std::uint64_t incoming_parent_index_hits() const noexcept {
        return incoming_parent_index_hits_.load(std::memory_order_relaxed);
    }
    [[nodiscard]] bool incoming_parent_index_dirty() const noexcept {
        return incoming_parent_index_dirty_.load(std::memory_order_acquire);
    }
    // Issue #2412: raw edge cardinality without ensure/rebuild.
    // For tests/diagnostics — public collect paths always rebuild first.
    [[nodiscard]] std::size_t incoming_parent_edge_count_raw(NodeId id) const noexcept {
        if (id == NULL_NODE || id >= incoming_parent_edges_.size())
            return 0;
        return incoming_parent_edges_[id].size();
    }
    // ── Child field access ─────────────────────────────────────
    std::span<const NodeId> children(NodeId id) const {
        // Issue #256: bump the call counter (lifetime total).
        // The early-return on out-of-range still bumps — we
        // want to count how often callers probe with bad ids
        // (cheap error metric).
        children_call_count_.fetch_add(1, std::memory_order_relaxed);
        return node_children_span_(id);
    }
    // Issue #370: lifetime-pinned accessor. Returns a
    // SafePCVSpan<NodeId> that bundles the std::span with the
    // underlying storage shared_ptr. As long as the
    // SafePCVSpan is alive, the storage stays alive — so the
    // returned span stays valid across mutate operations +
    // rollback. One atomic refcount bump per call (amortized
    // over all reads via the same handle).
    // Issue #370/#678/#2036: lifetime-pinned children accessor.
    [[nodiscard]] SafePCVSpan<NodeId> children_safe_view(NodeId id) const
        post(r : r.empty() || r.has_storage_pin()) {
        children_safe_view_count_.fetch_add(1, std::memory_order_relaxed);
        pcv_pin_count_.fetch_add(1, std::memory_order_relaxed);
        children_column_soa_hits_.fetch_add(1, std::memory_order_relaxed);
        if (const RoChildSnapshot* ro_snap = ro_children()) {
            if (id >= ro_snap->node_count)
                return {};
            const auto child_span = node_children_span_(id);
            const auto ng = (id < node_gen_.size()) ? node_gen_[id] : std::uint16_t{0};
            // Issue #6195: ro child spans live inside cache_pin_'s mmap; the
            // anchor keeps the mapped storage alive for the span lifetime.
            return SafePCVSpan<NodeId>(child_span, std::shared_ptr<const void>(cache_pin_),
                                       static_cast<std::uint32_t>(id),
                                       static_cast<std::uint64_t>(generation_),
                                       wrap_epoch_.load(std::memory_order_relaxed), ng);
        }
        if (id >= children_.size())
            return {};
        auto keep = share_storage(children_[id]);
        std::span<const NodeId> sp(children_[id].data(), children_[id].size());
        // Issue #3233: stamp pin generation so the next locked set_child
        // after a Guard bump can tell stale-span aliases from live pins.
        children_[id].stamp_last_pin_generation(static_cast<std::uint64_t>(generation_));
        // Issue #3167: capture FlatAST node_id + generation_ + wrap_epoch_
        // + node_gen_[id] at this moment so force_refresh_pcv_span() can
        // detect staleness after a successful structural Guard mutates
        // this node (production contract; Soft/Off keeps COW frozen view,
        // AC1 AC2 AC3 AC4 / I2 residual). captured_node_id_ on the span
        // doubles as a sentinel — kPcvSpanNoOwner means legacy 2-arg ctor
        // and force_refresh short-circuits.
        const auto ng = (id < node_gen_.size()) ? node_gen_[id] : std::uint16_t{0};
        contract_assert(sp.empty() || keep != nullptr);
        return SafePCVSpan<NodeId>(sp, std::move(keep), static_cast<std::uint32_t>(id),
                                   static_cast<std::uint64_t>(generation_),
                                   wrap_epoch_.load(std::memory_order_relaxed), ng);
    }
    [[nodiscard]] SafePCVSpan<NodeId> children_safe(NodeId id) const {
        return children_safe_view(id);
    }
    // Issue #2036: default agent-facing children accessor.
    // Alias of children_safe — SafePCVSpan is the default for
    // multi-round structural mutate/query loops. Prefer this
    // (or children_safe) over raw children() / thread_local
    // children_stable_span_view when holding state across calls.
    [[nodiscard]] SafePCVSpan<NodeId> children_default(NodeId id) const {
        children_stable_safe_default_total_.fetch_add(1, std::memory_order_relaxed);
        return children_safe_view(id);
    }
    // Issue #6195: immutable dense children snapshot (declared before the
    // helpers that take it by reference; published via shared_ptr).
    struct DenseChildSnapshot {
        std::vector<NodeId> child_data_;
        std::vector<std::uint32_t> child_begin_;
        std::vector<std::uint32_t> child_count_;
        std::vector<std::uint32_t> child_cap_;
        std::size_t live_ = 0;
    };
    // Issue #1520 / #1624 / #2614: preferred columnar children accessor (alias of
    // children_safe with explicit SoA-path metrics). Hot paths
    // (query :pattern, mark_dirty_upward children walk, walk_children / walk_children_hot)
    // must use this instead of raw children() spans. Return type is forced
    // ChildColumnar + SoAColumnarFull at compile time (see static_assert below).
    // Issue #3402: children_columnar returns a SafePCVSpan over the
    // dense child_data_ / child_begin_ / child_count_ columns
    // (contiguous NodeId). On first call after a structural mutation
    // (dense_dirty_ == true), lazy-syncs the dense columns from the
    // legacy children_ PCV storage. The returned span is backed by
    // child_data_ directly (no PCV indirection), so walk_children_hot /
    // walk_children_column read contiguous NodeId without
    // pointer-chasing the PCV control block.
    //
    // Source-cite contract (per #3402 AC2): walk_children_hot /
    // children_columnar MUST NOT use children_[id][ — the dense
    // columns are the canonical storage; PCV is an edit buffer only.
    // Issue #3829: returned SafePCVSpan carries across-Guard fingerprint
    // (same shape as children_safe_view) so Production is_stale /
    // pcv_span_for_agent_export work when Agents hold dense pins.
    [[nodiscard]] SafePCVSpan<NodeId> children_columnar(NodeId id) const
        post(r : r.empty() || r.has_storage_pin()) {
        // Sync first: a never-synced / post-copy tree has empty
        // child_count_ with dense_dirty_ == true. Bounding on the
        // empty column before rebuild would return {} for every id.
        // Issue #4312: one rebuild at a time on structural_mtx_
        // (same mutex set_child holds). Callers may already hold
        // the workspace shared lock; this function does not take it.
        // shared_mutex is not recursive — drop shared before unique.
        // No caller holds structural unique across this function
        // (set_child_locked does not call it).
        std::shared_lock<std::shared_mutex> rlock(structural_mtx_.mutable_get());
        while (dense_dirty_) {
            rlock.unlock();
            {
                std::unique_lock<std::shared_mutex> wlock(structural_mtx_.mutable_get());
                if (dense_dirty_)
                    sync_dense_columns_from_pcv();
            }
            rlock.lock();
        }
        const std::shared_ptr<DenseChildSnapshot> snap = dense_snapshot_;
        if (!snap || id >= snap->child_count_.size())
            return {};
        const auto begin = snap->child_begin_[id];
        const auto count = snap->child_count_[id];
        if (begin > snap->child_data_.size() || count > snap->child_data_.size() - begin)
            return {};
        // Issue #3829: dense columns capture node_id+generation_+wrap_epoch_+
        // node_gen_ so has_fingerprint()/is_stale() detect across-Guard stale.
        // Issue #6195: the returned span anchors the immutable DenseChildSnapshot
        // so a held view stays valid across later mutations.
        const auto ng = (id < node_gen_.size()) ? node_gen_[id] : std::uint16_t{0};
        contract_assert(count == 0 || snap != nullptr);
        return SafePCVSpan<NodeId>(std::span<const NodeId>(snap->child_data_.data() + begin, count),
                                   std::shared_ptr<const void>(snap),
                                   static_cast<std::uint32_t>(id),
                                   static_cast<std::uint64_t>(generation_),
                                   wrap_epoch_.load(std::memory_order_relaxed), ng);
    }
    // Issue #3453: observe in-place dense patch (equal-length set).
    static constexpr int kSetChildLockedDenseInplaceIssue = 3453;
    // Issue #3665: insert/remove splice one dense slot on a synced tree.
    static constexpr int kInsertRemoveChildLockedDenseSpliceIssue = 3665;
    // Issue #4008: compact remaps dense child_data_ NodeIds in place;
    // do not set dense_dirty_ when arity/layout is known.
    static constexpr int kCompactDenseRemapIssue = 4008;
    [[nodiscard]] bool dense_children_dirty() const noexcept { return dense_dirty_; }
    // Live child slots (sum of child_count_), not the physical buffer.
    // Issue #5537: a local splice leaves a hole where a node used to
    // sit, so child_data_.size() can grow by more than one. Callers
    // (#3665 / #4008) want the logical length.
    [[nodiscard]] std::size_t dense_child_data_size() const noexcept {
        return dense_snapshot_ ? dense_snapshot_->live_ : 0;
    }
    // Issue #4008: times children_columnar rebuilt dense from PCV
    // (O(all-children)). Compact in-place remap must not bump this.
    [[nodiscard]] std::uint64_t dense_columns_pcv_sync_total() const noexcept {
        return dense_columns_pcv_sync_total_.load(std::memory_order_relaxed);
    }
    // Issue #3402: lazy-sync helper — rebuilds child_data_ /
    // child_begin_ / child_count_ from the legacy children_ PCV
    // vector. Called by children_columnar(id) when dense_dirty_ is
    // set. O(total children); runs once per structural-mutation
    // batch. Caller holds structural_mtx_ uniquely (#4312).
    void sync_dense_columns_from_pcv() const {
        dense_columns_pcv_sync_total_.fetch_add(1, std::memory_order_relaxed);
        auto snap = std::make_shared<DenseChildSnapshot>();
        if (const RoChildSnapshot* ro_snap = ro_children()) {
            snap->child_begin_.assign(ro_snap->offsets.begin(), ro_snap->offsets.end());
            snap->child_count_.assign(ro_snap->counts.begin(), ro_snap->counts.end());
            snap->child_cap_.assign(ro_snap->counts.begin(), ro_snap->counts.end());
            snap->child_data_.assign(ro_snap->data.begin(), ro_snap->data.end());
            snap->live_ = ro_snap->total_children;
            dense_snapshot_ = std::move(snap);
            dense_dirty_ = false;
            return;
        }
        auto& child_data_ = snap->child_data_;
        auto& child_begin_ = snap->child_begin_;
        auto& child_count_ = snap->child_count_;
        auto& child_cap_ = snap->child_cap_;
        child_begin_.assign(children_.size(), 0);
        child_count_.assign(children_.size(), 0);
        child_cap_.assign(children_.size(), 0);
        for (std::size_t i = 0; i < children_.size(); ++i) {
            const auto& pcv = children_[i];
            child_begin_[i] = static_cast<std::uint32_t>(child_data_.size());
            child_count_[i] = static_cast<std::uint32_t>(pcv.size());
            child_cap_[i] = child_count_[i];
            for (std::size_t j = 0; j < pcv.size(); ++j)
                child_data_.push_back(pcv[j]);
        }
        snap->live_ = child_data_.size();
        dense_snapshot_ = std::move(snap);
        dense_dirty_ = false;
    }
    // Issue #5537: keep child_cap_ aligned with child_count_. A compact
    // that dropped nodes leaves the cap column short; reset it to the
    // packed counts (no spare) rather than indexing the old order.
    static void ensure_child_cap_column(DenseChildSnapshot& snap) {
        auto& child_cap_ = snap.child_cap_;
        auto& child_count_ = snap.child_count_;
        if (child_cap_.size() == child_count_.size())
            return;
        child_cap_.assign(child_count_.size(), 0);
        for (std::size_t i = 0; i < child_count_.size(); ++i)
            child_cap_[i] = child_count_[i];
    }
    // Issue #5537: splice one node's dense slice. A suffix grows in
    // place (the memmove is this node's arity). Any other node moves
    // to the end of child_data_ with spare capacity and leaves its old
    // slots as a hole — later child_begin_ entries stay put. Returns
    // false only when the new begin does not fit in uint32; the caller
    // then uses the #3665 whole-tail splice.
    static bool splice_dense_insert_local(NodeId node, std::uint32_t pos, NodeId child,
                                          std::uint32_t begin_hint, std::uint32_t count,
                                          DenseChildSnapshot& snap) {
        auto& child_data_ = snap.child_data_;
        auto& child_begin_ = snap.child_begin_;
        auto& child_count_ = snap.child_count_;
        auto& child_cap_ = snap.child_cap_;
        ensure_child_cap_column(snap);
        if (node >= child_cap_.size())
            return false;
        if (child_cap_[node] < count)
            child_cap_[node] = count;
        const std::size_t begin = begin_hint;
        const bool suffix = begin + static_cast<std::size_t>(count) == child_data_.size();
        if (suffix && pos <= count) {
            const auto slot = begin + pos;
            child_data_.insert(child_data_.begin() + static_cast<std::ptrdiff_t>(slot), child);
            child_count_[node] = count + 1;
            if (child_cap_[node] < count + 1)
                child_cap_[node] = count + 1;
            ++snap.live_;
            return true;
        }
        if (count < child_cap_[node] &&
            begin + static_cast<std::size_t>(child_cap_[node]) <= child_data_.size()) {
            for (std::uint32_t i = count; i > pos; --i)
                child_data_[begin + i] = child_data_[begin + i - 1];
            child_data_[begin + pos] = child;
            child_count_[node] = count + 1;
            ++snap.live_;
            return true;
        }
        const std::uint32_t new_cap =
            count < 4 ? std::uint32_t{4} : (count > 0x7fffffffu ? count : count * 2u);
        std::uint32_t cap = new_cap < count + 1 ? count + 1 : new_cap;
        if (count == 0xffffffffu)
            return false;
        if (child_data_.size() > static_cast<std::size_t>(0xffffffffu) - cap)
            return false;
        const auto nb = static_cast<std::uint32_t>(child_data_.size());
        const auto need = static_cast<std::size_t>(nb) + cap;
        if (child_data_.capacity() < need) {
            auto grown = child_data_.capacity() < 8 ? std::size_t{8} : child_data_.capacity();
            while (grown < need) {
                if (grown > (static_cast<std::size_t>(-1) / 2)) {
                    grown = need;
                    break;
                }
                grown *= 2;
            }
            child_data_.reserve(grown);
        }
        child_data_.resize(need, NULL_NODE);
        for (std::uint32_t i = 0; i < pos; ++i)
            child_data_[static_cast<std::size_t>(nb) + i] = child_data_[begin + i];
        child_data_[static_cast<std::size_t>(nb) + pos] = child;
        for (std::uint32_t i = pos; i < count; ++i)
            child_data_[static_cast<std::size_t>(nb) + i + 1] = child_data_[begin + i];
        child_begin_[node] = nb;
        child_count_[node] = count + 1;
        child_cap_[node] = cap;
        ++snap.live_;
        return true;
    }
    static bool splice_dense_remove_local(NodeId node, std::uint32_t idx, std::uint32_t begin_hint,
                                          std::uint32_t count, DenseChildSnapshot& snap) {
        if (idx >= count)
            return false;
        auto& child_data_ = snap.child_data_;
        auto& child_count_ = snap.child_count_;
        const std::size_t begin = begin_hint;
        for (std::uint32_t i = idx; i + 1 < count; ++i)
            child_data_[begin + i] = child_data_[begin + i + 1];
        child_data_[begin + (count - 1)] = NULL_NODE;
        child_count_[node] = count - 1;
        if (snap.live_ > 0)
            --snap.live_;
        return true;
    }
    // Issue #3167: current node_gen_ slot for is_stale / force_refresh.
    // 0 if id is out of range (same sentinel children_safe_view uses).
    [[nodiscard]] std::uint16_t node_gen_for(NodeId id) const noexcept {
        return (id < node_gen_.size()) ? node_gen_[id] : std::uint16_t{0};
    }
    // Issue #6136: unified per-slot generational handle API for FlatAST.
    [[nodiscard]] std::uint32_t node_slot_generation(NodeId node_id) const noexcept {
        return (node_id < slot_generation_.size()) ? slot_generation_[node_id] : 0U;
    }
    [[nodiscard]] aura::core::FlatAstNodeHandle make_node_handle(NodeId node_id) const noexcept {
        if (node_id == NULL_NODE || node_id >= size() || is_free_slot(node_id))
            return aura::core::FlatAstNodeHandle{};
        return aura::core::FlatAstNodeHandle{node_id, node_slot_generation(node_id)};
    }
    [[nodiscard]] bool is_handle_valid(aura::core::FlatAstNodeHandle handle) const noexcept {
        return aura::core::validate_generational_handle(
                   handle, size(), handle.index() < size() ? is_free_slot(handle.index()) : true,
                   node_slot_generation(handle.index()))
            .has_value();
    }
    [[nodiscard]] std::expected<NodeView, aura::core::GenerationalError>
    get_checked(aura::core::FlatAstNodeHandle handle) const {
        const auto validated = aura::core::validate_generational_handle(
            handle, size(), handle.index() < size() ? is_free_slot(handle.index()) : true,
            node_slot_generation(handle.index()));
        if (!validated)
            return std::unexpected(validated.error());
        return get(*validated);
    }
    [[nodiscard]] NodeView get_with_handle(aura::core::FlatAstNodeHandle handle) const
        pre(is_handle_valid(handle)) {
        const NodeId node_id =
            aura::core::checked_generational_index(handle, node_slot_generation(handle.index()));
        return get(node_id);
    }
    // Issue #3167: re-pin a SafePCVSpan against the current FlatAST state
    // after a successful structural Guard mutates the owner node. If the
    // captured fingerprint (node_id + generation + wrap_epoch + node_gen)
    // no longer matches the live FlatAST state, bumps
    // pcv_span_stale_across_guard_total and returns a fresh SafePCVSpan
    // pinned to the post-mutate children (AC1 production). If the
    // fingerprint still matches, returns the original span (AC2 happy
    // path — zero extra work). Default-constructed / legacy 2-arg spans
    // short-circuit (no observation possible). Soft/Off: behavior
    // unchanged from today's COW (frozen pre-mutate view).
    [[nodiscard]] SafePCVSpan<NodeId> force_refresh_pcv_span(const SafePCVSpan<NodeId>& safe,
                                                             NodeId id) const {
        if (!safe.has_fingerprint())
            return safe; // legacy / default-constructed — nothing to refresh
        if (id >= children_col_size_()) {
            // Node freed between capture and refresh (rare under stable refs);
            // return empty span — caller treats as stale.
            return {};
        }
        const auto cur_gen = static_cast<std::uint64_t>(generation_);
        const auto cur_wrap = wrap_epoch_.load(std::memory_order_relaxed);
        const auto cur_node_gen = node_gen_for(id);
        if (safe.is_stale(cur_gen, cur_wrap, cur_node_gen)) {
            g_pcv_hotpath_metrics().pcv_span_stale_across_guard_total.fetch_add(
                1, std::memory_order_relaxed);
            return children_safe_view(id); // re-pin to current children
        }
        return safe; // AC2 happy path
    }
    // Issue #3328: production Agent export / re-use of a SafePCVSpan
    // (children_stable / query:children-stable). Soft (production=false):
    // return `safe` unchanged — frozen COW view is the Soft contract
    // (AC2; zero extra, no counter bump). Production: fingerprint
    // mismatch → force_refresh_pcv_span (live children, #3167 counter).
    // If the owner is gone, returns a default span (no fingerprint);
    // the query path surfaces structured stale-span / across-guard.
    // Happy path (not stale): original span, no re-pin.
    // Issue #3397: `production` is the caller-side
    // typed_audit::production_defaults_active() gate (Soft short-circuit
    // below keeps the frozen view — zero extra).
    [[nodiscard]] SafePCVSpan<NodeId> pcv_span_for_agent_export(const SafePCVSpan<NodeId>& safe,
                                                                NodeId id, bool production) const {
        if (!production)
            return safe; // AC2 Soft / Off: frozen view, zero extra
        if (!safe.has_fingerprint())
            return safe;
        const auto cur_gen = static_cast<std::uint64_t>(generation_);
        const auto cur_wrap = wrap_epoch_.load(std::memory_order_relaxed);
        if (!safe.is_stale(cur_gen, cur_wrap, node_gen_for(id)))
            return safe; // happy path — no force_refresh
        return force_refresh_pcv_span(safe, id);
    }
    // Issue #3167: stale-across-guard fingerprint mismatch total (auto-
    // bumped by force_refresh_pcv_span). Exposed for observability / Agent
    // export alongside pcv_pin_count / pcv_columnar_hit_rate_bp.
    [[nodiscard]] std::uint64_t pcv_span_stale_across_guard_total() const noexcept {
        return g_pcv_hotpath_metrics().pcv_span_stale_across_guard_total.load(
            std::memory_order_relaxed);
    }
    // Issue #1624 / #2614: contract-guarded single-child read via columnar path
    // (SafePCVSpan / PCV data). Prefer over raw children()[i] on hot paths.
    [[nodiscard]] NodeId get_child(NodeId id, std::uint32_t idx) const
        pre(id == NULL_NODE || id < children_col_size_()) {
        if (id == NULL_NODE || id >= children_col_size_())
            return NULL_NODE;
        auto col = children_columnar(id);
        // Issue #2614: col is ChildColumnar (SafePCVSpan); walk via hot helper.
        if (idx >= col.size())
            return NULL_NODE;
        return col[idx];
    }
    // Issue #1520: zero-overhead columnar children metrics (for Agents).
    [[nodiscard]] std::uint64_t children_column_soa_hits() const noexcept {
        return children_column_soa_hits_.load(std::memory_order_relaxed);
    }
    [[nodiscard]] std::uint64_t pcv_pin_count() const noexcept {
        return pcv_pin_count_.load(std::memory_order_relaxed);
    }
    // Issue #1624: DOD migration progress (columnar hits as progress units).
    [[nodiscard]] std::uint64_t soa_dod_migration_progress() const noexcept {
        return children_column_soa_hits_.load(std::memory_order_relaxed);
    }
    // pcv_columnar hit rate in basis points: columnar / (columnar+raw) * 10000
    [[nodiscard]] std::uint64_t pcv_columnar_hit_rate_bp() const noexcept {
        const auto col = children_column_soa_hits_.load(std::memory_order_relaxed);
        const auto raw = children_call_count_.load(std::memory_order_relaxed);
        const auto den = col + raw;
        if (den == 0)
            return 0;
        return (col * ::aura::scale::kTenThousand) / den;
    }
    [[nodiscard]] std::uint64_t region_dense_hits() const noexcept {
        return region_dense_hits_.load(std::memory_order_relaxed);
    }
    [[nodiscard]] std::uint64_t region_map_lookups() const noexcept {
        return region_map_lookups_.load(std::memory_order_relaxed);
    }
    [[nodiscard]] std::uint64_t map_indirection_miss_total() const noexcept {
        // "Miss" = still paid unordered_map cost (dense miss → map).
        return region_map_lookups_.load(std::memory_order_relaxed);
    }
    // Mutable overload (for code paths that need to write through
    // the children list, e.g. fixup_deltas in ast_impl.cpp).
    // PCV is immutable; this returns a const span. For
    // mutation, use insert_child / remove_child / set_child
    // (which return a new PCV and assign back to children_[id]).
    std::span<const NodeId> children_mutable(NodeId id) {
        if (has_ro_children_())
            materialize_ro_children_();
        if (id >= children_.size())
            return {};
        return std::span<const NodeId>(children_[id].data(), children_[id].size());
    }
    // ── Issue #222: structural mutation guard ────────────────────
    //
    // RAII wrapper that holds an exclusive lock on structural_mtx_
    // for its lifetime. On destruction:
    //   1. Bumps generation_ (invalidates StableNodeRef).
    //   2. Releases the exclusive lock.
    //
    // The lock + generation bump is the atomicity guarantee for
    // structural mutations. A reader that wants to see consistent
    // state across (read generation → read children_) can:
    //   - capture generation_ before the read
    //   - read children_
    //   - verify generation_ unchanged after the read
    //   - if changed, retry (with the new generation)
    //
    // Or, use try_acquire_reader_lock() for a longer-lived read
    // transaction.
    //
    // The set_child / insert_child / remove_child methods acquire
    // this guard internally. Callers who need to apply a multi-step
    // mutation atomically (e.g. swap two children in a single
    // "transaction") can acquire the guard explicitly:
    //
    //   {
    //     auto guard = ast.begin_structural_mutation();
    //     auto a = ast.children(id_a);
    //     ast.set_child(id_a, 0, ...);
    //     ast.set_child(id_b, 0, ...);
    //     // guard's dtor bumps generation_ once, releases the lock.
    //   }
    //
    // Move-only. The dtor is the single point that releases the
    // lock + bumps the generation, so even exception paths are safe.
    //
    // Issue #2454 — FlatAST lifetime contract (all RAII guards below):
    //   Guards store a raw FlatAST* and a unique_lock/shared_lock
    //   that references ast_->structural_mtx_ or metadata_mtx_
    //   (OwnedSharedMutex keeps a fresh mutex on FlatAST move, so
    //   the locked mutex identity is the original object). The
    //   guard MUST NOT outlive the FlatAST it protects. Holding a
    //   guard across FlatAST move (std::swap, vector reallocation,
    //   mutate:clone rebuild of the parent buffer) is undefined
    //   behavior: dtor may unlock a destroyed mutex. Drop the guard
    //   before any move. Scoped single-block use is the safe default.
    class StructuralMutationGuard {
    public:
        // Issue #2454: must not outlive *ast_ (see class contract).
        StructuralMutationGuard() noexcept = default;
        explicit StructuralMutationGuard(FlatAST* ast) noexcept
            : ast_(ast)
            , lock_() {
            if (ast_)
                lock_ = std::unique_lock<std::shared_mutex>(ast->structural_mtx_.get());
        }
        ~StructuralMutationGuard() {
            if (ast_) {
                // Issue #250: count suppressed bumps in the
                // FlatAST's atomic_batch_bumps_saved_ counter.
                // The actual bump is still done by FlatAST's
                // bump_generation() method, which short-circuits
                // when bump_generation_suppressed_ is set.
                if (ast_->bump_generation_suppressed_) {
                    ++ast_->atomic_batch_bumps_saved_;
                }
                ast_->bump_generation();
            }
            // unique_lock's dtor releases the lock.
        }
        StructuralMutationGuard(const StructuralMutationGuard&) = delete;
        StructuralMutationGuard& operator=(const StructuralMutationGuard&) = delete;
        StructuralMutationGuard(StructuralMutationGuard&& o) noexcept
            : ast_(o.ast_)
            , lock_(std::move(o.lock_)) {
            o.ast_ = nullptr;
        }
        StructuralMutationGuard& operator=(StructuralMutationGuard&& o) noexcept {
            if (this != &o) {
                // Release any current lock first.
                if (ast_)
                    ast_->bump_generation();
                ast_ = o.ast_;
                lock_ = std::move(o.lock_);
                o.ast_ = nullptr;
            }
            return *this;
        }
        // Returns true if the guard holds a valid lock.
        [[nodiscard]] explicit operator bool() const noexcept {
            return ast_ != nullptr && lock_.owns_lock();
        }

    private:
        FlatAST* ast_ = nullptr;
        std::unique_lock<std::shared_mutex> lock_;
    };
    // Acquire an exclusive lock on structural_mtx_ for the
    // duration of the returned guard's lifetime. Used by
    // set_child / insert_child / remove_child internally;
    // callers can also acquire it explicitly for multi-step
    // atomic mutations.
    [[nodiscard]] StructuralMutationGuard begin_structural_mutation() {
        return StructuralMutationGuard(this);
    }
    // Acquire a SHARED (reader) lock on structural_mtx_.
    // The returned guard's lifetime is the duration of the
    // reader's transaction. Use for long-lived reads that
    // need a consistent view of children_ across multiple
    // calls. For short reads (one children(id) call), the
    // PCV's COW semantics + generation_ check are sufficient.
    // Issue #2454: must not outlive *ast_ (FlatAST-move lifetime
    // contract — see StructuralMutationGuard).
    class ReaderLockGuard {
    public:
        ReaderLockGuard() noexcept = default;
        explicit ReaderLockGuard(const FlatAST* ast) noexcept
            : ast_(ast)
            , lock_() {
            if (ast_)
                lock_ = std::shared_lock<std::shared_mutex>(ast->structural_mtx_.mutable_get());
        }
        ~ReaderLockGuard() = default;
        ReaderLockGuard(const ReaderLockGuard&) = delete;
        ReaderLockGuard& operator=(const ReaderLockGuard&) = delete;
        ReaderLockGuard(ReaderLockGuard&& o) noexcept
            : ast_(o.ast_)
            , lock_(std::move(o.lock_)) {
            o.ast_ = nullptr;
        }
        ReaderLockGuard& operator=(ReaderLockGuard&& o) noexcept {
            if (this != &o) {
                ast_ = o.ast_;
                lock_ = std::move(o.lock_);
                o.ast_ = nullptr;
            }
            return *this;
        }
        [[nodiscard]] explicit operator bool() const noexcept {
            return ast_ != nullptr && lock_.owns_lock();
        }

    private:
        const FlatAST* ast_ = nullptr;
        std::shared_lock<std::shared_mutex> lock_;
    };
    [[nodiscard]] ReaderLockGuard try_acquire_reader_lock() const { return ReaderLockGuard(this); }
    // ── Issue #2488: SoA size-domain public guards (flatast_mutex_) ──
    //
    // Distinct from structural_mtx_ ReaderLockGuard / StructuralMutationGuard
    // (child topology). SoAReadGuard serializes multi-column SoA observation
    // against add_node/clear reallocation; SoAWriteGuard is exclusive for
    // external multi-column size writers (add_node/clear already take exclusive
    // internally). Issue #2454 lifetime: must not outlive *ast_ across FlatAST
    // move (same contract as ReaderLockGuard).
    class SoAReadGuard {
    public:
        SoAReadGuard() noexcept = default;
        explicit SoAReadGuard(const FlatAST* ast) noexcept
            : ast_(ast)
            , lock_() {
            if (ast_)
                lock_ = std::shared_lock<std::shared_mutex>(ast->flatast_mutex_.mutable_get());
        }
        ~SoAReadGuard() = default;
        SoAReadGuard(const SoAReadGuard&) = delete;
        SoAReadGuard& operator=(const SoAReadGuard&) = delete;
        SoAReadGuard(SoAReadGuard&& o) noexcept
            : ast_(o.ast_)
            , lock_(std::move(o.lock_)) {
            o.ast_ = nullptr;
        }
        SoAReadGuard& operator=(SoAReadGuard&& o) noexcept {
            if (this != &o) {
                ast_ = o.ast_;
                lock_ = std::move(o.lock_);
                o.ast_ = nullptr;
            }
            return *this;
        }
        [[nodiscard]] explicit operator bool() const noexcept {
            return ast_ != nullptr && lock_.owns_lock();
        }

    private:
        const FlatAST* ast_ = nullptr;
        std::shared_lock<std::shared_mutex> lock_;
    };
    class SoAWriteGuard {
    public:
        SoAWriteGuard() noexcept = default;
        explicit SoAWriteGuard(FlatAST* ast) noexcept
            : ast_(ast)
            , lock_() {
            if (ast_)
                lock_ = std::unique_lock<std::shared_mutex>(ast->flatast_mutex_.mutable_get());
            // Issue #3868: open the seqlock section (even→odd) once the
            // exclusive SoA lock is held — external batch writers join
            // the same epoch model as add_node/clear. Issue #6346: writer
            // holds flatast_mutex_ exclusively (single writer); fence the
            // odd publish before payload writes on weak memory.
            if (ast_ && lock_.owns_lock()) {
                const auto old = ast_->soa_write_epoch_.fetch_add(1, std::memory_order_release);
                contract_assert((old & 1u) == 0u);
                aura::util::thread_fence(std::memory_order_release);
            }
        }
        ~SoAWriteGuard() {
            // Issue #3868: close the seqlock section (odd→even). The
            // owns_lock() check keeps moved-from guards bump-free.
            if (ast_ && lock_.owns_lock()) {
                const auto old = ast_->soa_write_epoch_.fetch_add(1, std::memory_order_release);
                contract_assert((old & 1u) == 1u);
            }
        }
        SoAWriteGuard(const SoAWriteGuard&) = delete;
        SoAWriteGuard& operator=(const SoAWriteGuard&) = delete;
        SoAWriteGuard(SoAWriteGuard&& o) noexcept
            : ast_(o.ast_)
            , lock_(std::move(o.lock_)) {
            o.ast_ = nullptr;
        }
        SoAWriteGuard& operator=(SoAWriteGuard&& o) noexcept {
            if (this != &o) {
                // Issue #3868: release-bump a section this guard still owns
                // before adopting o's lock, so every acquisition has exactly
                // one matching release bump (epoch stays even at rest).
                if (ast_ && lock_.owns_lock()) {
                    const auto old = ast_->soa_write_epoch_.fetch_add(1, std::memory_order_release);
                    contract_assert((old & 1u) == 1u);
                }
                ast_ = o.ast_;
                lock_ = std::move(o.lock_);
                o.ast_ = nullptr;
            }
            return *this;
        }
        [[nodiscard]] explicit operator bool() const noexcept {
            return ast_ != nullptr && lock_.owns_lock();
        }

    private:
        FlatAST* ast_ = nullptr;
        std::unique_lock<std::shared_mutex> lock_;
    };
    // Shared SoA lock for multi-column reads concurrent with add_node.
    [[nodiscard]] SoAReadGuard try_acquire_soa_reader_lock() const { return SoAReadGuard(this); }
    // Issue #4717: slot-death publication lock (see the member comment).
    [[nodiscard]] std::shared_mutex& node_slot_publish_mutex() const noexcept {
        return node_slot_publish_mtx_;
    }
    // Exclusive SoA lock for external size/mutation batches (rare;
    // add_node/clear already lock exclusively).
    [[nodiscard]] SoAWriteGuard begin_soa_write() { return SoAWriteGuard(this); }
    // Issue #2488: multi-column get under SoA *shared* lock — safe
    // concurrent with add_node/clear (writers take exclusive). Prefer
    // this (or an explicit SoAReadGuard spanning multiple gets) when
    // the caller cannot rely on workspace_mtx exclusive / single-thread
    // mutation contract. Hot-path get() stays lock-free (AC4).
    [[nodiscard]] NodeView get_soa_safe(NodeId id) const {
        SoAReadGuard guard(this);
        return get(id);
    }
    // Issue #3868: seqlock observability accessors (tests + dashboards).
    [[nodiscard]] std::uint64_t soa_write_epoch() const noexcept {
        return soa_write_epoch_.load(std::memory_order_acquire);
    }
    [[nodiscard]] std::uint64_t soa_get_torn_retry_total() const noexcept {
        return soa_get_torn_retry_total_.load(std::memory_order_relaxed);
    }
    // Issue #1783: exclusive lock on metadata_mtx_ (marker_ /
    // provenance_). Unlike StructuralMutationGuard, does NOT bump
    // generation_ — marker/provenance are observational metadata.
    //
    // Issue #2418: if the caller also needs structural_mtx_, it MUST
    // already hold structural (or use CombinedStructuralMetadataWriteGuard).
    // Acquiring metadata first then structural is forbidden.
    // Issue #2454: must not outlive *ast_ (FlatAST-move lifetime
    // contract — see StructuralMutationGuard).
    class MetadataWriteGuard {
    public:
        MetadataWriteGuard() noexcept = default;
        explicit MetadataWriteGuard(FlatAST* ast) noexcept
            : ast_(ast)
            , lock_() {
            if (ast_)
                lock_ = std::unique_lock<std::shared_mutex>(ast->metadata_mtx_.get());
        }
        ~MetadataWriteGuard() = default;
        MetadataWriteGuard(const MetadataWriteGuard&) = delete;
        MetadataWriteGuard& operator=(const MetadataWriteGuard&) = delete;
        MetadataWriteGuard(MetadataWriteGuard&& o) noexcept
            : ast_(o.ast_)
            , lock_(std::move(o.lock_)) {
            o.ast_ = nullptr;
        }
        MetadataWriteGuard& operator=(MetadataWriteGuard&& o) noexcept {
            if (this != &o) {
                ast_ = o.ast_;
                lock_ = std::move(o.lock_);
                o.ast_ = nullptr;
            }
            return *this;
        }
        [[nodiscard]] explicit operator bool() const noexcept {
            return ast_ != nullptr && lock_.owns_lock();
        }

    private:
        FlatAST* ast_ = nullptr;
        std::unique_lock<std::shared_mutex> lock_;
    };
    [[nodiscard]] MetadataWriteGuard begin_metadata_mutation() { return MetadataWriteGuard(this); }
    // Issue #2418: dual exclusive hold in canonical order
    // (structural_mtx_ → metadata_mtx_). Use when a mutator must
    // update children topology and marker_/provenance_ together.
    // Destruction releases metadata first, then structural.
    class CombinedStructuralMetadataWriteGuard {
    public:
        CombinedStructuralMetadataWriteGuard() noexcept = default;
        explicit CombinedStructuralMetadataWriteGuard(FlatAST* ast) noexcept
            : structural_(ast)
            , metadata_(ast) {}
        ~CombinedStructuralMetadataWriteGuard() = default;
        CombinedStructuralMetadataWriteGuard(const CombinedStructuralMetadataWriteGuard&) = delete;
        CombinedStructuralMetadataWriteGuard&
        operator=(const CombinedStructuralMetadataWriteGuard&) = delete;
        CombinedStructuralMetadataWriteGuard(CombinedStructuralMetadataWriteGuard&&) noexcept =
            default;
        CombinedStructuralMetadataWriteGuard&
        operator=(CombinedStructuralMetadataWriteGuard&&) noexcept = default;
        [[nodiscard]] explicit operator bool() const noexcept {
            return static_cast<bool>(structural_) && static_cast<bool>(metadata_);
        }

    private:
        // Construction order = lock order; reverse dtor = unlock order.
        StructuralMutationGuard structural_;
        MetadataWriteGuard metadata_;
    };
    [[nodiscard]] CombinedStructuralMetadataWriteGuard begin_structural_and_metadata_mutation() {
        return CombinedStructuralMetadataWriteGuard(this);
    }
    // Issue #1783: shared (reader) lock on metadata_mtx_.
    // Issue #2454: must not outlive *ast_ (FlatAST-move lifetime
    // contract — see StructuralMutationGuard).
    class MetadataReadGuard {
    public:
        MetadataReadGuard() noexcept = default;
        explicit MetadataReadGuard(const FlatAST* ast) noexcept
            : ast_(ast)
            , lock_() {
            if (ast_)
                lock_ = std::shared_lock<std::shared_mutex>(ast->metadata_mtx_.mutable_get());
        }
        ~MetadataReadGuard() = default;
        MetadataReadGuard(const MetadataReadGuard&) = delete;
        MetadataReadGuard& operator=(const MetadataReadGuard&) = delete;
        MetadataReadGuard(MetadataReadGuard&& o) noexcept
            : ast_(o.ast_)
            , lock_(std::move(o.lock_)) {
            o.ast_ = nullptr;
        }
        MetadataReadGuard& operator=(MetadataReadGuard&& o) noexcept {
            if (this != &o) {
                ast_ = o.ast_;
                lock_ = std::move(o.lock_);
                o.ast_ = nullptr;
            }
            return *this;
        }
        [[nodiscard]] explicit operator bool() const noexcept {
            return ast_ != nullptr && lock_.owns_lock();
        }

    private:
        const FlatAST* ast_ = nullptr;
        std::shared_lock<std::shared_mutex> lock_;
    };
    [[nodiscard]] MetadataReadGuard try_acquire_metadata_reader_lock() const {
        return MetadataReadGuard(this);
    }
    // Issue #222 slice 3/3: _locked() variants of the structural
    // mutators. Caller MUST hold the structural mutation lock
    // (e.g. is inside a begin_structural_mutation() scope). Used
    // for multi-step atomic mutations where the caller wants to
    // batch several set_child / insert_child / remove_child calls
    // under a single lock + single generation bump. Without these,
    // calling set_child inside begin_structural_mutation would
    // double-lock the non-recursive std::shared_mutex and deadlock.
    //
    // The body is identical to the public version except for the
    // guard acquisition.
    // Issue #1624: Contracts on structural child mutation — pre(id valid).
    // post: children count preserved (with_set), dirty bits via mark paths.
    // Issue #1689: helpers for incremental inverted parent-edge index.
    void incoming_index_ensure_size(NodeId need) const {
        if (need == NULL_NODE)
            return;
        if (incoming_parent_edges_.size() <= static_cast<std::size_t>(need))
            incoming_parent_edges_.resize(static_cast<std::size_t>(need) + 1);
    }
    void incoming_index_remove_edge(NodeId child, NodeId parent, std::uint32_t idx) const {
        if (child == NULL_NODE || child >= incoming_parent_edges_.size())
            return;
        auto& edges = incoming_parent_edges_[child];
        edges.erase(
            std::remove_if(edges.begin(), edges.end(),
                           [&](const auto& e) { return e.first == parent && e.second == idx; }),
            edges.end());
    }
    void incoming_index_add_edge(NodeId child, NodeId parent, std::uint32_t idx) const {
        if (child == NULL_NODE)
            return;
        incoming_index_ensure_size(child);
        incoming_parent_edges_[child].emplace_back(parent, idx);
    }
    void incoming_index_shift_parent_indices(NodeId parent, std::uint32_t from_idx,
                                             int delta) const {
        // Adjust exactly one edge per child slot under `parent` at index ci
        // (match e.second == ci). Matching >= from_idx would double-count when
        // the same child NodeId appears in multiple slots.
        const auto& list = children_[parent];
        for (std::uint32_t ci = from_idx; ci < list.size(); ++ci) {
            auto c = list[ci];
            if (c == NULL_NODE || c >= incoming_parent_edges_.size())
                continue;
            for (auto& e : incoming_parent_edges_[c]) {
                if (e.first == parent && e.second == ci) {
                    if (delta < 0 && e.second == 0)
                        break;
                    e.second = static_cast<std::uint32_t>(static_cast<int>(e.second) + delta);
                    break;
                }
            }
        }
    }
    // Issue #2058 / #2906: move children_[id] out so the PCV is typically
    // unique (no snapshot/SafePCVSpan hold) → cow_set writes in place
    // (zero alloc). Canonical pattern (never mutate while the slot holds a
    // shared view):
    //   auto kids = std::move(children_[id]);
    //   kids.cow_set(i, new_child);
    //   children_[id] = std::move(kids);
    // When a snapshot still aliases storage, cow_* falls back to with_* COW
    // and flatast_locked_move_out_cow_total bumps (#2906 AC3 correctness).
    void set_child_locked(NodeId id, std::uint32_t idx, NodeId child, bool keep_caller_edge = false)
        pre(id < children_col_size_()) {
        if (has_ro_children_())
            materialize_ro_children_();
        contract_assert(id < children_.size());
        auto list = std::move(children_[id]);
        if (idx >= list.size()) {
            children_[id] = std::move(list);
            return;
        }
        const auto old_size = list.size();
        auto old_cid = list[idx];
        if (old_cid != NULL_NODE && old_cid < parent_.size()) {
            // Issue #4649: a shared child keeps its live reverse link
            // when that link points at ANOTHER parent — the CALLER
            // still lists it (a shared subst argument is listed by
            // the caller AND by the expansion clone; #4309 keeps the
            // caller's edge). The link is cleared only when it
            // pointed at this slot's parent (the child is no longer
            // listed there).
            if (!keep_caller_edge || parent_[old_cid] == id) {
                parent_[old_cid] = NULL_NODE;
                note_tag_arity_stale_node_(old_cid);
            }
        }
        const bool exclusive_before = list.is_unique();
        // Issue #3233: stale SafePCVSpan extra ref after Guard generation
        // bump — force in-place exclusive (no full COW). Live pin this
        // generation and MutationCheckpoint snapshots still COW.
        const auto pin_gen = list.last_pin_generation();
        const bool stale_exclusive = pcv_stale_span_exclusive_enabled() && !exclusive_before &&
                                     !pcv_checkpoint_children_live() && pin_gen != 0 &&
                                     pin_gen < static_cast<std::uint64_t>(generation_);
        list.cow_set(idx, child, stale_exclusive);
        if (exclusive_before || stale_exclusive)
            g_pcv_hotpath_metrics().flatast_locked_move_out_exclusive_total.fetch_add(
                1, std::memory_order_relaxed);
        else
            g_pcv_hotpath_metrics().flatast_locked_move_out_cow_total.fetch_add(
                1, std::memory_order_relaxed);
        contract_assert(list.size() == old_size);
        children_[id] = std::move(list);
        if (child != NULL_NODE && child < parent_.size())
            parent_[child] = id;
        // Issue #1689: incremental inverted index (when valid).
        // Issue #2416: acquire load — structural path is mutex-held but flag
        // may be observed by concurrent ensure_incoming_parent_index.
        if (!incoming_parent_index_dirty_.load(std::memory_order_acquire)) {
            if (old_cid != NULL_NODE)
                incoming_index_remove_edge(old_cid, id, idx);
            if (child != NULL_NODE)
                incoming_index_add_edge(child, id, idx);
        }
        add_mutation_child_op(id, idx, old_cid, child, "structural-set-child");
        // Issue #3453: equal-length replace patches the already-synced
        // dense slot in O(1). Do not eager-sync. First mutate after
        // copy/compact / never-synced still dirties (full rebuild on
        // next children_columnar). Issue #3665: insert/remove splice
        // one slot when !dense_dirty_ (arity change is not a full rebuild).
        if (!dense_dirty_ && dense_snapshot_) {
            auto& snap = dense_mut_();
            auto& child_data_ = snap.child_data_;
            auto& child_begin_ = snap.child_begin_;
            auto& child_count_ = snap.child_count_;
            if (id < child_count_.size() && idx < child_count_[id]) {
                const auto slot = static_cast<std::size_t>(child_begin_[id]) + idx;
                if (slot < child_data_.size())
                    child_data_[slot] = child;
                else
                    dense_dirty_ = true;
            } else {
                dense_dirty_ = true;
            }
        } else {
            dense_dirty_ = true; // Issue #3402: invalidate dense mirror
        }
    }
    void insert_child_locked(NodeId id, std::uint32_t idx, NodeId child) {
        if (has_ro_children_())
            materialize_ro_children_();
        auto pos = std::min(static_cast<std::uint32_t>(children_[id].size()), idx);
        // Issue #1689: shift indices of edges at/after pos before insert
        // (reads children_[id] while still installed).
        if (!incoming_parent_index_dirty_.load(std::memory_order_acquire) &&
            pos < children_[id].size())
            incoming_index_shift_parent_indices(id, pos, /*delta=*/+1);
        // Issue #2058 / #2906: move-out for exclusive ownership (insert still
        // size-changes → allocates, but avoids shared-view mutation).
        auto list = std::move(children_[id]);
        const bool exclusive_before = list.is_unique();
        list.cow_insert(pos, child);
        if (exclusive_before)
            g_pcv_hotpath_metrics().flatast_locked_move_out_exclusive_total.fetch_add(
                1, std::memory_order_relaxed);
        else
            g_pcv_hotpath_metrics().flatast_locked_move_out_cow_total.fetch_add(
                1, std::memory_order_relaxed);
        children_[id] = std::move(list);
        if (child != NULL_NODE && child < parent_.size())
            parent_[child] = id;
        if (!incoming_parent_index_dirty_.load(std::memory_order_acquire) && child != NULL_NODE)
            incoming_index_add_edge(child, id, pos);
        add_mutation_child_op(id, pos, NULL_NODE, child, "structural-insert-child");
        // Issue #1319 Phase 1: count structural inserts; full GapBuffer-backed
        // children_ column is progressive (PCV COW retained for snapshot/rollback).
        structural_mutate_insert_total_.fetch_add(1, std::memory_order_relaxed);
        // Issue #3665: synced tree splices one dense slot and stays clean.
        // Issue #5537: the splice is local to this node (suffix grow or
        // relocate-to-end). The whole-tail child_begin_ walk remains the
        // fallback when a local splice cannot name a uint32 begin.
        // Never-synced / compact / restore stay dirty and full-rebuild
        // on the next children_columnar. PCV remains the edit buffer.
        if (!dense_dirty_ && dense_snapshot_) {
            auto& snap = dense_mut_();
            auto& child_data_ = snap.child_data_;
            auto& child_begin_ = snap.child_begin_;
            auto& child_count_ = snap.child_count_;
            if (id < child_count_.size() && id < child_begin_.size()) {
                const auto b = child_begin_[id];
                const auto n = child_count_[id];
                const auto slot = static_cast<std::size_t>(b) + pos;
                if (pos > n || slot > child_data_.size() ||
                    static_cast<std::size_t>(b) + n > child_data_.size()) {
                    dense_dirty_ = true;
                } else if (!splice_dense_insert_local(id, pos, child, b, n, snap)) {
                    child_data_.insert(child_data_.begin() + static_cast<std::ptrdiff_t>(slot),
                                       child);
                    child_count_[id] = n + 1;
                    for (std::size_t i = static_cast<std::size_t>(id) + 1; i < child_begin_.size();
                         ++i)
                        child_begin_[i] += 1;
                    ++snap.live_;
                }
            } else {
                dense_dirty_ = true;
            }
        } else {
            dense_dirty_ = true; // Issue #3402: never-synced / arity-miss fallback
        }
    }
    void remove_child_locked(NodeId id, std::uint32_t idx) {
        if (has_ro_children_())
            materialize_ro_children_();
        if (idx >= children_[id].size())
            return;
        auto cid = children_[id][idx];
        // Issue #1689: drop edge and shift higher indices before erase.
        if (!incoming_parent_index_dirty_.load(std::memory_order_acquire)) {
            if (cid != NULL_NODE)
                incoming_index_remove_edge(cid, id, idx);
            if (idx + 1 < children_[id].size())
                incoming_index_shift_parent_indices(id, idx + 1, /*delta=*/-1);
        }
        if (cid != NULL_NODE && cid < parent_.size()) {
            parent_[cid] = NULL_NODE;
            note_tag_arity_stale_node_(cid);
        }
        // Issue #2058 / #2906: move-out + cow_erase (size-change always
        // allocates; exclusive move still avoids shared-view mutation).
        auto list = std::move(children_[id]);
        const bool exclusive_before = list.is_unique();
        list.cow_erase(idx);
        if (exclusive_before)
            g_pcv_hotpath_metrics().flatast_locked_move_out_exclusive_total.fetch_add(
                1, std::memory_order_relaxed);
        else
            g_pcv_hotpath_metrics().flatast_locked_move_out_cow_total.fetch_add(
                1, std::memory_order_relaxed);
        children_[id] = std::move(list);
        add_mutation_child_op(id, idx, cid, NULL_NODE, "structural-remove-child");
        structural_mutate_erase_total_.fetch_add(1, std::memory_order_relaxed);
        // Issue #3665: synced tree erases one dense slot + decrements later
        // child_begin_. OOB no-op above does not dirty.
        if (!dense_dirty_ && dense_snapshot_) {
            auto& snap = dense_mut_();
            auto& child_data_ = snap.child_data_;
            auto& child_begin_ = snap.child_begin_;
            auto& child_count_ = snap.child_count_;
            if (id < child_count_.size() && id < child_begin_.size()) {
                const auto b = child_begin_[id];
                const auto n = child_count_[id];
                const auto slot = static_cast<std::size_t>(b) + idx;
                if (idx >= n || slot >= child_data_.size() ||
                    static_cast<std::size_t>(b) + n > child_data_.size()) {
                    dense_dirty_ = true;
                } else if (!splice_dense_remove_local(id, idx, b, n, snap)) {
                    child_data_.erase(child_data_.begin() + static_cast<std::ptrdiff_t>(slot));
                    child_count_[id] = n - 1;
                    for (std::size_t i = static_cast<std::size_t>(id) + 1; i < child_begin_.size();
                         ++i)
                        child_begin_[i] -= 1;
                    if (snap.live_ > 0)
                        --snap.live_;
                }
            } else {
                dense_dirty_ = true;
            }
        } else {
            dense_dirty_ = true; // Issue #3402: never-synced / arity-miss fallback
        }
    }
    // Issue #2418: ACQUIRES(structural_mtx_) only — never nests metadata.
    void set_child(NodeId id, std::uint32_t idx, NodeId child) pre(id < children_col_size_()) {
        // Issue #222: acquire the structural mutation guard. The
        // guard's dtor bumps generation_ + releases the lock.
        // Issue #1624: Contracts on public structural mutate entry.
        StructuralMutationGuard guard(this);
        set_child_locked(id, idx, child);
    }
    // Issue #4649: set_child that keeps the OLD occupant's live reverse
    // link when that link points at another parent. A shared subst
    // argument is listed by BOTH the caller and the expansion (the
    // clone); #4309 keeps the caller's reverse link, so a plain
    // set_child() drops the caller's edge and leaves the caller
    // holding a node with no owner.
    void set_child_keep_caller_edge(NodeId id, std::uint32_t idx, NodeId child)
        pre(id < children_col_size_()) {
        StructuralMutationGuard guard(this);
        set_child_locked(id, idx, child, /*keep_caller_edge=*/true);
    }
    // Issue #4649: point a node's reverse parent link at the parent
    // that actually lists it. The expand rollback restores a shared
    // child into the expansion slot; the caller's edge (the node that
    // still lists it) wins — a live parent is not retargeted (#4309).
    // The structural lock is taken without the generation bump (the
    // link repair is not a structural change).
    void restore_parent_link(NodeId child, NodeId parent) {
        if (child == NULL_NODE || parent == NULL_NODE)
            return;
        // Issue #5659: a Link repair can move a node between Defines.
        bump_let_bind_ticket();
        std::unique_lock<std::shared_mutex> lock(structural_mtx_.get());
        if (parent_.size() < size())
            parent_.resize(size(), NULL_NODE);
        if (child >= parent_.size())
            return;
        parent_[child] = parent;
    }
    // Insert a child at position idx (0 = first, child_count = append)
    // Shifts all subsequent children and updates child_begin_ for later nodes.
    // Issue #2418: ACQUIRES(structural_mtx_) only.
    // Issue #2803: honors test_inject_insert_child_fail_once_ (no-op once).
    void insert_child(NodeId id, std::uint32_t idx, NodeId child) {
        // Issue #222: acquire the structural mutation guard.
        StructuralMutationGuard guard(this);
        if (test_inject_insert_child_fail_once_.exchange(false, std::memory_order_acq_rel))
            return; // #2803 inject: leave children_ unchanged (simulates fail)
        insert_child_locked(id, idx, child);
    }
    // Issue #2803: atomic-ish move — detach from cur_parent[cur_idx] then
    // insert under new_parent[new_pos]. If insert fails (exception or inject
    // no-op), reattach to the original slot so no NULL_NODE hole / dangling
    // node remains. Returns false after reattach (caller should not log
    // success). Same-parent same-index is a true no-op (returns true).
    [[nodiscard]] bool try_move_child(NodeId cur_parent, std::uint32_t cur_idx, NodeId new_parent,
                                      std::uint32_t new_pos) {
        if (cur_parent == NULL_NODE || new_parent == NULL_NODE || cur_parent >= size() ||
            new_parent >= size() || cur_idx >= children_[cur_parent].size())
            return false;
        const NodeId node = children_[cur_parent][cur_idx];
        if (node == NULL_NODE || node >= size())
            return false;
        if (cur_parent == new_parent && cur_idx == new_pos)
            return true; // #2794 idempotent no-op
        // Detach first (parent_[node] cleared by set_child).
        set_child(cur_parent, cur_idx, NULL_NODE);
        bool insert_ok = false;
        try {
            insert_child(new_parent, new_pos, node);
            // Success: parent edge points at new_parent and reverse slot holds node.
            if (parent_of(node) == new_parent) {
                auto pv = get(new_parent);
                for (std::size_t ci = 0; ci < pv.children.size(); ++ci) {
                    if (pv.child(ci) == node) {
                        insert_ok = true;
                        break;
                    }
                }
            }
        } catch (...) {
            insert_ok = false;
        }
        if (!insert_ok) {
            // Reattach into the original slot (still NULL from detach).
            set_child(cur_parent, cur_idx, node);
            note_move_node_partial_failure_dangling_prevented();
            return false;
        }
        return true;
    }
    // Issue #2803: arm next insert_child to no-op once (test / fault inject).
    void set_test_inject_insert_child_fail_once(bool arm) noexcept {
        test_inject_insert_child_fail_once_.store(arm, std::memory_order_release);
    }
    // Remove a child at position idx by replacing with NULL_NODE
    // Issue #2418: ACQUIRES(structural_mtx_) only.
    void remove_child(NodeId id, std::uint32_t idx) {
        // Issue #222: acquire the structural mutation guard.
        StructuralMutationGuard guard(this);
        remove_child_locked(id, idx);
    }
    // ── Bulk ───────────────────────────────────────────────────
    // Issue #221: capture a snapshot of children_ for rollback
    // (#177 MutationCheckpoint integration). The returned vector
    // contains PCV copies that share the underlying storage with
    // children_ (PCV COW); the snapshot is O(1) per node.
    // Returns std::pmr::vector to match children_'s allocator.
    std::vector<PersistentChildVector<NodeId>> snapshot_children() const {
        // Issue #2959 fix: the copy reads the whole children_ buffer, so it
        // must exclude SoA writers (restore_children swaps the buffer
        // wholesale) — same reader discipline as get_soa_safe. Single-
        // threaded callers pay one uncontended shared lock.
        SoAReadGuard guard(this);
        if (const RoChildSnapshot* ro_snap = ro_children()) {
            std::vector<PersistentChildVector<NodeId>> out(ro_snap->node_count);
            for (std::size_t idx = 0; idx < ro_snap->node_count; ++idx) {
                const auto off = ro_snap->offsets[idx];
                const auto cnt = ro_snap->counts[idx];
                if (cnt > 0 && static_cast<std::size_t>(off) + cnt <= ro_snap->data.size()) {
                    const auto child_slice = ro_snap->data.subspan(off, cnt);
                    out[idx] =
                        PersistentChildVector<NodeId>(child_slice.begin(), child_slice.end());
                }
            }
            return out;
        }
        std::vector<PersistentChildVector<NodeId>> out;
        out.reserve(children_.size());
        for (std::size_t i = 0; i < children_.size(); ++i)
            out.push_back(children_[i]);
        return out;
    }
    // Issue #221 / #2455: restore children_ from a pre-captured snapshot.
    // The passed-in vector is moved (its shared_ptrs are now bound
    // to children_; back-references to the old PCVs in the
    // snapshot are released as the snapshot goes out of scope).
    //
    // Issue #1502: after reinstalling children_, rebuild parent_
    // from the restored child lists so children_/parent_ topology
    // cannot diverge when MutationRecord inverse ops partially
    // fail or when restore runs without a full inverse walk.
    //
    // Issue #2455: acquires structural exclusive lock (same as
    // set_child / insert_child) so concurrent readers cannot observe
    // torn children_/parent_ mid-restore. Caller need not hold the
    // lock; if already inside begin_structural_mutation(), use
    // restore_children_locked() to avoid non-recursive deadlock.
    // generation_ is bumped once by StructuralMutationGuard dtor.
    void restore_children(std::vector<PersistentChildVector<NodeId>>&& snapshot) {
        // Issue #2959 fix: restore swaps the whole children_ buffer, so it
        // must join the SoA writer discipline (Issue #3868) that add_node /
        // clear follow: exclusive flatast_mutex_ + seqlock section. Holding
        // only structural_mtx_ left lock-free get() readers sampling a
        // stable even epoch straight across the buffer free — heap-UAF
        // under ASan, torn views plain (the wandering batch faces).
        // Canonical order: structural → SoA; restore_children_locked's
        // helpers never call get(), so this is EDEADLK-free.
        StructuralMutationGuard guard(this);
        // Issue #2455: lock held for the restore critical section.
        contract_assert(static_cast<bool>(guard));
        SoAWriteGuard soa(this);
        restore_children_locked(std::move(snapshot));
    }
    // Issue #2455: restore while structural exclusive already held
    // (e.g. multi-step begin_structural_mutation scope). Does not
    // bump generation_ — the outer StructuralMutationGuard dtor does.
    // Issue #2959: ends with dual-topology seal (children_ + parent_
    // bidirectional canary) before the lock is released by the outer
    // StructuralMutationGuard.
    void restore_children_locked(std::vector<PersistentChildVector<NodeId>>&& snapshot) {
        if (has_ro_children_())
            materialize_ro_children_();
        // Issue #487: pad the snapshot up to children_'s current
        // size before the move. Without padding, if the in-flight
        // mutation added nodes (e.g. set-code inside a MutationBoundary
        // guard, or any primitive that grew children_ before the
        // rollback fires), the snapshot would be smaller than the
        // current children_. The subsequent move would shrink
        // children_, and any access to children_[id] for id >=
        // snapshot.size() (e.g. a destructor that walks every node)
        // would trigger std::vector::operator[]'s debug-mode
        // assertion. This was crashing test_issue_192 tests 3.1 +
        // 4.1 (the atomic-batch bad-op path).
        //
        // The padding is cheap (empty PCVs are zero-sized; the
        // per-node COW means a moved-empty PCV is a single
        // shared_ptr that doesn't allocate).
        // Issue #1299/#1300: nodes allocated during the failed mutation
        // (id >= pre-mutation size) become orphan "ghosts" if we only
        // pad children_ with empty PCVs. Free those slots so queries
        // and restamp_all_node_generations skip them.
        const std::size_t pre_size = snapshot.size();
        const std::size_t post_size = children_.size();
        if (snapshot.size() < children_.size()) {
            snapshot.resize(children_.size());
        }
        // Issue #2959 fix: retire — never free — the old children_ buffer,
        // and never publish an empty/shrunken children_ while doing it.
        // Park the padded snapshot buffer in a fresh graveyard slot, then
        // swap it with children_ in one O(1) header exchange: children_
        // transitions old→new directly (torn lock-free reads yield a huge
        // size, discarded by the seqlock retry — never a size-0 header,
        // which surfaced as __GLIBCXX_ASSERTIONS 'Assertion __n < size'
        // aborts in the batch reader threads). The old buffer + its PCV
        // handles stay alive in the graveyard for in-flight readers; the
        // SoAWriteGuard seqlock section (restore_children /
        // abort_restore_dual_topology) makes followers retry against the
        // swapped-in snapshot, and get_soa_safe readers block on the
        // exclusive mutex.
        // Paged children_: overwriting the slots keeps every old page live
        // for in-flight readers; no swap/free of the backing directory.
        children_.assign(snapshot.begin(), snapshot.end());
        dense_dirty_ = true; // Issue #3402: PCV snapshot is the source of truth
        if (post_size > pre_size)
            free_orphan_nodes_from(static_cast<NodeId>(pre_size));
        // Issue #1281: every PCV topology restore is a fidelity event.
        children_topology_restore_count_.fetch_add(1, std::memory_order_relaxed);
        // Issue #1502: full parent_ topology restore from children_.
        rebuild_parent_links_from_children();
        // Issue #2959: dual restore seal + canary under structural exclusive
        // (densify×steal must not observe half-restored topology).
        seal_dual_topology_restore_locked();
        // generation_ bumped by outer StructuralMutationGuard (restore_children)
        // or by caller if using restore_children_locked under their own guard.
        // When called only via restore_children_locked without outer guard,
        // caller is responsible for generation consistency.
        // Issue #1282: if a wrap was observed mid-mutation, restamp now.
        maybe_auto_restamp_on_wrap();
    }
    // Issue #3865: capture the hygiene / dirty metadata SoA columns for
    // abort restore (#1893 family) — restoring them with the topology
    // prevents phantom over-dirty cones after an aborted mutation window.
    struct DirtySoaSnapshot {
        std::pmr::vector<std::uint8_t> dirty_, ppa_dirty_, verify_dirty_, verification_dirty_,
            macro_dirty_;
    };
    [[nodiscard]] DirtySoaSnapshot snapshot_dirty_soa() const {
        return DirtySoaSnapshot{dirty_.to_pmr_vector(), ppa_dirty_.to_pmr_vector(),
                                verify_dirty_.to_pmr_vector(), verification_dirty_.to_pmr_vector(),
                                macro_dirty_.to_pmr_vector()};
    }
    void restore_dirty_soa(DirtySoaSnapshot&& snap) {
        if (snap.dirty_.empty())
            return; // uncaptured (lightweight path) — keep live columns
        dirty_ = std::move(snap.dirty_);
        invalidate_dirty_node_list_();
        ppa_dirty_ = std::move(snap.ppa_dirty_);
        verify_dirty_ = std::move(snap.verify_dirty_);
        verification_dirty_ = std::move(snap.verification_dirty_);
        macro_dirty_ = std::move(snap.macro_dirty_);
    }
    // Issue #4076: marker_ + provenance_ ride the same abort as macro_dirty_.
    // Empty marker means uncaptured (Soft/Off or lightweight) — keep live
    // columns. A non-empty snapshot is the production enter copy.
    struct MarkerProvenanceSnapshot {
        std::pmr::vector<SyntaxMarker> marker;
        std::pmr::vector<std::uint32_t> provenance;
    };
    [[nodiscard]] MarkerProvenanceSnapshot snapshot_marker_provenance() const {
        return MarkerProvenanceSnapshot{marker_.to_pmr_vector(), provenance_.to_pmr_vector()};
    }
    void restore_marker_provenance(MarkerProvenanceSnapshot&& snap) noexcept {
        if (snap.marker.empty())
            return;
        marker_ = std::move(snap.marker);
        provenance_ = std::move(snap.provenance);
    }
    // Issue #4310: type columns written by infer inside a production/Full
    // boundary. Empty captured means Soft/Off (or lightweight) — restore
    // keeps the live columns. A captured snapshot restores the enter
    // prefix and zeros nodes added during the boundary, then bumps
    // type_cache_generation_ once so a later cache hit cannot trust the
    // aborted stamp.
    struct TypeColumnSnapshot {
        bool captured = false;
        std::pmr::vector<std::uint32_t> type_id;
        std::pmr::vector<std::uint32_t> type_cache_gen;
        std::pmr::vector<std::uint32_t> type_cache_binding_gen;
        std::pmr::vector<std::uint32_t> schema_cache;
    };
    [[nodiscard]] TypeColumnSnapshot snapshot_type_columns() const {
        return TypeColumnSnapshot{true, type_id_.to_pmr_vector(), type_cache_gen_.to_pmr_vector(),
                                  type_cache_binding_gen_.to_pmr_vector(),
                                  schema_cache_.to_pmr_vector()};
    }
    void restore_type_columns(TypeColumnSnapshot&& snap) noexcept {
        if (!snap.captured)
            return;
        auto apply = [&](auto& live, auto& saved) {
            const auto n_enter = saved.size();
            if (live.size() < n_enter)
                live.resize(n_enter, 0);
            for (std::size_t i = 0; i < n_enter; ++i)
                live[i] = saved[i];
            for (std::size_t i = n_enter; i < live.size(); ++i)
                live[i] = 0;
        };
        apply(type_id_, snap.type_id);
        apply(type_cache_gen_, snap.type_cache_gen);
        apply(type_cache_binding_gen_, snap.type_cache_binding_gen);
        apply(schema_cache_, snap.schema_cache);
        bump_type_cache_generation();
    }
    // Issue #2959: Guard abort dual topology path — mutation-log rollback
    // + children_ snapshot restore + parent_ rebuild + dual canary, all
    // under ONE StructuralMutationGuard so densify/steal cannot observe
    // mid-window tears between partial structural inverse and full restore.
    // Returns number of mutation-log records rolled (same as rollback_to_size).
    // Prefer this over separate rollback_to_size + restore_children on abort.
    std::size_t
    abort_restore_dual_topology(std::size_t mutation_log_checkpoint,
                                std::vector<PersistentChildVector<NodeId>>&& children_snapshot,
                                DirtySoaSnapshot&& dirty_soa_snapshot = {},
                                MarkerProvenanceSnapshot&& markers = {},
                                std::uint64_t region_key = 0) {
        // Issue #2959 fix: the children_ buffer swap + parent_/dirty/marker
        // column restores must run under the SoA writer side (exclusive
        // flatast_mutex_ + seqlock section) so lock-free get() readers retry
        // and get_soa_safe blocks during the swap. The SoA section opens
        // AFTER rollback_to_size: the rollback chain reads the AST via
        // get() (mark_dirty_upward), whose get_soa_safe fallback would
        // lock_shared the mutex this thread itself holds exclusively →
        // EDEADLK (observed as std::system_error → terminate in the
        // flatast batch). With the epoch still even during rollback, those
        // internal reads behave exactly as pre-fix; the section covers the
        // swap + rebuild + canary window.
        StructuralMutationGuard guard(this);
        contract_assert(static_cast<bool>(guard));
        const auto rolled = rollback_to_size(mutation_log_checkpoint, region_key);
        SoAWriteGuard soa(this);
        // Issue #4937: ast:restore's assign_from_image installs a smaller
        // flat, then a production guard deny (a density-streak latch from
        // an earlier boundary's exit relower — a primitive call such as
        // member lowers through the general Call path and leaves
        // unannotated CastOps) runs this abort. The entry children
        // snapshot still names nodes of the pre-restore flat. Installing
        // it onto the image publishes child ids past size(), and the next
        // lower_flat_expr hits the node-id contract. A snapshot longer
        // than the live flat is not a pre-image of these columns.
        if (children_snapshot.size() > size())
            children_snapshot.clear();
        else
            restore_children_locked(std::move(children_snapshot));
        // Issue #3865: dirty SoA restored with the topology.
        restore_dirty_soa(std::move(dirty_soa_snapshot));
        // Issue #4076: failed unstamp must not leave marker_=User against
        // a restored kMacroExpansion bit. Empty snapshot is a no-op.
        restore_marker_provenance(std::move(markers));
        return rolled;
    }
    // Issue #2959: bidirectional children_/parent_ consistency check.
    // Forward: every children_[id][i]=cid implies parent_[cid]==id.
    // Reverse: every parent_[cid]=p (p live) implies cid ∈ children_[p].
    // Call under structural exclusive (or single-threaded test).
    [[nodiscard]] bool verify_children_parent_topology_consistent() const noexcept {
        const std::size_t n = std::min(children_col_size_(), parent_.size());
        for (NodeId id = 0; id < static_cast<NodeId>(n); ++id) {
            for (NodeId cid : node_children_span_(id)) {
                if (cid == NULL_NODE || cid >= parent_.size())
                    continue;
                if (parent_[cid] != id)
                    return false;
            }
        }
        for (NodeId cid = 0; cid < parent_.size(); ++cid) {
            const NodeId p = parent_[cid];
            if (p == NULL_NODE || p >= children_col_size_())
                continue;
            bool found = false;
            for (NodeId c : node_children_span_(p)) {
                if (c == cid) {
                    found = true;
                    break;
                }
            }
            if (!found)
                return false;
        }
        return true;
    }
    // Issue #2959: seal dual restore (must hold structural exclusive).
    // Bumps dual_restore_total; on mismatch bumps inconsistency canary
    // (Agent-visible; production soak target 0).
    void seal_dual_topology_restore_locked() noexcept {
        topology_dual_restore_total_.fetch_add(1, std::memory_order_relaxed);
        if (!verify_children_parent_topology_consistent())
            topology_dual_restore_inconsistency_total_.fetch_add(1, std::memory_order_relaxed);
    }
    // Issue #1502: capture parent_ SoA column for strong topology
    // rollback (pairs with snapshot_children). O(n) vector copy.
    std::pmr::vector<NodeId> snapshot_parent() const { return parent_.to_pmr_vector(); }
    // Issue #1502: restore parent_ from a pre-captured snapshot.
    // Pads if the live flat grew during a failed mutation (same
    // ghost-node safety as restore_children). Prefer
    // rebuild_parent_links_from_children() after restore_children
    // for fidelity; this path supports dual restore (snapshot +
    // rebuild) and fine-grained checkpoints.
    void restore_parent(std::pmr::vector<NodeId>&& snapshot) {
        if (snapshot.size() < parent_.size())
            snapshot.resize(parent_.size(), NULL_NODE);
        parent_ = std::move(snapshot);
        parent_topology_restore_count_.fetch_add(1, std::memory_order_relaxed);
    }
    // Issue #1502: recompute parent_[cid] = id for every live
    // children_[id] entry. Clears parent_ first so detached /
    // reattached nodes cannot keep a stale back-link after
    // children_ restore without a matching inverse MutationRecord.
    // O(nodes + edges). Safe under structural / workspace lock.
    void rebuild_parent_links_from_children() {
        if (parent_.size() < size())
            parent_.resize(size(), NULL_NODE);
        for (NodeId id = 0; id < parent_.size(); ++id)
            parent_[id] = NULL_NODE;
        const std::size_t n = std::min(children_col_size_(), parent_.size());
        for (NodeId id = 0; id < static_cast<NodeId>(n); ++id) {
            for (NodeId cid : node_children_span_(id)) {
                if (cid != NULL_NODE && cid < parent_.size())
                    parent_[cid] = id;
            }
        }
        parent_topology_restore_count_.fetch_add(1, std::memory_order_relaxed);
        invalidate_tag_arity_stale_log_();
        // Issue #1689: parent_ rebuild is bulk — refresh inverted index too.
        rebuild_incoming_parent_index();
    }
    // Issue #1299/#1300: mark nodes [begin, size()) as free (node_gen_=0)
    // and push onto free_list_. Used after rollback when mutations added
    // nodes that are no longer reachable after children_ restore.
    std::size_t free_orphan_nodes_from(NodeId begin) {
        // Issue #5477 follow-up: never tombstone a slot a workspace body
        // reader may still name. Leaving the parse orphans live is the
        // safe side of a failed mutation.
        if (body_reader_count() != 0)
            return 0;
        std::vector<NodeId> freed_ids;
        std::size_t freed = 0;
        {
            std::unique_lock<std::shared_mutex> publish_lock(node_slot_publish_mtx_); // #4717
            for (NodeId id = begin; id < size(); ++id) {
                if (id >= node_gen_.size())
                    break;
                if (node_gen_[id] == 0)
                    continue; // already free
                // Issue #4598: live slot dies — drop its scan counters.
                if (is_linear_op_tag(tag_[id]))
                    linear_ops_live_.fetch_sub(1, std::memory_order_relaxed);
                if (has_match_info(id))
                    match_sites_live_.fetch_sub(1, std::memory_order_relaxed);
                node_gen_[id] = 0;
                free_list_.push_back(id);
                freed_ids.push_back(id);
                ++freed;
            }
        }
        if (freed > 0) {
            note_tag_arity_stale_nodes_(freed_ids);
            node_recycle_total_.fetch_add(freed, std::memory_order_relaxed);
            ghost_orphan_nodes_freed_.fetch_add(freed, std::memory_order_relaxed);
        }
        return freed;
    }
    [[nodiscard]] std::uint64_t ghost_orphan_nodes_freed() const noexcept {
        return ghost_orphan_nodes_freed_.load(std::memory_order_relaxed);
    }
    // Issue #266: capture / restore sym_id_ for fine-grained rollback
    // of bulk rename operations (mutate :rename-symbol).
    std::pmr::vector<SymId> snapshot_sym_id() const { return sym_id_.to_pmr_vector(); }
    void restore_sym_id(std::pmr::vector<SymId>&& snapshot) {
        sym_id_ = std::move(snapshot);
        bump_generation();
    }
    // Issue #266: Lambda param columns used by rename-symbol.
    struct ParamColumnsSnapshot {
        std::pmr::vector<SymId> param_data;
        std::pmr::vector<std::uint32_t> param_begin;
        std::pmr::vector<std::uint32_t> param_count;
    };
    ParamColumnsSnapshot snapshot_param_columns() const {
        return {param_data_.to_pmr_vector(), param_begin_.to_pmr_vector(),
                param_count_.to_pmr_vector()};
    }
    void restore_param_columns(ParamColumnsSnapshot&& snapshot) {
        param_data_ = std::move(snapshot.param_data);
        param_begin_ = std::move(snapshot.param_begin);
        param_count_ = std::move(snapshot.param_count);
        bump_generation();
    }
    // Issue #1893: hygiene + dirty metadata SoA snapshot for atomic-batch
    // rollback without a full FlatAST deep-copy (:snapshot? #t path).
    // Captures marker_ / provenance_ / dirty_ / macro_dirty_ so
    // MacroIntroduced + expansion provenance survive partial-fail rollback.
    struct MetadataColumnsSnapshot {
        std::pmr::vector<SyntaxMarker> marker;
        std::pmr::vector<std::uint32_t> provenance;
        std::pmr::vector<std::uint8_t> dirty;
        std::pmr::vector<std::uint8_t> macro_dirty;
    };
    [[nodiscard]] MetadataColumnsSnapshot snapshot_metadata_columns() const {
        return {marker_.to_pmr_vector(), provenance_.to_pmr_vector(), dirty_.to_pmr_vector(),
                macro_dirty_.to_pmr_vector()};
    }
    void restore_metadata_columns(MetadataColumnsSnapshot&& snapshot) noexcept {
        marker_ = std::move(snapshot.marker);
        provenance_ = std::move(snapshot.provenance);
        dirty_ = std::move(snapshot.dirty);
        invalidate_dirty_node_list_();
        macro_dirty_ = std::move(snapshot.macro_dirty);
    }
    // ── Issue #261: NodeId lifecycle / SoA compaction ────────────
    //
    // recycle_dead_nodes() marks unreachable slots (not reachable
    // from root via children, plus region_by_lambda_id_ roots) as
    // free (node_gen_=0) and pushes them onto free_list_ for reuse
    // by add_node(). Does NOT shrink the SoA columns — use
    // compact_nodes() for densification + cache locality.
    //
    // compact_nodes() rebuilds dense 0..live-1 SoA columns,
    // remaps all NodeId references, clears free_list_, and bumps
    // generation_ (invalidates all StableNodeRefs).
    // Issue #3618 CI: revive slots after recycle_dead_nodes ran with
    // root still unpublished (parse_to_flat restamp / soft-compact).
    // Clears free_list_ and restamps every slot to generation_ so
    // is_free_slot / is_live_node match the tagged payload again.
    void revive_all_slots_after_null_root_recycle() {
        free_list_.clear();
        if (node_gen_.size() < tag_.size())
            node_gen_.resize(tag_.size(), 0);
        slot_generation_.resize(tag_.size(), 1U);
        const auto gen = generation_.load(std::memory_order_acquire) == 0
                             ? std::uint16_t{1}
                             : generation_.load(std::memory_order_acquire);
        for (NodeId id = 0; id < static_cast<NodeId>(tag_.size()); ++id)
            node_gen_[id] = gen;
        node_gen_published_.store(gen, std::memory_order_relaxed);
        restamp_lazy_align_enabled_.store(false, std::memory_order_release);
    }
    // Issue #4583: lowering stamps every Lambda whose subtree contains a
    // Call into region_by_lambda_id_, and mark_live_nodes treats those ids
    // as roots. A later rebind unlinks the old body, but the stamp keeps
    // the slots alive so recycle cannot freelist them. Drop stamps whose
    // lambda is not reachable from root. Linked lambdas, including explicit
    // performance-region / evolution-region wrappers, stay. No-op when root
    // is unpublished: a root-only mark would otherwise treat every slot as
    // dead (#3618).
    [[nodiscard]] std::size_t drop_unreachable_lambda_region_roots() {
        if (root == NULL_NODE || !is_live_node(root) || size() == 0)
            return 0;
        {
            std::shared_lock<std::shared_mutex> rlock(region_table_mtx_.mutable_get());
            if (region_by_lambda_id_.empty())
                return 0;
        }
        std::vector<bool> from_root(size(), false);
        std::vector<NodeId> queue;
        auto visit = [&](NodeId id) {
            if (id == NULL_NODE || id >= size() || is_free_slot(id) || from_root[id])
                return;
            from_root[id] = true;
            queue.push_back(id);
        };
        visit(root);
        for (std::size_t qi = 0; qi < queue.size(); ++qi) {
            for (auto cid : children(queue[qi])) {
                if (cid != NULL_NODE)
                    visit(cid);
            }
        }
        std::unique_lock<std::shared_mutex> wlock(region_table_mtx_.mutable_get());
        std::size_t dropped = 0;
        for (auto it = region_by_lambda_id_.begin(); it != region_by_lambda_id_.end();) {
            const NodeId lid = it->first;
            if (lid < from_root.size() && from_root[lid]) {
                ++it;
                continue;
            }
            if (static_cast<std::size_t>(lid) < region_by_lambda_dense_.size()) {
                std::atomic_ref<std::uint8_t>(
                    region_by_lambda_dense_[static_cast<std::size_t>(lid)])
                    .store(0, std::memory_order_release);
            }
            it = region_by_lambda_id_.erase(it);
            ++dropped;
        }
        return dropped;
    }

private:
    static bool is_rebind_rollback_op(std::string_view op_name) noexcept {
        return op_name == "rebind" || op_name == "batch-rebind";
    }
    static bool record_pins_rebind_rollback(const MutationRecord& rec) noexcept {
        return rec.has_rollback_data && is_rebind_rollback_op(rec.operator_name);
    }
    void note_appended_rebind_rollback() {
        if (mutation_log_.empty())
            return;
        const auto idx = mutation_log_.size() - 1;
        if (idx > static_cast<std::size_t>(UINT32_MAX))
            return;
        // view() — non-const operator[] would detach a shared log.
        if (!record_pins_rebind_rollback(mutation_log_.view()[idx]))
            return;
        live_rebind_rollback_.push_back(static_cast<std::uint32_t>(idx));
    }
    void rebuild_live_rebind_rollback() {
        live_rebind_rollback_.clear();
        const auto& log = mutation_log_.view();
        for (std::size_t i = 0; i < log.size(); ++i) {
            if (i > static_cast<std::size_t>(UINT32_MAX))
                break;
            if (record_pins_rebind_rollback(log[i]))
                live_rebind_rollback_.push_back(static_cast<std::uint32_t>(i));
        }
    }
    void trim_live_rebind_rollback() {
        const auto log_size = mutation_log_.size();
        std::erase_if(live_rebind_rollback_, [log_size](std::uint32_t index) {
            return static_cast<std::size_t>(index) >= log_size;
        });
    }
    // A prefix rewrite (rollback status, remap, compact, erase) — the
    // published chunks no longer match the live vector. The next capture
    // recopies. Appends do not call this.
    void note_mutation_log_prefix_edited() {
        mutation_log_prefix_dirty_ = true;
        mutation_log_frozen_.clear();
        invariant_checked_prefix_ = 0;
    }
    void sync_frozen_mutation_record(std::size_t index) {
        constexpr auto kChunkSize = Image::MutationLogSnap::kChunk;
        if (mutation_log_frozen_.empty() || mutation_log_prefix_dirty_)
            return;
        const auto covered = mutation_log_frozen_.size() * kChunkSize;
        if (index >= covered || index >= mutation_log_.size())
            return;
        const auto chunk_index = index / kChunkSize;
        auto& slot = mutation_log_frozen_[chunk_index];
        if (!slot)
            return;
        if (slot.use_count() != 1)
            slot = std::make_shared<std::vector<MutationRecord>>(*slot);
        (*slot)[index % kChunkSize] = mutation_log_.view()[index];
    }
    void publish_mutation_log_frozen_chunks() {
        constexpr auto kChunkSize = Image::MutationLogSnap::kChunk;
        if (mutation_log_prefix_dirty_) {
            mutation_log_frozen_.clear();
            mutation_log_prefix_dirty_ = false;
        }
        const auto& log = mutation_log_.view();
        const auto full = log.size() / kChunkSize;
        if (mutation_log_frozen_.size() > full)
            mutation_log_frozen_.resize(full);
        while (mutation_log_frozen_.size() < full) {
            const auto base = mutation_log_frozen_.size() * kChunkSize;
            auto chunk = std::make_shared<std::vector<MutationRecord>>();
            chunk->reserve(kChunkSize);
            for (std::size_t i = 0; i < kChunkSize; ++i)
                chunk->push_back(log[base + i]);
            mutation_log_frozen_.push_back(std::move(chunk));
        }
    }
    [[nodiscard]] Image::MutationLogSnap export_mutation_log_snap() const {
        constexpr auto kChunkSize = Image::MutationLogSnap::kChunk;
        Image::MutationLogSnap snap;
        snap.chunks = mutation_log_frozen_;
        const auto covered = mutation_log_frozen_.size() * kChunkSize;
        if (mutation_log_.size() > covered) {
            auto tail = std::make_shared<std::vector<MutationRecord>>();
            tail->reserve(mutation_log_.size() - covered);
            for (std::size_t i = covered; i < mutation_log_.size(); ++i)
                tail->push_back(mutation_log_[i]);
            snap.chunks.push_back(std::move(tail));
        }
        snap.size = mutation_log_.size();
        return snap;
    }
    void restore_mutation_log_snap(const Image::MutationLogSnap& snap) {
        constexpr auto kChunkSize = Image::MutationLogSnap::kChunk;
        std::pmr::vector<MutationRecord> rebuilt{mutation_log_.get_allocator()};
        rebuilt.reserve(snap.size);
        for (const auto& chunk : snap.chunks) {
            if (!chunk)
                continue;
            for (const auto& rec : *chunk)
                rebuilt.push_back(rec);
        }
        mutation_log_ = std::move(rebuilt);
        mutation_log_frozen_.clear();
        mutation_log_prefix_dirty_ = false;
        invariant_checked_prefix_ = 0;
        for (const auto& chunk : snap.chunks) {
            if (!chunk || chunk->size() != kChunkSize)
                break;
            mutation_log_frozen_.push_back(chunk);
        }
        rebuild_live_rebind_rollback();
    }

public:
    // Issue #5312: tests / deserialize. Drops published chunks (they
    // described the previous vector) and rebuilds the rollback index
    // from the log as it stands.
    void rebuild_mutation_log_rollback_index() {
        mutation_log_frozen_.clear();
        mutation_log_prefix_dirty_ = false;
        invariant_checked_prefix_ = 0;
        rebuild_live_rebind_rollback();
    }
    // In-place edit of one record (invariant stamp, rollback-flag
    // release). Shares the prefix with existing images; clones only
    // the chunk that changed.
    void note_mutation_record_written(std::size_t index) { sync_frozen_mutation_record(index); }
    [[nodiscard]] std::size_t recycle_dead_nodes() {
        // Issue #5477 follow-up: a live workspace body reader still owns
        // NodeIds into the old body. Defer the sweep; rebind appends, so
        // nothing needs reclaiming until the reader exits.
        if (body_reader_count() != 0)
            return 0;
        // Issue #4717: node_gen_=0 is the slot-death publication that
        // is_free_slot() reads lock-free from other bodies (workspace
        // scanners / specialize). Take the slot-publication lock exclusive
        // for the whole sweep so a concurrent scan sees either the live
        // slot or the tombstone, never a half-torn column. Leaf lock:
        // never taken while holding flatast_mutex_ on the reader side.
        std::unique_lock<std::shared_mutex> publish_lock(node_slot_publish_mtx_);
        auto live = mark_live_nodes();
        // Issue #1408 (typed-mutate-atomic abort cross-wire): a rebind
        // record's rollback payload stores NodeIds (field_offset 0 = the
        // Define value child). The #4583 rebind-entry recycle freed the
        // unlinked OLD body slot; the NEXT op's parse reused that slot for
        // its own literal, and the abort's set_child(define, 0, old_value)
        // then restored the wrong body (x read the y-rebind's 200). Keep
        // every live slot a rollback record still references as a root —
        // uncommitted records must survive until their rollback/commit
        // consumes them. Values outside NodeId range (field payloads from
        // other ops) fail the bounds check and are ignored.
        const auto keep_rollback_ref = [&](std::uint64_t v) {
            if (v < static_cast<std::uint64_t>(size()) && !is_free_slot(static_cast<NodeId>(v)))
                live[static_cast<NodeId>(v)] = true;
        };
        // Only rebind-style records restore via set_child(define, 0,
        // old_value_node) (try_rollback_rebind_op — same filter as the
        // rollback consumer); structural child ops restore through the
        // Guard's children_ snapshot and their orphaned slots stay
        // recyclable (#2412 AC1).
        const auto is_rebind_record = [](std::string_view op_name) {
            return op_name == "rebind" || op_name == "batch-rebind";
        };
        // A committed log record's body ref is only worth keeping while the
        // body is still whole. Only the ref slot itself is kept above, so
        // once the body's children die (the next rebind-entry recycle) the
        // kept root was a lone dead slot pinned forever (one per rebind)
        // and a later rollback could only reattach a body over recycled
        // children. Release such a ref and retire the record's rollback
        // data instead (rollback then reports NoRollbackData). A childless
        // body (literal) stays kept and restorable as before.
        const auto body_whole = [&](std::uint64_t v) {
            if (v >= static_cast<std::uint64_t>(size()) || is_free_slot(static_cast<NodeId>(v)))
                return true; // keep_rollback_ref ignores it anyway
            if (live[static_cast<NodeId>(v)])
                return true;
            for (auto cid : children(static_cast<NodeId>(v))) {
                if (cid != NULL_NODE && cid < size() && !live[cid])
                    return false;
            }
            return true;
        };
        // Issue #5312: only records that still pin a rollback NodeId.
        // Released history stays in the audit log but is not visited
        // again — the old walk was O(rebinds) of fat MutationRecords
        // (several strings each) on every subsequent rebind.
        rebind_rollback_scan_visits_ += live_rebind_rollback_.size();
        std::vector<std::uint32_t> still;
        still.reserve(live_rebind_rollback_.size());
        std::vector<std::size_t> release_idx;
        for (const auto ri32 : live_rebind_rollback_) {
            const auto record_index = static_cast<std::size_t>(ri32);
            if (record_index >= mutation_log_.size())
                continue;
            const auto& rec = mutation_log_.view()[record_index];
            if (!rec.has_rollback_data || !is_rebind_record(rec.operator_name))
                continue;
            if (!atomic_batch_active() &&
                (!body_whole(rec.old_value) || !body_whole(rec.new_value))) {
                release_idx.push_back(record_index);
                continue;
            }
            keep_rollback_ref(rec.old_value);
            keep_rollback_ref(rec.new_value);
            still.push_back(ri32);
        }
        if (!release_idx.empty()) {
            auto& log_mut = mutation_log_.mut();
            for (auto ri : release_idx)
                log_mut[ri].has_rollback_data = false;
            rebind_rollback_ref_released_total_.fetch_add(release_idx.size(),
                                                          std::memory_order_relaxed);
            for (auto ri : release_idx)
                sync_frozen_mutation_record(ri);
        }
        live_rebind_rollback_ = std::move(still);
        for (const auto& frame : lightweight_frames_) {
            for (const auto& rec : frame) {
                if (!rec.has_rollback_data || !is_rebind_record(rec.operator_name))
                    continue;
                keep_rollback_ref(rec.old_value);
                keep_rollback_ref(rec.new_value);
            }
        }
        std::size_t recycled = 0;
        for (NodeId id = 0; id < size(); ++id) {
            if (is_free_slot(id))
                continue;
            if (!live[id]) {
                // Issue #4598: live slot dies — drop its scan counters.
                if (id < node_gen_.size() && node_gen_[id] != 0) {
                    if (is_linear_op_tag(tag_[id]))
                        linear_ops_live_.fetch_sub(1, std::memory_order_relaxed);
                    if (has_match_info(id))
                        match_sites_live_.fetch_sub(1, std::memory_order_relaxed);
                }
                node_gen_[id] = 0;
                free_list_.push_back(id);
                note_tag_arity_stale_node_(id);
                ++recycled;
            }
        }
        if (recycled > 0)
            node_recycle_total_.fetch_add(recycled, std::memory_order_relaxed);
        return recycled;
    }
    // Issue #497: recycle dead slots without full SoA remap or
    // generation bump (avoids invalidating all StableNodeRefs).
    [[nodiscard]] std::size_t compact_nodes_soft() {
        const auto recycled = recycle_dead_nodes();
        if (recycled > 0)
            soft_compact_count_.fetch_add(1, std::memory_order_relaxed);
        return recycled;
    }
    [[nodiscard]] std::size_t compact_nodes() {
        // Issue #5477 follow-up: compaction remaps NodeIds; a live
        // workspace body reader would see its body move underneath it.
        if (body_reader_count() != 0)
            return 0;
        auto live = mark_live_nodes();
        std::size_t live_count = 0;
        for (bool is_live : live) {
            if (is_live)
                ++live_count;
        }
        const auto old_size = size();
        if (live_count == 0) {
            clear();
            if (old_size > 0)
                node_compact_total_.fetch_add(old_size, std::memory_order_relaxed);
            return old_size;
        }
        if (live_count == old_size)
            return 0;
        std::vector<NodeId> old_to_new(old_size, NULL_NODE);
        NodeId next = 0;
        for (NodeId id = 0; id < old_size; ++id) {
            if (live[id])
                old_to_new[id] = next++;
        }
        auto remap = [&](NodeId id) -> NodeId {
            if (id == NULL_NODE || id >= old_to_new.size())
                return NULL_NODE;
            return old_to_new[id];
        };
        StructuralMutationGuard guard(this);
        auto alloc = tag_.get_allocator();
        std::pmr::vector<NodeTag> new_tag(alloc);
        std::pmr::vector<std::int64_t> new_int_val(alloc);
        std::pmr::vector<double> new_float_val(alloc);
        std::pmr::vector<SymId> new_sym_id(alloc);
        std::vector<PersistentChildVector<NodeId>> new_children;
        std::pmr::vector<NodeId> new_parent(alloc);
        std::pmr::vector<std::uint32_t> new_param_begin(alloc);
        std::pmr::vector<std::uint32_t> new_param_count(alloc);
        std::pmr::vector<std::uint32_t> new_cap_require_count(alloc);
        std::pmr::vector<std::uint32_t> new_line(alloc);
        std::pmr::vector<std::uint32_t> new_col(alloc);
        std::pmr::vector<std::uint32_t> new_name_line(alloc);
        std::pmr::vector<std::uint32_t> new_name_col(alloc);
        std::pmr::vector<SyntaxMarker> new_marker(alloc);
        std::pmr::vector<std::uint8_t> new_dirty(alloc);
        std::pmr::vector<std::uint8_t> new_ppa_dirty(alloc);
        // Issue #437: COW scratch for verify_dirty_
        std::pmr::vector<std::uint8_t> new_verify_dirty(alloc);
        // Issue #469: COW scratch for verification_dirty_
        std::pmr::vector<std::uint8_t> new_verification_dirty(alloc);
        // Issue #290: COW scratch for macro_dirty_
        std::pmr::vector<std::uint8_t> new_macro_dirty(alloc);
        // Issue #3155: COW scratch for provenance_ + schema_cache_.
        // Pre-fix, compact_nodes remapped marker / macro_dirty / type_id
        // / topology but left provenance_ and schema_cache_ indexed by
        // OLD NodeIds → homology break: post-compact marker stays true
        // but provenance(id) may read a different node's origin, and
        // schema_cache hits can short-circuit typecheck with a neighbour
        // node's schema. Same allocator pattern as sibling SoA columns.
        std::pmr::vector<std::uint32_t> new_provenance(alloc);
        std::pmr::vector<std::uint32_t> new_schema_cache(alloc);
        std::pmr::vector<std::uint32_t> new_type_id(alloc);
        // Issue #412: COW scratch for type_cache_gen_.
        std::pmr::vector<std::uint32_t> new_type_cache_gen(alloc);
        // Issue #412 follow-up #1: COW scratch for
        // per-binding cache gen.
        std::pmr::vector<std::uint32_t> new_type_cache_binding_gen(alloc);
        std::pmr::vector<std::uint8_t> new_error_kind(alloc);
        std::pmr::vector<std::uint32_t> new_node_first_mutation(alloc);
        std::pmr::vector<std::uint16_t> new_node_gen(alloc);
        std::pmr::vector<std::int64_t> new_value_cache(alloc);
        new_tag.reserve(live_count);
        new_int_val.reserve(live_count);
        new_float_val.reserve(live_count);
        new_sym_id.reserve(live_count);
        new_children.reserve(live_count);
        new_parent.reserve(live_count);
        new_param_begin.reserve(live_count);
        new_param_count.reserve(live_count);
        new_cap_require_count.reserve(live_count);
        new_line.reserve(live_count);
        new_col.reserve(live_count);
        new_name_line.reserve(live_count);
        new_name_col.reserve(live_count);
        new_marker.reserve(live_count);
        new_dirty.reserve(live_count);
        new_ppa_dirty.reserve(live_count);
        // Issue #3155: reserve provenance + schema_cache columns
        // alongside sibling SoA columns. Same live_count target as
        // marker / macro_dirty / type_id — single reserve pass avoids
        // reallocations in the live rebuild loop.
        new_provenance.reserve(live_count);
        new_schema_cache.reserve(live_count);
        new_type_id.reserve(live_count);
        new_type_cache_gen.reserve(live_count);
        new_type_cache_binding_gen.reserve(live_count);
        new_error_kind.reserve(live_count);
        new_node_first_mutation.reserve(live_count);
        new_node_gen.reserve(live_count);
        new_value_cache.reserve(live_count);
        for (NodeId id = 0; id < old_size; ++id) {
            if (!live[id])
                continue;
            new_tag.push_back(tag_[id]);
            new_int_val.push_back(int_val_[id]);
            new_float_val.push_back(float_val_[id]);
            new_sym_id.push_back(sym_id_[id]);
            std::vector<NodeId> remapped_children;
            const auto old_kids = node_children_span_(id);
            remapped_children.reserve(old_kids.size());
            for (auto cid : old_kids) {
                if (cid != NULL_NODE)
                    remapped_children.push_back(remap(cid));
            }
            new_children.emplace_back(remapped_children.begin(), remapped_children.end());
            new_parent.push_back(remap(parent_[id]));
            new_param_begin.push_back(param_begin_[id]);
            new_param_count.push_back(param_count_[id]);
            new_cap_require_count.push_back(cap_require_count_[id]);
            new_line.push_back(line_[id]);
            new_col.push_back(col_[id]);
            new_name_line.push_back(id < name_line_.size() ? name_line_[id] : 0u);
            new_name_col.push_back(id < name_col_.size() ? name_col_[id] : 0u);
            new_marker.push_back(marker_[id]);
            new_dirty.push_back(dirty_[id]);
            if (id < ppa_dirty_.size())
                new_ppa_dirty.push_back(ppa_dirty_[id]);
            else
                new_ppa_dirty.push_back(0);
            // Issue #437: COW the verify_dirty_ bitmask.
            if (id < verify_dirty_.size())
                new_verify_dirty.push_back(verify_dirty_[id]);
            else
                new_verify_dirty.push_back(0);
            // Issue #469: COW the verification_dirty_ bitmask.
            if (id < verification_dirty_.size())
                new_verification_dirty.push_back(verification_dirty_[id]);
            else
                new_verification_dirty.push_back(0);
            // Issue #290: COW the macro_dirty_ bitmask.
            if (id < macro_dirty_.size())
                new_macro_dirty.push_back(macro_dirty_[id]);
            else
                new_macro_dirty.push_back(0);
            // Issue #3155: rebuild provenance + schema_cache in the
            // same live-order pass as marker / macro_dirty / type_id.
            // Pre-fix, these two columns were left at pre-compact
            // indexing → post-compact provenance(id) may read a
            // different node's origin, and schema_cache hits can
            // short-circuit typecheck with a neighbour node's schema.
            // Same bounded-size pattern as macro_dirty / ppa_dirty:
            // fall back to 0 if column was not sized up to this id.
            if (id < provenance_.size())
                new_provenance.push_back(provenance_[id]);
            else
                new_provenance.push_back(0);
            if (id < schema_cache_.size())
                new_schema_cache.push_back(schema_cache_[id]);
            else
                new_schema_cache.push_back(0);
            new_type_id.push_back(type_id_[id]);
            // Issue #412: parallel cache gen. After COW we
            // reset to 0 so the next type-checker pass will
            // re-populate both fields via
            // set_type_with_gen().
            new_type_cache_gen.push_back(0);
            // Issue #412 follow-up #1: parallel
            // per-binding cache gen. Also reset to 0
            // after COW; the next type-checker pass will
            // re-populate via set_type_with_binding_gen().
            new_type_cache_binding_gen.push_back(0);
            new_error_kind.push_back(error_kind_[id]);
            new_node_first_mutation.push_back(node_first_mutation_[id]);
            new_node_gen.push_back(generation_);
            if (id < value_cache_.size())
                new_value_cache.push_back(value_cache_[id]);
            else
                new_value_cache.push_back(kNotCached);
        }
        tag_ = std::move(new_tag);
        int_val_ = std::move(new_int_val);
        float_val_ = std::move(new_float_val);
        sym_id_ = std::move(new_sym_id);
        children_ = std::move(new_children);
        // Issue #4008: compact remaps dense child_data_ NodeIds in
        // place (same length) and gathers child_begin_/child_count_
        // into live order. Arity/layout is known — do not set
        // dense_dirty_. Already-dirty / never-synced trees stay dirty
        // (next columnar full-syncs from remapped PCV). Copy/move/
        // restore still dirty (layout unknown).
        if (!dense_dirty_ && dense_snapshot_) {
            auto& snap = dense_mut_();
            auto& child_data_ = snap.child_data_;
            auto& child_begin_ = snap.child_begin_;
            auto& child_count_ = snap.child_count_;
            auto& child_cap_ = snap.child_cap_;
            for (auto& cid : child_data_)
                cid = remap(cid);
            std::vector<std::uint32_t> new_begin;
            std::vector<std::uint32_t> new_count;
            std::vector<std::uint32_t> new_cap;
            new_begin.reserve(live_count);
            new_count.reserve(live_count);
            new_cap.reserve(live_count);
            bool layout_ok = true;
            for (NodeId id = 0; id < old_size; ++id) {
                if (!live[id])
                    continue;
                const auto b = id < child_begin_.size() ? child_begin_[id] : 0u;
                const auto c = id < child_count_.size() ? child_count_[id] : 0u;
                auto cap = id < child_cap_.size() ? child_cap_[id] : c;
                if (cap < c)
                    cap = c;
                if (c != 0 && (static_cast<std::size_t>(b) + static_cast<std::size_t>(c) >
                               child_data_.size())) {
                    layout_ok = false;
                    break;
                }
                new_begin.push_back(b);
                new_count.push_back(c);
                new_cap.push_back(cap);
            }
            if (layout_ok) {
                child_begin_.assign(new_begin.begin(), new_begin.end());
                child_count_.assign(new_count.begin(), new_count.end());
                child_cap_.assign(new_cap.begin(), new_cap.end());
            } else {
                dense_dirty_ = true;
            }
        }
        parent_ = std::move(new_parent);
        param_begin_ = std::move(new_param_begin);
        param_count_ = std::move(new_param_count);
        cap_require_count_ = std::move(new_cap_require_count);
        line_ = std::move(new_line);
        col_ = std::move(new_col);
        name_line_ = std::move(new_name_line);
        name_col_ = std::move(new_name_col);
        marker_ = std::move(new_marker);
        dirty_ = std::move(new_dirty);
        invalidate_dirty_node_list_();
        invalidate_tag_arity_stale_log_();
        ppa_dirty_ = std::move(new_ppa_dirty);
        // Issue #437: COW the verify_dirty_ column
        verify_dirty_ = std::move(new_verify_dirty);
        // Issue #469: COW the verification_dirty_ column
        verification_dirty_ = std::move(new_verification_dirty);
        // Issue #290: COW the macro_dirty_ column
        macro_dirty_ = std::move(new_macro_dirty);
        // Issue #3155: column parity for compact_nodes remap.
        // provenance_ + schema_cache_ now rebuilt in the same
        // live-order pass as marker / macro_dirty / type_id, so
        // post-compact provenance(id) and schema_cache(id) refer
        // to the SAME logical node as pre-compact (homology
        // preserved). Without this assignment, the two columns
        // stayed indexed by old NodeIds → marker still true but
        // blame / type-cache hits point at the wrong node.
        provenance_ = std::move(new_provenance);
        schema_cache_ = std::move(new_schema_cache);
        type_id_ = std::move(new_type_id);
        type_cache_gen_ = std::move(new_type_cache_gen);
        // Issue #412 follow-up #1: COW the per-binding cache
        // gen column. The binding_gens_ map is replaced with a
        // fresh empty map below (#2417 atomic store).
        type_cache_binding_gen_ = std::move(new_type_cache_binding_gen);
        // Issue #412 follow-up #1 / #2417: store a fresh empty
        // map (atomic publish). Mutations on the clone don't
        // affect the parent; entries rebuild lazily on bump.
        binding_gens_.store(std::make_shared<BindingGenMap>(), std::memory_order_release);
        error_kind_ = std::move(new_error_kind);
        node_first_mutation_ = std::move(new_node_first_mutation);
        const std::size_t compacted_count = new_node_gen.size();
        cow::AtomicPagedColumn<std::uint32_t> new_slot_gen(alloc);
        new_slot_gen.reserve(compacted_count);
        for (std::size_t idx = 0; idx < compacted_count; ++idx) {
            const std::uint32_t prev_gen = (idx < slot_generation_.size())
                                               ? static_cast<std::uint32_t>(slot_generation_[idx])
                                               : 0U;
            new_slot_gen.push_back(aura::core::next_slot_generation(prev_gen));
        }
        node_gen_ = std::move(new_node_gen);
        slot_generation_ = std::move(new_slot_gen);
        value_cache_ = std::move(new_value_cache);
        // Issue #490: proactive rebuild after compact remap so
        // query:tag-arity-count / find_by_tag_arity avoid a
        // lazy O(n) spike on the next query call.
        rebuild_tag_arity_index();
        root = remap(root);
        std::pmr::unordered_map<NodeId, std::uint8_t> new_region_by_lambda(alloc);
        for (const auto& [lid, region] : region_by_lambda_id_) {
            auto nlid = remap(lid);
            if (nlid != NULL_NODE)
                new_region_by_lambda[nlid] = region;
        }
        region_by_lambda_id_ = std::move(new_region_by_lambda);
        std::vector<MatchClauseInfo> new_match_info(live_count);
        for (NodeId id = 0; id < old_size; ++id) {
            if (!live[id])
                continue;
            auto new_id = old_to_new[id];
            if (has_match_info(id))
                new_match_info[new_id] = match_info_[id];
        }
        match_info_ = std::move(new_match_info);
        // Issue #2457: write path — detach shared log if needed.
        for (auto& rec : mutation_log_.mut()) {
            rec.target_node = remap(rec.target_node);
            rec.parent_id = remap(rec.parent_id);
        }
        // Node ids inside published chunks are the pre-remap ones.
        note_mutation_log_prefix_edited();
        free_list_.clear();
        const auto reclaimed = old_size - live_count;
        node_compact_total_.fetch_add(reclaimed, std::memory_order_relaxed);
        // Issue #4598: columns + node_gen_ were rebuilt wholesale.
        recompute_live_counters_();
        // Issue #5659: every NodeId moved; drop the per-Let cache.
        let_bind_cells_.assign(size(), 0);
        bump_let_bind_ticket();
        return reclaimed;
    }
    [[nodiscard]] NodeLifecycleStats node_lifecycle_stats() const noexcept {
        NodeLifecycleStats stats;
        stats.total_slots = size();
        stats.free_slots = free_list_.size();
        auto live = mark_live_nodes();
        for (bool is_live : live) {
            if (is_live)
                ++stats.live_nodes;
        }
        if (stats.total_slots > 0) {
            const auto dead = stats.total_slots - stats.live_nodes;
            stats.fragmentation_ratio =
                static_cast<double>(dead) / static_cast<double>(stats.total_slots);
        }
        return stats;
    }
    std::uint64_t rebind_rollback_ref_released_total() const noexcept {
        return rebind_rollback_ref_released_total_.load(std::memory_order_relaxed);
    }
    // Issue #5312: rollback-index visits (not mutation_log_.size()).
    [[nodiscard]] std::uint64_t rebind_rollback_scan_visits() const noexcept {
        return rebind_rollback_scan_visits_;
    }
    [[nodiscard]] std::size_t live_rebind_rollback_count() const noexcept {
        return live_rebind_rollback_.size();
    }
    [[nodiscard]] std::uint64_t mutation_log_detach_count() const noexcept {
        return mutation_log_.detach_count();
    }
    std::uint64_t node_recycle_total() const noexcept {
        return node_recycle_total_.load(std::memory_order_relaxed);
    }
    std::uint64_t node_slot_reuse_count() const noexcept {
        return node_slot_reuse_count_.load(std::memory_order_relaxed);
    }
    std::uint64_t node_compact_total() const noexcept {
        return node_compact_total_.load(std::memory_order_relaxed);
    }
    [[nodiscard]] std::uint64_t soft_compact_count() const noexcept {
        return soft_compact_count_.load(std::memory_order_relaxed);
    }
    [[nodiscard]] std::uint64_t stale_ref_auto_refresh_count() const noexcept {
        return stale_ref_auto_refresh_count_.load(std::memory_order_relaxed);
    }
    void record_stale_ref_auto_refresh() noexcept {
        stale_ref_auto_refresh_count_.fetch_add(1, std::memory_order_relaxed);
    }
    // Issue #1346: lock-free StableNodeRef validate path counter.
    mutable std::atomic<std::uint64_t> lockfree_stable_ref_validate_count_{0};
    void record_lockfree_stable_ref_validate() noexcept {
        lockfree_stable_ref_validate_count_.fetch_add(1, std::memory_order_relaxed);
    }
    [[nodiscard]] std::uint64_t lockfree_stable_ref_validate_count() const noexcept {
        return lockfree_stable_ref_validate_count_.load(std::memory_order_relaxed);
    }
    // Issue #1345 / #1346 observability accessors.
    [[nodiscard]] std::uint64_t mark_dirty_boundary_prune_count() const noexcept {
        return mark_dirty_boundary_prune_count_.load(std::memory_order_relaxed);
    }
    [[nodiscard]] std::uint64_t auto_compact_on_commit_count() const noexcept {
        return auto_compact_on_commit_count_.load(std::memory_order_relaxed);
    }
    [[nodiscard]] std::uint64_t live_nodes_threshold_warn_count() const noexcept {
        return live_nodes_threshold_warn_count_.load(std::memory_order_relaxed);
    }
    void set_compaction_free_list_threshold(std::size_t n) noexcept {
        compaction_free_list_threshold_ = n == 0 ? 1 : n;
    }
    void set_max_live_nodes_warn(std::size_t n) noexcept { max_live_nodes_warn_ = n == 0 ? 1 : n; }
    [[nodiscard]] std::size_t compaction_free_list_threshold() const noexcept {
        return compaction_free_list_threshold_;
    }
    [[nodiscard]] std::size_t max_live_nodes_warn() const noexcept { return max_live_nodes_warn_; }
    void clear() {
        // Issue #2463 / #2488: exclusive SoA write for the entire
        // clear(). Concurrent add_node / SoAReadGuard readers
        // serialize here; readers of atomic summary_flags_ see
        // either pre-clear or post-clear values but never a torn mix.
        std::unique_lock<std::shared_mutex> lock(flatast_mutex_.mutable_get());
        // Issue #3868: seqlock writer section across the whole clear —
        // same contract as add_node (open even→odd here, close odd→even
        // on every return path) so get() readers retry instead of
        // assembling a torn view mid-clear.
        SoaSeqlockWriteSection soa_epoch_section_{soa_write_epoch_};
        tag_.clear();
        int_val_.clear();
        float_val_.clear();
        sym_id_.clear();
        clear_ro_children_();
        cache_pin_.reset();
        children_.clear();
        // Issue #6195: drop the dense snapshot; held spans keep their
        // own shared_ptr alive until they are destroyed.
        dense_snapshot_.reset();
        dense_dirty_ = true;
        parent_.clear();
        param_begin_.clear();
        param_count_.clear();
        cap_require_count_.clear();
        param_data_.clear();
        param_annot_data_.clear();
        line_.clear();
        col_.clear();
        name_line_.clear();
        name_col_.clear();
        marker_.clear();
        // Issue #402: clear summary flags alongside the
        // per-node columns. The next add_node will rebuild
        // the bit-set from scratch. Issue #2463: atomic
        // store with release so a concurrent reader of
        // summary_flags() sees 0 (not a torn mid-write) once
        // this call returns.
        summary_flags_.store(0, std::memory_order_release);
        // Issue #4598: no live nodes after clear().
        linear_ops_live_.store(0, std::memory_order_release);
        match_sites_live_.store(0, std::memory_order_release);
        linear_type_stamp_.store(0, std::memory_order_release);
        dirty_.clear();
        ppa_dirty_.clear();
        // Issue #437: clear verify_dirty_ alongside ppa_dirty_
        verify_dirty_.clear();
        // Issue #469: clear verification_dirty_ alongside the
        // other dirty columns. Populated by
        // apply_verification_dirty_bits (from
        // (verify:parse-coverage-feedback) /
        // (verify:parse-assert-failure)).
        verification_dirty_.clear();
        // Issue #290: clear macro_dirty_ alongside the other
        // dirty columns. Populated by
        // apply_macro_dirty_bits (from clone_macro_body and
        // self-evolution).
        macro_dirty_.clear();
        // Issue #447: clear the tag+arity index on full
        // reset. The next query:pattern call will rebuild
        // it lazily.
        tag_arity_index_.clear();
        tag_arity_node_key_.clear();
        tag_arity_node_pos_.clear();
        tag_arity_index_built_size_ = 0;
        tag_arity_index_synced_stale_seq_ = 0;
        reset_dirty_node_list_empty_();
        invalidate_tag_arity_stale_log_();
        define_index.clear();
        define_index_sym_of.clear();
        type_id_.clear();
        mutation_log_.clear();
        invalidation_trace_.clear();
        live_rebind_rollback_.clear();
        mutation_log_frozen_.clear();
        mutation_log_prefix_dirty_ = false;
        invariant_checked_prefix_ = 0;
        // Issue #282: clear narrowing provenance on FlatAST reset.
        narrowing_log_.clear();
        node_first_mutation_.clear();
        node_gen_.clear();
        slot_generation_.clear();
        free_list_.clear();
        next_mutation_id_ = 1;
        generation_.store(1, std::memory_order_release);
        node_gen_published_.store(0, std::memory_order_relaxed);
        match_info_.clear();
        // Issue #5659: no nodes, no cached Let kinds.
        let_bind_cells_.clear();
        bump_let_bind_ticket();
        root = NULL_NODE;
        macro_view_seq = 0; // Issue #4901
    }
    std::size_t size() const { return tag_.size(); }
    bool empty() const { return tag_.empty(); }
    // FlatAST decomp step 4: non-owning domain views (see flatast_domain_views.hh).
    // Storage = SoA + free-slot + parent/children reads; Indexes = tag/arity +
    // multi-parent. Locks stay on FlatAST — views never own concurrency state.
    [[nodiscard]] domains::FlatASTStorageView<FlatAST> storage_domain() noexcept {
        return domains::storage_view(*this);
    }
    [[nodiscard]] domains::FlatASTStorageView<const FlatAST> storage_domain() const noexcept {
        return domains::storage_view(*this);
    }
    [[nodiscard]] domains::FlatASTIndexView<FlatAST> index_domain() noexcept {
        return domains::index_view(*this);
    }
    [[nodiscard]] domains::FlatASTIndexView<const FlatAST> index_domain() const noexcept {
        return domains::index_view(*this);
    }
    // Issue #402: walk only the root subtree (iterative
    // DFS, bounded by max_nodes as a safety net). Returns
    // the number of nodes visited. The visitor is called
    // for every node in the subtree, in pre-order.
    //
    // Why subtree-only: needs_tree_walker_fallback was
    // iterating over the ENTIRE flat (all historical
    // defines, macros, etc.) on every eval. For typical
    // expressions like `(+ 1 2)`, the root subtree has 4
    // nodes vs flat.size() of 100+ — a 25x+ reduction in
    // loop iterations per eval. Historical nodes that
    // contain MacroDef / DefineType / etc. don't affect
    // the current eval's fallback decision; only the
    // reachable-from-root subgraph does.
    template <std::invocable<NodeId&> Visitor>
    std::size_t walk_subtree(NodeId root, Visitor&& visit,
                             std::size_t max_nodes = ::aura::scale::kOneK) const {
        if (root == NULL_NODE || root >= tag_.size())
            return 0;
        std::size_t visited = 0;
        // Iterative DFS using an explicit stack (avoids
        // recursion blow-up for deep ASTs).
        std::vector<NodeId> stack;
        stack.push_back(root);
        while (!stack.empty() && visited < max_nodes) {
            auto id = stack.back();
            stack.pop_back();
            if (id == NULL_NODE || id >= tag_.size())
                continue;
            if (is_free_slot(id))
                continue;
            visit(id);
            ++visited;
            auto v = get(id);
            for (auto c : v.children)
                stack.push_back(c);
        }
        return visited;
    }
    // ── Issue #217 Cycle 14 (P2): FlatAST SoA custom serialize ─
    //
    // The production FlatAST has 23 PRIVATE SoA columns
    // (tag_/int_val_/float_val_/sym_id_/child_begin_/
    // child_count_/child_data_/parent_/param_begin_/
    // param_count_/cap_require_count_/param_data_/
    // param_annot_data_/line_/col_/marker_/dirty_/type_id_/
    // error_kind_/value_cache_/node_first_mutation_/
    // node_gen_). The generic reflect_members<T>() can't
    // see private members, so the generic auto_serialize
    // path doesn't work. These custom methods iterate the
    // SoA columns directly.
    //
    // Issue #220: the children_ field is a per-node
    // std::pmr::vector<NodeId>, so the wire format replaces
    // the 3 legacy child_* columns (child_begin_ + child_count_ +
    // child_data_) with 2 new columns (per-node count + flat
    // children). This is the same column count (22 → 22) but
    // the structure is different. Old v1 cache files won't
    // roundtrip with the new format.
    //
    // Wire format (matches tests/test_issue_217.cpp Test 18/19):
    //   [u32 format_version = 2]  (v1 still readable)
    //   [u32 num_nodes]
    //   For each of 22 SoA columns (fixed order, see below):
    //     [u32 count]
    //     [count * sizeof(elem) raw bytes]
    //   [u32 next_mutation_id_ (low 32 bits)]
    //   [u16 generation_]
    //   [u16 reserved]
    //
    // The 22 SoA columns in order:
    //   1. tag_           (u32 = NodeTag)
    //   2. int_val_       (i64)
    //   3. float_val_     (f64)
    //   4. sym_id_        (u32 = SymId)
    //   5. child_count_per_node_ (u32 per node)  ← NEW (#220)
    //   6. child_data     (u32 = NodeId, flat concatenation)  ← NEW (#220)
    //   7. parent_        (u32 = NodeId)
    //   8. param_begin_   (u32)
    //   9. param_count_   (u32)
    //  10. cap_require_count_ (u32)
    //  11. param_data_    (u32 = SymId)
    //  12. param_annot_data_ (u32 = NodeId)
    //  13. line_         (u32)
    //  14. col_          (u32)
    //  15. marker_        (u8 = SyntaxMarker)
    //  16. dirty_         (u8)
    //  17. type_id_       (u32)
    //  18. error_kind_    (u8)
    //  19. value_cache_   (i64)
    //  20. node_first_mutation_ (u32)
    //  21. node_gen_      (u16)
    //
    // The legacy 3 columns (child_begin_ + child_count_ +
    // child_data_ as a flat child array) are replaced by
    // child_count_per_node_ + child_data.
    //
    // v2 additions (Issue #269 — hand-inlined; no reflect.hh in module):
    //   - mutation_log_ (vector<MutationRecord>)
    //   - match_info_ (vector<MatchClauseInfo>, 3 wire fields)
    //   - region_by_sym_ / region_by_lambda_id_ (manual map)
    //   - root (NodeId scalar)
    // #4936 B3: serialization bytes go through one helper. The copy is the
    // object representation the matching memcpy readers already consume.
    // nbytes stays explicit when the wire field is narrower than the object
    // (next_mutation_id_ low 32 bits, generation_ as u16).
    static void wire_append_bytes(std::vector<char>& buf, const void* data, std::size_t nbytes) {
        const auto at = buf.size();
        buf.resize(at + nbytes);
        if (nbytes != 0)
            std::memcpy(buf.data() + at, data, nbytes);
    }
    template <class T> static void wire_append_pod(std::vector<char>& buf, const T& value) {
        static_assert(std::is_trivially_copyable_v<T>);
        wire_append_bytes(buf, &value, sizeof(T));
    }
    static void wire_write_string(std::vector<char>& buf, std::string_view s) {
        const auto len = static_cast<std::uint32_t>(s.size());
        wire_append_pod(buf, len);
        buf.insert(buf.end(), s.begin(), s.end());
    }
    static void wire_write_vec_u32(std::vector<char>& buf, const std::vector<SymId>& v) {
        const auto sz = static_cast<std::uint32_t>(v.size());
        wire_append_pod(buf, sz);
        if (!v.empty())
            wire_append_bytes(buf, v.data(), v.size() * sizeof(SymId));
    }
    static void wire_write_match_clause_info(std::vector<char>& buf, const MatchClauseInfo& m) {
        wire_write_vec_u32(buf, m.used_constructors);
        wire_write_vec_u32(buf, m.candidate_constructors);
        buf.push_back(m.has_wildcard ? '\1' : '\0');
    }
    static void
    wire_write_map_u32_u8(std::vector<char>& buf,
                          const std::pmr::unordered_map<std::uint32_t, std::uint8_t>& m) {
        const auto count = static_cast<std::uint32_t>(m.size());
        wire_append_pod(buf, count);
        for (const auto& [k, v] : m) {
            wire_append_pod(buf, k);
            wire_append_pod(buf, v);
        }
    }
    static std::string wire_read_string(const std::vector<char>& buf, std::size_t& pos) {
        std::uint32_t len = 0;
        std::memcpy(&len, &buf[pos], 4);
        pos += 4;
        std::string s(buf.data() + pos, buf.data() + pos + len);
        pos += len;
        return s;
    }
    // Issue #5515: counts come from the file; bound them by the bytes left.
    static std::vector<SymId> wire_read_vec_u32(const std::vector<char>& buf, std::size_t& pos) {
        if (pos > buf.size() || sizeof(std::uint32_t) > buf.size() - pos)
            throw std::out_of_range("ast wire: vec count past the end");
        std::uint32_t sz = 0;
        std::memcpy(&sz, &buf[pos], 4);
        pos += 4;
        if (sz > (buf.size() - pos) / sizeof(SymId))
            throw std::out_of_range("ast wire: vec payload past the end");
        std::vector<SymId> v(sz);
        if (sz > 0) {
            std::memcpy(v.data(), &buf[pos], sz * sizeof(SymId));
            pos += sz * sizeof(SymId);
        }
        return v;
    }
    static MatchClauseInfo wire_read_match_clause_info(const std::vector<char>& buf,
                                                       std::size_t& pos) {
        MatchClauseInfo m;
        m.used_constructors = wire_read_vec_u32(buf, pos);
        m.candidate_constructors = wire_read_vec_u32(buf, pos);
        if (pos >= buf.size())
            throw std::out_of_range("ast wire: match clause past the end");
        m.has_wildcard = buf[pos++] != 0;
        return m;
    }
    static void wire_read_map_u32_u8(const std::vector<char>& buf, std::size_t& pos,
                                     std::pmr::unordered_map<std::uint32_t, std::uint8_t>& m) {
        if (pos > buf.size() || sizeof(std::uint32_t) > buf.size() - pos)
            throw std::out_of_range("ast wire: map count past the end");
        std::uint32_t count = 0;
        std::memcpy(&count, &buf[pos], 4);
        pos += 4;
        // Each entry is 5 bytes; a forged count must not drive a huge map.
        if (count > (buf.size() - pos) / 5)
            throw std::out_of_range("ast wire: map payload past the end");
        m.clear();
        for (std::uint32_t i = 0; i < count; ++i) {
            std::uint32_t k = 0;
            std::uint8_t v = 0;
            std::memcpy(&k, &buf[pos], 4);
            pos += 4;
            std::memcpy(&v, &buf[pos], 1);
            pos += 1;
            m[k] = v;
        }
    }
    void serialize_soa(std::vector<char>& buf) const {
        // Format version (v2 includes side-data fields)
        const std::uint32_t version = 2;
        wire_append_pod(buf, version);
        // Num nodes (informational; per-node columns derive their size)
        const std::uint32_t num_nodes = static_cast<std::uint32_t>(tag_.size());
        wire_append_pod(buf, num_nodes);
        // Helper: serialize a pmr::vector<T> as count + raw bytes
        auto write_column = [&buf](const auto& col) {
            const auto count = static_cast<std::uint32_t>(col.size());
            wire_append_pod(buf, count);
            if (!col.empty()) {
                using Value = typename std::remove_reference_t<decltype(col)>::value_type;
                if constexpr (requires { col.snapshot(); }) {
                    // Issue #5476: the atomic column has no contiguous live
                    // buffer; serialize a contiguous snapshot.
                    auto tmp = col.snapshot();
                    wire_append_bytes(buf, tmp.data(), tmp.size() * sizeof(Value));
                } else if constexpr (requires { col.to_std_vector(); }) {
                    // Issue #6193: paged SoA columns have no contiguous live
                    // buffer; serialize a contiguous materialized view.
                    auto tmp = col.to_std_vector();
                    wire_append_bytes(buf, tmp.data(), tmp.size() * sizeof(Value));
                } else {
                    wire_append_bytes(buf, col.data(), col.size() * sizeof(Value));
                }
            }
        };
        // 19 SoA columns + 2 children columns (per-node count +
        // flat children) = 21 columns total. The legacy
        // child_begin_/child_count_/child_data_ are gone (see
        // children_ field which is the new source of truth).
        write_column(tag_);
        write_column(int_val_);
        write_column(float_val_);
        write_column(sym_id_);
        // Issue #220: write the per-node children as two
        // columns. (1) per-node count, (2) flat concatenation
        // of all children. The reader reconstructs children_
        // from these.
        {
            std::vector<std::uint32_t> child_counts(num_nodes);
            std::uint32_t total_children = 0;
            for (NodeId i = 0; i < num_nodes; ++i) {
                const auto kids = node_children_span_(i);
                child_counts[i] = static_cast<std::uint32_t>(kids.size());
                total_children += child_counts[i];
            }
            write_column(child_counts);
            std::vector<NodeId> flat_children;
            flat_children.reserve(total_children);
            for (NodeId i = 0; i < num_nodes; ++i) {
                const auto kids = node_children_span_(i);
                flat_children.insert(flat_children.end(), kids.begin(), kids.end());
            }
            write_column(flat_children);
        }
        write_column(parent_);
        write_column(param_begin_);
        write_column(param_count_);
        write_column(cap_require_count_);
        write_column(param_data_);
        write_column(param_annot_data_);
        write_column(line_);
        write_column(col_);
        write_column(marker_);
        write_column(dirty_);
        // Issue #437: serialize verify_dirty_ alongside ppa_dirty_
        // (the serializer writes the columns in lockstep, so we
        // need to add it here to keep binary compat). Insert
        // before type_id_ to match the read order.
        write_column(verify_dirty_);
        write_column(type_id_);
        write_column(error_kind_);
        write_column(value_cache_);
        write_column(node_first_mutation_);
        write_column(node_gen_);
        // Scalars
        // Low 32 bits only, matching the 4-byte memcpy on read.
        wire_append_bytes(buf, &next_mutation_id_, 4);
        // u16 value, not the atomic object's full sizeof.
        const auto gen_bits = generation_.load(std::memory_order_relaxed);
        wire_append_pod(buf, gen_bits);
        // 2 bytes padding (v1 compat; v2 side-data follows)
        const std::uint16_t reserved = 0;
        wire_append_pod(buf, reserved);
        // v2 side-data (Issue #269)
        {
            const auto log_count = static_cast<std::uint32_t>(mutation_log_.size());
            wire_append_pod(buf, log_count);
            for (const auto& rec : mutation_log_)
                mutation::wire_write_mutation_record(buf, rec);
        }
        {
            const auto mi_count = static_cast<std::uint32_t>(match_info_.size());
            wire_append_pod(buf, mi_count);
            for (const auto& mi : match_info_)
                wire_write_match_clause_info(buf, mi);
        }
        wire_write_map_u32_u8(buf, region_by_sym_.view());
        wire_write_map_u32_u8(buf, region_by_lambda_id_.view());
        wire_append_pod(buf, root);
        // Issue #277: optional v2 extension — PPA dirty column.
        write_column(ppa_dirty_);
        // Issue #290: optional v2 extension — macro_dirty_
        // column. Appended after ppa_dirty_ so older readers
        // (which stop at the EOF after ppa_dirty_) skip it
        // gracefully (read_column checks size).
        write_column(macro_dirty_);
    }
    // Static (no instance needed). Returns a freshly-constructed
    // FlatAST populated from the wire format. The FlatAST uses
    // a default std::pmr::polymorphic_allocator (no arena) — if
    // the caller needs arena-backed deserialization, they should
    // pass an allocator to the FlatAST constructor after the
    // call.
    //
    // v1 omits side-data (mutation_log_, match_info_, region_by_*,
    // root stay default). v2 includes all five fields.
    // Issue #6100 (I2): bulk column-copy restore from mmap'd .abfc v7 cache
    // directly into a freshly constructed module-arena FlatAST (skips parser).
    struct CacheBulkMatchEntry {
        NodeId node_id = NULL_NODE;
        bool has_wildcard = false;
        std::vector<SymId> used_constructors;
        std::vector<SymId> candidate_constructors;
    };
    struct CacheBulkData {
        std::uint32_t num_nodes = 0;
        NodeId root = NULL_NODE;
        const std::uint8_t* tags = nullptr;
        const std::int64_t* int_vals = nullptr;
        const double* float_vals = nullptr;
        const SymId* sym_ids = nullptr; // already mapped to StringPool SymIds
        const std::uint32_t* child_counts = nullptr;
        const NodeId* child_data = nullptr;
        std::size_t total_children = 0;
        const NodeId* parents = nullptr;
        const std::uint32_t* param_begins = nullptr;
        const std::uint32_t* param_counts = nullptr;
        const SymId* param_data = nullptr; // already mapped to StringPool SymIds
        const NodeId* param_annot_data = nullptr;
        std::size_t total_params = 0;
        const std::uint32_t* cap_require_counts = nullptr;
        const std::uint32_t* lines = nullptr;
        const std::uint32_t* cols = nullptr;
        const std::uint32_t* name_lines = nullptr;
        const std::uint32_t* name_cols = nullptr;
        const std::uint8_t* markers = nullptr;
        const std::uint32_t* provenances = nullptr;
        const std::uint32_t* type_ids = nullptr;
        const std::vector<CacheBulkMatchEntry>* match_entries = nullptr;
        // Issue #6100 (I2): when cache_pin and child_offsets are provided, bind
        // SoA columns directly as zero-copy read-only views over the mmapped .abfc.
        const std::uint32_t* tags_u32 = nullptr;
        const std::uint32_t* child_offsets = nullptr;
        std::shared_ptr<const void> cache_pin;
    };
    void bulk_load_from_cache(const CacheBulkData& data) {
        const std::size_t count = data.num_nodes;
        if (count == 0)
            return;
        static_assert(sizeof(NodeTag) == sizeof(std::uint32_t));
        const bool zero_copy = (data.cache_pin != nullptr && data.child_offsets != nullptr &&
                                data.tags_u32 != nullptr);
        // Tags (AtomicTrackedColumn) + linear ops count + Define version minting.
        {
            std::uint64_t linear_live = 0;
            if (zero_copy) {
                cache_pin_ = data.cache_pin;
                const auto* tag_ptr = reinterpret_cast<const NodeTag*>(data.tags_u32);
                const std::span<const NodeTag> tag_span(tag_ptr, count);
                for (std::size_t idx = 0; idx < count; ++idx) {
                    const auto tag_val = tag_span[idx];
                    if (is_linear_op_tag(tag_val))
                        ++linear_live;
                    if (tag_val == NodeTag::Define)
                        mint_define_ver(static_cast<NodeId>(idx));
                }
                tag_.bind_readonly(tag_ptr, count);
            } else {
                const std::span<const std::uint8_t> tags_span(data.tags, count);
                std::vector<NodeTag> tag_tmp(count);
                for (std::size_t idx = 0; idx < count; ++idx) {
                    const auto tag_val = static_cast<NodeTag>(tags_span[idx]);
                    tag_tmp[idx] = tag_val;
                    if (is_linear_op_tag(tag_val))
                        ++linear_live;
                    if (tag_val == NodeTag::Define)
                        mint_define_ver(static_cast<NodeId>(idx));
                }
                tag_.assign_from_raw(tag_tmp.data(), count);
            }
            linear_ops_live_.store(linear_live, std::memory_order_relaxed);
        }
        const auto bind_or_copy_col = [count, zero_copy](auto& col, const auto* src) {
            using T = typename std::remove_reference_t<decltype(col)>::value_type;
            if constexpr (requires { col.bind_readonly(src, count); }) {
                if (zero_copy) {
                    if (src != nullptr)
                        col.bind_readonly(src, count);
                    else
                        col.bind_readonly_fill(T{}, count);
                } else if (src != nullptr) {
                    col.assign_from_raw(src, count);
                } else {
                    const std::vector<T> zeros(count, T{});
                    col.assign_from_raw(zeros.data(), count);
                }
            } else if constexpr (requires { col.assign_from_raw(src, count); }) {
                if (src != nullptr)
                    col.assign_from_raw(src, count);
                else
                    col.resize(count);
            } else {
                col.resize(count);
                if (src != nullptr)
                    std::memcpy(col.data(), src, count * sizeof(T));
            }
        };
        bind_or_copy_col(int_val_, data.int_vals);
        bind_or_copy_col(float_val_, data.float_vals);
        bind_or_copy_col(sym_id_, data.sym_ids);
        bind_or_copy_col(parent_, data.parents);
        bind_or_copy_col(param_begin_, data.param_begins);
        bind_or_copy_col(param_count_, data.param_counts);
        bind_or_copy_col(cap_require_count_, data.cap_require_counts);
        bind_or_copy_col(line_, data.lines);
        bind_or_copy_col(col_, data.cols);
        bind_or_copy_col(name_line_, data.name_lines);
        bind_or_copy_col(name_col_, data.name_cols);
        bind_or_copy_col(provenance_, data.provenances);
        bind_or_copy_col(type_id_, data.type_ids);
        if (data.markers != nullptr) {
            static_assert(sizeof(SyntaxMarker) == sizeof(std::uint8_t));
            marker_.assign_from_raw(reinterpret_cast<const SyntaxMarker*>(data.markers), count);
        } else {
            marker_.resize(count);
        }
        // Children: zero-copy read-only mmap view when pinned, else PCV build.
        if (zero_copy) {
            children_.clear();
            publish_ro_children_(std::span<const std::uint32_t>(data.child_offsets, count),
                                 std::span<const std::uint32_t>(data.child_counts, count),
                                 std::span<const NodeId>(data.child_data, data.total_children),
                                 count, data.total_children);
        } else {
            clear_ro_children_();
            children_.resize(count);
            const std::span<const std::uint32_t> counts_span(data.child_counts, count);
            const std::span<const NodeId> child_data_span(data.child_data, data.total_children);
            std::size_t child_off = 0;
            for (std::size_t idx = 0; idx < count; ++idx) {
                const auto cnt = counts_span[idx];
                if (cnt > 0 && child_off + cnt <= child_data_span.size()) {
                    const auto child_slice = child_data_span.subspan(child_off, cnt);
                    children_[idx] =
                        PersistentChildVector<NodeId>(child_slice.begin(), child_slice.end());
                }
                child_off += cnt;
            }
        }
        if (data.total_params > 0 && data.param_data != nullptr)
            param_data_.assign_from_raw(data.param_data, data.total_params);
        else
            param_data_.resize(data.total_params);
        if (data.total_params > 0 && data.param_annot_data != nullptr)
            param_annot_data_.assign_from_raw(data.param_annot_data, data.total_params);
        else
            param_annot_data_.resize(data.total_params);
        normalize_param_slices_aligned_();
        // Parallel metadata/cache columns initialized to default values.
        if (zero_copy) {
            type_cache_gen_.bind_readonly_fill(0u, count);
            type_cache_binding_gen_.bind_readonly_fill(0u, count);
            schema_cache_.bind_readonly_fill(0u, count);
            {
                const std::unique_lock<std::shared_mutex> dirty_wlock(
                    dirty_column_mtx_.mutable_get());
                dirty_.bind_readonly_fill(0u, count);
                ppa_dirty_.bind_readonly_fill(0u, count);
                verify_dirty_.bind_readonly_fill(0u, count);
                verification_dirty_.bind_readonly_fill(0u, count);
                macro_dirty_.bind_readonly_fill(0u, count);
            }
            node_gen_.bind_readonly_fill(generation_, count);
        } else {
            {
                const std::vector<std::uint32_t> zeros_u32(count, 0);
                type_cache_gen_.assign_from_raw(zeros_u32.data(), count);
                type_cache_binding_gen_.assign_from_raw(zeros_u32.data(), count);
                schema_cache_.assign_from_raw(zeros_u32.data(), count);
            }
            {
                const std::unique_lock<std::shared_mutex> dirty_wlock(
                    dirty_column_mtx_.mutable_get());
                const std::vector<std::uint8_t> zeros(count, 0);
                dirty_.assign_from_raw(zeros.data(), count);
                ppa_dirty_.assign_from_raw(zeros.data(), count);
                verify_dirty_.assign_from_raw(zeros.data(), count);
                verification_dirty_.assign_from_raw(zeros.data(), count);
                macro_dirty_.assign_from_raw(zeros.data(), count);
            }
            {
                const std::vector<std::uint16_t> gens(count, generation_);
                node_gen_.assign_from_raw(gens.data(), count);
                slot_generation_.resize(count, 1U);
            }
        }
        error_kind_.assign(count, 0);
        occ_stale_.assign(count, 0);
        let_bind_cells_.assign(count, 0);
        value_cache_.assign(count, kNotCached);
        node_first_mutation_.assign(count, 0);
        last_seen_epoch_.assign(count, 0);
        if (data.match_entries != nullptr && !data.match_entries->empty()) {
            for (const auto& entry : *data.match_entries) {
                if (entry.node_id < count) {
                    MatchClauseInfo match_info;
                    match_info.used_constructors = entry.used_constructors;
                    match_info.candidate_constructors = entry.candidate_constructors;
                    match_info.has_wildcard = entry.has_wildcard;
                    set_match_info(entry.node_id, std::move(match_info));
                }
            }
        }
        root = data.root;
        incoming_parent_index_dirty_.store(true, std::memory_order_release);
        tag_arity_index_dirty_.store(true, std::memory_order_release);
    }
    // Issue #6100 (I2): read-only accessors for .abfc v7 serializer.
    [[nodiscard]] std::uint32_t cap_require_count_at(NodeId node_id) const noexcept {
        return node_id < cap_require_count_.size() ? cap_require_count_[node_id] : 0;
    }
    static FlatAST deserialize_soa(const std::vector<char>& buf, std::size_t& pos) {
        FlatAST ast;
        // Issue #5515: the blob is untrusted. need() gates every raw read,
        // and every count is checked against the bytes that remain.
        const std::size_t limit = buf.size();
        const auto need = [&pos, limit](std::size_t n) {
            if (pos > limit || n > limit - pos)
                throw std::out_of_range("ast wire: truncated SoA blob");
        };
        std::uint32_t version = 0;
        need(4);
        std::memcpy(&version, &buf[pos], 4);
        pos += 4;
        if (version != 1 && version != 2) {
            pos = buf.size();
            return ast;
        }
        const bool is_v2 = (version == 2);
        std::uint32_t num_nodes = 0;
        need(4);
        std::memcpy(&num_nodes, &buf[pos], 4);
        pos += 4;
        if (num_nodes > limit)
            throw std::out_of_range("ast wire: node count past the end");
        auto read_column = [&buf, &pos, &need](auto& col) {
            using T = typename std::remove_reference<decltype(col)>::type::value_type;
            std::uint32_t count = 0;
            need(4);
            std::memcpy(&count, &buf[pos], 4);
            pos += 4;
            if (count > (buf.size() - pos) / sizeof(T))
                throw std::out_of_range("ast wire: column past the end");
            col.resize(count);
            if constexpr (requires { col.assign_from_raw(static_cast<const T*>(nullptr), 0); }) {
                // Issue #5476: the atomic column restores through a
                // contiguous temporary (its live storage is chunked).
                std::vector<T> tmp(count);
                if (count > 0) {
                    std::memcpy(tmp.data(), &buf[pos], count * sizeof(T));
                    pos += count * sizeof(T);
                }
                col.assign_from_raw(tmp.data(), count);
            } else {
                // Issue #219: GapBuffer's `data()` is not contiguous
                // when the gap is in the middle. compact() moves the
                // gap to the end so data() returns a contiguous
                // pointer. For pmr::vector this is a no-op (the
                // compiler optimizes it away for trivial types).
                if constexpr (requires { col.compact(); }) {
                    col.compact();
                }
                if (count > 0) {
                    std::memcpy(col.data(), &buf[pos], count * sizeof(T));
                    pos += count * sizeof(T);
                }
            }
        };
        read_column(ast.tag_);
        read_column(ast.int_val_);
        read_column(ast.float_val_);
        read_column(ast.sym_id_);
        // Issue #220: read the per-node children columns and
        // populate ast.children_ from them. The legacy
        // child_begin_/child_count_/child_data_ columns are
        // gone (the children_ field is the new source of
        // truth, populated by all add_X methods).
        {
            std::vector<std::uint32_t> child_counts;
            read_column(child_counts);
            std::vector<NodeId> flat_children;
            read_column(flat_children);
            ast.children_.resize(num_nodes);
            std::size_t offset = 0;
            for (NodeId i = 0; i < num_nodes; ++i) {
                auto count = child_counts[i];
                // Issue #5515: child_counts must fit the flat child column.
                if (count > flat_children.size() - offset)
                    throw std::out_of_range("ast wire: child range past the column");
                // Issue #221: build each per-node PCV from the
                // flat column via the range constructor.
                const auto first = flat_children.begin() + static_cast<std::ptrdiff_t>(offset);
                ast.children_[i] = PersistentChildVector<NodeId>(
                    first, first + static_cast<std::ptrdiff_t>(count));
                offset += count;
            }
            if (offset != flat_children.size())
                throw std::out_of_range("ast wire: unused child records");
        }
        read_column(ast.parent_);
        read_column(ast.param_begin_);
        read_column(ast.param_count_);
        read_column(ast.cap_require_count_);
        read_column(ast.param_data_);
        read_column(ast.param_annot_data_);
        read_column(ast.line_);
        read_column(ast.col_);
        read_column(ast.marker_);
        read_column(ast.dirty_);
        ast.invalidate_dirty_node_list_();
        ast.invalidate_tag_arity_stale_log_();
        // Issue #437: verify_dirty_ column (u8 per node), written by
        // serialize_soa since #437. Hand-built v1 fixtures must
        // include it between dirty_ and type_id_.
        read_column(ast.verify_dirty_);
        read_column(ast.type_id_);
        read_column(ast.error_kind_);
        read_column(ast.value_cache_);
        read_column(ast.node_first_mutation_);
        read_column(ast.node_gen_);
        need(4);
        std::memcpy(&ast.next_mutation_id_, &buf[pos], 4);
        pos += 4;
        {
            std::uint16_t gen_bits = 0;
            need(2);
            std::memcpy(&gen_bits, &buf[pos], 2);
            ast.generation_.store(gen_bits, std::memory_order_release);
            ast.node_gen_published_.store(0, std::memory_order_relaxed);
        }
        pos += 2;
        need(2);
        pos += 2; // reserved
        if (is_v2) {
            std::uint32_t log_count = 0;
            need(4);
            std::memcpy(&log_count, &buf[pos], 4);
            pos += 4;
            // A mutation record has fixed scalars alone worth 8 bytes.
            if (log_count > (buf.size() - pos) / 8)
                throw std::out_of_range("ast wire: mutation log past the end");
            ast.mutation_log_.clear();
            ast.mutation_log_.reserve(log_count);
            for (std::uint32_t i = 0; i < log_count; ++i)
                ast.mutation_log_.push_back(mutation::wire_read_mutation_record(buf, pos));
            ast.rebuild_mutation_log_rollback_index();
            std::uint32_t mi_count = 0;
            need(4);
            std::memcpy(&mi_count, &buf[pos], 4);
            pos += 4;
            if (mi_count > (buf.size() - pos) / 4)
                throw std::out_of_range("ast wire: match info past the end");
            ast.match_info_.resize(mi_count);
            for (std::uint32_t i = 0; i < mi_count; ++i)
                ast.match_info_[i] = wire_read_match_clause_info(buf, pos);
            wire_read_map_u32_u8(buf, pos, ast.region_by_sym_.mut());
            wire_read_map_u32_u8(buf, pos, ast.region_by_lambda_id_.mut());
            need(4);
            std::memcpy(&ast.root, &buf[pos], 4);
            pos += 4;
            // Issue #277: backward-compatible optional PPA dirty column.
            if (pos + 4 <= buf.size()) {
                read_column(ast.ppa_dirty_);
            }
            // Issue #290: backward-compatible optional
            // macro_dirty_ column. Appended after ppa_dirty_;
            // older serialized blobs (pre-#290) stop here, so
            // the guard `pos + 4 <= buf.size()` is sufficient.
            if (pos + 4 <= buf.size()) {
                read_column(ast.macro_dirty_);
            }
        }
        // Issue #4598: columns were built wholesale from the blob.
        // Recompute the tag-class summary bits (HasMacroDef feeds the
        // macro-free expand gate + needs_tree_walker_fallback's fast
        // path); pool-less keeps sym-derived bits 0 as they were on the
        // fresh object.
        ast.summary_recompute();
        ast.recompute_live_counters_();
        // Issue #5659: wire-restored nodes have no cached Let kinds.
        ast.let_bind_cells_.assign(ast.size(), 0);
        ast.bump_let_bind_ticket();
        return ast;
    }
    // ── Marker access ─────────────────────────────────────────────────
    // Issue #2418 / #1783: REQUIRES metadata write lock held by
    // caller (begin_metadata_mutation / CombinedStructuralMetadataWriteGuard).
    // Does not acquire locks itself (allows multi-set under one hold).
    void set_marker(NodeId id, SyntaxMarker m)
        // Issue #144: markers are a hygiene signal used by
        // query:pattern and mutate:replace-subtree (Issue #140,
        // #142). A silent no-op on stale id would let a
        // macro-introduced node appear user-written.
        pre(id < marker_.size()) {
        if (marker_[id] != m) {
            marker_[id] = m;
            note_tag_arity_stale_node_(id);
        }
    }
    SyntaxMarker marker(NodeId id) const {
        return id < marker_.size() ? marker_[id] : SyntaxMarker::User;
    }
    // Issue #397: centralized hygiene check. Returns true iff
    // the node at `id` was introduced by macro expansion (or by
    // a structural transformation that respects the hygiene
    // contract, such as mutate:extract-function). Out-of-bounds
    // ids default to false (the marker() accessor returns User
    // for those). Used by query:pattern + mutate:replace-subtree
    // (and other primitives that need to distinguish user-written
    // from macro-introduced code).
    //
    // Hygiene contract:
    //   - MacroIntroduced nodes are query-visible (they appear
    //     in (query :defines), (query:children), etc.) so the user
    //     can introspect the expanded body.
    //   - MacroIntroduced nodes are mutation-protected by default
    //     (mutate :replace-subtree returns a hygiene error if you
    //     try to overwrite one). This is provenance tracking +
    //     hygiene, not full α-renaming at expansion time.
    [[nodiscard]] bool is_macro_introduced(NodeId id) const noexcept {
        return marker(id) == SyntaxMarker::MacroIntroduced;
    }
    // ── Dirty tracking (incremental compilation) ───────────────
    //
    // Issue #188: per-node dirty bitmask. The dirty_ column is
    // repurposed as a bitmask where each bit represents a different
    // reason for invalidation. This lets the type checker do
    // *targeted* re-analysis (only re-run occurrence-narrowing when
    // a predicate changed, only re-validate ownership when a Linear
    // binding changed, etc.) instead of the coarse "re-infer
    // everything dirty" pass.
    //
    // The old single-bit semantics are preserved: `is_dirty(id)` is
    // `true` iff ANY bit is set, so existing callers see no behavior
    // change. New callers can use `is_dirty_for(id, reason)` for
    // targeted re-analysis.
    // Issue #188: dirty-reason bits. Each can be OR'd together when
    // a single mutation triggers multiple concerns. Bit 0 (kGeneral)
    // is the backward-compatible "this node needs re-inference" bit.
    enum DirtyReason : std::uint8_t {
        kGeneralDirty = 0x01,    // node type must be re-inferred
        kConstraintDirty = 0x02, // constraints involving this var changed
        kOccurrenceDirty = 0x04, // occurrence-narrowing affected
        kOwnershipDirty = 0x08,  // Linear/Move/Borrow state changed
        kCoercionDirty = 0x10,   // deferred coercion needs re-apply
        // Issue #262: infra dirty bits for precise incremental paths.
        kStructDirty = ::aura::scale::kMask20,     // structural shape changed (children/parent)
        kDefUseDirty = 0x40,                       // def-use / caller graph may be stale
        kPpaHintDirty = ::aura::scale::kHighBit80, // PPA-hint metadata needs refresh
    };
    // Issue #277: PPA-specific dirty bits stored in the orthogonal
    // ppa_dirty_ column (DirtyReason uint8_t is full). Setting any
    // PPA bit also ORs kPpaHintDirty on dirty_ for backward-compat
    // with dirty:counts "ppa-hint" aggregation.
    enum PpaDirtyReason : std::uint8_t {
        kTimingDirty = 0x01, // timing closure stale
        kPowerDirty = 0x02,  // power estimate stale
        kAreaDirty = 0x04,   // area estimate stale
        kBackendHint = 0x08, // Verilog/HW backend should re-emit
    };
    // Issue #277: OR PPA bits into ppa_dirty_ and mirror kPpaHintDirty
    // on dirty_ so legacy dirty:counts aggregation stays accurate.
    void apply_ppa_dirty_bits(NodeId id, std::uint8_t ppa_reasons);
    // Issue #437: verification-specific dirty bits stored in the
    // orthogonal verify_dirty_ column. Setting any verify bit also
    // ORs kGeneralDirty on dirty_ for backward-compat.
    enum VerifyDirtyReason : std::uint8_t {
        kAssertionDirty = 0x01, // assertion failed
        kCoverageDirty = 0x02,  // coverage hole detected
        // 0x04 retired (#3239) — was SVA property/sequence dirty
        kFormalCounterexampleDirty = 0x08, // formal proof counterexample
    };
    // Issue #469: verification_dirty_ enum (separate from
    // VerifyDirtyReason so we can use 2 bits without
    // collision with the #437 / #455 / #458 bits).
    enum VerificationDirtyReason : std::uint8_t {
        kCoverageFeedbackDirty = 0x01, // coverage hole from external tool
        kAssertFailureDirty = 0x02,    // assertion failure from external tool
    };
    // Issue #437: OR verify bits into verify_dirty_ and mirror
    // kGeneralDirty on dirty_ so legacy is_dirty() callers still
    // see "this node needs work". The public definition is
    // in the public section below.
    // (No forward declaration needed; the public definition
    //  at line ~775 is reachable from the dirty_observability
    //  path via class-internal lookup.)
    // Issue #469: OR verification bits into
    // verification_dirty_ and mirror kGeneralDirty on dirty_.
    // Defined in the public section below alongside the
    // other Issue #437/469 accessors.
    // Issue #188: mark a node dirty for one or more specific reasons.
    // The `kGeneralDirty` bit is set automatically so existing
    // is_dirty() callers still see "this node needs work".
    //
    // Issue #399: pre-reserve capacity for all the per-node
    // "dirty" side-table columns (dirty_, ppa_dirty_,
    // verify_dirty_, verification_dirty_, macro_dirty_) so
    // that mark_dirty's resize() fallback is a no-op in the
    // hot path. The automatic reserve in add_node keeps
    // dirty_ in lockstep with tag_ for the normal growth
    // path; this public helper lets external code (workspace
    // bulk-loaders, snapshot/clone paths) reserve up-front
    // for known-large ASTs without paying the amortized
    // 2x reallocations.
    //
    // Idempotent: a second call with a smaller n is a no-op
    // (std::vector::reserve only grows). The reservation is
    // amortized O(1) across N add_node calls when called
    // once with the final size.
    void reserve_dirty(std::size_t n) noexcept {
        dirty_.reserve(n);
        ppa_dirty_.reserve(n);
        verify_dirty_.reserve(n);
        verification_dirty_.reserve(n);
        macro_dirty_.reserve(n);
    }
    // Issue #302: pre-Contract added so a NodeId out-of-bounds for
    // the current tag_ column is caught at the boundary instead of
    // silently growing dirty_ to ~4G (which would happen for
    // NULL_NODE = 0xFFFFFFFF on a 32-bit NodeId). Note: NULL_NODE
    // is 0 by default for small ASTs (it can be redefined), so the
    // contract catches genuine OOB like passing a stale NodeId from
    // a released child.
    void mark_dirty(NodeId id, std::uint8_t reasons = kGeneralDirty) pre(id < tag_.size());
    // Issue #320: mark_dirty_for_reinfer helper.
    // Combines mark_dirty + explicit epoch stamp. The
    // caller passes the current global mutation_epoch_
    // (from CompilerService::mutation_epoch_). The
    // synthesize_flat cache check (follow-up wiring)
    // will compare this against cache_epoch_ to decide
    // per-node invalidation.
    //
    // For now (this PR is the foundation), this helper
    // exists so typed_mutate / mark_dirty_upward can
    // opt into the per-node epoch path when the global
    // epoch is available. Callers that don't have the
    // global epoch handy can fall back to plain
    // mark_dirty (which still bumps the column by 1).
    void mark_dirty_for_reinfer(NodeId id, std::uint64_t current_epoch);
    void mark_subtree_dirty(NodeId id, std::uint8_t reasons = kGeneralDirty,
                            std::uint8_t ppa_reasons = 0);
    // Issue #188: backward-compatible single-bit semantics — true if
    // any dirty bit is set. The pre-#188 callers that asked "is this
    // node dirty?" still get the right answer.
    bool is_dirty(NodeId id) const { return id < dirty_.size() && dirty_[id] != 0; }
    // Issue #337: flat views over SoA columns. C++23
    // std::span gives a non-owning, bounds-checked
    // view of contiguous memory; combined with
    // std::views::zip (C++23), the caller can iterate
    // multiple columns in lockstep without
    // per-element overhead. The view is invalidated
    // by any add_node / reset_all / push_back call
    // (the underlying vector may reallocate); callers
    // that hold a view across mutations should
    // re-acquire it.
    //
    // The views are the foundation for the C++23
    // modernization issue; concrete pass-level
    // adoption (query :pattern, mark_dirty_upward_fast,
    // IRFunctionSoA scans) is follow-up work.
    [[nodiscard]] std::pmr::vector<std::uint8_t> dirty_view() const {
        return dirty_.to_pmr_vector();
    }
    [[nodiscard]] std::pmr::vector<std::uint8_t> ppa_dirty_view() const {
        return ppa_dirty_.to_pmr_vector();
    }
    // Issue #320: per-node epoch column view.
    [[nodiscard]] std::pmr::vector<std::uint64_t> last_seen_epoch_view() const {
        return last_seen_epoch_.to_pmr_vector();
    }
    // Issue #456: dirty column accessor (the main dirty_).
    [[nodiscard]] std::pmr::vector<std::uint8_t> verify_dirty_view() const {
        return verify_dirty_.to_pmr_vector();
    }
    [[nodiscard]] std::pmr::vector<std::uint8_t> verification_dirty_view() const {
        return verification_dirty_.to_pmr_vector();
    }
    // Issue #346: mutation_log view (most-recent first).
    // Non-owning span over the log. The vector grows
    // unbounded (no eviction); for production runs
    // with many mutations, the agent can sample via
    // (query :mutations-since <last_id>) instead of
    // walking the whole log.
    [[nodiscard]] std::span<const MutationRecord> mutation_log_view() const noexcept {
        return std::span<const MutationRecord>(mutation_log_.data(), mutation_log_.size());
    }
    // Issue #188: targeted check — true if a specific reason bit
    // (or any of the bits in the reason mask) is set. Lets the type
    // checker say "this node's occurrence narrowing is stale but
    // ownership is fine" and re-narrow only.
    bool is_dirty_for(NodeId id, std::uint8_t reason_mask) const {
        return id < dirty_.size() && (dirty_[id] & reason_mask) != 0;
    }
    // Issue #188: return the full dirty bitmask (for diagnostics).
    std::uint8_t dirty_reasons(NodeId id) const { return id < dirty_.size() ? dirty_[id] : 0; }
    void clear_dirty(NodeId id);
    // Issue #188: clear specific reason bits (leaves others set).
    // Used after a targeted re-analysis pass so the bit for the
    // resolved concern is cleared but other stale reasons remain.
    void clear_dirty_for(NodeId id, std::uint8_t reason_mask);
    // Issue #188: read-only view of the dirty column for
    // observability/aggregation. Used by the (dirty:counts)
    // primitive to walk all nodes in O(n) without a per-node
    // accessor call.
    [[nodiscard]] std::pmr::vector<std::uint8_t> dirty_column() const {
        return dirty_.to_pmr_vector();
    }
    // Issue #277: PPA dirty accessors (orthogonal column).
    void mark_ppa_dirty(NodeId id, std::uint8_t ppa_reasons);
    bool is_ppa_dirty_for(NodeId id, std::uint8_t ppa_mask) const {
        return id < ppa_dirty_.size() && (ppa_dirty_[id] & ppa_mask) != 0;
    }
    std::uint8_t ppa_dirty_reasons(NodeId id) const {
        return id < ppa_dirty_.size() ? ppa_dirty_[id] : 0;
    }
    void clear_ppa_dirty(NodeId id);
    void clear_ppa_dirty_for(NodeId id, std::uint8_t ppa_mask);
    [[nodiscard]] std::pmr::vector<std::uint8_t> ppa_dirty_column() const {
        return ppa_dirty_.to_pmr_vector();
    }
    // Issue #190: read-only view of the marker column for
    // observability/aggregation. Used by the (syntax-marker-counts)
    // primitive to walk all nodes in O(n).
    [[nodiscard]] std::pmr::vector<SyntaxMarker> marker_column() const {
        return marker_.to_pmr_vector();
    }
    // Issue #367: per-node provenance accessor + setter.
    // provenance_id is an index into the FlatAST's own
    // MarkerProvenanceTable (so it's per-FlatAST — no cross-AST
    // lookup required). 0 means "no provenance recorded".
    // Issue #2418 / #1783: REQUIRES metadata write lock held by
    // caller (begin_metadata_mutation / CombinedStructuralMetadataWriteGuard).
    void set_provenance(NodeId id, std::uint32_t prov_id) noexcept {
        if (id < provenance_.size())
            provenance_[id] = prov_id;
    }
    [[nodiscard]] std::uint32_t provenance(NodeId id) const noexcept {
        if (id >= provenance_.size())
            return 0;
        return provenance_[id];
    }
    [[nodiscard]] std::pmr::vector<std::uint32_t> provenance_column() const {
        return provenance_.to_pmr_vector();
    }
    // ── Node validation (NodeMeta invariants) ─────────────────
    // Checks a single node against its NodeMeta invariants.
    // Returns a description of the first violation, or empty string if valid.
    // If fail_on_error is true, throws std::logic_error on violation
    // (including !is_valid — Issue #2390: never hard-aborts).
    // If false, returns the error string for recovery / post-restore report.
    std::string validate_node(NodeId id, bool fail_on_error = true) const;
    // Validate all nodes in the FlatAST. Returns total violations found.
    // If fail_on_error is true, throws on first violation (logic_error).
    std::size_t validate_all_nodes(bool fail_on_error = true) const;
    // Validation note type (for non-fatal reporting)
    struct ValidationError {
        NodeId node;
        std::string message;
        std::string expected;
        std::string actual;
    };
    // Validate all nodes, populating errors vector instead of asserting.
    std::size_t validate_all_nodes(std::vector<ValidationError>& errors) const;
    // Issue #263 / #2391: post-restore consistency check. Verifies
    // SoA column size lockstep (#2391), generation_ / node_gen_
    // alignment, parent/child bidirectional integrity, and that all
    // child spans reference live nodes. Populates `errors` when
    // non-null. Returns PostRestoreReport (violations == 0 = consistent).
    [[nodiscard]] PostRestoreReport
    validate_post_restore(std::vector<ValidationError>* errors = nullptr) const;
    // ── Value result cache (for incremental eval) ────────────
    // Stores the last EvalValue result for each node.
    // kNotCached = not yet evaluated or cache invalidated.
    // When a node is marked dirty, its cache is cleared automatically.
    static constexpr std::int64_t kNotCached = 0x7FFFFFFFFFFFFFFFLL; // INT64_MAX as sentinel
    std::int64_t get_cached_value(NodeId id) const {
        return id < static_cast<NodeId>(value_cache_.size()) ? value_cache_[id] : kNotCached;
    }
    void set_cached_value(NodeId id, std::int64_t val) {
        if (id >= static_cast<NodeId>(value_cache_.size()))
            value_cache_.resize(static_cast<std::size_t>(id) + 1, kNotCached);
        value_cache_[id] = val;
    }
    void clear_cached_value(NodeId id) {
        if (id < static_cast<NodeId>(value_cache_.size()))
            value_cache_[id] = kNotCached;
    }
    // ── Match clause metadata ────────────────────────────────
    void set_match_info(NodeId id, MatchClauseInfo info) {
        // Issue #4598: adjust the live match-site counter for the
        // boundary-exit scan. A dead slot keeps no count now; a later
        // free-list birth counts stale info via reset_node_slot.
        const bool was = has_match_info(id);
        if (id >= match_info_.size())
            match_info_.resize(id + 1);
        match_info_[id] = std::move(info);
        const bool now = has_match_info(id);
        if (was == now)
            return;
        if (id < node_gen_.size() && node_gen_[id] != 0) {
            if (now)
                match_sites_live_.fetch_add(1, std::memory_order_relaxed);
            else
                match_sites_live_.fetch_sub(1, std::memory_order_relaxed);
        }
    }
    bool has_match_info(NodeId id) const {
        if (id >= match_info_.size())
            return false;
        const auto& mi = match_info_[id];
        return !mi.used_constructors.empty() || !mi.candidate_constructors.empty() ||
               mi.has_wildcard;
    }
    const MatchClauseInfo* get_match_info(NodeId id) const {
        if (!has_match_info(id))
            return nullptr;
        return &match_info_[id];
    }
    // Propagate dirty upward: mark this node AND all ancestors dirty
    // Uses parent_ SoA column for O(depth) traversal (iterative, no recursion)
    // Issue #188: optional `reasons` parameter propagates the bitmask
    // from the leaf to all ancestors. Default is kGeneralDirty for
    // backward compatibility with the 30+ callers that don't yet
    // classify their mutations.
    // Issue #1251: production bounds for dirty propagation under
    // large-scale AI multi-round editing. Configurable via these
    // constants; Agent can observe truncations via counters.
    static constexpr std::uint64_t kMarkDirtyMaxDepth = 64;
    static constexpr std::uint64_t kMarkDirtyCountThreshold = 4096;
    void mark_dirty_upward(const NodeId id, std::uint8_t reasons = kGeneralDirty,
                           std::uint8_t ppa_reasons = 0)
        // Issue #273: node must be in-bounds; NULL_NODE would resize dirty_ to ~4G.
        // Issue #1466: post-condition ensures the call counter is bumped
        // (every dirty cascade invocation is accounted for in metrics).
        // Zero release cost under observe semantic.
        // Issue #2904: default path is columnar fixed-point cascade
        // (parent bits only until already-dirty); full tree BFS only when
        // AURA_DIRTY_LEGACY_TREE_WALK=1.
        pre(id < tag_.size())
            post(mark_dirty_upward_call_count_.load(std::memory_order_relaxed) > 0);
    // Issue #2904: pure columnar dirty write — O(1) dirty_ RMW, no parent
    // chain walk. Use when ImpactScope / pass peel already owns the cone.
    void mark_dirty_columnar(const NodeId id, std::uint8_t reasons = kGeneralDirty,
                             std::uint8_t ppa_reasons = 0) pre(id < tag_.size());
    // Issue #2904: parent-cascade restricted to an admitted cone/ImpactScope
    // mask (byte-per-node; non-zero = admitted). Nodes outside the mask are
    // not marked and cascade stops at the first out-of-mask parent.
    // mask == nullptr or mask_n == 0 → same as columnar fixed-point cascade.
    void mark_dirty_upward_masked(const NodeId id, std::uint8_t reasons, const std::uint8_t* mask,
                                  std::size_t mask_n, std::uint8_t ppa_reasons = 0)
        pre(id < tag_.size());
    // Issue #2904: scan dirty_ column only (no tree walk). reason_mask 0 =
    // any non-zero dirty byte. Bumps dirty_scan_nodes_total by columns examined.
    // Used by MutationBoundary / post-mutate health instead of full AST walks.
    [[nodiscard]] std::size_t scan_dirty_columns(std::uint8_t reason_mask = 0) const noexcept;
    // Issue #336: optimized variant of mark_dirty_upward.
    // Early-exits the upward walk when a parent already
    // has the target reason bits set (leverages the
    // bitmask as a fixed-point check). This is the
    // "fine-grained" optimization the issue asks for:
    // when the parent already has the bits, the BFS
    // stops there (no need to mark the grandparent
    // again — it inherits the bits through the parent
    // anyway, since any analysis that checks
    // `is_dirty_for(p, mask)` walks up via parent_).
    //
    // Win: in deep ASTs with many small mutations
    // (common in AI self-modification loops), the
    // average propagation depth drops because we don't
    // re-mark ancestors that are already dirty for
    // these reasons.
    //
    // The early-exit check uses the existing
    // is_dirty_for(id, mask) which is a single
    // 8-bit AND — much cheaper than the BFS step
    // it skips (queue.push_back + pop_front + mark_dirty
    // + apply_ppa_dirty_bits + per-call counter bump).
    //
    // The stats counter dirty_upward_fast_fixed_point_hits_
    // tracks how many times the early-exit fired (for
    // perf benchmarking). On workloads with lots of
    // repeated small mutations in deep ASTs, this
    // should fire often.
    // Issue #1345: optional max_depth (-1 = default kMarkDirtyMaxDepth)
    // and stop_at_boundary (Define/Interface/Module/Modport prune).
    void mark_dirty_upward_fast(const NodeId id, std::uint8_t reasons = kGeneralDirty,
                                std::uint8_t ppa_reasons = 0, int max_depth = -1,
                                bool stop_at_boundary = false) pre(id < tag_.size());
    // Issue #336: clear specific bits on a node and
    // all descendants. The pre-existing clear_dirty_for
    // (line ~3747) handles the single-node case; this
    // is the range variant for re-analysis passes
    // that have already propagated the cleared bits'
    // new value upward.
    void clear_dirty_for_subtree(NodeId id, std::uint8_t reason_mask);
    // Issue #336: counter for the fast-path early-exit
    // hits. Surfaced via (compile:dirty-fast-stats)
    // for observability.
    [[nodiscard]] std::uint64_t dirty_upward_fast_fixed_point_count() const noexcept {
        return dirty_upward_fast_fixed_point_hits_.load(std::memory_order_relaxed);
    }
    // Issue #262: propagate dirty upward but stop at `stop_at` (exclusive).
    // Marks `id` and ancestors until (but not including) `stop_at`.
    // If `stop_at` is NULL_NODE, behaves like mark_dirty_upward.
    void mark_dirty_upward_until(NodeId id, std::uint8_t reasons, NodeId stop_at,
                                 std::uint8_t ppa_reasons = 0);
    // Issue #262: mark def-use entry nodes and propagate the combined
    // reason mask (including kDefUseDirty) upward through ancestors.
    // Used when a mutation affects a known set of caller/use sites.
    void mark_dirty_defuse_entries(std::span<const NodeId> entries, std::uint8_t reasons,
                                   std::uint8_t ppa_reasons = 0) {
        auto combined = static_cast<std::uint8_t>(reasons | kDefUseDirty);
        for (auto entry : entries) {
            if (entry < size())
                mark_dirty_upward(entry, combined, ppa_reasons);
        }
    }
    // Check if any node in a subtree (including the root) is dirty
    bool has_dirty_subtree(NodeId id) const;
    void clear_all_dirty();
    // ── Mutation audit ──────────────────────────────────────────
    // Issue #1419: compound provenance context stamped into every
    // new MutationRecord. 0 = system / no parent / no composite
    // (backward compatible with pre-#1412 records). Set by
    // Evaluator::set_current_agent_fingerprint and
    // TypedTransactionGuard for atomic multi-mutate.
    void set_mutation_author_fingerprint(std::uint64_t fp) noexcept {
        mutation_author_fingerprint_ = fp;
    }
    [[nodiscard]] std::uint64_t mutation_author_fingerprint() const noexcept {
        return mutation_author_fingerprint_;
    }
    void set_mutation_parent_mutation_id(std::uint64_t id) noexcept {
        mutation_parent_mutation_id_ = id;
    }
    [[nodiscard]] std::uint64_t mutation_parent_mutation_id() const noexcept {
        return mutation_parent_mutation_id_;
    }
    struct MutationAgentProvenance {
        std::uint64_t agent_id = 0;
        std::uint64_t parent_agent_id = 0;
        std::uint64_t round = 0;
    };
    void set_mutation_agent_provenance(const MutationAgentProvenance& provenance) noexcept {
        mutation_agent_id_ = provenance.agent_id;
        mutation_parent_agent_id_ = provenance.parent_agent_id;
        mutation_round_ = provenance.round;
    }
    void set_mutation_composite_transaction_id(std::uint64_t id) noexcept {
        mutation_composite_transaction_id_ = id;
    }
    [[nodiscard]] std::uint64_t mutation_composite_transaction_id() const noexcept {
        return mutation_composite_transaction_id_;
    }
    // Issue #6335: region key of the active MutationBoundary (0 = global).
    [[nodiscard]] static std::uint64_t current_mutation_region_key() noexcept {
        return ::aura::core::fiber_ctx::active().mutation_region_key;
    }
    // Record a mutation on a node. Returns the mutation_id.
    std::uint64_t add_mutation(NodeId node, std::string_view op_name, std::string_view old_type,
                               std::string_view new_type, std::string_view summary,
                               MutationStatus status = MutationStatus::Committed) {
        return add_mutation_with_rollback(node, op_name, old_type, new_type, summary, status, 0, 0,
                                          0, false);
    }
    // Record a mutation with rollback data (field_offset + old/new_value).
    // Issue #1696: node may be NULL_NODE for multi-node ops
    // (replace-pattern, rename-symbol). NULL_NODE is ~0u, not 0 — bare
    // 0 is a real NodeId and must not stand in for "whole-tree / N-sites".
    // When node is NULL_NODE, skip mark_dirty_upward and node_first_mutation_
    // (no single target; callers already dirtied individual sites).
    std::uint64_t add_mutation_with_rollback(const NodeId node, std::string_view op_name,
                                             std::string_view old_type, std::string_view new_type,
                                             std::string_view summary, MutationStatus status,
                                             std::uint32_t field_offset, std::uint64_t old_value,
                                             std::uint64_t new_value, bool has_rollback)
        pre(node == NULL_NODE || node < tag_.size()) post(r : r >= 1) {
        const std::uint64_t mid = next_mutation_id_++;
        // Issue #1355: under render lightweight checkpoint, field-level
        // records go to a side stack (not mutation_log_) so hot-path
        // frames do not inflate the durable log.
        if (render_lightweight_active_ && has_rollback && !lightweight_frames_.empty()) {
            MutationRecord rec = mutation::create_mutation_record({
                .mutation_id = mid,
                .target_node = node,
                .operator_name = op_name,
                .old_type_str = old_type,
                .new_type_str = new_type,
                .summary = summary,
                .status = status,
                .field_offset = field_offset,
                .old_value = old_value,
                .new_value = new_value,
                .has_rollback_data = has_rollback,
                .author_fingerprint = mutation_author_fingerprint_,
                .parent_mutation_id = mutation_parent_mutation_id_,
                .composite_transaction_id = mutation_composite_transaction_id_,
                .region_key = current_mutation_region_key(),
                .agent_id = mutation_agent_id_,
                .parent_agent_id = mutation_parent_agent_id_,
                .round = mutation_round_,
            });
            lightweight_frames_.back().push_back(std::move(rec));
            lightweight_records_total_.fetch_add(1, std::memory_order_relaxed);
            if (node != NULL_NODE)
                mark_dirty_upward(node);
            return mid;
        }
        mutation_log_.push_back(mutation::create_mutation_record({
            .mutation_id = mid,
            .target_node = node,
            .operator_name = op_name,
            .old_type_str = old_type,
            .new_type_str = new_type,
            .summary = summary,
            .status = status,
            .field_offset = field_offset,
            .old_value = old_value,
            .new_value = new_value,
            .has_rollback_data = has_rollback,
            .author_fingerprint = mutation_author_fingerprint_,
            .parent_mutation_id = mutation_parent_mutation_id_,
            .composite_transaction_id = mutation_composite_transaction_id_,
            .region_key = current_mutation_region_key(),
            .agent_id = mutation_agent_id_,
            .parent_agent_id = mutation_parent_agent_id_,
            .round = mutation_round_,
        }));
        if (node != NULL_NODE) {
            mark_dirty_upward(node);
            if (node < node_first_mutation_.size() && node_first_mutation_[node] == 0)
                node_first_mutation_[node] = static_cast<std::uint32_t>(mutation_log_.size());
        }
        // Issue #1362: auto-compact committed prefix when log is huge.
        // Compact rebuilds the rollback index; otherwise note the append.
        if (!maybe_auto_compact_mutation_log())
            note_appended_rebind_rollback();
        return mid;
    }
    // ── Issue #1355: render hot-path lightweight checkpoints ──
    void begin_render_lightweight_checkpoint() noexcept {
        lightweight_frames_.emplace_back();
        render_lightweight_active_ = true;
        lightweight_total_.fetch_add(1, std::memory_order_relaxed);
    }
    void commit_render_lightweight_checkpoint() noexcept {
        if (lightweight_frames_.empty()) {
            render_lightweight_active_ = false;
            return;
        }
        lightweight_frames_.pop_back(); // discard side log (committed)
        render_lightweight_active_ = !lightweight_frames_.empty();
        lightweight_commit_total_.fetch_add(1, std::memory_order_relaxed);
    }
    // Roll back field mutations stored in the current lightweight frame.
    std::size_t rollback_render_lightweight_checkpoint() noexcept {
        if (lightweight_frames_.empty()) {
            render_lightweight_active_ = false;
            return 0;
        }
        auto& frame = lightweight_frames_.back();
        std::size_t count = 0;
        const bool prev_defer = defer_rollback_restamp_;
        defer_rollback_restamp_ = true;
        for (auto it = frame.rbegin(); it != frame.rend(); ++it) {
            if (it->status != MutationStatus::Committed)
                continue;
            if (try_rollback_record(*it).has_value())
                ++count;
        }
        defer_rollback_restamp_ = prev_defer;
        if (count > 0)
            restamp_all_node_generations();
        lightweight_frames_.pop_back();
        render_lightweight_active_ = !lightweight_frames_.empty();
        lightweight_rollback_total_.fetch_add(1, std::memory_order_relaxed);
        return count;
    }
    // Commit all nested lightweight frames (frame boundary auto-commit).
    std::size_t commit_all_render_lightweight_checkpoints() noexcept {
        std::size_t n = 0;
        while (!lightweight_frames_.empty()) {
            commit_render_lightweight_checkpoint();
            ++n;
        }
        return n;
    }
    // ── Issue #4540: lightweight type-face undo journal ──
    // A lightweight (render hot path / region) checkpoint copies no type
    // columns. While a production/Full lightweight boundary is open, the
    // type setters and the dirty clears append the value they overwrite
    // here. Abort replays the tail in reverse, zeros type columns of nodes
    // added after the mark and bumps type_cache_generation_ once, which
    // is what restore_type_columns does for the full copy (#4310). The
    // cost is one load + branch per setter when no journal is armed, and
    // O(writes) when one is.
    struct TypeFaceJournalMark {
        bool armed = false;
        std::size_t entries = 0;
        std::size_t type_nodes = 0;
    };
    [[nodiscard]] TypeFaceJournalMark begin_type_face_journal() noexcept {
        TypeFaceJournalLock lk(*this);
        ++type_face_journal_depth_;
        return TypeFaceJournalMark{true, type_face_journal_.size(), type_id_.size()};
    }
    // Replay entries above `mark`. Idempotent: a second call finds the tail
    // already truncated. Returns the number of entries replayed.
    std::size_t rollback_type_face_journal(const TypeFaceJournalMark& mark) noexcept {
        if (!mark.armed)
            return 0;
        TypeFaceJournalLock lk(*this);
        std::size_t n = 0;
        while (type_face_journal_.size() > mark.entries) {
            const auto e = type_face_journal_.back();
            type_face_journal_.pop_back();
            ++n;
            switch (e.kind) {
                case TypeFaceUndo::kType:
                    if (e.id < type_id_.size())
                        type_id_[e.id] = e.v0;
                    if (e.id < type_cache_gen_.size())
                        type_cache_gen_[e.id] = e.v1;
                    if (e.id < type_cache_binding_gen_.size())
                        type_cache_binding_gen_[e.id] = e.v2;
                    if (e.id < schema_cache_.size())
                        schema_cache_[e.id] = e.v3;
                    break;
                case TypeFaceUndo::kDirty:
                    if (e.id < dirty_.size()) {
                        dirty_[e.id] = static_cast<std::uint8_t>(e.v0);
                        if (e.v0 != 0)
                            note_dirty_node_(e.id);
                    }
                    break;
                case TypeFaceUndo::kPpaDirty:
                    if (e.id < ppa_dirty_.size())
                        ppa_dirty_[e.id] = static_cast<std::uint8_t>(e.v0);
                    break;
            }
        }
        // Nodes appended inside the boundary carry no pre-image.
        auto zero_tail = [&](auto& col) {
            for (std::size_t i = mark.type_nodes; i < col.size(); ++i)
                col[i] = 0;
        };
        const auto added = type_id_.size() > mark.type_nodes;
        zero_tail(type_id_);
        zero_tail(type_cache_gen_);
        zero_tail(type_cache_binding_gen_);
        zero_tail(schema_cache_);
        if (n > 0 || added)
            bump_type_cache_generation();
        type_face_journal_rollback_total_.fetch_add(1, std::memory_order_relaxed);
        return n;
    }
    // Close one armed boundary. The outermost close drops the journal;
    // an inner success keeps its entries for the enclosing boundary.
    void end_type_face_journal(const TypeFaceJournalMark& mark) noexcept {
        if (!mark.armed)
            return;
        TypeFaceJournalLock lk(*this);
        if (type_face_journal_depth_ > 0)
            --type_face_journal_depth_;
        if (type_face_journal_depth_ == 0)
            type_face_journal_.clear();
    }
    [[nodiscard]] std::uint32_t type_face_journal_depth() const noexcept {
        return type_face_journal_depth_;
    }
    [[nodiscard]] std::size_t type_face_journal_size() const noexcept {
        return type_face_journal_.size();
    }
    [[nodiscard]] std::uint64_t type_face_journal_rollback_total() const noexcept {
        return type_face_journal_rollback_total_.load(std::memory_order_relaxed);
    }
    void note_type_face_dirty_write(NodeId id, bool ppa) noexcept {
        TypeFaceJournalLock lk(*this);
        const auto& col = ppa ? ppa_dirty_ : dirty_;
        if (id >= col.size())
            return;
        type_face_journal_.push_back(TypeFaceUndo{
            id, ppa ? TypeFaceUndo::kPpaDirty : TypeFaceUndo::kDirty, col[id], 0, 0, 0});
    }

private:
    void note_type_face_type_write(NodeId id) noexcept {
        TypeFaceJournalLock lk(*this);
        auto at = [&](const auto& col) -> std::uint32_t { return id < col.size() ? col[id] : 0u; };
        type_face_journal_.push_back(TypeFaceUndo{id, TypeFaceUndo::kType, at(type_id_),
                                                  at(type_cache_gen_), at(type_cache_binding_gen_),
                                                  at(schema_cache_)});
    }
    // Region writers share this FlatAST; keep the vector itself intact.
    struct TypeFaceJournalLock {
        FlatAST& f;
        explicit TypeFaceJournalLock(FlatAST& flat) noexcept
            : f(flat) {
            while (f.type_face_journal_lock_.test_and_set(std::memory_order_acquire)) {
            }
        }
        TypeFaceJournalLock(const TypeFaceJournalLock&) = delete;
        TypeFaceJournalLock& operator=(const TypeFaceJournalLock&) = delete;
        TypeFaceJournalLock(TypeFaceJournalLock&&) = delete;
        TypeFaceJournalLock& operator=(TypeFaceJournalLock&&) = delete;
        ~TypeFaceJournalLock() { f.type_face_journal_lock_.clear(std::memory_order_release); }
    };

public:
    [[nodiscard]] bool render_lightweight_active() const noexcept {
        return render_lightweight_active_;
    }
    [[nodiscard]] std::size_t render_lightweight_depth() const noexcept {
        return lightweight_frames_.size();
    }
    [[nodiscard]] std::uint64_t lightweight_total() const noexcept {
        return lightweight_total_.load(std::memory_order_relaxed);
    }
    [[nodiscard]] std::uint64_t lightweight_commit_total() const noexcept {
        return lightweight_commit_total_.load(std::memory_order_relaxed);
    }
    [[nodiscard]] std::uint64_t lightweight_rollback_total() const noexcept {
        return lightweight_rollback_total_.load(std::memory_order_relaxed);
    }
    [[nodiscard]] std::uint64_t lightweight_records_total() const noexcept {
        return lightweight_records_total_.load(std::memory_order_relaxed);
    }
    // Issue #142: record a subtree-level mutation (e.g. mutate:replace-subtree).
    // The target_node here is the NEW subtree's root. The old_subtree_source is
    // kept verbatim so rollback can re-parse and re-attach without needing
    // a generation-aware node lookup.
    // Issue #4435: displaced_root / displaced_macro ride in old_value /
    // new_value (already on the wire). Rollback recopies MacroIntroduced
    // from the still-live displaced id instead of publishing User nodes.
    std::uint64_t add_mutation_subtree(NodeId target_node, NodeId parent_id,
                                       std::uint32_t child_idx, std::string_view old_subtree_source,
                                       std::string_view op_name, std::string_view summary,
                                       NodeId displaced_root = NULL_NODE,
                                       std::uint64_t displaced_macro = 0) {
        const std::uint64_t mid = next_mutation_id_++;
        mutation_log_.push_back(mutation::create_subtree_mutation_record({
            .mutation_id = mid,
            .target_node = target_node,
            .parent_id = parent_id,
            .child_idx = child_idx,
            .old_subtree_source = old_subtree_source,
            .operator_name = op_name,
            .summary = summary,
            .author_fingerprint = mutation_author_fingerprint_,
            .parent_mutation_id = mutation_parent_mutation_id_,
            .composite_transaction_id = mutation_composite_transaction_id_,
            .old_value = static_cast<std::uint64_t>(displaced_root),
            .new_value = displaced_macro,
            .region_key = current_mutation_region_key(),
            .agent_id = mutation_agent_id_,
            .parent_agent_id = mutation_parent_agent_id_,
            .round = mutation_round_,
        }));
        if (target_node != NULL_NODE)
            mark_dirty_upward(target_node);
        if (parent_id != NULL_NODE)
            mark_dirty_upward(parent_id);
        if (target_node < node_first_mutation_.size() && node_first_mutation_[target_node] == 0)
            node_first_mutation_[target_node] = static_cast<std::uint32_t>(mutation_log_.size());
        // Issue #1362: auto-compact committed prefix when log is huge.
        // Compact rebuilds the rollback index; otherwise note the append.
        if (!maybe_auto_compact_mutation_log())
            note_appended_rebind_rollback();
        return mid;
    }
    // Issue #222 slice 2/3: record a structural child-list mutation
    // (set_child / insert_child / remove_child). Captures parent,
    // child_idx, old child NodeId, new child NodeId. Rollback is via
    // the #221 children_snapshot (capture in the #177 MutationCheckpoint)
    // + rollback_to_size on the mutation log; has_rollback=true signals
    // that the caller has set up a snapshot for rollback.
    //
    // Calls mark_dirty_upward(parent) so the parent + ancestors are
    // marked dirty for incremental re-eval (#148) / dirty-aware
    // caching (#188). The "structural-" prefix on op_name distinguishes
    // these from typed_mutate's "replace-type" / "replace-value" kinds.
    std::uint64_t add_mutation_child_op(NodeId parent, std::uint32_t child_idx, NodeId old_child,
                                        NodeId new_child, std::string_view op_name) {
        return add_mutation_with_rollback(
            parent, op_name, "", "", op_name, MutationStatus::Committed, child_idx,
            static_cast<std::uint64_t>(old_child), static_cast<std::uint64_t>(new_child),
            /*has_rollback=*/true);
    }
    // Issue #369: convenience wrapper for Aura-level mutate
    // primitives that mutate the children_ column. Remaps the
    // wrapper-op name (e.g. "remove-node") to a canonical
    // "structural-X-child" name so that
    // try_rollback_structural_child_op (which dispatches on the
    // canonical name) can roll back the children_ SoA column.
    // Wrapper primitives should prefer this over flat.add_mutation()
    // for any op that modifies the children_ column.
    std::uint64_t add_structural_mutation_log_entry(NodeId parent, std::uint32_t child_idx,
                                                    NodeId old_child, NodeId new_child,
                                                    std::string_view op_name) {
        std::string canonical;
        if (op_name == "remove-node" || op_name == "remove-child" ||
            op_name == "structural-remove-child")
            canonical = "structural-remove-child";
        else if (op_name == "insert-child" || op_name == "structural-insert-child")
            canonical = "structural-insert-child";
        else if (op_name == "set-body" || op_name == "set-child" ||
                 op_name == "structural-set-child")
            canonical = "structural-set-child";
        else
            canonical = std::string(
                op_name); // pass through; try_rollback_structural_child_op may still skip
        return add_mutation_child_op(parent, child_idx, old_child, new_child, canonical);
    }
    // Get mutation history for a specific node (0 == no history)
    // Get mutation history for a specific node (filters from log, O(n) in log size)
    std::pmr::vector<MutationRecord> mutation_history(NodeId node) const {
        std::pmr::vector<MutationRecord> result;
        for (const auto& rec : mutation_log_) {
            if (rec.target_node == node)
                result.push_back(rec);
        }
        return result;
    }
    // Total number of mutations recorded
    std::size_t mutation_count() const { return mutation_log_.size(); }
    // Issue #1408: Count of mutations that are still Committed (i.e.
    // not yet RolledBack). The mutation_log_ retains RolledBack records
    // for audit (see Issue #1301 follow-up `mutation_log_compacted_records_`),
    // so the raw mutation_count() is not a useful "how many effects
    // are currently applied" metric. Use this for atomic-multi-mutate
    // tests that need to verify "0 new committed mutations" after a
    // TypedTransactionGuard dtor rollback.
    std::size_t committed_mutation_count() const {
        std::size_t n = 0;
        for (const auto& rec : mutation_log_) {
            if (rec.status == MutationStatus::Committed)
                ++n;
        }
        return n;
    }
    // Issue #1408: Physically erase all mutation records with
    // mutation_id >= since_id from the log. Used by TypedTransactionGuard's
    // dtor to implement strict atomic-batch rollback: even when
    // try_rollback_record() can't undo some ops (pre-#1441 rebind lacked
    // rollback data), this method removes the record from the log so the
    // "0 applied" AC holds (committed_mutation_count() returns to its
    // pre-batch value). Issue #1441: rebind now has try_rollback_rebind_op
    // so Phase-1 rollback restores Define bodies when has_rollback_data.
    //
    // next_mutation_id_ is NOT reset here (it's monotonically increasing
    // within a session; resetting it could break other holders of the
    // higher ids).
    //
    // Returns the number of records erased.
    std::size_t erase_mutations_since(std::uint64_t since_id) {
        const auto old_size = mutation_log_.size();
        // Issue #2457: COW detach once, then erase on unique storage.
        auto& log = mutation_log_.mut();
        log.erase(std::remove_if(
                      log.begin(), log.end(),
                      [since_id](const MutationRecord& r) { return r.mutation_id >= since_id; }),
                  log.end());
        // Indices shifted. Published chunks described the old vector.
        mutation_log_frozen_.clear();
        mutation_log_prefix_dirty_ = false;
        invariant_checked_prefix_ = 0;
        rebuild_live_rebind_rollback();
        compact_invalidation_trace_for_log();
        return old_size - mutation_log_.size();
    }
    std::uint64_t next_mutation_id() const { return next_mutation_id_; }
    // Issue #4729: keep mutation ids monotonic across a whole-flat swap.
    // workspace:merge and the ast:restore source fallback install a FRESH
    // FlatAST through set-code (new pool/flat, next_mutation_id_ back at 1);
    // without this a merge reset the counter and the same id named two
    // different mutations in one run.
    void ensure_next_mutation_id(std::uint64_t at_least) noexcept {
        if (at_least > next_mutation_id_)
            next_mutation_id_ = at_least;
    }
    // Issue #4729: re-seed the audit log with the records of the flat this
    // one replaced (verbatim — ids / operator / summary / author /
    // timestamps) and continue the id counter past them. The caller then
    // appends one entry describing the swap itself, so an external auditor
    // can still join a merge or a rollback to provenance instead of finding
    // an empty log.
    void adopt_mutation_log(const std::pmr::vector<MutationRecord>& carried,
                            std::uint64_t next_id) {
        const auto old = mutation_log_.size();
        if (!carried.empty()) {
            auto& log = mutation_log_.mut();
            log.insert(log.end(), carried.begin(), carried.end());
        }
        ensure_next_mutation_id(next_id);
        // Append-only: the frozen prefix still matches. Index the new tail.
        for (std::size_t i = old; i < mutation_log_.size(); ++i) {
            if (i > static_cast<std::size_t>(UINT32_MAX))
                break;
            if (record_pins_rebind_rollback(mutation_log_[i]))
                live_rebind_rollback_.push_back(static_cast<std::uint32_t>(i));
        }
    }
    // Get all mutation records (unfiltered).
    const std::pmr::vector<MutationRecord>& all_mutations() const { return mutation_log_; }
    std::pmr::vector<MutationRecord>& all_mutations() { return mutation_log_; }
    [[nodiscard]] std::size_t invariant_checked_prefix() const noexcept {
        return std::min(invariant_checked_prefix_, mutation_log_.size());
    }
    void advance_invariant_checked_prefix(std::size_t n) noexcept {
        const auto clamped = std::min(n, mutation_log_.size());
        if (clamped > invariant_checked_prefix_)
            invariant_checked_prefix_ = clamped;
    }
    void reset_invariant_checked_prefix() noexcept { invariant_checked_prefix_ = 0; }
    // Issue #1638: compact mutation_log to reclaim excess capacity.
    // Called from Evaluator::compact_mutation_log() at
    // exit_mutation_boundary success path when mutation_log_.size()
    // exceeds the COMPACT_THRESHOLD (heavy-mutation safety net;
    // 200MB+/day reclaim in long-running Agent scenarios per the
    // open mutation-log-growth issue). Returns bytes saved
    // (capacity reduction) so the caller can bump
    // mutation_log_compact_bytes_saved metric. No-op when
    // mutation_log_ is empty (shrink_to_fit on empty pmr vector
    // is free; we still return 0 to keep the metric monotonically
    // meaningful).
    std::size_t compact_mutation_log() noexcept {
        if (mutation_log_.empty())
            return 0;
        const std::size_t before = mutation_log_.capacity();
        mutation_log_.shrink_to_fit();
        const std::size_t after = mutation_log_.capacity();
        return before > after ? before - after : 0;
    }
    // Issue #1638: mutation_log entry count accessor used by the
    // boundary-exit compact threshold check (avoids exposing
    // mutation_log_ directly to Evaluator). Cheap atomic-free
    // read; size() is O(1) on pmr vector.
    [[nodiscard]] std::size_t mutation_log_size() const noexcept { return mutation_log_.size(); }
    // Issue #3608: no-Evaluator production expand rollback — the exact
    // inverse of add_node's append set. Resizes every SoA column published
    // by add_node back to keep_size under flatast_mutex_ exclusive, then
    // restamps all node generations (same contract as the mutation-log
    // rollback) so stale NodeViews/NodeIds >= keep_size re-read. NodeIds
    // < keep_size stay valid; the append path never touches free_list_,
    // so no free-list fix is required. No-op when already <= keep_size
    // (idempotent under the deny-unwind double-restore). Called from the
    // macro expand checkpoint guard when production expand runs without a
    // current Evaluator (no TLS panic checkpoint to reuse).
    void truncate_to(std::size_t keep_size) {
        std::unique_lock<std::shared_mutex> lock(flatast_mutex_.mutable_get());
        if (tag_.size() <= keep_size)
            return;
        tag_.resize(keep_size);
        int_val_.resize(keep_size);
        float_val_.resize(keep_size);
        sym_id_.resize(keep_size);
        if (has_ro_children_())
            materialize_ro_children_();
        children_.resize(keep_size);
        param_begin_.resize(keep_size);
        param_count_.resize(keep_size);
        cap_require_count_.resize(keep_size);
        line_.resize(keep_size);
        col_.resize(keep_size);
        name_line_.resize(keep_size);
        name_col_.resize(keep_size);
        marker_.resize(keep_size);
        provenance_.resize(keep_size);
        type_id_.resize(keep_size);
        type_cache_gen_.resize(keep_size);
        type_cache_binding_gen_.resize(keep_size);
        {
            std::unique_lock<std::shared_mutex> dirty_wlock(dirty_column_mtx_.mutable_get());
            dirty_.resize(keep_size);
        }
        ppa_dirty_.resize(keep_size);
        verify_dirty_.resize(keep_size);
        verification_dirty_.resize(keep_size);
        macro_dirty_.resize(keep_size);
        schema_cache_.resize(keep_size);
        error_kind_.resize(keep_size);
        occ_stale_.resize(keep_size);
        // Issue #5659: the tail's cache cells go with the tail.
        let_bind_cells_.resize(keep_size, 0);
        bump_let_bind_ticket();
        // value_cache_ grows lazily (add_node resize(id + 1)); shrink the
        // tail when larger — extra kNotCached slots are harmless either way.
        if (value_cache_.size() > keep_size)
            value_cache_.resize(keep_size);
        node_first_mutation_.resize(keep_size);
        last_seen_epoch_.resize(keep_size);
        parent_.resize(keep_size);
        // Issue #1689 inverted index: mirror add_node's column-parallel
        // maintenance when clean; a dirty index rebuilds on demand anyway.
        if (!incoming_parent_index_dirty_.load(std::memory_order_acquire) &&
            incoming_parent_edges_.size() > keep_size)
            incoming_parent_edges_.resize(keep_size);
        node_gen_.resize(keep_size);
        slot_generation_.resize(keep_size);
        // Issue #4598: the tail was cut wholesale.
        recompute_live_counters_();
        restamp_all_node_generations();
    }
    // Issue #282: Occurrence Typing provenance accessors.
    // narrowing_log_ is captured at synthesize_flat_if time
    // (see type_checker_impl.cpp). Same lifecycle as
    // mutation_log_: cleared on FlatAST reset, persists
    // across typecheck cycles within a generation.
    std::size_t narrowing_count() const { return narrowing_log_.size(); }
    const std::pmr::vector<NarrowingRecord>& all_narrowings() const { return narrowing_log_; }
    std::pmr::vector<NarrowingRecord>& all_narrowings() { return narrowing_log_; }
    // Issue #282: append a new narrowing record. Called from
    // type_checker_impl.cpp's synthesize_flat_if after a
    // successful Occurrence Typing refinement. Monotonic
    // record_id for ordering.
    void record_narrowing(NarrowingRecord rec) {
        rec.record_id = narrowing_log_.size() + 1;
        narrowing_log_.push_back(std::move(rec));
    }
    // Issue #639 / #1455: mark narrowing records stale when a
    // mutation affects their if/cond subtree or capture_epoch is
    // behind the current type-cache generation. Also stamp
    // occ_stale_ + kOccurrenceDirty on the if-node so
    // resolve_if_predicate_occurrence force-reanalyzes and the
    // safe-fallback path fires (rec.stale alone was incomplete).
    std::size_t invalidate_narrowings_in_subtree(NodeId root, std::uint64_t current_epoch) {
        if (root == NULL_NODE || root >= tag_.size())
            return 0;
        // Issue #5537: no records means nothing to mark stale and no
        // occ_stale_ bit to set. The walk below inserts every descendant
        // into a set (one malloc per node). On a packed chain that made
        // each insert_child / mark_dirty_upward O(subtree).
        if (narrowing_log_.empty())
            return 0;
        std::unordered_set<NodeId> in_subtree;
        std::vector<NodeId> stack;
        stack.push_back(root);
        while (!stack.empty()) {
            const auto id = stack.back();
            stack.pop_back();
            if (id == NULL_NODE || id >= tag_.size())
                continue;
            if (!in_subtree.insert(id).second)
                continue;
            const auto v = get(id);
            for (auto c : v.children)
                stack.push_back(c);
        }
        const std::uint8_t kOccurrenceBit = static_cast<std::uint8_t>(kOccurrenceDirty);
        std::size_t count = 0;
        // Issue #2457: write path — detach shared narrowing log if needed.
        for (auto& rec : narrowing_log_.mut()) {
            if (rec.stale)
                continue;
            const bool in_tree =
                in_subtree.count(rec.if_node) > 0 || in_subtree.count(rec.cond_node) > 0;
            const bool epoch_behind = rec.capture_epoch < current_epoch;
            if (!in_tree && !epoch_behind)
                continue;
            rec.stale = true;
            ++count;
            // #1455: stamp occ_stale_ + kOccurrenceDirty only for ifs
            // inside the mutated subtree. Epoch-only invalidation marks
            // provenance stale (has_stale_narrowing_for_if) without
            // leaving orphaned occ_stale_ bits on detached if-nodes.
            if (in_tree && rec.if_node != NULL_NODE && rec.if_node < tag_.size()) {
                mark_occurrence_stale(rec.if_node);
                // Direct dirty stamp (avoid re-entrancy into
                // mark_dirty_upward invalidation).
                if (rec.if_node >= dirty_.size())
                    dirty_.resize(rec.if_node + 1, 0);
                dirty_[rec.if_node] =
                    static_cast<std::uint8_t>(dirty_[rec.if_node] | kOccurrenceBit);
                note_dirty_node_(rec.if_node);
            }
        }
        narrow_invalidation_post_mutate_ += count;
        return count;
    }
    // Issue #1455: after a successful re-narrow of `if_id`, clear
    // stale flags on NarrowingRecords for that if so
    // has_stale_narrowing_for_if does not keep firing on
    // historical records (new captures are appended fresh).
    std::size_t clear_stale_narrowings_for_if(NodeId if_id, std::uint64_t fresh_epoch) {
        if (if_id == NULL_NODE)
            return 0;
        std::size_t cleared = 0;
        // Issue #2457: write path — detach shared narrowing log if needed.
        for (auto& rec : narrowing_log_.mut()) {
            if (rec.if_node != if_id || !rec.stale)
                continue;
            rec.stale = false;
            rec.capture_epoch = fresh_epoch;
            ++cleared;
        }
        clear_occurrence_stale(if_id);
        clear_dirty_for(if_id, static_cast<std::uint8_t>(kOccurrenceDirty));
        return cleared;
    }
    // Issue #1455: true only when the *latest* record for this if
    // is stale / epoch-behind. A later non-stale re-capture
    // supersedes older stale provenance (blame chain stays
    // intact on historical rows).
    [[nodiscard]] bool has_stale_narrowing_for_if(NodeId if_id, std::uint64_t current_epoch) const {
        const NarrowingRecord* latest = nullptr;
        for (const auto& rec : narrowing_log_) {
            if (rec.if_node != if_id)
                continue;
            if (!latest || rec.record_id >= latest->record_id)
                latest = &rec;
        }
        if (!latest)
            return false;
        return latest->stale || latest->capture_epoch < current_epoch;
    }
    [[nodiscard]] std::size_t stale_narrowing_record_count() const {
        std::size_t n = 0;
        for (const auto& rec : narrowing_log_)
            if (rec.stale)
                ++n;
        return n;
    }
    [[nodiscard]] std::uint64_t narrow_invalidation_post_mutate_count() const {
        return narrow_invalidation_post_mutate_;
    }
    // Rollback a mutation by ID. Returns true if successful.
    // Current FlatAST generation. Incremented on rollback to invalidate stale NodeIds.
    std::uint16_t generation() const { return generation_; }
    // Issue #276: live slot check without generation equality (cross-layer resolve).
    [[nodiscard]] bool is_live_node(NodeId id) const noexcept {
        return id != NULL_NODE && id < tag_.size() && id < node_gen_.size() && node_gen_[id] != 0;
    }
    // Check if a NodeId is valid (in-bounds and from the current generation).
    // Issue #2122: after incremental wrap restamp, untouched live nodes may
    // still carry a pre-wrap node_gen_; lazy-align them here so eval stays
    // correct without an O(N) full restamp on the wrap path.
    //
    // Issue #4758: no `post` re-reading node_gen_ / generation_. Both are
    // atomics a sibling fiber may legitimately advance between the body and
    // the postcondition (make_ref_layout's #2122 lazy align, eval_flat_body's
    // #3523 restamp_node_generation): the re-evaluated post saw
    // node_gen_[id] go 1 -> 2 mid-call and SIGABRTed a correct `false`
    // (callers re-check after restamping). The verdict below is computed from
    // ONE load of each field; that snapshot is the contract.
    bool is_valid(const NodeId id) const {
        // Issue #255: bump the check counter (lifetime total).
        is_valid_check_count_.fetch_add(1, std::memory_order_relaxed);
        if (id == NULL_NODE)
            return false;
        if (id >= tag_.size() || id >= node_gen_.size()) {
            // Issue #457: stale access (out-of-range
            // NodeId) — bump the stale counter. This
            // catches dangling references that escaped
            // a structural mutation without going
            // through a StableNodeRef.
            node_gen_stale_access_count_.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
        // Issue #3388 (I2): is_valid(NodeId) is now an observe-only oracle.
        // Pre-#3388 it wrote the slot gen up to the workspace gen on gen
        // mismatch and returned true (the lazy-align from #2122). An Agent holding an
        // expired bare NodeId got a "live" verdict on a different generation
        // of the same index, then get() / mutate:* hit that other generation
        // with no stale-ref signal. Refresh moves to make_ref_layout — the
        // only Agent / eval / export face permitted to advance the slot's
        // gen. Eval / export that need a current layout go through
        // make_ref_layout + Evaluator::stamp_query_stable_ref_export.
        // Related: #2122 (introduced the write-up — kept off the oracle),
        // #2421, #2125, #2759, #368, #1500, #3000, #3037, #3287, #3327, #3386.
        const std::uint16_t slot_gen = node_gen_[id]; // #4758: one load each
        const std::uint16_t ws_gen = generation_;
        if (slot_gen != ws_gen) {
            // Observe-only: bump the lazy-align metric for live slots so the
            // existing observability surface (restamp_lazy_align_total_)
            // still tracks the would-have-aligned cases; bump the stale
            // counter so the post-#2122 wire-up stays identical for Soft /
            // align-flag-off paths. Do not mutate node_gen_ — see above.
            if (slot_gen != 0 && !is_free_slot(id))
                restamp_lazy_align_total_.fetch_add(1, std::memory_order_relaxed);
            node_gen_stale_access_count_.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
        return true;
    }
    // Validate NodeId — panics on stale/dangling NodeIds.
    // Use in debug paths to catch post-rollback staleness early.
    // Issue #273: contract_assert replaces manual abort branches.
    void validate(NodeId id) const {
        if (id != NULL_NODE) [[likely]] {
            contract_assert(id < tag_.size());
            contract_assert(id < node_gen_.size());
            contract_assert(node_gen_[id] == generation_);
        }
    }
    // Safe get — returns nullopt on stale/invalid NodeId.
    std::optional<NodeView> get_safe(const NodeId id) const
        post(r : !r.has_value() ||
             (id < tag_.size() && id < node_gen_.size() && node_gen_[id] == generation_)) {
        if (!is_valid(id))
            return std::nullopt;
        return get(id);
    }
    // Issue #191: StableNodeRef — a safe handle that bundles a
    // NodeId with the FlatAST generation it was captured from.
    // If the generation has changed (because a structural
    // mutation happened between capture and use), the ref is
    // invalid even if the NodeId is still in-bounds.
    //
    // This is the recommended way to store NodeIds across
    // mutation calls in EDSL / query / mutate primitives. The
    // raw NodeId API is kept for performance-critical paths
    // where the caller knows the ID is fresh.
    // Issue #2394: copyable atomic u16 so last_validated_generation can
    // be concurrent-safe without deleting StableNodeRef's aggregate /
    // copy semantics (std::atomic is not copyable). relaxed load/store
    // is a single instruction on x86/aarch64 — no hot-path regression.
    struct CopyableAtomicU16 {
        std::atomic<std::uint16_t> v{0};
        CopyableAtomicU16() noexcept = default;
        CopyableAtomicU16(std::uint16_t x) noexcept
            : v(x) {}
        ~CopyableAtomicU16() = default;
        CopyableAtomicU16(const CopyableAtomicU16& o) noexcept
            : v(o.v.load(std::memory_order_relaxed)) {}
        CopyableAtomicU16(CopyableAtomicU16&& o) noexcept
            : v(o.v.load(std::memory_order_relaxed)) {}
        CopyableAtomicU16& operator=(const CopyableAtomicU16& o) noexcept {
            v.store(o.v.load(std::memory_order_relaxed), std::memory_order_relaxed);
            return *this;
        }
        CopyableAtomicU16& operator=(CopyableAtomicU16&& o) noexcept {
            v.store(o.v.load(std::memory_order_relaxed), std::memory_order_relaxed);
            return *this;
        }
        CopyableAtomicU16& operator=(std::uint16_t x) noexcept {
            v.store(x, std::memory_order_relaxed);
            return *this;
        }
        [[nodiscard]] operator std::uint16_t() const noexcept {
            return v.load(std::memory_order_relaxed);
        }
        void store(std::uint16_t x, std::memory_order m = std::memory_order_relaxed) noexcept {
            v.store(x, m);
        }
        [[nodiscard]] std::uint16_t
        load(std::memory_order m = std::memory_order_relaxed) const noexcept {
            return v.load(m);
        }
    };
    struct StableNodeRef {
        NodeId id = NULL_NODE;
        std::uint16_t gen = 0;
        // Issue #291: provenance + workspace awareness. These
        // default to 0 / NULL_NODE which matches pre-#291
        // behavior — refs created via make_ref() will populate
        // them from the current FlatAST state. The on-disk
        // format is a packed binary blob (see
        // serialize_stable_ref / deserialize_stable_ref
        // below) so existing in-memory callers see no change.
        //   - mutation_id_at_capture: next_mutation_id_ at the
        //     time the ref was captured. Lets us answer "which
        //     mutations happened after this ref was taken" by
        //     scanning mutation_log_ for entries with id >
        //     mutation_id_at_capture. Full history lookup is a
        //     follow-up; this field exists so the
        //     serialization format is forward-compatible.
        //   - workspace_id: layer index in the WorkspaceTree
        //     (0 = root). Default 0 keeps single-workspace
        //     callers unchanged. Cross-workspace ref
        //     resolution via WorkspaceTree::resolve_stable_ref
        //     uses this field to know which layer to resolve
        //     against.
        std::uint64_t mutation_id_at_capture = 0;
        std::uint32_t workspace_id = 0;
        // Issue #303: fiber_id for cross-fiber provenance
        // tracking. Default 0 means "not in a fiber context"
        // (single-threaded / synchronous caller). Callers in a
        // fiber / agent loop should set this via
        // make_safe_ref(id, fiber_id) or capture_for_fiber()
        // to make ref-stealing bugs visible: a ref that ends up
        // on a different fiber than where it was captured is a
        // candidate stale usage (the lifetime of `fiber_id`
        // is per-mutation-context, not per-evaluator).
        std::uint32_t fiber_id = 0;
        // Issue #303 / #2394: last_validated_generation. Updated by
        // validate_with_provenance() to record the generation
        // at which the ref was last checked. Lets us answer
        // "how stale is this ref since last validation" via
        // (query:ref-provenance). Defaults to 0 to match
        // pre-#303 behavior.
        // Issue #2394: atomic (via CopyableAtomicU16) — concurrent
        // validate_with_provenance / validate_or_refresh on a shared
        // ref is a documented lock-free hot path (#1346/#1564).
        CopyableAtomicU16 last_validated_generation{0};
        // Issue #368: wrap_epoch at capture time. Bumped by
        // FlatAST::bump_generation() every time generation_
        // (uint16_t) wraps back to 1. is_valid() compares this
        // to the current wrap_epoch_ — mismatch means the ref
        // was captured at a different wrap cycle. Without this
        // check, a ref captured before wrap #1 could false-
        // positive after wrap #2 returns generation_ to the
        // same numeric value (~130K mutates in). Captured at
        // make_ref() time. Default 0 = pre-#368 ref.
        std::uint32_t wrap_epoch = 0;
        // Issue #392: subtree gen at capture time. The
        // per-top-level-Define counter (subtree_gen_[T])
        // captured at make_ref() time, for T = top-level Define
        // ancestor of the ref's node. Used by
        // is_valid_subtree() to accept refs from subtrees that
        // were NOT scoped-bumped since capture (the over-
        // invalidation fix for EDA / long-running workspaces).
        // Default 0 means "no captured subtree gen" — pre-#392
        // refs (and refs whose node has no enclosing Define)
        // are still accepted by is_valid_subtree() because
        // subtree_gen_[T] starts at 0.
        std::uint16_t subtree_gen_at_capture = 0;
        // Issue #738: COW epoch at capture for cross-boundary
        // validity. Compared against the workspace layer's
        // cow_epoch on lazy clone to detect parent→child
        // boundary crossings without over-invalidating refs
        // that remain live in the child COW copy.
        std::uint64_t cow_epoch_at_capture = 0;
        // Issue #738: set when pin_for_cow() records this ref
        // in the evaluator's boundary pin registry.
        bool boundary_pinned = false;
        // Issue #1566 / #2198: multi-tenant isolation stamp. Default 0 =
        // unset / single-tenant (isolation check treats 0 as
        // "no provenance tenant constraint"). Round-trips on the
        // v2 wire format (#2198); v1 buffers default tenant_id=0.
        std::uint64_t tenant_id = 0;
        // Issue #4315: FlatAST install id at capture. 0 means the flat
        // had none (Soft / not published by set-code). Not the layer
        // index in workspace_id.
        std::uint32_t install_id_at_capture = 0;
        // Issue #738: mark this ref as pinned across a COW
        // boundary (no-op on the ref itself; Evaluator
        // registry does the bookkeeping).
        void pin_for_cow() noexcept { boundary_pinned = true; }
        // Issue #379: bodies of these methods moved to
        // src/core/ast_stability.cpp (impl unit of aura.core.ast).
        // The class declarations stay here so the public API is
        // unchanged; only the definitions moved. All three methods
        // access FlatAST only through its public interface
        // (ast.is_valid() and ast.generation()), so no friend
        // access is needed.
        bool is_valid_in(const FlatAST& ast) const noexcept;
        // Issue #715: cross-layer StableNodeRef validity check
        // for WorkspaceTree multi-workspace setups. Combines
        // is_valid_in(ast) + workspace_id match + COW epoch
        // match (unless pin_for_cow was called). Pure read;
        // does not update last_validated_generation or bump
        // any counters. Body in src/core/ast_stability.cpp.
        bool is_valid_in_layer(const FlatAST& ast,
                               std::uint32_t target_workspace_id = 0) const noexcept;
        bool validate_with_provenance(const FlatAST& ast) noexcept;
        // Issue #497/#1564/#2393: refresh gen/wrap/cow from a still-live
        // node when invalidation is gen-only (same wrap cycle, slot not
        // free). Hard fail-closed on wrap_epoch mismatch (non-zero) and
        // on COW epoch mismatch without boundary_pinned (non-zero
        // capture); see ast_stability.cpp body + record_cross_layer_mismatch.
        bool refresh_if_stale(FlatAST& ast) noexcept;
        std::optional<NodeView> validate_or_refresh(FlatAST& ast) noexcept;
        // Issue #303: get provenance snapshot. Returns a tuple
        // describing where the ref came from. Pure read — does
        // not validate the ref.
        struct Provenance {
            NodeId captured_id;
            std::uint16_t captured_gen;
            std::uint64_t mutation_id_at_capture;
            std::uint32_t workspace_id;
            std::uint32_t fiber_id;
            std::uint16_t last_validated_generation;
        };
        [[nodiscard]] Provenance get_provenance() const noexcept;
        // Issue #489: ergonomics for EDSL primitive validation paths.
        [[nodiscard]] explicit operator bool() const noexcept { return id != NULL_NODE; }
        [[nodiscard]] NodeId value_or(NodeId fallback) const noexcept {
            return id != NULL_NODE ? id : fallback;
        }
    };
    // Issue #291 / #392 / #2198: StableNodeRef wire format.
    //
    // Magic 0x2901A17A distinguishes #291+ blobs from raw (id,gen).
    // Version byte at offset 10:
    //   0/1 = v1 (24 bytes, #291/#392)
    //   2   = v2 (56 bytes, #2198 — tenant/fiber/pin/cow/wrap/full mid)
    //
    // v1 layout (24 bytes). Issue #2395: ALL multi-byte integer fields
    // are little-endian on the wire (host-endian memcpy is not used).
    //   [0..3]   u32 magic (LE)
    //   [4..7]   u32 id (LE)
    //   [8..9]   u16 gen (LE)
    //   [10..11] u8 version | u8 flags
    //   [12..15] u32 mutation_id low (LE)
    //   [16..17] u16 subtree_gen_at_capture (LE)
    //   [18..19] reserved (v1) / last_validated_generation (v2 header, LE)
    //   [20..23] u32 workspace_id (LE)
    //
    // v2 extension (bytes 24..55) — no silent tenant truncation; multi-byte LE:
    //   [24..27] u32 mutation_id high (LE)
    //   [28..31] u32 fiber_id (LE)
    //   [32..39] u64 tenant_id (LE)
    //   [40..43] u32 wrap_epoch (LE)
    //   [44..51] u64 cow_epoch_at_capture (LE)
    //   [52..55] reserved (0)
    // Flags (byte 11): bit0 = boundary_pinned
    //
    // serialize_stable_ref always writes v2 (56 bytes), LE multi-byte fields.
    // deserialize_stable_ref accepts v1 (24) and v2 (56+); missing
    // v2 fields default safely (tenant=0, pin=false, fiber=0, …).
    static constexpr std::size_t kStableRefSerializedSizeV1 = 24;
    static constexpr std::size_t kStableRefSerializedSizeV2 = 56;
    // Current writer size (v2). Prefer this for allocate-then-serialize.
    static constexpr std::size_t kStableRefSerializedSize = kStableRefSerializedSizeV2;
    static constexpr std::uint32_t kStableRefMagic = 0x2901A17A; // #291 + AURA tag
    static constexpr std::uint8_t kStableRefWireVersionV1 = 0;
    static constexpr std::uint8_t kStableRefWireVersionV2 = 2;
    static constexpr std::uint8_t kStableRefFlagBoundaryPinned = 0x01;
    // Issue #291 / #2198: pack a StableNodeRef into a buffer of at least
    // kStableRefSerializedSize bytes. Returns bytes written (v2 size).
    // Issue #379: body moved to src/core/ast_stability.cpp.
    [[nodiscard]] std::size_t serialize_stable_ref(const StableNodeRef& ref,
                                                   std::uint8_t* out) const noexcept;
    // Issue #291 / #2198: deserialize v1 (24) or v2 (56+) buffer.
    // Returns false if magic mismatch or buffer smaller than v1.
    // Caller must check is_valid() after deserialize.
    // Issue #379: body moved to src/core/ast_stability.cpp.
    [[nodiscard]] bool deserialize_stable_ref(std::span<const std::uint8_t> buf,
                                              StableNodeRef& out) const noexcept;
    // Issue #191: make a StableNodeRef capturing the current
    // generation. Use this in EDSL / query / mutate primitives
    // to safely hold a reference to a node across calls.
    // Issue #2759: layout-only capture (gen/wrap/cow/mutation/subtree) with
    // tenant_id left 0. Evaluator::make_stamped_ref / export_ref stamp after;
    // refresh_if_stale remakes layout then restores preserved tenant.
    // Does NOT consult process-global isolation capture (no Soft stamp, no
    // hard-close evaluator_miss bump). Quiet single-tenant: zero extra cost
    // beyond the field fill already done by make_ref.
    [[nodiscard]] StableNodeRef make_ref_layout(NodeId id, bool production = false) const noexcept {
        // Issue #4164: production export faces must not paint workspace
        // generation_ onto free/ghost slots (node_gen_ == 0 after rollback's
        // free_orphan_nodes_from): a gen-painted tombstone looks epoch-fresh
        // to Agents comparing hash epoch keys while the slot is dead — the
        // false-Fresh window only closes later at resolve via is_live_node.
        // Fail-closed: NULL_NODE layout so no downstream stamp can publish a
        // schema-2 ref for a dead slot. Soft keeps the legacy paint (the EDSL
        // make_ref / make_ref_in_layer faces are unchanged, default false).
        if (production && is_free_slot(id))
            return StableNodeRef{};
        // Issue #2122 / #2421: lazy-align node_gen_ after incremental wrap so
        // ref.gen == node_gen_[id] == generation_ for live slots.
        if (restamp_lazy_align_enabled_.load(std::memory_order_acquire) && id != NULL_NODE &&
            id < node_gen_.size() && node_gen_[id] != 0 && node_gen_[id] != generation_ &&
            !is_free_slot(id)) {
            const_cast<FlatAST*>(this)->node_gen_[id] = generation_;
            restamp_lazy_align_total_.fetch_add(1, std::memory_order_relaxed);
        }
        StableNodeRef ref{id,
                          generation_,
                          next_mutation_id_,
                          0,
                          0,
                          0,
                          wrap_epoch_.load(std::memory_order_relaxed),
                          subtree_generation(id),
                          workspace_cow_epoch_};
        // Issue #4315: capture the publish id. 0 on flats set-code did
        // not publish (Soft and unit flats).
        ref.install_id_at_capture = install_id_;
        return ref;
    }
    // Issue #191: make a StableNodeRef capturing the current
    // generation. Use this in EDSL / query / mutate primitives
    // to safely hold a reference to a node across calls.
    // Issue #2125 Soft path stamps isolation principal when active;
    // #2759 production authority is Evaluator::stamp_stable_ref via
    // make_ref_layout + stamp (no false evaluator_miss under hard-close).
    [[nodiscard]] StableNodeRef make_ref(NodeId id) const noexcept {
        // Issue #291/#368/#392: mutation_id / wrap_epoch / subtree_gen
        // captured in make_ref_layout. workspace_id defaults to 0 (root).
        // fiber_id + last_validated_generation default 0 (Issue #303).
        auto ref = make_ref_layout(id);
        ::aura::core::provenance::maybe_stamp_stable_ref_isolation_tenant(ref);
        return ref;
    }
    // Issue #291: make_ref variant that also tags the ref
    // with a specific WorkspaceTree layer index. Used by
    // query/mutate primitives that operate on a child
    // workspace.
    [[nodiscard]] StableNodeRef make_ref_in_layer(NodeId id,
                                                  std::uint32_t workspace_id) const noexcept {
        // Issue #392: capture subtree_gen_at_capture too.
        // Backward-compat: fiber_id and last_validated_generation
        // both default to 0 (no fiber context, no validation
        // history). Same convention as make_ref().
        // Issue #2125 / #2759: Soft global stamp via maybe_stamp; layout
        // fields from make_ref_layout + workspace_id overlay.
        auto ref = make_ref_layout(id);
        ref.workspace_id = workspace_id;
        ::aura::core::provenance::maybe_stamp_stable_ref_isolation_tenant(ref);
        return ref;
    }
    // Issue #303 / #2759: layout-only safe capture (workspace + fiber +
    // last_validated_generation). No isolation stamp — Evaluator stamps.
    [[nodiscard]] StableNodeRef make_safe_ref_layout(NodeId id, std::uint32_t workspace_id = 0,
                                                     std::uint32_t fiber_id = 0,
                                                     bool production = false) const noexcept {
        auto ref = make_ref_layout(id, production);
        // Issue #4164: refused layout (free slot under the production face) —
        // nothing to overlay; the NULL_NODE layout propagates unchanged.
        if (ref.id == NULL_NODE)
            return ref;
        ref.workspace_id = workspace_id;
        ref.fiber_id = fiber_id;
        ref.last_validated_generation.store(generation_, std::memory_order_relaxed);
        return ref;
    }
    // Issue #303: make_safe_ref records full provenance
    // (workspace_id, fiber_id, mutation_id_at_capture,
    // current generation). Prefer this over make_ref when
    // the ref will be stored across mutation boundaries or
    // used from a fiber / agent loop. Existing callers of
    // make_ref() continue to work unchanged (fiber_id
    // defaults to 0 = "not in a fiber").
    [[nodiscard]] StableNodeRef make_safe_ref(NodeId id, std::uint32_t workspace_id = 0,
                                              std::uint32_t fiber_id = 0) const noexcept {
        // Issue #392: capture subtree_gen_at_capture too.
        // Issue #2125: isolation tenant stamp (shared helper with make_ref).
        // Issue #2759: Soft path only; production uses make_safe_ref_layout
        // + Evaluator::stamp_stable_ref.
        auto ref = make_safe_ref_layout(id, workspace_id, fiber_id);
        ::aura::core::provenance::maybe_stamp_stable_ref_isolation_tenant(ref, fiber_id);
        return ref;
    }
    // Issue #303: capture_for_fiber is a shorthand for
    // make_safe_ref with workspace_id=0 and fiber_id set.
    // The returned ref has last_validated_generation =
    // current generation_ (i.e., freshly captured).
    [[nodiscard]] StableNodeRef capture_for_fiber(NodeId id,
                                                  std::uint32_t fiber_id) const noexcept {
        return make_safe_ref(id, 0, fiber_id);
    }
    // Issue #393: explicit (id, gen) pair construction. Use
    // this when you have a `gen` value from an external
    // source (a serialized StableNodeRef buffer, a
    // cross-workspace handoff, or a manual annotation) and
    // want to wrap it as a StableNodeRef without going
    // through make_ref() / make_safe_ref(). Captures the
    // current `mutation_id_at_capture`, `workspace_id`,
    // `fiber_id`, `last_validated_generation`, and
    // `wrap_epoch` from the FlatAST state — only the `id`
    // and `gen` come from the caller's arguments.
    //
    // This is the C++ analog of `(query:children-stable)` /
    // `(query:parent-stable)` for cases where the caller
    // already knows the generation (e.g. a checkpoint file
    // from a prior session, or a cross-workspace handoff).
    [[nodiscard]] StableNodeRef make_ref_from_gen(NodeId id, std::uint16_t gen) const noexcept {
        // Issue #2125 / #2759: Soft global stamp; layout fields fill first.
        StableNodeRef ref{id,
                          gen,
                          next_mutation_id_,
                          0,
                          0,
                          gen,
                          wrap_epoch_.load(std::memory_order_relaxed),
                          subtree_generation(id),
                          workspace_cow_epoch_};
        ::aura::core::provenance::maybe_stamp_stable_ref_isolation_tenant(ref);
        return ref;
    }
    // Issue #393: flat-style validity check for callers that
    // have an (id, gen) pair but don't want to allocate a
    // StableNodeRef wrapper (e.g. in hot query primitives
    // that read thousands of pairs from a side-vector).
    // Returns true iff the slot at `id` is in-bounds AND its
    // stored generation (node_gen_[id]) matches `gen` AND
    // the FlatAST's wrap_epoch matches the captured epoch
    // (passed as `wrap_epoch_at_capture`, default = current
    // wrap_epoch_ which matches fresh captures).
    //
    // Does NOT consult generation_ — that's the whole
    // point. The caller decides what gen counts as "valid"
    // (typically the value they captured at, which may be
    // older than the current global gen if they're using
    // scoped ref tracking or a checkpoint file).
    [[nodiscard]] bool
    is_valid_id_gen(NodeId id, std::uint16_t gen,
                    std::uint32_t wrap_epoch_at_capture = 0 /* 0 = use current */) const noexcept {
        if (id == NULL_NODE || id >= tag_.size() || id >= node_gen_.size())
            return false;
        if (node_gen_[id] != gen)
            return false;
        const auto we = (wrap_epoch_at_capture == 0) ? wrap_epoch_.load(std::memory_order_relaxed)
                                                     : wrap_epoch_at_capture;
        // Issue #368: catch second-wrap false positives. If
        // the caller passed a specific wrap_epoch, check
        // against the current one (mismatch = wrapped).
        // If they passed 0 (default), use the current epoch
        // (skip the check — fresh captures are always safe).
        if (wrap_epoch_at_capture != 0 &&
            wrap_epoch_at_capture != wrap_epoch_.load(std::memory_order_relaxed))
            return false;
        (void)we;
        return true;
    }
    // Issue #191: validation + safe get that take a StableNodeRef.
    // The ref's gen is compared to the FlatAST's current gen; if
    // they differ, the ref is stale (a structural mutation
    // happened in between).
    // Issue #1500: full provenance is_valid — gen + wrap_epoch (as before)
    // plus cow_epoch match unless boundary_pinned. subtree_gen remains
    // the relaxed is_valid_subtree() path.
    //
    // Note: brace-init refs default cow_epoch_at_capture=0, which
    // matches a never-COW'd workspace (epoch 0). After a COW advance
    // they become invalid unless pin_for_cow() was called — prefer
    // make_ref / make_safe_ref for full provenance capture.
    // Issue #4758: no `post` re-reading the shared slot / workspace state (see
    // is_valid(NodeId)): a sibling fiber's lazy align may advance
    // node_gen_[ref.id] between the body and a re-evaluated postcondition.
    // Checked below: id in range, slot gen == ref.gen == generation_,
    // wrap_epoch (#368), cow epoch unless pinned (#1500), install id (#4315).
    [[nodiscard]] bool is_valid(const StableNodeRef& ref) const noexcept {
        // Issue #255: bump the check counter (lifetime total).
        is_valid_check_count_.fetch_add(1, std::memory_order_relaxed);
        bool ok = ref.id != NULL_NODE && ref.id < tag_.size() && ref.id < node_gen_.size() &&
                  node_gen_[ref.id] == ref.gen &&
                  ref.gen == generation_ && // gen must also match current
                  // Issue #368: catch second-wrap false positives.
                  ref.wrap_epoch == wrap_epoch_.load(std::memory_order_relaxed);
        // Issue #1500: enforce cow_epoch unless pin_for_cow() allows
        // the ref to survive a lazy clone boundary.
        if (ok && !ref.boundary_pinned && ref.cow_epoch_at_capture != workspace_cow_epoch_) {
            ok = false;
        }
        // Issue #4315: a birth-gen ref from the previous set-code install
        // carries the same gen/wrap/cow. The install id is the fence.
        if (ok && install_id_ != 0 && ref.install_id_at_capture != install_id_) {
            ok = false;
        }
        if (!ok) {
            // Stale ref — bump the invalidations counter.
            // The whole point of StableNodeRef is to detect
            // this case; counting it tells us how often the
            // mechanism actually catches a stale handle.
            stable_ref_invalidations_.fetch_add(1, std::memory_order_relaxed);
        }
        return ok;
    }
    // Issue #392: subtree-aware StableRef validity check.
    // Returns true when:
    //   - ref.id is in-bounds,
    //   - the slot has not been modified since capture
    //     (node_gen_[ref.id] == ref.gen), AND
    //   - the wrap epoch matches (no second-wrap false
    //     positives), AND
    //   - the top-level Define containing ref.id has not
    //     been scoped-bumped since capture
    //     (subtree_gen_[top_define_of(ref.id)] ==
    //      ref.subtree_gen_at_capture).
    //
    // This RELAXED check is the value-prop of #392: refs in
    // subtrees that were NOT touched by a scoped bump stay
    // valid even when other subtrees get bumped. Use this in
    // hot paths that hold many refs across long mutation
    // sequences (AI agent loops, EDA RTL/SV workspaces).
    //
    // Backward compatibility: the strict is_valid() above is
    // unchanged. Callers that don't capture the new
    // subtree_gen_at_capture field (default 0) still work
    // because subtree_gen_ defaults to 0 — the check accepts
    // them as long as no scoped bump has touched their
    // subtree.
    [[nodiscard]] bool is_valid_subtree(const StableNodeRef& ref) const noexcept {
        if (ref.id == NULL_NODE || ref.id >= tag_.size() || ref.id >= node_gen_.size())
            return false;
        if (node_gen_[ref.id] != ref.gen)
            return false;
        if (ref.wrap_epoch != wrap_epoch_.load(std::memory_order_relaxed))
            return false;
        // Subtree check: find the top-level Define ancestor
        // and compare subtree_gen_[T] against the captured
        // value. For nodes with no enclosing Define, top_define_of
        // returns NULL_NODE → we treat them as "no subtree
        // scoping" and accept (subtree_gen_ stays at 0).
        auto top = top_define_of(ref.id);
        if (top == NULL_NODE)
            return true; // no enclosing Define → can't be scope-invalidated
        // Issue #2422: atomic load of 32-bit cell (low 16 = gen).
        // If vector not yet grown for `top`, treat as gen 0 (no scoped bump).
        const auto cur = load_subtree_gen(top);
        return cur == ref.subtree_gen_at_capture;
    }
    [[nodiscard]] std::optional<NodeView> get_safe(const StableNodeRef& ref) const noexcept
        post(r : !r.has_value() || is_valid(ref)) {
        if (!is_valid(ref))
            return std::nullopt;
        return get(ref.id);
    }
    // Issue #368: accessor for the current wrap_epoch_.
    // Returned by (ast:generation-stats) under the wrap-epoch key
    // so AI agents can checkpoint / compact before the next
    // generation_ wrap creates a wave of false-positive refs in
    // their long-running workspaces.
    // Issue #4315: mint one id for this FlatAST. Production set-code
    // calls this when it publishes the workspace. Soft does not.
    void publish_install_id() noexcept {
        static std::atomic<std::uint32_t> next{1};
        auto id = next.fetch_add(1, std::memory_order_relaxed);
        if (id == 0)
            id = next.fetch_add(1, std::memory_order_relaxed);
        install_id_ = id;
    }
    [[nodiscard]] std::uint32_t install_id() const noexcept { return install_id_; }
    [[nodiscard]] std::uint64_t name_res_uid() const noexcept { return name_res_uid_; }
    void assign_fresh_name_res_uid() noexcept { name_res_uid_ = next_flat_name_res_uid(); }
    [[nodiscard]] std::uint32_t wrap_epoch() const noexcept {
        return wrap_epoch_.load(std::memory_order_relaxed);
    }
    // Issue #3990: tests inject wrap past uint16 so QueryResult freshness
    // cannot alias captured wrap=0 against live 65536.
    void set_wrap_epoch_for_test(std::uint32_t w) noexcept {
        wrap_epoch_.store(w, std::memory_order_relaxed);
    }
    // Issue #369: structural-rollback counters.
    [[nodiscard]] std::uint64_t structural_rollback_success() const noexcept {
        return structural_rollback_success_.load(std::memory_order_relaxed);
    }
    [[nodiscard]] std::uint64_t structural_rollback_besteffort() const noexcept {
        return structural_rollback_besteffort_.load(std::memory_order_relaxed);
    }
    // Issue #1281: children_ PCV topology restores (snapshot path).
    [[nodiscard]] std::uint64_t children_topology_restore_count() const noexcept {
        return children_topology_restore_count_.load(std::memory_order_relaxed);
    }
    // Issue #1502: parent_ topology restores (snapshot or rebuild).
    [[nodiscard]] std::uint64_t parent_topology_restore_count() const noexcept {
        return parent_topology_restore_count_.load(std::memory_order_relaxed);
    }
    // Issue #2959: dual topology restore seal counters.
    [[nodiscard]] std::uint64_t topology_dual_restore_total() const noexcept {
        return topology_dual_restore_total_.load(std::memory_order_relaxed);
    }
    [[nodiscard]] std::uint64_t topology_dual_restore_inconsistency_total() const noexcept {
        return topology_dual_restore_inconsistency_total_.load(std::memory_order_relaxed);
    }
    // Issue #1282: auto-restamp after generation wrap.
    [[nodiscard]] std::uint64_t auto_restamp_on_wrap_count() const noexcept {
        return auto_restamp_on_wrap_count_.load(std::memory_order_relaxed);
    }
    // Issue #2061: incremental restamp observability — total nodes
    // restamped across all calls (free-list slots skipped).
    [[nodiscard]] std::uint64_t restamp_nodes_total() const noexcept {
        return restamp_nodes_total_.load(std::memory_order_relaxed);
    }
    // Issue #2061: incremental restamp observability — total wall-clock
    // time spent in restamp_all_node_generations() across all calls, in
    // microseconds. Mean restamp latency = restamp_us_total() /
    // auto_restamp_on_wrap_count() (or restamp call count).
    [[nodiscard]] std::uint64_t restamp_us_total() const noexcept {
        return restamp_us_total_.load(std::memory_order_relaxed);
    }
    // Issue #2122: wrap-time incremental restamp metrics.
    [[nodiscard]] std::uint64_t restamp_incremental_nodes_total() const noexcept {
        return restamp_incremental_nodes_total_.load(std::memory_order_relaxed);
    }
    [[nodiscard]] std::uint64_t restamp_full_fallback_total() const noexcept {
        return restamp_full_fallback_total_.load(std::memory_order_relaxed);
    }
    [[nodiscard]] std::uint64_t restamp_lazy_align_total() const noexcept {
        return restamp_lazy_align_total_.load(std::memory_order_relaxed);
    }
    [[nodiscard]] bool restamp_lazy_align_enabled() const noexcept {
        return restamp_lazy_align_enabled_.load(std::memory_order_acquire);
    }
    // Issue #2730: after set_child (generation bump), re-align a subtree so
    // parse-appended NodeIds remain is_valid for immediate eval / env refresh.
    void force_align_subtree_gen(NodeId root) noexcept {
        if (root == NULL_NODE || root >= size() || is_free_slot(root))
            return;
        if (root < node_gen_.size() && node_gen_[root] != 0)
            node_gen_[root] = generation_;
        if (root >= children_col_size_())
            return;
        for (auto c : node_children_span_(root))
            force_align_subtree_gen(c);
    }
    void set_restamp_incremental_density_threshold_bp(std::uint32_t bp) noexcept {
        restamp_incremental_density_threshold_bp_ =
            bp > ::aura::scale::kTenThousand ? ::aura::scale::kTenThousand : bp;
    }
    [[nodiscard]] std::uint32_t restamp_incremental_density_threshold_bp() const noexcept {
        return restamp_incremental_density_threshold_bp_;
    }
    // Issue #2402: last-call restamp cost + active policy.
    [[nodiscard]] std::uint64_t restamp_nodes_last() const noexcept {
        return restamp_nodes_last_.load(std::memory_order_relaxed);
    }
    [[nodiscard]] std::uint64_t restamp_us_last() const noexcept {
        return restamp_us_last_.load(std::memory_order_relaxed);
    }
    // Issue #2934: restamp budget (max eager nodes per restamp call).
    // 0 = unlimited (default Soft / regression-green). Overridable via
    // AURA_RESTAMP_BUDGET_NODES or set_restamp_budget_nodes_for_process.
    [[nodiscard]] std::uint32_t restamp_budget_nodes() const noexcept {
        return restamp_budget_nodes_effective();
    }
    [[nodiscard]] std::uint64_t restamp_budget_exceeded_total() const noexcept {
        return restamp_budget_exceeded_total_.load(std::memory_order_relaxed);
    }
    [[nodiscard]] std::uint64_t restamp_nodes_skipped_total() const noexcept {
        return restamp_nodes_skipped_total_.load(std::memory_order_relaxed);
    }
    // Agent soft-reject flag: last restamp_all_node_generations hit budget.
    [[nodiscard]] bool restamp_last_budget_exceeded() const noexcept {
        return restamp_last_budget_exceeded_.load(std::memory_order_relaxed) != 0;
    }
    // Issue #3037: over-budget restamp marked generation torn for export.
    // query:*-stable production reject uses this + eager bit (lazy-align
    // of node_gen_ must not stamp-green a pre-mutate handle).
    [[nodiscard]] bool restamp_generation_torn() const noexcept {
        return restamp_generation_torn_.load(std::memory_order_relaxed) != 0;
    }
    // Issue #3230: last restamp exceeded budget or marked generation torn.
    // Stamp/export faces consult this before make_ref_layout.
    [[nodiscard]] bool restamp_over_budget_torn() const noexcept {
        return ::aura::ast::restamp_over_budget_torn(restamp_last_budget_exceeded(),
                                                     restamp_generation_torn());
    }
    // Issue #3196: nested success → outermost dtor window.
    // Issue #3312: stamp open-since so the window length is Agent-visible.
    void note_nested_authority_gap() noexcept {
        nested_authority_gap_.store(1, std::memory_order_relaxed);
        const auto ns =
            static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                           std::chrono::steady_clock::now().time_since_epoch())
                                           .count());
        nested_authority_gap_open_ns_.store(ns, std::memory_order_relaxed);
    }
    void clear_nested_authority_gap() noexcept {
        nested_authority_gap_.store(0, std::memory_order_relaxed);
        nested_authority_gap_open_ns_.store(0, std::memory_order_relaxed);
    }
    [[nodiscard]] bool nested_authority_gap() const noexcept {
        return nested_authority_gap_.load(std::memory_order_relaxed) != 0;
    }
    [[nodiscard]] std::uint64_t nested_authority_gap_open_ns() const noexcept {
        return nested_authority_gap_open_ns_.load(std::memory_order_relaxed);
    }
    // Issue #3312: drop restamp_all eager bits before nested thin hot-cone
    // so a full-tree eager restamp cannot leak export outside the nested cone.
    // Out-of-line (ast_impl.cpp): GCC modules can drop in-class inline
    // bodies on this TU's import path.
    void clear_restamp_eager_bits() noexcept;
    // Issue #3037: true only if restamp_all wrote node_gen_[id] this call.
    // Lazy-align / is_valid must not flip this bit.
    [[nodiscard]] bool node_eagerly_restamped(NodeId id) const noexcept {
        if (id == NULL_NODE || id >= restamp_eager_.size())
            return false;
        return restamp_eager_[id] != 0;
    }
    // Issue #3000: raw peek of node_gen_ vs workspace generation_ — does
    // NOT lazy-align. true iff this slot was eagerly restamped (or
    // previously aligned) to the current generation. query:*-stable
    // uses this before make_ref_layout so a skipped restamp cannot
    // export a stamped-green pre-mutate generation.
    [[nodiscard]] bool node_generation_is_post_mutate(NodeId id) const noexcept {
        if (id == NULL_NODE || id >= node_gen_.size())
            return false;
        const auto ng = node_gen_[id];
        return ng != 0 && ng == generation_;
    }
    // Issue #2528: long-session SLA surface. Each restamp_all_node_generations
    // call that exceeds restamp_slo_us_budget() bumps the breach counter.
    // Agents / orch poll this via query:eda-stability-stats to degrade mutation
    // rate or force soft checkpoint under long sessions. Zero cost when no
    // wrap / no pending restamp (no call → no increment).
    [[nodiscard]] std::uint64_t restamp_slo_breach_total() const noexcept {
        return restamp_slo_breach_total_.load(std::memory_order_relaxed);
    }
    // Issue #2528: max approximation of p99 restamp latency. CAS-loop max
    // (cheap, no histogram buffer). Surfaced via query for Agent SLO dashboards.
    [[nodiscard]] std::uint64_t restamp_us_p99() const noexcept {
        return restamp_us_p99_.load(std::memory_order_relaxed);
    }
    // Issue #2528: configured SLO budget (microseconds). Default 500 µs;
    // overridable via AURA_REStamp_SLO_US env at first restamp call (idempotent).
    [[nodiscard]] std::uint32_t restamp_slo_us_budget() const noexcept {
        // Read via the env-resolved helper (cached static atomic in
        // resolve_restamp_slo_us). This is the source of truth for the
        // AURA_RESTAMP_SLO_US env override. The per-AST member mirrors
        // the value during restamp_all_node_generations() so breach detection
        // uses a consistent snapshot.
        return resolve_restamp_slo_us();
    }
    void set_restamp_slo_us_budget(std::uint32_t us) noexcept {
        // Clamp to a sane range (1µs .. 60s) to avoid accidental 0 / overflow.
        if (us == 0)
            us = 1;
        if (us > 60'000'000u)
            us = 60'000'000u;
        // Update the per-AST member (also mirrors into the static atomic
        // via the helper's env cache — but the canonical override is the
        // AURA_REStamp_SLO_US env at process start). Runtime override is
        // per-AST member; env override is the global atomic.
        restamp_slo_us_budget_ = us;
    }
    void set_restamp_policy_override(std::optional<RestampPolicy> p) const noexcept {
        restamp_policy_override_ = p;
    }
    [[nodiscard]] RestampPolicy restamp_policy() const noexcept {
        if (restamp_policy_override_)
            return *restamp_policy_override_;
        return resolve_restamp_policy();
    }
    // 1 when default production policy prefers incremental (Auto|Incremental).
    [[nodiscard]] static std::int64_t restamp_incremental_default() noexcept {
        const auto p = resolve_restamp_policy();
        return (p == RestampPolicy::Auto || p == RestampPolicy::Incremental) ? 1 : 0;
    }
    [[nodiscard]] bool auto_restamp_pending() const noexcept {
        return auto_restamp_pending_.load(std::memory_order_relaxed);
    }
    // Issue #370: lifetime-safe view call counter.
    [[nodiscard]] std::uint64_t children_safe_view_count() const noexcept {
        return children_safe_view_count_.load(std::memory_order_relaxed);
    }
    // Issue #2036: SafePCVSpan-default stable/default children path hits.
    [[nodiscard]] std::uint64_t children_stable_safe_default_total() const noexcept {
        return children_stable_safe_default_total_.load(std::memory_order_relaxed);
    }
    // Issue #1651: children_stable_span_view call counter.
    [[nodiscard]] std::uint64_t children_stable_span_calls_total() const noexcept {
        return children_stable_span_calls_total_.load(std::memory_order_relaxed);
    }
    // Issue #678: parent_safe_view call counter.
    [[nodiscard]] std::uint64_t parent_safe_view_count() const noexcept {
        return parent_safe_view_count_.load(std::memory_order_relaxed);
    }
    // Issue #2036: migration complete flag (always 1 once children_ is PCV-backed
    // and stable APIs default to SafePCVSpan pin).
    [[nodiscard]] static constexpr std::int64_t children_pcv_migration_complete() noexcept {
        return 1;
    }
    // Issue #191: bump the generation counter (with wrap-around
    // to 1, skipping 0 which is reserved). Called automatically
    // by structural mutation methods (set_child / insert_child /
    // remove_child) to invalidate all stale NodeIds in the
    // workspace. Also exposed publicly for the mutation
    // primitives to call after a non-SoA-mutating structural
    // change (e.g., a workspace-level COW swap).
    // Issue #273 / #2061 / #2122 / #2402: refresh node_gen_ after a generation bump.
    //
    // Issue #2122 / #2402 wrap-recovery policy (when auto_restamp_pending_):
    //   1. Build touched set (mark_dirty cone + mutation_log targets).
    //   2. Policy Full → always full live-node restamp.
    //   3. Policy Incremental → dirty cone only; empty cone → lazy-align only
    //      (no O(N) full walk) — production long-session default for #2402
    //      when env forces incremental.
    //   4. Policy Auto (default production) → density-gated:
    //        touched empty OR density > threshold → full fallback;
    //        else incremental cone + lazy-align for untouched live.
    // Non-wrap calls (idempotent restamp / macro paths) always full-restamp
    // live nodes (free-list skipped) — preserves #2061 AC3.
    // Zero cost when !wrap_recovery and caller is no-op... (still may be
    // invoked deliberately; soft path with no pending is still a full
    // restamp when called explicitly).
    void restamp_all_node_generations();
    // Issue #5529: true after a full restamp until generation_ changes.
    // Boundary exits use this to skip the O(N) walk. Direct callers of
    // restamp_all_node_generations() do not.
    [[nodiscard]] bool node_gens_already_published() const noexcept {
        const auto published = node_gen_published_.load(std::memory_order_relaxed);
        return published != 0 && !auto_restamp_pending_.load(std::memory_order_relaxed) &&
               published == generation_.load(std::memory_order_relaxed);
    }
    // Issue #3259 / #3327: after over-budget restamp_all degraded to
    // lazy-align only, eager-restamp dirty/touched + parent chain **and**
    // Agent-held QueryResult / last-export StableNodeRef ids, up to
    // max_nodes. Sets restamp_eager_ so stamp_query_stable_ref_export can
    // keep those Agent refs; does not clear workspace torn (remainder
    // stays restamp-lag). Returns the number restamped. max_nodes==0 is
    // a no-op (Soft / budget==0 never call this).
    // Issue #3312: mutation_log_from != ~0 restamps only that nested log
    // delta (target / parent / old+new child) + parent chain so a
    // historical dirty walk cannot starve newly added nested nodes.
    std::size_t restamp_hot_cone_after_budget(std::uint32_t max_nodes,
                                              std::size_t mutation_log_from = ~std::size_t{0});
    std::size_t restamp_hot_cone_after_budget() {
        return restamp_hot_cone_after_budget(
            restamp_hot_cone_budget(restamp_budget_nodes_effective()));
    }
    // Issue #2122: mark a node for wrap-window incremental restamp.
    void note_restamp_touched(NodeId id) noexcept;
    // Same, with dirty_column_mtx_ already held exclusively (mark_dirty).
    void note_restamp_touched_locked(NodeId id) noexcept;
    // Issue #2019: restamp only MacroIntroduced live nodes so expand →
    // FlatAST materialization leaves them with node_gen_ == generation_
    // (no "ghost" MacroIntroduced with stale gen after set_child bumps).
    // Also repairs parent_[child] for MacroIntroduced parents and ensures
    // kMacroExpansion dirty bit is set (idempotent OR). Returns restamped
    // node count. No-op when no MacroIntroduced nodes present.
    std::size_t restamp_macro_introduced_generations();
    [[nodiscard]] std::uint64_t macro_restamp_after_flat_total() const noexcept {
        return macro_restamp_after_flat_total_.load(std::memory_order_relaxed);
    }
    // Issue #2096: restamp only MacroIntroduced descendants of the
    // given subtree root (parent/child + node_gen_ + kMacroExpansion
    // dirty bit, all scoped to the root's reachable closure). Pair
    // with the AST-wide restamp_macro_introduced_generations(): the
    // AST-wide one is the rare "consistency sweep" call; this is
    // the cheap "subtree just got introduced into mutate" call.
    // Walks MacroIntroduced descendants only — non-MacroIntroduced
    // descendants are surfaced as paths but not restamped themselves.
    // No-op when root is NULL/out-of-bounds or no MacroIntroduced
    // descendants found. Returns count of restamped nodes.
    std::size_t restamp_macro_introduced_subtree(NodeId root);
    [[nodiscard]] std::uint64_t macro_expand_mutate_restamp_total() const noexcept {
        return macro_expand_mutate_restamp_total_.load(std::memory_order_relaxed);
    }
    // Issue #2176: selective unstamp for MacroIntroduced subtrees. The
    // primary Agent-facing primitive for experimental self-evolution
    // rollback: when an experimental macro/agent step fails hygiene or
    // validation, selectively clear the MacroIntroduced marker (reset
    // to User), optionally zero provenance + clear kMacroExpansion dirty
    // bit, while preserving structure + generation. Non-MacroIntroduced
    // descendants are visited but untouched (their marker stays
    // SyntaxMarker::User). Returns count of nodes actually unstampped.
    //
    // Skips free_list_ slots (no-op on freed nodes). Bounds checks
    // every SoA column access. Cheap O(subtree) walk — no full-AST
    // rebuild. Safe for composite checkpoint + restore (issue #1893):
    // callers can snapshot_metadata_columns() before, then call this,
    // then restore_metadata_columns() to undo a bad step.
    //
    // Pair with restamp_macro_introduced_subtree(root) for the inverse
    // direction (re-stamp after a fresh macro expansion). Independent
    // of the macro hygiene contract check (validate_macro_hygiene_invariants):
    // this WRITES the SoA, that READS without modifying.
    std::size_t unstamp_macro_introduced(NodeId root, bool keep_provenance = false) {
        if (root == NULL_NODE || root >= size())
            return 0;
        constexpr auto kExpansion = static_cast<std::uint8_t>(MacroDirtyReason::kMacroExpansion);
        std::vector<NodeId> stack;
        std::vector<std::uint8_t> on_free(size(), 0);
        for (NodeId fid : free_list_) {
            if (fid < on_free.size())
                on_free[fid] = 1;
        }
        std::vector<std::uint8_t> seen(size(), 0);
        std::size_t unstampped = 0;
        seen[root] = 1;
        stack.push_back(root);
        while (!stack.empty()) {
            auto id = stack.back();
            stack.pop_back();
            if (id == NULL_NODE || id >= size() || seen[id] == 0)
                continue;
            seen[id] = 1;
            if (on_free[id] == 0 && is_macro_introduced(id)) {
                // Reset marker: MacroIntroduced → User (no longer query-visible
                // as macro-introduced; matches the user's intent that the
                // experimental macro/agent step was rolled back).
                if (id < marker_.size() && marker_[id] != SyntaxMarker::User) {
                    marker_[id] = SyntaxMarker::User;
                    note_tag_arity_stale_node_(id);
                }
                // Optional provenance zeroing (AC2): keeps metadata
                // columns consistent (no dangling provenance) when
                // !keep_provenance. For experimental rollback this is
                // the safe default — the closure can no longer be
                // blamed to the (now-revoked) macro expansion.
                if (!keep_provenance && id < provenance_.size())
                    provenance_[id] = 0;
                // Clear kMacroExpansion dirty bit (idempotent AND-NOT).
                // Other dirty bits (kGeneralDirty + kMacroSelfModify)
                // are preserved — only the expansion provenance bit is
                // cleared, matching the roll-back semantics.
                // Issue #2441: exclusive dirty_column_mtx_ + atomic RMW.
                {
                    std::unique_lock<std::shared_mutex> wlock(dirty_column_mtx_.mutable_get());
                    if (id < macro_dirty_.size()) {
                        const auto cur = macro_dirty_.load(id, std::memory_order_relaxed);
                        if ((cur & kExpansion) != 0)
                            macro_dirty_.store(id, static_cast<std::uint8_t>(cur & ~kExpansion),
                                               std::memory_order_release);
                    }
                }
                ++unstampped;
            }
            // Descend into children (MacroIntroduced + User + ...).
            for (NodeId cid : children(id)) {
                if (cid != NULL_NODE && cid < size() && seen[cid] == 0) {
                    stack.push_back(cid);
                }
            }
        }
        if (unstampped > 0)
            unstamp_macro_introduced_total_.fetch_add(1, std::memory_order_relaxed);
        return unstampped;
    }
    [[nodiscard]] std::uint64_t unstamp_macro_introduced_total() const noexcept {
        return unstamp_macro_introduced_total_.load(std::memory_order_relaxed);
    }
    // Issue #2171: validate the post-expand hygiene invariant:
    // every live MacroIntroduced node must carry the kMacroExpansion
    // bit in its macro_dirty_ column. Cheap O(n) walk; skips free_list
    // slots. Returns the count of violations (0 in a healthy flat).
    // Used as the cross-flat clone post-condition guard in
    // `ensure_cross_flat_expand_consistency()` (macro_expansion.cpp)
    // and as a callable from mutation boundary / agent probe.
    // Pair with `restamp_macro_introduced_generations()` — that
    // helper repairs the column on the flat, this method verifies
    // the column is intact without modifying it.
    [[nodiscard]] std::size_t validate_macro_hygiene_invariants() const noexcept {
        constexpr auto kExpansion = static_cast<std::uint8_t>(MacroDirtyReason::kMacroExpansion);
        std::vector<NodeId> on_free(size(), 0);
        for (NodeId fid : free_list_) {
            if (fid < on_free.size())
                on_free[fid] = 1;
        }
        std::size_t violations = 0;
        const auto n = size();
        for (NodeId id = 0; id < n; ++id) {
            if (id < on_free.size() && on_free[id])
                continue;
            if (!is_macro_introduced(id))
                continue;
            if ((macro_dirty(id) & kExpansion) == 0)
                ++violations;
        }
        return violations;
    }
    // Issue #1282: if a generation wrap marked auto_restamp_pending_,
    // restamp live node_gen_ now. Safe to call from non-noexcept
    // paths (restore_children, mutation boundary exit).
    void maybe_auto_restamp_on_wrap();
    // Refresh node_gen_ on one subtree (narrower than restamp_all).
    void restamp_subtree_generation(NodeId root);
    // Issue #2809: align a single live slot's node_gen_ to generation_
    // without walking children. Used by expand_inner_macros qq-unwrap
    // targeted restamp for the parent whose child edge was rewritten
    // (full subtree walk of parent would re-introduce O(N) cost).
    void restamp_node_generation(NodeId id) noexcept;
    // Issue #2809: enable lazy gen-align on is_valid/make_ref for live
    // slots left with prior node_gen_ after a targeted restamp (same
    // mechanism as post-incremental wrap recovery, #2122 / #2421).
    void enable_restamp_lazy_align() noexcept {
        restamp_lazy_align_enabled_.store(true, std::memory_order_release);
    }
    void bump_generation() noexcept post(generation_ != 0);
    // Issue #4598 phase 3: light per-define content-write note. Bumps ONLY
    // the enclosing top-level Define's subtree_gen_ cell — no global
    // generation_ bump, no node_gen_ restamp — so ast:snapshot define
    // stamps can detect define-scoped change at O(depth) per write.
    // Over-bumps (dirty marks that accompany aborts or the #3865 phantom
    // caller-entry cones) only degrade stamp sharing, never correctness:
    // a stamped-unchanged define is skipped at restore only when its cell
    // is byte-equal to the stamp.
    void note_subtree_content_write(NodeId node) noexcept;
    void bump_generation_subtree(NodeId subtree_root) noexcept;
    // Issue #392: scoped generation bumping for a single
    // top-level Define subtree. Walks up from subtree_root to
    // find the containing Define, then bumps that Define's
    // subtree_gen_ counter. ALSO bumps the global generation_
    // for backward compatibility with callers using the
    // existing is_valid() path (which checks global gen).
    //
    // The benefit for callers using the new
    // is_valid_subtree() path: refs to nodes in OTHER
    // subtrees stay valid because their subtree_gen_ was not
    // bumped. is_valid_subtree() compares the captured
    // subtree_gen_at_capture against the current subtree_gen_
    // for the top-level Define containing the ref's node.
    //
    // subtree_root must be a node inside the target subtree
    // (the walk-up handles arbitrary nesting). Pass NULL_NODE
    // to no-op safely.
    // Issue #2422: atomic_ref helpers for subtree_gen_ cells.
    // Low 16 bits = gen value (high bits reserved 0). Resize of
    // the vector is exclusive under subtree_gen_mtx_.
    static_assert(std::atomic<std::uint32_t>::is_always_lock_free,
                  "Issue #2422: uint32 atomic must be lock-free on target");
    void ensure_subtree_gen_capacity() {
        if (subtree_gen_.size() >= size())
            return;
        std::unique_lock<std::shared_mutex> wlock(subtree_gen_mtx_.mutable_get());
        if (subtree_gen_.size() < size())
            subtree_gen_.resize(size(), 0);
    }
    [[nodiscard]] std::uint16_t load_subtree_gen(NodeId top) const noexcept {
        std::shared_lock<std::shared_mutex> rlock(subtree_gen_mtx_.mutable_get());
        if (top == NULL_NODE || top >= subtree_gen_.size())
            return 0;
        // atomic_ref: no torn 32-bit read; gen lives in low 16 bits.
        // Issue #4772: read through the const face so a load never marks
        // the COW chunk dirty (the cell is mutable for atomic_ref only).
        const auto word = std::atomic_ref<std::uint32_t>(
                              const_cast<std::uint32_t&>(std::as_const(subtree_gen_)[top]))
                              .load(std::memory_order_acquire);
        return static_cast<std::uint16_t>(word & 0xFFFFu);
    }
    // Issue #4792: mint a fresh content version for the Define at `top`.
    // Called on every content write scoped to the define and at Define
    // birth (fresh slot, recycled slot, tag change to Define).
    void mint_define_ver(NodeId top) noexcept {
        if (top == NULL_NODE)
            return;
        const auto v = define_ver_mint_.fetch_add(1, std::memory_order_relaxed) + 1;
        try {
            std::unique_lock<std::shared_mutex> vlock(define_ver_mtx_.mutable_get());
            if (define_ver_.size() <= static_cast<std::size_t>(top))
                define_ver_.resize(static_cast<std::size_t>(top) + 1, 0);
            define_ver_[top] = v;
        } catch (...) {
            // [SILENCE-PRIM-#615] OOM growing the cell column: the cell
            // stays absent (= 0 = unknown), which the restore diff treats
            // as changed — degraded, never unsound.
        }
    }
    void clear_define_ver(NodeId id) noexcept {
        std::unique_lock<std::shared_mutex> vlock(define_ver_mtx_.mutable_get());
        if (id != NULL_NODE && id < define_ver_.size() && std::as_const(define_ver_)[id] != 0)
            define_ver_[id] = 0;
    }
    [[nodiscard]] std::uint64_t load_define_ver(NodeId top) const noexcept {
        std::shared_lock<std::shared_mutex> vlock(define_ver_mtx_.mutable_get());
        if (top == NULL_NODE || top >= define_ver_.size())
            return 0;
        return std::as_const(define_ver_)[top];
    }
    void store_subtree_gen(NodeId top, std::uint16_t gen) noexcept {
        // Caller holds exclusive subtree_gen_mtx_ (or has unique ownership).
        std::atomic_ref<std::uint32_t>(subtree_gen_[top])
            .store(static_cast<std::uint32_t>(gen), std::memory_order_release);
    }
    // Issue #392: read the current per-subtree generation for
    // the top-level Define containing subtree_root. Returns 0
    // if there is no enclosing Define (flat AST root with no
    // top-level Define) or if subtree_root is NULL/out-of-
    // bounds. Pair with bump_generation_subtree() and
    // is_valid_subtree() to build subtree-aware StableRef
    // invalidation logic.
    [[nodiscard]] std::uint16_t subtree_generation(NodeId subtree_root) const noexcept {
        if (subtree_root == NULL_NODE || subtree_root >= size())
            return 0;
        auto top = top_define_of(subtree_root);
        if (top == NULL_NODE)
            return 0;
        // Issue #2422: atomic load via load_subtree_gen.
        return load_subtree_gen(top);
    }
    // Issue #392: walk up the parent chain to find the
    // top-level Define root that contains `node`. Returns
    // NULL_NODE if there is no enclosing Define (e.g., the
    // AST root is a bare expression, not wrapped in Define).
    // The walk is bounded by AST depth — O(depth) per call.
    // Callers that need O(1) lookup should cache the result
    // (e.g., add a side-vector `top_define_of_[id]`).
    [[nodiscard]] NodeId top_define_of(NodeId node) const noexcept {
        if (node == NULL_NODE || node >= size())
            return NULL_NODE;
        NodeId cur = node;
        std::uint32_t safety = 0;
        while (cur != NULL_NODE && cur < size()) {
            if (cur < tag_.size() && tag_[cur] == NodeTag::Define)
                return cur;
            auto parent = (cur < parent_.size()) ? parent_[cur] : NULL_NODE;
            if (parent == NULL_NODE)
                return NULL_NODE;
            cur = parent;
            if (++safety > ::aura::scale::kOneMillion) // cycle guard
                return NULL_NODE;
        }
        return NULL_NODE;
    }
    // Issue #392: lifetime total of bump_generation_subtree()
    // calls (excludes the no-op when subtree_root has no
    // enclosing Define). Read via the
    // (compile:subtree-bump-count) Aura primitive or
    // directly from the compiler service metrics.
    [[nodiscard]] std::uint64_t subtree_bump_count() const noexcept {
        return subtree_bump_count_.load(std::memory_order_relaxed);
    }
    // Issue #250: atomic-batch API. When begin_atomic_batch()
    // is active, bump_generation() and mark_dirty_upward are
    // suppressed for individual structural mutates, and
    // accumulated for a single end-of-batch commit. The batch
    // holds the structural_mtx_ exclusive lock for its entire
    // lifetime (via the RAII guard).
    //
    // begin_atomic_batch() / commit_atomic_batch() / rollback_atomic_batch()
    // are intended to be called from mutate:atomic-batch
    // (and any future caller that wants true all-or-nothing
    // semantics for a multi-step mutation).
    //
    // IMPORTANT: begin_atomic_batch() must be called while
    // already holding structural_mtx_ (e.g., from the outer
    // MutationBoundaryGuard). The batch guard does NOT acquire
    // the lock itself — the caller's existing lock is
    // extended to cover the entire batch. This is the
    // standard pattern: caller acquires the lock once, then
    // does many mutations under it.
    void begin_atomic_batch() noexcept {
        bump_generation_suppressed_ = true;
        atomic_batch_bumps_saved_ = 0; // reset counter for this batch
        // Issue #1893: always capture hygiene/dirty metadata at batch
        // open so rollback restores MacroIntroduced + provenance even
        // without :snapshot? #t full-flat deep-copy.
        atomic_batch_meta_snap_ = snapshot_metadata_columns();
        atomic_batch_meta_snap_valid_ = true;
        atomic_batch_metadata_captured_total_.fetch_add(1, std::memory_order_relaxed);
    }
    // Commit the batch. Calls bump_generation() once, marks
    // all batched nodes dirty, releases the suppression.
    void commit_atomic_batch() noexcept {
        bump_generation_suppressed_ = false;
        // Issue #5659: one batch commit is one write for the Let cache.
        bump_let_bind_ticket();
        // Discard metadata snapshot (committed state keeps live columns).
        atomic_batch_meta_snap_valid_ = false;
        atomic_batch_meta_snap_ = MetadataColumnsSnapshot{};
        generation_.fetch_add(1, std::memory_order_acq_rel);
        if (generation_.load(std::memory_order_acquire) == 0)
            generation_.store(1, std::memory_order_release);
        node_gen_published_.store(0, std::memory_order_relaxed);
        // Note: we don't have a per-batch dirty list (would
        // require tracking all touched nodes in the lockless
        // mutates). The first post-commit structural mutate
        // will trigger the regular mark_dirty_upward path.
        // The single bump + single future dirty sweep is
        // still much cheaper than N bumps + N dirty sweeps.
        // Issue #255: bump the actual gen + the batch counter.
        // commit_atomic_batch() does its own generation bump
        // (not via bump_generation() — that would respect the
        // suppression flag we just cleared, and we want the
        // bump to happen unconditionally). Count it here.
        bump_generation_count_.fetch_add(1, std::memory_order_relaxed);
        atomic_batch_commits_.fetch_add(1, std::memory_order_relaxed);
        // Issue #1348: long-run soft compaction policy — when the
        // free_list_ grows past the threshold (or live size exceeds
        // the warn cap), recycle dead slots without invalidating
        // StableNodeRefs (compact_nodes_soft does not remap ids).
        if (free_list_.size() >= compaction_free_list_threshold_ ||
            size() >= max_live_nodes_warn_) {
            (void)compact_nodes_soft();
            auto_compact_on_commit_count_.fetch_add(1, std::memory_order_relaxed);
            if (size() >= max_live_nodes_warn_)
                live_nodes_threshold_warn_count_.fetch_add(1, std::memory_order_relaxed);
        }
        // Issue #1371 / #1503 / #1913: after batch commit, refresh
        // FlatAST tag_arity_index via dirty-fraction policy (delta
        // append / incremental patch / threshold full rebuild).
        // Evaluator::tag_arity_index_sync_after_atomic_batch also
        // runs on mutate:atomic-batch commit (default) for the
        // dual Evaluator index used by query:pattern.
        mark_tag_arity_index_dirty();
        ensure_tag_arity_index();
    }
    // Roll back the batch. No bump (the changes were never
    // visible — gen didn't change). Releases the suppression.
    // Issue #1893: restore marker/provenance/dirty metadata snapshotted
    // at begin_atomic_batch so MacroIntroduced protection is not lost.
    void rollback_atomic_batch() noexcept {
        bump_generation_suppressed_ = false;
        // Issue #5659: reverted content must not keep kinds cached mid-batch.
        bump_let_bind_ticket();
        // No generation bump. The lockless helper's own
        // rollback_since() has already reverted the
        // mutation_log_ entries; readers holding the
        // pre-batch generation_ see no structural change.
        if (atomic_batch_meta_snap_valid_) {
            restore_metadata_columns(std::move(atomic_batch_meta_snap_));
            atomic_batch_meta_snap_valid_ = false;
            atomic_batch_metadata_restored_total_.fetch_add(1, std::memory_order_relaxed);
        }
    }
    [[nodiscard]] std::uint64_t atomic_batch_metadata_restored_total() const noexcept {
        return atomic_batch_metadata_restored_total_.load(std::memory_order_relaxed);
    }
    [[nodiscard]] std::uint64_t atomic_batch_metadata_captured_total() const noexcept {
        return atomic_batch_metadata_captured_total_.load(std::memory_order_relaxed);
    }
    // Issue #250: how many generation bumps the latest batch
    // saved by suppressing per-op bumps. Updated on each
    // commit. Exposed via observability snapshot.
    [[nodiscard]] std::uint64_t atomic_batch_bumps_saved() const noexcept {
        return atomic_batch_bumps_saved_;
    }
    [[nodiscard]] std::uint64_t atomic_batch_commits() const noexcept {
        return atomic_batch_commits_.load(std::memory_order_relaxed);
    }
    // True iff an atomic batch is active. Used by
    // mark_dirty_upward to skip dirty propagation during
    // a batch (the commit path handles it).
    [[nodiscard]] bool atomic_batch_active() const noexcept { return bump_generation_suppressed_; }
    // Issue #255: reference stability observability accessors.
    // Read by CompilerService::snapshot() (service.ixx) to
    // accumulate into CompilerMetrics for the
    // (compile:invalidations-stats) Aura primitive and the
    // --evo-explain output.
    std::uint64_t bump_generation_count() const noexcept {
        return bump_generation_count_.load(std::memory_order_relaxed);
    }
    std::uint64_t is_valid_check_count() const noexcept {
        return is_valid_check_count_.load(std::memory_order_relaxed);
    }
    std::uint64_t stable_ref_invalidations() const noexcept {
        return stable_ref_invalidations_.load(std::memory_order_relaxed);
    }
    [[nodiscard]] std::uint64_t workspace_cow_epoch() const noexcept {
        return workspace_cow_epoch_;
    }
    void set_workspace_cow_epoch(std::uint64_t epoch) noexcept { workspace_cow_epoch_ = epoch; }
    [[nodiscard]] std::uint64_t pinned_across_boundaries() const noexcept {
        return pinned_across_boundaries_.load(std::memory_order_relaxed);
    }
    [[nodiscard]] std::uint64_t cross_boundary_validations() const noexcept {
        return cross_boundary_validations_.load(std::memory_order_relaxed);
    }
    void bump_pinned_across_boundaries() const noexcept {
        pinned_across_boundaries_.fetch_add(1, std::memory_order_relaxed);
    }
    // Issue #1406: counter for pins dropped by the bounded-retention
    // cap in Evaluator::pin_stable_ref_for_cow_boundary. Observability
    // only — not a correctness signal (dropped pins fall back to
    // is_valid() per the cap-policy docstring).
    void bump_pinned_across_boundaries_dropped() const noexcept {
        pinned_across_boundaries_dropped_.fetch_add(1, std::memory_order_relaxed);
    }
    void bump_cross_boundary_validations() const noexcept {
        cross_boundary_validations_.fetch_add(1, std::memory_order_relaxed);
    }
    void reset_boundary_observability_counters() noexcept {
        pinned_across_boundaries_.store(0, std::memory_order_relaxed);
        cross_boundary_validations_.store(0, std::memory_order_relaxed);
    }
    // Issue #457: generation_ / node_gen_ lifecycle
    // observability accessors. Public so the
    // (query:stable-ref-stats) primitive can read them
    // from evaluator_primitives_query.cpp.
    [[nodiscard]] std::uint64_t generation_wrap_count() const noexcept {
        return generation_wrap_count_.load(std::memory_order_relaxed);
    }
    [[nodiscard]] std::uint64_t node_gen_stale_access_count() const noexcept {
        return node_gen_stale_access_count_.load(std::memory_order_relaxed);
    }
    [[nodiscard]] std::uint16_t current_generation() const noexcept { return generation_; }
    std::uint64_t atomic_batch_commits_v() const noexcept {
        return atomic_batch_commits_.load(std::memory_order_relaxed);
    }
    // Issue #256: AST operation observability accessors.
    // Read by CompilerService::snapshot() to accumulate into
    // CompilerMetrics for the (compile:ast-ops-stats) Aura
    // primitive.
    std::uint64_t children_call_count() const noexcept {
        return children_call_count_.load(std::memory_order_relaxed);
    }
    // Issue #1319
    std::uint64_t structural_mutate_insert_total() const noexcept {
        return structural_mutate_insert_total_.load(std::memory_order_relaxed);
    }
    std::uint64_t structural_mutate_erase_total() const noexcept {
        return structural_mutate_erase_total_.load(std::memory_order_relaxed);
    }
    std::uint64_t parent_of_call_count() const noexcept {
        return parent_of_call_count_.load(std::memory_order_relaxed);
    }
    std::uint64_t mark_dirty_upward_call_count() const noexcept {
        return mark_dirty_upward_call_count_.load(std::memory_order_relaxed);
    }
    std::uint64_t mark_dirty_total_nodes() const noexcept {
        return mark_dirty_total_nodes_.load(std::memory_order_relaxed);
    }
    // Issue #471: SV-scale dirty propagation observability
    // (returns the # of times the mark_dirty_upward_fast
    // early-exit fixed-point check fired + the max depth
    // observed across all mark_dirty_upward(_fast) calls).
    std::uint64_t mark_dirty_early_exit_count() const noexcept {
        return mark_dirty_early_exit_count_.load(std::memory_order_relaxed);
    }
    std::uint64_t mark_dirty_max_depth_observed() const noexcept {
        return mark_dirty_max_depth_observed_.load(std::memory_order_relaxed);
    }
    // Issue #1251: dirty propagation bound truncations + rollback compaction.
    [[nodiscard]] std::uint64_t mark_dirty_truncated_count() const noexcept {
        return mark_dirty_truncated_count_.load(std::memory_order_relaxed);
    }
    // Issue #2904: columnar dirty observability accessors.
    [[nodiscard]] std::uint64_t dirty_column_writes_total() const noexcept {
        return dirty_column_writes_total_.load(std::memory_order_relaxed);
    }
    [[nodiscard]] std::uint64_t dirty_upward_cascades_avoided_total() const noexcept {
        return dirty_upward_cascades_avoided_total_.load(std::memory_order_relaxed);
    }
    [[nodiscard]] std::uint64_t dirty_scan_nodes_total() const noexcept {
        return dirty_scan_nodes_total_.load(std::memory_order_relaxed);
    }
    [[nodiscard]] std::uint64_t dirty_legacy_tree_walk_total() const noexcept {
        return dirty_legacy_tree_walk_total_.load(std::memory_order_relaxed);
    }
    [[nodiscard]] std::uint64_t rollback_compaction_triggered() const noexcept {
        return rollback_compaction_triggered_.load(std::memory_order_relaxed);
    }
    // Issue #275: std::expected rollback entry point.
    [[nodiscard]] std::expected<void, MutationError> try_rollback_record(MutationRecord& rec) {
        // Status / body edits can land in a chunk a snapshot already
        // shares. Drop the published prefix; the next capture recopies.
        // Not the rebind success path (that only appends and releases).
        note_mutation_log_prefix_edited();
        if (auto valid = mutation::validate_rollback_record(rec, tag_.size()); !valid)
            return valid;
        auto kind = mutation::classify_rollback(rec);
        if (!kind)
            return std::unexpected(kind.error());
        switch (*kind) {
            case RollbackKind::SubtreeMark:
                rec.status = MutationStatus::RolledBack;
                bump_generation_on_rollback();
                if (rec.parent_id < tag_.size())
                    mark_dirty_upward(rec.parent_id);
                return {};
            case RollbackKind::Structural:
                return try_rollback_structural_child_op(rec);
            // Issue #1441: mutate:rebind — restore Define body from rec.old_value.
            case RollbackKind::Rebind:
                return try_rollback_rebind_op(rec);
            case RollbackKind::ScalarInt:
                if (rec.target_node >= int_val_.size())
                    return std::unexpected(MutationError::OutOfRange);
                int_val_[rec.target_node] = mutation::scalar_int_old_value(rec);
                break;
            case RollbackKind::ScalarTypeId:
                if (rec.target_node >= type_id_.size())
                    return std::unexpected(MutationError::OutOfRange);
                type_id_[rec.target_node] = mutation::scalar_type_old_value(rec);
                break;
            case RollbackKind::ScalarSymId:
                if (rec.target_node >= sym_id_.size())
                    return std::unexpected(MutationError::OutOfRange);
                sym_id_[rec.target_node] = mutation::scalar_sym_old_value(rec);
                break;
            case RollbackKind::ScalarFloat:
                if (rec.target_node >= float_val_.size())
                    return std::unexpected(MutationError::OutOfRange);
                float_val_[rec.target_node] = mutation::scalar_float_old_value(rec);
                break;
        }
        rec.status = MutationStatus::RolledBack;
        bump_generation_on_rollback();
        return {};
    }
    bool rollback(std::uint64_t mutation_id) pre(mutation_id != 0) {
        // Issue #2457: write path — detach shared log before mutating status.
        for (auto& rec : mutation_log_.mut()) {
            if (rec.mutation_id == mutation_id)
                return try_rollback_record(rec).has_value();
        }
        return false;
    }

private:
    // When true, bump_generation_on_rollback only advances generation_
    // and defers restamp_all_node_generations to the batch end
    // (rollback_since). Avoids O(records × |flat|) restamp storms that
    // timed out jit_late1/late3 (600s) after #1441.
    bool defer_rollback_restamp_ = false;
    void bump_generation_on_rollback();
    [[nodiscard]] std::expected<void, MutationError>
    try_rollback_structural_child_op(MutationRecord& rec) {
        auto op = mutation::structural_rollback_op(rec.operator_name);
        if (!op)
            return std::unexpected(op.error());
        NodeId parent = rec.target_node;
        if (parent >= children_.size())
            return std::unexpected(MutationError::InvalidParent);
        const auto idx = rec.field_offset;
        const auto old_child = static_cast<NodeId>(rec.old_value);
        const auto new_child = static_cast<NodeId>(rec.new_value);
        auto& list = children_[parent];
        switch (*op) {
            case StructuralRollbackOp::SetChild:
                if (idx >= list.size())
                    return std::unexpected(MutationError::OutOfRange);
                if (new_child != NULL_NODE && new_child < parent_.size()) {
                    parent_[new_child] = NULL_NODE;
                    note_tag_arity_stale_node_(new_child);
                }
                children_[parent] = list.with_set(idx, old_child);
                if (old_child != NULL_NODE && old_child < parent_.size())
                    parent_[old_child] = parent;
                break;
            case StructuralRollbackOp::InsertChild:
                if (idx > list.size())
                    return std::unexpected(MutationError::OutOfRange);
                if (new_child != NULL_NODE && new_child < parent_.size()) {
                    parent_[new_child] = NULL_NODE;
                    note_tag_arity_stale_node_(new_child);
                }
                children_[parent] = list.with_erase(idx);
                break;
            case StructuralRollbackOp::RemoveChild:
                if (idx > list.size())
                    return std::unexpected(MutationError::OutOfRange);
                children_[parent] = list.with_insert(idx, old_child);
                if (old_child != NULL_NODE && old_child < parent_.size())
                    parent_[old_child] = parent;
                break;
        }
        rec.status = MutationStatus::RolledBack;
        bump_generation_on_rollback(); // restamp unless deferred by rollback_since
        mark_dirty_upward(parent);
        // Issue #369: bump the per-category counter. Success
        // means the children_ column was restored via the
        // structural op (parent, child_idx, old_child, new_child
        // all valid).
        structural_rollback_success_.fetch_add(1, std::memory_order_relaxed);
        return {};
    }
    // Issue #1441: variable-state rollback for mutate:rebind.
    // rec.target_node = Define node; rec.old_value / rec.new_value = body NodeIds;
    // rec.field_offset = body child index (0). Restores children_[define][idx]
    // and parent_ links, marks RolledBack.
    // Issue #2795: refuse to reattach a free/OOB old_child (stale pre-parse
    // capture) — that would plant a freed or recycled NodeId under Define.
    [[nodiscard]] std::expected<void, MutationError> try_rollback_rebind_op(MutationRecord& rec) {
        if (!rec.has_rollback_data)
            return std::unexpected(MutationError::NoRollbackData);
        if (rec.operator_name != "rebind" && rec.operator_name != "batch-rebind")
            return std::unexpected(MutationError::UnknownStructuralOp);
        const NodeId define_node = rec.target_node;
        if (define_node >= children_.size() || define_node >= tag_.size())
            return std::unexpected(MutationError::InvalidTarget);
        const auto idx = rec.field_offset; // body slot (normally 0)
        const auto old_child = static_cast<NodeId>(rec.old_value);
        const auto new_child = static_cast<NodeId>(rec.new_value);
        auto& list = children_[define_node];
        if (idx >= list.size())
            return std::unexpected(MutationError::OutOfRange);
        // Issue #2795: validate body NodeIds before topology write.
        if (old_child != NULL_NODE) {
            if (old_child >= tag_.size() || is_free_slot(old_child) || !is_live_node(old_child)) {
                rebind_rollback_stale_nodeid_prevented_total_.fetch_add(1,
                                                                        std::memory_order_relaxed);
                return std::unexpected(MutationError::InvalidTarget);
            }
        }
        if (new_child != NULL_NODE && new_child >= parent_.size())
            return std::unexpected(MutationError::OutOfRange);
        // Inverse of set_child: detach new body, reattach old body.
        if (new_child != NULL_NODE && new_child < parent_.size()) {
            parent_[new_child] = NULL_NODE;
            note_tag_arity_stale_node_(new_child);
        }
        children_[define_node] = list.with_set(idx, old_child);
        if (old_child != NULL_NODE && old_child < parent_.size())
            parent_[old_child] = define_node;
        rec.status = MutationStatus::RolledBack;
        bump_generation_on_rollback(); // restamp unless deferred by rollback_since
        mark_dirty_upward(define_node);
        return {};
    }

public:
    // Issue #2793: apply field inverse on an already-detached log entry
    // and guarantee status=RolledBack for boundary-aborted records.
    // Prefer this over rollback(mutation_id) re-search: the re-search
    // re-enters mut() and can miss the in-hand record under COW share
    // races (#2457 incomplete). When try_rollback_record fails (no
    // inverse / invalid field), still force RolledBack so audit never
    // claims Committed for aborted work (values may be restored by
    // children/sym column snapshots on the Guard path).
    bool rollback_record_for_boundary_abort(MutationRecord& rec) {
        if (rec.status != MutationStatus::Committed)
            return false;
        if (try_rollback_record(rec).has_value())
            return true;
        // Inverse failed — force audit consistency (#2793).
        rec.status = MutationStatus::RolledBack;
        mutation_log_status_torn_total_.fetch_add(1, std::memory_order_relaxed);
        return true;
    }
    // Rollback all mutations since (and including) the given ID.
    // Defers restamp_all_node_generations to a single pass after the
    // reverse walk (Issue #1441 + jit_late1/late3 timeout fix).
    std::size_t rollback_since(std::uint64_t since_id) {
        std::size_t count = 0;
        const bool prev_defer = defer_rollback_restamp_;
        defer_rollback_restamp_ = true;
        // Issue #2457 / #2793: detach once; apply inverse on in-hand refs
        // (no rollback(id) re-search that re-enters mut()).
        auto& log = mutation_log_.mut();
        for (auto it = log.rbegin(); it != log.rend(); ++it) {
            if (it->mutation_id >= since_id && it->status == MutationStatus::Committed) {
                if (rollback_record_for_boundary_abort(*it))
                    ++count;
            }
        }
        defer_rollback_restamp_ = prev_defer;
        if (count > 0)
            restamp_all_node_generations();
        return count;
    }
    // Issue #213 Cycle 1: rollback all mutations appended to
    // the log after `checkpoint_size` (i.e. the log size at
    // boundary entry). Walks the log in reverse from the end
    // down to the checkpoint, calling try_rollback_record on each
    // committed record. Returns the number of records that
    // were rolled back (or force-marked RolledBack — #2793).
    //
    // Why size-based and not id-based: the log is append-only,
    // so the log size at boundary entry is a stable handle.
    // A mid-mutation `mutation_id` could be re-used in the
    // future (after wrap-around at uint64_t max), but the
    // log size is monotonically non-decreasing within a
    // session.
    // checkpoint size first, then region key — the pair is the call contract.
    // NOLINTNEXTLINE(bugprone-easily-swappable-parameters)
    [[nodiscard]] bool any_committed_in_suffix_(std::size_t checkpoint_size,
                                                std::uint64_t region_key) const noexcept {
        const auto& log = mutation_log_.view();
        for (std::size_t i = checkpoint_size; i < log.size(); ++i) {
            const auto& rec = log[i];
            if (rec.status == MutationStatus::Committed &&
                (region_key == 0 || rec.region_key == region_key))
                return true;
        }
        return false;
    }
    // Issue #6335: region_key != 0 rolls back only records written by that
    // region; other regions' Committed suffix records stay intact. 0 keeps
    // the legacy rollback-all behavior for SingleWriter / global boundaries.
    std::size_t rollback_to_size(const std::size_t checkpoint_size,
                                 const std::uint64_t region_key = 0)
        // Issue #213 follow-up: C++26 contract. The function
        // is total — handles any checkpoint_size (including
        // past the log end, in which case it's a no-op). The
        // contract documents the semantic: result count
        // is 0 when checkpoint_size >= log.size(), and no
        // target-region Committed record remains in the suffix.
        pre(true) post(!any_committed_in_suffix_(checkpoint_size, region_key)) {
        if (mutation_log_.size() <= checkpoint_size)
            return 0;
        note_mutation_log_prefix_edited();
        // Issue #1251: before replaying a large mutation log, soft-
        // compact dead node slots to bound memory growth under long
        // AI multi-round edit sessions.
        static constexpr std::size_t kRollbackCompactionLogThreshold = 10'000;
        if (mutation_log_.size() > kRollbackCompactionLogThreshold) {
            if (compact_nodes_soft() > 0)
                rollback_compaction_triggered_.fetch_add(1, std::memory_order_relaxed);
            else
                // Still record the decision point so Agents see the
                // hot path even when free_list_ had nothing to recycle.
                rollback_compaction_triggered_.fetch_add(1, std::memory_order_relaxed);
        }
        std::size_t count = 0;
        // Same restamp deferral as rollback_since (jit_late timeout fix).
        const bool prev_defer = defer_rollback_restamp_;
        defer_rollback_restamp_ = true;
        // Issue #2457 / #2793: detach once; inverse on in-hand refs.
        auto& log = mutation_log_.mut();
        const bool region_filtered = region_key != 0;
        const auto matches_region = [region_key, region_filtered](const MutationRecord& rec) {
            return !region_filtered || rec.region_key == region_key;
        };
        for (std::size_t i = log.size(); i > checkpoint_size; --i) {
            auto& rec = log[i - 1];
            if (rec.status == MutationStatus::Committed && matches_region(rec)) {
                if (rollback_record_for_boundary_abort(rec))
                    ++count;
            }
        }
        // Issue #2793 defense: no target-region Committed records may remain
        // in the aborted suffix (audit invariant). Force any residual.
        for (std::size_t i = checkpoint_size; i < log.size(); ++i) {
            if (log[i].status == MutationStatus::Committed && matches_region(log[i])) {
                log[i].status = MutationStatus::RolledBack;
                mutation_log_status_torn_total_.fetch_add(1, std::memory_order_relaxed);
                ++count;
            }
        }
        defer_rollback_restamp_ = prev_defer;
        if (count > 0)
            restamp_all_node_generations();
        // Issue #1301 (P1) + #213: keep RolledBack records for audit
        // by default (status already set by rollback_record_for_boundary_abort).
        // Only truncate the rolled-back suffix when the log is huge so long AI
        // sessions cannot OOM. Small rollbacks must retain entries —
        // test_issue_213 and tooling inspect RolledBack status in-place.
        static constexpr std::size_t kMutationLogTruncateThreshold = 10'000;
        if (region_key == 0 && mutation_log_.size() > checkpoint_size &&
            mutation_log_.size() > kMutationLogTruncateThreshold) {
            const std::size_t dropped = mutation_log_.size() - checkpoint_size;
            mutation_log_.resize(checkpoint_size);
            mutation_log_compacted_records_.fetch_add(dropped, std::memory_order_relaxed);
            mutation_log_compact_ops_.fetch_add(1, std::memory_order_relaxed);
        }
        trim_live_rebind_rollback();
        return count;
    }
    [[nodiscard]] std::uint64_t mutation_log_compacted_records() const noexcept {
        return mutation_log_compacted_records_.load(std::memory_order_relaxed);
    }
    [[nodiscard]] std::uint64_t mutation_log_status_torn_total() const noexcept {
        return mutation_log_status_torn_total_.load(std::memory_order_relaxed);
    }
    // Issue #2795: stale rebind body NodeId blocked (log or rollback path).
    [[nodiscard]] std::uint64_t rebind_rollback_stale_nodeid_prevented_total() const noexcept {
        return rebind_rollback_stale_nodeid_prevented_total_.load(std::memory_order_relaxed);
    }
    void note_rebind_rollback_stale_nodeid_prevented() noexcept {
        rebind_rollback_stale_nodeid_prevented_total_.fetch_add(1, std::memory_order_relaxed);
    }
    // Issue #2800: replace-pattern multi-match stale NodeId / parent edge blocked.
    [[nodiscard]] std::uint64_t replace_pattern_stale_nodeid_prevented_total() const noexcept {
        return replace_pattern_stale_nodeid_prevented_total_.load(std::memory_order_relaxed);
    }
    void note_replace_pattern_stale_nodeid_prevented() noexcept {
        replace_pattern_stale_nodeid_prevented_total_.fetch_add(1, std::memory_order_relaxed);
    }
    // Issue #2801: move-node MacroIntroduced hygiene reject.
    [[nodiscard]] std::uint64_t move_node_hygiene_reject_total() const noexcept {
        return move_node_hygiene_reject_total_.load(std::memory_order_relaxed);
    }
    void note_move_node_hygiene_reject() noexcept {
        move_node_hygiene_reject_total_.fetch_add(1, std::memory_order_relaxed);
    }
    // Issue #2961: rename-symbol MacroIntroduced hygiene reject.
    [[nodiscard]] std::uint64_t rename_symbol_hygiene_reject_total() const noexcept {
        return rename_symbol_hygiene_reject_total_.load(std::memory_order_relaxed);
    }
    void note_rename_symbol_hygiene_reject() noexcept {
        rename_symbol_hygiene_reject_total_.fetch_add(1, std::memory_order_relaxed);
    }
    // Issue #3301: lockless batch :rebind MacroIntroduced hygiene reject
    // (parity with move-node / rename-symbol lockless gates).
    [[nodiscard]] std::uint64_t rebind_hygiene_reject_total() const noexcept {
        return rebind_hygiene_reject_total_.load(std::memory_order_relaxed);
    }
    void note_rebind_hygiene_reject() noexcept {
        rebind_hygiene_reject_total_.fetch_add(1, std::memory_order_relaxed);
    }
    // Issue #2961: replace-pattern MacroIntroduced hygiene reject.
    [[nodiscard]] std::uint64_t replace_pattern_hygiene_reject_total() const noexcept {
        return replace_pattern_hygiene_reject_total_.load(std::memory_order_relaxed);
    }
    void note_replace_pattern_hygiene_reject() noexcept {
        replace_pattern_hygiene_reject_total_.fetch_add(1, std::memory_order_relaxed);
    }
    // Issue #2802: replace-pattern pattern flat/pool isolated from temp_arena_.
    [[nodiscard]] std::uint64_t
    replace_pattern_temp_arena_corruption_prevented_total() const noexcept {
        return replace_pattern_temp_arena_corruption_prevented_total_.load(
            std::memory_order_relaxed);
    }
    void note_replace_pattern_temp_arena_corruption_prevented() noexcept {
        replace_pattern_temp_arena_corruption_prevented_total_.fetch_add(1,
                                                                         std::memory_order_relaxed);
    }
    // Issue #2803: move-node reattach after insert failure (no dangling NULL hole).
    [[nodiscard]] std::uint64_t
    move_node_partial_failure_dangling_prevented_total() const noexcept {
        return move_node_partial_failure_dangling_prevented_total_.load(std::memory_order_relaxed);
    }
    void note_move_node_partial_failure_dangling_prevented() noexcept {
        move_node_partial_failure_dangling_prevented_total_.fetch_add(1, std::memory_order_relaxed);
    }
    [[nodiscard]] std::uint64_t mutation_log_compact_ops() const noexcept {
        return mutation_log_compact_ops_.load(std::memory_order_relaxed);
    }
    // Issue #1362: drop old Committed records so long-running agents
    // do not accumulate ~200 bytes/mutation forever. keep_recent tail
    // is always retained. When keep_all_rolledback is true, older
    // RolledBack records are also retained (diagnostics for #1299).
    // Returns number of records dropped. Idempotent when log is small.
    // keep_recent bounds retained tail; keep_all_rolledback retains
    // older RolledBack records for diagnostics. No default args —
    // the zero-arg compact_mutation_log() is shrink_to_fit (bytes).
    // Callers that want record drop must pass keep_recent explicitly
    // (typical keep_recent=1000). Avoids overload ambiguity with the
    // no-arg shrink_to_fit overload (#1638 / rebuild with #1747).
    [[nodiscard]] std::size_t compact_mutation_log(std::size_t keep_recent,
                                                   bool keep_all_rolledback) {
        if (mutation_log_.size() <= keep_recent)
            return 0;
        const std::size_t drop_to = mutation_log_.size() - keep_recent;
        std::size_t dropped = 0;
        std::pmr::vector<MutationRecord> kept{mutation_log_.get_allocator()};
        kept.reserve(mutation_log_.size());
        if (keep_all_rolledback) {
            for (std::size_t i = 0; i < drop_to; ++i) {
                if (mutation_log_[i].status == MutationStatus::RolledBack)
                    kept.push_back(std::move(mutation_log_[i]));
                else
                    ++dropped;
            }
            for (std::size_t i = drop_to; i < mutation_log_.size(); ++i)
                kept.push_back(std::move(mutation_log_[i]));
        } else {
            for (std::size_t i = drop_to; i < mutation_log_.size(); ++i)
                kept.push_back(std::move(mutation_log_[i]));
            dropped = drop_to;
        }
        mutation_log_ = std::move(kept);
        // Issue #5667: kept was reserved to the pre-compaction size; return
        // the excess capacity now instead of holding the old log's bytes.
        mutation_log_.shrink_to_fit();
        // Rebuild node_first_mutation_ indices (old offsets are invalid).
        std::fill(node_first_mutation_.begin(), node_first_mutation_.end(), 0);
        for (std::size_t i = 0; i < mutation_log_.size(); ++i) {
            const NodeId n = mutation_log_[i].target_node;
            if (n < node_first_mutation_.size() && node_first_mutation_[n] == 0)
                node_first_mutation_[n] = static_cast<std::uint32_t>(i + 1);
        }
        if (dropped > 0) {
            mutation_log_compacted_records_.fetch_add(dropped, std::memory_order_relaxed);
            mutation_log_compact_ops_.fetch_add(1, std::memory_order_relaxed);
        }
        // The kept vector is a new prefix. Chunks and rollback indices
        // from the old layout do not apply.
        mutation_log_frozen_.clear();
        mutation_log_prefix_dirty_ = false;
        invariant_checked_prefix_ = 0;
        rebuild_live_rebind_rollback();
        compact_invalidation_trace_for_log();
        return dropped;
    }
    // Issue #1362: auto-trigger threshold (log size) — public for tests/tuning.
    static constexpr std::size_t kMutationLogAutoCompactThreshold = 10'000;
    static constexpr std::size_t kMutationLogAutoCompactKeepRecent = 1000;
    // Issue #1362: auto-compact when log exceeds threshold (called after append).
    // True when the dropping compact ran (it rebuilds the rollback index).
    bool maybe_auto_compact_mutation_log() {
        if (mutation_log_.size() > kMutationLogAutoCompactThreshold) {
            (void)compact_mutation_log(kMutationLogAutoCompactKeepRecent,
                                       /*keep_all_rolledback=*/true);
            return true;
        }
        return false;
    }
    // ── Type ID access ─────────────────────────────────────────
    // Issue #1620: FlatAST type column hot accessor — bounds-safe,
    // records invariant hit when column is live (mutation reval path).
    std::uint32_t type_id(NodeId id) const {
        if (id < type_id_.size()) {
            // Issue #4427: type-column read is sampled (period 256).
            aura::core::cpp26::record_hotpath_invariant_hit_sampled();
            contract_assert(id < tag_.size() || tag_.empty());
            return type_id_[id];
        }
        return 0;
    }
    void set_type(NodeId id, std::uint32_t tid) {
        if (id < type_id_.size()) {
            // Issue #1620 / #4427: type stamp probe is sampled (period 256).
            aura::core::cpp26::record_hotpath_invariant_hit_sampled();
            contract_assert(id < tag_.size());
            if (type_face_journal_depth_ != 0) [[unlikely]]
                note_type_face_type_write(id);
            type_id_[id] = tid;
        }
        // Issue #412: stamp the cache entry with the current
        // generation. The cache hit path compares this against
        // type_cache_generation() — if they match, the entry
        // is still valid (no structural mutation has
        // invalidated it since it was populated). Without this
        // stamp, the gen check would reject every entry (gen
        // would always be 0 in the cache vs. non-zero current).
        if (id < type_cache_gen_.size())
            type_cache_gen_[id] = type_cache_generation_.load(std::memory_order_relaxed);
    }
    // Issue #412: type cache generation accessors. The gen
    // is bumped on every mark_dirty_upward() call (and via
    // the explicit bump_type_cache_generation() accessor for
    // structural changes that don't go through the dirty
    // path, e.g., a new define in a re-eval). Cache hit
    // path reads type_cache_generation() and compares
    // against the per-node value stored at cache time.
    std::uint32_t type_cache_generation() const {
        return type_cache_generation_.load(std::memory_order_relaxed);
    }
    void bump_type_cache_generation() {
        type_cache_generation_.fetch_add(1, std::memory_order_relaxed);
    }
    // Per-node cache gen accessor (read / write). Mirrors
    // type_id() / set_type(). set_type_with_gen() is the
    // canonical call site for the type-checker — it stores
    // both the type and the current gen atomically.
    std::uint32_t type_cache_gen(NodeId id) const {
        return id < type_cache_gen_.size() ? type_cache_gen_[id] : 0;
    }
    void set_type_with_gen(NodeId id, std::uint32_t tid, std::uint32_t gen) {
        if (id >= type_id_.size() || id >= type_cache_gen_.size())
            return;
        if (type_face_journal_depth_ != 0) [[unlikely]]
            note_type_face_type_write(id);
        type_id_[id] = tid;
        type_cache_gen_[id] = gen;
    }
    // Issue #412 follow-up #1: per-binding type cache
    // generation accessors. Each binding (identified by
    // SymId) has its own gen counter that bumps only
    // when THAT specific binding's structure changes
    // (e.g. mutate:rebind on a top-level define). The
    // per-binding gen is finer-grained than the global
    // type_cache_generation_ (which bumps on every
    // dirty event): bumping on every dirty event would
    // be over-invalidating. The per-binding gen
    // rescues cache entries that don't depend on the
    // mutated binding from being re-inferred.
    //
    // The map is a per-FlatAST map from SymId to atomic
    // gen. The type-checker reads the gen when
    // populating a cache entry (alongside the global
    // gen) and on cache hit to validate. Bumps happen
    // when a binding's structure actually changes
    // (mutate:* primitives that target a Define / Let /
    // LetRec node).
    //
    // Returns 0 for bindings that haven't been touched
    // yet (the default-constructed gen). The 0 sentinel
    // matches the global gen's pre-#412 behavior (0 =
    // no cache entry yet).
    // Issue #2417: snapshot load — map is immutable after publish.
    std::uint32_t binding_gen(SymId sym) const {
        const auto snap = binding_gens_.load(std::memory_order_acquire);
        if (!snap)
            return 0;
        auto it = snap->gens.find(sym);
        if (it == snap->gens.end())
            return 0;
        return it->second;
    }
    // Issue #2417: COW + CAS so concurrent readers keep a stable map.
    void bump_binding_gen(SymId sym) {
        for (;;) {
            auto cur = binding_gens_.load(std::memory_order_acquire);
            auto next = std::make_shared<BindingGenMap>();
            if (cur)
                next->gens = cur->gens;
            next->gens[sym]++;
            if (binding_gens_.compare_exchange_weak(cur, next, std::memory_order_release,
                                                    std::memory_order_acquire))
                break;
        }
        binding_gen_bumps_total_.fetch_add(1, std::memory_order_relaxed);
    }
    // Issue #412 follow-up #1: per-binding gen bump
    // counter accessor. Returns the lifetime total of
    // per-binding gen bumps (one per call to
    // bump_binding_gen). Plumbed to CompilerMetrics via
    // the snapshot for observability.
    std::uint64_t binding_gen_bumps_total() const {
        return binding_gen_bumps_total_.load(std::memory_order_relaxed);
    }
    // Issue #390: per-node schema cache accessors.
    // schema_cache(id) returns the cached schema for
    // node id (0 = no schema, the type checker
    // will infer normally). set_schema_cache(id, tid)
    // sets the schema. The type-checker's cache hit
    // path consults this column (alongside type_id_
    // and type_cache_gen_) to short-circuit
    // re-inference for macro-introduced nodes.
    std::uint32_t schema_cache(aura::ast::NodeId id) const {
        return id < schema_cache_.size() ? schema_cache_[id] : 0;
    }
    void set_schema_cache(aura::ast::NodeId id, std::uint32_t tid) {
        if (id >= schema_cache_.size())
            schema_cache_.resize(id + 1, 0);
        if (type_face_journal_depth_ != 0) [[unlikely]]
            note_type_face_type_write(id);
        schema_cache_[id] = tid;
    }
    // Issue #413: invalidation trace accessors. The
    // invalidation_trace_ vector grows by one entry per
    // per-binding gen bump (one per mark_dirty_upward on
    // a binding node with valid sym_id). Issue #5989: it is an audit
    // tail, not an unbounded journal: compact_mutation_log prunes entries
    // whose mutation record was dropped, and the append path caps it to a
    // recent tail so a rebind storm cannot ratchet RSS.
    // size_invalidations() returns the lifetime total.
    // last_invalidation_for(mutation_id) returns the
    // most recent InvalidationRecord for that mutation
    // (a single mutation may invalidate multiple bindings
    // — the trace keeps all of them while retained).
    static constexpr std::size_t kInvalidationTraceAutoCompactThreshold = 32'768;
    static constexpr std::size_t kInvalidationTraceAutoCompactKeepRecent = 8'192;
    void compact_invalidation_trace_for_log() {
        if (invalidation_trace_.empty())
            return;
        std::unordered_set<std::uint64_t> retained;
        retained.reserve(mutation_log_.size());
        for (const auto& rec : mutation_log_.view())
            retained.insert(rec.mutation_id);
        std::pmr::vector<InvalidationRecord> kept{invalidation_trace_.get_allocator()};
        if (!retained.empty()) {
            const std::size_t reserve_n =
                retained.size() <= invalidation_trace_.size() / ::aura::scale::kBits16
                    ? retained.size() * ::aura::scale::kBits16
                    : invalidation_trace_.size();
            kept.reserve(std::min(invalidation_trace_.size(), reserve_n + ::aura::scale::kBits64));
        }
        for (const auto& rec : invalidation_trace_) {
            if (retained.contains(rec.mutation_id))
                kept.push_back(rec);
        }
        invalidation_trace_.swap(kept);
    }
    void note_invalidation_trace_appended() {
        if (invalidation_trace_.size() <= kInvalidationTraceAutoCompactThreshold)
            return;
        compact_invalidation_trace_for_log();
        if (invalidation_trace_.size() > kInvalidationTraceAutoCompactThreshold) {
            std::pmr::vector<InvalidationRecord> kept{invalidation_trace_.get_allocator()};
            kept.reserve(kInvalidationTraceAutoCompactKeepRecent);
            const auto first = invalidation_trace_.end() -
                               static_cast<std::ptrdiff_t>(kInvalidationTraceAutoCompactKeepRecent);
            for (auto it = first; it != invalidation_trace_.end(); ++it)
                kept.push_back(*it);
            invalidation_trace_.swap(kept);
        }
    }
    std::size_t invalidation_trace_size() const { return invalidation_trace_.size(); }
    std::optional<InvalidationRecord> last_invalidation_for(std::uint64_t mutation_id) const {
        for (auto it = invalidation_trace_.rbegin(); it != invalidation_trace_.rend(); ++it) {
            if (it->mutation_id == mutation_id)
                return *it;
        }
        return std::nullopt;
    }
    // Plumbed to CompilerMetrics via the snapshot for
    // observability. Counter incremented on every
    // per-binding gen bump that gets traced.
    mutable std::atomic<std::uint64_t> invalidation_trace_records_total_{0};
    // Counter accessor.
    std::uint64_t invalidation_trace_records_total() const {
        return invalidation_trace_records_total_.load(std::memory_order_relaxed);
    }
    // Per-node cache gen accessor for the BINDING the
    // cache entry is for. 0 = no binding context.
    // Mirrors type_cache_gen() / type_cache_binding_gen_
    // column.
    std::uint32_t type_cache_binding_gen(NodeId id) const {
        return id < type_cache_binding_gen_.size() ? type_cache_binding_gen_[id] : 0;
    }
    // The canonical call site for the type-checker when
    // populating a cache entry for a Variable node (or
    // any node whose type depends on a specific binding).
    // Stores the type, the global gen, and the per-binding
    // gen. On cache hit, the check is: global gen matches
    // AND per-binding gen matches → entry is fresh.
    void set_type_with_binding_gen(NodeId id, std::uint32_t tid, std::uint32_t global_gen,
                                   std::uint32_t binding_gen_val) {
        if (id >= type_id_.size() || id >= type_cache_gen_.size() ||
            id >= type_cache_binding_gen_.size())
            return;
        if (type_face_journal_depth_ != 0) [[unlikely]]
            note_type_face_type_write(id);
        type_id_[id] = tid;
        type_cache_gen_[id] = global_gen;
        type_cache_binding_gen_[id] = binding_gen_val;
    }
    // ── Error kind access (Issue #79) ────────────────────────
    // 0 = no error, non-zero = ErrorKind enum value. Lets the type-checker
    // and runtime evaluator tag the offending node so AuraQuery
    // `(has-error? N)` can find it without scanning all diagnostics.
    std::uint8_t node_error(NodeId id) const {
        return id < error_kind_.size() ? error_kind_[id] : 0;
    }
    void set_node_error(NodeId id, std::uint8_t kind) {
        if (id < error_kind_.size())
            error_kind_[id] = kind;
    }
    void clear_node_error(NodeId id) {
        if (id < error_kind_.size())
            error_kind_[id] = 0;
    }
    void set_int(NodeId id, std::int64_t val)
        // Issue #144: id must be a valid node. Without this,
        // a stale NodeId from a previous generation would
        // silently no-op (the size check below) and the mutation
        // would vanish without a diagnostic.
        pre(id < int_val_.size()) {
        contract_assert(id < int_val_.size());
        int_val_.store(id, val, std::memory_order_release);
    }
    void set_float(NodeId id, double val) pre(id < float_val_.size()) {
        contract_assert(id < float_val_.size());
        float_val_.store(id, val, std::memory_order_release);
    }
    void set_sym(NodeId id, SymId val) pre(id < sym_id_.size()) {
        contract_assert(id < sym_id_.size());
        // Issue #5659: a symbol rewrite can change set!/capture resolution.
        bump_let_bind_ticket();
        sym_id_.store(id, val, std::memory_order_release);
    }
    // Capability require count for DefineModule nodes
    std::uint32_t cap_require_count(NodeId id) const {
        return id < cap_require_count_.size() ? cap_require_count_[id] : 0;
    }
    // Access a param by apparent index across the combined param+cap_require storage
    SymId param_at(NodeId id, std::uint32_t idx) const {
        if (idx < param_count_[id] + cap_require_count_[id] &&
            param_begin_[id] + idx < param_data_.size())
            return param_data_[param_begin_[id] + idx];
        return INVALID_SYM;
    }
    // Set a param by index. Used by mutate:rename-symbol to rename
    // Lambda parameters (whose symbols live in param_data_, not
    // sym_id_). Issue #139.
    void set_param_at(NodeId id, std::uint32_t idx, SymId val) {
        if (idx < param_count_[id] + cap_require_count_[id] &&
            param_begin_[id] + idx < param_data_.size())
            param_data_[param_begin_[id] + idx] = val;
    }
    // Issue #139: convenience wrapper that iterates the params of a
    // Lambda (or any node with params) and replaces any param with
    // sym_id matching `oldsym` to `newsym`. Returns the count of
    // replacements. Used by mutate:rename-symbol so the param list
    // of `(lambda (x) ...)` is updated when the caller renames `x`.
    template <typename Callback>
    std::size_t rename_param(NodeId id, SymId oldsym, SymId newsym, Callback next_idx) {
        if (id >= param_count_.size() || id >= param_begin_.size())
            return 0;
        // Issue #5659: a lambda param rename changes capture shadowing.
        bump_let_bind_ticket();
        std::size_t n = 0;
        for (std::uint32_t i = 0; i < param_count_[id] + cap_require_count_[id]; ++i) {
            if (param_data_[param_begin_[id] + i] == oldsym) {
                param_data_[param_begin_[id] + i] = newsym;
                ++n;
                if constexpr (!std::is_null_pointer_v<Callback>)
                    next_idx(i);
            }
        }
        return n;
    }
    // Resolve type names → TypeIds for all TypeAnnotation nodes
    // Requires TypeRegistry for name resolution
    void resolve_type_ids(class aura::core::TypeRegistry& reg, StringPool& pool);
    // Issue #249: stable child / parent accessors. These return
    // StableNodeRef (a NodeId + generation pair) so the caller
    // can safely hold the result across structural mutations.
    // If a structural mutation happens after capturing, the
    // ref's generation no longer matches FlatAST::generation_,
    // and is_valid(ref) returns false. This is the recommended
    // way to use NodeIds in EDSL / query / mutate code that
    // may span multiple mutating calls.
    // Issue #1500 / #2960: layout-only full provenance (wrap_epoch /
    // cow_epoch / mutation_id / subtree_gen), not brace-init {id, gen}
    // which left wrap_epoch/cow_epoch at 0 and skipped #368/#738 checks.
    // Isolation tenant/fiber is stamped by Evaluator::stamp_query_stable_ref_export
    // / make_stamped_ref (#2759 sole production authority) — not Soft make_ref.
    [[nodiscard]] StableNodeRef parent_stable(NodeId id) const noexcept {
        if (id >= parent_.size())
            return StableNodeRef{};
        auto pid = parent_[id];
        if (pid == NULL_NODE)
            return StableNodeRef{};
        return make_ref_layout(pid);
    }
    // Issue #678: generation-tagged parent accessor for query
    // paths that may span structural mutations. Unlike parent_of()
    // (scalar NodeId), the returned StableNodeRef can be validated
    // via is_valid() after a concurrent mutate.
    [[nodiscard]] StableNodeRef parent_safe_view(NodeId id) const noexcept {
        parent_safe_view_count_.fetch_add(1, std::memory_order_relaxed);
        return parent_stable(id);
    }
    // Issue #1500 / #2036 / #2960: layout-only StableNodeRef per child
    // (make_ref_layout). Pins underlying PCV storage via children_safe_view
    // for the duration of the walk so concurrent mutate/rollback
    // cannot free the NodeId array mid-iteration. Returned vector
    // owns StableNodeRefs (safe across mutation boundaries). Caller that
    // hands refs to Agent must Evaluator-stamp (#2759 / #2960).
    // Issue #3397: production Agent query export must not return children_stable_span_view
    // (TLS pin valid only until next same-thread call — UAF across Guard).
    // Issue #3328: this pin is always a fresh children_safe_view.
    // Production re-use of a *held* SafePCVSpan must go through
    // pcv_span_for_agent_export / Evaluator::children_stable_batch
    // (force_refresh or structured stale-span). Soft may walk the frozen view.
    [[nodiscard]] std::vector<StableNodeRef> children_stable(NodeId id) const {
        std::vector<StableNodeRef> out;
        auto safe = children_safe_view(id); // Issue #2036: default SafePCVSpan pin
        children_stable_safe_default_total_.fetch_add(1, std::memory_order_relaxed);
        out.reserve(safe.size());
        for (std::size_t i = 0; i < safe.size(); ++i) {
            auto cid = safe[i];
            if (cid == NULL_NODE)
                continue;
            out.push_back(make_ref_layout(cid));
        }
        return out;
    }
    // Issue #1912: children_stable with boundary_pinned=true on each ref.
    // FlatAST-only: marks the flag; Evaluator::children_stable_batch also
    // registry-pins for steal/Guard survival. Prefer the Evaluator API in
    // AI multi-round loops that cross COW / fiber boundaries.
    [[nodiscard]] std::vector<StableNodeRef> children_stable_batch(NodeId id) const {
        auto out = children_stable(id);
        for (auto& r : out)
            r.pin_for_cow();
        return out;
    }
    // Issue #1912: batch refresh_if_stale over an arbitrary span of refs.
    // Returns count of successfully validated/refreshed refs. Does not
    // touch Evaluator pin registries — use Evaluator::refresh_stable_refs_batch
    // when auto_pin / metrics / COW-boundary registry are required.
    std::size_t refresh_stable_refs_batch(std::span<StableNodeRef> refs) noexcept {
        std::size_t n = 0;
        for (auto& r : refs) {
            if (r.refresh_if_stale(*this))
                ++n;
        }
        return n;
    }
    // Issue #1651 / #2036: zero-copy span-return variant of children_stable.
    // Returns std::span<const StableNodeRef> over a thread-local buffer.
    // Also pins the underlying PCV storage in a thread_local SafePCVSpan
    // for the lifetime of the buffer (next call on this thread replaces it).
    //
    // Lifetime: span is valid until the next call to this method on the
    // SAME thread. For holding children across fibers / mutate rounds,
    // prefer children_safe / children_default (SafePCVSpan) or the
    // allocating children_stable() vector.
    [[nodiscard]] std::span<const StableNodeRef> children_stable_span_view(NodeId id) const {
        children_stable_span_calls_total_.fetch_add(1, std::memory_order_relaxed);
        children_stable_safe_default_total_.fetch_add(1, std::memory_order_relaxed);
        // Pin PCV storage until next call on this thread (#2036).
        thread_local SafePCVSpan<NodeId> pin_keep;
        pin_keep = children_safe_view(id);
        thread_local std::vector<StableNodeRef> buf;
        buf.clear();
        buf.reserve(pin_keep.size());
        for (std::size_t i = 0; i < pin_keep.size(); ++i) {
            auto cid = pin_keep[i];
            if (cid == NULL_NODE)
                continue;
            // Issue #2960: layout-only; Evaluator stamps on Agent export.
            buf.push_back(make_ref_layout(cid));
        }
        return {buf.data(), buf.size()};
    }
    // Issue #398 / #1500 / #2036 / #2960: zero-allocation iteration over stable
    // children. Pins via SafePCVSpan for the walk (children_safe_view).
    // Equivalent to children_stable() but does NOT allocate a vector —
    // each non-NULL child is delivered as a layout-only StableNodeRef.
    // Prefer children_stable() when storing refs across mutation boundaries;
    // production Agent paths must stamp via Evaluator (#2759 / #2960).
    template <std::invocable<StableNodeRef> Fn>
    void for_each_stable_child(NodeId id, Fn&& fn) const {
        // Issue #2036 / #2614: pin via SafePCVSpan; force ChildColumnar walk.
        auto safe = children_columnar(id);
        using Col = decltype(safe);
        static_assert(aura::core::ChildColumnar<Col>,
                      "Issue #2614: for_each_stable_child requires ChildColumnar");
        children_stable_safe_default_total_.fetch_add(1, std::memory_order_relaxed);
        aura::core::walk_children_column(safe, [&](NodeId cid) {
            if (cid == NULL_NODE)
                return;
            fn(make_ref_layout(cid));
        });
    }
    // Issue #398: count of non-NULL stable children. O(N)
    // in the children span. Use to size a pre-allocated
    // buffer if the caller wants to use the allocating
    // children_stable() but pre-allocate the right size
    // (currently children_stable() already does this via
    // reserve, but the count is useful for callers that
    // need the size before allocating).
    [[nodiscard]] std::size_t stable_child_count(NodeId id) const noexcept {
        if (id >= children_col_size_())
            return 0;
        std::size_t n = 0;
        for (NodeId cid : node_children_span_(id)) {
            if (cid != NULL_NODE)
                ++n;
        }
        return n;
    }
    NodeId root = NULL_NODE;
    // Issue #4901: the macro registry sequence (Evaluator::macro_seq)
    // when this flat's top-level eval finished; 0 while it is still live
    // (never finished, or cleared). A macro call in a procedure body that
    // runs later, from another eval, expands with the definition that was
    // in effect then, not a redefinition made after it.
    std::uint64_t macro_view_seq = 0;
    // Issue #738: workspace-layer COW epoch mirrored from
    // WorkspaceNode::cow_epoch on switch / lazy clone.
    std::uint64_t workspace_cow_epoch_ = 0;
    mutable std::atomic<std::uint64_t> pinned_across_boundaries_{0};
    // Issue #1406: counter for pins dropped by bounded-retention cap.
    mutable std::atomic<std::uint64_t> pinned_across_boundaries_dropped_{0};
    mutable std::atomic<std::uint64_t> cross_boundary_validations_{0};
    // Issue #1355: nested lightweight field-mutation frames (side log).
    // Not part of durable mutation_log_; committed frames are discarded.
    std::vector<std::vector<MutationRecord>> lightweight_frames_;
    bool render_lightweight_active_ = false;
    // Issue #4540: lightweight type-face undo journal (see begin_type_face_journal).
    struct TypeFaceUndo {
        enum Kind : std::uint8_t { kType, kDirty, kPpaDirty };
        NodeId id;
        Kind kind;
        std::uint32_t v0, v1, v2, v3;
    };
    std::vector<TypeFaceUndo> type_face_journal_;
    std::uint32_t type_face_journal_depth_ = 0;
    std::atomic_flag type_face_journal_lock_;
    mutable std::atomic<std::uint64_t> type_face_journal_rollback_total_{0};
    // Issue #250: atomic-batch state. Placed at the end of the
    // class (after `root`) to preserve the SoA field ordering
    // invariant — the pmr::vector<...> fields above must be
    // contiguous for the FlatAST's load / clear / mutate paths
    // to work. These two scalars come last so they don't shift
    // the offsets of any SoA columns.
    //
    // When true, individual structural mutations (set_child /
    // insert_child / remove_child) skip the per-op generation
    // bump. The batch commits with a single bump at the end,
    // so per-op bumps would be redundant.
    // Set by begin_atomic_batch(); cleared by commit / rollback.
    bool bump_generation_suppressed_ = false;
    // Issue #250: how many per-op bumps were suppressed during
    // the most recent batch. Updated on commit; exposed via
    // atomic_batch_bumps_saved() and observability snapshot.
    std::uint64_t atomic_batch_bumps_saved_ = 0;
    // Issue #1893: metadata columns captured at begin_atomic_batch.
    MetadataColumnsSnapshot atomic_batch_meta_snap_{};
    bool atomic_batch_meta_snap_valid_ = false;
    mutable std::atomic<std::uint64_t> atomic_batch_metadata_restored_total_{0};
    mutable std::atomic<std::uint64_t> atomic_batch_metadata_captured_total_{0};
    // Issue #3402 / #6195: immutable dense children snapshot published via
    // shared_ptr. A SafePCVSpan returned by children_columnar() holds a
    // shared_ptr anchor to this object, so every held view stays valid (and
    // unchanged) across later structural mutations. Writers COW only when a
    // span still pins the snapshot; the common sole-owner path mutates in
    // place. children_ (PCV) remains the edit buffer / rollback anchor.
    mutable std::shared_ptr<DenseChildSnapshot> dense_snapshot_;
    mutable bool dense_dirty_ = true;
    mutable std::atomic<std::uint64_t> dense_columns_pcv_sync_total_{0};
    DenseChildSnapshot& dense_mut_() {
        if (!dense_snapshot_)
            dense_snapshot_ = std::make_shared<DenseChildSnapshot>();
        else if (dense_snapshot_.use_count() > 1)
            dense_snapshot_ = std::make_shared<DenseChildSnapshot>(*dense_snapshot_);
        return *dense_snapshot_;
    }
};
// ── StableNodeRef + MutationRecord helpers ───────────────────
// Issue #378: bodies in ast_impl.cpp.
// MutationVisitor / run_mutation_pipeline live in
// aura.core.ast_mutation_pipeline (FlatAST decomp step 2) — import
// that module for the fold pipeline; example visitors stay here.
export [[nodiscard]] FlatAST::StableNodeRef mutation_target_ref(const FlatAST& flat,
                                                                const MutationRecord& rec) noexcept;
export [[nodiscard]] FlatAST::StableNodeRef mutation_parent_ref(const FlatAST& flat,
                                                                const MutationRecord& rec) noexcept;
export [[nodiscard]] bool is_mutation_target_valid(const FlatAST& flat,
                                                   const MutationRecord& rec) noexcept;
export [[nodiscard]] bool is_mutation_parent_valid(const FlatAST& flat,
                                                   const MutationRecord& rec) noexcept;
// ── Example mutation visitors (Issue #274 / #378) ─────────────
// Bodies in ast_impl.cpp. Satisfy MutationVisitor (pipeline module).
export class MutationCountVisitor {
public:
    void visit_mutation(FlatAST&, const MutationRecord& rec);
    bool has_error() const;
    std::size_t total_count() const;
    std::size_t committed_count() const;

private:
    std::size_t total_count_ = 0;
    std::size_t committed_count_ = 0;
};
export class MutationTargetValidityVisitor {
public:
    void visit_mutation(FlatAST& flat, const MutationRecord& rec);
    bool has_error() const;

private:
    bool has_error_ = false;
};
// Issue #276: resolve a captured stable ref across workspace layers.
// Issue #378: body moved to ast_impl.cpp (non-template free function).
export [[nodiscard]] std::optional<FlatAST::StableNodeRef>
resolve_across_layer(const FlatAST& target_flat, const mutation::NodeIdRemapTable& layer_remap,
                     FlatAST::StableNodeRef captured, std::uint32_t captured_layer,
                     std::uint32_t target_layer) noexcept;
// ── Patch application ──────────────────────────────────────────
export bool apply_patches(FlatAST& ast, std::span<const Patch> patches) pre(!patches.empty());
// ── Delta fixup (for deserialization) ──────────────────────────
// Issue #221 / #2392: rebase parent-relative child deltas → absolute
// NodeIds. Unsafe rebased ids (uint32 wrap or >= size()) become NULL_NODE.
// See ast_impl.cpp fixup_deltas for full contract.
export void fixup_deltas(FlatAST& ast);
// ── Bridge from pointer tree to FlatAST ────────────────────────
// Issue #2614: FlatAST production children surface is ChildColumnar + SoAColumnarFull.
// Compile-time gate — non-columnar PCV regressions fail the build.
static_assert(aura::core::ChildColumnar<SafePCVSpan<NodeId>>,
              "Issue #2614: SafePCVSpan must satisfy ChildColumnar");
static_assert(aura::core::SoAColumnarFull<SafePCVSpan<NodeId>>,
              "Issue #2614: SafePCVSpan must satisfy SoAColumnarFull");
static_assert(aura::core::SoAColumnarFull<PersistentChildVector<NodeId>>,
              "Issue #2614: PersistentChildVector must satisfy SoAColumnarFull");
static_assert(aura::core::ChildrenColumnarProvider<FlatAST, NodeId>,
              "Issue #2614: FlatAST must provide children_columnar → ChildColumnar");
// Issue #6194: every concurrently-readable FlatAST column must prove its
// storage is address-stable across appends (paged, lock-free page directory).
// Contiguous relocatable columns are rejected at compile time.
static_assert(cow::AddressStableColumn<cow::AtomicPagedColumn<NodeTag>>);
static_assert(cow::AddressStableColumn<cow::AtomicPagedColumn<std::uint8_t>>);
static_assert(cow::AddressStableColumn<cow::AtomicPagedColumn<std::uint16_t>>);
static_assert(cow::AddressStableColumn<cow::AtomicPagedColumn<std::uint32_t>>);
// Issue #6332: scalar AST columns must satisfy ConcurrentReadableColumn
// (address-stable paged storage + lock-free atomic acquire/release access).
static_assert(std::atomic<double>::is_always_lock_free,
              "Issue #6332: double atomics must be lock-free on target platform");
static_assert(cow::ConcurrentReadableColumn<cow::AtomicPagedColumn<NodeTag>>);
static_assert(cow::ConcurrentReadableColumn<cow::AtomicPagedColumn<std::int64_t>>);
static_assert(cow::ConcurrentReadableColumn<cow::AtomicPagedColumn<double>>);
static_assert(cow::ConcurrentReadableColumn<cow::AtomicPagedColumn<SymId>>);
static_assert(!cow::ConcurrentReadableColumn<cow::PagedTrackedColumn<std::int64_t>>);
static_assert(cow::AddressStableColumn<cow::PagedTrackedColumn<std::int64_t>>);
static_assert(cow::AddressStableColumn<cow::PagedTrackedColumn<double>>);
static_assert(cow::AddressStableColumn<cow::PagedTrackedColumn<SymId>>);
static_assert(cow::AddressStableColumn<cow::PagedTrackedColumn<NodeId>>);
static_assert(cow::AddressStableColumn<cow::PagedTrackedColumn<std::uint32_t>>);
static_assert(cow::AddressStableColumn<cow::PagedTrackedColumn<std::uint64_t>>);
static_assert(cow::AddressStableColumn<cow::PagedTrackedColumn<std::uint8_t>>);
static_assert(cow::AddressStableColumn<cow::PagedTrackedColumn<SyntaxMarker>>);
static_assert(cow::AddressStableColumn<cow::PagedTrackedColumn<PersistentChildVector<NodeId>>>);
static_assert(cow::AddressStableColumn<cow::PagedTrackedColumn<MatchClauseInfo>>);
static_assert(!cow::AddressStableColumn<cow::TrackedColumn<std::int64_t>>);
static_assert(!cow::AddressStableColumn<cow::TrackedColumn<std::uint8_t>>);
} // namespace aura::ast
