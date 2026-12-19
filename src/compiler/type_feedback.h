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
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <mutex>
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
    std::atomic<std::uint32_t> target[4];
    // Issue #6026: call-target UnitKey + DefineVersion snapshot per slot.
    std::atomic<std::uint64_t> target_source_id[4]{};
    std::atomic<std::uint32_t> target_define_sym[4]{};
    std::atomic<std::uint32_t> target_source_node[4]{};
    std::atomic<std::uint32_t> target_body_id[4]{};
    std::atomic<std::uint64_t> target_define_version[4]{};
    std::atomic<std::uintptr_t> target_version_cell[4]{};
    std::atomic<std::uint8_t> ntargets{0};
    std::atomic<std::uint8_t> mega{0};
    std::atomic<std::uint8_t> kind{kKindNone};

    Site() noexcept {
        for (auto& t : target)
            t.store(kEmptyTarget, std::memory_order_relaxed);
        for (std::size_t i = 0; i < 4; ++i) {
            target_source_id[i].store(0, std::memory_order_relaxed);
            target_define_sym[i].store(0, std::memory_order_relaxed);
            target_source_node[i].store(0, std::memory_order_relaxed);
            target_body_id[i].store(0, std::memory_order_relaxed);
            target_define_version[i].store(0, std::memory_order_relaxed);
            target_version_cell[i].store(0, std::memory_order_relaxed);
        }
    }
    Site(const Site&) = delete;
    Site& operator=(const Site&) = delete;
    Site(Site&&) = delete;
    Site& operator=(Site&&) = delete;
    ~Site() = default;
};

struct Row {
    std::string name;
    std::uint32_t free_count = 0;
    std::uint32_t arg_count = 0;
    std::uint32_t site_count = 0;
    std::uint64_t fingerprint = 0;
    std::unique_ptr<Site[]> sites;
    std::atomic<std::uint8_t> arg_lat[kMaxUserArgs]{};
    // Issue #6026: per-argument value profile: none -> single -> multi.
    std::atomic<std::uint8_t> arg_val_state[kMaxUserArgs]{};
    std::atomic<std::uint8_t> arg_val_kind[kMaxUserArgs]{};
    std::atomic<std::uint64_t> arg_val_word[kMaxUserArgs]{};
    std::atomic<std::uint16_t> arg_val_len[kMaxUserArgs]{};
    std::atomic<std::uint32_t> entries{0};
    std::atomic<std::uint32_t> back_edges{0};
    std::atomic<std::uint8_t> cooled{0};
};

struct Recorder {
    std::shared_ptr<Row> hold;
    Row* row = nullptr;
    // Issue #6026: argument/value profile row survives entry-budget cooling.
    Row* arg_row = nullptr;
    bool on = false;
    std::uint32_t backs = 0;
    std::uint32_t free_count = 0;
    std::uint32_t base[kMaxBlocks]{};
    std::uint32_t nblocks = 0;

    [[nodiscard]] std::uint32_t site(std::uint32_t block, std::uint32_t ii) const noexcept {
        if (!on || block >= nblocks)
            return kEmptyTarget;
        return base[block] + ii;
    }
};

struct EnterInfo {
    const void* key = nullptr;
    const char* name = nullptr;
    std::uint32_t name_len = 0;
    std::uint32_t free_count = 0;
    std::uint32_t arg_count = 0;
    std::uint32_t site_count = 0;
    std::uint64_t fingerprint = 0;
    std::uint32_t nblocks = 0;
    std::uint32_t bases[kMaxBlocks]{};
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

    struct Table {
        std::mutex mu;
        std::atomic<std::uint64_t> epoch{1};
        std::unordered_map<std::string, std::shared_ptr<Row>> rows;
    };

    // Multi-function enter cache. The old single slot remembered only
    // the last function, so a hot call loop that alternates between a
    // few defines (step -> collide -> road-height -> ...) missed on
    // every call and paid enter_slow's lock + string-key lookup each
    // time. The cache holds the last kEnterCacheSize distinct functions
    // per thread; a hit is a pointer-compare scan, no lock, no hash.
    // Slots are replaced round-robin. Every lookup is validated against
    // the table epoch, so a rebind/reset (epoch bump) invalidates all
    // slots at once; the table mutex keeps a replaced Row alive through
    // any concurrent scan. AURA_FEEDBACK_TLS_CACHE=0 restores the single
    // slot.
    inline constexpr std::uint32_t kEnterCacheSize = 16;

    struct TlsEntry {
        const void* key = nullptr;
        std::shared_ptr<Row> row;
        std::uint32_t bases[kMaxBlocks]{};
        std::uint32_t nblocks = 0;
        std::uint32_t free_count = 0;
        bool known_off = false;
    };

    struct Tls {
        // The active entry: enter publishes the callee here so
        // note_call_current / note_loop_edge keep reading the current
        // function, exactly as with the old single slot.
        TlsEntry* cur = nullptr;
        std::uint64_t epoch = 0;
        TlsEntry entries[kEnterCacheSize];
        std::uint32_t next = 0;
        std::uint32_t used = 0;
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
        static thread_local Tls t;
        return t;
    }

    inline std::uint32_t read_budget(::aura::config::Key env, std::uint32_t fallback) noexcept {
        const char* v = ::aura::config::raw(env);
        if (!v || !*v)
            return fallback;
        char* end = nullptr;
        long n = std::strtol(v, &end, 10);
        if (end == v || n <= 0 || n > 1000000)
            return fallback;
        return static_cast<std::uint32_t>(n);
    }

    // Issue #6026: P2 profile dimension switch (value state + target
    // metadata). Existing #4568 lattices remain as before when disabled.
    inline bool profile_enabled() noexcept {
        static const bool on = [] {
            const char* raw = ::aura::config::raw(::aura::config::Key::AURA_FEEDBACK_PROFILE);
            return !(raw != nullptr && raw[0] == '0');
        }();
        return on;
    }

    inline std::uint32_t back_edge_budget() noexcept {
        static const std::uint32_t v =
            read_budget(::aura::config::Key::AURA_FEEDBACK_BACK_EDGES, kDefaultBackEdges);
        return v;
    }

    inline std::uint32_t enter_cache_size() noexcept {
        static const std::uint32_t v = [] {
            const char* raw = ::aura::config::raw(::aura::config::Key::AURA_FEEDBACK_TLS_CACHE);
            if (raw && raw[0] == '0')
                return 1u;
            return kEnterCacheSize;
        }();
        return v;
    }

    // The cached entry for key, or nullptr. Epoch-checked: a stale
    // epoch means the table changed (rebind/reset) and every slot must
    // be re-entered through enter_slow.
    inline TlsEntry* cache_find(const void* key) noexcept {
        auto& tls = tls_slot();
        if (tls.epoch != table().epoch.load(std::memory_order_acquire))
            return nullptr;
        for (std::uint32_t i = 0; i < tls.used; ++i) {
            TlsEntry& e = tls.entries[i];
            if (e.key == key && e.row)
                return &e;
        }
        return nullptr;
    }

    inline std::uint32_t entry_budget() noexcept {
        static const std::uint32_t v =
            read_budget(::aura::config::Key::AURA_FEEDBACK_ENTRIES, kDefaultEntries);
        return v;
    }

    inline bool public_name(std::string_view n) noexcept {
        if (n.empty() || n == "__lambda__" || n == "__self_placeholder__" || n == "__top__")
            return false;
        if (n.starts_with("__lambda__"))
            return false;
        return true;
    }

    inline bool name_matches(std::string_view row, std::string_view q) noexcept {
        if (q.empty())
            return false;
        if (row == q)
            return true;
        return row.size() > q.size() && row.starts_with(q) && row[q.size()] == '#';
    }

    inline std::string map_key(const EnterInfo& in) {
        std::string_view n(in.name ? in.name : "", in.name_len);
        if (public_name(n))
            return std::string(n);
        std::array<char, 32> buf;
        std::snprintf(buf.data(), buf.size(), "#%lx",
                      static_cast<unsigned long>(aura::core::address_bits(in.key)));
        return std::string(buf.data());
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
        const std::uint8_t next = static_cast<std::uint8_t>(cur | obs);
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
        std::uint8_t v = cell.load(std::memory_order_relaxed);
        while (v < 255 &&
               !cell.compare_exchange_weak(v, static_cast<std::uint8_t>(v + 1),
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

    inline std::shared_ptr<Row> make_row(const EnterInfo& in, const std::string& key) {
        auto row = std::make_shared<Row>();
        std::string_view n(in.name ? in.name : "", in.name_len);
        row->name = public_name(n) ? std::string(n) : key;
        row->free_count = in.free_count;
        row->arg_count = in.arg_count;
        row->fingerprint = in.fingerprint;
        row->site_count = in.site_count > kMaxSites ? kMaxSites : in.site_count;
        if (row->site_count)
            row->sites = std::make_unique<Site[]>(row->site_count);
        return row;
    }

    inline void fill_rec(Recorder& r, TlsEntry& e) noexcept {
        r.hold = e.row;
        r.row = e.row.get();
        r.arg_row = r.row;
        r.free_count = e.free_count;
        r.nblocks = e.nblocks;
        for (std::uint32_t i = 0; i < e.nblocks && i < kMaxBlocks; ++i)
            r.base[i] = e.bases[i];
        const auto n = e.row->entries.fetch_add(1, std::memory_order_relaxed);
        const bool cooled = e.row->cooled.load(std::memory_order_relaxed) != 0;
        r.on = !cooled && n < entry_budget();
        if (!r.on)
            e.known_off = true;
    }

    inline void publish_tls(const EnterInfo& in, const std::shared_ptr<Row>& row) {
        auto& tls = tls_slot();
        const std::uint64_t ep = table().epoch.load(std::memory_order_acquire);
        // ep is read AFTER enter_slow released the table mutex, so it is
        // >= the epoch of the row just looked up. If it is newer than
        // this thread's cached epoch, every cached row (possibly this
        // one) predates a table change: drop them all and re-enter.
        TlsEntry* e = nullptr;
        if (tls.epoch == ep) {
            for (std::uint32_t i = 0; i < tls.used; ++i) {
                if (tls.entries[i].key == in.key) {
                    e = &tls.entries[i];
                    break;
                }
            }
        } else {
            // Table changed: every cached row may be stale. Drop them all.
            for (std::uint32_t i = 0; i < tls.used; ++i)
                tls.entries[i] = TlsEntry{};
            tls.used = 0;
            tls.next = 0;
            tls.epoch = ep;
        }
        if (!e) {
            const std::uint32_t cap = enter_cache_size();
            e = &tls.entries[tls.next];
            tls.next = (tls.next + 1) % cap;
            if (tls.used < cap)
                ++tls.used;
        }
        e->key = in.key;
        e->row = row;
        e->nblocks = in.nblocks;
        e->free_count = in.free_count;
        e->known_off = false;
        for (std::uint32_t i = 0; i < in.nblocks && i < kMaxBlocks; ++i)
            e->bases[i] = in.bases[i];
        tls.cur = e;
    }

    inline void drop_anonymous_over_cap(Table& t) {
        if (t.rows.size() <= 256)
            return;
        for (auto it = t.rows.begin(); it != t.rows.end();) {
            if (!it->first.empty() && it->first[0] == '#')
                it = t.rows.erase(it);
            else
                ++it;
        }
    }

} // namespace detail

inline bool known_off(const void* key) noexcept {
    detail::TlsEntry* e = detail::cache_find(key);
    return e && e->known_off;
}

inline bool fast_hit(const void* key) noexcept {
    return detail::cache_find(key) != nullptr;
}

inline Recorder enter_fast(const void* key) noexcept {
    Recorder r;
    detail::TlsEntry* e = detail::cache_find(key);
    if (!e)
        return r;
    detail::fill_rec(r, *e);
    if (!r.on)
        r.nblocks = 0;
    detail::tls_slot().cur = e;
    return r;
}

inline Recorder enter_slow(const EnterInfo& in) {
    Recorder r;
    auto& t = detail::table();
    std::shared_ptr<Row> row;
    {
        std::scoped_lock lock(t.mu);
        detail::drop_anonymous_over_cap(t);
        const std::string key = detail::map_key(in);
        auto it = t.rows.find(key);
        if (it == t.rows.end() || it->second->fingerprint != in.fingerprint ||
            it->second->site_count != (in.site_count > kMaxSites ? kMaxSites : in.site_count)) {
            row = detail::make_row(in, key);
            t.rows[key] = row;
            t.epoch.fetch_add(1, std::memory_order_release);
        } else {
            row = it->second;
        }
    }
    detail::publish_tls(in, row);
    detail::fill_rec(r, *detail::tls_slot().cur);
    if (!r.on)
        r.nblocks = 0;
    return r;
}

// Tree walker: one synthetic site per named closure. The key is the
// closure id (plus one, so id 0 is not a null key). Rebind mints a new
// id, so a cooled TLS slot does not hide the new body. Empty and
// anonymous names are not rows — query: looks them up by define name.
inline Recorder enter_named(const void* key, std::string_view name, std::uint32_t argc) {
    Recorder r;
    if (!key || !detail::public_name(name))
        return r;
    if (detail::TlsEntry* e = detail::cache_find(key); e != nullptr && e->known_off) {
        // Issue #6026: cooled rows still serve the cheap argument/value
        // profile without a second TLS cache scan in feedback_enter_call.
        r.arg_row = e->row.get();
        return r;
    }
    if (fast_hit(key)) {
        r = enter_fast(key);
        if (r.row)
            return r;
    }
    EnterInfo info;
    info.key = key;
    info.name = name.data();
    info.name_len = static_cast<std::uint32_t>(name.size());
    info.arg_count = argc;
    info.site_count = 1;
    info.fingerprint = 1;
    info.nblocks = 1;
    info.bases[0] = 0;
    return enter_slow(info);
}

// Issue #6026: argument/value profile survives entry-budget cooling so a
// cold function's parameter lattice still widens on a late type change.
inline Row* args_row(const void* key, std::string_view name, std::uint32_t argc) noexcept {
    if (!key || !detail::public_name(name))
        return nullptr;
    if (detail::TlsEntry* e = detail::cache_find(key))
        return e->row.get();
    EnterInfo info;
    info.key = key;
    info.name = name.data();
    info.name_len = static_cast<std::uint32_t>(name.size());
    info.arg_count = argc;
    info.site_count = 1;
    info.fingerprint = 1;
    info.nblocks = 1;
    info.bases[0] = 0;
    Recorder r = enter_slow(info);
    return r.row;
}

inline void note_arg_value(Row* row, std::uint32_t user, const ValueSample& sample) noexcept {
    if (!row || user >= kMaxUserArgs)
        return;
    for (;;) {
        std::uint8_t state = row->arg_val_state[user].load(std::memory_order_acquire);
        if (state == kValStateMulti)
            return;
        if (state == kValStateNone) {
            if (sample.kind == kValKindNone) {
                if (row->arg_val_state[user].compare_exchange_strong(state, kValStateMulti,
                                                                     std::memory_order_acq_rel,
                                                                     std::memory_order_acquire))
                    return;
                continue;
            }
            row->arg_val_kind[user].store(sample.kind, std::memory_order_relaxed);
            row->arg_val_word[user].store(sample.word, std::memory_order_relaxed);
            row->arg_val_len[user].store(sample.len, std::memory_order_relaxed);
            if (row->arg_val_state[user].compare_exchange_strong(
                    state, kValStateSingle, std::memory_order_release, std::memory_order_acquire))
                return;
            continue;
        }
        if (sample.kind == kValKindNone ||
            row->arg_val_kind[user].load(std::memory_order_acquire) != sample.kind ||
            row->arg_val_word[user].load(std::memory_order_acquire) != sample.word ||
            row->arg_val_len[user].load(std::memory_order_acquire) != sample.len) {
            if (row->arg_val_state[user].compare_exchange_strong(
                    state, kValStateMulti, std::memory_order_acq_rel, std::memory_order_acquire))
                return;
            continue;
        }
        return;
    }
}

inline void note_user_arg(Row* row, std::uint32_t arg_index, std::uint32_t free_count,
                          std::uint8_t lat, const ValueSample* sample) noexcept {
    if (!row || arg_index < free_count)
        return;
    const std::uint32_t user = arg_index - free_count;
    if (user >= kMaxUserArgs)
        return;
    const std::uint8_t cur = row->arg_lat[user].load(std::memory_order_relaxed);
    if (!detail::lat_terminal(cur) && lat != kNone)
        detail::join_atomic(row->arg_lat[user], lat);
    if (!sample)
        return;
    // Value state is an independent monotone machine: bool/symbol/short-string
    // samples arrive with lat=kOther and must still be observable.
    note_arg_value(row, user, *sample);
}

inline void note_arg_profile(Row* row, std::uint32_t arg_index, std::uint32_t free_count,
                             std::uint8_t lat, const ValueSample* sample = nullptr) noexcept {
    note_user_arg(row, arg_index, free_count, lat, sample);
}

inline void note_arg(Row* row, std::uint32_t site, std::uint32_t arg_index,
                     std::uint32_t free_count, std::uint8_t lat,
                     const ValueSample* sample = nullptr) noexcept {
    if (!row)
        return;
    if (site < row->site_count && row->sites &&
        !detail::lat_terminal(row->sites[site].lattice.load(std::memory_order_relaxed))) {
        Site& s = row->sites[site];
        s.kind.store(kKindArg, std::memory_order_relaxed);
        detail::join_atomic(s.lattice, lat);
    }
    note_user_arg(row, arg_index, free_count, lat, sample);
}

inline void note_arith(Row* row, std::uint32_t site, std::uint8_t la, std::uint8_t lb,
                       bool overflow) noexcept {
    if (!row || site >= row->site_count || !row->sites)
        return;
    Site& s = row->sites[site];
    if (overflow)
        s.overflow.store(1, std::memory_order_relaxed);
    if (detail::lat_terminal(s.lattice.load(std::memory_order_relaxed)))
        return;
    s.kind.store(kKindArith, std::memory_order_relaxed);
    detail::join_atomic(s.lattice, detail::joined(la, lb));
}

inline void note_cmp(Row* row, std::uint32_t site, std::uint8_t la, std::uint8_t lb) noexcept {
    note_arith(row, site, la, lb, false);
    if (row && site < row->site_count && row->sites &&
        !detail::lat_terminal(row->sites[site].lattice.load(std::memory_order_relaxed)))
        row->sites[site].kind.store(kKindCmp, std::memory_order_relaxed);
}

inline void note_branch(Row* row, std::uint32_t site, bool taken) noexcept {
    if (!row || site >= row->site_count || !row->sites)
        return;
    Site& s = row->sites[site];
    s.kind.store(kKindBranch, std::memory_order_relaxed);
    detail::bump_sat(taken ? s.taken : s.not_taken);
}

inline void note_back(Recorder& fb) noexcept {
    if (!fb.on || !fb.row)
        return;
    fb.row->back_edges.fetch_add(1, std::memory_order_relaxed);
    if (++fb.backs >= detail::back_edge_budget()) {
        fb.on = false;
        fb.row->cooled.store(1, std::memory_order_relaxed);
    }
}

inline void note_call_target(Row* row, std::uint32_t site, const CallTarget& target) noexcept {
    if (!row || site >= row->site_count || !row->sites || target.id == kEmptyTarget)
        return;
    Site& s = row->sites[site];
    if (s.mega.load(std::memory_order_relaxed))
        return;
    s.kind.store(kKindCall, std::memory_order_relaxed);
    for (int spin = 0; spin < 8; ++spin) {
        bool placed = false;
        for (int i = 0; i < 4; ++i) {
            std::uint32_t cur = s.target[i].load(std::memory_order_relaxed);
            if (cur == target.id)
                return;
            if (cur != kEmptyTarget)
                continue;
            s.target_source_id[i].store(target.unit.source_id, std::memory_order_relaxed);
            s.target_define_sym[i].store(target.unit.define_sym, std::memory_order_relaxed);
            s.target_source_node[i].store(target.unit.source_node, std::memory_order_relaxed);
            s.target_body_id[i].store(target.unit.body_id, std::memory_order_relaxed);
            s.target_define_version[i].store(target.define_version, std::memory_order_relaxed);
            s.target_version_cell[i].store(reinterpret_cast<std::uintptr_t>(target.version_cell),
                                           std::memory_order_relaxed);
            if (s.target[i].compare_exchange_weak(cur, target.id, std::memory_order_release,
                                                  std::memory_order_relaxed)) {
                s.ntargets.fetch_add(1, std::memory_order_relaxed);
                placed = true;
                break;
            }
        }
        if (placed)
            return;
        bool full = true;
        for (int i = 0; i < 4; ++i) {
            const std::uint32_t cur = s.target[i].load(std::memory_order_acquire);
            if (cur == target.id)
                return;
            if (cur == kEmptyTarget)
                full = false;
        }
        if (full) {
            s.mega.store(1, std::memory_order_relaxed);
            return;
        }
    }
}

inline void note_call(Row* row, std::uint32_t site, std::uint32_t target_id) noexcept {
    CallTarget target;
    target.id = target_id;
    note_call_target(row, site, target);
}

// Caller row, before enter_named overwrites TLS. One site is enough
// for the polymorphic query (two targets, or the megamorphic bit).
inline bool caller_recording() noexcept {
    auto& tls = detail::tls_slot();
    detail::TlsEntry* e = tls.cur;
    if (!e || !e->row || e->known_off)
        return false;
    if (tls.epoch != detail::table().epoch.load(std::memory_order_acquire))
        return false;
    return !e->row->cooled.load(std::memory_order_relaxed);
}

inline void note_call_current(const CallTarget& target) noexcept {
    auto& tls = detail::tls_slot();
    detail::TlsEntry* e = tls.cur;
    if (!e || !e->row || e->known_off)
        return;
    if (tls.epoch != detail::table().epoch.load(std::memory_order_acquire))
        return;
    if (e->row->cooled.load(std::memory_order_relaxed)) {
        e->known_off = true;
        return;
    }
    note_call_target(e->row.get(), 0, target);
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
    auto& tls = detail::tls_slot();
    detail::TlsEntry* e = tls.cur;
    if (!e || !e->row || e->known_off)
        return;
    if (tls.epoch != detail::table().epoch.load(std::memory_order_acquire))
        return;
    if (e->row->cooled.load(std::memory_order_relaxed)) {
        e->known_off = true;
        return;
    }
    const auto n = e->row->back_edges.fetch_add(1, std::memory_order_relaxed) + 1;
    if (n >= detail::back_edge_budget()) {
        e->row->cooled.store(1, std::memory_order_relaxed);
        e->known_off = true;
    }
}

inline void note_recv(Row* row, std::uint32_t site, std::uint8_t kind, std::uint8_t recv) noexcept {
    if (!row || site >= row->site_count || !row->sites)
        return;
    Site& s = row->sites[site];
    s.kind.store(kind, std::memory_order_relaxed);
    std::uint8_t cur = s.overflow.load(std::memory_order_relaxed);
    if (cur == 0) {
        s.overflow.compare_exchange_strong(cur, recv, std::memory_order_relaxed,
                                           std::memory_order_relaxed);
        return;
    }
    if (cur != recv)
        s.overflow.store(kRecvOther, std::memory_order_relaxed);
}

inline void reset_name(std::string_view name) {
    if (name.empty())
        return;
    auto& t = detail::table();
    std::scoped_lock lock(t.mu);
    bool dropped = false;
    for (auto it = t.rows.begin(); it != t.rows.end();) {
        if (detail::name_matches(it->first, name) || detail::name_matches(it->second->name, name)) {
            it = t.rows.erase(it);
            dropped = true;
        } else {
            ++it;
        }
    }
    if (dropped)
        t.epoch.fetch_add(1, std::memory_order_release);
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
    std::uint8_t arg_lat[kMaxUserArgs]{};
    ArgValueSnapshot arg_val[kMaxUserArgs]{};
    std::uint32_t entries = 0;
    std::uint32_t back_edges = 0;
    std::uint32_t site_count = 0;
    std::uint8_t cooled = 0;
    std::vector<TargetSnapshot> targets;
};

inline std::shared_ptr<Row> find_row(std::string_view name) {
    if (name.empty())
        return nullptr;
    auto& t = detail::table();
    std::scoped_lock lock(t.mu);
    auto it = t.rows.find(std::string(name));
    if (it != t.rows.end())
        return it->second;
    for (auto& [k, row] : t.rows) {
        if (detail::name_matches(k, name) || (row && detail::name_matches(row->name, name)))
            return row;
    }
    return nullptr;
}

inline std::vector<RowSnapshot> snapshot_all() {
    std::vector<std::shared_ptr<Row>> rows;
    {
        auto& t = detail::table();
        std::scoped_lock lock(t.mu);
        rows.reserve(t.rows.size());
        for (auto& [k, row] : t.rows) {
            (void)k;
            if (row)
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
        for (std::uint32_t i = 0; i < kMaxUserArgs; ++i) {
            snap.arg_lat[i] = row->arg_lat[i].load(std::memory_order_relaxed);
            snap.arg_val[i].state = row->arg_val_state[i].load(std::memory_order_acquire);
            snap.arg_val[i].kind = row->arg_val_kind[i].load(std::memory_order_acquire);
            snap.arg_val[i].word = row->arg_val_word[i].load(std::memory_order_acquire);
            snap.arg_val[i].len = row->arg_val_len[i].load(std::memory_order_acquire);
        }
        if (row->sites) {
            for (std::uint32_t si = 0; si < row->site_count; ++si) {
                Site& site = row->sites[si];
                for (int i = 0; i < 4; ++i) {
                    const std::uint32_t id = site.target[i].load(std::memory_order_acquire);
                    if (id == kEmptyTarget)
                        continue;
                    TargetSnapshot t;
                    t.id = id;
                    t.unit.source_id = site.target_source_id[i].load(std::memory_order_acquire);
                    t.unit.define_sym = site.target_define_sym[i].load(std::memory_order_acquire);
                    t.unit.source_node = site.target_source_node[i].load(std::memory_order_acquire);
                    t.unit.body_id = site.target_body_id[i].load(std::memory_order_acquire);
                    t.define_version =
                        site.target_define_version[i].load(std::memory_order_acquire);
                    const auto* cell = reinterpret_cast<const std::atomic<std::uint64_t>*>(
                        site.target_version_cell[i].load(std::memory_order_acquire));
                    if (cell != nullptr) {
                        t.current_version = cell->load(std::memory_order_acquire);
                        t.stale = t.current_version != t.define_version;
                    }
                    snap.targets.push_back(t);
                }
            }
        }
        out.push_back(std::move(snap));
    }
    std::sort(out.begin(), out.end(),
              [](const RowSnapshot& a, const RowSnapshot& b) { return a.name < b.name; });
    return out;
}

inline std::string value_word(const RowSnapshot& row, std::uint32_t i) {
    const auto& v = row.arg_val[i];
    if (v.state == kValStateNone)
        return "none";
    if (v.state == kValStateMulti)
        return "multi";
    switch (v.kind) {
        case kValKindFixnum: {
            const auto n = static_cast<std::int64_t>(v.word) >> aura::compiler::types::kFixnumShift;
            return std::to_string(n);
        }
        case kValKindBool:
            if (v.word == static_cast<std::uint64_t>(aura::compiler::types::kSpecialTrue))
                return "#t";
            if (v.word == static_cast<std::uint64_t>(aura::compiler::types::kSpecialFalse))
                return "#f";
            return "bool";
        case kValKindSymbol:
            return "sym#" + std::to_string(v.word);
        case kValKindShortString:
            return "str#" + std::to_string(v.len) + ":" + std::to_string(v.word);
        default:
            return "none";
    }
}

inline std::string value_word(const Row& row, std::uint32_t i) {
    RowSnapshot snap;
    snap.arg_val[i].state = row.arg_val_state[i].load(std::memory_order_acquire);
    snap.arg_val[i].kind = row.arg_val_kind[i].load(std::memory_order_acquire);
    snap.arg_val[i].word = row.arg_val_word[i].load(std::memory_order_acquire);
    snap.arg_val[i].len = row.arg_val_len[i].load(std::memory_order_acquire);
    return value_word(snap, i);
}

inline std::string render(std::string_view name) {
    std::vector<std::shared_ptr<Row>> hits;
    {
        auto& t = detail::table();
        std::scoped_lock lock(t.mu);
        for (auto& [k, row] : t.rows) {
            if (!row)
                continue;
            if (detail::name_matches(k, name) || detail::name_matches(row->name, name))
                hits.push_back(row);
        }
    }
    std::string out;
    out.reserve(256);
    const auto bb = detail::back_edge_budget();
    const auto eb = detail::entry_budget();
    if (hits.empty()) {
        out += "fn=";
        out.append(name);
        out += " entries=0 back-edges=0 cooled=0 budget-back=";
        out += std::to_string(bb);
        out += " budget-entry=";
        out += std::to_string(eb);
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
        out += row->cooled.load(std::memory_order_relaxed) ? "1" : "0";
        out += " budget-back=";
        out += std::to_string(bb);
        out += " budget-entry=";
        out += std::to_string(eb);
        out += " sites=";
        out += std::to_string(row->site_count);
        out += "\n";
        const std::uint32_t nargs = row->arg_count == 0 ? 1 : row->arg_count;
        const std::uint32_t shown = nargs < kMaxUserArgs ? nargs : kMaxUserArgs;
        for (std::uint32_t i = 0; i < shown; ++i) {
            out += "arg";
            out += std::to_string(i);
            out += "=";
            out += detail::lat_word(row->arg_lat[i].load(std::memory_order_relaxed));
            out += "\narg";
            out += std::to_string(i);
            out += "-value=";
            out += value_word(*row, i);
            out += "\n";
        }
        std::vector<std::uint32_t> targets;
        bool mega = false;
        if (row->sites) {
            for (std::uint32_t s = 0; s < row->site_count; ++s) {
                Site& site = row->sites[s];
                if (site.kind.load(std::memory_order_relaxed) != kKindCall)
                    continue;
                if (site.mega.load(std::memory_order_relaxed))
                    mega = true;
                for (int i = 0; i < 4; ++i) {
                    const auto id = site.target[i].load(std::memory_order_relaxed);
                    if (id != kEmptyTarget)
                        targets.push_back(id);
                }
            }
        }
        std::sort(targets.begin(), targets.end());
        targets.erase(std::unique(targets.begin(), targets.end()), targets.end());
        out += "call-targets=";
        for (std::size_t i = 0; i < targets.size(); ++i) {
            if (i)
                out += ",";
            out += std::to_string(targets[i]);
        }
        out += "\nmegamorphic=";
        out += mega ? "1" : "0";
        bool any_stale = false;
        std::string versions;
        if (row->sites) {
            for (std::uint32_t s = 0; s < row->site_count; ++s) {
                Site& site = row->sites[s];
                if (site.kind.load(std::memory_order_relaxed) != kKindCall)
                    continue;
                for (int i = 0; i < 4; ++i) {
                    const auto id = site.target[i].load(std::memory_order_acquire);
                    if (id == kEmptyTarget)
                        continue;
                    const auto ver = site.target_define_version[i].load(std::memory_order_acquire);
                    const auto* cell = reinterpret_cast<const std::atomic<std::uint64_t>*>(
                        site.target_version_cell[i].load(std::memory_order_acquire));
                    const bool stale =
                        cell != nullptr && cell->load(std::memory_order_acquire) != ver;
                    any_stale = any_stale || stale;
                    if (!versions.empty())
                        versions += ",";
                    versions += std::to_string(id) + ":" + std::to_string(ver) + (stale ? "!" : "");
                }
            }
        }
        out += "\ncall-target-versions=";
        out += versions;
        out += "\ncall-target-stale=";
        out += any_stale ? "1" : "0";
        out += "\n";
    }
    return out;
}

// Issue #6026: stable byte serialization of the profile summary (P12 cache
// key foundation). Version counters are snapshots, never live pointers.
inline std::string serialize_all() {
    const auto rows = snapshot_all();
    std::string out;
    auto put32 = [&](std::uint32_t v) {
        for (int i = 0; i < 4; ++i)
            out.push_back(static_cast<char>((v >> (i * 8)) & 0xFFu));
    };
    auto put64 = [&](std::uint64_t v) {
        for (int i = 0; i < 8; ++i)
            out.push_back(static_cast<char>((v >> (i * 8)) & 0xFFu));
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
        for (std::uint32_t i = 0; i < kMaxUserArgs; ++i) {
            out.push_back(static_cast<char>(row.arg_lat[i]));
            out.push_back(static_cast<char>(row.arg_val[i].state));
            out.push_back(static_cast<char>(row.arg_val[i].kind));
            put64(row.arg_val[i].word);
            out.push_back(static_cast<char>(row.arg_val[i].len & 0xFFu));
            out.push_back(static_cast<char>((row.arg_val[i].len >> 8) & 0xFFu));
        }
        put32(static_cast<std::uint32_t>(row.targets.size()));
        for (const auto& t : row.targets) {
            put32(t.id);
            put64(t.unit.source_id);
            put32(t.unit.define_sym);
            put32(t.unit.source_node);
            put32(t.unit.body_id);
            put64(t.define_version);
        }
    }
    return out;
}

// Fills JIT shape codes for monomorphic user arguments. Macro-origin
// functions stay generic (#1610). An Other arg refuses the map.
// Empty feedback returns false (no synthetic kJitShapeInt seed).
inline bool shape_map_from_feedback(std::string_view fn_name, std::uint8_t source_marker,
                                    std::uint32_t local_count, const ArgSlot* args,
                                    std::uint32_t nargs, std::vector<std::uint8_t>& storage) {
    storage.clear();
    if (source_marker == 1 || fn_name.empty() || !args || nargs == 0)
        return false;
    std::shared_ptr<Row> row;
    {
        auto& t = detail::table();
        std::scoped_lock lock(t.mu);
        auto it = t.rows.find(std::string(fn_name));
        if (it == t.rows.end()) {
            for (auto& [k, cand] : t.rows) {
                if (detail::name_matches(k, fn_name) ||
                    (cand && detail::name_matches(cand->name, fn_name))) {
                    row = cand;
                    break;
                }
            }
        } else {
            row = it->second;
        }
    }
    if (!row)
        return false;
    storage.assign(local_count, 0);
    bool any = false;
    for (std::uint32_t i = 0; i < nargs; ++i) {
        const auto idx = args[i].arg_index;
        if (idx < row->free_count)
            continue;
        const std::uint32_t user = idx - row->free_count;
        if (user >= kMaxUserArgs)
            continue;
        const auto lat = row->arg_lat[user].load(std::memory_order_relaxed);
        if (detail::lat_terminal(lat)) {
            storage.clear();
            return false;
        }
        if (lat != kFixnum && lat != kFloat)
            continue;
        if (args[i].dest >= local_count)
            continue;
        storage[args[i].dest] = lat == kFixnum ? kJitInt : kJitFloat;
        any = true;
    }
    if (!any)
        storage.clear();
    return any;
}

} // namespace aura::compiler::feedback

#endif
