// bounded_lru.h — Issue #995: shared max-size + eviction helper for maps
// used by SpecJIT / ShapeProfiler / JIT / ADT / IR cache long-running paths.
//
// Not a full order-statistics LRU (O(n) scan for victim). Good enough for
// default caps of a few thousand entries without a second index.
//
#ifndef AURA_COMPILER_BOUNDED_LRU_H
#define AURA_COMPILER_BOUNDED_LRU_H

#if !defined(AURA_HAVE_STD_MODULE)
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <unordered_map>
#include <utility>
#include <vector>
#endif

namespace aura::compiler::util {

// Stamp bumped on every access; lower last_used is a better eviction victim.
struct LruStamp {
    std::uint64_t last_used = 0;
};

// Evict oldest entries from an unordered_map until size <= max_entries.
// Requires mapped_type to have a `last_used` (std::uint64_t) field.
// Issue #6125: single-item eviction scans once in O(n); batch eviction (k > 1)
// partitions in O(n) via std::nth_element instead of O(k * n) repeated scans.
template <typename K, typename V, typename Hash = std::hash<K>, typename Eq = std::equal_to<K>>
inline std::size_t evict_until(std::unordered_map<K, V, Hash, Eq>& map, std::size_t max_entries,
                               std::size_t* evicted_out = nullptr) {
    if (map.size() <= max_entries)
        return 0;
    const std::size_t to_evict = map.size() - max_entries;
    if (max_entries == 0) {
        map.clear();
        if (evicted_out)
            *evicted_out += to_evict;
        return to_evict;
    }
    if (to_evict == 1) {
        auto victim = map.begin();
        std::uint64_t oldest = victim->second.last_used;
        auto cur = victim;
        for (++cur; cur != map.end(); ++cur) {
            if (cur->second.last_used < oldest) {
                oldest = cur->second.last_used;
                victim = cur;
            }
        }
        map.erase(victim);
        if (evicted_out)
            *evicted_out += 1;
        return 1;
    }
    using MapIt = typename std::unordered_map<K, V, Hash, Eq>::iterator;
    std::vector<std::pair<std::uint64_t, MapIt>> entries;
    entries.reserve(map.size());
    for (auto cur = map.begin(); cur != map.end(); ++cur)
        entries.emplace_back(cur->second.last_used, cur);
    const auto nth = entries.begin() + static_cast<std::ptrdiff_t>(to_evict);
    std::nth_element(entries.begin(), nth, entries.end(),
                     [](const auto& lhs, const auto& rhs) { return lhs.first < rhs.first; });
    for (auto cur = entries.begin(); cur != nth; ++cur)
        map.erase(cur->second);
    if (evicted_out)
        *evicted_out += to_evict;
    return to_evict;
}

} // namespace aura::compiler::util

#endif // AURA_COMPILER_BOUNDED_LRU_H
