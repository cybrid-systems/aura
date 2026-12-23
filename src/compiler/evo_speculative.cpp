#include "core/scale_constants.hh"
// evo_speculative.cpp - Issue #6108 (I10): Agent/EDSL evolution canonical AST
// diff fingerprinting, content-addressed semantic memoization (#5621),
// speculative parallel precompilation via offload:* (#6028 cancellation),
// short-lived candidate routing via #6106 TierBanditRouter, and 100% ROLLBACK
// reclamation (#6034 + RequestArena).
#include "compiler/evo_speculative.hh"

#include "compiler/dual_version_table.hh"
#include "compiler/module_fingerprint.hh"
#include "compiler/tier_bandit.hh"
#include "offload/offload_pool.h"

#include <algorithm>
#include <ranges>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <memory>
#include <mutex>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace aura::compiler::evo_spec {

namespace {

    struct Token {
        enum class Kind : std::uint8_t { LParen, RParen, Atom, String };
        Kind kind = Kind::Atom;
        std::string text;
        std::size_t start_pos = 0;
        std::size_t end_pos = 0;
    };

    struct SExprNode {
        bool is_list = false;
        bool is_string = false;
        std::string atom;
        std::vector<SExprNode> children;
        std::size_t start_pos = 0;
        std::size_t end_pos = 0;
    };

    bool is_ws(char chr) noexcept {
        return chr == ' ' || chr == '\t' || chr == '\r' || chr == '\n';
    }

    bool is_delim(char chr) noexcept {
        return is_ws(chr) || chr == '(' || chr == ')' || chr == '[' || chr == ']' || chr == ';' ||
               chr == '"';
    }

    std::atomic<std::uint64_t> g_worldline_revision_counter{1};

    [[nodiscard]] std::uint64_t next_worldline_revision_tag() noexcept {
        return g_worldline_revision_counter.fetch_add(1, std::memory_order_relaxed);
    }

    // Fast linear splitter for top-level S-expression source slices, matching
    // tokenize_sexpr + parse_top_level [start_pos, end_pos) boundaries without
    // allocating AST nodes for unchanged definitions.
    [[nodiscard]] std::vector<std::string_view> split_top_level_raw_forms(std::string_view source) {
        std::vector<std::string_view> forms;
        const std::size_t len = source.size();
        std::size_t idx = 0;
        while (idx < len) {
            const char chr = source.at(idx);
            if (is_ws(chr)) {
                ++idx;
                continue;
            }
            if (chr == ';') {
                while (idx < len && source.at(idx) != '\n')
                    ++idx;
                continue;
            }
            if (chr == '(' || chr == '[') {
                const std::size_t start = idx;
                std::size_t depth = 1;
                ++idx;
                while (idx < len && depth > 0) {
                    const char cur = source.at(idx);
                    if (cur == ';') {
                        while (idx < len && source.at(idx) != '\n')
                            ++idx;
                        continue;
                    }
                    if (cur == '"') {
                        ++idx;
                        bool escaped = false;
                        while (idx < len) {
                            const char sch = source.at(idx);
                            ++idx;
                            if (escaped) {
                                escaped = false;
                            } else if (sch == '\\') {
                                escaped = true;
                            } else if (sch == '"') {
                                break;
                            }
                        }
                        continue;
                    }
                    if (cur == '(' || cur == '[') {
                        ++depth;
                    } else if (cur == ')' || cur == ']') {
                        --depth;
                    }
                    ++idx;
                }
                if (depth == 0)
                    forms.push_back(source.substr(start, idx - start));
                continue;
            }
            if (chr == ')' || chr == ']') {
                ++idx;
                continue;
            }
            if (chr == '"') {
                const std::size_t start = idx;
                ++idx;
                bool escaped = false;
                while (idx < len) {
                    const char cur = source.at(idx);
                    ++idx;
                    if (escaped) {
                        escaped = false;
                    } else if (cur == '\\') {
                        escaped = true;
                    } else if (cur == '"') {
                        break;
                    }
                }
                forms.push_back(source.substr(start, idx - start));
                continue;
            }
            const std::size_t start = idx;
            while (idx < len && !is_delim(source.at(idx)))
                ++idx;
            forms.push_back(source.substr(start, idx - start));
        }
        return forms;
    }

    [[nodiscard]] std::uint64_t
    combine_dep_interface_hashes(std::vector<std::uint64_t>& hashes) noexcept {
        std::sort(hashes.begin(), hashes.end());
        std::uint64_t combined = fingerprint::kFnvOffsetBasis;
        for (const std::uint64_t entry : hashes)
            fingerprint::mix_u64(combined, entry);
        return combined;
    }

    std::vector<Token> tokenize_sexpr(std::string_view source) {
        std::vector<Token> tokens;
        const std::size_t len = source.size();
        std::size_t idx = 0;
        while (idx < len) {
            const char chr = source.at(idx);
            if (is_ws(chr)) {
                ++idx;
                continue;
            }
            if (chr == ';') {
                while (idx < len && source.at(idx) != '\n')
                    ++idx;
                continue;
            }
            if (chr == '(' || chr == '[') {
                tokens.push_back(Token{Token::Kind::LParen, "(", idx, idx + 1});
                ++idx;
                continue;
            }
            if (chr == ')' || chr == ']') {
                tokens.push_back(Token{Token::Kind::RParen, ")", idx, idx + 1});
                ++idx;
                continue;
            }
            if (chr == '"') {
                const std::size_t begin_pos = idx;
                std::string lit;
                lit.push_back(chr);
                ++idx;
                bool escaped = false;
                while (idx < len) {
                    const char cur = source.at(idx);
                    lit.push_back(cur);
                    ++idx;
                    if (escaped) {
                        escaped = false;
                    } else if (cur == '\\') {
                        escaped = true;
                    } else if (cur == '"') {
                        break;
                    }
                }
                tokens.push_back(Token{Token::Kind::String, std::move(lit), begin_pos, idx});
                continue;
            }
            const std::size_t begin_pos = idx;
            while (idx < len && !is_delim(source.at(idx)))
                ++idx;
            tokens.push_back(Token{Token::Kind::Atom,
                                   std::string(source.substr(begin_pos, idx - begin_pos)),
                                   begin_pos, idx});
        }
        return tokens;
    }

    std::vector<SExprNode> parse_top_level(std::string_view source) {
        const auto tokens = tokenize_sexpr(source);
        std::vector<SExprNode> roots;
        std::vector<SExprNode> stack;
        for (const auto& tok : tokens) {
            if (tok.kind == Token::Kind::LParen) {
                SExprNode node;
                node.is_list = true;
                node.start_pos = tok.start_pos;
                node.end_pos = tok.end_pos;
                stack.push_back(std::move(node));
                continue;
            }
            if (tok.kind == Token::Kind::RParen) {
                if (stack.empty())
                    continue;
                SExprNode finished = std::move(stack.back());
                stack.pop_back();
                finished.end_pos = tok.end_pos;
                if (stack.empty())
                    roots.push_back(std::move(finished));
                else
                    stack.back().children.push_back(std::move(finished));
                continue;
            }
            SExprNode leaf;
            leaf.is_list = false;
            leaf.is_string = (tok.kind == Token::Kind::String);
            leaf.atom = tok.text;
            leaf.start_pos = tok.start_pos;
            leaf.end_pos = tok.end_pos;
            if (stack.empty())
                roots.push_back(std::move(leaf));
            else
                stack.back().children.push_back(std::move(leaf));
        }
        while (!stack.empty()) {
            SExprNode unfinished = std::move(stack.back());
            stack.pop_back();
            if (!unfinished.children.empty())
                unfinished.end_pos = unfinished.children.back().end_pos;
            if (stack.empty())
                roots.push_back(std::move(unfinished));
            else
                stack.back().children.push_back(std::move(unfinished));
        }
        return roots;
    }

    class AlphaState {
    public:
        void push_scope() { scopes_.emplace_back(); }

        void pop_scope() {
            if (!scopes_.empty())
                scopes_.pop_back();
        }

        void begin_deferred_scope() { pending_scopes_.emplace_back(); }

        void commit_deferred_scope() {
            if (pending_scopes_.empty())
                return;
            scopes_.push_back(std::move(pending_scopes_.back()));
            pending_scopes_.pop_back();
        }

        void merge_deferred_into_top() {
            if (pending_scopes_.empty() || scopes_.empty())
                return;
            for (auto& [key, alias] : pending_scopes_.back())
                scopes_.back()[key] = std::move(alias);
            pending_scopes_.pop_back();
        }

        std::string bind_local(const std::string& orig) {
            if (orig.empty() || orig.starts_with(':') || orig.ends_with(':') || orig == ".")
                return orig;
            const std::string alias = "$" + std::to_string(next_id_++);
            if (!scopes_.empty())
                scopes_.back()[orig] = alias;
            return alias;
        }

        std::string bind_deferred_local(const std::string& orig) {
            if (orig.empty() || orig.starts_with(':') || orig.ends_with(':') || orig == ".")
                return orig;
            const std::string alias = "$" + std::to_string(next_id_++);
            if (!pending_scopes_.empty())
                pending_scopes_.back()[orig] = alias;
            return alias;
        }

        [[nodiscard]] std::string resolve(const std::string& name) const {
            for (const auto& scope : std::views::reverse(scopes_)) {
                if (const auto found = scope.find(name); found != scope.end())
                    return found->second;
            }
            return name;
        }

    private:
        std::vector<std::unordered_map<std::string, std::string>> scopes_;
        std::vector<std::unordered_map<std::string, std::string>> pending_scopes_;
        std::uint32_t next_id_ = 0;
    };

    enum class EmitOpKind : std::uint8_t {
        Node,
        Text,
        PushScope,
        PopScope,
        BeginDeferred,
        CommitDeferred,
        MergeDeferred,
        BindLocalEmit,
        BindLocalSilent,
        BindDeferredEmit,
        ResolveEmit,
    };

    struct EmitOp {
        EmitOpKind kind = EmitOpKind::Text;
        const SExprNode* node = nullptr;
        std::string text;
    };

    void emit_canonical(const SExprNode& root, AlphaState& state, std::string& out) {
        std::vector<EmitOp> stack;
        stack.push_back(EmitOp{EmitOpKind::Node, &root, {}});

        const auto push_reversed = [&](std::vector<EmitOp>& ops) {
            for (auto& item : std::views::reverse(ops))
                stack.push_back(std::move(item));
        };

        while (!stack.empty()) {
            const EmitOp cur = std::move(stack.back());
            stack.pop_back();

            switch (cur.kind) {
                case EmitOpKind::Text:
                    out.append(cur.text);
                    continue;
                case EmitOpKind::PushScope:
                    state.push_scope();
                    continue;
                case EmitOpKind::PopScope:
                    state.pop_scope();
                    continue;
                case EmitOpKind::BeginDeferred:
                    state.begin_deferred_scope();
                    continue;
                case EmitOpKind::CommitDeferred:
                    state.commit_deferred_scope();
                    continue;
                case EmitOpKind::MergeDeferred:
                    state.merge_deferred_into_top();
                    continue;
                case EmitOpKind::BindLocalEmit:
                    out.append(state.bind_local(cur.text));
                    continue;
                case EmitOpKind::BindLocalSilent:
                    (void)state.bind_local(cur.text);
                    continue;
                case EmitOpKind::BindDeferredEmit:
                    out.append(state.bind_deferred_local(cur.text));
                    continue;
                case EmitOpKind::ResolveEmit:
                    out.append(state.resolve(cur.text));
                    continue;
                case EmitOpKind::Node:
                    break;
            }

            const SExprNode& node = *cur.node;
            if (!node.is_list) {
                if (node.is_string)
                    out.append(node.atom);
                else
                    out.append(state.resolve(node.atom));
                continue;
            }
            if (node.children.empty()) {
                out.append("()");
                continue;
            }

            const auto& head = node.children.at(0);
            const std::string_view head_name = (!head.is_list && !head.is_string)
                                                   ? std::string_view(head.atom)
                                                   : std::string_view{};
            std::vector<EmitOp> seq;

            // (lambda (p1 p2 ...) body...)
            if (head_name == "lambda" && node.children.size() >= 3 && node.children.at(1).is_list) {
                seq.push_back(EmitOp{EmitOpKind::Text, nullptr, "(lambda ("});
                seq.push_back(EmitOp{EmitOpKind::PushScope, nullptr, {}});
                const auto& params = node.children.at(1).children;
                for (std::size_t idx = 0; idx < params.size(); ++idx) {
                    if (idx > 0)
                        seq.push_back(EmitOp{EmitOpKind::Text, nullptr, " "});
                    const auto& param = params.at(idx);
                    if (!param.is_list && !param.is_string)
                        seq.push_back(EmitOp{EmitOpKind::BindLocalEmit, nullptr, param.atom});
                    else
                        seq.push_back(EmitOp{EmitOpKind::Node, &param, {}});
                }
                seq.push_back(EmitOp{EmitOpKind::Text, nullptr, ")"});
                for (std::size_t idx = 2; idx < node.children.size(); ++idx) {
                    seq.push_back(EmitOp{EmitOpKind::Text, nullptr, " "});
                    seq.push_back(EmitOp{EmitOpKind::Node, &node.children.at(idx), {}});
                }
                seq.push_back(EmitOp{EmitOpKind::PopScope, nullptr, {}});
                seq.push_back(EmitOp{EmitOpKind::Text, nullptr, ")"});
                push_reversed(seq);
                continue;
            }

            // (define (fn p1 p2 ...) body...)
            if (head_name == "define" && node.children.size() >= 3 && node.children.at(1).is_list &&
                !node.children.at(1).children.empty()) {
                seq.push_back(EmitOp{EmitOpKind::Text, nullptr, "(define ("});
                const auto& sig = node.children.at(1).children;
                seq.push_back(EmitOp{EmitOpKind::Node, &sig.at(0), {}});
                seq.push_back(EmitOp{EmitOpKind::PushScope, nullptr, {}});
                for (std::size_t idx = 1; idx < sig.size(); ++idx) {
                    seq.push_back(EmitOp{EmitOpKind::Text, nullptr, " "});
                    const auto& param = sig.at(idx);
                    if (!param.is_list && !param.is_string)
                        seq.push_back(EmitOp{EmitOpKind::BindLocalEmit, nullptr, param.atom});
                    else
                        seq.push_back(EmitOp{EmitOpKind::Node, &param, {}});
                }
                seq.push_back(EmitOp{EmitOpKind::Text, nullptr, ")"});
                for (std::size_t idx = 2; idx < node.children.size(); ++idx) {
                    seq.push_back(EmitOp{EmitOpKind::Text, nullptr, " "});
                    seq.push_back(EmitOp{EmitOpKind::Node, &node.children.at(idx), {}});
                }
                seq.push_back(EmitOp{EmitOpKind::PopScope, nullptr, {}});
                seq.push_back(EmitOp{EmitOpKind::Text, nullptr, ")"});
                push_reversed(seq);
                continue;
            }

            // (let ((x e1) (y e2)) body...) / let* / letrec
            if ((head_name == "let" || head_name == "let*" || head_name == "letrec") &&
                node.children.size() >= 3) {
                std::size_t bind_idx = 1;
                std::string named_loop;
                if (!node.children.at(1).is_list && !node.children.at(1).is_string &&
                    node.children.size() >= 4 && node.children.at(2).is_list) {
                    named_loop = node.children.at(1).atom;
                    bind_idx = 2;
                }
                if (node.children.at(bind_idx).is_list) {
                    seq.push_back(EmitOp{EmitOpKind::Text, nullptr, "(" + std::string(head_name)});
                    if (!named_loop.empty()) {
                        seq.push_back(EmitOp{EmitOpKind::PushScope, nullptr, {}});
                        seq.push_back(EmitOp{EmitOpKind::Text, nullptr, " "});
                        seq.push_back(EmitOp{EmitOpKind::BindLocalEmit, nullptr, named_loop});
                    }
                    const auto& bindings = node.children.at(bind_idx).children;
                    if (head_name == "let") {
                        seq.push_back(EmitOp{EmitOpKind::BeginDeferred, nullptr, {}});
                        seq.push_back(EmitOp{EmitOpKind::Text, nullptr, " ("});
                        for (std::size_t idx = 0; idx < bindings.size(); ++idx) {
                            if (idx > 0)
                                seq.push_back(EmitOp{EmitOpKind::Text, nullptr, " "});
                            const auto& pair_node = bindings.at(idx);
                            if (pair_node.is_list && !pair_node.children.empty() &&
                                !pair_node.children.at(0).is_list) {
                                seq.push_back(EmitOp{EmitOpKind::Text, nullptr, "("});
                                seq.push_back(EmitOp{EmitOpKind::BindDeferredEmit, nullptr,
                                                     pair_node.children.at(0).atom});
                                seq.push_back(EmitOp{EmitOpKind::Text, nullptr, " "});
                                if (pair_node.children.size() >= 2)
                                    seq.push_back(
                                        EmitOp{EmitOpKind::Node, &pair_node.children.at(1), {}});
                                seq.push_back(EmitOp{EmitOpKind::Text, nullptr, ")"});
                            } else {
                                seq.push_back(EmitOp{EmitOpKind::Node, &pair_node, {}});
                            }
                        }
                        seq.push_back(EmitOp{EmitOpKind::Text, nullptr, ")"});
                        seq.push_back(EmitOp{EmitOpKind::CommitDeferred, nullptr, {}});
                    } else if (head_name == "letrec") {
                        seq.push_back(EmitOp{EmitOpKind::PushScope, nullptr, {}});
                        for (const auto& pair_node : bindings) {
                            if (pair_node.is_list && !pair_node.children.empty() &&
                                !pair_node.children.at(0).is_list) {
                                seq.push_back(EmitOp{EmitOpKind::BindLocalSilent, nullptr,
                                                     pair_node.children.at(0).atom});
                            }
                        }
                        seq.push_back(EmitOp{EmitOpKind::Text, nullptr, " ("});
                        for (std::size_t idx = 0; idx < bindings.size(); ++idx) {
                            if (idx > 0)
                                seq.push_back(EmitOp{EmitOpKind::Text, nullptr, " "});
                            const auto& pair_node = bindings.at(idx);
                            if (pair_node.is_list && pair_node.children.size() >= 2 &&
                                !pair_node.children.at(0).is_list) {
                                seq.push_back(EmitOp{EmitOpKind::Text, nullptr, "("});
                                seq.push_back(EmitOp{EmitOpKind::ResolveEmit, nullptr,
                                                     pair_node.children.at(0).atom});
                                seq.push_back(EmitOp{EmitOpKind::Text, nullptr, " "});
                                seq.push_back(
                                    EmitOp{EmitOpKind::Node, &pair_node.children.at(1), {}});
                                seq.push_back(EmitOp{EmitOpKind::Text, nullptr, ")"});
                            } else {
                                seq.push_back(EmitOp{EmitOpKind::Node, &pair_node, {}});
                            }
                        }
                        seq.push_back(EmitOp{EmitOpKind::Text, nullptr, ")"});
                    } else {
                        // let*
                        seq.push_back(EmitOp{EmitOpKind::PushScope, nullptr, {}});
                        seq.push_back(EmitOp{EmitOpKind::Text, nullptr, " ("});
                        for (std::size_t idx = 0; idx < bindings.size(); ++idx) {
                            if (idx > 0)
                                seq.push_back(EmitOp{EmitOpKind::Text, nullptr, " "});
                            const auto& pair_node = bindings.at(idx);
                            if (pair_node.is_list && pair_node.children.size() >= 2 &&
                                !pair_node.children.at(0).is_list) {
                                seq.push_back(EmitOp{EmitOpKind::BeginDeferred, nullptr, {}});
                                seq.push_back(EmitOp{EmitOpKind::Text, nullptr, "("});
                                seq.push_back(EmitOp{EmitOpKind::BindDeferredEmit, nullptr,
                                                     pair_node.children.at(0).atom});
                                seq.push_back(EmitOp{EmitOpKind::Text, nullptr, " "});
                                seq.push_back(
                                    EmitOp{EmitOpKind::Node, &pair_node.children.at(1), {}});
                                seq.push_back(EmitOp{EmitOpKind::Text, nullptr, ")"});
                                seq.push_back(EmitOp{EmitOpKind::MergeDeferred, nullptr, {}});
                            } else {
                                seq.push_back(EmitOp{EmitOpKind::Node, &pair_node, {}});
                            }
                        }
                        seq.push_back(EmitOp{EmitOpKind::Text, nullptr, ")"});
                    }
                    for (std::size_t idx = bind_idx + 1; idx < node.children.size(); ++idx) {
                        seq.push_back(EmitOp{EmitOpKind::Text, nullptr, " "});
                        seq.push_back(EmitOp{EmitOpKind::Node, &node.children.at(idx), {}});
                    }
                    seq.push_back(EmitOp{EmitOpKind::PopScope, nullptr, {}});
                    if (!named_loop.empty())
                        seq.push_back(EmitOp{EmitOpKind::PopScope, nullptr, {}});
                    seq.push_back(EmitOp{EmitOpKind::Text, nullptr, ")"});
                    push_reversed(seq);
                    continue;
                }
            }

            // Default list form
            seq.push_back(EmitOp{EmitOpKind::Text, nullptr, "("});
            for (std::size_t idx = 0; idx < node.children.size(); ++idx) {
                if (idx > 0)
                    seq.push_back(EmitOp{EmitOpKind::Text, nullptr, " "});
                seq.push_back(EmitOp{EmitOpKind::Node, &node.children.at(idx), {}});
            }
            seq.push_back(EmitOp{EmitOpKind::Text, nullptr, ")"});
            push_reversed(seq);
        }
    }

    bool atom_is_impure(std::string_view atom) noexcept {
        return atom == "set!" || atom == "display" || atom == "write" || atom == "newline" ||
               atom == "eval" || atom == "exec" || atom == "vector-set!" || atom == "hash-set!" ||
               atom == "channel-send!" || atom.starts_with("mutate:") || atom.starts_with("io:") ||
               atom.starts_with("file:") || atom.starts_with("tcp-") || atom.starts_with("http-");
    }

    struct NodeMetrics {
        std::uint32_t ir_ops = 0;
        std::uint32_t loop_depth = 0;
        bool is_pure = true;
    };

    NodeMetrics analyze_node_metrics(const SExprNode& root, std::string_view def_name) noexcept {
        NodeMetrics metrics;
        std::vector<const SExprNode*> worklist;
        worklist.push_back(&root);
        while (!worklist.empty()) {
            const SExprNode* cur = worklist.back();
            worklist.pop_back();
            ++metrics.ir_ops;
            if (!cur->is_list) {
                if (!cur->is_string && atom_is_impure(cur->atom))
                    metrics.is_pure = false;
                continue;
            }
            if (!cur->children.empty() && !cur->children.at(0).is_list &&
                !cur->children.at(0).is_string) {
                const std::string_view head = cur->children.at(0).atom;
                if (atom_is_impure(head))
                    metrics.is_pure = false;
                if (head == "while" || head == "for" || head == "do" || head == "loop" ||
                    head == "map" || head == "fold" || (!def_name.empty() && head == def_name)) {
                    metrics.loop_depth = std::min<std::uint32_t>(metrics.loop_depth + 1u, 8u);
                }
            }
            for (const auto& child : cur->children)
                worklist.push_back(&child);
        }
        return metrics;
    }

    std::uint64_t compute_interface_hash_for_node(const SExprNode& node,
                                                  std::string_view def_name) noexcept {
        std::uint64_t hash = fingerprint::kFnvOffsetBasis;
        fingerprint::mix_bytes(hash, def_name);
        if (node.is_list && node.children.size() >= 2) {
            const auto& target = node.children.at(1);
            if (target.is_list && !target.children.empty()) {
                fingerprint::mix_u64(hash, static_cast<std::uint64_t>(target.children.size() - 1));
            } else if (node.children.size() >= 3 && node.children.at(2).is_list &&
                       !node.children.at(2).children.empty() &&
                       node.children.at(2).children.at(0).atom == "lambda" &&
                       node.children.at(2).children.size() >= 2 &&
                       node.children.at(2).children.at(1).is_list) {
                fingerprint::mix_u64(hash, static_cast<std::uint64_t>(
                                               node.children.at(2).children.at(1).children.size()));
            } else {
                fingerprint::mix_u64(hash, 0u);
            }
        }
        return hash;
    }

    std::uint64_t
    compute_dep_interface_hash_units(const std::vector<DefinitionUnit>& units) noexcept {
        std::vector<std::uint64_t> hashes;
        hashes.reserve(units.size());
        for (const auto& unit : units) {
            std::uint64_t entry = fingerprint::kFnvOffsetBasis;
            fingerprint::mix_bytes(entry, unit.name);
            fingerprint::mix_u64(entry, unit.interface_hash);
            hashes.push_back(entry);
        }
        std::sort(hashes.begin(), hashes.end());
        std::uint64_t combined = fingerprint::kFnvOffsetBasis;
        for (const std::uint64_t entry : hashes)
            fingerprint::mix_u64(combined, entry);
        return combined;
    }

    constexpr std::array<std::string_view, kBuiltinPresetCount> kBuiltinPresetSources = {
        "(define (preset-01 x) (+ x 1))",
        "(define (preset-02 x) (* x 2))",
        "(define (preset-03 x y) (+ x y))",
        "(define (preset-04 x y) (- x y))",
        "(define (preset-05 x y) (* x y))",
        "(define (preset-06 x) (if (< x 0) (- 0 x) x))",
        "(define (preset-07 x y) (if (> x y) x y))",
        "(define (preset-08 x y) (if (< x y) x y))",
        "(define (preset-09 x lo hi) (if (< x lo) lo (if (> x hi) hi x)))",
        "(define (preset-10 x) (* x x))",
        "(define (preset-11 x) (* x (* x x)))",
        "(define (preset-12 a b c) (+ (* a b) c))",
        "(define (preset-13 x) (let ((t (+ x 1))) (* t t)))",
        "(define (preset-14 x y) (let ((s (+ x y))) (* s 2)))",
        "(define (preset-15 n) (if (= n 0) 1 (* n (preset-15 (- n 1)))))",
        "(define (preset-16 n acc) (if (= n 0) acc (preset-16 (- n 1) (+ acc n))))",
        "(define (preset-17 a b) (+ (* a a) (* b b)))",
        "(define (preset-18 x w) (* x w))",
        "(define (preset-19 x b) (+ x b))",
        "(define (preset-20 x w b) (+ (* x w) b))",
        "(define (preset-21 x) (if (> x 0) x 0))",
        "(define (preset-22 x a) (if (> x 0) x (* a x)))",
        "(define (preset-23 a b t) (+ (* a (- 1 t)) (* b t)))",
        "(define (preset-24 x s) (if (= s 0) 0 (/ x s)))",
        "(define (preset-25 x y z) (+ x (+ y z)))",
        "(define (preset-26 x y z) (* x (* y z)))",
        "(define (preset-27 x) (- 1 x))",
        "(define (preset-28 x y) (let ((d (- x y))) (* d d)))",
        "(define (preset-29 x y w) (* w (- x y)))",
    };

} // namespace

bool speculative_enabled() noexcept {
    const char* raw = std::getenv("AURA_EVO_SPECULATIVE");
    if (raw == nullptr)
        return true;
    const std::string_view value(raw);
    if (value.empty())
        return true;
    return value != "0" && value != "false" && value != "off";
}

std::string canonicalize_sexpr(std::string_view source) {
    const auto roots = parse_top_level(source);
    std::string out;
    out.reserve(source.size());
    for (std::size_t idx = 0; idx < roots.size(); ++idx) {
        if (idx > 0)
            out.push_back('\n');
        AlphaState state;
        emit_canonical(roots.at(idx), state, out);
    }
    return out;
}

std::uint64_t canonical_ast_fingerprint(std::string_view source) {
    const std::string canonical = canonicalize_sexpr(source);
    std::uint64_t hash = fingerprint::kFnvOffsetBasis;
    fingerprint::mix_bytes(hash, canonical);
    return hash;
}

std::vector<DefinitionUnit> extract_definition_units(std::string_view source) {
    const auto roots = parse_top_level(source);
    std::vector<DefinitionUnit> units;
    units.reserve(roots.size());
    std::size_t anon_idx = 0;
    for (const auto& root : roots) {
        DefinitionUnit unit;
        if (root.start_pos < root.end_pos && root.end_pos <= source.size()) {
            unit.raw_source =
                std::string(source.substr(root.start_pos, root.end_pos - root.start_pos));
        }
        if (root.is_list && root.children.size() >= 2 && !root.children.at(0).is_list &&
            root.children.at(0).atom == "define") {
            const auto& target = root.children.at(1);
            if (target.is_list && !target.children.empty() && !target.children.at(0).is_list) {
                unit.name = target.children.at(0).atom;
            } else if (!target.is_list && !target.is_string) {
                unit.name = target.atom;
            }
        }
        if (unit.name.empty()) {
            unit.name = "__expr_" + std::to_string(anon_idx++);
        }

        AlphaState state;
        emit_canonical(root, state, unit.canonical_ast);
        unit.interface_hash = compute_interface_hash_for_node(root, unit.name);
        unit.body_fingerprint = fingerprint::kFnvOffsetBasis;
        fingerprint::mix_bytes(unit.body_fingerprint, unit.canonical_ast);
        const auto metrics = analyze_node_metrics(root, unit.name);
        unit.estimated_ir_ops = metrics.ir_ops;
        unit.loop_depth = metrics.loop_depth;
        unit.is_pure = metrics.is_pure;
        units.push_back(std::move(unit));
    }
    return units;
}

WorldlineDiff diff_worldlines(const WorldlineSnapshot& parent,
                              const std::vector<DefinitionUnit>& candidate_units) {
    WorldlineDiff diff;
    std::unordered_map<std::string_view, bool> seen_in_candidate;
    seen_in_candidate.reserve(candidate_units.size());
    for (const auto& unit : candidate_units) {
        seen_in_candidate.emplace(unit.name, true);
        const auto found = parent.definitions.find(unit.name);
        if (found != parent.definitions.end() &&
            found->second.unit.body_fingerprint == unit.body_fingerprint &&
            found->second.unit.interface_hash == unit.interface_hash) {
            diff.reused_names.push_back(unit.name);
        } else {
            diff.changed_units.push_back(unit);
        }
    }
    for (const auto& [name, artifact] : parent.definitions) {
        (void)artifact;
        if (!seen_in_candidate.contains(name))
            diff.removed_names.push_back(name);
    }
    return diff;
}

CompiledDefArtifact lower_definition_unit(const DefinitionUnit& unit, const LowerContext& ctx) {
    CompiledDefArtifact artifact;
    artifact.unit = unit;

    // Deterministic canonical IR lowering digest (endian-neutral, pure C++26).
    std::uint64_t ir_hash = fingerprint::kFnvOffsetBasis;
    fingerprint::mix_bytes(ir_hash, unit.canonical_ast);
    fingerprint::mix_u64(ir_hash, ctx.config_bits);
    fingerprint::mix_u64(ir_hash, unit.estimated_ir_ops);
    artifact.ir_digest = ir_hash;

    // Deterministic linear/type proof digest dependent on interface & deps.
    std::uint64_t proof_hash = fingerprint::kFnvOffsetBasis;
    fingerprint::mix_u64(proof_hash, unit.interface_hash);
    fingerprint::mix_u64(proof_hash, ctx.dep_interface_hash);
    fingerprint::mix_u64(proof_hash, ir_hash);
    artifact.type_proof_hash = proof_hash;

    // Deterministic semantic eval digest for pure definitions.
    std::uint64_t eval_hash = fingerprint::kFnvOffsetBasis;
    fingerprint::mix_u64(eval_hash, ir_hash);
    fingerprint::mix_u64(eval_hash, proof_hash);
    artifact.eval_digest = eval_hash;

    // Estimated candidate-owned temporary IR staging footprint.
    artifact.alloc_bytes = static_cast<std::uint64_t>(unit.canonical_ast.size()) * 8u +
                           static_cast<std::uint64_t>(unit.estimated_ir_ops) * 64u + 256u;
    return artifact;
}

SemanticMemoCache::SemanticMemoCache(std::size_t max_entries)
    : max_entries_(std::max<std::size_t>(max_entries, ::aura::scale::kBits64)) {}

std::optional<MemoValue> SemanticMemoCache::lookup(const MemoKey& key) noexcept {
    std::scoped_lock const lock(mu_);
    const auto found = entries_.find(key);
    if (found == entries_.end()) {
        misses_.fetch_add(1, std::memory_order_relaxed);
        return std::nullopt;
    }
    hits_.fetch_add(1, std::memory_order_relaxed);
    return found->second;
}

void SemanticMemoCache::store(const MemoKey& key, const MemoValue& value) {
    // Strict purity invariant: never memoize computations with observable side effects.
    if (!value.pure_verified)
        return;
    std::scoped_lock const lock(mu_);
    if (entries_.size() >= max_entries_ && !entries_.contains(key)) {
        entries_.erase(entries_.begin());
    }
    entries_[key] = value;
}

std::size_t SemanticMemoCache::seed_builtin_presets(std::uint64_t config_bits) {
    std::size_t seeded = 0;
    for (const std::string_view preset_src : kBuiltinPresetSources) {
        const auto units = extract_definition_units(preset_src);
        for (const auto& unit : units) {
            if (!unit.is_pure)
                continue;
            const auto artifact = lower_definition_unit(unit, LowerContext{0, config_bits});
            const MemoKey key{unit.body_fingerprint, 0, config_bits};
            const MemoValue val{artifact.ir_digest,   artifact.type_proof_hash,
                                artifact.eval_digest, unit.estimated_ir_ops,
                                unit.loop_depth,      true};
            store(key, val);
            ++seeded;
        }
    }
    return seeded;
}

void SemanticMemoCache::clear() noexcept {
    std::scoped_lock const lock(mu_);
    entries_.clear();
    hits_.store(0, std::memory_order_relaxed);
    misses_.store(0, std::memory_order_relaxed);
}

std::size_t SemanticMemoCache::size() const noexcept {
    std::scoped_lock const lock(mu_);
    return entries_.size();
}

std::uint64_t SemanticMemoCache::hits() const noexcept {
    return hits_.load(std::memory_order_relaxed);
}

std::uint64_t SemanticMemoCache::misses() const noexcept {
    return misses_.load(std::memory_order_relaxed);
}

void SpeculativeEngine::EngineCompletionSink::on_complete(
    std::shared_ptr<aura::offload::Ticket>) noexcept {
    {
        // Take the waiter mutex so a notification cannot slip between a
        // waiter's terminal-state check and its wait.
        std::scoped_lock const lock(owner_->done_mu_);
    }
    owner_->done_cv_.notify_all();
}

SpeculativeEngine::SpeculativeEngine(EngineConfig cfg)
    : sink_(this)
    , pool_(aura::offload::OffloadPool::Config{
          .threads = cfg.worker_threads,
          .queue_cap = std::max<std::size_t>(cfg.queue_cap, ::aura::scale::kBits64),
          .class_queue_cap = 0,
          .quota = nullptr,
          .shutdown_grace = std::chrono::milliseconds{::aura::scale::kTwoThousand},
          .lazy_workers = false,
      })
    , memo_(cfg.memo_capacity) {}

SpeculativeEngine::~SpeculativeEngine() {
    pool_.shutdown();
}

WorldlineSnapshot SpeculativeEngine::compile_full_worldline(std::uint64_t worldline_id,
                                                            std::string_view source,
                                                            std::uint64_t config_bits) {
    WorldlineSnapshot snap;
    snap.worldline_id = worldline_id;
    snap.config_bits = config_bits;
    snap.revision_tag = next_worldline_revision_tag();
    const auto units = extract_definition_units(source);
    const std::uint64_t dep_hash = compute_dep_interface_hash_units(units);
    for (const auto& unit : units) {
        auto artifact = lower_definition_unit(unit, LowerContext{dep_hash, config_bits});
        snap.definitions.emplace(unit.name, std::move(artifact));
    }
    return snap;
}

std::shared_ptr<const SpeculativeEngine::CachedParent>
SpeculativeEngine::resolve_parent_cache(const WorldlineSnapshot& parent) {
    if (parent.revision_tag != 0) {
        std::scoped_lock const lock(parent_cache_mu_);
        if (cached_parent_ && cached_parent_->revision_tag == parent.revision_tag &&
            cached_parent_->worldline_id == parent.worldline_id &&
            cached_parent_->config_bits == parent.config_bits &&
            cached_parent_->snapshot.definitions.size() == parent.definitions.size()) {
            return cached_parent_;
        }
    }

    auto built = std::make_shared<CachedParent>();
    built->revision_tag = parent.revision_tag;
    built->worldline_id = parent.worldline_id;
    built->config_bits = parent.config_bits;
    built->snapshot = parent;
    built->raw_source_index.reserve(built->snapshot.definitions.size());
    for (const auto& [name, artifact] : built->snapshot.definitions) {
        (void)name;
        if (artifact.unit.raw_source.empty())
            continue;
        const std::string_view key(artifact.unit.raw_source);
        auto [existing_it, inserted] = built->raw_source_index.emplace(key, &artifact);
        if (!inserted) {
            // Duplicate raw source across definitions: fall back to full parse for this key.
            existing_it->second = nullptr;
        }
    }

    if (parent.revision_tag != 0) {
        std::scoped_lock const lock(parent_cache_mu_);
        cached_parent_ = built;
    }
    return built;
}

std::shared_ptr<CandidateHandle>
SpeculativeEngine::submit_candidate(const WorldlineSnapshot& parent, CandidateSpec spec) {
    auto handle = std::make_shared<CandidateHandle>();
    handle->candidate_id = spec.candidate_id;
    handle->ticket = std::make_shared<aura::offload::Ticket>();
    handle->state.store(CandidateState::Pending, std::memory_order_release);
    candidates_submitted_.fetch_add(1, std::memory_order_relaxed);

    const auto parent_cache = resolve_parent_cache(parent);
    const auto spec_copy = std::make_shared<CandidateSpec>(std::move(spec));
    auto snap_input = std::make_shared<aura::offload::SnapshotInput>(
        aura::offload::SnapshotInput{spec_copy->source, spec_copy->candidate_id});

    auto job = [this, handle, parent_cache,
                spec_copy](const aura::offload::SnapshotInput&,
                           const std::stop_token& stop_tok) -> aura::offload::Result {
        aura::offload::Result res;
        if (stop_tok.stop_requested()) {
            handle->state.store(CandidateState::Cancelled, std::memory_order_release);
            candidates_cancelled_.fetch_add(1, std::memory_order_relaxed);
            return res;
        }

        handle->state.store(CandidateState::Compiling, std::memory_order_release);
        const auto start_tp = std::chrono::steady_clock::now();

        const bool use_spec = speculative_enabled();
        CandidateResult local_result;
        local_result.candidate_id = spec_copy->candidate_id;
        local_result.routed_baseline_only = true;
        WorldlineDiff diff;
        std::uint64_t dep_hash = fingerprint::kFnvOffsetBasis;

        if (use_spec && !parent_cache->raw_source_index.empty()) {
            const auto raw_forms = split_top_level_raw_forms(spec_copy->source);
            local_result.artifacts.reserve(raw_forms.size());
            std::vector<std::uint64_t> dep_hashes;
            dep_hashes.reserve(raw_forms.size());
            std::size_t total_defs = 0;

            for (const std::string_view raw_sv : raw_forms) {
                if (stop_tok.stop_requested()) {
                    handle->state.store(CandidateState::Cancelled, std::memory_order_release);
                    candidates_cancelled_.fetch_add(1, std::memory_order_relaxed);
                    return res;
                }
                if (const auto raw_it = parent_cache->raw_source_index.find(raw_sv);
                    raw_it != parent_cache->raw_source_index.end() && raw_it->second != nullptr) {
                    auto reused = *raw_it->second;
                    reused.from_parent_reuse = true;
                    reused.from_memo_cache = false;
                    reused.alloc_bytes = 0; // Zero new IR allocation for reused parent defs.
                    std::uint64_t entry = fingerprint::kFnvOffsetBasis;
                    fingerprint::mix_bytes(entry, reused.unit.name);
                    fingerprint::mix_u64(entry, reused.unit.interface_hash);
                    dep_hashes.push_back(entry);
                    auto def_name = reused.unit.name;
                    local_result.artifacts.emplace(std::move(def_name), std::move(reused));
                    ++local_result.defs_reused;
                    ++total_defs;
                    continue;
                }
                const auto parsed_units = extract_definition_units(raw_sv);
                for (const auto& unit : parsed_units) {
                    ++total_defs;
                    std::uint64_t entry = fingerprint::kFnvOffsetBasis;
                    fingerprint::mix_bytes(entry, unit.name);
                    fingerprint::mix_u64(entry, unit.interface_hash);
                    dep_hashes.push_back(entry);
                    if (const auto found = parent_cache->snapshot.definitions.find(unit.name);
                        found != parent_cache->snapshot.definitions.end() &&
                        found->second.unit.body_fingerprint == unit.body_fingerprint &&
                        found->second.unit.interface_hash == unit.interface_hash) {
                        auto reused = found->second;
                        reused.from_parent_reuse = true;
                        reused.from_memo_cache = false;
                        reused.alloc_bytes = 0;
                        local_result.artifacts.emplace(unit.name, std::move(reused));
                        ++local_result.defs_reused;
                    } else {
                        diff.changed_units.push_back(unit);
                    }
                }
            }
            defs_total_.fetch_add(static_cast<std::uint64_t>(total_defs),
                                  std::memory_order_relaxed);
            dep_hash = combine_dep_interface_hashes(dep_hashes);
        } else {
            const auto units = extract_definition_units(spec_copy->source);
            defs_total_.fetch_add(static_cast<std::uint64_t>(units.size()),
                                  std::memory_order_relaxed);
            dep_hash = compute_dep_interface_hash_units(units);
            if (use_spec) {
                diff = diff_worldlines(parent_cache->snapshot, units);
            } else {
                diff.changed_units = units;
            }
            local_result.artifacts.reserve(units.size());
            // 1. Direct parent reuse for unchanged definitions.
            for (const auto& reused_name : diff.reused_names) {
                if (stop_tok.stop_requested()) {
                    handle->state.store(CandidateState::Cancelled, std::memory_order_release);
                    candidates_cancelled_.fetch_add(1, std::memory_order_relaxed);
                    return res;
                }
                if (const auto found = parent_cache->snapshot.definitions.find(reused_name);
                    found != parent_cache->snapshot.definitions.end()) {
                    auto reused = found->second;
                    reused.from_parent_reuse = true;
                    reused.from_memo_cache = false;
                    reused.alloc_bytes = 0; // Zero new IR allocation for reused parent defs.
                    local_result.artifacts.emplace(reused_name, std::move(reused));
                    ++local_result.defs_reused;
                }
            }
        }
        defs_reused_from_parent_.fetch_add(static_cast<std::uint64_t>(local_result.defs_reused),
                                           std::memory_order_relaxed);

        // 2. Process changed definitions via SemanticMemoCache -> offload lowering + I8 routing.
        std::uint64_t scratch_bytes = 0;
        for (const auto& unit : diff.changed_units) {
            if (stop_tok.stop_requested()) {
                handle->state.store(CandidateState::Cancelled, std::memory_order_release);
                candidates_cancelled_.fetch_add(1, std::memory_order_relaxed);
                return res;
            }

            // Route short-lived vs hot candidate through #6106 TierBanditRouter.
            tier_bandit::TierFeatures feat;
            feat.ir_ops = unit.estimated_ir_ops;
            feat.loop_depth = unit.loop_depth;
            feat.hist_calls = spec_copy->expected_trial_calls;
            feat.is_startup_once = spec_copy->short_lived_trial && unit.loop_depth == 0;
            const std::uint64_t fn_key = unit.body_fingerprint ^ spec_copy->config_bits;
            const bool fallback_promote =
                !spec_copy->short_lived_trial && spec_copy->expected_trial_calls >= 64u;
            const auto route_out =
                tier_bandit::global_router().route(fn_key, feat, fallback_promote);
            const bool route_llvm =
                (!spec_copy->short_lived_trial) &&
                (route_out.decision == tier_bandit::TierDecision::AsyncLlvmOffload);
            if (route_llvm) {
                local_result.routed_baseline_only = false;
                hot_promoted_llvm_.fetch_add(1, std::memory_order_relaxed);
            } else {
                short_lived_kept_baseline_.fetch_add(1, std::memory_order_relaxed);
            }

            const MemoKey memo_key{unit.body_fingerprint, dep_hash, spec_copy->config_bits};
            if (use_spec && unit.is_pure) {
                if (const auto hit = memo_.lookup(memo_key); hit.has_value()) {
                    CompiledDefArtifact artifact;
                    artifact.unit = unit;
                    artifact.ir_digest = hit->ir_digest;
                    artifact.type_proof_hash = hit->type_proof_hash;
                    artifact.eval_digest = hit->eval_digest;
                    artifact.alloc_bytes = 64u;
                    artifact.from_parent_reuse = false;
                    artifact.from_memo_cache = true;
                    artifact.routed_to_llvm = route_llvm;
                    scratch_bytes += artifact.alloc_bytes;
                    local_result.artifacts.emplace(unit.name, std::move(artifact));
                    ++local_result.defs_memo_hits;
                    continue;
                }
            }

            CompiledDefArtifact artifact =
                spec_copy->custom_lower_fn
                    ? spec_copy->custom_lower_fn(unit, stop_tok)
                    : lower_definition_unit(unit, LowerContext{dep_hash, spec_copy->config_bits});
            if (stop_tok.stop_requested()) {
                handle->state.store(CandidateState::Cancelled, std::memory_order_release);
                candidates_cancelled_.fetch_add(1, std::memory_order_relaxed);
                return res;
            }
            artifact.from_parent_reuse = false;
            artifact.from_memo_cache = false;
            artifact.routed_to_llvm = route_llvm;
            scratch_bytes += artifact.alloc_bytes;

            if (use_spec && unit.is_pure) {
                memo_.store(memo_key, MemoValue{artifact.ir_digest, artifact.type_proof_hash,
                                                artifact.eval_digest, unit.estimated_ir_ops,
                                                unit.loop_depth, true});
            }
            local_result.artifacts.emplace(unit.name, std::move(artifact));
            ++local_result.defs_recompiled;
        }

        defs_memo_hits_.fetch_add(static_cast<std::uint64_t>(local_result.defs_memo_hits),
                                  std::memory_order_relaxed);
        defs_recompiled_.fetch_add(static_cast<std::uint64_t>(local_result.defs_recompiled),
                                   std::memory_order_relaxed);

        // Final cancellation fence: never publish half-baked results.
        if (stop_tok.stop_requested()) {
            handle->state.store(CandidateState::Cancelled, std::memory_order_release);
            candidates_cancelled_.fetch_add(1, std::memory_order_relaxed);
            return res;
        }

        const auto end_tp = std::chrono::steady_clock::now();
        local_result.compile_us = static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::microseconds>(end_tp - start_tp).count());
        local_result.temp_alloc_bytes = scratch_bytes;
        local_result.state = CandidateState::Ready;
        local_result.published = true;

        {
            std::scoped_lock const lock(handle->result_mu);
            if (stop_tok.stop_requested() ||
                handle->state.load(std::memory_order_acquire) == CandidateState::Cancelled ||
                handle->state.load(std::memory_order_acquire) == CandidateState::RolledBack) {
                return res;
            }
            handle->scratch_ir_buffer.assign(
                static_cast<std::size_t>(std::min<std::uint64_t>(scratch_bytes, 65536u)),
                std::uint8_t{0xA5});
            const auto actual_bytes = static_cast<std::uint64_t>(handle->scratch_ir_buffer.size());
            local_result.temp_alloc_bytes = actual_bytes;
            rollback_bytes_allocated_.fetch_add(actual_bytes, std::memory_order_relaxed);
            live_candidate_bytes_.fetch_add(actual_bytes, std::memory_order_relaxed);
            handle->result = std::move(local_result);
            handle->state.store(CandidateState::Ready, std::memory_order_release);
        }
        candidates_ready_.fetch_add(1, std::memory_order_relaxed);
        return res;
    };

    const auto status = pool_.try_submit(std::move(job), std::move(snap_input), handle->ticket,
                                         &sink_, aura::offload::OffloadClass::Compile);
    if (status != aura::offload::SubmitStatus::Accepted) {
        handle->state.store(CandidateState::Failed, std::memory_order_release);
    }
    return handle;
}

bool SpeculativeEngine::wait_candidate(const std::shared_ptr<CandidateHandle>& handle,
                                       std::chrono::milliseconds timeout) {
    if (!handle || !handle->ticket)
        return false;
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (std::chrono::steady_clock::now() < deadline) {
        const auto cur_state = handle->state.load(std::memory_order_acquire);
        if (cur_state == CandidateState::Ready || cur_state == CandidateState::Committed ||
            cur_state == CandidateState::RolledBack || cur_state == CandidateState::Cancelled ||
            cur_state == CandidateState::Failed) {
            return cur_state == CandidateState::Ready || cur_state == CandidateState::Committed;
        }
        const auto tstatus = handle->ticket->status.load(std::memory_order_acquire);
        if (tstatus == aura::offload::Status::Done || tstatus == aura::offload::Status::Failed ||
            tstatus == aura::offload::Status::Cancelled ||
            tstatus == aura::offload::Status::Rejected) {
            const auto final_state = handle->state.load(std::memory_order_acquire);
            return final_state == CandidateState::Ready || final_state == CandidateState::Committed;
        }
        std::unique_lock lock(done_mu_);
        const auto recheck = [&] {
            const auto state = handle->state.load(std::memory_order_acquire);
            if (state == CandidateState::Ready || state == CandidateState::Committed ||
                state == CandidateState::RolledBack || state == CandidateState::Cancelled ||
                state == CandidateState::Failed) {
                return true;
            }
            const auto ticket_status = handle->ticket->status.load(std::memory_order_acquire);
            return ticket_status == aura::offload::Status::Done ||
                   ticket_status == aura::offload::Status::Failed ||
                   ticket_status == aura::offload::Status::Cancelled ||
                   ticket_status == aura::offload::Status::Rejected;
        };
        // Block until the completion sink signals (or the deadline); a
        // submission rejected synchronously is already terminal here.
        (void)done_cv_.wait_until(lock, deadline, recheck);
    }
    return false;
}

void SpeculativeEngine::cancel_candidate(const std::shared_ptr<CandidateHandle>& handle) {
    if (!handle)
        return;
    if (handle->ticket)
        handle->ticket->stop.request_stop();
    std::scoped_lock const lock(handle->result_mu);
    const auto prev = handle->state.load(std::memory_order_acquire);
    if (prev == CandidateState::Pending || prev == CandidateState::Compiling) {
        handle->state.store(CandidateState::Cancelled, std::memory_order_release);
        handle->result.state = CandidateState::Cancelled;
        handle->result.published = false;
    }
}

bool SpeculativeEngine::commit_candidate(const std::shared_ptr<CandidateHandle>& handle,
                                         WorldlineSnapshot& target_worldline,
                                         rebind_rt::DualVersionTable* dual_table) {
    if (!handle)
        return false;
    std::scoped_lock const lock(handle->result_mu);
    if (handle->state.load(std::memory_order_acquire) != CandidateState::Ready ||
        !handle->result.published) {
        return false;
    }
    target_worldline.worldline_id = handle->candidate_id;
    target_worldline.revision_tag = next_worldline_revision_tag();
    target_worldline.definitions = handle->result.artifacts;

    if (dual_table != nullptr) {
        for (const auto& [name, artifact] : handle->result.artifacts) {
            if (artifact.from_parent_reuse)
                continue;
            rebind_rt::PublishRequest pub_req;
            pub_req.name = name;
            pub_req.interface_hash = artifact.unit.interface_hash;
            pub_req.body_hash = artifact.unit.body_fingerprint;
            pub_req.value_bits = artifact.eval_digest;
            pub_req.native_code_bytes = artifact.alloc_bytes;
            pub_req.interface_changed = false;
            pub_req.trigger_background_respec = artifact.routed_to_llvm;
            (void)dual_table->publish(pub_req);
        }
    }

    // Transfer ownership of temporary staging buffer (release staging scratch).
    const auto released = static_cast<std::uint64_t>(handle->scratch_ir_buffer.size());
    handle->scratch_ir_buffer.clear();
    handle->scratch_ir_buffer.shrink_to_fit();
    if (released > 0) {
        rollback_bytes_reclaimed_.fetch_add(released, std::memory_order_relaxed);
        live_candidate_bytes_.fetch_sub(released, std::memory_order_relaxed);
    }

    handle->result.state = CandidateState::Committed;
    handle->state.store(CandidateState::Committed, std::memory_order_release);
    candidates_committed_.fetch_add(1, std::memory_order_relaxed);
    return true;
}

void SpeculativeEngine::rollback_candidate(const std::shared_ptr<CandidateHandle>& handle,
                                           rebind_rt::DualVersionTable* dual_table) {
    if (!handle)
        return;
    if (handle->ticket)
        handle->ticket->stop.request_stop();
    {
        std::scoped_lock const lock(handle->result_mu);
        const auto released = static_cast<std::uint64_t>(handle->scratch_ir_buffer.size());
        handle->scratch_ir_buffer.clear();
        handle->scratch_ir_buffer.shrink_to_fit();
        handle->result.artifacts.clear();
        handle->result.published = false;
        handle->result.state = CandidateState::RolledBack;
        handle->state.store(CandidateState::RolledBack, std::memory_order_release);
        if (released > 0) {
            rollback_bytes_reclaimed_.fetch_add(released, std::memory_order_relaxed);
            live_candidate_bytes_.fetch_sub(released, std::memory_order_relaxed);
        }
    }
    if (dual_table != nullptr)
        (void)dual_table->reclaim_retired();
    candidates_rolled_back_.fetch_add(1, std::memory_order_relaxed);
}

SpeculativeStats SpeculativeEngine::stats() const noexcept {
    SpeculativeStats out;
    out.candidates_submitted = candidates_submitted_.load(std::memory_order_relaxed);
    out.candidates_ready = candidates_ready_.load(std::memory_order_relaxed);
    out.candidates_committed = candidates_committed_.load(std::memory_order_relaxed);
    out.candidates_rolled_back = candidates_rolled_back_.load(std::memory_order_relaxed);
    out.candidates_cancelled = candidates_cancelled_.load(std::memory_order_relaxed);
    out.defs_total = defs_total_.load(std::memory_order_relaxed);
    out.defs_reused_from_parent = defs_reused_from_parent_.load(std::memory_order_relaxed);
    out.defs_memo_hits = defs_memo_hits_.load(std::memory_order_relaxed);
    out.defs_recompiled = defs_recompiled_.load(std::memory_order_relaxed);
    out.short_lived_kept_baseline = short_lived_kept_baseline_.load(std::memory_order_relaxed);
    out.hot_promoted_llvm = hot_promoted_llvm_.load(std::memory_order_relaxed);
    out.rollback_bytes_allocated = rollback_bytes_allocated_.load(std::memory_order_relaxed);
    out.rollback_bytes_reclaimed = rollback_bytes_reclaimed_.load(std::memory_order_relaxed);
    out.live_candidate_bytes = live_candidate_bytes_.load(std::memory_order_relaxed);
    return out;
}

void SpeculativeEngine::reset_stats() noexcept {
    candidates_submitted_.store(0, std::memory_order_relaxed);
    candidates_ready_.store(0, std::memory_order_relaxed);
    candidates_committed_.store(0, std::memory_order_relaxed);
    candidates_rolled_back_.store(0, std::memory_order_relaxed);
    candidates_cancelled_.store(0, std::memory_order_relaxed);
    defs_total_.store(0, std::memory_order_relaxed);
    defs_reused_from_parent_.store(0, std::memory_order_relaxed);
    defs_memo_hits_.store(0, std::memory_order_relaxed);
    defs_recompiled_.store(0, std::memory_order_relaxed);
    short_lived_kept_baseline_.store(0, std::memory_order_relaxed);
    hot_promoted_llvm_.store(0, std::memory_order_relaxed);
    rollback_bytes_allocated_.store(0, std::memory_order_relaxed);
    rollback_bytes_reclaimed_.store(0, std::memory_order_relaxed);
    live_candidate_bytes_.store(0, std::memory_order_relaxed);
}

SpeculativeEngine& SpeculativeEngine::global() {
    static SpeculativeEngine engine;
    return engine;
}

} // namespace aura::compiler::evo_spec
