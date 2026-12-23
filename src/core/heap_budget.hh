#include "core/scale_constants.hh"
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
#include <array>
#include <string>
#include <string_view>

#if defined(__unix__) || defined(__APPLE__)
#include <fcntl.h>
#include <unistd.h>
#endif

namespace aura::heap_budget {

// Issue #6139: four production pressure tiers. Thresholds are compared with
// division-first arithmetic so a large budget cannot overflow the judgement.
enum class MemoryPressure : std::uint8_t {
    Normal = 0,
    Elevated = 1,
    Critical = 2,
    Exhausted = 3,
};

inline constexpr std::uint64_t kElevatedPct = 70;
inline constexpr std::uint64_t kCriticalPct = 90;

[[nodiscard]] inline constexpr bool pct_at_least(std::uint64_t value, std::uint64_t budget,
                                                 std::uint64_t pct) noexcept {
    const std::uint64_t whole = (budget / 100u) * pct;
    const std::uint64_t frac = ((budget % 100u) * pct) / 100u;
    return value >= whole + frac;
}

[[nodiscard]] inline constexpr MemoryPressure
classify_pressure(std::uint64_t aura_rss, std::uint64_t budget,
                  bool allocation_failed = false) noexcept {
    if (allocation_failed)
        return MemoryPressure::Exhausted; // alloc failure latches Exhausted until reclaimed.
    if (budget == 0)
        return MemoryPressure::Normal;
    if (aura_rss >= budget)
        return MemoryPressure::Exhausted;
    if (pct_at_least(aura_rss, budget, kCriticalPct))
        return MemoryPressure::Critical;
    if (pct_at_least(aura_rss, budget, kElevatedPct))
        return MemoryPressure::Elevated;
    return MemoryPressure::Normal;
}

struct PressureActions {
    bool early_gc = false;
    bool reject_new_requests = false;
    bool isolate_tenant = false;
};

[[nodiscard]] inline constexpr PressureActions pressure_actions(MemoryPressure level) noexcept {
    contract_assert(static_cast<std::uint8_t>(level) <=
                    static_cast<std::uint8_t>(MemoryPressure::Exhausted));
    switch (level) {
        case MemoryPressure::Normal:
            return {};
        case MemoryPressure::Elevated:
            return {.early_gc = true};
        case MemoryPressure::Critical:
            return {.early_gc = true, .reject_new_requests = true};
        case MemoryPressure::Exhausted:
            return {.early_gc = true, .reject_new_requests = true, .isolate_tenant = true};
    }
    return {};
}

[[nodiscard]] inline constexpr const char* pressure_name(MemoryPressure level) noexcept {
    switch (level) {
        case MemoryPressure::Normal:
            return "Normal";
        case MemoryPressure::Elevated:
            return "Elevated";
        case MemoryPressure::Critical:
            return "Critical";
        case MemoryPressure::Exhausted:
            return "Exhausted";
    }
    return "Unknown";
}

// "512M" / "2G" / "1048576"; anything unparsable is 0 (unset).
inline std::uint64_t parse_bytes(std::string_view text) noexcept {
    std::uint64_t value = 0;
    std::size_t i = 0;
    while (i < text.size() && text[i] >= '0' && text[i] <= '9') {
        // Issue #5931: a 20+ digit value or a big K/M/G/T suffix used to
        // wrap around (AURA_HEAP_MAX=99999999999G became a tiny budget).
        // Overflow is invalid, so the caller falls back instead of acting on
        // an arbitrary number.
        const auto digit = static_cast<std::uint64_t>(text[i] - '0');
        if (value > (UINT64_MAX - digit) / 10)
            return 0;
        value = value * 10 + digit;
        ++i;
    }
    if (i == 0)
        return 0;
    unsigned shift = 0;
    if (i < text.size()) {
        switch (text[i]) {
            case 'K':
            case 'k':
                shift = 10;
                break;
            case 'M':
            case 'm':
                shift = ::aura::scale::kTwenty;
                break;
            case 'G':
            case 'g':
                shift = ::aura::scale::kThirty;
                break;
            case 'T':
            case 't':
                shift = ::aura::scale::kForty;
                break;
            default:
                break;
        }
    }
    if (shift != 0 && value > (UINT64_MAX >> shift))
        return 0;
    return value << shift;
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

inline std::string read_text_file(const char* path) {
    const aura::core::unique_file file = aura::core::open_file(path, "re");
    if (file == nullptr)
        return {};
    std::string out;
    char buf[256] = {};
    while (const std::size_t n = std::fread(buf, 1, sizeof(buf), file.get()))
        out.append(buf, n);
    return out;
}

// Issue #5931: /proc/self/cgroup line "0::/some/path" names the cgroup v2
// path. Reading only the root memory.max missed every delegation / nested
// container limit (the root file is usually "max").
inline std::string parse_cgroup_v2_path(std::string_view text) {
    std::size_t pos = 0;
    while (pos < text.size()) {
        const std::size_t end = text.find('\n', pos);
        const std::string_view line =
            text.substr(pos, end == std::string_view::npos ? text.size() - pos : end - pos);
        if (line.starts_with("0::"))
            return std::string(line.substr(3));
        if (end == std::string_view::npos)
            break;
        pos = end + 1;
    }
    return {};
}

// Walk the cgroup path upward and take the smallest valid memory.max: a
// nested limit is the binding one, while a parent may cap it further.
inline std::uint64_t cgroup_v2_limit(std::string_view base, std::string_view cgroup_path) noexcept {
    std::string path(cgroup_path);
    if (path.empty() || path.front() != '/')
        path.insert(path.begin(), '/');
    while (path.size() > 1 && path.back() == '/')
        path.pop_back();
    std::uint64_t best = 0;
    for (;;) {
        std::string file(base);
        file += path;
        if (path != "/")
            file.push_back('/');
        else
            path.clear();
        file += "memory.max";
        const auto value = read_limit_file(file.c_str());
        if (value != 0 && value < (std::uint64_t{1} << 60) && (best == 0 || value < best))
            best = value;
        if (path.empty() || path == "/")
            break;
        const auto slash = path.rfind('/');
        path =
            (slash == std::string::npos || slash == 0) ? std::string("/") : path.substr(0, slash);
    }
    return best;
}

// cgroup v2 (current path, then root) then v1; a sentinel "unlimited" value
// is treated as unset.
inline std::uint64_t cgroup_limit_bytes() noexcept {
    // The container limit is fixed for the life of the process. Sampling the
    // budget runs from every walker/IR/scheduler tick; re-reading
    // /proc/self/cgroup and memory.max there opened several files per sample.
    static std::atomic<std::uint64_t> cached{UINT64_MAX};
    const std::uint64_t seen = cached.load(std::memory_order_acquire);
    if (seen != UINT64_MAX)
        return seen;
    std::uint64_t limit = 0;
    const auto path = parse_cgroup_v2_path(read_text_file("/proc/self/cgroup"));
    if (!path.empty())
        limit = cgroup_v2_limit("/sys/fs/cgroup", path);
    if (limit == 0)
        limit = read_limit_file("/sys/fs/cgroup/memory.max");
    if (limit == 0)
        limit = read_limit_file("/sys/fs/cgroup/memory/memory.limit_in_bytes");
    if (limit >= (std::uint64_t{1} << 60))
        limit = 0;
    cached.store(limit, std::memory_order_release);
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
    return std::max<std::uint64_t>(sixty,
                                   std::uint64_t{::aura::scale::kBits64} << ::aura::scale::kTwenty);
}

// Current resident set of this process: counts object bytes, metadata and
// pages we have not returned, which is exactly the budget's unit.
inline std::uint64_t rss_bytes() noexcept {
#if defined(__unix__) || defined(__APPLE__)
    // Keep the proc file open and pread from offset 0; sampling opens this
    // from every evaluator tick, and open/fopen was visible in profiles.
    static const int statm_fd = ::open("/proc/self/statm", O_RDONLY | O_CLOEXEC);
    if (statm_fd < 0)
        return 0;
    char buf[128] = {};
    const ssize_t n = ::pread(statm_fd, buf, sizeof(buf) - 1, 0);
    if (n <= 0)
        return 0;
    unsigned long long total_pages = 0;
    unsigned long long resident_pages = 0;
    const int got = std::sscanf(buf, "%llu %llu", &total_pages, &resident_pages);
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
    bool allocation_failed = false;
    MemoryPressure level = MemoryPressure::Normal;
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

// Process-wide published tier (updated by heap-budget samples) and the
// allocation-failure latch. Reads on the request hot path are one atomic load.
inline std::atomic<std::uint8_t>& published_pressure_level() noexcept {
    static std::atomic<std::uint8_t> level{static_cast<std::uint8_t>(MemoryPressure::Normal)};
    return level;
}

inline std::atomic<std::uint64_t>& allocation_failure_latch() noexcept {
    static std::atomic<std::uint64_t> latched{0};
    return latched;
}

inline void note_allocation_failure() noexcept {
    allocation_failure_latch().store(1, std::memory_order_release);
    published_pressure_level().store(static_cast<std::uint8_t>(MemoryPressure::Exhausted),
                                     std::memory_order_release);
}

inline void clear_allocation_failure_latch() noexcept {
    allocation_failure_latch().store(0, std::memory_order_release);
}

[[nodiscard]] inline MemoryPressure current_pressure_level() noexcept {
    return static_cast<MemoryPressure>(published_pressure_level().load(std::memory_order_acquire));
}

// Per-tenant isolation set uses fixed lock-free slots (64 is the documented
// concurrent-fault cap); a full set is an explicit failure, never an overwrite.
inline constexpr std::size_t kMaxIsolatedTenants = 64;
inline std::array<std::atomic<std::uint64_t>, kMaxIsolatedTenants>& isolated_tenants() noexcept {
    static std::array<std::atomic<std::uint64_t>, kMaxIsolatedTenants> slots{};
    return slots;
}

[[nodiscard]] inline bool isolate_tenant_for_pressure(std::uint64_t tenant_id) noexcept {
    if (tenant_id == 0)
        return false;
    auto& slots = isolated_tenants();
    for (auto& slot : slots) {
        const auto cur = slot.load(std::memory_order_acquire);
        if (cur == tenant_id)
            return true;
    }
    for (auto& slot : slots) {
        std::uint64_t expected = 0;
        if (slot.compare_exchange_strong(expected, tenant_id, std::memory_order_acq_rel,
                                         std::memory_order_acquire))
            return true;
    }
    return false;
}

[[nodiscard]] inline bool is_tenant_isolated(std::uint64_t tenant_id) noexcept {
    if (tenant_id == 0)
        return false;
    for (const auto& slot : isolated_tenants())
        if (slot.load(std::memory_order_acquire) == tenant_id)
            return true;
    return false;
}

inline void clear_pressure_isolation_for_test() noexcept {
    for (auto& slot : isolated_tenants())
        slot.store(0, std::memory_order_release);
    published_pressure_level().store(static_cast<std::uint8_t>(MemoryPressure::Normal),
                                     std::memory_order_release);
    clear_allocation_failure_latch();
}

[[nodiscard]] inline bool request_should_reject(std::uint64_t tenant_id = 0) noexcept {
    const auto act = pressure_actions(current_pressure_level());
    return act.reject_new_requests || (tenant_id != 0 && is_tenant_isolated(tenant_id));
}

[[nodiscard]] inline int admission_http_status(std::uint64_t tenant_id = 0) noexcept {
    return request_should_reject(tenant_id) ? 503 : ::aura::scale::kTwoHundred;
}

inline Snapshot snapshot() noexcept {
    Snapshot s;
    s.limit = limit_bytes();
    s.budget = budget_bytes();
    s.rss = rss_bytes();
    s.native_reserved = native_reserved_bytes();
    s.aura_rss = aura_rss_bytes(s.rss, s.native_reserved);
    s.allocation_failed = allocation_failure_latch().load(std::memory_order_acquire) != 0;
    if (s.budget != 0) {
        // Avoid aura_rss * 100 overflow on very large budgets.
        s.utilization_pct = s.aura_rss / (s.budget / 100u == 0 ? 1u : s.budget / 100u);
        s.pressure = pct_at_least(s.aura_rss, s.budget, kCriticalPct);
        s.exceeded = s.aura_rss >= s.budget;
    }
    s.level = classify_pressure(s.aura_rss, s.budget, s.allocation_failed);
    contract_assert(static_cast<std::uint8_t>(s.level) <=
                    static_cast<std::uint8_t>(MemoryPressure::Exhausted));
    published_pressure_level().store(static_cast<std::uint8_t>(s.level), std::memory_order_release);
    return s;
}

} // namespace aura::heap_budget

#endif // AURA_CORE_HEAP_BUDGET_HH
