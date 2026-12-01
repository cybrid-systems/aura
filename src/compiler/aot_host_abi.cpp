// Host-mode frame list, safepoint, and .so compile (#5561).

#include "compiler/aot_host_abi.h"

#include "compiler/cc_probe.h"

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <errno.h>
#include <sys/wait.h>
#include <unistd.h>

namespace {

struct HostFrame {
    std::int64_t* slots = nullptr;
    std::uint32_t n = 0;
    void* token = nullptr;
    std::thread::id tid{};
    bool at_safepoint = false;
};

std::mutex g_mu;
std::condition_variable g_cv;
std::vector<HostFrame*> g_frames;
bool g_cli_gc_active = false;
void* g_collector_token = nullptr;
std::thread::id g_collector_tid{};
std::vector<std::int64_t> g_snapshot;
std::atomic<std::uint64_t> g_dispatch{0};
std::atomic<std::uint64_t> g_scans{0};
std::atomic<std::int64_t> g_scan_sink{0};

thread_local void* t_owner = nullptr;
thread_local void* t_eval = nullptr;
thread_local int t_eval_depth = 0;
thread_local int t_collecting = 0;
thread_local std::vector<HostFrame*> t_stack;

bool i_am_collector_locked() {
    if (t_collecting > 0)
        return true;
    if (!g_cli_gc_active)
        return false;
    if (t_owner != nullptr && t_owner == g_collector_token)
        return true;
    if (t_owner == nullptr && std::this_thread::get_id() == g_collector_tid)
        return true;
    return false;
}

bool frame_is_collector(const HostFrame& frame) {
    if (frame.token != nullptr && frame.token == g_collector_token)
        return true;
    if (frame.token == nullptr && frame.tid == g_collector_tid)
        return true;
    return false;
}

bool all_others_safe() {
    for (const HostFrame* frame : g_frames) {
        if (frame_is_collector(*frame))
            continue;
        if (!frame->at_safepoint)
            return false;
    }
    return true;
}

void copy_snapshot_locked() {
    g_snapshot.clear();
    std::size_t need = 0;
    for (const HostFrame* frame : g_frames)
        need += frame->n;
    g_snapshot.reserve(need);
    for (const HostFrame* frame : g_frames) {
        for (std::uint32_t i = 0; i < frame->n; ++i)
            g_snapshot.push_back(frame->slots[i]);
    }
}

void read_slots_locked() {
    std::int64_t acc = 0;
    for (const HostFrame* frame : g_frames) {
        for (std::uint32_t i = 0; i < frame->n; ++i)
            acc |= frame->slots[i];
    }
    g_scan_sink.store(acc, std::memory_order_relaxed);
}

void rewrite_slots_locked(void (*cb)(std::int64_t*, void*), void* ud) {
    if (cb == nullptr) {
        read_slots_locked();
        return;
    }
    for (HostFrame* frame : g_frames) {
        for (std::uint32_t i = 0; i < frame->n; ++i)
            cb(&frame->slots[i], ud);
    }
}

void mark_my_safepoint(bool on) {
    for (HostFrame* frame : t_stack)
        frame->at_safepoint = on;
}

int run_argv(const std::vector<std::string>& args) {
    if (args.empty() || args.front().empty())
        return 127;
    std::vector<std::vector<char>> storage;
    storage.reserve(args.size());
    std::vector<char*> argv;
    argv.reserve(args.size() + 1);
    for (const auto& arg : args) {
        storage.emplace_back(arg.begin(), arg.end());
        storage.back().push_back('\0');
        argv.push_back(storage.back().data());
    }
    argv.push_back(nullptr);
    const pid_t pid = ::fork();
    if (pid < 0)
        return 127;
    if (pid == 0) {
        ::execvp(argv[0], argv.data());
        ::_exit(127);
    }
    int status = 0;
    pid_t waited = -1;
    do {
        waited = ::waitpid(pid, &status, 0);
    } while (waited < 0 && errno == EINTR);
    if (waited < 0)
        return 127;
    if (WIFEXITED(status))
        return WEXITSTATUS(status);
    return 127;
}

std::string sibling_c_path(std::string so_path) {
    if (so_path.size() >= 3 && so_path.compare(so_path.size() - 3, 3, ".so") == 0) {
        so_path.resize(so_path.size() - 3);
        so_path += ".c";
        return so_path;
    }
    so_path += ".c";
    return so_path;
}

bool host_built_with_tsan() {
#if defined(__SANITIZE_THREAD__)
    return true;
#else
    return false;
#endif
}

} // namespace

extern "C" void aura_host_bind_owner(void* token) {
    t_owner = token;
}

extern "C" void aura_host_bind_eval(void* ev) {
    if (t_eval_depth == 0)
        t_eval = ev;
    ++t_eval_depth;
}

extern "C" void aura_host_unbind_eval(void) {
    if (t_eval_depth > 0)
        --t_eval_depth;
    if (t_eval_depth == 0)
        t_eval = nullptr;
}

extern "C" void* aura_host_current_eval(void) {
    return t_eval;
}

extern "C" void aura_host_frame_push(std::int64_t* slots, std::uint32_t n) {
    auto* frame = new HostFrame{slots, n, t_owner, std::this_thread::get_id(), false};
    {
        std::unique_lock lock(g_mu);
        g_cv.wait(lock, [] { return !g_cli_gc_active || i_am_collector_locked(); });
        g_frames.push_back(frame);
    }
    t_stack.push_back(frame);
}

extern "C" void aura_host_frame_pop(void) {
    if (t_stack.empty())
        return;
    HostFrame* frame = t_stack.back();
    t_stack.pop_back();
    {
        std::lock_guard lock(g_mu);
        for (auto it = g_frames.begin(); it != g_frames.end(); ++it) {
            if (*it == frame) {
                g_frames.erase(it);
                break;
            }
        }
        g_cv.notify_all();
    }
    delete frame;
}

extern "C" void aura_host_safepoint(void) {
    {
        std::unique_lock lock(g_mu);
        mark_my_safepoint(true);
        g_cv.notify_all();
        g_cv.wait(lock, [] { return !g_cli_gc_active || i_am_collector_locked(); });
    }
    aura_host_fiber_check_gc_safepoint();
    {
        std::lock_guard lock(g_mu);
        mark_my_safepoint(false);
    }
}

extern "C" bool aura_host_gc_begin(void) {
    if (t_collecting > 0)
        return false;
    std::unique_lock lock(g_mu);
    if (g_cli_gc_active)
        return false;
    g_cli_gc_active = true;
    g_collector_tid = std::this_thread::get_id();
    g_collector_token = t_owner;
    ++t_collecting;
    g_cv.wait(lock, [] { return all_others_safe(); });
    copy_snapshot_locked();
    return true;
}

extern "C" void aura_host_gc_end(void) {
    std::lock_guard lock(g_mu);
    g_cli_gc_active = false;
    if (t_collecting > 0)
        --t_collecting;
    g_collector_token = nullptr;
    g_snapshot.clear();
    g_cv.notify_all();
}

extern "C" void aura_host_gc_for_each_snapshot(void (*cb)(std::int64_t, void*), void* ud) {
    if (cb == nullptr)
        return;
    for (std::int64_t bits : g_snapshot)
        cb(bits, ud);
}

extern "C" void aura_host_gc_visit_slots(void (*cb)(std::int64_t*, void*), void* ud) {
    if (t_collecting > 0) {
        std::lock_guard lock(g_mu);
        rewrite_slots_locked(cb, ud);
        g_scans.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    std::unique_lock lock(g_mu);
    if (g_cli_gc_active) {
        if (cb == nullptr)
            read_slots_locked();
        g_scans.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    g_cli_gc_active = true;
    g_collector_tid = std::this_thread::get_id();
    g_collector_token = t_owner;
    ++t_collecting;
    g_cv.wait(lock, [] { return all_others_safe(); });
    rewrite_slots_locked(cb, ud);
    g_scans.fetch_add(1, std::memory_order_relaxed);
    g_cli_gc_active = false;
    --t_collecting;
    g_collector_token = nullptr;
    g_cv.notify_all();
}

constexpr unsigned kHostArityCap = 4096;

static std::uint8_t* host_arity_table() {
    static std::uint8_t table[kHostArityCap];
    static std::once_flag once;
    std::call_once(once, [] { std::memset(table, 0xFF, sizeof table); });
    return table;
}

extern "C" void aura_host_note_arity(std::uint32_t func_id, std::uint32_t nparams) {
    if (func_id == 0 || func_id >= kHostArityCap || nparams > 64)
        return;
    host_arity_table()[func_id] = static_cast<std::uint8_t>(nparams);
}

extern "C" int aura_host_arity(std::uint32_t func_id) {
    if (func_id == 0 || func_id >= kHostArityCap)
        return -1;
    const auto noted = host_arity_table()[func_id];
    return noted == 0xFF ? -1 : static_cast<int>(noted);
}

extern "C" void aura_host_note_dispatch(void) {
    g_dispatch.fetch_add(1, std::memory_order_relaxed);
}

extern "C" std::uint64_t aura_host_dispatch_count(void) {
    return g_dispatch.load(std::memory_order_relaxed);
}

extern "C" std::uint64_t aura_host_gc_scan_count(void) {
    return g_scans.load(std::memory_order_relaxed);
}

extern "C" int aura_host_write_and_compile(const char* c_src, const char* so_path) {
    if (c_src == nullptr || so_path == nullptr || so_path[0] == '\0')
        return 1;
    const AuraCcProbe& probe = aura_cc_probe();
    if (!probe.found || probe.argv.empty()) {
        std::fprintf(stderr, "%s\n", aura_cc_missing_message());
        return 1;
    }
    const std::string c_path = sibling_c_path(so_path);
    FILE* out = std::fopen(c_path.c_str(), "w");
    if (out == nullptr)
        return 1;
    const std::size_t nbytes = std::strlen(c_src);
    const bool wrote = std::fwrite(c_src, 1, nbytes, out) == nbytes;
    std::fclose(out);
    if (!wrote) {
        std::remove(c_path.c_str());
        return 1;
    }
    std::vector<std::string> argv = probe.argv;
    if (host_built_with_tsan())
        argv.emplace_back("-fsanitize=thread");
    argv.emplace_back("-shared");
    argv.emplace_back("-fPIC");
    argv.emplace_back("-o");
    argv.emplace_back(so_path);
    argv.push_back(c_path);
    argv.emplace_back("-ldl");
    const int rc = run_argv(argv);
    if (rc != 0) {
        std::remove(so_path);
        std::remove(c_path.c_str());
        return rc;
    }
    std::remove(c_path.c_str());
    if (::access(so_path, F_OK) != 0)
        return 1;
    return 0;
}
