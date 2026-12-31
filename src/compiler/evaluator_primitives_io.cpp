// evaluator_primitives_io.cpp — P0 step 17: git:* and network primitives
// aura.compiler.evaluator module partition; registered via evaluator_primitives_registry.cpp.
//
// Issue #1970: git-* is a deferred integration vertical (DOMAIN_STATUS deferred).
// Issue #5709: the 7 git-* names live in the aura-git package; this file keeps
// its policy prim git-jail and the backend loader git-native, both gated by
// AURA_ENABLE_GIT (CMake option, default ON).
// Issue #1975: tcp-* client names gated by AURA_ENABLE_TCP in
// register_network_primitives. Issue #2771: +tcp-listen / tcp-accept /
// tcp-accept-timeout / tcp-local-port (server path for multi-host denseness).
// getenv stays always on (registered unconditionally; reads are io-read
// capability-fenced, #4504). http/tcp/sys/git are deferred (#3174) until
// (require "std/net"|"std/socket"|"aura-git/git"|"std/process"). See docs/git-integration.md +
// docs/tcp.md.
module;
#include "core/scale_constants.hh"
#include "core/agent_security.hh"
#include "scope_policy.hh" // #6248 network:host scope
#include <unistd.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <sys/stat.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <arpa/inet.h>
#include <poll.h>
#ifdef __linux__
#include <sys/epoll.h>
#endif
#include <chrono>
#include <fcntl.h>
#include <dlfcn.h>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include "core/boot_timing.hh"
#include <cstdio>
#include "runtime_shared.h"
#include "observability_metrics.h"
#include "primitives_detail.h"
#include "core/heap_budget.hh"
#include "primitives_meta.h"
#include "security_capabilities.h"
#include "observability/aura_probes.hh" // Issue #5409: USDT http_post probes
#include "tenant_host_path.hh"          // #3802 tenant FS path-prefix
#include "tenant_exec_fs_jail.hh"       // #4413 landlock + stat emulation
#include "core/provenance_tracker.hh"   // #3802 MT active
#include "core/sandbox.hh"              // #4561 production fd-owner face
#include "core/arena_auto_policy_stats.h"
#include "core/gap_buffer.hh"
#include "core/lifetime_pin.hh" // g_lifetime_pin_stats() for owner-transition counts
#include "hash_meta.h"
#include "runtime_paths.h" // #2772 resolve_self_executable
// Default ON when the TU is compiled outside the CMake graph (tools/IDE).
#ifndef AURA_ENABLE_GIT
#define AURA_ENABLE_GIT 1
#endif
#ifndef AURA_ENABLE_TCP
#define AURA_ENABLE_TCP 1
#endif
#if __has_include(<curl/curl.h>)
#include <curl/curl.h>
#define AURA_HAVE_CURL 1
#else
#include "curl_stub.h"
#endif
#include "messaging_bridge.h"
#include "core/ownership.hh" // Issue #4936: NoCopy
#include "tw_plain_park.h"   // Issue #5274: certified park across a blocking recv/accept
#include "serve/fiber.h"     // Issue #5727: parking socket recv/accept
#include "serve/scheduler.h" // Issue #5727: Scheduler::await_fd_readable
#include "core/perf_obs.hh"  // Issue #5720: fiber IO blocking duration tracking
#include "serve/fiber.h"     // Issue #5716: g_current_fiber for scheduler epoll IO
#include "serve/scheduler.h" // Issue #5716: scheduler_wait_fd / scheduler_unwatch_fd
#include "core/runtime_config.hh"
module aura.compiler.evaluator;
import std;
import aura.compiler.value;
// Issue #5274: drop an outermost mutation hold before blocking HTTP.
extern "C" int aura_mutation_hold_release_before_block() noexcept;
// Issue #5716: fiber cancellation & CLI fiber detection hooks (evaluator_primitives_messaging.cpp).
extern "C" int aura_fiber_body_active() noexcept;
extern "C" int aura_fiber_cancel_peek_current() noexcept;
extern "C" int aura_fiber_cancel_take_current() noexcept;
// Issue #5274: a thread blocked in accept/recv holds live tree-walker frames;
// certify the segment for the wait so a sibling's sweep is not frozen out.
using aura::compiler::TwPlainPark;
// Issue #5702: the wait-fd / socket wait shared with the aura_ext host
// (ffi_primitives_impl.cpp calls it through a weak declaration). Returns an
// aura::serve::FdWaitStatus value:
//   1. Scheduler fiber: parks fiber on Scheduler::epoll_fd_ + timer min-heap
//      (zero worker thread occupancy; woken immediately by IO, timer, or fiber:cancel).
//   2. CLI std::thread fiber: cancellable 20 ms poll slices with TwPlainPark.
//   3. Outside any fiber (script mode): blocking ::poll(timeout_ms), certified
//      with TwPlainPark (#5776) so a fiber collector does not wait on it.
extern "C" int aura_io_wait_fd(int fd, std::uint32_t want_events, int timeout_ms) noexcept {
    return static_cast<int>([&]() noexcept -> aura::serve::FdWaitStatus {
        using Status = aura::serve::FdWaitStatus;
        if (timeout_ms != 0 && aura_fiber_cancel_peek_current() != 0)
            return Status::Cancelled;
        if (aura::serve::g_current_fiber != nullptr &&
            aura::serve::g_current_fiber->owner_sched() != nullptr) {
            auto cancel_cb =
                +[](void*) noexcept -> bool { return aura_fiber_cancel_peek_current() != 0; };
            return aura::serve::scheduler_wait_fd(fd, want_events, timeout_ms, cancel_cb, nullptr,
                                                  nullptr);
        }
        short pevents = 0;
#ifdef __linux__
        if (want_events & EPOLLIN)
            pevents |= POLLIN;
        if (want_events & EPOLLOUT)
            pevents |= POLLOUT;
#else
        if (want_events & 1u)
            pevents |= POLLIN;
        if (want_events & 2u)
            pevents |= POLLOUT;
#endif
        const bool in_cli_fiber = aura_fiber_body_active() != 0;
        if (!in_cli_fiber) {
            for (;;) {
                struct pollfd pfd = {fd, pevents, 0};
                int pr = 0;
                if (timeout_ms == 0) {
                    pr = ::poll(&pfd, 1, 0);
                } else {
                    // Issue #5776: a plain thread blocked here (the main thread
                    // in tcp-accept while fibers serve the clients) is a walking
                    // plain segment that never reaches a safepoint. Without the
                    // certified park every collect on a fiber waited out the full
                    // STW budget (#5759) and then gave up.
                    TwPlainPark park_c;
                    pr = ::poll(&pfd, 1, timeout_ms);
                }
                if (pr > 0)
                    return Status::Ready;
                if (pr == 0)
                    return Status::Timeout;
                if (errno == EINTR)
                    continue;
                return Status::Error;
            }
        }
        // CLI std::thread fiber: slice polls so (fiber:cancel) wakes promptly.
        const bool has_deadline = timeout_ms >= 0;
        const auto deadline =
            has_deadline
                ? (std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms))
                : std::chrono::steady_clock::time_point{};
        for (;;) {
            if (aura_fiber_cancel_peek_current() != 0)
                return Status::Cancelled;
            int slice_ms = ::aura::scale::kTwenty;
            if (has_deadline) {
                const auto now = std::chrono::steady_clock::now();
                if (now >= deadline)
                    return Status::Timeout;
                const auto left =
                    std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count();
                slice_ms = static_cast<int>(std::min<long long>(left, ::aura::scale::kTwenty));
            }
            struct pollfd pfd = {fd, pevents, 0};
            int pr = 0;
            {
                TwPlainPark park_a;
                pr = ::poll(&pfd, 1, slice_ms);
            }
            if (pr > 0)
                return Status::Ready;
            if (pr < 0 && errno != EINTR)
                return Status::Error;
            if (timeout_ms == 0)
                return Status::Timeout;
        }
    }());
}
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
// ── Runtime-loaded libcurl via dlopen (avoids ld.bfd symbol issues) ──
namespace {
    struct CurlAPI : ::aura::core::NoCopy {
        void* handle = nullptr;
        CURL* (*easy_init)() = nullptr;
        CURLcode (*easy_setopt)(CURL*, CURLoption, ...) = nullptr;
        CURLcode (*easy_perform)(CURL*) = nullptr;
        void (*easy_cleanup)(CURL*) = nullptr;
        struct curl_slist* (*slist_append)(struct curl_slist*, const char*) = nullptr;
        void (*slist_free_all)(struct curl_slist*) = nullptr;
        const char* (*easy_strerror)(CURLcode) = nullptr;
        bool load() {
            if (handle)
                return true;
            // Issue #473 §7: multi-platform libcurl soname fallback.
            // Try the already-loaded image first (covers static linking or
            // distributions where libcurl is dlopen'd by another dep),
            // then walk a small list of platform-specific sonames.
            // The order matters: RTLD_DEFAULT walk via dlopen(NULL) on
            // some systems returns null even when symbols exist, so we
            // still probe individual names afterwards.
            static constexpr const char* kSonames[] = {
                "libcurl.so.4",    // Linux + glibc
                "libcurl.so",      // Linux generic
                "libcurl.4.dylib", // macOS Sonoma+ (and Homebrew)
                "libcurl.dylib",   // macOS legacy
                "libcurl.so.5",    // future-proofing (libcurl 8+)
            };
            // Build a small list of probe candidates — start with the
            // global handle, then the named sonames. We attempt each in
            // turn and fully resolve symbols before accepting it.
            std::vector<void*> candidates;
            if (auto* h = ::dlopen(nullptr, RTLD_LAZY | RTLD_LOCAL))
                candidates.push_back(h);
            for (auto* name : kSonames) {
                if (auto* h = ::dlopen(name, RTLD_LAZY | RTLD_LOCAL))
                    candidates.push_back(h);
            }
            for (auto* h : candidates) {
                auto* ei = reinterpret_cast<CURL* (*)()>(::dlsym(h, "curl_easy_init"));
                auto* es = reinterpret_cast<CURLcode (*)(CURL*, CURLoption, ...)>(
                    ::dlsym(h, "curl_easy_setopt"));
                auto* ep = reinterpret_cast<CURLcode (*)(CURL*)>(::dlsym(h, "curl_easy_perform"));
                auto* ec = reinterpret_cast<void (*)(CURL*)>(::dlsym(h, "curl_easy_cleanup"));
                auto* sa =
                    reinterpret_cast<struct curl_slist* (*)(struct curl_slist*, const char*)>(
                        ::dlsym(h, "curl_slist_append"));
                auto* sf = reinterpret_cast<void (*)(struct curl_slist*)>(
                    ::dlsym(h, "curl_slist_free_all"));
                if (ei && es && ep && ec && sa && sf) {
                    handle = h;
                    easy_init = ei;
                    easy_setopt = es;
                    easy_perform = ep;
                    easy_cleanup = ec;
                    slist_append = sa;
                    slist_free_all = sf;
                    easy_strerror = reinterpret_cast<const char* (*)(CURLcode)>(
                        ::dlsym(h, "curl_easy_strerror"));
                    return true;
                }
            }
            return false;
        }
        ~CurlAPI() {
            if (handle)
                ::dlclose(handle);
        }
    };
    CurlAPI& get_curl() {
        static CurlAPI c;
        return c;
    }
    // Issue #5267: CURLOPT_WRITEFUNCTION must be the write callback.
    // Passing this accessor itself makes libcurl call the accessor as the
    // writer. That call does not append bytes, and the value it returns is
    // not the byte count, so curl aborts with a write error after the
    // request has already left. The buffer stays empty and the primitive
    // used to answer void.
    using CurlWriteFn = std::size_t (*)(char*, std::size_t, std::size_t, void*);
    CurlWriteFn curl_write_callback() {
        return [](char* ptr, std::size_t size, std::size_t nmemb, void* userdata) -> std::size_t {
            if (ptr == nullptr || userdata == nullptr)
                return 0;
            const std::size_t nbytes = size * nmemb;
            static_cast<std::string*>(userdata)->append(ptr, nbytes);
            return nbytes;
        };
    }
    // Issue #5268: the total transfer budget defaults to 120s so a reasoning
    // model can finish. AURA_HTTP_TIMEOUT (whole seconds, 1..86400) is the
    // process default. An explicit argument wins over the variable.
    // The connect budget stays short: 10s, or the total when that is shorter.
    constexpr long kHttpTimeoutDefaultSec = 120;
    constexpr long kHttpTimeoutMaxSec = 86400;
    constexpr long kHttpConnectTimeoutSec = 10;
    long http_default_timeout_sec() {
        if (const char* env = ::aura::config::raw(::aura::config::Key::AURA_HTTP_TIMEOUT)) {
            char* end = nullptr;
            errno = 0;
            const long v = std::strtol(env, &end, 10);
            if (end != env && *end == '\0' && errno == 0 && v >= 1 && v <= kHttpTimeoutMaxSec)
                return v;
        }
        return kHttpTimeoutDefaultSec;
    }
    long http_connect_timeout_sec(long total) {
        if (total < 1)
            return 1;
        return total < kHttpConnectTimeoutSec ? total : kHttpConnectTimeoutSec;
    }
    enum class TimeoutArgKind { Absent, Ok, Bad };
    struct TimeoutArg {
        TimeoutArgKind kind = TimeoutArgKind::Absent;
        long seconds = 0;
    };
    TimeoutArg timeout_from_value(const EvalValue& v) {
        TimeoutArg out;
        double raw = 0;
        if (types::is_int(v))
            raw = static_cast<double>(types::as_int(v));
        else if (types::is_float(v))
            raw = types::as_float(v);
        else
            return out;
        out.kind = TimeoutArgKind::Bad;
        if (!(raw >= 1.0) || raw > static_cast<double>(kHttpTimeoutMaxSec))
            return out;
        out.kind = TimeoutArgKind::Ok;
        out.seconds = static_cast<long>(raw);
        return out;
    }
    std::string http_transport_error(const char* op, CURLcode code) {
        if (code == CURLE_OPERATION_TIMEDOUT)
            return std::string(op) + ": timeout";
        if (get_curl().easy_strerror != nullptr) {
            if (const char* text = get_curl().easy_strerror(code);
                text != nullptr && text[0] != '\0')
                return std::string(op) + ": " + text;
        }
        return std::string(op) + ": curl error " + std::to_string(static_cast<int>(code));
    }
    // Issue #5884: header names are RFC 7230 tokens. Values may use HTAB,
    // SP and visible bytes, never CR/LF/NUL — those are header injection.
    bool http_header_name_ok(std::string_view name) {
        if (name.empty())
            return false;
        for (unsigned char c : name) {
            const bool token = (c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') ||
                               (c >= 'a' && c <= 'z') || c == '!' || c == '#' || c == '$' ||
                               c == '%' || c == '&' || c == '\'' || c == '*' || c == '+' ||
                               c == '-' || c == '.' || c == '^' || c == '_' || c == '`' ||
                               c == '|' || c == '~';
            if (!token)
                return false;
        }
        return true;
    }
    bool http_header_value_ok(std::string_view value) {
        for (unsigned char c : value) {
            if (c == '\t' || (c >= ::aura::scale::kBits32 && c != ::aura::scale::kOneTwentySeven))
                continue;
            return false;
        }
        return true;
    }
    bool http_header_name_is(std::string_view name, std::string_view lower) {
        if (name.size() != lower.size())
            return false;
        for (std::size_t i = 0; i < name.size(); ++i) {
            unsigned char c = static_cast<unsigned char>(name[i]);
            if (c >= 'A' && c <= 'Z')
                c = static_cast<unsigned char>(c - 'A' + 'a');
            if (c != static_cast<unsigned char>(lower[i]))
                return false;
        }
        return true;
    }
    // A headers hash copied off the table. `denied` is an isolation refusal:
    // the caller returns void and does not put the bytes on the wire.
    // `error` is a readable primitive-error message (empty when the table is
    // usable). Void / #f means no headers.
    struct HttpHeaderTable {
        std::vector<std::pair<std::string, std::string>> fields;
        std::string error;
        bool denied = false;
    };
    HttpHeaderTable read_http_header_table(Evaluator& ev, const EvalValue& table, const char* op) {
        HttpHeaderTable out;
        if (is_void(table) || (is_bool(table) && !as_bool(table)))
            return out;
        if (!is_hash(table)) {
            out.error = std::string(op) + ": headers must be a hash";
            return out;
        }
        std::vector<std::pair<std::uint64_t, std::uint64_t>> slots;
        {
            // One lock, both mutexes: std::lock avoids a lock-order deadlock
            // with the other hash readers (modernize-use-scoped-lock).
            std::scoped_lock lock(ev.hash_tables_mutex(), ev.alloc_storage_lock_);
            const auto hidx = as_hash_idx(table);
            if (hidx >= g_hash_tables.size() || g_hash_tables[hidx] == nullptr) {
                out.error = std::string(op) + ": headers must be a hash";
                return out;
            }
            if (aura_hash_gate_checked(static_cast<std::uint64_t>(hidx), ev.capability_tenant_id(),
                                       ev.effect_sandbox_mode(), op)) {
                out.denied = true;
                return out;
            }
            const auto* ht = g_hash_tables[hidx];
            const auto* meta = ht->metadata();
            const auto* keys = ht->keys();
            const auto* vals = ht->values();
            slots.reserve(static_cast<std::size_t>(ht->size));
            for (std::uint64_t i = 0; i < ht->capacity; ++i) {
                if (!::aura::compiler::hash::hash_slot_is_live(meta[i]))
                    continue;
                const EvalValue key{keys[i]};
                const EvalValue val{vals[i]};
                if (!is_string(key) || !is_string(val)) {
                    out.error = std::string(op) + ": header name and value must be strings";
                    return out;
                }
                slots.emplace_back(as_string_idx(key), as_string_idx(val));
            }
        }
        using aura::compiler::security::kEffectNetwork;
        out.fields.reserve(slots.size());
        for (const auto& [kidx, vidx] : slots) {
            if (kidx >= ev.string_heap_size() || vidx >= ev.string_heap_size()) {
                out.error = std::string(op) + ": header name and value must be strings";
                return out;
            }
            // Issue #4559: the bytes leave the heap onto the wire. Fence
            // each string before the copy.
            if (!ev.inrange_string_tenant_allows(static_cast<std::size_t>(kidx), kEffectNetwork,
                                                 op) ||
                !ev.inrange_string_tenant_allows(static_cast<std::size_t>(vidx), kEffectNetwork,
                                                 op)) {
                out.fields.clear();
                out.denied = true;
                return out;
            }
            const std::string name(ev.string_at(kidx));
            const std::string value =
                aura::core::agent_security::resolve_opaque_secrets_for_transport(
                    ev.string_at(vidx), aura::core::agent_security::current_agent_id(),
                    ev.capability_tenant_id());
            if (!http_header_name_ok(name) || !http_header_value_ok(value)) {
                out.fields.clear();
                out.error = std::string(op) + ": invalid header";
                return out;
            }
            out.fields.emplace_back(name, value);
        }
        return out;
    }
    // Framing headers are owned by the primitive: Content-Length is the
    // UTF-8 byte size of the body (#5884), not a caller-supplied count.
    struct curl_slist*
    http_slist_append_fields(struct curl_slist* list,
                             const std::vector<std::pair<std::string, std::string>>& fields) {
        for (const auto& field : fields) {
            if (http_header_name_is(field.first, "content-length") ||
                http_header_name_is(field.first, "transfer-encoding"))
                continue;
            const std::string line = field.first + ": " + field.second;
            list = get_curl().slist_append(list, line.c_str());
        }
        return list;
    }
    bool http_headers_have(const std::vector<std::pair<std::string, std::string>>& fields,
                           std::string_view lower_name) {
        for (const auto& field : fields) {
            if (http_header_name_is(field.first, lower_name))
                return true;
        }
        return false;
    }
    // Issue #5895: one completed transfer. `status` is the last status
    // line (redirect hops replace it). Header names are lowercase. A
    // repeated name is joined with ", ".
    struct HttpCaptured {
        int status = 0;
        std::string body;
        std::vector<std::pair<std::string, std::string>> headers;
    };
    void http_ascii_lower(std::string& text) {
        for (char& ch : text) {
            if (ch >= 'A' && ch <= 'Z')
                ch = static_cast<char>(ch - 'A' + 'a');
        }
    }
    std::string http_trim_copy(std::string_view raw) {
        while (!raw.empty() && (raw.front() == ' ' || raw.front() == '\t'))
            raw.remove_prefix(1);
        while (!raw.empty() && (raw.back() == ' ' || raw.back() == '\t' || raw.back() == '\r' ||
                                raw.back() == '\n'))
            raw.remove_suffix(1);
        return std::string(raw);
    }
    // "HTTP/1.1 200 OK" / "HTTP/2 200". False when the line is a field.
    bool http_status_code(std::string_view line, int& status) {
        // "HTTP/2 200" is 10 bytes; "HTTP/1.1 200 OK" is longer.
        if (line.size() < 10 || line[0] != 'H' || line[1] != 'T' || line[2] != 'T' ||
            line[3] != 'P' || line[4] != '/')
            return false;
        const auto sp = line.find(' ');
        if (sp == std::string_view::npos || sp + 1 >= line.size())
            return false;
        int code = 0;
        std::size_t i = sp + 1;
        if (line[i] < '0' || line[i] > '9')
            return false;
        while (i < line.size() && line[i] >= '0' && line[i] <= '9') {
            code = code * 10 + (line[i] - '0');
            if (code > 999)
                return false;
            ++i;
        }
        status = code;
        return true;
    }
    void http_note_header(HttpCaptured& cap, std::string_view raw) {
        while (!raw.empty() && (raw.back() == '\n' || raw.back() == '\r'))
            raw.remove_suffix(1);
        if (raw.empty())
            return;
        int status = 0;
        if (http_status_code(raw, status)) {
            cap.status = status;
            cap.headers.clear();
            return;
        }
        const auto colon = raw.find(':');
        if (colon == std::string_view::npos || colon == 0)
            return;
        std::string name = http_trim_copy(raw.substr(0, colon));
        http_ascii_lower(name);
        if (name.empty())
            return;
        std::string value = http_trim_copy(raw.substr(colon + 1));
        for (auto& field : cap.headers) {
            if (field.first == name) {
                field.second.append(", ");
                field.second.append(value);
                return;
            }
        }
        cap.headers.emplace_back(std::move(name), std::move(value));
    }
    std::size_t http_header_callback(char* ptr, std::size_t size, std::size_t nmemb,
                                     void* userdata) {
        if (ptr == nullptr || userdata == nullptr)
            return 0;
        const std::size_t nbytes = size * nmemb;
        http_note_header(*static_cast<HttpCaptured*>(userdata), std::string_view(ptr, nbytes));
        return nbytes;
    }
    // Same open-addressed publish as the stats hashes. Void means the
    // table could not be built; a successful empty table is still a hash.
    EvalValue http_kv_hash(Evaluator& ev, std::span<const std::pair<std::string, EvalValue>> kv) {
        std::size_t ncap = ::aura::scale::kBits16;
        while (ncap < kv.size() * 2 + 8)
            ncap *= 2;
        auto* ht = FlatHashTable::create(ncap);
        if (ht == nullptr)
            return make_void();
        auto* meta = ht->metadata();
        auto* keys = ht->keys();
        auto* vals = ht->values();
        const auto hcap = ht->capacity;
        for (const auto& [key, value] : kv) {
            std::uint64_t h = ::aura::compiler::stats::kFnvOffsetBasis;
            for (char c : key)
                h = (h ^ static_cast<std::uint8_t>(c)) * ::aura::compiler::stats::kFnvPrime;
            const auto fp = ::aura::compiler::hash::fingerprint(h);
            const auto kidx = static_cast<std::uint64_t>(ev.push_string_heap(key));
            bool inserted = false;
            for (std::size_t at = 0; at < hcap; ++at) {
                const auto idx = ((h >> 1) + at) & (hcap - 1);
                if (meta[idx] == ::aura::compiler::hash::kEmptySlot) {
                    meta[idx] = fp;
                    keys[idx] = make_string(kidx).val;
                    vals[idx] = value.val;
                    ht->size++;
                    inserted = true;
                    break;
                }
            }
            if (!inserted) {
                FlatHashTable::destroy(ht);
                return make_void();
            }
        }
        // Issue #6300: publish through mint_hash_table so request hashes are
        // owned by this evaluator, tracked by RequestArena, reused via
        // hash_reuse_freelist_, and reclaimable by GC (instead of leaking ~2 KiB
        // per HTTP request in RegionHeap L2).
        return make_hash(ev.mint_hash_table(ht));
    }
    EvalValue http_response_value(Evaluator& ev, const HttpCaptured& cap) {
        std::vector<std::pair<std::string, EvalValue>> fields;
        fields.reserve(cap.headers.size());
        for (const auto& field : cap.headers) {
            const auto vidx = static_cast<std::uint64_t>(ev.push_string_heap(field.second));
            fields.emplace_back(field.first, make_string(vidx));
        }
        const EvalValue headers = http_kv_hash(ev, fields);
        if (is_void(headers))
            return make_void();
        const auto bidx = static_cast<std::uint64_t>(ev.push_string_heap(cap.body));
        const std::pair<std::string, EvalValue> top[] = {
            {"status", make_int(cap.status)},
            {"headers", headers},
            {"body", make_string(bidx)},
        };
        return http_kv_hash(ev, top);
    }
    // 'response among the trailing arguments. A string is not this mode.
    bool http_arg_is_response(Evaluator& ev, const EvalValue& v) {
        if (!types::is_symbol(v))
            return false;
        const auto idx = types::as_symbol_idx(v);
        const auto names = ev.symbol_table_snapshot();
        return idx < names.size() && names[idx] == "response";
    }
} // namespace
namespace {
    // Issue #4381: jailed git child for the Restricted+MT / Strict tenant FS
    // jail (#4233 fence family). Post-fork the child chdir's under the caller's
    // tenant root BEFORE exec — the parent process cwd is never mutated
    // (fiber-safe; the libgit2 in-process backend stays Soft/Off-only because
    // it binds the shared process cwd/repo). argv is explicit (no shell);
    // stderr is silenced like the legacy fallbacks. capture=true collects
    // stdout (raw — the caller keeps its own legacy trailing-newline
    // contract). Returns WEXITSTATUS, or -1 on fork/exec failure.
    int run_git_jailed(aura::compiler::Evaluator& ev, const std::vector<std::string>& args,
                       const std::string& jail_root, bool capture, std::string* out) {
        int pfd[2] = {-1, -1};
        if (capture && ::pipe2(pfd, O_CLOEXEC) != 0)
            return -1;
        int jail_sv[2] = {-1, -1};
        if (!jail_root.empty() &&
            ::socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, jail_sv) != 0) {
            if (capture) {
                ::close(pfd[0]);
                ::close(pfd[1]);
            }
            return -1;
        }
        std::vector<std::string> buf = args; // owned NUL-terminated storage
        pid_t pid = ::fork();
        if (pid < 0) {
            if (capture) {
                ::close(pfd[0]);
                ::close(pfd[1]);
            }
            if (jail_sv[0] >= 0)
                ::close(jail_sv[0]);
            if (jail_sv[1] >= 0)
                ::close(jail_sv[1]);
            return -1;
        }
        if (pid == 0) {
            if (jail_sv[0] >= 0)
                ::close(jail_sv[0]);
            if (!jail_root.empty() && ::chdir(jail_root.c_str()) != 0)
                ::_exit(::aura::scale::kOneTwentySeven);
            if (capture) {
                ::close(pfd[0]);
                ::dup2(pfd[1], STDOUT_FILENO);
                ::close(pfd[1]);
            }
            int devnull = ::open("/dev/null", O_WRONLY);
            if (devnull >= 0) {
                ::dup2(devnull, STDERR_FILENO);
                ::close(devnull);
            }
            // Issue #4413: Landlock after /dev/null is wired, before exec.
            if (!jail_root.empty() && !::aura::compiler::security::apply_tenant_exec_fs_jail(
                                          jail_root.c_str(), jail_sv[1]))
                ::_exit(::aura::scale::kOneTwentySeven);
            std::vector<char*> argv;
            argv.reserve(buf.size() + 2);
            argv.push_back(const_cast<char*>("git"));
            for (auto& s : buf)
                argv.push_back(s.data());
            argv.push_back(nullptr);
            ::execvp("git", argv.data());
            ::_exit(::aura::scale::kOneTwentySeven);
        }
        if (jail_sv[1] >= 0)
            ::close(jail_sv[1]);
        if (!jail_root.empty()) {
            if (capture)
                ::close(pfd[1]);
            return ::aura::compiler::security::tenant_exec_jail_reap(
                pid, jail_sv[0], capture ? pfd[0] : -1, capture ? out : nullptr, jail_root.c_str());
        }
        if (capture) {
            ::close(pfd[1]);
            // Issue #5791: the capture read blocks until the child exits.
            if (out != nullptr)
                ev.read_fd_reclaiming(pfd[0], *out);
            ::close(pfd[0]);
        }
        int status = 0;
        if (ev.waitpid_reclaiming(static_cast<int>(pid), status) != -1 && WIFEXITED(status))
            return WEXITSTATUS(status);
        return -1;
    }
} // namespace
#if AURA_ENABLE_GIT
namespace {
    // Issue #5709: the in-process git backend is the aura-git package's
    // native library (lib/contrib/aura-git/native/git_ext.c), built beside
    // this binary as ext/libaura_git.so (installed: lib/aura/ext/). Only
    // the path of the running executable is used, never an environment
    // variable, because git-native loads it without the std/ffi fence.
    std::string bundled_git_ext_path() {
        std::array<char, ::aura::scale::kFourK> buf{};
        const ssize_t length = ::readlink("/proc/self/exe", buf.data(), buf.size() - 1);
        if (length <= 0)
            return {};
        const std::filesystem::path dir =
            std::filesystem::path(std::string(buf.data(), static_cast<std::size_t>(length)))
                .parent_path();
        for (const auto& candidate : {dir / "ext" / "libaura_git.so",
                                      dir / ".." / "lib" / "aura" / "ext" / "libaura_git.so"}) {
            std::error_code ec;
            if (std::filesystem::is_regular_file(candidate, ec))
                return candidate.string();
        }
        return {};
    }
    void chop_newline(std::string& text) {
        if (!text.empty() && text.back() == '\n')
            text.pop_back();
    }
} // namespace
// Issue #5709: git-* moved to the aura-git package. aura keeps the policy
// half here, so every #4381 / #2072 / #4642 rule still runs in the
// evaluator that owns the tenant state:
//
//   (git-jail op arg...) → 'passthrough | jailed result | failure value
//
// op is "status" "diff" "log" "commit" "branch-current" "stage" or
// "rev-parse". The checks run in the legacy order: #2072 effect choke
// (commit), the #4233 tenant exec fence with a fixed argv, the #4642
// in-range string check of each operand, and the #3802 host-path check of
// each git-stage path. Under an armed jail (Restricted+MT / Strict) the
// git child runs here through run_git_jailed and its result is returned.
// Otherwise the answer is 'passthrough and aura-git/git calls the libgit2
// backend through git-native. A denied check returns the legacy failure
// value: void for the text faces, -1 for commit and stage.
void RegSplitParts::register_git_policy_primitive(Evaluator& ev) {
    ev.defer_std_host_prim("git-jail", [&ev](std::span<const EvalValue> a) -> EvalValue {
        if (a.empty() || !is_string(a[0]))
            return make_void();
        const auto op_idx = as_string_idx(a[0]);
        if (op_idx >= ev.string_heap_.size())
            return make_void();
        const std::string op(ev.string_at(op_idx));
        const auto args = a.subspan(1);
        const auto passthrough = [&ev] { return ev.intern_symbol("passthrough"); };
        constexpr auto kWriteExec = static_cast<std::uint16_t>(
            aura::compiler::security::kEffectWrite | aura::compiler::security::kEffectExec);
        // A captured text face: fence, then jailed child or passthrough.
        const auto text_face = [&ev, &passthrough](const char* fence, const char* prim,
                                                   const std::vector<std::string>& argv,
                                                   bool chop) -> EvalValue {
            std::string jail_root;
            if (!ev.check_tenant_exec_jail(fence, jail_root, prim))
                return make_void();
            if (jail_root.empty())
                return passthrough();
            std::string out;
            (void)run_git_jailed(ev, argv, jail_root, /*capture=*/true, &out);
            if (chop)
                chop_newline(out);
            return make_string(ev.string_heap_.mint(std::move(out)));
        };
        if (op == "status")
            return text_face("status --short", "git-status", {"status", "--short"}, true);
        if (op == "branch-current")
            return text_face("rev-parse --abbrev-ref HEAD", "git-branch-current",
                             {"rev-parse", "--abbrev-ref", "HEAD"}, true);
        if (op == "rev-parse")
            return text_face("rev-parse --short HEAD", "git-rev-parse",
                             {"rev-parse", "--short", "HEAD"}, true);
        if (op == "log") {
            int n = 10;
            if (!args.empty() && is_int(args[0]))
                n = static_cast<int>(
                    std::clamp<std::int64_t>(as_int(args[0]), 1, ::aura::scale::kThousand));
            return text_face("log --oneline", "git-log",
                             {"log", "--oneline", "-n", std::to_string(n)}, true);
        }
        if (op == "diff") {
            bool staged = false;
            if (!args.empty() && is_string(args[0])) {
                const auto mi = as_string_idx(args[0]);
                if (mi < ev.string_heap_.size()) {
                    // Issue #4642: the operand is compared against "staged"
                    // - a one-bit oracle on another principal's string.
                    if (!ev.inrange_string_tenant_allows(mi, kWriteExec, "git-diff"))
                        return make_void();
                    staged = ev.string_at(mi) == "staged";
                }
            }
            if (staged)
                return text_face("diff --staged", "git-diff", {"diff", "--staged"}, false);
            return text_face("diff", "git-diff", {"diff"}, false);
        }
        if (op == "commit") {
            // Issue #2072: exec + network choke first (a commit forks a child
            // and may push through hooks).
            using aura::compiler::security::kEffectExec;
            using aura::compiler::security::kEffectNetwork;
            if (!ev.require_effect(static_cast<std::uint16_t>(kEffectExec | kEffectNetwork),
                                   "git-commit"))
                return make_int(-1);
            std::string jail_root;
            if (!ev.check_tenant_exec_jail("commit", jail_root, "git-commit"))
                return make_int(-1);
            if (args.empty() || !is_string(args[0]))
                return make_int(-1);
            const auto mi = as_string_idx(args[0]);
            if (mi >= ev.string_heap_.size())
                return make_int(-1);
            // Issue #4642: the message leaves the heap into argv or libgit2.
            if (!ev.inrange_string_tenant_allows(mi, kWriteExec, "git-commit"))
                return make_int(-1);
            if (jail_root.empty())
                return passthrough();
            return make_int(run_git_jailed(ev, {"commit", "-m", std::string(ev.string_at(mi))},
                                           jail_root, /*capture=*/false, nullptr));
        }
        if (op == "stage") {
            if (args.empty())
                return make_int(-1);
            std::string jail_root;
            if (!ev.check_tenant_exec_jail("add", jail_root, "git-stage"))
                return make_int(-1);
            std::vector<std::string> argv{"add"};
            for (const auto& v : args) {
                if (!is_string(v))
                    return make_int(-1);
                const auto si = as_string_idx(v);
                if (si >= ev.string_heap_.size())
                    return make_int(-1);
                // Issue #4642: the path bytes leave the heap into git add.
                if (!ev.inrange_string_tenant_allows(si, kWriteExec, "git-stage"))
                    return make_int(-1);
                if (jail_root.empty())
                    continue;
                // Issue #4381 AC3: every path resolves under the tenant root.
                std::string resolved;
                if (!ev.check_tenant_host_path(std::string(ev.string_at(si)), resolved,
                                               "git-stage"))
                    return make_int(-1);
                argv.push_back(std::move(resolved));
            }
            if (jail_root.empty())
                return passthrough();
            return make_int(run_git_jailed(ev, argv, jail_root, /*capture=*/false, nullptr));
        }
        return make_void();
    });
    // (git-native name) → closure for git:<name> in the bundled backend.
    ev.defer_std_host_prim("git-native", [&ev](std::span<const EvalValue> a) -> EvalValue {
        if (a.empty() || !is_string(a[0]))
            return ev.make_refusal_error("error: git-native expected (git-native name)");
        const auto ni = as_string_idx(a[0]);
        if (ni >= ev.string_heap_.size())
            return make_void();
        // Issue #4381 AC2: libgit2 binds the shared process cwd, so the
        // in-process backend stays Soft/Off-only. Under an armed jail only
        // git-jail's jailed child may touch a repository.
        std::string jail_root;
        if (!ev.check_tenant_exec_jail("status", jail_root, "git-native"))
            return make_void();
        if (!jail_root.empty()) {
            ev.bump_capability_denial();
            return ev.make_refusal_error(
                "error: git-native is off under a tenant exec jail; use aura-git/git");
        }
        const std::string path = bundled_git_ext_path();
        if (path.empty())
            return ev.make_refusal_error(
                "error: aura-git native backend not found (ext/libaura_git.so beside aura; "
                "build with libgit2)");
        return ev.ffi_runtime_.bundled_ext_func(path, "git", std::string(ev.string_at(ni)),
                                                &ev.string_heap_);
    });
}
#endif
void register_git_primitives(PrimRegistrar add, Evaluator& ev) {
#if !AURA_ENABLE_GIT
    // Issue #1970: integration vertical disabled for this build.
    (void)add;
    (void)ev;
    return;
#else
    // ── Git integration (Issue #96) ─────────────────────────────
    // Issue #5709: the git-* surface is the aura-git package. aura keeps
    // the policy prim (git-jail) and the loader of the bundled libgit2
    // backend (git-native). Issue #1970: AURA_ENABLE_GIT=OFF drops both.
    (void)add;
    RegSplitParts::register_git_policy_primitive(ev);
#endif // AURA_ENABLE_GIT
}
// Issue #4561: the process fd table is shared across tenants. Stamp the
// creating tenant when this process mints an fd. Soft / Off and
// single-tenant Restricted never touch the map. Restricted+MT and Strict
// deny recv/send/close/read when the fd is foreign or was not minted here.
namespace {
    bool fd_owner_face_active(const Evaluator& ev) noexcept {
        const auto mode = ev.effect_sandbox_mode();
        if (mode == 0)
            return false;
        return mode == 2 || ::aura::core::sandbox::is_strict() ||
               ::aura::core::provenance::multi_tenant_env_active();
    }
    // Issue #4922: one record per minted fd. The minting Evaluator is part
    // of the record so teardown closes only fds this instance still owns —
    // a number the kernel re-hands to another tenant after a close keeps
    // its new owner and is not closed twice.
    struct MintedFd {
        std::uint64_t tenant = 0;
        const Evaluator* ev = nullptr;
    };
    struct FdTenantTable {
        std::mutex mu;
        std::unordered_map<int, MintedFd> owner;
        // Issue #4922: fds this Evaluator minted and has not released yet.
        // sys-close drains its own entry; ~Evaluator drains the whole set so
        // a tenant without a sys-close call does not hold an OS fd to exit.
        std::unordered_map<const Evaluator*, std::unordered_set<int>> owned;
    };
    FdTenantTable& fd_tenant_table() {
        static FdTenantTable table;
        return table;
    }
    void stamp_minted_fd_tenant(const Evaluator& ev, int fd) {
        if (!fd_owner_face_active(ev) || fd < 0)
            return;
        auto& table = fd_tenant_table();
        std::scoped_lock<std::mutex> lock(table.mu);
        table.owner[fd] = MintedFd{ev.capability_tenant_id(), &ev};
        table.owned[&ev].insert(fd);
    }
    void erase_minted_fd_tenant(const Evaluator& ev, int fd) {
        if (!fd_owner_face_active(ev) || fd < 0)
            return;
        auto& table = fd_tenant_table();
        std::scoped_lock<std::mutex> lock(table.mu);
        table.owner.erase(fd);
        if (const auto it = table.owned.find(&ev); it != table.owned.end())
            it->second.erase(fd);
    }
    // true: the caller may use fd. false: do not recv, send, close, or read.
    // A mismatch or an fd this process did not mint emits IsolationDeny and
    // still returns false when a cross-grant would have allowed the audit.
    bool minted_fd_tenant_allows(Evaluator& ev, int fd, std::string_view op) {
        if (!fd_owner_face_active(ev))
            return true;
        bool minted = false;
        std::uint64_t owner = 0;
        {
            auto& table = fd_tenant_table();
            std::scoped_lock<std::mutex> lock(table.mu);
            const auto it = table.owner.find(fd);
            if (it != table.owner.end()) {
                minted = true;
                owner = it->second.tenant;
            }
        }
        if (minted && owner == ev.capability_tenant_id())
            return true;
        (void)ev.check_workspace_isolation(ev.capability_tenant_id(), minted ? owner : 0,
                                           /*required_effects=*/0, op);
        return false;
    }
} // namespace
void register_network_primitives(PrimRegistrar add, Evaluator& ev) {
    // Issue #4504: environ and self-path reads are host io-read channels.
    // Same deny_io shape as register_file_primitives (command-line, #2478):
    // allow when the sandbox is off or the principal holds the named cap /
    // io / *; otherwise bump_capability_denial() and return the error with
    // the host value unread. No new cap name / effect bit / query key.
    const auto deny_io = [&ev](std::string_view cap, std::string_view msg) -> EvalValue {
        if (!ev.sandbox_mode() || ev.has_capability(cap) ||
            ev.has_capability(aura::compiler::security::kCapIo) ||
            ev.has_capability(aura::compiler::security::kCapWildcard))
            return make_void();
        ev.bump_capability_denial();
        return ev.make_refusal_error(std::string(msg));
    };
    // ── Environment + HTTP primitives ────────────────────────
    add("getenv", [&ev, deny_io](std::span<const EvalValue> a) -> EvalValue {
        if (a.empty() || !types::is_string(a[0]))
            return make_void();
        // Issue #4504: fail closed behind the io-read fence BEFORE ::getenv.
        // On deny the value is never copied into string_heap_. #4494 (unset →
        // #f) stays on the allowed path below; Soft/Off still reads because
        // deny_io allows before the cap check.
        if (auto denied = deny_io(aura::compiler::security::kCapIoRead,
                                  "capability denied: io-read required");
            is_error(denied))
            return denied;
        // Issue #4642: the env name leaves the heap into ::getenv. The
        // io-read fence above is a capability check, not a tenant check -
        // in-range before the copy (the dispatch effect stays kEffectNone).
        // The io error shape stays reserved for the io-read denial; a stamp
        // mismatch is an IsolationDeny and the env value is unread.
        const auto nidx = types::as_string_idx(a[0]);
        if (nidx >= ev.string_heap_.size())
            return make_void();
        if (!ev.inrange_string_tenant_allows(nidx, aura::compiler::security::kEffectNone, "getenv"))
            return make_void();
        auto name = ev.string_at(nidx);
        auto* val = ::getenv(name.c_str());
        // Issue #4494: unset → #f (R7RS get-environment-variable), so the
        // (or (getenv "X") default) idiom falls back. Void was truthy.
        if (!val)
            return types::make_bool(false);
        auto sidx = ev.string_heap_.mint(std::string(val));
        return types::make_string(sidx);
    });
    // Issue #2772: absolute path of this process image so denseness
    // multi-process probes can re-exec without relying on a non-exported
    // AURA_BIN shell variable. Prefer /proc/self/exe; fall back to env.
    add("aura-executable-path", [&ev](std::span<const EvalValue>) -> EvalValue {
        auto path = aura::compiler::paths::resolve_self_executable();
        if (path.empty())
            return make_void();
        auto sidx = ev.string_heap_.mint(std::move(path));
        return types::make_string(sidx);
    });
    // Issue #1077: shell-safe quoting for popen fallback (single-quote +
    // escape embedded quotes). Prefer native libcurl when available.
    auto shell_single_quote = [](std::string_view s) -> std::string {
        std::string out;
        out.reserve(s.size() + 2);
        out.push_back('\'');
        for (char c : s) {
            if (c == '\'')
                out += "'\\''";
            else
                out.push_back(c);
        }
        out.push_back('\'');
        return out;
    };
    // ── HTTP primitives (libcurl preferred; shell fallback is quoted) ─
    // The registrar is the friend that can touch the private heap. A macro
    // keeps the defer_std_host_prim lines in the shape the #4382/#4559
    // source checks locate, and expands inside the lambdas that capture ev.
#define HTTP_FAIL(msg)                                                                             \
    make_primitive_error(ev.string_heap_, ev.error_values_, (msg), ev.primitive_error_counter_ptr())
    ev.defer_std_host_prim(
        "http-get", [&ev, shell_single_quote](std::span<const EvalValue> a) -> EvalValue {
            if (a.empty() || !types::is_string(a[0]))
                return make_void();
            const auto uidx = types::as_string_idx(a[0]);
            if (uidx >= ev.string_heap_.size())
                return make_void();
            // Issue #4559: the URL bytes leave the heap into libcurl —
            // in-range before any copy (Network face).
            if (!ev.inrange_string_tenant_allows(uidx, aura::compiler::security::kEffectNetwork,
                                                 "http-get"))
                return make_void();
            const auto& url = ev.string_at(uidx);
            // Issue #4382: scheme jail — only http/https under the tenant
            // jail; file:// and other schemes deny IsolationDeny
            // tenant-path-escape with zero perform.
            if (!ev.check_tenant_http_scheme(url, "http-get"))
                return make_void();
            // Optional second argument: a headers hash (#5884) or the total
            // timeout in seconds. A headers hash may be followed by the
            // timeout. Absent timeout uses AURA_HTTP_TIMEOUT, then 120.
            const bool headers_at_1 = a.size() >= 2 && is_hash(a[1]);
            const EvalValue* timeout_slot = nullptr;
            if (headers_at_1) {
                if (a.size() >= 3)
                    timeout_slot = &a[2];
            } else if (a.size() >= 2) {
                timeout_slot = &a[1];
            }
            long timeout_sec = 0;
            if (timeout_slot != nullptr) {
                const TimeoutArg parsed = timeout_from_value(*timeout_slot);
                if (parsed.kind != TimeoutArgKind::Ok)
                    return HTTP_FAIL("http-get: bad timeout");
                timeout_sec = parsed.seconds;
            } else {
                timeout_sec = http_default_timeout_sec();
            }
            HttpHeaderTable extra_headers;
            if (headers_at_1) {
                extra_headers = read_http_header_table(ev, a[1], "http-get");
                if (extra_headers.denied)
                    return make_void();
                if (!extra_headers.error.empty())
                    return HTTP_FAIL(extra_headers.error);
            }
            const long connect_sec = http_connect_timeout_sec(timeout_sec);
            const std::string url_copy(url);
            // Issue #5274: libcurl blocks on this thread. Do not keep the
            // mutation hold across that wait. url_copy outlives the abort.
            (void)aura_mutation_hold_release_before_block();
            // Prefer libcurl (no shell) when available.
            if (!get_curl().load()) {
                // Issue #1160: no shell fallback. Without libcurl, refuse
                // rather than interpolate the URL into popen/curl.
                (void)shell_single_quote;
                return HTTP_FAIL("http-get: libcurl unavailable");
            }
            (void)shell_single_quote;
            CURL* curl = get_curl().easy_init();
            if (!curl)
                return HTTP_FAIL("http-get: curl init failed");
            struct curl_slist* req_headers = nullptr;
            if (!extra_headers.fields.empty())
                req_headers = http_slist_append_fields(req_headers, extra_headers.fields);
            std::string result;
            get_curl().easy_setopt(curl, CURLOPT_URL, url_copy.c_str());
            get_curl().easy_setopt(curl, CURLOPT_HTTPGET, 1L);
            get_curl().easy_setopt(curl, CURLOPT_WRITEFUNCTION, curl_write_callback());
            get_curl().easy_setopt(curl, CURLOPT_WRITEDATA, &result);
            get_curl().easy_setopt(curl, CURLOPT_TIMEOUT, timeout_sec);
            get_curl().easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, connect_sec);
            get_curl().easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
            get_curl().easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 1L);
            get_curl().easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, 2L);
            get_curl().easy_setopt(curl, CURLOPT_USERAGENT, "aura/1.0");
            get_curl().easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
            if (req_headers != nullptr)
                get_curl().easy_setopt(curl, CURLOPT_HTTPHEADER, req_headers);
            // Issue #4382: restrict protocols to http/https —
            // redirects onto file:// or other schemes are refused
            // by the library (REDIR_PROTOCOLS).
            get_curl().easy_setopt(curl, CURLOPT_PROTOCOLS,
                                   static_cast<long>(CURLPROTO_HTTP | CURLPROTO_HTTPS));
            get_curl().easy_setopt(curl, CURLOPT_REDIR_PROTOCOLS,
                                   static_cast<long>(CURLPROTO_HTTP | CURLPROTO_HTTPS));
            CURLcode res;
            {
                // Issue #5274: perform blocks for up to the whole timeout with
                // this body's frames live. Certify the segment so a sibling's
                // sweep is not frozen out for the length of a slow request.
                aura::perf_obs::FiberBlockScope io_block(aura::perf_obs::BlockCategory::Io,
                                                         "http-get");
                TwPlainPark park_a;
                res = get_curl().easy_perform(curl);
            }
            if (req_headers != nullptr)
                get_curl().slist_free_all(req_headers);
            get_curl().easy_cleanup(curl);
            if (res != CURLE_OK)
                return HTTP_FAIL(http_transport_error("http-get", res));
            // CURLE_OK with an empty body is a successful empty string.
            auto sidx = ev.string_heap_.mint(std::move(result));
            return types::make_string(sidx);
        });
    ev.defer_std_host_prim("http-post", [&ev](std::span<const EvalValue> a) -> EvalValue {
        ::aura::observability::SdtHttpPost sdt_post;
        if (a.size() < 2 || !types::is_string(a[0]) || !types::is_string(a[1]))
            return make_void();
        // Issue #1077: bounds-check before string_heap_ index.
        const auto uidx = types::as_string_idx(a[0]);
        const auto bidx = types::as_string_idx(a[1]);
        if (uidx >= ev.string_heap_.size() || bidx >= ev.string_heap_.size())
            return make_void();
        // Issue #4559: URL / body / auth all leave the heap (wire or the
        // CLI fallback's header pipe) — in-range each before any copy.
        if (!ev.inrange_string_tenant_allows(uidx, aura::compiler::security::kEffectNetwork,
                                             "http-post"))
            return make_void();
        if (!ev.inrange_string_tenant_allows(bidx, aura::compiler::security::kEffectNetwork,
                                             "http-post"))
            return make_void();
        if (a.size() >= 3 && types::is_string(a[2])) {
            const auto aidx = types::as_string_idx(a[2]);
            if (aidx < ev.string_heap_.size() &&
                !ev.inrange_string_tenant_allows(aidx, aura::compiler::security::kEffectNetwork,
                                                 "http-post"))
                return make_void();
        }
        auto& curl_url = ev.mutable_string_at(uidx);
        auto& curl_body = ev.mutable_string_at(bidx);
        std::string auth;
        if (a.size() >= 3 && types::is_string(a[2])) {
            const auto aidx = types::as_string_idx(a[2]);
            if (aidx < ev.string_heap_.size())
                auth = ev.string_at(aidx);
        }
        // Issue #4382: scheme jail — same fence as http-get, before the
        // async / libcurl / CLI paths (zero perform / zero exec on deny).
        if (!ev.check_tenant_http_scheme(curl_url, "http-post"))
            return make_void();
        // Issue #4559: the fence above precedes this copy. A headers hash
        // (#5884) is neither the bearer nor the timeout; the async face has
        // no header argument, so a hash skips it and the libcurl path below
        // sends the fields. Content-Length stays the body's UTF-8 byte size.
        std::string url_copy = curl_url;
        bool has_headers = false;
        const EvalValue* header_arg = nullptr;
        TimeoutArg explicit_timeout;
        bool saw_timeout = false;
        for (std::size_t i = 2; i < a.size(); ++i) {
            const auto& slot = a[i];
            if (i == 2 && types::is_string(slot))
                continue;
            if (types::is_hash(slot)) {
                if (has_headers)
                    return HTTP_FAIL("http-post: duplicate headers");
                has_headers = true;
                header_arg = &slot;
                continue;
            }
            if (types::is_int(slot) || types::is_float(slot)) {
                explicit_timeout = timeout_from_value(slot);
                saw_timeout = true;
                continue;
            }
            return HTTP_FAIL("http-post: bad timeout");
        }
        if (saw_timeout && explicit_timeout.kind != TimeoutArgKind::Ok)
            return HTTP_FAIL("http-post: bad timeout");
        const long timeout_sec = explicit_timeout.kind == TimeoutArgKind::Ok
                                     ? explicit_timeout.seconds
                                     : http_default_timeout_sec();
        const long connect_sec = http_connect_timeout_sec(timeout_sec);
        // Async HTTP via thread (fiber-friendly, serve mode only).
        // Issue #4053: copy URL/body before unlocking denseness body mutex
        // (Soft Ready #4048 holds it for the whole denseness apply_closure).
        // Unlock across the wait/yield so N denseness http-post calls can
        // overlap under Soft Ready workers=1; re-lock before touching the
        // Evaluator heap again (same protocol as fiber:join / #2869).
        if (aura::messaging::g_http_post_async && !has_headers) {
            std::string body_copy = curl_body;
            std::optional<std::string> posted;
            // Issue #5274: copies are already off the heap. Drop the hold
            // before yield/curl so a 20–60s chat cannot pin the budget.
            (void)aura_mutation_hold_release_before_block();
            {
                aura::messaging::DensenessBodyLockWaitGuard body_http_guard;
                // Issue #5274: the async hand-off still parks THIS body until
                // the worker answers; certify its frames for that span.
                TwPlainPark park_a;
                posted = aura::messaging::g_http_post_async(url_copy, body_copy, auth, timeout_sec);
            }
            // Issue #5506: an engaged result is the POST's answer - including
            // an empty body. Falling through to the synchronous path re-sent
            // non-idempotent requests after a spurious wake.
            if (posted.has_value()) {
                auto sidx = ev.string_heap_.mint(std::move(*posted));
                return types::make_string(sidx);
            }
        }
        // Try native libcurl (synchronous, default path).
        // Issue #5214: a loaded libcurl that fails, returns an empty body,
        // or whose easy_init fails must not POST again through the CLI.
        // Issue #5267: CURLE_OK with an empty body is a successful empty
        // string. A transport failure is an error value, still with no
        // CLI fallback.
        std::string result;
        const bool curl_loaded = get_curl().load();
        if (curl_loaded) {
            auto& curl_url = ev.mutable_string_at(types::as_string_idx(a[0]));
            auto& curl_body = ev.mutable_string_at(types::as_string_idx(a[1]));
            // Issue #5884: copy header bytes before the hold drops. A caller
            // Content-Length is ignored; POSTFIELDSIZE below is the byte size.
            HttpHeaderTable extra;
            if (has_headers && header_arg != nullptr) {
                extra = read_http_header_table(ev, *header_arg, "http-post");
                if (extra.denied)
                    return make_void();
                if (!extra.error.empty())
                    return HTTP_FAIL(extra.error);
            }
            CURL* curl = get_curl().easy_init();
            if (!curl)
                return HTTP_FAIL("http-post: curl init failed");
            struct curl_slist* headers = nullptr;
            if (!http_headers_have(extra.fields, "content-type"))
                headers = get_curl().slist_append(headers, "Content-Type: application/json");
            if (a.size() >= 3 && types::is_string(a[2])) {
                const std::string auth =
                    aura::core::agent_security::resolve_opaque_secrets_for_transport(
                        ev.string_at(types::as_string_idx(a[2])),
                        aura::core::agent_security::current_agent_id(), ev.capability_tenant_id());
                headers = get_curl().slist_append(
                    headers, (std::string("Authorization: Bearer ") + auth).c_str());
            }
            if (!extra.fields.empty())
                headers = http_slist_append_fields(headers, extra.fields);
            std::string response;
            // Issue #5274: POSTFIELDS is not copied by libcurl. Snapshot
            // first, then drop the hold, so an abort cannot free the buffer
            // perform is about to read.
            const std::string url_io(curl_url);
            const std::string body_io(curl_body);
            (void)aura_mutation_hold_release_before_block();
            get_curl().easy_setopt(curl, CURLOPT_URL, url_io.c_str());
            get_curl().easy_setopt(curl, CURLOPT_POST, 1L);
            get_curl().easy_setopt(curl, CURLOPT_POSTFIELDS, body_io.c_str());
            get_curl().easy_setopt(curl, CURLOPT_POSTFIELDSIZE, static_cast<long>(body_io.size()));
            get_curl().easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
            get_curl().easy_setopt(curl, CURLOPT_WRITEFUNCTION, curl_write_callback());
            get_curl().easy_setopt(curl, CURLOPT_WRITEDATA, &response);
            get_curl().easy_setopt(curl, CURLOPT_TIMEOUT, timeout_sec);
            get_curl().easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, connect_sec);
            get_curl().easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
            get_curl().easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 1L);
            get_curl().easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, 2L);
            get_curl().easy_setopt(curl, CURLOPT_USERAGENT, "aura/1.0");
            // Issue #4382: restrict protocols to http/https — the
            // scheme fence already denied non-http(s) URLs; this
            // keeps redirects and libcurl default schemes in line.
            get_curl().easy_setopt(curl, CURLOPT_PROTOCOLS,
                                   static_cast<long>(CURLPROTO_HTTP | CURLPROTO_HTTPS));
            get_curl().easy_setopt(curl, CURLOPT_REDIR_PROTOCOLS,
                                   static_cast<long>(CURLPROTO_HTTP | CURLPROTO_HTTPS));
            CURLcode res;
            {
                // Issue #5274: see the http-get perform above — a chat request
                // can block for 20-60 s with this body's frames live.
                aura::perf_obs::FiberBlockScope io_block(aura::perf_obs::BlockCategory::Io,
                                                         "http-post");
                TwPlainPark park_a;
                res = get_curl().easy_perform(curl);
            }
            get_curl().slist_free_all(headers);
            get_curl().easy_cleanup(curl);
            if (res != CURLE_OK)
                return HTTP_FAIL(http_transport_error("http-post", res));
            result = std::move(response);
        }
        // CLI only when libcurl cannot be loaded. The bearer is written to
        // a pipe and passed as `-H @/dev/fd/N`, never as an argv element.
        // `--config -` would steal stdin from the body, so it is not used.
        // A headers hash needs libcurl: the CLI face only knows the bearer.
        if (!curl_loaded) {
            if (has_headers)
                return HTTP_FAIL("http-post: libcurl unavailable");
            // Issue #5274: own the bytes before fork/wait. A hold released
            // here must not leave the child reading a restored heap.
            const std::string url = ev.string_at(types::as_string_idx(a[0]));
            const std::string body = ev.string_at(types::as_string_idx(a[1]));
            (void)aura_mutation_hold_release_before_block();
            // Soft scheme fence is a pass-through. A leading '-' would be
            // a curl option if it were a positional URL. Reject before exec.
            if (!url.empty() && url.front() == '-')
                return HTTP_FAIL("http-post: url rejected");
            std::string auth_line;
            if (a.size() >= 3 && types::is_string(a[2])) {
                const auto aidx = types::as_string_idx(a[2]);
                if (aidx < ev.string_heap_.size())
                    auth_line =
                        std::string("Authorization: Bearer ") +
                        aura::core::agent_security::resolve_opaque_secrets_for_transport(
                            ev.string_at(aidx), aura::core::agent_security::current_agent_id(),
                            ev.capability_tenant_id()) +
                        "\n";
            }
            const bool want_auth = !auth_line.empty();
            std::array<int, 2> in_pipe{-1, -1};
            std::array<int, 2> out_pipe{-1, -1};
            std::array<int, 2> hdr_pipe{-1, -1};
            if (::pipe2(in_pipe.data(), O_CLOEXEC) != 0)
                return HTTP_FAIL("http-post: pipe failed");
            if (::pipe2(out_pipe.data(), O_CLOEXEC) != 0) {
                ::close(in_pipe[0]);
                ::close(in_pipe[1]);
                return HTTP_FAIL("http-post: pipe failed");
            }
            if (want_auth && ::pipe2(hdr_pipe.data(), O_CLOEXEC) != 0) {
                ::close(in_pipe[0]);
                ::close(in_pipe[1]);
                ::close(out_pipe[0]);
                ::close(out_pipe[1]);
                return HTTP_FAIL("http-post: pipe failed");
            }
            // dup2 in the child clears CLOEXEC on this kept fd so curl can
            // read the header after exec. The number is chosen here, before
            // fork, and is not one of the pipe ends.
            int hdr_keep = ::aura::scale::kHundred;
            const auto pipe_taken = [&](int fd) {
                return fd == in_pipe[0] || fd == in_pipe[1] || fd == out_pipe[0] ||
                       fd == out_pipe[1] || fd == hdr_pipe[0] || fd == hdr_pipe[1];
            };
            if (pipe_taken(hdr_keep))
                hdr_keep = 101;
            if (pipe_taken(hdr_keep))
                hdr_keep = 102;
            const std::string hdr_arg = std::string("@/dev/fd/") + std::to_string(hdr_keep);
            std::vector<std::string> argv_store;
            argv_store.emplace_back("curl");
            argv_store.emplace_back("-s");
            argv_store.emplace_back("-X");
            argv_store.emplace_back("POST");
            argv_store.emplace_back("--data-binary");
            argv_store.emplace_back("@-");
            argv_store.emplace_back("-H");
            argv_store.emplace_back("Content-Type: application/json");
            argv_store.emplace_back("--max-time");
            argv_store.emplace_back(std::to_string(timeout_sec));
            argv_store.emplace_back("--connect-timeout");
            argv_store.emplace_back(std::to_string(connect_sec));
            // Issue #4382: restrict protocols to http/https (and
            // redirects onto them) — mirrors the libcurl face.
            argv_store.emplace_back("--proto");
            argv_store.emplace_back("=http,https");
            argv_store.emplace_back("--proto-redir");
            argv_store.emplace_back("=http,https");
            if (want_auth) {
                argv_store.emplace_back("-H");
                argv_store.push_back(hdr_arg);
            }
            argv_store.emplace_back("--url");
            argv_store.push_back(url);
            std::vector<char*> argv_ptrs;
            argv_ptrs.reserve(argv_store.size() + 1);
            for (auto& word : argv_store)
                argv_ptrs.push_back(word.data());
            argv_ptrs.push_back(nullptr);
            const pid_t pid = ::fork();
            if (pid < 0) {
                ::close(in_pipe[0]);
                ::close(in_pipe[1]);
                ::close(out_pipe[0]);
                ::close(out_pipe[1]);
                if (want_auth) {
                    ::close(hdr_pipe[0]);
                    ::close(hdr_pipe[1]);
                }
                return HTTP_FAIL("http-post: fork failed");
            }
            if (pid == 0) {
                ::close(in_pipe[1]);
                ::close(out_pipe[0]);
                if (want_auth)
                    ::close(hdr_pipe[1]);
                if (::dup2(in_pipe[0], STDIN_FILENO) < 0 || ::dup2(out_pipe[1], STDOUT_FILENO) < 0)
                    ::_exit(::aura::scale::kOneTwentySeven);
                if (in_pipe[0] != STDIN_FILENO)
                    ::close(in_pipe[0]);
                if (out_pipe[1] != STDOUT_FILENO)
                    ::close(out_pipe[1]);
                if (want_auth) {
                    if (::dup2(hdr_pipe[0], hdr_keep) < 0)
                        ::_exit(::aura::scale::kOneTwentySeven);
                    if (hdr_pipe[0] != hdr_keep)
                        ::close(hdr_pipe[0]);
                }
                ::execvp(argv_ptrs[0], argv_ptrs.data());
                ::_exit(::aura::scale::kOneTwentySeven);
            }
            ::close(in_pipe[0]);
            ::close(out_pipe[1]);
            if (want_auth)
                ::close(hdr_pipe[0]);
            auto write_full = [](int dest, std::string_view bytes) {
                while (!bytes.empty()) {
                    const ssize_t wrote = ::write(dest, bytes.data(), bytes.size());
                    if (wrote < 0) {
                        if (errno == EINTR)
                            continue;
                        return false;
                    }
                    if (wrote == 0)
                        return false;
                    bytes.remove_prefix(static_cast<std::size_t>(wrote));
                }
                return true;
            };
            if (want_auth) {
                (void)write_full(hdr_pipe[1], auth_line);
                ::close(hdr_pipe[1]);
            }
            (void)write_full(in_pipe[1], body);
            ::close(in_pipe[1]);
            // Issue #5791: curl's stdout read blocks for the whole transfer.
            ev.read_fd_reclaiming(out_pipe[0], result);
            ::close(out_pipe[0]);
            int cstat = 0;
            const int waited = ev.waitpid_reclaiming(static_cast<int>(pid), cstat);
            if (waited < 0 || !WIFEXITED(cstat))
                return HTTP_FAIL("http-post: curl failed");
            const int code = WEXITSTATUS(cstat);
            if (code == static_cast<int>(CURLE_OPERATION_TIMEDOUT))
                return HTTP_FAIL("http-post: timeout");
            if (code == ::aura::scale::kOneTwentySeven)
                return HTTP_FAIL("http-post: curl unavailable");
            if (code != 0)
                return HTTP_FAIL("http-post: curl exit " + std::to_string(code));
        }
        // Empty body on success stays a string. Failure returned above.
        auto sidx = ev.string_heap_.mint(std::move(result));
        return types::make_string(sidx);
    });
#undef HTTP_FAIL
#if AURA_ENABLE_TCP
    // ── Issue #5716 / #5702: Non-blocking socket IO + shared wait_fd ─────────
    auto set_fd_nonblock = [](int fd) noexcept {
        if (fd < 0)
            return;
        const int fl = ::fcntl(fd, F_GETFL, 0);
        if (fl >= 0 && (fl & O_NONBLOCK) == 0)
            (void)::fcntl(fd, F_SETFL, fl | O_NONBLOCK);
    };
    // Issue #5716 / #5727: return the queryable 'cancelled symbol when woken
    // by (fiber:cancel) during a blocking socket / wait-fd wait, so callers
    // can inspect it (like 'timeout) and still run cleanup such as (tcp-close).
    auto make_io_cancel_cond = [&ev]() -> EvalValue { return ev.intern_symbol("cancelled"); };
    auto io_wait_fd = [](int fd, std::uint32_t want_events,
                         int timeout_ms) noexcept -> aura::serve::FdWaitStatus {
        return static_cast<aura::serve::FdWaitStatus>(aura_io_wait_fd(fd, want_events, timeout_ms));
    };
#ifdef __linux__
    constexpr std::uint32_t kIoReadMask = EPOLLIN;
    constexpr std::uint32_t kIoWriteMask = EPOLLOUT;
#else
    constexpr std::uint32_t kIoReadMask = 1u;
    constexpr std::uint32_t kIoWriteMask = 2u;
#endif
    // (wait-fd fd events [timeout-ms]) → 'ready | 'timeout | () | fiber-cancelled
    // Issue #5716 / #5702: generic non-blocking fd wait entry point.
    // events: 'read / "read" / 1, 'write / "write" / 2, 'read-write / "read-write" / 3.
    ev.defer_std_host_prim(
        "wait-fd",
        [&ev, io_wait_fd, make_io_cancel_cond](std::span<const EvalValue> a) -> EvalValue {
            if (a.size() < 2 || !types::is_int(a[0]))
                return make_void();
            const auto fd = static_cast<int>(types::as_int(a[0]));
            if (fd < 0 || !minted_fd_tenant_allows(ev, fd, "wait-fd"))
                return make_void();
            std::uint32_t mask = 0;
            if (types::is_int(a[1])) {
                const auto bits = types::as_int(a[1]);
                if (bits & 1)
                    mask |= kIoReadMask;
                if (bits & 2)
                    mask |= kIoWriteMask;
            } else {
                std::string evname;
                if (types::is_string(a[1])) {
                    const auto sidx = types::as_string_idx(a[1]);
                    if (sidx < ev.string_heap_.size())
                        evname = ev.string_at(sidx);
                } else if (types::is_symbol(a[1])) {
                    const auto sidx = types::as_symbol_idx(a[1]);
                    const auto syms = ev.symbol_table_snapshot();
                    if (sidx < syms.size())
                        evname = syms[sidx];
                }
                if (evname == "read" || evname == "in")
                    mask = kIoReadMask;
                else if (evname == "write" || evname == "out")
                    mask = kIoWriteMask;
                else if (evname == "read-write" || evname == "rw" || evname == "both")
                    mask = kIoReadMask | kIoWriteMask;
            }
            if (mask == 0)
                return make_void();
            int timeout_ms = -1;
            if (a.size() >= 3 && types::is_int(a[2])) {
                const auto t = types::as_int(a[2]);
                timeout_ms = t < 0 ? -1 : static_cast<int>(std::min<std::int64_t>(t, 3'600'000));
            }
            aura::perf_obs::FiberBlockScope io_block(aura::perf_obs::BlockCategory::Io, "wait-fd");
            const auto st = io_wait_fd(fd, mask, timeout_ms);
            if (st == aura::serve::FdWaitStatus::Cancelled) {
                (void)aura_fiber_cancel_take_current();
                return make_io_cancel_cond();
            }
            if (st == aura::serve::FdWaitStatus::Timeout)
                return ev.intern_symbol("timeout");
            if (st == aura::serve::FdWaitStatus::Ready)
                return ev.intern_symbol("ready");
            return make_void();
        });
    // ── TCP socket primitives ────────────────────────────────
    // Issue #1975: client path (connect/send/recv/close).
    // Issue #2771: server path (listen/accept/accept-timeout/local-port)
    // Issue #5716 / #5727: non-blocking O_NONBLOCK sockets integrated with Scheduler epoll.
    ev.defer_std_host_prim(
        "tcp-connect",
        [&ev, set_fd_nonblock, io_wait_fd,
         make_io_cancel_cond](std::span<const EvalValue> a) -> EvalValue {
            if (a.size() < 2 || !types::is_string(a[0]) || !types::is_int(a[1]))
                return make_void();
            const auto hidx = types::as_string_idx(a[0]);
            if (hidx >= ev.string_heap_.size())
                return make_void();
            if (!ev.inrange_string_tenant_allows(hidx, aura::compiler::security::kEffectNetwork,
                                                 "tcp-connect"))
                return make_void();
            auto host = ev.string_at(hidx);
            const auto port_num = types::as_int(a[1]);
            if (port_num < 0 || port_num > 65535)
                return make_void();
            if (!aura::compiler::security::host_in_net_scope(host)) {
                ev.bump_capability_denial();
                return ev.make_refusal_error(
                    std::string("effect-denied: network target not granted: ") + host +
                    " op=tcp-connect");
            }
            int fd = -1;
            sockaddr_in sin{};
            struct addrinfo* res = nullptr;
            const sockaddr* sa = nullptr;
            socklen_t salen = 0;
            // Fast path for IPv4 literals (avoids getaddrinfo lock/syscall overhead).
            if (::inet_pton(AF_INET, host.c_str(), &sin.sin_addr) == 1) {
                sin.sin_family = AF_INET;
                sin.sin_port = htons(static_cast<std::uint16_t>(port_num));
                fd = ::socket(AF_INET, SOCK_STREAM, 0);
                sa = reinterpret_cast<const sockaddr*>(&sin);
                salen = sizeof(sin);
            } else {
                auto port_str = std::to_string(port_num);
                struct addrinfo hints{};
                hints.ai_family = AF_UNSPEC;
                hints.ai_socktype = SOCK_STREAM;
                if (::getaddrinfo(host.c_str(), port_str.c_str(), &hints, &res) != 0 || !res)
                    return make_void();
                fd = ::socket(res->ai_family, res->ai_socktype, res->ai_protocol);
                sa = res->ai_addr;
                salen = res->ai_addrlen;
            }
            if (fd < 0) {
                if (res)
                    ::freeaddrinfo(res);
                return make_void();
            }
            set_fd_nonblock(fd);
            int conn_ret = ::connect(fd, sa, salen);
            if (conn_ret < 0) {
                if (errno == EINPROGRESS) {
                    aura::perf_obs::FiberBlockScope io_block(aura::perf_obs::BlockCategory::Io,
                                                             "tcp-connect");
                    const auto wst = io_wait_fd(fd, kIoWriteMask, 8000);
                    if (wst != aura::serve::FdWaitStatus::Ready) {
                        aura::serve::scheduler_unwatch_fd(fd);
                        ::close(fd);
                        if (res)
                            ::freeaddrinfo(res);
                        if (wst == aura::serve::FdWaitStatus::Cancelled) {
                            (void)aura_fiber_cancel_take_current();
                            return make_io_cancel_cond();
                        }
                        return make_void();
                    }
                    int so_error = 0;
                    socklen_t len = sizeof(so_error);
                    if (::getsockopt(fd, SOL_SOCKET, SO_ERROR, &so_error, &len) < 0 ||
                        so_error != 0) {
                        ::close(fd);
                        if (res)
                            ::freeaddrinfo(res);
                        return make_void();
                    }
                } else {
                    ::close(fd);
                    if (res)
                        ::freeaddrinfo(res);
                    return make_void();
                }
            }
            if (res)
                ::freeaddrinfo(res);
            stamp_minted_fd_tenant(ev, fd);
            return types::make_int(static_cast<std::int64_t>(fd));
        });
    // (tcp-listen port) → listener-fd | ()
    // (tcp-listen port host) → listener-fd | ()
    ev.defer_std_host_prim(
        "tcp-listen", [&ev, set_fd_nonblock](std::span<const EvalValue> a) -> EvalValue {
            if (a.empty() || a.size() > 2 || !types::is_int(a[0]))
                return make_void();
            const auto port = types::as_int(a[0]);
            if (port < 0 || port > 65535)
                return make_void();
            in_addr_t bind_addr = htonl(INADDR_LOOPBACK);
            if (a.size() == 2) {
                if (!types::is_string(a[1]))
                    return make_void();
                const auto hidx = types::as_string_idx(a[1]);
                if (hidx >= ev.string_heap_.size())
                    return make_void();
                if (!ev.inrange_string_tenant_allows(hidx, aura::compiler::security::kEffectNetwork,
                                                     "tcp-listen"))
                    return make_void();
                in_addr parsed{};
                if (::inet_pton(AF_INET, ev.string_at(hidx).c_str(), &parsed) != 1)
                    return make_void();
                bind_addr = parsed.s_addr;
            }
            int fd = ::socket(AF_INET, SOCK_STREAM, 0);
            if (fd < 0)
                return make_void();
            int yes = 1;
            ::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));
            set_fd_nonblock(fd);
            sockaddr_in addr{};
            addr.sin_family = AF_INET;
            addr.sin_port = htons(static_cast<std::uint16_t>(port));
            addr.sin_addr.s_addr = bind_addr;
            if (::bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) < 0) {
                ::close(fd);
                return make_void();
            }
            if (::listen(fd, SOMAXCONN) < 0) {
                ::close(fd);
                return make_void();
            }
            ::aura::boot_timing::mark_first_listen();
            stamp_minted_fd_tenant(ev, fd);
            return types::make_int(static_cast<std::int64_t>(fd));
        });
    // (tcp-local-port sock) → port | ()  — getsockname for ephemeral listeners.
    ev.defer_std_host_prim("tcp-local-port", [&ev](std::span<const EvalValue> a) -> EvalValue {
        if (a.empty() || !types::is_int(a[0]))
            return make_void();
        auto fd = static_cast<int>(types::as_int(a[0]));
        if (!minted_fd_tenant_allows(ev, fd, "tcp-local-port"))
            return make_void();
        sockaddr_in addr{};
        socklen_t len = sizeof(addr);
        if (::getsockname(fd, reinterpret_cast<sockaddr*>(&addr), &len) < 0)
            return make_void();
        return types::make_int(static_cast<std::int64_t>(ntohs(addr.sin_port)));
    });
    // Shared non-blocking accept helper (timeout_ms < 0 = infinite).
    // Issue #5761: the script-mode wait slice between collection checks (the
    // CLI-fiber poll uses the same 20 ms for its cancel checks).
    static constexpr int kAcceptReclaimSliceMs = 20;
    auto accept_with_timeout_ms = [&ev, set_fd_nonblock, io_wait_fd, make_io_cancel_cond](
                                      int lfd, int timeout_ms, const char* op_name) -> EvalValue {
        set_fd_nonblock(lfd);
        const bool has_deadline = timeout_ms >= 0;
        const auto deadline =
            has_deadline
                ? (std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms))
                : std::chrono::steady_clock::time_point{};
        for (;;) {
            if (timeout_ms != 0 && aura_fiber_cancel_peek_current() != 0) {
                (void)aura_fiber_cancel_take_current();
                return make_io_cancel_cond();
            }
            sockaddr_in peer{};
            socklen_t plen = sizeof(peer);
            const int cfd = ::accept(lfd, reinterpret_cast<sockaddr*>(&peer), &plen);
            if (cfd >= 0) {
                set_fd_nonblock(cfd);
                // Issue #5915: the accepted socket must not wait for a delayed
                // ACK to flush a second small write. Headers and body are sent
                // back-to-back, and Nagle held the body for the peer's ~40 ms
                // delayed ACK, making every keep-alive request ~8x slower than
                // the same request on a fresh connection.
                const int one = 1;
                (void)::setsockopt(cfd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
                stamp_minted_fd_tenant(ev, cfd);
                return types::make_int(static_cast<std::int64_t>(cfd));
            }
            if (errno == EINTR)
                continue;
            if (errno != EAGAIN && errno != EWOULDBLOCK)
                return make_void();
            int left_ms = -1;
            if (has_deadline) {
                if (timeout_ms == 0)
                    return make_void();
                const auto now = std::chrono::steady_clock::now();
                if (now >= deadline)
                    return make_void();
                left_ms = static_cast<int>(
                    std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count());
                if (left_ms < 1)
                    left_ms = 1;
            }
            // Issue #5761: a script-mode server's main thread is the plain
            // parent its fiber bodies defer their sweeps to (#4758: a body
            // does not sweep while a plain thread is parked; the parent sweeps
            // once it unparks). Parked in accept it would never unpark while
            // the bodies serve, so nothing was reclaimed. Wait in slices and
            // take the collection here between them; maybe_reclaim is a no-op
            // under the allocation window.
            const bool serve_reclaim =
                aura::serve::g_current_fiber == nullptr && aura_fiber_body_active() == 0;
            const int wait_ms = serve_reclaim && (left_ms < 0 || left_ms > kAcceptReclaimSliceMs)
                                    ? kAcceptReclaimSliceMs
                                    : left_ms;
            aura::serve::FdWaitStatus wst{};
            {
                aura::perf_obs::FiberBlockScope io_block(aura::perf_obs::BlockCategory::Io,
                                                         op_name);
                wst = io_wait_fd(lfd, kIoReadMask, wait_ms);
            }
            if (wst == aura::serve::FdWaitStatus::Cancelled) {
                (void)aura_fiber_cancel_take_current();
                return make_io_cancel_cond();
            }
            if (wst == aura::serve::FdWaitStatus::Timeout && wait_ms != left_ms) {
                ev.reclaim_tw_at_blocked_wait();
                continue;
            }
            if (wst != aura::serve::FdWaitStatus::Ready)
                return make_void();
        }
    };
    // (tcp-accept listener) → client-fd | () | fiber-cancelled
    ev.defer_std_host_prim(
        "tcp-accept", [&ev, accept_with_timeout_ms](std::span<const EvalValue> a) -> EvalValue {
            if (a.empty() || !types::is_int(a[0]))
                return make_void();
            const auto lfd = static_cast<int>(types::as_int(a[0]));
            if (!minted_fd_tenant_allows(ev, lfd, "tcp-accept"))
                return make_void();
            return accept_with_timeout_ms(lfd, -1, "tcp-accept");
        });
    // (tcp-accept-timeout listener sec) → client-fd | () | fiber-cancelled
    ev.defer_std_host_prim(
        "tcp-accept-timeout",
        [&ev, accept_with_timeout_ms](std::span<const EvalValue> a) -> EvalValue {
            if (a.size() < 2 || !types::is_int(a[0]) || !types::is_int(a[1]))
                return make_void();
            const auto lfd = static_cast<int>(types::as_int(a[0]));
            auto sec = types::as_int(a[1]);
            if (sec < 0)
                sec = 0;
            if (sec > 3600)
                sec = 3600;
            if (!minted_fd_tenant_allows(ev, lfd, "tcp-accept-timeout"))
                return make_void();
            return accept_with_timeout_ms(lfd, static_cast<int>(sec * ::aura::scale::kThousand),
                                          "tcp-accept-timeout");
        });
    // (tcp-accept-timeout-ms listener ms) → client-fd | () | fiber-cancelled (#5716)
    ev.defer_std_host_prim(
        "tcp-accept-timeout-ms",
        [&ev, accept_with_timeout_ms](std::span<const EvalValue> a) -> EvalValue {
            if (a.size() < 2 || !types::is_int(a[0]) || !types::is_int(a[1]))
                return make_void();
            const auto lfd = static_cast<int>(types::as_int(a[0]));
            auto ms = types::as_int(a[1]);
            if (ms < 0)
                ms = 0;
            if (ms > 3'600'000)
                ms = 3'600'000;
            if (!minted_fd_tenant_allows(ev, lfd, "tcp-accept-timeout-ms"))
                return make_void();
            return accept_with_timeout_ms(lfd, static_cast<int>(ms), "tcp-accept-timeout-ms");
        });
    // Shared non-blocking send helper.
    auto send_buf_nonblock = [set_fd_nonblock, io_wait_fd,
                              make_io_cancel_cond](int fd, const char* ptr, std::size_t len,
                                                   const char* op_name) -> EvalValue {
        if (len == 0)
            return types::make_int(0);
        set_fd_nonblock(fd);
        const auto deadline = std::chrono::steady_clock::now() +
                              std::chrono::milliseconds(::aura::scale::kTenThousand);
        for (;;) {
            if (aura_fiber_cancel_peek_current() != 0) {
                (void)aura_fiber_cancel_take_current();
                return make_io_cancel_cond();
            }
            const ssize_t sent = ::send(fd, ptr, len, MSG_NOSIGNAL | MSG_DONTWAIT);
            if (sent >= 0)
                return types::make_int(static_cast<std::int64_t>(sent));
            if (errno == EINTR)
                continue;
            if (errno != EAGAIN && errno != EWOULDBLOCK)
                return types::make_int(-1);
            const auto now = std::chrono::steady_clock::now();
            if (now >= deadline)
                return types::make_int(-1);
            const int left_ms = static_cast<int>(std::max<long long>(
                1, std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count()));
            aura::perf_obs::FiberBlockScope io_block(aura::perf_obs::BlockCategory::Io, op_name);
            const auto wst = io_wait_fd(fd, kIoWriteMask, left_ms);
            if (wst == aura::serve::FdWaitStatus::Cancelled) {
                (void)aura_fiber_cancel_take_current();
                return make_io_cancel_cond();
            }
            if (wst != aura::serve::FdWaitStatus::Ready)
                return types::make_int(-1);
        }
    };
    ev.defer_std_host_prim(
        "tcp-send", [&ev, send_buf_nonblock](std::span<const EvalValue> a) -> EvalValue {
            if (a.size() < 2 || !types::is_int(a[0]) || !types::is_string(a[1]))
                return make_int(-1);
            const auto fd = static_cast<int>(types::as_int(a[0]));
            const auto sidx = types::as_string_idx(a[1]);
            if (sidx >= ev.string_heap_.size())
                return types::make_int(0);
            if (!ev.inrange_string_tenant_allows(sidx, aura::compiler::security::kEffectNetwork,
                                                 "tcp-send"))
                return types::make_int(-1);
            if (!minted_fd_tenant_allows(ev, fd, "tcp-send"))
                return types::make_int(-1);
            std::string data = ev.string_at(sidx); // snapshot before potential fiber yield
            std::int64_t start = 0;
            if (a.size() >= 3 && types::is_int(a[2]))
                start = types::as_int(a[2]);
            if (start < 0)
                return types::make_int(-1);
            const auto begin = static_cast<std::size_t>(start);
            if (begin > data.size())
                return types::make_int(0);
            return send_buf_nonblock(fd, data.data() + begin, data.size() - begin, "tcp-send");
        });
    // (tcp-send-bytes sock bytes [offset]) → bytes-sent | -1 | fiber-cancelled (#5716)
    // Accepts a bytes value (#5711), a legacy tagged vector #(bytevector b0 ...)
    // or a byte string.
    ev.defer_std_host_prim(
        "tcp-send-bytes", [&ev, send_buf_nonblock](std::span<const EvalValue> a) -> EvalValue {
            if (a.size() < 2 || !types::is_int(a[0]))
                return make_int(-1);
            const auto fd = static_cast<int>(types::as_int(a[0]));
            if (!minted_fd_tenant_allows(ev, fd, "tcp-send-bytes"))
                return types::make_int(-1);
            std::int64_t start = 0;
            if (a.size() >= 3 && types::is_int(a[2]))
                start = types::as_int(a[2]);
            if (start < 0)
                return types::make_int(-1);
            std::string raw;
            if (types::is_string(a[1])) {
                const auto sidx = types::as_string_idx(a[1]);
                if (sidx >= ev.string_heap_.size())
                    return types::make_int(0);
                if (!ev.inrange_string_tenant_allows(sidx, aura::compiler::security::kEffectNetwork,
                                                     "tcp-send-bytes"))
                    return types::make_int(-1);
                raw = ev.string_at(sidx);
            } else if (types::is_opaque(a[1])) {
                // Issue #5711: a bytes value (std/bytes, R7RS bytevector).
                if (!RegSplitParts::bytes_copy_out(ev, a[1], raw))
                    return types::make_int(-1);
            } else if (types::is_vector(a[1])) {
                const auto vidx = static_cast<std::size_t>(types::as_vector_idx(a[1]));
                std::vector<EvalValue> elems;
                {
                    std::scoped_lock lk(ev.alloc_storage_lock_);
                    if (vidx >= ev.vector_heap_.size())
                        return types::make_int(-1);
                    elems.assign(ev.vector_slot(VectorSlotId::from_size(vidx)).begin(),
                                 ev.vector_slot(VectorSlotId::from_size(vidx)).end());
                }
                const auto bv_sym = ev.intern_symbol("bytevector");
                const std::size_t offset0 = (!elems.empty() && elems[0] == bv_sym) ? 1 : 0;
                raw.reserve(elems.size() - offset0);
                for (std::size_t i = offset0; i < elems.size(); ++i) {
                    if (!types::is_int(elems[i]))
                        return types::make_int(-1);
                    raw.push_back(
                        static_cast<char>(types::as_int(elems[i]) & ::aura::scale::kMaskFF));
                }
            } else {
                return types::make_int(-1);
            }
            const auto begin = static_cast<std::size_t>(start);
            if (begin > raw.size())
                return types::make_int(0);
            return send_buf_nonblock(fd, raw.data() + begin, raw.size() - begin, "tcp-send-bytes");
        });
    // Shared non-blocking recv helper:
    //   return_timeout_sym: true -> returns 'timeout on timeout; false -> returns () on timeout.
    //   as_bytes: true -> returns a bytes value (#5711); false -> returns string.
    auto recv_with_timeout_ms = [&ev, set_fd_nonblock, io_wait_fd,
                                 make_io_cancel_cond](int fd, std::size_t maxlen, int timeout_ms,
                                                      bool return_timeout_sym, bool as_bytes,
                                                      const char* op_name) -> EvalValue {
        set_fd_nonblock(fd);
        const bool has_deadline = timeout_ms >= 0;
        const auto deadline =
            has_deadline
                ? (std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms))
                : std::chrono::steady_clock::time_point{};
        std::string buf(maxlen, '\0');
        for (;;) {
            if (timeout_ms != 0 && aura_fiber_cancel_peek_current() != 0) {
                (void)aura_fiber_cancel_take_current();
                return make_io_cancel_cond();
            }
            const ssize_t n = ::recv(fd, buf.data(), maxlen, MSG_DONTWAIT);
            if (n > 0) {
                const auto got = static_cast<std::size_t>(n);
                if (as_bytes) {
                    // Issue #5711: a bytes value (one native block, no
                    // per-byte vector cells).
                    aura::perf_obs::record_alloc(aura::perf_obs::AllocType::Bytes, got);
                    return RegSplitParts::bytes_mint_copy(
                        ev, reinterpret_cast<const unsigned char*>(buf.data()), got);
                }
                buf.resize(got);
                const auto sidx = ev.string_heap_.mint(std::move(buf));
                return types::make_string(sidx);
            }
            if (n == 0)
                return make_void(); // EOF
            if (errno == EINTR)
                continue;
            if (errno != EAGAIN && errno != EWOULDBLOCK)
                return make_void();
            int left_ms = -1;
            if (has_deadline) {
                if (timeout_ms == 0)
                    return return_timeout_sym ? ev.intern_symbol("timeout") : make_void();
                const auto now = std::chrono::steady_clock::now();
                if (now >= deadline)
                    return return_timeout_sym ? ev.intern_symbol("timeout") : make_void();
                left_ms = static_cast<int>(
                    std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count());
                if (left_ms < 1)
                    left_ms = 1;
            }
            aura::perf_obs::FiberBlockScope io_block(aura::perf_obs::BlockCategory::Io, op_name);
            const auto wst = io_wait_fd(fd, kIoReadMask, left_ms);
            if (wst == aura::serve::FdWaitStatus::Cancelled) {
                (void)aura_fiber_cancel_take_current();
                return make_io_cancel_cond();
            }
            if (wst == aura::serve::FdWaitStatus::Timeout)
                return return_timeout_sym ? ev.intern_symbol("timeout") : make_void();
            if (wst != aura::serve::FdWaitStatus::Ready)
                return make_void();
        }
    };
    ev.defer_std_host_prim(
        "tcp-recv", [&ev, recv_with_timeout_ms](std::span<const EvalValue> a) -> EvalValue {
            if (a.empty() || !types::is_int(a[0]))
                return make_void();
            const auto fd = static_cast<int>(types::as_int(a[0]));
            if (!minted_fd_tenant_allows(ev, fd, "tcp-recv"))
                return make_void();
            auto maxlen = static_cast<std::size_t>(
                a.size() >= 2 && types::is_int(a[1]) ? types::as_int(a[1]) : ::aura::scale::kFourK);
            if (maxlen == 0)
                maxlen = 1;
            if (maxlen > ::aura::scale::kSixtyFourK)
                maxlen = ::aura::scale::kSixtyFourK;
            return recv_with_timeout_ms(fd, maxlen, ::aura::scale::kTenThousand,
                                        /*return_timeout_sym=*/true,
                                        /*as_bytes=*/false, "tcp-recv");
        });
    // (tcp-recv-timeout socket maxlen ms) → string | 'timeout | () | fiber-cancelled
    ev.defer_std_host_prim(
        "tcp-recv-timeout", [&ev, recv_with_timeout_ms](std::span<const EvalValue> a) -> EvalValue {
            if (a.size() < 3 || !types::is_int(a[0]) || !types::is_int(a[2]))
                return make_void();
            const auto fd = static_cast<int>(types::as_int(a[0]));
            if (!minted_fd_tenant_allows(ev, fd, "tcp-recv-timeout"))
                return make_void();
            auto maxlen = static_cast<std::size_t>(types::is_int(a[1]) ? types::as_int(a[1])
                                                                       : ::aura::scale::kFourK);
            if (maxlen == 0)
                maxlen = 1;
            if (maxlen > ::aura::scale::kSixtyFourK)
                maxlen = ::aura::scale::kSixtyFourK;
            auto ms = types::as_int(a[2]);
            if (ms < 0)
                ms = 0;
            if (ms > 3'600'000)
                ms = 3'600'000;
            return recv_with_timeout_ms(fd, maxlen, static_cast<int>(ms),
                                        /*return_timeout_sym=*/true,
                                        /*as_bytes=*/false, "tcp-recv-timeout");
        });
    // (tcp-recv-bytes socket maxlen) → bytes | () | fiber-cancelled (#5716)
    ev.defer_std_host_prim(
        "tcp-recv-bytes", [&ev, recv_with_timeout_ms](std::span<const EvalValue> a) -> EvalValue {
            if (a.empty() || !types::is_int(a[0]))
                return make_void();
            const auto fd = static_cast<int>(types::as_int(a[0]));
            if (!minted_fd_tenant_allows(ev, fd, "tcp-recv-bytes"))
                return make_void();
            auto maxlen = static_cast<std::size_t>(
                a.size() >= 2 && types::is_int(a[1]) ? types::as_int(a[1]) : ::aura::scale::kFourK);
            if (maxlen == 0)
                maxlen = 1;
            if (maxlen > ::aura::scale::kSixtyFourK)
                maxlen = ::aura::scale::kSixtyFourK;
            return recv_with_timeout_ms(fd, maxlen, ::aura::scale::kTenThousand,
                                        /*return_timeout_sym=*/true,
                                        /*as_bytes=*/true, "tcp-recv-bytes");
        });
    // (tcp-recv-bytes-timeout socket maxlen ms) → bytes | 'timeout | () | fiber-cancelled
    // (#5716)
    ev.defer_std_host_prim(
        "tcp-recv-bytes-timeout",
        [&ev, recv_with_timeout_ms](std::span<const EvalValue> a) -> EvalValue {
            if (a.size() < 3 || !types::is_int(a[0]) || !types::is_int(a[2]))
                return make_void();
            const auto fd = static_cast<int>(types::as_int(a[0]));
            if (!minted_fd_tenant_allows(ev, fd, "tcp-recv-bytes-timeout"))
                return make_void();
            auto maxlen = static_cast<std::size_t>(types::is_int(a[1]) ? types::as_int(a[1])
                                                                       : ::aura::scale::kFourK);
            if (maxlen == 0)
                maxlen = 1;
            if (maxlen > ::aura::scale::kSixtyFourK)
                maxlen = ::aura::scale::kSixtyFourK;
            auto ms = types::as_int(a[2]);
            if (ms < 0)
                ms = 0;
            if (ms > 3'600'000)
                ms = 3'600'000;
            return recv_with_timeout_ms(fd, maxlen, static_cast<int>(ms),
                                        /*return_timeout_sym=*/true,
                                        /*as_bytes=*/true, "tcp-recv-bytes-timeout");
        });
    // (tcp-close-graceful socket grace-ms) → void
    ev.defer_std_host_prim(
        "tcp-close-graceful", [&ev, io_wait_fd](std::span<const EvalValue> a) -> EvalValue {
            if (a.empty() || !types::is_int(a[0]))
                return make_void();
            const auto fd = static_cast<int>(types::as_int(a[0]));
            if (!minted_fd_tenant_allows(ev, fd, "tcp-close-graceful"))
                return make_void();
            (void)::shutdown(fd, SHUT_WR);
            auto grace_ms = (a.size() >= 2 && types::is_int(a[1])) ? types::as_int(a[1]) : 250;
            if (grace_ms < 0)
                grace_ms = 0;
            if (grace_ms > 10'000)
                grace_ms = 10'000;
            const auto deadline =
                std::chrono::steady_clock::now() + std::chrono::milliseconds(grace_ms);
            char buf[65536];
            for (;;) {
                const auto now = std::chrono::steady_clock::now();
                if (now >= deadline)
                    break;
                auto left =
                    std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count();
                if (left < 0)
                    left = 0;
                const auto wst = io_wait_fd(fd, kIoReadMask, static_cast<int>(left));
                if (wst != aura::serve::FdWaitStatus::Ready)
                    break;
                const ssize_t n = ::recv(fd, buf, sizeof(buf), MSG_DONTWAIT);
                if (n <= 0)
                    break;
            }
            aura::serve::scheduler_unwatch_fd(fd);
            ::close(fd);
            erase_minted_fd_tenant(ev, fd);
            return make_void();
        });
    ev.defer_std_host_prim("tcp-close", [&ev](std::span<const EvalValue> a) -> EvalValue {
        if (a.empty() || !types::is_int(a[0]))
            return make_void();
        const auto fd = static_cast<int>(types::as_int(a[0]));
        if (!minted_fd_tenant_allows(ev, fd, "tcp-close"))
            return make_void();
        aura::serve::scheduler_unwatch_fd(fd);
        ::close(fd);
        erase_minted_fd_tenant(ev, fd);
        return make_void();
    });
#endif // AURA_ENABLE_TCP
    // Issue #5884: (http-request method url body headers [timeout-sec] ['response])
    // → response body string, unless the symbol 'response is one of the
    // trailing arguments (#5895). Then the result is
    // (hash "status" N "headers" H "body" S). Header names in H are
    // lowercase. http-get and http-post stay body-only. A transport or
    // argument failure is an error ("http-request: …"), never an empty
    // string and never that hash. An empty body on a completed transfer
    // stays "". HTTP status is not a transport failure: a 404 body is
    // returned, the same way http-get returns it. Content-Length is the
    // body's UTF-8 byte size. Placed after "tcp-connect" so the
    // #4382/#5214 http-post source slice (which ends at that string) stays
    // one protocol restriction, not two.
    ev.defer_std_host_prim("http-request", [&ev](std::span<const EvalValue> a) -> EvalValue {
        auto fail = [&ev](const std::string& msg) {
            return make_primitive_error(ev.string_heap_, ev.error_values_, msg,
                                        ev.primitive_error_counter_ptr());
        };
        constexpr const char* kUsage =
            "http-request: usage: (http-request method url body headers [timeout] ['response])";
        if (a.size() < 4 || a.size() > 6 || !types::is_string(a[0]) || !types::is_string(a[1]))
            return fail(kUsage);
        const bool body_is_string = types::is_string(a[2]);
        const bool body_absent =
            types::is_void(a[2]) || (types::is_bool(a[2]) && !types::as_bool(a[2]));
        if (!body_is_string && !body_absent)
            return fail("http-request: body must be a string");
        const auto midx = types::as_string_idx(a[0]);
        const auto uidx = types::as_string_idx(a[1]);
        const auto bidx = body_is_string ? types::as_string_idx(a[2]) : 0;
        if (midx >= ev.string_heap_.size() || uidx >= ev.string_heap_.size() ||
            (body_is_string && bidx >= ev.string_heap_.size()))
            return fail(kUsage);
        using aura::compiler::security::kEffectNetwork;
        if (!ev.inrange_string_tenant_allows(midx, kEffectNetwork, "http-request") ||
            !ev.inrange_string_tenant_allows(uidx, kEffectNetwork, "http-request") ||
            (body_is_string &&
             !ev.inrange_string_tenant_allows(bidx, kEffectNetwork, "http-request")))
            return make_void();
        std::string method = ev.string_at(midx);
        const std::string url(ev.string_at(uidx));
        const std::string body = body_is_string ? std::string(ev.string_at(bidx)) : std::string();
        if (!ev.check_tenant_http_scheme(url, "http-request"))
            return make_void();
        {
            std::string_view rest(url);
            if (const auto scheme = rest.find("://"); scheme != std::string_view::npos)
                rest.remove_prefix(scheme + 3);
            else if (rest.starts_with("//"))
                rest.remove_prefix(2);
            const auto authority = rest.substr(0, rest.find_first_of("/?#"));
            std::string target_host(authority);
            if (const auto at = target_host.find('@'); at != std::string::npos)
                target_host.erase(0, at + 1);
            if (!target_host.empty() && target_host.front() == '[') {
                const auto close = target_host.find(']');
                if (close != std::string::npos)
                    target_host = target_host.substr(1, close - 1);
            } else if (const auto colon = target_host.find(':'); colon != std::string::npos) {
                target_host.erase(colon);
            }
            if (!target_host.empty() && !aura::compiler::security::host_in_net_scope(target_host)) {
                ev.bump_capability_denial();
                return ev.make_refusal_error(
                    std::string("effect-denied: network target not granted: ") + target_host +
                    " op=http-request");
            }
        }
        if (!url.empty() && url.front() == '-')
            return fail("http-request: url rejected");
        for (char& ch : method) {
            if (ch >= 'a' && ch <= 'z')
                ch = static_cast<char>(ch - 'a' + 'A');
        }
        const bool known = method == "GET" || method == "POST" || method == "PUT" ||
                           method == "PATCH" || method == "DELETE" || method == "HEAD" ||
                           method == "OPTIONS";
        if (!known)
            return fail("http-request: unsupported method");
        const HttpHeaderTable headers = read_http_header_table(ev, a[3], "http-request");
        if (headers.denied)
            return make_void();
        if (!headers.error.empty())
            return fail(headers.error);
        bool want_response = false;
        bool saw_timeout = false;
        long timeout_sec = http_default_timeout_sec();
        for (std::size_t i = 4; i < a.size(); ++i) {
            if (http_arg_is_response(ev, a[i])) {
                if (want_response)
                    return fail("http-request: duplicate response");
                want_response = true;
                continue;
            }
            const TimeoutArg parsed = timeout_from_value(a[i]);
            if (parsed.kind != TimeoutArgKind::Ok)
                return fail("http-request: bad timeout");
            if (saw_timeout)
                return fail("http-request: duplicate timeout");
            saw_timeout = true;
            timeout_sec = parsed.seconds;
        }
        if (!get_curl().load())
            return fail("http-request: libcurl unavailable");
        const long connect_sec = http_connect_timeout_sec(timeout_sec);
        // Issue #5274: copies are off the heap before libcurl blocks.
        (void)aura_mutation_hold_release_before_block();
        CURL* curl = get_curl().easy_init();
        if (curl == nullptr)
            return fail("http-request: curl init failed");
        struct curl_slist* req_headers = http_slist_append_fields(nullptr, headers.fields);
        HttpCaptured captured;
        get_curl().easy_setopt(curl, CURLOPT_URL, url.c_str());
        const bool send_body = method != "GET" && method != "HEAD" && method != "OPTIONS";
        if (send_body) {
            get_curl().easy_setopt(curl, CURLOPT_POSTFIELDS, body.c_str());
            get_curl().easy_setopt(curl, CURLOPT_POSTFIELDSIZE, static_cast<long>(body.size()));
        }
        if (method == "GET")
            get_curl().easy_setopt(curl, CURLOPT_HTTPGET, 1L);
        else if (method == "HEAD")
            get_curl().easy_setopt(curl, CURLOPT_NOBODY, 1L);
        else if (method == "POST")
            get_curl().easy_setopt(curl, CURLOPT_POST, 1L);
        else
            get_curl().easy_setopt(curl, CURLOPT_CUSTOMREQUEST, method.c_str());
        get_curl().easy_setopt(curl, CURLOPT_WRITEFUNCTION, curl_write_callback());
        get_curl().easy_setopt(curl, CURLOPT_WRITEDATA, &captured.body);
        get_curl().easy_setopt(curl, CURLOPT_HEADERFUNCTION, http_header_callback);
        get_curl().easy_setopt(curl, CURLOPT_HEADERDATA, &captured);
        get_curl().easy_setopt(curl, CURLOPT_TIMEOUT, timeout_sec);
        get_curl().easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, connect_sec);
        get_curl().easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
        get_curl().easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 1L);
        get_curl().easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, 2L);
        get_curl().easy_setopt(curl, CURLOPT_USERAGENT, "aura/1.0");
        if (method == "GET" || method == "HEAD")
            get_curl().easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
        if (req_headers != nullptr)
            get_curl().easy_setopt(curl, CURLOPT_HTTPHEADER, req_headers);
        // Issue #4382: same http(s) jail as http-get / http-post.
        get_curl().easy_setopt(curl, CURLOPT_PROTOCOLS,
                               static_cast<long>(CURLPROTO_HTTP | CURLPROTO_HTTPS));
        get_curl().easy_setopt(curl, CURLOPT_REDIR_PROTOCOLS,
                               static_cast<long>(CURLPROTO_HTTP | CURLPROTO_HTTPS));
        CURLcode res = CURLE_OK;
        {
            aura::perf_obs::FiberBlockScope io_block(aura::perf_obs::BlockCategory::Io,
                                                     "http-request");
            TwPlainPark park_a;
            res = get_curl().easy_perform(curl);
        }
        if (req_headers != nullptr)
            get_curl().slist_free_all(req_headers);
        get_curl().easy_cleanup(curl);
        if (res != CURLE_OK)
            return fail(http_transport_error("http-request", res));
        if (!want_response) {
            auto sidx = ev.string_heap_.mint(std::move(captured.body));
            return types::make_string(sidx);
        }
        const EvalValue full = http_response_value(ev, captured);
        if (is_void(full))
            return fail("http-request: out of memory");
        return full;
    });
    // Issue #6052: std/webhook HTTP head parsing, response header validation
    // and response-head serialization. The Aura implementations remain as a
    // fallback; these run the same rules over bytes without per-char calls.
    auto wh_ascii_lower = [](char c) {
        return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c;
    };
    auto wh_trim = [](std::string_view s) {
        std::size_t lo = 0;
        std::size_t hi = s.size();
        while (lo < hi && static_cast<unsigned char>(s[lo]) <= ::aura::scale::kBits32)
            ++lo;
        while (hi > lo && static_cast<unsigned char>(s[hi - 1]) <= ::aura::scale::kBits32)
            --hi;
        return std::string(s.substr(lo, hi - lo));
    };
    auto wh_token_char = [](unsigned char c) {
        return (c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
               (c == ::aura::scale::kThirtyThree || c == 35 || c == ::aura::scale::kThirtySix ||
                c == 37 || c == 38 || c == 39 || c == 42 || c == 43 || c == 45 || c == 46 ||
                c == 94 || c == 95 || c == 96 || c == 124 || c == 126);
    };
    auto wh_header_name_ok = [wh_token_char](std::string_view name) {
        if (name.empty())
            return false;
        for (const unsigned char c : name)
            if (!wh_token_char(c))
                return false;
        return true;
    };
    auto wh_header_value_ok = [](std::string_view value) {
        for (const unsigned char c : value) {
            if (c == 9)
                continue;
            if (c < ::aura::scale::kBits32 || c == ::aura::scale::kOneTwentySeven)
                return false;
        }
        return true;
    };
    auto wh_value_text = [&ev](const EvalValue& v, std::string& out) -> bool {
        if (types::is_string(v)) {
            const auto idx = types::as_string_idx(v);
            if (idx >= ev.string_heap_.size())
                return false;
            out.assign(ev.string_at(static_cast<std::size_t>(idx)));
            return true;
        }
        if (types::is_int(v)) {
            out = std::to_string(types::as_int(v));
            return true;
        }
        if (types::is_float(v)) {
            out = std::format("{}", types::as_float(v));
            return true;
        }
        if (types::is_bool(v)) {
            out = types::as_bool(v) ? "#t" : "#f";
            return true;
        }
        out = "()";
        return true;
    };
    ev.defer_std_host_prim(
        "webhook:parse-head",
        [&ev, wh_trim, wh_ascii_lower](std::span<const EvalValue> a) -> EvalValue {
            if (a.empty() || !types::is_string(a[0]))
                return make_bool(false);
            const auto sidx = types::as_string_idx(a[0]);
            if (sidx >= ev.string_heap_.size())
                return make_bool(false);
            const std::string head(ev.string_at(static_cast<std::size_t>(sidx)));
            const std::size_t n = head.size();
            const auto line_end0 = head.find("\r\n");
            const std::size_t line_end = line_end0 == std::string::npos ? n : line_end0;
            const std::size_t body_start = line_end0 == std::string::npos ? n : line_end0 + 2;
            const std::string_view line(head.data(), line_end);
            const auto sp1 = line.find(' ');
            if (sp1 == std::string_view::npos || sp1 == 0 || sp1 + 1 >= line_end)
                return make_bool(false);
            const auto sp2_rel = line.find(' ', sp1 + 1);
            if (sp2_rel == std::string_view::npos || sp2_rel <= sp1 + 1 || sp2_rel + 1 >= line_end)
                return make_bool(false);
            const std::string method(line.substr(0, sp1));
            const std::string target(line.substr(sp1 + 1, sp2_rel - sp1 - 1));
            const std::string version(line.substr(sp2_rel + 1));
            if (!version.starts_with("HTTP/") || version.find(' ') != std::string::npos)
                return make_bool(false);
            const auto qpos = target.find('?');
            const std::string path = qpos == std::string::npos ? target : target.substr(0, qpos);
            const std::string query =
                qpos == std::string::npos ? std::string() : target.substr(qpos + 1);
            std::vector<std::pair<std::string, std::string>> headers;
            std::size_t pos = body_start;
            while (pos < n) {
                const auto next = head.find("\r\n", pos);
                const std::size_t end = next == std::string::npos ? n : next;
                const std::string_view hdr(head.data() + pos, end - pos);
                const auto colon = hdr.find(':');
                if (colon != std::string_view::npos && colon > 0) {
                    std::string raw_name(hdr.substr(0, colon));
                    if ((static_cast<unsigned char>(raw_name.front()) <= ::aura::scale::kBits32) ||
                        (static_cast<unsigned char>(raw_name.back()) <= ::aura::scale::kBits32))
                        raw_name = wh_trim(raw_name);
                    for (char& c : raw_name)
                        c = wh_ascii_lower(c);
                    const std::string value = wh_trim(hdr.substr(colon + 1));
                    bool appended = false;
                    for (auto& kv : headers) {
                        if (kv.first == raw_name) {
                            kv.second.append(", ").append(value);
                            appended = true;
                            break;
                        }
                    }
                    if (!appended)
                        headers.emplace_back(std::move(raw_name), value);
                }
                if (next == std::string::npos)
                    break;
                pos = next + 2;
            }
            auto intern = [&ev](std::string s) {
                return make_string(static_cast<std::uint64_t>(ev.push_string_heap(std::move(s))));
            };
            std::vector<std::pair<std::string, EvalValue>> hfields;
            hfields.reserve(headers.size());
            for (auto& [k, v] : headers)
                hfields.emplace_back(k, intern(v));
            const EvalValue hheaders = http_kv_hash(ev, hfields);
            if (is_void(hheaders))
                return make_bool(false);
            const std::vector<std::pair<std::string, EvalValue>> no_fields;
            const EvalValue hparams = http_kv_hash(ev, no_fields);
            if (is_void(hparams))
                return make_bool(false);
            const std::pair<std::string, EvalValue> top[] = {
                {"method", intern(method)},   {"path", intern(path)},
                {"query", intern(query)},     {"headers", hheaders},
                {"body", intern("")},         {"content-length", make_int(0)},
                {"version", intern(version)}, {"params", hparams},
                {"rest", intern("")},
            };
            return http_kv_hash(ev, top);
        });
    ev.defer_std_host_prim(
        "webhook:headers-ok?",
        [&ev, wh_header_name_ok, wh_header_value_ok,
         wh_value_text](std::span<const EvalValue> a) -> EvalValue {
            if (a.empty() || !types::is_hash(a[0]))
                return make_bool(false);
            std::vector<std::pair<std::uint64_t, EvalValue>> raw;
            {
                std::scoped_lock lock(ev.hash_tables_mutex(), ev.alloc_storage_lock_);
                const auto hidx = types::as_hash_idx(a[0]);
                if (hidx >= g_hash_tables.size() || g_hash_tables[hidx] == nullptr)
                    return make_bool(false);
                const auto* ht = g_hash_tables[hidx];
                const auto* meta = ht->metadata();
                const auto* keys = ht->keys();
                const auto* vals = ht->values();
                for (std::uint64_t i = 0; i < ht->capacity; ++i) {
                    if (!::aura::compiler::hash::hash_slot_is_live(meta[i]))
                        continue;
                    const EvalValue key{keys[i]};
                    if (!types::is_string(key))
                        return make_bool(false);
                    raw.emplace_back(types::as_string_idx(key), EvalValue{vals[i]});
                }
            }
            for (const auto& [kidx, val] : raw) {
                if (kidx >= ev.string_heap_.size())
                    return make_bool(false);
                const std::string name(ev.string_at(static_cast<std::size_t>(kidx)));
                std::string value;
                if (!wh_value_text(val, value))
                    return make_bool(false);
                if (!wh_header_name_ok(name) || !wh_header_value_ok(value))
                    return make_bool(false);
            }
            return make_bool(true);
        });
    ev.defer_std_host_prim(
        "webhook:bearer-matches?", [&ev](std::span<const EvalValue> a) -> EvalValue {
            if (a.size() < 2 || !types::is_string(a[0]) || !types::is_string(a[1]))
                return make_bool(false);
            const auto hidx = types::as_string_idx(a[0]);
            const auto eidx = types::as_string_idx(a[1]);
            if (hidx >= ev.string_heap_.size() || eidx >= ev.string_heap_.size())
                return make_bool(false);
            const std::string_view header = ev.string_at(static_cast<std::size_t>(hidx));
            const std::string_view expected = ev.string_at(static_cast<std::size_t>(eidx));
            if (!header.starts_with("Bearer "))
                return make_bool(false);
            const auto token = header.substr(7);
            const bool same_len = token.size() == expected.size();
            const auto n = same_len ? token.size() : std::size_t{0};
            unsigned char diff = same_len ? 0 : 1;
            for (std::size_t i = 0; i < n; ++i)
                diff |= static_cast<unsigned char>(token[i] ^ expected[i]);
            return make_bool(diff == 0 && same_len);
        });
    ev.defer_std_host_prim(
        "webhook:response-head",
        [&ev, wh_value_text, wh_header_name_ok,
         wh_header_value_ok](std::span<const EvalValue> a) -> EvalValue {
            if (a.size() < 6 || !types::is_int(a[0]) || !types::is_int(a[4]) ||
                !types::is_string(a[5]))
                return make_bool(false);
            const auto status = types::as_int(a[0]);
            const auto body_bytes = types::as_int(a[4]);
            const bool persist = types::is_bool(a[2]) && types::as_bool(a[2]);
            const bool chunked = types::is_bool(a[3]) && types::as_bool(a[3]);
            const auto reason_idx = types::as_string_idx(a[5]);
            if (reason_idx >= ev.string_heap_.size())
                return make_bool(false);
            std::vector<std::pair<std::string, EvalValue>> fields;
            if (types::is_hash(a[1])) {
                std::vector<std::pair<std::uint64_t, EvalValue>> raw;
                {
                    std::scoped_lock lock(ev.hash_tables_mutex(), ev.alloc_storage_lock_);
                    const auto hidx = types::as_hash_idx(a[1]);
                    if (hidx >= g_hash_tables.size() || g_hash_tables[hidx] == nullptr)
                        return make_bool(false);
                    const auto* ht = g_hash_tables[hidx];
                    const auto* meta = ht->metadata();
                    const auto* keys = ht->keys();
                    const auto* vals = ht->values();
                    for (std::uint64_t i = 0; i < ht->capacity; ++i) {
                        if (!::aura::compiler::hash::hash_slot_is_live(meta[i]))
                            continue;
                        const EvalValue key{keys[i]};
                        if (!types::is_string(key))
                            return make_bool(false);
                        raw.emplace_back(types::as_string_idx(key), EvalValue{vals[i]});
                    }
                }
                for (const auto& [kidx, val] : raw) {
                    if (kidx >= ev.string_heap_.size())
                        return make_bool(false);
                    fields.emplace_back(std::string(ev.string_at(static_cast<std::size_t>(kidx))),
                                        val);
                }
            } else if (!types::is_void(a[1]) && !(types::is_bool(a[1]) && !types::as_bool(a[1]))) {
                return make_bool(false);
            }
            bool has_type = false;
            std::string extra;
            for (const auto& [name, value] : fields) {
                std::string text;
                if (!wh_value_text(value, text))
                    return make_bool(false);
                if (!wh_header_name_ok(name) || !wh_header_value_ok(text))
                    return make_bool(false);
                std::string lower;
                lower.reserve(name.size());
                for (char c : name) {
                    if (c >= 'A' && c <= 'Z')
                        c = static_cast<char>(c - 'A' + 'a');
                    lower.push_back(c);
                }
                if (lower == "content-type")
                    has_type = true;
                if (lower == "content-length" || lower == "transfer-encoding" ||
                    lower == "connection")
                    continue;
                extra.append(name).append(": ").append(text).append("\r\n");
            }
            std::string out = "HTTP/1.1 " + std::to_string(status) + " " +
                              std::string(ev.string_at(static_cast<std::size_t>(reason_idx))) +
                              "\r\n";
            if (!has_type)
                out.append("Content-Type: text/plain; charset=utf-8\r\n");
            if (chunked)
                out.append("Transfer-Encoding: chunked\r\n");
            else
                out.append("Content-Length: ").append(std::to_string(body_bytes)).append("\r\n");
            out.append(persist ? "Connection: keep-alive\r\n" : "Connection: close\r\n");
            out.append(extra).append("\r\n");
            auto sidx = ev.string_heap_.mint(std::move(out));
            return make_string(sidx);
        });
    // Issue #6066: Native HTTP/1.1 keep-alive connection loop and single-syscall
    // response writer for std/webhook.
    auto wh_reason_sv = [](std::int64_t status) noexcept -> std::string_view {
        switch (status) {
            case ::aura::scale::kHundred:
                return "Continue";
            case ::aura::scale::kTwoHundred:
                return "OK";
            case 201:
                return "Created";
            case 202:
                return "Accepted";
            case 204:
                return "No Content";
            case 400:
                return "Bad Request";
            case 401:
                return "Unauthorized";
            case 403:
                return "Forbidden";
            case 404:
                return "Not Found";
            case 405:
                return "Method Not Allowed";
            case 408:
                return "Request Timeout";
            case 413:
                return "Payload Too Large";
            case 431:
                return "Request Header Fields Too Large";
            case ::aura::scale::kFiveHundred:
                return "Internal Server Error";
            case 501:
                return "Not Implemented";
            case 503:
                return "Service Unavailable";
            default:
                return "Response";
        }
    };
    auto wh_header_has_token = [wh_trim, wh_ascii_lower](std::string_view val,
                                                         std::string_view tok) -> bool {
        if (val.empty())
            return false;
        std::size_t pos = 0;
        while (pos <= val.size()) {
            const auto comma = val.find(',', pos);
            const std::size_t end = comma == std::string_view::npos ? val.size() : comma;
            const std::string part = wh_trim(val.substr(pos, end - pos));
            if (part.size() == tok.size()) {
                bool eq = true;
                for (std::size_t i = 0; i < tok.size(); ++i) {
                    if (wh_ascii_lower(part[i]) != tok[i]) {
                        eq = false;
                        break;
                    }
                }
                if (eq)
                    return true;
            }
            if (comma == std::string_view::npos)
                break;
            pos = comma + 1;
        }
        return false;
    };
    auto wh_decimal_len = [](std::string_view s, std::int64_t& out) noexcept -> bool {
        if (s.empty())
            return false;
        std::int64_t v = 0;
        for (char c : s) {
            if (c < '0' || c > '9')
                return false;
            if (v > (std::numeric_limits<std::int64_t>::max() - 9) / 10)
                return false;
            v = v * 10 + (c - '0');
        }
        out = v;
        return true;
    };
    auto wh_split_utf8_at = [](std::string_view s, std::size_t max_bytes) noexcept -> std::size_t {
        if (max_bytes >= s.size())
            return s.size();
        std::size_t cut = max_bytes;
        while (cut > 0 && (static_cast<unsigned char>(s[cut]) & 0xC0U) == 0x80U)
            --cut;
        return cut;
    };
    auto wh_hash_lookup = [&ev](EvalValue hval, std::string_view key, EvalValue& out) -> bool {
        if (!types::is_hash(hval))
            return false;
        const auto hidx = types::as_hash_idx(hval);
        std::scoped_lock shard_lock(aura_hash_shard_mutex(hidx));
        const auto* ht = g_hash_tables.load(hidx);
        if (ht == nullptr)
            return false;
        const auto* meta = ht->metadata();
        const auto* keys = ht->keys();
        const auto* vals = ht->values();
        for (std::uint64_t i = 0; i < ht->capacity; ++i) {
            if (!::aura::compiler::hash::hash_slot_is_live(meta[i]))
                continue;
            const EvalValue kv{keys[i]};
            if (!types::is_string(kv))
                continue;
            const auto kidx = types::as_string_idx(kv);
            if (kidx < ev.string_heap_.size() &&
                ev.string_at(static_cast<std::size_t>(kidx)) == key) {
                out = EvalValue{vals[i]};
                return true;
            }
        }
        return false;
    };
    auto wh_send_all_raw = [set_fd_nonblock, io_wait_fd](int fd, const char* ptr, std::size_t len,
                                                         bool& cancelled) -> std::int64_t {
        cancelled = false;
        if (len == 0)
            return 0;
        set_fd_nonblock(fd);
        std::size_t sent_total = 0;
        const auto deadline = std::chrono::steady_clock::now() +
                              std::chrono::milliseconds(::aura::scale::kTenThousand);
        while (sent_total < len) {
            if (aura_fiber_cancel_peek_current() != 0) {
                (void)aura_fiber_cancel_take_current();
                cancelled = true;
                return -1;
            }
            const ssize_t n =
                ::send(fd, ptr + sent_total, len - sent_total, MSG_NOSIGNAL | MSG_DONTWAIT);
            if (n > 0) {
                sent_total += static_cast<std::size_t>(n);
                continue;
            }
            if (n == 0)
                return -1;
            if (errno == EINTR)
                continue;
            if (errno != EAGAIN && errno != EWOULDBLOCK)
                return -1;
            const auto now = std::chrono::steady_clock::now();
            if (now >= deadline)
                return -1;
            const int left_ms = static_cast<int>(std::max<long long>(
                1, std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count()));
            aura::perf_obs::FiberBlockScope io_block(aura::perf_obs::BlockCategory::Io,
                                                     "webhook-send");
            const auto wst = io_wait_fd(fd, kIoWriteMask, left_ms);
            if (wst == aura::serve::FdWaitStatus::Cancelled) {
                (void)aura_fiber_cancel_take_current();
                cancelled = true;
                return -1;
            }
            if (wst != aura::serve::FdWaitStatus::Ready)
                return -1;
        }
        return static_cast<std::int64_t>(sent_total);
    };
    auto wh_format_wire = [&ev, wh_reason_sv, wh_value_text, wh_header_name_ok,
                           wh_header_value_ok](std::int64_t status, EvalValue headers_val,
                                               std::string_view body, bool head_only, bool persist,
                                               std::string& wire, bool& body_inline) -> bool {
        wire.clear();
        body_inline = false;
        std::vector<std::pair<std::string, EvalValue>> fields;
        if (types::is_hash(headers_val)) {
            const auto hidx = types::as_hash_idx(headers_val);
            std::scoped_lock shard_lock(aura_hash_shard_mutex(hidx));
            const auto* ht = g_hash_tables.load(hidx);
            if (ht == nullptr)
                return false;
            const auto* meta = ht->metadata();
            const auto* keys = ht->keys();
            const auto* vals = ht->values();
            for (std::uint64_t i = 0; i < ht->capacity; ++i) {
                if (!::aura::compiler::hash::hash_slot_is_live(meta[i]))
                    continue;
                const EvalValue key{keys[i]};
                if (!types::is_string(key))
                    return false;
                const auto kidx = types::as_string_idx(key);
                if (kidx >= ev.string_heap_.size())
                    return false;
                fields.emplace_back(std::string(ev.string_at(static_cast<std::size_t>(kidx))),
                                    EvalValue{vals[i]});
            }
        } else if (!types::is_void(headers_val) &&
                   !(types::is_bool(headers_val) && !types::as_bool(headers_val))) {
            return false;
        }
        bool has_type = false;
        std::string extra;
        for (const auto& [name, value] : fields) {
            std::string text;
            if (!wh_value_text(value, text))
                return false;
            if (!wh_header_name_ok(name) || !wh_header_value_ok(text))
                return false;
            std::string lower;
            lower.reserve(name.size());
            for (char c : name) {
                if (c >= 'A' && c <= 'Z')
                    c = static_cast<char>(c - 'A' + 'a');
                lower.push_back(c);
            }
            if (lower == "content-type")
                has_type = true;
            if (lower == "content-length" || lower == "transfer-encoding" || lower == "connection")
                continue;
            extra.append(name).append(": ").append(text).append("\r\n");
        }
        wire.append("HTTP/1.1 ");
        wire.append(std::to_string(status));
        wire.push_back(' ');
        wire.append(wh_reason_sv(status));
        wire.append("\r\n");
        if (!has_type)
            wire.append("Content-Type: text/plain; charset=utf-8\r\n");
        wire.append("Content-Length: ");
        wire.append(std::to_string(body.size()));
        wire.append("\r\n");
        wire.append(persist ? "Connection: keep-alive\r\n" : "Connection: close\r\n");
        wire.append(extra);
        wire.append("\r\n");
        if (!head_only && !body.empty() && body.size() <= 65536U) {
            wire.append(body);
            body_inline = true;
        }
        return true;
    };
    // (webhook:write-response sock status headers body head-only persist)
    // -> bytes-sent | -1 | #f (invalid headers) | 'cancelled
    ev.defer_std_host_prim(
        "webhook:write-response",
        [&ev, wh_format_wire, wh_send_all_raw](std::span<const EvalValue> a) -> EvalValue {
            if (a.size() < 6 || !types::is_int(a[0]) || !types::is_int(a[1]) ||
                !types::is_string(a[3]))
                return make_int(-1);
            const int fd = static_cast<int>(types::as_int(a[0]));
            if (!minted_fd_tenant_allows(ev, fd, "tcp-send"))
                return make_int(-1);
            if (!ev.require_effect(aura::compiler::security::kEffectNetwork, "tcp-send"))
                return make_int(-1);
            const auto status = types::as_int(a[1]);
            const auto bidx = types::as_string_idx(a[3]);
            if (bidx >= ev.string_heap_.size())
                return make_int(-1);
            const std::string body(ev.string_at(static_cast<std::size_t>(bidx)));
            const bool head_only = types::is_bool(a[4]) && types::as_bool(a[4]);
            const bool persist = types::is_bool(a[5]) && types::as_bool(a[5]);
            std::string wire;
            bool body_inline = false;
            if (!wh_format_wire(status, a[2], body, head_only, persist, wire, body_inline))
                return make_bool(false);
            bool cancelled = false;
            const auto n1 = wh_send_all_raw(fd, wire.data(), wire.size(), cancelled);
            if (cancelled)
                return ev.intern_symbol("cancelled");
            if (n1 < 0)
                return make_int(-1);
            if (!head_only && !body_inline && !body.empty()) {
                const auto n2 = wh_send_all_raw(fd, body.data(), body.size(), cancelled);
                if (cancelled)
                    return ev.intern_symbol("cancelled");
                if (n2 < 0)
                    return make_int(-1);
                return make_int(n1 + n2);
            }
            return make_int(n1);
        });
    // (webhook:with-request-arena thunk) -> result (#6079)
    ev.defer_std_host_prim(
        "webhook:with-request-arena", [&ev](std::span<const EvalValue> a) -> EvalValue {
            if (a.size() != 1 || !types::is_closure(a[0]))
                return make_bool(false);
            aura::compiler::Evaluator::RequestArenaScope req_scope(
                ev, aura::compiler::Evaluator::request_arena_auto_wrap_enabled());
            const auto r = ev.apply_closure(types::as_closure_id(a[0]), {});
            if (!r.has_value())
                return make_void();
            req_scope.set_result(*r);
            return *r;
        });
    // (webhook:serve-conn sock cfg static-routes fallback-fn record-fn)
    // Native HTTP/1.1 keep-alive connection loop (#6066).
    ev.defer_std_host_prim(
        "webhook:serve-conn",
        [&ev, set_fd_nonblock, io_wait_fd, wh_trim, wh_ascii_lower, wh_header_has_token,
         wh_decimal_len, wh_split_utf8_at, wh_hash_lookup, wh_send_all_raw,
         wh_format_wire](std::span<const EvalValue> a) -> EvalValue {
            if (a.size() < 5 || !types::is_int(a[0]) || !types::is_hash(a[1]) ||
                !types::is_hash(a[2]) || !types::is_closure(a[3]) || !types::is_closure(a[4]))
                return make_bool(false);
            const int fd = static_cast<int>(types::as_int(a[0]));
            if (!minted_fd_tenant_allows(ev, fd, "tcp-recv-timeout"))
                return make_bool(false);
            if (!ev.require_effect(aura::compiler::security::kEffectNetwork, "tcp-recv-timeout"))
                return make_bool(false);
            auto cfg_int = [&](std::string_view k, std::int64_t def) -> std::int64_t {
                EvalValue v{};
                if (wh_hash_lookup(a[1], k, v) && types::is_int(v))
                    return types::as_int(v);
                return def;
            };
            auto cfg_bool = [&](std::string_view k, bool def) -> bool {
                EvalValue v{};
                if (wh_hash_lookup(a[1], k, v) && types::is_bool(v))
                    return types::as_bool(v);
                return def;
            };
            const std::size_t max_header = static_cast<std::size_t>(std::max<std::int64_t>(
                ::aura::scale::kTwoHundredFiftySix, cfg_int("max-header", 16384)));
            const std::int64_t max_body =
                std::max<std::int64_t>(0, cfg_int("max-body", ::aura::scale::kSixtyFourK));
            const std::int64_t header_timeout_ms = std::max<std::int64_t>(
                10, cfg_int("header-timeout-ms", ::aura::scale::kTwoThousand));
            const std::int64_t body_timeout_ms =
                std::max<std::int64_t>(10, cfg_int("body-timeout-ms", ::aura::scale::kTwoThousand));
            const std::int64_t keepalive_timeout_ms = std::max<std::int64_t>(
                1, cfg_int("keepalive-timeout-ms", ::aura::scale::kFiveThousand));
            const bool server_keepalive = cfg_bool("keep-alive", false);
            const std::int64_t max_requests =
                std::max<std::int64_t>(1, cfg_int("max-requests", ::aura::scale::kHundred));
            const bool has_upgrade = cfg_bool("has-upgrade", false);
            const bool has_server_auth = cfg_bool("has-auth", false);
            const bool auth_in_handler = cfg_bool("auth-in-handler", false);
            const auto fallback_cid = types::as_closure_id(a[3]);
            const auto record_cid = types::as_closure_id(a[4]);
            // Snapshot static literal routes once per connection for O(1) lock-free dispatch.
            struct StaticRoute {
                ClosureId handler{};
                bool is_public{false};
            };
            struct ParamRoute {
                std::string method;
                std::vector<std::string> segs;
                std::vector<std::string> names;
                std::size_t literals{0};
                int index{0};
                ClosureId handler{};
            };
            std::unordered_map<std::string, StaticRoute> static_routes;
            std::vector<ParamRoute> param_routes;
            {
                const auto sidx = types::as_hash_idx(a[2]);
                std::vector<std::pair<std::string, EvalValue>> entries;
                {
                    std::scoped_lock shard_lock(aura_hash_shard_mutex(sidx));
                    const auto* ht = g_hash_tables.load(sidx);
                    if (ht != nullptr) {
                        const auto* meta = ht->metadata();
                        const auto* keys = ht->keys();
                        const auto* vals = ht->values();
                        for (std::uint64_t i = 0; i < ht->capacity; ++i) {
                            if (!::aura::compiler::hash::hash_slot_is_live(meta[i]))
                                continue;
                            const EvalValue kv{keys[i]};
                            if (!types::is_string(kv))
                                continue;
                            const auto kidx = types::as_string_idx(kv);
                            if (kidx < ev.string_heap_.size()) {
                                entries.emplace_back(
                                    std::string(ev.string_at(static_cast<std::size_t>(kidx))),
                                    EvalValue{vals[i]});
                            }
                        }
                    }
                }
                for (const auto& [k, rval] : entries) {
                    EvalValue hfn{};
                    EvalValue pub{};
                    if (wh_hash_lookup(rval, "handler", hfn) && types::is_closure(hfn)) {
                        const bool is_pub = wh_hash_lookup(rval, "public", pub) &&
                                            types::is_bool(pub) && types::as_bool(pub);
                        static_routes.emplace(k, StaticRoute{types::as_closure_id(hfn), is_pub});
                        if (auth_in_handler && k.find(':') != std::string::npos) {
                            const auto sp = k.find(' ');
                            if (sp != std::string::npos) {
                                ParamRoute pr;
                                pr.method = k.substr(0, sp);
                                pr.handler = types::as_closure_id(hfn);
                                EvalValue idx_v{};
                                if (wh_hash_lookup(rval, "index", idx_v) && types::is_int(idx_v))
                                    pr.index = static_cast<int>(types::as_int(idx_v));
                                const std::string pat = k.substr(sp + 1);
                                std::size_t pos = 1;
                                while (pos <= pat.size()) {
                                    const auto slash = pat.find('/', pos);
                                    const auto end =
                                        slash == std::string::npos ? pat.size() : slash;
                                    if (end == pos) {
                                        if (slash == std::string::npos)
                                            break;
                                        pos = slash + 1;
                                        continue;
                                    }
                                    const std::string seg = pat.substr(pos, end - pos);
                                    if (!seg.empty() && seg[0] == ':') {
                                        pr.segs.emplace_back();
                                        pr.names.emplace_back(seg.substr(1));
                                    } else {
                                        pr.segs.push_back(seg);
                                        ++pr.literals;
                                    }
                                    if (slash == std::string::npos)
                                        break;
                                    pos = slash + 1;
                                }
                                if (!pr.names.empty())
                                    param_routes.push_back(std::move(pr));
                            }
                        }
                    }
                }
                std::stable_sort(param_routes.begin(), param_routes.end(),
                                 [](const ParamRoute& a, const ParamRoute& b) {
                                     if (a.literals != b.literals)
                                         return a.literals > b.literals;
                                     if (a.names.size() != b.names.size())
                                         return a.names.size() < b.names.size();
                                     return a.index < b.index;
                                 });
            }
            auto split_path_parts = [](std::string_view p) {
                std::vector<std::string> parts;
                if (p.empty() || p[0] != '/' || p == "/")
                    return parts;
                std::size_t pos = 1;
                while (pos <= p.size()) {
                    const auto slash = p.find('/', pos);
                    const auto end = slash == std::string_view::npos ? p.size() : slash;
                    parts.emplace_back(p.substr(pos, end - pos));
                    if (slash == std::string_view::npos)
                        break;
                    pos = slash + 1;
                }
                return parts;
            };
            auto pct_decode = [](std::string_view s) {
                auto hex = [](char c) -> int {
                    if (c >= '0' && c <= '9')
                        return c - '0';
                    if (c >= 'a' && c <= 'f')
                        return c - 'a' + 10;
                    if (c >= 'A' && c <= 'F')
                        return c - 'A' + 10;
                    return -1;
                };
                std::string out;
                out.reserve(s.size());
                for (std::size_t i = 0; i < s.size(); ++i) {
                    if (s[i] == '%' && i + 2 < s.size()) {
                        const int h1 = hex(s[i + 1]);
                        const int h2 = hex(s[i + 2]);
                        if (h1 >= 0 && h2 >= 0) {
                            out.push_back(static_cast<char>((h1 << 4) | h2));
                            i += 2;
                            continue;
                        }
                    }
                    out.push_back(s[i]);
                }
                return out;
            };
            auto now_ms = []() noexcept -> std::int64_t {
                return std::chrono::duration_cast<std::chrono::milliseconds>(
                           std::chrono::steady_clock::now().time_since_epoch())
                    .count();
            };
            const bool wh_trace = std::getenv("AURA_WEBHOOK_TRACE") != nullptr;
            auto steady_us = []() noexcept -> std::int64_t {
                return std::chrono::duration_cast<std::chrono::microseconds>(
                           std::chrono::steady_clock::now().time_since_epoch())
                    .count();
            };
            auto epoch_ms = []() noexcept -> long long {
                return static_cast<long long>(
                    std::chrono::duration_cast<std::chrono::milliseconds>(
                        std::chrono::system_clock::now().time_since_epoch())
                        .count());
            };
            auto intern = [&ev](std::string s) -> EvalValue {
                return make_string(static_cast<std::uint64_t>(ev.push_string_heap(std::move(s))));
            };
            auto make_drain_hash = [&ev]() -> EvalValue {
                const std::pair<std::string, EvalValue> fields[] = {{"drain", make_bool(true)}};
                return http_kv_hash(ev, fields);
            };
            const EvalValue sym_taken = ev.intern_symbol("taken");
            const EvalValue sym_continue = ev.intern_symbol("continue");
            const EvalValue sym_cancelled = ev.intern_symbol("cancelled");
            auto call_record = [&](std::string_view method, std::string_view path,
                                   std::int64_t status, std::int64_t t0, std::int64_t clen) {
                const std::int64_t elapsed = std::max<std::int64_t>(0, now_ms() - t0);
                const EvalValue args[] = {
                    intern(std::string(method)),
                    intern(std::string(path)),
                    make_int(status),
                    make_int(elapsed),
                    make_int(clen),
                };
                (void)ev.apply_closure(record_cid, args);
            };
            // Reusable per-connection buffers (zero reallocs across keep-alive requests).
            std::string pending;
            pending.reserve(::aura::scale::kFourK);
            std::string wire_buf;
            wire_buf.reserve(::aura::scale::kFourK);
            std::string route_key;
            route_key.reserve(::aura::scale::kOneTwentyEight);
            set_fd_nonblock(fd);
            auto recv_chunk = [&](std::string& dst, std::size_t max_len, std::int64_t timeout_ms,
                                  bool& timed_out, bool& cancelled) -> ssize_t {
                timed_out = false;
                cancelled = false;
                const auto deadline =
                    std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
                std::array<char, 8192> tmp{};
                const std::size_t want = std::min(max_len, tmp.size());
                for (;;) {
                    if (aura_fiber_cancel_peek_current() != 0) {
                        (void)aura_fiber_cancel_take_current();
                        cancelled = true;
                        return -1;
                    }
                    const ssize_t n = ::recv(fd, tmp.data(), want, MSG_DONTWAIT);
                    if (n > 0) {
                        dst.append(tmp.data(), static_cast<std::size_t>(n));
                        return n;
                    }
                    if (n == 0)
                        return 0;
                    if (errno == EINTR)
                        continue;
                    if (errno != EAGAIN && errno != EWOULDBLOCK)
                        return -1;
                    const auto now = std::chrono::steady_clock::now();
                    if (now >= deadline) {
                        timed_out = true;
                        return -1;
                    }
                    const int left_ms = static_cast<int>(std::max<long long>(
                        1, std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now)
                               .count()));
                    aura::perf_obs::FiberBlockScope io_block(aura::perf_obs::BlockCategory::Io,
                                                             "webhook-recv");
                    const auto wst = io_wait_fd(fd, kIoReadMask, left_ms);
                    if (wst == aura::serve::FdWaitStatus::Cancelled) {
                        (void)aura_fiber_cancel_take_current();
                        cancelled = true;
                        return -1;
                    }
                    if (wst == aura::serve::FdWaitStatus::Timeout) {
                        timed_out = true;
                        return -1;
                    }
                    if (wst != aura::serve::FdWaitStatus::Ready)
                        return -1;
                }
            };
            auto send_refusal = [&](std::int64_t status, std::string_view msg,
                                    std::string_view method, std::string_view path, std::int64_t t0,
                                    std::int64_t clen) -> EvalValue {
                bool body_inline = false;
                (void)wh_format_wire(status, make_void(), msg, false, false, wire_buf, body_inline);
                bool cancelled = false;
                (void)wh_send_all_raw(fd, wire_buf.data(), wire_buf.size(), cancelled);
                if (!cancelled && !body_inline && !msg.empty())
                    (void)wh_send_all_raw(fd, msg.data(), msg.size(), cancelled);
                call_record(method, path, status, t0, clen);
                return make_drain_hash();
            };
            for (std::int64_t nth = 0; nth < max_requests; ++nth) {
                const std::int64_t t0 = now_ms();
                const std::int64_t tr_start_us = wh_trace ? steady_us() : 0;
                bool idle_budget = (nth > 0 && pending.empty());
                std::int64_t deadline =
                    t0 + (idle_budget ? keepalive_timeout_ms : header_timeout_ms);
                // 1) Read until "\r\n\r\n"
                std::size_t head_end = std::string::npos;
                for (;;) {
                    head_end = pending.find("\r\n\r\n");
                    if (head_end != std::string::npos)
                        break;
                    if (pending.size() > max_header)
                        return send_refusal(431, "request header too large\n", "", "", t0, 0);
                    const std::int64_t left = deadline - now_ms();
                    if (left <= 0) {
                        if (idle_budget && pending.empty())
                            return make_bool(false);
                        return send_refusal(408, "request header timeout\n", "", "", t0, 0);
                    }
                    bool timed_out = false;
                    bool cancelled = false;
                    const bool was_empty = pending.empty();
                    const ssize_t n =
                        recv_chunk(pending, ::aura::scale::kFourK, left, timed_out, cancelled);
                    if (cancelled)
                        return make_bool(false);
                    if (timed_out) {
                        if (idle_budget && was_empty)
                            return make_bool(false);
                        return send_refusal(408, "request header timeout\n", "", "", t0, 0);
                    }
                    if (n <= 0) {
                        if (pending.empty())
                            return make_bool(false);
                        return send_refusal(400, "malformed request\n", "", "", t0, 0);
                    }
                    if (idle_budget && was_empty) {
                        deadline = now_ms() + header_timeout_ms;
                        idle_budget = false;
                    }
                }
                // 2) Parse request line + headers in C++
                const std::string_view head_sv(pending.data(), head_end);
                const auto line_end0 = head_sv.find("\r\n");
                const std::size_t line_end =
                    line_end0 == std::string_view::npos ? head_sv.size() : line_end0;
                const std::size_t hdr_start =
                    line_end0 == std::string_view::npos ? head_sv.size() : line_end0 + 2;
                const std::string_view line = head_sv.substr(0, line_end);
                const auto sp1 = line.find(' ');
                if (sp1 == std::string_view::npos || sp1 == 0 || sp1 + 1 >= line_end)
                    return send_refusal(400, "malformed request\n", "", "", t0, 0);
                const auto sp2 = line.find(' ', sp1 + 1);
                if (sp2 == std::string_view::npos || sp2 <= sp1 + 1 || sp2 + 1 >= line_end)
                    return send_refusal(400, "malformed request\n", "", "", t0, 0);
                std::string method(line.substr(0, sp1));
                const std::string_view target = line.substr(sp1 + 1, sp2 - sp1 - 1);
                std::string version(line.substr(sp2 + 1));
                if (!version.starts_with("HTTP/") || version.find(' ') != std::string::npos)
                    return send_refusal(400, "malformed request\n", "", "", t0, 0);
                const auto qpos = target.find('?');
                std::string path(qpos == std::string_view::npos ? target : target.substr(0, qpos));
                std::string query(qpos == std::string_view::npos ? std::string_view()
                                                                 : target.substr(qpos + 1));
                // Issue #6139: Critical/Exhausted memory pressure rejects new
                // work with an explicit 503 instead of running into OOM.
                if (aura::heap_budget::admission_http_status() == 503) {
                    return send_refusal(503, "memory pressure: critical\n", method, path, t0, 0);
                }
                std::vector<std::pair<std::string, std::string>> headers;
                headers.reserve(8);
                std::size_t hpos = hdr_start;
                while (hpos < head_sv.size()) {
                    const auto next = head_sv.find("\r\n", hpos);
                    const std::size_t end = next == std::string_view::npos ? head_sv.size() : next;
                    const std::string_view hdr = head_sv.substr(hpos, end - hpos);
                    const auto colon = hdr.find(':');
                    if (colon != std::string_view::npos && colon > 0) {
                        std::string raw_name(hdr.substr(0, colon));
                        if ((static_cast<unsigned char>(raw_name.front()) <=
                             ::aura::scale::kBits32) ||
                            (static_cast<unsigned char>(raw_name.back()) <= ::aura::scale::kBits32))
                            raw_name = wh_trim(raw_name);
                        for (char& c : raw_name)
                            c = wh_ascii_lower(c);
                        const std::string value = wh_trim(hdr.substr(colon + 1));
                        bool appended = false;
                        for (auto& kv : headers) {
                            if (kv.first == raw_name) {
                                kv.second.append(", ").append(value);
                                appended = true;
                                break;
                            }
                        }
                        if (!appended)
                            headers.emplace_back(std::move(raw_name), value);
                    }
                    if (next == std::string_view::npos)
                        break;
                    hpos = next + 2;
                }
                // Consume head + "\r\n\r\n" from pending
                pending.erase(0, head_end + 4);
                auto find_hdr_opt = [&](std::string_view name) -> std::optional<std::string_view> {
                    for (const auto& kv : headers) {
                        if (kv.first == name)
                            return std::string_view(kv.second);
                    }
                    return std::nullopt;
                };
                auto find_hdr = [&](std::string_view name) -> std::string_view {
                    return find_hdr_opt(name).value_or(std::string_view{});
                };
                // 3) Validate Transfer-Encoding & Content-Length, read body
                if (!find_hdr("transfer-encoding").empty()) {
                    return send_refusal(501,
                                        "transfer-encoding is not supported: send Content-Length\n",
                                        method, path, t0, 0);
                }
                std::int64_t content_length = 0;
                if (const auto cl_opt = find_hdr_opt("content-length"); cl_opt.has_value()) {
                    if (!wh_decimal_len(*cl_opt, content_length)) {
                        return send_refusal(400, "invalid content-length\n", method, path, t0, 0);
                    }
                }
                if (content_length > max_body) {
                    return send_refusal(413, "payload too large\n", method, path, t0, 0);
                }
                const std::string_view expect_sv = find_hdr("expect");
                if (expect_sv.find("100-continue") != std::string_view::npos) {
                    bool cancelled = false;
                    static constexpr std::string_view kContinue = "HTTP/1.1 100 Continue\r\n\r\n";
                    (void)wh_send_all_raw(fd, kContinue.data(), kContinue.size(), cancelled);
                    if (cancelled)
                        return make_bool(false);
                }
                const std::size_t need_bytes = static_cast<std::size_t>(content_length);
                if (pending.size() < need_bytes) {
                    const std::int64_t body_deadline = now_ms() + body_timeout_ms;
                    while (pending.size() < need_bytes) {
                        const std::int64_t left = body_deadline - now_ms();
                        if (left <= 0) {
                            return send_refusal(408, "request body timeout\n", method, path, t0, 0);
                        }
                        bool timed_out = false;
                        bool cancelled = false;
                        const ssize_t n = recv_chunk(pending, ::aura::scale::kSixtyFourK, left,
                                                     timed_out, cancelled);
                        if (cancelled)
                            return make_bool(false);
                        if (timed_out) {
                            return send_refusal(408, "request body timeout\n", method, path, t0, 0);
                        }
                        if (n <= 0) {
                            return send_refusal(400, "short body\n", method, path, t0, 0);
                        }
                    }
                }
                std::string body;
                if (need_bytes > 0) {
                    const std::size_t cut = wh_split_utf8_at(pending, need_bytes);
                    body.assign(pending.data(), cut);
                    pending.erase(0, cut);
                }
                // Compute keep-alive persistence
                const std::string_view conn_sv = find_hdr("connection");
                bool req_persist = false;
                if (wh_header_has_token(conn_sv, "close"))
                    req_persist = false;
                else if (wh_header_has_token(conn_sv, "keep-alive"))
                    req_persist = true;
                else
                    req_persist = (server_keepalive && version == "HTTP/1.1");
                const bool head_only = (method == "HEAD");
                const std::string_view upgrade_sv = find_hdr("upgrade");
                const bool want_upgrade = has_upgrade && !upgrade_sv.empty();
                // Issue #6079: run each non-upgrade HTTP request inside a per-request
                // RequestArenaScope so request-local hashes/strings/pairs/closures are
                // bulk-reclaimed at request end without entering the shared GC window.
                const bool use_req_arena =
                    !want_upgrade && aura::compiler::Evaluator::request_arena_auto_wrap_enabled();
                aura::compiler::Evaluator::RequestArenaScope req_scope(ev, use_req_arena);
                // 4) Reserved paths (/healthz, /readyz, /metrics) -> fallback 404 path
                const bool is_reserved =
                    (path == "/healthz" || path == "/readyz" || path == "/metrics");
                // 5) Check static/parameter route fast path before building req.
                route_key.clear();
                route_key.append(method).push_back(' ');
                route_key.append(path);
                const auto rit = (!want_upgrade && !is_reserved) ? static_routes.find(route_key)
                                                                 : static_routes.end();
                const ParamRoute* pmatch = nullptr;
                std::vector<std::pair<std::string, std::string>> param_caps;
                if (auth_in_handler && !want_upgrade && !is_reserved &&
                    rit == static_routes.end() && !param_routes.empty()) {
                    const auto parts = split_path_parts(path);
                    for (const auto& pr : param_routes) {
                        if (pr.method != method || pr.segs.size() != parts.size())
                            continue;
                        bool ok = true;
                        std::size_t pi = 0;
                        for (std::size_t si = 0; si < pr.segs.size(); ++si) {
                            if (pr.segs[si].empty()) {
                                if (parts[si].empty()) {
                                    ok = false;
                                    break;
                                }
                                param_caps.emplace_back(pr.names[pi], pct_decode(parts[si]));
                                ++pi;
                            } else if (pr.segs[si] != parts[si]) {
                                ok = false;
                                break;
                            }
                        }
                        if (ok) {
                            pmatch = &pr;
                            break;
                        }
                        param_caps.clear();
                    }
                }
                // Build req hash
                std::vector<std::pair<std::string, EvalValue>> hfields;
                hfields.reserve(headers.size());
                for (const auto& [k, v] : headers)
                    hfields.emplace_back(k, intern(v));
                const EvalValue hheaders = http_kv_hash(ev, hfields);
                std::vector<std::pair<std::string, EvalValue>> param_fields;
                param_fields.reserve(param_caps.size());
                for (const auto& [k, v] : param_caps)
                    param_fields.emplace_back(k, intern(v));
                const EvalValue hparams = http_kv_hash(ev, param_fields);
                if (is_void(hheaders) || is_void(hparams))
                    return make_bool(false);
                const std::pair<std::string, EvalValue> req_fields[] = {
                    {"method", intern(method)},
                    {"path", intern(path)},
                    {"query", intern(query)},
                    {"headers", hheaders},
                    {"body", intern(body)},
                    {"content-length", make_int(content_length)},
                    {"version", intern(version)},
                    {"params", hparams},
                    {"rest", intern(want_upgrade ? pending : std::string())},
                };
                const EvalValue req_val = http_kv_hash(ev, req_fields);
                if (is_void(req_val))
                    return make_bool(false);
                const std::int64_t tr_parsed_us = wh_trace ? steady_us() : 0;
                const bool is_read = (method == "GET" || method == "HEAD" || method == "OPTIONS");
                const bool fast_authorized =
                    ((rit != static_routes.end()) &&
                     (rit->second.is_public || auth_in_handler || (!has_server_auth && is_read))) ||
                    (pmatch != nullptr && auth_in_handler);
                if (fast_authorized) {
                    const ClosureId fast_handler =
                        rit != static_routes.end() ? rit->second.handler : pmatch->handler;
                    const EvalValue call_args[] = {req_val};
                    const std::int64_t tr_h0 = wh_trace ? steady_us() : 0;
                    const auto res_opt = ev.apply_closure(fast_handler, call_args);
                    const std::int64_t tr_h1 = wh_trace ? steady_us() : 0;
                    std::int64_t resp_status = ::aura::scale::kTwoHundred;
                    std::string resp_body;
                    EvalValue resp_headers = make_void();
                    bool resp_drain = false;
                    bool is_stream = false;
                    if (!res_opt.has_value() || types::is_error(*res_opt)) {
                        if (res_opt.has_value() && types::is_error(*res_opt)) {
                            const std::string emsg = ev.soft_error_message(*res_opt);
                            if (emsg.starts_with("fiber-cancelled"))
                                return make_bool(false);
                        }
                        resp_status = ::aura::scale::kFiveHundred;
                        resp_body = "handler failed\n";
                    } else if (types::is_string(*res_opt)) {
                        const auto ridx = types::as_string_idx(*res_opt);
                        if (ridx < ev.string_heap_.size())
                            resp_body.assign(ev.string_at(static_cast<std::size_t>(ridx)));
                    } else if (types::is_hash(*res_opt)) {
                        EvalValue stream_v{};
                        if (wh_hash_lookup(*res_opt, "stream", stream_v) &&
                            types::is_closure(stream_v)) {
                            is_stream = true;
                        } else {
                            EvalValue st_v{};
                            if (wh_hash_lookup(*res_opt, "status", st_v)) {
                                if (types::is_int(st_v))
                                    resp_status = types::as_int(st_v);
                                else if (types::is_float(st_v))
                                    resp_status = static_cast<std::int64_t>(
                                        std::floor(types::as_float(st_v)));
                            }
                            EvalValue bd_v{};
                            if (wh_hash_lookup(*res_opt, "body", bd_v) && types::is_string(bd_v)) {
                                const auto bidx = types::as_string_idx(bd_v);
                                if (bidx < ev.string_heap_.size())
                                    resp_body.assign(ev.string_at(static_cast<std::size_t>(bidx)));
                            }
                            EvalValue hd_v{};
                            if (wh_hash_lookup(*res_opt, "headers", hd_v) && types::is_hash(hd_v))
                                resp_headers = hd_v;
                            EvalValue dr_v{};
                            if (wh_hash_lookup(*res_opt, "drain", dr_v) && types::is_bool(dr_v))
                                resp_drain = types::as_bool(dr_v);
                        }
                    } else {
                        is_stream = true;
                    }
                    if (!is_stream) {
                        const std::int64_t tr_w0 = wh_trace ? steady_us() : 0;
                        const bool persist = req_persist && !resp_drain && (nth + 1 < max_requests);
                        bool body_inline = false;
                        if (!wh_format_wire(resp_status, resp_headers, resp_body, head_only,
                                            persist, wire_buf, body_inline)) {
                            resp_status = ::aura::scale::kFiveHundred;
                            resp_body = "invalid response header\n";
                            resp_headers = make_void();
                            (void)wh_format_wire(resp_status, resp_headers, resp_body, head_only,
                                                 persist, wire_buf, body_inline);
                        }
                        bool cancelled = false;
                        std::int64_t sent =
                            wh_send_all_raw(fd, wire_buf.data(), wire_buf.size(), cancelled);
                        if (!cancelled && sent >= 0 && !head_only && !body_inline &&
                            !resp_body.empty()) {
                            const auto n2 =
                                wh_send_all_raw(fd, resp_body.data(), resp_body.size(), cancelled);
                            sent = (n2 < 0) ? -1 : (sent + n2);
                        }
                        if (cancelled)
                            return make_bool(false);
                        if (wh_trace) {
                            const std::int64_t tr_w1 = steady_us();
                            std::fprintf(
                                stderr,
                                "webhook-trace fast ts_ms=%lld fiber=%llu m=%s p=%s st=%lld "
                                "parse_us=%lld handler_us=%lld prep_us=%lld write_us=%lld "
                                "total_us=%lld bytes=%zu\n",
                                epoch_ms(),
                                static_cast<unsigned long long>(
                                    aura::serve::g_current_fiber
                                        ? aura::serve::g_current_fiber->id()
                                        : 0),
                                method.c_str(), path.c_str(), static_cast<long long>(resp_status),
                                static_cast<long long>(tr_parsed_us - tr_start_us),
                                static_cast<long long>(tr_h1 - tr_h0),
                                static_cast<long long>(tr_w0 - tr_h1),
                                static_cast<long long>(tr_w1 - tr_w0),
                                static_cast<long long>(tr_w1 - tr_start_us), resp_body.size());
                        }
                        call_record(method, path, resp_status, t0, content_length);
                        if (persist && sent >= 0)
                            continue;
                        if (resp_drain) {
                            const EvalValue drain = make_drain_hash();
                            req_scope.set_result(drain);
                            return drain;
                        }
                        return make_bool(false);
                    }
                    const EvalValue fb_args[] = {req_val, make_int(nth), *res_opt};
                    const auto fb_opt = ev.apply_closure(fallback_cid, fb_args);
                    if (!fb_opt.has_value() || types::is_error(*fb_opt))
                        return make_bool(false);
                    if (types::is_symbol(*fb_opt) && *fb_opt == sym_continue)
                        continue;
                    if (types::is_symbol(*fb_opt) && *fb_opt == sym_taken)
                        return *fb_opt;
                    if (types::is_symbol(*fb_opt) && *fb_opt == sym_cancelled)
                        return make_bool(false);
                    req_scope.set_result(*fb_opt);
                    return *fb_opt;
                }
                // 6) Fallback path (upgrade, param route, auth hook, 404/405 Allow)
                const std::int64_t tr_fb0 = wh_trace ? steady_us() : 0;
                const EvalValue fb_args[] = {req_val, make_int(nth), make_bool(false)};
                const auto fb_opt = ev.apply_closure(fallback_cid, fb_args);
                const std::int64_t tr_fb1 = wh_trace ? steady_us() : 0;
                if (wh_trace)
                    std::fprintf(
                        stderr,
                        "webhook-trace fallback ts_ms=%lld fiber=%llu m=%s p=%s "
                        "parse_us=%lld fallback_us=%lld total_us=%lld\n",
                        epoch_ms(),
                        static_cast<unsigned long long>(
                            aura::serve::g_current_fiber ? aura::serve::g_current_fiber->id() : 0),
                        method.c_str(), path.c_str(),
                        static_cast<long long>(tr_parsed_us - tr_start_us),
                        static_cast<long long>(tr_fb1 - tr_fb0),
                        static_cast<long long>(tr_fb1 - tr_start_us));
                if (!fb_opt.has_value() || types::is_error(*fb_opt))
                    return make_bool(false);
                if (types::is_symbol(*fb_opt) && *fb_opt == sym_continue)
                    continue;
                if (types::is_symbol(*fb_opt) && *fb_opt == sym_taken)
                    return *fb_opt;
                if (types::is_symbol(*fb_opt) && *fb_opt == sym_cancelled)
                    return make_bool(false);
                req_scope.set_result(*fb_opt);
                return *fb_opt;
            }
            return make_bool(false);
        });
    // Issue #2626: terminal/TUI buffer + render present surface removed.
    // ── Issues #1329 Phase 1: minimal sys-* C++ bindings for stdlib migration ──
    // Full Phase 4 rewrites lib/std/fs.aura etc. to use these; Phase 1 lands
    // the syscall surface with capability gates (sandbox denies without cap).
    auto deny_sys = [&ev](const char* cap, const char* msg) -> EvalValue {
        // Issue #1565 / #2706: effect-level Write|Ffi check via sole public
        // require_effect gate (isolation + live mid; no direct
        // check_and_record_effect bypass).
        {
            using aura::compiler::security::kEffectWrite;
            using aura::compiler::security::kEffectFfi;
            const auto bits = static_cast<std::uint16_t>(kEffectWrite | kEffectFfi);
            if (!ev.require_effect(bits, cap)) {
                // require_effect already bumps capability_denial_count_ on deny.
                if (auto* m = static_cast<CompilerMetrics*>(ev.compiler_metrics()))
                    m->cap_denial_total.fetch_add(1, std::memory_order_relaxed);
                return ev.make_refusal_error(std::string(msg));
            }
        }
        if (!ev.sandbox_mode() || ev.has_capability(cap) ||
            ev.has_capability(aura::compiler::security::kCapIo) ||
            ev.has_capability(aura::compiler::security::kCapWildcard))
            return make_void(); // not denied
        ev.bump_capability_denial();
        if (auto* m = static_cast<CompilerMetrics*>(ev.compiler_metrics()))
            m->cap_denial_total.fetch_add(1, std::memory_order_relaxed);
        return ev.make_refusal_error(std::string(msg));
    };
    ev.defer_std_host_prim("sys-open", [&ev, deny_sys](std::span<const EvalValue> a) -> EvalValue {
        // (sys-open path [flags]) → fd | -1
        // Issue #2487 (Option A): production hardening —
        //   - path_is_denied blocks /proc/self/mem, /dev/mem, /proc/kcore, …
        //   - fixed flags O_RDONLY | O_NOFOLLOW | O_CLOEXEC (caller flags ignored;
        //     no TOCTOU symlink follow, no arbitrary O_RDWR|O_CREAT|O_TRUNC)
        //   - no create path → mode irrelevant (0600 would apply if Option B
        //     re-enables O_CREAT with a whitelist)
        if (auto d = deny_sys(aura::compiler::security::kCapSysOpen,
                              "capability denied: sys-open required");
            !is_void(d))
            return d;
        if (a.empty() || !is_string(a[0]))
            return make_int(-1);
        auto sidx = as_string_idx(a[0]);
        if (sidx >= ev.string_heap_.size())
            return make_int(-1);
        const auto& path = ev.string_at(sidx);
        if (aura::compiler::security::path_is_denied(path))
            return make_int(-1);
        // Issue #3802: Restricted+MT / Strict → resolve under tenant root.
        std::string resolved;
        if (!ev.check_tenant_host_path(path, resolved, "sys-open"))
            return make_int(-1);
        // Optional second arg kept for call-site compatibility
        // (sys-open path [flags]) but is never applied to ::open.
        const int flags = O_RDONLY | O_NOFOLLOW | O_CLOEXEC;
        int fd = ev.host_path_policy_active()
                     ? ev.open_tenant_host_fd(resolved, O_RDONLY | O_CLOEXEC, 0, "sys-open")
                     : ::open(resolved.c_str(), flags);
        if (fd >= 0)
            stamp_minted_fd_tenant(ev, fd);
        if (auto* m = static_cast<CompilerMetrics*>(ev.compiler_metrics()))
            m->sys_open_calls.fetch_add(1, std::memory_order_relaxed);
        return make_int(fd);
    });
    ev.defer_std_host_prim("sys-read", [&ev, deny_sys](std::span<const EvalValue> a) -> EvalValue {
        // (sys-read fd n) → string | ""
        if (auto d = deny_sys(aura::compiler::security::kCapSysRead,
                              "capability denied: sys-read required");
            !is_void(d))
            return d;
        if (a.size() < 2 || !is_int(a[0]) || !is_int(a[1]))
            return make_string(ev.push_string_heap(""));
        int fd = static_cast<int>(as_int(a[0]));
        auto n = as_int(a[1]);
        if (n < 0 || n > 1 << ::aura::scale::kTwenty)
            return make_string(ev.push_string_heap(""));
        // Issue #4561: same owner map as tcp-recv. Do not read a foreign
        // or unminted fd. The sys-write /proc/self/fd path check stays.
        if (!minted_fd_tenant_allows(ev, fd, "sys-read"))
            return make_string(ev.push_string_heap(""));
        std::string buf(static_cast<std::size_t>(n), '\0');
        auto got = ::read(fd, buf.data(), static_cast<std::size_t>(n));
        if (got < 0)
            buf.clear();
        else
            buf.resize(static_cast<std::size_t>(got));
        if (auto* m = static_cast<CompilerMetrics*>(ev.compiler_metrics()))
            m->sys_read_calls.fetch_add(1, std::memory_order_relaxed);
        return make_string(ev.push_string_heap(buf));
    });
    ev.defer_std_host_prim("sys-write", [&ev, deny_sys](std::span<const EvalValue> a) -> EvalValue {
        // (sys-write fd data) → bytes-written | -1
        if (auto d = deny_sys(aura::compiler::security::kCapSysWrite,
                              "capability denied: sys-write required");
            !is_void(d))
            return d;
        if (a.size() < 2 || !is_int(a[0]) || !is_string(a[1]))
            return make_int(-1);
        int fd = static_cast<int>(as_int(a[0]));
        auto sidx = as_string_idx(a[1]);
        if (sidx >= ev.string_heap_.size())
            return make_int(-1);
        // Issue #4559: Write pays for the fd write, not for reading another
        // principal's stamped string into the kernel buffer.
        if (!ev.inrange_string_tenant_allows(sidx, aura::compiler::security::kEffectWrite,
                                             "sys-write"))
            return make_int(-1);
        // Issue #4644: the fd owner map gates the write itself; the #3802
        // path check below only sees paths under a tenant base.
        if (!minted_fd_tenant_allows(ev, fd, "sys-write"))
            return make_int(-1);
        // Issue #3802: under Restricted+MT / Strict, if /proc/self/fd/N
        // resolves to a path under the tenant FS base, refuse cross-tenant
        // targets (sys-open remaps path args; this closes inherited fds into
        // another tenant prefix). Non-FS fds (pipe:/socket:/anon) and paths
        // outside the tenant base (tty, legacy) go through the owner map.
        {
            using aura::compiler::security::path_is_under_root;
            using aura::compiler::security::tenant_host_path_policy_active;
            using aura::compiler::security::tenant_host_roots_base;
            using aura::core::provenance::hard_capture_tenant_active;
            using aura::core::provenance::multi_tenant_env_active;
            const auto mode = ev.effect_sandbox_mode();
            const bool mt = hard_capture_tenant_active() || multi_tenant_env_active();
            if (tenant_host_path_policy_active(mode, mt)) {
                std::array<char, ::aura::scale::kBits64> link{};
                std::snprintf(link.data(), link.size(), "/proc/self/fd/%d", fd);
                std::array<char, ::aura::scale::kFourK> buf{};
                const auto nlink = ::readlink(link.data(), buf.data(), buf.size() - 1);
                if (nlink > 0 && buf[0] == '/') {
                    buf[static_cast<std::size_t>(nlink)] = '\0';
                    const std::string_view target(buf.data(), static_cast<std::size_t>(nlink));
                    const auto base = tenant_host_roots_base();
                    if (path_is_under_root(target, base)) {
                        std::string resolved;
                        if (!ev.check_tenant_host_path(target, resolved, "sys-write"))
                            return make_int(-1);
                    }
                }
            }
        }
        const auto& s = ev.string_at(sidx);
        auto n = ::write(fd, s.data(), s.size());
        if (auto* m = static_cast<CompilerMetrics*>(ev.compiler_metrics()))
            m->sys_write_calls.fetch_add(1, std::memory_order_relaxed);
        return make_int(n >= 0 ? static_cast<std::int64_t>(n) : -1);
    });
    // Issue #4922: sys-open had no release path, so every minted fd leaked
    // an OS fd and a process-wide owner row until exit (fs-only tenants had
    // no way to free either). sys-close is the release half of the same
    // capability - no new cap name, effect bit, or query key - and the same
    // shape as tcp-close: the fd owner map must still name this tenant,
    // then ::close drops the OS fd and the row so the number can be
    // re-minted (and re-stamped for its new owner).
    ev.defer_std_host_prim("sys-close", [&ev, deny_sys](std::span<const EvalValue> a) -> EvalValue {
        if (auto d = deny_sys(aura::compiler::security::kCapSysOpen,
                              "capability denied: sys-open required");
            !is_void(d))
            return d;
        if (a.empty() || !is_int(a[0]))
            return make_void();
        const int fd = static_cast<int>(as_int(a[0]));
        if (!minted_fd_tenant_allows(ev, fd, "sys-close"))
            return make_void();
        ::close(fd);
        erase_minted_fd_tenant(ev, fd);
        return make_void();
    });
}
// Issue #4922: ~Evaluator hands back the fds it minted. No-op unless the fd
// owner face stamped them (Soft / Off and single-tenant Restricted never
// touch the table), and an fd whose row now names another Evaluator (the
// number was closed and re-minted) keeps its new owner.
void release_minted_fds(const Evaluator& ev) noexcept {
    auto& table = fd_tenant_table();
    for (;;) {
        int fd = -1;
        bool owned_here = false;
        {
            std::scoped_lock<std::mutex> lock(table.mu);
            const auto it = table.owned.find(&ev);
            if (it == table.owned.end())
                return;
            if (it->second.empty()) {
                table.owned.erase(it);
                return;
            }
            fd = *it->second.begin();
            it->second.erase(it->second.begin());
            const auto owner = table.owner.find(fd);
            if (owner != table.owner.end() && owner->second.ev == &ev) {
                table.owner.erase(owner);
                owned_here = true;
            }
        }
        if (owned_here)
            ::close(fd);
    }
}
} // namespace aura::compiler::primitives_detail
