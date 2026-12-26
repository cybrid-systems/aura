// service_module_io.cpp - CompilerService::cache_module and
// CompilerService::compile_module moved out of the module interface (#5242).
// Move-only: the bodies are unchanged.
module;
#include "core/scale_constants.hh"
#include "compiler/jit_disk_cache.hh"
#include "compiler/pure_init_snapshot.hh"
#include "compiler/module_fingerprint.hh"
#include "compiler/super_bundle.hh"
#include <unordered_set>
#include "core/boot_timing.hh"             // Issue #6099: cache hit/miss reporting
#include "core/sandbox.hh"                 // Issue #6100: macro fingerprint sandbox state
#include "core/transparent_string_hash.hh" // TransparentStringHash
#include <sys/stat.h>
#include <unistd.h>
#include "aura_build_info.h" // Issue #6159: keep SHA out of service.ixx BMI
module aura.compiler.service;
import std;
namespace aura::compiler {
namespace {
    std::uint64_t current_macro_expand_fingerprint() noexcept {
        std::uint64_t fp = 0x6100u;
        if (aura::core::sandbox::is_sandbox_active())
            fp |= (1ull << ::aura::scale::kBits32);
        if (const char* cap = std::getenv("AURA_HYGIENE_PASS_CAP"); cap && cap[0] != '\0') {
            fp ^= std::hash<std::string_view>{}(cap) << 1;
        }
        return fp;
    }
    // Issue #6103 (I5): recursively hash a normalized AST subtree for
    // macro bodies, type annotations, and ADT/struct definitions.
    void hash_ast_subtree(std::uint64_t& hash, const aura::ast::FlatAST& flat,
                          const aura::ast::StringPool& pool, aura::ast::NodeId node_id,
                          int depth = 0) {
        using namespace aura::compiler::fingerprint;
        if (depth > ::aura::scale::kBits64 || node_id == aura::ast::NULL_NODE ||
            node_id >= flat.size() || flat.is_free_slot(node_id)) {
            mix_u64(hash, 0xdeadbeef00000000ull);
            return;
        }
        const auto view = flat.get(node_id);
        mix_u64(hash, static_cast<std::uint64_t>(view.tag));
        mix_u64(hash, static_cast<std::uint64_t>(view.int_value));
        if (view.tag == aura::ast::NodeTag::LiteralFloat) {
            std::uint64_t fbits = 0;
            static_assert(sizeof(fbits) == sizeof(view.float_value));
            std::memcpy(&fbits, &view.float_value, sizeof(fbits));
            mix_u64(hash, fbits);
        }
        if (view.sym_id != aura::ast::INVALID_SYM) {
            mix_bytes(hash, pool.resolve(view.sym_id));
        } else {
            mix_u64(hash, 0);
        }
        mix_u64(hash, static_cast<std::uint64_t>(view.type_id));
        mix_u64(hash, static_cast<std::uint64_t>(view.params.size()));
        for (const auto psym : view.params) {
            if (psym != aura::ast::INVALID_SYM)
                mix_bytes(hash, pool.resolve(psym));
            else
                mix_u64(hash, 0);
        }
        mix_u64(hash, static_cast<std::uint64_t>(view.param_annotations.size()));
        for (const auto ann_id : view.param_annotations) {
            hash_ast_subtree(hash, flat, pool, ann_id, depth + 1);
        }
        mix_u64(hash, static_cast<std::uint64_t>(view.children.size()));
        for (const auto cid : view.children) {
            hash_ast_subtree(hash, flat, pool, cid, depth + 1);
        }
    }
    void collect_top_level_nodes(const aura::ast::FlatAST& flat, aura::ast::NodeId node_id,
                                 std::vector<aura::ast::NodeId>& out, int depth = 0) {
        if (depth > ::aura::scale::kBits32 || node_id == aura::ast::NULL_NODE ||
            node_id >= flat.size() || flat.is_free_slot(node_id)) {
            return;
        }
        const auto view = flat.get(node_id);
        if (view.tag == aura::ast::NodeTag::Begin || view.tag == aura::ast::NodeTag::DefineModule) {
            for (const auto cid : view.children)
                collect_top_level_nodes(flat, cid, out, depth + 1);
            return;
        }
        out.push_back(node_id);
    }
    struct ScopedSuppressModuleDirty {
        bool& flag;
        bool prev;
        explicit ScopedSuppressModuleDirty(bool& target)
            : flag(target)
            , prev(target) {
            flag = true;
        }
        ~ScopedSuppressModuleDirty() { flag = prev; }
        ScopedSuppressModuleDirty(const ScopedSuppressModuleDirty&) = delete;
        ScopedSuppressModuleDirty& operator=(const ScopedSuppressModuleDirty&) = delete;
    };
} // namespace
namespace {
    aura::compiler::bundle::SuperBundleReader::DecodeFn make_super_bundle_decoder() {
        return [](const void* data, std::size_t size,
                  std::shared_ptr<const void> backing_pin) -> std::shared_ptr<void> {
            auto mc = std::make_shared<aura::compiler::cache::MappedCache>(
                aura::compiler::cache::open_cache_from_memory(data, size, std::move(backing_pin),
                                                              /*load_ir_now=*/false));
            if (!mc->valid() || !mc->has_v7_ast())
                return nullptr;
            (void)mc->load_ir_index();
            return mc;
        };
    }
} // namespace
void CompilerService::ensure_super_bundle_loaded_() {
    if (super_bundle_init_attempted_)
        return;
    super_bundle_init_attempted_ = true;
    if (!super_bundle_enabled())
        return;
    const auto bpath = super_bundle_path();
    if (bpath.empty())
        return;
    const auto cfg_bits = ::aura::compiler::pure_init::current_config_bits();
    if (!super_bundle_reader_.open(bpath, sanitized_build_sha_(), cfg_bits,
                                   /*allow_readonly_deploy=*/true)) {
        return;
    }
    super_bundle_reader_.start_wave_predecode(make_super_bundle_decoder());
}
bool CompilerService::flush_super_bundle(bool read_only_deploy, const std::string& explicit_path) {
    if (!super_bundle_enabled())
        return false;
    const auto records = coload_tracker_.snapshot();
    if (records.empty())
        return false;
    const std::string target_bundle = explicit_path.empty() ? super_bundle_path() : explicit_path;
    if (target_bundle.empty())
        return false;
    if (explicit_path.empty() && !ensure_cache_dir())
        return false;
    if (explicit_path.empty()) {
        const auto prof_path = coload_profile_path();
        if (!prof_path.empty())
            (void)aura::compiler::bundle::save_coload_profile(prof_path, records);
    }
    const auto* reuse = super_bundle_reader_.valid() ? &super_bundle_reader_ : nullptr;
    const bool built = aura::compiler::bundle::build_super_bundle(
        target_bundle, records, sanitized_build_sha_(),
        ::aura::compiler::pure_init::current_config_bits(), read_only_deploy, reuse);
    if (built) {
        coload_tracker_.mark_clean();
        metrics_.super_bundle_rebuilds.fetch_add(1, std::memory_order_relaxed);
    }
    return built;
}
void CompilerService::maybe_flush_super_bundle_on_exit_() {
    if (!super_bundle_enabled() || !coload_tracker_.dirty())
        return;
    if (super_bundle_reader_.valid() && super_bundle_reader_.is_read_only())
        return;
    if (const char* env = std::getenv("AURA_SUPER_BUNDLE_PATH"); env != nullptr && env[0] != '\0') {
        // Explicit deployment bundle path is treated as read-only unless
        // explicitly rebuilt via flush_super_bundle().
        return;
    }
    const auto records = coload_tracker_.snapshot();
    if (records.empty())
        return;
    const auto st = super_bundle_reader_.stats();
    const bool needs_rebuild =
        !st.open || st.misses > 0 || records.size() > static_cast<std::size_t>(st.entry_count);
    if (!needs_rebuild)
        return;
    // Issue #6118: when an existing writable base .abfb is large enough and
    // only a small subset of modules changed/added since the base was built,
    // write an O(changed) atomic .abfb.delta overlay instead of synchronously
    // rewriting the entire multi-tens-of-MB base file on exit.
    constexpr std::size_t kMinBaseBytesForDelta = 4ull * 1024ull * 1024ull;
    constexpr std::size_t kMaxDeltaEntries = 16;
    if (super_bundle_reader_.valid() && !super_bundle_reader_.is_read_only() &&
        super_bundle_reader_.base_checksum() != 0 &&
        super_bundle_reader_.base_file_size() >= kMinBaseBytesForDelta) {
        std::vector<aura::compiler::bundle::CoLoadRecord> delta_recs;
        std::unordered_set<std::string> seen_paths;
        seen_paths.reserve(records.size());
        for (const auto& rec : records) {
            seen_paths.insert(rec.module_path);
            if (!super_bundle_reader_.matches_base_entry(rec))
                delta_recs.push_back(rec);
        }
        for (const auto& prev_delta : super_bundle_reader_.delta_records()) {
            if (!seen_paths.contains(prev_delta.module_path) &&
                !super_bundle_reader_.matches_base_entry(prev_delta)) {
                delta_recs.push_back(prev_delta);
            }
        }
        const std::string target_bundle = super_bundle_path();
        if (delta_recs.empty()) {
            if (!target_bundle.empty())
                ::unlink(aura::compiler::bundle::delta_bundle_path(target_bundle).c_str());
            coload_tracker_.mark_clean();
            return;
        }
        if (delta_recs.size() <= kMaxDeltaEntries && !target_bundle.empty() && ensure_cache_dir()) {
            const auto prof_path = coload_profile_path();
            if (!prof_path.empty())
                (void)aura::compiler::bundle::save_coload_profile(prof_path, records);
            if (aura::compiler::bundle::build_super_bundle_delta(
                    target_bundle, delta_recs, sanitized_build_sha_(),
                    ::aura::compiler::pure_init::current_config_bits(),
                    super_bundle_reader_.base_checksum(), &super_bundle_reader_)) {
                struct stat delta_st{};
                const std::string dpath = aura::compiler::bundle::delta_bundle_path(target_bundle);
                const bool over_budget = (::lstat(dpath.c_str(), &delta_st) == 0 &&
                                          static_cast<std::size_t>(delta_st.st_size) * 4u >
                                              super_bundle_reader_.base_file_size());
                if (!over_budget) {
                    coload_tracker_.mark_clean();
                    metrics_.super_bundle_rebuilds.fetch_add(1, std::memory_order_relaxed);
                    return;
                }
            }
        }
    }
    (void)flush_super_bundle(/*read_only_deploy=*/false);
}
bool CompilerService::try_preload_module_cache(const std::string& path, const std::string& source,
                                               aura::ast::FlatAST& flat,
                                               aura::ast::StringPool& pool,
                                               bool& out_expanded_valid,
                                               aura::ast::NodeId& out_expanded,
                                               std::shared_ptr<void>& out_handle) {
    out_expanded_valid = false;
    out_expanded = aura::ast::NULL_NODE;
    out_handle.reset();
    if (const char* env = std::getenv("AURA_ABFC_PRELOAD");
        env != nullptr && env[0] == '0' && env[1] == '\0') {
        return false;
    }
    std::shared_ptr<aura::compiler::cache::MappedCache> mc;
    // Issue #6104 (I6): check single-mmap .abfb super-bundle first (with
    // wave-parallel offload:* pre-decoding) to avoid per-module open/mmap.
    ensure_super_bundle_loaded_();
    if (super_bundle_reader_.valid()) {
        const auto body_hash = aura::compiler::fingerprint::compute_body_hash(source);
        bool was_predecoded = false;
        auto decoded = super_bundle_reader_.lookup(path, body_hash, make_super_bundle_decoder(),
                                                   &was_predecoded);
        if (decoded != nullptr) {
            mc = std::static_pointer_cast<aura::compiler::cache::MappedCache>(std::move(decoded));
            metrics_.super_bundle_hits.fetch_add(1, std::memory_order_relaxed);
            if (was_predecoded)
                metrics_.super_bundle_predecode_hits.fetch_add(1, std::memory_order_relaxed);
        } else {
            metrics_.super_bundle_misses.fetch_add(1, std::memory_order_relaxed);
        }
    }
    if (!mc || !mc->valid() || !mc->has_v7_ast()) {
        const auto disk_path = module_cache_path(path, source);
        if (disk_path.empty())
            return false;
        mc = std::make_shared<aura::compiler::cache::MappedCache>(
            aura::compiler::cache::open_cache(disk_path, /*load_ir=*/false));
        if (!mc->valid() || !mc->has_v7_ast())
            return false;
    }
    // If the cached AST contains MacroDef nodes under an active sandbox or a
    // mismatched macro fingerprint, fall back to source parse + macro_expand_all
    // so capability/hygiene gates run identically (#2023 / #4389).
    const std::uint64_t cur_fp = current_macro_expand_fingerprint();
    if (mc->has_macro_defs() &&
        (aura::core::sandbox::is_sandbox_active() || mc->macro_fingerprint() != cur_fp)) {
        return false;
    }
    if (!mc->restore_to_flat_ast(flat, pool, mc))
        return false;
    if (mc->is_expanded_ast() && mc->expanded_root() < flat.size()) {
        out_expanded_valid = true;
        out_expanded = mc->expanded_root();
    }
    out_handle = std::move(mc);
    return true;
}

std::string CompilerService::sanitized_build_sha_() {
    std::string sha = AURA_BUILD_GIT_SHA;
    for (auto& c : sha) {
        const bool hex = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
        if (!hex)
            c = '_';
    }
    return sha.empty() ? std::string("unknown") : sha;
}

void CompilerService::cache_module(const std::string& content, const std::string& path,
                                   aura::compiler::Env* module_env, const ModuleSourceAst* parsed) {
    IrCacheGate ir_gate(ir_cache_gate_); // #4717 shared IR/closure cache
    // don't survive re-evaluation via cache_define.
    const auto disk_path = module_cache_path(path, content);
    std::shared_ptr<aura::compiler::cache::MappedCache> preloaded_mc;
    if (parsed && parsed->preloaded_cache) {
        preloaded_mc =
            std::static_pointer_cast<aura::compiler::cache::MappedCache>(parsed->preloaded_cache);
    }
    std::shared_ptr<aura::compiler::cache::MappedCache> disk_mc;
    if (preloaded_mc && preloaded_mc->valid() && preloaded_mc->load_ir_index()) {
        disk_mc = preloaded_mc;
    } else if (!disk_path.empty()) {
        auto opened = std::make_shared<aura::compiler::cache::MappedCache>(
            aura::compiler::cache::open_cache(disk_path, /*load_ir=*/false));
        if (opened->valid() && opened->load_ir_index())
            disk_mc = std::move(opened);
    }
    // Issue #6100 (I2): a valid v7 .abfc (including zero-function modules) is
    // a cache hit. Register only the compact bundle index lazily; individual
    // bundles decode on demand in materialize_ir_cached_().
    const bool disk_hit = disk_mc != nullptr && disk_mc->valid();
    ::aura::boot_timing::record_ir_cache_hit(disk_hit);
    std::unordered_set<std::string> disk_lowered;
    if (disk_hit && disk_mc->has_ir()) {
        const auto& bundles = disk_mc->ir_bundles();
        for (std::size_t bi = 0; bi < bundles.size(); ++bi) {
            const auto& bare = bundles[bi].bare_name;
            if (bare.empty() || has_ir_cached_(bare))
                continue;
            lazy_ir_cache_[bare] = LazyIrEntry{disk_mc, bi};
            disk_lowered.insert(bare);
        }
    }
    // Issue #5539 / #6100: on a disk hit with no module env, all lowered IR
    // bundles are already registered above — skip redundant AST scanning and
    // per-define re-checks.
    if (disk_hit) {
        const auto body_hash = disk_mc->body_hash() != 0
                                   ? disk_mc->body_hash()
                                   : aura::compiler::fingerprint::compute_body_hash(content);
        coload_tracker_.record(path, disk_path, body_hash, disk_mc->interface_hash());
    }
    if (disk_hit && module_env == nullptr) {
        if (!disk_lowered.empty()) {
            auto shared_src = std::make_shared<const std::string>(content);
            auto& module_names = module_functions_[path];
            std::unordered_set<std::string_view> existing_names(module_names.begin(),
                                                                module_names.end());
            for (const auto& bare : disk_lowered) {
                user_bindings_.insert(bare);
                if (!is_workspace_lambda_define(bare))
                    store_function_source_(bare, shared_src);
                if (existing_names.insert(bare).second)
                    module_names.push_back(bare);
            }
            if (::aura::compiler::jit_cache::disk_cache_enabled() && !module_names.empty()) {
                (void)::aura::compiler::jit_cache::global_disk_cache().prewarm_module_seeds(
                    module_names, ::aura::compiler::pure_init::current_config_bits());
            }
        }
        return;
    }
    const bool have_parsed =
        parsed != nullptr && parsed->flat != nullptr && parsed->pool != nullptr;
    aura::ast::StringPool* pool_ptr = nullptr;
    aura::ast::FlatAST* flat_ptr = nullptr;
    aura::ast::NodeId expanded = aura::ast::NULL_NODE;
    if (have_parsed) {
        pool_ptr = parsed->pool;
        flat_ptr = parsed->flat;
        expanded = parsed->expanded;
    } else {
        // Arena-allocate flat/pool so pointers survive (bridge data references them)
        auto alloc = arena_.allocator();
        // Issue #4070: EXEMPT — stack void** dies before the next Moving rewrite.
        pool_ptr = arena_.create_with_cover<aura::ast::StringPool>(
            nullptr, "stack-cover-dies-at-return", alloc);
        flat_ptr = arena_.create_with_cover<aura::ast::FlatAST>(
            nullptr, "stack-cover-dies-at-return", alloc);
        if (!pool_ptr || !flat_ptr)
            return;
        auto pr = aura::parser::parse_to_flat(content, *flat_ptr, *pool_ptr);
        if (!pr.success || pr.root == aura::ast::NULL_NODE)
            return;
        flat_ptr->root = pr.root;
        expanded = aura::compiler::macro_expand_all(*flat_ptr, *pool_ptr, flat_ptr->root);
        // Issue #4078: do not IR-cache defines from a refused half-expand.
        if (aura_hygiene_expand_deny_blocks_eval())
            return;
    }
    auto& flat = *flat_ptr;
    auto& pool = *pool_ptr;
    auto shared_src = std::make_shared<const std::string>(content);
    // Walk top-level expressions to find (define ...) forms.
    // Issue #132: extracted to aura::compiler.find_top_level_defines
    // (was the inline DefineFinder struct in cache_define).
    auto finder = aura::compiler::find_top_level_defines(flat, pool, expanded);
    // Issue #5488: the module-env binding must not publish a body that the
    // IR lowering cannot represent. #4618: a non-local set! has no store in
    // IR Set. #4372: a lambda-form while applies closures from the
    // primitive, so the call returns the pre-loop value. Refuse the same
    // shapes specialize_one_lambda_via_ir refuses; the tree-walker closure
    // eval_flat installed stays authoritative.
    auto body_ir_safe = [&](aura::ast::NodeId def_id, const std::string& name) {
        if (define_body_sets_nonlocal(flat, pool, def_id, name))
            return false;
        struct LambdaWhile {
            const aura::ast::FlatAST& f;
            const aura::ast::StringPool& p;
            bool hit = false;
            void walk(aura::ast::NodeId id) {
                if (hit || id == aura::ast::NULL_NODE || id >= f.size() || f.is_free_slot(id))
                    return;
                auto nv = f.get(id);
                if (nv.tag == aura::ast::NodeTag::Quote)
                    return;
                if (nv.tag == aura::ast::NodeTag::Call && nv.children.size() >= 3) {
                    auto callee_id = nv.child(0);
                    if (callee_id < f.size()) {
                        auto cal = f.get(callee_id);
                        if (cal.tag == aura::ast::NodeTag::Variable &&
                            p.resolve(cal.sym_id) == "while") {
                            const bool arm1 = nv.child(1) < f.size() &&
                                              f.get(nv.child(1)).tag == aura::ast::NodeTag::Lambda;
                            const bool arm2 = nv.child(2) < f.size() &&
                                              f.get(nv.child(2)).tag == aura::ast::NodeTag::Lambda;
                            if (arm1 || arm2)
                                hit = true;
                        }
                    }
                }
                if (hit)
                    return;
                for (auto c : nv.children)
                    walk(c);
            }
        } lambda_while{flat, pool};
        lambda_while.walk(def_id);
        return !lambda_while.hit;
    };
    // Issue #5281: export filtering removes an unexported define from
    // the importer's env, so the tree walker still sees the primitive.
    // The global IR cache is keyed by bare name and does not. std/hash
    // (and std/rule) define a private for-each; caching it made a
    // workspace lambda specialized under AURA_SANDBOX=off call that
    // helper. The helper returned #t and never applied the callback,
    // so set! of a let inside for-each was a no-op after set-code /
    // rebind. An exported shadow stays cached — the importer binds it
    // too. A module with no export form publishes every define.
    std::unordered_set<std::string> module_exports;
    bool module_has_export = false;
    // Names stay at least 3 characters and unchanged views stay const:
    // the module clang-tidy ratchet allows only +2 per (file, check).
    for (aura::ast::NodeId node_id = 0; node_id < flat.size(); ++node_id) {
        if (flat.is_free_slot(node_id))
            continue;
        const auto entry = flat.get(node_id);
        if (entry.tag != aura::ast::NodeTag::Export)
            continue;
        module_has_export = true;
        for (const auto child_id : entry.children) {
            if (child_id == aura::ast::NULL_NODE || child_id >= flat.size() ||
                flat.is_free_slot(child_id))
                continue;
            const auto child = flat.get(child_id);
            if (child.tag != aura::ast::NodeTag::Variable || child.sym_id == aura::ast::INVALID_SYM)
                continue;
            const auto exported_name = pool.resolve(child.sym_id);
            if (!exported_name.empty())
                module_exports.emplace(exported_name);
        }
    }
    // Issue #5488: module-env binding is for the library/exported face.
    // A project-private src/ module keeps the tree-walker closure, so a
    // type error in its body reports at the define instead of the call
    // site. lib/ modules keep the binding even without an export form
    // (lib/phys.aura is the motivating 156-define case).
    Env* binding_env = nullptr;
    if (module_env != nullptr && (module_has_export || path.find("/lib/") != std::string::npos))
        binding_env = module_env;
    // Cache each define (IR only — tree-walker already evaluated the module)
    for (auto& [name, node_id] : finder) {
        if (has_ir_cached_(name)) {
            // Issue #5420: a disk-cache hit already has the IR bundle; the
            // module env still holds the tree-walker closure from eval_flat.
            // Publish the cached closure into that env before returning.
            if (binding_env != nullptr && disk_lowered.count(name) != 0) {
                if (body_ir_safe(node_id, name)) {
                    (void)bind_define_env_only_to_env(flat, pool, node_id, name, *binding_env);
                } else {
                    // Issue #5488: a bundle written by a build without the
                    // body gate must not replace the tree-walker closure.
                    ir_cache_.erase(name);
                    lazy_ir_cache_.erase(name);
                    ir_cache_strings_.erase(name);
                    ir_cache_bridge_.erase(name);
                    disk_lowered.erase(name);
                }
            }
            // Issue #5464: the hit path must restore the same per-name
            // bookkeeping the lowering path below publishes. Without
            // function_sources_ the TW native tier has no source to
            // re-lower at the hot threshold, so the second (warm) run of a
            // module's self-recursive function stays on the tree walker.
            user_bindings_.insert(name);
            if (!is_workspace_lambda_define(name))
                store_function_source_(name, shared_src);
            auto& module_names = module_functions_[path];
            if (std::ranges::find(module_names, name) == module_names.end())
                module_names.push_back(name);
            continue; // already cached
        }
        // Skip value defines (e.g., (define pi 3.14)) — only cache function defines
        // A function define's body is a Lambda node
        auto define_node = flat.get(node_id);
        if (define_node.children.empty())
            continue;
        auto body_node = flat.get(define_node.child(0));
        if (body_node.tag != aura::ast::NodeTag::Lambda)
            continue;
        // Issue #5281: private primitive shadow. See the export scan above.
        if (module_has_export && module_exports.count(name) == 0 &&
            evaluator_.primitives().slot_for_name(name) < evaluator_.primitives().slot_count()) {
            continue;
        }
        // Check: can this function be lowered to IR?
        // We skip functions where any variable reference in the body
        // isn't resolvable: not a parameter, not a primitive, not in ir_cache_.
        // This covers:
        //   1. Self-recursive calls (function not in ir_cache_ yet)
        //   2. Calls to other non-cached, non-primitive functions
        //   3. Any variable reference that would fall through to ConstI64 0
        bool skip_ir_cache_fn = false;
        {
            // Collect parameter names
            auto params_span = body_node.params;
            std::unordered_set<std::string> param_names;
            for (auto pid : params_span)
                param_names.insert(std::string(pool.resolve(pid)));
            struct FnCheck {
                const aura::ast::FlatAST& f;
                const aura::ast::StringPool& p;
                const std::unordered_set<std::string>& params;
                const std::string& self_name;
                const Evaluator& eval;
                const std::unordered_map<std::string, std::vector<aura::ir::IRFunction>,
                                         aura::core::TransparentStringHash, std::equal_to<>>&
                    ir_cache;
                const Env* module_env;
                bool skip = false;
                std::vector<std::unordered_set<std::string>> scopes;
                [[nodiscard]] bool local_bound(const std::string& nm) const {
                    for (auto it = scopes.rbegin(); it != scopes.rend(); ++it)
                        if (it->count(nm) != 0)
                            return true;
                    return false;
                }
                [[nodiscard]] bool resolvable(const std::string& nm) const {
                    if (nm.empty() || nm[0] == ':')
                        return true;
                    if (local_bound(nm) || params.count(nm) != 0 || nm == self_name)
                        return true;
                    if (eval.primitives().slot_for_name(nm) < eval.primitives().slot_count())
                        return true;
                    if (ir_cache.count(nm) != 0)
                        return true;
                    // Issue #5488: value defines are not in ir_cache_, but
                    // eval_flat bound every top-level define in the module env.
                    // Lowering resolves an unknown name with a late-bound
                    // top-ref, so a module-level value is safe to accept.
                    if (module_env != nullptr && module_env->lookup_local_binding(nm).has_value())
                        return true;
                    return false;
                }
                void walk(aura::ast::NodeId id) {
                    if (skip || id == aura::ast::NULL_NODE || id >= f.size() || f.is_free_slot(id))
                        return;
                    auto nv = f.get(id);
                    if (nv.tag == aura::ast::NodeTag::Quote)
                        return;
                    if (nv.tag == aura::ast::NodeTag::Lambda) {
                        scopes.push_back({});
                        for (auto pid : nv.params) {
                            auto pn = std::string(p.resolve(pid));
                            if (!pn.empty())
                                scopes.back().insert(std::move(pn));
                        }
                        for (auto c : nv.children)
                            walk(c);
                        scopes.pop_back();
                        return;
                    }
                    if (nv.tag == aura::ast::NodeTag::Let || nv.tag == aura::ast::NodeTag::LetRec) {
                        const bool rec = nv.tag == aura::ast::NodeTag::LetRec;
                        std::string nm;
                        if (nv.sym_id != aura::ast::INVALID_SYM)
                            nm = std::string(p.resolve(nv.sym_id));
                        const bool named = !nm.empty();
                        if (rec && named) {
                            scopes.push_back({});
                            scopes.back().insert(nm);
                        }
                        if (!nv.children.empty())
                            walk(nv.child(0));
                        if (!rec && named) {
                            scopes.push_back({});
                            scopes.back().insert(std::move(nm));
                        }
                        for (std::size_t i = 1; i < nv.children.size(); ++i)
                            walk(nv.child(i));
                        if (named)
                            scopes.pop_back();
                        return;
                    }
                    if (nv.tag == aura::ast::NodeTag::Begin) {
                        scopes.push_back({});
                        for (auto c : nv.children) {
                            if (c >= f.size() || f.is_free_slot(c))
                                continue;
                            auto cv = f.get(c);
                            if (cv.tag != aura::ast::NodeTag::Define ||
                                cv.sym_id == aura::ast::INVALID_SYM)
                                continue;
                            auto dn = std::string(p.resolve(cv.sym_id));
                            if (!dn.empty())
                                scopes.back().insert(std::move(dn));
                        }
                        for (auto c : nv.children)
                            walk(c);
                        scopes.pop_back();
                        return;
                    }
                    if (nv.tag == aura::ast::NodeTag::Define) {
                        if (nv.sym_id != aura::ast::INVALID_SYM) {
                            if (scopes.empty())
                                scopes.push_back({});
                            auto dn = std::string(p.resolve(nv.sym_id));
                            if (!dn.empty())
                                scopes.back().insert(std::move(dn));
                        }
                        for (auto c : nv.children)
                            walk(c);
                        return;
                    }
                    if (nv.tag == aura::ast::NodeTag::Variable) {
                        auto var_name = std::string(p.resolve(nv.sym_id));
                        if (!resolvable(var_name))
                            skip = true;
                        return;
                    }
                    for (auto c : nv.children)
                        walk(c);
                }
            };
            FnCheck fc{flat, pool, param_names, name, evaluator_, ir_cache_, binding_env};
            if (!body_node.children.empty())
                fc.walk(body_node.child(0));
            skip_ir_cache_fn = fc.skip;
        }
        if (skip_ir_cache_fn) {
            continue;
        }
        // Issue #5488: the FnCheck only sees names; the body gate sees the
        // #4618 non-local set! and #4372 lambda-while shapes that lowering
        // cannot represent. Keep the tree-walker closure for those.
        if (!body_ir_safe(node_id, name))
            continue;
        // Skip functions with internal (define ...) — their cell setup is
        // in __top__ which isn't cached; the cached lambda can't create cells.
        bool has_nested_defines = false;
        {
            struct NestCheck {
                aura::ast::FlatAST& flat;
                bool found = false;
                void walk(aura::ast::NodeId id) {
                    if (found || id >= flat.size())
                        return;
                    auto v = flat.get(id);
                    if (v.tag == aura::ast::NodeTag::Define)
                        found = true;
                    for (auto c : v.children)
                        walk(c);
                }
            };
            NestCheck nc{flat, false};
            if (!body_node.children.empty())
                nc.walk(body_node.child(0));
            has_nested_defines = nc.found;
        }
        if (has_nested_defines)
            continue;
        // Create a temporary flat with just this define as root
        auto def_alloc = arena_.allocator();
        aura::ast::FlatAST def_flat(def_alloc);
        aura::ast::StringPool def_pool(def_alloc);
        // Re-parse just the define expression for a clean flat
        // We use define source extraction: walk the content s-exprs
        // Actually, easier: use the existing define by setting flat.root to the define node
        // lower_to_ir_with_cache starts from flat.root
        aura::ast::NodeId saved_root = flat.root;
        flat.root = node_id;
        bool is_redefine = has_ir_cached_(name);
        auto cache_ptr = ir_cache_any_empty_() ? nullptr : &ir_cache_;
        auto cache_strings_ptr = ir_cache_strings_.empty() ? nullptr : &ir_cache_strings_;
        std::vector<std::string> cache_hits;
        auto ir_mod = lower_to_ir_with_cache_tracked(
            flat, pool, arena_, cache_ptr, &cache_hits, &evaluator_.primitives(), nullptr,
            cache_strings_ptr, &name, &type_registry_, value_cells_for_lowering());
        flat.root = saved_root; // restore
        // Run passes
        {
            aura::compiler::ComputeKindWrap ck_pass;
            aura::compiler::ConstantFoldingWrap cf_pass;
            for (auto& func : ir_mod.functions) {
                if (func.id == ir_mod.entry_function_id)
                    continue;
                ck_pass.compute_function(func);
                cf_pass.fold_function(func);
            }
        }
        // Cache bundle
        std::vector<aura::ir::IRFunction> bundle;
        std::vector<aura::ir::ClosureBridgeData> bridge_bundle;
        std::size_t own_pos = 0;
        for (auto& func : ir_mod.functions) {
            if (func.id == ir_mod.entry_function_id)
                continue;
            // Issue #660: assign a unique stable name (same pattern as cache_define)
            // so cross-module closure identity is preserved when the cache bundle
            // is loaded into a fresh module.
            if (func.name.empty() || func.name == "__lambda__") {
                func.name = name + std::string("#") + std::to_string(own_pos++);
            }
            const auto fid = func.id; // read before the move below
            bundle.push_back(std::move(func));
            // Save bridge data
            if (fid < ir_mod.closure_bridge.size())
                bridge_bundle.push_back(ir_mod.closure_bridge[fid]);
            else
                bridge_bundle.emplace_back();
        }
        ir_cache_[name] = std::move(bundle);
        ir_cache_bridge_[name] = std::move(bridge_bundle);
        // Issue #5420: eval_flat installed a tree-walker closure in the
        // module env. Publish the IR closure now so calling the export from
        // the entry program hits ir-calls instead of the walker.
        if (binding_env != nullptr)
            (void)bind_define_env_only_to_env(flat, pool, node_id, name, *binding_env);
        // Issue #2572: persist the module's ConstString pool with the
        // cached IR. Without this, call-site lower_to_ir_with_cache
        // copies the function but cannot remap ConstString indices
        // into the new IRModule::string_pool — body literals such as
        // "[flux] " resolve against the caller's pool and multi-
        // (display …) in exported helpers prints garbled/duplicated
        // args (e.g. "hello-oncehello-once" instead of "[flux] hello-once").
        // cache_define already stores ir_cache_strings_; mirror it here.
        ir_cache_strings_[name] =
            std::make_shared<const std::vector<std::string>>(ir_mod.string_pool);
        // Self-referencing cached functions need tree-walker fallback
        user_bindings_.insert(name);
        // Issue #5384: a workspace define owns its canonical single-define
        // source row (set-code / eval-current publish it). A module define
        // with the same name must not clobber it with the WHOLE module text:
        // the specialize pass scopes lowering to the named define, but the
        // #4621 rest gate reads the FIRST root define, so a rest-param
        // workspace define was IR-published from the whole module and its
        // closure resolved to a sibling function ("invalid closure reference"
        // / foreign arity after a rebind). Module-only names keep the module
        // text row the relower cascade parses (#4547).
        if (!is_workspace_lambda_define(name))
            store_function_source_(name, shared_src);
        module_functions_[path].push_back(name);
        // Issue #5374: snapshot for the require-path disk cache (same
        // pre-bind shape cache_define records for compile_module). Name every
        // function in the bundle so the disk loader can group it back.
        if (!disk_hit)
            ir_disk_snapshots_[name] = disk_bundle_for(name, ir_cache_[name]);
        for (auto& cn : cache_hits)
            record_dependency(name, cn);
        if (is_redefine)
            invalidate_function(name);
    }
    // Issue #5374: write the require-path disk cache on a miss. Only the
    // bundles lowered in THIS load are written; a hit never rewrites.
    if (!disk_hit && !disk_path.empty() && ensure_cache_dir()) {
        aura::ir::IRModule disk_mod;
        for (auto& [fname, _] : finder) {
            if (disk_lowered.count(fname))
                continue; // came from disk, not lowered here
            auto it = ir_disk_snapshots_.find(fname);
            if (it == ir_disk_snapshots_.end())
                continue;
            auto sit = ir_cache_strings_.find(fname);
            for (const auto& func : it->second) {
                // Each bundle's ConstString operands index its OWN lowering
                // pool. Re-intern every string into the shared disk pool and
                // remap the operands — without this the written module fails
                // validate_ir_module on read-back and the entry never hits.
                auto remapped = func;
                if (sit != ir_cache_strings_.end() && sit->second) {
                    const auto& strs = *sit->second;
                    for (auto& block : remapped.blocks) {
                        for (auto& instr : block.instructions) {
                            if (instr.opcode != aura::ir::IROpcode::ConstString ||
                                instr.operands.size() < 2 || instr.operands[1] >= strs.size())
                                continue;
                            instr.operands[1] = disk_mod.add_string(strs[instr.operands[1]]);
                        }
                    }
                }
                disk_mod.functions.push_back(std::move(remapped));
            }
        }
        // Issue #6100 (I2): write .abfc v7 even for zero-function modules so
        // warm startup skips parse_to_flat + macro_expand_all for 100% of modules.
        const auto mod_fp = compute_module_fingerprints(flat, pool, expanded, content);
        aura::compiler::cache::CacheWriteOptions wopts;
        wopts.expanded_root = expanded;
        wopts.is_expanded = true;
        wopts.macro_fingerprint = current_macro_expand_fingerprint();
        wopts.interface_hash = mod_fp.interface_hash;
        wopts.body_hash = mod_fp.body_hash;
        if (aura::compiler::cache::write_cache(disk_path, flat, pool, flat.root, 0,
                                               disk_mod.functions.empty() ? nullptr : &disk_mod,
                                               nullptr, &wopts)) {
            coload_tracker_.record(path, disk_path, mod_fp.body_hash, mod_fp.interface_hash);
        }
    }
}
aura::compiler::fingerprint::ModuleFingerprints CompilerService::compute_module_fingerprints(
    const aura::ast::FlatAST& flat, const aura::ast::StringPool& pool, aura::ast::NodeId root,
    std::string_view source,
    const std::vector<std::pair<std::string, std::uint64_t>>& dep_interface_hashes) {
    using namespace aura::compiler::fingerprint;
    ModuleFingerprints result;
    result.body_hash = compute_body_hash(source);
    std::vector<aura::ast::NodeId> top_nodes;
    collect_top_level_nodes(flat, root, top_nodes);
    std::unordered_set<std::string, aura::core::TransparentStringHash, std::equal_to<>>
        explicit_exports;
    std::unordered_set<std::string> required_set;
    for (const auto nid : top_nodes) {
        const auto view = flat.get(nid);
        if (view.tag == aura::ast::NodeTag::Export) {
            result.has_explicit_exports = true;
            for (const auto cid : view.children) {
                if (cid == aura::ast::NULL_NODE || cid >= flat.size() || flat.is_free_slot(cid))
                    continue;
                const auto child = flat.get(cid);
                if (child.tag == aura::ast::NodeTag::Variable &&
                    child.sym_id != aura::ast::INVALID_SYM) {
                    const auto exp_name = pool.resolve(child.sym_id);
                    if (!exp_name.empty())
                        explicit_exports.emplace(exp_name);
                }
            }
        } else if (view.tag == aura::ast::NodeTag::Call && !view.children.empty()) {
            const auto callee_id = view.child(0);
            if (callee_id < flat.size() && !flat.is_free_slot(callee_id)) {
                const auto callee = flat.get(callee_id);
                if (callee.tag == aura::ast::NodeTag::Variable &&
                    callee.sym_id != aura::ast::INVALID_SYM) {
                    const auto cname = pool.resolve(callee.sym_id);
                    if ((cname == "require" || cname == "import") && view.children.size() >= 2) {
                        const auto arg_id = view.child(1);
                        if (arg_id < flat.size() && !flat.is_free_slot(arg_id)) {
                            const auto arg = flat.get(arg_id);
                            if ((arg.tag == aura::ast::NodeTag::LiteralString ||
                                 arg.tag == aura::ast::NodeTag::Variable ||
                                 arg.tag == aura::ast::NodeTag::Quote) &&
                                arg.sym_id != aura::ast::INVALID_SYM) {
                                const auto req_name = pool.resolve(arg.sym_id);
                                if (!req_name.empty())
                                    required_set.emplace(req_name);
                            }
                        }
                    }
                }
            }
        }
    }
    auto is_exported = [&](std::string_view item_name) -> bool {
        if (!result.has_explicit_exports)
            return true;
        return explicit_exports.find(item_name) != explicit_exports.end();
    };
    // Detect if any MacroDef is exported; if so, all MacroDefs in the module
    // are included in interface_hash (in case an exported macro calls a helper macro).
    for (const auto nid : top_nodes) {
        const auto view = flat.get(nid);
        if (view.tag == aura::ast::NodeTag::MacroDef && view.sym_id != aura::ast::INVALID_SYM) {
            if (is_exported(pool.resolve(view.sym_id))) {
                result.has_exported_macros = true;
                break;
            }
        }
    }
    // Collect canonical per-item hashes so ordering of independent top-level
    // items does not cause spurious interface invalidation.
    std::vector<std::pair<std::string, std::uint64_t>> iface_items;
    std::unordered_set<std::string, aura::core::TransparentStringHash, std::equal_to<>>
        exported_names_set = explicit_exports;
    for (const auto nid : top_nodes) {
        const auto view = flat.get(nid);
        if (view.tag == aura::ast::NodeTag::Define && view.sym_id != aura::ast::INVALID_SYM) {
            const std::string def_name(pool.resolve(view.sym_id));
            if (!is_exported(def_name))
                continue;
            exported_names_set.insert(def_name);
            std::uint64_t item_hash = kFnvOffsetBasis;
            mix_bytes(item_hash, "define");
            mix_bytes(item_hash, def_name);
            mix_u64(item_hash, static_cast<std::uint64_t>(view.type_id));
            if (!view.children.empty()) {
                auto rhs_id = view.child(0);
                // Unwrap TypeAnnotation around RHS, hashing its type annotation first.
                while (rhs_id < flat.size() && !flat.is_free_slot(rhs_id) &&
                       flat.get(rhs_id).tag == aura::ast::NodeTag::TypeAnnotation) {
                    const auto ann_view = flat.get(rhs_id);
                    mix_bytes(item_hash, "type-annot");
                    mix_u64(item_hash, static_cast<std::uint64_t>(ann_view.type_id));
                    if (ann_view.children.size() >= 2) {
                        hash_ast_subtree(item_hash, flat, pool, ann_view.child(1));
                    }
                    if (!ann_view.children.empty())
                        rhs_id = ann_view.child(0);
                    else
                        break;
                }
                if (rhs_id < flat.size() && !flat.is_free_slot(rhs_id)) {
                    const auto rhs = flat.get(rhs_id);
                    if (rhs.tag == aura::ast::NodeTag::Lambda) {
                        // Function signature ONLY (arity, variadic, param annotations,
                        // return type_id, cap requirements) — body intentionally excluded!
                        mix_bytes(item_hash, "fn-sig");
                        mix_u64(item_hash, static_cast<std::uint64_t>(rhs.params.size()));
                        mix_u64(item_hash, static_cast<std::uint64_t>(rhs.int_value != 0 ? 1 : 0));
                        mix_u64(item_hash, static_cast<std::uint64_t>(rhs.type_id));
                        mix_u64(item_hash,
                                static_cast<std::uint64_t>(flat.cap_require_count(rhs_id)));
                        mix_u64(item_hash,
                                static_cast<std::uint64_t>(rhs.param_annotations.size()));
                        for (const auto pann : rhs.param_annotations) {
                            hash_ast_subtree(item_hash, flat, pool, pann);
                        }
                    } else {
                        // Exported constant/value: hash its static kind & type, NOT literal value.
                        mix_bytes(item_hash, "const-type");
                        mix_u64(item_hash, static_cast<std::uint64_t>(rhs.tag));
                        mix_u64(item_hash, static_cast<std::uint64_t>(rhs.type_id));
                    }
                }
            }
            iface_items.emplace_back("D:" + def_name, item_hash);
        } else if (view.tag == aura::ast::NodeTag::MacroDef &&
                   view.sym_id != aura::ast::INVALID_SYM) {
            const std::string macro_name(pool.resolve(view.sym_id));
            if (!result.has_exported_macros && !is_exported(macro_name))
                continue;
            if (is_exported(macro_name))
                exported_names_set.insert(macro_name);
            std::uint64_t item_hash = kFnvOffsetBasis;
            mix_bytes(item_hash, "macro");
            hash_ast_subtree(item_hash, flat, pool, nid);
            iface_items.emplace_back("M:" + macro_name, item_hash);
        } else if (view.tag == aura::ast::NodeTag::DefineType ||
                   view.tag == aura::ast::NodeTag::Interface ||
                   view.tag == aura::ast::NodeTag::Modport ||
                   view.tag == aura::ast::NodeTag::Class ||
                   view.tag == aura::ast::NodeTag::Property ||
                   view.tag == aura::ast::NodeTag::Sequence ||
                   view.tag == aura::ast::NodeTag::Covergroup) {
            const std::string type_name = view.sym_id != aura::ast::INVALID_SYM
                                              ? std::string(pool.resolve(view.sym_id))
                                              : std::to_string(nid);
            if (!is_exported(type_name) && result.has_explicit_exports)
                continue;
            exported_names_set.insert(type_name);
            std::uint64_t item_hash = kFnvOffsetBasis;
            mix_bytes(item_hash, "type-def");
            hash_ast_subtree(item_hash, flat, pool, nid);
            iface_items.emplace_back("T:" + type_name, item_hash);
        } else if (view.tag == aura::ast::NodeTag::Call && !view.children.empty()) {
            // Top-level gradual type signature declarations (type-sig / declare-type / :)
            const auto callee_id = view.child(0);
            if (callee_id < flat.size() && !flat.is_free_slot(callee_id)) {
                const auto callee = flat.get(callee_id);
                if (callee.tag == aura::ast::NodeTag::Variable &&
                    callee.sym_id != aura::ast::INVALID_SYM) {
                    const auto cname = pool.resolve(callee.sym_id);
                    if (cname == "type-sig" || cname == "declare-type" || cname == ":") {
                        std::uint64_t item_hash = kFnvOffsetBasis;
                        mix_bytes(item_hash, "sig-decl");
                        hash_ast_subtree(item_hash, flat, pool, nid);
                        std::string key = "S:" + std::string(cname);
                        if (view.children.size() >= 2) {
                            const auto target = flat.get(view.child(1));
                            if (target.sym_id != aura::ast::INVALID_SYM)
                                key += ":" + std::string(pool.resolve(target.sym_id));
                        }
                        iface_items.emplace_back(std::move(key), item_hash);
                    }
                }
            }
        }
    }
    std::sort(iface_items.begin(), iface_items.end());
    result.exported_names.assign(exported_names_set.begin(), exported_names_set.end());
    std::sort(result.exported_names.begin(), result.exported_names.end());
    result.required_modules.assign(required_set.begin(), required_set.end());
    std::sort(result.required_modules.begin(), result.required_modules.end());
    std::uint64_t iface_hash = kFnvOffsetBasis;
    mix_bytes(iface_hash, "AURA-IFACE-v1");
    mix_u64(iface_hash, result.has_explicit_exports ? 1ull : 0ull);
    mix_u64(iface_hash, static_cast<std::uint64_t>(result.exported_names.size()));
    for (const auto& exp_name : result.exported_names)
        mix_bytes(iface_hash, exp_name);
    mix_u64(iface_hash, static_cast<std::uint64_t>(iface_items.size()));
    for (const auto& [key, val] : iface_items) {
        mix_bytes(iface_hash, key);
        mix_u64(iface_hash, val);
    }
    auto sorted_deps = dep_interface_hashes;
    std::sort(sorted_deps.begin(), sorted_deps.end());
    mix_u64(iface_hash, static_cast<std::uint64_t>(sorted_deps.size()));
    for (const auto& [dep_mod, dep_hash] : sorted_deps) {
        mix_bytes(iface_hash, dep_mod);
        mix_u64(iface_hash, dep_hash);
    }
    result.interface_hash = iface_hash == 0 ? 1ull : iface_hash;
    return result;
}
bool CompilerService::verify_module_green_impl_(const std::string& name,
                                                std::unordered_set<std::string>& visiting) {
    auto it = module_states_.find(name);
    if (it == module_states_.end())
        return false;
    auto& state = it->second;
    if (!state.dirty && state.color == ModuleState::Color::Green)
        return true;
    if (state.color == ModuleState::Color::Red)
        return false;
    if (!visiting.insert(name).second)
        return false;
    for (const auto& [dep_mod, recorded_hash] : state.dep_interface_hashes) {
        auto dit = module_states_.find(dep_mod);
        if (dit == module_states_.end()) {
            visiting.erase(name);
            return false;
        }
        if (dit->second.color == ModuleState::Color::Red) {
            visiting.erase(name);
            return false;
        }
        if (dit->second.color == ModuleState::Color::MaybeDirty) {
            if (!verify_module_green_impl_(dep_mod, visiting)) {
                visiting.erase(name);
                return false;
            }
        }
        if (dit->second.interface_hash != recorded_hash) {
            visiting.erase(name);
            return false;
        }
    }
    visiting.erase(name);
    state.dirty = false;
    state.color = ModuleState::Color::Green;
    state.verified_at_rev = module_revision_;
    return true;
}
void CompilerService::propagate_module_interface_change_(
    const std::string& changed_mod,
    const std::unordered_set<std::string, aura::core::TransparentStringHash, std::equal_to<>>&
        old_exports,
    const std::unordered_set<std::string, aura::core::TransparentStringHash, std::equal_to<>>&
        new_exports) {
    std::vector<std::string> direct_dependents;
    for (auto& [mname, mstate] : module_states_) {
        if (mname == changed_mod)
            continue;
        bool depends = mstate.module_deps.count(changed_mod) > 0 ||
                       mstate.dep_interface_hashes.count(changed_mod) > 0;
        if (!depends) {
            for (const auto& fn : mstate.deps) {
                if (old_exports.count(fn) > 0 || new_exports.count(fn) > 0) {
                    depends = true;
                    break;
                }
            }
        }
        if (depends) {
            mstate.dirty = true;
            mstate.color = ModuleState::Color::Red;
            direct_dependents.push_back(mname);
            metrics_.module_interface_invalidations.fetch_add(1, std::memory_order_relaxed);
        }
    }
    // Mark transitive dependents MaybeDirty so Salsa Dirty-Verify-Clean can
    // early-cutoff if a direct dependent's own interface_hash stays unchanged.
    std::queue<std::string> worklist;
    std::unordered_set<std::string> visited(direct_dependents.begin(), direct_dependents.end());
    visited.insert(changed_mod);
    for (const auto& dep : direct_dependents)
        worklist.push(dep);
    while (!worklist.empty()) {
        const std::string cur = std::move(worklist.front());
        worklist.pop();
        const auto cur_it = module_states_.find(cur);
        if (cur_it == module_states_.end())
            continue;
        const auto& cur_exports = cur_it->second.exported_names;
        for (auto& [mname, mstate] : module_states_) {
            if (visited.count(mname) > 0)
                continue;
            bool depends =
                mstate.module_deps.count(cur) > 0 || mstate.dep_interface_hashes.count(cur) > 0;
            if (!depends) {
                for (const auto& fn : mstate.deps) {
                    if (cur_exports.count(fn) > 0) {
                        depends = true;
                        break;
                    }
                }
            }
            if (depends) {
                visited.insert(mname);
                if (mstate.color == ModuleState::Color::Green) {
                    mstate.dirty = true;
                    mstate.color = ModuleState::Color::MaybeDirty;
                }
                worklist.push(mname);
            }
        }
    }
}
bool CompilerService::save_module_fingerprint_index() const {
    const auto idx_path = module_fingerprint_index_path();
    if (idx_path.empty() || !ensure_cache_dir())
        return false;
    std::unordered_map<std::string, aura::compiler::fingerprint::PersistedFingerprintEntry> entries;
    for (const auto& [mname, mstate] : module_states_) {
        if (mstate.interface_hash == 0 && mstate.body_hash == 0)
            continue;
        aura::compiler::fingerprint::PersistedFingerprintEntry entry;
        entry.interface_hash = mstate.interface_hash;
        entry.body_hash = mstate.body_hash;
        for (const auto& [dep_mod, dep_hash] : mstate.dep_interface_hashes)
            entry.dep_interface_hashes.emplace_back(dep_mod, dep_hash);
        entries.emplace(mname, std::move(entry));
    }
    return aura::compiler::fingerprint::FingerprintIndex::save(idx_path, entries);
}
bool CompilerService::load_module_fingerprint_index() {
    const auto idx_path = module_fingerprint_index_path();
    if (idx_path.empty())
        return false;
    std::unordered_map<std::string, aura::compiler::fingerprint::PersistedFingerprintEntry> entries;
    if (!aura::compiler::fingerprint::FingerprintIndex::load(idx_path, entries))
        return false;
    for (const auto& [mname, entry] : entries) {
        auto& state = module_states_[mname];
        state.interface_hash = entry.interface_hash;
        state.body_hash = entry.body_hash;
        state.dep_interface_hashes.clear();
        state.module_deps.clear();
        for (const auto& [dep_mod, dep_hash] : entry.dep_interface_hashes) {
            state.module_deps.insert(dep_mod);
            state.dep_interface_hashes[dep_mod] = dep_hash;
        }
        state.dirty = false;
        state.color = ModuleState::Color::Green;
    }
    return true;
}
EvalResult CompilerService::compile_module(const std::string& name, const std::string& source) {
    const std::uint64_t new_body_hash = aura::compiler::fingerprint::compute_body_hash(source);
    const auto prev_it = module_states_.find(name);
    const bool had_prev = prev_it != module_states_.end() && prev_it->second.interface_hash != 0;
    const std::uint64_t prev_interface_hash = had_prev ? prev_it->second.interface_hash : 0;
    const std::unordered_set<std::string, aura::core::TransparentStringHash, std::equal_to<>>
        prev_exports = had_prev ? prev_it->second.exported_names
                                : std::unordered_set<std::string, aura::core::TransparentStringHash,
                                                     std::equal_to<>>{};
    // Issue #6103 (I5): comment/whitespace-only edit fast path. If normalized
    // body_hash is unchanged and all upstream dependency interface hashes match,
    // skip parsing/lowering completely (0 recompiles, 0 downstream invalidations).
    if (had_prev && !prev_it->second.dirty && prev_it->second.color == ModuleState::Color::Green &&
        prev_it->second.body_hash == new_body_hash) {
        bool deps_green = true;
        for (const auto& [dep_mod, dep_hash] : prev_it->second.dep_interface_hashes) {
            const auto dit = module_states_.find(dep_mod);
            if (dit == module_states_.end() || dit->second.interface_hash != dep_hash ||
                dit->second.color != ModuleState::Color::Green) {
                deps_green = false;
                break;
            }
        }
        if (deps_green) {
            prev_it->second.source = source;
            metrics_.module_comment_cache_hits.fetch_add(1, std::memory_order_relaxed);
            metrics_.module_dirty_skips.fetch_add(1, std::memory_order_relaxed);
            return EvalResult(types::make_void());
        }
    }
    // Save source for future dirty checks / reloads
    module_states_[name].source = source;
    auto& mod_arena = arena_group_.module_arena(name);
    mod_arena.reset();
    auto alloc = mod_arena.allocator();
    aura::ast::StringPool* pool_ptr = nullptr;
    aura::ast::FlatAST* flat_ptr = nullptr;
    // Issue #4070: mod_arena outlives this frame. EXEMPT the stack
    // covers; do not note &pool_ptr / &flat_ptr into the slot vector.
    pool_ptr = mod_arena.create_with_cover<aura::ast::StringPool>(
        nullptr, "stack-cover-dies-at-return", alloc);
    flat_ptr = mod_arena.create_with_cover<aura::ast::FlatAST>(nullptr,
                                                               "stack-cover-dies-at-return", alloc);
    auto pr = aura::parser::parse_to_flat(source, *flat_ptr, *pool_ptr);
    if (!pr.success || pr.root == aura::ast::NULL_NODE) {
        return std::unexpected(parse_error_diag(pr));
    }
    flat_ptr->root = pr.root;
    auto& flat = *flat_ptr;
    auto& pool = *pool_ptr;
    // Macro expand
    auto expanded = aura::compiler::macro_expand_all(flat, pool, flat.root);
    // Issue #4078: do not cache or lower a refused half-expand.
    if (aura_hygiene_expand_deny_blocks_eval())
        return std::unexpected(hygiene_expand_deny_diag(&flat));
    // Walk top-level defines. Issue #132: extracted to
    // aura::compiler.find_top_level_defines (was the
    // inline DefFinder struct in compile_module).
    auto finder = aura::compiler::find_top_level_defines(flat, pool, expanded);
    // Issue #6103 (I5): compute Salsa Red-Green interface & body fingerprints.
    std::vector<std::pair<std::string, std::uint64_t>> dep_iface_pairs;
    if (auto sit = module_states_.find(name); sit != module_states_.end()) {
        for (const auto& dep_mod : sit->second.module_deps) {
            if (auto dit = module_states_.find(dep_mod);
                dit != module_states_.end() && dit->second.interface_hash != 0) {
                dep_iface_pairs.emplace_back(dep_mod, dit->second.interface_hash);
            }
        }
    }
    const auto mod_fp = compute_module_fingerprints(flat, pool, expanded, source, dep_iface_pairs);
    const bool interface_unchanged = had_prev && (prev_interface_hash == mod_fp.interface_hash);
    const bool is_recompile = had_prev;
    // On recompile, drop this module's previously cached IR so the updated
    // implementation actually re-lowers and rebinds.
    if (is_recompile) {
        if (auto mfit = module_functions_.find(name); mfit != module_functions_.end()) {
            for (const auto& old_fn : mfit->second) {
                ir_cache_.erase(old_fn);
                lazy_ir_cache_.erase(old_fn);
                ir_cache_bridge_.erase(old_fn);
                ir_cache_strings_.erase(old_fn);
                ir_disk_snapshots_.erase(old_fn);
            }
            mfit->second.clear();
        }
    }
    // When interface_hash is unchanged (body-only edit), suppress cascading
    // mark_module_dirty calls during this module's own re-lowering so downstream
    // modules stay Green (Early-Cutoff).
    std::optional<ScopedSuppressModuleDirty> early_cutoff_guard;
    if (interface_unchanged)
        early_cutoff_guard.emplace(suppress_module_dirty_cascade_);
    // Try disk cache: load cached IR bundles to skip lowering.
    // An empty path (HOME and XDG unset) is a miss, not /tmp.
    auto cache_path = module_cache_path(name, source);
    aura::compiler::cache::MappedCache cached;
    if (!cache_path.empty())
        cached = aura::compiler::cache::open_cache(cache_path);
    bool cache_hit = cached.valid() && cached.has_ir();
    if (cache_hit) {
        auto& all_funcs = cached.ir_functions();
        for (auto& [fname, node_id] : finder) {
            if (has_ir_cached_(fname))
                continue;
            auto dv = flat.get(node_id);
            if (dv.children.empty())
                continue;
            if (flat.get(dv.child(0)).tag != aura::ast::NodeTag::Lambda)
                continue;
            // A bundle is the define plus the callees it inlined. Disk
            // snapshots name every member fname#pos, so collect the whole
            // prefix group; keeping only the entry function lost the callee
            // and left a warm require with a call to __top__.
            std::vector<aura::ir::IRFunction> bundle;
            for (auto& func : all_funcs) {
                const auto hash = func.name.rfind('#');
                const std::string bare =
                    hash == std::string::npos ? func.name : func.name.substr(0, hash);
                if (bare == fname)
                    bundle.push_back(func);
            }
            if (!bundle.empty()) {
                ir_cache_[fname] = std::move(bundle);
                ir_cache_strings_[fname] = cached.ir_strings_shared();
                // Issue #5384: same rule as cache_module — a workspace
                // define keeps its canonical source row.
                if (!is_workspace_lambda_define(fname))
                    store_function_source_(fname, source);
                module_functions_[name].push_back(fname);
            }
            // Issue #2572: bind_in_env=false — load_module_file already
            // injects TW closures for exports. Only cache IR (+ strings)
            // here; do not overwrite env bindings. ConstString remap
            // depends on ir_cache_strings_ (saved by cache_define).
            auto bind_result = cache_define(source, flat, pool, node_id, fname,
                                            /*bind_in_env=*/false, name);
            if (!bind_result)
                return bind_result;
            user_bindings_.insert(fname);
        }
    }
    // Cache each define (only if not loaded from disk cache)
    if (!cache_hit) {
        for (auto& [fname, node_id] : finder) {
            auto def_node = flat.get(node_id);
            if (def_node.children.empty())
                continue;
            auto body_id = def_node.child(0);
            if (body_id >= flat.size())
                continue;
            if (flat.get(body_id).tag == aura::ast::NodeTag::Lambda) {
                if (has_ir_cached_(fname))
                    continue;
                // Issue #2572: bind_in_env=false (module already injected TW).
                auto result = cache_define(source, flat, pool, node_id, fname,
                                           /*bind_in_env=*/false, name);
                if (!result)
                    return result;
                user_bindings_.insert(fname);
                continue;
            }
            // Issue #272 Cycle 3: value defines via IR when lowerable.
            if (!define_body_needs_tree_walker_fallback(flat, pool, body_id, fname) &&
                bind_value_define_via_ir(flat, pool, node_id, fname)) {
                continue;
            }
            auto result = evaluator_.eval_flat(flat, pool, node_id, evaluator_.top_env());
            if (!result)
                return result;
            user_bindings_.insert(fname);
        }
    } // if (!cache_hit) — skip lowering when loaded from disk
    // Mark module as loaded
    loaded_modules_.insert(name);
    early_cutoff_guard.reset();
    // Mark module clean and record dependencies from dep_graph_
    auto& state = module_states_[name];
    state.dirty = false;
    state.color = ModuleState::Color::Green;
    state.interface_hash = mod_fp.interface_hash;
    state.body_hash = mod_fp.body_hash;
    state.exported_names.clear();
    for (const auto& exp_name : mod_fp.exported_names)
        state.exported_names.insert(exp_name);
    for (const auto& req_mod : mod_fp.required_modules)
        state.module_deps.insert(req_mod);
    state.deps.clear();
    {
        std::shared_lock dep_read(dep_graph_mtx_);
        for (auto& [fname, _] : finder) {
            auto dit = dep_graph_.find(fname);
            if (dit != dep_graph_.end()) {
                for (auto& callee : dit->second.calls)
                    state.deps.insert(callee);
            }
        }
    }
    // Issue #6103 (I5): also scan AST Variable references so dependencies on
    // upstream exported functions, constants, macros, and types are captured
    // even when not IR-inlined into dep_graph_.
    for (aura::ast::NodeId nid = 0; nid < flat.size(); ++nid) {
        if (flat.is_free_slot(nid))
            continue;
        const auto view = flat.get(nid);
        if (view.tag == aura::ast::NodeTag::Variable && view.sym_id != aura::ast::INVALID_SYM) {
            const auto sym = pool.resolve(view.sym_id);
            if (!sym.empty() && state.exported_names.count(sym) == 0)
                state.deps.emplace(sym);
        }
    }
    // Infer module-to-module edges from function/symbol dependencies against other
    // loaded modules' exported_names, and snapshot upstream interface hashes.
    for (const auto& [other_mod, other_state] : module_states_) {
        if (other_mod == name)
            continue;
        for (const auto& callee : state.deps) {
            if (other_state.exported_names.count(callee) > 0) {
                state.module_deps.insert(other_mod);
                break;
            }
        }
    }
    state.dep_interface_hashes.clear();
    for (const auto& dep_mod : state.module_deps) {
        if (auto dit = module_states_.find(dep_mod);
            dit != module_states_.end() && dit->second.interface_hash != 0) {
            state.dep_interface_hashes[dep_mod] = dit->second.interface_hash;
        }
    }
    if (is_recompile) {
        if (interface_unchanged) {
            state.verified_at_rev = module_revision_;
            metrics_.module_body_only_recompiles.fetch_add(1, std::memory_order_relaxed);
            for (const auto& [mname, mstate] : module_states_) {
                if (mname == name)
                    continue;
                if (auto hit = mstate.dep_interface_hashes.find(name);
                    hit != mstate.dep_interface_hashes.end() &&
                    hit->second == mod_fp.interface_hash && !mstate.dirty) {
                    metrics_.module_early_cutoff_hits.fetch_add(1, std::memory_order_relaxed);
                }
            }
        } else {
            ++module_revision_;
            state.changed_at_rev = module_revision_;
            state.verified_at_rev = module_revision_;
            propagate_module_interface_change_(name, prev_exports, state.exported_names);
        }
    } else {
        state.changed_at_rev = module_revision_;
        state.verified_at_rev = module_revision_;
    }
    // Write disk cache (only when not loaded from cache).
    // Issue #272 Cycle 4: use pre-bind snapshots (captured in cache_define).
    if (!cache_hit && ensure_cache_dir()) {
        auto cache_path = module_cache_path(name, source);
        aura::ir::IRModule disk_mod;
        for (auto& [fname, _] : finder) {
            auto it = ir_disk_snapshots_.find(fname);
            if (it == ir_disk_snapshots_.end())
                continue;
            for (const auto& func : it->second)
                disk_mod.functions.push_back(func);
        }
        // 生成类型签名数据嵌入 ABF
        std::string sig_embed;
        // 从 export 声明收集已注册的类型签名
        // 直接从模块的 FlatAST 推断类型
        auto sig_embed_path = source;
        if (sig_embed_path.ends_with(".aura"))
            sig_embed_path = sig_embed_path.substr(0, sig_embed_path.size() - 5) + ".aura-type";
        struct stat sig_st;
        if (::stat(sig_embed_path.c_str(), &sig_st) == 0 && S_ISREG(sig_st.st_mode)) {
            std::ifstream sf(sig_embed_path);
            if (sf) {
                sig_embed.assign((std::istreambuf_iterator<char>(sf)), {});
            }
        }
        aura::compiler::cache::CacheWriteOptions wopts;
        wopts.expanded_root = expanded;
        wopts.is_expanded = true;
        wopts.macro_fingerprint = current_macro_expand_fingerprint();
        wopts.interface_hash = mod_fp.interface_hash;
        wopts.body_hash = mod_fp.body_hash;
        aura::compiler::cache::write_cache(cache_path, flat, pool, flat.root, 0,
                                           disk_mod.functions.empty() ? nullptr : &disk_mod,
                                           sig_embed.empty() ? nullptr : &sig_embed, &wopts);
    }
    return EvalResult(types::make_void());
}
} // namespace aura::compiler
