// evaluator_pure_init.cpp - Issue #6102 (I4): Conservative static purity
// analysis for top-level module initializers, iterative EvalValue <->
// SerializedValue codecs, and snapshot restore/capture in module loading.

module;

#include "compiler/hash_meta.h"
#include "compiler/locked_string_heap.hh"
#include "compiler/pure_init_snapshot.hh"
#include "core/transparent_string_hash.hh"
#include "runtime_shared.h"
#include <array>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <variant>
#include <vector>

module aura.compiler.evaluator;

import std;
import aura.core.ast;
import aura.compiler.value;
import aura.diag;

namespace aura::compiler {

namespace {

    constexpr std::size_t kMaxPureValueDepth = 60;
    constexpr std::size_t kMaxPureValueNodes = 250000;
    constexpr std::size_t kMaxAstScanNodes = 200000;

    bool is_pure_builtin_primitive(std::string_view name) noexcept {
        // Strictly pure builtins: no IO, no clock/random, no env/fs, no fibers/ports,
        // no global mutable state, no !-mutators. Any unknown name is treated as impure.
        static const std::unordered_set<std::string_view> kPureBuiltins = {
            // Arithmetic, math, bitwise, comparisons
            "+",
            "-",
            "*",
            "/",
            "quotient",
            "remainder",
            "modulo",
            "abs",
            "min",
            "max",
            "=",
            "<",
            "<=",
            ">",
            ">=",
            "eq?",
            "eqv?",
            "equal?",
            "not",
            "zero?",
            "positive?",
            "negative?",
            "even?",
            "odd?",
            "number?",
            "integer?",
            "float?",
            "boolean?",
            "string?",
            "symbol?",
            "keyword?",
            "pair?",
            "null?",
            "list?",
            "vector?",
            "hash?",
            "procedure?",
            "floor",
            "ceiling",
            "round",
            "truncate",
            "sqrt",
            "expt",
            "sin",
            "cos",
            "tan",
            "log",
            "exp",
            "bitwise-and",
            "bitwise-or",
            "bitwise-xor",
            "bitwise-not",
            "arithmetic-shift",
            "exact->inexact",
            "inexact->exact",
            "and",
            "or",
            // Lists / pairs (pure constructors & read-only queries)
            "cons",
            "list",
            "car",
            "cdr",
            "caar",
            "cadr",
            "cdar",
            "cddr",
            "length",
            "append",
            "reverse",
            "list-ref",
            "list-tail",
            "member",
            "memq",
            "memv",
            "assoc",
            "assq",
            "assv",
            "range",
            "iota",
            "make-list",
            "take",
            "drop",
            "zip",
            "flatten",
            // Strings, symbols, keywords (pure)
            "string-append",
            "string-length",
            "string-ref",
            "substring",
            "string=?",
            "string<?",
            "string>?",
            "string<=?",
            "string>=?",
            "string-contains?",
            "string-starts-with?",
            "string-ends-with?",
            "string-split",
            "string-join",
            "string-trim",
            "string-upcase",
            "string-downcase",
            "string-replace",
            "number->string",
            "string->number",
            "symbol->string",
            "string->symbol",
            "keyword->string",
            "string->keyword",
            "char->integer",
            "integer->char",
            "format",
            // Vectors & hashes (pure constructors & read-only queries; NO set!/remove!)
            "vector",
            "make-vector",
            "vector-length",
            "vector-ref",
            "vector->list",
            "list->vector",
            "hash",
            "make-hash",
            "hash-ref",
            "hash-has-key?",
            "hash-keys",
            "hash-values",
            "hash-count",
            "hash-entries",
            "hash-merge",
            "hash-set",
            // Pure higher-order combinators (callee args are also checked for purity)
            "map",
            "filter",
            "fold",
            "foldl",
            "foldr",
            "reduce",
            "any",
            "every",
            "apply",
        };
        return kPureBuiltins.contains(name);
    }

    using StringSet =
        std::unordered_set<std::string, ::aura::core::TransparentStringHash, std::equal_to<>>;

    // Iterative scan over the module AST to collect every variable targeted by set!.
    void collect_mutated_vars_iterative(const aura::ast::FlatAST& flat,
                                        const aura::ast::StringPool& pool,
                                        aura::ast::NodeId root_id, StringSet& mutated_out) {
        if (root_id == aura::ast::NULL_NODE || root_id >= flat.size())
            return;
        std::vector<aura::ast::NodeId> stack;
        stack.reserve(64);
        stack.push_back(root_id);
        std::size_t visited = 0;

        while (!stack.empty() && visited < kMaxAstScanNodes) {
            const aura::ast::NodeId cur_id = stack.back();
            stack.pop_back();
            if (cur_id == aura::ast::NULL_NODE || cur_id >= flat.size() ||
                flat.is_free_slot(cur_id)) {
                continue;
            }
            ++visited;
            const auto node = flat.get_core(cur_id);
            if (node.tag == aura::ast::NodeTag::Set && node.sym_id != aura::ast::INVALID_SYM) {
                mutated_out.emplace(pool.resolve(node.sym_id));
            }
            for (std::size_t idx = 0; idx < node.children.size(); ++idx)
                stack.push_back(node.child(idx));
        }
    }

    // Refined purity check supporting Let (outer-scope init, inner-scope body) iteratively.
    bool is_pure_expr_full(const aura::ast::FlatAST& flat, const aura::ast::StringPool& pool,
                           aura::ast::NodeId root_id, const StringSet& pure_local_vars,
                           const StringSet& pure_local_fns, const StringSet& mutated_vars,
                           const StringSet& initial_lexicals) {
        if (root_id == aura::ast::NULL_NODE || root_id >= flat.size())
            return false;

        enum class OpKind : std::uint8_t { Visit, PushLex, PopScope };
        struct ScanOp {
            OpKind kind = OpKind::Visit;
            aura::ast::NodeId node_id = aura::ast::NULL_NODE;
            std::size_t saved_len = 0;
            std::string lex_name;
        };

        std::vector<std::string> lexical_stack;
        lexical_stack.reserve(32);
        for (const auto& name : initial_lexicals)
            lexical_stack.push_back(name);

        auto in_lexical = [&](std::string_view name) -> bool {
            for (const auto& bound : lexical_stack) {
                if (bound == name)
                    return true;
            }
            return false;
        };

        std::vector<ScanOp> work;
        work.reserve(64);
        work.push_back(ScanOp{OpKind::Visit, root_id, 0, {}});
        std::size_t visited = 0;

        while (!work.empty()) {
            ScanOp op = std::move(work.back());
            work.pop_back();
            if (op.kind == OpKind::PushLex) {
                lexical_stack.push_back(std::move(op.lex_name));
                continue;
            }
            if (op.kind == OpKind::PopScope) {
                if (op.saved_len <= lexical_stack.size())
                    lexical_stack.resize(op.saved_len);
                continue;
            }
            if (++visited > kMaxAstScanNodes)
                return false;
            const aura::ast::NodeId cur_id = op.node_id;
            if (cur_id == aura::ast::NULL_NODE || cur_id >= flat.size() ||
                flat.is_free_slot(cur_id)) {
                return false;
            }

            const auto node = flat.get_core(cur_id);
            switch (node.tag) {
                case aura::ast::NodeTag::LiteralInt:
                case aura::ast::NodeTag::LiteralFloat:
                case aura::ast::NodeTag::LiteralString:
                case aura::ast::NodeTag::Quote:
                    break;

                case aura::ast::NodeTag::Variable: {
                    if (node.sym_id == aura::ast::INVALID_SYM)
                        return false;
                    const std::string_view sym = pool.resolve(node.sym_id);
                    if (sym.empty())
                        return false;
                    if (sym.front() == ':')
                        break;
                    if (mutated_vars.contains(sym))
                        return false;
                    if (in_lexical(sym) || pure_local_vars.contains(sym) ||
                        pure_local_fns.contains(sym) || is_pure_builtin_primitive(sym)) {
                        break;
                    }
                    return false;
                }

                case aura::ast::NodeTag::IfExpr:
                case aura::ast::NodeTag::Begin:
                case aura::ast::NodeTag::Pair: {
                    for (std::size_t rev = node.children.size(); rev > 0; --rev) {
                        const auto child_id = node.child(rev - 1);
                        if (child_id != aura::ast::NULL_NODE)
                            work.push_back(ScanOp{OpKind::Visit, child_id, 0, {}});
                    }
                    break;
                }

                case aura::ast::NodeTag::Let:
                case aura::ast::NodeTag::LetRec: {
                    if (node.children.size() < 2 || node.sym_id == aura::ast::INVALID_SYM)
                        return false;
                    std::string bound_name(pool.resolve(node.sym_id));
                    if (bound_name.empty() || mutated_vars.contains(bound_name))
                        return false;
                    const std::size_t saved_len = lexical_stack.size();
                    const auto init_id = node.child(0);
                    const auto body_id = node.child(1);
                    if (node.tag == aura::ast::NodeTag::LetRec) {
                        work.push_back(
                            ScanOp{OpKind::PopScope, aura::ast::NULL_NODE, saved_len, {}});
                        work.push_back(ScanOp{OpKind::Visit, body_id, 0, {}});
                        work.push_back(ScanOp{OpKind::Visit, init_id, 0, {}});
                        work.push_back(ScanOp{OpKind::PushLex, aura::ast::NULL_NODE, 0,
                                              std::move(bound_name)});
                    } else {
                        // LIFO execution order: Visit(init) -> PushLex(bound_name) -> Visit(body)
                        // -> PopScope
                        work.push_back(
                            ScanOp{OpKind::PopScope, aura::ast::NULL_NODE, saved_len, {}});
                        work.push_back(ScanOp{OpKind::Visit, body_id, 0, {}});
                        work.push_back(ScanOp{OpKind::PushLex, aura::ast::NULL_NODE, 0,
                                              std::move(bound_name)});
                        work.push_back(ScanOp{OpKind::Visit, init_id, 0, {}});
                    }
                    break;
                }

                case aura::ast::NodeTag::Lambda: {
                    const std::size_t saved_len = lexical_stack.size();
                    work.push_back(ScanOp{OpKind::PopScope, aura::ast::NULL_NODE, saved_len, {}});
                    for (std::size_t rev = node.children.size(); rev > 0; --rev)
                        work.push_back(ScanOp{OpKind::Visit, node.child(rev - 1), 0, {}});
                    for (std::size_t pidx = 0; pidx < node.params.size(); ++pidx) {
                        const auto pname = pool.resolve(node.params[pidx]);
                        if (mutated_vars.contains(pname))
                            return false;
                        work.push_back(
                            ScanOp{OpKind::PushLex, aura::ast::NULL_NODE, 0, std::string(pname)});
                    }
                    break;
                }

                case aura::ast::NodeTag::Call: {
                    if (node.children.empty())
                        return false;
                    const auto callee_id = node.child(0);
                    if (callee_id == aura::ast::NULL_NODE || callee_id >= flat.size())
                        return false;
                    const auto callee = flat.get_core(callee_id);
                    if (callee.tag == aura::ast::NodeTag::Variable &&
                        callee.sym_id != aura::ast::INVALID_SYM) {
                        const std::string_view cname = pool.resolve(callee.sym_id);
                        if (cname.empty() || cname.back() == '!' || mutated_vars.contains(cname))
                            return false;
                        if (!is_pure_builtin_primitive(cname) && !pure_local_fns.contains(cname) &&
                            !in_lexical(cname)) {
                            return false;
                        }
                    } else if (callee.tag == aura::ast::NodeTag::Lambda) {
                        work.push_back(ScanOp{OpKind::Visit, callee_id, 0, {}});
                    } else {
                        return false;
                    }
                    for (std::size_t rev = node.children.size(); rev > 1; --rev)
                        work.push_back(ScanOp{OpKind::Visit, node.child(rev - 1), 0, {}});
                    break;
                }

                default:
                    return false;
            }
        }
        return true;
    }

    // Compute a dependency fingerprint over static (require "...") / (import "...") forms.
    std::uint64_t compute_static_deps_hash(const aura::ast::FlatAST& flat,
                                           const aura::ast::StringPool& pool,
                                           std::span<const aura::ast::NodeId> forms,
                                           const std::string& resolved_path) {
        std::uint64_t hash = 0x61020001ull;
        const auto mix = [&](std::string_view bytes) {
            for (const unsigned char byte : bytes) {
                hash ^= byte;
                hash *= ::aura::compiler::hash::kFnvPrime;
            }
        };
        const std::filesystem::path base_dir = std::filesystem::path(resolved_path).parent_path();
        for (const auto form_id : forms) {
            if (form_id == aura::ast::NULL_NODE || form_id >= flat.size())
                continue;
            const auto node = flat.get_core(form_id);
            if (node.tag != aura::ast::NodeTag::Call || node.children.size() < 2)
                continue;
            const auto callee = flat.get_core(node.child(0));
            if (callee.tag != aura::ast::NodeTag::Variable ||
                callee.sym_id == aura::ast::INVALID_SYM)
                continue;
            const std::string_view cname = pool.resolve(callee.sym_id);
            if (cname != "require" && cname != "import")
                continue;
            const auto arg = flat.get_core(node.child(1));
            if (arg.tag != aura::ast::NodeTag::LiteralString ||
                arg.sym_id == aura::ast::INVALID_SYM)
                continue;
            const std::string_view dep_spec = pool.resolve(arg.sym_id);
            mix(cname);
            mix(":");
            mix(dep_spec);
            std::error_code ec_val;
            const auto rel_path = base_dir / std::filesystem::path(dep_spec);
            if (std::filesystem::is_regular_file(rel_path, ec_val)) {
                const auto fsize = std::filesystem::file_size(rel_path, ec_val);
                const auto mtime = std::filesystem::last_write_time(rel_path, ec_val);
                if (!ec_val) {
                    const auto ticks = static_cast<std::uint64_t>(mtime.time_since_epoch().count());
                    hash ^= fsize * 0x9e3779b97f4a7c15ull;
                    hash ^= ticks;
                    hash *= ::aura::compiler::hash::kFnvPrime;
                }
            }
        }
        return hash;
    }

    std::uint64_t eval_hash_key_for_restore(const types::EvalValue& key,
                                            const LockedStringHeap& string_heap) noexcept {
        if (types::is_int(key))
            return static_cast<std::uint64_t>(types::as_int(key)) * 0x9e3779b97f4a7c15ull;
        if (types::is_string(key)) {
            const auto idx = types::as_string_idx(key);
            if (idx < string_heap.size())
                return ::aura::compiler::hash::fnv1a_bytes(string_heap.view_at(idx));
        }
        return 0x9e3779b97f4a7c15ull;
    }

} // namespace

bool Evaluator::serialize_pure_value_iterative(const types::EvalValue& root_val,
                                               pure_init::SerializedValue& out_val) const {
    struct SerTask {
        types::EvalValue val;
        pure_init::SerializedValue* target = nullptr;
        std::size_t depth = 0;
    };
    std::vector<SerTask> stack;
    stack.reserve(32);
    stack.push_back(SerTask{root_val, &out_val, 0});
    std::size_t node_count = 0;

    while (!stack.empty()) {
        const SerTask task = stack.back();
        stack.pop_back();
        if (task.target == nullptr || task.depth > kMaxPureValueDepth ||
            ++node_count > kMaxPureValueNodes) {
            return false;
        }
        const types::EvalValue val = task.val;
        if (types::is_void(val)) {
            task.target->data = pure_init::VoidVal{};
        } else if (types::is_unspecified(val)) {
            task.target->data = pure_init::NilVal{};
        } else if (types::is_bool(val)) {
            task.target->data = types::as_bool(val);
        } else if (types::is_int(val)) {
            task.target->data = types::as_int(val);
        } else if (types::is_float(val)) {
            task.target->data = types::as_float(val);
        } else if (types::is_string(val)) {
            const auto idx = types::as_string_idx(val);
            if (idx >= string_heap_.size())
                return false;
            task.target->data = pure_init::StringVal{string_at(idx)};
        } else if (types::is_symbol(val)) {
            const auto idx = types::as_symbol_idx(val);
            std::shared_lock lock(symbol_table_mtx_);
            if (idx >= symbol_table_.size())
                return false;
            task.target->data = pure_init::SymbolVal{symbol_table_[idx]};
        } else if (types::is_keyword(val)) {
            const auto idx = types::as_keyword_idx(val);
            std::scoped_lock lock(keyword_table_mtx_);
            if (idx >= keyword_table_.size())
                return false;
            task.target->data = pure_init::KeywordVal{keyword_table_[idx]};
        } else if (types::is_pair(val)) {
            // Walk proper list iteratively with Floyd cycle detection.
            std::vector<types::EvalValue> list_elems;
            types::EvalValue slow = val;
            types::EvalValue fast = val;
            bool is_proper = true;
            std::size_t steps = 0;
            while (types::is_pair(slow)) {
                if (++steps > kMaxPureValueNodes)
                    return false;
                const auto pidx = types::as_pair_idx(slow);
                if (pidx >= pairs_.size())
                    return false;
                list_elems.push_back(pairs_.load_car(PairSlotId::from_size(pidx)));
                slow = pairs_.load_cdr(PairSlotId::from_size(pidx));
                if (types::is_pair(fast)) {
                    const auto f1 = types::as_pair_idx(fast);
                    if (f1 >= pairs_.size())
                        return false;
                    fast = pairs_.load_cdr(PairSlotId::from_size(f1));
                    if (types::is_pair(fast)) {
                        const auto f2 = types::as_pair_idx(fast);
                        if (f2 >= pairs_.size())
                            return false;
                        fast = pairs_.load_cdr(PairSlotId::from_size(f2));
                    }
                    if (types::is_pair(slow) && types::is_pair(fast) && slow.val == fast.val)
                        return false; // cycle
                }
            }
            if (types::is_void(slow)) {
                pure_init::ListVal list_val;
                list_val.elements.resize(list_elems.size());
                task.target->data = std::move(list_val);
                auto& stored = std::get<pure_init::ListVal>(task.target->data).elements;
                for (std::size_t rev = list_elems.size(); rev > 0; --rev) {
                    stack.push_back(SerTask{list_elems[rev - 1], &stored[rev - 1], task.depth + 1});
                }
            } else {
                is_proper = false;
                const auto pidx = types::as_pair_idx(val);
                const auto car_v = pairs_.load_car(PairSlotId::from_size(pidx));
                const auto cdr_v = pairs_.load_cdr(PairSlotId::from_size(pidx));
                pure_init::PairVal pair_val;
                pair_val.car = std::make_unique<pure_init::SerializedValue>();
                pair_val.cdr = std::make_unique<pure_init::SerializedValue>();
                auto* car_ptr = pair_val.car.get();
                auto* cdr_ptr = pair_val.cdr.get();
                task.target->data = std::move(pair_val);
                stack.push_back(SerTask{cdr_v, cdr_ptr, task.depth + 1});
                stack.push_back(SerTask{car_v, car_ptr, task.depth + 1});
            }
            (void)is_proper;
        } else if (types::is_vector(val)) {
            const auto vidx = types::as_vector_idx(val);
            std::vector<types::EvalValue> elems_copy;
            {
                std::scoped_lock lock(alloc_storage_lock_);
                if (vidx >= vector_heap_.size())
                    return false;
                const auto& vec = vector_heap_[vidx];
                elems_copy.assign(vec.begin(), vec.end());
            }
            pure_init::VectorVal vec_val;
            vec_val.elements.resize(elems_copy.size());
            task.target->data = std::move(vec_val);
            auto& stored = std::get<pure_init::VectorVal>(task.target->data).elements;
            for (std::size_t rev = elems_copy.size(); rev > 0; --rev)
                stack.push_back(SerTask{elems_copy[rev - 1], &stored[rev - 1], task.depth + 1});
        } else if (types::is_hash(val)) {
            const auto hidx = types::as_hash_idx(val);
            std::vector<std::pair<types::EvalValue, types::EvalValue>> kv_copy;
            {
                std::scoped_lock hlock(aura_hash_registry_mutex());
                if (hidx >= g_hash_tables.size() || g_hash_tables[hidx] == nullptr)
                    return false;
                const FlatHashTable* table = g_hash_tables[hidx];
                const auto cap = table->capacity;
                const auto* meta = table->metadata();
                const auto* keys = table->keys();
                const auto* vals = table->values();
                kv_copy.reserve(static_cast<std::size_t>(table->size));
                for (std::uint64_t slot = 0; slot < cap; ++slot) {
                    if (meta[slot] == 0xFFu ||
                        meta[slot] == ::aura::compiler::hash::kTombstoneSlot) {
                        continue;
                    }
                    kv_copy.emplace_back(types::EvalValue{keys[slot]},
                                         types::EvalValue{vals[slot]});
                }
            }
            pure_init::HashVal hash_val;
            hash_val.keys.resize(kv_copy.size());
            hash_val.values.resize(kv_copy.size());
            task.target->data = std::move(hash_val);
            auto& stored = std::get<pure_init::HashVal>(task.target->data);
            for (std::size_t rev = kv_copy.size(); rev > 0; --rev) {
                stack.push_back(
                    SerTask{kv_copy[rev - 1].second, &stored.values[rev - 1], task.depth + 1});
                stack.push_back(
                    SerTask{kv_copy[rev - 1].first, &stored.keys[rev - 1], task.depth + 1});
            }
        } else {
            // Closures, errors, ports, fibers, opaque handles, cells are NOT snapshotted.
            return false;
        }
    }
    return true;
}

bool Evaluator::deserialize_pure_value_iterative(const pure_init::SerializedValue& root_val,
                                                 types::EvalValue& out_val) {
    struct Frame {
        const pure_init::SerializedValue* node = nullptr;
        bool expanded = false;
        std::size_t child_count = 0;
        std::size_t depth = 0;
    };
    std::vector<Frame> frames;
    frames.reserve(32);
    std::vector<types::EvalValue> results;
    results.reserve(32);
    frames.push_back(Frame{&root_val, false, 0, 0});

    while (!frames.empty()) {
        Frame frame = frames.back();
        frames.pop_back();
        if (frame.node == nullptr || frame.depth > kMaxPureValueDepth)
            return false;

        if (!frame.expanded) {
            const bool pushed = std::visit(
                [&](const auto& item) -> bool {
                    using ItemT = std::decay_t<decltype(item)>;
                    if constexpr (std::is_same_v<ItemT, pure_init::VoidVal>) {
                        results.push_back(types::make_void());
                        return true;
                    } else if constexpr (std::is_same_v<ItemT, pure_init::NilVal>) {
                        results.push_back(types::make_unspecified());
                        return true;
                    } else if constexpr (std::is_same_v<ItemT, bool>) {
                        results.push_back(types::make_bool(item));
                        return true;
                    } else if constexpr (std::is_same_v<ItemT, std::int64_t>) {
                        results.push_back(types::make_int_or_promote(item));
                        return true;
                    } else if constexpr (std::is_same_v<ItemT, double>) {
                        results.push_back(types::make_float(item));
                        return true;
                    } else if constexpr (std::is_same_v<ItemT, pure_init::StringVal>) {
                        const auto sidx = push_string_heap(item.value);
                        results.push_back(types::make_string(static_cast<std::uint64_t>(sidx)));
                        return true;
                    } else if constexpr (std::is_same_v<ItemT, pure_init::SymbolVal>) {
                        results.push_back(intern_symbol(item.value));
                        return true;
                    } else if constexpr (std::is_same_v<ItemT, pure_init::KeywordVal>) {
                        results.push_back(intern_keyword(item.value));
                        return true;
                    } else if constexpr (std::is_same_v<ItemT, pure_init::PairVal>) {
                        if (item.car == nullptr || item.cdr == nullptr)
                            return false;
                        frames.push_back(Frame{frame.node, true, 2, frame.depth});
                        frames.push_back(Frame{item.cdr.get(), false, 0, frame.depth + 1});
                        frames.push_back(Frame{item.car.get(), false, 0, frame.depth + 1});
                        return true;
                    } else if constexpr (std::is_same_v<ItemT, pure_init::ListVal>) {
                        if (item.elements.empty()) {
                            results.push_back(types::make_void());
                            return true;
                        }
                        frames.push_back(
                            Frame{frame.node, true, item.elements.size(), frame.depth});
                        for (auto rit = item.elements.rbegin(); rit != item.elements.rend(); ++rit)
                            frames.push_back(Frame{&(*rit), false, 0, frame.depth + 1});
                        return true;
                    } else if constexpr (std::is_same_v<ItemT, pure_init::VectorVal>) {
                        frames.push_back(
                            Frame{frame.node, true, item.elements.size(), frame.depth});
                        for (auto rit = item.elements.rbegin(); rit != item.elements.rend(); ++rit)
                            frames.push_back(Frame{&(*rit), false, 0, frame.depth + 1});
                        return true;
                    } else if constexpr (std::is_same_v<ItemT, pure_init::HashVal>) {
                        if (item.keys.size() != item.values.size())
                            return false;
                        frames.push_back(
                            Frame{frame.node, true, item.keys.size() * 2, frame.depth});
                        for (std::size_t rev = item.keys.size(); rev > 0; --rev) {
                            frames.push_back(
                                Frame{&item.values[rev - 1], false, 0, frame.depth + 1});
                            frames.push_back(Frame{&item.keys[rev - 1], false, 0, frame.depth + 1});
                        }
                        return true;
                    }
                },
                frame.node->data);
            if (!pushed)
                return false;
            continue;
        }

        // Assemble container from the top frame.child_count values on results.
        if (results.size() < frame.child_count)
            return false;
        const std::size_t base = results.size() - frame.child_count;
        const bool built = std::visit(
            [&](const auto& item) -> bool {
                using ItemT = std::decay_t<decltype(item)>;
                if constexpr (std::is_same_v<ItemT, pure_init::PairVal>) {
                    const auto car_v = results[base];
                    const auto cdr_v = results[base + 1];
                    results.resize(base);
                    const auto pidx = mint_pair(car_v, cdr_v, /*check_quota=*/false);
                    results.push_back(types::make_pair(pidx));
                    return true;
                } else if constexpr (std::is_same_v<ItemT, pure_init::ListVal>) {
                    const auto span = std::span<const types::EvalValue>(results).subspan(base);
                    auto head = mint_pair_run(span, types::make_void(), /*check_quota=*/false);
                    results.resize(base);
                    if (!head)
                        return false;
                    results.push_back(*head);
                    return true;
                } else if constexpr (std::is_same_v<ItemT, pure_init::VectorVal>) {
                    std::vector<types::EvalValue> elems(
                        results.begin() + static_cast<std::ptrdiff_t>(base), results.end());
                    results.resize(base);
                    const auto vidx = mint_vector(std::move(elems), /*check_quota=*/false);
                    results.push_back(types::make_vector(vidx));
                    return true;
                } else if constexpr (std::is_same_v<ItemT, pure_init::HashVal>) {
                    const std::size_t entry_count = frame.child_count / 2;
                    std::uint64_t cap = 8;
                    while (cap < static_cast<std::uint64_t>(entry_count) * 2ull)
                        cap *= 2ull;
                    // Allocate a fresh process-private FlatHashTable copy.
                    auto* table = FlatHashTable::create(cap);
                    if (table == nullptr)
                        return false;
                    auto* meta = table->metadata();
                    auto* keys = table->keys();
                    auto* vals = table->values();
                    for (std::size_t idx = 0; idx < entry_count; ++idx) {
                        const auto key_v = results[base + (idx * 2)];
                        const auto val_v = results[base + (idx * 2) + 1];
                        const auto kh = eval_hash_key_for_restore(key_v, string_heap_);
                        const auto fp = ::aura::compiler::hash::fingerprint(kh);
                        bool placed = false;
                        for (std::uint64_t probe = 0; probe < cap; ++probe) {
                            const auto slot = ((kh >> 1u) + probe) & (cap - 1u);
                            if (meta[slot] == 0xFFu) {
                                meta[slot] = fp;
                                keys[slot] = key_v.val;
                                vals[slot] = val_v.val;
                                table->size++;
                                placed = true;
                                break;
                            }
                        }
                        if (!placed) {
                            FlatHashTable::destroy(table);
                            return false;
                        }
                    }
                    results.resize(base);
                    std::scoped_lock lock(hash_tables_mutex(), alloc_storage_lock_);
                    const auto hidx = mint_hash_table(table);
                    results.push_back(types::make_hash(hidx));
                    return true;
                } else {
                    return false;
                }
            },
            frame.node->data);
        if (!built)
            return false;
    }

    if (results.size() != 1)
        return false;
    out_val = results.front();
    return true;
}

EvalResult Evaluator::eval_module_body_with_pure_init(aura::ast::FlatAST& flat,
                                                      aura::ast::StringPool& pool,
                                                      aura::ast::NodeId expanded, Env& mod_env,
                                                      const std::string& resolved_path,
                                                      const std::string& content) {
    if (!pure_init::enabled() || expanded == aura::ast::NULL_NODE || expanded >= flat.size()) {
        return eval_flat(flat, pool, expanded, mod_env);
    }

    const auto root_view = flat.get_core(expanded);
    if (root_view.tag != aura::ast::NodeTag::Begin || root_view.children.empty()) {
        return eval_flat(flat, pool, expanded, mod_env);
    }

    const std::size_t form_count = root_view.children.size();
    std::vector<aura::ast::NodeId> forms;
    forms.reserve(form_count);
    for (std::size_t idx = 0; idx < form_count; ++idx)
        forms.push_back(root_view.child(idx));

    // 1. Conservative static purity analysis over the module's top-level forms.
    StringSet mutated_vars;
    collect_mutated_vars_iterative(flat, pool, expanded, mutated_vars);

    StringSet pure_local_fns;
    StringSet pure_local_vars;
    StringSet seen_defines;
    std::vector<bool> is_pure_define(form_count, false);
    std::vector<std::string> define_names(form_count);
    std::vector<aura::ast::SymId> define_sym_ids(form_count, aura::ast::INVALID_SYM);
    std::size_t pure_count = 0;

    for (std::size_t idx = 0; idx < form_count; ++idx) {
        const auto fid = forms[idx];
        if (fid == aura::ast::NULL_NODE || fid >= flat.size() || flat.is_free_slot(fid))
            continue;
        const auto node = flat.get_core(fid);
        if (node.tag != aura::ast::NodeTag::Define || node.sym_id == aura::ast::INVALID_SYM ||
            node.children.empty()) {
            continue;
        }
        const std::string name(pool.resolve(node.sym_id));
        if (name.empty())
            continue;
        const bool first_def = seen_defines.insert(name).second;
        const auto rhs_id = node.child(0);
        if (rhs_id == aura::ast::NULL_NODE || rhs_id >= flat.size())
            continue;
        const auto rhs_node = flat.get_core(rhs_id);
        if (rhs_node.tag == aura::ast::NodeTag::Lambda) {
            if (first_def && !mutated_vars.contains(name)) {
                StringSet self_lex;
                self_lex.insert(name);
                if (is_pure_expr_full(flat, pool, rhs_id, pure_local_vars, pure_local_fns,
                                      mutated_vars, self_lex)) {
                    pure_local_fns.insert(name);
                }
            }
            continue;
        }
        if (!first_def || mutated_vars.contains(name) ||
            rhs_node.tag == aura::ast::NodeTag::Linear) {
            continue;
        }
        const StringSet empty_lex;
        if (is_pure_expr_full(flat, pool, rhs_id, pure_local_vars, pure_local_fns, mutated_vars,
                              empty_lex)) {
            is_pure_define[idx] = true;
            define_names[idx] = name;
            define_sym_ids[idx] = node.sym_id;
            pure_local_vars.insert(name);
            ++pure_count;
        }
    }

    if (pure_count == 0) {
        return eval_flat(flat, pool, expanded, mod_env);
    }

    // Issue #6102 compatibility: whole-Begin evaluation pre-binds every
    // top-level define before running bodies, so closures defined before a
    // later helper still capture a live cell. The per-form snapshot path must
    // preserve that invariant; otherwise exported closures lose later
    // private helpers when apply_module_export_filter trims the module env.
    std::unordered_set<std::string> prebound_names;
    for (std::size_t idx = 0; idx < form_count; ++idx) {
        const auto fid = forms[idx];
        if (fid == aura::ast::NULL_NODE || fid >= flat.size() || flat.is_free_slot(fid))
            continue;
        const auto node = flat.get_core(fid);
        if (node.tag != aura::ast::NodeTag::Define || node.sym_id == aura::ast::INVALID_SYM)
            continue;
        const std::string name(pool.resolve(node.sym_id));
        if (name.empty() || !prebound_names.insert(name).second)
            continue;
        const auto rhs_id = node.child(0);
        if (rhs_id != aura::ast::NULL_NODE && rhs_id < flat.size() && !flat.is_free_slot(rhs_id)) {
            const auto rhs_node = flat.get_core(rhs_id);
            if (rhs_node.tag == aura::ast::NodeTag::Variable &&
                pool.resolve(rhs_node.sym_id) == name)
                continue; // `(define name name)` aliases a parent primitive/export
        }
        if (mod_env.lookup_binding(name))
            continue;
        const auto cell_idx = alloc_cell(types::make_void());
        note_cell_nil_assigned(cell_idx);
        auto bind_guard = mod_env.lock_bindings_exclusive();
        mod_env.set_pool(&pool);
        mod_env.bind_symid(node.sym_id, types::make_cell(cell_idx));
    }

    // 2. Lookup content-addressed pure-init snapshot on disk.
    pure_init::KeyInputs key_inputs;
    key_inputs.module_path = resolved_path;
    key_inputs.source_hash = pure_init::hash_bytes(content);
    key_inputs.deps_hash = compute_static_deps_hash(flat, pool, forms, resolved_path);
    key_inputs.config_bits = pure_init::current_config_bits();

    std::vector<pure_init::SnapshotEntry> cached_entries;
    bool snapshot_hit = pure_init::global_snapshot_cache().lookup(key_inputs, cached_entries);
    std::unordered_map<std::size_t, const pure_init::SnapshotEntry*> hit_by_form;
    if (snapshot_hit) {
        hit_by_form.reserve(cached_entries.size());
        for (const auto& entry : cached_entries) {
            if (entry.form_index >= form_count || !is_pure_define[entry.form_index] ||
                define_names[entry.form_index] != entry.name) {
                snapshot_hit = false;
                hit_by_form.clear();
                break;
            }
            hit_by_form.emplace(entry.form_index, &entry);
        }
    }

    // 3. Evaluate top-level forms in exact source order, skipping pure defines that hit snapshot.
    types::EvalValue last_val = types::make_void();
    std::vector<pure_init::SnapshotEntry> recorded_entries;
    if (!snapshot_hit)
        recorded_entries.reserve(pure_count);

    for (std::size_t idx = 0; idx < form_count; ++idx) {
        if (snapshot_hit) {
            if (const auto hit_it = hit_by_form.find(idx); hit_it != hit_by_form.end()) {
                types::EvalValue restored;
                if (deserialize_pure_value_iterative(hit_it->second->value, restored)) {
                    const auto existing = mod_env.lookup_binding(define_names[idx]);
                    if (existing && types::is_cell(*existing)) {
                        const auto cell_idx = types::as_cell_id(*existing);
                        store_cell_value(cell_idx, restored);
                        if (types::is_void(restored))
                            note_cell_nil_assigned(cell_idx);
                    } else {
                        const auto cell_idx = alloc_cell(restored);
                        if (types::is_void(restored))
                            note_cell_nil_assigned(cell_idx);
                        auto bind_guard = mod_env.lock_bindings_exclusive();
                        mod_env.set_pool(&pool);
                        if (define_sym_ids[idx] != aura::ast::INVALID_SYM)
                            mod_env.bind_symid(define_sym_ids[idx], types::make_cell(cell_idx));
                        else
                            mod_env.bind(define_names[idx], types::make_cell(cell_idx));
                    }
                    last_val = restored;
                    continue;
                }
            }
        }

        auto step_res = eval_flat(flat, pool, forms[idx], mod_env);
        if (!step_res)
            return step_res;
        if (types::is_error(*step_res) && !types::is_string(*step_res))
            return step_res;
        last_val = *step_res;

        if (!snapshot_hit && is_pure_define[idx]) {
            pure_init::SnapshotEntry entry;
            entry.form_index = static_cast<std::uint32_t>(idx);
            entry.name = define_names[idx];
            if (serialize_pure_value_iterative(*step_res, entry.value))
                recorded_entries.push_back(std::move(entry));
        }
    }

    if (!snapshot_hit && !recorded_entries.empty()) {
        (void)pure_init::global_snapshot_cache().store(key_inputs, recorded_entries);
    }
    return last_val;
}

} // namespace aura::compiler
