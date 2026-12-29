#include "core/scale_constants.hh"
// Issue #4543: the Evaluator string heap with a single, locked mint API.
//
// #2651 requires every string_heap_ growth to be serialized behind
// Evaluator::alloc_storage_lock_. The heap used to be a bare
// std::pmr::vector<std::string>, so any primitive could write the
// `idx = heap.size(); heap.push_back(s);` idiom without the lock; ~650 sites
// did, and TSan caught the race under fiber:spawn sharing (#4519 AC2a:
// free(): invalid pointer / 0xbe-fill teardown SEGV). The idiom is also a
// TOCTOU on the index even when each half is locked.
//
// LockedStringHeap makes that class of bug unrepresentable:
//   * there is no push_back / emplace_back / insert; the only way to grow
//     the heap is mint(), which takes the bound lock, appends, runs the
//     mint hook (Issue #4428 tenant stamp) and returns the new index, all
//     in one critical section;
//   * reads keep the vector surface (size / [] / iteration / implicit
//     const-vector and span views) so read-only helpers are unchanged;
//   * structural rewrites (truncate, clear, GC compaction swap) are
//     explicit, locked member functions; the raw vector is reachable only
//     through unsafe_storage(), whose callers must hold mutex() or run with
//     the world stopped.
//
// An unbound heap (no mutex: standalone test heaps) mints unlocked.
//
// Issue #4548: string-length / string-ref / substring index code points
// (#4472), and used to walk the UTF-8 bytes from 0 on every call — O(n)
// per string-length, O(offset) per string-ref, and substring copied the
// whole source first. Strings of at least kCpIndexMinBytes get a cached
// code-point index, built on first use with one scan:
//   * all ASCII: code point i is byte i (O(1));
//   * otherwise: the byte offset of every kCpIndexStride-th code point, so
//     a lookup walks at most kCpIndexStride - 1 units.
// An entry is trusted only while the slot's data pointer, byte length and
// the heap's write generation all match. The generation moves on every
// structural write (resize / clear / replace / unsafe_storage) and on
// note_write(idx), which every in-place content writer calls
// (string-fill!, f64vector-set!, slot reuse in the agent loop).
//
// Issue #5146: string-append intern used to walk every slot, and the heap's
// size is the high-water mark, so N distinct appends were quadratic. The
// heap keeps an open-addressed FNV-1a index from content to slot, updated
// on mint, release, note_write, claimed-batch publish, resize, clear and
// replace. find_content is a lookup. A miss does not scan the heap.
// Issue #5335: the index holds ONE entry per distinct content, not one per
// slot. Slots that repeat an already-indexed content join that entry's
// insertion-ordered chain (dup_prev_/dup_next_), so N identical strings no
// longer form an N-long linear-probe cluster. The entry's head is the
// earliest still-live slot for that content, which keeps find_content's
// "earliest inserted live slot" contract; releasing or rewriting a chain
// node unlinks it and advances the head.
#pragma once

#include <algorithm>
#include <array>
#include <bit>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include "compiler/gc_heap_registry.hh"
#include <memory>
#include <memory_resource>
#include <mutex>
#include <new>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <vector>

#include "compiler/tenant_stamp_array.hh"
#include "compiler/worker_tlab_context.hh" // Issue #6112: per-worker TLAB context
#include "core/region_heap.hh"             // Issue #6112: direct Slab slab/page allocation
#include "hash_meta.h"                     // Issue #5146: FNV-1a content index
#include "utf8_scalar.hh"                  // Issue #4548: code-point index cache
#include "core/gc_pause_trace.hh"          // Issue #5713: >1 ms SoA/index grow trace
#include "core/request_arena.hh"           // Issue #5714: request-arena string bulk release

namespace aura::compiler {

// ── Reference-validity contract (Issue #4717) ───────────────────────────
// A reference from LockedStringHeap::operator[] (or Evaluator::string_at,
// which is the payload door) stays valid, with the same bytes, while:
//   1. OTHER slots are minted — the store never moves a constructed slot,
//      and a mint publishes only the new slot, its block pointer and size_;
//   2. the same slot is read from any thread — the read path walks atomic
//      root/page/block pointers and touches only the slot's own bytes.
// It does NOT survive:
//   3. an in-place content write to that slot (mutable_string_at /
//      note_write): the writer's obligation, unchanged from pre-#4717;
//   4. a structural write — resize-shrink, clear, replace, or a reclaim
//      release/reuse. Those are quiescent-only (world stopped, or the
//      reclaim's mark proved the slot unreachable).
// A released slot that is re-minted is a NEW object; the reclaim only
// releases slots no live value references, so no correct program observes
// the previous content through it.
//
// ── Issue #4717: stable-address string slot storage ─────────────────────
//
// The pre-#4717 heap was a std::pmr::vector<std::string>. Growing it MOVED
// every element, so a reader that held a reference (string_at returns a
// reference into the heap) dereferenced freed storage the moment a sibling
// body minted. With the #4717 body mutex gone that is a live data race:
// TSan reports LockedStringHeap::mint_locked_impl (vector.tcc realloc)
// against LockedStringHeap::data() (the span view).
//
// StringSlotStore fixes the mechanism: a slot, once constructed, never
// moves and is never destroyed until a structural write that requires
// quiescence (clear / replace / resize-shrink). Storage is
//
//     root[page]  -> page[block] -> block[slot]
//
//   * `root_` is a fixed array of atomic page pointers, sized once at
//     construction and never moved;
//   * a page is a fixed array of atomic block pointers, allocated on the
//     first slot that needs it and never moved;
//   * a block is kBlockSlots StringSlot slots, allocated on demand.
//
// Publication: a block pointer is stored with release AFTER its elements
// exist, and size_ is stored with release after the element write. A
// reader walks root -> page -> block with acquire loads and then touches
// ONLY that slot's std::string. It never reads the container metadata a
// mint mutates (the old vector's data/size pointers), which is what makes
// a concurrent mint plus read data-race free instead of merely unlikely.
//
// Writer discipline: emplace_back / resize-grow / assign are single-writer.
// The shared heap serializes writers on its bound mutex; a per-fiber arena
// is unbound and owned by one fiber. destroy paths (clear / replace /
// resize-shrink) require quiescence (world stopped), same as before.
// Issue #5856: one string slot without a per-value heap allocation for
// short content. A slot is 40 bytes and a block stays one contiguous
// array (512 slots = 20 KiB):
//
//   bytes 0 .. 7   atomic std::string* (null = inline mode)
//   bytes 8 .. 38  inline content (30 bytes max) + NUL terminator
//   byte 39        inline length 0..30
//
// Content of at most kInlineBytes bytes — every 19-char timestamp, PG
// text value, symbol and key that used to cost a malloc because libstdc++
// SSO stops at 15 — lives inside the slot. A longer value gets one
// std::string object (its buffer is the content), which also gives
// mutable_string_at() an address to hand out for in-place writes.
// materialize() is the only path that turns an inline slot into a long one;
// reads through view() never allocate.
class StringSlot {
public:
    static constexpr std::size_t kInlineBytes = 30;
    static constexpr std::size_t kStorageBytes = 40;

    StringSlot() noexcept { inl_[0] = '\0'; }
    explicit StringSlot(std::string_view s) { assign(s); }
    explicit StringSlot(const std::string& s) { assign(std::string_view(s)); }
    explicit StringSlot(std::string&& s) { assign(std::move(s)); }
    explicit StringSlot(const char* s) { assign(std::string_view(s == nullptr ? "" : s)); }
    StringSlot(const StringSlot& o) { assign(o.view()); }
    StringSlot& operator=(const StringSlot& o) {
        if (this != &o)
            assign(o.view());
        return *this;
    }
    ~StringSlot() { delete long_.load(std::memory_order_acquire); }

    // True while the content lives in a lazily allocated std::string.
    [[nodiscard]] bool is_long() const noexcept {
        return long_.load(std::memory_order_acquire) != nullptr;
    }
    [[nodiscard]] std::size_t size() const noexcept {
        if (const std::string* p = long_.load(std::memory_order_acquire))
            return p->size();
        return len_;
    }
    [[nodiscard]] bool empty() const noexcept { return size() == 0; }
    [[nodiscard]] const char* data() const noexcept {
        if (const std::string* p = long_.load(std::memory_order_acquire))
            return p->data();
        return &inl_[0];
    }
    [[nodiscard]] const char* c_str() const noexcept {
        if (const std::string* p = long_.load(std::memory_order_acquire))
            return p->c_str();
        return &inl_[0];
    }
    // The allocation-free read door. The view points either at the slot's
    // inline bytes (stable for the slot's lifetime) or at the long string
    // object; both survive a concurrent mint of another slot.
    [[nodiscard]] std::string_view view() const noexcept {
        if (const std::string* p = long_.load(std::memory_order_acquire))
            return std::string_view{*p};
        return std::string_view{&inl_[0], len_};
    }
    operator std::string_view() const noexcept { return view(); }
    operator std::string() const { return {view().data(), view().size()}; }

    char& operator[](std::size_t i) noexcept {
        if (std::string* p = long_.load(std::memory_order_acquire))
            return (*p)[i];
        return inl_[i];
    }
    char operator[](std::size_t i) const noexcept { return view()[i]; }
    static constexpr std::size_t npos = static_cast<std::size_t>(-1);
    [[nodiscard]] std::size_t find(std::string_view pat, std::size_t pos = 0) const noexcept {
        return view().find(pat, pos);
    }
    [[nodiscard]] std::size_t rfind(std::string_view pat, std::size_t pos = npos) const noexcept {
        return view().rfind(pat, pos);
    }
    [[nodiscard]] std::size_t find_first_of(std::string_view set,
                                            std::size_t pos = 0) const noexcept {
        return view().find_first_of(set, pos);
    }
    [[nodiscard]] std::size_t find_last_of(std::string_view set,
                                           std::size_t pos = npos) const noexcept {
        return view().find_last_of(set, pos);
    }
    [[nodiscard]] std::size_t find_first_not_of(std::string_view set,
                                                std::size_t pos = 0) const noexcept {
        return view().find_first_not_of(set, pos);
    }
    [[nodiscard]] std::size_t find_last_not_of(std::string_view set,
                                               std::size_t pos = npos) const noexcept {
        return view().find_last_not_of(set, pos);
    }
    [[nodiscard]] std::string substr(std::size_t pos = 0, std::size_t n = npos) const {
        const auto part = view().substr(pos, n);
        return {part.data(), part.size()};
    }
    [[nodiscard]] bool starts_with(std::string_view p) const noexcept {
        return view().starts_with(p);
    }
    [[nodiscard]] bool ends_with(std::string_view p) const noexcept { return view().ends_with(p); }
    [[nodiscard]] bool contains(std::string_view p) const noexcept { return view().contains(p); }
    [[nodiscard]] int compare(std::string_view o) const noexcept { return view().compare(o); }
    [[nodiscard]] char* begin() noexcept {
        if (std::string* p = long_.load(std::memory_order_acquire))
            return p->data();
        return &inl_[0];
    }
    [[nodiscard]] char* end() noexcept { return begin() + size(); }
    [[nodiscard]] const char* begin() const noexcept { return data(); }
    [[nodiscard]] const char* end() const noexcept { return data() + size(); }

    [[nodiscard]] bool operator==(std::string_view o) const noexcept { return view() == o; }
    [[nodiscard]] bool operator!=(std::string_view o) const noexcept { return view() != o; }
    [[nodiscard]] bool operator==(const StringSlot& o) const noexcept { return view() == o.view(); }
    [[nodiscard]] bool operator!=(const StringSlot& o) const noexcept { return view() != o.view(); }
    friend bool operator==(std::string_view a, const StringSlot& b) noexcept {
        return a == b.view();
    }
    friend bool operator!=(std::string_view a, const StringSlot& b) noexcept {
        return a != b.view();
    }

    // Fresh-slot append: the slot is known empty. Same bytes as assign();
    // kept as a distinct door so a bulk append documents its invariant.
    void assign_fresh(std::string_view s) {
        if (s.size() <= kInlineBytes) {
            copy_inline(s);
            return;
        }
        long_.store(new std::string(s), std::memory_order_release);
    }
    void assign_fresh(const std::string& s) { assign(std::string_view(s)); }
    void assign_fresh(const char* s) { assign(std::string_view(s == nullptr ? "" : s)); }
    void assign_fresh(std::string&& s) { assign(std::move(s)); }
    void assign_fresh(const StringSlot& s) { assign(s.view()); }
    void assign_fresh() noexcept { clear(); }
    void assign() noexcept { clear(); }
    void assign(std::string_view s) {
        if (std::string* p = long_.load(std::memory_order_acquire)) {
            if (s.size() <= kInlineBytes) {
                // s may name the long object itself: copy before detaching.
                char tmp[kInlineBytes + 1];
                std::memcpy(&tmp[0], s.data(), s.size());
                tmp[s.size()] = '\0';
                {
                    const std::unique_ptr<std::string> old(
                        long_.exchange(nullptr, std::memory_order_acq_rel));
                }
                copy_inline(std::string_view(&tmp[0], s.size()));
                contract_assert(long_.load(std::memory_order_relaxed) == nullptr);
                return;
            }
            p->assign(s.data(), s.size());
            return;
        }
        if (s.size() <= kInlineBytes) {
            copy_inline(s);
            return;
        }
        auto* np = new std::string(s);
        long_.store(np, std::memory_order_release);
    }
    void assign(const std::string& s) { assign(std::string_view(s)); }
    void assign(const StringSlot& s) { assign(s.view()); }
    void assign(const char* s) { assign(std::string_view(s == nullptr ? "" : s)); }
    void assign(std::string&& s) {
        if (s.size() <= kInlineBytes) {
            // Issue #6198: detach any prior long allocation with exchange
            // before reusing the inline storage; otherwise the old pointer
            // leaks and readers can observe a mismatched long/inline slot.
            {
                const std::unique_ptr<std::string> old(
                    long_.exchange(nullptr, std::memory_order_acq_rel));
            }
            copy_inline(std::string_view(s));
            s.clear();
            contract_assert(long_.load(std::memory_order_relaxed) == nullptr);
            return;
        }
        if (std::string* p = long_.load(std::memory_order_acquire)) {
            *p = std::move(s);
            return;
        }
        auto* np = new std::string(std::move(s));
        long_.store(np, std::memory_order_release);
    }
    StringSlot& operator=(std::string_view s) {
        assign(s);
        return *this;
    }
    StringSlot& operator=(const std::string& s) {
        assign(std::string_view(s));
        return *this;
    }
    StringSlot& operator=(const char* s) {
        assign(s);
        return *this;
    }
    StringSlot& operator=(std::string&& s) {
        assign(std::move(s));
        return *this;
    }

    // Claimed-slot fill: hand over s's bytes (inline copy clears s; a long
    // value swaps into the slot's own std::string).
    bool assign_exchange(std::string& s) {
        if (s.size() <= kInlineBytes) {
            // Issue #6198: publish nullptr first (exchange acq_rel), then
            // delete the detached string — no delete-before-store UAF window.
            {
                const std::unique_ptr<std::string> old(
                    long_.exchange(nullptr, std::memory_order_acq_rel));
            }
            copy_inline(std::string_view(s));
            s.clear();
            contract_assert(long_.load(std::memory_order_relaxed) == nullptr);
            return true;
        }
        if (std::string* p = long_.load(std::memory_order_acquire)) {
            p->swap(s);
            return true;
        }
        auto* np = new std::string();
        np->swap(s);
        long_.store(np, std::memory_order_release);
        return true;
    }

    // In-place writer door: publish a std::string object ONCE, then hand
    // out its address (stable until a structural write). The publish is a
    // compare-exchange, so concurrent legacy reads materialize at most one
    // object and never observe a torn slot.
    std::string& materialize() {
        if (std::string* p = long_.load(std::memory_order_acquire))
            return *p;
        auto* np = new std::string(std::string_view(&inl_[0], len_));
        std::string* expected = nullptr;
        if (long_.compare_exchange_strong(expected, np, std::memory_order_acq_rel,
                                          std::memory_order_acquire))
            return *np;
        delete np;
        return *expected;
    }
    [[nodiscard]] const std::string& string_ref() const {
        return const_cast<StringSlot*>(this)->materialize();
    }
    // GC compaction: move the content out into the rebuilt heap and leave
    // this slot empty (the block is destroyed by assign()).
    std::string take_string() {
        if (std::string* p = long_.exchange(nullptr, std::memory_order_acq_rel)) {
            std::string out = std::move(*p);
            delete p;
            len_ = 0;
            inl_[0] = '\0';
            return out;
        }
        return {view().data(), view().size()};
    }
    void clear() noexcept {
        if (std::string* p = long_.exchange(nullptr, std::memory_order_acq_rel))
            delete p;
        len_ = 0;
        inl_[0] = '\0';
    }
    void poison(std::uint8_t byte) noexcept {
        if (std::string* p = long_.load(std::memory_order_acquire)) {
            if (!p->empty())
                std::memset(p->data(), byte, p->size());
        } else if (len_ != 0) {
            std::memset(&inl_[0], byte, len_);
        }
    }
    [[nodiscard]] std::size_t heap_bytes() const noexcept {
        if (const std::string* p = long_.load(std::memory_order_acquire))
            return sizeof(std::string) + p->capacity();
        return 0;
    }

private:
    void copy_inline(std::string_view s) noexcept {
        const auto n = s.size();
        std::memmove(&inl_[0], s.data(), n);
        inl_[n] = '\0';
        inl_[kInlineBytes] = '\0';
        len_ = static_cast<std::uint8_t>(n);
    }

    // The pointer is the slot's only mutable metadata; publishing it with a
    // release store / CAS is what makes a lazy materialize safe when two
    // readers race (the loser frees its own copy).
    std::atomic<std::string*> long_{nullptr};
    char inl_[kInlineBytes + 1];
    std::uint8_t len_ = 0;
};

static_assert(sizeof(StringSlot) == StringSlot::kStorageBytes,
              "#5856: slot layout changed unexpectedly");

class StringSlotStore {
public:
    using value_type = StringSlot;
    using size_type = std::size_t;

    static constexpr std::size_t kBlockSlotBits = 9; // 512 strings / block (20 KiB slab)
    static constexpr std::size_t kBlockSlots = std::size_t{1} << kBlockSlotBits;
    static constexpr std::size_t kBlockMask = kBlockSlots - 1;
    static constexpr std::size_t kPageBlockBits = 10; // 1024 blocks / page
    static constexpr std::size_t kPageBlocks = std::size_t{1} << kPageBlockBits;
    static constexpr std::size_t kPageBlockMask = kPageBlocks - 1;
    static constexpr std::size_t kRootPages = 1024;
    // 1024 pages * 1024 blocks * 512 slots.
    static constexpr std::size_t kMaxSlots = kRootPages * kPageBlocks * kBlockSlots;

    using Block = std::array<StringSlot, kBlockSlots>;

    static_assert(sizeof(Block) == kBlockSlots * sizeof(StringSlot),
                  "#5856: block is a plain array of slots");

    struct Page {
        std::atomic<Block*> blocks[kPageBlocks];
        Page() noexcept {
            for (auto& b : blocks)
                b.store(nullptr, std::memory_order_relaxed);
        }
    };

    StringSlotStore() noexcept { init_root(); }
    explicit StringSlotStore(std::pmr::memory_resource* r) noexcept
        : res_(r) {
        init_root();
    }
    StringSlotStore(const StringSlotStore&) = delete;
    StringSlotStore& operator=(const StringSlotStore&) = delete;
    StringSlotStore(StringSlotStore&&) = delete;
    StringSlotStore& operator=(StringSlotStore&&) = delete;
    ~StringSlotStore() { destroy_all(); }

    [[nodiscard]] size_type size() const noexcept { return size_.load(std::memory_order_acquire); }
    [[nodiscard]] bool empty() const noexcept { return size() == 0; }
    // Reserved capacity is not a heap-level concept any more: growth
    // allocates a block at a time. Kept for the vector-surface callers.
    [[nodiscard]] size_type capacity() const noexcept { return size(); }

    [[nodiscard]] StringSlot& operator[](size_type i) noexcept {
        return *const_cast<StringSlot*>(slot_ptr(i));
    }
    [[nodiscard]] const StringSlot& operator[](size_type i) const noexcept { return *slot_ptr(i); }
    StringSlot& at(size_type i) { return (*this)[i]; }
    const StringSlot& at(size_type i) const { return (*this)[i]; }
    // Issue #5856: allocation-free read door. A slot never moves, so the
    // view stays valid under the same contract as the old reference.
    [[nodiscard]] std::string_view view_at(size_type i) const noexcept {
        return slot_ptr(i)->view();
    }
    // Materializing read door for legacy `const std::string&` callers.
    [[nodiscard]] const std::string& string_ref_at(size_type i) const {
        const StringSlot* s = slot_ptr(i);
        if (s == &empty_slot()) [[unlikely]]
            return empty_string();
        return s->string_ref();
    }
    [[nodiscard]] std::string& mutable_string_at(size_type i) { return (*this)[i].materialize(); }
    [[nodiscard]] std::string take_string_at(size_type i) { return (*this)[i].take_string(); }
    void clear_at(size_type i) noexcept { (*this)[i].clear(); }
    void poison_at(size_type i, std::uint8_t byte) noexcept { (*this)[i].poison(byte); }
    // Issue #4714 Row 2: the slot's own storage, or nullptr when its block
    // was never allocated. A WRITE must use this and never operator[]:
    // operator[] substitutes the process-wide empty sentinel for a missing
    // block, and writing there would corrupt every reader of that sentinel.
    [[nodiscard]] StringSlot* writable_slot(size_type i) noexcept {
        Block* b = find_block(i);
        if (b == nullptr) [[unlikely]]
            return nullptr;
        return &(*b)[i & kBlockMask];
    }
    StringSlot& back() noexcept { return (*this)[size() - 1]; }
    const StringSlot& back() const noexcept { return (*this)[size() - 1]; }
    StringSlot& front() noexcept { return (*this)[0]; }
    const StringSlot& front() const noexcept { return (*this)[0]; }

    // Append one slot. Returns its index. Single writer (the heap lock,
    // or the owning fiber on an unbound arena heap). Args may be a
    // string_view: a short value is copied into the slot with no malloc.
    template <class... Args> size_type emplace_back(Args&&... args) {
        const size_type i = size_.load(std::memory_order_relaxed);
        Block* b = ensure_block(i);
        if (b == nullptr) [[unlikely]]
            return kMaxSlots;
        (*b)[i & kBlockMask].assign(std::forward<Args>(args)...);
        size_.store(i + 1, std::memory_order_release);
        return i;
    }

    // Issue #5856: append a batch of short views to the tail in one
    // publication. Caller fills ids; returns the number appended (capped by
    // slot space). Single writer, same contract as emplace_back.
    size_type append_views_bulk(std::span<const std::string_view> views,
                                std::span<std::uint64_t> ids) {
        const size_type start = size_.load(std::memory_order_relaxed);
        size_type n = std::min({views.size(), ids.size(), kMaxSlots - start});
        if (n == 0)
            return 0;
        Block* b = nullptr;
        auto cur_blk = static_cast<size_type>(-1);
        for (size_type k = 0; k < n; ++k) {
            const size_type i = start + k;
            const size_type blk = i >> kBlockSlotBits;
            if (blk != cur_blk) {
                b = ensure_block(i);
                if (b == nullptr) [[unlikely]] {
                    n = k;
                    break;
                }
                cur_blk = blk;
            }
            (*b)[i & kBlockMask].assign_fresh(views[k]);
            ids[k] = static_cast<std::uint64_t>(i);
        }
        if (n != 0)
            size_.store(start + n, std::memory_order_release);
        return n;
    }

    // Grow with empty slots / shrink (destroys the tail: quiescent only).
    void resize(size_type n) {
        const size_type cur = size_.load(std::memory_order_relaxed);
        if (n > cur) {
            size_type i = cur;
            while (i < n) {
                Block* b = ensure_block(i);
                if (b == nullptr) [[unlikely]] {
                    n = i; // slot space exhausted: publish what exists
                    break;
                }
                // Fresh Blocks are constructed with empty StringSlots and
                // shrink already cleared any slot that can be re-grown, so
                // only block boundaries need touching here (Issue #6112).
                i = std::min(n, ((i >> kBlockSlotBits) + 1) << kBlockSlotBits);
            }
        } else {
            for (size_type i = n; i < cur; ++i) {
                Block* b = find_block(i);
                if (b != nullptr)
                    (*b)[i & kBlockMask].clear();
            }
        }
        size_.store(n, std::memory_order_release);
    }

    void clear() noexcept { destroy_all(); }

    // Issue #5738: release trailing completely-unused Blocks above keep_slots
    // under STW quiescence so RegionMemoryResource can return their 32 KiB
    // mappings back to the OS instead of retaining high-water string blocks.
    std::size_t release_blocks_above(size_type keep_slots) noexcept {
        const size_type keep_blocks = (keep_slots + kBlockSlots - 1) >> kBlockSlotBits;
        std::size_t freed_blocks = 0;
        for (size_type p = 0; p < kRootPages; ++p) {
            Page* page = root_[p].load(std::memory_order_relaxed);
            if (page == nullptr)
                continue;
            const size_type page_base_blk = p << kPageBlockBits;
            bool any_live = false;
            for (size_type k = 0; k < kPageBlocks; ++k) {
                const size_type blk_idx = page_base_blk + k;
                Block* b = page->blocks[k].load(std::memory_order_relaxed);
                if (b == nullptr)
                    continue;
                if (blk_idx >= keep_blocks) {
                    std::destroy_at(b);
                    (void)aura::region_heap::global_heap().free_large_direct(b);
                    page->blocks[k].store(nullptr, std::memory_order_release);
                    ++freed_blocks;
                } else {
                    any_live = true;
                }
            }
            if (!any_live && page_base_blk >= keep_blocks) {
                std::destroy_at(page);
                (void)aura::region_heap::global_heap().free_large_direct(page);
                root_[p].store(nullptr, std::memory_order_release);
            }
        }
        return freed_blocks;
    }

    // Install a bulk-built heap (GC compaction). Quiescent only.
    void assign(std::pmr::vector<std::string>&& src) {
        destroy_all();
        for (auto& s : src)
            (void)emplace_back(std::move(s));
    }

    void shrink_to_fit() noexcept {}
    void reserve(size_type) noexcept {}
    [[nodiscard]] std::pmr::memory_resource* resource() const noexcept { return res_; }

    // Issue #5636: resident-side bytes of pages, blocks, and long-string
    // buffers. Snapshot only. An inline slot contributes no extra bytes:
    // its content lives in the block itself (Issue #5856).
    [[nodiscard]] std::size_t account_bytes() const noexcept {
        std::size_t bytes = 0;
        const size_type n = size();
        for (size_type p = 0; p < kRootPages; ++p) {
            Page* page = root_[p].load(std::memory_order_acquire);
            if (page == nullptr)
                continue;
            bytes += sizeof(Page);
            for (size_type k = 0; k < kPageBlocks; ++k) {
                Block* b = page->blocks[k].load(std::memory_order_acquire);
                if (b == nullptr)
                    continue;
                bytes += sizeof(Block);
            }
        }
        for (size_type i = 0; i < n; ++i)
            bytes += slot_ptr(i)->heap_bytes();
        return bytes;
    }

private:
    static const StringSlot& empty_slot() noexcept {
        static const StringSlot kEmpty;
        return kEmpty;
    }
    static const std::string& empty_string() noexcept {
        static const std::string kEmpty;
        return kEmpty;
    }
    void init_root() noexcept {
        for (auto& p : root_)
            p.store(nullptr, std::memory_order_relaxed);
    }
    [[nodiscard]] Block* find_block(size_type i) const noexcept {
        const size_type blk = i >> kBlockSlotBits;
        const size_type pg = blk >> kPageBlockBits;
        if (pg >= kRootPages) [[unlikely]]
            return nullptr;
        Page* page = root_[pg].load(std::memory_order_acquire);
        if (page == nullptr) [[unlikely]]
            return nullptr;
        return page->blocks[blk & kPageBlockMask].load(std::memory_order_acquire);
    }
    [[nodiscard]] const StringSlot* slot_ptr(size_type i) const noexcept {
        Block* b = find_block(i);
        if (b == nullptr) [[unlikely]]
            return &empty_slot();
        return &(*b)[i & kBlockMask];
    }
    // Single-writer growth: allocate the page / block this slot needs and
    // publish it with a release store.
    Block* ensure_block(size_type i) {
        const size_type blk = i >> kBlockSlotBits;
        const size_type pg = blk >> kPageBlockBits;
        if (pg >= kRootPages) [[unlikely]]
            return nullptr;
        Page* page = root_[pg].load(std::memory_order_relaxed);
        if (page == nullptr) {
            // Issue #6112: pages come straight from RegionHeap's L3 direct
            // slab path (no pmr virtual dispatch / new_delete_resource split,
            // and no pollution of the L2 region fragmentation histogram).
            void* page_mem = aura::region_heap::global_heap().alloc_large_direct(sizeof(Page));
            if (page_mem == nullptr) [[unlikely]]
                throw std::bad_alloc();
            page = std::construct_at(static_cast<Page*>(page_mem));
            root_[pg].store(page, std::memory_order_release);
        }
        Block* b = page->blocks[blk & kPageBlockMask].load(std::memory_order_relaxed);
        if (b == nullptr) {
            // 512 * 40 B = 20 KiB slab via RegionHeap L3 direct mmap.
            void* block_mem = aura::region_heap::global_heap().alloc_large_direct(sizeof(Block));
            if (block_mem == nullptr) [[unlikely]]
                throw std::bad_alloc();
            b = std::construct_at(static_cast<Block*>(block_mem));
            page->blocks[blk & kPageBlockMask].store(b, std::memory_order_release);
        }
        return b;
    }
    void destroy_all() noexcept {
        for (size_type p = 0; p < kRootPages; ++p) {
            Page* page = root_[p].load(std::memory_order_relaxed);
            if (page == nullptr)
                continue;
            for (size_type k = 0; k < kPageBlocks; ++k) {
                Block* b = page->blocks[k].load(std::memory_order_relaxed);
                if (b == nullptr)
                    continue;
                // Issue #4717: destroy the Block exactly ONCE. The
                // resource path must destroy the placement-new'd Block by
                // hand (deallocate does not run a destructor); the
                // non-resource path must NOT, because delete b runs
                // ~Block itself — doing both freed every string in the
                // block twice (glibc "double free or corruption (!prev)"
                // for any block holding a string past SSO, which is every
                // heap used without a memory resource).
                // #4936: both paths now go through one memory resource, so
                // destroy + deallocate is the single release path.
                std::destroy_at(b);
                (void)aura::region_heap::global_heap().free_large_direct(b);
                page->blocks[k].store(nullptr, std::memory_order_relaxed);
            }
            std::destroy_at(page);
            (void)aura::region_heap::global_heap().free_large_direct(page);
            root_[p].store(nullptr, std::memory_order_relaxed);
        }
        size_.store(0, std::memory_order_release);
    }

    std::pmr::memory_resource* res_ = nullptr;
    std::atomic<Page*> root_[kRootPages];
    std::atomic<size_type> size_{0};
};
class LockedStringHeap {
public:
    using Vec = std::pmr::vector<std::string>;
    using value_type = StringSlot;
    using size_type = std::size_t;
    using reference = StringSlot&;
    using const_reference = const StringSlot&;
    // Issue #4717: slots are stable but not contiguous, so iteration is
    // index-based (the range-for surface only ever read the slots).
    // Issue #5856: dereference still yields a std::string reference for the
    // legacy surface (materializing a short slot on first use); the
    // allocation-free door is view_at().
    struct iterator {
        LockedStringHeap* h = nullptr;
        std::size_t i = 0;
        std::string& operator*() const { return (*h)[i].materialize(); }
        iterator& operator++() {
            ++i;
            return *this;
        }
        bool operator!=(const iterator& o) const { return i != o.i; }
    };
    struct const_iterator {
        const LockedStringHeap* h = nullptr;
        std::size_t i = 0;
        const std::string& operator*() const { return h->string_ref_at(i); }
        const_iterator& operator++() {
            ++i;
            return *this;
        }
        bool operator!=(const const_iterator& o) const { return i != o.i; }
    };
    using MintHook = void (*)(void* ctx, std::size_t idx) noexcept;
    // Called under the heap lock for every claimed slot that is published
    // (close_locked). The GC uses it to mark the slot live for an active
    // incremental cycle: a slot claimed before the cycle started is skipped
    // by the sweep while claimed, then becomes visible only here.
    using PublishHook = void (*)(void* ctx, std::uint64_t idx) noexcept;
    // Issue #6095: called under the heap lock to test whether a slot is
    // owned by a live RequestArena frame. Arena-owned slots are ephemeral
    // and bulk-freed on frame exit, so they must never enter or be returned
    // from the cross-fiber global content dedup index.
    using ArenaOwnedHook = bool (*)(void* ctx, std::uint64_t idx) noexcept;

    LockedStringHeap() = default;
    explicit LockedStringHeap(std::pmr::memory_resource* r)
        : v_(r) {}
    LockedStringHeap(std::pmr::memory_resource* r, std::recursive_mutex* m)
        : v_(r)
        , mu_(m) {}
    LockedStringHeap(const LockedStringHeap&) = delete;
    LockedStringHeap& operator=(const LockedStringHeap&) = delete;
    LockedStringHeap(LockedStringHeap&&) = delete;
    LockedStringHeap& operator=(LockedStringHeap&&) = delete;
    ~LockedStringHeap() {
        if (alive_)
            alive_->store(false, std::memory_order_release);
        std::lock_guard<std::mutex> lk(string_tlab_mu_);
        for (auto& node : string_tlab_nodes_) {
            StringBatchReturn* batch = node ? node->take_returns() : nullptr;
            while (batch != nullptr) {
                StringBatchReturn* next = batch->next;
                delete batch;
                batch = next;
            }
        }
        string_tlab_nodes_.clear();
    }

    // Issue #4428: called under the lock with the minted index.
    void set_mint_hook(MintHook fn, void* ctx) noexcept {
        hook_ = fn;
        hook_ctx_ = ctx;
    }
    void set_publish_hook(PublishHook fn, void* ctx) noexcept {
        publish_hook_ = fn;
        publish_ctx_ = ctx;
    }
    void set_arena_owned_hook(ArenaOwnedHook fn, void* ctx) noexcept {
        arena_owned_hook_ = fn;
        arena_owned_ctx_ = ctx;
    }
    [[nodiscard]] std::recursive_mutex* mutex() const noexcept { return mu_; }

    // Issue #4714: optional measurement hook. Every Guard that ACTUALLY
    // takes the mutex increments the bound counter, so a per-fiber
    // (unbound, mu_ == nullptr) nursery can prove it never locks instead
    // of asserting it by construction. Null = no measurement.
    void set_lock_observer(std::atomic<std::uint64_t>* obs) noexcept { lock_observer_ = obs; }
    [[nodiscard]] std::atomic<std::uint64_t>* lock_observer() const noexcept {
        return lock_observer_;
    }
    // Issue #6112: per-worker StringTlabNode owned by this heap. The TLS
    // lookup keeps one node per (heap, worker thread); the heap's registry
    // lets GC/safepoint drains absorb every worker's MPSC remote returns.
    [[nodiscard]] StringTlabNode* worker_string_tlab() noexcept {
        struct TlsEntry {
            const LockedStringHeap* heap = nullptr;
            std::shared_ptr<std::atomic<bool>> alive;
            StringTlabNode* node = nullptr;
        };
        static thread_local std::array<TlsEntry, 4> tls{};
        for (auto& entry : tls) {
            if (entry.heap == this && entry.alive && entry.alive->load(std::memory_order_acquire))
                return entry.node;
        }
        auto fresh = std::unique_ptr<StringTlabNode>(new (std::nothrow) StringTlabNode());
        if (!fresh)
            return nullptr;
        StringTlabNode* raw = fresh.get();
        {
            std::lock_guard<std::mutex> lk(string_tlab_mu_);
            string_tlab_nodes_.push_back(std::move(fresh));
        }
        TlsEntry* slot = nullptr;
        for (auto& entry : tls) {
            if (entry.heap == nullptr || !entry.alive ||
                !entry.alive->load(std::memory_order_acquire)) {
                slot = &entry;
                break;
            }
        }
        if (slot == nullptr)
            slot = &tls[0];
        *slot = TlsEntry{this, alive_, raw};
        return raw;
    }
    // Issue #6112: hand a closed fiber batch to the worker MPSC stack. The
    // batch is absorbed later in bulk by the worker's next claim or by a GC
    // safepoint drain, so publish/drop never take the shared heap lock.
    // Issue #6112: aggregate per-worker slab mint counters (contention-free
    // on the mint hot path) plus the fallback global counter.
    [[nodiscard]] std::uint64_t slab_mint_count() const noexcept {
        std::uint64_t total = fallback_slab_mints_.load(std::memory_order_relaxed);
        std::lock_guard<std::mutex> lk(const_cast<std::mutex&>(string_tlab_mu_));
        for (const auto& node : string_tlab_nodes_) {
            if (node)
                total += node->slab_mints.load(std::memory_order_relaxed);
        }
        return total;
    }
    void note_slab_mint_no_worker() noexcept {
        fallback_slab_mints_.fetch_add(1, std::memory_order_relaxed);
    }
    void enqueue_deferred_close(std::vector<std::uint64_t>&& slots, std::size_t next_index,
                                void (*unstamp)(void*, std::span<const std::uint64_t>),
                                void* unstamp_ctx) {
        if (slots.empty())
            return;
        auto* batch = new (std::nothrow) StringBatchReturn();
        if (batch == nullptr) [[unlikely]] {
            const auto filled =
                std::span<const std::uint64_t>(slots.data(), std::min(next_index, slots.size()));
            const auto unused = std::span<const std::uint64_t>(slots.data() + filled.size(),
                                                               slots.size() - filled.size());
            (void)close_claimed_batch(filled, unused,
                                      [unstamp, unstamp_ctx](std::span<const std::uint64_t> s) {
                                          if (unstamp)
                                              unstamp(unstamp_ctx, s);
                                      });
            return;
        }
        batch->slots = std::move(slots);
        batch->next_index = next_index;
        batch->unstamp = unstamp;
        batch->unstamp_ctx = unstamp_ctx;
        StringTlabNode* node = worker_string_tlab();
        if (node == nullptr) [[unlikely]] {
            StringBatchReturn* raw = batch;
            auto owned = std::unique_ptr<StringBatchReturn>(raw);
            const auto filled = std::span<const std::uint64_t>(
                owned->slots.data(), std::min(owned->next_index, owned->slots.size()));
            const auto unused = std::span<const std::uint64_t>(owned->slots.data() + filled.size(),
                                                               owned->slots.size() - filled.size());
            (void)close_claimed_batch(filled, unused,
                                      [unstamp, unstamp_ctx](std::span<const std::uint64_t> s) {
                                          if (unstamp)
                                              unstamp(unstamp_ctx, s);
                                      });
            return;
        }
        node->push_return(batch);
        const auto pending = node->remote_pushed.load(std::memory_order_relaxed) -
                             node->remote_absorbed.load(std::memory_order_relaxed);
        if (pending >= ::aura::scale::kOneK) [[unlikely]]
            drain_deferred_closes();
    }
    void drain_deferred_closes() {
        Guard g(mu_, lock_observer_);
        drain_deferred_closes_locked_impl();
    }

    // The only growth path. Returns the index of the new string.
    //
    // Issue #4608: a slot that the reclaim proved unreachable is
    // reused instead of growing the heap. Without the reuse path a
    // program that minted and dropped strings kept one slot per
    // string until exit (~70 bytes per string: the slot object, the
    // #4428 owner record and the vector's growth slack).
    template <class... Args> std::uint64_t mint(Args&&... args) {
        Guard g(mu_, lock_observer_);
        return mint_locked_impl(true, true, true, std::forward<Args>(args)...);
    }

    // Issue #4714: the append half of mint() WITHOUT taking the mutex.
    // The caller holds mutex() for the whole batch (copy-on-send
    // promotion deep-copies N nursery strings under one acquisition; N
    // recursive re-locks cost ~60 ns each and dominated the batch).
    // Same obligation as unsafe_storage(): hold the lock, or the heap is
    // unbound (single-owner).
    template <class... Args> std::uint64_t mint_locked(Args&&... args) {
        return mint_locked_impl(true, true, true, std::forward<Args>(args)...);
    }

    // Bulk cells (#5543). Caller holds the lock. The slot is not entered
    // in the content index (find_content keeps the earliest indexed hit;
    // note_write indexes a later in-place edit). The mint hook does not
    // run: the caller accounts the batch once and stamps tenants itself
    // when those stamps are observable.
    template <class... Args> std::uint64_t mint_locked_bulk(Args&&... args) {
        return mint_locked_impl(false, false, true, std::forward<Args>(args)...);
    }

    // Issue #5856: a bulk mint that leaves the per-value perf counter to the
    // caller, which records the whole batch in one call. Same slot/index
    // semantics as mint_locked_bulk.
    template <class... Args> std::uint64_t mint_locked_bulk_silent(Args&&... args) {
        return mint_locked_impl(false, false, false, std::forward<Args>(args)...);
    }

    // Issue #5856: range mint for a bulk string batch (make_rows_typed).
    // Caller holds mu_ (or owns an unbound heap). Reused free slots are
    // filled one by one; the append tail is published once. No index, hook
    // or perf work: the caller accounts/roots the batch, exactly like
    // mint_locked_bulk_silent.
    std::size_t mint_views_bulk(std::span<const std::string_view> views,
                                std::span<std::uint64_t> ids) {
        const std::size_t n = std::min(views.size(), ids.size());
        auto stamp_mint_serial_locked = [this](std::size_t idx) {
            const auto serial = ++mint_serial_next_;
            if (mint_serial_.size() <= idx)
                mint_serial_.resize(idx + 1, 0);
            mint_serial_[idx] = serial;
        };
        std::size_t done = 0;
        while (done < n && !free_slots_.empty()) {
            const auto idx = free_slots_.back();
            free_slots_.pop_back();
            if (idx >= v_.size()) [[unlikely]]
                continue;
            if (idx < slot_free_.size())
                slot_free_[idx] = 0;
            unindex_slot_locked(idx);
            invalidate_cp_index_locked(idx);
            v_[idx].assign(views[done]);
            // Issue #6006: a reused free slot is a fresh mint; without its
            // serial a concurrent incremental sweep can clear it.
            stamp_mint_serial_locked(idx);
            ids[done++] = static_cast<std::uint64_t>(idx);
        }
        if (done < n) {
            const auto appended = v_.append_views_bulk(views.subspan(done), ids.subspan(done));
            for (std::size_t k = done; k < done + appended; ++k)
                stamp_mint_serial_locked(static_cast<std::size_t>(ids[k]));
            done += appended;
        }
        if (slot_free_.size() < v_.size())
            slot_free_.resize(v_.size(), 0);
        return done;
    }

    // ── Issue #4714 Row 2: exclusive slot batches (the production mint) ──
    // claim_slots takes the ONE lock acquisition of a batch; every slot it
    // returns is then exclusively owned by the caller, which fills it with
    // write_claimed_slot() (NO lock) and either publishes it or returns it
    // with release_claimed_slots(). That is what lets two fibers mint
    // strings concurrently without serializing on alloc_storage_lock_: the
    // payload stays a plain space-0 index (no new tag, no second index
    // space), the slot's storage lives in this heap, and no other thread
    // can observe or touch a claimed slot until its owner publishes a value
    // that names it.
    //
    // Owner contract (Evaluator::fiber_slab_mint):
    //   * write_generation() must still match the value seen at claim time
    //     (a structural write — resize-shrink / clear / compaction — moved
    //     the slots otherwise, and the claim is re-taken);
    //   * a slot may be returned only when no value references it, which the
    //     publish tail and the fiber-exit path both know.
    // `prev_filled`/`prev_unused` close the batch the caller is done with
    // under the SAME lock acquisition: a fiber owns at most one open batch,
    // so a refill disclaims the exhausted one instead of leaking its claim
    // flags (a claimed slot is skipped by the reclaim forever).
    template <class StampFn, class OnRelease>
    std::vector<std::uint64_t> claim_slots(std::size_t n,
                                           std::span<const std::uint64_t> prev_filled,
                                           std::span<const std::uint64_t> prev_unused,
                                           StampFn&& stamp, OnRelease&& on_unused) {
        std::vector<std::uint64_t> out;
        Guard g(mu_, lock_observer_); // ONE shared-heap lock for the batch
        close_locked(prev_filled, prev_unused, on_unused);
        if (n == 0)
            return out;
        out = allocate_claimed_slots_locked(n);
        if (!out.empty())
            stamp(std::span<const std::uint64_t>(out.data(), out.size()));
        return out;
    }

    // Issue #6112: per-worker StringTlab slice. The worker node keeps a
    // larger claimed pool; a short-lived fiber's first batch is sliced from
    // it under one shared lock per pool refill instead of one per fiber.
    // `stamp` runs under the lock for the exact borrowed slice (matching
    // claim_slots' tenant/owner contract); unused leftovers never stamped.
    template <class StampFn>
    std::vector<std::uint64_t> claim_worker_slice(StringTlabNode* node, std::size_t n,
                                                  StampFn&& stamp) {
        std::vector<std::uint64_t> out;
        if (node == nullptr || n == 0)
            return out;
        Guard g(mu_, lock_observer_);
        {
            std::lock_guard<std::mutex> pl(node->pool_mu);
            if (node->pool.size() - node->pool_pos < n) {
                if (node->pool_pos < node->pool.size()) {
                    const auto rem = std::span<const std::uint64_t>(
                        node->pool.data() + node->pool_pos, node->pool.size() - node->pool_pos);
                    close_locked(std::span<const std::uint64_t>{}, rem,
                                 [](std::span<const std::uint64_t>) {});
                }
                node->pool.clear();
                node->pool_pos = 0;
                const std::size_t take = std::max(n, StringTlabNode::kPoolSlots);
                node->pool = allocate_claimed_slots_locked(take);
                if (node->pool.empty())
                    return out;
            }
            out.assign(node->pool.begin() + static_cast<std::ptrdiff_t>(node->pool_pos),
                       node->pool.begin() + static_cast<std::ptrdiff_t>(node->pool_pos + n));
            node->pool_pos += n;
        }
        stamp(std::span<const std::uint64_t>(out.data(), out.size()));
        return out;
    }
    // Fast slice borrow for stamp-free heaps: no shared heap lock while the
    // worker pool already has n slots; empty means the caller must take the
    // locked refill path above.
    std::vector<std::uint64_t> claim_worker_slice_unlocked(StringTlabNode* node, std::size_t n) {
        std::vector<std::uint64_t> out;
        if (node == nullptr || n == 0)
            return out;
        std::lock_guard<std::mutex> pl(node->pool_mu);
        if (node->pool.size() - node->pool_pos < n)
            return out;
        out.assign(node->pool.begin() + static_cast<std::ptrdiff_t>(node->pool_pos),
                   node->pool.begin() + static_cast<std::ptrdiff_t>(node->pool_pos + n));
        node->pool_pos += n;
        return out;
    }

private:
    std::vector<std::uint64_t> allocate_claimed_slots_locked(std::size_t n) {
        std::vector<std::uint64_t> out;
        out.reserve(n);
        // (1) Released slots first: the reclaim proved no live value
        // references them, so they are free for exclusive reuse (#4608).
        while (out.size() < n && !free_slots_.empty()) {
            const auto idx = free_slots_.back();
            free_slots_.pop_back();
            if (idx >= v_.size()) [[unlikely]]
                continue;
            if (idx < slot_free_.size())
                slot_free_[idx] = 0;
            set_claimed_locked(idx, true);
            invalidate_cp_index_locked(idx);
            unindex_slot_locked(idx);
            v_.clear_at(idx); // already empty; defensive
            out.push_back(static_cast<std::uint64_t>(idx));
        }
        // (2) Then the append tail, in one bulk growth. ensure_block() runs
        // under this lock, so the owner's later write never allocates and
        // never takes a lock; bulk-resizing claimed_/slot_free_/out avoids
        // per-slot reallocation and bookkeeping under the shared lock.
        if (out.size() < n) {
            const size_type start = v_.size();
            const size_type add = std::min(n - out.size(), StringSlotStore::kMaxSlots - start);
            if (add > 0) {
                v_.resize(start + add);
                slot_free_.resize(start + add, 0);
                claimed_.resize(start + add, 0);
                std::fill(claimed_.begin() + static_cast<std::ptrdiff_t>(start), claimed_.end(),
                          static_cast<std::uint8_t>(1));
                const size_t old_out = out.size();
                out.resize(old_out + add);
                for (size_type k = 0; k < add; ++k)
                    out[old_out + k] = static_cast<std::uint64_t>(start + k);
            }
        }
        return out;
    }

public:
    // Fill a claimed slot WITHOUT the lock: the caller is the slot's only
    // writer (see claim_slots). False when the index was invalidated by a
    // structural write or when its block is missing; `s` is then untouched
    // (swap, not move) so the caller can fall back to the locked mint.
    bool write_claimed_slot(std::uint64_t idx, std::string& s) {
        const auto i = static_cast<size_type>(idx);
        if (i >= v_.size()) [[unlikely]]
            return false;
        StringSlot* slot = v_.writable_slot(i);
        if (slot == nullptr) [[unlikely]]
            return false;
        return slot->assign_exchange(s);
    }

    // Close a claimed batch, ONE lock for the whole batch:
    //   * `filled` slots lose their claim but keep their content — they are
    //     ordinary shared slots from now on, so the file-heap reclaim owns
    //     their lifetime exactly as it owns every other slot's;
    //   * `unused` slots (never handed to a value) are emptied and go back
    //     on the free list;
    //   * on_unused() runs under the same lock for the caller's own
    //     index-parallel bookkeeping (the #4428 tenant record).
    // A batch abandoned because a structural write moved its indices is
    // closed with filled = all slots and an empty `unused`: the content
    // may name live strings after a compaction, so it is neither dropped
    // nor freed, only disclaimed.
    template <class OnRelease>
    std::size_t close_claimed_batch(std::span<const std::uint64_t> filled,
                                    std::span<const std::uint64_t> unused, OnRelease&& on_unused) {
        Guard g(mu_, lock_observer_);
        return close_locked(filled, unused, on_unused);
    }

private:
    void drain_deferred_closes_locked_impl() {
        std::lock_guard<std::mutex> lk(string_tlab_mu_);
        for (auto& up : string_tlab_nodes_) {
            if (!up)
                continue;
            {
                std::lock_guard<std::mutex> pl(up->pool_mu);
                if (up->pool_pos < up->pool.size()) {
                    const auto rem = std::span<const std::uint64_t>(up->pool.data() + up->pool_pos,
                                                                    up->pool.size() - up->pool_pos);
                    close_locked(std::span<const std::uint64_t>{}, rem,
                                 [](std::span<const std::uint64_t>) {});
                }
                up->pool.clear();
                up->pool_pos = 0;
            }
            StringBatchReturn* batch = up->take_returns();
            while (batch != nullptr) {
                StringBatchReturn* next = batch->next;
                const std::size_t next_index = std::min(batch->next_index, batch->slots.size());
                const auto filled = std::span<const std::uint64_t>(batch->slots.data(), next_index);
                const auto unused = std::span<const std::uint64_t>(
                    batch->slots.data() + next_index, batch->slots.size() - next_index);
                const auto unstamp = batch->unstamp;
                void* const unstamp_ctx = batch->unstamp_ctx;
                (void)close_locked(filled, unused,
                                   [unstamp, unstamp_ctx](std::span<const std::uint64_t> s) {
                                       if (unstamp)
                                           unstamp(unstamp_ctx, s);
                                   });
                up->remote_absorbed.fetch_add(1, std::memory_order_relaxed);
                delete batch;
                batch = next;
            }
        }
    }

    template <class OnRelease>
    std::size_t close_locked(std::span<const std::uint64_t> filled,
                             std::span<const std::uint64_t> unused, OnRelease&& on_unused) {
        size_type max_filled = 0;
        bool any_filled = false;
        for (const auto raw : filled) {
            const auto i = static_cast<size_type>(raw);
            if (i < v_.size() && i < claimed_.size()) {
                if (!any_filled || i > max_filled)
                    max_filled = i;
                any_filled = true;
            }
        }
        if (any_filled && mint_serial_.size() <= max_filled)
            mint_serial_.resize(max_filled + 1, 0);
        for (const auto raw : filled) {
            const auto i = static_cast<size_type>(raw);
            if (i < v_.size() && i < claimed_.size())
                claimed_[i] = 0;
            // Published now: the bytes are a real string. Index after the
            // claim bit drops, or find_content skips the slot as claimed.
            if (!(arena_owned_hook_ != nullptr && arena_owned_hook_(arena_owned_ctx_, raw)))
                index_slot_locked(i);
            if (i < mint_serial_.size())
                mint_serial_[i] = ++mint_serial_next_;
            if (publish_hook_)
                publish_hook_(publish_ctx_, static_cast<std::uint64_t>(i));
        }
        std::size_t released = 0;
        for (const auto raw : unused) {
            const auto i = static_cast<size_type>(raw);
            // Slot 0 is the immortal empty string (the default error-cause
            // sentinel): never released, exactly as release_unmarked has it.
            if (i == 0 || i >= v_.size()) [[unlikely]]
                continue;
            unindex_slot_locked(i);
            v_.clear_at(i);
            invalidate_cp_index_locked(i);
            if (slot_free_.size() < v_.size())
                slot_free_.resize(v_.size(), 0);
            if (!slot_free_[i]) {
                slot_free_[i] = 1;
                free_slots_.push_back(static_cast<std::uint32_t>(i));
            }
            if (i < claimed_.size())
                claimed_[i] = 0;
            ++released;
        }
        on_unused(unused);
        return released;
    }

public:
    [[nodiscard]] bool slot_is_claimed(size_type i) const noexcept {
        return i < claimed_.size() && claimed_[i] != 0;
    }
    [[nodiscard]] std::size_t claimed_slot_count() const noexcept { return claimed_.size(); }
    // Slots currently owned by a fiber batch (0 = no claim leaked). Test
    // door: takes the lock and counts, so it is O(heap) — never hot path.
    [[nodiscard]] std::size_t claimed_live_count() const {
        Guard g(mu_, lock_observer_);
        const_cast<LockedStringHeap*>(this)->drain_deferred_closes_locked_impl();
        std::size_t n = 0;
        for (const auto c : claimed_)
            if (c)
                ++n;
        return n;
    }

private:
    void set_claimed_locked(size_type i, bool claimed) {
        if (claimed_.size() <= i)
            claimed_.resize(i + 1, 0);
        claimed_[i] = claimed ? 1 : 0;
    }

    // `index`: enter the content index. `hook`: run the mint hook (tenant
    // stamp and the per-slot reclaim counter). Both are true for mint().
    template <class... Args>
    std::uint64_t mint_locked_impl(bool index, bool hook, bool perf, Args&&... args) {
        if (!free_slots_.empty()) {
            // Reuse a released slot. The swap drops the old content
            // (and its heap buffer) with the temporary, so a reused
            // slot never keeps the previous string's memory alive.
            const auto idx = free_slots_.back();
            free_slots_.pop_back();
            if (idx < slot_free_.size())
                slot_free_[idx] = 0;
            // Drop the index entry for the previous content before the
            // bytes change (#5146). A free slot is normally already
            // unindexed; this covers a slot that was freed without one.
            unindex_slot_locked(idx);
            v_[idx].assign(std::forward<Args>(args)...);
            {
                const auto serial = ++mint_serial_next_;
                if (mint_serial_.size() <= idx)
                    mint_serial_.resize(idx + 1, 0);
                mint_serial_[idx] = serial;
            }
            // Issue #4608 + #4548: the reused slot is a fresh content
            // write, so the cached code-point index for that slot
            // must go (the same obligation note_write carries for an
            // in-place write). A stale index would be trusted when
            // the new content has the same byte length.
            invalidate_cp_index_locked(idx);
            // Issue #4428: the owner stamp is rewritten by the hook,
            // so a reused slot never carries the previous owner's
            // tenant (the hook runs on the reuse path too).
            if (hook && hook_)
                hook_(hook_ctx_, idx);
            if (index && aura::req_arena::active_frame_id() == 0)
                index_slot_locked(idx);
            if (perf)
                aura::perf_obs::record_alloc(aura::perf_obs::AllocType::String,
                                             sizeof(StringSlot) + v_.view_at(idx).size());
            return static_cast<std::uint64_t>(idx);
        }
        const auto idx = v_.size();
        v_.emplace_back(std::forward<Args>(args)...);
        slot_free_.push_back(0);
        {
            const auto serial = ++mint_serial_next_;
            if (mint_serial_.size() <= idx)
                mint_serial_.resize(idx + 1, 0);
            mint_serial_[idx] = serial;
        }
        if (hook && hook_)
            hook_(hook_ctx_, idx);
        if (index && aura::req_arena::active_frame_id() == 0)
            index_slot_locked(idx);
        if (perf)
            aura::perf_obs::record_alloc(aura::perf_obs::AllocType::String,
                                         sizeof(StringSlot) + v_.view_at(idx).size());
        return static_cast<std::uint64_t>(idx);
    }

public:
    // ── Issue #4608: slot release / reuse ───────────────────────────
    // A string value is an index into this heap, so a slot may only
    // be recycled when no live value references it any more. The
    // reclaim (file-mode / tree-walker) proves that with the same
    // mark it uses for pairs, then hands the dead slots back here.

    // Mark-time snapshot of the free slots. release_unmarked uses it
    // to tell "already free" apart from "free and re-minted since
    // the mark" (a concurrent mint may pop a free slot; such a slot
    // holds a live string again and must not be released).
    [[nodiscard]] std::uint64_t mint_serial_limit() const {
        Guard g(mu_, lock_observer_);
        return mint_serial_next_;
    }

    [[nodiscard]] std::vector<std::uint8_t> free_slot_snapshot() const {
        Guard g(mu_, lock_observer_);
        const_cast<LockedStringHeap*>(this)->drain_deferred_closes_locked_impl();
        return slot_free_;
    }

    // Issue #5715: copy slot_free_ into a caller-owned buffer reusing its
    // capacity to avoid per-cycle mmap/page-fault pauses on multi-million heaps.
    void free_slot_snapshot_into(std::vector<std::uint8_t>& out) const {
        Guard g(mu_, lock_observer_);
        const_cast<LockedStringHeap*>(this)->drain_deferred_closes_locked_impl();
        out.assign(slot_free_.begin(), slot_free_.end());
    }

    // Issue #5715: bounded-slice string sweep for incremental GC.
    // Sweeps slots in [max(1, begin_idx), min(end_idx, seen.size(), v_.size())).
    // Returns {live_in_range, freed_in_range}.
    std::pair<std::size_t, std::size_t>
    release_unmarked_range(std::span<const aura::compiler::Mark> seen,
                           const std::vector<std::uint8_t>& free_at_mark, std::size_t begin_idx,
                           std::size_t end_idx, TenantStampArray* tenants = nullptr,
                           const std::vector<std::uint64_t>* arena_owners = nullptr,
                           std::uint64_t mint_limit = UINT64_MAX) {
        Guard g(mu_, lock_observer_);
        const auto limit = std::min({end_idx, seen.size(), v_.size()});
        const auto start = std::max<std::size_t>(1, begin_idx);
        std::size_t live = 0;
        std::size_t freed = 0;
        for (std::size_t i = start; i < limit; ++i) {
            if (aura::compiler::is_live(seen[i]) ||
                (arena_owners != nullptr && i < arena_owners->size() && (*arena_owners)[i] != 0) ||
                (mint_limit != UINT64_MAX && i < mint_serial_.size() &&
                 mint_serial_[i] > mint_limit)) {
                ++live;
                continue;
            }
            if (i < free_at_mark.size() && free_at_mark[i]) {
                if (tenants != nullptr && i < tenants->size() && slot_is_free(i))
                    (*tenants)[i] = 0;
                continue;
            }
            if (i < slot_free_.size() && slot_free_[i]) {
                if (tenants != nullptr && i < tenants->size())
                    (*tenants)[i] = 0;
                continue;
            }
            if (slot_is_claimed(i))
                continue;
            unindex_slot_locked(i);
            v_.clear_at(i);
            invalidate_cp_index_locked(i);
            if (i < slot_free_.size())
                slot_free_[i] = 1;
            if (tenants != nullptr && i < tenants->size())
                (*tenants)[i] = 0;
            free_slots_.push_back(static_cast<std::uint32_t>(i));
            ++freed;
        }
        return {live, freed};
    }

    // Release the slots the reclaim found unreachable: seen[i] != 0
    // means slot i is still referenced. Slots that were already free
    // at snapshot time are left alone (they are on the free list
    // already, or a concurrent mint re-used them). Returns the
    // number of slots that are still live after the release.
    std::size_t release_unmarked(std::span<const aura::compiler::Mark> seen,
                                 const std::vector<std::uint8_t>& free_at_mark,
                                 std::uint64_t mint_limit = UINT64_MAX) {
        Guard g(mu_, lock_observer_);
        const auto n = std::min(seen.size(), v_.size());
        std::size_t live = 0;
        for (std::size_t i = 1; i < n; ++i) {
            // Slot 0 is the immortal empty string (the default error
            // cause sentinel) — it is never released.
            if (aura::compiler::is_live(seen[i])) {
                ++live;
                continue;
            }
            if (mint_limit != UINT64_MAX && i < mint_serial_.size() &&
                mint_serial_[i] > mint_limit) {
                ++live;
                continue;
            }
            if (i < free_at_mark.size() && free_at_mark[i])
                continue; // already free (or re-minted since the mark)
            if (i < slot_free_.size() && slot_free_[i])
                continue; // already on the free list
            // Issue #4714 Row 2: a slot claimed by a live fiber's slab is
            // owned by that fiber — the fiber's values are fiber-local until
            // it publishes, so the mark cannot see them. Skipping the
            // release is what keeps the owner's next write from racing a
            // free-list reuse.
            if (slot_is_claimed(i))
                continue;
            // Drop the content index before the bytes go, so a lookup
            // cannot return this slot for its old text (#5146).
            unindex_slot_locked(i);
            // Drop the content: swapping in an empty string releases
            // the old heap buffer with the temporary.
            v_.clear_at(i);
            invalidate_cp_index_locked(i);
            if (i < slot_free_.size())
                slot_free_[i] = 1;
            free_slots_.push_back(static_cast<std::uint32_t>(i));
        }
        // Slots minted after the mark are newborn and stay live.
        if (v_.size() > n)
            live += (v_.size() - n);
        return live;
    }

    // Issue #5738: trim dead trailing slots after a mark/sweep (quiescent only)
    // and release any completely-empty trailing StringSlotStore blocks back to
    // RegionMemoryResource so physical RSS drops after allocation spikes.
    std::size_t trim_dead_tail_blocks(std::size_t marked_strings,
                                      TenantStampArray* tenants = nullptr) {
        size_type keep = 0;
        {
            Guard g(mu_, lock_observer_);
            drain_deferred_closes_locked_impl();
            if (v_.size() != marked_strings || v_.size() <= 1)
                return 0;
            keep = v_.size();
            while (keep > 1 && (keep - 1) < slot_free_.size() && slot_free_[keep - 1] != 0 &&
                   !slot_is_claimed(keep - 1)) {
                --keep;
            }
            if (v_.size() - keep < StringSlotStore::kBlockSlots)
                return 0;
        }
        resize(keep);
        std::size_t freed_blocks = 0;
        {
            Guard g(mu_, lock_observer_);
            freed_blocks = v_.release_blocks_above(keep);
            if (tenants != nullptr && tenants->size() > keep)
                tenants->resize(keep);
            if (slot_free_.capacity() >
                std::max<std::size_t>(keep * 4, ::aura::scale::kSixtyFourK)) {
                slot_free_.shrink_to_fit();
                free_slots_.shrink_to_fit();
                mint_serial_.shrink_to_fit();
                claimed_.shrink_to_fit();
                slot_indexed_.shrink_to_fit();
                slot_hash_.shrink_to_fit();
                dup_prev_.shrink_to_fit();
                dup_next_.shrink_to_fit();
                slot_chain_.shrink_to_fit();
                if (tenants != nullptr &&
                    tenants->capacity() >
                        std::max<std::size_t>(keep * 4, ::aura::scale::kSixtyFourK))
                    tenants->shrink_to_fit();
            }
        }
        return freed_blocks;
    }

    // Issue #5714: bulk-release unpromoted request-arena string slots in a
    // single lock acquisition, optionally poisoning string bytes before drop.
    std::size_t release_arena_slots(std::span<const std::size_t> ids, bool do_poison) {
        Guard g(mu_, lock_observer_);
        std::size_t released = 0;
        for (const std::size_t i : ids) {
            if (i == 0 || i >= v_.size())
                continue;
            if (i < slot_free_.size() && slot_free_[i])
                continue;
            if (slot_is_claimed(i))
                continue;
            unindex_slot_locked(i);
            if (do_poison && !v_.view_at(i).empty())
                v_.poison_at(i, aura::req_arena::kPoisonByte);
            v_.clear_at(i);
            invalidate_cp_index_locked(i);
            if (i < slot_free_.size())
                slot_free_[i] = 1;
            free_slots_.push_back(static_cast<std::uint32_t>(i));
            ++released;
        }
        return released;
    }

    // Number of slots currently on the free list (reusable).
    [[nodiscard]] size_type free_slot_count() const noexcept {
        const_cast<LockedStringHeap*>(this)->drain_deferred_closes();
        return free_slots_.size();
    }
    // Slots that still hold a string (the heap high-water mark minus
    // the free ones).
    [[nodiscard]] size_type live_slot_count() const noexcept {
        return v_.size() - free_slots_.size();
    }
    [[nodiscard]] bool slot_is_free(size_type i) const noexcept {
        return i < slot_free_.size() && slot_free_[i] != 0;
    }
    // Issue #6200: atomically verify a cached slot index is in-range, live
    // (not on the freelist), and still holds the expected text under the heap
    // lock before returning it from JIT->eval caches.
    [[nodiscard]] bool matches_live_slot(size_type i, std::string_view expected) const {
        if (mu_ == nullptr)
            return i < v_.size() && !slot_is_free(i) && v_.view_at(i) == expected;
        std::scoped_lock<std::recursive_mutex> lock(*mu_);
        return i < v_.size() && !slot_is_free(i) && v_.view_at(i) == expected;
    }

    // ── reads (vector surface) ─────────────────────────────────────
    [[nodiscard]] size_type size() const noexcept { return v_.size(); }
    [[nodiscard]] bool empty() const noexcept { return v_.empty(); }

    // Issue #5636: bytes held by the slot store. Takes the heap lock when
    // one is bound so a concurrent mint cannot tear the walk.
    [[nodiscard]] std::size_t account_bytes() const {
        if (mu_ == nullptr)
            return v_.account_bytes();
        std::scoped_lock<std::recursive_mutex> lock(*mu_);
        return v_.account_bytes();
    }
    [[nodiscard]] size_type capacity() const noexcept { return v_.capacity(); }
    reference operator[](size_type i) noexcept { return v_[i]; }
    const_reference operator[](size_type i) const noexcept { return v_[i]; }
    reference at(size_type i) { return v_.at(i); }
    const_reference at(size_type i) const { return v_.at(i); }
    // Issue #5856: the allocation-free payload read. Same lifetime
    // contract as operator[] (a slot never moves; a write to this slot
    // invalidates it).
    [[nodiscard]] std::string_view view_at(size_type i) const noexcept { return v_.view_at(i); }
    // Legacy `const std::string&` read; materializes an inline slot once.
    [[nodiscard]] const std::string& string_ref_at(size_type i) const {
        return v_.string_ref_at(i);
    }
    // In-place writer door: materializes an inline slot once, then returns
    // the slot's own std::string (stable until a structural write).
    [[nodiscard]] std::string& mutable_string_at(size_type i) { return v_.mutable_string_at(i); }
    std::string take_string(size_type i) { return v_.take_string_at(i); }
    reference back() noexcept { return v_.back(); }
    const_reference back() const noexcept { return v_.back(); }
    reference front() noexcept { return v_.front(); }
    const_reference front() const noexcept { return v_.front(); }
    // Issue #4717: reads are index-only. The heap has no contiguous
    // storage any more (a minted slot must never move), so there is no
    // data() / span / vector view: every reader goes through operator[]
    // or StringPoolView (below), and every payload reader through
    // Evaluator::string_at().
    iterator begin() noexcept { return iterator{this, 0}; }
    iterator end() noexcept { return iterator{this, v_.size()}; }
    const_iterator begin() const noexcept { return const_iterator{this, 0}; }
    const_iterator end() const noexcept { return const_iterator{this, v_.size()}; }
    const_iterator cbegin() const noexcept { return const_iterator{this, 0}; }
    const_iterator cend() const noexcept { return const_iterator{this, v_.size()}; }
    [[nodiscard]] std::pmr::memory_resource* resource() const noexcept { return v_.resource(); }

    // ── code-point index (Issue #4548) ─────────────────────────────
    static constexpr std::size_t kCpIndexMinBytes = 256;
    static constexpr std::size_t kCpIndexStride = 64;
    static constexpr std::size_t kCpIndexMaxEntries = 4096;

    // In-place content write to slot idx (same size or not): drop every
    // cached index. Call with or without the lock held.
    // Issue #5146: the content index is keyed by the old bytes. Re-index
    // after the write so a lookup of the new text hits and the old text
    // does not.
    void note_write(size_type idx) noexcept {
        Guard g(mu_, lock_observer_);
        write_gen_.fetch_add(1, std::memory_order_release);
        if (idx >= v_.size())
            return;
        try {
            unindex_slot_locked(idx);
            index_slot_locked(idx);
        } catch (const std::bad_alloc&) {
            // [SILENCE-PRIM-#5146] OOM re-indexing after a content write: the
            // slot stays unindexed, which is the degraded-but-correct face -
            // the next intern misses and mints a fresh slot instead of
            // hitting a stale index entry.
        }
    }

    // Issue #5146: slot whose bytes equal `s`, or npos. Does not walk the
    // heap. find_content takes the heap lock. find_content_locked is for a
    // caller that already holds mutex(), or an unbound heap.
    [[nodiscard]] std::size_t find_content(std::string_view s) const {
        Guard g(mu_, lock_observer_);
        return find_content_locked(s);
    }
    [[nodiscard]] std::size_t find_content_locked(std::string_view s) const {
        if (content_.empty())
            return npos;
        const auto* e = find_content_entry_locked(hash::fnv1a_bytes(s), s);
        return e == nullptr ? npos : static_cast<std::size_t>(e->idx);
    }
    // Issue #4714 Row 2: the generation is readable WITHOUT the lock. The
    // per-fiber slab path checks it per mint so a structural write
    // (resize-shrink / clear / GC compaction) that invalidated its claimed
    // indices is noticed before the next write lands in a moved slot.
    [[nodiscard]] std::uint64_t write_generation() const noexcept {
        return write_gen_.load(std::memory_order_acquire);
    }

    // Code points in slot i; npos when i is out of range.
    [[nodiscard]] std::size_t code_point_count(size_type i) const {
        Guard g(mu_, lock_observer_);
        if (i >= v_.size())
            return npos;
        const std::string_view s = v_.view_at(i);
        if (s.size() < kCpIndexMinBytes)
            return utf8_unit_count(s);
        return cp_index(i).cp_len;
    }
    // Code point at character index cp of slot i; -1 when out of range.
    [[nodiscard]] int code_point_at(size_type i, std::size_t cp) const {
        Guard g(mu_, lock_observer_);
        if (i >= v_.size())
            return -1;
        const std::string_view s = v_.view_at(i);
        if (s.size() < kCpIndexMinBytes)
            return utf8_code_point_at(s, cp);
        const auto& m = cp_index(i);
        if (cp >= m.cp_len)
            return -1;
        if (m.ascii)
            return static_cast<int>(static_cast<unsigned char>(s[cp]));
        Utf8Unit u;
        std::size_t b = byte_offset_locked(s, m, cp);
        return utf8_unit_at(s, b, u) ? static_cast<int>(u.cp) : -1;
    }
    // Copy of code points [start, end) of slot i; past-the-end clamps,
    // start >= end is "". Only the slice is copied. False when i is out
    // of range.
    bool code_point_slice(size_type i, std::size_t start, std::size_t end, std::string& out) const {
        Guard g(mu_, lock_observer_);
        if (i >= v_.size())
            return false;
        const std::string_view s = v_.view_at(i);
        std::size_t sb = 0;
        std::size_t eb = 0;
        if (s.size() < kCpIndexMinBytes) {
            sb = utf8_byte_offset(s, start);
            eb = utf8_byte_offset(s, end);
        } else {
            const auto& m = cp_index(i);
            sb = start >= m.cp_len ? s.size() : byte_offset_locked(s, m, start);
            eb = end >= m.cp_len ? s.size() : byte_offset_locked(s, m, end);
        }
        if (sb >= eb)
            out.clear();
        else
            out.assign(s.data() + sb, eb - sb);
        return true;
    }
    // Issue #5341: string-index without copying either slot. Both slots are
    // read under one lock; start and the result are code-point indexes. An
    // empty (or out-of-range) needle is 0, a missing haystack or needle is
    // npos. The two offset conversions use the same cached code-point index
    // as substring (#4548); ASCII stays the identity map.
    [[nodiscard]] std::size_t find_from_code_point(size_type hay, size_type needle,
                                                   std::size_t start_cp) const {
        Guard g(mu_, lock_observer_);
        if (needle >= v_.size() || v_.view_at(needle).empty())
            return 0;
        if (hay >= v_.size())
            return npos;
        const std::string_view s = v_.view_at(hay);
        const std::string_view pat = v_.view_at(needle);
        std::size_t sb = 0;
        if (s.size() < kCpIndexMinBytes) {
            sb = utf8_byte_offset(s, start_cp);
        } else {
            const auto& m = cp_index(hay);
            sb = start_cp >= m.cp_len ? s.size() : byte_offset_locked(s, m, start_cp);
        }
        const auto pos = s.find(pat, sb);
        if (pos == std::string::npos)
            return npos;
        if (s.size() < kCpIndexMinBytes)
            return utf8_units_before(s, pos);
        const auto& m = cp_index(hay);
        return m.ascii ? pos : code_point_index_locked(s, m, pos);
    }
    [[nodiscard]] std::size_t cp_index_entries() const noexcept { return cp_meta_.size(); }

    // ── structural writes (locked) ─────────────────────────────────
    // Shrink to n (panic checkpoint restore) or pad with empty strings.
    // Issue #4608: the free list is index-parallel to the heap, so a
    // shrink drops the free slots past the new end.
    void resize(size_type n) {
        Guard g(mu_, lock_observer_);
        drain_deferred_closes_locked_impl();
        write_gen_.fetch_add(1, std::memory_order_release);
        const auto old = v_.size();
        if (n < old) {
            for (size_type i = n; i < old; ++i)
                unindex_slot_locked(i);
        }
        // Issue #4754: GCC 16 at -O3 (Release + -Werror) inlines these two
        // std::vector::resize calls from a call site that resizes a young,
        // small heap (tests/core/test_locked_string_heap.cpp:283,
        // AC5's h.resize(2)) and mis-sizes the vector's own reallocation
        // buffer: it claims the element store writes 8 bytes into a
        // "region of size 2" (plus a family of "region of size 0" notes at
        // offsets 16..20) pointing inside
        // /usr/include/c++/16/bits/stl_construct.h:133. The report is
        // wrong — slot_free_ is a byte per slot and resize(n, 0) never
        // writes past its own allocation; the offsets it invents come from
        // the inlined-away old buffer, not from this function. GCC 15 and
        // earlier and every clang do not emit it, so the suppression is
        // fenced to __GNUC__ >= 16 (clang reports __GNUC__ == 4) and kept
        // as narrow as possible: it covers exactly these two statements and
        // is popped before the rest of the function.
#if defined(__GNUC__) && __GNUC__ >= 16
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wstringop-overflow"
#endif
        v_.resize(n);
        slot_free_.resize(n, 0);
#if defined(__GNUC__) && __GNUC__ >= 16
#pragma GCC diagnostic pop
#endif
        // Issue #4714: a claimed index past the new end no longer exists.
        if (claimed_.size() > n)
            claimed_.resize(n);
        if (slot_indexed_.size() > n) {
            slot_indexed_.resize(n);
            slot_hash_.resize(n);
        } else if (n > slot_indexed_.size()) {
            slot_indexed_.resize(n, 0);
            slot_hash_.resize(n, 0);
        }
        // Issue #5335: the duplicate-chain vectors are index-parallel too.
        if (dup_prev_.size() > n) {
            dup_prev_.resize(n);
            dup_next_.resize(n);
            slot_chain_.resize(n);
        } else if (n > dup_prev_.size()) {
            dup_prev_.resize(n, kNoSlot32);
            dup_next_.resize(n, kNoSlot32);
            slot_chain_.resize(n, 0);
        }
        std::erase_if(free_slots_, [n](size_type i) { return i >= n; });
    }
    void clear() noexcept {
        Guard g(mu_, lock_observer_);
        drain_deferred_closes_locked_impl();
        write_gen_.fetch_add(1, std::memory_order_release);
        v_.clear();
        slot_free_.clear();
        claimed_.clear();
        free_slots_.clear();
        content_reset();
    }
    void shrink_to_fit() {
        Guard g(mu_, lock_observer_);
        v_.shrink_to_fit();
    }
    void reserve(size_type n) {
        Guard g(mu_, lock_observer_);
        v_.reserve(n);
    }
    // GC compaction: install the rebuilt heap.
    // Issue #4608: the rebuilt heap has no free slots (the compaction
    // already dropped the dead ones), so the free list is reset.
    void replace(Vec&& v) {
        Guard g(mu_, lock_observer_);
        drain_deferred_closes_locked_impl();
        write_gen_.fetch_add(1, std::memory_order_release);
        v_.assign(std::move(v));
        slot_free_.assign(v_.size(), 0);
        // Issue #4714: every claimed index now names a different slot; the
        // owner notices through write_generation() and re-claims.
        claimed_.clear();
        free_slots_.clear();
        // Issue #5146: the rebuilt heap has new indices. Rebuild the
        // content index in slot order so the earliest slot stays the
        // first probe hit.
        content_reset();
        slot_hash_.assign(v_.size(), 0);
        slot_indexed_.assign(v_.size(), 0);
        dup_prev_.assign(v_.size(), kNoSlot32);
        dup_next_.assign(v_.size(), kNoSlot32);
        slot_chain_.assign(v_.size(), 0);
        for (size_type i = 0; i < v_.size(); ++i)
            index_slot_locked(i);
    }

    static constexpr std::size_t npos = static_cast<std::size_t>(-1);

private:
    struct CpIndex {
        const char* data = nullptr;
        std::size_t bytes = 0;
        std::uint64_t gen = 0;
        std::size_t cp_len = 0;
        bool ascii = false;
        std::vector<std::size_t> stride_offsets; // byte offset of cp k*stride
    };

    // Caller holds the lock and has checked i < size() and the threshold.
    const CpIndex& cp_index(size_type i) const {
        const std::string_view s = v_.view_at(i);
        // Any write since the last build invalidates every entry: drop
        // them all so dead strings' indexes do not linger.
        const auto gen = write_generation();
        if (cp_meta_gen_ != gen) {
            cp_meta_.clear();
            cp_meta_gen_ = gen;
        }
        auto it = cp_meta_.find(i);
        if (it != cp_meta_.end() && it->second.data == s.data() && it->second.bytes == s.size() &&
            it->second.gen == gen)
            return it->second;
        if (it == cp_meta_.end()) {
            if (cp_meta_.size() >= kCpIndexMaxEntries)
                cp_meta_.clear();
            it = cp_meta_.try_emplace(i).first;
        }
        CpIndex& m = it->second;
        m.data = s.data();
        m.bytes = s.size();
        m.gen = gen;
        m.stride_offsets.clear();
        bool ascii = true;
        {
            const char* p = s.data();
            const std::size_t n = s.size();
            std::size_t k = 0;
            for (; k + 8 <= n; k += 8) {
                std::uint64_t w = 0;
                std::memcpy(&w, p + k, 8);
                if (w & 0x8080808080808080ull) {
                    ascii = false;
                    break;
                }
            }
            for (; ascii && k < n; ++k)
                ascii = static_cast<unsigned char>(p[k]) < ::aura::scale::kHighBit80;
        }
        m.ascii = ascii;
        if (ascii) {
            m.cp_len = s.size();
            return m;
        }
        std::size_t b = 0;
        std::size_t n = 0;
        Utf8Unit u;
        while (utf8_unit_at(s, b, u)) {
            if (n % kCpIndexStride == 0)
                m.stride_offsets.push_back(b);
            b += u.nbytes;
            ++n;
        }
        m.cp_len = n;
        return m;
    }
    // Issue #5341: byte offset -> code-point index through the stride cache.
    // Mirrors utf8_units_before's boundary rule: a byte inside a unit counts
    // the units that start strictly before it, not the straddling unit.
    static std::size_t code_point_index_locked(std::string_view s, const CpIndex& m,
                                               std::size_t byte_pos) noexcept {
        if (m.ascii)
            return byte_pos >= s.size() ? s.size() : byte_pos;
        if (m.stride_offsets.empty())
            return 0;
        const auto it =
            std::upper_bound(m.stride_offsets.begin(), m.stride_offsets.end(), byte_pos);
        std::size_t k = 0;
        if (it != m.stride_offsets.begin())
            k = static_cast<std::size_t>((it - m.stride_offsets.begin()) - 1);
        std::size_t cp = k * kCpIndexStride;
        std::size_t b = m.stride_offsets[k];
        Utf8Unit u;
        while (b < byte_pos) {
            if (!utf8_unit_at(s, b, u) || b + u.nbytes > byte_pos)
                break;
            b += u.nbytes;
            ++cp;
        }
        return cp;
    }
    // Byte offset of code point cp < m.cp_len (non-ASCII: stride + walk).
    static std::size_t byte_offset_locked(std::string_view s, const CpIndex& m,
                                          std::size_t cp) noexcept {
        if (m.ascii)
            return cp;
        std::size_t b = m.stride_offsets[cp / kCpIndexStride];
        Utf8Unit u;
        for (std::size_t k = cp % kCpIndexStride; k > 0 && utf8_unit_at(s, b, u); --k)
            b += u.nbytes;
        return b;
    }

    struct Guard {
        std::recursive_mutex* m;
        std::atomic<std::uint64_t>* obs;
        Guard(std::recursive_mutex* mm, std::atomic<std::uint64_t>* o)
            : m(mm)
            , obs(o) {
            if (m) {
                m->lock();
                // Issue #4714: measured AFTER the acquire so the counter
                // can only over-count, never under-count, a lock.
                if (obs)
                    obs->fetch_add(1, std::memory_order_relaxed);
            }
        }
        ~Guard() {
            if (m)
                m->unlock();
        }
        Guard(const Guard&) = delete;
        Guard& operator=(const Guard&) = delete;
        Guard(Guard&&) = delete;
        Guard& operator=(Guard&&) = delete;
    };
    // Issue #4608: a slot that no live value references any more.
    // Drop the cached code-point index for one slot (the #4548
    // obligation note_write carries for an in-place write). The
    // caller holds the lock.
    void invalidate_cp_index_locked(size_type idx) noexcept { cp_meta_.erase(idx); }

    // Issue #5146: open-addressed content index. state 0 is empty (probe
    // stops), 1 is live, 2 is a tombstone (probe continues). The caller
    // holds the lock. A slot is indexed only while it is live and not
    // claimed; free and claimed slots are absent.
    // Issue #5335: one entry per distinct content. idx is the head of the
    // insertion-ordered duplicate chain (earliest live slot), tail the
    // append point; chain is the stable id the per-slot vectors carry so a
    // release/rewrite can unlink without trusting the (possibly advanced)
    // head. kNoSlot32 terminates both chain directions.
    static constexpr std::uint32_t kNoSlot32 = 0xFFFFFFFFu;

    struct ContentEnt {
        std::uint64_t hash = 0;
        std::uint32_t chain = 0;
        std::uint32_t idx = kNoSlot32;
        std::uint32_t tail = kNoSlot32;
        std::uint8_t state = 0;
    };

    void content_reset() noexcept {
        content_.clear();
        content_live_ = 0;
        content_fill_ = 0;
        slot_hash_.clear();
        slot_indexed_.clear();
        dup_prev_.clear();
        dup_next_.clear();
        slot_chain_.clear();
        next_chain_ = 1;
    }

    void content_rehash(std::size_t min_cap) {
        const std::size_t old_cap = content_.size();
        const std::uint64_t t0_us = aura::gc_trace::now_steady_us();
        const std::int64_t w0_ms = aura::gc_trace::now_wall_ms();
        std::size_t cap = ::aura::scale::kBits16;
        while (cap < min_cap)
            cap *= 2;
        std::vector<ContentEnt> neu(cap);
        const auto mask = cap - 1;
        for (const auto& e : content_) {
            if (e.state != 1)
                continue;
            std::size_t i = static_cast<std::size_t>(e.hash) & mask;
            while (neu[i].state == 1)
                i = (i + 1) & mask;
            neu[i] = e;
        }
        content_.swap(neu);
        content_fill_ = content_live_;
        aura::gc_trace::record_grow_if_over_1ms("strings", "string_content_rehash", t0_us, w0_ms,
                                                old_cap, cap);
    }

    // The load-factor rehash keeps an empty probe slot reachable; the
    // content_.size() return leaves the slot unindexed instead of recording
    // a hit that is not in the table.
    // Insert a NEW distinct-content entry. Returns its slot in content_, or
    // content_.size() when the probe found no empty slot (unreachable after
    // the load-factor rehash). idx/tail are filled by index_slot_locked.
    std::size_t content_insert(std::uint64_t h, std::uint32_t chain) {
        const std::size_t need = content_live_ + 1;
        if (content_.empty() || content_fill_ * 2 >= content_.size() ||
            need * 2 >= content_.size()) {
            // Issue #5662: a content churn of unique strings that are then
            // dropped leaves the table full of tombstones, and the old
            // unconditional `size * 2` doubled it forever while live stayed
            // at ~217. If the pressure is tombstones and live is low,
            // rebuild in place at the live cardinality instead.
            const bool tombstone_heavy = !content_.empty() &&
                                         content_fill_ * 2 >= content_.size() &&
                                         content_live_ * 4 < content_.size();
            std::size_t target =
                content_.empty() ? std::size_t{::aura::scale::kBits16} : content_.size() * 2;
            if (tombstone_heavy)
                target = std::bit_ceil(std::max<std::size_t>(need, 8) * 2);
            content_rehash(std::max(target, need * 2));
        }
        const auto mask = content_.size() - 1;
        std::size_t tomb = content_.size();
        for (std::size_t n = 0, i = static_cast<std::size_t>(h) & mask; n < content_.size();
             ++n, i = (i + 1) & mask) {
            auto& e = content_[i];
            if (e.state == 1)
                continue;
            if (e.state == 2) {
                if (tomb == content_.size())
                    tomb = i;
                continue;
            }
            const auto dst_i = tomb == content_.size() ? i : tomb;
            auto& dst = content_[dst_i];
            if (tomb == content_.size())
                ++content_fill_;
            dst.hash = h;
            dst.chain = chain;
            dst.state = 1;
            ++content_live_;
            return dst_i;
        }
        return content_.size();
    }

    // Issue #5335: the entry for s, or nullptr. Only distinct contents have
    // entries now, so a probe crosses at most the handful of distinct strings
    // that share this hash. The head must still be live: release and
    // note_write unlink the node they remove and advance the head.
    ContentEnt* find_content_entry_locked(std::uint64_t h, std::string_view s) const {
        if (content_.empty())
            return nullptr;
        const auto mask = content_.size() - 1;
        for (std::size_t n = 0, i = static_cast<std::size_t>(h) & mask; n < content_.size();
             ++n, i = (i + 1) & mask) {
            const auto& e = content_[i];
            if (e.state == 0)
                return nullptr;
            if (e.state != 1 || e.hash != h)
                continue;
            const auto idx = static_cast<size_type>(e.idx);
            if (idx >= v_.size() || slot_is_free(idx) || slot_is_claimed(idx) ||
                slot_is_arena_owned(idx))
                continue;
            if (v_.view_at(idx) == s)
                return const_cast<ContentEnt*>(&e);
        }
        return nullptr;
    }

    // Issue #5335: unlink this slot from its duplicate chain. The head and
    // tail move when the removed node was an endpoint; an entry whose chain
    // empties becomes a tombstone.
    void unindex_slot_locked(size_type idx) noexcept {
        if (idx >= slot_indexed_.size() || slot_indexed_[idx] == 0)
            return;
        const auto chain = slot_chain_[idx];
        const auto h = slot_hash_[idx];
        if (!content_.empty()) {
            const auto mask = content_.size() - 1;
            for (std::size_t n = 0, i = static_cast<std::size_t>(h) & mask; n < content_.size();
                 ++n, i = (i + 1) & mask) {
                auto& e = content_[i];
                if (e.state == 0)
                    break;
                if (e.state != 1 || e.hash != h || e.chain != chain)
                    continue;
                const auto prev = dup_prev_[idx];
                const auto next = dup_next_[idx];
                if (prev != kNoSlot32)
                    dup_next_[prev] = next;
                else
                    e.idx = next;
                if (next != kNoSlot32)
                    dup_prev_[next] = prev;
                else
                    e.tail = prev;
                if (e.idx == kNoSlot32) {
                    e.state = 2;
                    --content_live_;
                }
                break;
            }
        }
        slot_indexed_[idx] = 0;
        if (idx < dup_prev_.size())
            dup_prev_[idx] = kNoSlot32;
        if (idx < dup_next_.size())
            dup_next_[idx] = kNoSlot32;
        if (idx < slot_chain_.size())
            slot_chain_[idx] = 0;
    }

    [[nodiscard]] bool slot_is_arena_owned(size_type idx) const noexcept {
        return arena_owned_hook_ != nullptr &&
               arena_owned_hook_(arena_owned_ctx_, static_cast<std::uint64_t>(idx));
    }

    void index_slot_locked(size_type idx) {
        if (idx >= v_.size() || slot_is_free(idx) || slot_is_claimed(idx) ||
            slot_is_arena_owned(idx))
            return;
        if (idx > static_cast<size_type>(std::numeric_limits<std::uint32_t>::max()))
            return;
        try {
            const auto h = hash::fnv1a_bytes(v_.view_at(idx));
            if (idx < slot_indexed_.size() && slot_indexed_[idx] != 0)
                unindex_slot_locked(idx);
            if (slot_hash_.size() <= idx) {
                slot_hash_.resize(idx + 1, 0);
                slot_indexed_.resize(idx + 1, 0);
                dup_prev_.resize(idx + 1, kNoSlot32);
                dup_next_.resize(idx + 1, kNoSlot32);
                slot_chain_.resize(idx + 1, 0);
            }
            const std::string_view content = v_.view_at(idx);
            if (auto* e = find_content_entry_locked(h, content)) {
                // Duplicate content: append behind the tail of its chain.
                const auto tail = e->tail;
                dup_prev_[idx] = tail;
                dup_next_[idx] = kNoSlot32;
                if (tail != kNoSlot32 && tail < dup_next_.size())
                    dup_next_[tail] = static_cast<std::uint32_t>(idx);
                else
                    e->idx = static_cast<std::uint32_t>(idx);
                e->tail = static_cast<std::uint32_t>(idx);
                slot_hash_[idx] = h;
                slot_chain_[idx] = e->chain;
                slot_indexed_[idx] = 1;
                return;
            }
            const auto chain = next_chain_++;
            const auto slot = content_insert(h, chain);
            if (slot == content_.size())
                return;
            auto& e = content_[slot];
            e.idx = static_cast<std::uint32_t>(idx);
            e.tail = static_cast<std::uint32_t>(idx);
            dup_prev_[idx] = kNoSlot32;
            dup_next_[idx] = kNoSlot32;
            slot_hash_[idx] = h;
            slot_chain_[idx] = chain;
            slot_indexed_[idx] = 1;
        } catch (const std::bad_alloc&) {
            // [SILENCE-PRIM-#5146] OOM growing the index tables: leave the
            // slot unindexed rather than poisoning the heap. A miss costs one
            // mint; a half-written index would hand out a wrong slot.
        }
    }

    // Issue #4717: stable slots (a slot never moves once minted).
    StringSlotStore v_;
    std::recursive_mutex* mu_ = nullptr;
    // Issue #4714: lock-observation hook (null = unmeasured).
    std::atomic<std::uint64_t>* lock_observer_ = nullptr;
    // Issue #6112: per-worker string TLAB nodes + liveness token.
    std::shared_ptr<std::atomic<bool>> alive_ = std::make_shared<std::atomic<bool>>(true);
    std::vector<std::unique_ptr<StringTlabNode>> string_tlab_nodes_;
    mutable std::mutex string_tlab_mu_;
    std::atomic<std::uint64_t> fallback_slab_mints_{0};
    MintHook hook_ = nullptr;
    void* hook_ctx_ = nullptr;
    PublishHook publish_hook_ = nullptr;
    void* publish_ctx_ = nullptr;
    ArenaOwnedHook arena_owned_hook_ = nullptr;
    void* arena_owned_ctx_ = nullptr;
    std::vector<std::uint64_t> mint_serial_;
    std::uint64_t mint_serial_next_ = 0;
    // Issue #4608: reusable slots (the reclaim hands the slots it
    // proved unreachable back). free_slots_ is the LIFO of free slot
    // indices; slot_free_ is index-parallel to v_ (1 = the slot is on
    // the free list). Both are guarded by mu_ like v_.
    std::vector<std::uint32_t> free_slots_;
    std::vector<std::uint8_t> slot_free_;
    // Issue #4714 Row 2: index-parallel to v_ (1 = exclusively owned by a
    // fiber's slab until it publishes or returns the slot). Guarded by mu_.
    std::vector<std::uint8_t> claimed_;
    // Issue #4548: guarded by mu_ like v_. Issue #4714 Row 2: atomic so the
    // lock-free slab path can read it (acquire) without taking mu_.
    std::atomic<std::uint64_t> write_gen_{0};
    mutable std::uint64_t cp_meta_gen_ = 0;
    mutable std::unordered_map<size_type, CpIndex> cp_meta_;
    // Issue #5146. Guarded by mu_ like v_. slot_indexed_[i] is 1 when
    // slot i has a live table entry; slot_hash_[i] is the hash that
    // entry was inserted under (so note_write can drop it after the
    // bytes have already changed).
    std::vector<ContentEnt> content_;
    std::size_t content_live_ = 0;
    std::size_t content_fill_ = 0;
    std::vector<std::uint64_t> slot_hash_;
    std::vector<std::uint8_t> slot_indexed_;
    // Issue #5335: per-slot duplicate chain links and the chain id shared by
    // every slot whose content is the same. Index-parallel to v_ and guarded
    // by mu_ like slot_indexed_; kNoSlot32 terminates both directions.
    std::vector<std::uint32_t> dup_prev_;
    std::vector<std::uint32_t> dup_next_;
    std::vector<std::uint32_t> slot_chain_;
    std::uint32_t next_chain_ = 1;
};

// ── Issue #4717: the read-only string-pool view ──────────────────────────
//
// Every reader of a string pool takes one of these instead of a
// std::span<const std::string>. A span required contiguous storage, which a
// stable-slot heap cannot provide (deque/vector growth moves elements, and
// the vector's data/size pointers are exactly what a concurrent mint
// writes). StringPoolView is index-addressable over any of the three
// backends that exist in the engine:
//
//   * LockedStringHeap — the shared heap (space 0) and permanent peer
//     heaps; reads are lock-free and reference-valid per the contract on
//     StringSlotStore;
//   * std::vector<std::string> — keyword / symbol tables and test pools
//     (builder-owned, immutable while a body runs);
//   * std::span<const std::string> — the compatibility door for the pure
//     kernels' existing call sites.
//
// A default-constructed view is empty; an out-of-range index reads as the
// empty string (the pre-#4717 span's operator[] was UB there, and every
// caller bounds-checks first — this only removes the UB, not the check).
class StringPoolView {
public:
    StringPoolView() noexcept = default;
    StringPoolView(const LockedStringHeap& h) noexcept
        : heap_(&h) {}
    StringPoolView(const LockedStringHeap* h) noexcept
        : heap_(h) {}
    StringPoolView(const std::vector<std::string>& v) noexcept
        : vec_(&v) {}
    StringPoolView(std::span<const std::string> s) noexcept
        : span_(s) {}

    [[nodiscard]] const std::string& operator[](std::size_t i) const noexcept {
        if (heap_ != nullptr)
            return heap_->string_ref_at(i);
        if (vec_ != nullptr)
            return i < vec_->size() ? (*vec_)[i] : empty_ref();
        return i < span_.size() ? span_[i] : empty_ref();
    }
    // Issue #5856: allocation-free read door over all three backends. The
    // view is valid for as long as the underlying string/slot is not
    // written (the same contract as operator[]).
    [[nodiscard]] std::string_view view(std::size_t i) const noexcept {
        if (heap_ != nullptr)
            return heap_->view_at(i);
        if (vec_ != nullptr)
            return i < vec_->size() ? std::string_view((*vec_)[i]) : std::string_view();
        return i < span_.size() ? std::string_view(span_[i]) : std::string_view();
    }
    [[nodiscard]] std::size_t size() const noexcept {
        if (heap_ != nullptr)
            return heap_->size();
        if (vec_ != nullptr)
            return vec_->size();
        return span_.size();
    }
    [[nodiscard]] bool empty() const noexcept { return size() == 0; }
    [[nodiscard]] const LockedStringHeap* heap() const noexcept { return heap_; }
    [[nodiscard]] std::span<const std::string> span() const noexcept { return span_; }

    struct const_iterator {
        const StringPoolView* v = nullptr;
        std::size_t i = 0;
        const std::string& operator*() const { return (*v)[i]; }
        const_iterator& operator++() {
            ++i;
            return *this;
        }
        bool operator!=(const const_iterator& o) const { return i != o.i; }
    };
    const_iterator begin() const { return const_iterator{this, 0}; }
    const_iterator end() const { return const_iterator{this, size()}; }

private:
    static const std::string& empty_ref() noexcept {
        static const std::string kEmpty;
        return kEmpty;
    }

    const LockedStringHeap* heap_ = nullptr;
    const std::vector<std::string>* vec_ = nullptr;
    std::span<const std::string> span_{};
};

// Generic mint for helpers templated on the heap type (LockedStringHeap or a
// plain std::vector<std::string> scratch heap).
template <class Heap> inline std::uint64_t heap_mint(Heap& h, std::string s) {
    if constexpr (requires { h.mint(std::move(s)); }) {
        return h.mint(std::move(s));
    } else {
        const auto idx = h.size();
        h.push_back(std::move(s));
        return static_cast<std::uint64_t>(idx);
    }
}

} // namespace aura::compiler
