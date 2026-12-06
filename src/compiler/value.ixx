// ═══════════════════════════════════════════════════════════════════
// MODULE BOUNDARY (Issue #58)
// ═══════════════════════════════════════════════════════════════════
//
// value.ixx is a `module;` followed by `#include "value_tags.h"`.
// The header carries the tag/bias constants and the RefType ids that
// are shared with lib/runtime.c (a traditional .c file that has no
// knowledge of C++26 modules). Those constants are intentionally NOT
// `export`ed from this module — they are implementation details of
// the tagged-value encoding.

// Re-export is_truthy from aura::compiler::evaluator_pure for
// the legacy types::is_truthy callers in evaluator partition TUs.
// (Issue #146 Phase 3: is_truthy moved to the pure module.)
// export import aura.compiler.evaluator_pure;  // REMOVED: caused
// circular import (evaluator_pure → value → evaluator_pure).
//
// What's EXPORTED from this module:
//   * EvalValue struct and its operator== / operator<=>
//   * make_int / make_float / make_string / make_* helpers
//   * is_int / is_float / is_string / is_* inspectors
//   * as_int / as_string / as_* accessors
//
// What must be accessed via value_tags.h (NOT the module interface):
//   * boxed float/string helpers (lib/aura_value_abi.h, #4502)
//   * make_string_raw, make_ref         (low-level encoders)
//   * is_fixnum, is_ref, is_special     (bit-pattern inspectors)
//   * RefPair / RefClosure / ...        (RefType ids)
//
// Why this split? If we `export` the encoding constants, every .cpp that
// imports this module gets a constexpr std::int64_t. The header
// path is cheaper for lib/runtime.c, JIT runtime C++, and any
// non-module consumer.
//
// Related: Issue #58 (archived: git tag docs-archive-pre-2026-06)
//
module;
#include <compare>
#include <cstddef>
#include <cstdint>
#include <format>
#include <limits>
#include <string>
#include <vector>
#include <contracts>
#include "value_tags.h"
#include "core/cpp26_contract_stats.h"
export module aura.compiler.value;
import std;

namespace aura::compiler::types {

// ═══════════════════════════════════════════════════════════
// Unified tagged value representation (matches AOT runtime tagging)
// ═══════════════════════════════════════════════════════════
//
// Bit encoding is defined in value_tags.h. See the header for the
// rationale on why these constants live in a traditional header
// instead of being `export`ed from this module (issue #58).
//
//   bits 0-1: TAG
//     00 = Fixnum (signed integer, value >> 1)
//     01 = Ref    (pool-indexed heap type)
//     11 = Special (#f=3, #t=7, void=11)
//
//   Ref sub-type (bits 2-5, 4 bits = 16 types): see value_tags.h
//   Ref bit layout: (pool_index << 6) | (type << 2) | 1
//
//   Float: ImmKind 8, payload = runtime pool index (#4502)
//   String: ImmKind 9, payload = runtime pool index (#4502)
//
// ═══════════════════════════════════════════════════════════

// The universal runtime value — a single int64_t with pointer tagging
export struct EvalValue {
    std::int64_t val = 0;

    constexpr EvalValue() noexcept
        : val(0) {}
    constexpr explicit EvalValue(std::int64_t v) noexcept
        : val(v) {}

    constexpr bool operator==(const EvalValue& o) const noexcept = default;
    constexpr auto operator<=>(const EvalValue& o) const noexcept = default;

    explicit operator bool() const = delete; // prevent implicit boolean conversion
    explicit operator std::int64_t() const noexcept { return val; }
};

// ── Float helpers (extern "C" runtime functions) ──────
// These are provided by lib/runtime.c
extern "C" {
std::int64_t aura_alloc_float(double d);
double aura_float_ref(std::int64_t val);
}

// ── make_* / is_* / as_* helpers ──────────────────────
// All keep the same signature as before — this is a transparent refactor.

export inline EvalValue make_int(std::int64_t v) noexcept {
    // Issue #1519 / #2142: fixnum must fit after << kFixnumShift.
    constexpr auto kMin = std::numeric_limits<std::int64_t>::min() >> kFixnumShift;
    constexpr auto kMax = std::numeric_limits<std::int64_t>::max() >> kFixnumShift;
    AURA_HOT_CONTRACT(v >= kMin && v <= kMax);
    return EvalValue(v << kFixnumShift); // fixnum encoding (#907)
}
// Issue #2259 / #2616: pure low2/range tag test — no atomics on the hot path.
// Cold Agent full classify: classify_eval_value_tag() (never on eval_flat/IR/apply).
export inline bool is_int(const EvalValue& v) noexcept {
    return is_fixnum_hot(v.val);
}
export inline std::int64_t as_int(const EvalValue& v) noexcept {
    // Issue #571 / #1622 / #2142 / #2259. Issue #3770: one hot contract per
    // unbox (is_fixnum_hot already requires bit0 clear). Pack: no stacked CHECK.
    AURA_HOT_CONTRACT(is_int(v));
    note_value_tag_hot_path();
    return v.val >> kFixnumShift;
}

// Issue #4462 / #4482: make_int's contract is [INT64_MIN>>1, INT64_MAX>>1]
// and every even raw value is a fixnum, so the range is the symmetric
// [-2^62, 2^62-1]. This predicate does not allocate.
export inline constexpr bool fits_fixnum(std::int64_t v) noexcept {
    constexpr auto kMin = std::numeric_limits<std::int64_t>::min() >> kFixnumShift;
    constexpr auto kMax = std::numeric_limits<std::int64_t>::max() >> kFixnumShift;
    if (v < kMin || v > kMax)
        return false;
    // Issue #4482: every even int64 is a fixnum, so the range check is
    // the whole story ([-2^62, 2^62-1], symmetric).
    return true;
}

static_assert(fits_fixnum(0));
static_assert(fits_fixnum(std::numeric_limits<std::int64_t>::max() >> kFixnumShift));
static_assert(!fits_fixnum((std::numeric_limits<std::int64_t>::max() >> kFixnumShift) + 1));
static_assert(fits_fixnum(std::numeric_limits<std::int64_t>::min() >> kFixnumShift)); // #4482
static_assert(fits_fixnum(-4999999999999999LL));
static_assert(fits_fixnum(-5000000000000000LL)); // #4482
static_assert(fits_fixnum(-4611686018427387903LL));

export inline EvalValue make_bool(bool v) noexcept {
    AURA_HOT_RECORD();                                  // Issue #1519 / #2142
    return EvalValue(v ? kSpecialTrue : kSpecialFalse); // #902
}
export inline bool is_bool(const EvalValue& v) noexcept {
    // #2259: pure Special low2 + exact sentinel (no classify atomics).
    return is_special_hot(v.val) && (v.val == kSpecialFalse || v.val == kSpecialTrue);
}
export inline bool as_bool(const EvalValue& v) noexcept {
    AURA_HOT_CONTRACT(is_bool(v)); // Issue #1519 / #2142 / #2259
    note_value_tag_hot_path();
    return v.val == kSpecialTrue;
}

export inline EvalValue make_void() noexcept {
    return EvalValue(kSpecialVoid); // #902
}
export inline bool is_void(const EvalValue& v) noexcept {
    return is_special_hot(v.val) && v.val == kSpecialVoid;
}
// #4502 step 4: the unspecified value ((if #f #f), when/unless miss).
// Distinct from '() / void: null? is #f, displays as #<unspecified>.
export inline EvalValue make_unspecified() noexcept {
    return EvalValue(kSpecialUnspecified);
}
export inline bool is_unspecified(const EvalValue& v) noexcept {
    return v.val == kSpecialUnspecified;
}

export inline EvalValue make_float(double d) {
    return EvalValue(aura_alloc_float(d)); // ImmKind float (#4502)
}

// In-domain values stay fixnums. Every other int64 becomes a float so
// make_int is never handed a value outside its hot contract.
export inline EvalValue make_int_or_promote(std::int64_t v) {
    if (fits_fixnum(v))
        return make_int(v);
    return make_float(static_cast<double>(v));
}
export inline bool is_float(const EvalValue& v) noexcept {
    return is_float_hot(v.val); // #2259 pure
}
export inline double as_float(const EvalValue& v) {
    AURA_HOT_CONTRACT(is_float(v)); // Issue #2142 / #2259
    note_value_tag_hot_path();
    return aura_float_ref(v.val);
}
// The float-pool slot index a boxed float names. The reclaim marks it so a
// slot no live value references can be released and reused (the float-pool
// face of the string/hash slot reclaim). Mirrors as_string_idx.
export inline std::uint64_t as_float_idx(const EvalValue& value) noexcept {
    AURA_HOT_CONTRACT(is_float(value));
    note_value_tag_hot_path();
    return float_idx_raw_v2(value.val);
}

// Issue #181 Cycle 2: string encoding migrated to Option A.
// make_string / is_string / as_string_idx now use the v2
// encoding (dedicated (v & 3) == 2 tag + range check against
// the string bias; #4502 replaced both with ImmKind 9). The previous encoding was susceptible
// to collisions at idx ≡ 31 (mod 64) → RefError and
// idx ≡ 19 (mod 64) → RefKeyword. The new encoding is
// collision-free at the source.
export inline EvalValue make_string(std::uint64_t idx) noexcept {
    return EvalValue(make_string_raw_v2(idx));
}
export inline bool is_string(const EvalValue& v) noexcept {
    return is_string_v2_hot(v.val); // #2259 pure
}
export inline std::uint64_t as_string_idx(const EvalValue& v) noexcept {
    // Issue #1622 / #2142 / #2259. Issue #3770: one hot contract per unbox
    // (is_string_v2_hot is the exact ImmKind string test, #4502).
    AURA_HOT_CONTRACT(is_string(v));
    note_value_tag_hot_path();
    return string_idx_raw_v2(v.val);
}

// ── Issue #4727: interned symbols ────────────────────────────────
// A quoted identifier atom is a symbol, not a string. The payload indexes
// the evaluator-global symbol table (Evaluator::intern_symbol), so identity
// is name identity for the whole process: a workspace layer's pool SymId
// never participates, and eq? is a raw word compare. This is the same
// identity model keywords already use (keyword_table_), extended to the
// atom the EDSL dispatch (eq? / case / memq) actually keys on.
export inline EvalValue make_symbol(std::uint64_t idx) noexcept {
    return EvalValue(make_symbol_raw_v2(idx));
}
export inline bool is_symbol(const EvalValue& v) noexcept {
    return is_symbol_raw_v2(v.val);
}
export inline std::uint64_t as_symbol_idx(const EvalValue& v) noexcept {
    AURA_HOT_CONTRACT(is_symbol(v));
    note_value_tag_hot_path();
    return symbol_idx_raw_v2(v.val);
}

// ── Issue #181 Cycle 1: v2 string encoding prototype ──────
//
// #4502: all string values have low byte AURA_STRING_LOW8 — disjoint from fixnum
// (0), ref (1), and special (3). Eliminates the
// idx ≡ 31 (mod 64) → RefError and
// idx ≡ 19 (mod 64) → RefKeyword collisions at the source.
//
// These prototypes are for testing/migration only. The full
// migration (replacing is_string, is_float, JIT emitter, etc.)
// is the work of Cycle 2 — see Issue #181 (archived: docs-archive-pre-2026-06).
export inline EvalValue make_string_v2(std::uint64_t idx) noexcept {
    return EvalValue(make_string_raw_v2(idx));
}
export inline bool is_string_v2(const EvalValue& v) noexcept {
    return is_string_v2_hot(v.val); // #2259 pure
}
export inline std::uint64_t as_string_idx_v2(const EvalValue& v) noexcept {
    contract_assert(is_string_v2(v));
    return string_idx_raw_v2(v.val);
}

export inline EvalValue make_pair(std::uint64_t idx) noexcept {
    return EvalValue(make_ref(RefPair, idx));
}
export inline bool is_pair(const EvalValue& v) noexcept {
    // #2259: Ref low2 single-branch + subtype nibble (no full classify).
    return is_ref(v.val) && ref_type(v.val) == RefPair;
}
export inline std::uint64_t as_pair_idx(const EvalValue& v) noexcept {
    AURA_HOT_CONTRACT(is_pair(v)); // #2259
    note_value_tag_hot_path();
    return ref_index(v.val);
}

export inline EvalValue make_closure(std::uint64_t id) noexcept {
    return EvalValue(make_ref(RefClosure, id));
}
export inline bool is_closure(const EvalValue& v) noexcept {
    return is_ref(v.val) && ref_type(v.val) == RefClosure;
}
export inline std::uint64_t as_closure_id(const EvalValue& v) noexcept {
    AURA_HOT_CONTRACT(is_closure(v)); // #2259 apply_closure hot path
    note_value_tag_hot_path();
    return ref_index(v.val);
}

export inline EvalValue make_cell(std::uint64_t id) noexcept {
    return EvalValue(make_ref(RefCell, id));
}
export inline bool is_cell(const EvalValue& v) noexcept {
    return is_ref(v.val) && ref_type(v.val) == RefCell;
}
export inline std::uint64_t as_cell_id(const EvalValue& v) noexcept {
    AURA_HOT_CONTRACT(is_cell(v)); // #2259
    note_value_tag_hot_path();
    return ref_index(v.val);
}

export inline EvalValue make_vector(std::uint64_t idx) noexcept {
    return EvalValue(make_ref(RefVector, idx));
}
export inline bool is_vector(const EvalValue& v) noexcept {
    return is_ref(v.val) && ref_type(v.val) == RefVector;
}
export inline std::uint64_t as_vector_idx(const EvalValue& v) noexcept {
    AURA_HOT_CONTRACT(is_vector(v)); // #2259
    note_value_tag_hot_path();
    return ref_index(v.val);
}

export inline EvalValue make_imm_hash(std::uint64_t idx) noexcept {
    return EvalValue(make_ref(RefImmHash, idx));
}
export inline bool is_imm_hash(const EvalValue& v) noexcept {
    return is_ref(v.val) && ref_type(v.val) == RefImmHash;
}
export inline std::uint64_t as_imm_hash_idx(const EvalValue& v) noexcept {
    AURA_HOT_CONTRACT(is_imm_hash(v));
    return ref_index(v.val);
}

export inline EvalValue make_imm_vector(std::uint64_t idx) noexcept {
    return EvalValue(make_ref(RefImmVector, idx));
}
export inline bool is_imm_vector(const EvalValue& value) noexcept {
    return is_ref(value.val) && ref_type(value.val) == RefImmVector;
}
export inline std::uint64_t as_imm_vector_idx(const EvalValue& value) noexcept {
    AURA_HOT_CONTRACT(is_imm_vector(value));
    return ref_index(value.val);
}

export inline EvalValue make_hash(std::uint64_t idx) noexcept {
    return EvalValue(make_ref(RefHash, idx));
}
export inline bool is_hash(const EvalValue& v) noexcept {
    return is_ref(v.val) && ref_type(v.val) == RefHash;
}
export inline std::uint64_t as_hash_idx(const EvalValue& v) noexcept {
    AURA_HOT_CONTRACT(is_hash(v)); // #2259
    note_value_tag_hot_path();
    return ref_index(v.val);
}

export inline EvalValue make_primitive(std::size_t slot) noexcept {
    return EvalValue(make_ref(RefPrimitive, static_cast<std::uint64_t>(slot)));
}
export inline bool is_primitive(const EvalValue& v) noexcept {
    return is_ref(v.val) && ref_type(v.val) == RefPrimitive;
}
export inline std::size_t as_primitive_slot(const EvalValue& v) noexcept {
    AURA_HOT_CONTRACT(is_primitive(v)); // #2259
    note_value_tag_hot_path();
    return static_cast<std::size_t>(ref_index(v.val));
}

export inline EvalValue make_module(std::uint64_t idx) noexcept {
    return EvalValue(make_ref(RefModule, idx));
}
export inline bool is_module(const EvalValue& v) noexcept {
    return is_ref(v.val) && ref_type(v.val) == RefModule;
}
export inline std::uint64_t as_module_idx(const EvalValue& v) noexcept {
    contract_assert(is_module(v));
    return ref_index(v.val);
}

export inline EvalValue make_error(std::uint64_t idx) noexcept {
    return EvalValue(make_ref(RefError, idx));
}
export inline bool is_error(const EvalValue& v) noexcept {
    return is_ref(v.val) && ref_type(v.val) == RefError;
}
export inline std::uint64_t as_error_idx(const EvalValue& v) noexcept {
    contract_assert(is_error(v));
    return ref_index(v.val);
}

export inline EvalValue make_opaque(std::uint64_t idx) noexcept {
    return EvalValue(make_ref(RefOpaque, idx));
}
export inline bool is_opaque(const EvalValue& v) noexcept {
    return is_ref(v.val) && ref_type(v.val) == RefOpaque;
}
export inline std::uint64_t as_opaque_idx(const EvalValue& v) noexcept {
    contract_assert(is_opaque(v));
    return ref_index(v.val);
}

// Issue #4597: the opaque pool index packs a stable slot (low 32 bits)
// and a generation. Generation 0 is every index minted before recycling,
// so existing values still name slot == index. A recycled slot bumps the
// generation; a stale value's generation does not match and must not be
// used as a raw vector index (that would alias the new tenant). Bit 56
// of the index would set the tagged word's sign bit (pool shift is 6);
// minting stops the generation below that.
export inline constexpr std::uint64_t kOpaqueSlotMask = 0xFFFFFFFFull;
export inline constexpr unsigned kOpaqueGenShift = 32;
export inline std::uint32_t opaque_slot_index(std::uint64_t packed) noexcept {
    return static_cast<std::uint32_t>(packed & kOpaqueSlotMask);
}
export inline std::uint32_t opaque_generation_of(std::uint64_t packed) noexcept {
    return static_cast<std::uint32_t>(packed >> kOpaqueGenShift);
}
export inline std::uint64_t pack_opaque_index(std::uint32_t slot, std::uint32_t gen) noexcept {
    return (static_cast<std::uint64_t>(gen) << kOpaqueGenShift) | slot;
}

export inline EvalValue make_linear(std::uint64_t id) noexcept {
    return EvalValue(make_ref(RefLinear, id));
}
export inline bool is_linear(const EvalValue& v) noexcept {
    return is_ref(v.val) && ref_type(v.val) == RefLinear;
}
export inline std::uint64_t as_linear_id(const EvalValue& v) noexcept {
    contract_assert(is_linear(v));
    return ref_index(v.val);
}

export inline EvalValue make_keyword(std::uint64_t idx) noexcept {
    return EvalValue(make_ref(RefKeyword, idx));
}
export inline bool is_keyword(const EvalValue& v) noexcept {
    return is_ref(v.val) && ref_type(v.val) == RefKeyword;
}
export inline std::uint64_t as_keyword_idx(const EvalValue& v) noexcept {
    contract_assert(is_keyword(v));
    return ref_index(v.val);
}

// ── Truthiness (moved to aura::compiler.evaluator_pure, Issue #146) ─────
//
// `is_truthy` is now defined in aura.compiler.evaluator_pure
// (the pure-function module). Callers that previously used
// `types::is_truthy` should use `aura::compiler::pure::is_truthy`
// (import aura.compiler.evaluator_pure). Legacy callers in
// evaluator partition TUs use a `using` declaration at the top of
// the file to keep the unqualified `is_truthy` call sites
// working without code churn.

// ── Formatting (debug/error output) ────────────────────
export inline std::string format_value(const EvalValue& v) {
    if (is_void(v))
        return "()";
    if (is_unspecified(v))
        return "#<unspecified>";
    if (is_bool(v))
        return as_bool(v) ? "#t" : "#f";
    if (is_int(v))
        return std::to_string(as_int(v));
    if (is_float(v))
        return std::to_string(as_float(v));
    if (is_string(v))
        return "\"" + std::to_string(as_string_idx(v)) + "\"";
    if (is_pair(v))
        return "#<pair " + std::to_string(as_pair_idx(v)) + ">";
    if (is_closure(v))
        return "#<closure " + std::to_string(as_closure_id(v)) + ">";
    if (is_cell(v))
        return "#<cell " + std::to_string(as_cell_id(v)) + ">";
    if (is_vector(v))
        return "#<vector " + std::to_string(as_vector_idx(v)) + ">";
    if (is_hash(v))
        return "#<hash " + std::to_string(as_hash_idx(v)) + ">";
    if (is_imm_hash(v))
        return "#<immutable-hash " + std::to_string(as_imm_hash_idx(v)) + ">";
    if (is_imm_vector(v))
        return "#<immutable-vector " + std::to_string(as_imm_vector_idx(v)) + ">";
    if (is_primitive(v))
        return "#<primitive " + std::to_string(as_primitive_slot(v)) + ">";
    if (is_module(v))
        return "#<module " + std::to_string(as_module_idx(v)) + ">";
    if (is_keyword(v))
        return "#<keyword " + std::to_string(as_keyword_idx(v)) + ">";
    if (is_error(v))
        return "#<error " + std::to_string(as_error_idx(v)) + ">";
    if (is_linear(v))
        return "#<linear " + std::to_string(as_linear_id(v)) + ">";
    if (is_opaque(v))
        return "#<opaque " + std::to_string(as_opaque_idx(v)) + ">";
    return "#<unknown " + std::to_string(v.val) + ">";
}


export inline std::string format_value(const EvalValue& v, const std::vector<std::string>* heap) {
    if (is_void(v))
        return "()";
    if (is_unspecified(v))
        return "#<unspecified>";
    if (is_bool(v))
        return as_bool(v) ? "#t" : "#f";
    if (is_string(v)) {
        if (heap) {
            auto idx = as_string_idx(v);
            if (idx < heap->size())
                return std::format("\"{}\"", (*heap)[idx]);
        }
        return std::format("<string[{}]>", as_string_idx(v));
    }
    if (is_int(v))
        return std::to_string(as_int(v));
    if (is_float(v))
        return std::to_string(as_float(v));
    if (is_pair(v))
        return std::format("<pair[{}]>", as_pair_idx(v));
    if (is_closure(v))
        return "#<procedure>";
    if (is_cell(v))
        return std::format("<cell[{}]>", as_cell_id(v));
    if (is_vector(v))
        return std::format("<vector[{}]>", as_vector_idx(v));
    if (is_hash(v))
        return std::format("<hash[{}]>", as_hash_idx(v));
    if (is_primitive(v))
        return "<primitive>";
    if (is_linear(v))
        return std::format("<linear[{}]>", as_linear_id(v));
    if (is_module(v))
        return std::format("<module[{}]>", as_module_idx(v));
    if (is_error(v))
        return std::format("<error[{}]>", as_error_idx(v));
    return "<unknown>";
}

} // namespace aura::compiler::types
