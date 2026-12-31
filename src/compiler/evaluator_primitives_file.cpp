// evaluator_primitives_file.cpp — P0 step 25: read / read-file / write-file / file-* / shell /
// directory-list aura.compiler.evaluator module partition; registered via
// evaluator_primitives_registry.cpp.

module;
#include "core/scale_constants.hh"

#include <cerrno>
#include <cstdio>
#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#include "runtime_shared.h"
#include "security_capabilities.h"
#include "security_side_effect.hh" // #2057
#include "tenant_host_path.hh"     // #3802 tenant FS path-prefix
#include "tenant_exec_fs_jail.hh"  // #4413 landlock + stat emulation
#include "write_scope.hh"          // #4912 write:out/
#include "read_scope.hh"           // #6240 read:DIR/
#include "scope_policy.hh"         // #6248/#6249 exec:/secret boundary
#include "core/agent_security.hh"  // #6249 agent secret-read gate
#include "core/ownership.hh"       // #4936 unique_file / immortal<T>
#include "compiler/chunk_io.hh"    // #4936 std::array read/copy chunks

module aura.compiler.evaluator;

import std;
import aura.compiler.value;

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

void register_file_primitives(PrimRegistrar add, Evaluator& ev) {
    // Issue #3174: read-file / write-file stay on the core boot list.
    // file-*/directory-list/shell/command-* defer until std/io or std/process.
    // Issue #5033: registration order is the original single-function order.
    RegSplitParts::register_file_read_primitives(add, ev);
    RegSplitParts::register_file_write_primitives(add, ev);
    RegSplitParts::register_file_probe_primitives(add, ev);
    RegSplitParts::register_file_entry_primitives(add, ev);
    RegSplitParts::register_exec_primitives(add, ev);
    RegSplitParts::register_directory_list_primitive(add, ev);
}

// Issue #5033: the file-IO capability policy shared by the parts below.
// The primitives outlive registration, so these are static helpers taking
// the Evaluator by reference (never a captured sibling closure).
EvalValue RegSplitParts::file_deny_io(Evaluator& ev, std::string_view cap, std::string_view msg) {
    if (!ev.sandbox_mode() || ev.has_capability(cap) ||
        ev.has_capability(aura::compiler::security::kCapIo) ||
        ev.has_capability(aura::compiler::security::kCapWildcard))
        return make_void();
    ev.bump_capability_denial();
    return ev.make_refusal_error(std::string(msg));
}

EvalValue RegSplitParts::file_deny_exec(Evaluator& ev, std::string_view msg) {
    if (!ev.sandbox_mode() || ev.has_capability(aura::compiler::security::kCapExec) ||
        ev.has_capability(aura::compiler::security::kCapWildcard))
        return make_void();
    ev.bump_capability_denial();
    return ev.make_refusal_error(std::string(msg));
}

// Helper: check path is a regular file (skip directories). Uses lstat so
// symlink targets are not followed for the type check (#1171 TOCTOU family).
bool RegSplitParts::file_is_regular(const std::string& path) {
    struct stat st;
    return ::lstat(path.c_str(), &st) == 0 && S_ISREG(st.st_mode);
}

// Issue #1163/#1164/#1165/#2487: shared path_is_denied policy
// (security_capabilities.h) — used by read/write/file-* and sys-open.
bool RegSplitParts::file_path_is_denied(std::string_view path) {
    return aura::compiler::security::path_is_denied(path);
}

// Issue #6240: path-scoped Read for prod/default Restricted and read:DIR/.
bool RegSplitParts::file_read_scope_denied(Evaluator& ev, std::string_view resolved) {
    namespace sec = aura::compiler::security;
    if (aura::core::agent_security::current_agent_id() != 0 &&
        sec::path_in_secret_store(resolved)) {
        ev.bump_capability_denial();
        return true; // Issue #6249: agents cannot read secret plaintext via read-file
    }
    if (!sec::read_scope_active() || sec::path_in_read_scope(resolved))
        return false;
    if (!ev.sandbox_mode() && ev.effect_sandbox_mode() == 0)
        return false; // dev sandbox-off hatch keeps local reads
    ev.bump_capability_denial();
    return true;
}

// Issue #4917: every write-file failure is an error value naming the
// path and the reason ("io error: write-file /x/y: ENOENT: directory
// does not exist"). It used to be (), indistinguishable from success.
EvalValue RegSplitParts::file_io_fail(Evaluator& ev, std::string_view op, std::string_view path,
                                      std::string_view why) {
    std::string msg(op);
    if (!path.empty()) {
        msg += ' ';
        msg += path;
    }
    msg += ": ";
    msg += why;
    return ev.make_typed_error(msg, aura::diag::ErrorKind::IoError);
}

std::string RegSplitParts::file_errno_reason(int e) {
    switch (e) {
        case ENOENT:
            return "ENOENT: directory does not exist";
        case EACCES:
            return "EACCES: permission denied";
        case ELOOP:
            return "ELOOP: refusing to follow a symlink";
        case EISDIR:
            return "EISDIR: is a directory";
        case ENOTDIR:
            return "ENOTDIR: a path component is not a directory";
        case ENOSPC:
            return "ENOSPC: no space left on device";
        case EROFS:
            return "EROFS: read-only file system";
        default:
            return std::format("errno {}: {}", e, std::strerror(e));
    }
}

// Issue #4912: `--grant write:out/` / the ci preset scope Write to
// directories. void = in scope (or no scope); else the refusal value.
EvalValue RegSplitParts::file_deny_write_scope(Evaluator& ev, std::string_view op,
                                               std::string_view path, std::string_view resolved) {
    if (aura::compiler::security::path_in_write_scope(resolved))
        return make_void();
    ev.bump_capability_denial();
    return ev.make_refusal_error(aura::compiler::security::write_scope_deny_reason(op, path));
}

// Issue #5033: read / read-file — stdin and file content ingestion.
void RegSplitParts::register_file_read_primitives(PrimRegistrar add, Evaluator& ev) {
    add("read", [&ev](const auto&) {
        // Issue #4504: shared-process stdin is a host io-read channel (same
        // class as /proc/self/cmdline, #2478). Fence BEFORE getline so a
        // denied read consumes nothing from stdin.
        if (auto denied = file_deny_io(ev, aura::compiler::security::kCapIoRead,
                                       "capability denied: io-read required");
            is_error(denied))
            return denied;
        std::string line;
        std::getline(std::cin, line);
        if (line.empty())
            return make_void();
        auto id = ev.string_heap_.mint(std::move(line));
        return make_string(id);
    });
    add("read-file", [&ev](const auto& a) {
        if (auto denied = file_deny_io(ev, aura::compiler::security::kCapIoRead,
                                       "capability denied: io-read required");
            is_error(denied))
            return denied;
        if (a.empty() || !is_string(a[0]))
            return make_void();
        auto idx = as_string_idx(a[0]);
        if (idx >= ev.string_heap_.size())
            return make_void();
        auto& path = ev.mutable_string_at(idx);
        // Issue #1163/#1171: deny sensitive paths; open with O_NOFOLLOW to
        // collapse lstat+open TOCTOU (symlink swap between check and open).
        if (file_path_is_denied(path))
            return make_void();
        // Issue #3835: Restricted+MT / Strict → resolve under tenant root;
        // cross-tenant / escape → deny + IsolationDeny SE (mirror #3802 write-file).
        // Issue #5212: armed policy opens beneath the tenant-root fd.
        // Inactive policy keeps the path open (the #3835 window).
        std::string resolved;
        namespace sec = aura::compiler::security;
        const bool agent_caller = aura::core::agent_security::current_agent_id() != 0;
        if (!ev.check_tenant_host_path(path, resolved, "read-file"))
            return make_void();
        int fd =
            sec::read_scope_open_scoped(ev.host_path_policy_active() || agent_caller, resolved);
        if (fd < 0 && file_read_scope_denied(ev, resolved))
            return ev.make_refusal_error(sec::read_scope_deny_reason("read-file", path));
        if (fd < 0)
            fd = !ev.host_path_policy_active()
                     ? ::open(resolved.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC)
                     : ev.open_tenant_host_fd(resolved, O_RDONLY | O_CLOEXEC, 0, "read-file");
        if (fd < 0)
            return make_void();
        struct stat st{};
        if (::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
            ::close(fd);
            return make_void();
        }
        const ::aura::core::unique_file fp{::fdopen(fd, "r")}; // owns fd from here
        if (!fp) {
            ::close(fd);
            return make_void();
        }
        std::string content;
        std::array<char, aura::compiler::io::kReadChunk> buf{};
        while (std::size_t n = ::fread(buf.data(), 1, buf.size(), fp.get()))
            content.append(buf.data(), n);
        auto id = ev.string_heap_.mint(std::move(content));
        return make_string(id);
    });
    // Issue #6249 / #6240: std/secret host-only read path. Agents must never
    // call secret-read directly (they use opaque handles via secret:use).
    // Even for host callers, secret-read requires a .secret file inside the
    // configured secret store or active read_scope, plus 0700/0600 ownership.
    auto secret_read_checked = [&ev](std::string_view path, bool for_agent_handle,
                                     std::string& out_raw) -> std::optional<EvalValue> {
        const auto resolved_path = aura::compiler::security::read_scope_canonical(
            std::filesystem::path(std::string(path)));
        if (resolved_path.empty() || resolved_path.extension() != ".secret") {
            ev.bump_capability_denial();
            return ev.make_refusal_error("effect-denied: secret-read path not in secret store");
        }
        const std::string resolved_str = resolved_path.string();
        const bool in_store = aura::compiler::security::path_in_secret_store(resolved_str);
        const bool in_read_scope = !aura::compiler::security::read_scope_active() ||
                                   aura::compiler::security::path_in_read_scope(resolved_str);
        if (for_agent_handle ? !in_store : (!in_store && !in_read_scope)) {
            ev.bump_capability_denial();
            return ev.make_refusal_error("effect-denied: secret-read path not in secret store");
        }
        if (ev.sandbox_mode()) {
            bool allowed = ev.has_capability(aura::compiler::security::kCapIoRead) ||
                           ev.has_capability(aura::compiler::security::kCapIo) ||
                           ev.has_capability(aura::compiler::security::kCapWildcard);
            if (!allowed && for_agent_handle) {
                if (auto layer = aura::core::agent_security::current_layer()) {
                    if ((layer->allowed_effects &
                         static_cast<std::uint16_t>(aura::core::capability::Effect::Read)) != 0 ||
                        layer->allow_all) {
                        allowed = true;
                    }
                    for (const auto& op : layer->allowed_ops) {
                        if (op == "secret" || op == "secret-use" || op == "read" ||
                            op == "io-read" || op == "read-file") {
                            allowed = true;
                            break;
                        }
                    }
                }
            }
            if (!allowed) {
                ev.bump_capability_denial();
                return ev.make_refusal_error("capability denied: io-read required");
            }
        }
        const auto parent_path = resolved_path.parent_path();
        struct stat dir_stat{};
        struct stat file_stat{};
        if (::stat(parent_path.c_str(), &dir_stat) != 0 || !S_ISDIR(dir_stat.st_mode) ||
            (dir_stat.st_mode & 0777) != 0700 || dir_stat.st_uid != ::getuid() ||
            ::lstat(resolved_path.c_str(), &file_stat) != 0 || !S_ISREG(file_stat.st_mode) ||
            (file_stat.st_mode & 0777) != 0600 || file_stat.st_uid != ::getuid()) {
            ev.bump_capability_denial();
            return ev.make_refusal_error("secret-read: secret store is not trusted");
        }
        std::ifstream fp(resolved_path, std::ios::binary);
        if (!fp)
            return make_void();
        out_raw.assign((std::istreambuf_iterator<char>(fp)), {});
        return std::nullopt;
    };
    auto decode_secret_b64 = [](std::string_view input, std::string& out) -> bool {
        out.clear();
        std::uint32_t acc = 0;
        int bits = 0;
        for (const unsigned char ch : input) {
            if (ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n')
                continue;
            if (ch == '=')
                break;
            int val = -1;
            if (ch >= 'A' && ch <= 'Z')
                val = ch - 'A';
            else if (ch >= 'a' && ch <= 'z')
                val = ch - 'a' + 26;
            else if (ch >= '0' && ch <= '9')
                val = ch - '0' + 52;
            else if (ch == '+')
                val = 62;
            else if (ch == '/')
                val = 63;
            else
                return false;
            acc = (acc << 6u) | static_cast<std::uint32_t>(val);
            bits += 6;
            if (bits >= 8) {
                bits -= 8;
                out.push_back(static_cast<char>((acc >> static_cast<unsigned>(bits)) & 0xFFu));
            }
        }
        return true;
    };
    add("secret-read",
        [&ev, secret_read_checked, decode_secret_b64](std::span<const EvalValue> a) -> EvalValue {
            if (a.size() >= 2 && (is_keyword(a[0]) || is_string(a[0])) && is_string(a[1])) {
                std::string kw;
                if (is_keyword(a[0])) {
                    const auto kidx = as_keyword_idx(a[0]);
                    std::scoped_lock lock(ev.keyword_table_mtx_);
                    if (kidx < ev.keyword_table_.size())
                        kw = ev.keyword_table_[kidx];
                } else {
                    const auto midx = as_string_idx(a[0]);
                    if (midx < ev.string_heap_.size())
                        kw = ev.string_at(midx);
                }
                const auto sidx = as_string_idx(a[1]);
                if (sidx >= ev.string_heap_.size())
                    return make_void();
                if (kw == ":open" || kw == "open") {
                    const bool is_agent = aura::core::agent_security::current_layer() != nullptr;
                    std::string raw;
                    if (auto err = secret_read_checked(ev.string_at(sidx), is_agent, raw))
                        return *err;
                    std::string decoded;
                    if (!decode_secret_b64(raw, decoded))
                        return ev.make_refusal_error("secret-read: invalid secret encoding");
                    std::string token = aura::core::agent_security::mint_opaque_secret(
                        std::move(decoded), aura::core::agent_security::current_agent_id(),
                        ev.capability_tenant_id());
                    return make_string(ev.string_heap_.mint(std::move(token)));
                }
                if (kw == ":close" || kw == "close") {
                    return make_bool(
                        aura::core::agent_security::revoke_opaque_secret(ev.string_at(sidx)));
                }
                if (kw == ":in-agent" || kw == "in-agent") {
                    return make_bool(aura::core::agent_security::current_layer() != nullptr);
                }
            }
            if (aura::core::agent_security::current_layer() != nullptr) {
                ev.bump_capability_denial();
                return ev.make_refusal_error("effect-denied: secret-read not allowed for agent");
            }
            if (a.empty() || !is_string(a[0]))
                return make_void();
            const auto sidx = as_string_idx(a[0]);
            if (sidx >= ev.string_heap_.size())
                return make_void();
            std::string content;
            if (auto err =
                    secret_read_checked(ev.string_at(sidx), /*for_agent_handle=*/false, content))
                return *err;
            return make_string(ev.string_heap_.mint(std::move(content)));
        });
}

// Issue #5033: write-file / make-directory — Write-gated host output.
void RegSplitParts::register_file_write_primitives(PrimRegistrar add, Evaluator& ev) {
    // AURA_SIDE_EFFECT_PRIM — write-file requires Write effect (#2057).
    // Returns 1 on success (documented in lib/std/INDEX.aura).
    add("write-file", [&ev](std::span<const EvalValue> a) {
        using aura::compiler::security::kEffectWrite;
        if (!ev.require_effect(kEffectWrite, "write-file")) {
            return ev.make_refusal_error(aura::compiler::security::format_deny_reason(
                kEffectWrite, ev.capability_tenant_id(), "write-file"));
        }
        if (auto denied = file_deny_io(ev, aura::compiler::security::kCapIoWrite,
                                       "capability denied: io-write required");
            is_error(denied))
            return denied;
        if (a.size() < 2 || !is_string(a[0]))
            return file_io_fail(ev, "write-file", "", "expected (write-file path-string content)");
        auto idx = as_string_idx(a[0]);
        if (idx >= ev.string_heap_.size())
            return file_io_fail(ev, "write-file", "", "invalid path string");
        auto& path = ev.mutable_string_at(idx);
        // Issue #1163: refuse /proc/self/mem and other process-memory paths.
        if (file_path_is_denied(path))
            return file_io_fail(ev, "write-file", path, "denied: protected path");
        // Issue #3802: Restricted+MT / Strict → resolve under tenant root;
        // cross-tenant / escape → deny + IsolationDeny SE, zero write.
        std::string resolved_path;
        if (!ev.check_tenant_host_path(path, resolved_path, "write-file"))
            return file_io_fail(ev, "write-file", path, "denied: tenant path");
        if (auto denied = file_deny_write_scope(ev, "write-file", path, resolved_path);
            is_error(denied))
            return denied;
        const std::string& use_path = resolved_path;
        std::string content;
        if (is_string(a[1])) {
            auto cidx = as_string_idx(a[1]);
            if (cidx < ev.string_heap_.size()) {
                // Issue #4559: a Write grant is not a grant to copy another
                // principal's stamped string. In-range before the bytes
                // reach the host buffer; deny leaves the file untouched.
                if (!ev.inrange_string_tenant_allows(cidx, kEffectWrite, "write-file"))
                    return file_io_fail(ev, "write-file", path, "denied: tenant string");
                content = ev.string_at(cidx);
            }
        } else if (is_int(a[1])) {
            content = std::to_string(as_int(a[1]));
        } else {
            return file_io_fail(ev, "write-file", path, "content must be a string or integer");
        }
        // O_NOFOLLOW | O_CREAT | O_WRONLY — no symlink follow to sensitive targets.
        // Issue #3802: use_path is tenant-rooted under Restricted+MT / Strict.
        // Issue #5212: the create is openat2 / openat from the root fd. A
        // path open plus a later check is too late — the file would already
        // exist outside the jail.
        const bool host_policy = ev.host_path_policy_active();
        int fd = host_policy
                     ? ev.open_tenant_host_fd(use_path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC,
                                              0644, "write-file")
                     : ::open(use_path.c_str(),
                              O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW | O_CLOEXEC, 0644);
        if (fd < 0) {
            if (host_policy && aura::compiler::security::tenant_fd_errno_is_escape(errno))
                return file_io_fail(ev, "write-file", path, "denied: tenant path");
            return file_io_fail(ev, "write-file", path, file_errno_reason(errno));
        }
        struct stat st{};
        if (::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
            ::close(fd);
            return file_io_fail(ev, "write-file", path, "not a regular file");
        }
        const char* p = content.data();
        std::size_t left = content.size();
        while (left > 0) {
            auto n = ::write(fd, p, left);
            if (n < 0 && errno == EINTR)
                continue;
            if (n <= 0) {
                const int e = n < 0 ? errno : EIO;
                ::close(fd);
                return file_io_fail(ev, "write-file", path, file_errno_reason(e));
            }
            p += n;
            left -= static_cast<std::size_t>(n);
        }
        if (::close(fd) != 0)
            return file_io_fail(ev, "write-file", path, file_errno_reason(errno));
        return make_int(1);
    });
    // Issue #4917: create an output directory without a shell. Same
    // Write gate and path policy as write-file; creates parents (mkdir -p).
    // 1 when the directory exists afterwards, else an io error value.
    add("make-directory", [&ev](std::span<const EvalValue> a) {
        using aura::compiler::security::kEffectWrite;
        if (!ev.require_effect(kEffectWrite, "make-directory")) {
            return ev.make_refusal_error(aura::compiler::security::format_deny_reason(
                kEffectWrite, ev.capability_tenant_id(), "make-directory"));
        }
        if (auto denied = file_deny_io(ev, aura::compiler::security::kCapIoWrite,
                                       "capability denied: io-write required");
            is_error(denied))
            return denied;
        if (a.empty() || !is_string(a[0]))
            return file_io_fail(ev, "make-directory", "", "expected (make-directory path-string)");
        auto idx = as_string_idx(a[0]);
        if (idx >= ev.string_heap_.size())
            return file_io_fail(ev, "make-directory", "", "invalid path string");
        auto& path = ev.mutable_string_at(idx);
        if (path.empty())
            return file_io_fail(ev, "make-directory", "", "empty path");
        if (file_path_is_denied(path))
            return file_io_fail(ev, "make-directory", path, "denied: protected path");
        std::string resolved;
        if (!ev.check_tenant_host_path(path, resolved, "make-directory"))
            return file_io_fail(ev, "make-directory", path, "denied: tenant path");
        if (auto denied = file_deny_write_scope(ev, "make-directory", path, resolved);
            is_error(denied))
            return denied;
        // Issue #5212: armed policy is mkdirat from the tenant-root fd.
        // A missing component is not an escape, so the path mkdir below
        // would follow a symlink planted before the create.
        if (ev.host_path_policy_active()) {
            if (ev.mkdir_tenant_host(resolved, "make-directory") != 0) {
                if (aura::compiler::security::tenant_fd_errno_is_escape(errno))
                    return file_io_fail(ev, "make-directory", path, "denied: tenant path");
                return file_io_fail(ev, "make-directory", path, file_errno_reason(errno));
            }
            return make_int(1);
        }
        // mkdir -p, one component at a time; never follow a symlink as the
        // final component (lstat check after each step).
        std::size_t pos = resolved[0] == '/' ? 1 : 0;
        while (true) {
            const auto slash = resolved.find('/', pos);
            const std::string part =
                slash == std::string::npos ? resolved : resolved.substr(0, slash);
            if (!part.empty() && part != "." && part != "..") {
                if (::mkdir(part.c_str(), 0755) != 0 && errno != EEXIST)
                    return file_io_fail(ev, "make-directory", path, file_errno_reason(errno));
                struct stat st{};
                if (::lstat(part.c_str(), &st) != 0)
                    return file_io_fail(ev, "make-directory", path, file_errno_reason(errno));
                if (!S_ISDIR(st.st_mode))
                    return file_io_fail(ev, "make-directory", path,
                                        S_ISLNK(st.st_mode) ? file_errno_reason(ELOOP)
                                                            : file_errno_reason(ENOTDIR));
            }
            if (slash == std::string::npos)
                break;
            pos = slash + 1;
        }
        return make_int(1);
    });
}

// Issue #5033: command-line / file-exists? — host recon probes.
void RegSplitParts::register_file_probe_primitives(PrimRegistrar add, Evaluator& ev) {
    // Issue #2478: require io-read — /proc/self/cmdline can leak secrets
    // (API keys, DSNs) from process argv. Same gate as file-exists? recon.
    ev.defer_std_host_prim("command-line", [&ev](const auto&) -> EvalValue {
        if (auto denied = file_deny_io(ev, aura::compiler::security::kCapIoRead,
                                       "capability denied: io-read required");
            is_error(denied))
            return denied;
        // Returns list of command-line argument strings, NOT including argv[0].
        // Parsed from /proc/self/cmdline on Linux.
        std::ifstream f("/proc/self/cmdline");
        if (!f)
            return make_void();
        std::string raw;
        std::getline(f, raw, '\0'); // skip argv[0]
        std::vector<std::string> items;
        while (std::getline(f, raw, '\0')) {
            if (!raw.empty())
                items.push_back(raw);
        }
        EvalValue result = make_void();
        for (auto it = items.rbegin(); it != items.rend(); ++it) {
            auto sidx = ev.string_heap_.mint(*it);
            auto pid = ev.pairs_.size();
            ev.pairs_.push_back({make_string(sidx), result});
            result = make_pair(pid);
        }
        return result;
    });
    ev.defer_std_host_prim("file-exists?", [&ev](std::span<const EvalValue> a) {
        // Issue #1172: require io-read for existence probes (recon).
        if (auto denied = file_deny_io(ev, aura::compiler::security::kCapIoRead,
                                       "capability denied: io-read required");
            is_error(denied))
            return denied;
        if (a.empty() || !is_string(a[0]))
            return make_bool(false);
        auto idx = as_string_idx(a[0]);
        if (idx >= ev.string_heap_.size())
            return make_bool(false);
        auto& path = ev.mutable_string_at(idx);
        if (file_path_is_denied(path))
            return make_bool(false);
        // Issue #3835: Restricted+MT / Strict tenant root (mirror
        // write-file).
        std::string resolved;
        if (!ev.check_tenant_host_path(path, resolved, "file-exists?"))
            return make_bool(false);
        struct stat fast_st{};
        if (!ev.host_path_policy_active() && aura::compiler::security::read_scope_active() &&
            aura::core::agent_security::current_agent_id() == 0 &&
            resolved.find('/') == std::string::npos &&
            aura::compiler::security::read_scope_cwd_root_fd() >= 0 &&
            ::lstat(resolved.c_str(), &fast_st) == 0 && !S_ISLNK(fast_st.st_mode))
            return make_bool(true);
        if (file_read_scope_denied(ev, resolved))
            return make_bool(false);
        if (!ev.host_path_policy_active()) {
            struct stat st;
            // Issue #4919: a predicate — #t / #f, as std/fs documents.
            return make_bool(::lstat(resolved.c_str(), &st) == 0);
        }
        // O_PATH would succeed on the symlink and report it present.
        // O_RDONLY|O_NONBLOCK fails the escape (ELOOP) without blocking on a FIFO.
        const int fd =
            ev.open_tenant_host_fd(resolved, O_RDONLY | O_NONBLOCK | O_CLOEXEC, 0, "file-exists?");
        if (fd < 0)
            return make_bool(false);
        ::close(fd);
        return make_bool(true);
    });
    // Issue #5005: R7RS (scheme process-context) environment access.
    // Deferred with the other recon probes and io-read-gated at the
    // call (#2478: environment variables may hold secrets).  A missing
    // variable is #f, not an error; get-environment-variable(s) never
    // mutate.
    ev.defer_std_host_prim(
        "get-environment-variable", [&ev](std::span<const EvalValue> a) -> EvalValue {
            if (auto denied = file_deny_io(ev, aura::compiler::security::kCapIoRead,
                                           "capability denied: io-read required");
                is_error(denied))
                return denied;
            if (a.empty() || !is_string(a[0]))
                return make_bool(false);
            auto idx = as_string_idx(a[0]);
            if (idx >= ev.string_heap_.size())
                return make_bool(false);
            const std::string name = ev.string_at(idx);
            if (const char* v = ::getenv(name.c_str()))
                return make_string(ev.string_heap_.mint(v));
            return make_bool(false);
        });
    ev.defer_std_host_prim("get-environment-variables", [&ev](const auto&) -> EvalValue {
        if (auto denied = file_deny_io(ev, aura::compiler::security::kCapIoRead,
                                       "capability denied: io-read required");
            is_error(denied))
            return denied;
        EvalValue out = make_void(); // () is void in Aura; build backwards.
        for (char** e = environ; e && *e; ++e) {
            const std::string_view entry(*e);
            const auto eq = entry.find('=');
            if (eq == std::string_view::npos)
                continue;
            const auto name_idx = ev.string_heap_.mint(entry.substr(0, eq));
            const auto val_idx = ev.string_heap_.mint(entry.substr(eq + 1));
            const auto pidx = ev.pairs_.size();
            ev.pairs_.push_back({make_string(name_idx), make_string(val_idx)});
            const auto lidx = ev.pairs_.size();
            ev.pairs_.push_back({make_pair(pidx), out});
            out = make_pair(lidx);
        }
        return out;
    });
}

// Issue #5033: file-copy / file-delete / file-size — one-path entry operations.
void RegSplitParts::register_file_entry_primitives(PrimRegistrar add, Evaluator& ev) {
    ev.defer_std_host_prim("file-copy", [&ev](const auto& a) {
        if (auto denied = file_deny_io(ev, aura::compiler::security::kCapIoWrite,
                                       "capability denied: io-write required");
            is_error(denied))
            return denied;
        if (a.size() < 2 || !is_string(a[0]) || !is_string(a[1]))
            return make_void();
        auto sidx = as_string_idx(a[0]), didx = as_string_idx(a[1]);
        if (sidx >= ev.string_heap_.size() || didx >= ev.string_heap_.size())
            return make_void();
        auto& src_path = ev.mutable_string_at(sidx);
        auto& dst_path = ev.mutable_string_at(didx);
        // Issue #1165: validate both source and destination paths.
        if (file_path_is_denied(src_path) || file_path_is_denied(dst_path))
            return make_void();
        // Issue #3802: both ends under caller tenant root (Restricted+MT / Strict).
        std::string src_resolved, dst_resolved;
        if (!ev.check_tenant_host_path(src_path, src_resolved, "file-copy") ||
            !ev.check_tenant_host_path(dst_path, dst_resolved, "file-copy"))
            return make_void();
        if (file_read_scope_denied(ev, src_resolved))
            return ev.make_refusal_error(
                aura::compiler::security::read_scope_deny_reason("file-copy", src_path));
        if (auto denied = file_deny_write_scope(ev, "file-copy", dst_path, dst_resolved);
            is_error(denied))
            return denied;
        const bool host_policy = ev.host_path_policy_active();
        if (!host_policy && !file_is_regular(src_resolved))
            return make_void();
        int sfd = host_policy
                      ? ev.open_tenant_host_fd(src_resolved, O_RDONLY | O_CLOEXEC, 0, "file-copy")
                      : ::open(src_resolved.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
        if (sfd < 0)
            return make_void();
        struct stat src_st{};
        if (::fstat(sfd, &src_st) != 0 || !S_ISREG(src_st.st_mode)) {
            ::close(sfd);
            return make_void();
        }
        int dfd = host_policy ? ev.open_tenant_host_fd(dst_resolved,
                                                       O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC,
                                                       0644, "file-copy")
                              : ::open(dst_resolved.c_str(),
                                       O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW | O_CLOEXEC, 0644);
        if (dfd < 0) {
            ::close(sfd);
            return make_void();
        }
        if (aura::compiler::io::copy_fd(sfd, dfd) != 0) {
            ::close(sfd);
            ::close(dfd);
            return make_void();
        }
        ::close(sfd);
        ::close(dfd);
        return make_int(1);
    });
    ev.defer_std_host_prim("file-delete", [&ev](std::span<const EvalValue> a) {
        if (auto denied = file_deny_io(ev, aura::compiler::security::kCapIoWrite,
                                       "capability denied: io-write required");
            is_error(denied))
            return denied;
        if (a.empty() || !is_string(a[0]))
            return make_int(0);
        auto idx = as_string_idx(a[0]);
        if (idx >= ev.string_heap_.size())
            return make_int(0);
        auto& path = ev.mutable_string_at(idx);
        // Issue #1164: deny sensitive paths; refuse directories (no rmdir
        // cascade); use unlinkat AT_FDCWD without following final symlink
        // where possible.
        if (file_path_is_denied(path))
            return make_int(0);
        // Issue #3802: Restricted+MT / Strict tenant root.
        std::string resolved;
        if (!ev.check_tenant_host_path(path, resolved, "file-delete"))
            return make_int(0);
        if (auto denied = file_deny_write_scope(ev, "file-delete", path, resolved);
            is_error(denied))
            return denied;
        // Issue #5212: unlinkat from the parent fd. A symlink leaf is
        // removed, not followed. A directory stays (return 0).
        if (ev.host_path_policy_active())
            return make_int(ev.unlink_tenant_host(resolved, "file-delete") == 1 ? 1 : 0);
        struct stat st{};
        if (::lstat(resolved.c_str(), &st) != 0)
            return make_int(0);
        if (S_ISDIR(st.st_mode))
            return make_int(0); // directories require explicit rmdir API
        return make_int(::unlink(resolved.c_str()) == 0 ? 1 : 0);
    });
    // Issue #5445: atomic rename. std/schedule writes an alarm to a temp
    // path in the same directory and renames it over the real one, so a
    // crash leaves either the old alarm file or the new one, never a torn
    // JSON file. Both ends are tenant-checked and Write-scoped: a rename
    // deletes the source, so an in-scope destination is not enough.
    ev.defer_std_host_prim("file-rename", [&ev](std::span<const EvalValue> a) -> EvalValue {
        if (auto denied = file_deny_io(ev, aura::compiler::security::kCapIoWrite,
                                       "capability denied: io-write required");
            is_error(denied))
            return denied;
        if (a.size() < 2 || !is_string(a[0]) || !is_string(a[1]))
            return make_int(0);
        auto sidx = as_string_idx(a[0]), didx = as_string_idx(a[1]);
        if (sidx >= ev.string_heap_.size() || didx >= ev.string_heap_.size())
            return make_int(0);
        auto& src_path = ev.mutable_string_at(sidx);
        auto& dst_path = ev.mutable_string_at(didx);
        if (file_path_is_denied(src_path) || file_path_is_denied(dst_path))
            return make_int(0);
        std::string src_resolved, dst_resolved;
        if (!ev.check_tenant_host_path(src_path, src_resolved, "file-rename") ||
            !ev.check_tenant_host_path(dst_path, dst_resolved, "file-rename"))
            return make_int(0);
        if (auto denied = file_deny_write_scope(ev, "file-rename", src_path, src_resolved);
            is_error(denied))
            return denied;
        if (auto denied = file_deny_write_scope(ev, "file-rename", dst_path, dst_resolved);
            is_error(denied))
            return denied;
        int rc = 0;
        if (ev.host_path_policy_active()) {
            // Open both parent directories under the tenant root and rename
            // relative to those fds: a symlink swapped into a parent after
            // check_tenant_host_path cannot redirect the rename outside the
            // tenant. (The direct rename below is for Soft/Off only.)
            const auto parent_leaf = [](const std::string& path, std::string& parent,
                                        std::string& leaf) {
                const auto slash = path.rfind('/');
                if (slash == std::string::npos) {
                    parent = ".";
                    leaf = path;
                } else {
                    parent = slash == 0 ? "/" : path.substr(0, slash);
                    leaf = path.substr(slash + 1);
                }
            };
            std::string src_parent, src_leaf, dst_parent, dst_leaf;
            parent_leaf(src_resolved, src_parent, src_leaf);
            parent_leaf(dst_resolved, dst_parent, dst_leaf);
            const int sfd =
                ev.open_tenant_host_fd(src_parent, O_PATH | O_DIRECTORY, 0, "file-rename");
            const int dfd = sfd < 0 ? -1
                                    : ev.open_tenant_host_fd(dst_parent, O_PATH | O_DIRECTORY, 0,
                                                             "file-rename");
            if (sfd < 0 || dfd < 0) {
                const int err = errno;
                if (sfd >= 0)
                    ::close(sfd);
                if (dfd >= 0)
                    ::close(dfd);
                return file_io_fail(ev, "file-rename", dst_path, file_errno_reason(err));
            }
            rc = ::renameat(sfd, src_leaf.c_str(), dfd, dst_leaf.c_str());
            const int err = errno;
            ::close(sfd);
            ::close(dfd);
            errno = err;
        } else {
            rc = std::rename(src_resolved.c_str(), dst_resolved.c_str());
        }
        if (rc != 0)
            return file_io_fail(ev, "file-rename", dst_path, file_errno_reason(errno));
        return make_int(1);
    });
    ev.defer_std_host_prim("file-size", [&ev](const auto& a) {
        // Issue #1173: require io-read for size probes.
        if (auto denied = file_deny_io(ev, aura::compiler::security::kCapIoRead,
                                       "capability denied: io-read required");
            is_error(denied))
            return denied;
        if (a.empty() || !is_string(a[0]))
            return make_int(0);
        auto idx = as_string_idx(a[0]);
        if (idx >= ev.string_heap_.size())
            return make_int(0);
        auto& path = ev.mutable_string_at(idx);
        if (file_path_is_denied(path))
            return make_int(0);
        // Issue #3835: Restricted+MT / Strict tenant root (mirror write-file).
        std::string resolved;
        if (!ev.check_tenant_host_path(path, resolved, "file-size"))
            return make_int(0);
        if (file_read_scope_denied(ev, resolved))
            return make_int(0);
        if (!ev.host_path_policy_active()) {
            if (!file_is_regular(resolved))
                return make_int(0);
            struct stat st{};
            if (::lstat(resolved.c_str(), &st) != 0 || !S_ISREG(st.st_mode))
                return make_int(0);
            return make_int(static_cast<std::int64_t>(st.st_size));
        }
        const int fd =
            ev.open_tenant_host_fd(resolved, O_RDONLY | O_NONBLOCK | O_CLOEXEC, 0, "file-size");
        if (fd < 0)
            return make_int(0);
        struct stat st{};
        if (::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
            ::close(fd);
            return make_int(0);
        }
        const auto sz = static_cast<std::int64_t>(st.st_size);
        ::close(fd);
        return make_int(sz);
    });
}

// Issue #5033: shell / command-output — Exec-gated child processes.
void RegSplitParts::register_exec_primitives(PrimRegistrar add, Evaluator& ev) {
    ev.defer_std_host_prim("shell", [&ev](std::span<const EvalValue> a) -> EvalValue {
        // Issue #3836: force shell through require_effect(Exec) so Restricted
        // sandbox runs fiber-principal / isolation / live-mid (git-commit #2072
        // sibling). String-cap deny_exec Soft/Off (!sandbox_mode()) short-circuit
        // stays contract; effect choke only when sandbox on / production face.
        using aura::compiler::security::kEffectExec;
        if (!ev.require_effect(kEffectExec, "shell")) {
            return ev.make_refusal_error(aura::compiler::security::format_deny_reason(
                kEffectExec, ev.capability_tenant_id(), "shell"));
        }
        if (auto denied = file_deny_exec(ev, "capability denied: exec required"); is_error(denied))
            return denied;
        if (a.empty() || !is_string(a[0]))
            return make_int(-1);
        auto idx = as_string_idx(a[0]);
        if (idx >= ev.string_heap_.size())
            return make_int(-1);
        // Issue #4559: Exec pays for the spawn, not for reading another
        // principal's stamped string into argv — in-range before the jail.
        if (!ev.inrange_string_tenant_allows(idx, kEffectExec, "shell"))
            return make_int(-1);
        if (!aura::compiler::security::command_in_exec_scope(ev.string_at(idx))) {
            ev.bump_capability_denial();
            return ev.make_refusal_error("effect-denied: exec command not granted op=shell");
        }
        // Issue #4233: Restricted+MT / Strict tenant FS jail — absolute /
        // ".." / expansion-escape command tokens deny with IsolationDeny
        // tenant-path-escape + zero exec (the #3802 write-file fence on the
        // exec face); on allow the exec child chdir's under the caller's
        // tenant root (relative-only contract).
        std::string jail_root;
        if (!ev.check_tenant_exec_jail(ev.string_at(idx), jail_root, "shell"))
            return make_int(-1);
        // Issue #1582: fork+exec via /bin/sh -c, then WEXITSTATUS.
        // ::system() returns raw waitpid status (exit_code << 8 + signal),
        // which made `sh` return 256/1280/32512 for exits 1/5/127 instead
        // of the actual exit code. sh-ok? was masked (only checks == 0),
        // but `sh` was unusable for exit-code arithmetic. Mirror the
        // fork+execvp pattern from evaluator_primitives_io.cpp:381-413
        // (git-commit, #473) for proper exit-code extraction.
        int jail_sv[2] = {-1, -1};
        if (!jail_root.empty() &&
            ::socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, jail_sv) != 0)
            return make_int(-1);
        pid_t pid = ::fork();
        if (pid == 0) {
            if (jail_sv[0] >= 0)
                ::close(jail_sv[0]);
            // Issue #4233: jail cwd before exec — surviving relative-only
            // commands resolve inside the tenant root.
            if (!jail_root.empty() && ::chdir(jail_root.c_str()) != 0)
                ::_exit(::aura::scale::kOneTwentySeven);
            // Issue #4413: Landlock + stat emulation after cwd, before exec.
            if (!jail_root.empty() && !::aura::compiler::security::apply_tenant_exec_fs_jail(
                                          jail_root.c_str(), jail_sv[1]))
                ::_exit(::aura::scale::kOneTwentySeven);
            // Issue #4643: the jail does not revoke an fd the child already
            // holds, so the exec child kept the caller's stdin/stdout/
            // stderr — the shared host stdio of every other tenant. A
            // scanner-clean `cat` read the host stdin and `echo x >&2` wrote
            // the host terminal. `shell` returns the exit code, so the child
            // must not read the host stdin nor write the host terminal: point
            // all three at /dev/null after the jail, before exec.
            if (!jail_root.empty() && !::aura::compiler::security::null_child_stdio_all())
                ::_exit(::aura::scale::kOneTwentySeven);
            ::execl("/bin/sh", "sh", "-c", ev.string_at(idx).c_str(), static_cast<char*>(nullptr));
            ::_exit(::aura::scale::kOneTwentySeven);
        }
        if (jail_sv[1] >= 0)
            ::close(jail_sv[1]);
        if (pid > 0) {
            if (!jail_root.empty()) {
                const int code = ::aura::compiler::security::tenant_exec_jail_reap(
                    pid, jail_sv[0], /*stdout_fd=*/-1, nullptr, jail_root.c_str());
                return make_int(code >= 0 ? static_cast<std::int64_t>(code)
                                          : static_cast<std::int64_t>(-1));
            }
            int status = 0;
            // Issue #5791: a blocking waitpid is not a safepoint. Park and
            // take deferred body sweeps between slices (fiber:join).
            if (ev.waitpid_reclaiming(static_cast<int>(pid), status) != -1 && WIFEXITED(status))
                return make_int(static_cast<std::int64_t>(WEXITSTATUS(status)));
        }
        if (jail_sv[0] >= 0)
            ::close(jail_sv[0]);
        return make_int(-1);
    });
    ev.defer_std_host_prim("command-output", [&ev](std::span<const EvalValue> a) -> EvalValue {
        // Issue #3836: require_effect(Exec) before popen — same dual-track
        // close as shell (string-cap alone skipped isolation / live mid).
        using aura::compiler::security::kEffectExec;
        if (!ev.require_effect(kEffectExec, "command-output")) {
            return ev.make_refusal_error(aura::compiler::security::format_deny_reason(
                kEffectExec, ev.capability_tenant_id(), "command-output"));
        }
        if (auto denied = file_deny_exec(ev, "capability denied: exec required"); is_error(denied))
            return denied;
        if (a.empty() || !is_string(a[0]))
            return make_void();
        auto idx = as_string_idx(a[0]);
        if (idx >= ev.string_heap_.size())
            return make_void();
        // Issue #4559: same data fence as shell — in-range before the
        // command bytes reach argv.
        if (!ev.inrange_string_tenant_allows(idx, kEffectExec, "command-output"))
            return make_void();
        auto& cmd = ev.mutable_string_at(idx);
        if (!aura::compiler::security::command_in_exec_scope(cmd)) {
            ev.bump_capability_denial();
            return ev.make_refusal_error(
                "effect-denied: exec command not granted op=command-output");
        }
        // Issue #4233: Restricted+MT / Strict tenant FS jail — same
        // fence as shell above (IsolationDeny tenant-path-escape, zero
        // exec). popen gives no pre-exec hook for the child chdir, so
        // capture runs through the shared fork+pipe pattern (#473
        // sibling) and the child is jailed under the caller's tenant
        // root before execl; stdout capture + trailing-newline trim
        // stay contract.
        std::string jail_root;
        if (!ev.check_tenant_exec_jail(cmd, jail_root, "command-output"))
            return make_void();
        int pfd[2];
        if (::pipe2(pfd, O_CLOEXEC) != 0)
            return make_void();
        int jail_sv[2] = {-1, -1};
        if (!jail_root.empty() &&
            ::socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, jail_sv) != 0) {
            ::close(pfd[0]);
            ::close(pfd[1]);
            return make_void();
        }
        std::string result;
        pid_t pid = ::fork();
        if (pid < 0) {
            ::close(pfd[0]);
            ::close(pfd[1]);
            if (jail_sv[0] >= 0)
                ::close(jail_sv[0]);
            if (jail_sv[1] >= 0)
                ::close(jail_sv[1]);
            return make_void();
        }
        if (pid == 0) {
            if (jail_sv[0] >= 0)
                ::close(jail_sv[0]);
            // Issue #4233: jail cwd before exec — surviving relative-only
            // commands resolve inside the tenant root.
            if (!jail_root.empty() && ::chdir(jail_root.c_str()) != 0)
                ::_exit(::aura::scale::kOneTwentySeven);
            ::close(pfd[0]);
            ::dup2(pfd[1], STDOUT_FILENO);
            ::close(pfd[1]);
            // Issue #4413: Landlock + stat emulation after the stdout pipe.
            if (!jail_root.empty() && !::aura::compiler::security::apply_tenant_exec_fs_jail(
                                          jail_root.c_str(), jail_sv[1]))
                ::_exit(::aura::scale::kOneTwentySeven);
            // Issue #4643: the capture pipe stays on stdout; stdin and
            // stderr go to /dev/null. The jail does not revoke an fd the
            // child already holds, so a scanner-clean `cat` read the
            // host stdin and the child wrote the host stderr — the
            // shared host stdio of every other tenant.
            if (!jail_root.empty() && !::aura::compiler::security::null_child_stdio_keep_stdout())
                ::_exit(::aura::scale::kOneTwentySeven);
            ::execl("/bin/sh", "sh", "-c", cmd.c_str(), static_cast<char*>(nullptr));
            ::_exit(::aura::scale::kOneTwentySeven);
        }
        ::close(pfd[1]);
        if (jail_sv[1] >= 0)
            ::close(jail_sv[1]);
        if (!jail_root.empty()) {
            (void)::aura::compiler::security::tenant_exec_jail_reap(pid, jail_sv[0], pfd[0],
                                                                    &result, jail_root.c_str());
        } else {
            // Issue #5791: the capture read blocks until the child closes
            // stdout, which for a silent command is the whole waitpid.
            ev.read_fd_reclaiming(pfd[0], result);
            ::close(pfd[0]);
            int status = 0;
            (void)ev.waitpid_reclaiming(static_cast<int>(pid), status);
        }
        if (!result.empty() && result.back() == '\n')
            result.pop_back();
        auto sid = ev.string_heap_.mint(std::move(result));
        return make_string(sid);
    });
}

// Issue #5033: directory-list — io-read directory enumeration.
void RegSplitParts::register_directory_list_primitive(PrimRegistrar add, Evaluator& ev) {
    ev.defer_std_host_prim("directory-list", [&ev](std::span<const EvalValue> a) {
        // Issue #1162: directory listing is io-read (info disclosure).
        if (auto denied = file_deny_io(ev, aura::compiler::security::kCapIoRead,
                                       "capability denied: io-read required");
            is_error(denied))
            return denied;
        if (a.empty() || !is_string(a[0]))
            return make_void();
        auto idx = as_string_idx(a[0]);
        if (idx >= ev.string_heap_.size())
            return make_void();
        auto& dir_path = ev.mutable_string_at(idx);
        if (file_path_is_denied(dir_path))
            return make_void();
        // Issue #3835: Restricted+MT / Strict tenant root (mirror
        // write-file).
        std::string resolved;
        if (!ev.check_tenant_host_path(dir_path, resolved, "directory-list"))
            return make_void();
        if (file_read_scope_denied(ev, resolved))
            return ev.make_refusal_error(
                aura::compiler::security::read_scope_deny_reason("directory-list", dir_path));
        EvalValue result = make_void();
        DIR* dir = nullptr;
        if (!ev.host_path_policy_active())
            dir = opendir(resolved.c_str());
        else {
            const int dirfd = ev.open_tenant_host_fd(resolved, O_RDONLY | O_DIRECTORY | O_CLOEXEC,
                                                     0, "directory-list");
            if (dirfd < 0)
                return make_void();
            dir = ::fdopendir(dirfd);
            if (!dir)
                ::close(dirfd);
        }
        if (!dir)
            return make_void();
        struct dirent* entry;
        while ((entry = readdir(dir)) != nullptr) {
            std::string name(entry->d_name);
            if (name == "." || name == "..")
                continue;
            auto sid = ev.string_heap_.mint(name);
            auto pid = ev.pairs_.size();
            ev.pairs_.push_back({make_string(sid), result});
            result = make_pair(pid);
        }
        closedir(dir);
        return result;
    });
}

} // namespace aura::compiler::primitives_detail