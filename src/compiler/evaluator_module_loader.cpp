// evaluator_module_loader.cpp — P1-e: module path resolution, load, and GC
// aura.compiler.evaluator module partition.
module;
#include "core/scale_constants.hh"
#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <functional>
#include <thread>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#include "runtime_shared.h"
#include "core/allocator_reclaim.hh"
#include "lock_order_audit.h" // Issue #2354: Module rank
#include "primitives_detail.h"
#include "security_capabilities.h"
#include "core/ownership.hh"            // #4936 unique_c_ptr
#include "compiler/chunk_io.hh"         // #4936 std::array file chunks
#include "compiler/module_search.hh"    // #5258: shared require search path
#include "compiler/std_retired.hh"      // #5710: forwarded and removed std names
#include "compiler/package_caps.hh"     // #5700: package stamp and allow-native
#include "observability/aura_probes.hh" // Issue #5409: USDT require_eval probes
#include "core/boot_timing.hh"
#include "core/runtime_config.hh"
module aura.compiler.evaluator;
import std;
import aura.core.ast;
import aura.core.arena; // Issue #4386: moving_compact_feature_enabled
import aura.compiler.value;
import aura.diag;
import aura.parser.parser;
// Issue #4078: production expand deny must not eval the module body.
extern "C" int aura_hygiene_expand_deny_blocks_eval(void) noexcept;
extern "C" const char* aura_macro_hygiene_last_limit_reason_string(void) noexcept;
// Issue #5827: fiber identity (0 on a plain thread) and the fiber-aware
// wait a require-gate waiter uses to hand its worker back. The yield shim is
// weak so evaluator-only test binaries keep the sleep fallback.
extern "C" std::uint64_t aura_fiber_current_id() __attribute__((weak));
extern "C" void aura_fiber_yield_explicit_for_wait() noexcept __attribute__((weak));
namespace aura::compiler {
using types::EvalValue;
// Issue #918 Phase 1: explicit using-declarations (no `using namespace`).
using types::as_bool;
using types::as_cell_id;
using types::as_closure_id;
using types::as_error_idx;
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
// ── Module path resolution ──────────────────────────────────
// Issue #967: heap realpath/getcwd (no 4096 stack cap); skip empty AURA_PATH.
std::string Evaluator::resolve_module_path(const std::string& path) const {
    // Issue #5258: one search rule for the runtime and `aura lsp` — see
    // compiler/module_search.hh. Shipped std/ wins, then a locked package,
    // then the requiring file, CWD, AURA_PATH, and the executable's lib/.
    // A miss is "".
    return aura::module_search::resolve(path, module_base_dir()).value_or(std::string{});
}
// Issue #4918: the entry program's directory ("" when it has none).
static std::string entry_base_dir() {
    const auto entry = aura::diag::source_file_path(0);
    const auto slash = entry.rfind('/');
    if (slash == std::string::npos)
        return {};
    return slash == 0 ? std::string("/") : entry.substr(0, slash);
}
// Issue #4918: the directory "./x" resolves against right now.
std::string Evaluator::module_base_dir() const {
    if (!module_base_dirs_.empty())
        return module_base_dirs_.back();
    return entry_base_dir();
}
// Issue #4918: the paths resolve_module_path tries, for the miss message.
std::vector<std::string> Evaluator::module_search_candidates(const std::string& path) const {
    std::vector<std::string> out;
    auto add = [&](std::string p) {
        if (!p.ends_with(".aura"))
            p += ".aura";
        if (std::find(out.begin(), out.end(), p) == out.end())
            out.push_back(std::move(p));
    };
    if (!path.empty() && path[0] == '/') {
        add(path);
        return out;
    }
    std::string rel = path;
    while (rel.starts_with("./"))
        rel.erase(0, 2);
    if (path.starts_with("./") || path.starts_with("../")) {
        if (const auto base = module_base_dir(); !base.empty())
            add(base + "/" + rel);
    }
    if (const ::aura::core::unique_c_ptr<char> cwd{::getcwd(nullptr, 0)})
        add(std::string(cwd.get()) + "/" + rel);
    if (const char* env = ::aura::config::raw(::aura::config::Key::AURA_PATH)) {
        std::string_view ap(env);
        while (!ap.empty()) {
            const auto c = ap.find(':');
            const auto dir = ap.substr(0, c);
            if (!dir.empty())
                add(std::string(dir) + "/" + rel);
            if (c == std::string_view::npos)
                break;
            ap.remove_prefix(c + 1);
        }
    }
    return out;
}
void Evaluator::defer_std_host_prim(std::string name, PrimFn fn) {
    deferred_std_prims_.emplace_back(std::move(name), std::move(fn));
}
namespace {
    // Issue #5711: the std/bytes surface (evaluator_primitives_bytes.cpp).
    [[nodiscard]] bool is_bytes_prim_name(std::string_view name) noexcept {
        static constexpr std::array<std::string_view, 16> kNames{
            "make-bytes",        "bytes?",
            "bytes-length",      "bytes-ref",
            "bytes-set!",        "bytes-write-vector!",
            "bytes-read-vector", "bytes->f64vector",
            "bytes-slice",       "bytes-append",
            "bytes-copy!",       "bytes-compare",
            "bytes->list",       "string->bytes",
            "bytes->string",     "bytes=?"};
        return std::ranges::find(kNames, name) != kNames.end();
    }
} // namespace
types::EvalValue Evaluator::ensure_std_host_prims(std::string_view module_path) {
    using aura::compiler::security::kEffectExec;
    using aura::compiler::security::kEffectFfi;
    using aura::compiler::security::kEffectNetwork;
    using aura::compiler::security::kEffectRead;
    using aura::compiler::security::kEffectWrite;
    auto is_mod = [&](std::string_view mod) -> bool {
        const auto needle = std::string("/std/") + std::string(mod);
        if (module_path.find(needle) != std::string_view::npos)
            return true;
        const auto logical = std::string("std/") + std::string(mod);
        return module_path == logical || module_path.starts_with(logical + ".") ||
               module_path.starts_with(logical + "/");
    };
    std::uint32_t want = 0;
    std::uint16_t bits = 0;
    const char* op = "std-module";
    // Issue #3919: std/llm calls http-post (deferred host prim). Install
    // the same http-* mask as std/net when llm loads. Sandbox without a
    // network grant must still load llm (sanitize / templates / stats);
    // skip the install instead of failing the require — aura-llm-call
    // returns "no-http-post", not unbound.
    const bool llm_optional_http = is_mod("llm");
    if (is_mod("net") || is_mod("socket") || llm_optional_http) {
        want = 1u << 1;
        bits = kEffectNetwork;
        op = llm_optional_http ? "std/llm" : "std/net";
    } else if (is_mod("git") || module_path.find("/aura-git/git") != std::string_view::npos ||
               module_path == "aura-git/git" || module_path.starts_with("aura-git/git.")) {
        // Issue #5709: aura-git/git (and the std/git forwarder to it) gets
        // git-jail + git-native, the policy half that stays in aura.
        want = 1u << 2;
        bits = static_cast<std::uint16_t>(kEffectExec | kEffectWrite);
        op = "std/git";
    } else if (is_mod("process")) {
        want = 1u << 3;
        bits = kEffectExec;
        op = "std/process";
    } else if (is_mod("io") || is_mod("fs")) {
        want = 1u << 0;
        bits = static_cast<std::uint16_t>(kEffectRead | kEffectWrite);
        op = "std/io";
    } else if (is_mod("bytes")) {
        // Issue #5711: the bytes type. No effect: a bytes value is plain
        // memory the runtime owns (never a foreign pointer).
        want = 1u << 5;
        op = "std/bytes";
    } else if (is_mod("crypto")) {
        // Issue #5701: hashes / MACs / KDFs / ed25519 verify / CSPRNG. No
        // effect: pure computation plus getrandom(2).
        want = 1u << 6;
        op = "std/crypto";
    } else if (is_mod("ffi")) {
        want = 1u << 4;
        bits = kEffectFfi;
        op = "std/ffi";
    } else {
        return types::make_void();
    }
    // Issue #4919: requiring a std module needs no effect. The effect is
    // checked when a host prim that has it is CALLED, so a program that
    // only uses file-exists? / path-join loads std/fs under the default
    // sandbox, and a denied (file-copy ...) is one "effect-denied … hint:"
    // at that call instead of a module-load-failed cascade. std/ffi keeps
    // its load-time fence as well (#3176 / #3725 contract: a sandbox with
    // no ffi grant does not get the c-* surface at all).
    // Issue #3919: std/llm without a network grant still loads and skips
    // the http-* install (aura-llm-call answers "no-http-post").
    if (llm_optional_http && (sandbox_mode() || effect_sandbox_mode() != 0) &&
        !require_effect(bits, op))
        return types::make_void();
    if (want == (1u << 4) && (sandbox_mode() || effect_sandbox_mode() != 0)) {
        if (!require_effect(bits, op)) {
            return make_refusal_error(
                aura::compiler::security::format_deny_reason(bits, capability_tenant_id(), op));
        }
    }
    if ((std_host_prims_mask_.load(std::memory_order_acquire) & want) != 0)
        return types::make_void();
    const std::scoped_lock host_prims_lock(std_host_prims_mtx_);
    if ((std_host_prims_mask_.load(std::memory_order_relaxed) & want) != 0)
        return types::make_void();
    auto add = prim_registrar();
    for (auto& [name, fn] : deferred_std_prims_) {
        bool match = false;
        if (want == (1u << 1))
            match = name.starts_with("tcp-") || name.starts_with("http-") || name == "wait-fd" ||
                    name.starts_with("webhook:");
        else if (want == (1u << 2))
            match = name.starts_with("git-");
        else if (want == (1u << 3))
            match = name == "shell" || name.starts_with("command-") || name.starts_with("sys-") ||
                    name.starts_with("get-environment-");
        else if (want == (1u << 0))
            match = name.starts_with("file-") || name == "directory-list" ||
                    name.starts_with("string-builder:");
        else if (want == (1u << 5))
            match = is_bytes_prim_name(name);
        else if (want == (1u << 6))
            match = name.starts_with("crypto:");
        else if (want == (1u << 4))
            // Issue #5699: ext:load / ext:func / ext:registered? share this fence.
            // Issue #5961: f64vector->c-view! is the c-view write sibling.
            match =
                name.starts_with("c-") || name.starts_with("ext:") || name == "f64vector->c-view!";
        // Issue #4919: the call-time check is the dispatch choke —
        // infer_required_effects_from_name stamps tcp-/http- (network),
        // git-/sys- (write|exec), shell/command- (exec), file-copy/delete
        // (write) at add(); require_effect runs on every call. Do not add
        // a second body check (single-use grants would be consumed twice).
        if (match)
            add(name, fn);
    }
    std_host_prims_mask_.fetch_or(want, std::memory_order_release);
    return types::make_void();
}
// Issue #2653 / #2649 H10: refuse paths that cannot be legitimate module
// names (empty, NULs, control chars, whitespace free-text, env numbers).
// Under heap corruption / UAF the "path" may be a dangling view into a
// freed pad or prompt; fail closed before resolve so we never treat free
// text as a module path. Display is truncated to keep stderr usable.
//
// Legitimate Aura module paths look like: "std/list", "aether-min",
// "aether-propose", "foo/bar.aura" — never spaces, never pure digits,
// never multi-line LLM system prompts.
[[nodiscard]] static bool is_plausible_module_path(std::string_view path) noexcept {
    if (path.empty() || path.size() > ::aura::scale::kOneK)
        return false;
    bool has_alnum = false;
    for (unsigned char c : path) {
        if (c == 0 || c < ::aura::scale::kMask20 || c == 0x7f)
            return false; // NUL / control / DEL (multi-line pads)
        // Issue #2653: module paths never contain whitespace. Refusing any
        // space/tab catches short LLM fragments ("ion; reply w") and full
        // denseness system prompts that previously slipped the >64 rule
        // and polluted "cannot resolve '…'" logs.
        if (c == ' ' || c == '\t')
            return false;
        if ((c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z'))
            has_alnum = true;
    }
    // Pure decimal (e.g. "16384" from AETHER_LLM_CONTEXT_CHARS) is never a module.
    bool all_digit = true;
    for (unsigned char c : path) {
        if (c < '0' || c > '9') {
            all_digit = false;
            break;
        }
    }
    if (all_digit)
        return false;
    // "==" / pure punctuation fragments from pad corruption — not a module.
    if (!has_alnum)
        return false;
    return true;
}
[[nodiscard]] static std::string_view truncate_path_for_log(std::string_view path) noexcept {
    constexpr std::size_t kMax = 96;
    return path.size() <= kMax ? path : path.substr(0, kMax);
}
// Issue #4264: adopt-if-held workspace locking for module loads reachable
// from (eval-current). Soft serve-async set-code + eval-current walks the
// workspace flat under Evaluator::WorkspaceUniqueIfNeeded (unique workspace
// hold, lock_order::Level::Workspace depth-stamped per #4128). A (require
// ...) inside that set-code'd source re-enters load_module_file on the SAME
// thread, whose critical sections took fresh unique_lock(workspace_mtx_) —
// std::shared_mutex is non-recursive, so the re-lock returned EDEADLK
// ("Resource deadlock avoided") and the serve exec surfaced "exec
// exception: Resource deadlock avoided" while the same source oneshot
// required cleanly. When THIS thread already holds the workspace exclusive
// (lock_order::is_held(Level::Workspace)), no other thread can be inside
// these critical sections, so same-thread loading_stack_ mutation is safe
// without re-locking; adopt the hold instead (the #4128 adopt shape).
struct WorkspaceAdoptIfNeeded {
    std::unique_lock<std::shared_mutex> lock_;
    bool owned_ = false;
    explicit WorkspaceAdoptIfNeeded(std::shared_mutex& mtx) noexcept {
        if (!lock_order::is_held(lock_order::Level::Workspace)) {
            lock_order::on_acquire(lock_order::Level::Workspace);
            lock_ = std::unique_lock<std::shared_mutex>(mtx);
            owned_ = true;
        }
    }
    ~WorkspaceAdoptIfNeeded() {
        if (owned_) {
            lock_.unlock();
            lock_order::on_release(lock_order::Level::Workspace);
        }
    }
    WorkspaceAdoptIfNeeded(const WorkspaceAdoptIfNeeded&) = delete;
    WorkspaceAdoptIfNeeded& operator=(const WorkspaceAdoptIfNeeded&) = delete;
};
namespace {
    // Issue #4414: open of a path that already passed check_tenant_host_path.
    // O_NOFOLLOW fails the final component (ELOOP) so a swapped symlink is
    // not read. OpenFailed covers the old ::stat miss; ReadFailed covers the
    // old ifstream miss. An empty regular file is Ok with an empty string.
    enum class NofollowRead { Ok, OpenFailed, ReadFailed };
    [[nodiscard]] NofollowRead read_regular_nofollow(Evaluator& ev, const std::string& path,
                                                     std::string& out, std::string_view op) {
        out.clear();
        const int fd = ev.host_path_policy_active()
                           ? ev.open_tenant_host_fd(path, O_RDONLY | O_CLOEXEC, 0, op)
                           : ::open(path.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
        if (fd < 0)
            return NofollowRead::OpenFailed;
        struct stat st{};
        if (::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
            ::close(fd);
            return NofollowRead::OpenFailed;
        }
        if (!aura::compiler::io::append_fd(fd, out)) {
            ::close(fd);
            return NofollowRead::ReadFailed;
        }
        ::close(fd);
        return NofollowRead::Ok;
    }
} // namespace
// ── Load module file, return module object ────────────────
namespace {
    // Issue #4876: same mapping as evaluator_eval_flat.cpp — the capability
    // deny is a policy refusal with actionable text, not an internal error.
    [[nodiscard]] aura::diag::Diagnostic macro_limit_diag(const char* why,
                                                          std::string_view fallback) {
        // Issue #5241: keyed on the sentinel reason code, not the text.
        const bool deny = why != nullptr && std::string_view(why) == "capability-deny";
        const auto k =
            deny ? aura::diag::ErrorKind::EffectDenied : aura::diag::ErrorKind::InternalError;
        return aura::diag::Diagnostic{
            k, aura::compiler::security::macro_limit_user_reason(why, fallback)};
    }
} // namespace
void Evaluator::erase_loading_module(const std::string& resolved) {
    WorkspaceAdoptIfNeeded wlock_adopt(workspace_mtx_);
    loading_stack_.erase(resolved);
}
// Issue #5827: (require ...) evaluates the import form through the shared
// temp_arena_ and injects exports into shared tables. Two sibling fibers
// requiring the same module concurrently raced those paths: the arena's COW
// column saw a torn size (ASan: multi-terabyte resize) and the module could
// be half-published (unbound names, garbled <sym:N>). Serialize the whole
// require body. The owner is the fiber (plain threads get a high-bit id);
// a nested require from the same body re-enters by depth.
std::uint64_t Evaluator::require_owner() const noexcept {
    const std::uint64_t fid =
        (aura_fiber_current_id != nullptr) ? aura_fiber_current_id() : std::uint64_t{0};
    if (fid != 0)
        return fid;
    return static_cast<std::uint64_t>(std::hash<std::thread::id>{}(std::this_thread::get_id())) |
           (1ull << ::aura::scale::kSixtyThree);
}
void Evaluator::enter_require_gate() {
    const std::uint64_t me = require_owner();
    for (;;) {
        {
            std::scoped_lock<std::mutex> lk(require_gate_mtx_);
            if (require_gate_owner_ == 0 || require_gate_owner_ == me) {
                require_gate_owner_ = me;
                ++require_gate_depth_;
                return;
            }
        }
        wait_for_require_gate();
    }
}
void Evaluator::leave_require_gate() noexcept {
    std::scoped_lock<std::mutex> lk(require_gate_mtx_);
    if (require_gate_depth_ != 0 && --require_gate_depth_ == 0)
        require_gate_owner_ = 0;
}
void Evaluator::wait_for_require_gate() {
    if (aura_fiber_yield_explicit_for_wait != nullptr) {
        aura_fiber_yield_explicit_for_wait();
        return;
    }
    std::this_thread::sleep_for(std::chrono::microseconds(::aura::scale::kTwoHundred));
}
types::EvalValue Evaluator::fail_unresolved_module(const std::string& path, bool host_policy,
                                                   const std::string& gated) {
    const auto shown = truncate_path_for_log(path);
    last_module_load_failure_ = std::string("cannot resolve '") + std::string(shown) + "'";
    // Issue #5814: a forward whose removed_in has been reached is gone. The
    // error names the package (or the std module it merged into) and the
    // migrate command. Issue #5710: a name that already has no forward says
    // where it went, until that row's own removed_in.
    const auto* leaving = aura::module_search::std_leaving(path);
    const auto* retired = aura::module_search::std_retired(path);
    if (leaving != nullptr && aura::module_search::std_forward_expired(leaving->removed_in)) {
        last_module_load_failure_ += std::format(
            ": std/{} left the standard library for the {} package (forward removed in {}); "
            "aura --migrate-std",
            leaving->stem, leaving->package, leaving->removed_in);
    } else if (retired != nullptr &&
               aura::module_search::std_forward_expired(retired->removed_in)) {
        if (!retired->forward.empty()) {
            last_module_load_failure_ += std::format(
                ": std/{} was removed from the standard library in {} (merged into std/{}); "
                "aura --migrate-std",
                retired->stem, retired->removed_in, retired->forward);
        } else {
            last_module_load_failure_ += std::format(
                ": std/{} was removed from the standard library in {}; use {}; aura --migrate-std",
                retired->stem, retired->removed_in, retired->hint);
        }
    } else if (retired != nullptr && retired->forward.empty()) {
        last_module_load_failure_ +=
            std::format(": std/{} was removed from the standard library (#5710); use {}",
                        retired->stem, retired->hint);
    }
    // Issue #4918: say where we looked.
    if (!host_policy) {
        const auto searched = module_search_candidates(gated);
        if (!searched.empty()) {
            last_module_load_failure_ += " (searched: ";
            for (std::size_t i = 0; i < searched.size() && i < 6; ++i) {
                if (i != 0)
                    last_module_load_failure_ += ", ";
                last_module_load_failure_ += searched[i];
            }
            if (searched.size() > 6)
                last_module_load_failure_ += ", …";
            last_module_load_failure_ += ")";
        }
    }
    // Issue #4460: file mode reports this once, on the require form.
    // Other callers keep the operator log and the void return.
    if (!require_failure_is_diagnostic_) {
        std::println(std::cerr, "load_module_file: cannot resolve '{}'", shown);
    }
    return types::make_void();
}
types::EvalValue Evaluator::fail_module_parse(const std::string& resolved,
                                              std::string_view parse_error) {
    erase_loading_module(resolved);
    last_module_load_failure_ = "parse error for " + resolved;
    if (!parse_error.empty()) {
        last_module_load_failure_ += ": ";
        last_module_load_failure_ += parse_error;
    }
    // Issue #4460: file mode reports this once, on the require form.
    if (!require_failure_is_diagnostic_) {
        std::println(std::cerr, "load_module_file: parse error for {}", resolved);
        if (!parse_error.empty())
            std::println(std::cerr, "  {}", parse_error);
    }
    // Free the partial allocation — module was never inserted into cache.
    arena_group_->reset_module(resolved);
    return types::make_void();
}
types::EvalValue Evaluator::fail_module_load(const std::string& resolved, const std::string& why) {
    // Issue #5198: this load's env is about to be freed. Drop overwrite
    // tracking so a recycled address cannot warn against a dead module.
    forget_import_bind_origin(require_inject_env_);
    // Issue #4460: file mode surfaces why on the require diagnostic.
    // The fail-closed reset below is unchanged (#2570).
    if (!require_failure_is_diagnostic_)
        std::println(std::cerr, "load_module_file: eval failed for {}: {}", resolved, why);
    // Issue #5197: do not clear current_export_set_ here. The caller's
    // ExportSetFrame drops this module's set and restores the parent's.
    // Clearing the shared set used to erase names the parent recorded
    // before this nested require.
    erase_loading_module(resolved);
    aura::diag::unbind_source_file_flats(resolved); // Issue #4916
    arena_group_->reset_module(resolved);
    // First-class error so (require)/(import) can signal failure
    // (void was indistinguishable from empty success in some paths).
    // #5241: a module that could not load is ModuleError at creation, so
    // serve and the file face name the same category.
    return make_typed_error(std::string("module-load-failed: ") + resolved + ": " + why,
                            aura::diag::ErrorKind::ModuleError);
}
std::optional<std::string> Evaluator::apply_module_export_filter(Env* mod_env) {
    if (!(current_export_set_ && !current_export_set_->empty()))
        return std::nullopt;
    // Issue #2570: exports that are bound to void cells are the
    // partial-letrec failure mode (define pre-allocated, body never
    // filled after mid-body abort). Fail the load rather than publish
    // those names. Missing export names (declared but never defined)
    // are filtered out below — some std modules historically export
    // names that live as primitives only; do not hard-fail those.
    // Issue #5197: defmacro exports (delay, test-suite, case-lambda) and
    // the parser special form parameterize are not value bindings.
    // macros_ is evaluator-wide, so a missing binding is not proof the
    // name was never defined. Keep skipping those names.
    //
    // Exception: `(define ceil ceil)` under multi-define letrec used
    // to re-bind the pre-allocated void cell to itself (RHS shadowed
    // the primitive). Variable lookup now falls through void→prim, but
    // if a cell is still void and a same-named primitive exists, fill
    // the cell so the export is usable (std/math floor/ceil/sin/…).
    for (const auto& exp : *current_export_set_) {
        auto bound = mod_env->lookup_binding(exp);
        if (!bound)
            continue;
        types::EvalValue actual = *bound;
        std::optional<std::size_t> cell_idx;
        if (types::is_cell(actual)) {
            auto ci = types::as_cell_id(actual);
            if (ci >= cells_.size())
                return std::string("export '" + exp + "' has invalid cell");
            cell_idx = ci;
            actual = cells_.load_slot(CellSlotId::from_size(ci));
        }
        if (types::is_void(actual)) {
            auto slot = primitives_.slot_for_name(exp);
            if (slot != std::numeric_limits<std::size_t>::max()) {
                auto prim = types::make_primitive(slot);
                if (cell_idx)
                    (void)cells_.store_slot(CellSlotId::from_size(*cell_idx), prim);
                continue;
            }
            return std::string("export '" + exp +
                               "' is unbound (void); define may have failed or been skipped");
        }
    }
    // Issue #4350: filter through replace_string_bindings so the name
    // index is rebuilt — Env::lookup treats binding_index_ as
    // authoritative, and an in-place erase shifts every later slot.
    std::vector<std::pair<std::string, EvalValue>> kept;
    std::unordered_set<std::string> seen_kept;
    kept.reserve(mod_env->bindings().size() + current_export_set_->size());
    for (const auto& b : std::as_const(*mod_env).bindings()) {
        if (current_export_set_->count(b.first)) {
            kept.push_back(b);
            seen_kept.insert(b.first);
        }
    }
    // Issue #6101: 显式 (export ...) 中若包含从 require 视图 re-export 的名字，
    // 从 export_views_ 物化到模块导出列表，随后清空 export_views_ 阻断未导出项泄漏。
    if (mod_env->has_export_views()) {
        for (const auto& exp : *current_export_set_) {
            if (seen_kept.contains(exp))
                continue;
            if (auto v = mod_env->lookup_export_views(exp)) {
                kept.emplace_back(exp, *v);
                seen_kept.insert(exp);
            }
        }
        mod_env->clear_export_views();
    }
    mod_env->replace_string_bindings(kept);
    export_listed_envs_.insert(mod_env); // Issue #5822
    // Issue #5197: leave the names in the innermost set. The load frame
    // discards that set on return and restores the parent. Clearing here
    // would wipe the parent if this ran outside the frame.
    return std::nullopt;
}
void Evaluator::ingest_loaded_module_type_sigs(const std::string& resolved, Env* mod_env) {
    // 10c. 自动加载 .aura-type 类型签名文件
    // 检查 {module}.aura 同目录下是否有 {module}.aura-type 文件
    // Issue #4414: this sibling is a second host open. The .aura fence
    // does not cover it. Deny → zero read; do not ingest the target.
    auto type_sig_path = resolved;
    if (type_sig_path.size() > 5) {
        auto dot = type_sig_path.rfind('.');
        if (dot != std::string::npos)
            type_sig_path = type_sig_path.substr(0, dot) + ".aura-type";
    }
    std::string type_gated;
    if (check_tenant_host_path(type_sig_path, type_gated, "load-module")) {
        std::string sig_text;
        if (read_regular_nofollow(*this, type_gated, sig_text, "load-module") == NofollowRead::Ok) {
            std::istringstream tf(sig_text);
            std::string line;
            bool first_line = true;
            while (std::getline(tf, line)) {
                while (!line.empty() && (line.back() == '\r' || line.back() == ' '))
                    line.pop_back();
                if (line.empty())
                    continue;
                if (line.starts_with(";;")) {
                    if (first_line && line.starts_with(";; aura-type-format ")) {
                        const auto ver = line.size() > ::aura::scale::kTwenty
                                             ? line.substr(::aura::scale::kTwenty)
                                             : std::string();
                        if (ver != "2") {
                            std::println(std::cerr,
                                         "aura: unsupported .aura-type format '{}' in '{}' "
                                         "(reading v1/v2 syntax)",
                                         ver, resolved);
                        }
                    }
                    first_line = false;
                    continue;
                }
                first_line = false;
                // Issue #5945: v2 lines are `name: <type-expr>` (e.g.
                // `f: (-> Int Int)` or `xs: (List Int)`). v1 lines keep
                // `name: param1 param2 -> ret` and are still accepted.
                auto colon = line.find(':');
                if (colon == std::string::npos)
                    continue;
                auto name = line.substr(0, colon);
                name.erase(name.find_last_not_of(" \t") + 1);
                auto rest = line.substr(colon + 1);
                rest.erase(0, rest.find_first_not_of(" \t"));
                rest.erase(rest.find_last_not_of(" \t") + 1);
                if (name.empty() || rest.empty())
                    continue;
                if (rest.starts_with("(") || rest.find("->") == std::string::npos) {
                    declared_type_sigs_[name] = {
                        .type_str = rest, .module_file = resolved, .resolved = false};
                    continue;
                }
                // v1: last ':' before the arrow (namespaced names have ':').
                auto arrow = rest.find("->");
                if (arrow == std::string::npos)
                    continue;
                auto params_str = rest.substr(0, arrow);
                params_str.erase(0, params_str.find_first_not_of(" \t"));
                params_str.erase(params_str.find_last_not_of(" \t") + 1);
                auto ret_str = rest.substr(arrow + 2);
                ret_str.erase(0, ret_str.find_first_not_of(" \t"));
                ret_str.erase(ret_str.find_last_not_of(" \t") + 1);
                if (!ret_str.empty()) {
                    declared_type_sigs_[name] = {.type_str = params_str + "|" + ret_str,
                                                 .module_file = resolved,
                                                 .resolved = false};
                }
            }
        }
    }
    // 10d. 为没有 .aura-type 签名的导出函数注册 Any 级签名
    // 这样 typecheck-current 至少知道这些函数存在，不会报 unbound variable。
    // 如果有 .aura-type 签名，优先使用（已在 10c 中注册）。
    for (auto& [fname, fval] : mod_env->bindings()) {
        if (declared_type_sigs_.find(fname) != declared_type_sigs_.end())
            continue; // 已有 .aura-type 签名
        // Module bindings are stored as cells (define creates mutable cells).
        // Unwrap cell to get the actual closure value.
        types::EvalValue actual = fval;
        if (types::is_cell(actual)) {
            auto cid = types::as_cell_id(actual);
            if (cid < cells_.size())
                actual = cells_.load_slot(CellSlotId::from_size(cid));
        }
        if (types::is_closure(actual)) {
            auto cid = types::as_closure_id(actual);
            std::string param_str;
            auto& cl_sh = closures_shards_[closures_shard_index(cid)];
            auto cit = cl_sh.map.find(cid);
            if (cit != cl_sh.map.end() && !cit->second.params.empty()) {
                for (std::size_t pi = 0; pi < cit->second.params.size(); ++pi) {
                    if (pi > 0)
                        param_str += " ";
                    param_str += "Any";
                }
                // Issue #2578 / Aether H6: dotted-rest closures (a b . rest)
                // — mark with trailing "..." so inject_type_sigs sets
                // FuncType.variadic (min arity = n-1).
                if (cit->second.dotted)
                    param_str += " ...";
                param_str += " ";
            }
            declared_type_sigs_[fname] = {
                .type_str = param_str + "|Any", .module_file = resolved, .resolved = false};
        }
    }
}
Env* Evaluator::create_loaded_module_env(ast::ASTArena& mod_arena, ast::StringPool* pool_ptr) {
    Env* mod_env = nullptr;
    // Issue #4070: &mod_env dies at return. require_inject_env_ is the
    // lasting slot (register_known). EXEMPT the stack cover.
    mod_env = mod_arena.create_with_cover<Env>(nullptr, "stack-cover-dies-at-return", &top_);
    mod_env->set_primitives(&primitives_);
    // Issue #2766: attach the module StringPool so Env::bind dual-writes
    // bindings_ + bindings_symid_ during (require …) inject and define.
    // Without pool, require-only string binds leave bindings_symid_ short;
    // later set_pool+define (letrec multi-define) or materialize dual-path
    // hard-fail empties capture env → unbound private free-vars (*cell*).
    mod_env->set_pool(pool_ptr);
    // Explicit owner: Env(&top_) copies top_.owner_, but some call sites
    // later re-parent or default-construct Envs that lose it. Primitive
    // dispatch uses owner()->invoke_prim_with_telemetry; null owner is a
    // SIGSEGV (bump_primitive_call_count si_addr≈0x730) after require.
    mod_env->set_owner(this);
    // Issue #232 follow-up: register the module env in env_frames_ so
    // closures captured during module eval (e.g., the lambda in
    // `(define (f x) ...)`) can walk the parent chain via SoA when
    // materialize_call_env creates a fresh env for the call. Without
    // this, the closure body can't see bindings from the surrounding
    // scope (e.g., from a nested `(require "other-module" all:)`).
    //
    // Pass top_.parent_id() (the env_id of top_'s frame, which is
    // the root frame index) as the explicit parent. This makes the
    // new frame's parent_id_ point to top_'s frame so the SoA walk
    // can find top_'s bindings (which is where the require primitive
    // injects the required module's exports).
    EnvId top_id = top_.parent_id();
    if (top_id == NULL_ENV_ID)
        top_id = 0; // top_ is at index 0
    EnvId mod_id = alloc_env_frame_from_env(*mod_env, top_id);
    const_cast<Env*>(mod_env)->set_parent_id(mod_id);
    return mod_env;
}
// Issue #5195: macros a lib/std module defines at load time are shipped
// with the runtime, so their expansion is not code self-evolution. The
// resolved path is canonical (realpath), so this is the stdlib directory.
[[nodiscard]] static bool is_stdlib_module_path(std::string_view resolved) noexcept {
    return resolved.find("/lib/std/") != std::string_view::npos;
}
// Issue #5710: one stderr line per forwarded std name per process. The
// require still succeeds; it loads the module named in kStdRetired.
// Issue #5814: AURA_STD_LEAVING=deny returns the error text instead, and the
// caller fails the require. An expired forward never reaches here.
static std::optional<std::string> warn_std_forwarded(const std::string& spec) {
    const auto* retired = aura::module_search::std_retired(spec);
    if (retired == nullptr || retired->forward.empty())
        return std::nullopt;
    if (aura::module_search::std_forward_expired(retired->removed_in))
        return std::nullopt;
    static std::mutex seen_mu;
    static std::unordered_set<std::string_view> seen;
    bool first = false;
    {
        std::scoped_lock lock(seen_mu);
        first = seen.emplace(retired->stem).second;
    }
    if (aura::module_search::std_leaving_denied()) {
        return std::format("error: std/{} was merged into std/{} (#5710); use {}", retired->stem,
                           retired->forward, retired->hint);
    }
    if (!first)
        return std::nullopt;
    std::println(std::cerr, "warning: std/{} was merged into std/{} (#5710); use {}", retired->stem,
                 retired->forward, retired->hint);
    return std::nullopt;
}
// Issue #5693: modules leaving std for a package. The table is
// docs/stdlib/layering.md and the list is kStdLeaving in std_retired.hh.
// One warning per stem per process, keyed on the require spec, so a module
// that already moved to lib/contrib (#5707) still names its package.
// `moved` selects the rows: a moved module warns right after resolve, since
// the package's own relative requires may have cached the same file under
// its new name; a module still in lib/std warns once its file is read.
// Delete, tools, and core-sink modules are absent.
// Issue #5814: deny mode returns the same sentence as an error.
static std::optional<std::string> warn_std_package_departure(const std::string& spec, bool moved) {
    const auto* hit = aura::module_search::std_leaving(spec);
    if (hit == nullptr || hit->moved != moved)
        return std::nullopt;
    if (aura::module_search::std_forward_expired(hit->removed_in))
        return std::nullopt;
    static std::mutex seen_mu;
    static std::unordered_set<std::string_view> seen;
    bool first = false;
    {
        std::scoped_lock lock(seen_mu);
        first = seen.emplace(hit->stem).second;
    }
    if (aura::module_search::std_leaving_denied()) {
        return std::format("error: std/{} is leaving the standard library for the {} package ({})",
                           hit->stem, hit->package, hit->issue);
    }
    if (!first)
        return std::nullopt;
    std::println(std::cerr,
                 "warning: std/{} is leaving the standard library for the {} package ({})",
                 hit->stem, hit->package, hit->issue);
    return std::nullopt;
}
types::EvalValue Evaluator::load_module_file(const std::string& path) {
    ::aura::observability::SdtRequireEval sdt_require;
    // Issue #5374: phase timing for the module load. A top-level require
    // is hoisted before the first user form, so an in-program clock
    // (monotonic-ms) can never see it — the cost only shows up as "the
    // process printed nothing for seconds". AURA_MOD_TIMING=1 prints one
    // line per module with the phase split.
    const bool mod_timing = ::aura::boot_timing::enabled();
    const auto mt_t0 = std::chrono::steady_clock::now();
    ::aura::boot_timing::ModuleScope mod_timing_scope(mod_timing, path);
    // Issue #5197: record this module's exports in a fresh set. The
    // parent's in-flight set is saved and restored on every return
    // (success, fail_module_load, cache hit, refuse). A fresh set is
    // "no leftover names from the previous module". The pop is "do not
    // erase the parent's in-flight exports". Those are not one clear().
    struct ExportSetFrame {
        Evaluator& ev;
        explicit ExportSetFrame(Evaluator& e)
            : ev(e) {
            auto fresh = std::make_unique<std::unordered_set<std::string>>();
            ev.export_set_stack_.push_back(std::move(ev.current_export_set_));
            ev.current_export_set_ = std::move(fresh);
        }
        ~ExportSetFrame() noexcept {
            if (ev.export_set_stack_.empty())
                return;
            ev.current_export_set_ = std::move(ev.export_set_stack_.back());
            ev.export_set_stack_.pop_back();
        }
        ExportSetFrame(const ExportSetFrame&) = delete;
        ExportSetFrame& operator=(const ExportSetFrame&) = delete;
        ExportSetFrame(ExportSetFrame&&) = delete;
        ExportSetFrame& operator=(ExportSetFrame&&) = delete;
    } export_set_frame(*this);
    // Issue #4460: this load's reason replaces any previous one.
    last_module_load_failure_.clear();
    // Issue #3266: validate before lock (string predicate; no shared
    // state). Refuse path does not take compact_env_frames_lock_
    // (zero extra). Issue #2653 H10 fail-closed. Issue #1401: lock
    // only for env/closure insertion vs compact_env_frames.
    if (!is_plausible_module_path(path)) {
        const auto shown = truncate_path_for_log(path);
        if (path.empty())
            std::println(std::cerr, "load_module_file: refuse empty path");
        else if (path.size() > shown.size())
            std::println(std::cerr, "load_module_file: refuse non-module path '{}…' (len={})",
                         shown, path.size());
        else
            std::println(std::cerr, "load_module_file: refuse non-module path '{}'", shown);
        return types::make_void();
    }
    // Issue #4399: tenant host-path before any read or eval. Deny is void.
    std::string gated;
    if (!check_tenant_host_path(path, gated, "load-module"))
        return types::make_void();
    std::scoped_lock interlock(compact_env_frames_lock_);
    // Issue #3457-fix: string_intern_by_sym_ / keyword_intern_by_sym_ are
    // keyed by POOL-LOCAL SymIds. Each module load swaps in its own pool
    // (own SymId space), so entries cached under another module's pool
    // poison later lookups (observed: (require std/list) inside a module
    // resolved as the CURRENT module's name -> circular dependency ->
    // module-load-failed). eval_flat also rebinds on `p` change; this
    // RAII still fences the load-module window (parse / require before
    // the TCO loop). The tables are caches: clearing at module-eval
    // entry/exit is always correct and keeps #3457's dense SymId probe
    // hot within a single module's eval.
    struct SymInternPoolReset {
        Evaluator& ev;
        explicit SymInternPoolReset(Evaluator& e) noexcept
            : ev(e) {
            ev.clear_sym_intern();
        }
        ~SymInternPoolReset() noexcept { ev.clear_sym_intern(); }
        SymInternPoolReset(const SymInternPoolReset&) = delete;
        SymInternPoolReset& operator=(const SymInternPoolReset&) = delete;
        SymInternPoolReset(SymInternPoolReset&&) = delete;
        SymInternPoolReset& operator=(SymInternPoolReset&&) = delete;
    } sym_intern_pool_reset(*this);
    // 1. Resolve path. Active policy already produced the only path
    // the rest of this load may touch (Issue #4399).
    // Issue #4936: read the policy once; `gated` is handed over only on the
    // policy path, and the not-found branch below must take the same path.
    const bool host_policy = host_path_policy_active();
    std::string resolved;
    if (host_policy)
        resolved.swap(gated);
    else
        resolved = resolve_module_path(gated);
    if (resolved.empty())
        return fail_unresolved_module(path, host_policy, gated);
    mod_timing_scope.set_resolved_path(resolved);
    // #5710: a forwarded std name warns on every first use, cache hit or not.
    // #5814: deny mode fails the require before the module is evaluated.
    const auto stop_if_denied = [&](std::optional<std::string> denied) -> bool {
        if (!denied)
            return false;
        last_module_load_failure_ = std::move(*denied);
        if (!require_failure_is_diagnostic_)
            std::println(std::cerr, "{}", last_module_load_failure_);
        return true;
    };
    if (stop_if_denied(warn_std_forwarded(path)) ||
        stop_if_denied(warn_std_package_departure(path, /*moved=*/true)))
        return types::make_void();
    // Issue #3174 / #3176: install deferred host prims
    // (git/tcp/http/shell/sys/file-*/c-*) before evaluating the std module.
    // Sandbox without grant → error.
    {
        const auto gate = ensure_std_host_prims(resolved);
        if (types::is_error(gate))
            return gate;
    }
    // 2. Check cache
    auto cache_it = module_cache_.find(resolved);
    if (cache_it != module_cache_.end()) {
        return types::make_module(cache_it->second);
    }
    // 3. Circular dependency detection (Issue #1132: under workspace_mtx_
    // so concurrent load_module_file calls cannot race the set).
    {
        WorkspaceAdoptIfNeeded wlock_adopt(workspace_mtx_);
        if (loading_stack_.count(resolved)) {
            // Issue #1488 / #1692: do NOT string_heap_.push_back(
            // "circular dependency: " + resolved) — return is make_void()
            // and the index was never consumed (dead heap pollution).
            // Surface only via stderr for operators/debug.
            std::println(std::cerr, "load_module_file: circular dependency: '{}'", resolved);
            return types::make_void();
        }
        loading_stack_.insert(resolved);
    }
    // Issue #3266: lock released for file I/O on purpose (do not hold
    // workspace_mtx_ across the module open). Concurrent load of the same
    // path may see loading_stack_ and report circular-dep while this
    // thread is in I/O; module_cache_ is populated before erase below
    // so a late arriver can hit cache after we finish.
    // 4. Read file. Issue #4414: O_NOFOLLOW on the checked path. A
    // final-component symlink fails the open (zero read of the target).
    // Issue #4264: open, read, and empty each adopt the held exclusive
    // before erasing loading_stack_ (the three pre-merge failure returns).
    std::string content;
    const auto opened = read_regular_nofollow(*this, resolved, content, "load-module");
    if (opened == NofollowRead::OpenFailed) {
        erase_loading_module(resolved);
        return types::make_void();
    }
    if (opened == NofollowRead::ReadFailed) {
        erase_loading_module(resolved);
        return types::make_void();
    }
    if (content.empty()) {
        erase_loading_module(resolved);
        return types::make_void();
    }
    // #5693: warn only after the file is in hand. An unresolved path and a
    // failed open stay quiet. The mutex is the function's own; this call
    // does not take workspace_mtx_.
    if (stop_if_denied(warn_std_package_departure(path, /*moved=*/false))) {
        erase_loading_module(resolved);
        return types::make_void();
    }
    const auto mt_read = std::chrono::steady_clock::now();
    // 5. Parse
    if (!arena_) {
        erase_loading_module(resolved);
        std::println(std::cerr, "load_module_file: no arena");
        return types::make_void();
    }
    // Issue #5700: classify before the module arena exists. A rejected
    // native package must not allocate one. reset_module is a no-op until
    // module_arena inserts the name.
    const char* project_env = std::getenv("AURA_PKG_PROJECT");
    const std::string_view project_dir = project_env == nullptr || project_env[0] == '\0'
                                             ? std::string_view{}
                                             : std::string_view{project_env};
    const aura::compiler::pkgcap::ModulePackage loaded_package =
        aura::compiler::pkgcap::classify_loaded_module(resolved, project_dir);
    if (loaded_package.needs_allow_native &&
        !aura::compiler::pkgcap::application_allows_native(project_dir, loaded_package.directory,
                                                           loaded_package.name)) {
        std::string why = "error: package \"";
        why += loaded_package.name;
        why += "\" uses ffi or native code; set [allow-native] ";
        why += loaded_package.name;
        why += " = true in aura.toml (allowing native code is full trust; it runs outside the "
               "Aura sandbox)";
        return fail_module_load(resolved, why);
    }
    // Per-module arena: StringPool / FlatAST / mod_env all live here so the
    // entire module (incl. closures that reference its FlatAST/Pool) can be
    // freed in O(1) by reset_module(resolved). The default 8MB initial size
    // matches ASTArena's main arena budget; can be tuned per module later.
    auto& mod_arena = arena_group_->module_arena(resolved);
    // Issue #6113: create the module revision epoch now; a failed parse/load
    // drops it through reset_module, and a successful load seals it below.
    (void)arena_group_->begin_module_epoch(resolved);
    // Issue #6107: snapshot startup heap high-waters for the module's
    // persistent region descriptor (records are retired on gc_module).
    const std::size_t startup_pair_begin = pairs_.size();
    const std::size_t startup_cell_begin = cells_.size();
    const std::size_t startup_string_begin = string_heap_.size();
    const std::size_t startup_vector_begin = vector_heap_.size();
    auto alloc = mod_arena.allocator();
    aura::ast::StringPool* pool_ptr = nullptr;
    aura::ast::FlatAST* flat_ptr = nullptr;
    // Issue #4070: mod_arena outlives this frame. EXEMPT the stack
    // covers so the next Moving rewrite does not dereference them.
    pool_ptr = mod_arena.create_with_cover<aura::ast::StringPool>(
        nullptr, "stack-cover-dies-at-return", alloc);
    flat_ptr = mod_arena.create_with_cover<aura::ast::FlatAST>(nullptr,
                                                               "stack-cover-dies-at-return", alloc);
    // Issue #6104 (I6): track nested module loading depth for topological waves.
    struct ModuleLoadScopeGuard {
        const ModuleLoadScopeFn& cb;
        bool active = false;
        explicit ModuleLoadScopeGuard(const ModuleLoadScopeFn& fn)
            : cb(fn)
            , active(static_cast<bool>(fn)) {
            if (active)
                cb(true);
        }
        ~ModuleLoadScopeGuard() {
            if (active)
                cb(false);
        }
        ModuleLoadScopeGuard(const ModuleLoadScopeGuard&) = delete;
        ModuleLoadScopeGuard& operator=(const ModuleLoadScopeGuard&) = delete;
    };
    ModuleLoadScopeGuard coload_scope_guard(module_load_scope_cb_);
    // Issue #6100 (I2): check .abfc v7 disk cache BEFORE parse_to_flat.
    bool preloaded_ast = false;
    bool preloaded_expanded_valid = false;
    aura::ast::NodeId preloaded_expanded = aura::ast::NULL_NODE;
    std::shared_ptr<void> preloaded_cache;
    if (module_cache_preload_cb_) {
        preloaded_ast =
            module_cache_preload_cb_(resolved, content, *flat_ptr, *pool_ptr,
                                     preloaded_expanded_valid, preloaded_expanded, preloaded_cache);
    }
    if (!preloaded_ast) {
        // Issue #5374: phase timing (declared at function entry).
        auto pr = aura::parser::parse_to_flat(content, *flat_ptr, *pool_ptr);
        if (!pr.success || pr.root == aura::ast::NULL_NODE) {
            // Issue #5751: the parser's location carries no file (file_id 0),
            // and file_id 0 formats as the entry program. Name the module that
            // failed instead: m.aura:5:7, not main.aura:5:7. The module's own
            // id comes from the same table bind_flat_to_source_file uses below.
            std::string located = pr.error;
            if (!pr.errors.empty() && pr.errors.front().location.valid()) {
                auto first = pr.errors.front();
                first.location.file_id = aura::diag::register_source_file(resolved, content);
                located = first.format();
            }
            return fail_module_parse(resolved, located);
        }
        flat_ptr->root = pr.root;
    }
    // Issue #4916: diagnostics produced by this module's code name this
    // file and quote its lines (not the entry file's same line number).
    aura::diag::bind_flat_to_source_file(flat_ptr,
                                         aura::diag::register_source_file(resolved, content));
    const auto mt_parsed = std::chrono::steady_clock::now();
    // 6. Create isolated module env (child of top_ for primitive access)
    // Arena-allocate in the per-module arena so closures captured during
    // module eval stay valid for the module's lifetime.
    Env* mod_env = create_loaded_module_env(mod_arena, pool_ptr);
    // 7. Issue #5197: this module's export set is the fresh frame from
    // entry. Do not clear() the shared set here. That clear used to
    // erase names the parent recorded before this nested require.
    // 8. Evaluate module in its own env.
    // Issue #2566: nested (require)/(import) must inject into mod_env so
    // free-vars (e.g. mutate:boundary-safe?) resolve inside module closures.
    // RAII restores previous inject target for nested load_module_file.
    struct RequireInjectGuard {
        Evaluator& ev;
        Env* prev;
        explicit RequireInjectGuard(Evaluator& e, Env* target) noexcept
            : ev(e)
            , prev(e.require_inject_env_) {
            e.require_inject_env_ = target;
            // Issue #5532: binds during the module body run before the env
            // is published into modules_. The root bit covers that window
            // and stays set — the env is a module for the rest of its life.
            if (target != nullptr)
                target->mark_workspace_root();
        }
        ~RequireInjectGuard() noexcept { ev.require_inject_env_ = prev; }
        RequireInjectGuard(const RequireInjectGuard&) = delete;
        RequireInjectGuard& operator=(const RequireInjectGuard&) = delete;
        RequireInjectGuard(RequireInjectGuard&&) = delete;
        RequireInjectGuard& operator=(RequireInjectGuard&&) = delete;
    };
    RequireInjectGuard inject_guard(*this, mod_env);
    // Issue #5195: everything this module body registers while it runs is
    // stdlib-owned when the resolved file lives under lib/std/.
    struct StdlibMacroFrame {
        Evaluator& ev;
        bool on;
        explicit StdlibMacroFrame(Evaluator& e, bool is_stdlib) noexcept
            : ev(e)
            , on(is_stdlib) {
            if (on)
                ++ev.stdlib_module_load_depth_;
        }
        ~StdlibMacroFrame() {
            if (on && ev.stdlib_module_load_depth_ > 0)
                --ev.stdlib_module_load_depth_;
        }
        StdlibMacroFrame(const StdlibMacroFrame&) = delete;
        StdlibMacroFrame& operator=(const StdlibMacroFrame&) = delete;
        StdlibMacroFrame(StdlibMacroFrame&&) = delete;
        StdlibMacroFrame& operator=(StdlibMacroFrame&&) = delete;
    } stdlib_macro_frame(*this, is_stdlib_module_path(resolved));
    // Issue #4918: "./x" / "../x" inside this module resolve against
    // this module's directory while its body runs.
    struct ModuleBaseDirGuard {
        Evaluator& ev;
        ModuleBaseDirGuard(Evaluator& e, const std::string& file)
            : ev(e) {
            const auto slash = file.rfind('/');
            ev.module_base_dirs_.push_back(slash == std::string::npos ? std::string(".")
                                           : slash == 0               ? std::string("/")
                                                                      : file.substr(0, slash));
        }
        ~ModuleBaseDirGuard() noexcept {
            if (!ev.module_base_dirs_.empty())
                ev.module_base_dirs_.pop_back();
        }
        ModuleBaseDirGuard(const ModuleBaseDirGuard&) = delete;
        ModuleBaseDirGuard& operator=(const ModuleBaseDirGuard&) = delete;
        ModuleBaseDirGuard(ModuleBaseDirGuard&&) = delete;
        ModuleBaseDirGuard& operator=(ModuleBaseDirGuard&&) = delete;
    } base_dir_guard(*this, resolved);
    auto expanded = preloaded_expanded_valid
                        ? preloaded_expanded
                        : aura::compiler::macro_expand_all(
                              *flat_ptr, *pool_ptr, flat_ptr->root, ::aura::scale::kBits32,
                              /*stdlib_module=*/is_stdlib_module_path(resolved));
    const auto mt_expanded = std::chrono::steady_clock::now();
    // Issue #4078: do not eval a refused half-expand. fail_load (below)
    // drops the partial module; the reason string is the existing one.
    EvalResult result = std::unexpected(
        aura::diag::Diagnostic{aura::diag::ErrorKind::InternalError, "hygiene-pass-limit"});
    if (aura_hygiene_expand_deny_blocks_eval()) {
        const char* why = aura_macro_hygiene_last_limit_reason_string();
        if (why != nullptr && why[0] != '\0')
            result = std::unexpected(macro_limit_diag(why, "hygiene-pass-limit"));
    } else {
        const std::uint16_t package_id = bind_loaded_module_package(
            loaded_package.kind, loaded_package.name, loaded_package.declared);
        // Issue #5819: both refusals happen before the body runs, so the
        // module is never partially loaded.
        if (loaded_package.kind == aura::compiler::pkgcap::kKindNamed && package_id < 2)
            return fail_module_load(resolved, package_table_full_message(loaded_package.name));
        PackageFrame package_frame(*this, package_id);
        if (package_frame.exceeded())
            return fail_module_load(resolved, package_depth_exceeded_message(package_id));
        result = eval_module_body_with_pure_init(*flat_ptr, *pool_ptr, expanded, *mod_env, resolved,
                                                 content);
    }
    const auto mt_evaled = std::chrono::steady_clock::now();
    // Issue #2570: fail-closed module load — do NOT cache a half-evaluated
    // module. Mid-body unbound/error (e.g. letrec define phase) used to
    // return unexpected while load_module_file ignored it, published export
    // filtering over partial bindings, and cached the module. Then
    // (require …) returned #t, early:fn worked, and late:fn stayed void/
    // uncallable. All-or-nothing: abort load, free arena, surface error.
    if (!result) {
        return fail_module_load(resolved, result.error().format());
    }
    if (types::is_error(*result) && !types::is_string(*result)) {
        std::string why = "error value from module body";
        auto eidx = as_error_idx(*result);
        if (eidx < error_values_.size()) {
            auto& cause = error_values_[eidx];
            if (is_string(cause)) {
                auto si = as_string_idx(cause);
                if (si < string_heap_.size()) {
                    // Issue #4691: module-load fail copies the cause.
                    // Gate before the bytes. Soft/Off stays inside the consult.
                    if (!inrange_string_tenant_allows(si, /*required_effects=*/0, "file-mode"))
                        why = "file-mode: cross-tenant string slot read denied (#4505)";
                    else
                        why = string_at(si);
                }
            }
        }
        return fail_module_load(resolved, why);
    }
    // 9. Apply export filtering: if (export ...) was declared, remove unexported bindings
    if (auto why = apply_module_export_filter(mod_env))
        return fail_module_load(resolved, *why);
    // Issue #5190: the module env is about to become a workspace root.
    // Hashes built while the body ran stay mutable until this point;
    // after it, in-place hash-set! needs Mutate.
    seal_workspace_env(mod_env);
    const auto mt_sealed = std::chrono::steady_clock::now();
    // 10. Store module (pointer to arena-allocated env — persists for the
    // module's lifetime, freed by gc_module(resolved)).
    // Issue #1991 (B-010): take unique_lock(module_mtx_) around the
    // module_* writes — (gc) primitive clears modules_, module_cache_,
    // module_arena_ptrs_ in one shot. Without the lock, a concurrent
    // (gc) could half-clear the cache between the push_back and the
    // module_cache_[resolved] = mod_idx assignment.
    // Issue #2354: Module rank (after Closures in total order when audit on).
    std::size_t mod_idx = 0;
    {
        aura::compiler::lock_order::AuditScope lo_module(aura::compiler::lock_order::Level::Module);
        std::unique_lock<std::shared_mutex> mod_lock(module_mtx_);
        // Issue #4386: rewrite a this-window moved Env* before it is published.
        if (aura::ast::moving_compact_feature_enabled()) {
            std::scoped_lock<std::mutex> rewrite_lock(densify_rewrite_mu_);
            mod_env = static_cast<Env*>(densify_rewrite_lookup_locked_(mod_env));
        }
        mod_idx = modules_.size();
        if (mod_env != nullptr)
            mod_env->mark_workspace_root(); // Issue #5532
        modules_.push_back(mod_env);
        module_cache_[resolved] = mod_idx;
        module_arena_ptrs_[resolved] = &mod_arena;
    }
    // Issue #1668: do not string_heap_.push_back(resolved) — display name
    // lives in module_names_; the bare heap push never captured an index
    // (dead pollution on every load_module, same #1488 heuristic class).
    module_names_.push_back(resolved);
    // Issue #6113: this module revision is complete — seal the epoch arena.
    // A later reload after gc_module starts a fresh epoch; snapshots of this
    // revision keep its backing regions alive until their references drop.
    if (in_startup_phase()) {
        note_startup_module_loaded(resolved, content.size(), &mod_arena, mod_env,
                                   startup_pair_begin, pairs_.size(), startup_cell_begin,
                                   cells_.size(), startup_string_begin, string_heap_.size(),
                                   startup_vector_begin, vector_heap_.size());
    }
    arena_group_->note_module_epoch_source(resolved, content.size());
    arena_group_->seal_module_epoch(resolved);
    // 10b. IR caching callback (registered by CompilerService)
    if (module_loaded_cb_) {
        // Issue #5539: hand the AST this load already parsed. cache_module
        // must not parse and expand the same text again.
        module_loaded_cb_(content, resolved, mod_env, flat_ptr, pool_ptr, expanded,
                          std::move(preloaded_cache));
    }
    // Issue #6101/#5464: cache_module publishes IR closures into the module
    // env; build the export table after it so require mounts those IR
    // closures (not the tree-walker closures installed by eval_flat).
    if (mod_env != nullptr) {
        auto tbl = build_export_table(resolved, mod_env);
        aura::compiler::lock_order::AuditScope lo_module(aura::compiler::lock_order::Level::Module);
        std::unique_lock<std::shared_mutex> mod_lock(module_mtx_);
        module_export_tables_[mod_env] = std::move(tbl);
    }
    const auto mt_ir_cached = std::chrono::steady_clock::now();
    ingest_loaded_module_type_sigs(resolved, mod_env);
    // Issue #6316: after IR caching and export table construction, release
    // freed parse/expand slab pages and unused small-pool tail pages. Under
    // --preset prod, also reclaim FlatAST storage when no live tree-walker
    // closure minted by this load still references flat_ptr.
    if (aura::memory::is_prod_preset_active() && flat_ptr != nullptr && mod_env != nullptr) {
        bool any_live_ref = false;
        for (const auto& shard : closures_shards_) {
            std::shared_lock<std::shared_mutex> lk(shard.mu);
            for (const auto& [cid, cl] : shard.map) {
                (void)cid;
                if (cl.flat == flat_ptr && cl.lifetime_version != 0) {
                    any_live_ref = true;
                    break;
                }
            }
            if (any_live_ref)
                break;
        }
        if (!any_live_ref) {
            // Also keep the FlatAST alive if the module defined any macros.
            for (aura::ast::NodeId nid = 0; nid < flat_ptr->size(); ++nid) {
                const auto& node = flat_ptr->get(nid);
                if (node.tag == aura::ast::NodeTag::MacroDef) {
                    any_live_ref = true;
                    break;
                }
            }
        }
        if (!any_live_ref) {
            aura::diag::unbind_source_file_flats(resolved);
            flat_ptr->clear();
        }
    }
    (void)mod_arena.release_free_pages();
    if (mod_timing) {
        // Issue #5374 / #6099: exclusive/inclusive phase split for one module
        // load. Nested module loads and nested require injections are
        // subtracted from eval_incl to yield eval_self.
        const auto us = [](auto a, auto b) {
            return std::chrono::duration_cast<std::chrono::microseconds>(b - a).count();
        };
        const auto mt_done = std::chrono::steady_clock::now();
        mod_timing_scope.finish(resolved, us(mt_t0, mt_read), us(mt_read, mt_parsed),
                                us(mt_parsed, mt_expanded), us(mt_expanded, mt_evaled),
                                us(mt_evaled, mt_sealed), us(mt_sealed, mt_ir_cached),
                                us(mt_ir_cached, mt_done), us(mt_t0, mt_done));
    }
    erase_loading_module(resolved);
    return types::make_module(mod_idx);
}
// Free a module's per-module arena and all closures it owns. Removes the
// module from modules_ / module_cache_ / module_names_. After the call,
// module lookup by name returns void. Caller must ensure no in-flight
// calls into the module (the language runtime is single-threaded per
// Evaluator, so this is the caller's responsibility).
bool Evaluator::gc_module(const std::string& path) {
    auto cache_it = module_cache_.find(path);
    std::string cache_key = path;
    if (cache_it == module_cache_.end()) {
        // Issue #78: the primitive is documented as (gc-module <name>) but
        // the cache is keyed by the loader's resolved path. Accept a bare
        // file name when exactly one loaded module carries it.
        if (path.find('/') == std::string::npos) {
            std::string found;
            int hits = 0;
            for (const auto& entry : module_cache_) {
                const std::string& p = entry.first;
                const auto end = p.find_last_of('/');
                const std::string base = end == std::string::npos ? p : p.substr(end + 1);
                if (base == path) {
                    found = p;
                    ++hits;
                }
            }
            if (hits == 1) {
                cache_key = found;
                cache_it = module_cache_.find(cache_key);
            }
        }
    }
    if (cache_it == module_cache_.end())
        return false;
    auto mod_idx = cache_it->second;
    if (mod_idx >= modules_.size())
        return false;
    forget_import_bind_origin(modules_[mod_idx]);
    // Erase closures whose owner_arena matches the module's arena.
    auto arena_it = module_arena_ptrs_.find(cache_key);
    if (arena_it != module_arena_ptrs_.end() && arena_it->second) {
        auto* owner = arena_it->second;
        bump_closures_apply_epoch(); // Issue #3832 densify/erase TLS invalidate
        for (auto& cl_sh : closures_shards_)
            for (auto it = cl_sh.map.begin(); it != cl_sh.map.end();) {
                if (it->second.owner_arena == owner) {
                    // Issue #1888: tombstone before erase for ClosureView lifetime.
                    invalidate_closure_lifetime(it->second);
                    cl_sh.param_tags.erase(it->first);
                    it = cl_sh.map.erase(it);
                } else
                    ++it;
            }
    }
    // Issue #6101: 卸载模块前标记对应 ExportTable 为 detached，确保残留视图不悬垂且不再命中。
    if (mod_idx < modules_.size() && modules_[mod_idx] != nullptr) {
        if (auto et = module_export_tables_.find(modules_[mod_idx]);
            et != module_export_tables_.end()) {
            if (et->second)
                et->second->detached.store(true, std::memory_order_release);
            module_export_tables_.erase(et);
        }
    }
    // Reset the module arena. ASTArena v4 (#131) now runs ~Env() on
    // every arena-allocated object as part of reset(), so we no
    // longer need to call env->~Env() manually here — that was the
    // pre-#131 band-aid and would now double-destroy.
    aura::diag::unbind_source_file_flats(cache_key); // Issue #4916
    retire_startup_module(cache_key);
    arena_group_->reset_module(cache_key);
    // Clear the module slot. Swap-with-last keeps indices stable for
    // any other live modules; update module_cache_ and
    // functor_instance_cache_ accordingly.
    auto last = modules_.size() - 1;
    if (mod_idx != last) {
        modules_[mod_idx] = modules_[last];
        for (auto& [p, idx] : module_cache_) {
            if (idx == last) {
                module_cache_[p] = mod_idx;
                break;
            }
        }
        for (auto& [key, idx] : functor_instance_cache_) {
            if (idx == last) {
                functor_instance_cache_[key] = mod_idx;
                break;
            }
        }
    }
    modules_.pop_back();
    module_names_.pop_back();
    module_cache_.erase(cache_it);
    module_arena_ptrs_.erase(cache_key);
    // Also remove from functor instance cache if present (the
    // swap-with-last above already fixed indices for survivors; the
    // removed entry's key is the path itself for functor instances).
    auto fic_it = functor_instance_cache_.find(cache_key);
    if (fic_it != functor_instance_cache_.end())
        functor_instance_cache_.erase(fic_it);
    return true;
}
std::shared_ptr<ExportTable> Evaluator::build_export_table(const std::string& resolved_path,
                                                           Env* mod_env) {
    auto tbl = std::make_shared<ExportTable>();
    tbl->module_path = resolved_path;
    tbl->has_export_list = export_listed_envs_.contains(mod_env);
    if (mod_env == nullptr)
        return tbl;
    auto unwrap = [this](types::EvalValue v) {
        if (types::is_cell(v)) {
            const auto ci = types::as_cell_id(v);
            if (ci < cells_.size())
                return types::EvalValue(static_cast<types::EvalValue>(cells_[ci]));
        }
        return v;
    };
    const auto origin_it = import_bind_origin_.find(mod_env);
    auto origin_for = [&](const std::string& name, const types::EvalValue& val) -> std::string {
        if (origin_it == import_bind_origin_.end())
            return resolved_path;
        const auto found = origin_it->second.find(name);
        if (found == origin_it->second.end())
            return resolved_path;
        if (unwrap(found->second.value) != unwrap(val))
            return resolved_path;
        return found->second.module;
    };
    const auto local_binds = std::as_const(*mod_env).bindings();
    tbl->entries.reserve(local_binds.size());
    tbl->index.reserve(local_binds.size() * 2 + 1);
    for (const auto& [name, val] : local_binds) {
        auto it = tbl->index.find(name);
        if (it != tbl->index.end()) {
            tbl->entries[it->second].value = val;
            tbl->entries[it->second].origin_module = origin_for(name, val);
        } else {
            const std::size_t idx = tbl->entries.size();
            tbl->entries.push_back(ExportEntry{name, val, origin_for(name, val), false});
            tbl->index.emplace(tbl->entries.back().name, idx);
        }
    }
    if (!tbl->has_export_list && mod_env->has_export_views()) {
        // Issue #6124: O(N) 逆序哈希去重（保留最后一次出现），替代 O(N^2) erase_if。
        std::vector<const ExportTableView*> expanded;
        expanded.reserve(mod_env->export_views().size() * 2);
        for (const auto& view : mod_env->export_views()) {
            if (!view.table || view.table->detached.load(std::memory_order_acquire))
                continue;
            for (const auto& tv : view.table->transitive_views) {
                if (tv.table && !tv.table->detached.load(std::memory_order_acquire))
                    expanded.push_back(&tv);
            }
            expanded.push_back(&view);
        }
        struct TransitiveViewKey {
            const ExportTable* table;
            std::string_view prefix;
            bool operator==(const TransitiveViewKey&) const noexcept = default;
        };
        struct TransitiveViewKeyHash {
            std::size_t operator()(const TransitiveViewKey& key) const noexcept {
                const auto ptr_hash = std::hash<const void*>{}(key.table);
                const auto prefix_hash =
                    static_cast<std::size_t>(ExportViewIndex::hash_name(key.prefix));
                return ptr_hash ^
                       (prefix_hash + 0x9e3779b97f4a7c15ULL + (ptr_hash << 6U) + (ptr_hash >> 2U));
            }
        };
        std::unordered_set<TransitiveViewKey, TransitiveViewKeyHash> seen_views;
        seen_views.reserve(expanded.size() * 2 + 1);
        tbl->transitive_views.reserve(expanded.size());
        for (std::size_t i = expanded.size(); i > 0; --i) {
            const ExportTableView* vp = expanded[i - 1];
            if (seen_views.insert(TransitiveViewKey{vp->table.get(), vp->prefix}).second)
                tbl->transitive_views.push_back(*vp);
        }
        std::reverse(tbl->transitive_views.begin(), tbl->transitive_views.end());
    }
    return tbl;
}
std::shared_ptr<const ExportTable> Evaluator::export_table_for_module(Env* mod_env,
                                                                      const std::string& path) {
    if (mod_env == nullptr)
        return nullptr;
    {
        std::shared_lock<std::shared_mutex> mod_lock(module_mtx_);
        if (auto it = module_export_tables_.find(mod_env);
            it != module_export_tables_.end() && it->second &&
            !it->second->detached.load(std::memory_order_acquire)) {
            return it->second;
        }
    }
    auto tbl = build_export_table(path, mod_env);
    {
        std::unique_lock<std::shared_mutex> mod_lock(module_mtx_);
        module_export_tables_[mod_env] = tbl;
    }
    return tbl;
}
void Evaluator::detach_all_export_tables() noexcept {
    for (auto& [env_ptr, tbl] : module_export_tables_) {
        (void)env_ptr;
        if (tbl)
            tbl->detached.store(true, std::memory_order_release);
    }
    module_export_tables_.clear();
}
} // namespace aura::compiler
