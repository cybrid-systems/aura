// evaluator_primitives_types.cpp — P0 step 22: declare-type / module-sig / hot-swap primitives
// aura.compiler.evaluator module partition; registered via evaluator_ctor.cpp.

module;
#include "core/scale_constants.hh"

#include <cerrno>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#include "runtime_shared.h"
#include "write_scope.hh"                  // #4912
#include "core/transparent_string_hash.hh" // C++20 heterogeneous-lookup hash for std::unordered_map<std::string, V>
#include "compiler/chunk_io.hh"    // #4936 std::array file chunks
#include "security_capabilities.h" // Issue #5494: Write gate

module aura.compiler.evaluator;

import std;
import aura.core.ast;
import aura.core.arena;
import aura.core.type;
import aura.compiler.value;
import aura.compiler.type_checker;
import aura.parser.parser;
import aura.diag;

namespace {

// Issue #4414: open of a path that already passed check_tenant_host_path.
// O_NOFOLLOW fails the final component (ELOOP) so a swapped symlink is
// not read. Missing files fail the same way the old ifstream did.
[[nodiscard]] bool read_regular_nofollow(const std::string& path, std::string& out,
                                         aura::compiler::Evaluator& ev, std::string_view op) {
    out.clear();
    const int fd = ev.host_path_policy_active()
                       ? ev.open_tenant_host_fd(path, O_RDONLY | O_CLOEXEC, 0, op)
                       : ::open(path.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0)
        return false;
    struct stat st{};
    if (::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
        ::close(fd);
        return false;
    }
    if (!aura::compiler::io::append_fd(fd, out)) {
        ::close(fd);
        return false;
    }
    ::close(fd);
    return true;
}

// Issue #4414: create/trunc of a checked .aura-type sibling. O_NOFOLLOW
// refuses a final symlink, so the target is not truncated.
[[nodiscard]] bool write_regular_nofollow(const std::string& path, std::string_view data,
                                          aura::compiler::Evaluator& ev, std::string_view op) {
    const int fd =
        ev.host_path_policy_active()
            ? ev.open_tenant_host_fd(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644, op)
            : ::open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW | O_CLOEXEC, 0644);
    if (fd < 0)
        return false;
    struct stat st{};
    if (::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
        ::close(fd);
        return false;
    }
    const char* p = data.data();
    std::size_t left = data.size();
    while (left > 0) {
        const auto n = ::write(fd, p, left);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            ::close(fd);
            return false;
        }
        if (n == 0) {
            ::close(fd);
            return false;
        }
        p += n;
        left -= static_cast<std::size_t>(n);
    }
    ::close(fd);
    return true;
}

} // namespace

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

// Issue #5945: canonical type-expression printer for .aura-type files.
// Uses the same `(-> …)`, `(List T)`, `(Vector T)`, `(Hash K V)`,
// `(Variant …)`, `(forall a …)` syntax the signature loader/injector parse.
static std::string format_sig_type(aura::core::TypeRegistry& treg, aura::core::TypeId t,
                                   int depth = 0) {
    if (!t.valid() || depth > ::aura::scale::kTwentyFour)
        return "Any";
    using aura::core::TypeTag;
    switch (treg.tag_of(t)) {
        case TypeTag::INT:
            return "Int";
        case TypeTag::BOOL:
            return "Bool";
        case TypeTag::STRING:
            return "String";
        case TypeTag::FLOAT:
            return "Float";
        case TypeTag::VOID:
            return "Void";
        case TypeTag::DYNAMIC:
            return "Any";
        case TypeTag::TYPE_VAR: {
            auto name = treg.name_of(t);
            if (name.empty() || (name.size() > 3 && name.substr(0, 3) == "__t"))
                return "Any";
            return std::string(name);
        }
        case TypeTag::FUNC: {
            // Collapse the homogeneous pair chain produced by (list …):
            // (a -> (a -> … -> Any)) prints as (List a).
            {
                std::vector<aura::core::TypeId> elems;
                aura::core::TypeId cur = t;
                bool chain = true;
                while (chain) {
                    auto* f = treg.func_of(cur);
                    if (f == nullptr || f->args.size() != 1) {
                        chain = false;
                        break;
                    }
                    elems.push_back(f->args[0]);
                    cur = f->ret;
                    if (treg.tag_of(cur) == TypeTag::DYNAMIC)
                        break;
                }
                if (chain && elems.size() >= 1 && treg.tag_of(cur) == TypeTag::DYNAMIC) {
                    const auto first = format_sig_type(treg, elems[0], depth + 1);
                    bool same = true;
                    for (auto e : elems)
                        if (format_sig_type(treg, e, depth + 1) != first) {
                            same = false;
                            break;
                        }
                    if (same)
                        return "(List " + first + ")";
                }
            }
            auto* ft = treg.func_of(t);
            if (ft == nullptr)
                return "Any";
            std::string out = "(->";
            for (auto a : ft->args)
                out += " " + format_sig_type(treg, a, depth + 1);
            out += " " + format_sig_type(treg, ft->ret, depth + 1) + ")";
            return out;
        }
        case TypeTag::FORALL: {
            auto* f = treg.forall_of(t);
            if (f == nullptr)
                return "Any";
            auto vname = treg.name_of(f->var);
            std::string v = (!vname.empty() && !(vname.size() > 3 && vname.substr(0, 3) == "__t"))
                                ? std::string(vname)
                                : std::string("a");
            return "(forall " + v + " " + format_sig_type(treg, f->body, depth + 1) + ")";
        }
        case TypeTag::LINEAR: {
            auto* l = treg.linear_of(t);
            return l == nullptr ? "Any"
                                : "(Linear " + format_sig_type(treg, l->inner, depth + 1) + ")";
        }
        case TypeTag::VARIANT: {
            auto* vt = treg.variant_of(t);
            if (vt == nullptr)
                return std::string(treg.format_type(t));
            std::string out = "(Variant";
            for (auto& [name, fields] : vt->variants) {
                out += " (" + name;
                for (auto f : fields)
                    out += " " + format_sig_type(treg, f, depth + 1);
                out += ")";
            }
            return out + ")";
        }
        case TypeTag::VECTOR:
            return std::string(treg.format_type(t));
        case TypeTag::HASH:
            return std::string(treg.format_type(t));
        default:
            return std::string(treg.format_type(t));
    }
}

static std::string signature_for_value(aura::core::TypeRegistry& treg,
                                       aura::core::TypeId val_type) {
    if (treg.func_of(val_type) != nullptr || treg.forall_of(val_type) != nullptr) {
        std::unordered_set<std::string> seen;
        std::vector<aura::core::TypeId> fvs;
        for (auto fv : treg.free_vars(val_type)) {
            if (treg.tag_of(fv) != aura::core::TypeTag::TYPE_VAR || fv.index == 0)
                continue;
            auto nm = treg.name_of(fv);
            if (nm.empty() || (nm.size() > 3 && nm.substr(0, 3) == "__t"))
                continue;
            if (seen.insert(std::string(nm)).second)
                fvs.push_back(fv);
        }
        for (auto it = fvs.rbegin(); it != fvs.rend(); ++it)
            val_type = treg.register_forall(*it, val_type);
    }
    return format_sig_type(treg, val_type, 0);
}

void RegSplitParts::register_declare_type_primitive(PrimRegistrar add, Evaluator& ev) {
    // 示例: (declare-type add "Int Int" "Int") → add: (Int, Int) -> Int
    // 这些签名在 typecheck-current 时注入到类型环境中。
    add("declare-type", [&ev](std::span<const EvalValue> a) -> EvalValue {
        if (a.size() < 3 || !is_string(a[0]) || !is_string(a[1]) || !is_string(a[2]))
            return make_bool(false);
        auto name_idx = as_string_idx(a[0]);
        auto params_idx = as_string_idx(a[1]);
        auto ret_idx = as_string_idx(a[2]);
        if (name_idx >= ev.string_heap_.size() || params_idx >= ev.string_heap_.size() ||
            ret_idx >= ev.string_heap_.size())
            return make_bool(false);
        ev.declared_type_sigs_[ev.string_at(name_idx)] = {.type_str = ev.string_at(params_idx) +
                                                                      "|" + ev.string_at(ret_idx),
                                                          .module_file = "",
                                                          .resolved = false};
        return make_bool(true);
    });
}

void RegSplitParts::register_generate_type_sigs_primitive(PrimRegistrar add, Evaluator& ev) {
    // (generate-type-sigs "module-path") — 类型推断并生成 .aura-type 文件
    // 解析模块文件，对其中每个 export 的函数进行类型推断，
    // 生成同名的 .aura-type 签名文件。
    // 示例: (generate-type-sigs "helper.aura") → helper.aura-type
    add("generate-type-sigs", [&ev](std::span<const EvalValue> a) -> EvalValue {
        // Issue #5494: this primitive writes a .aura-type sibling; it needs
        // the same Write effect as write-file, not just the path scope.
        using aura::compiler::security::kEffectWrite;
        if (!ev.require_effect(kEffectWrite, "generate-type-sigs")) {
            return ev.make_refusal_error(aura::compiler::security::format_deny_reason(
                kEffectWrite, ev.capability_tenant_id(), "generate-type-sigs"));
        }
        if (a.empty() || !is_string(a[0]))
            return make_bool(false);
        auto idx = as_string_idx(a[0]);
        if (idx >= ev.string_heap_.size())
            return make_bool(false);
        const std::string caller = ev.string_at(idx);
        // Issue #4399: fence before any read or .aura-type write. Deny →
        // #f, zero bytes. An active allow is already a lexical absolute
        // under the caller tenant root. resolve_module_path realpaths
        // that absolute (symlink follow) and, on a relative input, searches
        // CWD / AURA_PATH / ../lib — host IO the jail must not reopen.
        // Passthrough (Soft/Off / single-tenant Restricted) keeps the search.
        std::string gated;
        if (!ev.check_tenant_host_path(caller, gated, "generate-type-sigs"))
            return make_bool(false);
        std::string path =
            ev.host_path_policy_active() ? std::move(gated) : ev.resolve_module_path(gated);
        if (path.empty()) {
            std::println(std::cerr, "generate-type-sigs: cannot resolve '{}'", caller);
            return make_bool(false);
        }

        // 读取并解析模块文件. Issue #4414: O_NOFOLLOW on the checked path.
        std::string content;
        if (!read_regular_nofollow(path, content, ev, "generate-type-sigs")) {
            std::println(std::cerr, "generate-type-sigs: cannot open '{}'", path);
            return make_bool(false);
        }
        if (content.empty())
            return make_bool(false);

        aura::ast::ASTArena local_arena;
        auto alloc = local_arena.allocator();
        aura::ast::StringPool pool(alloc);
        aura::ast::FlatAST flat(alloc);
        auto pr = aura::parser::parse_to_flat(content, flat, pool);
        if (!pr.success || pr.root == aura::ast::NULL_NODE) {
            std::println(std::cerr, "generate-type-sigs: parse error");
            return make_bool(false);
        }
        flat.root = pr.root;

        // 类型推断
        aura::core::TypeRegistry treg;
        aura::compiler::TypeChecker tc(treg);
        aura::diag::DiagnosticCollector diag;
        tc.infer_flat(flat, pool, flat.root, diag);

        // 扫描所有 Define 节点，收集名称
        // 如果模块有 (export ...) 声明，只输出 export 的函数
        std::unordered_set<std::string> export_set;
        for (aura::ast::NodeId nid = 0; nid < flat.size(); ++nid) {
            auto nv = flat.get(nid);
            if (nv.tag == aura::ast::NodeTag::Export) {
                for (auto cid : nv.children) {
                    auto cv = flat.get(cid);
                    if (cv.tag == aura::ast::NodeTag::Variable)
                        export_set.insert(std::string(pool.resolve(cv.sym_id)));
                }
            }
        }

        std::vector<std::string> fn_names;
        std::unordered_map<std::string, aura::ast::NodeId, aura::core::TransparentStringHash,
                           std::equal_to<>>
            define_map;
        for (aura::ast::NodeId nid = 0; nid < flat.size(); ++nid) {
            auto nv = flat.get(nid);
            if (nv.tag == aura::ast::NodeTag::Define) {
                auto name = std::string(pool.resolve(nv.sym_id));
                define_map[name] = nid;
                if (export_set.empty() || export_set.count(name))
                    fn_names.push_back(name);
            }
        }

        // 生成类型签名文件
        auto type_sig_path = path;
        {
            auto dot_pos = type_sig_path.rfind('.');
            if (dot_pos != std::string::npos)
                type_sig_path = type_sig_path.substr(0, dot_pos) + ".aura-type";
        }

        auto type_name_for = [&](aura::core::TypeId t) -> std::string {
            return format_sig_type(treg, t, 0);
        };

        std::string body = ";; aura-type-format 2\n";
        std::size_t written = 0;
        for (auto& name : fn_names) {
            auto it = define_map.find(name);
            if (it == define_map.end())
                continue;
            auto def_v = flat.get(it->second);
            if (!def_v.children.empty()) {
                auto val_id = def_v.child(0);
                // 对 define 的值显式进行类型推断（define 自身不遍历子节点）
                // 使用 tc 在同一个 TypeRegistry 中推断类型
                auto val_type = tc.infer_flat(flat, pool, val_id, diag);
                if (val_type.valid() && val_type.index != 0) {
                    body += name;
                    body += ": ";
                    body += signature_for_value(treg, val_type);
                    body += "\n";
                    ++written;
                }
            }
        }

        // Issue #4414: fence the derived sibling before create. A pre-placed
        // .aura-type symlink is tenant-path-escape and is not truncated.
        // The create itself is O_NOFOLLOW (write_regular_nofollow).
        std::string type_gated;
        if (!ev.check_tenant_host_path(type_sig_path, type_gated, "generate-type-sigs"))
            return make_bool(false);
        // Issue #4912: write-scoped session → no sibling outside the roots.
        if (!aura::compiler::security::path_in_write_scope(type_gated)) {
            ev.bump_capability_denial();
            return make_bool(false);
        }
        if (!write_regular_nofollow(type_gated, body, ev, "generate-type-sigs")) {
            std::println(std::cerr, "generate-type-sigs: cannot write '{}'", type_gated);
            return make_bool(false);
        }

        // 写入成功后，失效模块缓存强制下次 require 重新加载
        // 这样 .aura-type 文件才能在后续的 require 中被读取。
        // pre_exec_requires 可能在 generate-type-sigs 之前加载了模块。
        auto cache_it = ev.module_cache_.find(path);
        if (cache_it != ev.module_cache_.end()) {
            ev.module_cache_.erase(cache_it);
        }

        std::println(std::cerr, "generate-type-sigs: wrote {} types to '{}'", written, type_gated);
        return make_bool(written > 0);
    });
}

void RegSplitParts::register_check_module_signature_primitive(PrimRegistrar add, Evaluator& ev) {
    // (check-module-signature "module-path")
    // 加载模块，对其每个 define 的函数进行类型推断，
    // 然后与 .aura-type 中的声明签名进行比对。
    // 输出不一致的诊断结果（不修改文件）。
    add("check-module-signature", [&ev](std::span<const EvalValue> a) -> EvalValue {
        if (a.empty() || !is_string(a[0]))
            return make_bool(false);
        auto idx = as_string_idx(a[0]);
        if (idx >= ev.string_heap_.size())
            return make_bool(false);
        const std::string caller = ev.string_at(idx);
        // Issue #4414: same fence as generate-type-sigs. Active policy uses
        // the gated absolute only — resolve_module_path would search CWD /
        // AURA_PATH / ../lib. Deny → #f, zero read of both files.
        std::string gated;
        if (!ev.check_tenant_host_path(caller, gated, "check-module-signature"))
            return make_bool(false);
        std::string path =
            ev.host_path_policy_active() ? std::move(gated) : ev.resolve_module_path(gated);
        if (path.empty()) {
            std::println(std::cerr, "check-module-signature: cannot resolve '{}'", caller);
            return make_bool(false);
        }

        // 读取并解析模块文件. Issue #4414: O_NOFOLLOW on the checked path.
        std::string content;
        if (!read_regular_nofollow(path, content, ev, "check-module-signature")) {
            std::println(std::cerr, "check-module-signature: cannot open '{}'", path);
            return make_bool(false);
        }
        if (content.empty())
            return make_bool(false);

        aura::ast::ASTArena local_arena;
        auto alloc = local_arena.allocator();
        aura::ast::StringPool pool(alloc);
        aura::ast::FlatAST flat(alloc);
        auto pr = aura::parser::parse_to_flat(content, flat, pool);
        if (!pr.success || pr.root == aura::ast::NULL_NODE) {
            std::println(std::cerr, "check-module-signature: parse error");
            return make_bool(false);
        }
        flat.root = pr.root;

        // 类型推断：对每个 define 的值进行类型推断
        struct FnInfo {
            std::string name;
            std::string inferred_type;
        };
        std::vector<FnInfo> fn_infos;

        aura::core::TypeRegistry treg;
        aura::compiler::TypeChecker tc(treg);
        aura::diag::DiagnosticCollector diag;
        tc.infer_flat(flat, pool, flat.root, diag);

        for (aura::ast::NodeId nid = 0; nid < flat.size(); ++nid) {
            auto nv = flat.get(nid);
            if (nv.tag == aura::ast::NodeTag::Define) {
                auto name = std::string(pool.resolve(nv.sym_id));
                if (!nv.children.empty()) {
                    auto val_id = nv.child(0);
                    auto val_type = tc.infer_flat(flat, pool, val_id, diag);
                    if (val_type.valid() && val_type.index != 0) {
                        fn_infos.push_back({name, signature_for_value(treg, val_type)});
                    }
                }
            }
        }

        // 读取 .aura-type 文件
        auto sig_path = path;
        {
            auto dot = sig_path.rfind('.');
            if (dot != std::string::npos)
                sig_path = sig_path.substr(0, dot) + ".aura-type";
        }

        struct SigDecl {
            std::string name;
            std::string decl_type;
        };
        std::vector<SigDecl> sig_decls;

        // Issue #4414: the derived .aura-type is its own host open. A
        // pre-placed symlink is tenant-path-escape (zero read). A missing
        // sig file stays zero decls — not a deny.
        std::string sig_gated;
        if (!ev.check_tenant_host_path(sig_path, sig_gated, "check-module-signature"))
            return make_bool(false);
        std::string sig_text;
        if (read_regular_nofollow(sig_gated, sig_text, ev, "check-module-signature")) {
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
                        if (ver != "2")
                            std::println(std::cerr,
                                         "check-module-signature: unsupported signature format "
                                         "'{}' (reading v1/v2 syntax)",
                                         ver);
                    }
                    first_line = false;
                    continue;
                }
                first_line = false;
                auto colon = line.find(':');
                if (colon == std::string::npos)
                    continue;
                auto name = line.substr(0, colon);
                name.erase(name.find_last_not_of(" \t") + 1);
                auto rest = line.substr(colon + 1);
                rest.erase(0, rest.find_first_not_of(" \t"));
                rest.erase(rest.find_last_not_of(" \t") + 1);
                if (!name.empty() && !rest.empty())
                    sig_decls.push_back({name, rest});
            }
        }

        // 比对：每个 decl 必须在 inferred 中找到匹配的
        // 类型字符串精确匹配（eg: "Int Int -> Int"）
        std::size_t matched = 0, mismatched = 0, missing = 0;
        for (auto& sd : sig_decls) {
            bool found = false;
            bool match = false;
            std::string inferred;
            for (auto& fi : fn_infos) {
                if (fi.name == sd.name) {
                    found = true;
                    inferred = fi.inferred_type;
                    match = (inferred == sd.decl_type);
                    break;
                }
            }
            if (!found) {
                std::println(std::cerr, "  MISSING '{}' in module (declared but not defined)",
                             sd.name);
                ++missing;
            } else if (!match) {
                std::println(std::cerr, "  MISMATCH '{}': declared '{}', inferred '{}'", sd.name,
                             sd.decl_type, inferred);
                ++mismatched;
            } else {
                ++matched;
            }
        }

        std::println(std::cerr, "check-module-signature: {}/{}/{} matched/mismatched/missing",
                     matched, mismatched, missing);
        return make_bool(matched > 0 || (mismatched == 0 && missing == 0));
    });
}

void register_type_primitives(PrimRegistrar add, Evaluator& ev) {
    RegSplitParts::register_declare_type_primitive(add, ev);
    RegSplitParts::register_generate_type_sigs_primitive(add, ev);
    RegSplitParts::register_check_module_signature_primitive(add, ev);
}

void register_hot_swap_primitives(PrimRegistrar add, Evaluator& ev) {

    // ═══════════════════════════════════════════════════════════════
    // (mutate :hot-swap-fn "name" "new-source") → #t / #f
    // Replaces the body of an existing function while keeping its id.
    // Closures referencing the function will use the new code on next call.
    // Requires the CompilerService to have set a hot-swap callback.
    ev.primitives().add_hidden("mw:hot-swap-fn", [&ev](std::span<const EvalValue> a) -> EvalValue {
        if (a.size() != 2 || !is_string(a[0]) || !is_string(a[1]))
            return make_bool(false);
        auto ni = as_string_idx(a[0]);
        auto si = as_string_idx(a[1]);
        if (ni >= ev.string_heap_.size() || si >= ev.string_heap_.size())
            return make_bool(false);
        if (!ev.hot_swap_fn_) {
            // No callback set — hot-swap not available in this context
            return make_bool(false);
        }
        const std::string& name = ev.string_at(ni);
        const std::string& new_source = ev.string_at(si);
        bool ok = false;
        try {
            ok = ev.hot_swap_fn_(name, new_source);
        } catch (...) {
            // [SILENCE-PRIM-#615] hot_swap_fn_ is a user-supplied
            // callback; swallowing ensures a misbehaving callback
            // can't crash the host. ok=false is the documented
            // failure signal returned to the caller.
            ok = false;
        }
        // Issue #1637: closed-loop panic checkpoint restore on hot-swap
        // deopt. Even when the hot-swap itself fails (ok=false), a
        // pending panic checkpoint may still be left from a prior
        // mutation, so we unconditionally run the restore — the
        // underlying method early-returns when no checkpoint is pending
        // (no-op + negligible cost on the steady-state hot-swap path).
        // Wired through restore_panic_checkpoint_on_hot_swap_if_needed
        // in evaluator_workspace_tree.cpp (truncate env_frames +
        // env_generation bump + invalidate_post_rollback_env_frames +
        // walk_active_closures bridge refresh + clear_panic_checkpoint).
        ev.restore_panic_checkpoint_on_hot_swap_if_needed();
        return make_bool(ok);
    });
}

} // namespace aura::compiler::primitives_detail
