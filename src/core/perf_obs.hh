#include "core/scale_constants.hh"
// perf_obs.hh — Issue #5720: Performance observability (HDR pause histograms,
// per-type & call-site sampled allocation stats, fiber blocking durations,
// and Prometheus text exposition).
//
// Design constraints:
//   - Header-only, zero dependency on compiler/serve modules.
//   - Default overhead < 1%: per-type alloc counters use single-writer TLS
//     atomics (no LOCK RMW prefix on x86_64) and sampling is 1 relaxed load.
//   - Call-site sampling overhead < 2% when enabled (AURA_ALLOC_SAMPLE_RATE=N).
//   - Process-wide leaky singleton avoids static-destruction races with
//     thread_local destructors at process exit.
#pragma once
#ifndef AURA_CORE_PERF_OBS_HH
#define AURA_CORE_PERF_OBS_HH

#include "core/runtime_config.hh"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace aura::perf_obs {

// ── Pause phases & HDR histogram (1 us .. 10 s) ─────────────────────────

enum class PausePhase : std::uint8_t {
    Total = 0,
    Safepoint = 1,
    Roots = 2,
    Mark = 3,
    Sweep = 4,
    Compact = 5,
    ArenaPromote = 6,
    Count = 7,
};

inline constexpr std::size_t kPausePhaseCount = static_cast<std::size_t>(PausePhase::Count);

inline constexpr const char* pause_phase_name(PausePhase p) noexcept {
    switch (p) {
        case PausePhase::Total:
            return "total";
        case PausePhase::Safepoint:
            return "safepoint";
        case PausePhase::Roots:
            return "roots";
        case PausePhase::Mark:
            return "mark";
        case PausePhase::Sweep:
            return "sweep";
        case PausePhase::Compact:
            return "compact";
        case PausePhase::ArenaPromote:
            return "arena-promote";
        case PausePhase::Count:
            break;
    }
    return "total";
}

inline constexpr const char* pause_phase_prom_label(PausePhase p) noexcept {
    switch (p) {
        case PausePhase::Total:
            return "total";
        case PausePhase::Safepoint:
            return "safepoint";
        case PausePhase::Roots:
            return "roots";
        case PausePhase::Mark:
            return "mark";
        case PausePhase::Sweep:
            return "sweep";
        case PausePhase::Compact:
            return "compact";
        case PausePhase::ArenaPromote:
            return "arena_promote";
        case PausePhase::Count:
            break;
    }
    return "total";
}

// Log-linear HDR histogram:
//   - Octave 0: [0..15] us (16 exact 1 us buckets)
//   - Octave k in [1..20]: 16 linear sub-buckets covering [16*2^(k-1), 32*2^(k-1)) us
//     (max value 16,777,215 us > 10 s; midpoint error <= 3.125%)
//   - Bucket 336: overflow (>= 16,777,216 us)
struct HdrSnapshot {
    std::uint64_t count = 0;
    std::uint64_t sum_us = 0;
    std::uint64_t max_us = 0;
    std::uint64_t p50_us = 0;
    std::uint64_t p99_us = 0;
    std::uint64_t p999_us = 0;
};

// Standard Prometheus cumulative bucket upper bounds in microseconds (1 us .. 10 s).
inline constexpr std::array<std::uint64_t, 20> kPromBucketBoundsUs = {
    1,
    5,
    10,
    ::aura::scale::kTwentyFive,
    ::aura::scale::kFifty,
    ::aura::scale::kHundred,
    250,
    ::aura::scale::kFiveHundred,
    ::aura::scale::kThousand,
    2500,
    ::aura::scale::kFiveThousand,
    ::aura::scale::kTenThousand,
    25000,
    50000,
    100000,
    250000,
    500000,
    ::aura::scale::kOneMillion,
    5000000,
    10000000,
};

struct HdrHistogram {
    static constexpr std::size_t kSubBucketBits = 4;
    static constexpr std::size_t kSubBuckets = 1u << kSubBucketBits; // 16
    static constexpr std::size_t kMaxOctave = 20;                    // covers up to 16.77 s
    static constexpr std::size_t kOverflowBucket = (kMaxOctave + 1) * kSubBuckets; // 336
    static constexpr std::size_t kTotalBuckets = kOverflowBucket + 1;              // 337

    std::atomic<std::uint64_t> count{0};
    std::atomic<std::uint64_t> sum_us{0};
    std::atomic<std::uint64_t> max_us{0};
    std::array<std::atomic<std::uint64_t>, kTotalBuckets> buckets{};

    static constexpr std::size_t bucket_index(std::uint64_t us) noexcept {
        if (us < kSubBuckets)
            return static_cast<std::size_t>(us);
        const auto bw = static_cast<std::size_t>(std::bit_width(us)); // >= 5
        const std::size_t octave = bw - kSubBucketBits;               // >= 1
        if (octave > kMaxOctave)
            return kOverflowBucket;
        const std::size_t shift = octave - 1;
        const std::size_t sub = static_cast<std::size_t>((us >> shift) & (kSubBuckets - 1));
        return octave * kSubBuckets + sub;
    }

    static constexpr std::uint64_t bucket_low_us(std::size_t idx) noexcept {
        if (idx < kSubBuckets)
            return static_cast<std::uint64_t>(idx);
        if (idx >= kOverflowBucket)
            return std::uint64_t{1} << (kMaxOctave + kSubBucketBits);
        const std::size_t octave = idx >> kSubBucketBits;
        const std::size_t sub = idx & (kSubBuckets - 1);
        const std::size_t shift = octave - 1;
        return (static_cast<std::uint64_t>(kSubBuckets) + sub) << shift;
    }

    static constexpr std::uint64_t bucket_high_us(std::size_t idx) noexcept {
        if (idx < kSubBuckets)
            return static_cast<std::uint64_t>(idx);
        if (idx >= kOverflowBucket)
            return ~std::uint64_t{0};
        const std::size_t octave = idx >> kSubBucketBits;
        const std::size_t shift = octave - 1;
        return bucket_low_us(idx) + (std::uint64_t{1} << shift) - 1;
    }

    static constexpr std::uint64_t bucket_mid_us(std::size_t idx, std::uint64_t max_val) noexcept {
        if (idx < kSubBuckets)
            return static_cast<std::uint64_t>(idx);
        if (idx >= kOverflowBucket)
            return max_val;
        const std::size_t octave = idx >> kSubBucketBits;
        const std::size_t shift = octave - 1;
        const std::uint64_t low = bucket_low_us(idx);
        const std::uint64_t mid = low + ((std::uint64_t{1} << shift) >> 1);
        return mid > max_val ? max_val : mid;
    }

    void record(std::uint64_t us) noexcept {
        const std::size_t idx = bucket_index(us);
        buckets[idx].fetch_add(1, std::memory_order_relaxed);
        count.fetch_add(1, std::memory_order_relaxed);
        sum_us.fetch_add(us, std::memory_order_relaxed);
        std::uint64_t cur = max_us.load(std::memory_order_relaxed);
        while (us > cur && !max_us.compare_exchange_weak(cur, us, std::memory_order_relaxed,
                                                         std::memory_order_relaxed)) {
        }
    }

    [[nodiscard]] HdrSnapshot snapshot() const noexcept {
        HdrSnapshot out;
        out.sum_us = sum_us.load(std::memory_order_relaxed);
        out.max_us = max_us.load(std::memory_order_relaxed);
        std::array<std::uint64_t, kTotalBuckets> snap{};
        std::uint64_t total = 0;
        for (std::size_t i = 0; i < kTotalBuckets; ++i) {
            const std::uint64_t c = buckets[i].load(std::memory_order_relaxed);
            snap[i] = c;
            total += c;
        }
        out.count = total;
        if (total == 0)
            return out;
        auto pct = [&](double q) -> std::uint64_t {
            std::uint64_t rank =
                static_cast<std::uint64_t>(std::ceil(q * static_cast<double>(total)));
            if (rank < 1)
                rank = 1;
            if (rank > total)
                rank = total;
            std::uint64_t seen = 0;
            for (std::size_t i = 0; i < kTotalBuckets; ++i) {
                seen += snap[i];
                if (seen >= rank)
                    return bucket_mid_us(i, out.max_us);
            }
            return out.max_us;
        };
        out.p50_us = pct(0.50);
        out.p99_us = pct(0.99);
        out.p999_us = pct(0.999);
        return out;
    }

    // Aggregate into cumulative Prometheus bucket counts aligned with kPromBucketBoundsUs.
    void snapshot_prom_buckets(std::array<std::uint64_t, kPromBucketBoundsUs.size() + 1>& cum,
                               std::uint64_t& out_count, std::uint64_t& out_sum) const noexcept {
        std::array<std::uint64_t, kPromBucketBoundsUs.size() + 1> per{};
        std::uint64_t total = 0;
        for (std::size_t i = 0; i < kTotalBuckets; ++i) {
            const std::uint64_t c = buckets[i].load(std::memory_order_relaxed);
            if (c == 0)
                continue;
            total += c;
            const std::uint64_t hi = bucket_high_us(i);
            std::size_t dst = kPromBucketBoundsUs.size(); // +Inf
            for (std::size_t b = 0; b < kPromBucketBoundsUs.size(); ++b) {
                if (hi <= kPromBucketBoundsUs[b]) {
                    dst = b;
                    break;
                }
            }
            per[dst] += c;
        }
        std::uint64_t running = 0;
        for (std::size_t b = 0; b < per.size(); ++b) {
            running += per[b];
            cum[b] = running;
        }
        out_count = total;
        out_sum = sum_us.load(std::memory_order_relaxed);
    }
};

// ── Per-type & call-site sampled allocation stats ───────────────────────

enum class AllocType : std::uint8_t {
    Pair = 0,
    String = 1,
    Vector = 2,
    Closure = 3,
    Bytes = 4,
    Count = 5,
};

inline constexpr std::size_t kAllocTypeCount = static_cast<std::size_t>(AllocType::Count);

inline constexpr const char* alloc_type_name(AllocType t) noexcept {
    switch (t) {
        case AllocType::Pair:
            return "pair";
        case AllocType::String:
            return "string";
        case AllocType::Vector:
            return "vector";
        case AllocType::Closure:
            return "closure";
        case AllocType::Bytes:
            return "bytes";
        case AllocType::Count:
            break;
    }
    return "pair";
}

struct AllocTypeStat {
    std::uint64_t count = 0;
    std::uint64_t bytes = 0;
};

struct CallsiteSample {
    std::string site;
    AllocType type = AllocType::Pair;
    std::uint64_t samples = 0;
    std::uint64_t sampled_bytes = 0;
};

struct AllocSnapshot {
    std::array<AllocTypeStat, kAllocTypeCount> by_type{};
    std::uint64_t sample_rate = 0;
    std::uint64_t samples_total = 0;
    std::vector<CallsiteSample> callsites;
};

// ── Fiber blocking duration tracking ────────────────────────────────────

enum class BlockCategory : std::uint8_t {
    Io = 0,
    Channel = 1,
    Offload = 2,
    Blocking = 3,
    Count = 4,
};

inline constexpr std::size_t kBlockCategoryCount = static_cast<std::size_t>(BlockCategory::Count);

inline constexpr const char* block_category_name(BlockCategory c) noexcept {
    switch (c) {
        case BlockCategory::Io:
            return "io";
        case BlockCategory::Channel:
            return "channel";
        case BlockCategory::Offload:
            return "offload";
        case BlockCategory::Blocking:
            return "blocking";
        case BlockCategory::Count:
            break;
    }
    return "blocking";
}

struct FiberBlockEntry {
    std::uint64_t fiber_id = 0;
    BlockCategory category = BlockCategory::Blocking;
    std::string prim;
    std::uint64_t count = 0;
    std::uint64_t total_us = 0;
    std::uint64_t max_us = 0;
};

struct FiberBlockSnapshot {
    std::array<HdrSnapshot, kBlockCategoryCount> by_category{};
    std::vector<FiberBlockEntry> entries;
};

using FiberIdFn = std::uint64_t (*)() noexcept;

// ── Internal process-wide state (leaky singleton) ───────────────────────

struct TlsAllocCounters {
    std::array<std::atomic<std::uint64_t>, kAllocTypeCount> count{};
    std::array<std::atomic<std::uint64_t>, kAllocTypeCount> bytes{};
};

struct State {
    std::array<HdrHistogram, kPausePhaseCount> pause_hists{};
    std::atomic<std::uint64_t> arena_promote_objects{0};
    std::atomic<std::uint64_t> arena_promote_bytes{0};

    // Allocation stats
    std::mutex tls_mu;
    std::vector<TlsAllocCounters*> live_tls;
    std::array<std::uint64_t, kAllocTypeCount> dead_count{};
    std::array<std::uint64_t, kAllocTypeCount> dead_bytes{};

    // Call-site sampling (0 = disabled)
    std::atomic<std::uint64_t> sample_rate{0};
    std::atomic<std::uint64_t> samples_total{0};
    std::mutex callsite_mu;
    static constexpr std::size_t kMaxCallsiteEntries = 512;
    struct CallsiteVal {
        AllocType type = AllocType::Pair;
        std::uint64_t samples = 0;
        std::uint64_t sampled_bytes = 0;
    };
    std::unordered_map<std::string, CallsiteVal> callsites;

    // Fiber blocking stats
    std::atomic<FiberIdFn> fiber_id_fn{nullptr};
    std::array<HdrHistogram, kBlockCategoryCount> block_hists{};
    std::mutex block_mu;
    static constexpr std::size_t kMaxBlockEntries = 1024;
    std::unordered_map<std::string, FiberBlockEntry> block_entries;

    State() noexcept {
        if (const char* raw = ::aura::config::raw(::aura::config::Key::AURA_ALLOC_SAMPLE_RATE)) {
            if (raw[0] != '\0') {
                char* end = nullptr;
                const long long v = std::strtoll(raw, &end, 10);
                if (end != raw && v > 0)
                    sample_rate.store(static_cast<std::uint64_t>(v), std::memory_order_relaxed);
            }
        }
    }
};

inline State& state() noexcept {
    static State* s = new State();
    return *s;
}

// ── Thread-local allocation counters & call-site stack ──────────────────

struct TlsAllocSlot {
    TlsAllocCounters counters{};
    std::uint64_t sample_countdown = 0;

    static constexpr std::size_t kMaxSiteDepth = 8;
    std::array<const char*, kMaxSiteDepth> site_frames{};
    std::uint8_t site_depth = 0;

    TlsAllocSlot() {
        auto& s = state();
        std::scoped_lock lock(s.tls_mu);
        s.live_tls.push_back(&counters);
    }
    ~TlsAllocSlot() {
        auto& s = state();
        std::scoped_lock lock(s.tls_mu);
        for (std::size_t i = 0; i < kAllocTypeCount; ++i) {
            s.dead_count[i] += counters.count[i].load(std::memory_order_relaxed);
            s.dead_bytes[i] += counters.bytes[i].load(std::memory_order_relaxed);
        }
        auto it = std::find(s.live_tls.begin(), s.live_tls.end(), &counters);
        if (it != s.live_tls.end())
            s.live_tls.erase(it);
    }
};

inline TlsAllocSlot& tls_alloc_slot() noexcept {
    thread_local TlsAllocSlot slot;
    return slot;
}

// ── Public API: Pause histograms ────────────────────────────────────────

inline void record_gc_pause_phase(const char* phase, std::uint64_t dur_us) noexcept {
    if (!phase)
        return;
    auto& s = state();
    PausePhase idx = PausePhase::Total;
    if (std::strcmp(phase, "total") == 0)
        idx = PausePhase::Total;
    else if (std::strcmp(phase, "safepoint") == 0)
        idx = PausePhase::Safepoint;
    else if (std::strcmp(phase, "roots") == 0)
        idx = PausePhase::Roots;
    else if (std::strcmp(phase, "mark") == 0)
        idx = PausePhase::Mark;
    else if (std::strcmp(phase, "sweep") == 0)
        idx = PausePhase::Sweep;
    else if (std::strcmp(phase, "compact") == 0)
        idx = PausePhase::Compact;
    else if (std::strcmp(phase, "arena-promote") == 0 || std::strcmp(phase, "arena_promote") == 0)
        idx = PausePhase::ArenaPromote;
    else
        return;
    s.pause_hists[static_cast<std::size_t>(idx)].record(dur_us);
}

inline void record_arena_promote(std::uint64_t dur_us, std::uint64_t promoted_objs,
                                 std::uint64_t promoted_bytes) noexcept {
    auto& s = state();
    s.pause_hists[static_cast<std::size_t>(PausePhase::ArenaPromote)].record(dur_us);
    if (promoted_objs > 0)
        s.arena_promote_objects.fetch_add(promoted_objs, std::memory_order_relaxed);
    if (promoted_bytes > 0)
        s.arena_promote_bytes.fetch_add(promoted_bytes, std::memory_order_relaxed);
}

// ── Public API: Allocation tracking & optional call-site sampling ───────

inline std::uint64_t alloc_sample_rate() noexcept {
    return state().sample_rate.load(std::memory_order_relaxed);
}

inline void set_alloc_sample_rate(std::uint64_t rate) noexcept {
    state().sample_rate.store(rate, std::memory_order_relaxed);
}

inline bool alloc_sampling_enabled() noexcept {
    return alloc_sample_rate() > 0;
}

// Push a static/stack-alive Aura function name onto the TLS call-site stack.
// Zero-cost fast path when sampling is disabled (1 relaxed atomic load).
struct AllocSiteScope {
    bool pushed = false;
    explicit AllocSiteScope(const char* name) noexcept {
        if (!name || name[0] == '\0' || !alloc_sampling_enabled())
            return;
        auto& slot = tls_alloc_slot();
        if (slot.site_depth < TlsAllocSlot::kMaxSiteDepth) {
            slot.site_frames[slot.site_depth++] = name;
            pushed = true;
        }
    }
    ~AllocSiteScope() noexcept {
        if (pushed) {
            auto& slot = tls_alloc_slot();
            if (slot.site_depth > 0)
                --slot.site_depth;
        }
    }
    AllocSiteScope(const AllocSiteScope&) = delete;
    AllocSiteScope& operator=(const AllocSiteScope&) = delete;
};

// TCO-safe call-site frame guard for trampoline loops (eval_flat):
// Captures the depth on entry and restores it on exit; set() updates the
// frame at base_depth without growing depth across tail calls.
struct AllocSiteTrampolineGuard {
    std::uint8_t base_depth = 0;
    bool armed = false;
    AllocSiteTrampolineGuard* prev_guard = nullptr;
    std::string active_name;

    static AllocSiteTrampolineGuard*& tls_head() noexcept {
        thread_local AllocSiteTrampolineGuard* head = nullptr;
        return head;
    }

    AllocSiteTrampolineGuard() noexcept {
        if (alloc_sampling_enabled()) {
            base_depth = tls_alloc_slot().site_depth;
            prev_guard = tls_head();
            tls_head() = this;
            armed = true;
        }
    }
    void set(std::string_view name) noexcept {
        if (!armed || name.empty())
            return;
        active_name.assign(name.data(), name.size());
        auto& slot = tls_alloc_slot();
        if (base_depth < TlsAllocSlot::kMaxSiteDepth) {
            slot.site_frames[base_depth] = active_name.c_str();
            if (slot.site_depth <= base_depth)
                slot.site_depth = static_cast<std::uint8_t>(base_depth + 1);
        }
    }
    ~AllocSiteTrampolineGuard() noexcept {
        if (armed) {
            tls_alloc_slot().site_depth = base_depth;
            tls_head() = prev_guard;
        }
    }
    AllocSiteTrampolineGuard(const AllocSiteTrampolineGuard&) = delete;
    AllocSiteTrampolineGuard& operator=(const AllocSiteTrampolineGuard&) = delete;
};

inline void set_current_trampoline_site(std::string_view name) noexcept {
    if (auto* g = AllocSiteTrampolineGuard::tls_head())
        g->set(name);
}

inline void record_alloc_sample_slow(TlsAllocSlot& slot, AllocType type, std::uint64_t bytes) {
    auto& s = state();
    s.samples_total.fetch_add(1, std::memory_order_relaxed);
    std::string site;
    if (slot.site_depth == 0) {
        site = "<top>";
    } else {
        const std::size_t start =
            slot.site_depth > 3 ? static_cast<std::size_t>(slot.site_depth - 3) : 0;
        for (std::size_t i = start; i < slot.site_depth; ++i) {
            if (!site.empty())
                site += " > ";
            site += slot.site_frames[i] ? slot.site_frames[i] : "<anon>";
        }
    }
    std::string key = site;
    key.push_back('|');
    key += alloc_type_name(type);
    std::scoped_lock lock(s.callsite_mu);
    auto it = s.callsites.find(key);
    if (it != s.callsites.end()) {
        it->second.samples += 1;
        it->second.sampled_bytes += bytes;
    } else if (s.callsites.size() < State::kMaxCallsiteEntries) {
        s.callsites.emplace(std::move(key), State::CallsiteVal{type, 1, bytes});
    } else {
        std::string other_key = "<other>|";
        other_key += alloc_type_name(type);
        auto& entry = s.callsites[other_key];
        entry.type = type;
        entry.samples += 1;
        entry.sampled_bytes += bytes;
    }
}

// Hot-path allocation recorder:
// Uses single-writer relaxed store(load + delta) — NO atomic LOCK prefix on x86_64.
inline void record_alloc(AllocType type, std::uint64_t bytes) noexcept {
    auto& slot = tls_alloc_slot();
    const auto idx = static_cast<std::size_t>(type);
    auto& c = slot.counters.count[idx];
    auto& b = slot.counters.bytes[idx];
    c.store(c.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
    b.store(b.load(std::memory_order_relaxed) + bytes, std::memory_order_relaxed);

    const std::uint64_t rate = state().sample_rate.load(std::memory_order_relaxed);
    if (rate == 0) [[likely]]
        return;
    if (slot.sample_countdown == 0 || slot.sample_countdown > rate)
        slot.sample_countdown = rate;
    if (--slot.sample_countdown == 0) {
        slot.sample_countdown = rate;
        record_alloc_sample_slow(slot, type, bytes);
    }
}

// Issue #5856: n allocations of `bytes` each (a batch mint). Same counters
// as n record_alloc calls; with sampling on it takes the per-allocation
// path so the sample stream is unchanged.
inline void record_alloc_n(AllocType type, std::uint64_t bytes, std::uint64_t n) noexcept {
    if (n == 0)
        return;
    if (state().sample_rate.load(std::memory_order_relaxed) != 0) [[unlikely]] {
        for (std::uint64_t i = 0; i < n; ++i)
            record_alloc(type, bytes);
        return;
    }
    auto& slot = tls_alloc_slot();
    const auto idx = static_cast<std::size_t>(type);
    auto& c = slot.counters.count[idx];
    auto& b = slot.counters.bytes[idx];
    c.store(c.load(std::memory_order_relaxed) + n, std::memory_order_relaxed);
    b.store(b.load(std::memory_order_relaxed) + bytes * n, std::memory_order_relaxed);
}

inline AllocSnapshot snapshot_alloc() {
    auto& s = state();
    AllocSnapshot out;
    out.sample_rate = s.sample_rate.load(std::memory_order_relaxed);
    out.samples_total = s.samples_total.load(std::memory_order_relaxed);
    {
        std::scoped_lock lock(s.tls_mu);
        for (std::size_t i = 0; i < kAllocTypeCount; ++i) {
            out.by_type[i].count = s.dead_count[i];
            out.by_type[i].bytes = s.dead_bytes[i];
        }
        for (const auto* slot : s.live_tls) {
            for (std::size_t i = 0; i < kAllocTypeCount; ++i) {
                out.by_type[i].count += slot->count[i].load(std::memory_order_relaxed);
                out.by_type[i].bytes += slot->bytes[i].load(std::memory_order_relaxed);
            }
        }
    }
    {
        std::scoped_lock lock(s.callsite_mu);
        out.callsites.reserve(s.callsites.size());
        for (const auto& [k, v] : s.callsites) {
            const auto bar = k.rfind('|');
            const std::string site = bar == std::string::npos ? k : k.substr(0, bar);
            out.callsites.push_back(CallsiteSample{site, v.type, v.samples, v.sampled_bytes});
        }
    }
    std::sort(
        out.callsites.begin(), out.callsites.end(),
        [](const CallsiteSample& a, const CallsiteSample& b) { return a.samples > b.samples; });
    return out;
}

// ── Public API: Fiber blocking duration tracking ────────────────────────

inline void set_current_fiber_id_fn(FiberIdFn fn) noexcept {
    state().fiber_id_fn.store(fn, std::memory_order_release);
}

inline std::uint64_t current_fiber_id() noexcept {
    auto fn = state().fiber_id_fn.load(std::memory_order_acquire);
    return fn ? fn() : 0;
}

inline std::uint64_t now_steady_us() noexcept {
    return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(
                                          std::chrono::steady_clock::now().time_since_epoch())
                                          .count());
}

inline void record_fiber_block(std::uint64_t fiber_id, BlockCategory cat, std::string_view prim,
                               std::uint64_t dur_us) {
    auto& obs_state = state();
    obs_state.block_hists[static_cast<std::size_t>(cat)].record(dur_us);

    // Perf-gate follow-up (#6016): the previous path built a heap-allocated
    // std::string key on every call (1ms fiber:sleep poll loops burned ~1%
    // CPU in to_string + map lookup). Cache the entry pointer per thread;
    // unordered_map node addresses stay stable (no erase path) and entries
    // are still mutated under block_mu.
    struct FiberBlockCache {
        const State* state = nullptr;
        std::uint64_t fiber_id = 0;
        BlockCategory cat = BlockCategory::Blocking;
        std::string prim;
        FiberBlockEntry* entry = nullptr;
    };
    static thread_local FiberBlockCache cache;
    if (cache.state != &obs_state || cache.fiber_id != fiber_id || cache.cat != cat ||
        std::string_view(cache.prim) != prim) {
        std::string key;
        key.reserve(prim.size() + ::aura::scale::kTwentyEight);
        key += std::to_string(fiber_id);
        key.push_back('|');
        key += block_category_name(cat);
        key.push_back('|');
        key.append(prim.data(), prim.size());

        std::scoped_lock lock(obs_state.block_mu);
        auto found = obs_state.block_entries.find(key);
        if (found != obs_state.block_entries.end()) {
            auto& entry = found->second;
            entry.count += 1;
            entry.total_us += dur_us;
            if (dur_us > entry.max_us)
                entry.max_us = dur_us;
            cache.entry = &entry;
        } else if (obs_state.block_entries.size() < State::kMaxBlockEntries) {
            auto inserted = obs_state.block_entries.emplace(
                std::move(key),
                FiberBlockEntry{fiber_id, cat, std::string(prim), 1, dur_us, dur_us});
            cache.entry = &inserted.first->second;
        } else {
            std::string other_key = "0|";
            other_key += block_category_name(cat);
            other_key += "|<other>";
            auto& entry = obs_state.block_entries[other_key];
            entry.fiber_id = 0;
            entry.category = cat;
            if (entry.prim.empty())
                entry.prim = "<other>";
            entry.count += 1;
            entry.total_us += dur_us;
            if (dur_us > entry.max_us)
                entry.max_us = dur_us;
            cache.entry = &entry;
        }
        cache.state = &obs_state;
        cache.fiber_id = fiber_id;
        cache.cat = cat;
        cache.prim.assign(prim.data(), prim.size());
        return;
    }

    std::scoped_lock lock(obs_state.block_mu);
    auto& entry = *cache.entry;
    entry.count += 1;
    entry.total_us += dur_us;
    if (dur_us > entry.max_us)
        entry.max_us = dur_us;
}

struct FiberBlockScope {
    BlockCategory cat;
    std::string_view prim;
    std::uint64_t fiber_id = 0;
    std::uint64_t start_us = 0;
    bool active = true;

    FiberBlockScope(BlockCategory c, std::string_view prim_name, bool enable = true) noexcept
        : cat(c)
        , prim(prim_name)
        , active(enable) {
        if (active) {
            fiber_id = current_fiber_id();
            start_us = now_steady_us();
        }
    }
    ~FiberBlockScope() {
        if (!active)
            return;
        const std::uint64_t end_us = now_steady_us();
        const std::uint64_t dur_us = end_us >= start_us ? (end_us - start_us) : 0;
        record_fiber_block(fiber_id, cat, prim, dur_us);
    }
    FiberBlockScope(const FiberBlockScope&) = delete;
    FiberBlockScope& operator=(const FiberBlockScope&) = delete;
};

inline FiberBlockSnapshot snapshot_fiber_block() {
    auto& s = state();
    FiberBlockSnapshot out;
    for (std::size_t i = 0; i < kBlockCategoryCount; ++i)
        out.by_category[i] = s.block_hists[i].snapshot();
    {
        std::scoped_lock lock(s.block_mu);
        out.entries.reserve(s.block_entries.size());
        for (const auto& [_, e] : s.block_entries)
            out.entries.push_back(e);
    }
    std::sort(
        out.entries.begin(), out.entries.end(),
        [](const FiberBlockEntry& a, const FiberBlockEntry& b) { return a.total_us > b.total_us; });
    return out;
}

// ── Snapshot all pause phases & Prometheus text exposition ──────────────

struct PerfPauseSnapshot {
    std::array<HdrSnapshot, kPausePhaseCount> phases{};
    std::uint64_t arena_promote_objects = 0;
    std::uint64_t arena_promote_bytes = 0;
};

inline PerfPauseSnapshot snapshot_pauses() noexcept {
    auto& s = state();
    PerfPauseSnapshot out;
    for (std::size_t i = 0; i < kPausePhaseCount; ++i)
        out.phases[i] = s.pause_hists[i].snapshot();
    out.arena_promote_objects = s.arena_promote_objects.load(std::memory_order_relaxed);
    out.arena_promote_bytes = s.arena_promote_bytes.load(std::memory_order_relaxed);
    return out;
}

inline std::string prom_escape_label(std::string_view raw) {
    std::string out;
    out.reserve(raw.size());
    for (char c : raw) {
        if (c == '\\' || c == '"') {
            out.push_back('\\');
            out.push_back(c);
        } else if (c == '\n') {
            out += "\\n";
        } else {
            out.push_back(c);
        }
    }
    return out;
}

inline std::string to_prometheus() {
    auto& s = state();
    std::string out;
    out.reserve(::aura::scale::kFourK);

    // 1. GC & arena promotion pause HDR histograms (1 us .. 10 s)
    out += "# HELP aura_gc_pause_us GC STW phase and arena promotion pause duration in "
           "microseconds.\n";
    out += "# TYPE aura_gc_pause_us histogram\n";
    for (std::size_t p = 0; p < kPausePhaseCount; ++p) {
        std::array<std::uint64_t, kPromBucketBoundsUs.size() + 1> cum{};
        std::uint64_t cnt = 0;
        std::uint64_t sum = 0;
        s.pause_hists[p].snapshot_prom_buckets(cum, cnt, sum);
        if (cnt == 0 && p != static_cast<std::size_t>(PausePhase::Total))
            continue;
        const char* plabel = pause_phase_prom_label(static_cast<PausePhase>(p));
        for (std::size_t b = 0; b < kPromBucketBoundsUs.size(); ++b) {
            out += "aura_gc_pause_us_bucket{phase=\"";
            out += plabel;
            out += "\",le=\"";
            out += std::to_string(kPromBucketBoundsUs[b]);
            out += "\"} ";
            out += std::to_string(cum[b]);
            out += "\n";
        }
        out += "aura_gc_pause_us_bucket{phase=\"";
        out += plabel;
        out += "\",le=\"+Inf\"} ";
        out += std::to_string(cum[kPromBucketBoundsUs.size()]);
        out += "\n";
        out += "aura_gc_pause_us_sum{phase=\"";
        out += plabel;
        out += "\"} ";
        out += std::to_string(sum);
        out += "\n";
        out += "aura_gc_pause_us_count{phase=\"";
        out += plabel;
        out += "\"} ";
        out += std::to_string(cnt);
        out += "\n";
    }

    const auto pauses = snapshot_pauses();
    out += "# HELP aura_gc_pause_quantile_us HDR-estimated GC/arena pause quantiles in "
           "microseconds.\n";
    out += "# TYPE aura_gc_pause_quantile_us gauge\n";
    for (std::size_t p = 0; p < kPausePhaseCount; ++p) {
        const auto& h = pauses.phases[p];
        if (h.count == 0 && p != static_cast<std::size_t>(PausePhase::Total))
            continue;
        const char* plabel = pause_phase_prom_label(static_cast<PausePhase>(p));
        out += "aura_gc_pause_quantile_us{phase=\"" + std::string(plabel) +
               "\",quantile=\"0.5\"} " + std::to_string(h.p50_us) + "\n";
        out += "aura_gc_pause_quantile_us{phase=\"" + std::string(plabel) +
               "\",quantile=\"0.99\"} " + std::to_string(h.p99_us) + "\n";
        out += "aura_gc_pause_quantile_us{phase=\"" + std::string(plabel) +
               "\",quantile=\"0.999\"} " + std::to_string(h.p999_us) + "\n";
        out += "aura_gc_pause_quantile_us{phase=\"" + std::string(plabel) +
               "\",quantile=\"max\"} " + std::to_string(h.max_us) + "\n";
    }

    out +=
        "# HELP aura_arena_promote_objects_total Total objects promoted out of request arenas.\n";
    out += "# TYPE aura_arena_promote_objects_total counter\n";
    out +=
        "aura_arena_promote_objects_total " + std::to_string(pauses.arena_promote_objects) + "\n";
    out += "# HELP aura_arena_promote_bytes_total Total bytes promoted out of request arenas.\n";
    out += "# TYPE aura_arena_promote_bytes_total counter\n";
    out += "aura_arena_promote_bytes_total " + std::to_string(pauses.arena_promote_bytes) + "\n";

    // 2. Per-type & sampled call-site allocation stats
    const auto alloc = snapshot_alloc();
    out += "# HELP aura_alloc_objects_total Total heap objects allocated by type.\n";
    out += "# TYPE aura_alloc_objects_total counter\n";
    for (std::size_t i = 0; i < kAllocTypeCount; ++i) {
        out += "aura_alloc_objects_total{type=\"" +
               std::string(alloc_type_name(static_cast<AllocType>(i))) + "\"} " +
               std::to_string(alloc.by_type[i].count) + "\n";
    }
    out += "# HELP aura_alloc_bytes_total Total heap bytes allocated by type.\n";
    out += "# TYPE aura_alloc_bytes_total counter\n";
    for (std::size_t i = 0; i < kAllocTypeCount; ++i) {
        out += "aura_alloc_bytes_total{type=\"" +
               std::string(alloc_type_name(static_cast<AllocType>(i))) + "\"} " +
               std::to_string(alloc.by_type[i].bytes) + "\n";
    }
    out += "# HELP aura_alloc_sample_rate Current call-site allocation sampling rate (0=off).\n";
    out += "# TYPE aura_alloc_sample_rate gauge\n";
    out += "aura_alloc_sample_rate " + std::to_string(alloc.sample_rate) + "\n";
    if (!alloc.callsites.empty()) {
        out +=
            "# HELP aura_alloc_callsite_samples_total Sampled allocations by call site and type.\n";
        out += "# TYPE aura_alloc_callsite_samples_total counter\n";
        const std::size_t limit =
            std::min<std::size_t>(alloc.callsites.size(), ::aura::scale::kBits64);
        for (std::size_t i = 0; i < limit; ++i) {
            const auto& cs = alloc.callsites[i];
            out += "aura_alloc_callsite_samples_total{site=\"" + prom_escape_label(cs.site) +
                   "\",type=\"" + alloc_type_name(cs.type) + "\"} " + std::to_string(cs.samples) +
                   "\n";
        }
    }

    // 3. Fiber blocking duration stats
    const auto fb = snapshot_fiber_block();
    out += "# HELP aura_fiber_block_us Fiber blocking wait duration by category in microseconds.\n";
    out += "# TYPE aura_fiber_block_us histogram\n";
    for (std::size_t c = 0; c < kBlockCategoryCount; ++c) {
        std::array<std::uint64_t, kPromBucketBoundsUs.size() + 1> cum{};
        std::uint64_t cnt = 0;
        std::uint64_t sum = 0;
        s.block_hists[c].snapshot_prom_buckets(cum, cnt, sum);
        if (cnt == 0)
            continue;
        const char* clabel = block_category_name(static_cast<BlockCategory>(c));
        for (std::size_t b = 0; b < kPromBucketBoundsUs.size(); ++b) {
            out += "aura_fiber_block_us_bucket{category=\"" + std::string(clabel) + "\",le=\"" +
                   std::to_string(kPromBucketBoundsUs[b]) + "\"} " + std::to_string(cum[b]) + "\n";
        }
        out += "aura_fiber_block_us_bucket{category=\"" + std::string(clabel) + "\",le=\"+Inf\"} " +
               std::to_string(cum[kPromBucketBoundsUs.size()]) + "\n";
        out += "aura_fiber_block_us_sum{category=\"" + std::string(clabel) + "\"} " +
               std::to_string(sum) + "\n";
        out += "aura_fiber_block_us_count{category=\"" + std::string(clabel) + "\"} " +
               std::to_string(cnt) + "\n";
    }
    if (!fb.entries.empty()) {
        out += "# HELP aura_fiber_block_duration_us_total Total fiber blocking microseconds by "
               "fiber and primitive.\n";
        out += "# TYPE aura_fiber_block_duration_us_total counter\n";
        out += "# HELP aura_fiber_block_events_total Total fiber blocking events by fiber and "
               "primitive.\n";
        out += "# TYPE aura_fiber_block_events_total counter\n";
        out += "# HELP aura_fiber_block_max_us Max single fiber blocking wait in microseconds.\n";
        out += "# TYPE aura_fiber_block_max_us gauge\n";
        const std::size_t limit =
            std::min<std::size_t>(fb.entries.size(), ::aura::scale::kOneTwentyEight);
        for (std::size_t i = 0; i < limit; ++i) {
            const auto& e = fb.entries[i];
            const std::string labels =
                "{category=\"" + std::string(block_category_name(e.category)) + "\",prim=\"" +
                prom_escape_label(e.prim) + "\",fiber=\"" + std::to_string(e.fiber_id) + "\"}";
            out += "aura_fiber_block_duration_us_total" + labels + " " +
                   std::to_string(e.total_us) + "\n";
            out += "aura_fiber_block_events_total" + labels + " " + std::to_string(e.count) + "\n";
            out += "aura_fiber_block_max_us" + labels + " " + std::to_string(e.max_us) + "\n";
        }
    }

    return out;
}

} // namespace aura::perf_obs

#endif // AURA_CORE_PERF_OBS_HH
