// heap_budget.hh — Issue #5742: process-wide memory budget for small machines.
//
// The budget is over everything the runtime occupies (heap objects, region /
// SoA metadata, fragmentation, committed-but-not-returned pages), so the
// #5733 RSS growth cannot bypass it. The limit comes from AURA_HEAP_MAX, else
// the cgroup (v2 memory.max / v1 memory.limit_in_bytes), else physical memory;
// the default budget is 60% of that limit. Header-only: readers are cheap and
// there is no setup step.
#ifndef AURA_CORE_HEAP_BUDGET_HH
#define AURA_CORE_HEAP_BUDGET_HH

#include "core/ownership.hh"
#include "core/runtime_config.hh"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <string_view>

#if defined(__unix__) || defined(__APPLE__)
#include <unistd.h>
#endif

namespace aura::heap_budget {

// "512M" / "2G" / "1048576"; anything unparsable is 0 (unset).
inline std::uint64_t parse_bytes(std::string_view text) noexcept {
    std::uint64_t value = 0;
    std::size_t i = 0;
    while (i < text.size() && text[i] >= '0' && text[i] <= '9') {
        value = value * 10 + static_cast<std::uint64_t>(text[i] - '0');
        ++i;
    }
    if (i == 0)
        return 0;
    if (i < text.size()) {
        switch (text[i]) {
            case 'K':
            case 'k':
                value <<= 10;
                break;
            case 'M':
            case 'm':
                value <<= 20;
                break;
            case 'G':
            case 'g':
                value <<= 30;
                break;
            case 'T':
            case 't':
                value <<= 40;
                break;
            default:
                break;
        }
    }
    return value;
}

// Issue #5927: native (non-Aura) memory counted by RSS but unrecoverable by
// the collector. It is subtracted before pressure/OOM, so an extension that
// maps hundreds of MiB no longer makes the Aura heap look exhausted. Bytes
// come from AURA_HEAP_NATIVE_RESERVED (a fixed reservation) plus runtime
// registrations for dynamically sized native buffers.
inline std::atomic<std::uint64_t>& registered_native_bytes() {
    static std::atomic<std::uint64_t> bytes{0};
    return bytes;
}

inline void note_native_reserved(std::uint64_t bytes) noexcept {
    (void)registered_native_bytes().fetch_add(bytes, std::memory_order_relaxed);
}

inline void release_native_reserved(std::uint64_t bytes) noexcept {
    auto& cell = registered_native_bytes();
    std::uint64_t cur = cell.load(std::memory_order_relaxed);
    while (cur != 0) {
        const std::uint64_t next = cur > bytes ? cur - bytes : 0;
        if (cell.compare_exchange_weak(cur, next, std::memory_order_relaxed))
            break;
    }
}

inline void reset_native_reserved_for_test() noexcept {
    registered_native_bytes().store(0, std::memory_order_relaxed);
}

inline std::uint64_t native_reserved_bytes() noexcept {
    std::uint64_t bytes = registered_native_bytes().load(std::memory_order_relaxed);
    if (const char* env = ::aura::config::raw(::aura::config::Key::AURA_HEAP_NATIVE_RESERVED);
        env != nullptr) {
        const auto configured = parse_bytes(env);
        const auto cap = UINT64_MAX - bytes;
        bytes += std::min(configured, cap);
    }
    return bytes;
}

inline std::uint64_t read_limit_file(const char* path) noexcept {
    // unique_file owns the FILE. A raw FILE* from fopen is an owning-memory
    // finding on every changed line (#4936).
    const aura::core::unique_file file = aura::core::open_file(path, "re");
    if (file == nullptr)
        return 0;
    char buf[64] = {};
    const std::size_t n = std::fread(buf, 1, sizeof(buf) - 1, file.get());
    if (n == 0)
        return 0;
    return parse_bytes(std::string_view(buf, n)); // "max" parses as 0
}

// cgroup v2 then v1; a sentinel "unlimited" value is treated as unset.
inline std::uint64_t cgroup_limit_bytes() noexcept {
    std::uint64_t limit = read_limit_file("/sys/fs/cgroup/memory.max");
    if (limit == 0)
        limit = read_limit_file("/sys/fs/cgroup/memory/memory.limit_in_bytes");
    if (limit >= (std::uint64_t{1} << 60))
        limit = 0;
    return limit;
}

inline std::uint64_t physical_bytes() noexcept {
#if defined(__unix__) || defined(__APPLE__)
    const long pages = ::sysconf(_SC_PHYS_PAGES);
    const long page = ::sysconf(_SC_PAGESIZE);
    if (pages > 0 && page > 0)
        return static_cast<std::uint64_t>(pages) * static_cast<std::uint64_t>(page);
#endif
    return 0;
}

inline std::uint64_t limit_bytes() noexcept {
    if (const char* env = ::aura::config::raw(::aura::config::Key::AURA_HEAP_MAX); env != nullptr) {
        if (const auto v = parse_bytes(env); v != 0)
            return v;
    }
    if (const auto cg = cgroup_limit_bytes(); cg != 0)
        return cg;
    return physical_bytes();
}

inline std::uint64_t budget_bytes() noexcept {
    const std::uint64_t limit = limit_bytes();
    if (limit == 0)
        return 0;
    const std::uint64_t sixty = limit - (limit * 2 / 5);
    return std::max<std::uint64_t>(sixty, std::uint64_t{64} << 20);
}

// Current resident set of this process: counts object bytes, metadata and
// pages we have not returned, which is exactly the budget's unit.
inline std::uint64_t rss_bytes() noexcept {
#if defined(__unix__) || defined(__APPLE__)
    const aura::core::unique_file file = aura::core::open_file("/proc/self/statm", "re");
    if (file == nullptr)
        return 0;
    unsigned long long total_pages = 0;
    unsigned long long resident_pages = 0;
    const int got = std::fscanf(file.get(), "%llu %llu", &total_pages, &resident_pages);
    if (got != 2)
        return 0;
    const long page = ::sysconf(_SC_PAGESIZE);
    return static_cast<std::uint64_t>(resident_pages) *
           (page > 0 ? static_cast<std::uint64_t>(page) : 4096ULL);
#else
    return 0;
#endif
}

struct Snapshot {
    std::uint64_t limit = 0;
    std::uint64_t budget = 0;
    std::uint64_t rss = 0;             // whole-process resident set
    std::uint64_t native_reserved = 0; // #5927 native memory inside rss
    std::uint64_t aura_rss = 0;        // rss - native_reserved (the budget's unit)
    std::uint64_t utilization_pct = 0;
    bool pressure = false; // >= 90% of budget
    bool exceeded = false; // >= budget
};

// Issue #5927: the Aura-owned share of the resident set. Registered native
// memory is unrecoverable by the collector, so it must not drive pressure or
// the OutOfMemory latch (otherwise a large ONNX / extension allocation made
// every sample force a useless STW and eventually aborted a healthy heap).
inline std::uint64_t aura_rss_bytes(std::uint64_t rss, std::uint64_t native) noexcept {
    return rss > native ? rss - native : 0;
}

inline std::uint64_t aura_rss_now() noexcept {
    return aura_rss_bytes(rss_bytes(), native_reserved_bytes());
}

inline Snapshot snapshot() noexcept {
    Snapshot s;
    s.limit = limit_bytes();
    s.budget = budget_bytes();
    s.rss = rss_bytes();
    s.native_reserved = native_reserved_bytes();
    s.aura_rss = aura_rss_bytes(s.rss, s.native_reserved);
    if (s.budget != 0) {
        s.utilization_pct = s.aura_rss * 100 / s.budget;
        s.pressure = s.aura_rss * 10 >= s.budget * 9;
        s.exceeded = s.aura_rss >= s.budget;
    }
    return s;
}

} // namespace aura::heap_budget

#endif // AURA_CORE_HEAP_BUDGET_HH
