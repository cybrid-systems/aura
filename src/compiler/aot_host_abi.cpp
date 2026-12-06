// Host-mode frame list, safepoint, and .so compile (#5561).

#include "compiler/aot_host_abi.h"

#include "compiler/cc_probe.h"

#include <array>
#include <atomic>
#include <cerrno>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <system_error>
#include <thread>
#include <vector>

#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#include "compiler/tw_plain_park.h" // Issue #5791: park across a compiler waitpid

namespace {

struct HostFrame {
    std::span<std::int64_t> slots;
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
        need += frame->slots.size();
    g_snapshot.reserve(need);
    for (const HostFrame* frame : g_frames) {
        for (const std::int64_t slot : frame->slots)
            g_snapshot.push_back(slot);
    }
}

void read_slots_locked() {
    std::uint64_t acc = 0;
    for (const HostFrame* frame : g_frames) {
        for (const std::int64_t slot : frame->slots)
            acc |= static_cast<std::uint64_t>(slot);
    }
    g_scan_sink.store(static_cast<std::int64_t>(acc), std::memory_order_relaxed);
}

void rewrite_slots_locked(void (*callback)(std::int64_t*, void*), void* userdata) {
    if (callback == nullptr) {
        read_slots_locked();
        return;
    }
    for (const HostFrame* frame : g_frames) {
        for (std::int64_t& slot : frame->slots)
            callback(&slot, userdata);
    }
}

void mark_my_safepoint(bool enabled) {
    for (HostFrame* frame : t_stack)
        frame->at_safepoint = enabled;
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
    {
        // Issue #5791: a compiler waitpid is not a safepoint.
        const aura::compiler::TwPlainPark park_5791;
        do {
            waited = ::waitpid(pid, &status, 0);
        } while (waited < 0 && errno == EINTR);
    }
    if (waited < 0)
        return 127;
    if (WIFEXITED(status))          // NOLINT(misc-include-cleaner): sys/wait.h macro
        return WEXITSTATUS(status); // NOLINT(misc-include-cleaner)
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

extern "C" void aura_host_bind_eval(void* evaluator) {
    if (t_eval_depth == 0)
        t_eval = evaluator;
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
    auto frame = std::make_unique<HostFrame>(
        HostFrame{std::span<std::int64_t>(slots, n), t_owner, std::this_thread::get_id(), false});
    {
        std::unique_lock lock(g_mu);
        g_cv.wait(lock, [] { return !g_cli_gc_active || i_am_collector_locked(); });
        g_frames.push_back(frame.get());
    }
    t_stack.push_back(frame.release());
}

extern "C" void aura_host_frame_pop(void) {
    if (t_stack.empty())
        return;
    const std::unique_ptr<HostFrame> frame = std::unique_ptr<HostFrame>(t_stack.back());
    t_stack.pop_back();
    {
        const std::scoped_lock lock(g_mu);
        for (auto it = g_frames.begin(); it != g_frames.end(); ++it) {
            if (*it == frame.get()) {
                g_frames.erase(it);
                break;
            }
        }
        g_cv.notify_all();
    }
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
        const std::scoped_lock lock(g_mu);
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
    const std::scoped_lock lock(g_mu);
    g_cli_gc_active = false;
    if (t_collecting > 0)
        --t_collecting;
    g_collector_token = nullptr;
    g_snapshot.clear();
    g_cv.notify_all();
}

extern "C" void aura_host_gc_for_each_snapshot(void (*callback)(std::int64_t, void*),
                                               void* userdata) {
    if (callback == nullptr)
        return;
    for (const std::int64_t bits : g_snapshot)
        callback(bits, userdata);
}

extern "C" void aura_host_gc_visit_slots(void (*callback)(std::int64_t*, void*), void* userdata) {
    if (t_collecting > 0) {
        const std::scoped_lock lock(g_mu);
        rewrite_slots_locked(callback, userdata);
        g_scans.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    std::unique_lock lock(g_mu);
    if (g_cli_gc_active) {
        if (callback == nullptr)
            read_slots_locked();
        g_scans.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    g_cli_gc_active = true;
    g_collector_tid = std::this_thread::get_id();
    g_collector_token = t_owner;
    ++t_collecting;
    g_cv.wait(lock, [] { return all_others_safe(); });
    rewrite_slots_locked(callback, userdata);
    g_scans.fetch_add(1, std::memory_order_relaxed);
    g_cli_gc_active = false;
    --t_collecting;
    g_collector_token = nullptr;
    g_cv.notify_all();
}

namespace {

constexpr unsigned kHostArityCap = 4096;

std::array<std::uint8_t, kHostArityCap>& host_arity_table() {
    static std::array<std::uint8_t, kHostArityCap> table{};
    static std::once_flag once;
    std::call_once(once, [] { table.fill(0xFF); });
    return table;
}

} // namespace

namespace {
std::atomic<bool> g_any_arity_noted{false};
} // namespace

extern "C" void aura_host_note_arity(std::uint32_t func_id, std::uint32_t nparams) {
    if (func_id == 0 || func_id >= kHostArityCap || nparams > 64)
        return;
    host_arity_table().at(func_id) = static_cast<std::uint8_t>(nparams);
    g_any_arity_noted.store(true, std::memory_order_release);
}

extern "C" bool aura_host_any_arity_noted(void) {
    return g_any_arity_noted.load(std::memory_order_acquire);
}

extern "C" int aura_host_arity(std::uint32_t func_id) {
    if (func_id == 0 || func_id >= kHostArityCap)
        return -1;
    const auto noted = host_arity_table().at(func_id);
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
    if (c_src == nullptr || so_path == nullptr || *so_path == '\0')
        return 1;
    const AuraCcProbe& probe = aura_cc_probe();
    if (!probe.found || probe.argv.empty()) {
        std::cerr << aura_cc_missing_message() << '\n';
        return 1;
    }
    const std::string c_path = sibling_c_path(so_path);
    const std::size_t nbytes = std::strlen(c_src);
    bool wrote = false;
    {
        std::ofstream out(c_path, std::ios::binary | std::ios::trunc);
        if (!out)
            return 1;
        out.write(c_src, static_cast<std::streamsize>(nbytes));
        out.close();
        wrote = static_cast<bool>(out);
    }
    if (!wrote) {
        std::error_code ignored;
        std::filesystem::remove(c_path, ignored);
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
    const int compile_rc = run_argv(argv);
    std::error_code ignored;
    if (compile_rc != 0) {
        std::filesystem::remove(so_path, ignored);
        std::filesystem::remove(c_path, ignored);
        return compile_rc;
    }
    std::filesystem::remove(c_path, ignored);
    if (::access(so_path, F_OK) != 0)
        return 1;
    return 0;
}
