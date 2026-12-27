#include "core/scale_constants.hh"
// request_arena.hh — Issue #5714: Request-level bump arena with escape
// promotion metrics, bulk release without global STW mark, fiber-safe stack
// migration, and debug-mode memory poisoning.
#pragma once
#ifndef AURA_CORE_REQUEST_ARENA_HH
#define AURA_CORE_REQUEST_ARENA_HH

#include "core/escape_analysis.hh"
#include "core/perf_obs.hh"
#include "core/asan_annotations.hh"
#include "core/region_heap.hh"
#include "core/runtime_config.hh"

// Defined in runtime_ssot.cpp. A frame push/pop updates the one barrier word
// (#5736) so writers do not also probe the thread-local arena stack.
extern "C" void aura_gc_barrier_note_arena_push() noexcept;
extern "C" void aura_gc_barrier_note_arena_pop() noexcept;

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <string_view>

namespace aura::req_arena {

inline constexpr std::uint8_t kPoisonByte = 0xDE;
inline constexpr std::size_t kDefaultChunkBytes = 64uz * 1024;
inline constexpr std::size_t kMaxNestingDepth = 16;
// Issue #5761 (L1 step 1): a fiber-private frame that has tagged this many
// objects since its last graduation hands them to the shared heap at the next
// safepoint, so a long-lived fiber falls back to periodic shared-heap GC with
// at most this many objects held out of it.
inline constexpr std::uint64_t kFiberPrivateGraduateObjs = 1uz << 14;

// Escape site categories for metrics & high-promotion diagnostics.
enum class EscapeSite : std::uint8_t {
    Return = 0,
    GlobalSet = 1,
    EnvSet = 2,
    HashSet = 3,
    VectorSet = 4,
    PairSet = 5,
    ChannelSend = 6,
    FiberSpawn = 7,
    Mutate = 8,
    CrossFiber = 9,
    Count = 10,
};

inline constexpr std::size_t kEscapeSiteCount = static_cast<std::size_t>(EscapeSite::Count);

inline constexpr const char* escape_site_name(EscapeSite s) noexcept {
    switch (s) {
        case EscapeSite::Return:
            return "return";
        case EscapeSite::GlobalSet:
            return "global-set";
        case EscapeSite::EnvSet:
            return "env-set";
        case EscapeSite::HashSet:
            return "hash-set";
        case EscapeSite::VectorSet:
            return "vector-set";
        case EscapeSite::PairSet:
            return "pair-set";
        case EscapeSite::ChannelSend:
            return "channel-send";
        case EscapeSite::FiberSpawn:
            return "fiber-spawn";
        case EscapeSite::Mutate:
            return "mutate";
        case EscapeSite::CrossFiber:
            return "cross-fiber";
        case EscapeSite::Count:
            break;
    }
    return "other";
}

inline EscapeSite escape_site_from_name(std::string_view name) noexcept {
    if (name == "return")
        return EscapeSite::Return;
    if (name == "global-set")
        return EscapeSite::GlobalSet;
    if (name == "env-set")
        return EscapeSite::EnvSet;
    if (name == "hash-set")
        return EscapeSite::HashSet;
    if (name == "vector-set")
        return EscapeSite::VectorSet;
    if (name == "pair-set")
        return EscapeSite::PairSet;
    if (name == "channel-send")
        return EscapeSite::ChannelSend;
    if (name == "fiber-spawn")
        return EscapeSite::FiberSpawn;
    if (name == "mutate")
        return EscapeSite::Mutate;
    if (name == "cross-fiber")
        return EscapeSite::CrossFiber;
    return EscapeSite::GlobalSet;
}

// ── Configuration knobs ─────────────────────────────────────────────────

inline bool auto_wrap_enabled() noexcept {
    const char* raw = ::aura::config::raw(::aura::config::Key::AURA_REQUEST_ARENA);
    if (raw == nullptr || raw[0] == '\0')
        return true; // Default ON (#5714)
    const std::string_view v(raw);
    return v != "0" && v != "false" && v != "FALSE" && v != "off" && v != "OFF";
}

// Issue #5761: fiber:spawn bodies run in a fiber-private frame. Opt-in for
// step 1: the COW/overlay suites and shared-root pins still assume the shared
// heap, so the default is off until those interactions are fixed.
inline bool fiber_private_heap_enabled() noexcept {
    const char* raw = ::aura::config::raw(::aura::config::Key::AURA_FIBER_PRIVATE_HEAP);
    if (raw == nullptr || raw[0] == '\0')
        return false;
    const std::string_view v(raw);
    return v != "0" && v != "false" && v != "FALSE" && v != "off" && v != "OFF";
}

// Issue #5761: objects a fiber-private frame may hold before it graduates.
inline std::uint64_t fiber_private_window() noexcept {
    const char* raw = ::aura::config::raw(::aura::config::Key::AURA_FIBER_PRIVATE_WINDOW);
    if (raw == nullptr || raw[0] == '\0')
        return kFiberPrivateGraduateObjs;
    char* end = nullptr;
    const unsigned long long v = std::strtoull(raw, &end, 10);
    if (end == raw || v == 0)
        return kFiberPrivateGraduateObjs;
    return v < ::aura::scale::kTwoHundredFiftySix ? ::aura::scale::kTwoHundredFiftySix
                                                  : static_cast<std::uint64_t>(v);
}

inline bool poison_enabled() noexcept {
    const char* raw = ::aura::config::raw(::aura::config::Key::AURA_ARENA_POISON);
    if (raw && raw[0] != '\0') {
        const std::string_view v(raw);
        return v != "0" && v != "false" && v != "FALSE" && v != "off" && v != "OFF";
    }
#ifndef NDEBUG
    return true; // Debug builds poison freed request-arena memory by default
#else
    return false;
#endif
}

// ── Bump allocator chunk + slot tracking chunk ──────────────────────────

struct BumpChunk {
    BumpChunk* prev = nullptr;
    aura::region_heap::RegionDesc* l1_region = nullptr;
    std::size_t cap = 0;
    std::size_t used = 0;
    alignas(::aura::scale::kBits16) std::uint8_t data[1];

    static BumpChunk* create(std::size_t cap_bytes, BumpChunk* prev_chunk) noexcept {
        // Issue #5738: back request-level L1 private chunks with whole L1
        // regions from the global RegionHeap so fiber/request exit returns the
        // entire region back to the pool without fragmenting glibc malloc.
        auto& rheap = aura::region_heap::global_heap();
        const std::size_t hdr = offsetof(BumpChunk, data);
        if (cap_bytes + hdr <= rheap.region_bytes()) {
            if (auto* reg = rheap.acquire_l1_region()) {
                auto* chunk = reinterpret_cast<BumpChunk*>(reg->base);
                chunk->prev = prev_chunk;
                chunk->l1_region = reg;
                chunk->cap = reg->region_bytes - hdr;
                chunk->used = 0;
                aura::asan::poison(&chunk->data[0], chunk->cap);
                return chunk;
            }
        }
        const std::size_t total = hdr + cap_bytes;
        auto* chunk = static_cast<BumpChunk*>(std::malloc(total));
        if (chunk == nullptr)
            return nullptr;
        chunk->prev = prev_chunk;
        chunk->l1_region = nullptr;
        chunk->cap = cap_bytes;
        chunk->used = 0;
        aura::asan::poison(&chunk->data[0], chunk->cap);
        return chunk;
    }

    static void release(BumpChunk* chunk) noexcept {
        if (chunk == nullptr)
            return;
        if (auto* reg = chunk->l1_region) {
            aura::region_heap::global_heap().release_l1_region(reg);
        } else {
            aura::asan::unpoison(&chunk->data[0], chunk->cap);
            std::free(chunk);
        }
    }
};

struct SlotChunk {
    static constexpr std::size_t kCap = 128;
    SlotChunk* prev = nullptr;
    std::uint32_t count = 0;
    std::uint64_t ids[kCap]{};
};

// One active request arena frame. Recycled across requests on the same
// fiber/thread so steady-state request enter/exit performs zero malloc/free.
struct RequestArenaFrame {
    std::uint64_t id = 0;
    BumpChunk* head_chunk = nullptr; // primary bump chunk (reused across requests)
    BumpChunk* extra_chunks = nullptr;

    SlotChunk* pairs_head = nullptr;
    SlotChunk* vectors_head = nullptr;
    SlotChunk* strings_head = nullptr;
    SlotChunk* hashes_head = nullptr;
    SlotChunk* closures_head = nullptr;
    SlotChunk* cells_head = nullptr;
    // Issue #6021: per-fiber batch of cell ids reserved under
    // alloc_storage_lock_ while the frame is active. Fast allocation pops
    // one id and stores the value through the lock-free CellHeap slot;
    // unused ids stay arena-owned until frame exit/graduation cleans them.
    [[nodiscard]] static constexpr std::uint32_t cell_tlab_capacity() noexcept {
        return kCellTlabCap;
    }
    [[nodiscard]] bool cell_tlab_has_item() const noexcept { return cell_tlab_pos_ < cell_tlab_n_; }
    [[nodiscard]] std::uint32_t cell_tlab_take() { return cell_tlab_.at(cell_tlab_pos_++); }
    [[nodiscard]] std::uint32_t& cell_tlab_at(std::uint32_t index) { return cell_tlab_.at(index); }
    void cell_tlab_commit(std::uint32_t count) noexcept {
        cell_tlab_n_ = count;
        cell_tlab_pos_ = 0;
    }
    void cell_tlab_clear() noexcept {
        cell_tlab_pos_ = 0;
        cell_tlab_n_ = 0;
    }
    // Issue #6296: ids reserved into this frame's cell TLAB but never handed
    // out were never note_alloc'd. They are still returned to the free list
    // at frame exit, but must not be counted as reclaimed objects.
    [[nodiscard]] bool cell_tlab_unpublished(std::uint64_t id) const noexcept {
        for (std::uint32_t i = cell_tlab_pos_; i < cell_tlab_n_; ++i) {
            if (cell_tlab_[i] == id)
                return true;
        }
        return false;
    }

    std::uint64_t alloc_objs = 0;
    std::uint64_t alloc_bytes = 0;
    std::uint64_t promoted_objs = 0;
    std::uint64_t promoted_bytes = 0;
    std::array<std::uint64_t, kEscapeSiteCount> site_promotions{};
    EscapeSite dominant_site = EscapeSite::Return;
    // Issue #5761: set for the frame a fiber:spawn body runs in. Only such a
    // frame graduates; request frames keep the #5714 whole-request contract.
    bool fiber_private = false;
    std::uint64_t since_graduation = 0;
    std::uint64_t graduate_window = kFiberPrivateGraduateObjs;
    std::uint64_t graduations = 0;
    std::uint64_t graduated_objs = 0;
    std::uint64_t site_key = 0;
    const char* site_label = "";

    ~RequestArenaFrame() { destroy_chunks(); }

    void destroy_chunks() noexcept {
        while (extra_chunks) {
            BumpChunk* p = extra_chunks->prev;
            BumpChunk::release(extra_chunks);
            extra_chunks = p;
        }
        if (head_chunk) {
            BumpChunk::release(head_chunk);
            head_chunk = nullptr;
        }
    }

    void* bump_alloc(std::size_t bytes, std::size_t align = 8) noexcept {
        if (align == 0)
            align = 8;
        BumpChunk* cur = extra_chunks ? extra_chunks : head_chunk;
        if (cur == nullptr) {
            head_chunk = BumpChunk::create(kDefaultChunkBytes, nullptr);
            cur = head_chunk;
            if (cur == nullptr)
                return nullptr;
        }
        const std::size_t aligned = (cur->used + align - 1) & ~(align - 1);
        if (aligned + bytes <= cur->cap) {
            void* ptr = cur->data + aligned;
            cur->used = aligned + bytes;
            aura::asan::unpoison(ptr, bytes);
            return ptr;
        }
        const std::size_t next_cap =
            bytes > kDefaultChunkBytes ? bytes + ::aura::scale::kFourK : kDefaultChunkBytes;
        BumpChunk* nc = BumpChunk::create(next_cap, extra_chunks);
        if (nc == nullptr)
            return nullptr;
        extra_chunks = nc;
        nc->used = bytes;
        aura::asan::unpoison(&nc->data[0], bytes);
        return nc->data;
    }

    void push_slot(SlotChunk*& head, std::uint64_t slot_id) noexcept {
        if (head == nullptr || head->count >= SlotChunk::kCap) {
            auto* sc = static_cast<SlotChunk*>(bump_alloc(sizeof(SlotChunk), alignof(SlotChunk)));
            if (sc == nullptr)
                return;
            sc->prev = head;
            sc->count = 0;
            head = sc;
        }
        head->ids[head->count++] = slot_id;
    }

    // Issue #5856: append a contiguous id run (a bulk pair segment) to one
    // of the frame's slot lists without a per-id call.
    void push_slot_range(SlotChunk*& head, std::uint64_t first, std::uint64_t count) noexcept {
        while (count != 0) {
            if (head == nullptr || head->count >= SlotChunk::kCap) {
                auto* sc =
                    static_cast<SlotChunk*>(bump_alloc(sizeof(SlotChunk), alignof(SlotChunk)));
                if (sc == nullptr)
                    return;
                sc->prev = head;
                sc->count = 0;
                head = sc;
            }
            const std::uint64_t take = SlotChunk::kCap - head->count;
            const std::uint64_t run = take < count ? take : count;
            for (std::uint64_t k = 0; k < run; ++k)
                head->ids[head->count++] = first + k;
            first += run;
            count -= run;
        }
    }

    void note_alloc(std::uint64_t bytes) noexcept {
        ++alloc_objs;
        alloc_bytes += bytes;
        if (fiber_private)
            ++since_graduation;
    }

    // Issue #5856: n allocations of `bytes` in one accounting step.
    void note_alloc_n(std::uint64_t bytes, std::uint64_t n) noexcept {
        alloc_objs += n;
        alloc_bytes += bytes * n;
        if (fiber_private)
            since_graduation += n;
    }

    [[nodiscard]] bool graduation_due() const noexcept {
        return fiber_private && since_graduation >= graduate_window;
    }

    // Issue #5761: after the owner tags of every listed slot were cleared,
    // forget the lists (they live in the bump chunks) and keep the frame id,
    // so the fiber goes on allocating privately.
    void finish_graduation(std::uint64_t objs) noexcept {
        while (extra_chunks) {
            BumpChunk* p = extra_chunks->prev;
            BumpChunk::release(extra_chunks);
            extra_chunks = p;
        }
        if (head_chunk) {
            head_chunk->used = 0;
            aura::asan::poison(&head_chunk->data[0], head_chunk->cap);
        }
        pairs_head = nullptr;
        vectors_head = nullptr;
        strings_head = nullptr;
        hashes_head = nullptr;
        closures_head = nullptr;
        cells_head = nullptr;
        cell_tlab_clear();
        since_graduation = 0;
        ++graduations;
        graduated_objs += objs;
    }

    void note_promote(EscapeSite site, std::uint64_t objs, std::uint64_t bytes) noexcept {
        promoted_objs += objs;
        promoted_bytes += bytes;
        const auto si = static_cast<std::size_t>(site);
        site_promotions[si] += objs;
        if (site_promotions[si] >= site_promotions[static_cast<std::size_t>(dominant_site)])
            dominant_site = site;
    }

    void begin(std::uint64_t new_id) noexcept {
        id = new_id;
        pairs_head = nullptr;
        vectors_head = nullptr;
        strings_head = nullptr;
        hashes_head = nullptr;
        closures_head = nullptr;
        cells_head = nullptr;
        cell_tlab_clear();
        alloc_objs = 0;
        alloc_bytes = 0;
        promoted_objs = 0;
        promoted_bytes = 0;
        site_promotions.fill(0);
        dominant_site = EscapeSite::Return;
        fiber_private = false;
        since_graduation = 0;
        graduate_window = kFiberPrivateGraduateObjs;
        graduations = 0;
        graduated_objs = 0;
        site_key = aura::escape::tls_current_site_key;
        site_label = aura::escape::tls_current_site_label;
        if (head_chunk)
            head_chunk->used = 0;
    }

    void reset_and_maybe_poison(bool do_poison) noexcept {
        while (extra_chunks) {
            BumpChunk* p = extra_chunks->prev;
            if (do_poison && extra_chunks->used > 0)
                std::memset(extra_chunks->data, kPoisonByte, extra_chunks->used);
            BumpChunk::release(extra_chunks);
            extra_chunks = p;
        }
        if (head_chunk) {
            if (do_poison && head_chunk->used > 0)
                std::memset(head_chunk->data, kPoisonByte, head_chunk->used);
            head_chunk->used = 0;
            aura::asan::poison(&head_chunk->data[0], head_chunk->cap);
        }
        id = 0;
        pairs_head = nullptr;
        vectors_head = nullptr;
        strings_head = nullptr;
        hashes_head = nullptr;
        closures_head = nullptr;
        cells_head = nullptr;
        cell_tlab_clear();
    }

private:
    static constexpr std::uint32_t kCellTlabCap = 64;
    std::array<std::uint32_t, kCellTlabCap> cell_tlab_{};
    std::uint32_t cell_tlab_pos_ = 0;
    std::uint32_t cell_tlab_n_ = 0;
};

// Per-fiber / per-thread stack of nested request arenas.
struct RequestArenaStack {
    std::array<RequestArenaFrame, kMaxNestingDepth> frames{};
    std::size_t depth = 0;
    std::uint32_t global_alloc_suppress = 0;

    [[nodiscard]] RequestArenaFrame* top() noexcept {
        if (depth == 0 || global_alloc_suppress > 0)
            return nullptr;
        return &frames[depth - 1];
    }

    [[nodiscard]] RequestArenaFrame* raw_top() noexcept {
        return depth == 0 ? nullptr : &frames[depth - 1];
    }
};

// ── Process-wide metrics & high-promotion diagnostics ───────────────────

struct RequestArenaStats {
    std::uint64_t arenas_entered = 0;
    std::uint64_t arenas_exited = 0;
    std::uint64_t arena_allocs_total = 0;
    std::uint64_t arena_alloc_bytes_total = 0;
    std::uint64_t arena_reclaimed_total = 0;
    std::uint64_t arena_isolated_reclaims = 0; // #6292: zero-promote frame pops
    std::uint64_t arena_promoted_total = 0;
    std::uint64_t arena_promoted_bytes_total = 0;
    std::uint64_t high_promotion_warnings = 0;
    std::uint64_t poison_runs = 0;
    std::uint64_t fiber_private_frames = 0;
    std::uint64_t fiber_private_graduations = 0;
    std::uint64_t fiber_private_graduated = 0;
    std::array<std::uint64_t, kEscapeSiteCount> by_site{};
    std::string last_diagnostic;
};

struct GlobalState {
    std::atomic<std::uint64_t> next_frame_id{1};
    std::atomic<std::uint64_t> arenas_entered{0};
    std::atomic<std::uint64_t> arenas_exited{0};
    std::atomic<std::uint64_t> arena_allocs_total{0};
    std::atomic<std::uint64_t> arena_alloc_bytes_total{0};
    std::atomic<std::uint64_t> arena_reclaimed_total{0};
    std::atomic<std::uint64_t> arena_isolated_reclaims{0}; // #6292
    std::atomic<std::uint64_t> arena_promoted_total{0};
    std::atomic<std::uint64_t> arena_promoted_bytes_total{0};
    std::atomic<std::uint64_t> high_promotion_warnings{0};
    std::atomic<std::uint64_t> poison_runs{0};
    std::atomic<std::uint64_t> fiber_private_frames{0};
    std::atomic<std::uint64_t> fiber_private_graduations{0};
    std::atomic<std::uint64_t> fiber_private_graduated{0};
    std::array<std::atomic<std::uint64_t>, kEscapeSiteCount> by_site{};
    std::mutex diag_mu;
    std::string last_diagnostic;
};

inline GlobalState& global_state() noexcept {
    static GlobalState* g = new GlobalState();
    return *g;
}

inline std::uint64_t next_frame_id() noexcept {
    return global_state().next_frame_id.fetch_add(1, std::memory_order_relaxed);
}

// ── Thread/Fiber-local active stack pointer ─────────────────────────────

inline RequestArenaStack& thread_default_stack() noexcept {
    thread_local RequestArenaStack s;
    return s;
}

inline RequestArenaStack*& tls_active_stack_slot() noexcept {
    thread_local RequestArenaStack* ptr = nullptr;
    return ptr;
}

inline RequestArenaStack& active_stack() noexcept {
    auto*& ptr = tls_active_stack_slot();
    if (ptr == nullptr)
        ptr = &thread_default_stack();
    return *ptr;
}

// Swap the active stack when switching scheduler fibers across worker threads.
inline RequestArenaStack* swap_active_stack(RequestArenaStack* next) noexcept {
    auto*& ptr = tls_active_stack_slot();
    RequestArenaStack* prev = ptr;
    ptr = next;
    return prev;
}

inline RequestArenaFrame* current_frame() noexcept {
    return active_stack().top();
}

inline std::uint64_t active_frame_id() noexcept {
    if (auto* f = current_frame())
        return f->id;
    return 0;
}

inline RequestArenaFrame* push_frame() noexcept {
    auto& st = active_stack();
    if (st.depth >= kMaxNestingDepth)
        return nullptr;
    RequestArenaFrame& f = st.frames[st.depth++];
    f.begin(next_frame_id());
    global_state().arenas_entered.fetch_add(1, std::memory_order_relaxed);
    // #5736: the process-wide barrier word stays set while any frame is live.
    aura_gc_barrier_note_arena_push();
    return &f;
}

inline void finish_and_pop_frame(RequestArenaFrame* f, std::uint64_t reclaimed_objs,
                                 std::uint64_t promote_dur_us) noexcept {
    auto& st = active_stack();
    if (f == nullptr || st.depth == 0 || &st.frames[st.depth - 1] != f)
        return;

    auto& g = global_state();
    g.arenas_exited.fetch_add(1, std::memory_order_relaxed);
    g.arena_allocs_total.fetch_add(f->alloc_objs, std::memory_order_relaxed);
    g.arena_alloc_bytes_total.fetch_add(f->alloc_bytes, std::memory_order_relaxed);
    g.arena_reclaimed_total.fetch_add(reclaimed_objs, std::memory_order_relaxed);
    // #6292 Iso-style isolation signal: a frame that promoted nothing was
    // entirely request-private; its bump slots must not reappear as global
    // GC roots after pop (enforced by reset_and_maybe_poison + barrier note).
    if (f->promoted_objs == 0 && f->alloc_objs > 0)
        g.arena_isolated_reclaims.fetch_add(1, std::memory_order_relaxed);
    g.arena_promoted_total.fetch_add(f->promoted_objs, std::memory_order_relaxed);
    g.arena_promoted_bytes_total.fetch_add(f->promoted_bytes, std::memory_order_relaxed);
    if (f->fiber_private) {
        g.fiber_private_frames.fetch_add(1, std::memory_order_relaxed);
        g.fiber_private_graduations.fetch_add(f->graduations, std::memory_order_relaxed);
        g.fiber_private_graduated.fetch_add(f->graduated_objs, std::memory_order_relaxed);
    }
    for (std::size_t i = 0; i < kEscapeSiteCount; ++i) {
        if (f->site_promotions[i] > 0)
            g.by_site[i].fetch_add(f->site_promotions[i], std::memory_order_relaxed);
    }

    if (f->promoted_objs > 0 || promote_dur_us > 0) {
        aura::perf_obs::record_arena_promote(promote_dur_us, f->promoted_objs, f->promoted_bytes);
    }

    // Issue #5735 R9: feed per-site allocation, escape, and survival/lifetime
    // stats into GlobalEscapeState so always-escaping / long-lived sites bypass
    // the request arena on subsequent calls and allocate directly in shared heap.
    auto& esc = aura::escape::global_state();
    if (f->alloc_bytes > 0)
        esc.note_fiber_arena_alloc(f->alloc_bytes);
    if (f->promoted_objs > 0)
        esc.note_arena_promotion(f->promoted_objs);
    if (f->site_key != 0 && f->alloc_objs > 0) {
        const char* lbl = (f->site_label != nullptr && *f->site_label != '\0')
                              ? f->site_label
                              : escape_site_name(f->dominant_site);
        esc.record_site_arena_exit(f->site_key, lbl, f->alloc_objs, f->alloc_bytes, reclaimed_objs,
                                   f->promoted_objs);
    }

    // High-promotion diagnostic: if >= 50% of >= 64 arena objects escaped,
    // record a diagnostic pointing to the dominant escape site.
    if (f->alloc_objs >= ::aura::scale::kBits64 && f->promoted_objs * 2 >= f->alloc_objs) {
        g.high_promotion_warnings.fetch_add(1, std::memory_order_relaxed);
        const std::uint64_t pct = (f->promoted_objs * ::aura::scale::kHundred) / f->alloc_objs;
        const char* site = escape_site_name(f->dominant_site);
        std::string msg = "request-arena: high promotion rate (" +
                          std::to_string(f->promoted_objs) + "/" + std::to_string(f->alloc_objs) +
                          " objects, " + std::to_string(pct) + "%) dominant escape site=" + site;
        {
            std::scoped_lock lk(g.diag_mu);
            g.last_diagnostic = msg;
        }
    }

    const bool do_poison = poison_enabled();
    if (do_poison)
        g.poison_runs.fetch_add(1, std::memory_order_relaxed);
    f->reset_and_maybe_poison(do_poison);
    --st.depth;
    aura_gc_barrier_note_arena_pop();
}

// Suppresses request-arena tagging inside a scope (e.g., permanent AST string
// literal intern caches, module tables, or during escape promotion).
[[nodiscard]] inline bool global_alloc_suppressed() noexcept {
    return active_stack().global_alloc_suppress > 0;
}

struct GlobalAllocGuard {
    RequestArenaStack* stack = nullptr;
    GlobalAllocGuard() noexcept
        : stack(&active_stack()) {
        ++stack->global_alloc_suppress;
    }
    ~GlobalAllocGuard() noexcept {
        if (stack && stack->global_alloc_suppress > 0)
            --stack->global_alloc_suppress;
    }
    GlobalAllocGuard(const GlobalAllocGuard&) = delete;
    GlobalAllocGuard& operator=(const GlobalAllocGuard&) = delete;
};

// #6292: Iso isolation predicate used by tests and root-scan audits.
[[nodiscard]] inline bool frame_was_isolated_reclaim(std::uint64_t alloc_objs,
                                                     std::uint64_t promoted_objs) noexcept {
    return alloc_objs > 0 && promoted_objs == 0;
}

inline RequestArenaStats snapshot_stats() {
    auto& g = global_state();
    RequestArenaStats out;
    out.arenas_entered = g.arenas_entered.load(std::memory_order_relaxed);
    out.arenas_exited = g.arenas_exited.load(std::memory_order_relaxed);
    out.arena_allocs_total = g.arena_allocs_total.load(std::memory_order_relaxed);
    out.arena_alloc_bytes_total = g.arena_alloc_bytes_total.load(std::memory_order_relaxed);
    out.arena_reclaimed_total = g.arena_reclaimed_total.load(std::memory_order_relaxed);
    out.arena_isolated_reclaims = g.arena_isolated_reclaims.load(std::memory_order_relaxed);
    out.arena_promoted_total = g.arena_promoted_total.load(std::memory_order_relaxed);
    out.arena_promoted_bytes_total = g.arena_promoted_bytes_total.load(std::memory_order_relaxed);
    out.high_promotion_warnings = g.high_promotion_warnings.load(std::memory_order_relaxed);
    out.poison_runs = g.poison_runs.load(std::memory_order_relaxed);
    out.fiber_private_frames = g.fiber_private_frames.load(std::memory_order_relaxed);
    out.fiber_private_graduations = g.fiber_private_graduations.load(std::memory_order_relaxed);
    out.fiber_private_graduated = g.fiber_private_graduated.load(std::memory_order_relaxed);
    for (std::size_t i = 0; i < kEscapeSiteCount; ++i)
        out.by_site[i] = g.by_site[i].load(std::memory_order_relaxed);
    {
        std::scoped_lock lk(g.diag_mu);
        out.last_diagnostic = g.last_diagnostic;
    }
    return out;
}

} // namespace aura::req_arena

#endif // AURA_CORE_REQUEST_ARENA_HH
