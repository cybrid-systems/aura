// ═══════════════════════════════════════════════════════════════════
// MODULE BOUNDARY (Issue #58)
// ═══════════════════════════════════════════════════════════════════
//
// aura.core.type is a C++26 module. It exports the canonical TypeTag
// and TypeId used by every other compiler subsystem. Because
// constexpr constants in a module interface are hard to share with
// traditional translation units (lib/runtime.c, JIT C++ glue), the
// rule for THIS file is:
//
//   * TypeTag + TypeId are EXPORTED and used by the rest of the
//     compiler (.ixx modules and .cpp TUs that import this module).
//   * No constants leak to lib/runtime.c. The runtime C code uses its
//     own enum and a hand-written header
//     (src/compiler/value_tags.h) to keep in sync.
//
// Why not put TypeTag in a plain .h header like value_tags.h?
// Because TypeTag is referenced by every .ixx module via `import` and
// the module-exported enum is the single source of truth. Moving it to
// a header would force every consumer to do #include <type.h>
// in addition to `import`, and would lose the module's encapsulation
// benefits (private helpers, type_id interning, etc.).
//
// If you need a TypeTag-equivalent in a non-module TU (a .cpp that
// doesn't import aura.core.type), you must hand-define the enum and
// keep the numeric values in sync with this file. See
// src/compiler/value_tags.h for an example of how that's done.
//
// Related: Issue #58 (archived: git tag docs-archive-pre-2026-06)
//
module;
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>
#include "core/transparent_string_hash.hh" // C++20 heterogeneous-lookup hash for std::unordered_map<std::string, V>

export module aura.core.type;

import std;
import aura.core.type_arena;

namespace aura::core {

// ── TypeTag ──────────────────────────────────────────────────
export enum class TypeTag : uint8_t {
    DYNAMIC = 0, // Any / 无标注
    INT,         // int64_t
    BOOL,        // bool
    STRING,      // std::string
    FLOAT,       // double
    PAIR,        // (cons ...)
    VECTOR,      // vector
    CLOSURE,     // 闭包函数
    FUNC,        // 多参数函数
    RECORD,      // 记录
    VARIANT,     // 和类型
    TYPE_VAR,    // 类型变量
    FORALL,      // 多态 ∀
    LINEAR,      // 线性所有权 M4
    VOID,        // 无返回值
    TYPE,        // 类型自身的类型
    HASH,        // hash table
    MODULE,      // 模块签名 {sym1: T1, sym2: T2, ...}
    EFFECT,      // 效果类型 !EffectName
    CAPABILITY,  // 能力集合 {FileRead, FileWrite}
};

// ── TypeId ────────────────────────────────────────────────────
export struct TypeId {
    uint32_t index = 0;      // TypeRegistry 中的索引
    uint32_t generation = 0; // 防重用/校验

    bool valid() const noexcept { return index != 0 || generation != 0; }
    auto operator<=>(const TypeId&) const = default;
};

// ── Checkpoint ────────────────────────────────────────────────
// Snapshot of the append-only registry: entries_[0, size), the
// generation, the undo-log lengths, and the entry arena's mark.
// reclaim_to() destroys everything registered after it. Used by the
// per-engine overlay (P0-3 / #5662) and by reclaim_above_prefix().
export struct Checkpoint {
    std::uint32_t size = 0;       // entries_.size()
    std::uint32_t generation = 0; // generation() at checkpoint time
    std::uint64_t reclaim_epoch = 0;
    std::uint32_t intern_log = 0;
    std::uint32_t tag_name_log = 0;
    std::uint32_t name_log = 0;
    TypeEntryArena::Mark arena{};
};

// 预定义特殊 TypeId（注册在 TypeRegistry 构造函数中）
// DYNAMIC = 0, INT = 1, BOOL = 2, STRING = 3, ...

// ── TypeInfo ──────────────────────────────────────────────────
export struct TypeInfo {
    TypeId resolved{}; // 经过推断的类型
    TypeId expected{}; // 用户标注的类型（可选）
    bool has_annotation = false;

    [[nodiscard]] bool matches() const noexcept {
        return resolved == expected || !expected.valid();
    }
};

// ── FunctionType ──────────────────────────────────────────────
export struct FuncType {
    std::vector<TypeId> args;
    TypeId ret;
    // Issue #2578 / Aether H6: true when the last param is a dotted
    // rest (lambda (a b . rest)). Call arity must be >= args.size()-1
    // (rest may be omitted as empty). Default false preserves fixed arity.
    bool variadic = false;
};

export struct ForallType {
    TypeId var;  // bound type variable
    TypeId body; // body type (usually a FuncType)
};

export struct LinearType {
    TypeId inner; // the wrapped type (e.g. Int in (Linear Int))
};

// Module type: {sym1: T1, sym2: T2, ...}
export struct ModuleType {
    std::vector<std::pair<std::string, TypeId>> members; // (name, type)
    std::vector<std::string> type_params;                // functor type param names, e.g. ["T"]
    std::vector<TypeId> type_param_vars;                 // fresh type vars for each type param
};

export struct VariantType {
    std::vector<std::pair<std::string, std::vector<TypeId>>> variants;
    // e.g. (Maybe a) = {Just: [a], Nothing: []}
    // variant name → field types
};

export struct RecordType {
    std::vector<std::pair<std::string, TypeId>> fields;
    // e.g. Person: {name: String, age: Int}
    // field name → field type
};

// Effect type: !EffectName (e.g., !IO, !FileRead)
export struct EffectType {
    std::string name;
    TypeId arg{};
};

// Capability type: {FileRead, FileWrite} — set of required effects
export struct CapabilityType {
    std::vector<std::string> effects; // 包含的 effect 名称列表
    bool is_unrestricted = false;     // true = 允许所有 effect
};

// Issue #308: hardware BitVector type metadata. Stored as a
// side-table on TypeRegistry::Entry (via the `hw_bitvec`
// optional). Width is the number of bits (e.g. 8, 16, 32, 64);
// signed is false for unsigned (uint8_t, uint16_t, ...), true
// for two's-complement signed (int8_t, int16_t, ...). The
// (compile:hw-bitvec-compatible? a b) primitive checks that two
// BitVec types have matching width + signedness; a mismatch is
// the canonical hardware bug caught at type-check time.
export struct BitVecType {
    std::uint32_t width = 0; // bit width (0 = not a hw bitvec)
    bool is_signed = false;  // false = unsigned, true = signed
};

// ── TypeRegistry ──────────────────────────────────────────────
export class TypeRegistry {
public:
    // Scratch ids live above every global index; the two spaces never
    // alias. Global ids stay below this bound (asserted on registration).
    static constexpr std::uint32_t kScratchIndexBase = 0x8000'0000u;

    TypeRegistry();
    // P0-3 overlay: reads fall through to base, local registrations use
    // scratch indices [window_base, window_base + N). The overlay must
    // not outlive the base registry.
    explicit TypeRegistry(TypeRegistry& base, std::uint32_t window_base);
    [[nodiscard]] bool is_overlay() const noexcept { return base_ != nullptr; }
    [[nodiscard]] TypeRegistry& base_registry() const noexcept { return *base_; }
    [[nodiscard]] bool is_scratch_index(std::uint32_t index) const noexcept {
        return base_ != nullptr && index >= kScratchIndexBase;
    }
    // True when the index has a live entry in this registry or its base.
    [[nodiscard]] bool contains(std::uint32_t index) const;
    // Visit every live index (base indices first, then scratch indices).
    // Callers that used `for (i < size())` over a possible overlay use
    // this instead of walking the disjoint index spaces.
    template <typename Visitor> void for_each_entry_index(Visitor&& visitor) const {
        std::shared_lock lock(type_registry_mutex_);
        if (base_ != nullptr) {
            base_->for_each_entry_index(visitor);
            for (std::uint32_t index = 0; index < entries_.size(); ++index)
                visitor(window_base_ + index);
            return;
        }
        for (std::uint32_t index = 0; index < entries_.size(); ++index)
            visitor(index);
    }
    TypeRegistry(const TypeRegistry&) = delete;
    TypeRegistry& operator=(const TypeRegistry&) = delete;
    TypeRegistry(TypeRegistry&&) = delete;
    TypeRegistry& operator=(TypeRegistry&&) = delete;
    ~TypeRegistry();

    // ── 注册 ──
    TypeId register_type(TypeTag tag, std::string name);
    void register_adt_constructors(aura::core::TypeId type_id,
                                   std::vector<std::string> constructors);
    const std::vector<std::string>* get_adt_constructors(aura::core::TypeId type_id) const;
    // Issue #2578: variadic=true for dotted-rest lambdas (a b . rest).
    TypeId register_func(std::vector<TypeId> args, TypeId ret, bool variadic = false)
        post(r : r.valid());
    TypeId register_func_named(std::vector<TypeId> args, TypeId ret, std::string name,
                               bool variadic = false);
    TypeId register_forall(TypeId var, TypeId body);
    TypeId register_linear(TypeId inner);
    TypeId register_variant(VariantType variant_type);
    // Issue #5938: a named ADT registers its structural constructor table
    // under the ADT name so diagnostics print BoolOption, not Variant{...}.
    TypeId register_named_variant(std::string name, VariantType variant_type);
    TypeId register_record(RecordType record_type);
    TypeId register_module(ModuleType module_type);
    TypeId register_effect(std::string name, TypeId arg = {});
    TypeId register_capability(std::vector<std::string> effects, bool unrestricted = false);
    TypeId make_var(std::string name = "");
    // P0-3: stable global variable for the depth-th bound forall var.
    // A registered forall q0. q0->q0 is then identical across scopes.
    TypeId canonical_bound_var(std::uint32_t depth);

    // ── 查询 ──
    TypeTag tag_of(TypeId id) const pre(id.valid());
    std::string_view name_of(TypeId id) const;
    const FuncType* func_of(TypeId id) const;
    const ForallType* forall_of(TypeId id) const;
    const LinearType* linear_of(TypeId id) const;
    // Issue #4682: true once any Linear type has been registered (monotonic,
    // conservative). Lets whole-program linear discovery skip exactly when
    // no type can be linear.
    [[nodiscard]] bool has_any_linear_type() const noexcept {
        return linear_types_registered_.load(std::memory_order_relaxed) != 0;
    }
    const ModuleType* module_of(TypeId id) const;
    const VariantType* variant_of(TypeId id) const;
    const RecordType* record_of(TypeId id) const;
    const EffectType* effect_of(TypeId id) const;
    const CapabilityType* capability_of(TypeId id) const;
    // Issue #308: hardware BitVector type accessors. The
    // (compile:hw-bitvec-*) Aura primitives use these.
    void register_hw_bitvec(TypeId type_id, std::uint32_t width, bool is_signed);
    const BitVecType* hw_bitvec_of(TypeId id) const;
    bool is_var(TypeId id) const;
    // Issue #99: was `const`, now non-const because polymorphic
    // subtyping needs to allocate a fresh type variable (alpha-rename)
    // during the check. The mutation is local to the type-variables
    // pool and doesn't affect the existing types the caller holds.
    bool is_subtype(TypeId sub, TypeId sup) const pre(sub.valid()) pre(sup.valid());

    // Structural equality by payload, not raw TypeId. Scalar leaves stay
    // false when the ids differ (nominal identity is `a == b`).
    // Issue #4409: production same-tag consistent_unify uses this.
    bool type_equals(TypeId a, TypeId b) const;

    // ── 预定义常量 ──
    // Issue #4404: generation is the live registry generation. A TypeId
    // copied before compact() keeps the old generation and fails closed
    // in tag_of / name_of / *_of. TypeId::valid() is unchanged.
    // Issue #6304: resolve a 32-bit AST/IR type index against the live
    // registry generation instead of hardcoding generation=1.
    [[nodiscard]] TypeId resolve_runtime_type_id(uint32_t index) const noexcept
        post(r : !r.valid() || r.generation == generation());

    TypeId dynamic_type() const { return TypeId{0, generation()}; }
    TypeId int_type() const { return TypeId{1, generation()}; }
    TypeId bool_type() const { return TypeId{2, generation()}; }
    TypeId string_type() const { return TypeId{3, generation()}; }
    TypeId void_type() const { return TypeId{4, generation()}; }
    TypeId type_type() const { return TypeId{5, generation()}; }

    // ── Instantiate a forall type with fresh type variables
    TypeId instantiate(TypeId forall_id, std::function<TypeId()> fresh_var);

    // ── Batch instantiate a forall chain with concrete type arguments
    // Walks the ∀ chain, replacing each bound variable with the corresponding
    // arg from args. Remaining ∀ layers (when args < forall depth) are preserved.
    // Returns the instantiated (inner) type.
    TypeId instantiate_forall(TypeId forall_id, const std::vector<TypeId>& args);

    // ── 工具 ──
    std::string format_type(TypeId id) const;
    size_t size() const {
        if (base_ != nullptr)
            return base_->entries_.size() + entries_.size();
        return entries_.size();
    }
    uint32_t generation() const {
        if (base_ != nullptr)
            return base_->next_generation_.load(std::memory_order_acquire);
        return next_generation_.load(std::memory_order_acquire);
    }

    // Issue #5533: one shared hold across infer_flat. Inner tag_of / func_of /
    // is_var nest on the fiber frame and do not lock the mutex again.
    class ReadGuard {
    public:
        explicit ReadGuard(const TypeRegistry& reg);
        ~ReadGuard();
        ReadGuard(const ReadGuard&) = delete;
        ReadGuard& operator=(const ReadGuard&) = delete;
        ReadGuard(ReadGuard&& other) noexcept
            : reg_(other.reg_)
            , base_(other.base_) {
            other.reg_ = nullptr;
            other.base_ = nullptr;
        }
        ReadGuard& operator=(ReadGuard&&) = delete;

    private:
        const TypeRegistry* reg_ = nullptr;
        // Overlay guards also hold the base's shared lock, so entry()
        // fall-through reads never race compact() or another fiber's
        // registration.
        const TypeRegistry* base_ = nullptr;
    };
    // lock_shared calls that would have taken the mutex before #5533, and
    // how many of those (plus unique-to-shared restores) actually did.
    [[nodiscard]] std::uint64_t shared_lock_attempts() const noexcept {
        return type_registry_mutex_.shared_attempts();
    }
    [[nodiscard]] std::uint64_t shared_lock_acquires() const noexcept {
        return type_registry_mutex_.shared_acquires();
    }
    // Number of entries at construction (the predefined types that
    // survive every compact() call). Used to distinguish "user types"
    // from "always-present" types in tests / diagnostics.
    static constexpr size_t kPredefinedCount = 10;

    // Lookup type by name (returns invalid TypeId if not found)
    TypeId lookup_type(std::string_view name) const;

    // Issue #385: poly metrics pointers. 3
    // std::atomic<uint64_t>* addresses plumbed
    // from CompilerService via set_poly_metrics().
    // The TypeRegistry only needs to bump these
    // counters (no other CompilerMetrics state),
    // so we avoid the cross-module dependency on
    // the CompilerMetrics struct. Null by default
    // (unit tests that construct TypeRegistry
    // directly don't need it). The lifetime of
    // the pointed-to atomics is managed by
    // CompilerMetrics (a CompilerService-owned
    // field).
    std::atomic<std::uint64_t>* poly_register_counter_ = nullptr;
    std::atomic<std::uint64_t>* poly_dedup_hits_counter_ = nullptr;
    std::atomic<std::uint64_t>* poly_instantiate_counter_ = nullptr;
    void set_poly_metrics(std::atomic<std::uint64_t>* reg, std::atomic<std::uint64_t>* dedup,
                          std::atomic<std::uint64_t>* inst) {
        poly_register_counter_ = reg;
        poly_dedup_hits_counter_ = dedup;
        poly_instantiate_counter_ = inst;
    }

    // Issue #2148: optional external counter for meet precision
    // hits (result ≠ Dynamic and a ≠ b). Plumbed from
    // CompilerMetrics::meet_precision_hit_total via
    // set_meet_precision_counter. Null by default for unit tests
    // that only read meet_precision_hit_total().
    std::atomic<std::uint64_t>* meet_precision_hit_counter_ = nullptr;
    void set_meet_precision_counter(std::atomic<std::uint64_t>* c) {
        meet_precision_hit_counter_ = c;
    }
    // Lifetime total of precise meets (also mirrors into the
    // external counter when set). Unit tests may call meet()
    // directly and read this without CompilerService.
    mutable std::atomic<std::uint64_t> meet_precision_hit_total_{0};
    std::uint64_t meet_precision_hit_total() const noexcept {
        return meet_precision_hit_total_.load(std::memory_order_relaxed);
    }

    // Issue #5662 P0-3: registry footprint. arena-bytes-used matches
    // entries_ storage; capacity is chunk capacity; intern/name are the
    // dedup indexes. Exposed through type-registry-stats.
    [[nodiscard]] std::size_t arena_bytes_used() const noexcept { return arena_.bytes_used(); }
    [[nodiscard]] std::size_t arena_capacity() const noexcept { return arena_.capacity(); }
    [[nodiscard]] std::size_t arena_chunk_count() const noexcept { return arena_.chunk_count(); }
    [[nodiscard]] std::size_t intern_size() const noexcept { return intern_.size(); }
    [[nodiscard]] std::size_t name_index_size() const noexcept { return name_to_id_.size(); }
    [[nodiscard]] std::uint64_t reclaim_epoch() const noexcept {
        return reclaim_epoch_.load(std::memory_order_relaxed);
    }
    [[nodiscard]] std::uint64_t reclaim_refused_total() const noexcept {
        return reclaim_refused_total_.load(std::memory_order_relaxed);
    }

    // Issue #4557: the InferenceEngine primitive environment, built once
    // per registry generation and shared by every later engine (opaque
    // here; aura.compiler.type_checker owns the layout). compact() bumps
    // the generation, which drops the cached TypeIds with it.
    std::shared_ptr<const void> prim_env_cache() const {
        if (base_ != nullptr) {
            std::scoped_lock lock(base_->prim_env_mu_);
            if (base_->prim_env_cache_ && base_->prim_env_gen_ == base_->generation())
                return base_->prim_env_cache_;
            return nullptr;
        }
        std::scoped_lock lock(prim_env_mu_);
        if (prim_env_cache_ && prim_env_gen_ == generation())
            return prim_env_cache_;
        return nullptr;
    }
    void set_prim_env_cache(std::shared_ptr<const void> c) {
        if (base_ != nullptr) {
            contract_assert(false);
            return;
        }
        std::scoped_lock lock(prim_env_mu_);
        prim_env_cache_ = std::move(c);
        prim_env_gen_ = generation();
    }

    // Bump the generation counter and clear all non-predefined entries.
    // After compact() returns, any TypeId with generation less than
    // generation() (i.e. type_id.generation < next_generation_) is
    // stale and must be considered invalid by callers. The 9
    // predefined types are re-registered so int_type(), string_type(),
    // etc. continue to work (but their TypeIds have the new generation).
    //
    // Returns the number of entries reclaimed.
    std::uint32_t compact();

    // Snapshot the append-only registry. reclaim_to() destroys every
    // entry registered after the checkpoint and rewinds the arena and
    // the intern/name indexes. Generations are never bumped here: the
    // registry stays append-only, and callers that need unreachable
    // ids to fail closed check the reclaim epoch instead.
    [[nodiscard]] Checkpoint checkpoint() const;
    std::uint32_t reclaim_to(const Checkpoint& checkpoint);

    // Issue #5633: remember how many entries the primitive-env cache owns.
    // reclaim_above_prefix() drops only what a later inference registered.
    // It does not bump generation: synthesize_flat_try_cache rebuilds
    // TypeId{index, 1}, and a bumped generation makes that id Dynamic, so
    // a ground mismatch fails open ("no errors") on the next job.
    void note_reusable_prefix();
    std::uint32_t reclaim_above_prefix();

    // Issue #70: is_subtype — replace the stub with real structural
    // subtyping rules. The private impl is a depth-limited helper that
    // is_subtype delegates to (avoids recursing the public method for
    // every level, keeping the depth counter consistent).
private:
    struct SubtypeState;
    bool is_subtype_impl(TypeId sub, TypeId sup, int depth, SubtypeState& state,
                         bool flipped) const;

    // Issue #67 follow-up: walk entries_ and explicitly destroy each
    // Entry's owned resources (FuncType::args, ModuleType body, etc.)
    // before letting the arena's raw bytes be freed. TypeEntryArena
    // uses placement-new on raw bytes, so its destructor only frees
    // the storage — it does not call ~Entry(), which means every
    // Entry's std::optional<...> members (and their std::vector
    // children) leak unless we destroy them here. compact() and
    // ~TypeRegistry() both invoke this.
    void destroy_all_entries() noexcept;

    // type_hash is the structural hash for the dedup intern table.
    // Equal types (type_equals) hash equal; leaves hash by tag only.
    std::uint64_t type_hash(TypeId a) const;

    // Issue #4557: dedup intern index. register_func / _forall /
    // _linear / _effect used to linear-scan entries_ (with type_equals)
    // on every call, so each InferenceEngine's primitive env cost
    // O(registry size) per registration and set-code grew ~W^2.
    // Keys are type_hash-consistent payload hashes; a lookup returns
    // the candidate indices in ascending order and the caller keeps
    // the old match predicate, so the first-registered entry still wins.
    // register_type keys on tag + name. Caller holds the unique lock.
    mutable std::mutex prim_env_mu_;
    std::shared_ptr<const void> prim_env_cache_;
    std::uint32_t prim_env_gen_ = 0;
    std::unordered_multimap<std::uint64_t, std::uint32_t> intern_;
    std::unordered_map<std::string, std::uint32_t> type_by_tag_name_;
    // Undo logs for reclaim_to(): one record per new index insertion.
    struct InternLogEntry {
        std::uint64_t key = 0;
        std::uint32_t index = 0;
    };
    struct IndexLogEntry {
        std::string key;
        std::uint32_t index = 0;
    };
    std::vector<InternLogEntry> intern_log_;
    std::vector<IndexLogEntry> tag_name_log_;
    std::vector<IndexLogEntry> name_log_;
    std::vector<std::uint32_t> intern_candidates(std::uint64_t key) const;
    template <typename Match>
    TypeId find_interned_in(const TypeRegistry& owner, std::uint64_t key, Match&& match) const;
    void intern_note(std::uint64_t key, std::uint32_t index) {
        const std::uint32_t stored = base_ != nullptr ? index - window_base_ : index;
        intern_.emplace(key, stored);
        intern_log_.push_back({key, stored});
    }
    void tag_name_note(std::string key, std::uint32_t index) {
        auto [iterator, inserted] = type_by_tag_name_.try_emplace(std::move(key), index);
        if (inserted)
            tag_name_log_.push_back({iterator->first, index});
    }
    void name_note(std::string name, TypeId type_id) {
        auto [iterator, inserted] = name_to_id_.try_emplace(std::move(name), type_id);
        if (inserted)
            name_log_.push_back({iterator->first, type_id.index});
    }
    std::uint64_t func_key(const std::vector<TypeId>& args, TypeId ret) const;
    std::uint64_t forall_key(TypeId var, TypeId body) const;
    std::uint64_t linear_key(TypeId inner) const;
    std::uint64_t effect_key(std::string_view name) const;
    // Issue #5533: module / record / variant / capability used to scan
    // entries_. Same intern table as func/forall; the old equality
    // predicate still decides the match.
    std::uint64_t module_key(const ModuleType& mt) const;
    std::uint64_t record_key(const RecordType& rt) const;
    std::uint64_t variant_key(const VariantType& vt) const;
    std::uint64_t capability_key(const std::vector<std::string>& effects, bool unrestricted) const;
    static std::string tag_name_key(TypeTag tag, std::string_view name);

public:
    // Substitute type variables in a type using the given substitution map
    // Returns a new TypeId (may register new types), does not modify original
    TypeId substitute(TypeId ty, const std::unordered_map<std::uint32_t, TypeId>& subst);

    // Collect all type variables in a type (for let-polymorphism)
    std::vector<TypeId> free_vars(TypeId id) const;

    // Issue #338 / #2148: meet (greatest lower bound /
    // intersection) and join (least upper bound / union)
    // for Occurrence Typing and/or precision.
    //
    // Finite predicate lattice (Phase A of #2148) — not full
    // structural subtyping expansion; complements is_subtype:
    //   meet(a, b) — most specific type that is a subtype of both:
    //     - a == b                    → a
    //     - either invalid            → the other
    //     - Dynamic (Any) as top      → T ∩ Any = T
    //     - a <: b / b <: a           → the more specific
    //     - type_equals / same VARIANT name → a
    //     - Int ∩ Number-ish (Dyn)    → Int
    //     - Int ∩ String / Int ∩ Float → Dynamic
    //     - else                      → Dynamic
    //   join(a, b) — least specific supertype of both:
    //     - a == b                    → a
    //     - either invalid            → the other
    //     - Dynamic as top            → T ∪ Any = Any
    //     - a <: b / b <: a           → the more general
    //     - Int ∪ Float               → Dynamic (no Number
    //                                   supertype registered)
    //     - String ∪ Int              → Dynamic
    //     - else                      → Dynamic
    //
    // Does NOT change gradual Dynamic↔X rules in
    // consistent_unify. Used by analyze_predicate_flat and/or.
    // Precise meets (result ≠ Dynamic, a ≠ b) bump
    // meet_precision_hit_total.
    TypeId meet(TypeId a, TypeId b) const;
    TypeId join(TypeId a, TypeId b) const;

private:
    struct Entry {
        TypeTag tag;
        std::string name;
        std::optional<FuncType> func;
        std::optional<ForallType> forall;
        std::optional<LinearType> linear;
        std::optional<ModuleType> module_type;
        std::optional<std::vector<std::string>> adt_constructors;
        std::optional<EffectType> effect;
        std::optional<CapabilityType> capability;
        std::optional<VariantType> variant;
        std::optional<RecordType> record;
        // Issue #308: hardware BitVector metadata. Empty
        // for non-hw types; populated by
        // TypeRegistry::register_hw_bitvec.
        std::optional<BitVecType> hw_bitvec;
    };
    TypeRegistry* base_ = nullptr;  // non-null for a scratch overlay
    std::uint32_t window_base_ = 0; // scratch index base in the overlay
    std::vector<Entry*> entries_;   // index → stable pointer into arena_
    TypeEntryArena arena_;          // bump-allocates Entry objects
    std::unordered_map<std::string, TypeId, aura::core::TransparentStringHash, std::equal_to<>>
        name_to_id_;
    // Issue #4404: compact() publishes the next generation under the
    // exclusive lock, then destroys Entry storage. Accessors that do
    // not take the lock (generation(), *_type()) load acquire so they
    // do not race that increment. Lookups load relaxed while they hold
    // the mutex.
    std::atomic<uint32_t> next_generation_{1};
    // Issue #5633: entries_.size() at the end of primitive-env init.
    // 0 means note_reusable_prefix() has not run.
    std::uint32_t reusable_prefix_ = 0;
    Checkpoint reusable_prefix_cp_{};
    std::vector<TypeId> canonical_bound_vars_;
    std::atomic<std::uint64_t> reclaim_epoch_{0};
    mutable std::atomic<std::uint64_t> reclaim_refused_total_{0};

    // Issue #1431: TypeRegistry thread-safety. InferenceEngine is
    // constructed fresh per infer_flat() call (cached InferenceEngine
    // was not adopted because the engine carries per-call bidirectional
    // state). When two fibers/threads concurrently enter type checking,
    // each constructs its own InferenceEngine and calls init_primitive_env
    // → register_effect/register_capability/etc. on the SHARED TypeRegistry
    // (passed by reference through CompilerService::eval). Without this
    // mutex, TypeEntryArena::bump_slot races and returns overlapping or
    // stale memory, surfacing as `Entry::Entry(this=0x0)` SIGSEGV.
    //
    // Issue #4404: compact() destroys entries_, so readers are not
    // lock-free. Shared readers and exclusive compact share this mutex.
    // std::shared_mutex is not recursive. register_* calls other
    // register_* / *_of while it already holds unique, so unique nests
    // by depth and a shared lock on that same hold is skipped.
    //
    // Issue #5533: a fiber that already holds shared nests further
    // shared locks on the frame (one mutex acquire per ReadGuard).
    // register_* upgrades that hold: drop shared, take unique, and the
    // last unique unlock takes shared again. A shared-only frame does
    // not pretend to hold unique.
    class TypeRegistryLock {
    public:
        TypeRegistryLock() = default;
        TypeRegistryLock(const TypeRegistryLock&) = delete;
        TypeRegistryLock& operator=(const TypeRegistryLock&) = delete;
        TypeRegistryLock(TypeRegistryLock&&) = delete;
        TypeRegistryLock& operator=(TypeRegistryLock&&) = delete;
        ~TypeRegistryLock() = default;
        void lock();
        void unlock();
        void lock_shared();
        void unlock_shared();
        // lock_shared calls that used to take the mutex, and how many
        // (plus unique-to-shared restores) actually did.
        [[nodiscard]] std::uint64_t shared_attempts() const noexcept {
            return shared_attempts_.load(std::memory_order_relaxed);
        }
        [[nodiscard]] std::uint64_t shared_acquires() const noexcept {
            return shared_acquires_.load(std::memory_order_relaxed);
        }

    private:
        std::shared_mutex mu_;
        std::atomic<std::uint64_t> shared_attempts_{0};
        std::atomic<std::uint64_t> shared_acquires_{0};
    };
    mutable TypeRegistryLock type_registry_mutex_;
    std::atomic<std::uint64_t> linear_types_registered_{0};

    [[nodiscard]] uint32_t current_generation() const noexcept {
        if (base_ != nullptr)
            return base_->next_generation_.load(std::memory_order_relaxed);
        return next_generation_.load(std::memory_order_relaxed);
    }
    [[nodiscard]] Checkpoint checkpoint_unlocked() const;
    std::uint32_t reclaim_to_unlocked(const Checkpoint& checkpoint);
    struct Entry;
    [[nodiscard]] Entry* entry_unlocked(std::uint32_t index) noexcept;
    [[nodiscard]] const Entry* entry_unlocked(std::uint32_t index) const noexcept;
    [[nodiscard]] std::uint32_t next_index_unlocked() const noexcept {
        if (base_ != nullptr)
            return window_base_ + static_cast<std::uint32_t>(entries_.size());
        return static_cast<std::uint32_t>(entries_.size());
    }
    // Unique lock on this registry; for overlays also holds base_ shared first
    // (same base_ -> overlay lock order as ReadGuard) so base_ reads/intern
    // lookups never race concurrent reclaim_above_prefix() or compact().
    class WriteGuard {
    public:
        explicit WriteGuard(const TypeRegistry& reg);
        ~WriteGuard();
        WriteGuard(const WriteGuard&) = delete;
        WriteGuard& operator=(const WriteGuard&) = delete;
        WriteGuard(WriteGuard&&) = delete;
        WriteGuard& operator=(WriteGuard&&) = delete;

    private:
        const TypeRegistry* reg_ = nullptr;
        const TypeRegistry* base_ = nullptr;
    };
    // Caller holds shared or unique on type_registry_mutex_ (and base_ when overlay).
    [[nodiscard]] const Entry* current_entry_unlocked(TypeId id) const noexcept {
        if (id.generation != current_generation())
            return nullptr;
        return entry_unlocked(id.index);
    }
    [[nodiscard]] bool id_current(TypeId id) const noexcept {
        return current_entry_unlocked(id) != nullptr;
    }
};

} // namespace aura::core
