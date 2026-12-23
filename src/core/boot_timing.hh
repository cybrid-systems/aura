#include "core/scale_constants.hh"
// boot_timing.hh — Issue #6099 (v0.3.12 I1): exclusive module phase timing
// and process-wide boot timeline accounting.
//
// When AURA_MOD_TIMING=1 (or AURA_MOD_TIMING_JSON=1) is set, tracks:
//  1. A thread-local require/load stack so nested module loads and nested
//     require injections are subtracted from the parent module's inclusive
//     eval time, producing exact exclusive eval_self.
//  2. Process-wide boot anchors (process_entry, evaluator_ready,
//     sandbox_ready, first_require, last_module_publish, entry_eval_start,
//     entry_eval_end, first_listen) and an exclusive phase breakdown emitted
//     as [boot-timeline] on first tcp-listen and/or process exit.
//  3. Optional machine-readable JSON lines (AURA_MOD_TIMING_JSON=1).
//
// When both flags are off, every hook reduces to one snapshot flag check with
// zero heap allocation or clock read.

#ifndef AURA_CORE_BOOT_TIMING_HH
#define AURA_CORE_BOOT_TIMING_HH

#include "core/runtime_config.hh"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <iostream>
#include <print>
#include <string>
#include <string_view>
#include <vector>

namespace aura::boot_timing {

inline bool json_enabled() noexcept {
    return ::aura::config::flag(::aura::config::Key::AURA_MOD_TIMING_JSON);
}

inline bool text_enabled() noexcept {
    return ::aura::config::flag(::aura::config::Key::AURA_MOD_TIMING);
}

inline bool enabled() noexcept {
    return text_enabled() || json_enabled();
}

inline std::int64_t steady_now_ns() noexcept {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

struct ModuleFrame {
    std::string path;
    std::int64_t start_ns = 0;
    std::int64_t child_total_us = 0;
    std::int64_t child_inject_us = 0;
    std::uint32_t nested_count = 0;
    bool ir_cache_hit = false;
    bool ir_cache_recorded = false;
};

struct ProcessState {
    std::atomic<std::int64_t> process_entry_ns{0};
    std::atomic<std::int64_t> evaluator_ready_ns{0};
    std::atomic<std::int64_t> sandbox_ready_ns{0};
    std::atomic<std::int64_t> first_require_ns{0};
    std::atomic<std::int64_t> last_module_publish_ns{0};
    std::atomic<std::int64_t> entry_eval_start_ns{0};
    std::atomic<std::int64_t> entry_eval_end_ns{0};
    std::atomic<std::int64_t> first_listen_ns{0};

    std::atomic<std::int64_t> pre_entry_top_mod_us{0};
    std::atomic<std::int64_t> pre_entry_top_inj_us{0};

    std::atomic<std::int64_t> mod_count{0};
    std::atomic<std::int64_t> cache_hits{0};
    std::atomic<std::int64_t> cache_misses{0};

    std::atomic<std::int64_t> sum_read_us{0};
    std::atomic<std::int64_t> sum_parse_us{0};
    std::atomic<std::int64_t> sum_expand_us{0};
    std::atomic<std::int64_t> sum_eval_self_us{0};
    std::atomic<std::int64_t> sum_seal_us{0};
    std::atomic<std::int64_t> sum_ir_us{0};
    std::atomic<std::int64_t> sum_publish_us{0};

    std::atomic<std::int64_t> sum_inject_us{0};
    std::atomic<std::int64_t> sum_inject_binds{0};
    std::atomic<std::int64_t> sum_inject_views{0};
    std::atomic<std::int64_t> sum_inject_shadows{0};
    std::atomic<std::int64_t> inject_calls{0};

    std::atomic<std::int64_t> top_level_mod_total_us{0};
    std::atomic<std::int64_t> top_level_inject_us{0};

    std::atomic<bool> listen_emitted{false};
    std::atomic<bool> exit_emitted{false};
};

inline ProcessState& state() noexcept {
    static ProcessState s;
    return s;
}

inline std::vector<ModuleFrame>& tls_stack() noexcept {
    static thread_local std::vector<ModuleFrame> stack;
    return stack;
}

inline std::string json_escape(std::string_view s) {
    std::string out;
    out.reserve(s.size() + 8);
    for (const char c : s) {
        switch (c) {
            case '"':
                out += "\\\"";
                break;
            case '\\':
                out += "\\\\";
                break;
            case '\n':
                out += "\\n";
                break;
            case '\r':
                out += "\\r";
                break;
            case '\t':
                out += "\\t";
                break;
            default: {
                const auto uc = static_cast<unsigned char>(c);
                if (uc < 0x20U) {
                    char buf[8];
                    std::snprintf(buf, sizeof(buf), "\\u%04x", static_cast<unsigned int>(uc));
                    out += buf;
                } else {
                    out.push_back(c);
                }
                break;
            }
        }
    }
    return out;
}

inline void record_first(std::atomic<std::int64_t>& slot, std::int64_t now_ns) noexcept {
    std::int64_t expected = 0;
    (void)slot.compare_exchange_strong(expected, now_ns, std::memory_order_relaxed);
}

inline void mark_process_entry() noexcept {
    if (!enabled())
        return;
    record_first(state().process_entry_ns, steady_now_ns());
}

inline void mark_evaluator_ready() noexcept {
    if (!enabled())
        return;
    record_first(state().evaluator_ready_ns, steady_now_ns());
}

inline void mark_sandbox_ready() noexcept {
    if (!enabled())
        return;
    record_first(state().sandbox_ready_ns, steady_now_ns());
}

inline void mark_entry_eval_start() noexcept {
    if (!enabled())
        return;
    auto& s = state();
    s.pre_entry_top_mod_us.store(s.top_level_mod_total_us.load(std::memory_order_relaxed),
                                 std::memory_order_relaxed);
    s.pre_entry_top_inj_us.store(s.top_level_inject_us.load(std::memory_order_relaxed),
                                 std::memory_order_relaxed);
    record_first(s.entry_eval_start_ns, steady_now_ns());
}

inline void mark_entry_eval_end() noexcept {
    if (!enabled())
        return;
    state().entry_eval_end_ns.store(steady_now_ns(), std::memory_order_relaxed);
}

inline void record_ir_cache_hit(bool hit) noexcept {
    if (!enabled())
        return;
    auto& st = tls_stack();
    if (!st.empty()) {
        st.back().ir_cache_hit = hit;
        st.back().ir_cache_recorded = true;
    }
}

inline void record_inject(std::string_view target_path, std::size_t binds, std::int64_t inject_us,
                          bool has_prefix, std::size_t views = 0, std::size_t shadows = 0) {
    if (!enabled())
        return;
    auto& s = state();
    auto& st = tls_stack();
    const std::string_view caller =
        st.empty() ? std::string_view("<entry>") : std::string_view(st.back().path);
    if (!st.empty()) {
        st.back().child_inject_us += inject_us;
    } else {
        s.top_level_inject_us.fetch_add(inject_us, std::memory_order_relaxed);
    }
    s.sum_inject_us.fetch_add(inject_us, std::memory_order_relaxed);
    s.sum_inject_binds.fetch_add(static_cast<std::int64_t>(binds), std::memory_order_relaxed);
    s.sum_inject_views.fetch_add(static_cast<std::int64_t>(views), std::memory_order_relaxed);
    s.sum_inject_shadows.fetch_add(static_cast<std::int64_t>(shadows), std::memory_order_relaxed);
    s.inject_calls.fetch_add(1, std::memory_order_relaxed);

    const std::string_view mode = has_prefix ? std::string_view("prefix") : std::string_view("all");
    if (text_enabled()) {
        std::println(std::cerr,
                     "[inj-timing] {} binds={} views={} shadows={} inject={}us caller={} mode={}",
                     target_path, binds, views, shadows, inject_us, caller, mode);
    }
    if (json_enabled()) {
        std::println(std::cerr,
                     "{{\"type\":\"inj-timing\",\"path\":\"{}\",\"binds\":{},\"views\":{},"
                     "\"shadows\":{},\"inject_us\":{},\"caller\":\"{}\",\"mode\":\"{}\"}}",
                     json_escape(target_path), binds, views, shadows, inject_us,
                     json_escape(caller), mode);
    }
}

inline void emit_boot_timeline(std::string_view phase) {
    if (!enabled())
        return;
    auto& s = state();
    const std::int64_t entry_ns = s.process_entry_ns.load(std::memory_order_relaxed);
    if (entry_ns <= 0)
        return;

    const std::int64_t now_ns = steady_now_ns();
    const auto rel_us = [&](std::int64_t ts_ns) noexcept -> std::int64_t {
        if (ts_ns <= 0 || ts_ns < entry_ns)
            return -1;
        return (ts_ns - entry_ns) / ::aura::scale::kThousand;
    };

    const std::int64_t total_wall_us =
        std::max<std::int64_t>(0, (now_ns - entry_ns) / ::aura::scale::kThousand);
    const std::int64_t eval_ready_ns = s.evaluator_ready_ns.load(std::memory_order_relaxed);
    const std::int64_t sb_ready_ns = s.sandbox_ready_ns.load(std::memory_order_relaxed);
    const std::int64_t first_req_ns = s.first_require_ns.load(std::memory_order_relaxed);
    const std::int64_t last_pub_ns = s.last_module_publish_ns.load(std::memory_order_relaxed);
    const std::int64_t entry_start_ns = s.entry_eval_start_ns.load(std::memory_order_relaxed);
    const std::int64_t entry_end_ns = s.entry_eval_end_ns.load(std::memory_order_relaxed);
    const std::int64_t listen_ns = s.first_listen_ns.load(std::memory_order_relaxed);

    const std::int64_t boot_end_ns = sb_ready_ns > 0 ? sb_ready_ns : eval_ready_ns;
    const std::int64_t boot_init_us =
        boot_end_ns > entry_ns ? (boot_end_ns - entry_ns) / ::aura::scale::kThousand : 0;

    const std::int64_t pre_top_mod = s.pre_entry_top_mod_us.load(std::memory_order_relaxed);
    const std::int64_t pre_top_inj = s.pre_entry_top_inj_us.load(std::memory_order_relaxed);
    const std::int64_t cur_top_mod = s.top_level_mod_total_us.load(std::memory_order_relaxed);
    const std::int64_t cur_top_inj = s.top_level_inject_us.load(std::memory_order_relaxed);

    std::int64_t entry_prep_us = 0;
    if (entry_start_ns > 0 && boot_end_ns > 0 && entry_start_ns >= boot_end_ns) {
        const std::int64_t prep_incl_us = (entry_start_ns - boot_end_ns) / ::aura::scale::kThousand;
        entry_prep_us = std::max<std::int64_t>(0, prep_incl_us - pre_top_mod - pre_top_inj);
    }

    std::int64_t entry_eval_self_us = 0;
    if (entry_start_ns > 0) {
        const std::int64_t end_ref_ns =
            (entry_end_ns > 0 && entry_end_ns >= entry_start_ns && phase == "exit") ? entry_end_ns
                                                                                    : now_ns;
        const std::int64_t entry_incl_us =
            std::max<std::int64_t>(0, (end_ref_ns - entry_start_ns) / ::aura::scale::kThousand);
        const std::int64_t entry_top_mod = std::max<std::int64_t>(0, cur_top_mod - pre_top_mod);
        const std::int64_t entry_top_inj = std::max<std::int64_t>(0, cur_top_inj - pre_top_inj);
        entry_eval_self_us =
            std::max<std::int64_t>(0, entry_incl_us - entry_top_mod - entry_top_inj);
    }

    const std::int64_t sum_read = s.sum_read_us.load(std::memory_order_relaxed);
    const std::int64_t sum_parse = s.sum_parse_us.load(std::memory_order_relaxed);
    const std::int64_t sum_expand = s.sum_expand_us.load(std::memory_order_relaxed);
    const std::int64_t sum_eval_self = s.sum_eval_self_us.load(std::memory_order_relaxed);
    const std::int64_t sum_seal = s.sum_seal_us.load(std::memory_order_relaxed);
    const std::int64_t sum_ir = s.sum_ir_us.load(std::memory_order_relaxed);
    const std::int64_t sum_publish = s.sum_publish_us.load(std::memory_order_relaxed);
    const std::int64_t sum_inject = s.sum_inject_us.load(std::memory_order_relaxed);

    std::int64_t shutdown_us = 0;
    if (phase == "exit" && entry_end_ns > 0 && now_ns >= entry_end_ns) {
        shutdown_us = (now_ns - entry_end_ns) / ::aura::scale::kThousand;
    }

    const std::int64_t mod_phases_us =
        sum_read + sum_parse + sum_expand + sum_eval_self + sum_seal + sum_ir + sum_publish;
    const std::int64_t attributed_us = boot_init_us + entry_prep_us + mod_phases_us + sum_inject +
                                       entry_eval_self_us + shutdown_us;
    const std::int64_t unaccounted_us = total_wall_us - attributed_us;
    const double error_pct = total_wall_us > 0
                                 ? (100.0 * std::abs(static_cast<double>(unaccounted_us)) /
                                    static_cast<double>(total_wall_us))
                                 : 0.0;

    const std::int64_t mods = s.mod_count.load(std::memory_order_relaxed);
    const std::int64_t hits = s.cache_hits.load(std::memory_order_relaxed);
    const std::int64_t misses = s.cache_misses.load(std::memory_order_relaxed);
    const std::int64_t inj_calls = s.inject_calls.load(std::memory_order_relaxed);
    const std::int64_t inj_binds = s.sum_inject_binds.load(std::memory_order_relaxed);

    if (text_enabled()) {
        std::println(
            std::cerr,
            "[boot-timeline] phase={} total_wall={}us boot_init={}us entry_prep={}us "
            "mod_read={}us mod_parse={}us mod_expand={}us mod_eval_self={}us mod_seal={}us "
            "mod_ir={}us mod_publish={}us mod_inject={}us entry_eval_self={}us "
            "shutdown={}us unaccounted={}us error_pct={:.2f}% mods={} cache_hit={} cache_miss={} "
            "inj_calls={} inj_binds={} t_eval_ready={}us t_sandbox={}us t_first_req={}us "
            "t_last_mod={}us t_entry_start={}us t_entry_end={}us t_listen={}us",
            phase, total_wall_us, boot_init_us, entry_prep_us, sum_read, sum_parse, sum_expand,
            sum_eval_self, sum_seal, sum_ir, sum_publish, sum_inject, entry_eval_self_us,
            shutdown_us, unaccounted_us, error_pct, mods, hits, misses, inj_calls, inj_binds,
            rel_us(eval_ready_ns), rel_us(sb_ready_ns), rel_us(first_req_ns), rel_us(last_pub_ns),
            rel_us(entry_start_ns), rel_us(entry_end_ns), rel_us(listen_ns));
    }
    if (json_enabled()) {
        std::println(
            std::cerr,
            "{{\"type\":\"boot-timeline\",\"phase\":\"{}\",\"total_wall_us\":{},\"boot_init_us\":{}"
            ",\"entry_prep_us\":{},\"mod_read_us\":{},\"mod_parse_us\":{},\"mod_expand_us\":{},"
            "\"mod_eval_self_us\":{},\"mod_seal_us\":{},\"mod_ir_us\":{},\"mod_publish_us\":{},"
            "\"mod_inject_us\":{},\"entry_eval_self_us\":{},\"shutdown_us\":{},\"unaccounted_us\":{"
            "},\"error_pct\":{:."
            "2f},\"mods\":{},\"cache_hit\":{},\"cache_miss\":{},\"inj_calls\":{},\"inj_binds\":{},"
            "\"t_eval_ready_us\":{},\"t_sandbox_us\":{},\"t_first_req_us\":{},\"t_last_mod_us\":{},"
            "\"t_entry_start_us\":{},\"t_entry_end_us\":{},\"t_listen_us\":{}}}",
            json_escape(phase), total_wall_us, boot_init_us, entry_prep_us, sum_read, sum_parse,
            sum_expand, sum_eval_self, sum_seal, sum_ir, sum_publish, sum_inject,
            entry_eval_self_us, shutdown_us, unaccounted_us, error_pct, mods, hits, misses,
            inj_calls, inj_binds, rel_us(eval_ready_ns), rel_us(sb_ready_ns), rel_us(first_req_ns),
            rel_us(last_pub_ns), rel_us(entry_start_ns), rel_us(entry_end_ns), rel_us(listen_ns));
    }
}

inline void mark_first_listen() {
    if (!enabled())
        return;
    auto& s = state();
    record_first(s.first_listen_ns, steady_now_ns());
    bool expected = false;
    if (s.listen_emitted.compare_exchange_strong(expected, true, std::memory_order_relaxed)) {
        emit_boot_timeline("listen");
    }
}

inline void emit_exit_timeline_once() {
    if (!enabled())
        return;
    auto& s = state();
    bool expected = false;
    if (s.exit_emitted.compare_exchange_strong(expected, true, std::memory_order_relaxed)) {
        emit_boot_timeline("exit");
    }
}

class ModuleScope {
public:
    ModuleScope(bool active, std::string_view path) noexcept
        : active_(active) {
        if (!active_)
            return;
        const std::int64_t now_ns = steady_now_ns();
        record_first(state().first_require_ns, now_ns);
        auto& st = tls_stack();
        depth_ = st.size();
        st.push_back(ModuleFrame{
            .path = std::string(path),
            .start_ns = now_ns,
        });
    }

    ~ModuleScope() noexcept {
        if (!active_ || finished_)
            return;
        auto& st = tls_stack();
        if (!st.empty())
            st.pop_back();
    }

    ModuleScope(const ModuleScope&) = delete;
    ModuleScope& operator=(const ModuleScope&) = delete;
    ModuleScope(ModuleScope&&) = delete;
    ModuleScope& operator=(ModuleScope&&) = delete;

    void set_resolved_path(std::string_view resolved) {
        if (!active_ || finished_)
            return;
        auto& st = tls_stack();
        if (!st.empty())
            st.back().path = std::string(resolved);
    }

    void finish(std::string_view resolved, std::int64_t read_us, std::int64_t parse_us,
                std::int64_t expand_us, std::int64_t eval_incl_us, std::int64_t seal_us,
                std::int64_t ir_us, std::int64_t publish_us, std::int64_t total_us) {
        if (!active_ || finished_)
            return;
        finished_ = true;
        auto& st = tls_stack();
        if (st.empty())
            return;
        const ModuleFrame frame = std::move(st.back());
        st.pop_back();

        const std::int64_t eval_self_us =
            std::max<std::int64_t>(0, eval_incl_us - frame.child_total_us - frame.child_inject_us);
        const std::string_view cache_str =
            frame.ir_cache_recorded
                ? (frame.ir_cache_hit ? std::string_view("hit") : std::string_view("miss"))
                : std::string_view("miss");

        auto& s = state();
        s.last_module_publish_ns.store(steady_now_ns(), std::memory_order_relaxed);
        s.mod_count.fetch_add(1, std::memory_order_relaxed);
        if (frame.ir_cache_recorded && frame.ir_cache_hit)
            s.cache_hits.fetch_add(1, std::memory_order_relaxed);
        else
            s.cache_misses.fetch_add(1, std::memory_order_relaxed);

        s.sum_read_us.fetch_add(read_us, std::memory_order_relaxed);
        s.sum_parse_us.fetch_add(parse_us, std::memory_order_relaxed);
        s.sum_expand_us.fetch_add(expand_us, std::memory_order_relaxed);
        s.sum_eval_self_us.fetch_add(eval_self_us, std::memory_order_relaxed);
        s.sum_seal_us.fetch_add(seal_us, std::memory_order_relaxed);
        s.sum_ir_us.fetch_add(ir_us, std::memory_order_relaxed);
        s.sum_publish_us.fetch_add(publish_us, std::memory_order_relaxed);

        if (!st.empty()) {
            st.back().child_total_us += total_us;
            st.back().nested_count += 1;
        } else {
            s.top_level_mod_total_us.fetch_add(total_us, std::memory_order_relaxed);
        }

        if (text_enabled()) {
            std::println(std::cerr,
                         "[mod-timing] {} read={}us parse={}us expand={}us eval={}us "
                         "eval_incl={}us eval_self={}us nested={} depth={} cache={} seal={}us "
                         "ir={}us publish={}us total={}us",
                         resolved, read_us, parse_us, expand_us, eval_incl_us, eval_incl_us,
                         eval_self_us, frame.nested_count, depth_, cache_str, seal_us, ir_us,
                         publish_us, total_us);
        }
        if (json_enabled()) {
            std::println(
                std::cerr,
                "{{\"type\":\"mod-timing\",\"path\":\"{}\",\"read_us\":{},\"parse_us\":{},\"expand_"
                "us\":{},\"eval_incl_us\":{},\"eval_self_us\":{},\"nested\":{},\"depth\":{},"
                "\"cache\":\"{}\",\"seal_us\":{},\"ir_us\":{},\"publish_us\":{},\"total_us\":{}}}",
                json_escape(resolved), read_us, parse_us, expand_us, eval_incl_us, eval_self_us,
                frame.nested_count, depth_, cache_str, seal_us, ir_us, publish_us, total_us);
        }
    }

private:
    bool active_ = false;
    bool finished_ = false;
    std::size_t depth_ = 0;
};

} // namespace aura::boot_timing

#endif // AURA_CORE_BOOT_TIMING_HH
