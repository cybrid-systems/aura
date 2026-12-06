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
    std::uint64_t rss = 0;
    std::uint64_t utilization_pct = 0;
    bool pressure = false; // >= 90% of budget
    bool exceeded = false; // >= budget
};

inline Snapshot snapshot() noexcept {
    Snapshot s;
    s.limit = limit_bytes();
    s.budget = budget_bytes();
    s.rss = rss_bytes();
    if (s.budget != 0) {
        s.utilization_pct = s.rss * 100 / s.budget;
        s.pressure = s.rss * 10 >= s.budget * 9;
        s.exceeded = s.rss >= s.budget;
    }
    return s;
}

} // namespace aura::heap_budget

#endif // AURA_CORE_HEAP_BUDGET_HH
