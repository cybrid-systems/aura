// evaluator_primitives_eval.cpp — P0 step 21: set-code / eval / typecheck EDSL primitives
// aura.compiler.evaluator module partition; registered via evaluator_primitives_registry.cpp.

module;
#include "core/scale_constants.hh"
#include "compiler/lock_order_audit.h"
#include <atomic>               // Issue #4717: atomic_ref coverage counters
#include "rebind_phase_stats.h" // per-phase rebind timing (opt-in)

#include <fcntl.h>
#include <unistd.h>
#include "runtime_shared.h"
#include "messaging_bridge.h"
#include "prim_names.h"            // #904
#include "security_capabilities.h" // Issue #2485: kCapIoRead for load
#include "read_scope.hh"           // Issue #6240 read:DIR/
#include "core/transparent_string_hash.hh" // C++20 heterogeneous-lookup hash for std::unordered_map<std::string, V>
#include "core/ownership.hh"                // #4936 unique_file / immortal<T>
#include "core/workspace_epoch.hh"          // Issue #3691: bump_mutation_epoch on set-code
#include "core/capability_model.hh"         // Issue #5894: rebind grant + audit reason
#include "core/security_event.hh"           // Issue #5894: workspace-from-source audit
#include "core/security_event_wal.hh"       // Issue #5894: durable posture row
#include "typed_mutation_audit.h"           // Issue #4315: production_defaults_active on set-code
#include "compiler/mark_all_owner_clear.hh" // Issue #4360: set-code clears IR owners
#include "float_repr.hh"                    // Issue #4746: one decimal spelling (#4468)
#include "compiler/chunk_io.hh"             // #4936 std::array file chunks
#include "compiler/form_split.hh"           // #5239: single form splitter
#include "codec_inflight_roots.hh"          // #5294: defer marks while eval builds a program

#include "core/runtime_config.hh"
module aura.compiler.evaluator;

import std;
import aura.core.ast;
import aura.core.ast_unparse; // Issue #2922: unparse_to_string (no Evaluator dep)
import aura.core.type;
import aura.core.lifetime_pin; // Issue #2363: GeneralObjectPin adopt on intermediate create
import aura.compiler.value;
import aura.compiler.type_checker;
import aura.parser.parser;
import aura.parser.lexer; // Issue #4746: datum reader walks the shared lexer
import aura.diag;

// Issue #4078: production expand deny must not eval_flat the refused tree.
extern "C" int aura_hygiene_expand_deny_blocks_eval(void) noexcept;
extern "C" const char* aura_macro_hygiene_last_limit_reason_string(void) noexcept;

namespace {
[[nodiscard]] const char* hygiene_expand_deny_why() noexcept {
    if (!aura_hygiene_expand_deny_blocks_eval())
        return nullptr;
    const char* why = aura_macro_hygiene_last_limit_reason_string();
    if (why == nullptr || why[0] == '\0')
        return "hygiene-pass-limit";
    // Issue #4876: (eval ...) / (load ...) surface this as the error
    // value a try/catch sees: give the actionable text, not the sentinel.
    // kMacroSelfEvoDenyMessage views a string literal (NUL-terminated).
    if (std::string_view(why) == "capability-deny")
        return aura::compiler::security::kMacroSelfEvoDenyMessage.data();
    return why;
}
} // namespace

namespace aura::compiler {

// Issue #4859: the (eval ...) program registry. The map holds WEAK handles
// only: the program is owned by the closures / macros that name it, so an
// eval'd program is reclaimed as soon as its LAST holder is gone instead
// of at ~Evaluator (#4359) or "forever when the tree held a Lambda"
// (#4854 — the ~12 KB-per-eval growth this issue is about).
void Evaluator::register_eval_program(const std::shared_ptr<EvalProgram>& program) {
    if (!program || !program->flat || !program->pool)
        return;
    std::unique_lock<std::shared_mutex> lock(eval_program_mu_);
    // Sweep the programs whose last holder is gone: their weak handle has
    // expired, so nothing can reach them any more. Keeps the table at
    // (live programs + 1) entries instead of growing per eval.
    for (auto it = eval_programs_.begin(); it != eval_programs_.end();) {
        if (it->second.expired())
            it = eval_programs_.erase(it);
        else
            ++it;
    }
    eval_programs_[program->pool.get()] = program;
}

std::shared_ptr<EvalProgram>
Evaluator::eval_program_for_pool(const aura::ast::StringPool* pool) const {
    if (!pool)
        return nullptr;
    std::shared_lock<std::shared_mutex> lock(eval_program_mu_);
    auto it = eval_programs_.find(pool);
    if (it == eval_programs_.end())
        return nullptr;
    return it->second.lock();
}

// Issue #5894: register a file / -e / --load program as the rebind workspace
// without Effect::Mutate. set-code still pays Mutate. The posture row is the
// audit; a later (mutate :rebind ...) allow joins the same reason.
bool Evaluator::adopt_loaded_source_workspace(std::string_view src) {
    using aura::core::capability::kRebindGrantReason;
    using aura::core::capability::rebind_grant_is_armed;
    if (!rebind_grant_is_armed())
        return false;
    if (src.empty())
        return false;
    if (workspace_flat_ != nullptr && workspace_pool_ != nullptr)
        return true;
    auto alloc = arena_->allocator();
    auto* saved_pool = workspace_pool_;
    auto* saved_flat = workspace_flat_;
    auto* pool_ptr = arena_->create_with_cover<aura::ast::StringPool>(
        reinterpret_cast<void**>(&workspace_pool_), nullptr, alloc);
    auto* flat_ptr = arena_->create_with_cover<aura::ast::FlatAST>(
        reinterpret_cast<void**>(&workspace_flat_), nullptr, alloc);
    if (!pool_ptr || !flat_ptr) {
        workspace_pool_ = saved_pool;
        workspace_flat_ = saved_flat;
        return false;
    }
    aura::core::lifetime::GeneralObjectPin pool_pin;
    aura::core::lifetime::GeneralObjectPin flat_pin;
    if (!aura::core::lifetime::wire_general_object_create_pair_or_required_fail(
            pool_pin, flat_pin, static_cast<void*>(pool_ptr), static_cast<void*>(flat_ptr))) {
        workspace_pool_ = saved_pool;
        workspace_flat_ = saved_flat;
        return false;
    }
    const std::string text(src);
    auto pr = aura::parser::parse_to_flat(text, *flat_ptr, *pool_ptr);
    if (!pr.success || pr.root == aura::ast::NULL_NODE) {
        workspace_pool_ = saved_pool;
        workspace_flat_ = saved_flat;
        return false;
    }
    flat_ptr->root = pr.root;
    aura::diag::bind_flat_to_source_file(flat_ptr,
                                         aura::diag::register_source_file("entry.aura", text));
    workspace_flat_ = flat_ptr;
    workspace_pool_ = pool_ptr;
    invalidate_persistent_typechecker();
    note_workspace_source_text(text);
    invalidate_tag_arity_index();
    maybe_eager_rebuild_pattern_index_after_cow();
    update_shared_tree_root();
    if (::aura::core::current_mutation_epoch() == 0)
        ::aura::core::bump_mutation_epoch();
    const auto epoch = ::aura::core::current_mutation_epoch();
    const auto mid = epoch == 0 ? 1 : epoch;
    using ::aura::core::security_event::SecurityEventKind;
    using ::aura::core::security_event_wal::emit_security_event_durable;
    emit_security_event_durable(SecurityEventKind::PostureObserve,
                                static_cast<std::uint64_t>(capability_tenant_id_), mid, epoch,
                                /*bits=*/0, "workspace-from-source", kRebindGrantReason,
                                /*denied=*/false, /*fiber_id=*/0);
    return true;
}
} // namespace aura::compiler

namespace aura::compiler::primitives_detail {

using EvalValue = types::EvalValue;
using PrimRegistrar = std::function_ref<void(std::string, PrimFn)>;
using MakeErrorVal = std::function<EvalValue(const std::string&, const std::string&)>;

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

    // Issue #5315: parse_to_flat stamps file_id 0. SourceLocation::format
    // then substitutes the entry file (the caller), so a missing paren in
    // the set-code buffer was reported as the caller's script. The buffer
    // is registered as workspace.aura only after a successful install.
    // Build the diagnostic from that name, the token line/column, and the
    // parser message — the same "parse error:" word the CLI prints.
    [[nodiscard]] std::string format_set_code_parse_error(const aura::parser::FlatParseResult& pr) {
        std::string err;
        // prim_surface.py records an indented add("...") line as a registration.
        auto append_diag = [&](std::string piece) {
            if (!err.empty())
                err += "; ";
            err += std::move(piece);
        };
        if (!pr.errors.empty()) {
            for (const auto& e : pr.errors) {
                if (e.location.valid())
                    append_diag(std::format("workspace.aura:{}:{}: parse error: {}",
                                            e.location.line, e.location.column, e.message));
                else
                    append_diag(std::format("workspace.aura: parse error: {}", e.message));
            }
        } else if (!pr.error.empty()) {
            append_diag(std::format("workspace.aura: parse error: {}", pr.error));
        } else {
            append_diag("workspace.aura: parse error");
        }
        return err;
    }

    // Issue #4746: datum reader / printer recursion limits. Namespace scope
    // (not members): the reader struct below is a local class inside
    // register_eval_primitives, and a local class may not declare static
    // data members.
    constexpr int kDatumIoMaxDepth = 200;
    constexpr std::size_t kDatumIoMaxListLen = 4096;

} // namespace


// Issue #5032: the eval / typecheck / EDSL registrations that used to be one
// ~2700-line register_eval_primitives are peeled into RegSplitParts parts
// (static members of a friend struct, so Evaluator's private state stays
// reachable). Each part is one responsibility; registration order, names,
// effect/capability checks and lambda capture lifetimes are unchanged.

// Issue #4266: the single typecheck core shared by (typecheck-current) and
// (typecheck-status). `ok` is the structured status Agents branch on —
// diagnostics ride `report` text, never the boolean, so a stdlib gate can
// reject without parsing English. One traversal, one cache, one coverage
// counter — no second model.
//
// Issue #5032: a RegSplitParts static member (an Evaluator friend) because
// every `ev.` member touched below is private; a file-scope free function
// cannot reach them. Locking, the #159 Phase-5 cache, the #3082
// mutation-boundary lock note, the #3081/#3294 export-authority re-arm and
// the #159 cache write-back all keep their original semantics — this is a
// mechanical extraction, not a behavior change, for (typecheck-current).
std::optional<RegSplitParts::WorkspaceTypecheckResult>
RegSplitParts::run_workspace_typecheck(Evaluator& ev) {
    // #3082: MutationBoundary already holds workspace_mtx_ uniquely.
    // Re-taking a shared_lock on the same non-recursive mutex is EDEADLK
    // (`Resource deadlock avoided`) — same reason agent.cpp uses
    // run_typecheck_no_lock() mid-boundary.
    std::optional<Evaluator::WorkspaceSharedLock> rlock;
    if (ev.mutation_boundary_depth() == 0 && !ev.mutation_boundary_held() &&
        !ev.any_active_mutation_boundary())
        rlock.emplace(ev);
    std::atomic_ref<std::uint64_t>(ev.coverage_counters_[1])
        .fetch_add(1, std::memory_order_relaxed);
    if (!ev.workspace_flat_ || !ev.workspace_pool_)
        return std::nullopt;

    // Phase 5 (Issue #159): cache check. If the workspace is clean (no
    // dirty nodes anywhere) AND we have a cached result, reuse it. The
    // status travels with the report so (typecheck-status) cache hits
    // stay structured (#4266) — a cached report can still carry
    // diagnostics (last check errored, nothing mutated since).
    if (!ev.workspace_flat_->has_dirty_subtree(ev.workspace_flat_->root) &&
        ev.last_typecheck_result_) {
        // Issue #5250: the cached verdict carries its diagnostics too, so a
        // cache hit answers (typecheck-status) with the same list a fresh
        // traversal published.
        return WorkspaceTypecheckResult{ev.last_typecheck_ok_, *ev.last_typecheck_result_,
                                        ev.last_typecheck_diags_};
    }

    // Lazily create persistent type registry (stable TypeIds across calls)
    (void)ev.ensure_type_registry();
    auto& treg = *static_cast<aura::core::TypeRegistry*>(ev.type_registry_ptr());
    aura::compiler::TypeChecker tc(treg);
    if (ev.compiler_metrics())
        tc.set_metrics(ev.compiler_metrics());

    // Inject custom type signatures declared by declare-type
    if (!ev.declared_type_sigs_.empty()) {
        std::unordered_map<std::string, std::string, aura::core::TransparentStringHash,
                           std::equal_to<>>
            sig_map;
        std::unordered_map<std::string, std::string, aura::core::TransparentStringHash,
                           std::equal_to<>>
            mod_src_map;
        for (auto& [name, decl] : ev.declared_type_sigs_) {
            sig_map[name] = decl.type_str;
            if (!decl.module_file.empty())
                mod_src_map[name] = decl.module_file;
        }
        tc.inject_type_sigs(sig_map, mod_src_map);
    }

    aura::diag::DiagnosticCollector diag;

    // Issue #5250: the oracle's verdict must not depend on who typed the tree
    // before it. A whole-workspace install (set-code / load-file) runs every
    // define through cache_define's TypeCheckWrap pre-check, which stamps node
    // types and then *discards* the diagnostics it found (they only reach
    // stderr as a `type warning`). Those clean-but-stamped subtrees satisfy
    // InferenceEngine::synthesize_flat_try_cache, so this traversal used to
    // skip exactly the subtree that is ill-typed and report "no errors" for a
    // program the same run's --typecheck and mutate gate both reject.
    //
    // Bumping the type-cache generation makes every stamped entry stale for
    // this pass (the #412 mismatch path recomputes instead of returning the
    // cached type). The Phase-5 report cache above still short-circuits
    // repeated calls on an unchanged workspace, so the cost is one honest
    // traversal per mutation, not one per call.
    ev.workspace_flat_->bump_type_cache_generation();

    auto result =
        tc.infer_flat(*ev.workspace_flat_, *ev.workspace_pool_, ev.workspace_flat_->root, diag);
    // Issue #3081: copy infer authority so query:type / query-type-of
    // never surface a half-solved TIMEOUT cone as truth.
    // Issue #3082: do not grant_type_export_authority over mid/nested
    // provisional inflight (copy_infer refuses; persist still still).
    // Issue #3294 AC4: previous gate on tc.last_type_export_authoritative()
    // did NOT fix AC4 — the typechecker's flag is true for trivial
    // (solve returns SOLVED, line 4704 sets field=true) so the gate
    // was a no-op. AC4 was failing because face was being cleared
    // elsewhere (guard-destructor !success branch / depth-branch /
    // else-branch of copy_infer at typecheck-current). Always pass
    // true here: typecheck-current is a *re-arm* point (only on
    // outermost SOLVED success does the persist+grant path in
    // em.cpp grant; we just keep face alive on the trivial path).
    // TIMEOUT/CONFLICT face stays refused via the typechecker's own
    // last_type_export_authoritative_=false (line 4709) which the
    // AC1 explicit copy_infer(false) test exercises directly.
    ev.copy_infer_type_export_authority(true);

    // TypeChecker now writes back normalized types via synthesize_flat + infer_flat,
    // and clears per-node dirty flags. No need for post-pass cache sync.
    // Safety clear for any nodes that may have been missed.
    ev.workspace_flat_->clear_all_dirty();

    WorkspaceTypecheckResult st;
    st.report = "type: " + treg.format_type(result) + "\n";
    auto all_diags = diag.diagnostics();
    if (all_diags.empty()) {
        st.report += "no errors\n";
        st.ok = true;
    } else {
        st.report += "diagnostics:\n";
        for (auto& d : all_diags) {
            st.report +=
                "  [" + std::to_string(static_cast<int>(d.kind)) + "] " + d.format() + "\n";
        }
    }
    // Issue #5250: publish the machine-readable list alongside the text and
    // the boolean — three faces of one traversal, never a second model.
    st.diagnostics.assign(all_diags.begin(), all_diags.end());

    // Phase 5: cache the result for the next clean-workspace call —
    // report, structured status and diagnostics in parity (#4266/#5250).
    ev.last_typecheck_result_ = st.report;
    ev.last_typecheck_ok_ = st.ok;
    ev.last_typecheck_diags_ = st.diagnostics;
    return st;
}

namespace {

    bool ident_byte(unsigned char c) noexcept {
        if ((c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c == '_')
            return true;
        switch (c) {
            case '-':
            case '?':
            case '!':
            case '+':
            case '*':
            case '/':
            case '<':
            case '>':
            case '=':
            case '$':
            case '%':
                return true;
            default:
                return false;
        }
    }

    bool parse_int_token(std::string_view text, std::int64_t& out) noexcept {
        if (text.empty() || text.size() > ::aura::scale::kTwenty)
            return false;
        std::size_t i = 0;
        const bool neg = text[0] == '-';
        if (neg) {
            ++i;
            if (i == text.size())
                return false;
        }
        std::uint64_t mag = 0;
        for (; i < text.size(); ++i) {
            const unsigned char c = static_cast<unsigned char>(text[i]);
            if (c < '0' || c > '9')
                return false;
            const auto dig = static_cast<std::uint64_t>(c - '0');
            if (mag > (std::numeric_limits<std::uint64_t>::max() - dig) / 10u)
                return false;
            mag = mag * 10u + dig;
        }
        if (!neg) {
            if (mag > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max()))
                return false;
            out = static_cast<std::int64_t>(mag);
            return true;
        }
        const auto min_mag =
            static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max()) + 1u;
        if (mag > min_mag)
            return false;
        if (mag == min_mag) {
            out = std::numeric_limits<std::int64_t>::min();
            return true;
        }
        out = -static_cast<std::int64_t>(mag);
        return true;
    }

    struct IntSpan {
        std::size_t at = 0;
        std::uint32_t line = 1;
        std::uint32_t col = 1;
        std::int64_t old_num = 0;
        std::int64_t new_num = 0;
    };

    // One integer token changed. `1` versus `10` widens onto the shared
    // digits (and a shared minus) so the spans are the whole tokens.
    bool one_int_span(std::string_view old_src, std::string_view neu, IntSpan& out) noexcept {
        if (old_src.empty() || neu.empty() || old_src == neu)
            return false;
        const auto shared = std::min(old_src.size(), neu.size());
        std::size_t at = 0;
        while (at < shared && old_src[at] == neu[at])
            ++at;
        std::size_t old_end = old_src.size();
        std::size_t new_end = neu.size();
        while (old_end > at && new_end > at && old_src[old_end - 1] == neu[new_end - 1]) {
            --old_end;
            --new_end;
        }
        auto digit = [](unsigned char c) noexcept { return c >= '0' && c <= '9'; };
        while (at > 0 && digit(static_cast<unsigned char>(old_src[at - 1])))
            --at;
        if (at > 0 && old_src[at - 1] == '-')
            --at;
        while (old_end < old_src.size() && new_end < neu.size() &&
               digit(static_cast<unsigned char>(old_src[old_end])) &&
               digit(static_cast<unsigned char>(neu[new_end])) &&
               old_src[old_end] == neu[new_end]) {
            ++old_end;
            ++new_end;
        }
        if (old_end < at || new_end < at)
            return false;
        std::int64_t old_num = 0;
        std::int64_t new_num = 0;
        if (!parse_int_token(old_src.substr(at, old_end - at), old_num) ||
            !parse_int_token(neu.substr(at, new_end - at), new_num) || old_num == new_num)
            return false;
        if (at > 0 && ident_byte(static_cast<unsigned char>(old_src[at - 1])))
            return false;
        std::uint32_t line = 1;
        std::uint32_t col = 1;
        for (std::size_t p = 0; p < at; ++p) {
            if (old_src[p] == '\n') {
                ++line;
                col = 1;
            } else {
                ++col;
            }
        }
        out.at = at;
        out.line = line;
        out.col = col;
        out.old_num = old_num;
        out.new_num = new_num;
        return true;
    }

    aura::ast::NodeId find_one_literal(const aura::ast::FlatAST& flat, std::uint32_t line,
                                       std::uint32_t col, std::int64_t old_num) {
        aura::ast::NodeId found = aura::ast::NULL_NODE;
        const auto count = flat.size();
        for (std::size_t raw = 0; raw < count; ++raw) {
            const auto id = static_cast<aura::ast::NodeId>(raw);
            // Free slots are line 0. Do not call is_free_slot on this scan.
            const auto loc_line = flat.line(id);
            if (loc_line == 0 || loc_line != line || flat.col(id) != col)
                continue;
            if (flat.tag(id) != aura::ast::NodeTag::LiteralInt || flat.int_val(id) != old_num)
                continue;
            if (found != aura::ast::NULL_NODE)
                return aura::ast::NULL_NODE;
            found = id;
        }
        return found;
    }

    aura::ast::NodeId enclosing_define(const aura::ast::FlatAST& flat, aura::ast::NodeId id) {
        for (int hop = 0; hop < 8; ++hop) {
            if (id == aura::ast::NULL_NODE || id >= flat.size())
                return aura::ast::NULL_NODE;
            if (flat.tag(id) == aura::ast::NodeTag::Define)
                return id;
            const auto parent = flat.parent_of(id);
            if (parent == id || parent == aura::ast::NULL_NODE)
                return aura::ast::NULL_NODE;
            id = parent;
        }
        return aura::ast::NULL_NODE;
    }

} // namespace

// Issue #5032: the install phase of (set-code) — fresh pool/flat, parse,
// publish, dirty-mark and macro registration — peeled out so the
// registration stays under the 300-line ceiling. Every error path returns
// the rendered error with ok = false, exactly like the former inline body.
std::optional<EvalValue> RegSplitParts::set_code_install_workspace(
    Evaluator& ev, const MakeErrorVal& mev, const std::string& src, bool& ok,
    std::string& set_code_src, const std::function<void()>& destroy_defuse_index,
    const std::function<void()>& republish_workspace_define_sources,
    aura::ast::NodeId& patched_define) {
    patched_define = aura::ast::NULL_NODE;
    if (patch_one_int_set_code(ev, src, set_code_src, patched_define))
        return std::nullopt;
    auto alloc = ev.arena_->allocator();
    // Issue #4322: production required refuses both-null create
    // (#3420), so the Restricted CLI never installed a workspace
    // and the later mutate saw a session-less mid. Cover the
    // long-lived workspace members, same as CompilerService::set_code.
    // Soft: the slot register stays behind required-active.
    auto* saved_pool = ev.workspace_pool_;
    auto* saved_flat = ev.workspace_flat_;
    auto* pool_ptr = ev.arena_->create_with_cover<aura::ast::StringPool>(
        reinterpret_cast<void**>(&ev.workspace_pool_), nullptr, alloc);
    auto* flat_ptr = ev.arena_->create_with_cover<aura::ast::FlatAST>(
        reinterpret_cast<void**>(&ev.workspace_flat_), nullptr, alloc);
    if (!pool_ptr || !flat_ptr) {
        ev.workspace_pool_ = saved_pool;
        ev.workspace_flat_ = saved_flat;
        ok = false;
        return mev("general-object-pin-required",
                   "set-code: GeneralObjectPin required under production (#2891)");
    }
    // Issue #2891: GeneralObjectPin adopt on set-code create (agent
    // self-modify path). The fresh pool/flat becomes the workspace
    // (workspace_flat_ / workspace_pool_ below) — a densify-tracked
    // intermediate. Under production required mode, pin failure must
    // fail the create path closed, not just set sticky breach.
    aura::core::lifetime::GeneralObjectPin set_pool_pin;
    aura::core::lifetime::GeneralObjectPin set_flat_pin;
    if (!aura::core::lifetime::wire_general_object_create_pair_or_required_fail(
            set_pool_pin, set_flat_pin, static_cast<void*>(pool_ptr),
            static_cast<void*>(flat_ptr))) {
        ev.workspace_pool_ = saved_pool;
        ev.workspace_flat_ = saved_flat;
        ok = false;
        return mev("general-object-pin-required",
                   "set-code: GeneralObjectPin required under production (#2891)");
    }
    bool fresh_alloc = true;

    auto pr = aura::parser::parse_to_flat(src, *flat_ptr, *pool_ptr);
    if (!pr.success || pr.root == aura::ast::NULL_NODE) {
        // Issue #5315: an error value, not ("parse" . message). try/catch
        // classifies error values; begin drops an ordinary pair, so the
        // caller kept running on the previous definitions. The message
        // names workspace.aura (the buffer), not the caller's file.
        // Leave the pending record set so a later eval-current still
        // reports the failure instead of evaluating an empty install.
        const std::string err = format_set_code_parse_error(pr);
        ev.set_set_code_error("parse", err);
        std::atomic_ref<std::uint64_t>(ev.coverage_counters_[5])
            .fetch_sub(1, std::memory_order_relaxed);
        ev.workspace_pool_ = saved_pool;
        ev.workspace_flat_ = saved_flat;
        ok = false;
        return make_primitive_error(ev.string_heap_, ev.error_values_, "parse-error: " + err,
                                    ev.primitive_error_counter_ptr());
    }
    flat_ptr->root = pr.root;
    // #5235: bind the installed workspace source so type diagnostics name the
    // set-code buffer's own line, not the outer probe file (file id 0). The
    // previous flat stays bound: it is not freed on set-code and its macro
    // bodies may still be expanded.
    aura::diag::bind_flat_to_source_file(flat_ptr,
                                         aura::diag::register_source_file("workspace.aura", src));
    ev.workspace_flat_ = flat_ptr;
    ev.workspace_pool_ = pool_ptr;
    // Issue #2220: set-code replaces workspace — drop long-lived
    // TypeChecker so the next typecheck rebuilds against new AST.
    ev.invalidate_persistent_typechecker();
    // Issue #1381 / #2920: stamp source cache (valid until next mutate).
    set_code_src = src;
    ev.note_workspace_source_text(set_code_src);
    // Issue #211: invalidate the (tag, arity) index
    // when the workspace changes. (The set_workspace_flat
    // hook would do this, but set-code assigns directly
    // here, so we invalidate inline.)
    ev.invalidate_tag_arity_index();
    // Issue #490: optional eager rebuild after workspace swap.
    ev.maybe_eager_rebuild_pattern_index_after_cow();
    ev.update_shared_tree_root();
    // Invalidate def-use index (new workspace)
    // (ASAN fix #107 leak) delete the old index; without this,
    // each set-code leaks the previous DefUseIndex (~3KB each).
    destroy_defuse_index();
    // Issue #2731: persist:load is set-code of the saved source.
    // function_sources_ still names the post-save rebind until
    // this publish, so eval-current specialises the mutated body.
    republish_workspace_define_sources();
    // Phase 2: a fresh workspace means every cached define is potentially
    // changed. Mark all dirty so the next (eval-current) re-evaluates.
    // Issue #4360: this replace drops stale closure ids. An add does not.
    {
        aura::compiler::MarkAllClearsIrOwners clear_ir_owners;
        if (ev.mark_all_defines_dirty_fn_)
            ev.mark_all_defines_dirty_fn_();
    }
    // Pre-populate the v2 IR cache from the new workspace's defines.
    // For unchanged defines, this is a cache hit (skip lowering).
    // For new/changed defines, this lowers them once and stores the result.
    if (ev.pre_cache_workspace_defines_fn_)
        ev.pre_cache_workspace_defines_fn_();
    // Issue #165 follow-up: extract MacroDef nodes from the new
    // workspace and register them in the runtime `ev.macros_` registry.
    // Without this, subsequent eval("(m)") parses a fresh FlatAST
    // that has no MacroDef node, so macro_expand_all finds nothing
    // and the call resolves to an undefined variable. The fix
    // walks the workspace and inserts every MacroDef (defmacro /
    // define-hygienic-macro) into ev.macros_, mirroring what eval_flat
    // would have done if the workspace had been evaluated inline.
    {
        // set-code is single-threaded at this point (we hold
        // ev.workspace_mtx_ above), so a plain unsynchronized
        // write to ev.macros_ is fine. If concurrent set-code
        // becomes a real scenario, add a ev.macros_mtx_ in
        // evaluator.ixx alongside ev.closures_mtx_.
        //
        // Issue #230 #3: DON'T clear ev.macros_ on set-code.
        // The loop below adds/overrides macros from the new
        // workspace, but the macros registered BEFORE this
        // set-code (e.g. via (require "std/test" all:))
        // need to survive so they can still be invoked
        // after the workspace is replaced. The new
        // pool/flat pointers are fresh, but the OLD
        // pool/flat (referenced by the surviving macros)
        // is still in the arena and untouched (we no
        // longer reuse/clear it on set-code), so the
        // stored MacroDef::flat/::pool pointers are
        // valid and the macro bodies can still be cloned
        // and expanded.
        for (aura::ast::NodeId id = 0; id < flat_ptr->size(); ++id) {
            auto v = flat_ptr->get(id);
            if (v.tag != aura::ast::NodeTag::MacroDef)
                continue;
            auto macro_name = std::string(pool_ptr->resolve(v.sym_id));
            if (macro_name.empty())
                continue;
            std::vector<std::string> param_names;
            param_names.reserve(v.params.size());
            for (auto pid : v.params)
                param_names.emplace_back(pool_ptr->resolve(pid));
            auto body_id = v.children.empty() ? aura::ast::NULL_NODE : v.child(0);
            bool is_dotted = (v.int_value & 1) != 0;
            bool is_hygienic = (v.int_value & 2) != 0;
            // Issue #230 #2: bit 2 of int_val_ flags the
            // `define-hygienic-macro*` (preserved-params) variant.
            bool is_preserved = (v.int_value & 4) != 0;
            ev.macros_epoch.fetch_add(1,
                                      std::memory_order_acq_rel); // Issue #4894
            ev.macros_[macro_name] = MacroDef{std::move(param_names),
                                              is_dotted,
                                              is_hygienic,
                                              is_preserved,
                                              flat_ptr,
                                              pool_ptr,
                                              body_id};
            ev.bump_macro_gen();
            ev.note_macro_def(macro_name); // Issue #4901
            ev.macros_epoch.fetch_add(1, std::memory_order_acq_rel);
        }
    }
    return std::nullopt;
}

// Issue #5529: a one-integer edit of the stamped workspace source. set_int
// does not log and does not bump generation, so the text cache stays valid
// and the boundary can skip the O(nodes) restamp. Any other edit returns
// false with the flat unchanged.
bool RegSplitParts::patch_one_int_set_code(Evaluator& ev, const std::string& src,
                                           std::string& set_code_src,
                                           aura::ast::NodeId& patched_define) {
    patched_define = aura::ast::NULL_NODE;
    auto* flat = ev.workspace_flat_;
    auto* pool = ev.workspace_pool_;
    if (!flat || !pool || !ev.workspace_source_text_valid_ || ev.workspace_source_text_.empty() ||
        ev.workspace_source_text_generation_ != flat->generation())
        return false;
    auto& stack = ev.active_mutation_stack();
    if (stack.empty())
        return false;
    IntSpan span;
    if (!one_int_span(ev.workspace_source_text_, src, span))
        return false;
    const auto literal = find_one_literal(*flat, span.line, span.col, span.old_num);
    if (literal == aura::ast::NULL_NODE)
        return false;
    const auto define = enclosing_define(*flat, literal);
    if (define == aura::ast::NULL_NODE)
        return false;
    const auto sym = flat->sym_id(define);
    if (sym == aura::ast::INVALID_SYM)
        return false;
    const auto name_view = pool->resolve(sym);
    if (name_view.empty())
        return false;
    const std::string name(name_view);
    const auto previous = flat->int_val(literal);
    flat->set_int(literal, span.new_num);
    if (flat->int_val(literal) != span.new_num) {
        flat->set_int(literal, previous);
        return false;
    }
    flat->mark_dirty(literal);
    flat->mark_dirty(define);
    ev.note_workspace_source_text(src);
    if (ev.update_function_source_fn_) {
        auto body = aura::ast::unparse_to_string(*flat, *pool, define);
        if (!body.empty())
            ev.update_function_source_fn_(name, body);
    }
    if (ev.mark_define_dirty_fn_)
        ev.mark_define_dirty_fn_(name);
    ev.invalidate_persistent_typechecker();
    stack.back().literal_patch_quiet = true;
    set_code_src = src;
    patched_define = define;
    return true;
}

// Issue #5032: the #4598 dirty-focus IR bind of (eval-current) — rebind
// only the dirty roots when the dirty set is small, else run the full
// specialize. Peeled out of the registration for the 300-line ceiling;
// the body is the former inline block verbatim.
void RegSplitParts::eval_current_bind_dirty_lambdas(Evaluator& ev) {
    if (!ev.workspace_flat_ || !ev.workspace_pool_ || !ev.is_define_dirty_fn_) {
        ev.bind_workspace_lambda_via_ir("");
    } else {
        auto* bind_flat = ev.workspace_flat_;
        auto* bind_pool = ev.workspace_pool_;
        std::vector<std::string> dirty;
        std::size_t define_count = 0;
        for (aura::ast::NodeId id = 0; id < bind_flat->size(); ++id) {
            if (bind_flat->is_free_slot(id))
                continue;
            if (bind_flat->tag(id) != aura::ast::NodeTag::Define)
                continue;
            const auto sym = bind_flat->sym_id(id);
            if (sym == aura::ast::INVALID_SYM)
                continue;
            ++define_count;
            auto name = std::string(bind_pool->resolve(sym));
            if (name.empty() || name[0] == '_')
                continue;
            if (ev.is_define_dirty_fn_(name))
                dirty.push_back(std::move(name));
        }
        constexpr std::size_t kDirtyFocusMax = 16;
        if (dirty.empty() || dirty.size() > kDirtyFocusMax || dirty.size() * 2 > define_count) {
            ev.bind_workspace_lambda_via_ir("");
        } else {
            std::unordered_set<std::string> dirty_set(dirty.begin(), dirty.end());
            std::unordered_set<std::string> is_caller;
            if (ev.get_dependents_fn_) {
                for (const auto& n : dirty) {
                    for (const auto& c : ev.get_dependents_fn_(n)) {
                        if (!c.empty() && dirty_set.count(c) != 0)
                            is_caller.insert(c);
                    }
                }
            }
            bool bound_root = false;
            for (const auto& n : dirty) {
                if (is_caller.count(n) != 0)
                    continue;
                bound_root = true;
                ev.bind_workspace_lambda_via_ir(n);
            }
            if (!bound_root) {
                for (const auto& n : dirty)
                    ev.bind_workspace_lambda_via_ir(n);
            }
        }
    }
}

// Issue #5032: the reader-syntax printer of (datum->string), peeled out of
// the local DatumIo struct so the datum I/O registration stays under the
// 300-line ceiling. Body verbatim; recursion goes through this member.
std::optional<std::string> RegSplitParts::datum_print(Evaluator& ev, const EvalValue& v,
                                                      int depth) {
    if (depth > kDatumIoMaxDepth)
        return std::string("...");
    if (types::is_void(v))
        return std::string("()");
    if (types::is_bool(v))
        return std::string(types::as_bool(v) ? "#t" : "#f");
    if (types::is_int(v))
        return std::to_string(types::as_int(v));
    if (types::is_float(v)) {
        const auto d = types::as_float(v);
        // R7RS spellings; the reader has no non-finite literal, so
        // this is the one float shape that does not read back.
        if (!std::isfinite(d))
            return std::string(std::isnan(d) ? "+nan.0" : (d > 0 ? "+inf.0" : "-inf.0"));
        // #4468's single decimal spelling: shortest form that
        // reads back as the same double, with the ".0" guard that
        // keeps an integer-valued float inexact.
        return aura::compiler::format_float_shortest(d);
    }
    if (types::is_string(v)) {
        const auto idx = types::as_string_idx(v);
        if (idx >= ev.string_heap_.size())
            return std::nullopt;
        const std::string text(ev.string_at(idx));
        std::string out = "\"";
        for (const unsigned char c : text) {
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
                case '\t':
                    out += "\\t";
                    break;
                case '\r':
                    out += "\\r";
                    break;
                default:
                    if (c < ::aura::scale::kMask20 || c == 0x7f) {
                        out += std::format("\\x{:02x}", static_cast<unsigned>(c));
                    } else {
                        out += static_cast<char>(c);
                    }
                    break;
            }
        }
        out += '"';
        return out;
    }
    if (types::is_symbol(v)) {
        const auto idx = types::as_symbol_idx(v);
        std::shared_lock<std::shared_mutex> lock(ev.symbol_table_mtx_);
        if (idx >= ev.symbol_table_.size())
            return std::nullopt;
        return ev.symbol_table_[idx];
    }
    if (types::is_keyword(v)) {
        const auto idx = types::as_keyword_idx(v);
        std::scoped_lock lock(ev.keyword_table_mtx_);
        if (idx >= ev.keyword_table_.size())
            return std::nullopt;
        // keyword_table_ entries keep their leading ':'.
        return ev.keyword_table_[idx];
    }
    if (types::is_pair(v)) {
        std::vector<std::string> parts;
        EvalValue cur = v;
        for (;;) {
            if (!types::is_pair(cur))
                break;
            if (parts.size() >= kDatumIoMaxListLen)
                return std::nullopt;
            EvalValue car_v{};
            EvalValue cdr_v{};
            {
                std::scoped_lock lock(ev.alloc_storage_lock_);
                const auto idx = types::as_pair_idx(cur);
                if (idx >= ev.pairs_.size())
                    return std::nullopt;
                car_v = ev.pairs_.load_car(PairSlotId::from_size(idx));
                cdr_v = ev.pairs_.load_cdr(PairSlotId::from_size(idx));
            }
            auto car_s = datum_print(ev, car_v, depth + 1);
            if (!car_s)
                return std::nullopt;
            parts.push_back(std::move(*car_s));
            cur = cdr_v;
        }
        std::string out = "(";
        for (std::size_t i = 0; i < parts.size(); ++i) {
            if (i > 0)
                out += ' ';
            out += parts[i];
        }
        if (!types::is_void(cur)) {
            auto tail_s = datum_print(ev, cur, depth + 1);
            if (!tail_s)
                return std::nullopt;
            if (!parts.empty())
                out += " . ";
            out += *tail_s;
        }
        out += ')';
        return out;
    }
    if (types::is_vector(v)) {
        std::vector<EvalValue> elems;
        {
            std::scoped_lock lock(ev.alloc_storage_lock_);
            const auto idx = types::as_vector_idx(v);
            if (idx >= ev.vector_heap_.size())
                return std::nullopt;
            elems.assign(ev.vector_slot(VectorSlotId::from_size(idx)).begin(),
                         ev.vector_slot(VectorSlotId::from_size(idx)).end());
        }
        std::string out = "#(";
        for (std::size_t i = 0; i < elems.size(); ++i) {
            if (i > 0)
                out += ' ';
            auto s = datum_print(ev, elems[i], depth + 1);
            if (!s)
                return std::nullopt;
            out += *s;
        }
        out += ')';
        return out;
    }
    // Closures, hashes, cells, errors: not reader syntax.
    return std::nullopt;
}

// (set-code code-string) — Install a new workspace source. The install
// phase itself lives in set_code_install_workspace (Issue #5032).
void RegSplitParts::register_set_code_primitive(PrimRegistrar add, Evaluator& ev, MakeErrorVal mev,
                                                std::function<void()> destroy_defuse_index) {
    add(aura::compiler::prim::kSetCode,
        [&ev, mev, destroy_defuse_index](const auto& a) -> EvalValue {
            // Issue #4400: lookup() callers (deserialize-workspace, gc,
            // workspace sync/merge, ast:restore source fallback) enter this
            // body with no dispatch effect — infer maps set-code to none.
            // This is the sole Mutate choke. Do not also infer the name
            // (a single-use grant would be consumed twice). Deny before the
            // boundary and before any workspace_flat_ swap. Op is a variable
            // and ref_tenant is the caller: no NodeId, so this is the #2942
            // no-target shape (same as load, #4059).
            const std::string_view set_code_op = "set-code";
            // Checkpoint reinstall is the saved workspace, not a caller
            // install. Every other entry, including lookup(), still pays.
            if (aura::compiler::security::panic_checkpoint_reinstall_depth() == 0 &&
                !ev.require_effect(aura::compiler::security::kEffectMutate, set_code_op, 0,
                                   ev.capability_tenant_id())) {
                return ev.make_refusal_error(ev.take_effect_deny_message(
                    aura::compiler::security::kEffectMutate, set_code_op));
            }
            // Issue #5700: code installed from here belongs to the application.
            // The mutate check above still saw the calling package.
            Evaluator::PackageFrame evolved_root(ev, 0);
            if (evolved_root.exceeded()) // Issue #5819: fail closed
                return ev.make_typed_error(ev.package_depth_exceeded_message(0),
                                           aura::diag::ErrorKind::InternalError);
            // Issue #4546: pre_cache (cache_define tree-walks a define whose
            // body stays off IR, e.g. a recursive letrec) re-keys top_ to the
            // new workspace pool via the Define arm's set_pool. Restore the
            // caller's pool on every exit, as eval-current does (#3915).
            // Otherwise a host (define a (f src)) whose initializer runs
            // set-code binds `a` by its script SymId under the workspace pool
            // — no string mirror for "a", so `a` reads as unbound.
            struct RestoreTopPool {
                Env& top;
                const aura::ast::StringPool* saved;
                explicit RestoreTopPool(Env& t)
                    : top(t)
                    , saved(t.pool()) {}
                RestoreTopPool(const RestoreTopPool&) = delete;
                RestoreTopPool& operator=(const RestoreTopPool&) = delete;
                RestoreTopPool(RestoreTopPool&&) = delete;
                RestoreTopPool& operator=(RestoreTopPool&&) = delete;
                ~RestoreTopPool() {
                    if (saved && saved != top.pool())
                        top.set_pool(saved);
                }
            } restore_top_pool(ev.top_env());
            // Issue #1904: MutationBoundaryGuard RAII owns workspace_mtx_ +
            // defuse_version_ + rollback. The Guard's dtor bumps
            // version exactly once on successful exit and rolls back
            // any mutations if `ok` is false. Every early-return error
            // path sets ok = false so the rollback is consistent.
            bool ok = true;
            // pre_cache relowers from function_sources_. A prior rebind
            // leaves that table on the mutated body (#2731 / #1495).
            auto republish_workspace_define_sources = [&ev]() {
                if (!ev.update_function_source_fn_ || !ev.workspace_flat_ || !ev.workspace_pool_)
                    return;
                auto& flat = *ev.workspace_flat_;
                auto* pool = ev.workspace_pool_;
                const auto root = flat.root;
                if (root == aura::ast::NULL_NODE || root >= flat.size() || flat.is_free_slot(root))
                    return;
                std::vector<unsigned char> seen(static_cast<std::size_t>(flat.size()), 0);
                std::vector<aura::ast::NodeId> pending;
                pending.push_back(root);
                while (!pending.empty()) {
                    const auto cur = pending.back();
                    pending.pop_back();
                    if (cur == aura::ast::NULL_NODE || cur >= flat.size() ||
                        seen[static_cast<std::size_t>(cur)] || flat.is_free_slot(cur))
                        continue;
                    seen[static_cast<std::size_t>(cur)] = 1;
                    const auto v = flat.get(cur);
                    if (v.tag == aura::ast::NodeTag::Define && v.sym_id != aura::ast::INVALID_SYM) {
                        auto nm = std::string(pool->resolve(v.sym_id));
                        if (!nm.empty()) {
                            auto src = aura::ast::unparse_to_string(flat, *pool, cur);
                            if (!src.empty())
                                ev.update_function_source_fn_(nm, src);
                        }
                    }
                    for (auto child : v.children)
                        pending.push_back(child);
                }
            };
            // Issue #5529: enter snapshots children before install can see
            // a one-literal patch. Arm the skip for every set-code. A
            // rejected admit must not leave it for the next boundary.
            Evaluator::skip_heavy_checkpoint_for_next_boundary_ = true;
            // Issue #2124: force try_acquire (quota + metrics); no legacy ctor.
            auto guard_r = aura::compiler::Evaluator::MutationBoundaryGuard::try_acquire(
                ev, /*pending=*/1, &ok);
            if (!guard_r) {
                Evaluator::skip_heavy_checkpoint_for_next_boundary_ = false;
                return mev("resource-quota-exceeded", guard_r.error().message);
            }
            std::string set_code_src;
            aura::ast::NodeId patched_define = aura::ast::NULL_NODE;
            { // MutationBoundaryGuard scope — must end before revive (#3618 CI)
                auto guard = std::move(*guard_r);
                if (ev.workspace_read_only_) {
                    ok = false;
                    return mev("read-only", "workspace is read-only");
                }
                // Clear any previous set-code error and eval-current cache
                ev.clear_set_code_error();
                ev.last_eval_current_result_.reset();
                // Issue #4266 follow-up: the replacement installs a FRESH
                // FlatAST with no dirty bits, so the #159 clean-workspace gate
                // cannot see the swap — drop the cached typecheck report/status
                // or (typecheck-status) serves the pre-swap result (stale #t for
                // an ill-typed replacement → safe-refactor reports 'applied').
                ev.invalidate_typecheck_report_cache();
                // Issue #4273 originally dropped every top_ binding whose
                // name is a registered primitive here so stale shadows
                // could not poison Path B pick-best after a reload
                // (type error: cannot call: > / soft_mismatch:-999999).
                // Issue #4477: set-code swaps the workspace SOURCE only —
                // the previous program stays authoritative (its bindings,
                // including user defines and module exports that shadow a
                // primitive, stay live) until eval-current walks the new
                // source. eval-current scopes its #4273 shadow drop to
                // names the walked workspace itself defines, so the
                // blanket drop here is gone: dropping pre-existing shadows
                // at install time silently rerouted calls like (check ...)
                // to the primitive after the first reload.
                std::atomic_ref<std::uint64_t>(ev.coverage_counters_[0])
                    .fetch_add(1, std::memory_order_relaxed);
                std::atomic_ref<std::uint64_t>(ev.coverage_counters_[5])
                    .fetch_add(1, std::memory_order_relaxed);
                if (a.empty() || !is_string(a[0])) {
                    ok = false;
                    return mev("bad-arg", "usage: (set-code code-string)");
                }
                auto idx = as_string_idx(a[0]);
                if (idx >= ev.string_heap_.size()) {
                    ok = false;
                    return mev("bad-arg", "code string index out of range");
                }
                if (!ev.arena_) {
                    ok = false;
                    return mev("internal", "no arena allocator available");
                }

                // Issue #230 #3: mint a fresh pool/flat on every set-code
                // (don't reuse the old one). Reason: registered macros
                // (via defmacro / define-hygienic-macro) hold raw pointers
                // into the old pool/flat for their body. Reusing the same
                // pool/flat and clearing it would invalidate those pointers
                // — old macros would silently fail to expand (the lookup
                // finds the macro in `ev.macros_` but clone_macro_body reads
                // from a cleared flat and returns NULL_NODE → macro
                // returns make_void()). Allocating fresh each call keeps
                // the old pool/flat intact in the arena, so previously
                // registered macros keep working after subsequent
                // set-codes.
                //
                // Trade-off: arena grows by one pool/flat per set-code
                // call. The previous OOM-fix comment about "750
                // consecutive set-codes" is no longer protected, but in
                // practice test scripts do < 10 set-codes and the arena
                // size stays bounded. The correctness win (macros
                // survive set-code) is worth the small arena growth.
                auto install_r = RegSplitParts::set_code_install_workspace(
                    ev, mev, ev.string_at(idx), ok, set_code_src, destroy_defuse_index,
                    republish_workspace_define_sources, patched_define);
                if (install_r)
                    return *install_r;
            } // ~MutationBoundaryGuard (may abort-restore empty enter snapshot
              // onto the replacement flat under production — #3618 CI)
            // Issue #5475: everything below touches the new workspace — the
            // revive re-parse, the define re-bind, the epoch stamps — and ran
            // with no lock. A peer fiber's mutate:rebind on the same FlatAST
            // / StringPool raced it: an intern spinning forever with the pool
            // lock held (the peer then blocks on it), a rebind dying on a
            // torn FlatAST. The Guard above must end before this (#3618 CI),
            // so take the eval-current shape instead: the mutation lock, the
            // exclusive workspace lock, and the pin that fail-closes a
            // nested mutate.
            Evaluator::WorkspaceUniqueIfNeeded post_guard_lock(ev, /*eval_current_pin=*/true);
            // If root has no children after Guard, enter snapshot was applied
            // to the new flat — re-bind from authoritative set-code source.
            if (ev.workspace_flat_ && ev.workspace_pool_ &&
                ev.workspace_flat_->root != aura::ast::NULL_NODE) {
                auto* wf = ev.workspace_flat_;
                if (!set_code_src.empty() &&
                    (wf->is_free_slot(wf->root) || wf->get(wf->root).children.empty())) {
                    const auto& src = set_code_src;
                    auto* keep_pool = ev.workspace_pool_;
                    auto* keep_flat = ev.workspace_flat_;
                    auto* pool_ptr2 = ev.arena_->create_with_cover<aura::ast::StringPool>(
                        reinterpret_cast<void**>(&ev.workspace_pool_), nullptr,
                        ev.arena_->allocator());
                    auto* flat_ptr2 = ev.arena_->create_with_cover<aura::ast::FlatAST>(
                        reinterpret_cast<void**>(&ev.workspace_flat_), nullptr,
                        ev.arena_->allocator());
                    if (pool_ptr2 && flat_ptr2) {
                        auto pr2 = aura::parser::parse_to_flat(src, *flat_ptr2, *pool_ptr2);
                        if (pr2.success && pr2.root != aura::ast::NULL_NODE) {
                            flat_ptr2->root = pr2.root;
                            if (flat_ptr2->is_free_slot(pr2.root))
                                flat_ptr2->revive_all_slots_after_null_root_recycle();
                            ev.workspace_flat_ = flat_ptr2;
                            ev.workspace_pool_ = pool_ptr2;
                            ev.note_workspace_source_text(src);
                            ev.invalidate_tag_arity_index();
                            ev.update_shared_tree_root();
                            republish_workspace_define_sources();
                            {
                                aura::compiler::MarkAllClearsIrOwners clear_ir_owners;
                                if (ev.mark_all_defines_dirty_fn_)
                                    ev.mark_all_defines_dirty_fn_();
                            }
                            if (ev.pre_cache_workspace_defines_fn_)
                                ev.pre_cache_workspace_defines_fn_();
                        } else {
                            ev.workspace_pool_ = keep_pool;
                            ev.workspace_flat_ = keep_flat;
                        }
                    } else {
                        ev.workspace_pool_ = keep_pool;
                        ev.workspace_flat_ = keep_flat;
                    }
                } else if (wf->is_free_slot(wf->root)) {
                    wf->revive_all_slots_after_null_root_recycle();
                }
            }
            // Issue #3691: installing a workspace is a Mutation-epoch event.
            // Production require_effect refuses a session-less peek (epoch 0)
            // even when the effect sandbox is Off (#3843 / #4241). set-code
            // used to leave that epoch at 0, so a later (mutate :set-body)
            // after apply_production_audit_defaults was effect-denied and
            // the live define stayed on the old lambda. Bump once when the
            // epoch is still unset. Do not mint a phantom mid inside
            // require_effect, and do not advance an epoch a caller already set.
            // Issue #4585: this bump is what turns tracking on. Host closures
            // stamped while the epoch was 0 must be promoted after rebind,
            // or every later call skips the capture snapshot.
            bool epoch_tracking_activated = false;
            if (ev.workspace_flat_ != nullptr && aura::core::current_mutation_epoch() == 0) {
                aura::core::bump_mutation_epoch();
                epoch_tracking_activated = true;
            }
            // Issue #4315: production set-code publishes a new FlatAST whose
            // generation/wrap/cow restart at the birth values. Stamp a
            // monotonic install id so a ref or schema-2 hash from the
            // previous install fails freshness. Soft leaves the id at 0.
            if (ev.workspace_flat_ != nullptr &&
                aura::compiler::typed_audit::production_defaults_active())
                ev.workspace_flat_->publish_install_id();
            // Issue #166: the next form in this program calls the defines
            // just installed. Macros are registered above; defines stayed
            // unbound until a separate eval-current, so (f 5) missed f.
            // Issue #5529: a one-literal patch kept this flat. Re-eval that
            // define only. The all-define walk is linear in the workspace.
            if (patched_define != aura::ast::NULL_NODE && ev.workspace_flat_ &&
                ev.workspace_pool_ && patched_define < ev.workspace_flat_->size()) {
                ev.drop_switch_define_snap(ev.workspace_flat_);
                ev.workspace_flat_->clear_cached_value(patched_define);
                (void)ev.eval_flat(*ev.workspace_flat_, *ev.workspace_pool_, patched_define,
                                   ev.top_);
            } else {
                ev.rebind_workspace_defines_on_switch();
            }
            ev.defines_bound_flat_ = ev.workspace_flat_;
            // After rebind so a scan inside the new defines cannot force-drop
            // a stamp we just published (force-drop only rewrites a non-zero
            // bridge). Workspace closures created by the rebind are already
            // stamped at the new epoch.
            if (epoch_tracking_activated)
                ev.adopt_pre_tracking_closure_bridge_epochs();
            // A second set-code bumps the bridge from the shape hook
            // (cache is no longer empty) and does not expire tree-walker
            // closures. Host stamps would miss that epoch and skip the
            // snapshot again. Ride usable bodies up to the epoch now.
            ev.restamp_usable_closure_bridge_epochs();
            // Issue #5529: update_shared_tree_root bumps generation after
            // the install stamp. Refresh once the post-guard work is done
            // so the next one-literal edit still matches this flat.
            if (!set_code_src.empty() && ev.workspace_flat_)
                ev.note_workspace_source_text(std::move(set_code_src));
            return make_bool(true);
        });
}

// (query :ir-dirty? name) / (query :ir-dependents name).
void RegSplitParts::register_ir_cache_primitives(PrimRegistrar add, Evaluator& ev,
                                                 MakeErrorVal mev) {
    // (query :ir-dirty? name) — #t if the named define's IR cache entry is
    // marked dirty.
    ev.primitives().add_hidden("qr:ir-dirty?", [&ev, mev](const auto& a) -> EvalValue {
        if (a.size() < 1 || !is_string(a[0]))
            return mev("bad-arg", "usage: (query :ir-dirty? name)");
        if (!ev.is_define_dirty_fn_)
            return make_bool(false);
        auto name_idx = as_string_idx(a[0]);
        if (name_idx >= ev.string_heap_.size())
            return make_bool(false);
        auto name = ev.string_at(name_idx);
        return make_bool(ev.is_define_dirty_fn_(name));
    });

    // (query :ir-dependents name) — list of defines that reference this one.
    ev.primitives().add_hidden("qr:ir-dependents", [&ev, mev](const auto& a) -> EvalValue {
        if (a.size() < 1 || !is_string(a[0]))
            return mev("bad-arg", "usage: (query :ir-dependents name)");
        if (!ev.get_dependents_fn_)
            return make_void();
        auto name_idx = as_string_idx(a[0]);
        if (name_idx >= ev.string_heap_.size())
            return make_void();
        auto name = ev.string_at(name_idx);
        auto names = ev.get_dependents_fn_(name);
        EvalValue list = make_void();
        for (auto it = names.rbegin(); it != names.rend(); ++it) {
            const auto sid = static_cast<std::uint64_t>(ev.push_string_heap(*it));
            auto head = make_string(sid);
            auto pid = ev.pairs_.size();
            ev.pairs_.push_back({head, list});
            list = make_pair(pid);
        }
        return list;
    });
}

// (eval code) — parse + evaluate a string. The (current-source) comment
// block below has always travelled with this registration.
void RegSplitParts::register_eval_primitive(PrimRegistrar add, Evaluator& ev) {
    // (current-source) — Return the current workspace AST as source code string
    // Implemented inline to avoid circular dependency with lowering module.
    // (eval code) — Parse and evaluate a string of Aura code
    // Issue #1071: bounds-check string_heap_ before indexing (same
    // OOB family as #1040). is_string only checks the tag.
    add("eval", [&ev](std::span<const EvalValue> a) -> EvalValue {
        // #4758/#5294: eval builds a FlatAST + closure that are not visible to
        // another thread's walker roots until the call returns. A sibling's
        // periodic sweep recycled a live node slot (StaleWorkspace on the
        // map/fiber:join line). The codec-inflight frame makes both reclaims
        // stand down for the parse/eval window, like a channel decode.
        codec_inflight_roots::ScopedFrame eval_inflight_frame;
        if (a.empty())
            return make_void();
        // Issue #4749: eval takes a DATUM as well as a string. Before this a
        // list / symbol / number argument silently returned () - so
        // code-as-data callers (a form built with (list 'lambda ...)) had to
        // render their own source text before every eval, and a wrong argument
        // looked like a successful evaluation of nothing. A datum is rendered
        // by the value printer and then runs the string path unchanged: one
        // parser, one eval face, and #4736's catchable parse-error shape.
        std::string code;
        if (!types::is_string(a[0])) {
            const bool datum_like = types::is_pair(a[0]) || types::is_symbol(a[0]) ||
                                    types::is_int(a[0]) || types::is_float(a[0]) ||
                                    types::is_bool(a[0]) || types::is_vector(a[0]) ||
                                    types::is_void(a[0]);
            if (!datum_like)
                return make_primitive_error(
                    ev.string_heap_, ev.error_values_,
                    "eval: expects a string or a datum (list, symbol, number, boolean, vector)",
                    ev.primitive_error_counter_ptr());
            code = ev.with_symbol_and_keyword_tables(
                [&](std::span<const std::string> syms, std::span<const std::string> kws) {
                    return aura::compiler::format_value(a[0], ev.string_heap_, ev.pairs_, 0,
                                                        &ev.primitives_, kws, ev.vector_heap_, syms,
                                                        /*escape_strings=*/true);
                });
        } else {
            const auto sidx = types::as_string_idx(a[0]);
            if (sidx >= ev.string_heap_.size())
                return make_void();
            // Issue #4642: the program bytes leave the heap into the parser and
            // then into the shared top env (a top-level define binds globally).
            // The dispatch effect stays kEffectNone - the tenant stamp is the
            // gate. In-range BEFORE the copy: on a mismatch the helper already
            // emitted the IsolationDeny, so do not parse and do not eval_flat.
            // The primitive-error shape is the site's failure shape for a
            // refused program (the merr pair keeps the kind+message pair).
            if (!ev.inrange_string_tenant_allows(sidx, aura::compiler::security::kEffectNone,
                                                 "eval"))
                return ev.make_typed_error("eval: cross-tenant string denied by "
                                           "WorkspaceIsolationPolicy",
                                           aura::diag::ErrorKind::EffectDenied);
            code = ev.string_at(sidx);
        }
        // Issue #4359: a stack flat dies when eval returns, and the
        // closure still holds that pointer. Callers then hang or abort.
        //
        // Issue #4859: the parsed program is owned by the holders that
        // NAME it — the closures and the macros built from it — so it
        // lives exactly as long as the last of them. The strong owner
        // below keeps it alive for the whole primitive; the registry
        // entry lets a closure created below find that owner.
        auto program = std::make_shared<EvalProgram>();
        program->pool = std::make_unique<aura::ast::StringPool>();
        program->flat = std::make_unique<aura::ast::FlatAST>();
        auto* flat_p = program->flat.get();
        auto* pool_p = program->pool.get();
        auto pr = aura::parser::parse_to_flat(code, *flat_p, *pool_p);
        if (!pr.success || pr.root == aura::ast::NULL_NODE) {
            // Issue #4736: unbalanced / truncated source is a PARSE ERROR the
            // caller must be able to reject — returning () made a missing or
            // extra ')' look like a successful evaluation of nothing. A
            // comment/whitespace-only program has no form to run and stays ().
            bool no_forms = true;
            for (std::size_t i = 0; i < code.size() && no_forms; ++i) {
                const char c = code[i];
                if (c == ';') {
                    while (i < code.size() && code[i] != '\n')
                        ++i;
                    continue;
                }
                if (!std::isspace(static_cast<unsigned char>(c)))
                    no_forms = false;
            }
            if (no_forms)
                return make_void();
            std::string parse_err;
            for (const auto& pe : pr.errors) {
                if (!parse_err.empty())
                    parse_err += "; ";
                parse_err += pe.format();
            }
            if (parse_err.empty())
                parse_err = pr.error.empty() ? "source could not be parsed" : pr.error;
            // An ERROR VALUE (not the tagged merr pair): try/catch classifies
            // error values, so a gate that wraps eval in try sees the failure.
            return make_primitive_error(ev.string_heap_, ev.error_values_,
                                        "parse-error: " + parse_err,
                                        ev.primitive_error_counter_ptr());
        }
        flat_p->root = pr.root;
        // Register the program so a closure / macro built while it is
        // evaluated can keep it alive (Closure::program / MacroDef::program).
        // The registry holds a WEAK handle: the program is reclaimed when
        // its last holder is gone, not at ~Evaluator (#4359 / #4854).
        ev.register_eval_program(program);
        // Issue #5342 follow-up: node ids are program-scoped, and a freed
        // flat/pool pair can come back at the same two addresses. The
        // per-flat name memo is keyed by those addresses, so a recycled
        // bucket would answer this program's nodes with the previous
        // program's values (a :fitness expression read the prior
        // candidate's Void). Drop the memo before running a fresh program.
        ev.clear_name_res_cache();
        // Issue #4373: a define inside the eval'd string calls set_pool
        // and re-keys top_ onto that string's pool. The outer define then
        // bind_symid's its name against the wrong pool, so the name stays
        // unbound. Drop names this call appended, then restore the caller's
        // pool. The outer define binds the eval's value.
        // Issue #4359: a top-level define of the eval string is the call's
        // effect. Keep that name. A define nested under let stays dropped,
        // which is what keeps the internal name inside the eval.
        std::vector<std::string> root_defines;
        {
            auto note = [&](aura::ast::NodeId id) {
                if (id >= flat_p->size())
                    return;
                auto n = flat_p->get(id);
                if (n.tag == aura::ast::NodeTag::Define)
                    root_defines.emplace_back(pool_p->resolve(n.sym_id));
            };
            auto root_v = flat_p->get(pr.root);
            if (root_v.tag == aura::ast::NodeTag::Define)
                note(pr.root);
            else if (root_v.tag == aura::ast::NodeTag::Begin) {
                for (std::size_t i = 0; i < root_v.children.size(); ++i)
                    note(root_v.child(i));
            }
        }
        struct RestoreTopPool {
            Env& top;
            // Issue #4717: the restore mutates the SHARED top env while other
            // fiber bodies read it; one exclusive guard covers the whole
            // bracket (inner bind/unbind/set_pool are re-entrant no-ops).
            Env::BindingsGuard guard;
            const aura::ast::StringPool* saved;
            std::size_t binds;
            const std::vector<std::string>* keep;
            explicit RestoreTopPool(Env& t, const std::vector<std::string>* k)
                : top(t)
                , guard(t.lock_bindings_exclusive())
                , saved(t.pool())
                , binds(t.bindings().size())
                , keep(k) {}
            RestoreTopPool(const RestoreTopPool&) = delete;
            RestoreTopPool& operator=(const RestoreTopPool&) = delete;
            RestoreTopPool(RestoreTopPool&&) = delete;
            RestoreTopPool& operator=(RestoreTopPool&&) = delete;
            ~RestoreTopPool() {
                std::vector<std::pair<std::string, EvalValue>> kept;
                if (top.bindings().size() > binds) {
                    for (std::size_t i = binds; i < top.bindings().size(); ++i) {
                        const auto& b = top.bindings()[i];
                        for (const auto& k : *keep) {
                            if (k == b.first) {
                                kept.emplace_back(b.first, b.second);
                                break;
                            }
                        }
                    }
                    while (top.bindings().size() > binds) {
                        std::string name(top.bindings().back().first);
                        top.unbind_local(name);
                        if (!top.bindings_symid().empty() &&
                            top.bindings_symid().size() > top.bindings().size())
                            top.unbind_local_symid(top.bindings_symid().back().first);
                    }
                }
                // Issue #4859: restore the pool EVEN WHEN it was null
                // before the eval. The old `saved &&` guard skipped the
                // restore for a pool-less top env, so the eval'd pool stayed
                // installed on the top env after the program was reclaimed
                // -- the next lookup interned into the freed pool
                // (heap-use-after-free, ASAN: StringPool::probe_unlocked).
                if (top.pool() != saved)
                    top.set_pool(saved);
                for (auto& kv : kept)
                    top.bind(kv.first, kv.second);
            }
        } restore_top_pool(ev.top_env(), &root_defines);
        // Issue #4373: closures created directly in top_ during this eval
        // carry EMPTY live-safe captures (#4350/#4474) whose free vars
        // resolve through the LIVE top_ consult (#4595). When the restore
        // is about to drop let-nested internal defines, rehome those
        // closures to a real copy of top_ FIRST — otherwise the returned
        // closure loses its internal define (self-call → "invalid closure
        // reference"). Root defines stay in top_ and keep the live consult.
        const std::uint64_t rehome_from = ev.closure_id_watermark();
        auto result = ev.eval_flat(*flat_p, *pool_p, pr.root, ev.top_);
        {
            auto top_bind_guard = ev.top_env().lock_bindings_shared(); // #4717
            const auto& tb = ev.top_env().bindings();
            if (tb.size() > restore_top_pool.binds) {
                bool any_drop = false;
                for (std::size_t i = restore_top_pool.binds; i < tb.size(); ++i) {
                    bool kept = false;
                    for (const auto& k : root_defines) {
                        if (k == tb[i].first) {
                            kept = true;
                            break;
                        }
                    }
                    if (!kept) {
                        any_drop = true;
                        break;
                    }
                }
                if (any_drop)
                    ev.rehome_live_safe_top_captures_from(rehome_from);
            }
        }
        if (result)
            return *result;
        // Issue #4833: a datum/string that fails to evaluate (unbound name,
        // arity, type, ...) is a real failure, not (). Returning make_void()
        // here made (eval '(no-such-fn 1)) look like a successful empty
        // evaluation: try/catch never fired and file mode exited 0. Surface
        // the diagnostic as a catchable error value carrying the formatted
        // message (location when the diagnostic has one), so (try ... (catch
        // (e) ...)) sees it and an uncaught eval exits non-zero like the
        // direct form does.
        return make_primitive_error(ev.string_heap_, ev.error_values_, result.error().format(),
                                    ev.primitive_error_counter_ptr());
    });
}

// (load filename) — read + set-code + eval-current a file.
void RegSplitParts::register_load_primitive(PrimRegistrar add, Evaluator& ev, MakeErrorVal mev,
                                            std::function<void()> destroy_defuse_index) {
    // (load filename) — Load and evaluate a file of Aura code
    // Uses set-code + eval-current internally so definitions persist
    // in the workspace and closures are properly rooted.
    // Issue #2485: require kCapIoRead (same family as read-file / #2478
    // command-line) so sandbox cannot bypass the io-read gate via load.
    add("load", [&ev, mev, destroy_defuse_index](const auto& a) -> EvalValue {
        // Capability gate matches read-file deny_io(kCapIoRead) semantics:
        // only enforced when sandbox_mode_ is on; kCapIo / kCapWildcard also pass.
        if (ev.sandbox_mode() && !ev.has_capability(aura::compiler::security::kCapIoRead) &&
            !ev.has_capability(aura::compiler::security::kCapIo) &&
            !ev.has_capability(aura::compiler::security::kCapWildcard)) {
            ev.bump_capability_denial();
            return ev.make_refusal_error("capability denied: io-read required for load");
        }
        if (a.empty() || !is_string(a[0]))
            return make_void();
        auto idx = as_string_idx(a[0]);
        if (idx >= ev.string_heap_.size())
            return make_void();
        auto& path = ev.mutable_string_at(idx);

        // Issue #2485 / #1163 / #2487: refuse dangerous / sensitive paths
        // (/proc/self/mem, /dev/mem, /proc/kcore, …) via shared
        // path_is_denied (same policy as read-file / sys-open).
        if (aura::compiler::security::path_is_denied(path))
            return make_void();

        // Issue #4059: load is a workspace swap, not a pure read. Run the
        // same tenant host-path gate read-file / write-file already use
        // (#3802 / #3835) BEFORE reading anything, then pay Mutate for the
        // install (dispatch never stamps Mutate for "load" — infer maps the
        // name to none — so this body choke is the sole effect gate and
        // cannot double-consume a single-use grant). The op travels as a
        // variable and the ref_tenant is the CALLER (a path-level swap has
        // no NodeId, so the stamped-caller 4-arg form is the #2942
        // no-target shape — "load" stays out of EXEMPT_2ARG_OPS, and the
        // Restricted+MT consult sees a stamped same-tenant ref instead of
        // failing closed on ref_tenant=0). Deny leaves the workspace
        // pointers untouched; the read uses the RESOLVED path.
        std::string resolved_path;
        if (!ev.check_tenant_host_path(path, resolved_path, "load"))
            return make_void();
        if (ev.sandbox_mode() && aura::compiler::security::read_scope_active() &&
            !aura::compiler::security::path_in_read_scope(resolved_path)) {
            ev.bump_capability_denial();
            return ev.make_refusal_error(
                aura::compiler::security::read_scope_deny_reason("load", path));
        }
        const std::string_view load_mutate_op = "load";
        if (!ev.require_effect(aura::compiler::security::kEffectMutate, load_mutate_op, 0,
                               ev.capability_tenant_id())) {
            return ev.make_refusal_error(aura::compiler::security::format_deny_reason(
                aura::compiler::security::kEffectMutate, ev.capability_tenant_id(), "load"));
        }

        std::string content;
        if (ev.host_path_policy_active()) {
            const int fd = ev.open_tenant_host_fd(resolved_path, O_RDONLY | O_CLOEXEC, 0, "load");
            if (fd < 0)
                return make_void();
            const bool got = aura::compiler::io::append_fd(fd, content);
            ::close(fd);
            if (!got)
                return make_void();
        } else {
            std::ifstream f(resolved_path);
            if (!f)
                return make_void();
            content.assign(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
        }

        // Fresh workspace state for each load — resetting the pool corrupts
        // existing ev.top_ bindings that reference string indices from the old pool.
        ev.clear_set_code_error();
        ev.last_eval_current_result_.reset();
        // Issue #4266 follow-up: fresh workspace ⇒ drop the #159 report cache
        // (see invalidate_typecheck_report_cache).
        ev.invalidate_typecheck_report_cache();

        // Issue #4575 / #3420: the loaded flat becomes the workspace, same
        // as set-code. Production required refuses an uncovered create
        // (both-null), which made (load ...) return void before eval.
        // Cover the long-lived workspace members. A failed parse restores
        // the previous workspace so the deny/fail paths stay untouched.
        if (!ev.arena_)
            return make_void();
        auto* saved_pool = ev.workspace_pool_;
        auto* saved_flat = ev.workspace_flat_;
        auto alloc = ev.arena_->allocator();
        auto* pool_ptr = ev.arena_->create_with_cover<aura::ast::StringPool>(
            reinterpret_cast<void**>(&ev.workspace_pool_), nullptr, alloc);
        auto* flat_ptr = ev.arena_->create_with_cover<aura::ast::FlatAST>(
            reinterpret_cast<void**>(&ev.workspace_flat_), nullptr, alloc);
        // Issue #2363: GeneralObjectPin adopt (site 6/7) — load.
        aura::core::lifetime::GeneralObjectPin load_pool_pin;
        aura::core::lifetime::GeneralObjectPin load_flat_pin;
        // Issue #2840: production required-mode fail-closed on pin wire.
        if (!pool_ptr || !flat_ptr ||
            !aura::core::lifetime::wire_general_object_create_pair_or_required_fail(
                load_pool_pin, load_flat_pin, static_cast<void*>(pool_ptr),
                static_cast<void*>(flat_ptr))) {
            ev.workspace_pool_ = saved_pool;
            ev.workspace_flat_ = saved_flat;
            return make_void();
        }

        auto pr = aura::parser::parse_to_flat(content, *flat_ptr, *pool_ptr);
        if (!pr.success || pr.root == aura::ast::NULL_NODE) {
            ev.workspace_pool_ = saved_pool;
            ev.workspace_flat_ = saved_flat;
            return mev("parse", "load failed to parse file");
        }
        flat_ptr->root = pr.root;
        ev.workspace_flat_ = flat_ptr;
        ev.workspace_pool_ = pool_ptr;
        // Issue #2220: load-file replaces workspace — drop persistent TypeChecker.
        ev.invalidate_persistent_typechecker();
        // Issue #2920: stamp source cache from file contents (same as set-code).
        ev.note_workspace_source_text(content);
        ev.update_shared_tree_root();
        // (ASAN fix #107 leak) delete the old index; see sibling site above.
        destroy_defuse_index();

        // Evaluate the workspace AST
        if (auto pending = ev.take_set_code_error_msg())
            return mev("load", *pending);
        if (!ev.workspace_flat_ || !ev.workspace_pool_)
            return make_void();
        auto expanded = aura::compiler::macro_expand_all(*ev.workspace_flat_, *ev.workspace_pool_,
                                                         ev.workspace_flat_->root);
        // Issue #4078: load-file must not eval a refused half-expand.
        if (const char* why = hygiene_expand_deny_why())
            return mev(why, why);
        // eval_flat of a Define re-keys top_ onto the load pool. Put the
        // caller's pool back so the rest of this program resolves its own
        // names (same shape as eval-current / rebind_workspace_defines).
        struct RestoreTopPool {
            Env& top;
            const aura::ast::StringPool* saved;
            explicit RestoreTopPool(Env& t)
                : top(t)
                , saved(t.pool()) {}
            RestoreTopPool(const RestoreTopPool&) = delete;
            RestoreTopPool& operator=(const RestoreTopPool&) = delete;
            RestoreTopPool(RestoreTopPool&&) = delete;
            RestoreTopPool& operator=(RestoreTopPool&&) = delete;
            ~RestoreTopPool() {
                if (saved && saved != top.pool())
                    top.set_pool(saved);
            }
        } restore_top_pool(ev.top_env());
        auto result = ev.eval_flat(*ev.workspace_flat_, *ev.workspace_pool_, expanded, ev.top_);
        ev.workspace_flat_->clear_all_dirty();
        // Issue #5420: load-file replaces the workspace, so publish define
        // sources and specialize its lambdas exactly like set-code. Without
        // the source rows specialize_one_lambda_via_ir has nothing to lower.
        if (result && ev.update_function_source_fn_) {
            auto& wf = *ev.workspace_flat_;
            auto* wp = ev.workspace_pool_;
            for (aura::ast::NodeId id = 0; id < wf.size(); ++id) {
                if (wf.is_free_slot(id))
                    continue;
                auto v = wf.get(id);
                if (v.tag != aura::ast::NodeTag::Define || v.sym_id == aura::ast::INVALID_SYM)
                    continue;
                auto nm = std::string(wp->resolve(v.sym_id));
                if (nm.empty())
                    continue;
                auto src = aura::ast::unparse_to_string(wf, *wp, id);
                if (!src.empty())
                    ev.update_function_source_fn_(nm, src);
            }
        }
        if (result)
            ev.bind_workspace_lambda_via_ir("");
        if (result)
            return *result;
        return make_void();
    });
}

// (eval-expr value) + (current-source) — source inspection helpers.
void RegSplitParts::register_source_inspection_primitives(PrimRegistrar add, Evaluator& ev) {
    // (eval-expr value) — Evaluate any Aura value (not just strings)
    // Useful for evaluating stored expressions (e.g., from pipeline steps)
    add("eval-expr", [&ev](std::span<const EvalValue> a) -> EvalValue {
        if (a.empty())
            return make_void();
        // Convert the value to a FlatAST and evaluate.
        // Use ev.temp_arena_ so (gc-temp) reclaims the parse state per call
        // (was: ev.arena_ = monotonic = 1 FlatAST/StringPool leaked per call).
        if (!ev.arena_)
            return make_void();
        auto alloc = ev.temp_arena_->allocator();
        auto* pool = ev.temp_arena_->create<aura::ast::StringPool>(alloc);
        auto* flat = ev.temp_arena_->create<aura::ast::FlatAST>(alloc);
        // Issue #2363: GeneralObjectPin adopt (site 7/7) — eval-expr.
        aura::core::lifetime::GeneralObjectPin expr_pool_pin;
        aura::core::lifetime::GeneralObjectPin expr_flat_pin;
        // Issue #2840: production required-mode fail-closed on pin wire.
        if (!aura::core::lifetime::wire_general_object_create_pair_or_required_fail(
                expr_pool_pin, expr_flat_pin, static_cast<void*>(pool), static_cast<void*>(flat)))
            return make_void();
        auto root = ev.data_to_flat(a[0], *flat, *pool, 0);
        if (root == aura::ast::NULL_NODE)
            return make_void();
        flat->root = root;
        auto result = ev.eval_flat(*flat, *pool, root, ev.top_);
        if (result)
            return *result;
        return make_void();
    });

    add(aura::compiler::prim::kCurrentSource, [&ev](std::span<const EvalValue> a) -> EvalValue {
        // Dual-workspace (Phase 1): default reads the per-eval current source
        // (the AST being evaluated right now), set by CompilerService::eval /
        // eval_ir / exec_jit. Optional :workspace keyword reads the persistent
        // EDSL workspace (set via (set-code ...)).
        // Issue #2918: agent checkpoints (mutate :snapshot / ast:diff) and stdlib
        // refactor helpers MUST pass :workspace for user-script intent.
        // Bare (current-source) is wrong for mutate → snapshot → restore loops.
        //
        // Issue #2922: unparse is aura::ast::unparse_to_string (library).
        // Keywords (any order): :workspace | :pretty | :define-fn-sugar
        // Default options preserve compact single-line output (#2921).
        //
        // Use an enum to distinguish "user asked for :workspace" (even if
        // ev.workspace_flat_ is null) from "no preference" (use ev.current_flat()).
        // This matters because ev.workspace_flat_ is null until (set-code ...) is
        // called, and the test expects a different result in that case.
        enum class Source { Default, Workspace };
        Source which = Source::Default;
        bool preserve_text = false;
        aura::ast::UnparseOptions uopts{};
        for (const auto& arg : a) {
            if (!types::is_keyword(arg))
                continue;
            auto kidx = types::as_keyword_idx(arg);
            if (kidx >= ev.keyword_table_.size())
                continue;
            const auto& kw = ev.keyword_table_[kidx];
            if (kw == ":workspace")
                which = Source::Workspace;
            else if (kw == ":preserve")
                preserve_text = true;
            else if (kw == ":pretty")
                uopts.pretty = true;
            else if (kw == ":define-fn-sugar")
                uopts.define_fn_sugar = true;
        }
        const aura::ast::FlatAST* flat = nullptr;
        const aura::ast::StringPool* pool = nullptr;
        switch (which) {
            case Source::Workspace:
                flat = ev.workspace_flat_;
                pool = ev.workspace_pool_;
                break;
            case Source::Default:
                flat = ev.current_flat();
                pool = ev.current_pool();
                break;
        }
        if (!flat || !pool)
            return make_string(0);

        // Issue #5412: the source-preserving export path. mutate:rebind patches
        // the set-code text and stamps the new generation; untouched comments
        // and whitespace stay byte-identical. Fall back to unparse when the
        // stamp is stale or a pretty/sugar view was requested.
        if (which == Source::Workspace && preserve_text && !uopts.pretty &&
            !uopts.define_fn_sugar && ev.workspace_source_text_valid_ &&
            !ev.workspace_source_text_.empty() &&
            ev.workspace_source_text_generation_ == flat->generation()) {
            const auto id = static_cast<std::uint64_t>(
                ev.push_string_heap(std::string(ev.workspace_source_text_)));
            return make_string(id);
        }

        auto src = aura::ast::unparse_to_string(*flat, *pool, flat->root, uopts);
        const auto id = static_cast<std::uint64_t>(ev.push_string_heap(std::move(src)));
        return make_string(id);
    });
}

// (query :api-reference) — registered primitive table for LLM reference (#1434).
// Issue #5094: the *deprecated* section prints PrimMeta.doc (the real
// replacement). It does not tell the caller to re-run the old name through
// (engine:metrics "name").
void RegSplitParts::register_api_reference_primitive(PrimRegistrar add, Evaluator& ev) {
    ev.primitives().add_hidden("qr:api-reference", [&ev](const auto&) -> EvalValue {
        std::string out = "Available Aura primitives:\n\n";
        std::vector<std::pair<std::string, std::string>> deprecated;
        deprecated.reserve(::aura::scale::kBits32);
        for (std::size_t i = 0; i < ev.primitives_.slot_count(); ++i) {
            auto name = ev.primitives_.name_for_slot(i);
            if (name.empty())
                continue;
            const auto& meta = ev.primitives_.meta_for_slot(i);
            if (meta.deprecated) {
                deprecated.emplace_back(std::string(name), meta.doc);
                continue; // listed under *deprecated* section
            }
            out += "  " + std::string(name) + "\n";
        }
        if (!deprecated.empty()) {
            out += "\n*deprecated*:\n";
            for (const auto& [n, doc] : deprecated) {
                out += "  " + n;
                if (!doc.empty())
                    out += "  " + doc;
                out += "\n";
            }
        }
        out += "\nStandard library: (require std/name) loads with prefix (std/name:func-name)\n";
        out += "Or (require std/name all:) for bare names\n";
        out += "\nTool bus (require \"std/bus\" all:):\n";
        out += "  (bus:attach path workspace role caps channels) -> (ok session size caps)\n";
        out += "  (bus:detach session)\n";
        out += "  (bus:subscribe session channel) / (bus:query session channel since-gen "
               "since-count)\n";
        out += "  (bus:publish session key value) / bus:publish-cct / bus:publish-patch / "
               "bus:publish-worldline\n";
        out += "  (bus:project-nodes session) projects the live workspace FlatAST into the "
               "Nodes channel\n";
        out += "  (bus:project-cct session) / (bus:project-patches session) / "
               "(bus:project-worldlines session) project live call sites, mutation patches "
               "and rebind worldlines\n";
        out += "  (bus:hotspots session top) aggregates the CCT by mid; "
               "(bus:diff-worldlines session id-a id-b) diffs two worldlines' patches\n";
        out += "  (bus:constraints session) reads the versioned constraint set "
               "(name + EDSL source) from the image\n";
        out += "  (bus:install-constraint session name source) / (bus:rollback-constraints "
               "session) change the versioned set; needs constraint-write\n";
        out += "  (bus:trial session channel) / (bus:keep session worldline node value) / "
               "(bus:rollback session worldline)\n";
        out += "  (bus:grant session bits channels loans expires worldline) / (bus:revoke session "
               "token)\n";
        out += "  (bus:audit session worldline) / (bus:help)\n";
        out += "  (bus:bind-gate session worldline round workload seed verifier folds threshold "
               "control verdict windows) / (bus:gate-evidence session worldline) — the "
               "statistical admission (#5391)\n";
        out += "  (bus:audit-replay session) / (bus:audit-evo session) — the audit replay: the "
               "worldline lineage, its integrity findings and the evo schema v2 export (#5392)\n";
        out += "  (bus:round-open session) / (bus:round-state session) / (bus:round-budget "
               "session) — the admission round state machine (#5393)\n";
        out += "  (bus:degradation-state session) / (bus:degrade-install session ...) / "
               "(bus:degrade-rollback session) — the host's degradation detector (#5394)\n";
        out += "  needs: read for subscribe/query/audit; publish for publish*; "
               "trial/keep/rollback; grant; constraint-write for constraint changes\n";
        out +=
            "  failures: (error code message); codes: schema-mismatch seals-missing loan-exhausted "
            "image-full validation-failed permission unregistered-id transport-failed\n";
        out += "Try it: (require std/list all:) then (sort (list 3 1 2))\n";
        out += "Metrics facade: (engine:metrics) / (require \"std/engine-metrics\" all:)\n";
        const auto id = static_cast<std::uint64_t>(ev.push_string_heap(std::move(out)));
        return make_string(id);
    });
}

// (eval-current) — evaluate the workspace AST. The #4598 dirty-focus IR
// bind lives in eval_current_bind_dirty_lambdas (Issue #5032).
void RegSplitParts::register_eval_current_primitive(PrimRegistrar add, Evaluator& ev,
                                                    MakeErrorVal mev) {
    // (eval-current) — Evaluate the current workspace AST
    //
    // Issue #2686: hold WorkspaceFlatPin for the FULL eval_flat walk so
    // concurrent fiber mutate:rebind cannot race FlatAST::get (SIGABRT).
    // Wave1 B-03 still applies for *same-thread* nested mutate:* under this
    // shared pin — MutationBoundary fails closed via TLS (see
    // note_eval_current_shared_* / Guard ctor). Prefer outer Guard when
    // evaluating code that itself mutates.
    // #4682 step 6a toggle: AURA_EVAL_CURRENT_JIT_INCREMENTAL=1 (opt-in until
    // the suite is green both ways).
    static auto eval_current_jit_incremental_6a = []() -> bool {
        static const bool on = [] {
            const char* e =
                ::aura::config::raw(::aura::config::Key::AURA_EVAL_CURRENT_JIT_INCREMENTAL);
            return e && e[0] == '1';
        }();
        return on;
    };
    add(aura::compiler::prim::kEvalCurrent, [&ev, mev](const auto& a) -> EvalValue {
        aura::compiler::phase_stats::Scope phase_eval_current(
            aura::compiler::phase_stats::EvalCurrent);
        // Phase 4: (eval-current :jit) — re-parse **authoritative** workspace
        // source (Issue #2920 SSOT). Prefer live unparse (get_workspace_source_fn_
        // / CompilerService); never JIT from pre-mutate workspace_source_text_
        // after Guard exit. Empty → fall through to tree-walker on FlatAST.
        if (a.size() == 1 && types::is_keyword(a[0])) {
            auto kidx = types::as_keyword_idx(a[0]);
            if (kidx < ev.keyword_table_.size() && ev.keyword_table_[kidx] == ":jit") {
                // #4682 step 6a: route :jit onto the trusted incremental IR.
                // The legacy branch below unparses + re-parses + fully
                // typechecks + re-lowers the whole workspace per call (~17 ms
                // of O(W) at W=1000; #4679). The incremental route reuses the
                // post-rebind relowered ir_cache_v2_ entries and binds the
                // dirty cone via IR (specialize_workspace_lambdas_via_ir:
                // per-define gate, tree-walker fallback).
                if (eval_current_jit_incremental_6a()) {
                    // fall through to the incremental path below (relower dirty + IR bind of the
                    // dirty cone)
                } else if (ev.try_jit_fn_) {
                    std::string src = ev.authoritative_workspace_source();
                    if (!src.empty()) {
                        auto jit_result = ev.try_jit_fn_(src);
                        if (jit_result)
                            return *jit_result;
                    }
                }
            }
        }
        std::atomic_ref<std::uint64_t>(ev.coverage_counters_[2])
            .fetch_add(1, std::memory_order_relaxed);
        // set-code errors are evaluator-local (not under workspace_mtx_).
        // Issue #5315: a pending parse failure is an error value, not a
        // pair the caller can drop on the way to a later form.
        auto pending = ev.take_set_code_error();
        if (!pending.first.empty()) {
            auto kind = std::move(pending.first);
            auto msg = std::move(pending.second);
            if (kind == "parse") {
                if (!msg.starts_with("parse-error:"))
                    msg.insert(0, "parse-error: ");
                return make_primitive_error(ev.string_heap_, ev.error_values_, msg,
                                            ev.primitive_error_counter_ptr());
            }
            return mev(kind, msg);
        }

        // Issue #2686: exclusive workspace lock for full eval (serializes
        // concurrent fiber rebind+eval on CLI). Adopts outer Guard unique.
        // Nested mutate under this lock fails closed via TLS.
        Evaluator::WorkspaceUniqueIfNeeded eval_ulock(ev, /*eval_current_pin=*/true);

        if (!ev.workspace_flat_ || !ev.workspace_pool_)
            return make_void();
        aura::ast::FlatAST* flat = ev.workspace_flat_;
        aura::ast::StringPool* pool = ev.workspace_pool_;
        const std::uint64_t pin_gen = ev.workspace_flat_generation();
        const aura::ast::NodeId root = flat->root;

        // Issue #1495: partial re-lower dirty ir_cache_v2_ defines.
        if (ev.relower_dirty_defines_fn_)
            ev.relower_dirty_defines_fn_();
        auto expanded = aura::compiler::macro_expand_all(*flat, *pool, root);
        // Issue #4078: do not eval_flat / cache a refused half-expand.
        // Reason string stays hygiene-pass-limit (or the other deny code).
        if (const char* why = hygiene_expand_deny_why())
            return mev(why, why);
        std::atomic_ref<std::uint64_t>(ev.coverage_counters_[4])
            .fetch_add(1, std::memory_order_relaxed);

        // Incremental eval cache (Issue #32b / #159 / #1441).
        // Issue #3915 / #3918: dirty-check the *root*, not the last child.
        // Lockless rebind set_child's a new lambda that is not itself
        // marked dirty; last-form-only would cache-hit the pre-rebind
        // closure (and leave stdin looking at a stale eval-current).
        // Issue #4079: display/newline/print/write must run again on the
        // next eval-current. A clean value cache would return () and
        // drop the effect from that response.
        auto replay_io_effects = [](aura::ast::FlatAST& f, aura::ast::StringPool& pool) {
            static constexpr std::string_view kIo[] = {"display", "newline", "print", "write"};
            // Issue #4598 residual: SoA-only probe. The former f.get(id) walk
            // assembled a full NodeView (child PCV + field copies) for every
            // live node of the workspace on EVERY eval-current — measured as
            // ~16% of the single-define hot-swap loop at W=200 (callgrind:
            // 698k assemble_nodeview calls per 20 iterations). tag/sym_id are
            // single-column loads and children() is a borrowed span, so the
            // scan stays O(nodes) but no longer allocates or copies NodeView
            // fields it does not read.
            const auto n = f.size();
            for (aura::ast::NodeId id = 0; id < n; ++id) {
                if (f.is_free_slot(id))
                    continue;
                if (f.tag(id) != aura::ast::NodeTag::Call)
                    continue;
                const auto ch = f.children(id);
                if (ch.empty())
                    continue;
                const auto callee = ch[0];
                if (callee == aura::ast::NULL_NODE || callee >= n)
                    continue;
                if (f.tag(callee) != aura::ast::NodeTag::Variable)
                    continue;
                const auto name = pool.resolve(f.sym_id(callee));
                for (auto io : kIo) {
                    if (name == io)
                        return true;
                }
            }
            return false;
        };
        const bool replay_io = replay_io_effects(*flat, *pool);
        {
            const auto gen = flat->generation();
            if (!replay_io && expanded != aura::ast::NULL_NODE &&
                !flat->has_dirty_subtree(expanded) && ev.last_eval_current_result_ &&
                gen == ev.last_eval_current_generation_) {
                // The workspace hold above bumped the content epoch; this
                // cache hit does not rebuild the top-level closures, so
                // restamp them before returning.
                ev.restamp_top_workspace_closures_current_epoch();
                return *ev.last_eval_current_result_;
            }
        }
        if (replay_io) {
            for (aura::ast::NodeId id = 0; id < flat->size(); ++id)
                flat->clear_cached_value(id);
        }

        // Issue #3915: eval-current walks workspace Defines into top_ and
        // Env::set_pool re-keys top_ to the workspace StringPool. Stdin /
        // in-flight script evals intern names in a *different* pool; after
        // the re-key, bind_symid of the outer define resolves empty/wrong
        // and *seeded* / lambda params / later primitives look unbound.
        // Restore the caller's pool so string mirrors stay on the script.
        struct RestoreTopPool {
            Env& top;
            const aura::ast::StringPool* saved;
            explicit RestoreTopPool(Env& t)
                : top(t)
                , saved(t.pool()) {}
            RestoreTopPool(const RestoreTopPool&) = delete;
            RestoreTopPool& operator=(const RestoreTopPool&) = delete;
            RestoreTopPool(RestoreTopPool&&) = delete;
            RestoreTopPool& operator=(RestoreTopPool&&) = delete;
            ~RestoreTopPool() {
                if (saved && saved != top.pool())
                    top.set_pool(saved);
            }
        } restore_top_pool(ev.top_env());

        // Issue #5700: evolved application code is root, even when a package
        // called eval-current. Nested package loads push their own frame.
        Evaluator::PackageFrame evolved_root(ev, 0);
        if (evolved_root.exceeded()) // Issue #5819: fail closed
            return ev.make_typed_error(ev.package_depth_exceeded_message(0),
                                       aura::diag::ErrorKind::InternalError);
        auto result = ev.eval_flat(*flat, *pool, expanded, ev.top_);

        // Issue #2579 / #687: after tree-walker multi-define, record value
        // define cell indices for IR lowering (replaces eager
        // bind_value_define_via_ir during set-code populate which overwrote
        // TW results with IR closures).
        if (result && ev.sync_workspace_value_cells_fn_)
            ev.sync_workspace_value_cells_fn_();
        // Issue #4357: workspace Lambda defines run on the IR interpreter
        // after the tree-walker bind. Value defines are not overwritten.
        // File-mode eval never reaches this, so that comparison stays on
        // the tree walker.
        // Issue #4598: a small dirty set binds only the roots. specialize
        // walks transitive called_by, so a caller of the direct caller
        // (chain2) does not keep an inlined body. Empty or large dirty
        // sets keep the full specialize, which no-ops above the
        // workspace specialize cap (#5388). The body lives in the
        // RegSplitParts::eval_current_bind_dirty_lambdas part helper
        // (Issue #5032), an Evaluator friend, so the private workspace
        // fields stay reachable.
        if (result)
            RegSplitParts::eval_current_bind_dirty_lambdas(ev);

        // Cache + clear dirty only if workspace still same generation.
        if (ev.workspace_flat_ == flat && ev.workspace_flat_generation() == pin_gen) {
            if (result) {
                ev.last_eval_current_result_ = *result;
                ev.last_eval_current_generation_ = flat->generation();
            }
            ev.ensure_macro_hygiene_contract();
            flat->clear_all_dirty();
        } else if (result) {
            // Workspace swapped mid-eval: still return the value, skip
            // dirty clear / cache stamp against a foreign flat.
            ev.last_eval_current_result_ = *result;
        }

        if (!result) {
            auto& diag = result.error();
            auto kind = std::string(kind_name(diag.kind));
            auto msg = diag.format();
            return mev(kind, msg);
        }
        // Issue #2484: auto-fix-on-closure REMOVED.
        // Former path re-invoked the last workspace Define with hardcoded
        // arg patterns (5 / "test" / lists) whenever eval-current returned a
        // closure. That was wrong (last Define ≠ returned closure), ran side
        // effects without capability checks, and could hang on infinite
        // loops. Closures are returned unchanged — callers invoke explicitly.
        // Issue #4273: drop prim shadows installed by this workspace walk
        // (define > / null? / list) so Soft Path B pick-best after
        // set-code scoring still resolves language prims.
        // Issue #4477: scoped to names the walked workspace itself defines
        // (top-level Define heads in the expanded flat, value or lambda).
        // The historical blanket drop also unbound pre-existing user
        // defines and module exports that legitimately shadow a primitive
        // (e.g. check), so the first set-code + eval-current silently
        // rerouted their call sites to the primitive. Bindings no
        // workspace define carries — the user's own top-level defines and
        // module exports — keep shadowing; a name the reloaded workspace
        // defines still falls through to the prim table (#4273 AC23).
        {
            std::vector<std::pair<std::string, aura::ast::SymId>> ws_prim_defines;
            if (expanded != aura::ast::NULL_NODE) {
                const auto rv = flat->get(expanded);
                if (rv.tag == aura::ast::NodeTag::Define) {
                    if (rv.sym_id != aura::ast::INVALID_SYM) {
                        // #4682 B: probe with the view; mint only on a hit.
                        const auto nm = pool->resolve(rv.sym_id);
                        if (!nm.empty() && ev.top_env().lookup_primitive(nm))
                            ws_prim_defines.emplace_back(std::string(nm), rv.sym_id);
                    }
                } else {
                    for (auto child : rv.children) {
                        if (child == aura::ast::NULL_NODE || child >= flat->size() ||
                            flat->is_free_slot(child))
                            continue;
                        if (flat->tag(child) != aura::ast::NodeTag::Define)
                            continue;
                        const auto cv_sym = flat->sym_id(child);
                        if (cv_sym == aura::ast::INVALID_SYM)
                            continue;
                        const auto nm = pool->resolve(cv_sym);
                        if (!nm.empty() && ev.top_env().lookup_primitive(nm))
                            ws_prim_defines.emplace_back(std::string(nm), cv_sym);
                    }
                }
            }
            // Dual-write rollback: unbind_local removes the string mirror
            // only (Issue #2872); the walk re-keyed bindings_symid_ to the
            // workspace pool (Issue #2868), and the IR/file executor
            // resolves heads by SymId — unbind_local_symid with the same
            // workspace-pool SymId or the reload keeps resolving the stale
            // shadow on the SymId path.
            for (const auto& [n, sym] : ws_prim_defines) {
                (void)ev.top_env().unbind_local(n);
                (void)ev.top_env().unbind_local_symid(sym);
            }
        }
        return *result;
    });
}

// (eval-current-output) — evaluate the workspace, return captured display output.
void RegSplitParts::register_eval_current_output_primitive(PrimRegistrar add, Evaluator& ev,
                                                           MakeErrorVal mev) {
    // (eval-current-output) — Evaluate workspace, return display output as string
    // Captures all display output during eval via fd-level redirection.
    // Wave1 B-03: same short-pin then unlock pattern as eval-current.
    add(aura::compiler::prim::kEvalCurrentOutput, [&ev, mev](const auto&) {
        // Issue #5700: same root stamp as eval-current.
        Evaluator::PackageFrame evolved_root(ev, 0);
        if (evolved_root.exceeded()) // Issue #5819: fail closed
            return ev.make_typed_error(ev.package_depth_exceeded_message(0),
                                       aura::diag::ErrorKind::InternalError);
        // Issue #5315: same catchable pending-parse face as eval-current.
        auto pending = ev.take_set_code_error();
        if (!pending.first.empty()) {
            auto kind = std::move(pending.first);
            auto msg = std::move(pending.second);
            if (kind == "parse") {
                if (!msg.starts_with("parse-error:"))
                    msg.insert(0, "parse-error: ");
                return make_primitive_error(ev.string_heap_, ev.error_values_, msg,
                                            ev.primitive_error_counter_ptr());
            }
            return mev(kind, msg);
        }
        aura::ast::FlatAST* flat = nullptr;
        aura::ast::StringPool* pool = nullptr;
        std::uint64_t pin_gen = 0;
        aura::ast::NodeId root = aura::ast::NULL_NODE;
        {
            auto pin = ev.pin_workspace_flat();
            if (!pin || !pin.pool())
                return make_void();
            flat = pin.get();
            pool = pin.pool();
            pin_gen = pin.generation();
            root = flat->root;
        }
        auto expanded = aura::compiler::macro_expand_all(*flat, *pool, root);
        // Issue #4078: do not eval or capture output of a refused half-expand.
        if (const char* why = hygiene_expand_deny_why())
            return mev(why, why);
        // Redirect stdout to a temp file (fd-level, catches fprintf too)
        std::fflush(stdout);
        // #4936: owned, so an eval that throws no longer leaks the stream.
        const ::aura::core::unique_file tmp{std::tmpfile()};
        if (!tmp) {
            auto result = ev.eval_flat(*flat, *pool, expanded, ev.top_);
            {
                auto pin = ev.pin_workspace_flat();
                if (pin && pin.get() == flat && pin.generation() == pin_gen)
                    flat->clear_all_dirty();
            }
            if (!result) {
                auto msg = result.error().format();
                const auto sidx = static_cast<std::uint64_t>(ev.push_string_heap(msg));
                return make_string(sidx);
            }
            return *result;
        }
        int new_fd = ::fileno(tmp.get());
        int old_fd = ::dup(STDOUT_FILENO);
        ::dup2(new_fd, STDOUT_FILENO);
        auto result = ev.eval_flat(*flat, *pool, expanded, ev.top_);
        {
            auto pin = ev.pin_workspace_flat();
            if (pin && pin.get() == flat && pin.generation() == pin_gen)
                flat->clear_all_dirty();
        }
        std::fflush(stdout);
        ::dup2(old_fd, STDOUT_FILENO);
        ::close(old_fd);
        std::rewind(tmp.get());
        std::string captured;
        std::array<char, aura::compiler::io::kReadChunk> buf{};
        std::size_t n = 0;
        while ((n = std::fread(buf.data(), 1, buf.size(), tmp.get())) > 0)
            captured.append(buf.data(), n);
        if (!result) {
            auto& diag = result.error();
            auto kind = std::string(kind_name(diag.kind));
            auto diag_str = diag.format();
            auto combined = "[" + std::string(kind) + "] " + diag_str;
            if (!captured.empty()) {
                combined.push_back('\n');
                combined.append(captured);
            }
            captured = std::move(combined);
        }
        const auto sidx = static_cast<std::uint64_t>(ev.push_string_heap(captured));
        return make_string(sidx);
    });
}

// (eval:async code) — evaluate on the thread pool when one is live.
void RegSplitParts::register_eval_async_primitive(PrimRegistrar add, Evaluator& ev) {
    // (eval:async code) — Evaluate code asynchronously on the thread pool.
    // Returns the result as a string, or error message.
    // In serve-async mode, the eval runs on a background thread and the
    // calling fiber yields until the result is ready.
    // Without a pool (e.g. evaluator-only test targets) it falls back to
    // synchronous eval (same as (eval code)).
    add("eval:async", [&ev](std::span<const EvalValue> a) -> EvalValue {
        if (a.empty() || !is_string(a[0]))
            return make_void();
        auto& code = ev.mutable_string_at(as_string_idx(a[0]));
        if (auto* offload = aura::messaging::g_offload_eval) {
            // Issue #4887: OffloadService interface; parks a fiber caller.
            auto result_str = offload->eval_async(code);
            const auto idx = static_cast<std::uint64_t>(ev.push_string_heap(result_str));
            return make_string(idx);
        }
        // Fallback: synchronous eval via the existing eval primitive
        auto eval_fn = ev.primitives_.lookup("eval");
        if (!eval_fn)
            return make_void();
        const auto sidx = static_cast<std::uint64_t>(ev.push_string_heap(code));
        auto result = (*eval_fn)({make_string(sidx)});
        // Format result as string
        auto formatted = ev.with_symbol_and_keyword_tables(
            [&](std::span<const std::string> syms, std::span<const std::string> kws) {
                return aura::compiler::format_value(result, ev.string_heap_, ev.pairs_, 0,
                                                    &ev.primitives_, kws, ev.vector_heap_, syms);
            });
        const auto ris = static_cast<std::uint64_t>(ev.push_string_heap(std::move(formatted)));
        return make_string(ris);
    });
}

// Issue #4888: offload:* — background verification of a freeze snapshot.
void RegSplitParts::register_offload_primitives(PrimRegistrar add, Evaluator& ev,
                                                MakeErrorVal mev) {
    // (offload:snapshot)                → snapshot handle (current workspace source)
    // (offload:submit snap '(stages) :class 'compile) → ticket handle
    // (offload:await ticket [:timeout-ms n]) → result hash
    // (offload:poll ticket)             → :queued | :running | :done | :failed |
    //                                     :cancelled | :rejected
    // (offload:cancel ticket)           → #t | #f
    //
    // The snapshot registry and the private CompilerService job live outside
    // the evaluator module (messaging_bridge g_offload_*); the primitive table
    // only marshals values. Non-fiber contexts degrade to mode: sync.
    // Issue #5513: a shared_ptr keeps one source copy per handle (not one
    // per lookup) and the entry is erased when submit consumes it; the table
    // is capped so a snapshot loop cannot grow without bound.
    constexpr std::size_t kMaxOffloadSnapshots = 64;
    struct OffloadHandles {
        std::mutex mutex;
        std::unordered_map<std::int64_t, std::shared_ptr<const std::string>> snapshots;
        std::int64_t next_snapshot = 1;
    };
    auto offload_handles = std::make_shared<OffloadHandles>();

    auto offload_kw = [&ev](std::string_view name) -> EvalValue {
        std::string key = ":";
        key += name;
        return ev.intern_keyword(key);
    };
    auto offload_hash = [&ev](std::span<const std::pair<std::string, EvalValue>> kvs) -> EvalValue {
        auto hash_fn = ev.primitives_.lookup("hash");
        if (!hash_fn)
            return make_void();
        std::vector<EvalValue> args;
        args.reserve(kvs.size() * 2);
        for (const auto& [key, value] : kvs) {
            const auto idx = static_cast<std::uint64_t>(ev.push_string_heap(key));
            args.push_back(make_string(idx));
            args.push_back(value);
        }
        return (*hash_fn)(args);
    };
    auto offload_string_list = [&ev](const std::vector<std::string>& items) -> EvalValue {
        auto list_fn = ev.primitives_.lookup("list");
        if (!list_fn)
            return make_void();
        std::vector<EvalValue> args;
        args.reserve(items.size());
        for (const auto& item : items) {
            const auto idx = static_cast<std::uint64_t>(ev.push_string_heap(item));
            args.push_back(make_string(idx));
        }
        return (*list_fn)(args);
    };
    auto offload_stage_name = [&ev](const EvalValue& v) -> std::optional<std::string> {
        if (is_string(v) && as_string_idx(v) < ev.string_heap_.size())
            return ev.string_at(as_string_idx(v));
        if (types::is_symbol(v)) {
            if (auto name = ev.symbol_name_at(types::as_symbol_idx(v)))
                return *name;
        }
        if (types::is_keyword(v)) {
            if (auto name = ev.keyword_name_at(types::as_keyword_idx(v)))
                return name->size() > 1 && name->front() == ':' ? name->substr(1) : *name;
        }
        return std::nullopt;
    };
    auto offload_result_hash = [offload_hash, offload_string_list,
                                offload_kw](const aura::messaging::OffloadTicketResult& r) {
        std::vector<std::pair<std::string, EvalValue>> test_kvs;
        test_kvs.emplace_back("passed", make_int(static_cast<std::int64_t>(r.tests_passed)));
        test_kvs.emplace_back("failed", make_int(static_cast<std::int64_t>(r.tests_failed)));
        test_kvs.emplace_back("failures", offload_string_list(r.test_failures));
        auto tests = offload_hash(test_kvs);
        std::vector<std::string> diags = r.diagnostics;
        if (!r.error.empty())
            diags.push_back(r.error);
        std::vector<std::pair<std::string, EvalValue>> timing_kvs;
        timing_kvs.emplace_back("queue-us", make_int(static_cast<std::int64_t>(r.queue_us)));
        timing_kvs.emplace_back("exec-us", make_int(static_cast<std::int64_t>(r.exec_us)));
        std::vector<std::pair<std::string, EvalValue>> kvs;
        kvs.emplace_back("status", offload_kw(r.status));
        kvs.emplace_back("diagnostics", offload_string_list(diags));
        kvs.emplace_back("tests", tests);
        kvs.emplace_back("timing", offload_hash(timing_kvs));
        kvs.emplace_back("mode", offload_kw(r.mode));
        return offload_hash(kvs);
    };

    add("offload:snapshot", [&ev, offload_handles, mev](const auto&) -> EvalValue {
        std::string source = ev.authoritative_workspace_source();
        std::scoped_lock lock(offload_handles->mutex);
        if (offload_handles->snapshots.size() >= kMaxOffloadSnapshots)
            return mev("snapshot-limit", "offload:snapshot: too many unconsumed snapshots (64)");
        const auto id = offload_handles->next_snapshot++;
        offload_handles->snapshots.emplace(id,
                                           std::make_shared<const std::string>(std::move(source)));
        return make_int(id);
    });

    add("offload:submit",
        [&ev, offload_handles, offload_stage_name, mev](std::span<const EvalValue> a) -> EvalValue {
            if (a.size() < 2 || !is_int(a[0]))
                return mev("bad-arg", "offload:submit: expected (snapshot stages ...)");
            if (!aura::messaging::g_offload_submit)
                return mev("offload-unavailable",
                           "offload:submit: offload bridge is not registered");
            const auto snap_id = as_int(a[0]);
            std::string source;
            {
                std::scoped_lock lock(offload_handles->mutex);
                auto it = offload_handles->snapshots.find(snap_id);
                if (it == offload_handles->snapshots.end())
                    return mev("bad-arg", "offload:submit: unknown snapshot handle");
                if (it->second)
                    source = *it->second;
                // Issue #5513: the handle is consumed by its submit; keeping
                // it retained a full workspace-source copy per call.
                offload_handles->snapshots.erase(it);
            }
            std::vector<std::string> stages;
            auto collect_stage = [&](const EvalValue& v) {
                if (auto name = offload_stage_name(v))
                    stages.push_back(std::move(*name));
            };
            if (is_pair(a[1])) {
                auto cur = a[1];
                while (is_pair(cur)) {
                    const auto idx = as_pair_idx(cur);
                    if (idx >= ev.pairs_.size())
                        break;
                    collect_stage(ev.pairs_.load_car(PairSlotId::from_size(idx)));
                    cur = ev.pairs_.load_cdr(PairSlotId::from_size(idx));
                }
            } else if (is_vector(a[1])) {
                const auto idx = as_vector_idx(a[1]);
                if (idx < ev.vector_heap_.size())
                    for (const auto& v : ev.vector_slot(VectorSlotId::from_size(idx)))
                        collect_stage(v);
            } else {
                collect_stage(a[1]);
            }
            std::string klass = "compile";
            for (std::size_t i = 2; i + 1 < a.size(); i += 2) {
                const auto option = offload_stage_name(a[i]);
                if (!option)
                    continue;
                if (*option == "class") {
                    if (auto name = offload_stage_name(a[i + 1]))
                        klass = std::move(*name);
                }
            }
            const int ticket = aura::messaging::g_offload_submit(
                std::move(source), std::move(stages), std::move(klass));
            if (ticket == -1)
                return mev("queue-full", "offload:submit: offload queue is full");
            if (ticket == -2)
                return mev("quota-exceeded", "offload:submit: offload quota exceeded");
            if (ticket < 0)
                return mev("offload-unavailable",
                           "offload:submit: offload service is shutting down");
            return make_int(ticket);
        });

    add("offload:await",
        [offload_result_hash, offload_stage_name, mev](std::span<const EvalValue> a) -> EvalValue {
            if (a.empty() || !is_int(a[0]))
                return mev("bad-arg", "offload:await: expected a ticket handle");
            if (!aura::messaging::g_offload_await)
                return mev("offload-unavailable",
                           "offload:await: offload bridge is not registered");
            std::uint64_t timeout_ms = 0;
            for (std::size_t i = 1; i + 1 < a.size(); i += 2) {
                const auto option = offload_stage_name(a[i]);
                if (option && *option == "timeout-ms" && is_int(a[i + 1]) && as_int(a[i + 1]) > 0)
                    timeout_ms = static_cast<std::uint64_t>(as_int(a[i + 1]));
            }
            aura::messaging::OffloadTicketResult result;
            if (!aura::messaging::g_offload_await(static_cast<int>(as_int(a[0])), timeout_ms,
                                                  result))
                return mev("timeout", "offload:await: ticket did not finish before the timeout");
            return offload_result_hash(result);
        });

    add("offload:poll", [offload_kw, mev](std::span<const EvalValue> a) -> EvalValue {
        if (a.empty() || !is_int(a[0]))
            return mev("bad-arg", "offload:poll: expected a ticket handle");
        if (!aura::messaging::g_offload_poll)
            return mev("offload-unavailable", "offload:poll: offload bridge is not registered");
        return offload_kw(aura::messaging::g_offload_poll(static_cast<int>(as_int(a[0]))));
    });

    add("offload:cancel", [mev](std::span<const EvalValue> a) -> EvalValue {
        if (a.empty() || !is_int(a[0]))
            return mev("bad-arg", "offload:cancel: expected a ticket handle");
        if (!aura::messaging::g_offload_cancel)
            return make_bool(false);
        return make_bool(aura::messaging::g_offload_cancel(static_cast<int>(as_int(a[0]))));
    });
}

// (typecheck-current) / (typecheck-status) — both ride run_workspace_typecheck.
void RegSplitParts::register_typecheck_primitives(PrimRegistrar add, Evaluator& ev) {
    // (typecheck-current) — Type check the workspace AST
    // Uses a persistent TypeRegistry across calls so type IDs are stable.
    //
    // Issue #159 Phase 5: skip the full traversal when the workspace
    // is clean. Caches the last result string. On a subsequent call
    // with a clean workspace (no dirty nodes anywhere), returns the
    // cached result without re-traversing. The cache is invalidated
    // implicitly by mutations: any mutation marks the root dirty via
    // mark_dirty_upward(), so has_dirty_subtree(root) becomes true
    // and we re-traverse.
    //
    // Win: repeated (typecheck-current) calls on an unchanged
    // workspace skip the O(N) tree walk entirely. Latency drops from
    // ~20us to ~1us in the cache-hit case.
    // Issue #4266: body extracted to run_workspace_typecheck() (shared with
    // the (typecheck-status) primitive below). The returned-string contract
    // is unchanged: "type: <T>\nno errors\n" or "type: <T>\ndiagnostics:\n…".
    add("typecheck-current", [&](const auto&) {
        auto st = run_workspace_typecheck(ev);
        if (!st) {
            const auto eidx = static_cast<std::uint64_t>(ev.push_string_heap("no workspace"));
            return make_string(eidx);
        }
        const auto sidx = static_cast<std::uint64_t>(ev.push_string_heap(st->report));
        return make_string(sidx);
    });


    // Issue #4266: (typecheck-status) — structured typecheck status for
    // stdlib gates. (typecheck-current) embeds diagnostics in a returned
    // STRING and returns normally on type errors, so the old
    // safe-refactor:replace-fn gate reported 'applied for ill-typed
    // replacements. Agents need a value they can branch on without
    // parsing English:
    //   #t   — workspace typechecks clean (no diagnostics)
    //   list — one record per diagnostic (#5250; was the report string)
    //   #f   — no workspace live
    // Issue #5250: the record is the #5240 schema — `code` is the stable kind
    // ident (never the enum ordinal), `message`, 1-based `line`/`column` when
    // the producer had a source location, optional `hint` and `notes`. Same
    // fields --error-format=json and serve replies emit, so the in-process
    // consumer (#5261/#5262) reads diagnostics instead of parsing text.
    // Shares run_workspace_typecheck() with typecheck-current: one
    // traversal, one Phase-5 cache (status and diagnostics cached in parity
    // via last_typecheck_ok_/_diags), one coverage counter — no second model.
    add("typecheck-status", [&](const auto&) {
        auto st = run_workspace_typecheck(ev);
        if (!st)
            return make_bool(false);
        if (st->ok)
            return make_bool(true);
        auto hash_fn = ev.primitives_.lookup("hash");
        auto list_fn = ev.primitives_.lookup("list");
        if (!hash_fn || !list_fn)
            return make_bool(false);
        auto heap_str = [&ev](std::string_view s) {
            return make_string(static_cast<std::uint64_t>(ev.push_string_heap(std::string(s))));
        };
        std::vector<EvalValue> records;
        records.reserve(st->diagnostics.size());
        for (const auto& d : st->diagnostics) {
            std::vector<EvalValue> kv;
            kv.push_back(heap_str("code"));
            kv.push_back(heap_str(aura::diag::kind_ident(d.kind)));
            kv.push_back(heap_str("message"));
            kv.push_back(heap_str(d.message));
            if (d.location.line > 0) {
                kv.push_back(heap_str("line"));
                kv.push_back(make_int(static_cast<std::int64_t>(d.location.line)));
                kv.push_back(heap_str("column"));
                kv.push_back(make_int(static_cast<std::int64_t>(d.location.column)));
            }
            if (!d.suggestion.empty()) {
                kv.push_back(heap_str("hint"));
                kv.push_back(heap_str(d.suggestion));
            }
            if (!d.context_stack.empty()) {
                std::vector<EvalValue> notes;
                notes.reserve(d.context_stack.size());
                for (const auto& n : d.context_stack)
                    notes.push_back(heap_str(n));
                kv.push_back(heap_str("notes"));
                kv.push_back((*list_fn)(notes));
            }
            records.push_back((*hash_fn)(kv));
        }
        return (*list_fn)(records);
    });
}

// (mutate :check name define-source) — Issue #4742 dry-run gate.
void RegSplitParts::register_mutate_check_primitive(PrimRegistrar add, Evaluator& ev,
                                                    MakeErrorVal mev) {
    // ── Issue #4742: (mutate :check name define-source) — dry-run gate ──
    // Parses the candidate define STRICTLY (parse_to_flat has no auto-close)
    // and typechecks it against the current workspace without installing
    // anything: no workspace mutation, no mutation-log entry, no epoch bump.
    //
    //   #t                             — parses and typechecks clean
    //   ("parse-error" "<message>")    — does not parse / is not a define
    //                                    for NAME
    //   ("type-error" (<record> ...))  — new diagnostics vs. the workspace,
    //                                    #5240 records (typecheck-status shape)
    //
    // Why not snapshot+rebind+restore: that path mutates the shared workspace
    // (single writer only), appends mutation-log records and moves the epoch.
    // Here the parse tree, the string pool and the type registry are all
    // call-local, so fiber bodies can gate candidates concurrently.
    // GUARD_EXEMPT: (#4742) a dry-run gate is read-only - it reads the
    // workspace under a shared lock, parses/typechecks in call-local
    // storage and writes nothing. No mutation boundary is entered, so the
    // registration is guard_exempt by construction.
    // Issue #5144: dispatch-only body — (mutate :check name code) resolves it
    // through the primitive table; the name has no public slot.
    ev.primitives().add_hidden(
        "mutate:check", [&ev, mev](std::span<const EvalValue> a) -> EvalValue {
            if (a.size() < 2 || !is_string(a[0]) || !is_string(a[1]))
                return mev("bad-arg", "usage: (mutate :check name define-source)");
            const auto name_idx = as_string_idx(a[0]);
            const auto code_idx = as_string_idx(a[1]);
            if (name_idx >= ev.string_heap_.size() || code_idx >= ev.string_heap_.size())
                return mev("bad-arg", "string index out of range");
            const std::string name(ev.string_at(name_idx));
            const std::string candidate(ev.string_at(code_idx));

            auto tagged = [&](const char* tag, const std::string& msg) -> EvalValue {
                const auto mid = static_cast<std::uint64_t>(ev.push_string_heap(msg));
                const auto tid = static_cast<std::uint64_t>(ev.push_string_heap(std::string(tag)));
                auto pid = ev.pairs_.size();
                ev.pairs_.push_back({make_string(mid), make_void()});
                auto head = ev.pairs_.size();
                ev.pairs_.push_back({make_string(tid), make_pair(pid)});
                return make_pair(head);
            };

            // (0) Strict paren balance — the one shared scanner (#5239).
            {
                const auto split = aura::compiler::form_split::split_top_level_forms(candidate);
                if (!split.ok())
                    return tagged("parse-error", split.error);
            }

            // (1) Strict parse of the candidate on its own.
            std::pmr::monotonic_buffer_resource scratch;
            const auto pmr_alloc = std::pmr::polymorphic_allocator<std::byte>{&scratch};
            std::string workspace_src;
            {
                aura::ast::StringPool cpool(pmr_alloc);
                aura::ast::FlatAST cflat(pmr_alloc);
                auto pr = aura::parser::parse_to_flat(candidate, cflat, cpool);
                if (!pr.success || pr.root == aura::ast::NULL_NODE) {
                    std::string msg = pr.error.empty() ? std::string("parse error") : pr.error;
                    return tagged("parse-error", msg);
                }
                auto root_v = cflat.get(pr.root);
                if (root_v.tag != aura::ast::NodeTag::Define)
                    return tagged("parse-error",
                                  "candidate is not a (define ...) form for " + name);
                std::string got = (root_v.sym_id == aura::ast::INVALID_SYM)
                                      ? std::string()
                                      : std::string(cpool.resolve(root_v.sym_id));
                if (!got.empty() && got != name)
                    return tagged("parse-error",
                                  "define name mismatch: expected " + name + ", got " + got);
            }

            // (2) Workspace source snapshot (read-only; no mutation).
            {
                Evaluator::WorkspaceSharedLock rlock(ev);
                if (ev.workspace_flat_ && ev.workspace_pool_ &&
                    ev.workspace_flat_->root != aura::ast::NULL_NODE &&
                    ev.workspace_flat_->root < ev.workspace_flat_->size() &&
                    !ev.workspace_flat_->is_free_slot(ev.workspace_flat_->root))
                    workspace_src = aura::ast::unparse_to_string(
                        *ev.workspace_flat_, *ev.workspace_pool_, ev.workspace_flat_->root);
            }

            // (3) Typecheck the composite (workspace + candidate) with a
            //     call-local registry, then diff diagnostics against the
            //     workspace baseline so pre-existing reports are not blamed on
            //     the candidate.
            auto typecheck_source = [&](const std::string& src,
                                        std::vector<aura::diag::Diagnostic>& out) -> bool {
                std::pmr::monotonic_buffer_resource tscratch;
                const auto talloc = std::pmr::polymorphic_allocator<std::byte>{&tscratch};
                aura::ast::StringPool pool(talloc);
                aura::ast::FlatAST flat(talloc);
                auto pr = aura::parser::parse_to_flat(src, flat, pool);
                if (!pr.success || pr.root == aura::ast::NULL_NODE)
                    return false;
                flat.root = pr.root;
                aura::core::TypeRegistry treg;
                aura::compiler::TypeChecker tc(treg);
                aura::diag::DiagnosticCollector diag;
                (void)tc.infer_flat(flat, pool, flat.root, diag);
                for (auto& d : diag.diagnostics()) {
                    // Issue #5944: a redefinition emits an informational
                    // "rechecked N dependent definitions" Note; a dry-run
                    // candidate must not turn that into a type-error.
                    if (d.kind == aura::diag::ErrorKind::Note)
                        continue;
                    out.push_back(d);
                }
                return true;
            };

            std::vector<aura::diag::Diagnostic> composite_diags;
            const std::string composite = workspace_src + "\n" + candidate;
            if (!typecheck_source(composite, composite_diags))
                return tagged("parse-error", "candidate does not parse in workspace context");
            if (composite_diags.empty())
                return make_bool(true);

            std::vector<aura::diag::Diagnostic> baseline_diags;
            if (!workspace_src.empty())
                (void)typecheck_source(workspace_src, baseline_diags);

            std::vector<aura::diag::Diagnostic> fresh;
            for (auto& d : composite_diags) {
                auto it = std::find_if(
                    baseline_diags.begin(), baseline_diags.end(),
                    [&](const aura::diag::Diagnostic& b) { return b.format() == d.format(); });
                if (it != baseline_diags.end())
                    baseline_diags.erase(it); // pre-existing diagnostic
                else
                    fresh.push_back(d);
            }
            if (fresh.empty())
                return make_bool(true);
            // #5250/#4266: the failure face is the #5240 record list (same
            // schema as typecheck-status), so callers never parse English.
            auto hash_fn = ev.primitives_.lookup("hash");
            auto list_fn = ev.primitives_.lookup("list");
            if (!hash_fn || !list_fn)
                return tagged("type-error", "");
            auto heap_str = [&ev](std::string_view s) {
                return make_string(static_cast<std::uint64_t>(ev.push_string_heap(std::string(s))));
            };
            std::vector<EvalValue> records;
            records.reserve(fresh.size());
            for (const auto& d : fresh) {
                std::vector<EvalValue> kv;
                kv.push_back(heap_str("code"));
                kv.push_back(heap_str(aura::diag::kind_ident(d.kind)));
                kv.push_back(heap_str("message"));
                kv.push_back(heap_str(d.message));
                if (d.location.line > 0) {
                    kv.push_back(heap_str("line"));
                    kv.push_back(make_int(static_cast<std::int64_t>(d.location.line)));
                    kv.push_back(heap_str("column"));
                    kv.push_back(make_int(static_cast<std::int64_t>(d.location.column)));
                }
                if (!d.suggestion.empty()) {
                    kv.push_back(heap_str("hint"));
                    kv.push_back(heap_str(d.suggestion));
                }
                if (!d.context_stack.empty()) {
                    std::vector<EvalValue> notes;
                    notes.reserve(d.context_stack.size());
                    for (const auto& n : d.context_stack)
                        notes.push_back(heap_str(n));
                    kv.push_back(heap_str("notes"));
                    kv.push_back((*list_fn)(notes));
                }
                records.push_back((*hash_fn)(kv));
            }
            {
                std::vector<EvalValue> out;
                out.reserve(2);
                out.push_back(heap_str("type-error"));
                out.push_back((*list_fn)(records));
                return (*list_fn)(out);
            }
        });
}

// (typecheck-incremental) — Issue #159 Phase 1 incremental typecheck.
void RegSplitParts::register_typecheck_incremental_primitive(PrimRegistrar add, Evaluator& ev) {
    // Issue #159 Phase 1: (typecheck-incremental) — incremental
    // typecheck using the most recent MutationRecord from the
    // mutation log. Routes through TypeChecker::infer_flat_partial
    // (the per-subtree re-inference path) instead of doing a full
    // traversal. Returns the number of nodes re-inferred
    // (cache hits don't count). On a workspace with no
    // recent mutations, returns 0 (no-op).
    //
    // Usage pattern in Aura:
    //   (mutate :rebind "f" "..." "...")
    //   (typecheck-incremental)   ; re-infer only what changed
    //   (query:type "f")
    //
    // Compared to (typecheck-current), this is faster for small
    // mutations because the type checker only walks the dirty
    // subtree. The win scales with workspace size.
    add("typecheck-incremental", [&ev](const auto& a) -> EvalValue {
        ::aura::compiler::lock_order::AuditScope ws_rank(
            ::aura::compiler::lock_order::Level::Workspace);
        std::shared_lock<std::shared_mutex> rlock(ev.workspace_mtx_);
        std::atomic_ref<std::uint64_t>(ev.coverage_counters_[1])
            .fetch_add(1, std::memory_order_relaxed);
        if (!ev.workspace_flat_ || !ev.workspace_pool_) {
            const auto eidx = static_cast<std::uint64_t>(ev.push_string_heap("no workspace"));
            return make_string(eidx);
        }
        // Find the most recent mutation record in the workspace's
        // mutation log. The log is append-only, so the last entry
        // is the most recent. If empty, no-op.
        const auto& log = ev.workspace_flat_->all_mutations();
        if (log.empty()) {
            const auto ridx =
                static_cast<std::uint64_t>(ev.push_string_heap("no mutations recorded"));
            return make_string(ridx);
        }
        const auto& rec = log.back();
        if (rec.target_node == aura::ast::NULL_NODE && rec.parent_id == aura::ast::NULL_NODE) {
            // Empty record — no-op.
            const auto ridx =
                static_cast<std::uint64_t>(ev.push_string_heap("empty mutation record"));
            return make_string(ridx);
        }
        // Lazily create persistent type registry (stable TypeIds
        // across calls) — same pattern as typecheck-current.
        (void)ev.ensure_type_registry();
        auto& treg = *static_cast<aura::core::TypeRegistry*>(ev.type_registry_ptr());
        aura::compiler::TypeChecker tc(treg);
        aura::diag::DiagnosticCollector diag;
        // Run the partial re-inference. The per-node path uses
        // the cache (skip clean nodes) and re-infers only the
        // affected subtree (descendants of target_node + dirty
        // ancestors). See type_checker_impl.cpp:2901 for the
        // full algorithm.
        std::size_t re_inferred =
            // Issue #2516: dirty txn entry (invalidate → re-infer → mirror).
            tc.infer_flat_partial_with_dirty_txn(*ev.workspace_flat_, *ev.workspace_pool_, rec,
                                                 diag);
        // Issue #3081: copy partial-infer authority (Soft TIMEOUT → false).
        // Issue #3082: do not grant_type_export_authority over mid/nested
        // provisional inflight (copy_infer refuses; persist still grants).
        ev.copy_infer_type_export_authority(tc.last_type_export_authoritative());
        std::string out = "re-inferred: " + std::to_string(re_inferred) + "\n";
        if (!diag.diagnostics().empty()) {
            out += "diagnostics:\n";
            for (auto& d : diag.diagnostics()) {
                out += "  [" + std::to_string(static_cast<int>(d.kind)) + "] " + d.format() + "\n";
            }
        }
        const auto ridx = static_cast<std::uint64_t>(ev.push_string_heap(out));
        return make_string(ridx);
    });
}

// Issue #104: AuraQuery type-introspection primitives.
void RegSplitParts::register_type_introspection_primitives(PrimRegistrar add, Evaluator& ev,
                                                           MakeErrorVal mev) {
    // ── Issue #104: AuraQuery type-introspection primitives ───────────
    // These are the LLM-facing surface for "let me ask the type
    // system what it thinks". All four read from the same cache
    // populated by (typecheck-current) (the FlatAST stores a
    // normalized TypeId per node after infer_flat runs). They do
    // not trigger inference on their own — the LLM should call
    // typecheck-current first, then query.

    // (get-inferred-type node-id) — Return the cached inferred
    // type for a single AST node, formatted as a string. Returns
    // "unknown" if the node has no cached type (e.g. the LLM
    // queried before typecheck-current ran).
    add("get-inferred-type", [&ev, mev](const auto& a) -> EvalValue {
        if (a.empty() || !is_int(a[0]))
            return mev("bad-arg", "usage: (get-inferred-type node-id)");
        if (!ev.workspace_flat_ || !ev.type_registry_ptr()) {
            const auto sidx = static_cast<std::uint64_t>(ev.push_string_heap("no-typecheck-yet"));
            return make_string(sidx);
        }
        auto node = static_cast<aura::ast::NodeId>(as_int(a[0]));
        auto& flat = *ev.workspace_flat_;
        // Issue #3081 / Issue #3237: authority first — never leak a
        // half-solved type (or a pre-Full-audit residual) when export is
        // not truth.
        if (!ev.type_export_authoritative()) {
            const auto sidx = static_cast<std::uint64_t>(
                ev.push_string_heap(ev.type_export_inflight() ? "in-flight" : "not-authoritative"));
            return make_string(sidx);
        }
        if (node >= flat.size()) {
            const auto sidx = static_cast<std::uint64_t>(ev.push_string_heap("out-of-range"));
            return make_string(sidx);
        }
        auto type_idx = flat.type_id(node);
        if (type_idx == 0) {
            const auto sidx = static_cast<std::uint64_t>(ev.push_string_heap("unknown"));
            return make_string(sidx);
        }
        auto& treg = *static_cast<aura::core::TypeRegistry*>(ev.type_registry_ptr());
        std::string formatted = treg.format_type(aura::core::TypeId{type_idx, 1});
        const auto sidx = static_cast<std::uint64_t>(ev.push_string_heap(formatted));
        return make_string(sidx);
    });

    // (query-type-of name) — Look up a top-level definition by
    // name and return its inferred type. The Define node's child
    // (the value/lambda) holds the cached type. The LLM uses
    // this to ask "what's the type of foo?" after a typecheck.
    add("query-type-of", [&ev, mev](const auto& a) -> EvalValue {
        if (a.empty() || !is_string(a[0]))
            return mev("bad-arg", "usage: (query-type-of name)");
        if (!ev.workspace_flat_ || !ev.workspace_pool_ || !ev.type_registry_ptr()) {
            const auto sidx = static_cast<std::uint64_t>(ev.push_string_heap("no-typecheck-yet"));
            return make_string(sidx);
        }
        auto idx = as_string_idx(a[0]);
        if (idx >= ev.string_heap_.size())
            return mev("bad-arg", "string index out of range");
        auto name = ev.string_at(idx);
        // Phase 2.5.0: route via ev.canonical_pool() (== workspace_pool, explicit).
        auto sym = ev.canonical_pool()->intern(name);

        auto& flat = *ev.workspace_flat_;
        // Issue #3081 / Issue #3237: authority first (same as get-inferred-type).
        if (!ev.type_export_authoritative()) {
            const auto sidx = static_cast<std::uint64_t>(
                ev.push_string_heap(ev.type_export_inflight() ? "in-flight" : "not-authoritative"));
            return make_string(sidx);
        }
        // Find a Define node with the matching symbol.
        for (aura::ast::NodeId id = 0; id < flat.size(); ++id) {
            auto v = flat.get(id);
            if (v.tag == aura::ast::NodeTag::Define && v.sym_id == sym) {
                // The value of a Define is in v.children[0] (if
                // 1-arg form) or in the cached type_id of the
                // Define node itself (the 2-arg / 3-arg forms
                // also cache on the Define). Use whichever has a
                // type set.
                aura::ast::NodeId type_target = id;
                if (!v.children.empty()) {
                    auto child_type = flat.type_id(v.child(0));
                    if (child_type != 0)
                        type_target = v.child(0);
                }
                if (!ev.type_export_authoritative()) {
                    const auto sidx = static_cast<std::uint64_t>(ev.push_string_heap(
                        ev.type_export_inflight() ? "in-flight" : "not-authoritative"));
                    return make_string(sidx);
                }
                auto type_idx = flat.type_id(type_target);
                if (type_idx == 0) {
                    const auto sidx = static_cast<std::uint64_t>(ev.push_string_heap("unknown"));
                    return make_string(sidx);
                }
                auto& treg = *static_cast<aura::core::TypeRegistry*>(ev.type_registry_ptr());
                std::string formatted = treg.format_type(aura::core::TypeId{type_idx, 1});
                const auto sidx = static_cast<std::uint64_t>(ev.push_string_heap(formatted));
                return make_string(sidx);
            }
        }
        const auto sidx = static_cast<std::uint64_t>(ev.push_string_heap("not-found"));
        return make_string(sidx);
    });

    // (query-expected-type context) — Return the expected type
    // for a given position in the AST. The context is a small
    // s-expression describing the lookup (e.g. "param:foo" for
    // the foo parameter, "return" for the return type of the
    // current lambda, or a node-id). For now this is a thin
    // wrapper that says "Dynamic" — a real implementation would
    // inspect the surrounding lambda's param/return annotations.
    // The scaffolding here is so the LLM has a stable API name
    // to use; the implementation can deepen over time.
    add("query-expected-type", [&ev, mev](const auto& a) -> EvalValue {
        if (a.empty() || !is_string(a[0]))
            return mev("bad-arg", "usage: (query-expected-type context)");
        // Placeholder: return "Dynamic" with a note. The LLM
        // sees a stable name + a sensible fallback rather than
        // an unbound-variable error.
        const auto sidx = static_cast<std::uint64_t>(
            ev.push_string_heap("Dynamic (query-expected-type is scaffold; see #104)"));
        return make_string(sidx);
    });

    // (suggest-annotation-at node-id) — Suggest a type annotation
    // for the given AST node. For Lambda nodes, emit a `[:x Int
    // body]` form with the inferred param types. For other nodes,
    // emit a wrapping `(check expr :<inferred-type>)` form. The
    // LLM can splice the suggestion into the source.
    add("suggest-annotation-at", [&ev, mev](const auto& a) -> EvalValue {
        if (a.empty() || !is_int(a[0]))
            return mev("bad-arg", "usage: (suggest-annotation-at node-id)");
        if (!ev.workspace_flat_ || !ev.type_registry_ptr()) {
            const auto sidx = static_cast<std::uint64_t>(ev.push_string_heap("no-typecheck-yet"));
            return make_string(sidx);
        }
        auto node = static_cast<aura::ast::NodeId>(as_int(a[0]));
        auto& flat = *ev.workspace_flat_;
        // Issue #3203: do not leak a half-solved TypeId via annotation hints.
        if (!ev.type_export_authoritative()) {
            const auto sidx = static_cast<std::uint64_t>(
                ev.push_string_heap(ev.type_export_inflight() ? "in-flight" : "not-authoritative"));
            return make_string(sidx);
        }
        if (node >= flat.size()) {
            const auto sidx = static_cast<std::uint64_t>(ev.push_string_heap("out-of-range"));
            return make_string(sidx);
        }
        auto v = flat.get(node);
        auto& treg = *static_cast<aura::core::TypeRegistry*>(ev.type_registry_ptr());
        std::string suggestion;
        if (v.tag == aura::ast::NodeTag::Lambda) {
            suggestion = "(: <params> :<inferred-fn-type> body)";
            suggestion += "  // LLM: replace with actual params and inferred type";
        } else {
            auto type_idx = flat.type_id(node);
            if (type_idx == 0) {
                suggestion = "(check <expr> :?)  // unknown type — use a type hole";
            } else {
                std::string t = treg.format_type(aura::core::TypeId{type_idx, 1});
                suggestion = "(check <expr> " + t + ")";
            }
        }
        const auto sidx = static_cast<std::uint64_t>(ev.push_string_heap(suggestion));
        return make_string(sidx);
    });
}

// Issue #105: the "Infer & Suggest Annotations" pass.
// (query-annotate-functions [filter])
void RegSplitParts::register_annotate_functions_primitive(PrimRegistrar add, Evaluator& ev,
                                                          MakeErrorVal mev) {
    // ── Issue #105: "Infer & Suggest Annotations" pass ──────────────────
    // (query-annotate-functions [filter])
    //
    // Issue #105 pass. Walks the FlatAST after a typecheck-current
    // has populated per-node type caches. For every top-level
    // Define whose value is a Lambda AND whose inferred function
    // type is "high confidence" (concrete — no Dynamic, no fresh
    // type variables), produces a suggested annotated signature
    // of the form:
    //
    //   (define (foo [x : Int] [y : String]) ...body)
    //
    // The body is left as "..." because the LLM is expected to
    // splice the suggested signature into the original source
    // (using the returned original-line number to locate the
    // Define). We return a list of (name . line . suggested-string)
    // triples — the LLM can iterate and apply each one.
    //
    // High-confidence = the function type's args and return are
    // NOT Dynamic (index 0) and NOT fresh type variables (rendered
    // with a leading "__t" or similar by the type formatter).
    // A function with `__t0` in its arg list is low-confidence
    // and skipped.
    //
    // Filter: optional. "all" (default) processes every top-level
    // Define. "public" processes only the ones with no underscores
    // in the name (the Aura convention for "public" is no leading
    // underscore, matching the existing private-underscore
    // convention). The filter is LLM-facing; we keep it simple.
    add("query-annotate-functions", [&ev, mev](const auto& a) -> EvalValue {
        if (!ev.workspace_flat_ || !ev.workspace_pool_ || !ev.type_registry_ptr()) {
            return mev("no-typecheck-yet",
                       "call (typecheck-current) before query-annotate-functions");
        }
        // Issue #3294: annotation suggestions are Agent-facing type export —
        // refuse durable TypeIds without an outermost success face (same
        // gate as get-inferred-type / query-type-of).
        if (!ev.type_export_authoritative()) {
            return mev(ev.type_export_inflight() ? "in-flight" : "not-authoritative",
                       "type export not authoritative (no outermost success face)");
        }
        // Filter: default "all"
        std::string filter = "all";
        if (!a.empty() && is_string(a[0])) {
            auto idx = as_string_idx(a[0]);
            if (idx < ev.string_heap_.size())
                filter = ev.string_at(idx);
        }

        auto& flat = *ev.workspace_flat_;
        auto& treg = *static_cast<aura::core::TypeRegistry*>(ev.type_registry_ptr());

        // High-confidence gate: walk the function type's args and
        // return and reject any that is a TYPE_VAR (fresh or named)
        // or DYNAMIC. A function whose arg or return is a type
        // variable is polymorphic — there's no concrete annotation
        // to write. A function whose arg or return is Dynamic has
        // a hole somewhere in the inference; suggesting an
        // annotation would be a guess. We want concrete types only.
        std::function<bool(aura::core::TypeId)> arg_or_ret_is_open;
        arg_or_ret_is_open = [&](aura::core::TypeId t) -> bool {
            if (!t.valid())
                return true;
            if (treg.is_var(t) || t == treg.dynamic_type())
                return true;
            if (auto* f = treg.func_of(t)) {
                if (arg_or_ret_is_open(f->ret))
                    return true;
                for (auto a : f->args)
                    if (arg_or_ret_is_open(a))
                        return true;
            }
            return false;
        };
        auto is_high_conf = [&](aura::core::TypeId func_tid) -> bool {
            if (!func_tid.valid())
                return false;
            if (arg_or_ret_is_open(func_tid))
                return false;
            return true;
        };

        // Build a list of (name, line, suggestion) pairs as a
        // proper list. The Aura-side caller iterates with
        // map/filter/etc.
        EvalValue result = make_void();
        for (aura::ast::NodeId id = 0; id < flat.size(); ++id) {
            auto v = flat.get(id);
            if (v.tag != aura::ast::NodeTag::Define)
                continue;
            // The value is in v.children[0] (1-arg form) or the
            // cached type_id of the Define itself. Use whichever
            // is a Lambda with a cached function type.
            aura::ast::NodeId value_id = v.children.empty() ? aura::ast::NULL_NODE : v.child(0);
            if (value_id == aura::ast::NULL_NODE)
                continue;
            auto vv = flat.get(value_id);
            if (vv.tag != aura::ast::NodeTag::Lambda)
                continue;

            // Get the function's cached type. Prefer the value's
            // cached type (more specific), fall back to the Define.
            aura::core::TypeId func_tid{0, 1};
            auto val_type_idx = flat.type_id(value_id);
            if (val_type_idx != 0) {
                func_tid = aura::core::TypeId{val_type_idx, 1};
            } else {
                auto def_type_idx = flat.type_id(id);
                if (def_type_idx != 0)
                    func_tid = aura::core::TypeId{def_type_idx, 1};
            }
            if (!is_high_conf(func_tid))
                continue;

            // Get the function structure
            auto* ft = treg.func_of(func_tid);
            if (!ft)
                continue;

            // Get the function name
            std::string fname = std::string(ev.workspace_pool_->resolve(v.sym_id));
            // Filter: "public" skips names with leading underscores
            if (filter == "public" && !fname.empty() && fname[0] == '_')
                continue;
            // Skip if the function already has param annotations
            // (no need to suggest). Check the first param's annot.
            bool already_annotated = false;
            for (auto annot_id : vv.param_annotations) {
                if (annot_id != aura::ast::NULL_NODE) {
                    already_annotated = true;
                    break;
                }
            }
            if (already_annotated)
                continue;

            // Build the suggested signature:
            //   (define (fname [p1 : T1] [p2 : T2]) ...body)
            // For now, body is "..." — the LLM splices this in
            // alongside the original body source.
            std::string sugg = "(define (" + fname;
            // params are stored as SymId spans; resolve each name
            // to its string for the suggestion.
            std::size_t n_params = vv.params.size();
            std::size_t n_args = ft->args.size();
            std::size_t count = std::min(n_params, n_args);
            for (std::size_t i = 0; i < count; ++i) {
                auto pname = std::string(ev.workspace_pool_->resolve(vv.params[i]));
                std::string ptype = treg.format_type(ft->args[i]);
                sugg += " [" + pname + " : " + ptype + "]";
            }
            sugg += ") ...body)  ;; #105 suggestion for '" + fname + "' (line ";
            sugg += std::to_string(v.line) + ")";
            if (n_params != n_args) {
                sugg += "  ;; WARNING: param/arg arity mismatch (";
                sugg += std::to_string(n_params) + " vs ";
                sugg += std::to_string(n_args) + ")";
            }

            // Push this entry as a triple: (name-line . suggestion)
            // We'll build a flat list of cons cells.
            const auto fname_sidx = static_cast<std::uint64_t>(ev.push_string_heap(fname));
            auto fname_v = make_string(fname_sidx);
            const auto line_sidx =
                static_cast<std::uint64_t>(ev.push_string_heap(std::to_string(v.line)));
            auto line_v = make_string(line_sidx);
            const auto sugg_sidx = static_cast<std::uint64_t>(ev.push_string_heap(sugg));
            auto sugg_v = make_string(sugg_sidx);

            // cons: (sugg . (line . (name . ())))
            auto pid1 = ev.pairs_.size();
            ev.pairs_.push_back({line_v, sugg_v});
            auto pid0 = ev.pairs_.size();
            ev.pairs_.push_back({fname_v, make_pair(pid1)});
            auto head_pid = ev.pairs_.size();
            ev.pairs_.push_back({make_pair(pid0), result});
            result = make_pair(head_pid);
        }
        return result;
    });
}

// Issue #4746: string -> datum reader + round-tripping printer —
// (read-from-string s [start]) / (read-all-from-string s [start]) /
// (datum->string d).
void RegSplitParts::register_datum_io_primitives(PrimRegistrar add, Evaluator& ev,
                                                 MakeErrorVal mev) {
    //
    // (eval s) runs a string as a program, and the parser desugars special
    // forms on the way in — a (define ...) never stays a plain list. Code
    // inspection needs the other direction, scoped to data:
    //   (read-from-string s [start])      -> first datum at/after start
    //   (read-all-from-string s [start])  -> list of every remaining datum
    //   (datum->string d)                 -> reader syntax that reads back
    // Special forms stay plain lists of interned symbols (#4727 identity),
    // numbers keep int/float, strings keep escapes, and
    // (equal? (read-from-string (datum->string d)) d) holds for data.
    //
    //
    // The reader lives in a local struct rather than captured lambdas: a
    // primitive outlives register_eval_primitives(), so it may capture only
    // the Evaluator reference (never a sibling local closure). The printer is
    // RegSplitParts::datum_print (Issue #5032) under the same rule.
    {
        struct DatumIo {
            Evaluator& ev;

            struct ReadState {
                aura::parser::Lexer lex;
                std::string error;
                explicit ReadState(std::string_view src)
                    : lex(src) {}
            };

            [[nodiscard]] std::optional<std::string> string_at(const EvalValue& v) const {
                if (!types::is_string(v))
                    return std::nullopt;
                const auto idx = types::as_string_idx(v);
                if (idx >= ev.string_heap_.size())
                    return std::nullopt;
                return std::string(ev.string_at(idx));
            }

            // One cons slot; pairs_ growth is serialized like every other
            // reader (#1397).
            [[nodiscard]] EvalValue cons(EvalValue head, EvalValue tail) const {
                std::scoped_lock lock(ev.alloc_storage_lock_);
                const auto pid = ev.pairs_.size();
                ev.pairs_.push_back({head, tail});
                return make_pair(pid);
            }

            [[nodiscard]] EvalValue mk_string(const std::string& text) const {
                return make_string(static_cast<std::uint64_t>(ev.push_string_heap(text)));
            }

            [[nodiscard]] std::optional<EvalValue> read_datum(ReadState& st, int depth) const {
                using aura::parser::TokenKind;
                if (depth > kDatumIoMaxDepth) {
                    st.error = "read-from-string: datum nested too deeply";
                    return std::nullopt;
                }
                const auto tok = st.lex.consume();
                switch (tok.kind) {
                    case TokenKind::Integer: {
                        std::int64_t iv = 0;
                        const auto* first = tok.text.data();
                        const auto* last = first + tok.text.size();
                        const auto [ptr, ec] = std::from_chars(first, last, iv, 10);
                        if (ec != std::errc{} || ptr != last) {
                            st.error = "read-from-string: bad integer literal '" +
                                       std::string(tok.text) + "'";
                            return std::nullopt;
                        }
                        return make_int(iv);
                    }
                    case TokenKind::Float: {
                        double dv = 0.0;
                        const auto* first = tok.text.data();
                        const auto* last = first + tok.text.size();
                        const auto [ptr, ec] = std::from_chars(first, last, dv);
                        if (ec != std::errc{} || ptr != last) {
                            st.error = "read-from-string: bad float literal '" +
                                       std::string(tok.text) + "'";
                            return std::nullopt;
                        }
                        return make_float(dv);
                    }
                    case TokenKind::String:
                        // The lexer resolved the escapes into its own buffer;
                        // copy the bytes now, before the next token can
                        // overwrite it.
                        return mk_string(std::string(tok.text));
                    case TokenKind::Identifier:
                        // An identifier atom is an interned symbol (name
                        // identity across pools, #4727); a leading ':' is the
                        // keyword spelling the evaluator uses.
                        if (!tok.text.empty() && tok.text.front() == ':')
                            return ev.intern_keyword(tok.text);
                        return ev.intern_symbol(tok.text);
                    case TokenKind::Bool:
                        return make_bool(tok.text == "1");
                    case TokenKind::Character: {
                        std::int64_t cp = 0;
                        const auto* first = tok.text.data();
                        const auto* last = first + tok.text.size();
                        const auto [ptr, ec] = std::from_chars(first, last, cp, 10);
                        if (ec != std::errc{} || ptr != last) {
                            st.error = "read-from-string: bad character literal";
                            return std::nullopt;
                        }
                        // Aura characters are int code points (#4129).
                        return make_int(cp);
                    }
                    case TokenKind::Ellipsis:
                        return ev.intern_symbol("...");
                    case TokenKind::Quote:
                    case TokenKind::QuasiQuote:
                    case TokenKind::Unquote:
                    case TokenKind::UnquoteSplicing: {
                        std::string_view head = "quote";
                        if (tok.kind == TokenKind::QuasiQuote)
                            head = "quasiquote";
                        else if (tok.kind == TokenKind::Unquote)
                            head = "unquote";
                        else if (tok.kind == TokenKind::UnquoteSplicing)
                            head = "unquote-splicing";
                        auto inner = read_datum(st, depth + 1);
                        if (!inner)
                            return std::nullopt;
                        return cons(ev.intern_symbol(head), cons(*inner, make_void()));
                    }
                    case TokenKind::LParen:
                    case TokenKind::HashLParen: {
                        // Special forms are NOT further special-cased: this
                        // stays a plain list of symbols. Only reader syntaxes
                        // (quote family, #( ... ) vectors, dotted pairs) are
                        // reconstructed.
                        const bool is_vector = tok.kind == TokenKind::HashLParen;
                        std::vector<EvalValue> items;
                        EvalValue tail = make_void();
                        bool dotted = false;
                        for (;;) {
                            const auto ahead = st.lex.peek();
                            if (ahead.kind == TokenKind::RParen) {
                                st.lex.consume();
                                break;
                            }
                            if (ahead.kind == TokenKind::EndOfFile) {
                                st.error = "read-from-string: unexpected end of input";
                                return std::nullopt;
                            }
                            if (ahead.kind == TokenKind::Error) {
                                st.error =
                                    "read-from-string: bad token '" + std::string(ahead.text) + "'";
                                return std::nullopt;
                            }
                            if (ahead.kind == TokenKind::Dot) {
                                st.lex.consume();
                                if (is_vector || items.empty()) {
                                    st.error = "read-from-string: misplaced '.'";
                                    return std::nullopt;
                                }
                                auto rest = read_datum(st, depth + 1);
                                if (!rest)
                                    return std::nullopt;
                                tail = *rest;
                                const auto close = st.lex.consume();
                                if (close.kind != TokenKind::RParen) {
                                    st.error = "read-from-string: expected ')' after dotted tail";
                                    return std::nullopt;
                                }
                                dotted = true;
                                break;
                            }
                            auto item = read_datum(st, depth + 1);
                            if (!item)
                                return std::nullopt;
                            items.push_back(*item);
                        }
                        if (is_vector) {
                            const auto vid = ev.mint_vector(std::move(items), /*check_quota=*/true);
                            if (vid == Evaluator::kFileHeapMintDenied) {
                                st.error = "read-from-string: vector heap quota exceeded";
                                return std::nullopt;
                            }
                            return make_vector(vid);
                        }
                        EvalValue out = dotted ? tail : make_void();
                        for (auto it = items.rbegin(); it != items.rend(); ++it)
                            out = cons(*it, out);
                        return out;
                    }
                    case TokenKind::RParen:
                        st.error = "read-from-string: unexpected ')'";
                        return std::nullopt;
                    case TokenKind::Dot:
                        st.error = "read-from-string: unexpected '.' outside a list";
                        return std::nullopt;
                    case TokenKind::EndOfFile:
                        st.error = "read-from-string: unexpected end of input";
                        return std::nullopt;
                    case TokenKind::Error:
                    default:
                        st.error = "read-from-string: bad token '" + std::string(tok.text) + "'";
                        return std::nullopt;
                }
            }

            // Shared argv handling for the reader primitives: string +
            // optional byte-offset start, then one datum or every datum left.
            [[nodiscard]] std::optional<std::vector<EvalValue>>
            read_args(std::span<const EvalValue> a, bool read_all, std::string& err) const {
                if (a.empty()) {
                    err = read_all ? "usage: (read-all-from-string s [start])"
                                   : "usage: (read-from-string s [start])";
                    return std::nullopt;
                }
                auto src = string_at(a[0]);
                if (!src) {
                    err = "read-from-string: expected a string";
                    return std::nullopt;
                }
                std::size_t start = 0;
                if (a.size() >= 2) {
                    if (!types::is_int(a[1])) {
                        err = "read-from-string: start offset must be an integer";
                        return std::nullopt;
                    }
                    const auto off = types::as_int(a[1]);
                    if (off < 0 || static_cast<std::size_t>(off) > src->size()) {
                        err = "read-from-string: start offset out of range";
                        return std::nullopt;
                    }
                    start = static_cast<std::size_t>(off);
                }
                ReadState st(std::string_view(*src).substr(start));
                std::vector<EvalValue> out;
                for (;;) {
                    if (st.lex.peek().kind == aura::parser::TokenKind::EndOfFile)
                        break;
                    auto d = read_datum(st, 0);
                    if (!d) {
                        err = st.error;
                        return std::nullopt;
                    }
                    out.push_back(*d);
                    if (!read_all)
                        break;
                }
                if (out.empty()) {
                    err = "read-from-string: no datum";
                    return std::nullopt;
                }
                return out;
            }
        };

        const DatumIo datum_io{ev};

        add("read-from-string", [datum_io, mev](std::span<const EvalValue> a) -> EvalValue {
            std::string err;
            auto datums = datum_io.read_args(a, /*read_all=*/false, err);
            if (!datums)
                return mev("parse", err);
            return datums->front();
        });

        add("read-all-from-string", [datum_io, mev](std::span<const EvalValue> a) -> EvalValue {
            std::string err;
            auto datums = datum_io.read_args(a, /*read_all=*/true, err);
            if (!datums)
                return mev("parse", err);
            EvalValue out = make_void();
            for (auto it = datums->rbegin(); it != datums->rend(); ++it)
                out = datum_io.cons(*it, out);
            return out;
        });

        add("datum->string", [datum_io, mev](std::span<const EvalValue> a) -> EvalValue {
            if (a.empty())
                return mev("bad-arg", "usage: (datum->string datum)");
            auto printed = RegSplitParts::datum_print(datum_io.ev, a[0], 0);
            if (!printed)
                return mev("bad-arg", "datum->string: unsupported datum (pairs, vectors, symbols, "
                                      "keywords, numbers, strings and booleans round-trip)");
            return datum_io.mk_string(*printed);
        });
    }
}

// Issue #5032: registration order is the original single-function order.
void register_eval_primitives(PrimRegistrar add, Evaluator& ev, MakeErrorVal mev,
                              std::function<void()> destroy_defuse_index) {
    RegSplitParts::register_set_code_primitive(add, ev, mev, destroy_defuse_index);
    RegSplitParts::register_ir_cache_primitives(add, ev, mev);
    RegSplitParts::register_eval_primitive(add, ev);
    RegSplitParts::register_load_primitive(add, ev, mev, destroy_defuse_index);
    RegSplitParts::register_source_inspection_primitives(add, ev);
    RegSplitParts::register_api_reference_primitive(add, ev);
    RegSplitParts::register_eval_current_primitive(add, ev, mev);
    RegSplitParts::register_eval_current_output_primitive(add, ev, mev);
    RegSplitParts::register_eval_async_primitive(add, ev);
    RegSplitParts::register_offload_primitives(add, ev, mev);
    RegSplitParts::register_typecheck_primitives(add, ev);
    RegSplitParts::register_mutate_check_primitive(add, ev, mev);
    RegSplitParts::register_typecheck_incremental_primitive(add, ev);
    RegSplitParts::register_type_introspection_primitives(add, ev, mev);
    RegSplitParts::register_annotate_functions_primitive(add, ev, mev);
    RegSplitParts::register_datum_io_primitives(add, ev, mev);
    // Latest-bound top-level value by name. The IR lowering uses this for a
    // global that was unbound when the form was compiled (a runtime require
    // binds it later, e.g. coin-blank inside load-coins!). The tree walker
    // already resolves names at use time; this gives IR the same face. Added
    // last so the existing primitive slot ids stay put for cached IR.
    ev.primitives().add("top-ref", [&ev](std::span<const EvalValue> a) -> EvalValue {
        if (a.empty() || !types::is_string(a[0]))
            return types::make_void();
        const auto idx = types::as_string_idx(a[0]);
        if (idx >= ev.string_heap().size())
            return types::make_void();
        auto bound = ev.lookup_top_deref(ev.string_heap()[idx]);
        return bound ? *bound : types::make_void();
    });
}

} // namespace aura::compiler::primitives_detail