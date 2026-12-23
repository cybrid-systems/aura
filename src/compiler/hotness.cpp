#include "core/scale_constants.hh"
// hotness.cpp — Issue #6025: unified hotness counter table implementation.
//
// The table is process-wide (one per process) and bounded. Hot calls hit a
// per-thread direct-mapped cache holding a shared_ptr to the counter; the
// shared_ptr keeps an evicted counter alive for any native code still
// holding its key, while a table generation bump makes the next call re-intern
// a live row.

#include "compiler/hotness.hh"

#include "compiler/bounded_lru.h"
#include "core/runtime_config.hh"

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <cstdint>
#include <cstdlib>
#include <limits>
#include <memory>
#include <mutex>
#include <string_view>
#include <unordered_map>
#include <utility>

namespace aura::compiler::hotness {
namespace {

    constexpr std::size_t kTlsSlots = 256;

    struct TlsSlot {
        UnitKey key{};
        std::shared_ptr<HotnessCounter> counter;
        std::uint64_t gen = 0;
        std::uint32_t hits = 0;
        bool valid = false;
    };

    struct TlsCache {
        std::array<TlsSlot, kTlsSlots> slots{};
    };

    TlsCache& tls_cache() noexcept {
        static thread_local TlsCache cache;
        return cache;
    }

    std::uint64_t read_size_config(::aura::config::Key key, std::uint64_t fallback,
                                   bool allow_zero) noexcept {
        const char* raw = ::aura::config::raw(key);
        if (raw == nullptr || std::string_view(raw).empty())
            return fallback;
        errno = 0;
        char* end = nullptr;
        const long long parsed = std::strtoll(raw, &end, 10);
        if (end == nullptr || end == raw || errno != 0 || parsed < 0)
            return fallback;
        if (parsed == 0 && !allow_zero)
            return fallback;
        return static_cast<std::uint64_t>(parsed);
    }

    bool read_enabled_config() noexcept {
        const char* raw = ::aura::config::raw(::aura::config::Key::AURA_HOTNESS);
        if (raw == nullptr || std::string_view(raw).empty())
            return true;
        return std::string_view(raw).front() != '0';
    }

    void shift_cell(std::atomic<std::uint32_t>& cell, std::uint32_t shift) noexcept {
        const std::uint32_t cur = cell.load(std::memory_order_relaxed);
        const std::uint32_t shifted = shift >= ::aura::scale::kBits32 ? 0u : (cur >> shift);
        if (shifted == cur)
            return;
        // fetch_sub preserves concurrent increments: they land on top of the
        // shifted value instead of being overwritten.
        cell.fetch_sub(cur - shifted, std::memory_order_relaxed);
    }

} // namespace

HotnessTable::HotnessTable() {
    enabled_.store(read_enabled_config(), std::memory_order_relaxed);
    const std::uint64_t cap =
        read_size_config(::aura::config::Key::AURA_HOTNESS_CAP, kDefaultCap, false);
    cap_.store(static_cast<std::size_t>(std::max<std::uint64_t>(::aura::scale::kBits16, cap)),
               std::memory_order_relaxed);
    gc_per_tick_.store(
        read_size_config(::aura::config::Key::AURA_HOTNESS_GC_TICKS, kDefaultGcPerTick, true),
        std::memory_order_relaxed);
}

std::shared_ptr<HotnessCounter> HotnessTable::lookup_or_create_(const UnitKey& key) {
    const std::scoped_lock lock(mu_);
    const auto entry_iter = entries_.find(key);
    if (entry_iter != entries_.end()) {
        entry_iter->second.last_used = ++clock_;
        return entry_iter->second.counter;
    }
    const std::size_t cap = cap_.load(std::memory_order_relaxed);
    if (cap == 0)
        return nullptr;
    if (entries_.size() >= cap) {
        std::size_t evicted = 0;
        const std::size_t keep = cap > 1 ? cap - 1 : 0;
        util::evict_until(entries_, keep, &evicted);
        if (evicted != 0) {
            evictions_.fetch_add(evicted, std::memory_order_relaxed);
            gen_.fetch_add(1, std::memory_order_relaxed);
        }
    }
    auto counter = std::make_shared<HotnessCounter>();
    counter->epoch.store(tick_.load(std::memory_order_relaxed), std::memory_order_relaxed);
    const std::uint64_t stamp = ++clock_;
    entries_.emplace(key, Entry{std::move(counter), stamp});
    return entries_.find(key)->second.counter;
}

std::shared_ptr<HotnessCounter> HotnessTable::lookup_(const UnitKey& key) noexcept {
    if (!enabled_.load(std::memory_order_relaxed))
        return nullptr;
    const std::uint64_t gen = gen_.load(std::memory_order_relaxed);
    auto& cache = tls_cache();
    TlsSlot& slot = cache.slots.at(UnitKeyHash{}(key) & static_cast<std::size_t>(kTlsSlots - 1));
    if (slot.valid && slot.gen == gen && slot.key == key)
        return slot.counter;
    const std::scoped_lock lock(mu_);
    const auto entry_iter = entries_.find(key);
    if (entry_iter == entries_.end())
        return nullptr;
    entry_iter->second.last_used = ++clock_;
    auto counter = entry_iter->second.counter;
    slot.key = key;
    slot.counter = counter;
    slot.gen = gen;
    slot.hits = 0;
    slot.valid = true;
    return counter;
}

void HotnessTable::touch_(const UnitKey& key) noexcept {
    const std::scoped_lock lock(mu_);
    const auto entry_iter = entries_.find(key);
    if (entry_iter != entries_.end())
        entry_iter->second.last_used = ++clock_;
}

void HotnessTable::decay_(HotnessCounter& counter, std::uint64_t target_tick) noexcept {
    std::uint64_t epoch = counter.epoch.load(std::memory_order_relaxed);
    if (epoch >= target_tick)
        return;
    while (!counter.epoch.compare_exchange_weak(epoch, target_tick, std::memory_order_relaxed,
                                                std::memory_order_relaxed)) {
        if (epoch >= target_tick)
            return;
    }
    const std::uint64_t delta = target_tick - epoch;
    const std::uint32_t shift =
        delta >= ::aura::scale::kBits32 ? 32u : static_cast<std::uint32_t>(delta);
    shift_cell(counter.calls, shift);
    shift_cell(counter.backedges, shift);
    decays_.fetch_add(1, std::memory_order_relaxed);
}

std::uint32_t HotnessTable::record_counter_(const UnitKey& key, bool backedge,
                                            std::uint32_t delta) noexcept {
    if (!enabled_.load(std::memory_order_relaxed) || delta == 0)
        return 0;
    auto& cache = tls_cache();
    TlsSlot& slot = cache.slots.at(UnitKeyHash{}(key) & static_cast<std::size_t>(kTlsSlots - 1));
    const std::uint64_t gen = gen_.load(std::memory_order_relaxed);
    if (!slot.valid || slot.gen != gen || slot.key != key) {
        auto counter = lookup_or_create_(key);
        if (!counter)
            return 0;
        slot.key = key;
        slot.counter = std::move(counter);
        slot.gen = gen;
        slot.hits = 0;
        slot.valid = true;
    }
    // Lazy decay is applied on reads (calls_for / backedges_for), so the hot
    // path stays one TLS hit + one relaxed fetch_add.
    if ((++slot.hits & 1023u) == 0)
        touch_(key);
    auto& cell = backedge ? slot.counter->backedges : slot.counter->calls;
    const std::uint32_t old = cell.fetch_add(delta, std::memory_order_relaxed);
    const std::uint32_t next = old + delta;
    if (next < old) {
        cell.store(std::numeric_limits<std::uint32_t>::max(), std::memory_order_relaxed);
        return std::numeric_limits<std::uint32_t>::max();
    }
    return next;
}

std::uint32_t HotnessTable::record_call(const UnitKey& key, std::uint32_t delta) noexcept {
    return record_counter_(key, /*backedge=*/false, delta);
}

std::uint32_t HotnessTable::record_backedge(const UnitKey& key, std::uint32_t delta) noexcept {
    return record_counter_(key, /*backedge=*/true, delta);
}

std::uint32_t HotnessTable::calls_for(const UnitKey& key) noexcept {
    const auto counter = lookup_(key);
    if (!counter)
        return 0;
    decay_(*counter, tick_.load(std::memory_order_relaxed));
    return counter->calls.load(std::memory_order_relaxed);
}

std::uint32_t HotnessTable::backedges_for(const UnitKey& key) noexcept {
    const auto counter = lookup_(key);
    if (!counter)
        return 0;
    decay_(*counter, tick_.load(std::memory_order_relaxed));
    return counter->backedges.load(std::memory_order_relaxed);
}

void HotnessTable::advance_tick(std::uint32_t ticks) noexcept {
    if (ticks == 0)
        return;
    tick_.fetch_add(ticks, std::memory_order_relaxed);
}

void HotnessTable::note_gc_cycle() noexcept {
    if (!enabled_.load(std::memory_order_relaxed))
        return;
    const std::uint64_t per_tick = gc_per_tick_.load(std::memory_order_relaxed);
    if (per_tick == 0)
        return;
    const std::uint64_t cycle_count = gc_cycles_.fetch_add(1, std::memory_order_relaxed) + 1;
    if (cycle_count % per_tick == 0)
        advance_tick(1);
}

Stats HotnessTable::snapshot() noexcept {
    Stats out;
    out.table_cap = cap_.load(std::memory_order_relaxed);
    out.decays = decays_.load(std::memory_order_relaxed);
    out.evictions = evictions_.load(std::memory_order_relaxed);
    out.tick = tick_.load(std::memory_order_relaxed);
    out.enabled = enabled_.load(std::memory_order_relaxed);
    const std::scoped_lock lock(mu_);
    out.table_size = entries_.size();
    for (const auto& [key, entry] : entries_) {
        (void)key;
        if (!entry.counter)
            continue;
        out.total_calls += entry.counter->calls.load(std::memory_order_relaxed);
        out.total_backedges += entry.counter->backedges.load(std::memory_order_relaxed);
    }
    return out;
}

void HotnessTable::reset_for_test() noexcept {
    const std::scoped_lock lock(mu_);
    entries_.clear();
    clock_ = 0;
    gen_.fetch_add(1, std::memory_order_relaxed);
    tick_.store(0, std::memory_order_relaxed);
    gc_cycles_.store(0, std::memory_order_relaxed);
    decays_.store(0, std::memory_order_relaxed);
    evictions_.store(0, std::memory_order_relaxed);
}

void HotnessTable::set_cap_for_test(std::size_t cap) noexcept {
    cap_.store(std::max<std::size_t>(1, cap), std::memory_order_relaxed);
}

HotnessTable& table() noexcept {
    static HotnessTable instance;
    return instance;
}

} // namespace aura::compiler::hotness

extern "C" void aura_hotness_record_call(std::uint64_t source_id, std::uint32_t define_sym,
                                         std::uint32_t source_node,
                                         std::uint32_t body_id) noexcept {
    auto& table = aura::compiler::hotness::table();
    if (!table.enabled())
        return;
    (void)table.record_call(
        aura::compiler::hotness::UnitKey{source_id, define_sym, source_node, body_id});
}

extern "C" void aura_hotness_record_backedge_delta(std::uint64_t source_id,
                                                   std::uint32_t define_sym,
                                                   std::uint32_t source_node, std::uint32_t body_id,
                                                   std::uint32_t delta) noexcept {
    if (delta == 0)
        return;
    auto& table = aura::compiler::hotness::table();
    if (!table.enabled())
        return;
    (void)table.record_backedge(
        aura::compiler::hotness::UnitKey{source_id, define_sym, source_node, body_id}, delta);
}

extern "C" void aura_hotness_record_backedge(std::uint64_t source_id, std::uint32_t define_sym,
                                             std::uint32_t source_node,
                                             std::uint32_t body_id) noexcept {
    aura_hotness_record_backedge_delta(source_id, define_sym, source_node, body_id, 1);
}
