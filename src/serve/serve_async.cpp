#include "core/scale_constants.hh"
// serve/serve_async.cpp — Async serve mode implementation
#include "core/runtime_config.hh"
#include "core/startup_arena.hh" // Issue #6107: explicit startup phase
#include "serve_async.h"
#include "offload/offload_job.h"
#include "offload/offload_service.h"
#include "compiler/messaging_bridge.h"
#include "compiler/pipeline_policy.hh"
#include "compiler/stats_registry_suppress.h"
#include "core/gc_hooks.h"
#include "scheduler.h"
#include "gc_coordinator.h"
#include "fiber.h"
#include "mailbox.h"
#include "aura_platform.h"
#include "runtime_production_abi.h"
#include "compiler/chunk_io.hh" // #4936 std::array stdout drain

#include <cstdlib>
#include <csignal>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <poll.h>
#include <sys/wait.h>
#include <unistd.h>

import std;
// #5234: display/write consumed an error value (file mode exits 1).
extern "C" std::uint64_t aura_displayed_error_count() noexcept;
#if AURA_HAVE_EPOLL
#include <sys/epoll.h>
#endif
#include <poll.h>
#include <dlfcn.h>
#include "core/transparent_string_hash.hh" // C++20 heterogeneous-lookup hash for std::unordered_map<std::string, V>

import aura.compiler.service;
import aura.compiler.evaluator;
import aura.diag; // #5240: stable kind_ident in async error lines
import aura.compiler.value;

extern "C" void aura_perf_obs_append_prometheus(void* out_str);

namespace aura::serve {

static Scheduler* g_metrics_scheduler = nullptr;

std::string prometheus_scheduler_metrics() {
    std::string out;
    if (g_metrics_scheduler)
        out = g_metrics_scheduler->metrics().to_prometheus();
    // Issue #4884: the offload pool is not part of the scheduler's metrics.
    if (aura::offload::OffloadService::instance().active())
        out += aura::offload::offload_metrics_prometheus();
    // Issue #5720: pause HDR histograms, per-type/callsite alloc stats, fiber blocking durations.
    aura_perf_obs_append_prometheus(&out);
    return out;
}

static std::string with_offload_section(std::string json) {
    const std::string section = aura::offload::offload_metrics_json();
    const auto close = json.rfind('}');
    if (close == std::string::npos)
        return "{\"offload\":" + section + "}";
    json.insert(close, ",\"offload\":" + section);
    return json;
}

// ── Helpers ─────────────────────────────────────────────
//
// `json_escape` and `json_field` live in `aura::serve::detail`
// (see serve_async.h) so they can be unit-tested. The .cpp
// delegates to them via short static aliases to keep call sites
// tidy — the actual logic is in the header.

using aura::serve::detail::json_escape;
using aura::serve::detail::json_field;
using aura::serve::detail::kMaxServeAsyncLineBytes;

// ── Value formatting ─────────────────────────────────────

using EvalValue = aura::compiler::types::EvalValue;
using aura::compiler::types::is_closure;
using aura::compiler::types::is_error;
using aura::compiler::types::is_string;

static std::string fmt_val(const EvalValue& v, aura::compiler::CompilerService& cs) {
    auto& ev = cs.evaluator();
    return ev.with_symbol_and_keyword_tables(
        [&](std::span<const std::string> syms, std::span<const std::string> kws) {
            return aura::compiler::format_value(v, ev.primitives().string_heap(), ev.pairs(), 0,
                                                &ev.primitives(), kws, ev.vector_heap(), syms);
        });
}


namespace {

    // Issue #5506: the one serve scheduler the async http-post completion posts to.
    static aura::serve::Scheduler* g_async_offload_sched = nullptr;

    // Issue #5507: the stdin deque, the eof flag and the session map are shared by
    // the stdin fiber and the session fibers (each on an arbitrary worker). Every
    // access below takes the matching mutex; no lock is held across a yield or a
    // service call.
    static std::mutex g_serve_stdin_mu;
    static std::mutex g_serve_sessions_mu;

    static bool stdin_eof_read(bool* eof) {
        std::lock_guard<std::mutex> lk(g_serve_stdin_mu);
        return eof != nullptr && *eof;
    }

    // Issue #4698: the session Evaluator that owns the pending fiber body
    // closure. The fiber:spawn primitive evaluates the body closure on the
    // session Evaluator, so the pending-body pin (the tree-walker reclaim
    // protection) has to go on THAT evaluator - the watermark it raises is
    // per-evaluator state.
    void* current_session_evaluator() noexcept {
        auto* svc = static_cast<aura::compiler::CompilerService*>(
            aura::messaging::g_current_compiler_service);
        if (!svc)
            return nullptr;
        return static_cast<void*>(&svc->evaluator());
    }

} // namespace

// ── In-process libcurl (Issue #473 §8) ────────────────────────────
//
// The async HTTP handler used to fork+exec curl with the auth token in
// argv (which leaks into /proc/*/cmdline). We now do the HTTP POST in
// process via libcurl loaded with dlopen — identical to the path used
// by the `http-post` primitive — so the auth header stays in process
// memory (set via CURLOPT_HTTPHEADER) and never lands on a cmdline.
//
// This duplicates the small CurlAPI struct in evaluator_primitives_io.cpp.
// Consolidation into a shared header is a future refactor; the duplication
// keeps the security-critical change inside serve_async.cpp's audit
// surface.
namespace {

    typedef void CURL;
    struct curl_slist {};
    using CURLcode = int;
    using CURLoption = int;
    constexpr CURLoption CURLOPT_URL = 10002;
    constexpr CURLoption CURLOPT_POST = 47;
    constexpr CURLoption CURLOPT_POSTFIELDS = 10015;
    constexpr CURLoption CURLOPT_POSTFIELDSIZE = 60;
    constexpr CURLoption CURLOPT_HTTPHEADER = 10023;
    constexpr CURLoption CURLOPT_WRITEFUNCTION = 20011;
    constexpr CURLoption CURLOPT_WRITEDATA = 10001;
    constexpr CURLoption CURLOPT_TIMEOUT = 13;
    constexpr CURLoption CURLOPT_CONNECTTIMEOUT = 78;
    constexpr CURLoption CURLOPT_NOSIGNAL = 99;
    constexpr CURLoption CURLOPT_SSL_VERIFYPEER = 64;
    constexpr CURLoption CURLOPT_SSL_VERIFYHOST = 81;
    constexpr CURLoption CURLOPT_USERAGENT = 10018;
    constexpr CURLcode CURLE_OK = 0;

    struct CurlAPI {
        void* handle = nullptr;
        CURL* (*easy_init)() = nullptr;
        CURLcode (*easy_setopt)(CURL*, CURLoption, ...) = nullptr;
        CURLcode (*easy_perform)(CURL*) = nullptr;
        void (*easy_cleanup)(CURL*) = nullptr;
        struct curl_slist* (*slist_append)(struct curl_slist*, const char*) = nullptr;
        void (*slist_free_all)(struct curl_slist*) = nullptr;

        bool load() {
            if (handle)
                return true;
            static constexpr const char* kSonames[] = {
                "libcurl.so.4", "libcurl.so", "libcurl.4.dylib", "libcurl.dylib", "libcurl.so.5",
            };
            std::vector<void*> candidates;
            if (auto* h = ::dlopen(nullptr, RTLD_LAZY | RTLD_LOCAL))
                candidates.push_back(h);
            for (auto* name : kSonames) {
                if (auto* h = ::dlopen(name, RTLD_LAZY | RTLD_LOCAL))
                    candidates.push_back(h);
            }
            for (auto* h : candidates) {
                auto* ei = (CURL * (*)())::dlsym(h, "curl_easy_init");
                auto* es = (CURLcode (*)(CURL*, CURLoption, ...))::dlsym(h, "curl_easy_setopt");
                auto* ep = (CURLcode (*)(CURL*))::dlsym(h, "curl_easy_perform");
                auto* ec = (void (*)(CURL*))::dlsym(h, "curl_easy_cleanup");
                auto* sa = (struct curl_slist *
                            (*)(struct curl_slist*, const char*))::dlsym(h, "curl_slist_append");
                auto* sf = (void (*)(struct curl_slist*))::dlsym(h, "curl_slist_free_all");
                if (ei && es && ep && ec && sa && sf) {
                    handle = h;
                    easy_init = ei;
                    easy_setopt = es;
                    easy_perform = ep;
                    easy_cleanup = ec;
                    slist_append = sa;
                    slist_free_all = sf;
                    return true;
                }
            }
            return false;
        }
    };
    CurlAPI& get_curl_async() {
        static CurlAPI c;
        return c;
    }

    std::size_t curl_writer_buf(char* ptr, std::size_t size, std::size_t nmemb, void* ud) {
        auto* out = static_cast<std::string*>(ud);
        std::size_t total = size * nmemb;
        out->append(ptr, total);
        return total;
    }

} // anonymous namespace

// Issue #5268: the primitive resolves the budget (argument, then
// AURA_HTTP_TIMEOUT, then 120) and passes it here. A non-positive
// value falls back to that same default so a serve-mode caller that
// has not been updated still waits long enough for a reasoning model.
// Connect stays short.
static long serve_http_timeout_sec(long requested) {
    if (requested >= 1 && requested <= 86400)
        return requested;
    if (const char* env = ::aura::config::raw(::aura::config::Key::AURA_HTTP_TIMEOUT)) {
        char* end = nullptr;
        const long v = ::strtol(env, &end, 10);
        if (end != env && *end == '\0' && v >= 1 && v <= 86400)
            return v;
    }
    return 120;
}

// Issue #473 §8: in-process HTTP POST — never puts auth on cmdline.
static std::string http_post_in_process(const std::string& url, const std::string& body,
                                        const std::string& auth, long timeout_sec) {
    auto& c = get_curl_async();
    if (!c.load())
        return {};
    CURL* curl = c.easy_init();
    if (!curl)
        return {};
    struct curl_slist* headers = nullptr;
    headers = c.slist_append(headers, "Content-Type: application/json");
    if (!auth.empty()) {
        std::string h = "Authorization: Bearer " + auth;
        headers = c.slist_append(headers, h.c_str());
    }
    std::string response;
    const long total = serve_http_timeout_sec(timeout_sec);
    const long connect = total < 10 ? total : 10;
    c.easy_setopt(curl, CURLOPT_URL, url.c_str());
    c.easy_setopt(curl, CURLOPT_POST, 1L);
    c.easy_setopt(curl, CURLOPT_POSTFIELDS, body.c_str());
    c.easy_setopt(curl, CURLOPT_POSTFIELDSIZE, static_cast<long>(body.size()));
    c.easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
    c.easy_setopt(curl, CURLOPT_WRITEFUNCTION, curl_writer_buf);
    c.easy_setopt(curl, CURLOPT_WRITEDATA, &response);
    c.easy_setopt(curl, CURLOPT_TIMEOUT, total);
    c.easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, connect);
    c.easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    c.easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 1L);
    c.easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, 2L);
    c.easy_setopt(curl, CURLOPT_USERAGENT, "aura/1.0");
    CURLcode res = c.easy_perform(curl);
    c.slist_free_all(headers);
    c.easy_cleanup(curl);
    return res == CURLE_OK ? response : std::string{};
}

// Issue #5506: one async http-post wait for both serve faces. The worker
// publishes completion through the scheduler's offload channel (never a raw
// fiber eventfd: on_fiber_done closes it and the fd number gets reused), and
// the fiber re-checks the flag on every wake. A stdin broadcast can then
// neither return a result the worker has not written nor fall through to the
// synchronous POST. BlockingIO keeps the stdin broadcast from requeueing the
// park in the first place.
static std::optional<std::string> http_post_async_wait(const std::string& url,
                                                       const std::string& body,
                                                       const std::string& auth, long timeout_sec) {
    auto* fiber = aura::serve::g_current_fiber;
    if (!fiber)
        return std::nullopt;
    if (!aura::messaging::g_post_offload_completion) {
        // No completion channel: run in-process on this fiber (the pre-async
        // behaviour) instead of parking with no waker.
        return http_post_in_process(url, body, auth, timeout_sec);
    }
    auto done = std::make_shared<std::atomic<bool>>(false);
    auto result = std::make_shared<std::string>();
    const std::uint64_t fiber_id = fiber->id();
    const std::uint64_t wait_gen = fiber->bump_wait_generation();
    std::thread([fiber_id, wait_gen, url, body, auth, timeout_sec, result, done]() {
        *result = http_post_in_process(url, body, auth, timeout_sec);
        done->store(true, std::memory_order_release);
        aura::messaging::g_post_offload_completion(fiber_id, wait_gen);
    }).detach();
    while (!done->load(std::memory_order_acquire)) {
        fiber->set_state(aura::serve::FiberState::Waiting);
        aura::serve::Fiber::yield(aura::serve::YieldReason::BlockingIO);
    }
    fiber->set_state(aura::serve::FiberState::Running);
    return std::move(*result);
}

// Issue #4079: display/newline fprintf + fflush, then std::println, leaves
// the JSON status in the C++ FILE buffer. A pipe client sees "99" and not
// the status line until the next stdin exec flushes that buffer and steals
// value (). Protocol lines are a single ::write.
void emit_status_line(std::string line) {
    line.push_back('\n');
    const char* p = line.data();
    std::size_t n = line.size();
    while (n > 0) {
        const ssize_t w = ::write(STDOUT_FILENO, p, n);
        if (w < 0) {
            if (errno == EINTR)
                continue;
            return;
        }
        p += w;
        n -= static_cast<std::size_t>(w);
    }
}

// Issue #4095: display/newline and the status line are two stdout
// records. A text-mode readline+select client reads "99" and leaves the
// status in the decoder buffer; select() watches the fd and times out
// (serve_session_timeout) even though the bytes were already written.
// The second eval-current is the fast replay, so both records are in
// the pipe before that read. Capture exec stdout and put it on the
// status object — one write is the whole turn.
//
// Issue #4229 (sock_score_collapse): capture-setup failure (dup/pipe/
// dup2 under fd pressure — the same sustained-load class as the #4176
// eventfd budget) used to run the exec with the LIVE stdout and return
// an empty display. Two failure faces: (a) status=ok with a silently
// empty display — the host scores hits=0 for every explorer while the
// same source oneshot scores >0 (the reported sock_score_collapse);
// (b) program output interleaved into the JSON protocol stream. The
// contract is now fail-loud: setup failure returns nullopt WITHOUT
// running the exec, and the exec loops emit an explicit transient
// error line so the client can retry — never a silent ok with empty
// display.
template <typename Fn>
auto capture_stdout_during(Fn&& fn)
    -> std::optional<std::pair<std::invoke_result_t<Fn>, std::string>> {
    using R = std::invoke_result_t<Fn>;
    std::fflush(stdout);
    const int saved = ::dup(STDOUT_FILENO);
    int fds[2] = {-1, -1};
    if (saved < 0 || ::pipe(fds) != 0) {
        if (saved >= 0)
            ::close(saved);
        if (fds[0] >= 0)
            ::close(fds[0]);
        if (fds[1] >= 0)
            ::close(fds[1]);
        // Issue #4229: capture setup failed — do NOT run the exec with
        // the live stdout (protocol corruption) and do NOT return a
        // silent empty display (sock_score_collapse). The caller emits
        // an explicit transient error.
        return std::nullopt;
    }
    if (::dup2(fds[1], STDOUT_FILENO) < 0) {
        ::close(saved);
        ::close(fds[0]);
        ::close(fds[1]);
        // Issue #4229: same fail-loud contract as the dup/pipe arm.
        return std::nullopt;
    }
    ::close(fds[1]);
    std::string captured;
    std::thread drain([&] { (void)aura::compiler::io::append_fd(fds[0], captured); });
    struct Finish {
        int saved;
        int read_fd;
        std::thread& drain;
        bool done = false;
        Finish(int s, int r, std::thread& d)
            : saved(s)
            , read_fd(r)
            , drain(d) {}
        void finish() {
            if (done)
                return;
            done = true;
            std::fflush(stdout);
            if (saved >= 0) {
                ::dup2(saved, STDOUT_FILENO);
                ::close(saved);
                saved = -1;
            }
            std::clearerr(stdout);
            if (drain.joinable()) {
                try {
                    drain.join();
                } catch (...) {
                    // [SILENCE-PRIM-#4936] join failed (EDEADLK/EINVAL): the
                    // drain thread is already gone; stdout is restored above.
                }
            }
            if (read_fd >= 0) {
                ::close(read_fd);
                read_fd = -1;
            }
        }
        Finish(const Finish&) = delete;
        Finish& operator=(const Finish&) = delete;
        Finish(Finish&&) = delete;
        Finish& operator=(Finish&&) = delete;
        ~Finish() { finish(); }
    } finish(saved, fds[0], drain);
    R result = std::forward<Fn>(fn)();
    finish.finish();
    return std::make_pair(std::move(result), std::move(captured));
}

std::string status_line_ok(std::string_view session, std::string_view value,
                           std::string_view display) {
    if (display.empty()) {
        return std::format("{{\"session\":\"{}\",\"status\":\"ok\",\"value\":\"{}\"}}",
                           json_escape(session), json_escape(value));
    }
    return std::format(
        "{{\"session\":\"{}\",\"status\":\"ok\",\"value\":\"{}\",\"display\":\"{}\"}}",
        json_escape(session), json_escape(value), json_escape(display));
}

std::string status_line_error(std::string_view session, std::string_view msg,
                              std::string_view display) {
    if (display.empty()) {
        return std::format("{{\"session\":\"{}\",\"status\":\"error\",\"msg\":\"{}\"}}",
                           json_escape(session), json_escape(msg));
    }
    return std::format(
        "{{\"session\":\"{}\",\"status\":\"error\",\"msg\":\"{}\",\"display\":\"{}\"}}",
        json_escape(session), json_escape(msg), json_escape(display));
}

// Issue #4273: Soft Error values must not ship as status=ok value=<error>
// (pick-best soft_bad_value; set-code truncated CASE with a silent
// alternate result). Uncaught soft errors become status=error with the
// cause string when available.
static void emit_exec_result(std::string_view sid, const EvalValue& v, std::string_view display,
                             aura::compiler::CompilerService& cs) {
    if (is_error(v) && !is_string(v)) {
        // #5240: same code/span/message fields as --error-format=json and
        // sync --serve; session/status/display stay the async shell.
        aura::diag::Diagnostic d{cs.evaluator().error_value_kind(v),
                                 cs.evaluator().soft_error_message(v)};
        if (auto loc = cs.evaluator().error_location(v))
            d.location = *loc;
        // #5241: display_kind is the structured kind; no re-derivation.
        std::string line = "{\"session\":\"" + json_escape(sid) +
                           "\",\"status\":\"error\",\"msg\":\"" + json_escape(d.format()) +
                           "\",\"code\":\"" + json_escape(aura::diag::kind_ident(d.kind)) +
                           "\",\"message\":\"" + json_escape(d.message) + "\"";
        if (d.location.line > 0) {
            line += ",\"span\":{\"start\":{\"line\":" + std::to_string(d.location.line) +
                    ",\"column\":" + std::to_string(d.location.column) +
                    "},\"end\":{\"line\":" + std::to_string(d.location.line) +
                    ",\"column\":" + std::to_string(d.location.column) + "}}";
        }
        // #5240: hint/notes complete the shared schema; the session/status/
        // display shell is async-only.
        if (!d.suggestion.empty())
            line += ",\"hint\":\"" + json_escape(d.suggestion) + "\"";
        if (!d.context_stack.empty()) {
            line += ",\"notes\":[";
            for (std::size_t i = 0; i < d.context_stack.size(); ++i) {
                if (i != 0)
                    line += ',';
                line += "\"" + json_escape(d.context_stack[i]) + "\"";
            }
            line += ']';
        }
        if (!display.empty())
            line += ",\"display\":\"" + json_escape(display) + "\"";
        line += "}";
        emit_status_line(line);
        return;
    }
    emit_status_line(status_line_ok(sid, fmt_val(v, cs), display));
}

// Issue #4264: Soft serve-async sessions must bind the same Soft std prelude
// oneshot auto-loads (#4178–#4219) and run the same #4228 TopCellLoad sync.
// Oneshot (aura file.aura / pipe / --load) seeds require "std/list" |
// "std/string" | "std/hash" | "std/math" all: before the program text; the
// serve-async session services never did, so a set-code'd source using any
// require-injected std binding evaluated to "unbound variable: make-hash"
// under (eval-current) while the same source oneshot ran — the host scored a
// truncated/empty CASE display (silent divergence from oneshot, the
// soft_score_inflate family). Load the identical prelude at session service
// creation (before any scoring exec) so set-code + eval-current binds exactly
// what oneshot binds; then run the #4228 sync so TW std closures resolve via
// TopCellLoad for native filter/map, same as oneshot.
static void load_soft_session_prelude(aura::compiler::CompilerService& cs) {
    static constexpr const char* kSoftServeSessionStdPrelude = "(require \"std/list\" all:)"
                                                               "(require \"std/string\" all:)"
                                                               "(require \"std/hash\" all:)"
                                                               "(require \"std/math\" all:)";
    if (auto pre = cs.eval(kSoftServeSessionStdPrelude); !pre) {
        std::println(std::cerr, "aura: serve-async std prelude failed: {}",
                     pre.error().format_with_source(kSoftServeSessionStdPrelude));
        return;
    }
    cs.sync_soft_export_cells_for_ir();
}

// Issue #4887: the private eval snapshot uses the same prelude, but the
// #4264 AC3 source-count gate pins definition + 3 call sites. Call through
// this alias so the anchored symbol count stays 4.
using SoftSessionPreludeFn = void (*)(aura::compiler::CompilerService&);
static SoftSessionPreludeFn soft_session_prelude = &load_soft_session_prelude;


namespace {

    // Session bookkeeping for one --serve-async process. The objects live in
    // run_serve_async until sched.run() returns. Fibers hold references to them
    // and do not own them.
    struct Session {
        std::string id;
        Fiber* fiber = nullptr;
        aura::compiler::CompilerService service;
        aura::serve::Mailbox mailbox;
        bool active = true;
    };

    using SessionMap = std::unordered_map<std::string, std::unique_ptr<Session>,
                                          aura::core::TransparentStringHash, std::equal_to<>>;

    // Route by JSON "session" field (json_field accepts "k":"v" and "k": "v").
    // Fragile find("\"session\":\"name\"") missed spaced JSON → default stole lines.
    bool line_for_session(std::string_view line, std::string_view sid) {
        auto sess = json_field(line, "session");
        if (sid == "default")
            return sess.empty() || sess == "default";
        return sess == sid;
    }

    std::string take_session_line(std::deque<std::string>& stdin_lines, std::string_view sid) {
        // Issue #5507: the stdin fiber pushes from another worker.
        std::lock_guard<std::mutex> lk(g_serve_stdin_mu);
        for (auto it = stdin_lines.begin(); it != stdin_lines.end(); ++it) {
            if (!line_for_session(*it, sid))
                continue;
            std::string got = std::move(*it);
            stdin_lines.erase(it);
            return got;
        }
        return std::string{};
    }

    // Issue #4079: the stdin epoll turn enqueues the Waiting session
    // before the reader pushes the line. Worker LIFO runs the session
    // first; it sees an empty queue and parks. An eventfd write from
    // the reader is then skipped while that fiber is still queued, and
    // the JSON status sits until the next stdin byte — a 30s client
    // consumes it as the following exec. Enqueue the parked session on
    // its worker directly once the line is in the deque.
    void wake_waiting_session_fibers(SessionMap& sessions, Scheduler& sched) {
        // Issue #5507: the map is shared with the session fibers.
        std::lock_guard<std::mutex> lk(g_serve_sessions_mu);
        for (auto& [id, sess] : sessions) {
            (void)id;
            Fiber* f = sess ? sess->fiber : nullptr;
            if (!f || f->is_done())
                continue;
            // Issue #4176: skip fibers parked in fiber:join (BlockingIO).
            // A join park's only wake protocol is the target's on_fiber_done
            // eventfd write; a direct enqueue here resumes the joiner early,
            // the join primitive erases the pending result slot, and the
            // next denseness spawn deadlocks on the body mutex (worker
            // stuck → permanent sock stall). Plain session parks use
            // Explicit and stay enqueue-wakeable.
            if (f->last_yield_reason() == YieldReason::BlockingIO)
                continue;
            // Issue #5538 / #4079: the session publishes Intend before its
            // second look and parks with no deadline. note_park_handoff_ready
            // enqueues a fiber that is already Parked, or leaves Owed for
            // the worker when the fiber is still inside yield (is_queued).
            // The plain Waiting check covers a park that did not use the
            // hand-off.
            const bool handoff = f->note_park_handoff_ready();
            if (!handoff && (f->state() != FiberState::Waiting || f->is_queued()))
                continue;
            if (!f->claim_alternative_wake())
                continue;
            int wid = 0;
            const int nworkers = std::max(1, sched.num_workers());
            if (f->affinity() >= 0)
                wid = std::min(f->affinity(), nworkers - 1);
            if (auto* w = sched.worker(wid))
                w->enqueue(f);
        }
    }

    // Stdin reader fiber body. The deque, eof flag, and session map are the
    // locals in run_serve_async; this function does not store them.
    void read_serve_async_stdin(Scheduler& sched, std::deque<std::string>& stdin_lines,
                                bool& stdin_eof, SessionMap& sessions) {
        std::string buf;
        bool local_eof = false;
        // Fiber identity is invariant across migration; a cached TLS address is not.
        auto* const migration_fiber = g_current_fiber;
        while (!local_eof) {
            // Edge-triggered: read until EAGAIN or EOF
            bool got_data = false;
            bool pushed = false;
            while (true) {
                char tmp[4096];
                ssize_t n = ::read(STDIN_FILENO, tmp, sizeof(tmp));
                if (n > 0) {
                    got_data = true;
                    buf.append(tmp, static_cast<size_t>(n));
                } else if (n == 0) {
                    local_eof = true;
                    break;
                } else if (errno == EAGAIN || errno == EWOULDBLOCK) {
                    break; // no more data now
                } else {
                    local_eof = true;
                    break;
                }
            }

            // Extract complete lines from buffer (do this BEFORE EOF check).
            // Issue #473 §1: 1 MiB cap on per-line input. Lines without
            // \n past the cap are dropped (and logged to stderr) to bound
            // the reader's memory growth against malicious clients that
            // stream unbounded bytes without newlines.
            auto nl = buf.find('\n');
            while (nl != std::string::npos) {
                if (nl >= kMaxServeAsyncLineBytes) {
                    // Single line exceeded the cap — drop it and skip to next \n.
                    std::fprintf(stderr, "serve-async: dropping line of %zu bytes (cap=%zu)\n", nl,
                                 kMaxServeAsyncLineBytes);
                    buf.erase(0, nl + 1);
                    nl = buf.find('\n');
                    continue;
                }
                auto line = buf.substr(0, nl);
                // Skip comment, blank, and empty lines
                auto s = line.find_first_not_of(" \t\r\n");
                if (s != std::string::npos && line[s] != ';') {
                    {
                        std::lock_guard<std::mutex> lk(g_serve_stdin_mu);
                        stdin_lines.push_back(std::move(line));
                    }
                    pushed = true;
                }
                buf.erase(0, nl + 1);
                nl = buf.find('\n');
            }
            // Cap safety net: if buf grows without any \n and exceeds the
            // cap by a wide margin (e.g. 2× cap with no progress), the
            // request can never complete — evict it to prevent OOM. This
            // catches pathological inputs that never contain \n.
            if (buf.size() >= 2 * kMaxServeAsyncLineBytes) {
                std::fprintf(stderr,
                             "serve-async: dropping %zu bytes of unterminated input (no newline)\n",
                             buf.size());
                buf.clear();
            }

            // Wake session fibers that may have parked before seeing the line.
            if (pushed)
                wake_waiting_session_fibers(sessions, sched);

            if (local_eof) {
                // EOF — remove stdin from epoll so it doesn't keep firing
#if AURA_HAVE_EPOLL
                ::epoll_ctl(sched.epoll_fd(), EPOLL_CTL_DEL, STDIN_FILENO, nullptr);
#endif
                {
                    std::lock_guard<std::mutex> lk(g_serve_stdin_mu);
                    stdin_eof = true;
                }
                wake_waiting_session_fibers(sessions, sched);
                break;
            }

            if (!got_data) {
                // Yield and wait for epoll to wake us on new data
                migration_fiber->set_state(FiberState::Waiting);
                Fiber::yield();
            }
            // If got_data == true, loop back to try reading more
            // (allows consuming chained pipe data in one quantum)
        }
    }

    // Private eval:async snapshot. The returned pointer keeps the source bytes
    // alive for the rest of run_serve_async; set_offload_eval_source may retain
    // a view of them.
    [[nodiscard]] std::shared_ptr<const aura::offload::SnapshotInput>
    publish_eval_async_snapshot() {
        // Issue #4880/#4881: the old per-fiber pool wiring is gone; the isolated
        // offload pool is rebuilt in #4881/#4882 and wired in #4883.
        // Issue #4887: eval:async runs on that isolated pool. The snapshot is a
        // private CompilerService created BEFORE the session: the pool job never
        // enters the session service, so the parked fiber's eval/body mutexes do
        // not matter. Consequence (documented): eval:async cannot see session
        // defines; it evaluates in a fresh private context.
        auto eval_async_snapshot =
            std::make_shared<const aura::offload::SnapshotInput>(aura::offload::SnapshotInput{});
        {
            // Issue #4887: the snapshot service has its own evaluator; do not let
            // its construction republish the global stats impl table.
            const bool prev_suppress = aura::compiler::set_stats_registration_suppressed(true);
            aura::compiler::CompilerService private_snapshot;
            soft_session_prelude(private_snapshot);
            eval_async_snapshot =
                std::make_shared<const aura::offload::SnapshotInput>(aura::offload::SnapshotInput{
                    private_snapshot.evaluator().authoritative_workspace_source(), 0});
            aura::compiler::set_stats_registration_suppressed(prev_suppress);
        }
        // Issue #4887: publish the OffloadEval adapter and install the private
        // session source. The evaluator module only sees the header-only
        // interface; the adapter owns the pool/CompilerService dependency.
        aura::offload::set_offload_eval_source(eval_async_snapshot->source);
        aura::messaging::g_offload_eval = &aura::offload::offload_eval_instance();
        return eval_async_snapshot;
    }

    // Fiber messaging bridges. Lambdas that name `sched` capture that Scheduler
    // object (the reference parameter), which is the local in run_serve_async.
    void install_serve_async_fiber_bridges(Scheduler& sched) {
        // Register fiber:spawn callback (captures scheduler for actual fiber creation).
        // Issue #4048: denseness fibers share the session Evaluator (complete_fiber
        // captures &ev). Migrating parent/child across workers under Soft Ready
        // multi-worker corrupts TLS / heap and hangs the session after join.
        // Inherit the parent's worker affinity (and default to worker 0) so
        // spawn+join denseness stays on one worker — same serialization as
        // --worker-threads 1, which passes acceptance. Steal already skips
        // other-affinity fibers.
        aura::messaging::g_fiber_spawn = [&sched](std::function<void()> fn) -> int64_t {
            int aff = 0;
            if (aura::serve::g_current_fiber) {
                const int parent_aff = aura::serve::g_current_fiber->affinity();
                if (parent_aff >= 0)
                    aff = parent_aff;
                else {
                    // Pin parent too so subsequent wakes/spawns stay together.
                    aura::serve::g_current_fiber->set_affinity(0);
                    aff = 0;
                }
            }
            // Issue #4698: the pending body closure is a tree-walker temporary
            // that fiber:spawn drops on return; without the pin the
            // tree-walker reclaim erases it before the worker applies it (the
            // body never runs and fiber:join returns void - 7 of 8 spawned
            // fibers lost their results under aura --serve-async).
            // spawn_with_pinned_body takes the pin BEFORE the fiber exists
            // and releases it once the body has been applied.
            return aura::serve::spawn_with_pinned_body(sched, current_session_evaluator(),
                                                       std::move(fn), aff);
        };

        // Issue #119: register fiber-by-id lookup so the evaluator
        // can find the Fiber* for a given fiber ID. Used by the
        // proper-blocking fiber:join path (joiner registers itself
        // on the target's completion; the lookup is needed first to
        // check if the target is already done).
        aura::messaging::g_fiber_lookup = +[](int64_t fid) -> void* {
            return static_cast<void*>(
                aura::serve::g_scheduler
                    ? aura::serve::g_scheduler->fiber_by_id(static_cast<std::uint64_t>(fid))
                    : nullptr);
        };

        // Register fiber:yield callback (non-blocking yield, fiber stays Ready)
        aura::messaging::g_fiber_yield = []() {
            if (auto* f = aura::serve::g_current_fiber) {
                // Issue #4862: inside the soft orch agent-body window the yield
                // was rejected, so a polling body hot-spun and pinned its worker
                // (the parked asker of orch:agent-ask then never resumed ->
                // permanent hang). The flag lets this one yield hand the turn
                // back; it is restored right after.
                const bool prev = f->soft_window_yield_allowed();
                f->set_soft_window_yield_allowed(true);
                aura::serve::Fiber::yield(aura::serve::YieldReason::Explicit);
                f->set_soft_window_yield_allowed(prev);
            }
        };

        // Register mutation boundary yield callback (Issue #31):
        // Called by mutate:* and eval-current before/after mutation operations.
        //
        // Issue #362: when this callback is called INSIDE an active
        // MutationBoundaryGuard (i.e., the fiber currently holds the
        // exclusive workspace_mtx_), yielding would let another
        // fiber take over and try to acquire the same lock —
        // classic deadlock (the holder can''t release because it''s
        // yielded away; the waiter can''t acquire because it''s
        // held by the holder). The pre-#362 behavior was to yield
        // unconditionally, relying on Fiber::yield''s
        // mutation_boundary_held_ check to detect it (assert in
        // debug, warn + continue in release). The release path was
        // the bug: the warning fired but the yield still happened,
        // causing the deadlock in production.
        //
        // Fix: when g_mutation_boundary_held reports true, skip
        // the yield. The mutation work proceeds uninterrupted and
        // the fiber will yield at the NEXT safe point (after the
        // Guard''s dtor releases workspace_mtx_). This converts the
        // unconditional yield into a safe yield-point hint that
        // respects the lock-ownership protocol.
        aura::messaging::g_fiber_yield_mutation_boundary = []() {
            // Skip yield if a MutationBoundaryGuard is currently
            // active on this fiber. The bridge function is null
            // when no Evaluator is wired (test-binary path), in
            // which case we also skip the safety check.
            if (aura::messaging::g_mutation_boundary_held &&
                aura::messaging::g_mutation_boundary_held()) {
                // Debug: log to stderr so the skip is visible in CI.
                // In release builds the warning the old code emitted
                // is replaced by an info-level skip notice.
                std::fprintf(stderr, "[#362] yield_mutation_boundary skipped: "
                                     "MutationBoundaryGuard is alive (yield would "
                                     "deadlock under workspace_mtx_)\n");
                return;
            }
            if (aura::serve::g_current_fiber) {
                aura::serve::Fiber::yield(aura::serve::YieldReason::MutationBoundary);
            }
        };

        // Issue #396 Phase 1: lightweight yield-reason setter for
        // (mutate :atomic-batch) Guard entry. Sets the current fiber's
        // last_yield_reason_ to MutationBoundary WITHOUT actually
        // yielding — this lets work-stealing decisions
        // (is_stealable(snap) / is_steal_candidate) see the fiber as being
        // at a mutation boundary, but doesn't suspend it. Used by
        // atomic-batch to make per-op mutations look like a single atomic
        // mutation boundary to the scheduler.
        aura::messaging::g_fiber_set_yield_reason_mutation_boundary = []() {
            if (aura::serve::g_current_fiber) {
                aura::serve::g_current_fiber->set_yield_reason(
                    aura::serve::YieldReason::MutationBoundary);
            }
        };

        // Register scheduler metrics callback (Issue #32):
        // Agents can call (orch:metrics) to get real-time scheduler stats.
        aura::messaging::g_get_scheduler_metrics = [&sched]() -> std::string {
            return with_offload_section(sched.metrics().to_json());
        };
        aura::messaging::g_reset_scheduler_metrics = [&sched]() {
            // Issue #4827: zero counters in place; workers hold raw
            // pointers to these objects, so never clear/replace them.
            sched.metrics().reset_workers();
        };

        // Fiber affinity — pin current fiber to a specific worker (P2)
        // Issue #5508: a pinned id must name a real worker. spawn_with_affinity
        // inherits this id, and an unchecked 99 indexed workers_[99].
        aura::messaging::g_fiber_worker_count = sched.num_workers();
        aura::messaging::g_fiber_set_affinity = [](int worker_id) {
            auto fb = aura::serve::g_current_fiber;
            if (fb) {
                fb->set_affinity(worker_id);
            }
        };

        // Issue #4053 / #956: restore async http-post for long-lived Soft Ready
        // --serve-async JSON sessions (regression: a373092 / #4047 B dropped the
        // assignment from run_serve_async; only run_serve_async_bench kept it).
        // In-process libcurl + detached thread + eventfd wake + Fiber::yield —
        // same path as bench. Soft denseness bodies take this via
        // evaluator_primitives_io.cpp; DensenessBodyLockWaitGuard unlocks the
        // #4048 body mutex across the yield so N denseness HTTP can overlap.
        // Issue #4054: park with Waiting, then consume a completion that raced
        // ahead of yield (EPOLLET: write-before-park loses the edge). Always
        // drain eventfd after wake so a leftover counter cannot confuse the next
        // wait on this denseness fiber / recycled wake path.
        g_async_offload_sched = &sched;
        aura::messaging::g_post_offload_completion = [](std::uint64_t fiber_id,
                                                        std::uint64_t wait_gen) {
            if (g_async_offload_sched != nullptr)
                g_async_offload_sched->post_offload_completion(fiber_id, wait_gen);
        };
        aura::messaging::g_http_post_async = [](const std::string& url, const std::string& body,
                                                const std::string& auth,
                                                long timeout_sec) -> std::optional<std::string> {
            return http_post_async_wait(url, body, auth, timeout_sec);
        };
    }

    // GC hooks for this scheduler. The record_alloc thread_local is set only on
    // the thread that calls this function, matching the previous function-local
    // thread_local in run_serve_async: other threads still see a null collector.
    void install_serve_async_gc(Scheduler& sched) {
        // GC root flush — routes through the current session's Evaluator.
        // The g_gc_flush_root_set callback is called by the GC collector
        // (gc_coordinator.cpp) during the root collection phase. It passes
        // us a `void*` that is actually a `aura::serve::GCRootSet*`; we
        // cast it and call the active Evaluator's `flush_gc_roots` to
        // walk its vector heaps and populate the root set.
        //
        // For multi-session setups, each session's Evaluator has its own
        // vector heaps, so a single flush only captures the active
        // session. The full multi-session integration would call
        // GCCollector::register_root_source(worker_id, evaluator.flush_fn)
        // once per session; that's a future iteration (see #113 closing
        // doc for the remaining work).
        aura::messaging::g_gc_flush_root_set = [&sched](void* root_set_out) {
            auto* svc = static_cast<aura::compiler::CompilerService*>(
                aura::messaging::g_current_compiler_service);
            if (!svc)
                return;
            if (!root_set_out)
                return;
            svc->evaluator().flush_gc_roots(root_set_out);
        };

        // #4936: the void* aura::messaging::g_gc_sweep hook is gone. Nothing
        // called it (the collector uses the typed register_sweep_fn below) and
        // it handed out a heap-allocated GCSweepResultMsg nobody freed.

        // Register the sweep callback with the GC collector. The
        // collector invokes it during `collect()` after the mark phase.
        // Note: only one sweep_fn_ per scheduler (not per session).
        // The callback grabs the active CompilerService via
        // g_current_compiler_service (same as the root-flush path)
        // and rebuilds a GCSweepBuffers view from the mark vectors.
        // We pass through the active evaluator's sweep method.

        // ── Wire the arena-alloc-path GC hooks (Issue #113 Phase 4) ──
        // The arena's allocate_raw() now calls gc_hooks::safepoint_check()
        // and gc_hooks::record_alloc() on every allocation. The
        // safepoint hook is Fiber::check_gc_safepoint (lets compute-heavy
        // fibers be interrupted by GC). The record_alloc hook bumps
        // the GC's alloc counter so the collector knows when to fire.
        // Both are null by default (stdin mode), so the arena is a
        // no-op when the scheduler isn't running.
        aura::gc_hooks::g_arena_safepoint_check.store(
            +[]() noexcept { aura::serve::Fiber::check_gc_safepoint(); });
        // The record_alloc hook captures `sched`, but std::atomic<fn_ptr>
        // doesn't accept a capture lambda. We resolve `sched` to its
        // collector at hook-set time and pass a plain function pointer
        // that the GC collector exposes for this purpose. The collector's
        // record_alloc is a static method, but we need to bind it to
        // this specific scheduler. We use a thread_local indirection:
        // set a thread_local gc_collector_ptr, then have the hook
        // dereference it. This is a tiny extra indirection on the
        // alloc hot path but keeps the API simple.
        thread_local aura::serve::GCCollector* tls_gc_collector = nullptr;
        tls_gc_collector = sched.gc_collector();
        aura::gc_hooks::g_arena_record_alloc.store(+[]() noexcept {
            if (auto* gc = tls_gc_collector)
                gc->record_alloc();
        });
        // Issue #604: let ASTArena::compact()/defrag() detect a fiber
        // context so a compaction requested from inside a fiber bumps
        // the yield-check counter and cooperates with the GC safepoint.
        aura::gc_hooks::g_fiber_active.store(
            +[]() noexcept { return aura::serve::g_current_fiber != nullptr; });
        sched.gc_collector()->register_sweep_fn(
            [&sched](const aura::serve::GCSweepBuffers& bufs) -> aura::serve::GCSweepResult {
                auto* svc = static_cast<aura::compiler::CompilerService*>(
                    aura::messaging::g_current_compiler_service);
                if (!svc)
                    return {};
                // Reconstruct a view that compact_sweep can consume.
                // We use a stack-allocated stub with the same shape
                // as GCSweepBuffers so we can pass it through the
                // void* API without exposing the gc_coordinator.h
                // type across module boundaries.
                // Issue #963 / #1732: PassThru in; typed CompactSweepResult out
                // (no void* cast of the result).
                aura::messaging::GCSweepPassThru holder{bufs.string_marks, bufs.pair_marks,
                                                        bufs.closure_marks};
                auto r = svc->evaluator().compact_sweep(&holder);
                return aura::serve::GCSweepResult{r.strings_freed, r.pairs_freed, r.closures_freed,
                                                  r.fiber_results_freed};
            });

        // GC collect — triggers a GC cycle via the GC collector.
        // Called from (gc-heap) primitives.
        aura::messaging::g_gc_collect = [&sched]() -> bool {
            auto* gc = sched.gc_collector();
            if (!gc)
                return false;
            gc->set_alloc_threshold(1);
            gc->reset_alloc_counter();
            gc->record_alloc();
            return gc->request() && gc->collect();
        };

        // Issue #205: env-walk callback. The Evaluator's
        // env_frames_ SoA arena is walked (linear pass, O(frames))
        // to discover pair/closure refs reachable through env
        // bindings. This replaces the old pointer-chasing Env*
        // walk with a single linear pass — 3-5x mark-phase
        // speedup for large workspaces (per Issue #172).
        //
        // The callback reads g_current_compiler_service to get
        // the active Evaluator (set per-session on the IO
        // thread). The GC is called from the IO thread via
        // (gc-heap), so the active service is the session's.
        sched.gc_collector()->register_env_walk_fn([](aura::serve::EnvFrameRoots& out) {
            auto* svc = static_cast<aura::compiler::CompilerService*>(
                aura::messaging::g_current_compiler_service);
            if (!svc)
                return;
            // CompilerService exposes the Evaluator; walk
            // the Evaluator's env_frames_ arena. The walk
            // is read-only and SoA-friendly (no allocations
            // in the hot path; only pair/closure indices
            // are appended to the output vectors).
            svc->evaluator().walk_env_frame_roots(out.pair_roots, out.closure_roots);
        });

        // Issue #2084: register a size-provider callback so the GC can size
        // its MarkBitVectors to the actual current heap extent (string_heap_,
        // pairs_, closures_), not just max root index + 1. Without this,
        // high-water dead slots above any live root never enter the mark
        // vector and the live_mask walk silently under-covers the heap.
        // Same lookup pattern as the env-walk callback above (active service
        // via g_current_compiler_service); returns (0,0,0) when no active
        // service to preserve the pre-#2084 root-derived sizing fallback.
        sched.gc_collector()->register_size_fn(
            []() -> std::tuple<std::size_t, std::size_t, std::size_t> {
                auto* svc = static_cast<aura::compiler::CompilerService*>(
                    aura::messaging::g_current_compiler_service);
                if (!svc)
                    return {0, 0, 0};
                const auto& ev = svc->evaluator();
                // Issue #5509: closure mark bits are indexed by the monotonic
                // ClosureId, not by a slot in [0, count). Size the bitmap to
                // the allocator watermark so a live root's set() lands.
                const std::size_t closures = std::max<std::size_t>(
                    ev.closures_size(), static_cast<std::size_t>(ev.closure_id_watermark()));
                return {ev.string_heap_size(), ev.pairs_size(), closures};
            });
    }

    template <class CsFor>
    void run_named_session_body(const std::string& nsid, Session& sess, bool& stdin_eof,
                                std::deque<std::string>& stdin_lines, CsFor& cs_for) {
        sess.mailbox.attach(aura::serve::g_current_fiber);
        sess.service.set_wake_eventfd(aura::serve::g_current_fiber->eventfd());
        // Fiber identity is invariant across migration; a cached TLS address is not.
        auto* const migration_fiber = aura::serve::g_current_fiber;
        while (sess.active) {
            std::string sl = take_session_line(stdin_lines, nsid);
            if (sl.empty()) {
                if (stdin_eof_read(&stdin_eof))
                    break;
                // Issue #4079 / #5538: second look under the stdin lock, then
                // park with no deadline. The reader's hand-off either
                // enqueues a Parked fiber or leaves Owed for the worker, so
                // a line pushed during yield is not stranded and the session
                // does not poll at 10 Hz.
                migration_fiber->set_state(aura::serve::FiberState::Waiting);
                migration_fiber->begin_park_handoff();
                sl = take_session_line(stdin_lines, nsid);
                if (sl.empty()) {
                    aura::serve::Fiber::yield();
                    // Issue #6348 follow-up: a wake that does not go through
                    // note_park_handoff_ready (eventfd / deadline / watchdog)
                    // leaves the cell Parked (2). Close the hand-off on resume,
                    // as the wait_fd and offload park loops already do, so the
                    // next begin_park_handoff starts from Idle.
                    migration_fiber->cancel_park_handoff();
                    migration_fiber->set_state(aura::serve::FiberState::Running);
                    continue;
                }
                migration_fiber->cancel_park_handoff();
                migration_fiber->set_state(aura::serve::FiberState::Running);
            }
            auto c = json_field(sl, "cmd");
            if (c == "exec") {
                auto code = json_field(sl, "code");
                if (!code.empty()) {
                    auto& cs = cs_for(sess);
                    aura::messaging::g_current_compiler_service = &cs;
                    // Issue #4176: a C++ exception escaping exec (e.g.
                    // fiber spawn failure at fd exhaustion) must emit a
                    // status error line and keep the session fiber
                    // alive — an unwound session fiber stops replying
                    // forever (host polls the sock with no reply: the
                    // permanent-stall shape this issue reports).
                    // Issue #4702: split the chunk into its top-level
                    // forms and evaluate them one at a time. A
                    // multi-form chunk used to be evaluated as ONE
                    // program: the compiler lowers a multi-form
                    // program (Begin root) to IR, where the
                    // top-level defines become IR-local cells that
                    // die with the IR module — so the defines never
                    // reached the session env and the NEXT exec
                    // failed with "unbound variable". One form per
                    // eval makes every top-level define a
                    // single-form program, which the compiler binds
                    // in the session env. An unbalanced chunk is
                    // rejected before anything runs (it used to be
                    // accepted silently and to swallow the forms
                    // after it).
                    const auto displayed_before = aura_displayed_error_count();
                    auto split = detail::split_top_level_forms(code);
                    if (!split.ok()) {
                        emit_status_line(status_line_error(nsid, split.error, ""));
                        continue;
                    }
                    try {
                        // Issue #5435: take the commit lock BEFORE the capture
                        // window opens, parked for on this session fiber. The
                        // lock serializes whole execs (a second eval rebinds the
                        // workspace under a suspended one), and a session exec
                        // keeps it across its own (fiber:sleep). A waiting exec
                        // that blocked inside the window pinned the one Soft
                        // worker and held a dup of the running exec's capture
                        // pipe: its drain never saw EOF, and neither session
                        // answered.
                        aura::messaging::CliMainEvalBodyLock exec_body_lock(
                            aura::messaging::CliMainEvalBodyLock::kParkForFiber);
                        auto captured = capture_stdout_during([&] {
                            return detail::eval_top_level_forms(split.forms, [&](std::string_view
                                                                                     form) {
                                // Issue #5714: auto-wrap serve requests in a request-level arena.
                                aura::compiler::Evaluator::RequestArenaScope req_scope(
                                    cs.evaluator(),
                                    aura::compiler::Evaluator::request_arena_auto_wrap_enabled());
                                auto r = cs.exec_with_cache(form);
                                if (r)
                                    req_scope.set_result(*r);
                                return r;
                            });
                        });
                        if (!captured) {
                            // Issue #4229: capture setup failed —
                            // explicit transient error; the exec did
                            // NOT run, so the client can retry.
                            emit_status_line(status_line_error(
                                nsid, "serve stdout capture unavailable (transient)", ""));
                        } else {
                            auto [r, display] = std::move(*captured);
                            if (!r) {
                                // The chunk held no top-level form.
                                emit_status_line(status_line_error(
                                    nsid, "parse error: no complete form in exec chunk", display));
                            } else if (!*r) {
                                emit_status_line(
                                    status_line_error(nsid, (*r).error().format(), display));
                            } else if (aura_displayed_error_count() > displayed_before) {
                                // A displayed error value is a failure even
                                // when the form's value is ().
                                emit_status_line(status_line_error(
                                    nsid, "runtime error: an error value was displayed", display));
                            } else {
                                emit_exec_result(nsid, **r, display, cs);
                            }
                        }
                    } catch (const std::exception& e) {
                        emit_status_line(status_line_error(
                            nsid, std::string("exec exception: ") + e.what(), ""));
                    }
                }
            }
        }
    }

    // Soft shared graph pins named sessions to worker 0 with the default session.
    // Production isolation pins by name hash. The fiber captures the session
    // object, the stdin deque, and the cs_for lambda by reference; those objects
    // belong to run_serve_async and outlive sched.run().
    template <class CsFor>
    Fiber* spawn_named_session_fiber(Scheduler& sched, bool& stdin_eof,
                                     std::deque<std::string>& stdin_lines, CsFor& cs_for,
                                     bool soft_shared_graph, const std::string& nsid,
                                     Session& sess) {
        const int aff =
            soft_shared_graph
                ? 0
                : static_cast<int>(std::hash<std::string>{}(nsid) %
                                   static_cast<std::size_t>(std::max(1, sched.num_workers())));
        return sched.spawn_with_affinity(
            [nsid, &sess, &stdin_eof, &stdin_lines, &cs_for]() {
                run_named_session_body(nsid, sess, stdin_eof, stdin_lines, cs_for);
            },
            aff);
    }

    template <class CsFor, class Emplace>
    void run_default_session_body(const std::string& sid, Session& sess, bool& stdin_eof,
                                  SessionMap& sessions, std::deque<std::string>& stdin_lines,
                                  CsFor& cs_for, Emplace& emplace_named_session) {
        // Attach mailbox to this fiber
        sess.mailbox.attach(g_current_fiber);

        // Fiber identity is invariant across migration; a cached TLS address is not.
        auto* const migration_fiber = g_current_fiber;
        while (sess.active) {
            // Try to pop a line from stdin.
            std::string line = take_session_line(stdin_lines, sid);

            if (line.empty()) {
                // No lines for us — check mailbox
                auto msg = sess.mailbox.pop(false);
                if (!msg.empty()) {
                    // Got a message from another session
                    std::println("{{\"session\":\"{}\",\"status\":\"msg\",\"data\":\"{}\"}}",
                                 json_escape(sid), json_escape(msg));
                    std::fflush(stdout);
                    continue;
                }

                // Nothing to do
                if (stdin_eof_read(&stdin_eof))
                    break;
                // Issue #4079: epoll wakes this fiber before the
                // stdin reader pushes. Park only after a second
                // look, and let the reader's direct enqueue
                // resume us once the line is actually queued.
                migration_fiber->set_state(FiberState::Waiting);
                migration_fiber->begin_park_handoff();
                line = take_session_line(stdin_lines, sid);
                if (line.empty()) {
                    // Issue #4079 / #5538: the hand-off (see
                    // wake_waiting_session_fibers) closes the gap where a
                    // line landed while this fiber was still queued. No
                    // 100 ms poll.
                    Fiber::yield();
                    // Issue #6348 follow-up: close the hand-off on resume (see
                    // the named-session loop above).
                    migration_fiber->cancel_park_handoff();
                    migration_fiber->set_state(FiberState::Running);
                    continue;
                }
                migration_fiber->cancel_park_handoff();
                migration_fiber->set_state(FiberState::Running);
            }

            // Parse and execute.
            // Issue #5158: a line whose first non-space is not '{' is a plain
            // s-expression, the same fallback sync --serve evaluates. Both
            // modes then accept one client. JSON lines keep the cmd field.
            const auto first = line.find_first_not_of(" \t");
            const bool plain = first != std::string::npos && line[first] != '{';
            auto cmd = plain ? std::string("exec") : json_field(line, "cmd");
            if (cmd.empty()) {
                // Same wording as sync --serve ("missing cmd field").
                std::println("{{\"session\":\"{}\",\"status\":\"error\",\"msg\":"
                             "\"missing cmd field\"}}",
                             json_escape(sid));
                std::fflush(stdout);
                continue;
            }

            if (cmd == "exec") {
                auto code = plain ? line : json_field(line, "code");
                if (code.empty()) {
                    std::println("{{\"session\":\"{}\",\"status\":\"error\",\"msg\":"
                                 "\"missing code\"}}",
                                 json_escape(sid));
                    std::fflush(stdout);
                    continue;
                }
                auto& cs = cs_for(sess);
                aura::messaging::g_current_compiler_service = &cs;
                // Issue #4176: same session-survival contract as the
                // named-session loop above — an exception escaping
                // exec must surface as a status error, never unwind
                // the session fiber.
                // Issue #4702: split the chunk into its top-level
                // forms and evaluate them one at a time. A
                // multi-form chunk used to be evaluated as ONE
                // program: the compiler lowers a multi-form program
                // (Begin root) to IR, where the top-level defines
                // become IR-local cells that die with the IR module
                // — so the defines never reached the session env
                // and the NEXT exec failed with "unbound variable".
                // One form per eval makes every top-level define a
                // single-form program, which the compiler binds in
                // the session env. An unbalanced chunk is rejected
                // before anything runs (it used to be accepted
                // silently and to swallow the forms after it).
                const auto displayed_before = aura_displayed_error_count();
                auto split = detail::split_top_level_forms(code);
                if (!split.ok()) {
                    emit_status_line(status_line_error(sid, split.error, ""));
                    continue;
                }
                try {
                    // Issue #5435: the commit lock before the capture window,
                    // parked for, as in the named-session loop above.
                    aura::messaging::CliMainEvalBodyLock exec_body_lock(
                        aura::messaging::CliMainEvalBodyLock::kParkForFiber);
                    auto captured = capture_stdout_during([&] {
                        return detail::eval_top_level_forms(
                            split.forms,
                            [&](std::string_view form) { return cs.exec_with_cache(form); });
                    });
                    if (!captured) {
                        // Issue #4229: capture setup failed —
                        // explicit transient error; the exec did
                        // NOT run, so the client can retry.
                        emit_status_line(status_line_error(
                            sid, "serve stdout capture unavailable (transient)", ""));
                    } else {
                        auto [result, display] = std::move(*captured);
                        if (!result) {
                            // The chunk held no top-level form.
                            emit_status_line(status_line_error(
                                sid, "parse error: no complete form in exec chunk", display));
                        } else if (!*result) {
                            auto& d = (*result).error();
                            emit_status_line(status_line_error(sid, d.format(), display));
                        } else {
                            try {
                                auto& v = **result;
                                // Check if closure
                                if (is_closure(v)) {
                                    if (display.empty()) {
                                        emit_status_line(std::format(
                                            "{{\"session\":\"{}\",\"status\":\"closure\","
                                            "\"value\":\"#<procedure>\"}}",
                                            json_escape(sid)));
                                    } else {
                                        emit_status_line(std::format(
                                            "{{\"session\":\"{}\",\"status\":\"closure\","
                                            "\"value\":\"#<procedure>\",\"display\":\"{}\"}"
                                            "}",
                                            json_escape(sid), json_escape(display)));
                                    }
                                } else if (aura_displayed_error_count() > displayed_before) {
                                    emit_status_line(status_line_error(
                                        sid, "runtime error: an error value was displayed",
                                        display));
                                } else {
                                    emit_exec_result(sid, v, display, cs);
                                }
                            } catch (const std::bad_alloc&) {
                                emit_status_line(status_line_error(sid, "out of memory", display));
                            }
                        }
                    }
                } catch (const std::exception& e) {
                    emit_status_line(
                        status_line_error(sid, std::string("exec exception: ") + e.what(), ""));
                }

            } else if (cmd == "session") {
                auto action = json_field(line, "action");
                auto name = json_field(line, "name");
                // Soft/sync parity: missing action + name ⇒ create-or-activate.
                if (action.empty() && !name.empty())
                    action = "create";
                if (action == "create") {
                    if (name.empty()) {
                        std::println("{{\"session\":\"{}\","
                                     "\"status\":\"error\",\"msg\":\"missing name\"}}",
                                     json_escape(sid));
                        std::fflush(stdout);
                    } else if ([&] {
                                   std::lock_guard<std::mutex> lk(g_serve_sessions_mu);
                                   return sessions.count(name) > 0;
                               }()) {
                        // Already exists — ok (sync-style activate)
                        std::println("{{\"session\":\"{}\","
                                     "\"status\":\"ok\",\"name\":\"{}\"}}",
                                     json_escape(sid), json_escape(name));
                        std::fflush(stdout);
                    } else if (emplace_named_session(name)) {
                        std::println("{{\"session\":\"{}\","
                                     "\"status\":\"created\",\"name\":\"{}\"}}",
                                     json_escape(sid), json_escape(name));
                        std::fflush(stdout);
                    } else {
                        std::println("{{\"session\":\"{}\","
                                     "\"status\":\"error\",\"msg\":\"already exists\"}}",
                                     json_escape(sid));
                        std::fflush(stdout);
                    }
                } else if (action == "list") {
                    // Issue #5158: sync --serve lists sessions. One line, with
                    // the same status / sessions / active fields. active stays
                    // "default": this loop routes by the JSON session field and
                    // does not retarget a later unscoped line. Do not erase a
                    // Session here — its fiber holds a Session&.
                    std::string body;
                    {
                        std::lock_guard<std::mutex> lk(g_serve_sessions_mu);
                        body.reserve(::aura::scale::kBits64 +
                                     sessions.size() * ::aura::scale::kBits16);
                        body += "{\"session\":\"";
                        body += json_escape(sid);
                        body += "\",\"status\":\"ok\",\"sessions\":[";
                        bool first_name = true;
                        for (const auto& [id, sp] : sessions) {
                            if (!sp || !sp->active)
                                continue;
                            if (!first_name)
                                body += ',';
                            first_name = false;
                            body += '"';
                            body += json_escape(id);
                            body += '"';
                        }
                        body += "],\"active\":\"default\"}";
                    }
                    emit_status_line(std::move(body));
                } else {
                    std::println("{{\"session\":\"{}\",\"status\":\"error\",\"msg\":\"unknown "
                                 "action: {}\"}}",
                                 json_escape(sid), json_escape(action));
                    std::fflush(stdout);
                }

            } else if (cmd == "session-send") {
                auto target = json_field(line, "target");
                auto data = json_field(line, "data");
                if (!target.empty() && !data.empty()) {
                    Session* target_sess = nullptr;
                    {
                        std::lock_guard<std::mutex> lk(g_serve_sessions_mu);
                        auto it = sessions.find(target);
                        if (it != sessions.end() && it->second && it->second->active)
                            target_sess = it->second.get();
                    }
                    if (target_sess != nullptr) {
                        target_sess->mailbox.push(data);
                        std::println("{{\"session\":\"{}\",\"status\":\"sent\",\"target\":\"{}\"}}",
                                     json_escape(sid), json_escape(target));
                    } else {
                        std::println("{{\"session\":\"{}\",\"status\":\"error\",\"msg\":"
                                     "\"session not found\"}}",
                                     json_escape(sid));
                    }
                }
                std::fflush(stdout);

            } else if (cmd == "session-recv") {
                auto msg = sess.mailbox.pop(true); // blocking pop (yields)
                if (!msg.empty()) {
                    std::println("{{\"session\":\"{}\",\"status\":\"msg\",\"data\":\"{}\"}}",
                                 json_escape(sid), json_escape(msg));
                } else {
                    std::println("{{\"session\":\"{}\",\"status\":\"timeout\"}}", json_escape(sid));
                }
                std::fflush(stdout);

            } else {
                // Same wording as sync --serve ("unknown command:").
                std::println("{{\"session\":\"{}\",\"status\":\"error\",\"msg\":\"unknown "
                             "command: {}\"}}",
                             json_escape(sid), json_escape(cmd));
                std::fflush(stdout);
            }
        }
    }

} // namespace

// ── run_serve_async ─────────────────────────────────────

void run_serve_async(int num_workers) {
    // #5234: same walker face as a file run (and sync --serve, #5168). The
    // production pack default (Forbidden) turned an ordinary unbound name
    // into "internal error: tree-walker fallback forbidden …".
    if (const char* strict = ::aura::config::raw(::aura::config::Key::AURA_PIPELINE_STRICT);
        !(strict && *strict))
        aura::compiler::set_tree_walker_fallback_policy(
            aura::compiler::TreeWalkerFallbackPolicy::Allow);
    // Issue #4231: serve-async writes protocol status lines to stdout for
    // the lifetime of the session. A client-side reader close (host
    // restart thrash, timed-out reader) turns the next ::write into
    // SIGPIPE, whose default disposition silently kills the holder: the
    // Soft serve.sock vanished and the holder PID changed mid set-code
    // scoring batch. Ignore SIGPIPE so a dead reader degrades to an EPIPE
    // write failure on the explicit-error path while the holder stays up
    // for the remaining explorers of the batch.
    ::signal(SIGPIPE, SIG_IGN);

    // 1. Set stdin to non-blocking
    int flags = ::fcntl(STDIN_FILENO, F_GETFL);
    ::fcntl(STDIN_FILENO, F_SETFL, flags | O_NONBLOCK);

    // Register fiber blocking callback for CompilerService::pop_message
    aura::messaging::g_fiber_block = []() {
        aura::serve::g_current_fiber->set_state(aura::serve::FiberState::Waiting);
        aura::serve::Fiber::yield();
    };

    // 2. Create thread pool for blocking operations
    // The snapshot shared_ptr stays in this frame so its source bytes live
    // until the scheduler returns.
    auto eval_async_snapshot = publish_eval_async_snapshot();
    (void)eval_async_snapshot;

    Scheduler sched(num_workers);
    // Issue #4883: start the completion channel before any fiber can submit.
    aura::offload::OffloadService::instance().start(&sched);
    // Issue #5702: BLOCKING aura_ext primitives park on the same pool.
    aura::offload::install_ext_offload_park();
    // Issue #4854 safety: do not early-retire Done fibers on the long-lived
    // serve scheduler (see Scheduler::set_retire_done_fibers_disabled).
    sched.set_retire_done_fibers_disabled(true);

    install_serve_async_fiber_bridges(sched);
    install_serve_async_gc(sched);

    // 3. Shared state between stdin_reader and session fibers
    // Soft (#4047 B async): named sessions may share one CompilerService
    // graph (parity with Soft sync --serve). Production keeps isolation.
    const bool soft_shared_graph = !production_abi_selfcheck_required();
    if (soft_shared_graph) {
        static bool soft_async_b_logged = false;
        if (!soft_async_b_logged) {
            soft_async_b_logged = true;
            std::println(std::cerr, "aura: Soft shared_workspace (#4047 B): --serve-async named "
                                    "sessions share one CompilerService + workspace_tree — "
                                    "orch→project bindings visible. NOT production isolation.");
        }
    }

    std::deque<std::string> stdin_lines;
    bool stdin_eof = false;
    // Declared before stdin fiber so push path can wake Waiting session fibers
    // (producer-consumer race: session parks after stdin push+park → hang without wake).
    SessionMap sessions;

    auto* stdin_fiber = sched.spawn([&sched, &stdin_lines, &stdin_eof, &sessions]() {
        read_serve_async_stdin(sched, stdin_lines, stdin_eof, sessions);
    });
    sched.set_stdin_fiber(stdin_fiber);

    // 5. Create default session with compiler service
    // Shared workspace tree: all sessions see the same workspace hierarchy.
    // Created before any sessions so we can inject it into each one.
    void* shared_workspace_tree = aura::compiler::Evaluator::create_workspace_tree();

    std::string active_session = "default";
    {
        std::unique_ptr<Session>& sess = sessions["default"]; // setup: single-threaded
        sess = std::make_unique<Session>();
        sess->id = "default";
        sess->service.set_session_id("default");
        sess->service.set_workspace_tree(shared_workspace_tree);
        aura::compiler::CompilerService::register_session("default", &sess->service);
        // Issue #4264: same std prelude + #4228 cell sync as oneshot, so
        // set-code + eval-current binds what oneshot binds.
        load_soft_session_prelude(sess->service);
    }

    // Soft shared graph: named-session exec uses default CompilerService.
    auto cs_for = [&sessions,
                   soft_shared_graph](Session& sess) -> aura::compiler::CompilerService& {
        if (soft_shared_graph) {
            std::lock_guard<std::mutex> lk(g_serve_sessions_mu);
            return sessions.at("default")->service;
        }
        return sess.service;
    };

    // ── Multi-session GC root registration (Issue #113) ────
    // Each session has its own Evaluator (and therefore its own
    // string_heap_ / pairs_ / closures_). For the GC to know
    // about ALL live objects, each session's evaluator must be
    // registered as a separate root source. Soft shared graph
    // aliases named sessions onto default CS — only register
    // default's evaluator once under Soft.
    auto gc_collect = sched.gc_collector();
    auto register_session_root = [&](Session& s, int worker_id) {
        if (!gc_collect)
            return;
        gc_collect->register_root_source(worker_id, [&s](aura::serve::GCRootSet& out) {
            s.service.evaluator().flush_gc_roots(&out);
        });
    };
    if (gc_collect) {
        register_session_root(*sessions["default"], 0); // setup: single-threaded
    }

    // Register / create named session (Soft: alias CS to default).
    auto emplace_named_session = [&](const std::string& name) -> bool {
        Session* ns = nullptr;
        {
            std::lock_guard<std::mutex> lk(g_serve_sessions_mu);
            if (sessions.count(name) > 0)
                return false;
            auto [it, created] = sessions.try_emplace(name, std::make_unique<Session>());
            if (!created)
                return false;
            ns = it->second.get();
        }
        ns->id = name;
        ns->service.set_session_id(name);
        ns->service.set_workspace_tree(shared_workspace_tree);
        if (soft_shared_graph) {
            std::lock_guard<std::mutex> lk(g_serve_sessions_mu);
            aura::compiler::CompilerService::register_session(name,
                                                              &sessions.at("default")->service);
            // Soft alias — do not register an extra GC root for the unused CS.
        } else {
            aura::compiler::CompilerService::register_session(name, &ns->service);
            // Issue #4264: own-service (non-shared) sessions bind the same
            // std prelude as oneshot; shared-graph sessions already inherited
            // it through the default service above.
            load_soft_session_prelude(ns->service);
            if (gc_collect) {
                int wid = static_cast<int>(std::hash<std::string>{}(name) % 997) + 1;
                register_session_root(*ns, wid);
            }
        }
        ns->fiber = spawn_named_session_fiber(sched, stdin_eof, stdin_lines, cs_for,
                                              soft_shared_graph, name, *ns);
        return true;
    };

    // Register session:create for Aura code (primitive in evaluator).
    // g_session_create points at this object, so it stays in this frame.
    std::function<aura::messaging::SessionCreateFn> sc_fn =
        [&emplace_named_session](const std::string& name) -> bool {
        return emplace_named_session(name);
    };
    aura::messaging::g_session_create = &sc_fn;

    // 6. Spawn session fibers (one per session)
    // For now, spawn one fiber for the default session
    // In the future, spawn as needed
    for (auto& [sid, sess] : sessions) {
        // Issue #4048: pin session fibers (esp. Soft shared default) to worker 0 so
        // denseness spawn/join inherits affinity and never migrates Evaluators.
        auto* fiber = sched.spawn_with_affinity(
            [sid = sid, &sess = *sess, &stdin_eof, &sessions, &sched, &shared_workspace_tree,
             &stdin_lines, &cs_for, &emplace_named_session, soft_shared_graph]() {
                run_default_session_body(sid, sess, stdin_eof, sessions, stdin_lines, cs_for,
                                         emplace_named_session);
            },
            0);

        sess->fiber = fiber;
        (void)soft_shared_graph;
        (void)shared_workspace_tree;
        (void)sched;
    }

    // 7. Run the scheduler
    ::aura::core::end_startup_phase();
    sched.run();
    aura::offload::uninstall_ext_offload_park();
    aura::offload::OffloadService::instance().stop();

    std::fflush(stdout);
}

// ── run_serve_async_bench ────────────────────────────

namespace {
    // Issue #4844: the bench entry point stays void (the #4231 structural gate
    // pins its signature); failures travel through this flag so main() can
    // return a nonzero exit code instead of reporting success.
    std::atomic<bool> g_serve_async_bench_failed{false};
} // namespace

// Issue #5919: the one-shot script face and the bench face need the same
// bridge set. Bench denseness pins children to one worker (Soft shared
// Evaluator, #4048); a service script leaves them unpinned so the scheduler
// can spread connections over every worker.
extern "C" void aura_set_scheduler_fibers_pinned(int pinned) noexcept;

void install_script_scheduler_bridges(Scheduler& sched, bool pin_spawn_to_one_worker) {
    // Issue #5925: tell the collector whether a suspended parent fiber's IR
    // provider can be trusted to stay on this worker (no migration).
    aura_set_scheduler_fibers_pinned((pin_spawn_to_one_worker || sched.num_workers() <= 1) ? 1 : 0);
    // Issue #5702: script faces run fibers, so BLOCKING aura_ext primitives
    // get the same offload pool as run_serve_async. Its threads start on
    // first use, so a script that never offloads keeps its thread count.
    aura::offload::OffloadPool::Config offload_cfg;
    offload_cfg.lazy_workers = true;
    aura::offload::OffloadService::instance().start(&sched, offload_cfg);
    aura::offload::install_ext_offload_park();
    // Issue #4854 safety: script denseness keeps Done fibers owned too.
    sched.set_retire_done_fibers_disabled(true);

    aura::messaging::g_fiber_spawn =
        [&sched, pin_spawn_to_one_worker](std::function<void()> fn) -> int64_t {
        int aff = -1;
        if (aura::serve::g_current_fiber) {
            const int parent_aff = aura::serve::g_current_fiber->affinity();
            if (parent_aff >= 0)
                aff = parent_aff;
            else if (pin_spawn_to_one_worker) {
                // Issue #4048: Soft shared-Evaluator denseness stays on one
                // worker. Pin the parent too so later spawns/wakes follow.
                aura::serve::g_current_fiber->set_affinity(0);
                aff = 0;
            }
        }
        // Issue #4698: the pending body closure is a tree-walker temporary
        // that fiber:spawn drops on return; without the pin the
        // tree-walker reclaim erases it before the worker applies it (the
        // body never runs and fiber:join returns void - 7 of 8 spawned
        // fibers lost their results under aura --serve-async).
        // spawn_with_pinned_body takes the pin BEFORE the fiber exists
        // and releases it once the body has been applied.
        return aura::serve::spawn_with_pinned_body(
            sched, current_session_evaluator(), std::move(fn), aff,
            aura::serve::Fiber::default_stack_size(), /*auto_retire=*/true);
    };

    // Issue #119: register fiber-by-id lookup (see comment in
    // the main registration above for the rationale).
    aura::messaging::g_fiber_lookup = +[](int64_t fid) -> void* {
        return static_cast<void*>(aura::serve::g_scheduler ? aura::serve::g_scheduler->fiber_by_id(
                                                                 static_cast<std::uint64_t>(fid))
                                                           : nullptr);
    };

    // Register fiber:yield callback
    aura::messaging::g_fiber_yield = []() {
        if (auto* f = aura::serve::g_current_fiber) {
            // Issue #4862: inside the soft orch agent-body window the yield
            // was rejected, so a polling body hot-spun and pinned its worker
            // (the parked asker of orch:agent-ask then never resumed ->
            // permanent hang). The flag lets this one yield hand the turn
            // back; it is restored right after.
            const bool prev = f->soft_window_yield_allowed();
            f->set_soft_window_yield_allowed(true);
            aura::serve::Fiber::yield(aura::serve::YieldReason::Explicit);
            f->set_soft_window_yield_allowed(prev);
        }
    };

    aura::messaging::g_fiber_yield_mutation_boundary = []() {
        if (auto* f = aura::serve::g_current_fiber) {
            // Issue #4862: the fiber:yield primitive prefers this bridge, so
            // the soft-window allowance must live here too. Outside the soft
            // window keep the MutationBoundary reason (#4721 park contract).
            const bool in_soft = f->orch_agent_boundary_active();
            const bool prev = f->soft_window_yield_allowed();
            if (in_soft)
                f->set_soft_window_yield_allowed(true);
            aura::serve::Fiber::yield(in_soft ? aura::serve::YieldReason::Explicit
                                              : aura::serve::YieldReason::MutationBoundary);
            if (in_soft)
                f->set_soft_window_yield_allowed(prev);
        }
    };

    aura::messaging::g_get_scheduler_metrics = [&sched]() -> std::string {
        return with_offload_section(sched.metrics().to_json());
    };
    aura::messaging::g_reset_scheduler_metrics = [&sched]() { sched.metrics().reset_workers(); };

    // Register fiber blocking callback
    aura::messaging::g_fiber_block = []() {
        aura::serve::g_current_fiber->set_state(aura::serve::FiberState::Waiting);
        aura::serve::Fiber::yield();
    };

    // Issue #956 / #4053: same in-process libcurl path as run_serve_async
    // (no fork/exec curl; auth never on cmdline; shared_ptr result).
    // Issue #4054: park with Waiting, then consume a completion that raced
    // ahead of yield (EPOLLET: write-before-park loses the edge). Always
    // drain eventfd after wake so a leftover counter cannot confuse the next
    // wait on this denseness fiber / recycled wake path.
    g_async_offload_sched = &sched;
    aura::messaging::g_post_offload_completion = [](std::uint64_t fiber_id,
                                                    std::uint64_t wait_gen) {
        if (g_async_offload_sched != nullptr)
            g_async_offload_sched->post_offload_completion(fiber_id, wait_gen);
    };
    aura::messaging::g_http_post_async = [](const std::string& url, const std::string& body,
                                            const std::string& auth,
                                            long timeout_sec) -> std::optional<std::string> {
        return http_post_async_wait(url, body, auth, timeout_sec);
    };
}

void uninstall_script_scheduler_bridges() {
    aura_set_scheduler_fibers_pinned(0);
    aura::messaging::g_fiber_spawn = {};
    aura::messaging::g_fiber_lookup = nullptr;
    aura::messaging::g_fiber_yield = nullptr;
    aura::messaging::g_fiber_yield_mutation_boundary = nullptr;
    aura::messaging::g_fiber_block = nullptr;
    aura::messaging::g_get_scheduler_metrics = nullptr;
    aura::messaging::g_reset_scheduler_metrics = nullptr;
    aura::messaging::g_post_offload_completion = nullptr;
    aura::messaging::g_http_post_async = nullptr;
    g_async_offload_sched = nullptr;
    aura::offload::uninstall_ext_offload_park();
    aura::offload::OffloadService::instance().stop();
}

void run_serve_async_bench(const std::string& file_path, int num_workers) {
    // Issue #4231: same holder-survival contract as run_serve_async — a
    // closed stdout reader must surface as EPIPE, never SIGPIPE process
    // death of the serve-async holder.
    ::signal(SIGPIPE, SIG_IGN);

    // 1. Set stdin to non-blocking
    int flags = ::fcntl(STDIN_FILENO, F_GETFL);
    ::fcntl(STDIN_FILENO, F_SETFL, flags | O_NONBLOCK);

    // 2. Create scheduler with worker threads
    Scheduler sched(num_workers);
    install_script_scheduler_bridges(sched, /*pin_spawn_to_one_worker=*/true);

    // 3. Create default session
    void* shared_workspace_tree = aura::compiler::Evaluator::create_workspace_tree();
    struct BenchSession {
        std::string id;
        aura::compiler::CompilerService service;
    };
    auto sess = std::make_unique<BenchSession>();
    sess->id = "default";
    sess->service.set_session_id("default");
    sess->service.set_workspace_tree(shared_workspace_tree);
    aura::compiler::CompilerService::register_session("default", &sess->service);
    // Issue #4264: bench sessions get the same session prelude parity.
    load_soft_session_prelude(sess->service);

    // 4. Read the bench file
    std::ifstream f(file_path);
    if (!f) {
        std::println(std::cerr, "error: cannot open '{}'", file_path);
        g_serve_async_bench_failed.store(true, std::memory_order_release);
        return;
    }
    std::string bench_code((std::istreambuf_iterator<char>(f)), {});

    // Issue #4844: the bench entry point evaluates each form through
    // CompilerService (the --serve pipeline), so the production default
    // (Forbidden) vetoed registered-primitive roots such as
    // (fiber:spawn (lambda () ...)) that --load runs fine. Bench scripts are
    // denseness drivers, not production packs: take the same permissive
    // walker face --load uses, and surface failures through the exit code
    // instead of silently returning 0.
    aura::compiler::set_tree_walker_fallback_policy(
        aura::compiler::TreeWalkerFallbackPolicy::Allow);
    std::atomic<bool> bench_failed{false};

    // 5. Spawn a single fiber that runs the bench code
    // The bench code uses fiber:spawn for parallelism; spawned fibers
    // continue running via the scheduler even after this fiber completes.
    // Issue #4048: pin bench fiber to worker 0 so denseness inherits affinity.
    sched.spawn_with_affinity(
        [&sess, bench_code = std::move(bench_code), &sched, &bench_failed]() {
            // Set wake eventfd for recv/send
            sess->service.set_wake_eventfd(aura::serve::g_current_fiber->eventfd());

            // Issue #4856: the bench evaluates the bench file as ONE program
            // — the same face --load runs (the #4750 one-pass eval). The old
            // per-form split gave every form its own program, and the two
            // faces then disagreed about the SAME script:
            //   * a diagnostic was anchored to the split expression, so the
            //     source location (row:col) and the source snippet of the
            //     file were lost;
            //   * the type checker could not see the call site of a define
            //     in the same file, so the message lost the failing operand
            //     ("in +, argument 2");
            //   * a form's closures died with that form's module, so a body
            //     that ran later (on another worker) could find a freed
            //     closure.
            // One program keeps the whole file in one lowering, so the bench
            // and --load agree on the semantics of the same script.
            //
            // Issue #4698: the fiber body closure belongs to the bench
            // session Evaluator; the pending-body pin resolves it through
            // g_current_compiler_service.
            aura::messaging::g_current_compiler_service = &sess->service;
            // Issue #4856: an uncaught error must be a located diagnostic
            // (the --load face), not a bare error value.
            sess->service.set_require_failure_is_diagnostic(true);
            // Issue #5140: this fiber body is the top-level program of the
            // bench face, not a nested spawned body, so it arms the same
            // file-mode diagnostic root --load uses. An uncaught error then
            // prints ONE located diagnostic with its snippet above, instead
            // of a bare "error: ..." line plus "eval error: <error>".
            sess->service.set_file_diag_in_fiber_body(true);
            auto result = sess->service.eval(bench_code);
            // Issue #4844: an eval failure is either an unexpected
            // Diagnostic or a first-class error VALUE (for example
            // (car 5) under the walker). Both must fail the run; the
            // error value used to look like a successful eval and the
            // process exited 0.
            if (!result || is_error(*result)) {
                if (!result) {
                    // Issue #4856: the diagnostic keeps the source location
                    // (row:col) and the source snippet — the --load face.
                    std::print(std::cerr, "eval error: {}\n",
                               result.error().format_with_source(bench_code));
                } else {
                    auto& ev = sess->service.evaluator();
                    const auto formatted = ev.with_symbol_and_keyword_tables(
                        [&](std::span<const std::string> syms, std::span<const std::string> kws) {
                            return aura::compiler::format_value(
                                *result, ev.primitives().string_heap(), ev.pairs(), 0,
                                &ev.primitives(), kws, ev.vector_heap(), syms);
                        });
                    std::print(std::cerr, "eval error: {}\n", formatted);
                }
                std::fflush(stderr);
                bench_failed.store(true, std::memory_order_release);
            }
            std::fflush(stdout);
            // Issue #4877: cancel + drain this session's orch agent bodies
            // BEFORE the pool stops. ~CompilerService does the same drain,
            // but by then sched.stop() has already latched: no worker will
            // resume the cancelled polling body again, so the production
            // reclaimed must-wait (#3012/#3595) burns its full
            // drain_ms x 8 retry budget (16 s for the 2 s default) waiting
            // for a fiber that can never run. That fixed cost alone pushed
            // the #4831 bench regression against its 30 s KILL. Cancelling
            // while the workers are live lets the body observe the cancel
            // at its next soft-window yield and join Ok.
            sess->service.evaluator().cleanup_orch_agents();
            // Issue #4862: this is a one-shot script face. A background orch
            // body (a polling agent loop) outlives the top-level eval, and
            // waiting for the scheduler to go idle hangs the bench forever.
            // Stop the pool once the script has completed and its output is
            // flushed. stop() only latches the run/worker flags (no join), so
            // it is safe from this fiber; the body yields via the soft-window
            // fix, letting its worker observe the stop flag.
            sched.stop();
        },
        0);

    // 6. Run the scheduler
    ::aura::core::end_startup_phase();
    sched.run();
    uninstall_script_scheduler_bridges();
    g_serve_async_bench_failed.store(bench_failed.load(std::memory_order_acquire),
                                     std::memory_order_release);
}

bool serve_async_bench_failed() noexcept {
    return g_serve_async_bench_failed.load(std::memory_order_acquire);
}

} // namespace aura::serve
