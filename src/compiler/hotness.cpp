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
#include "core/cpp26_contract_stats.h"
#include "core/runtime_config.hh"

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <limits>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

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

    std::uint64_t steady_now_ms() noexcept {
        using clock = std::chrono::steady_clock;
        return static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::milliseconds>(clock::now().time_since_epoch())
                .count());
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
    lifecycle_enabled_.store(::aura::config::flag(::aura::config::Key::AURA_LIFECYCLE),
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
    const std::uint32_t next = record_counter_(key, /*backedge=*/false, delta);
    // #6202: default-off lifecycle observation — one predictable flag test on
    // the hot path, no side table allocation while off.
    if (lifecycle_enabled_.load(std::memory_order_relaxed) && key.define_sym != kInvalidId &&
        delta != 0)
        record_lifecycle_hit_(key, delta);
    return next;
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
    {
        const std::scoped_lock lock(mu_);
        entries_.clear();
        clock_ = 0;
        gen_.fetch_add(1, std::memory_order_relaxed);
        tick_.store(0, std::memory_order_relaxed);
        gc_cycles_.store(0, std::memory_order_relaxed);
        decays_.store(0, std::memory_order_relaxed);
        evictions_.store(0, std::memory_order_relaxed);
    }
    {
        const std::scoped_lock lock(lifecycle_mu_);
        lifecycle_entries_.clear();
        lifecycle_clock_.store(0, std::memory_order_relaxed);
        lifecycle_gen_.fetch_add(1, std::memory_order_relaxed);
        lifecycle_evictions_.store(0, std::memory_order_relaxed);
    }
}

std::shared_ptr<HotnessTable::LifecycleCounter>
HotnessTable::lifecycle_get_or_create_locked_(BindingKey key, std::uint64_t stamp) {
    const auto found = lifecycle_entries_.find(key);
    if (found != lifecycle_entries_.end()) {
        found->second.last_used = stamp;
        return found->second.counter;
    }
    const std::size_t cap = std::max<std::size_t>(1, cap_.load(std::memory_order_relaxed));
    if (lifecycle_entries_.size() >= cap) {
        std::size_t evicted = 0;
        const std::size_t keep = cap > 1 ? cap - 1 : 0;
        util::evict_until(lifecycle_entries_, keep, &evicted);
        if (evicted != 0) {
            lifecycle_evictions_.fetch_add(evicted, std::memory_order_relaxed);
            lifecycle_gen_.fetch_add(1, std::memory_order_relaxed);
        }
    }
    auto counter = std::make_shared<LifecycleCounter>();
    lifecycle_entries_.emplace(key, LifecycleEntry{std::move(counter), std::string{}, stamp});
    return lifecycle_entries_.find(key)->second.counter;
}

void HotnessTable::lifecycle_touch_(const BindingKey& key) noexcept {
    const std::scoped_lock lock(lifecycle_mu_);
    const auto found = lifecycle_entries_.find(key);
    if (found != lifecycle_entries_.end())
        found->second.last_used = lifecycle_clock_.fetch_add(1, std::memory_order_relaxed) + 1;
}

void HotnessTable::lifecycle_note_binding(std::uint64_t source_id, std::uint32_t define_sym,
                                          std::string_view name, std::uint64_t epoch) {
    if (!lifecycle_enabled_.load(std::memory_order_relaxed) || define_sym == kInvalidId ||
        name.empty())
        return;
    const BindingKey key{std::pair{source_id, define_sym}};
    const std::scoped_lock lock(lifecycle_mu_);
    const std::uint64_t stamp = lifecycle_clock_.fetch_add(1, std::memory_order_relaxed) + 1;
    const auto counter = lifecycle_get_or_create_locked_(key, stamp);
    auto& entry = lifecycle_entries_.find(key)->second;
    entry.name.assign(name.begin(), name.end());
    if (epoch != 0 && counter->bound_epoch.load(std::memory_order_relaxed) == 0) {
        counter->bound_epoch.store(epoch, std::memory_order_relaxed);
        counter->bound_ms.store(steady_now_ms(), std::memory_order_relaxed);
    }
}

void HotnessTable::lifecycle_note_rebind(std::uint64_t source_id, std::uint32_t define_sym,
                                         std::string_view name, std::uint64_t epoch) {
    if (!lifecycle_enabled_.load(std::memory_order_relaxed) || define_sym == kInvalidId)
        return;
    const BindingKey key{std::pair{source_id, define_sym}};
    const std::scoped_lock lock(lifecycle_mu_);
    const std::uint64_t stamp = lifecycle_clock_.fetch_add(1, std::memory_order_relaxed) + 1;
    const auto counter = lifecycle_get_or_create_locked_(key, stamp);
    auto& entry = lifecycle_entries_.find(key)->second;
    if (!name.empty())
        entry.name.assign(name.begin(), name.end());
    const std::uint64_t now_ms = steady_now_ms();
    // A lazy COW / re-eval can mint a fresh source_id for the same define
    // name; reset every row sharing the name so hits-since-bind reflects the
    // new binding regardless of which flat owns the call site.
    for (auto& [other_key, other] : lifecycle_entries_) {
        (void)other_key;
        if (!other.counter)
            continue;
        if (name.empty()) {
            if (!(other_key == key))
                continue;
        } else if (other.name != name) {
            continue;
        }
        other.counter->packed_counts.fetch_and(0xffffffff00000000ull, std::memory_order_relaxed);
        const std::uint64_t prev_epoch = other.counter->bound_epoch.load(std::memory_order_relaxed);
        other.counter->bound_epoch.store(std::max(prev_epoch, epoch), std::memory_order_relaxed);
        other.counter->bound_ms.store(now_ms, std::memory_order_relaxed);
    }
    if (name.empty()) {
        counter->packed_counts.fetch_and(0xffffffff00000000ull, std::memory_order_relaxed);
        counter->bound_epoch.store(epoch, std::memory_order_relaxed);
        counter->bound_ms.store(now_ms, std::memory_order_relaxed);
    }
}

std::vector<BindingObservation> HotnessTable::lifecycle_snapshot(std::string_view filter) {
    // The table is process-wide over every parsed source (prelude, std
    // modules, user file); the public hash is keyed by define name, so rows
    // sharing a name are folded into one deterministic record.
    std::unordered_map<std::string, BindingObservation> folded;
    {
        const std::scoped_lock lock(lifecycle_mu_);
        folded.reserve(lifecycle_entries_.size());
        for (const auto& [key, entry] : lifecycle_entries_) {
            if (!entry.counter)
                continue;
            const std::string name =
                entry.name.empty() ? ("define-" + std::to_string(key.define_sym())) : entry.name;
            if (!filter.empty() && name != filter)
                continue;
            BindingObservation row;
            row.name = name;
            row.source_id = key.source_id();
            row.define_sym = key.define_sym();
            const std::uint64_t packed =
                entry.counter->packed_counts.load(std::memory_order_relaxed);
            row.activations = packed >> 32u;
            row.hits_since_bind = packed & 0xffffffffull;
            row.last_hit_tick = entry.counter->last_hit_tick.load(std::memory_order_relaxed);
            row.last_hit_ms = entry.counter->last_hit_ms.load(std::memory_order_relaxed);
            row.bound_epoch = entry.counter->bound_epoch.load(std::memory_order_relaxed);
            row.bound_ms = entry.counter->bound_ms.load(std::memory_order_relaxed);
            const auto found_row = folded.find(name);
            if (found_row == folded.end()) {
                folded.emplace(name, std::move(row));
                continue;
            }
            auto& dst = found_row->second;
            dst.activations += row.activations;
            dst.hits_since_bind += row.hits_since_bind;
            dst.last_hit_tick = std::max(dst.last_hit_tick, row.last_hit_tick);
            dst.last_hit_ms = std::max(dst.last_hit_ms, row.last_hit_ms);
            if (row.bound_ms >= dst.bound_ms) {
                dst.bound_ms = row.bound_ms;
                dst.bound_epoch = std::max(dst.bound_epoch, row.bound_epoch);
                dst.source_id = row.source_id;
                dst.define_sym = row.define_sym;
            }
        }
    }
    std::vector<BindingObservation> out;
    out.reserve(folded.size());
    for (auto& [name, row] : folded) {
        (void)name;
        out.push_back(std::move(row));
    }
    std::sort(out.begin(), out.end(),
              [](const BindingObservation& lhs, const BindingObservation& rhs) {
                  return lhs.name < rhs.name;
              });
    return out;
}

void HotnessTable::record_lifecycle_hit_(const UnitKey& key, std::uint32_t delta) noexcept {
    AURA_HOT_CHECK(key.define_sym != kInvalidId);
    struct LifecycleTlsSlot {
        std::uint64_t source_id = 0;
        std::uint32_t define_sym = kInvalidId;
        std::shared_ptr<LifecycleCounter> counter;
        std::uint64_t gen = 0;
        std::uint32_t hits = 0;
        std::uint64_t last_tick = 0;
        bool has_tick = false;
        bool valid = false;
    };
    struct LifecycleTlsCache {
        std::array<LifecycleTlsSlot, kTlsSlots> slots{};
    };
    static thread_local LifecycleTlsCache cache;
    const std::uint64_t gen = lifecycle_gen_.load(std::memory_order_relaxed);
    const std::size_t hash_slot =
        BindingKeyHash{}(BindingKey{std::pair{key.source_id, key.define_sym}}) &
        static_cast<std::size_t>(kTlsSlots - 1);
    LifecycleTlsSlot& slot = cache.slots.at(hash_slot);
    if (!slot.valid || slot.gen != gen || slot.source_id != key.source_id ||
        slot.define_sym != key.define_sym) {
        std::shared_ptr<LifecycleCounter> counter;
        {
            const std::scoped_lock lock(lifecycle_mu_);
            const std::uint64_t stamp =
                lifecycle_clock_.fetch_add(1, std::memory_order_relaxed) + 1;
            counter = lifecycle_get_or_create_locked_(
                BindingKey{std::pair{key.source_id, key.define_sym}}, stamp);
        }
        if (!counter)
            return;
        slot.source_id = key.source_id;
        slot.define_sym = key.define_sym;
        slot.counter = std::move(counter);
        slot.gen = gen;
        slot.hits = 0;
        slot.last_tick = 0;
        slot.has_tick = false;
        slot.valid = true;
    }
    if ((++slot.hits & 1023u) == 0)
        lifecycle_touch_(BindingKey{std::pair{key.source_id, key.define_sym}});
    auto& counter = *slot.counter;
    const std::uint64_t increment =
        (static_cast<std::uint64_t>(delta) << 32u) | static_cast<std::uint64_t>(delta);
    counter.packed_counts.fetch_add(increment, std::memory_order_relaxed);
    const std::uint64_t current_tick = tick_.load(std::memory_order_relaxed);
    if (!slot.has_tick || slot.last_tick != current_tick) {
        counter.last_hit_tick.store(current_tick, std::memory_order_relaxed);
        slot.last_tick = current_tick;
        slot.has_tick = true;
    }
    counter.last_hit_ms.store(steady_now_ms(), std::memory_order_relaxed);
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
