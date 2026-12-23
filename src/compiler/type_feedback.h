#include "core/scale_constants.hh"
// type_feedback.h — Issue #4568 per-site type feedback.
//
// Side table, not a field on IRFunction (that struct is copied, and
// std::atomic is not). Rows are published after the site array is
// sized and never grow. Writes are relaxed monotone CAS on single
// bytes or target words. No ShapeProfiler shard lock.
//
// Intentionally relaxed hint bytes. Concurrent fibers may race these
// atomics; that is the feedback protocol. Do not no_sanitize them.
// A TSan run of the same join/record functions must stay clean.
//
// Recording stops once a site lattice is Other or a call cache is
// megamorphic, and once the function's back-edge or entry budget is
// spent (cooled). Defaults let the #4566 warmup (fib 8, sumi 20) cool
// before the timed call. Override with AURA_FEEDBACK_BACK_EDGES and
// AURA_FEEDBACK_ENTRIES.

#ifndef AURA_COMPILER_TYPE_FEEDBACK_H
#define AURA_COMPILER_TYPE_FEEDBACK_H

#include "core/runtime_config.hh"
#include "core/address_bits.hh"  // Issue #4936: anonymous site key is address bits
#include "compiler/hotness.hh"   // Issue #6026: call-target UnitKey
#include "compiler/value_tags.h" // Issue #6026: value profile rendering

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <format>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace aura::compiler::feedback {

inline constexpr std::uint8_t kNone = 0;
inline constexpr std::uint8_t kFixnum = 1;
inline constexpr std::uint8_t kFloat = 2;
// Issue #6026: lattice bits widen monotonically fixnum -> {fixnum,float} ->
// Other; Other is terminal and stops recording.
inline constexpr std::uint8_t kOther = 0x80;
inline constexpr std::uint8_t kLatTrackedMask = kFixnum | kFloat;

inline constexpr std::uint8_t kValNone = 0;
inline constexpr std::uint8_t kValStateNone = 0;
inline constexpr std::uint8_t kValStateSingle = 1;
inline constexpr std::uint8_t kValStateMulti = 2;
inline constexpr std::uint8_t kValKindNone = 0;
inline constexpr std::uint8_t kValKindFixnum = 1;
inline constexpr std::uint8_t kValKindBool = 2;
inline constexpr std::uint8_t kValKindSymbol = 3;
inline constexpr std::uint8_t kValKindShortString = 4;
inline constexpr std::size_t kMaxValueStringLen = 16;
struct ValueSample {
    std::uint8_t kind = kValKindNone;
    std::uint64_t word = 0;
    std::uint16_t len = 0;
};

inline constexpr std::uint8_t kKindNone = 0;
inline constexpr std::uint8_t kKindArg = 1;
inline constexpr std::uint8_t kKindArith = 2;
inline constexpr std::uint8_t kKindCmp = 3;
inline constexpr std::uint8_t kKindBranch = 4;
inline constexpr std::uint8_t kKindCall = 5;
inline constexpr std::uint8_t kKindCar = 6;
inline constexpr std::uint8_t kKindCdr = 7;
inline constexpr std::uint8_t kKindHash = 8;

inline constexpr std::uint8_t kRecvPair = 1;
inline constexpr std::uint8_t kRecvVector = 2;
inline constexpr std::uint8_t kRecvHash = 3;
inline constexpr std::uint8_t kRecvOther = 4;

// JIT shape_map bytes (aura_jit.h: kJitShape*). Not ShapeID
// (shape::SHAPE_INT is 2).
inline constexpr std::uint8_t kJitInt = 1;
inline constexpr std::uint8_t kJitFloat = 2;

inline constexpr std::uint32_t kMaxUserArgs = 8;
inline constexpr std::uint32_t kMaxSites = 4096;
inline constexpr std::uint32_t kMaxBlocks = 64;
inline constexpr std::uint32_t kEmptyTarget = 0xffffffffu;
inline constexpr std::uint32_t kDefaultBackEdges = 8;
inline constexpr std::uint32_t kDefaultEntries = 64;

struct Site {
    // Relaxed feedback bytes (#4568). Monotone CAS. Not a sanitizer hide.
    std::atomic<std::uint8_t> lattice{kNone};
    std::atomic<std::uint8_t> overflow{0};
    std::atomic<std::uint8_t> taken{0};
    std::atomic<std::uint8_t> not_taken{0};
    std::array<std::atomic<std::uint32_t>, 4> target{};
    // Issue #6026: call-target UnitKey + DefineVersion snapshot per slot.
    std::array<std::atomic<std::uint64_t>, 4> target_source_id{};
    std::array<std::atomic<std::uint32_t>, 4> target_define_sym{};
    std::array<std::atomic<std::uint32_t>, 4> target_source_node{};
    std::array<std::atomic<std::uint32_t>, 4> target_body_id{};
    std::array<std::atomic<std::uint64_t>, 4> target_define_version{};
    std::array<std::atomic<std::uintptr_t>, 4> target_version_cell{};
    std::atomic<std::uint8_t> ntargets{0};
    std::atomic<std::uint8_t> mega{0};
    std::atomic<std::uint8_t> kind{kKindNone};
};

struct Row {
    std::string name;
    std::uint32_t free_count = 0;
    std::uint32_t arg_count = 0;
    std::uint32_t site_count = 0;
    std::uint64_t fingerprint = 0;
    std::unique_ptr<Site[]> sites;
    std::array<std::atomic<std::uint8_t>, kMaxUserArgs> arg_lat{};
    // Issue #6026: per-argument value profile: none -> single -> multi.
    std::array<std::atomic<std::uint8_t>, kMaxUserArgs> arg_val_state{};
    std::array<std::atomic<std::uint8_t>, kMaxUserArgs> arg_val_kind{};
    std::array<std::atomic<std::uint64_t>, kMaxUserArgs> arg_val_word{};
    std::array<std::atomic<std::uint16_t>, kMaxUserArgs> arg_val_len{};
    std::atomic<std::uint32_t> entries{0};
    std::atomic<std::uint32_t> back_edges{0};
    std::atomic<std::uint8_t> cooled{0};
    // Issue #6096: monotone 0->1 flag set once all user args (0..arg_count-1)
    // have reached terminal (kOther, kValStateMulti) so cooled hot calls can
    // skip per-call argument/value profiling completely.
    std::atomic<std::uint8_t> args_saturated{0};
};

struct BlockSite {
    std::uint32_t block = 0;
    std::uint32_t instruction = 0;
};

struct Recorder {
    std::shared_ptr<Row> hold;
    Row* row = nullptr;
    // Issue #6026: argument/value profile row survives entry-budget cooling.
    Row* arg_row = nullptr;
    bool on = false;
    std::uint32_t backs = 0;
    std::uint32_t free_count = 0;
    std::array<std::uint32_t, kMaxBlocks> base{};
    std::uint32_t nblocks = 0;
};

[[nodiscard]] inline std::uint32_t site_of(const Recorder& recorder, BlockSite position) noexcept {
    if (!recorder.on || position.block >= recorder.nblocks)
        return kEmptyTarget;
    return recorder.base.at(position.block) + position.instruction;
}

struct EnterInfo {
    const void* key = nullptr;
    const char* name = nullptr;
    std::uint32_t name_len = 0;
    std::uint32_t free_count = 0;
    std::uint32_t arg_count = 0;
    std::uint32_t site_count = 0;
    std::uint64_t fingerprint = 0;
    std::uint32_t nblocks = 0;
    std::array<std::uint32_t, kMaxBlocks> bases{};
};

struct ArgSlot {
    std::uint32_t dest = 0;
    std::uint32_t arg_index = 0;
};

struct CallTarget {
    std::uint32_t id = kEmptyTarget;
    hotness::UnitKey unit{};
    const std::atomic<std::uint64_t>* version_cell = nullptr;
    std::uint64_t define_version = 0;
};

namespace detail {

    struct StringViewHash {
        using is_transparent = void;
        std::size_t operator()(std::string_view view) const noexcept {
            return std::hash<std::string_view>{}(view);
        }
        std::size_t operator()(const std::string& str) const noexcept {
            return std::hash<std::string_view>{}(str);
        }
    };

    struct Table {
        mutable std::shared_mutex mu;
        std::atomic<std::uint64_t> epoch{1};
        std::unordered_map<std::string, std::shared_ptr<Row>, StringViewHash, std::equal_to<>> rows;
    };

    // Multi-function enter cache. IR entries store block bases; named TW
    // closures use a separate 512-slot direct-mapped cache (#6096) so large
    // servers with hundreds of active defines do not thrash into table.mu.
    // AURA_FEEDBACK_TLS_CACHE=0 restores the single slot for both caches.
    inline constexpr std::uint32_t kEnterCacheSize = 16;
    inline constexpr std::uint32_t kNamedCacheSize = 512;

    struct TlsEntry {
        const void* key = nullptr;
        std::shared_ptr<Row> row;
        std::array<std::uint32_t, kMaxBlocks> bases{};
        std::uint32_t nblocks = 0;
        std::uint32_t free_count = 0;
        bool known_off = false;
    };

    struct NamedTlsEntry {
        const void* key = nullptr;
        std::shared_ptr<Row> row;
        bool known_off = false;
    };

    struct Tls {
        // The active entry: enter publishes the callee here so
        // note_call_current / note_loop_edge keep reading the current
        // function, exactly as with the old single slot.
        TlsEntry* cur = nullptr;
        Row* cur_row = nullptr;
        bool* cur_known_off = nullptr;
        std::uint64_t epoch = 0;
        std::array<TlsEntry, kEnterCacheSize> entries{};
        std::uint32_t next = 0;
        std::uint32_t used = 0;
        std::array<NamedTlsEntry, kNamedCacheSize> named_entries{};
        bool named_dirty = false;
    };

    // One row map for the interpreter, the tree walker, and query:.
    // A function-local static in this header splits across C++ modules.
    // ir_executor_impl.cpp owns the production definition.
    // AURA_TYPE_FEEDBACK_OWN_TABLE is the standalone TSan driver, which
    // does not link that file.
#ifdef AURA_TYPE_FEEDBACK_OWN_TABLE
    // Standalone TSan driver. It does not link ir_executor_impl.cpp.
    inline Table& table() noexcept {
        static Table t;
        return t;
    }
#elif defined(AURA_TYPE_FEEDBACK_DEFINE_TABLE)
    // Emitted once, from ir_executor_impl.cpp's include. A handwritten
    // definition in that file's global module fragment is ill-formed.
    Table& table() noexcept {
        static Table t;
        return t;
    }
#else
    Table& table() noexcept;
#endif

    inline Tls& tls_slot() noexcept {
        static thread_local Tls tls;
        return tls;
    }

    inline std::uint32_t read_budget(::aura::config::Key env, std::uint32_t fallback) noexcept {
        const char* raw = ::aura::config::raw(env);
        if (raw == nullptr || *raw == '\0')
            return fallback;
        char* end = nullptr;
        const long parsed = std::strtol(raw, &end, 10);
        if (end == raw || *end != '\0' || parsed <= 0 || parsed > ::aura::scale::kOneMillion)
            return fallback;
        return static_cast<std::uint32_t>(parsed);
    }

    // Issue #6026: P2 profile dimension switch (value state + target
    // metadata). Existing #4568 lattices remain as before when disabled.
    inline bool profile_enabled() noexcept {
        static const bool enabled = [] {
            const char* raw = ::aura::config::raw(::aura::config::Key::AURA_FEEDBACK_PROFILE);
            return raw == nullptr || *raw != '0';
        }();
        return enabled;
    }

    inline std::uint32_t back_edge_budget() noexcept {
        static const std::uint32_t value =
            read_budget(::aura::config::Key::AURA_FEEDBACK_BACK_EDGES, kDefaultBackEdges);
        return value;
    }

    inline std::uint32_t enter_cache_size() noexcept {
        static const std::uint32_t value = [] {
            const char* raw = ::aura::config::raw(::aura::config::Key::AURA_FEEDBACK_TLS_CACHE);
            if (raw != nullptr && *raw == '0')
                return 1u;
            return kEnterCacheSize;
        }();
        return value;
    }

    // The cached entry for key, or nullptr. Epoch-checked: a stale
    // epoch means the table changed (rebind/reset) and every slot must
    // be re-entered through enter_slow.
    inline TlsEntry* cache_find(const void* key) noexcept {
        auto& tls = tls_slot();
        if (tls.epoch != table().epoch.load(std::memory_order_acquire))
            return nullptr;
        for (std::uint32_t index = 0; index < tls.used; ++index) {
            TlsEntry& entry = tls.entries.at(index);
            if (entry.key == key && entry.row != nullptr)
                return &entry;
        }
        return nullptr;
    }

    inline std::uint32_t named_cache_mask() noexcept {
        static const std::uint32_t mask = [] {
            const char* raw = ::aura::config::raw(::aura::config::Key::AURA_FEEDBACK_TLS_CACHE);
            if (raw != nullptr && *raw == '0')
                return 0u;
            return kNamedCacheSize - 1u;
        }();
        return mask;
    }

    inline std::uint32_t named_cache_slot(const void* key, std::uint32_t mask) noexcept {
        const auto bits = aura::core::address_bits(key);
        return static_cast<std::uint32_t>((bits ^ (bits >> 7u) ^ (bits >> 15u)) & mask);
    }

    inline void reset_tls_for_epoch(Tls& tls, std::uint64_t epoch) noexcept {
        for (std::uint32_t index = 0; index < tls.used; ++index)
            tls.entries.at(index) = TlsEntry{};
        tls.used = 0;
        tls.next = 0;
        if (tls.named_dirty) {
            for (auto& named_entry : tls.named_entries)
                named_entry = NamedTlsEntry{};
            tls.named_dirty = false;
        }
        tls.cur = nullptr;
        tls.cur_row = nullptr;
        tls.cur_known_off = nullptr;
        tls.epoch = epoch;
    }

    inline NamedTlsEntry* named_cache_find(const void* key) noexcept {
        auto& tls = tls_slot();
        if (tls.epoch != table().epoch.load(std::memory_order_acquire))
            return nullptr;
        const std::uint32_t slot = named_cache_slot(key, named_cache_mask());
        NamedTlsEntry& entry = tls.named_entries.at(slot);
        if (entry.key == key && entry.row != nullptr)
            return &entry;
        return nullptr;
    }

    inline NamedTlsEntry* publish_named_tls(const void* key, const std::shared_ptr<Row>& row) {
        auto& tls = tls_slot();
        const std::uint64_t epoch = table().epoch.load(std::memory_order_acquire);
        if (tls.epoch != epoch)
            reset_tls_for_epoch(tls, epoch);
        const std::uint32_t slot = named_cache_slot(key, named_cache_mask());
        NamedTlsEntry& entry = tls.named_entries.at(slot);
        entry.key = key;
        entry.row = row;
        entry.known_off = false;
        tls.named_dirty = true;
        return &entry;
    }

    inline std::uint32_t entry_budget() noexcept {
        static const std::uint32_t value =
            read_budget(::aura::config::Key::AURA_FEEDBACK_ENTRIES, kDefaultEntries);
        return value;
    }

    inline bool public_name(std::string_view name) noexcept {
        if (name.empty() || name == "__lambda__" || name == "__self_placeholder__" ||
            name == "__top__")
            return false;
        if (name.starts_with("__lambda__"))
            return false;
        return true;
    }

    inline bool name_matches(std::string_view row, std::string_view query) noexcept {
        if (query.empty())
            return false;
        if (row == query)
            return true;
        return row.size() > query.size() && row.starts_with(query) && row[query.size()] == '#';
    }

    inline std::string map_key(const EnterInfo& info) {
        std::string_view const name_view(info.name != nullptr ? info.name : "", info.name_len);
        if (public_name(name_view))
            return std::string(name_view);
        return std::format("#{:x}", aura::core::address_bits(info.key));
    }

    inline constexpr bool lat_terminal(std::uint8_t lat) noexcept {
        return (lat & kOther) != 0 || (lat & static_cast<std::uint8_t>(~kLatTrackedMask)) != 0;
    }

    inline std::uint8_t joined(std::uint8_t cur, std::uint8_t obs) noexcept {
        if (obs == kNone || cur == obs)
            return cur;
        if (cur == kNone)
            return obs;
        if (lat_terminal(cur) || lat_terminal(obs))
            return kOther;
        const auto next = static_cast<std::uint8_t>(cur | obs);
        return (next == kFixnum || next == kFloat || next == kLatTrackedMask) ? next : kOther;
    }

    inline void join_atomic(std::atomic<std::uint8_t>& cell, std::uint8_t obs) noexcept {
        std::uint8_t cur = cell.load(std::memory_order_relaxed);
        while (!lat_terminal(cur)) {
            const std::uint8_t next = joined(cur, obs);
            if (next == cur)
                return;
            if (cell.compare_exchange_weak(cur, next, std::memory_order_relaxed,
                                           std::memory_order_relaxed))
                return;
        }
    }

    inline void bump_sat(std::atomic<std::uint8_t>& cell) noexcept {
        std::uint8_t current = cell.load(std::memory_order_relaxed);
        while (current < ::aura::scale::kMaskFF &&
               !cell.compare_exchange_weak(current, static_cast<std::uint8_t>(current + 1),
                                           std::memory_order_relaxed, std::memory_order_relaxed)) {
        }
    }

    inline const char* lat_word(std::uint8_t lat) noexcept {
        switch (lat) {
            case kFixnum:
                return "fixnum";
            case kFloat:
                return "float";
            case kLatTrackedMask:
                return "{fixnum,float}";
            case kOther:
                return "other";
            default:
                return "none";
        }
    }

    inline std::shared_ptr<Row> make_row(const EnterInfo& info, const std::string& key) {
        auto row = std::make_shared<Row>();
        std::string_view const name_view(info.name != nullptr ? info.name : "", info.name_len);
        row->name = public_name(name_view) ? std::string(name_view) : key;
        row->free_count = info.free_count;
        row->arg_count = info.arg_count;
        row->fingerprint = info.fingerprint;
        row->site_count = info.site_count > kMaxSites ? kMaxSites : info.site_count;
        if (row->site_count != 0) {
            row->sites = std::make_unique<Site[]>(row->site_count);
            for (std::uint32_t index = 0; index < row->site_count; ++index)
                for (auto& target : row->sites[index].target)
                    target.store(kEmptyTarget, std::memory_order_relaxed);
        }
        return row;
    }

    inline void drop_anonymous_over_cap(Table& table) {
        if (table.rows.size() <= ::aura::scale::kTwoHundredFiftySix)
            return;
        for (auto iterator = table.rows.begin(); iterator != table.rows.end();) {
            if (iterator->first.starts_with('#'))
                iterator = table.rows.erase(iterator);
            else
                ++iterator;
        }
    }

    inline std::shared_ptr<Row> lookup_or_create_row(const EnterInfo& info) {
        auto& tbl = table();
        const std::uint32_t capped_sites =
            info.site_count > kMaxSites ? kMaxSites : info.site_count;
        std::string_view const name_view(info.name != nullptr ? info.name : "", info.name_len);
        const bool is_pub = public_name(name_view);
        std::string anon_key;
        std::string_view lookup_key = name_view;
        if (!is_pub) {
            anon_key = std::format("#{:x}", aura::core::address_bits(info.key));
            lookup_key = anon_key;
        }
        {
            std::shared_lock const rlock(tbl.mu);
            auto const entry = tbl.rows.find(lookup_key);
            if (entry != tbl.rows.end() && entry->second->fingerprint == info.fingerprint &&
                entry->second->site_count == capped_sites)
                return entry->second;
        }
        std::unique_lock const wlock(tbl.mu);
        drop_anonymous_over_cap(tbl);
        auto const entry = tbl.rows.find(lookup_key);
        if (entry != tbl.rows.end() && entry->second->fingerprint == info.fingerprint &&
            entry->second->site_count == capped_sites)
            return entry->second;
        std::string key_str = is_pub ? std::string(name_view) : std::move(anon_key);
        auto row = make_row(info, key_str);
        tbl.rows[std::move(key_str)] = row;
        tbl.epoch.fetch_add(1, std::memory_order_release);
        return row;
    }

    inline void fill_rec(Recorder& recorder, TlsEntry& entry) noexcept {
        recorder.hold = entry.row;
        recorder.row = entry.row.get();
        recorder.arg_row = recorder.row;
        recorder.free_count = entry.free_count;
        recorder.nblocks = entry.nblocks;
        for (std::uint32_t index = 0; index < entry.nblocks && index < kMaxBlocks; ++index)
            recorder.base.at(index) = entry.bases.at(index);
        const auto entries = entry.row->entries.fetch_add(1, std::memory_order_relaxed);
        const bool cooled = entry.row->cooled.load(std::memory_order_relaxed) != 0;
        recorder.on = !cooled && entries < entry_budget();
        if (!recorder.on)
            entry.known_off = true;
    }

    inline void publish_tls(const EnterInfo& info, const std::shared_ptr<Row>& row) {
        auto& tls = tls_slot();
        const std::uint64_t epoch = table().epoch.load(std::memory_order_acquire);
        // epoch is read AFTER enter_slow released the table mutex, so it is
        // >= the epoch of the row just looked up. If it is newer than
        // this thread's cached epoch, every cached row (possibly this
        // one) predates a table change: drop them all and re-enter.
        TlsEntry* entry = nullptr;
        if (tls.epoch == epoch) {
            for (std::uint32_t index = 0; index < tls.used; ++index) {
                if (tls.entries.at(index).key == info.key) {
                    entry = &tls.entries.at(index);
                    break;
                }
            }
        } else {
            // Table changed: every cached row may be stale. Drop them all.
            reset_tls_for_epoch(tls, epoch);
        }
        if (entry == nullptr) {
            const std::uint32_t capacity = enter_cache_size();
            entry = &tls.entries.at(tls.next);
            tls.next = (tls.next + 1) % capacity;
            if (tls.used < capacity)
                ++tls.used;
        }
        entry->key = info.key;
        entry->row = row;
        entry->nblocks = info.nblocks;
        entry->free_count = info.free_count;
        entry->known_off = false;
        for (std::uint32_t index = 0; index < info.nblocks && index < kMaxBlocks; ++index)
            entry->bases.at(index) = info.bases.at(index);
        tls.cur = entry;
        tls.cur_row = entry->row.get();
        tls.cur_known_off = &entry->known_off;
    }


} // namespace detail

inline bool known_off(const void* key) noexcept {
    if (detail::NamedTlsEntry const* named_entry = detail::named_cache_find(key);
        named_entry != nullptr)
        return named_entry->known_off;
    detail::TlsEntry const* entry = detail::cache_find(key);
    return entry != nullptr && entry->known_off;
}

inline bool row_args_saturated(Row* row, std::uint32_t argc) noexcept {
    if (row == nullptr)
        return false;
    if (row->args_saturated.load(std::memory_order_relaxed) != 0)
        return true;
    const std::uint32_t lim = argc > kMaxUserArgs ? kMaxUserArgs : argc;
    for (std::uint32_t index = 0; index < lim; ++index) {
        if (row->arg_lat.at(index).load(std::memory_order_relaxed) != kOther ||
            row->arg_val_state.at(index).load(std::memory_order_relaxed) != kValStateMulti)
            return false;
    }
    row->args_saturated.store(1, std::memory_order_relaxed);
    return true;
}

inline bool known_off_and_saturated(const void* key, std::uint32_t argc) noexcept {
    if (detail::NamedTlsEntry const* named_entry = detail::named_cache_find(key);
        named_entry != nullptr && named_entry->known_off && named_entry->row != nullptr)
        return row_args_saturated(named_entry->row.get(), argc);
    if (detail::TlsEntry const* entry = detail::cache_find(key);
        entry != nullptr && entry->known_off && entry->row != nullptr)
        return row_args_saturated(entry->row.get(), argc);
    return false;
}

inline bool fast_hit(const void* key) noexcept {
    return detail::cache_find(key) != nullptr;
}

inline Recorder enter_fast(const void* key) noexcept {
    Recorder recorder;
    detail::TlsEntry* entry = detail::cache_find(key);
    if (entry == nullptr)
        return recorder;
    detail::fill_rec(recorder, *entry);
    if (!recorder.on)
        recorder.nblocks = 0;
    auto& tls = detail::tls_slot();
    tls.cur = entry;
    tls.cur_row = entry->row.get();
    tls.cur_known_off = &entry->known_off;
    return recorder;
}

inline Recorder enter_slow(const EnterInfo& info) {
    Recorder recorder;
    std::shared_ptr<Row> const row = detail::lookup_or_create_row(info);
    detail::publish_tls(info, row);
    detail::fill_rec(recorder, *detail::tls_slot().cur);
    if (!recorder.on)
        recorder.nblocks = 0;
    return recorder;
}

// Issue #6096: zero-refcount, O(1) direct-mapped TLS entry for named TW
// closures. The returned Row* stays alive inside TLS for the current epoch.
inline Row* enter_named_fast(const void* key, std::string_view name, std::uint32_t argc,
                             bool& is_on) {
    is_on = false;
    if (key == nullptr || !detail::public_name(name))
        return nullptr;
    detail::NamedTlsEntry* entry = detail::named_cache_find(key);
    if (entry == nullptr) {
        EnterInfo info;
        info.key = key;
        info.name = name.data();
        info.name_len = static_cast<std::uint32_t>(name.size());
        info.arg_count = argc;
        info.site_count = 1;
        info.fingerprint = 1;
        info.nblocks = 1;
        info.bases.at(0) = 0;
        std::shared_ptr<Row> const row = detail::lookup_or_create_row(info);
        entry = detail::publish_named_tls(key, row);
    }
    Row* row = entry->row.get();
    if (row == nullptr)
        return nullptr;
    auto& tls = detail::tls_slot();
    if (entry->known_off) {
        tls.cur = nullptr;
        tls.cur_row = row;
        tls.cur_known_off = &entry->known_off;
        return row;
    }
    const auto entries = row->entries.fetch_add(1, std::memory_order_relaxed);
    const bool cooled = row->cooled.load(std::memory_order_relaxed) != 0;
    is_on = !cooled && entries < detail::entry_budget();
    if (!is_on)
        entry->known_off = true;
    tls.cur = nullptr;
    tls.cur_row = row;
    tls.cur_known_off = &entry->known_off;
    return row;
}

// Tree walker: one synthetic site per named closure. The key is the
// closure id (plus one, so id 0 is not a null key). Rebind mints a new
// id, so a cooled TLS slot does not hide the new body. Empty and
// anonymous names are not rows — query: looks them up by define name.
inline Recorder enter_named(const void* key, std::string_view name, std::uint32_t argc) {
    Recorder recorder;
    if (key == nullptr || !detail::public_name(name))
        return recorder;
    if (detail::TlsEntry const* entry = detail::cache_find(key);
        entry != nullptr && entry->known_off) {
        // Issue #6026: cooled rows still serve the cheap argument/value
        // profile without a second TLS cache scan in feedback_enter_call.
        recorder.arg_row = entry->row.get();
        return recorder;
    }
    if (fast_hit(key)) {
        recorder = enter_fast(key);
        if (recorder.row != nullptr)
            return recorder;
    }
    EnterInfo info;
    info.key = key;
    info.name = name.data();
    info.name_len = static_cast<std::uint32_t>(name.size());
    info.arg_count = argc;
    info.site_count = 1;
    info.fingerprint = 1;
    info.nblocks = 1;
    info.bases.at(0) = 0;
    return enter_slow(info);
}

// Issue #6026: argument/value profile survives entry-budget cooling so a
// cold function's parameter lattice still widens on a late type change.
inline Row* args_row(const void* key, std::string_view name, std::uint32_t argc) noexcept {
    if (key == nullptr || !detail::public_name(name))
        return nullptr;
    if (detail::TlsEntry const* entry = detail::cache_find(key))
        return entry->row.get();
    EnterInfo info;
    info.key = key;
    info.name = name.data();
    info.name_len = static_cast<std::uint32_t>(name.size());
    info.arg_count = argc;
    info.site_count = 1;
    info.fingerprint = 1;
    info.nblocks = 1;
    info.bases.at(0) = 0;
    Recorder const recorder = enter_slow(info);
    return recorder.row;
}

struct ArgPosition {
    std::uint32_t arg_index = 0;
    std::uint32_t free_count = 0;
    std::uint8_t lattice = kNone;
};

struct LatticePair {
    std::uint8_t lhs = kNone;
    std::uint8_t rhs = kNone;
};

struct RecvInfo {
    std::uint8_t kind = kKindNone;
    std::uint8_t recv = kRecvOther;
};

inline void note_arg_value(Row* row, std::uint32_t user, const ValueSample& sample) noexcept {
    if (row == nullptr || user >= kMaxUserArgs)
        return;
    for (;;) {
        std::uint8_t state = row->arg_val_state.at(user).load(std::memory_order_acquire);
        if (state == kValStateMulti)
            return;
        if (state == kValStateNone) {
            if (sample.kind == kValKindNone) {
                if (row->arg_val_state.at(user).compare_exchange_strong(state, kValStateMulti,
                                                                        std::memory_order_acq_rel,
                                                                        std::memory_order_acquire))
                    return;
                continue;
            }
            row->arg_val_kind.at(user).store(sample.kind, std::memory_order_relaxed);
            row->arg_val_word.at(user).store(sample.word, std::memory_order_relaxed);
            row->arg_val_len.at(user).store(sample.len, std::memory_order_relaxed);
            if (row->arg_val_state.at(user).compare_exchange_strong(
                    state, kValStateSingle, std::memory_order_release, std::memory_order_acquire))
                return;
            continue;
        }
        if (sample.kind == kValKindNone ||
            row->arg_val_kind.at(user).load(std::memory_order_acquire) != sample.kind ||
            row->arg_val_word.at(user).load(std::memory_order_acquire) != sample.word ||
            row->arg_val_len.at(user).load(std::memory_order_acquire) != sample.len) {
            if (row->arg_val_state.at(user).compare_exchange_strong(
                    state, kValStateMulti, std::memory_order_acq_rel, std::memory_order_acquire))
                return;
            continue;
        }
        return;
    }
}

inline void note_user_arg(Row* row, const ArgPosition& position,
                          const ValueSample* sample) noexcept {
    if (row == nullptr || position.arg_index < position.free_count)
        return;
    const std::uint32_t user = position.arg_index - position.free_count;
    if (user >= kMaxUserArgs)
        return;
    const std::uint8_t current = row->arg_lat.at(user).load(std::memory_order_relaxed);
    if (!detail::lat_terminal(current) && position.lattice != kNone)
        detail::join_atomic(row->arg_lat.at(user), position.lattice);
    if (sample == nullptr)
        return;
    // Value state is an independent monotone machine: bool/symbol/short-string
    // samples arrive with lat=kOther and must still be observable.
    note_arg_value(row, user, *sample);
}

inline void note_arg_profile(Row* row, const ArgPosition& position,
                             const ValueSample* sample = nullptr) noexcept {
    note_user_arg(row, position, sample);
}

inline void note_arg(Row* row, std::uint32_t site, const ArgPosition& position,
                     const ValueSample* sample = nullptr) noexcept {
    if (row == nullptr)
        return;
    if (site < row->site_count && row->sites != nullptr &&
        !detail::lat_terminal(row->sites[site].lattice.load(std::memory_order_relaxed))) {
        Site& site_state = row->sites[site];
        site_state.kind.store(kKindArg, std::memory_order_relaxed);
        detail::join_atomic(site_state.lattice, position.lattice);
    }
    note_user_arg(row, position, sample);
}

inline void note_arith(Row const* row, std::uint32_t site, LatticePair lattice,
                       bool overflow) noexcept {
    if (row == nullptr || site >= row->site_count || row->sites == nullptr)
        return;
    Site& site_state = row->sites[site];
    if (overflow)
        site_state.overflow.store(1, std::memory_order_relaxed);
    if (detail::lat_terminal(site_state.lattice.load(std::memory_order_relaxed)))
        return;
    site_state.kind.store(kKindArith, std::memory_order_relaxed);
    detail::join_atomic(site_state.lattice, detail::joined(lattice.lhs, lattice.rhs));
}

inline void note_cmp(Row const* row, std::uint32_t site, LatticePair lattice) noexcept {
    note_arith(row, site, lattice, false);
    if (row != nullptr && site < row->site_count && row->sites != nullptr &&
        !detail::lat_terminal(row->sites[site].lattice.load(std::memory_order_relaxed)))
        row->sites[site].kind.store(kKindCmp, std::memory_order_relaxed);
}

inline void note_branch(Row const* row, std::uint32_t site, bool taken) noexcept {
    if (row == nullptr || site >= row->site_count || row->sites == nullptr)
        return;
    Site& site_state = row->sites[site];
    site_state.kind.store(kKindBranch, std::memory_order_relaxed);
    detail::bump_sat(taken ? site_state.taken : site_state.not_taken);
}

inline void note_back(Recorder& recorder) noexcept {
    if (!recorder.on || recorder.row == nullptr)
        return;
    recorder.row->back_edges.fetch_add(1, std::memory_order_relaxed);
    if (++recorder.backs >= detail::back_edge_budget()) {
        recorder.on = false;
        recorder.row->cooled.store(1, std::memory_order_relaxed);
    }
}

inline void note_call_target(Row const* row, std::uint32_t site,
                             const CallTarget& target) noexcept {
    if (row == nullptr || site >= row->site_count || row->sites == nullptr ||
        target.id == kEmptyTarget)
        return;
    Site& site_state = row->sites[site];
    if (site_state.mega.load(std::memory_order_relaxed) != 0)
        return;
    site_state.kind.store(kKindCall, std::memory_order_relaxed);
    for (std::uint32_t spin = 0; spin < 8; ++spin) {
        bool placed = false;
        for (std::uint32_t slot = 0; slot < 4; ++slot) {
            std::uint32_t current = site_state.target.at(slot).load(std::memory_order_relaxed);
            if (current == target.id)
                return;
            if (current != kEmptyTarget)
                continue;
            site_state.target_source_id.at(slot).store(target.unit.source_id,
                                                       std::memory_order_relaxed);
            site_state.target_define_sym.at(slot).store(target.unit.define_sym,
                                                        std::memory_order_relaxed);
            site_state.target_source_node.at(slot).store(target.unit.source_node,
                                                         std::memory_order_relaxed);
            site_state.target_body_id.at(slot).store(target.unit.body_id,
                                                     std::memory_order_relaxed);
            site_state.target_define_version.at(slot).store(target.define_version,
                                                            std::memory_order_relaxed);
            site_state.target_version_cell.at(slot).store(
                reinterpret_cast<std::uintptr_t>(target.version_cell), std::memory_order_relaxed);
            if (site_state.target.at(slot).compare_exchange_weak(
                    current, target.id, std::memory_order_release, std::memory_order_relaxed)) {
                site_state.ntargets.fetch_add(1, std::memory_order_relaxed);
                placed = true;
                break;
            }
        }
        if (placed)
            return;
        bool full = true;
        for (const auto& target_cell : site_state.target) {
            const std::uint32_t current = target_cell.load(std::memory_order_acquire);
            if (current == target.id)
                return;
            if (current == kEmptyTarget)
                full = false;
        }
        if (full) {
            site_state.mega.store(1, std::memory_order_relaxed);
            return;
        }
    }
}

// Caller row, before enter_named overwrites TLS. One site is enough
// for the polymorphic query (two targets, or the megamorphic bit).
inline bool caller_recording() noexcept {
    auto const& tls = detail::tls_slot();
    if (tls.cur_row == nullptr || tls.cur_known_off == nullptr || *tls.cur_known_off)
        return false;
    if (tls.epoch != detail::table().epoch.load(std::memory_order_acquire))
        return false;
    return tls.cur_row->cooled.load(std::memory_order_relaxed) == 0;
}

inline void note_call_current(const CallTarget& target) noexcept {
    auto const& tls = detail::tls_slot();
    if (tls.cur_row == nullptr || tls.cur_known_off == nullptr || *tls.cur_known_off)
        return;
    if (tls.epoch != detail::table().epoch.load(std::memory_order_acquire))
        return;
    if (tls.cur_row->cooled.load(std::memory_order_relaxed) != 0) {
        *tls.cur_known_off = true;
        return;
    }
    note_call_target(tls.cur_row, 0, target);
}

inline void note_call_current(std::uint32_t target_id) noexcept {
    CallTarget target;
    target.id = target_id;
    note_call_current(target);
}

// Special-form while. The tree walker does not inline the loop into
// IR Jump/Branch, so the back-edge budget lives here. After the budget
// this is a TLS flag check.
inline void note_loop_edge() noexcept {
    auto const& tls = detail::tls_slot();
    if (tls.cur_row == nullptr || tls.cur_known_off == nullptr || *tls.cur_known_off)
        return;
    if (tls.epoch != detail::table().epoch.load(std::memory_order_acquire))
        return;
    if (tls.cur_row->cooled.load(std::memory_order_relaxed) != 0) {
        *tls.cur_known_off = true;
        return;
    }
    const auto edges = tls.cur_row->back_edges.fetch_add(1, std::memory_order_relaxed) + 1;
    if (edges >= detail::back_edge_budget()) {
        tls.cur_row->cooled.store(1, std::memory_order_relaxed);
        *tls.cur_known_off = true;
    }
}

inline void note_recv(Row const* row, std::uint32_t site, RecvInfo info) noexcept {
    if (row == nullptr || site >= row->site_count || row->sites == nullptr)
        return;
    Site& site_state = row->sites[site];
    site_state.kind.store(info.kind, std::memory_order_relaxed);
    std::uint8_t current = site_state.overflow.load(std::memory_order_relaxed);
    if (current == 0) {
        site_state.overflow.compare_exchange_strong(current, info.recv, std::memory_order_relaxed,
                                                    std::memory_order_relaxed);
        return;
    }
    if (current != info.recv)
        site_state.overflow.store(kRecvOther, std::memory_order_relaxed);
}

inline void reset_name(std::string_view name) {
    if (name.empty())
        return;
    auto& table = detail::table();
    std::unique_lock const lock(table.mu);
    bool dropped = false;
    for (auto iterator = table.rows.begin(); iterator != table.rows.end();) {
        if (detail::name_matches(iterator->first, name) ||
            detail::name_matches(iterator->second->name, name)) {
            iterator = table.rows.erase(iterator);
            dropped = true;
        } else {
            ++iterator;
        }
    }
    if (dropped)
        table.epoch.fetch_add(1, std::memory_order_release);
}

// Issue #5570: copy every published row into a plain snapshot. Used by
// `aura --jit --profile-out` (the manual PGO loop) and by tests; the
// returned values are a point-in-time read, never a live row handle.
struct ArgValueSnapshot {
    std::uint8_t state = 0;
    std::uint8_t kind = 0;
    std::uint64_t word = 0;
    std::uint16_t len = 0;
};

struct TargetSnapshot {
    std::uint32_t id = kEmptyTarget;
    hotness::UnitKey unit{};
    std::uint64_t define_version = 0;
    std::uint64_t current_version = 0;
    bool stale = false;
};

struct RowSnapshot {
    std::string name;
    std::uint32_t free_count = 0;
    std::uint32_t arg_count = 0;
    std::array<std::uint8_t, kMaxUserArgs> arg_lat{};
    std::array<ArgValueSnapshot, kMaxUserArgs> arg_val{};
    std::uint32_t entries = 0;
    std::uint32_t back_edges = 0;
    std::uint32_t site_count = 0;
    std::uint8_t cooled = 0;
    std::vector<TargetSnapshot> targets;
};

struct ShapeQuery {
    std::uint8_t source_marker = 0;
    std::uint32_t local_count = 0;
};

inline std::shared_ptr<Row> find_row(std::string_view name) {
    if (name.empty())
        return nullptr;
    auto& table = detail::table();
    std::shared_lock const lock(table.mu);
    auto const entry = table.rows.find(name);
    if (entry != table.rows.end())
        return entry->second;
    for (auto& [row_name, row] : table.rows) {
        if (detail::name_matches(row_name, name) ||
            (row != nullptr && detail::name_matches(row->name, name)))
            return row;
    }
    return nullptr;
}

inline std::vector<RowSnapshot> snapshot_all() {
    std::vector<std::shared_ptr<Row>> rows;
    {
        auto& table = detail::table();
        std::shared_lock const lock(table.mu);
        rows.reserve(table.rows.size());
        for (auto& [row_name, row] : table.rows) {
            (void)row_name;
            if (row != nullptr)
                rows.push_back(row);
        }
    }
    std::vector<RowSnapshot> out;
    out.reserve(rows.size());
    for (const auto& row : rows) {
        RowSnapshot snap;
        snap.name = row->name.empty() ? std::string() : row->name;
        snap.free_count = row->free_count;
        snap.arg_count = row->arg_count;
        snap.entries = row->entries.load(std::memory_order_relaxed);
        snap.back_edges = row->back_edges.load(std::memory_order_relaxed);
        snap.site_count = row->site_count;
        snap.cooled = row->cooled.load(std::memory_order_relaxed);
        for (std::uint32_t index = 0; index < kMaxUserArgs; ++index) {
            snap.arg_lat.at(index) = row->arg_lat.at(index).load(std::memory_order_relaxed);
            snap.arg_val.at(index).state =
                row->arg_val_state.at(index).load(std::memory_order_acquire);
            snap.arg_val.at(index).kind =
                row->arg_val_kind.at(index).load(std::memory_order_acquire);
            snap.arg_val.at(index).word =
                row->arg_val_word.at(index).load(std::memory_order_acquire);
            snap.arg_val.at(index).len = row->arg_val_len.at(index).load(std::memory_order_acquire);
        }
        if (row->sites) {
            for (std::uint32_t site_index = 0; site_index < row->site_count; ++site_index) {
                Site const& site = row->sites[site_index];
                for (std::uint32_t slot = 0; slot < 4; ++slot) {
                    const std::uint32_t target_id =
                        site.target.at(slot).load(std::memory_order_acquire);
                    if (target_id == kEmptyTarget)
                        continue;
                    TargetSnapshot target_snap;
                    target_snap.id = target_id;
                    target_snap.unit.source_id =
                        site.target_source_id.at(slot).load(std::memory_order_acquire);
                    target_snap.unit.define_sym =
                        site.target_define_sym.at(slot).load(std::memory_order_acquire);
                    target_snap.unit.source_node =
                        site.target_source_node.at(slot).load(std::memory_order_acquire);
                    target_snap.unit.body_id =
                        site.target_body_id.at(slot).load(std::memory_order_acquire);
                    target_snap.define_version =
                        site.target_define_version.at(slot).load(std::memory_order_acquire);
                    const auto* cell =
                        ::aura::core::pointer_from_address_bits<const std::atomic<std::uint64_t>*>(
                            site.target_version_cell.at(slot).load(std::memory_order_acquire));
                    if (cell != nullptr) {
                        target_snap.current_version = cell->load(std::memory_order_acquire);
                        target_snap.stale =
                            target_snap.current_version != target_snap.define_version;
                    }
                    snap.targets.push_back(target_snap);
                }
            }
        }
        out.push_back(std::move(snap));
    }
    std::sort(out.begin(), out.end(),
              [](const RowSnapshot& lhs, const RowSnapshot& rhs) { return lhs.name < rhs.name; });
    return out;
}

inline std::string value_word(const RowSnapshot& row, std::uint32_t index) {
    const auto& value = row.arg_val.at(index);
    if (value.state == kValStateNone)
        return "none";
    if (value.state == kValStateMulti)
        return "multi";
    switch (value.kind) {
        case kValKindFixnum: {
            static_assert(aura::compiler::types::kFixnumShift == 1,
                          "fixnum decode expects a one-bit tag");
            const auto number = static_cast<std::int64_t>(value.word) / 2;
            return std::to_string(number);
        }
        case kValKindBool:
            if (value.word == static_cast<std::uint64_t>(aura::compiler::types::kSpecialTrue))
                return "#t";
            if (value.word == static_cast<std::uint64_t>(aura::compiler::types::kSpecialFalse))
                return "#f";
            return "bool";
        case kValKindSymbol:
            return "sym#" + std::to_string(value.word);
        case kValKindShortString:
            return "str#" + std::to_string(value.len) + ":" + std::to_string(value.word);
        default:
            return "none";
    }
}

inline std::string value_word(const Row& row, std::uint32_t index) {
    RowSnapshot snap;
    snap.arg_val.at(index).state = row.arg_val_state.at(index).load(std::memory_order_acquire);
    snap.arg_val.at(index).kind = row.arg_val_kind.at(index).load(std::memory_order_acquire);
    snap.arg_val.at(index).word = row.arg_val_word.at(index).load(std::memory_order_acquire);
    snap.arg_val.at(index).len = row.arg_val_len.at(index).load(std::memory_order_acquire);
    return value_word(snap, index);
}

inline std::string render(std::string_view name) {
    std::vector<std::shared_ptr<Row>> hits;
    {
        auto& table = detail::table();
        std::shared_lock const lock(table.mu);
        for (auto& [row_name, row] : table.rows) {
            if (row == nullptr)
                continue;
            if (detail::name_matches(row_name, name) || detail::name_matches(row->name, name))
                hits.push_back(row);
        }
    }
    std::string out;
    out.reserve(::aura::scale::kTwoHundredFiftySix);
    const auto back_budget = detail::back_edge_budget();
    const auto entry_budget_value = detail::entry_budget();
    if (hits.empty()) {
        out += "fn=";
        out.append(name);
        out += " entries=0 back-edges=0 cooled=0 budget-back=";
        out += std::to_string(back_budget);
        out += " budget-entry=";
        out += std::to_string(entry_budget_value);
        out += "\narg0=none\ncall-targets=\nmegamorphic=0\n";
        return out;
    }
    for (const auto& row : hits) {
        out += "fn=";
        out += row->name;
        out += " entries=";
        out += std::to_string(row->entries.load(std::memory_order_relaxed));
        out += " back-edges=";
        out += std::to_string(row->back_edges.load(std::memory_order_relaxed));
        out += " cooled=";
        out += row->cooled.load(std::memory_order_relaxed) != 0 ? "1" : "0";
        out += " budget-back=";
        out += std::to_string(back_budget);
        out += " budget-entry=";
        out += std::to_string(entry_budget_value);
        out += " sites=";
        out += std::to_string(row->site_count);
        out += '\n';
        const std::uint32_t nargs = row->arg_count == 0 ? 1 : row->arg_count;
        const std::uint32_t shown = nargs < kMaxUserArgs ? nargs : kMaxUserArgs;
        for (std::uint32_t index = 0; index < shown; ++index) {
            out += "arg";
            out += std::to_string(index);
            out += '=';
            out += detail::lat_word(row->arg_lat.at(index).load(std::memory_order_relaxed));
            out += "\narg";
            out += std::to_string(index);
            out += "-value=";
            out += value_word(*row, index);
            out += '\n';
        }
        std::vector<std::uint32_t> targets;
        bool mega = false;
        if (row->sites) {
            for (std::uint32_t site_index = 0; site_index < row->site_count; ++site_index) {
                Site const& site = row->sites[site_index];
                if (site.kind.load(std::memory_order_relaxed) != kKindCall)
                    continue;
                if (site.mega.load(std::memory_order_relaxed) != 0)
                    mega = true;
                for (const auto& target_cell : site.target) {
                    const auto target_id = target_cell.load(std::memory_order_relaxed);
                    if (target_id != kEmptyTarget)
                        targets.push_back(target_id);
                }
            }
        }
        std::sort(targets.begin(), targets.end());
        targets.erase(std::unique(targets.begin(), targets.end()), targets.end());
        out += "call-targets=";
        for (std::size_t index = 0; index < targets.size(); ++index) {
            if (index != 0)
                out += ',';
            out += std::to_string(targets[index]);
        }
        out += "\nmegamorphic=";
        out += mega ? "1" : "0";
        bool any_stale = false;
        std::string versions;
        if (row->sites) {
            for (std::uint32_t site_index = 0; site_index < row->site_count; ++site_index) {
                Site const& site = row->sites[site_index];
                if (site.kind.load(std::memory_order_relaxed) != kKindCall)
                    continue;
                for (std::uint32_t slot = 0; slot < 4; ++slot) {
                    const auto target_id = site.target.at(slot).load(std::memory_order_acquire);
                    if (target_id == kEmptyTarget)
                        continue;
                    const auto version =
                        site.target_define_version.at(slot).load(std::memory_order_acquire);
                    const auto* cell =
                        ::aura::core::pointer_from_address_bits<const std::atomic<std::uint64_t>*>(
                            site.target_version_cell.at(slot).load(std::memory_order_acquire));
                    const bool stale =
                        cell != nullptr && cell->load(std::memory_order_acquire) != version;
                    any_stale = any_stale || stale;
                    if (!versions.empty())
                        versions += ',';
                    versions += std::to_string(target_id) + ":" + std::to_string(version) +
                                (stale ? "!" : "");
                }
            }
        }
        out += "\ncall-target-versions=";
        out += versions;
        out += "\ncall-target-stale=";
        out += any_stale ? "1" : "0";
        out += '\n';
    }
    return out;
}

// Issue #6026: stable byte serialization of the profile summary (P12 cache
// key foundation). Version counters are snapshots, never live pointers.
inline std::string serialize_all() {
    const auto rows = snapshot_all();
    std::string out;
    auto const put32 = [&](std::uint32_t value) {
        for (unsigned shift = 0; shift < 32U; shift += 8U)
            out.push_back(static_cast<char>((value >> shift) & 0xFFu));
    };
    auto const put64 = [&](std::uint64_t value) {
        for (unsigned shift = 0; shift < 64U; shift += 8U)
            out.push_back(static_cast<char>((value >> shift) & 0xFFu));
    };
    put32(static_cast<std::uint32_t>(rows.size()));
    for (const auto& row : rows) {
        put32(static_cast<std::uint32_t>(row.name.size()));
        out.append(row.name);
        put32(row.free_count);
        put32(row.arg_count);
        put32(row.entries);
        put32(row.back_edges);
        put32(row.site_count);
        out.push_back(static_cast<char>(row.cooled));
        for (std::uint32_t index = 0; index < kMaxUserArgs; ++index) {
            out.push_back(static_cast<char>(row.arg_lat.at(index)));
            out.push_back(static_cast<char>(row.arg_val.at(index).state));
            out.push_back(static_cast<char>(row.arg_val.at(index).kind));
            put64(row.arg_val.at(index).word);
            const auto length = static_cast<unsigned>(row.arg_val.at(index).len);
            out.push_back(static_cast<char>(length & 0xFFU));
            out.push_back(static_cast<char>((length >> 8U) & 0xFFU));
        }
        put32(static_cast<std::uint32_t>(row.targets.size()));
        for (const auto& target_snap : row.targets) {
            put32(target_snap.id);
            put64(target_snap.unit.source_id);
            put32(target_snap.unit.define_sym);
            put32(target_snap.unit.source_node);
            put32(target_snap.unit.body_id);
            put64(target_snap.define_version);
        }
    }
    return out;
}

// Fills JIT shape codes for monomorphic user arguments. Macro-origin
// functions stay generic (#1610). An Other arg refuses the map.
// Empty feedback returns false (no synthetic kJitShapeInt seed).
inline bool shape_map_from_feedback(std::string_view fn_name, std::span<const ArgSlot> args,
                                    ShapeQuery query, std::vector<std::uint8_t>& storage) {
    storage.clear();
    if (query.source_marker == 1 || fn_name.empty() || args.empty())
        return false;
    std::shared_ptr<Row> row;
    {
        auto& table = detail::table();
        std::shared_lock const lock(table.mu);
        auto const entry = table.rows.find(fn_name);
        if (entry == table.rows.end()) {
            for (auto& [row_name, candidate] : table.rows) {
                if (detail::name_matches(row_name, fn_name) ||
                    (candidate != nullptr && detail::name_matches(candidate->name, fn_name))) {
                    row = candidate;
                    break;
                }
            }
        } else {
            row = entry->second;
        }
    }
    if (row == nullptr)
        return false;
    storage.assign(query.local_count, 0);
    bool any = false;
    for (const auto& arg : args) {
        const auto index = arg.arg_index;
        if (index < row->free_count)
            continue;
        const std::uint32_t user = index - row->free_count;
        if (user >= kMaxUserArgs)
            continue;
        const auto lattice = row->arg_lat.at(user).load(std::memory_order_relaxed);
        if (detail::lat_terminal(lattice)) {
            storage.clear();
            return false;
        }
        if (lattice != kFixnum && lattice != kFloat)
            continue;
        if (arg.dest >= query.local_count)
            continue;
        storage[arg.dest] = lattice == kFixnum ? kJitInt : kJitFloat;
        any = true;
    }
    if (!any)
        storage.clear();
    return any;
}

} // namespace aura::compiler::feedback

#endif
