// evaluator_primitives_math.cpp — P0 step 6: m4-linear, regex, math, arithmetic
// Issue #2996: migrate evaluator_primitives_math.cpp onto register_prim + PrimSpec.
// aura.compiler.evaluator module partition; registered via evaluator_primitives_registry.cpp.
//
// Issue #1976: m4-move / m4-borrow / m4-return! (Issue #108 M4 linear-type
// stubs) gated by AURA_ENABLE_M4. define-linear + regex + arithmetic stay on.
// Note: domain prefix is m4-* (linear), not the m4 macro processor.
// See docs/m4.md.

module;
#include "core/scale_constants.hh"
#include "compiler/locked_string_heap.hh" // Issue #4543
#include "core/fiber_context.hh"          // Issue #4735: try-body stderr face
#include "regex_utf8.hh"                  // Issue #5892: code-point regex

#include "primitives_detail.h"
#include "runtime_shared.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <functional>
#include <future>
#include <mutex>
#include <thread>

// Default ON when the TU is compiled outside the CMake graph (tools/IDE).
#ifndef AURA_ENABLE_M4
#define AURA_ENABLE_M4 1
#endif

#include "prim_registrar_scaffold.hh" // Issue #2996

#include "core/runtime_config.hh"
module aura.compiler.evaluator;

import std;
import aura.compiler.value;
import aura.compiler.evaluator_pure;

namespace aura::compiler::primitives_detail {

using EvalValue = types::EvalValue;
using PrimRegistrar = std::function_ref<void(std::string, PrimFn)>;

// Issue #918 Phase 1: explicit using-declarations (no `using namespace`).
using types::as_bool;
using types::as_cell_id;
using types::as_closure_id;
using types::as_float;
using types::as_hash_idx;
using types::as_int;
using types::as_pair_idx;
using types::as_primitive_slot;
using types::as_string_idx;
using types::as_vector_idx;
using types::EvalValue;
using types::is_bool;
using types::is_cell;
using types::is_closure;
using types::is_error;
using types::is_float;
using types::is_hash;
using types::is_int;
using types::is_pair;
using types::is_primitive;
using types::is_string;
using types::is_vector;
using types::is_void;
using types::make_bool;
using types::make_cell;
using types::make_closure;
using types::make_error;
using types::make_float;
using types::make_hash;
using types::make_int;
using types::make_pair;
using types::make_primitive;
using types::make_string;
using types::make_vector;
using types::make_void;

namespace {

    // Issue #2998 / #4463: ints and floats only. Strings are not parsed.
    [[nodiscard]] bool try_coerce_int(const EvalValue& v, ::aura::compiler::StringPoolView heap,
                                      std::int64_t& out) {
        if (is_int(v)) {
            out = as_int(v);
            return true;
        }
        if (!is_float(v))
            return false;
        auto r = aura::compiler::pure::coerce_to_int_pure(v, heap);
        if (!r)
            return false;
        out = *r;
        return true;
    }

    // Issue #5157: coerce_to_int_pure still saturates to INT64_MAX/MIN, and
    // abs(-2^62) is 2^62. Both are outside the fixnum range, so make_int
    // aborts. Callers that return a computed integer saturate here.
    [[nodiscard]] EvalValue make_sat_int(std::int64_t n) {
        static constexpr auto kFixMax = std::numeric_limits<std::int64_t>::max() >> 1;
        static constexpr auto kFixMin = std::numeric_limits<std::int64_t>::min() >> 1;
        if (n > kFixMax)
            n = kFixMax;
        else if (n < kFixMin)
            n = kFixMin;
        return make_int(n);
    }

    void note_arith_mismatch(const EvalValue& v, ::aura::compiler::StringPoolView heap) {
        // Issue #4735 (#4535 contract): the legacy line is the UNCAUGHT face.
        // A try body's catch must see the error value silently.
        if (aura::core::fiber_ctx::active().try_body_depth != 0)
            return;
        std::string_view text;
        if (is_string(v) && !heap.empty()) {
            const auto idx = as_string_idx(v);
            if (idx < heap.size())
                text = heap[idx];
        }
        std::println(std::cerr, "error: {}",
                     aura::compiler::pure::numeric_type_mismatch_detail(v, text));
    }

    // Issue #2479: wall-clock budget for regex-* (ReDoS guard).
    // Env AURA_REGEX_TIMEOUT_MS (default 100). Detached-thread race so
    // the interpreter fiber is not stuck in catastrophic backtracking.
    [[nodiscard]] int regex_timeout_ms_cfg() noexcept {
        static const int v = [] {
            if (const char* e = ::aura::config::raw(::aura::config::Key::AURA_REGEX_TIMEOUT_MS)) {
                const int n = std::atoi(e);
                if (n > 0)
                    return n;
            }
            return ::aura::scale::kHundred;
        }();
        return v;
    }

    // Issue #2479 defense-in-depth: cap pattern / subject size.
    // Env AURA_REGEX_MAX_INPUT (default 1 MiB).
    [[nodiscard]] std::size_t regex_max_input_cfg() noexcept {
        static const std::size_t v = [] {
            if (const char* e = ::aura::config::raw(::aura::config::Key::AURA_REGEX_MAX_INPUT)) {
                const long n = std::strtol(e, nullptr, 10);
                if (n > 0)
                    return static_cast<std::size_t>(n);
            }
            return static_cast<std::size_t>(1) << ::aura::scale::kTwenty;
        }();
        return v;
    }

    enum class RegexRunStatus : std::uint8_t {
        Ok = 0,
        SyntaxError = 1,
        Timeout = 2,
        Exhausted = 3, // Issue #5500: a timed-out worker is still running
    };

    // Issue #5500: std::regex has no cancellation. A timed-out match keeps
    // burning CPU on its worker thread, so bound how many such orphans may
    // exist at once: while one is still running, regex-* fails fast instead
    // of parking another worker next to it. The cap is one by default (main
    // + the orphaned worker is the acceptance shape); AURA_REGEX_MAX_ORPHANS
    // raises it for hosts that can spare the cores.
    constexpr int kRegexOrphanCap5500 = 1;
    std::atomic<int>& regex_orphans() {
        static std::atomic<int> count{0};
        return count;
    }
    int regex_max_orphans_cfg() noexcept {
        static const int v = [] {
            if (const char* e = std::getenv("AURA_REGEX_MAX_ORPHANS")) {
                const int n = std::atoi(e);
                if (n > 0)
                    return n;
            }
            return kRegexOrphanCap5500;
        }();
        return v;
    }
    void regex_orphan_begin() {
        const int n = regex_orphans().fetch_add(1, std::memory_order_acq_rel) + 1;
        static std::once_flag once;
        std::call_once(once, [n] {
            std::println(std::cerr,
                         "aura: regex worker timed out and is still running; regex-* now "
                         "fails with 'regex workers exhausted' until it returns (#5500, "
                         "orphans={})",
                         n);
        });
    }
    void regex_orphan_end() noexcept {
        regex_orphans().fetch_sub(1, std::memory_order_acq_rel);
    }

    // #5322: one parked worker runs the regex work off the interpreter
    // thread. Spawning a thread per call cost ~30 us of the ~50 us budget;
    // a handoff to a waiting worker costs ~2 us. A job that outlives its
    // budget (#2479 ReDoS) leaves this worker busy, so the caller retires
    // it: the next call parks a fresh one and one catastrophic pattern
    // cannot wedge the regex face.
    struct RegexWorker {
        std::mutex mu;
        std::condition_variable cv;
        std::function<void()> job;
        bool has_job = false;
        bool busy = false;
        bool retired = false;
    };

    std::mutex& regex_pool_mu() {
        static std::mutex m;
        return m;
    }

    std::shared_ptr<RegexWorker>& regex_pool_slot() {
        static std::shared_ptr<RegexWorker> slot;
        return slot;
    }

    void regex_worker_loop(const std::shared_ptr<RegexWorker>& w) {
        for (;;) {
            std::function<void()> job;
            {
                std::unique_lock<std::mutex> lk(w->mu);
                w->cv.wait(lk, [&] { return w->has_job || w->retired; });
                if (w->retired && !w->has_job)
                    return;
                job = std::move(w->job);
                w->has_job = false;
                w->busy = true;
            }
            job();
            {
                std::lock_guard<std::mutex> lk(w->mu);
                w->busy = false;
            }
        }
    }

    // Hand the job to the parked worker; nullptr when it had to use a
    // temporary thread (the parked one is still inside a timed-out job).
    std::shared_ptr<RegexWorker> regex_submit(std::function<void()> job) {
        std::shared_ptr<RegexWorker> w;
        {
            std::lock_guard<std::mutex> lk(regex_pool_mu());
            auto& slot = regex_pool_slot();
            if (!slot) {
                slot = std::make_shared<RegexWorker>();
                std::thread([w = slot] { regex_worker_loop(w); }).detach();
            }
            w = slot;
        }
        {
            std::lock_guard<std::mutex> lk(w->mu);
            if (!w->busy && !w->has_job && !w->retired) {
                w->job = std::move(job);
                w->has_job = true;
                w->cv.notify_one();
                return w;
            }
        }
        std::thread([job = std::move(job)]() mutable { job(); }).detach();
        return nullptr;
    }

    void regex_retire(const std::shared_ptr<RegexWorker>& w) {
        if (!w)
            return;
        {
            std::lock_guard<std::mutex> lk(regex_pool_mu());
            auto& slot = regex_pool_slot();
            if (slot == w)
                slot.reset();
        }
        {
            std::lock_guard<std::mutex> lk(w->mu);
            w->retired = true;
        }
        w->cv.notify_all();
    }

    // Run Fn on the parked worker; return as soon as it finishes, or Timeout.
    // #5322: the old loop polled a completion flag with a fixed 1 ms sleep,
    // so EVERY regex-* call cost at least one sleep (~1.1 ms measured) even
    // for a one-character subject. The worker now publishes through a
    // packaged_task and the caller blocks in wait_until, which wakes on the
    // store instead of on the next tick.
    // Fn must return R by value; exceptions → SyntaxError.
    // Note: on Timeout the job may still be running (std::regex has no
    // cancel); the parked worker is retired so the next call gets a fresh
    // one, and the length caps still bound the orphan.
    template <typename R, typename Fn>
    [[nodiscard]] std::pair<RegexRunStatus, R> run_regex_timed(Fn fn, int timeout_ms) {
        // Issue #5500: do not spawn another worker while the previous
        // timed-out one is still spinning in a backtracking regex.
        if (regex_orphans().load(std::memory_order_acquire) >= regex_max_orphans_cfg())
            return {RegexRunStatus::Exhausted, R{}};
        auto orphan = std::make_shared<std::atomic<bool>>(false);
        auto task = std::make_shared<std::packaged_task<R()>>(std::move(fn));
        auto done = task->get_future();
        auto parked = regex_submit([task, orphan] {
            (*task)();
            if (orphan->exchange(false, std::memory_order_acq_rel))
                regex_orphan_end();
        });

        const auto deadline =
            std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
        if (done.wait_until(deadline) != std::future_status::ready) {
            regex_retire(parked);
            // The job may still finish between the timeout and this store;
            // exchange keeps the count exact in either order.
            if (!orphan->exchange(true, std::memory_order_acq_rel))
                regex_orphan_begin();
            return {RegexRunStatus::Timeout, R{}};
        }
        try {
            return {RegexRunStatus::Ok, done.get()};
        } catch (...) {
            // [SILENCE-PRIM-#615] invalid regex / regex_error → SyntaxError
            // status; caller maps to PRIM_ERROR via bump_regex_error
            // (#668 / #1669 / #2479).
            return {RegexRunStatus::SyntaxError, R{}};
        }
    }

    // Issue #4469: R7RS round. Halves go to the even integer.
    // std::round ties away from zero, so 0.5 became 1 and -2.5 became -3.
    double round_half_even(double d) {
        if (!std::isfinite(d))
            return d;
        double whole = 0.0;
        const double frac = std::modf(d, &whole);
        const double afrac = std::fabs(frac);
        if (afrac < 0.5)
            return whole;
        if (afrac > 0.5)
            return whole + std::copysign(1.0, d);
        if (std::fmod(std::fabs(whole), 2.0) == 0.0)
            return whole;
        return whole + std::copysign(1.0, d);
    }

} // namespace

void RegSplitParts::register_math_regex_primitives(
    PrimRegistrar add, PairHeap& pairs, ::aura::compiler::LockedStringHeap& string_heap,
    std::vector<EvalValue>& error_values, std::atomic<std::uint64_t>* primitive_error_counter,
    Evaluator& ev) {
    using aura::compiler::mutate_general;
    using aura::compiler::pure_general;
    using aura::compiler::register_prim;

#if AURA_ENABLE_M4
    // ── M4 linear-type primitives (Issue #108 part 3) ─────────────
    // Issue #1976: deferred domain prefix m4-* (AURA_ENABLE_M4).
    register_prim(
        add, ev, "m4-move",
        [](std::span<const EvalValue> a) -> EvalValue {
            if (a.empty())
                return make_void();
            return a[0];
        },
        pure_general(1, "(any) -> any", "M4 linear move stub (identity)."));
    register_prim(
        add, ev, "m4-borrow",
        [](std::span<const EvalValue> a) -> EvalValue {
            if (a.empty())
                return make_void();
            return a[0];
        },
        pure_general(1, "(any) -> any", "M4 linear borrow stub (identity)."));
    register_prim(
        add, ev, "m4-return!",
        [](std::span<const EvalValue> a) -> EvalValue {
            (void)a;
            return make_void();
        },
        mutate_general(1, "(any) -> any", "M4 linear return stub (identity)."));
#endif // AURA_ENABLE_M4
    register_prim(
        add, ev, "define-linear",
        [](std::span<const EvalValue> a) -> EvalValue {
            (void)a;
            return make_void();
        },
        mutate_general(::aura::scale::kMaskFF, "(...forms) -> any",
                       "Define a linear binding (M4 stub)."));

    // ── Regex ──────────────────────────────────────────────────
    // Issue #668: math regex primitive error consistency.
    // Pre-try validation paths now use PRIM_ERROR (consistent
    // with post-try catch (...) blocks) instead of silent
    // sentinel returns. bump_regex_error also bumps the
    // primitives_regex_error_total counter so the AI Agent
    // can see the per-regex-primitive observability axis
    // via (query:primitives-regex-error-stats).
    //
    // Issue #2479: ReDoS protection — wall-clock timeout
    // (AURA_REGEX_TIMEOUT_MS, default 100) via detached worker +
    // size caps (AURA_REGEX_MAX_INPUT). Timeouts bump
    // regex_timeout_total and return PRIM_ERROR.
    auto bump_regex_error = [&ev, &string_heap, &error_values,
                             primitive_error_counter](const char* prim_name, const char* reason) {
        ev.bump_primitives_regex_error_total();
        const std::string msg = std::string(prim_name) + ": " + reason;
        return primitives_detail::make_primitive_error(string_heap, error_values, msg,
                                                       primitive_error_counter);
    };
    // Capture bump_regex_error by value (its own captures are long-lived heaps).
    auto handle_regex_status = [&ev, bump_regex_error](RegexRunStatus st,
                                                       const char* prim) -> EvalValue {
        if (st == RegexRunStatus::Timeout) {
            ev.bump_regex_timeout_total();
            return bump_regex_error(prim, "regex execution exceeded timeout");
        }
        if (st == RegexRunStatus::Exhausted)
            return bump_regex_error(prim,
                                    "regex workers exhausted: a timed-out match is still running");
        if (st == RegexRunStatus::SyntaxError)
            return bump_regex_error(prim, "invalid regular expression");
        return make_void(); // Ok — caller ignores
    };
    const int regex_to_ms = regex_timeout_ms_cfg();
    const std::size_t regex_max = regex_max_input_cfg();

    register_prim(
        add, ev, "regex-match?",
        [&string_heap, bump_regex_error, handle_regex_status, regex_to_ms,
         regex_max](std::span<const EvalValue> a) {
            if (a.size() < 2 || !is_string(a[0]) || !is_string(a[1]))
                return bump_regex_error("regex-match?", "expected two string arguments");
            auto pi = as_string_idx(a[0]), si = as_string_idx(a[1]);
            if (pi >= string_heap.size() || si >= string_heap.size())
                return bump_regex_error("regex-match?", "string index out of range");
            const std::string pat = string_heap[pi];
            const std::string sub = string_heap[si];
            if (pat.size() > regex_max || sub.size() > regex_max)
                return bump_regex_error("regex-match?", "regex input exceeds size limit");
            // Issue #2479: timed regex_search (ReDoS budget).
            // Issue #5892: ASCII stays on the byte engine. Any non-ASCII
            // byte counts code points, matching string-index.
            auto [st, matched] = run_regex_timed<bool>(
                [pat, sub]() {
                    if (regex_text_is_ascii(pat) && regex_text_is_ascii(sub)) {
                        const auto re =
                            regex_ascii_cache().get(pat, [&pat]() { return std::regex(pat); });
                        return std::regex_search(sub, *re);
                    }
                    return regex_search_codepoints(pat, sub);
                },
                regex_to_ms);
            if (st != RegexRunStatus::Ok)
                return handle_regex_status(st, "regex-match?");
            return make_int(matched ? 1 : 0);
        },
        pure_general(2, "(string string) -> bool", "True if regex matches the string."));

    register_prim(
        add, ev, "regex-find",
        [&string_heap, bump_regex_error, handle_regex_status, regex_to_ms,
         regex_max](std::span<const EvalValue> a) {
            if (a.size() < 2 || !is_string(a[0]) || !is_string(a[1]))
                return bump_regex_error("regex-find", "expected two string arguments");
            auto pi = as_string_idx(a[0]), si = as_string_idx(a[1]);
            if (pi >= string_heap.size() || si >= string_heap.size())
                return bump_regex_error("regex-find", "string index out of range");
            const std::string pat = string_heap[pi];
            const std::string sub = string_heap[si];
            if (pat.size() > regex_max || sub.size() > regex_max)
                return bump_regex_error("regex-find", "regex input exceeds size limit");
            struct FindOut {
                bool found = false;
                std::string match;
            };
            auto [st, out] = run_regex_timed<FindOut>(
                [pat, sub]() {
                    // Issue #5892: the match is a code-point slice of the
                    // subject, so string-index / substring agree with it.
                    if (!regex_text_is_ascii(pat) || !regex_text_is_ascii(sub)) {
                        const auto found = regex_find_codepoints(pat, sub);
                        return FindOut{found.found, found.match};
                    }
                    FindOut o;
                    const auto re =
                        regex_ascii_cache().get(pat, [&pat]() { return std::regex(pat); });
                    std::smatch m;
                    if (std::regex_search(sub, m, *re)) {
                        o.found = true;
                        o.match = m.str();
                    }
                    return o;
                },
                regex_to_ms);
            if (st != RegexRunStatus::Ok)
                return handle_regex_status(st, "regex-find");
            if (!out.found)
                return make_void();
            auto id = string_heap.mint(std::move(out.match));
            return make_string(id);
        },
        pure_general(2, "(string string) -> any", "First regex match or empty."));

    register_prim(
        add, ev, "regex-replace",
        [&string_heap, bump_regex_error, handle_regex_status, regex_to_ms,
         regex_max](std::span<const EvalValue> a) {
            if (a.size() < 3 || !is_string(a[0]) || !is_string(a[1]) || !is_string(a[2]))
                return bump_regex_error("regex-replace", "expected three string arguments");
            auto pi = as_string_idx(a[0]), si = as_string_idx(a[1]), ri = as_string_idx(a[2]);
            if (pi >= string_heap.size() || si >= string_heap.size() || ri >= string_heap.size())
                return bump_regex_error("regex-replace", "string index out of range");
            const std::string pat = string_heap[pi];
            const std::string sub = string_heap[si];
            const std::string rep = string_heap[ri];
            if (pat.size() > regex_max || sub.size() > regex_max || rep.size() > regex_max)
                return bump_regex_error("regex-replace", "regex input exceeds size limit");
            auto [st, result] = run_regex_timed<std::string>(
                [pat, sub, rep]() {
                    // Issue #5892: a non-ASCII subject is replaced per code
                    // point. The replacement text may itself be non-ASCII;
                    // only the pattern and the subject choose the engine.
                    if (regex_text_is_ascii(pat) && regex_text_is_ascii(sub)) {
                        const auto re =
                            regex_ascii_cache().get(pat, [&pat]() { return std::regex(pat); });
                        return std::regex_replace(sub, *re, rep);
                    }
                    return regex_replace_codepoints(pat, sub, rep);
                },
                regex_to_ms);
            if (st != RegexRunStatus::Ok)
                return handle_regex_status(st, "regex-replace");
            auto id = string_heap.mint(std::move(result));
            return make_string(id);
        },
        pure_general(3, "(string string string) -> string", "Replace regex matches."));

    register_prim(
        add, ev, "regex-split",
        [&string_heap, &pairs, bump_regex_error, handle_regex_status, regex_to_ms,
         regex_max](std::span<const EvalValue> a) {
            if (a.size() < 2 || !is_string(a[0]) || !is_string(a[1]))
                return bump_regex_error("regex-split", "expected two string arguments");
            auto pi = as_string_idx(a[0]), si = as_string_idx(a[1]);
            if (pi >= string_heap.size() || si >= string_heap.size())
                return bump_regex_error("regex-split", "string index out of range");
            const std::string pat = string_heap[pi];
            const std::string sub = string_heap[si];
            if (pat.size() > regex_max || sub.size() > regex_max)
                return bump_regex_error("regex-split", "regex input exceeds size limit");
            auto [st, parts] = run_regex_timed<std::vector<std::string>>(
                [pat, sub]() {
                    // Issue #5892: split boundaries are code points. A
                    // trailing empty segment stays dropped, as the byte
                    // token iterator drops it.
                    if (!regex_text_is_ascii(pat) || !regex_text_is_ascii(sub))
                        return regex_split_codepoints(pat, sub);
                    const auto re =
                        regex_ascii_cache().get(pat, [&pat]() { return std::regex(pat); });
                    std::sregex_token_iterator it(sub.begin(), sub.end(), *re, -1);
                    std::sregex_token_iterator end;
                    std::vector<std::string> out;
                    for (; it != end; ++it)
                        out.push_back(it->str());
                    return out;
                },
                regex_to_ms);
            if (st != RegexRunStatus::Ok)
                return handle_regex_status(st, "regex-split");
            EvalValue result = make_void();
            for (auto it2 = parts.rbegin(); it2 != parts.rend(); ++it2) {
                auto sid = string_heap.mint(*it2);
                auto pid = pairs.size();
                pairs.push_back({make_string(sid), result});
                result = make_pair(pid);
            }
            return result;
        },
        pure_general(2, "(string string) -> list", "Split string on regex."));
}
void RegSplitParts::register_math_scalar_primitives(
    PrimRegistrar add, ::aura::compiler::LockedStringHeap& string_heap,
    std::vector<EvalValue>& error_values, std::atomic<std::uint64_t>* primitive_error_counter,
    Evaluator& ev) {
    using aura::compiler::mutate_general;
    using aura::compiler::pure_general;
    using aura::compiler::register_prim;

    // ── Math ────────────────────────────────────────────────────
    // Issue #4463: empty calls stay 0.0. A present non-number is a type error.
    auto as_math_double = [](const EvalValue& v, double& out) -> bool {
        if (is_float(v)) {
            out = as_float(v);
            return true;
        }
        if (is_int(v)) {
            out = static_cast<double>(as_int(v));
            return true;
        }
        return false;
    };
    auto unary_math = [&](const char* cause, auto fn) {
        // Copy the pointer and the predicate. [&] would dangle after
        // register returns; the heaps outlive the primitive table.
        // #5241: an operand that is not a number is a type error at
        // creation; the label never comes from the "expected number" text.
        return [&ev, &string_heap, &error_values, primitive_error_counter, as_math_double, cause,
                fn](const auto& a) -> EvalValue {
            if (a.empty())
                return make_float(0.0);
            double d = 0.0;
            if (!as_math_double(a[0], d)) {
                note_arith_mismatch(a[0], string_heap);
                return ev.make_typed_error(cause, aura::diag::ErrorKind::TypeError);
            }
            return make_float(fn(d));
        };
    };

    register_prim(add, ev, "sin",
                  unary_math("sin: expected number", [](double d) { return std::sin(d); }),
                  pure_general(1, "(number) -> float", "Sine of a number."));
    register_prim(add, ev, "cos",
                  unary_math("cos: expected number", [](double d) { return std::cos(d); }),
                  pure_general(1, "(number) -> float", "Cosine of a number."));
    register_prim(add, ev, "tan",
                  unary_math("tan: expected number", [](double d) { return std::tan(d); }),
                  pure_general(1, "(number) -> float", "Tangent of a number."));
    register_prim(add, ev, "asin",
                  unary_math("asin: expected number", [](double d) { return std::asin(d); }),
                  pure_general(1, "(number) -> float", "Arcsine of a number."));
    register_prim(add, ev, "acos",
                  unary_math("acos: expected number", [](double d) { return std::acos(d); }),
                  pure_general(1, "(number) -> float", "Arccosine of a number."));
    register_prim(add, ev, "atan",
                  unary_math("atan: expected number", [](double d) { return std::atan(d); }),
                  pure_general(1, "(number) -> float", "Arctangent of a number."));
    register_prim(add, ev, "log",
                  unary_math("log: expected number", [](double d) { return std::log(d); }),
                  pure_general(1, "(number) -> float", "Natural logarithm."));
    register_prim(add, ev, "log10",
                  unary_math("log10: expected number", [](double d) { return std::log10(d); }),
                  pure_general(1, "(number) -> float", "Base-10 logarithm."));
    register_prim(add, ev, "exp",
                  unary_math("exp: expected number", [](double d) { return std::exp(d); }),
                  pure_general(1, "(number) -> float", "e raised to the argument."));
    register_prim(
        add, ev, "pow",
        [&ev, &string_heap, &error_values, primitive_error_counter,
         as_math_double](const auto& a) -> EvalValue {
            if (a.size() < 2)
                return make_float(0.0);
            double x = 0.0, y = 0.0;
            if (!as_math_double(a[0], x) || !as_math_double(a[1], y)) {
                const auto& bad = aura::compiler::pure::is_arith_number(a[0]) ? a[1] : a[0];
                note_arith_mismatch(bad, string_heap);
                return ev.make_typed_error("pow: expected number",
                                           aura::diag::ErrorKind::TypeError);
            }
            return make_float(std::pow(x, y));
        },
        pure_general(2, "(number number) -> float", "Raise base to exponent."));
    register_prim(add, ev, "sqrt",
                  unary_math("sqrt: expected number", [](double d) { return std::sqrt(d); }),
                  pure_general(1, "(number) -> float", "Square root."));
    register_prim(add, ev, "floor",
                  unary_math("floor: expected number", [](double d) { return std::floor(d); }),
                  pure_general(1, "(number) -> float", "Greatest integer <= argument as float."));
    register_prim(add, ev, "ceil",
                  unary_math("ceil: expected number", [](double d) { return std::ceil(d); }),
                  pure_general(1, "(number) -> float", "Least integer >= argument as float."));
    // Issue #4469: halves to even. An in-range result is an exact int so
    // display prints 0 / 2 / -2. A magnitude past the fixnum range stays a
    // float, same as floor / ceiling / truncate (#5157).
    register_prim(
        add, ev, "round",
        [&ev, &string_heap, &error_values, primitive_error_counter,
         as_math_double](const auto& a) -> EvalValue {
            if (a.empty())
                return make_float(0.0);
            if (is_int(a[0]))
                return a[0];
            double d = 0.0;
            if (!as_math_double(a[0], d)) {
                note_arith_mismatch(a[0], string_heap);
                return ev.make_typed_error("round: expected number",
                                           aura::diag::ErrorKind::TypeError);
            }
            const double r = round_half_even(d);
            if (!std::isfinite(r))
                return make_float(r);
            constexpr double kMax = static_cast<double>(std::numeric_limits<std::int64_t>::max());
            constexpr double kMin = static_cast<double>(std::numeric_limits<std::int64_t>::min());
            // -2^63 compares equal to kMin. Casting it yields INT64_MIN,
            // which does not fit a fixnum.
            if (r >= kMax || r <= kMin)
                return make_float(r);
            const auto n = static_cast<std::int64_t>(r);
            if (!types::fits_fixnum(n))
                return make_float(r);
            return make_int(n);
        },
        pure_general(1, "(number) -> int", "Nearest integer; halves round to even."));
    // std/math re-exports (define trunc trunc); was missing while floor/ceil/round existed.
    register_prim(add, ev, "trunc",
                  unary_math("trunc: expected number", [](double d) { return std::trunc(d); }),
                  pure_general(1, "(number) -> float", "Truncate toward zero as float."));
    // Issue #4469: R7RS names for the same operations.
    register_prim(add, ev, "truncate",
                  unary_math("truncate: expected number", [](double d) { return std::trunc(d); }),
                  pure_general(1, "(number) -> float", "Alias of trunc."));
    register_prim(add, ev, "ceiling",
                  unary_math("ceiling: expected number", [](double d) { return std::ceil(d); }),
                  pure_general(1, "(number) -> float", "Alias of ceil."));

    // Issue #1153/#5156: saturate float→int to the fixnum range.
    // The old targets were INT64_MAX/MIN. Those do not fit after the tag
    // shift, and make_int aborts. The bound matches make_int (kFixnumShift == 1):
    // [-2^62, 2^62-1].
    static constexpr auto kFixMax = std::numeric_limits<std::int64_t>::max() >> 1;
    static constexpr auto kFixMin = std::numeric_limits<std::int64_t>::min() >> 1;
    static_assert(types::fits_fixnum(kFixMax));
    static_assert(types::fits_fixnum(kFixMin));
    static_assert(!types::fits_fixnum(kFixMax + 1));
    auto coerce_exact = [&](const char* too_few, const char* bad_type) {
        return [&string_heap, &error_values, primitive_error_counter, too_few,
                bad_type](const auto& a) -> EvalValue {
            if (a.empty()) {
                return make_primitive_error(string_heap, error_values, too_few,
                                            primitive_error_counter);
            }
            if (!is_int(a[0]) && !is_float(a[0])) {
                return make_primitive_error(string_heap, error_values, bad_type,
                                            primitive_error_counter);
            }
            if (types::is_float(a[0])) {
                const double d = types::as_float(a[0]);
                constexpr double kMax =
                    static_cast<double>(std::numeric_limits<std::int64_t>::max());
                constexpr double kMin =
                    static_cast<double>(std::numeric_limits<std::int64_t>::min());
                std::int64_t n = 0;
                if (!(d == d) || d >= kMax)
                    n = std::numeric_limits<std::int64_t>::max();
                else if (d <= kMin)
                    n = std::numeric_limits<std::int64_t>::min();
                else
                    n = static_cast<std::int64_t>(d);
                if (!types::fits_fixnum(n))
                    n = n < 0 ? kFixMin : kFixMax;
                return types::make_int(n);
            }
            return a[0];
        };
    };
    register_prim(add, ev, "inexact->exact",
                  coerce_exact("inexact->exact: too few args", "inexact->exact: expected number"),
                  pure_general(1, "(number) -> int",
                               "Coerce inexact number to exact int. Out-of-range floats "
                               "saturate to the fixnum range."));
    // Issue #4469: exact is the R7RS alias of inexact->exact.
    register_prim(add, ev, "exact", coerce_exact("exact: too few args", "exact: expected number"),
                  pure_general(1, "(number) -> int", "Alias of inexact->exact."));

    auto coerce_inexact = [&](const char* too_few, const char* bad_type) {
        return [&string_heap, &error_values, primitive_error_counter, too_few,
                bad_type](const auto& a) -> EvalValue {
            if (a.empty()) {
                return make_primitive_error(string_heap, error_values, too_few,
                                            primitive_error_counter);
            }
            if (is_int(a[0]))
                return make_float(static_cast<double>(as_int(a[0])));
            if (is_float(a[0]))
                return a[0];
            return make_primitive_error(string_heap, error_values, bad_type,
                                        primitive_error_counter);
        };
    };
    register_prim(add, ev, "exact->inexact",
                  coerce_inexact("exact->inexact: too few args", "exact->inexact: expected number"),
                  pure_general(1, "(number) -> float", "Coerce exact number to inexact float."));
    register_prim(add, ev, "inexact",
                  coerce_inexact("inexact: too few args", "inexact: expected number"),
                  pure_general(1, "(number) -> float", "Alias of exact->inexact."));
}
void RegSplitParts::register_math_integer_primitives(
    PrimRegistrar add, ::aura::compiler::LockedStringHeap& string_heap,
    std::vector<EvalValue>& error_values, std::atomic<std::uint64_t>* primitive_error_counter,
    Evaluator& ev) {
    using aura::compiler::mutate_general;
    using aura::compiler::pure_general;
    using aura::compiler::register_prim;

    // ── Arithmetic extensions (#1158/#1159/#1174: no signed int64 UB) ──
    constexpr auto kI64Min = std::numeric_limits<std::int64_t>::min();
    constexpr auto kI64Max = std::numeric_limits<std::int64_t>::max();
    auto safe_abs_i64 = [](std::int64_t n) -> std::int64_t {
        // Issue #1158: -INT64_MIN is UB — saturate to INT64_MAX.
        if (n == kI64Min)
            return kI64Max;
        return n < 0 ? -n : n;
    };
    auto i64_div_ok = [](std::int64_t n, std::int64_t d) -> bool {
        // Issue #1159/#1156: INT64_MIN / -1 is UB.
        return !(n == kI64Min && d == -1);
    };

    register_prim(
        add, ev, "modulo",
        [&ev, &string_heap, &error_values, primitive_error_counter, safe_abs_i64,
         i64_div_ok](std::span<const EvalValue> a) {
            if (a.size() < 2) {
                return make_primitive_error(string_heap, error_values, "modulo: too few args",
                                            primitive_error_counter);
            }
            std::int64_t divisor = 0, n = 0;
            if (!try_coerce_int(a[1], string_heap, divisor) ||
                !try_coerce_int(a[0], string_heap, n)) {
                const auto& bad = aura::compiler::pure::is_arith_number(a[1]) ? a[0] : a[1];
                note_arith_mismatch(bad, string_heap);
                return ev.make_typed_error("modulo: expected number",
                                           aura::diag::ErrorKind::TypeError);
            }
            if (divisor == 0) {
                auto err = make_primitive_error(
                    string_heap, error_values, "modulo: division by zero", primitive_error_counter);
                ev.mark_division_by_zero(err);
                return err;
            }
            if (!i64_div_ok(n, divisor)) {
                return make_primitive_error(string_heap, error_values,
                                            "modulo: integer overflow (INT64_MIN/-1)",
                                            primitive_error_counter);
            }
            // Issue #4486: floor modulo — result takes the divisor's sign.
            auto r = n % divisor;
            if (r != 0 && ((r < 0) != (divisor < 0)))
                r += divisor;
            return make_sat_int(r);
        },
        pure_general(2, "(int int) -> int", "Floor modulo of two integers."));
    register_prim(
        add, ev, "mod",
        [&ev, &string_heap, &error_values, primitive_error_counter, safe_abs_i64,
         i64_div_ok](std::span<const EvalValue> a) {
            if (a.size() < 2) {
                return make_primitive_error(string_heap, error_values, "mod: too few args",
                                            primitive_error_counter);
            }
            std::int64_t divisor = 0, n = 0;
            if (!try_coerce_int(a[1], string_heap, divisor) ||
                !try_coerce_int(a[0], string_heap, n)) {
                const auto& bad = aura::compiler::pure::is_arith_number(a[1]) ? a[0] : a[1];
                note_arith_mismatch(bad, string_heap);
                return ev.make_typed_error("mod: expected number",
                                           aura::diag::ErrorKind::TypeError);
            }
            if (divisor == 0) {
                auto err = make_primitive_error(string_heap, error_values, "mod: division by zero",
                                                primitive_error_counter);
                ev.mark_division_by_zero(err);
                return err;
            }
            if (!i64_div_ok(n, divisor)) {
                return make_primitive_error(string_heap, error_values,
                                            "mod: integer overflow (INT64_MIN/-1)",
                                            primitive_error_counter);
            }
            // Issue #4486: floor modulo — result takes the divisor's sign.
            auto r = n % divisor;
            if (r != 0 && ((r < 0) != (divisor < 0)))
                r += divisor;
            return make_sat_int(r);
        },
        pure_general(2, "(int int) -> int", "Alias for modulo."));
    register_prim(
        add, ev, "quotient",
        [&ev, &string_heap, &error_values, primitive_error_counter,
         i64_div_ok](std::span<const EvalValue> a) {
            if (a.size() < 2) {
                return make_primitive_error(string_heap, error_values, "quotient: too few args",
                                            primitive_error_counter);
            }
            std::int64_t divisor = 0, n = 0;
            if (!try_coerce_int(a[1], string_heap, divisor) ||
                !try_coerce_int(a[0], string_heap, n)) {
                const auto& bad = aura::compiler::pure::is_arith_number(a[1]) ? a[0] : a[1];
                note_arith_mismatch(bad, string_heap);
                return ev.make_typed_error("quotient: expected number",
                                           aura::diag::ErrorKind::TypeError);
            }
            if (divisor == 0) {
                auto err =
                    make_primitive_error(string_heap, error_values, "quotient: division by zero",
                                         primitive_error_counter);
                ev.mark_division_by_zero(err);
                return err;
            }
            if (!i64_div_ok(n, divisor)) {
                return make_primitive_error(string_heap, error_values,
                                            "quotient: integer overflow (INT64_MIN/-1)",
                                            primitive_error_counter);
            }
            return make_sat_int(n / divisor);
        },
        pure_general(2, "(int int) -> int", "Integer quotient toward zero."));
    register_prim(
        add, ev, "remainder",
        [&ev, &string_heap, &error_values, primitive_error_counter,
         i64_div_ok](std::span<const EvalValue> a) {
            if (a.size() < 2) {
                return make_primitive_error(string_heap, error_values, "remainder: too few args",
                                            primitive_error_counter);
            }
            std::int64_t divisor = 0, n = 0;
            if (!try_coerce_int(a[1], string_heap, divisor) ||
                !try_coerce_int(a[0], string_heap, n)) {
                const auto& bad = aura::compiler::pure::is_arith_number(a[1]) ? a[0] : a[1];
                note_arith_mismatch(bad, string_heap);
                return ev.make_typed_error("remainder: expected number",
                                           aura::diag::ErrorKind::TypeError);
            }
            if (divisor == 0) {
                auto err =
                    make_primitive_error(string_heap, error_values, "remainder: division by zero",
                                         primitive_error_counter);
                ev.mark_division_by_zero(err);
                return err;
            }
            if (!i64_div_ok(n, divisor)) {
                return make_primitive_error(string_heap, error_values,
                                            "remainder: integer overflow (INT64_MIN/-1)",
                                            primitive_error_counter);
            }
            return make_sat_int(n % divisor);
        },
        pure_general(2, "(int int) -> int", "Remainder of integer division."));
    register_prim(
        add, ev, "abs",
        [&ev, &string_heap, &error_values, primitive_error_counter,
         safe_abs_i64](std::span<const EvalValue> a) {
            if (a.empty()) {
                return make_primitive_error(string_heap, error_values, "abs: too few args",
                                            primitive_error_counter);
            }
            if (is_float(a[0]))
                return make_float(std::abs(as_float(a[0])));
            std::int64_t n = 0;
            if (!try_coerce_int(a[0], string_heap, n)) {
                note_arith_mismatch(a[0], string_heap);
                return ev.make_typed_error("abs: expected number",
                                           aura::diag::ErrorKind::TypeError);
            }
            return make_sat_int(safe_abs_i64(n));
        },
        pure_general(1, "(number) -> number", "Absolute value."));
    register_prim(
        add, ev, "gcd",
        [&ev, &string_heap, &error_values, primitive_error_counter,
         safe_abs_i64](std::span<const EvalValue> a) {
            if (a.empty())
                return make_int(0);
            if (const auto* bad = aura::compiler::pure::first_non_number(a)) {
                note_arith_mismatch(*bad, string_heap);
                return ev.make_typed_error("gcd: expected number",
                                           aura::diag::ErrorKind::TypeError);
            }
            auto to_int = [&](const EvalValue& v) {
                std::int64_t n = 0;
                (void)try_coerce_int(v, string_heap, n);
                return n;
            };
            auto r = to_int(a[0]);
            auto abs_gcd = [&](std::int64_t x, std::int64_t y) -> std::int64_t {
                x = safe_abs_i64(x);
                y = safe_abs_i64(y);
                while (y != 0) {
                    auto t = y;
                    y = x % y;
                    x = t;
                }
                return x;
            };
            for (std::size_t i = 1; i < a.size(); ++i)
                r = abs_gcd(r, to_int(a[i]));
            return make_sat_int(r);
        },
        pure_general(2, "(int int) -> int", "Greatest common divisor."));
}
void RegSplitParts::register_math_minmax_primitives(
    PrimRegistrar add, ::aura::compiler::LockedStringHeap& string_heap,
    std::vector<EvalValue>& error_values, std::atomic<std::uint64_t>* primitive_error_counter,
    Evaluator& ev) {
    using aura::compiler::mutate_general;
    using aura::compiler::pure_general;
    using aura::compiler::register_prim;

    // Same saturating helpers the integer part uses; min/max need abs.
    constexpr auto kI64Min = std::numeric_limits<std::int64_t>::min();
    constexpr auto kI64Max = std::numeric_limits<std::int64_t>::max();
    auto safe_abs_i64 = [](std::int64_t n) -> std::int64_t {
        if (n == kI64Min)
            return kI64Max;
        return n < 0 ? -n : n;
    };

    register_prim(
        add, ev, "lcm",
        [&ev, &string_heap, &error_values, primitive_error_counter,
         safe_abs_i64](std::span<const EvalValue> a) {
            if (a.empty())
                return make_int(1);
            if (const auto* bad = aura::compiler::pure::first_non_number(a)) {
                note_arith_mismatch(*bad, string_heap);
                return ev.make_typed_error("lcm: expected number",
                                           aura::diag::ErrorKind::TypeError);
            }
            auto to_int = [&](const EvalValue& v) {
                std::int64_t n = 0;
                (void)try_coerce_int(v, string_heap, n);
                return n;
            };
            auto r = to_int(a[0]);
            auto gcd = [&](std::int64_t x, std::int64_t y) -> std::int64_t {
                x = safe_abs_i64(x);
                y = safe_abs_i64(y);
                if (x == 0 || y == 0)
                    return 0;
                while (y != 0) {
                    auto t = y;
                    y = x % y;
                    x = t;
                }
                return x;
            };
            for (std::size_t i = 1; i < a.size(); ++i) {
                auto n = to_int(a[i]);
                auto g = gcd(r, n);
                if (g == 0) {
                    r = 0;
                    continue;
                }
                // Issue #1174: checked (r/g)*n to avoid silent overflow.
                const auto q = r / g;
                std::int64_t next = 0;
                if (__builtin_mul_overflow(q, n, &next)) {
                    r = (q > 0) == (n > 0) ? kI64Max : kI64Min;
                } else {
                    r = next;
                }
            }
            // abs(INT64_MIN) is UB — saturate via safe_abs_i64, then to
            // the fixnum range (#5157). 2^62 and INT64_MAX do not fit.
            r = safe_abs_i64(r);
            return make_sat_int(r);
        },
        pure_general(2, "(int int) -> int", "Least common multiple."));
    register_prim(
        add, ev, "min",
        [&ev, &string_heap, &error_values, primitive_error_counter](std::span<const EvalValue> a) {
            if (a.empty())
                return make_int(0);
            if (const auto* bad = aura::compiler::pure::first_non_number(a)) {
                note_arith_mismatch(*bad, string_heap);
                return ev.make_typed_error("min: expected number",
                                           aura::diag::ErrorKind::TypeError);
            }
            bool any_f = false;
            for (auto& v : a)
                if (is_float(v)) {
                    any_f = true;
                    break;
                }
            if (any_f) {
                auto to_f = [](const EvalValue& v) {
                    return is_float(v) ? as_float(v) : static_cast<double>(as_int(v));
                };
                double r = to_f(a[0]);
                for (std::size_t i = 1; i < a.size(); ++i)
                    r = std::min(r, to_f(a[i]));
                return make_float(r);
            }
            std::int64_t r = as_int(a[0]);
            for (std::size_t i = 1; i < a.size(); ++i)
                r = std::min(r, as_int(a[i]));
            return make_sat_int(r);
        },
        pure_general(::aura::scale::kMaskFF, "(...numbers) -> number",
                     "Minimum of numeric arguments."));
    register_prim(
        add, ev, "max",
        [&ev, &string_heap, &error_values, primitive_error_counter](std::span<const EvalValue> a) {
            if (a.empty())
                return make_int(0);
            if (const auto* bad = aura::compiler::pure::first_non_number(a)) {
                note_arith_mismatch(*bad, string_heap);
                return ev.make_typed_error("max: expected number",
                                           aura::diag::ErrorKind::TypeError);
            }
            bool any_f = false;
            for (auto& v : a)
                if (is_float(v)) {
                    any_f = true;
                    break;
                }
            if (any_f) {
                auto to_f = [](const EvalValue& v) {
                    return is_float(v) ? as_float(v) : static_cast<double>(as_int(v));
                };
                double r = to_f(a[0]);
                for (std::size_t i = 1; i < a.size(); ++i)
                    r = std::max(r, to_f(a[i]));
                return make_float(r);
            }
            std::int64_t r = as_int(a[0]);
            for (std::size_t i = 1; i < a.size(); ++i)
                r = std::max(r, as_int(a[i]));
            return make_sat_int(r);
        },
        pure_general(::aura::scale::kMaskFF, "(...numbers) -> number",
                     "Maximum of numeric arguments."));
}

void register_math_regex_and_arithmetic_primitives(
    PrimRegistrar add, PairHeap& pairs, ::aura::compiler::LockedStringHeap& string_heap,
    std::vector<EvalValue>& error_values, std::atomic<std::uint64_t>* primitive_error_counter,
    Evaluator& ev) {
    using aura::compiler::mutate_general;
    using aura::compiler::pure_general;
    using aura::compiler::register_prim;

    RegSplitParts::register_math_regex_primitives(add, pairs, string_heap, error_values,
                                                  primitive_error_counter, ev);
    RegSplitParts::register_math_scalar_primitives(add, string_heap, error_values,
                                                   primitive_error_counter, ev);
    RegSplitParts::register_math_integer_primitives(add, string_heap, error_values,
                                                    primitive_error_counter, ev);
    RegSplitParts::register_math_minmax_primitives(add, string_heap, error_values,
                                                   primitive_error_counter, ev);
}

} // namespace aura::compiler::primitives_detail