// ffi_primitives.ixx — C FFI primitives extracted from
// the monolithic evaluator TU (Issue #131).
//
// This module owns the FFI state (loaded libraries and
// registered C functions) and provides a single
// registration function that wires the FFI primitives
// into a Primitives table. Callers (currently only
// Evaluator's constructor) call register_ffi_primitives
// once during init.
//
// The FFI state was previously file-scope statics in
// the evaluator monolith. Moving it here is the first step
// of the Issue #131 refactor: reduce the size of
// the evaluator partition by extracting focused modules.

module;
#include "compiler/ffi_addr.hh"           // #4936 named FFI address conversions
#include "compiler/locked_string_heap.hh" // Issue #4543
#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory_resource>
#include <optional>
#include <span>
#include <string>
#include <unordered_map>
#include <vector>

export module aura.compiler.ffi_primitives;

import std;
import aura.core.ast;
import aura.compiler.value;
import aura.compiler.evaluator_pure;

namespace aura::compiler {

// PrimFn is the owning SBO callable from evaluator_pure. A std::function
// alias here re-erased every c-* registration.

// Issue #4553: c-func signature limits; must equal kFfiMaxIntSlots /
// kFfiMaxSseSlots in evaluator_pure.ixx (the call path's slot counts).
inline constexpr std::size_t kFfiSigMaxIntSlots = 16;
inline constexpr std::size_t kFfiSigMaxSseSlots = 8;

// FFI function record. Each registered C function gets
// one of these. The closures_ lookup uses the index.
struct FFIFunc {
    void* fn_ptr = nullptr;
    std::string name;
    int ret_type = 0;           // 0=void, 1=Int, 2=Float, 3=String, 4=Opaque
    std::vector<int> arg_types; // per-arg type tags
    // Issue #4597: parallel to arg_types. Empty unless the arg is kind 5
    // (Handle:<tag>). A 4-field brace init leaves this empty.
    std::vector<std::string> arg_handle_tags;
    // Issue #5699: 0 = unboxed c-func marshal, 1 = aura_ext tagged words.
    // New fields stay at the end so older brace inits keep their meaning.
    int convention = 0;
    std::uint32_t effects = 0;
    std::uint32_t flags = 0;
    std::uint32_t ext_nargs = 0;
};

// Issue #131: state is now per-FFIRuntime instance (not
// file-scope statics). The previous file-scope statics
// (g_ffi_libs, g_ffi_funcs) are gone. Multiple evaluators
// can now have independent FFI state.
//
// To break the cyclic import between this module and
// evaluator.ixx, we accept a callback (RegisterFn)
// rather than a `Primitives&` directly. The callback
// signature matches `Primitives::add(string, PrimFn)`.
export class FFIRuntime {
public:
    using RegisterFn = std::function_ref<void(std::string, PrimFn)>;

    // Issue #6184: the function table is published in stable 64-row blocks
    // with an atomic count (release/acquire). Concurrent first ext:func /
    // c-func registration is serialized by ffi_table_mu_, while readers
    // (apply_closure / func_at) stay wait-free and never observe a vector
    // reallocation or a half-written row.

    // Returns true if signature was parsed successfully.
    // sig format: "(ArgType) -> RetType"
    // e.g. "(String) -> Int", "(Float Float) -> Float"
    //
    // Defined inline in the .ixx so test_issue_131 can use
    // it without linking ffi_primitives_impl.cpp (which
    // transitively depends on libaura-reflect symbols).
    // handle_tags, when non-null, is cleared and then filled in parallel with
    // the arguments this call appends (empty string unless the arg is
    // Handle:<tag>). arg_types is not cleared: callers pass an empty vector
    // and expect append. Handle is not a return type.
    static bool parse_ffi_sig(const std::string& sig, int& ret_type, std::vector<int>& arg_types,
                              std::string* err_type = nullptr,
                              std::vector<std::string>* handle_tags = nullptr) {
        if (handle_tags)
            handle_tags->clear();
        auto arrow = sig.find("->");
        if (arrow == std::string::npos) {
            if (err_type)
                *err_type = "missing '->' in signature";
            return false;
        }
        if (sig.empty() || sig[0] != '(') {
            if (err_type)
                *err_type = "signature must start with '('";
            return false;
        }
        // Issue #982: require ')' closing the arg list before '->'.
        // Malformed e.g. "(Int -> Int" (missing ')') is rejected.
        auto close_paren = sig.find(')');
        if (close_paren == std::string::npos || close_paren > arrow) {
            if (err_type)
                *err_type = "missing ')' before '->' in signature";
            return false;
        }
        auto arg_part = sig.substr(1, close_paren - 1);
        auto ret_part = sig.substr(arrow + 2);
        // Issue #4597: kind 5 is Handle:<tag>. The tag is the text after the
        // colon (no spaces — the arg list splits on spaces and parens).
        auto type_to_int = [](std::string_view tn, std::string* err, std::string* tag) -> int {
            auto t = tn;
            while (!t.empty() && t.front() == ' ')
                t.remove_prefix(1);
            while (!t.empty() && t.back() == ' ')
                t.remove_suffix(1);
            if (tag)
                tag->clear();
            if (t == "Int")
                return 1;
            if (t == "Float")
                return 2;
            if (t == "String")
                return 3;
            if (t == "Opaque")
                return 4;
            if (t == "Void")
                return 0;
            constexpr std::string_view kHandle = "Handle:";
            if (t == "Handle" || t.starts_with(kHandle)) {
                if (!t.starts_with(kHandle) || t.size() == kHandle.size()) {
                    if (err)
                        *err = "Handle requires a tag (Handle:<tag>)";
                    return -1;
                }
                if (tag)
                    *tag = std::string(t.substr(kHandle.size()));
                return 5;
            }
            if (err)
                *err = t.empty() ? std::string{"empty type"} : "unknown type: " + std::string{t};
            return -1;
        };
        auto push_arg = [&](int at, std::string tag) {
            arg_types.push_back(at);
            if (handle_tags)
                handle_tags->push_back(std::move(tag));
        };
        std::string cur;
        for (auto c : arg_part) {
            if (c == ' ' || c == '(' || c == ')') {
                if (!cur.empty()) {
                    std::string tag;
                    int at = type_to_int(cur, err_type, &tag);
                    if (at < 0)
                        return false;
                    push_arg(at, std::move(tag));
                    cur.clear();
                }
                continue;
            }
            cur += c;
        }
        if (!cur.empty()) {
            std::string tag;
            int at = type_to_int(cur, err_type, &tag);
            if (at < 0)
                return false;
            push_arg(at, std::move(tag));
        }
        std::string ret_tag;
        ret_type = type_to_int(ret_part, err_type, &ret_tag);
        if (ret_type < 0)
            return false;
        if (ret_type == 5) {
            if (err_type)
                *err_type = "Handle is not a return type";
            return false;
        }
        return true;
    }

    // Register the FFI primitives (c-load, c-func,
    // c-opaque, c-alloc, c-free, c-struct-*) via the
    // given RegisterFn callback. The string_heap and
    // opaque_heap are accessed via the pointers (the
    // Evaluator owns them; this module just borrows).
    // The coverage_counters pointer is the Evaluator's
    // coverage array; nullable for tests.
    void register_primitives(RegisterFn add_primitive,
                             ::aura::compiler::LockedStringHeap* string_heap,
                             std::vector<void*>* opaque_heap,
                             std::array<std::uint64_t, 16>* coverage_counters = nullptr);

    // Issue #5033: peeled register_primitives parts. Each one owns a single FFI
    // responsibility group and needs this class's private tables, so they stay
    // members; register_primitives calls them in the original registration
    // order (defined in ffi_primitives_impl.cpp).
    // Issue #5033: declarations use >=3-character parameter names so the
    // clang-tidy readability-identifier-length baseline stays put.
    void register_library_primitives(RegisterFn add,
                                     ::aura::compiler::LockedStringHeap* string_heap,
                                     std::vector<void*>* opaque_heap,
                                     std::array<std::uint64_t, 16>* coverage_counters);
    void register_opaque_primitives(RegisterFn add, ::aura::compiler::LockedStringHeap* string_heap,
                                    std::vector<void*>* opaque_heap,
                                    std::array<std::uint64_t, 16>* coverage_counters);
    void register_struct_primitives(RegisterFn add, ::aura::compiler::LockedStringHeap* string_heap,
                                    std::vector<void*>* opaque_heap,
                                    std::array<std::uint64_t, 16>* coverage_counters);
    void register_pin_primitives(RegisterFn add);

    // Accessors for the FFI state (for tests / debug).
    std::size_t lib_count() const {
        std::scoped_lock lock(ffi_table_mu_);
        return libs_.size();
    }
    [[nodiscard]] std::size_t func_count() const noexcept {
        return func_count_.load(std::memory_order_acquire);
    }
    [[nodiscard]] const FFIFunc& func_at(std::size_t i) const noexcept {
        const auto block_it =
            func_blocks_.begin() + static_cast<std::ptrdiff_t>(i / kFfiFuncBlockSize);
        const auto* rows = block_it->load(std::memory_order_acquire);
        const auto row_it =
            rows->items.begin() + static_cast<std::ptrdiff_t>(i % kFfiFuncBlockSize);
        return *row_it;
    }
    // Appends one FFI row and publishes the JIT fast descriptor.
    // UINT64_MAX = table capacity exhausted (never returned for valid input).
    std::uint64_t push_recorded_func(FFIFunc rec, ::aura::compiler::LockedStringHeap* string_heap);

    // Issue #5709: closure for owner:name in an extension the runtime ships
    // (aura-git's libgit2 backend). Loads lib_path once per process under
    // owner. No std/ffi fence: only runtime prims call this, with a path
    // they derive from the running executable. Error value on failure.
    types::EvalValue bundled_ext_func(const std::string& lib_path, const std::string& owner,
                                      const std::string& name,
                                      ::aura::compiler::LockedStringHeap* string_heap);
    void* lib_at(std::size_t i) const {
        std::scoped_lock lock(ffi_table_mu_);
        return libs_[i];
    }

    // Issue #1230 Phase 1: opaque resource stats for leak detection.
    [[nodiscard]] std::size_t opaque_count() const noexcept { return opaque_sizes_.size(); }
    [[nodiscard]] std::uint64_t opaque_total_bytes() const noexcept {
        std::uint64_t sum = 0;
        for (auto& [_, sz] : opaque_sizes_)
            sum += static_cast<std::uint64_t>(sz);
        return sum;
    }
    [[nodiscard]] std::uint64_t opaque_free_unknown_total() const noexcept {
        return free_unknown_total_;
    }
    [[nodiscard]] std::uint64_t opaque_double_free_total() const noexcept {
        return double_free_total_;
    }

    // Issue #4386: Evaluator publishes the alloc mutex, the rewrite mutex,
    // and the this-window old→new map. Null (tests that build FFIRuntime
    // alone) keeps the unlocked push. Set after register_primitives; the
    // lambdas run later.
    void set_opaque_heap_moving_gate(std::recursive_mutex* alloc_mu, std::mutex* rewrite_mu,
                                     std::unordered_map<void*, void*>* rewrite) noexcept {
        opaque_alloc_mu_ = alloc_mu;
        opaque_rewrite_mu_ = rewrite_mu;
        opaque_rewrite_ = rewrite;
    }

    // Issue #4396: plain c-struct eval is outside the mutation-boundary
    // TLS identity. Phase-5 and the auto-arm store this Evaluator.
    void set_densify_eval_id(const void* id) noexcept { densify_eval_id_ = id; }

    // ── Issue #4556 / #4597: native memory views + native handles ─────
    // A view is an opaque_heap_ slot holding owner_base + offset, plus this
    // record: the element kind, the count, the owner's slot, and the owner's
    // generation at the time the view was made. Every element access
    // re-reads the owner's slot, so a c-free'd / closed owner (generation
    // bump) makes the view raise instead of reading freed memory. A handle
    // is an opaque slot with a finalizer that runs exactly once, on
    // c-close!, c-free, file-mode reclaim, or gc-heap / gc-temp. The
    // destructor does not run finalizers. Both tables are guarded by the
    // Evaluator's alloc_storage_lock_ (opaque_alloc_mu_).
    //
    // Issue #4597: the opaque index packs slot (low 32) and generation.
    // Closing or freeing a slot bumps the generation and freelists the
    // index. A stale value's generation does not match, so it cannot alias
    // the new tenant. Generation stops at kOpaqueGenMax (index bit 56 of
    // the tagged word is the sign bit); a slot that would wrap is nulled
    // and not freelisted.
    enum class ViewKind : std::uint8_t { F64, I64, U64, I32, U32, U8 };
    struct NativeView {
        std::size_t owner = 0;  // opaque slot of the owning block
        std::size_t offset = 0; // byte offset inside the owner
        std::size_t count = 0;  // elements
        ViewKind kind = ViewKind::F64;
        std::uint32_t owner_gen = 0; // owner's generation when the view was made
    };
    // Issue #5856: views by raw opaque slot. A slot-indexed table: a typed
    // row batch adds one view per bytes cell, and a hash node per view was
    // a malloc plus a rehash on the decode path. Slots are dense (the
    // opaque heap freelists them), so the table grows with the heap.
    class NativeViewTable {
    public:
        [[nodiscard]] const NativeView* find(std::size_t slot) const noexcept {
            return slot < live_.size() && live_[slot] != 0 ? &views_[slot] : nullptr;
        }
        void set(std::size_t slot, const NativeView& view) {
            if (slot >= live_.size()) {
                const auto grown = std::max<std::size_t>(slot + 1, live_.size() * 2);
                live_.resize(grown, 0);
                views_.resize(grown);
            }
            if (live_[slot] == 0) {
                live_[slot] = 1;
                ++count_;
            }
            views_[slot] = view;
        }
        void erase(std::size_t slot) noexcept {
            if (slot < live_.size() && live_[slot] != 0) {
                live_[slot] = 0;
                --count_;
            }
        }
        void clear() noexcept {
            live_.clear();
            views_.clear();
            count_ = 0;
        }
        [[nodiscard]] std::size_t size() const noexcept { return count_; }
        [[nodiscard]] std::size_t extent() const noexcept { return live_.size(); }

    private:
        std::vector<std::uint8_t> live_;
        std::vector<NativeView> views_;
        std::size_t count_ = 0;
    };
    struct NativeHandle {
        void* finalizer = nullptr; // void (*)(void*) or null
        std::string tag;
        // Issue #5842: the finalizer's argument when it is not the slot's
        // pointer (an extension's external bytes release their cookie).
        void* fin_arg = nullptr;
    };
    [[nodiscard]] static std::size_t view_width(ViewKind k) noexcept {
        switch (k) {
            case ViewKind::F64:
            case ViewKind::I64:
            case ViewKind::U64:
                return 8;
            case ViewKind::I32:
            case ViewKind::U32:
                return 4;
            case ViewKind::U8:
                return 1;
        }
        return 8;
    }
    // Live when the slot is in range and its generation matches the packed
    // index. A missing generation entry is generation 0 (slots minted before
    // the vector was synced). Caller holds the alloc lock.
    [[nodiscard]] bool generation_matches(std::size_t slot, std::uint32_t gen) const noexcept {
        if (slot >= opaque_generation_.size())
            return gen == 0;
        return opaque_generation_[slot] == gen;
    }
    [[nodiscard]] bool locate_opaque(const std::vector<void*>& oh, std::uint64_t packed,
                                     std::uint32_t& slot) const noexcept {
        slot = types::opaque_slot_index(packed);
        if (static_cast<std::size_t>(slot) >= oh.size())
            return false;
        return generation_matches(slot, types::opaque_generation_of(packed));
    }
    [[nodiscard]] std::uint32_t opaque_generation_at(std::size_t slot) const noexcept {
        return slot < opaque_generation_.size() ? opaque_generation_[slot] : 0;
    }
    [[nodiscard]] std::span<const std::uint32_t> opaque_generations() const noexcept {
        return opaque_generation_;
    }
    [[nodiscard]] std::span<const std::uint8_t> opaque_free_flags() const noexcept {
        return opaque_on_freelist_;
    }
    // Issue #5856: the mark snapshot sizes seen to the heap, so a slot
    // appended later is never judged — but a slot on the free list at the
    // snapshot, or freed and minted again since (its generation moved), is
    // newborn too: a value minted into it during an incremental mark (an
    // extension call's bytes, a std/bytes view) is not in the marked graph.
    // Mark those seen so the sweep keeps them; the next mark judges them.
    void keep_newborn_opaques(std::span<aura::compiler::Mark> seen,
                              std::span<const std::uint32_t> gen_at_mark,
                              std::span<const std::uint8_t> free_at_mark) const noexcept {
        for (std::size_t slot = 0; slot < seen.size(); ++slot) {
            if (aura::compiler::is_live(seen[slot]))
                continue;
            const bool was_free = slot < free_at_mark.size() && free_at_mark[slot] != 0;
            const std::uint32_t gen0 = slot < gen_at_mark.size() ? gen_at_mark[slot] : 0;
            if (was_free || opaque_generation_at(slot) != gen0)
                seen[slot] = aura::compiler::Mark::Old;
        }
    }
    // Set from the Evaluator ctor after register_primitives. Empty in
    // FFIRuntime unit tests: c-opaque->int of a stale slot then returns 0.
    void set_opaque_raise(std::function<types::EvalValue(std::string)> fn) {
        opaque_raise_ = std::move(fn);
    }
    // Issue #5841: the evaluator's vector / list constructor for aura_ext
    // make_vector / make_list. Set from the Evaluator ctor; empty in bare
    // FFIRuntime tests (the host then returns an error).
    using ExtContainerFn =
        std::function<types::EvalValue(std::span<const types::EvalValue>, bool as_list)>;
    void set_ext_container(ExtContainerFn func) { ext_container_ = std::move(func); }
    [[nodiscard]] bool has_ext_container() const noexcept {
        return static_cast<bool>(ext_container_);
    }
    [[nodiscard]] types::EvalValue ext_container(std::span<const types::EvalValue> items,
                                                 bool as_list) const {
        return ext_container_(items, as_list);
    }
    // Issue #5856: aura_ext make_string. A unique, not content-indexed slot
    // (the #5543 bulk-cell rule): one lock, no index probe.
    using ExtStringFn = std::function<types::EvalValue(std::string_view)>;
    void set_ext_string(ExtStringFn func) { ext_string_ = std::move(func); }
    [[nodiscard]] bool has_ext_string() const noexcept { return static_cast<bool>(ext_string_); }
    [[nodiscard]] types::EvalValue ext_string(std::string_view text) const {
        return ext_string_(text);
    }
    // Issue #5856: aura_ext make_rows (cells is nrows × ncols, row major).
    using ExtRowsFn =
        std::function<types::EvalValue(std::span<const types::EvalValue>, std::size_t)>;
    void set_ext_rows(ExtRowsFn func) { ext_rows_ = std::move(func); }
    [[nodiscard]] bool has_ext_rows() const noexcept { return static_cast<bool>(ext_rows_); }
    [[nodiscard]] types::EvalValue ext_rows(std::span<const types::EvalValue> cells,
                                            std::size_t ncols) const {
        return ext_rows_(cells, ncols);
    }
    // Issue #5856: aura_ext make_rows_typed. cells already holds every
    // value the FFI side minted (ints, floats, bytes); strs / vecs name the
    // cells still to fill (a string, or a vector of pre-minted items). The
    // evaluator mints those and the rows under its own locks. float_mints
    // charges the reclaim window for the floats minted in bulk.
    struct ExtTypedString {
        std::size_t index = 0;
        std::string_view text;
    };
    struct ExtTypedVector {
        std::size_t index = 0;
        std::span<const types::EvalValue> items;
    };
    using ExtRowsTypedFn = std::function<types::EvalValue(
        std::span<types::EvalValue>, std::span<const ExtTypedString>,
        std::span<const ExtTypedVector>, std::size_t ncols, std::size_t float_mints)>;
    void set_ext_rows_typed(ExtRowsTypedFn func) { ext_rows_typed_ = std::move(func); }
    [[nodiscard]] bool has_ext_rows_typed() const noexcept {
        return static_cast<bool>(ext_rows_typed_);
    }
    [[nodiscard]] types::EvalValue ext_rows_typed(std::span<types::EvalValue> cells,
                                                  std::span<const ExtTypedString> strs,
                                                  std::span<const ExtTypedVector> vecs,
                                                  std::size_t ncols,
                                                  std::size_t float_mints) const {
        return ext_rows_typed_(cells, strs, vecs, ncols, float_mints);
    }
    [[nodiscard]] types::EvalValue raise_stale_opaque(std::string msg) const {
        if (opaque_raise_)
            return opaque_raise_(std::move(msg));
        return types::make_int(0);
    }
    // Reuse a freelist index (its generation was bumped when it was recycled).
    // Returns ~uint64_t{0} when the caller must append. The push_back stays at
    // the create site so the #3291 window still sees that site's cover or
    // exempt note. Not a packed index: generation never reaches all-ones, and
    // slot 0 generation 0 is a live index. Does not record an alias.
    [[nodiscard]] std::uint64_t mint_opaque_slot(std::vector<void*>& oh, void* p);
    // Issue #5856: resize the generation/freelist side vectors once for a
    // bulk mint. The paired mint skips the per-slot size sync; the caller
    // must not append more slots without syncing again.
    void prepare_opaque_slots(std::size_t n) { sync_opaque_generation(n); }
    [[nodiscard]] std::uint64_t mint_opaque_slot_presized(std::vector<void*>& oh, void* p);
    // Cover failed. A fresh gen-0 tail is popped. Anything else is recycled
    // so a freelist mint cannot pop_back a different slot.
    void abandon_opaque_slot(std::vector<void*>& oh, std::uint64_t packed);
    // Null the slot, drop an alias that names it, bump the generation, and
    // freelist the index. A generation that would wrap is nulled and kept
    // off the freelist. A generation mismatch is a no-op.
    void recycle_opaque_slot(std::vector<void*>& oh, std::uint64_t packed);
    // push_opaque_heap_for_test appended a raw element. Generation 0, not a
    // recycled slot.
    void note_appended_opaque(const std::vector<void*>& oh) { sync_opaque_generation(oh.size()); }
    // Snapshot (finalizer, ptr) for every live handle, count them, and drop
    // view / handle / alias / generation / freelist records. Does not clear
    // oh and does not call the finalizers — the caller runs them after it
    // drops the alloc lock (and any heap / module / workspace lock).
    [[nodiscard]] std::vector<std::pair<void*, void*>>
    drain_native_finalizers(const std::vector<void*>& oh);
    // A reachable view keeps its owner alive. seen is indexed by raw slot.
    void mark_live_view_owners(std::span<aura::compiler::Mark> seen) const;
    // Handles whose slot is unmarked and not past seen (newborn slots are
    // kept). Same close as take_native_handle. Finalizers are not called.
    [[nodiscard]] std::vector<std::pair<void*, void*>>
    take_unreachable_handles(std::vector<void*>& oh, std::span<const aura::compiler::Mark> seen);
    // Issue #5711: a view is a value (std/bytes hands them out per slice),
    // so an unmarked view slot is recycled like any dead object. Run after
    // mark_live_view_owners and take_unreachable_handles; newborn slots
    // (past seen) are kept. Returns the number of slots recycled.
    std::size_t recycle_unreachable_views(std::vector<void*>& handles,
                                          std::span<const aura::compiler::Mark> seen);
    // Live handle whose tag equals `tag` and whose pointer is non-null.
    [[nodiscard]] bool live_tagged_handle(const std::vector<void*>& oh, std::uint64_t packed,
                                          std::string_view tag, void*& ptr) const {
        std::uint32_t slot = 0;
        if (!locate_opaque(oh, packed, slot))
            return false;
        auto it = native_handles_.find(slot);
        if (it == native_handles_.end() || oh[slot] == nullptr || it->second.tag != tag)
            return false;
        ptr = oh[slot];
        return true;
    }
    // Resolve a view to its first element. `packed` is the opaque index.
    // False when it is not a live view or its owner was freed / closed.
    // Caller holds the alloc lock.
    [[nodiscard]] bool resolve_native_view(const std::vector<void*>& oh, std::uint64_t packed,
                                           char*& base, NativeView& out) const {
        std::uint32_t slot = 0;
        if (!locate_opaque(oh, packed, slot))
            return false;
        const auto* found = native_views_.find(slot);
        if (found == nullptr || oh[slot] == nullptr)
            return false;
        const auto& v = *found;
        if (v.owner >= oh.size() || oh[v.owner] == nullptr)
            return false;
        if (opaque_generation_at(v.owner) != v.owner_gen)
            return false;
        base = static_cast<char*>(oh[v.owner]) + v.offset;
        out = v;
        return true;
    }
    [[nodiscard]] bool is_native_view(std::uint64_t packed) const {
        const auto slot = types::opaque_slot_index(packed);
        if (!generation_matches(slot, types::opaque_generation_of(packed)))
            return false;
        return native_views_.find(slot) != nullptr;
    }
    [[nodiscard]] std::size_t native_view_count() const noexcept { return native_views_.size(); }
    [[nodiscard]] std::size_t native_handle_count() const noexcept {
        return native_handles_.size();
    }
    [[nodiscard]] std::uint64_t native_finalizers_run() const noexcept {
        return native_finalizers_run_;
    }
    [[nodiscard]] std::size_t opaque_alias_count() const noexcept {
        return opaque_alias_slot_.size();
    }
    // Issue #4556: packed index already minted for p by c-opaque /
    // c-struct-ref, if that slot is still live and still holds p. Null
    // never dedups. The returned index includes the generation, so two
    // polls compare equal.
    [[nodiscard]] std::optional<std::uint64_t> reuse_opaque_alias(const std::vector<void*>* oh,
                                                                  void* p) const {
        if (p == nullptr || oh == nullptr)
            return std::nullopt;
        auto it = opaque_alias_slot_.find(p);
        if (it == opaque_alias_slot_.end())
            return std::nullopt;
        std::uint32_t slot = 0;
        if (!locate_opaque(*oh, it->second, slot) || (*oh)[slot] != p)
            return std::nullopt;
        return it->second;
    }
    // c-alloc size of ptr (0 when unknown: raw c-opaque / foreign).
    [[nodiscard]] std::size_t opaque_size_of(void* ptr) const {
        auto it = opaque_sizes_.find(ptr);
        return it == opaque_sizes_.end() ? 0 : it->second;
    }
    void add_native_view(std::size_t slot, NativeView v) { native_views_.set(slot, v); }
    // Issue #6021: bytes primitives may reuse a resolved (base, len) without
    // taking alloc_storage_lock_ on every element access. Any operation
    // that recycles, frees, clears, or rewrites an existing opaque slot
    // bumps this epoch so stale cached pointers are never reused.
    [[nodiscard]] static std::uint64_t opaque_next_instance_id() noexcept {
        static std::atomic<std::uint64_t> next{1};
        return next.fetch_add(1, std::memory_order_relaxed);
    }
    [[nodiscard]] std::uint64_t opaque_instance_id() const noexcept { return opaque_instance_id_; }
    [[nodiscard]] std::uint64_t opaque_meta_epoch() const noexcept {
        return opaque_meta_epoch_.load(std::memory_order_acquire);
    }
    void bump_opaque_meta_epoch() noexcept {
        opaque_meta_epoch_.fetch_add(1, std::memory_order_release);
    }
    void retire_native_view(std::vector<void*>& oh, std::uint64_t packed) {
        std::uint32_t slot = 0;
        if (!locate_opaque(oh, packed, slot))
            return;
        native_views_.erase(slot);
        recycle_opaque_slot(oh, packed);
    }
    [[nodiscard]] void* ffi_func_ptr(std::uint64_t i) const noexcept {
        return i < func_count() ? func_at(static_cast<std::size_t>(i)).fn_ptr : nullptr;
    }
    void add_native_handle(std::size_t slot, void* finalizer, std::string tag,
                           void* fin_arg = nullptr) {
        native_handles_[slot] = NativeHandle{finalizer, std::move(tag), fin_arg};
    }
    // Issue #5842: the owner lock the ext host takes around minting.
    [[nodiscard]] std::recursive_mutex* opaque_alloc_mutex() const noexcept {
        return opaque_alloc_mu_;
    }
    [[nodiscard]] bool is_native_handle(std::uint64_t packed) const {
        const auto slot = types::opaque_slot_index(packed);
        if (!generation_matches(slot, types::opaque_generation_of(packed)))
            return false;
        return native_handles_.count(slot) != 0;
    }
    [[nodiscard]] bool native_handle_tag(std::uint64_t packed, std::string& out) const {
        const auto slot = types::opaque_slot_index(packed);
        if (!generation_matches(slot, types::opaque_generation_of(packed)))
            return false;
        auto it = native_handles_.find(slot);
        if (it == native_handles_.end())
            return false;
        out = it->second.tag;
        return true;
    }
    // Close a handle slot: recycle it and hand back (finalizer, ptr) for
    // the caller to run outside the lock. False when the generation does
    // not match, the slot is null, or it is not a handle. The record is
    // dropped with the close, so create/close churn does not grow this table.
    bool take_native_handle(std::vector<void*>& oh, std::uint64_t packed, void*& fin, void*& ptr) {
        std::uint32_t slot = 0;
        if (!locate_opaque(oh, packed, slot))
            return false;
        auto it = native_handles_.find(slot);
        if (it == native_handles_.end() || oh[slot] == nullptr)
            return false;
        fin = it->second.finalizer;
        ptr = it->second.fin_arg != nullptr ? it->second.fin_arg : oh[slot];
        native_handles_.erase(it);
        if (fin != nullptr)
            ++native_finalizers_run_;
        // recycle reads oh[slot] for the alias drop before it nulls.
        recycle_opaque_slot(oh, packed);
        return true;
    }
    // Destructor only. The heap was already cleared; slot records would
    // misdescribe a later tenant. Finalizers do not run here (a user
    // finalizer during teardown can re-enter a half-destroyed evaluator).
    // gc-heap / gc-temp use drain_native_finalizers instead.
    void forget_native_slots() noexcept {
        native_views_.clear();
        native_handles_.clear();
        opaque_alias_slot_.clear();
        opaque_generation_.clear();
        opaque_freelist_.clear();
        opaque_on_freelist_.clear();
        bump_opaque_meta_epoch();
    }
    static void run_native_finalizer(void* fin, void* ptr) {
        if (fin != nullptr && ptr != nullptr)
            aura::compiler::fn_from_void<void (*)(void*)>(fin)(ptr);
    }

private:
    static constexpr std::size_t kFfiFuncBlockSize = 64;
    static constexpr std::size_t kFfiFuncBlockCount = 256;
    struct FfiFuncBlock {
        std::array<FFIFunc, kFfiFuncBlockSize> items{};
    };
    mutable std::mutex ffi_table_mu_;
    std::vector<void*> libs_;
    std::array<std::atomic<FfiFuncBlock*>, kFfiFuncBlockCount> func_blocks_{};
    std::vector<std::unique_ptr<FfiFuncBlock>> owned_blocks_;
    std::atomic<std::size_t> func_count_{0};
    // Issue #980: allocation sizes for c-alloc'd opaques (keyed by pointer).
    // 0 / missing = unknown size (raw c-opaque) — bounds checks skipped.
    std::unordered_map<void*, std::size_t> opaque_sizes_;
    // Issue #1230: leak / free hygiene counters.
    std::uint64_t free_unknown_total_ = 0;
    std::uint64_t double_free_total_ = 0;
    // Issue #4386: non-owning. Evaluator outlives the lambdas.
    std::recursive_mutex* opaque_alloc_mu_ = nullptr;
    std::mutex* opaque_rewrite_mu_ = nullptr;
    std::unordered_map<void*, void*>* opaque_rewrite_ = nullptr;
    // Issue #4396: non-owning Evaluator*. Null until the ctor publishes it.
    const void* densify_eval_id_ = nullptr;
    // Issue #4556: views / handles by raw slot; ptr -> packed index for the
    // c-opaque / c-struct-ref (pointer field) mints, so polling the same
    // address reuses its slot instead of growing opaque_heap_.
    NativeViewTable native_views_;
    std::uint64_t opaque_instance_id_ = opaque_next_instance_id();
    std::atomic<std::uint64_t> opaque_meta_epoch_{1};
    std::unordered_map<std::size_t, NativeHandle> native_handles_;
    std::unordered_map<void*, std::uint64_t> opaque_alias_slot_;
    std::uint64_t native_finalizers_run_ = 0;
    // Issue #4597: parallel to opaque_heap_. Freelist entries already hold
    // the next generation; no value names that generation until mint.
    std::vector<std::uint32_t> opaque_generation_;
    std::vector<std::uint32_t> opaque_freelist_;
    std::vector<std::uint8_t> opaque_on_freelist_;
    std::function<types::EvalValue(std::string)> opaque_raise_;
    ExtContainerFn ext_container_;
    ExtRowsFn ext_rows_;
    ExtRowsTypedFn ext_rows_typed_;
    ExtStringFn ext_string_;
    // Leave index bit 56 clear (pool shift 6 would set the tagged sign bit).
    static constexpr std::uint32_t kOpaqueGenMax = 0x00FFFFFFu;

    void sync_opaque_generation(std::size_t n) {
        if (opaque_generation_.size() < n)
            opaque_generation_.resize(n, 0);
        if (opaque_on_freelist_.size() < n)
            opaque_on_freelist_.resize(n, 0);
    }
    void drop_alias_for_slot(void* p, std::uint32_t slot) {
        if (p == nullptr)
            return;
        auto it = opaque_alias_slot_.find(p);
        if (it != opaque_alias_slot_.end() && types::opaque_slot_index(it->second) == slot)
            opaque_alias_slot_.erase(it);
    }
};

} // namespace aura::compiler
