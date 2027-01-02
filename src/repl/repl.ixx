module;
#include <cerrno>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <functional>
#include <iostream>
#include <string>
#include <string_view>
#include <unordered_map>
#include <algorithm>
#include <array>
#include <cctype>
#include <optional>
#include <map>
#include <set>
#include <sstream>
#include <utility>
#include <vector>
#include <unistd.h>
#include "../compiler/eval_budget.h"
#include "../linenoise/linenoise.h"
#ifndef AURA_BUILD_VERSION
#define AURA_BUILD_VERSION "dev"
#endif
#include "core/runtime_config.hh"
#include "compiler/module_search.hh" // #5261: one std/ scan for Tab and the LSP
export module aura.repl;
import std;
import aura.compiler.service;
import aura.compiler.evaluator;
import aura.compiler.value;
import aura.diag;
export namespace aura {
// Issue #5039: a phrase is still open while a ( / [ or a string is
// unterminated. Comments (`;` to end of line and `#| … |#`) and character
// literals (`#\x`) are skipped, so a paren inside them does not count.
bool repl_phrase_incomplete(std::string_view src) {
    int depth = 0;
    bool in_string = false;
    for (std::size_t i = 0; i < src.size(); ++i) {
        const char c = src[i];
        if (in_string) {
            if (c == '\\' && i + 1 < src.size()) {
                ++i;
                continue;
            }
            if (c == '"')
                in_string = false;
            continue;
        }
        if (c == ';') {
            while (i < src.size() && src[i] != '\n')
                ++i;
            continue;
        }
        if (c == '#' && i + 1 < src.size() && src[i + 1] == '|') {
            for (i += 2; i + 1 < src.size() && !(src[i] == '|' && src[i + 1] == '#'); ++i) {
            }
            if (i + 1 < src.size())
                ++i; // consume '|#'
            continue;
        }
        if (c == '#' && i + 1 < src.size() && src[i + 1] == '\\') {
            i += 2; // the character literal's payload
            continue;
        }
        if (c == '"') {
            in_string = true;
            continue;
        }
        if (c == '(' || c == '[') {
            ++depth;
            continue;
        }
        if (c == ')' || c == ']') {
            if (depth > 0)
                --depth;
            continue;
        }
    }
    return in_string || depth > 0;
}
// Issue #5043: the pipe face answers one evaluation with one record, so a
// driver can tell a successful define from a failed form. The record is
// text (not an evaluated hash): strings are escaped.
std::string repl_record_escape(std::string_view s) {
    std::string out;
    out.reserve(s.size() + 8);
    for (char c : s) {
        if (c == '"' || c == '\\') {
            out += '\\';
            out += c;
        } else if (c == '\n') {
            out += "\\n";
        } else if (c == '\r') {
            out += "\\r";
        } else if (c == '\t') {
            out += "\\t";
        } else {
            out += c;
        }
    }
    return out;
}
// Issue #5043: the top-level names this phrase defines or rebinds.
std::vector<std::string> repl_defined_names(std::string_view src) {
    std::vector<std::string> out;
    std::size_t i = 0;
    auto skip_ws = [&src](std::size_t& p) {
        while (p < src.size()) {
            const unsigned char c = static_cast<unsigned char>(src[p]);
            if (std::isspace(c)) {
                ++p;
                continue;
            }
            if (src[p] == ';') {
                while (p < src.size() && src[p] != '\n')
                    ++p;
                continue;
            }
            if (src[p] == '#' && p + 1 < src.size() && src[p + 1] == '|') {
                p += 2;
                while (p + 1 < src.size() && !(src[p] == '|' && src[p + 1] == '#'))
                    ++p;
                p = p + 1 < src.size() ? p + 2 : src.size();
                continue;
            }
            break;
        }
    };
    auto read_atom = [&src](std::size_t& p) {
        const std::size_t b = p;
        while (p < src.size()) {
            const unsigned char c = static_cast<unsigned char>(src[p]);
            if (std::isspace(c) || src[p] == '(' || src[p] == ')' || src[p] == '[' || src[p] == ']')
                break;
            ++p;
        }
        return std::string(src.substr(b, p - b));
    };
    auto skip_form = [&src](std::size_t& p) {
        int depth = 0;
        bool in_string = false;
        for (; p < src.size(); ++p) {
            const char c = src[p];
            if (in_string) {
                if (c == '\\' && p + 1 < src.size())
                    ++p;
                else if (c == '"')
                    in_string = false;
                continue;
            }
            if (c == ';') {
                while (p < src.size() && src[p] != '\n')
                    ++p;
                continue;
            }
            if (c == '"') {
                in_string = true;
                continue;
            }
            if (c == '(' || c == '[')
                ++depth;
            else if (c == ')' || c == ']') {
                --depth;
                if (depth <= 0) {
                    ++p;
                    return;
                }
            }
        }
    };
    while (i < src.size()) {
        skip_ws(i);
        if (i >= src.size())
            break;
        if (src[i] != '(') {
            ++i;
            continue;
        }
        const std::size_t form_start = i;
        ++i;
        skip_ws(i);
        const std::string head = read_atom(i);
        // Issue #5144: (mutate :rebind name code …) is the canonical spelling
        // now that the mutate:rebind alias is dispatch-only; treat it as the
        // same top-level rebind statement so the record still names the define.
        bool is_rebind = head == "mutate:rebind";
        if (head == "mutate") {
            skip_ws(i);
            if (i < src.size() && src[i] == ':') {
                const std::string op = read_atom(i);
                is_rebind = op == ":rebind";
            }
        }
        if (head == "define" || is_rebind) {
            skip_ws(i);
            std::string name;
            if (i < src.size() && (src[i] == '(' || src[i] == '[')) {
                ++i;
                skip_ws(i);
                name = read_atom(i);
            } else if (i < src.size() && src[i] == '"') {
                ++i;
                const std::size_t b = i;
                while (i < src.size() && src[i] != '"') {
                    if (src[i] == '\\' && i + 1 < src.size())
                        ++i;
                    ++i;
                }
                name = std::string(src.substr(b, i - b));
            } else if (i < src.size() && src[i] == '\'') {
                ++i;
                name = read_atom(i);
            } else {
                name = read_atom(i);
            }
            if (!name.empty())
                out.push_back(std::move(name));
        }
        i = form_start;
        skip_form(i);
    }
    return out;
}
class Repl {
public:
    explicit Repl(aura::compiler::CompilerService& cs)
        : cs_(cs) {
        g_repl_ = this;
        linenoiseSetMultiLine(1);
        linenoiseHistorySetMaxLen(2000);
        linenoiseSetCompletionCallback([](const char* buf, linenoiseCompletions* lc) {
            if (g_repl_ && g_repl_->completion_)
                for (auto& s : g_repl_->completion_(buf))
                    linenoiseAddCompletion(lc, s.c_str());
        });
        // Issue #5040: complete the word at the cursor, not the line end.
        linenoiseSetCompletionCallbackPos(
            [](const char* buf, size_t pos, linenoiseCompletions* lc) {
                if (!g_repl_ || g_repl_->completion_)
                    return; // a caller-supplied callback owns completion
                for (auto& s : g_repl_->complete_(buf, pos))
                    linenoiseAddCompletion(lc, s.c_str());
            });
        // Issue #5038: the grey hint after the line names the word's type or
        // the primitive's arity. linenoise owns no user data, so route it
        // through the active instance.
        linenoiseSetHintsCallback([](const char* buf, int* color, int* bold) -> char* {
            return g_repl_ ? g_repl_->hint_(buf, color, bold) : nullptr;
        });
        linenoiseSetFreeHintsCallback([](void* p) { std::free(p); });
    }
    ~Repl() {
        if (!history_path_.empty())
            linenoiseHistorySave(history_path_.c_str());
        g_repl_ = nullptr;
    }
    Repl(const Repl&) = delete;
    Repl& operator=(const Repl&) = delete;
    Repl(Repl&&) = delete;
    Repl& operator=(Repl&&) = delete;
    // Issue #5044: ask the model for one definition and feed it to :propose.
    void ask_(const std::string& prompt) {
        const auto name = focus_ ? focus_ : last_src_name_;
        if (!name) {
            std::fprintf(stdout, "no-focus\n");
            std::fflush(stdout);
            return;
        }
        std::string probe;
        if (!eval_quiet_("(procedure? llm:extract-code)", &probe).empty())
            if (auto err = eval_quiet_("(require \"std/agent\" all:)"); !err.empty()) {
                std::fprintf(stdout, ":ask: std/agent: %s\n", err.c_str());
                std::fflush(stdout);
                return;
            }
        if (!eval_quiet_("(procedure? llm:chat)", &probe).empty())
            if (auto err = eval_quiet_("(require \"std/llm\" all:)"); !err.empty()) {
                std::fprintf(stdout, ":ask: std/llm: %s\n", err.c_str());
                std::fflush(stdout);
                return;
            }
        const std::string system = "Return exactly one Aura definition and no other text.";
        const std::string user = context_line_() + "\n" + prompt;
        const std::string call = "(llm:chat " + quote_(system) + " " + quote_(user) + ")";
        if (auto err = eval_quiet_("(define __repl_ask " + call + ")"); !err.empty()) {
            std::fprintf(stdout, ":ask: %s\n", err.c_str());
            std::fflush(stdout);
            return;
        }
        std::string ok;
        eval_quiet_("(hash-ref __repl_ask \"ok\" #f)", &ok);
        if (ok == "#f") {
            std::string what;
            eval_quiet_("(hash-ref __repl_ask \"error\" \"llm-failed\")", &what);
            std::fprintf(stdout, ":ask: %s\n", what.empty() ? "llm-failed" : what.c_str());
            std::fflush(stdout);
            return;
        }
        std::string candidate;
        eval_quiet_("(llm:extract-code __repl_ask)", &candidate);
        if (candidate.size() >= 2 && candidate.front() == '"' && candidate.back() == '"') {
            std::string un;
            for (std::size_t i = 1; i + 1 < candidate.size(); ++i) {
                if (candidate[i] == '\\' && i + 1 < candidate.size() - 1) {
                    const char next = candidate[++i];
                    un += next == 'n' ? '\n' : (next == 't' ? '\t' : next);
                } else {
                    un += candidate[i];
                }
            }
            candidate = std::move(un);
        }
        if (candidate.empty()) {
            std::fprintf(stdout, ":ask: no definition extracted\n");
            std::fflush(stdout);
            return;
        }
        if (!pipe_mode_)
            std::fprintf(stdout, "%s\n", candidate.c_str());
        propose_(*name + " " + candidate, &candidate);
    }
    // Issue #5045: one value carrying what the next round needs.
    std::string context_line_() {
        const auto name = focus_ ? focus_ : last_src_name_;
        std::string src;
        if (name) {
            src = live_source_of_(*name);
            if (src.empty() && defs_.contains(*name))
                src = defs_.at(*name).src;
        }
        std::string out = "(hash \"name\" ";
        out += name ? quote_name_(*name) : "#f";
        out += " \"source\" ";
        out += src.empty() ? "#f" : ("\"" + repl_record_escape(src) + "\"");
        out += " \"error\" ";
        out += last_error_.empty() ? "#f" : ("\"" + repl_record_escape(last_error_) + "\"");
        out += " \"worldline\" (list";
        std::vector<std::array<std::string, 3>> steps;
        for (const auto& d : decisions_)
            if (!name || d[0] == *name)
                steps.push_back(d);
        const std::size_t first = steps.size() > 5 ? steps.size() - 5 : 0;
        for (std::size_t i = first; i < steps.size(); ++i) {
            out += " (hash \"decision\" \"";
            out += repl_record_escape(steps[i][2]);
            out += "\" \"source\" \"";
            out += repl_record_escape(steps[i][1]);
            out += "\")";
        }
        out += "))";
        return out;
    }
    // Issue #5047: walk the focus name's worldline one step back or forward.
    void undo_redo_(const std::string& arg, int dir) {
        const auto name = arg.empty() ? focus_name_() : std::optional<std::string>(arg);
        if (!name) {
            std::fprintf(stdout, "no-focus\n");
            std::fflush(stdout);
            return;
        }
        auto it = worldline_.find(*name);
        if (it == worldline_.end() || it->second.empty()) {
            std::fprintf(stdout, "%s\n", dir < 0 ? "no-undo" : "no-redo");
            std::fflush(stdout);
            return;
        }
        const std::size_t at = wl_pos_.count(*name) ? wl_pos_[*name] : 0;
        std::optional<std::size_t> target;
        if (dir < 0) {
            if (at > 0)
                target = at - 1;
        } else if (at + 1 < it->second.size()) {
            target = at + 1;
        }
        if (!target) {
            std::fprintf(stdout, "%s\n", dir < 0 ? "no-undo" : "no-redo");
            std::fflush(stdout);
            return;
        }
        const std::string before = live_source_of_(*name);
        const std::string after = it->second[*target];
        if (auto err = apply_source_(*name, after); !err.empty()) {
            std::fprintf(stdout, "%s: error: %s\n", name->c_str(), err.c_str());
            std::fflush(stdout);
            return;
        }
        wl_pos_[*name] = *target;
        focus_ = *name;
        focus_steps_[*name] += 1;
        const char* decision = dir < 0 ? "undo" : "redo";
        last_src_name_ = *name;
        decisions_.push_back({*name, after, decision});
        if (pipe_mode_) {
            std::string rec =
                "(hash \"status\" \"ok\" \"value\" \"\" \"type\" \"void\" \"wrote\" () \"focus\" ";
            rec += quote_name_(*name);
            rec += " \"decision\" \"";
            rec += decision;
            rec += "\" \"source\" \"";
            rec += repl_record_escape(after);
            rec += "\" \"previous\" \"";
            rec += repl_record_escape(before);
            rec += "\")";
            std::fprintf(stdout, "%s\n", rec.c_str());
        } else {
            print_diff_(*name, before, after, decision, !in_workspace_(*name));
        }
        std::fflush(stdout);
    }
    // Issue #5047: show one step's source without installing it.
    void at_(const std::string& arg) {
        const auto name = focus_name_();
        if (!name) {
            std::fprintf(stdout, "no-focus\n");
            std::fflush(stdout);
            return;
        }
        int step = -1;
        try {
            step = std::stoi(arg);
        } catch (...) {
        }
        auto it = worldline_.find(*name);
        if (step < 0 || it == worldline_.end() ||
            static_cast<std::size_t>(step) >= it->second.size()) {
            std::fprintf(stdout, "no-step\n");
            std::fflush(stdout);
            return;
        }
        const std::string& src = it->second[static_cast<std::size_t>(step)];
        if (pipe_mode_) {
            std::string rec =
                "(hash \"status\" \"ok\" \"value\" \"\" \"type\" \"void\" \"wrote\" () \"focus\" ";
            rec += quote_name_(*name);
            rec += " \"source\" \"";
            rec += repl_record_escape(src);
            rec += "\")";
            std::fprintf(stdout, "%s\n", rec.c_str());
        } else {
            std::fprintf(stdout, "%s\n", src.c_str());
        }
        std::fflush(stdout);
    }
    // Issue #5046: one rewrite prints a four-line block: the name, the live
    // source before, the candidate after, and the decision.
    void print_diff_(const std::string& name, const std::string& before, const std::string& after,
                     const char* decision, bool file_only) {
        std::fprintf(stdout, "%s\n- %s\n+ %s\n%s%s\n", name.c_str(),
                     before.empty() ? "(no-workspace)" : before.c_str(),
                     after.empty() ? "(no-workspace)" : after.c_str(), decision,
                     file_only ? " file" : "");
    }
    // Issue #5042: the live workspace text, and one definition out of it.
    std::string workspace_source_() {
        std::string shown;
        if (auto err = eval_quiet_("(current-source :workspace)", &shown); !err.empty())
            return {};
        if (shown.size() >= 2 && shown.front() == '"' && shown.back() == '"')
            shown = shown.substr(1, shown.size() - 2);
        std::string out;
        for (std::size_t i = 0; i < shown.size(); ++i) {
            if (shown[i] == '\\' && i + 1 < shown.size()) {
                const char next = shown[++i];
                if (next == 'n')
                    out += '\n';
                else if (next == 't')
                    out += '\t';
                else
                    out += next;
                continue;
            }
            out += shown[i];
        }
        return out;
    }
    std::string live_source_of_(const std::string& name) {
        const std::string src = workspace_source_();
        if (src.empty())
            return {};
        for (const auto& form : split_forms(src)) {
            if (auto d = parse_define(form); d && d->first == name)
                return d->second.src;
        }
        return {};
    }
    bool in_workspace_(const std::string& name) {
        std::string node;
        eval_quiet_("(qr:find-define " + quote_(name) + ")", &node);
        return !node.empty();
    }
    static std::string quote_name_(const std::string& name) {
        std::string out = "\"";
        out += repl_record_escape(name);
        out += '"';
        return out;
    }
    // Issue #5042: snapshot -> rebind -> eval + gate -> KEEP, else restore.
    bool propose_(const std::string& arg, const std::string* candidate = nullptr) {
        const auto sp = arg.find_first_of(" \t");
        if (sp == std::string::npos) {
            std::fprintf(stdout, ":propose: usage: :propose NAME CODE\n");
            return false;
        }
        const std::string name = arg.substr(0, sp);
        std::string code = arg.substr(sp + 1);
        // A quoted candidate is the common CLI shape; a bare one (from
        // :ask or a paste) is accepted too.
        if (code.size() >= 2 && code.front() == '"' && code.back() == '"') {
            std::string unescaped;
            for (std::size_t i = 1; i + 1 < code.size(); ++i) {
                if (code[i] == '\\' && i + 1 < code.size() - 1) {
                    const char next = code[++i];
                    if (next == 'n')
                        unescaped += '\n';
                    else if (next == 't')
                        unescaped += '\t';
                    else
                        unescaped += next;
                } else {
                    unescaped += code[i];
                }
            }
            code = std::move(unescaped);
        }
        std::optional<std::pair<std::string, Def>> def;
        for (const auto& form : split_forms(code)) {
            if (auto d = parse_define(form); d) {
                def = std::move(d);
                break;
            }
        }
        if (!def) {
            std::fprintf(stdout, ":propose: the candidate has no define\n");
            return false;
        }
        const std::string before = live_source_of_(name);
        // The snapshot value is a handle: bind it and pass the binding back,
        // the printed form is not a literal the reader can restore from.
        static int snap_seq = 0;
        const std::string snap_var = "__repl_snap_" + std::to_string(++snap_seq);
        if (auto err = eval_quiet_("(define " + snap_var + " (mw:snapshot \"repl-propose\"))");
            !err.empty()) {
            std::fprintf(stdout, ":propose: snapshot failed: %s\n", err.c_str());
            return false;
        }
        // Issue #5042: the candidate evaluation runs under the step budget,
        // and Ctrl-C during it sets the interrupt flag instead of killing the
        // REPL. Either way the proposal rolls back.
        struct SigGuard {
            explicit SigGuard(long steps) { aura::compiler::eval_budget::arm(steps); }
            ~SigGuard() { aura::compiler::eval_budget::disarm(); }
        };
        static auto on_sigint = [](int) { aura::compiler::eval_budget::request_interrupt(); };
        const auto prev_int = std::signal(SIGINT, on_sigint);
        std::string err;
        std::string shown;
        bool ok = false;
        {
            SigGuard guard(fuel_);
            if (in_workspace_(name))
                err = eval_quiet_("(mutate :rebind " + quote_(name) + " " +
                                      quote_(def->second.value) + " \"repl :propose\")",
                                  &shown);
            if (err.empty())
                err = eval_quiet_(def->second.src);
            ok = err.empty();
            if (ok && !gate_.empty()) {
                std::string gv;
                auto gerr = eval_quiet_(gate_, &gv);
                ok = gerr.empty() && gv != "#f";
                if (!ok && !gerr.empty())
                    err = gerr;
            }
        }
        std::signal(SIGINT, prev_int);
        if (!ok) {
            eval_quiet_("(mw:restore " + snap_var + ")");
            eval_quiet_("(eval-current)");
            // The workspace text cache can still hold the rejected candidate;
            // re-evaluating the pre-proposal definition keeps the live source
            // and the environment on the same text.
            if (!before.empty())
                eval_quiet_(before);
        }
        const std::string after = ok ? live_source_of_(name) : before;
        focus_ = name;
        last_src_name_ = name;
        worldline_push_(name, before, after);
        focus_steps_[name] += 1;
        decisions_.push_back({name, after, ok ? "KEEP" : "ROLLBACK"});
        if (pipe_mode_) {
            std::string rec =
                "(hash \"status\" \"ok\" \"value\" \"\" \"type\" \"void\" \"wrote\" (";
            rec += quote_name_(name);
            rec += ") \"focus\" ";
            rec += quote_name_(name);
            rec += " \"decision\" \"";
            rec += ok ? "KEEP" : "ROLLBACK";
            rec += "\" \"source\" \"";
            rec += repl_record_escape(after);
            rec += "\" \"previous\" \"";
            rec += repl_record_escape(before);
            rec += '"';
            if (candidate) {
                rec += " \"candidate\" \"";
                rec += repl_record_escape(*candidate);
                rec += '"';
            }
            rec += ')';
            std::fprintf(stdout, "%s\n", rec.c_str());
        } else {
            print_diff_(name, before, def->second.src, ok ? "KEEP" : "ROLLBACK", false);
        }
        std::fflush(stdout);
        return ok;
    }
    // Issue #5048: the prompt names the definition in focus and its step.
    std::string prompt_() const {
        if (!focus_)
            return "> ";
        return *focus_ + " " + std::to_string(steps_for_(*focus_)) + "> ";
    }
    int steps_for_(const std::string& name) const {
        const auto hit = focus_steps_.find(name);
        return hit == focus_steps_.end() ? 0 : hit->second;
    }
    // Issue #5047: append the post-decision source, dropping any redo tail.
    void worldline_push_(const std::string& name, const std::string& before,
                         const std::string& after) {
        auto& line = worldline_[name];
        if (line.empty())
            line.push_back(before);
        const auto pos = wl_pos_.find(name);
        const std::size_t at = pos == wl_pos_.end() ? line.size() - 1 : pos->second;
        line.resize(at + 1);
        line.push_back(after);
        wl_pos_[name] = line.size() - 1;
    }
    // Install a stored step's text the same way a proposal installs a
    // candidate: rebind on the workspace, otherwise evaluate the define.
    std::string apply_source_(const std::string& name, const std::string& text) {
        std::optional<std::pair<std::string, Def>> def;
        for (const auto& form : split_forms(text)) {
            if (auto d = parse_define(form); d) {
                def = std::move(d);
                break;
            }
        }
        if (!def)
            return eval_quiet_(text);
        if (in_workspace_(name)) {
            std::string shown;
            bool refused = false;
            const auto err = eval_quiet_("(mutate :rebind " + quote_(name) + " " +
                                             quote_(def->second.value) + " \"repl :undo\")",
                                         &shown, &refused);
            if (!err.empty())
                return err;
            if (shown == "#t" || !refused)
                if (const auto ev = eval_quiet_(def->second.src); !ev.empty())
                    return ev;
        }
        return eval_quiet_(def->second.src);
    }
    // The name a command means when it is given without one.
    std::optional<std::string> focus_name_() const { return focus_; }
    // Issue #5040: Tab candidates for the word at `pos`. Candidates are
    // whole replacement lines (linenoise swaps the buffer for one), so the
    // word at the cursor is replaced and the rest of the line stays.
    struct CompletionCandidate {
        std::string name;
        std::string meta;
        bool session = false;
    };
    std::string completion_meta_(const std::string& name) const {
        const auto& prims = cs_.evaluator().primitives();
        const auto slot = prims.slot_for_name(name);
        if (slot < prims.slot_count()) {
            const auto arity = prims.meta_for_slot(slot).arity;
            return std::string("/") + (arity == 255 ? "*" : std::to_string(arity));
        }
        if (const auto it = explicit_sigs_.find(name); it != explicit_sigs_.end())
            return ": " + it->second;
        if (const auto it = type_sigs_.find(name); it != type_sigs_.end())
            return ": " + it->second;
        if (const auto sig = cs_.evaluator().declared_type_sig(name); sig && !sig->empty())
            return ": " + canonical_type_(*sig);
        return {};
    }
    std::vector<std::string> finish_completions_(std::vector<CompletionCandidate> cands,
                                                 const std::string& word, const std::string& head,
                                                 const std::string& tail, std::string_view buf,
                                                 std::size_t pos) {
        std::stable_sort(cands.begin(), cands.end(),
                         [](const CompletionCandidate& a, const CompletionCandidate& b) {
                             if (a.session != b.session)
                                 return a.session > b.session;
                             return a.name < b.name;
                         });
        cands.erase(std::unique(cands.begin(), cands.end(),
                                [](const CompletionCandidate& a, const CompletionCandidate& b) {
                                    return a.name == b.name;
                                }),
                    cands.end());
        std::vector<std::string> out;
        out.reserve(cands.size());
        for (const auto& c : cands)
            out.push_back(head + c.name + tail);
        if (cands.size() > 1) {
            std::string key(buf);
            key.push_back('\0');
            key += std::to_string(pos);
            if (last_completion_key_ != key) {
                last_completion_key_ = key;
                std::string msg = "\r\n";
                for (std::size_t i = 0; i < cands.size(); ++i) {
                    if (i > 0)
                        msg += "\r\n";
                    msg += "  " + cands[i].name;
                    if (!cands[i].meta.empty())
                        msg += "  " + cands[i].meta;
                }
                (void)::write(STDOUT_FILENO, msg.data(), msg.size());
            }
        }
        (void)word;
        return out;
    }
    std::vector<std::string> complete_(std::string_view buf, std::size_t pos) {
        std::vector<std::string> out;
        if (pos > buf.size())
            pos = buf.size();
        auto ident = [](char c) {
            const auto u = static_cast<unsigned char>(c);
            return std::isalnum(u) != 0 || c == '-' || c == '?' || c == '!' || c == '*' ||
                   c == '/' || c == '>' || c == '<' || c == '=' || c == '_' || c == ':';
        };
        std::size_t start = pos;
        while (start > 0 && ident(buf[start - 1]))
            --start;
        const std::string word(buf.substr(start, pos - start));
        const std::string head(buf.substr(0, start));
        const std::string tail(buf.substr(pos));
        if (word.empty())
            return out;
        std::vector<CompletionCandidate> cands;
        if (word.starts_with(":")) {
            static constexpr std::string_view kCommands[] = {
                ":load",    ":reload", ":ws",      ":worldline", ":history", ":snapshot",
                ":restore", ":help",   ":type",    ":doc",       ":src",     ":propose",
                ":gate",    ":fuel",   ":context", ":ask",       ":focus",   ":undo",
                ":redo",    ":at",     ":print",   ":printer"};
            for (const auto cmd : kCommands)
                if (cmd.starts_with(word))
                    cands.push_back({std::string(cmd), {}, true});
            return finish_completions_(std::move(cands), word, head, tail, buf, pos);
        }
        if (in_require_string_(buf, pos)) {
            for (const auto& mod : std_modules_())
                if (mod.starts_with(word))
                    cands.push_back({mod, {}, false});
            return finish_completions_(std::move(cands), word, head, tail, buf, pos);
        }
        // Session bindings take priority over same-prefix primitives and the
        // exact binding is never replaced by a longer primitive name.
        std::vector<std::string> session_names;
        auto add_session = [&](const std::string& name) {
            if (!name.starts_with(word))
                return;
            session_names.push_back(name);
            cands.push_back({name, completion_meta_(name), true});
        };
        for (const auto& [name, def] : defs_)
            add_session(name);
        for (const auto& [name, sig] : type_sigs_)
            add_session(name);
        for (const auto& [name, sig] : explicit_sigs_)
            add_session(name);
        const bool exact_session =
            defs_.contains(word) || type_sigs_.contains(word) || explicit_sigs_.contains(word);
        if (exact_session) {
            cands.erase(std::remove_if(cands.begin(), cands.end(),
                                       [&](const CompletionCandidate& c) {
                                           return !(c.session && c.name == word);
                                       }),
                        cands.end());
            return finish_completions_(std::move(cands), word, head, tail, buf, pos);
        }
        auto name_present = [&](const std::string& name) {
            for (const auto& c : cands)
                if (c.name == name)
                    return true;
            return false;
        };
        for (const auto& name : exports_())
            if (name.starts_with(word) && !name_present(name))
                cands.push_back({name, completion_meta_(name), false});
        const auto& prims = cs_.evaluator().primitives();
        for (std::size_t slot = 0; slot < prims.slot_count(); ++slot) {
            const std::string name(prims.name_for_slot(slot));
            if (!name.starts_with(word))
                continue;
            bool shadowed = false;
            for (const auto& sess : session_names)
                if (name.starts_with(sess)) {
                    shadowed = true;
                    break;
                }
            if (shadowed || name_present(name))
                continue;
            cands.push_back({name, completion_meta_(name), false});
        }
        return finish_completions_(std::move(cands), word, head, tail, buf, pos);
    }
    static bool in_require_string_(std::string_view buf, std::size_t pos) {
        int quotes = 0;
        std::size_t open = 0;
        for (std::size_t i = 0; i < pos && i < buf.size(); ++i) {
            if (static_cast<unsigned char>(buf[i]) == 92 && i + 1 < pos) {
                ++i;
                continue;
            }
            if (buf[i] == '"') {
                ++quotes;
                open = i;
            }
        }
        if (quotes % 2 == 0)
            return false;
        auto head = buf.substr(0, open);
        while (!head.empty() && std::isspace(static_cast<unsigned char>(head.back())))
            head.remove_suffix(1);
        return head.ends_with("(require");
    }
    // #5261: the scan itself lives in module_search.hh so the language
    // server's require completion lists exactly these modules.
    std::vector<std::string> std_modules_() const {
        std::vector<std::string> out;
        for (const auto& [spec, path] : module_search::std_module_files()) {
            (void)path;
            out.push_back(spec);
        }
        return out;
    }
    // Names installed by a required module: read the module's own file and
    // take its top-level (export …) form. Cached per module.
    std::vector<std::string> module_exports_(const std::string& mod) {
        if (const auto hit = export_cache_.find(mod); hit != export_cache_.end())
            return hit->second;
        std::vector<std::string> out;
        std::vector<std::filesystem::path> dirs{std::filesystem::path("lib/std")};
        if (const char* rt = ::aura::config::raw(::aura::config::Key::AURA_RUNTIME_DIR); rt && *rt)
            dirs.emplace_back(std::filesystem::path(rt) / "lib" / "std");
        for (const auto& dir : dirs) {
            std::ifstream in(dir / (mod + ".aura"));
            if (!in)
                continue;
            const std::string src((std::istreambuf_iterator<char>(in)),
                                  std::istreambuf_iterator<char>());
            const auto pos = src.find("(export");
            if (pos == std::string::npos)
                break;
            std::size_t i = pos + 7;
            while (i < src.size() && src[i] != ')') {
                while (i < src.size() && std::isspace(static_cast<unsigned char>(src[i])))
                    ++i;
                if (i >= src.size() || src[i] == ')')
                    break;
                if (src[i] == ';') {
                    while (i < src.size() && src[i] != '\n')
                        ++i;
                    continue;
                }
                const std::size_t start = i;
                while (i < src.size() && !std::isspace(static_cast<unsigned char>(src[i])) &&
                       src[i] != ')')
                    ++i;
                if (i > start)
                    out.emplace_back(src.substr(start, i - start));
            }
            if (!out.empty())
                break;
        }
        export_cache_[mod] = out;
        return out;
    }
    const std::vector<std::string>& exports_() {
        std::vector<std::string> mods{"list", "string", "hash", "math"};
        for (const auto& m : required_mods_)
            mods.push_back(m);
        std::sort(mods.begin(), mods.end());
        mods.erase(std::unique(mods.begin(), mods.end()), mods.end());
        std::string key;
        for (const auto& m : mods)
            key += m + ",";
        if (key == exports_key_)
            return exports_cache_;
        exports_key_ = key;
        exports_cache_.clear();
        for (const auto& m : mods)
            for (const auto& n : module_exports_(m))
                exports_cache_.push_back(n);
        std::sort(exports_cache_.begin(), exports_cache_.end());
        exports_cache_.erase(std::unique(exports_cache_.begin(), exports_cache_.end()),
                             exports_cache_.end());
        return exports_cache_;
    }
    // The modules this session loaded through (require "std/X" ...).
    void note_requires_(std::string_view code) {
        std::size_t p = 0;
        while ((p = code.find("(require", p)) != std::string_view::npos) {
            p += 8;
            while (p < code.size() && std::isspace(static_cast<unsigned char>(code[p])))
                ++p;
            if (p >= code.size() || code[p] != '"')
                continue;
            ++p;
            const std::size_t start = p;
            while (p < code.size() && code[p] != '"')
                ++p;
            std::string mod(code.substr(start, p - start));
            if (mod.starts_with("std/"))
                mod = mod.substr(4);
            if (!mod.empty() && required_mods_.insert(mod).second) {
                exports_key_.clear();
                std_type_sigs_.clear();
                std_type_loaded_ = false;
            }
        }
    }
    // Issue #5038: a grey hint for the word being typed at the end of the
    // buffer: the primitive's arity, else the binding's type. Cached per
    // word so a keystroke does not re-run the checker for the same text.
    char* hint_(const char* buf, int* color, int* bold) {
        if (!buf)
            return nullptr;
        const std::string_view line(buf);
        const std::size_t end = line.size();
        std::size_t start = end;
        auto ident = [](char c) {
            const auto u = static_cast<unsigned char>(c);
            return std::isalnum(u) != 0 || c == '-' || c == '?' || c == '!' || c == '*' ||
                   c == '/' || c == '>' || c == '<' || c == '=' || c == '_';
        };
        while (start > 0 && ident(line[start - 1]))
            --start;
        if (start == end)
            return nullptr;
        const std::string word(line.substr(start, end - start));
        if (const auto hit = hint_cache_.find(word); hit != hint_cache_.end())
            return hit->second.empty() ? nullptr : ::strdup(hit->second.c_str());
        std::string hint;
        const auto& prims = cs_.evaluator().primitives();
        const auto slot = prims.slot_for_name(word);
        if (slot < prims.slot_count()) {
            const auto arity = prims.meta_for_slot(slot).arity;
            hint = arity == 255 ? "  " + word + "/*" : "  " + word + "/" + std::to_string(arity);
        } else if (defs_.contains(word)) {
            // Only names this session defined: a bare unknown word must not
            // draw a checker guess.
            if (const auto ty = type_of_(word); ty != "unknown")
                hint = "  : " + ty;
        }
        if (color)
            *color = 90; // bright black
        if (bold)
            *bold = 0;
        hint_cache_[word] = hint;
        return hint.empty() ? nullptr : ::strdup(hint.c_str());
    }
    // Issue #6277: type expressions are shared by define echoes, :type and
    // the session signature cache. Parse the checker's `(A B -> C)` shape and
    // the v2 `(-> A B C)` / `(List T)` shape into one display/inject form.
    struct TypeNode {
        bool func = false;
        bool paren = false;
        std::string atom;
        std::vector<TypeNode> parts; // func: args..., ret last; paren: items
    };
    static TypeNode type_node_from_elems_(std::vector<TypeNode> elems) {
        std::size_t arrow = elems.size();
        for (std::size_t i = 0; i < elems.size(); ++i) {
            if (!elems[i].func && !elems[i].paren && elems[i].atom == "->") {
                arrow = i;
                break;
            }
        }
        if (arrow == elems.size()) {
            if (elems.size() == 1)
                return std::move(elems[0]);
            TypeNode n;
            n.paren = true;
            n.parts = std::move(elems);
            return n;
        }
        TypeNode n;
        n.func = true;
        if (arrow == 0) {
            if (elems.size() <= 1) {
                n.func = false;
                n.atom = "Any";
                return n;
            }
            for (std::size_t i = 1; i + 1 < elems.size(); ++i)
                n.parts.push_back(std::move(elems[i]));
            n.parts.push_back(std::move(elems.back()));
            return n;
        }
        for (std::size_t i = 0; i < arrow; ++i)
            n.parts.push_back(std::move(elems[i]));
        if (arrow + 1 < elems.size()) {
            n.parts.push_back(std::move(elems[arrow + 1]));
        } else {
            TypeNode any;
            any.atom = "Any";
            n.parts.push_back(std::move(any));
        }
        return n;
    }
    static TypeNode parse_type_cursor_(std::string_view s, std::size_t& p) {
        auto skip = [&] {
            while (p < s.size() && std::isspace(static_cast<unsigned char>(s[p])))
                ++p;
        };
        skip();
        if (p < s.size() && s[p] == '(') {
            ++p;
            std::vector<TypeNode> elems;
            while (true) {
                skip();
                if (p >= s.size())
                    break;
                if (s[p] == ')') {
                    ++p;
                    break;
                }
                elems.push_back(parse_type_cursor_(s, p));
            }
            return type_node_from_elems_(std::move(elems));
        }
        if (p + 1 < s.size() && s[p] == '-' && s[p + 1] == '>') {
            p += 2;
            TypeNode n;
            n.atom = "->";
            return n;
        }
        const std::size_t b = p;
        while (p < s.size()) {
            if (std::isspace(static_cast<unsigned char>(s[p])) || s[p] == '(' || s[p] == ')')
                break;
            if (p + 1 < s.size() && s[p] == '-' && s[p + 1] == '>')
                break;
            ++p;
        }
        if (p == b && p < s.size())
            ++p; // safety: consume an unexpected char
        TypeNode n;
        n.atom = std::string(s.substr(b, p - b));
        return n;
    }
    static TypeNode parse_type_text_(std::string_view text) {
        std::vector<TypeNode> elems;
        std::size_t p = 0;
        while (true) {
            while (p < text.size() && std::isspace(static_cast<unsigned char>(text[p])))
                ++p;
            if (p >= text.size())
                break;
            elems.push_back(parse_type_cursor_(text, p));
        }
        return type_node_from_elems_(std::move(elems));
    }
    static std::string render_type_display_(const TypeNode& n, bool collapse_single) {
        if (!n.atom.empty())
            return n.atom;
        if (!n.func) {
            if (n.parts.empty())
                return "Any";
            std::string out = "(";
            for (std::size_t i = 0; i < n.parts.size(); ++i) {
                if (i > 0)
                    out += ' ';
                out += render_type_display_(n.parts[i], collapse_single);
            }
            return out + ")";
        }
        // A homogeneous unary chain ending in Any is the checker's encoding of
        // (list …). Collapse it to (List T) for display.
        if (n.parts.size() == 2) {
            std::vector<const TypeNode*> elems;
            const TypeNode* cur = &n;
            while (cur->func && cur->parts.size() == 2) {
                elems.push_back(&cur->parts[0]);
                cur = &cur->parts[1];
            }
            if ((collapse_single || elems.size() >= 2) && cur->atom == "Any" && !elems.empty()) {
                const std::string first = render_type_display_(*elems[0], collapse_single);
                bool same = true;
                for (const auto* e : elems) {
                    if (render_type_display_(*e, collapse_single) != first) {
                        same = false;
                        break;
                    }
                }
                if (same)
                    return "(List " + first + ")";
            }
        }
        std::string args;
        for (std::size_t i = 0; i + 1 < n.parts.size(); ++i) {
            if (i > 0)
                args += ' ';
            std::string a = render_type_display_(n.parts[i], collapse_single);
            if (n.parts[i].func && !a.starts_with("("))
                a = "(" + a + ")";
            args += a;
        }
        const std::string ret = render_type_display_(n.parts.back(), collapse_single);
        return args.empty() ? "-> " + ret : args + " -> " + ret;
    }
    static std::string render_type_v2_(const TypeNode& n) {
        if (!n.atom.empty())
            return n.atom;
        if (!n.func) {
            std::string out = "(";
            for (std::size_t i = 0; i < n.parts.size(); ++i) {
                if (i > 0)
                    out += ' ';
                out += render_type_v2_(n.parts[i]);
            }
            return out + ")";
        }
        std::string out = "(->";
        for (std::size_t i = 0; i + 1 < n.parts.size(); ++i)
            out += " " + render_type_v2_(n.parts[i]);
        out += " " + render_type_v2_(n.parts.back()) + ")";
        return out;
    }
    static std::string canonical_type_(std::string_view raw, bool collapse_single = false) {
        std::string text(raw);
        while (!text.empty() && std::isspace(static_cast<unsigned char>(text.front())))
            text.erase(text.begin());
        while (!text.empty() && std::isspace(static_cast<unsigned char>(text.back())))
            text.pop_back();
        if (text.empty())
            return "unknown";
        // declare-type stores v1 "params|ret"; normalize to an arrow.
        if (const auto pipe = text.find('|');
            pipe != std::string::npos && text.find('(') == std::string::npos)
            text = text.substr(0, pipe) + " -> " + text.substr(pipe + 1);
        TypeNode node = parse_type_text_(text);
        const std::string out = render_type_display_(node, collapse_single);
        return out.empty() ? "unknown" : out;
    }
    static std::string injectable_type_(std::string_view display) {
        TypeNode node = parse_type_text_(display);
        return render_type_v2_(node);
    }
    static void capitalize_schema_atoms_(TypeNode& n) {
        if (!n.atom.empty()) {
            static constexpr std::pair<std::string_view, std::string_view> kMap[] = {
                {"int", "Int"},   {"bool", "Bool"}, {"string", "String"}, {"float", "Float"},
                {"void", "Void"}, {"any", "Any"},   {"list", "List"},     {"vector", "Vector"},
                {"pair", "Pair"}, {"fn", "Fn"},     {"hash", "Hash"},
            };
            for (const auto& [lower, display] : kMap) {
                if (n.atom == lower) {
                    n.atom = display;
                    break;
                }
            }
        }
        for (auto& part : n.parts)
            capitalize_schema_atoms_(part);
    }
    static std::string canonical_schema_(std::string_view schema) {
        TypeNode node = parse_type_text_(schema);
        capitalize_schema_atoms_(node);
        return render_type_display_(node, false);
    }
    static std::string trim_copy_(std::string_view s) {
        while (!s.empty() && std::isspace(static_cast<unsigned char>(s.front())))
            s.remove_prefix(1);
        while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back())))
            s.remove_suffix(1);
        return std::string(s);
    }
    static bool char_literal_input_(std::string_view s) {
        const std::string t = trim_copy_(s);
        if (!t.starts_with("#\\") || t.size() <= 2)
            return false;
        if (t.size() == 3)
            return true; // single-character forms, including parentheses and space
        for (std::size_t i = 2; i < t.size(); ++i) {
            const char c = t[i];
            if (std::isspace(static_cast<unsigned char>(c)) || c == '(' || c == ')')
                return false;
        }
        return true;
    }
    static std::string char_literal_text_(std::int64_t cp) {
        static constexpr std::pair<std::int64_t, std::string_view> kNamed[] = {
            {0, "#\\nul"},      {7, "#\\alarm"},  {8, "#\\backspace"}, {9, "#\\tab"},
            {10, "#\\newline"}, {11, "#\\vtab"},  {12, "#\\page"},     {13, "#\\return"},
            {27, "#\\escape"},  {32, "#\\space"}, {127, "#\\delete"},
        };
        for (const auto& [code, name] : kNamed) {
            if (cp == code)
                return std::string(name);
        }
        if (cp >= 32 && cp <= 126)
            return "#\\" + std::string(1, static_cast<char>(cp));
        std::string out = "#\\x";
        std::uint64_t v = cp > 0 ? static_cast<std::uint64_t>(cp) : 0;
        static constexpr char kHex[] = "0123456789abcdef";
        std::string digits;
        do {
            digits.insert(digits.begin(), kHex[v & 0xF]);
            v >>= 4;
        } while (v != 0);
        return out + digits;
    }
    struct TypeInfo {
        std::string type = "unknown";
        bool unbound = false;
    };
    TypeInfo type_info_(std::string_view code, bool collapse_single = false) {
        TypeInfo out;
        if (char_literal_input_(code)) {
            out.type = "Char";
            return out;
        }
        const auto tr = cs_.typecheck_full(code);
        for (const auto& d : tr.diagnostics) {
            if (d.kind == aura::diag::ErrorKind::UnboundVariable) {
                out.unbound = true;
                break;
            }
        }
        constexpr std::string_view tag = "type: ";
        if (!tr.output.starts_with(tag)) {
            out.type = "unknown";
            return out;
        }
        const auto nl = tr.output.find('\n');
        const auto end = nl == std::string::npos ? tr.output.size() : nl;
        const std::string raw = tr.output.substr(tag.size(), end - tag.size());
        const bool bare_var =
            raw.starts_with("__t") && raw.find_first_of(" ()[]->") == std::string::npos;
        if (raw.empty() || bare_var || raw == "?") {
            out.type = out.unbound ? "undefined" : "unknown";
            return out;
        }
        out.type = canonical_type_(raw, collapse_single);
        // An annotated lambda reports spurious UnboundVariable notes for its
        // annotation names while still producing the concrete function type;
        // only an Any result with an unbound name is genuinely undefined.
        if (out.unbound && out.type == "Any")
            out.type = "undefined";
        return out;
    }
    // Issue #5043: the type the checker reports for this phrase, or
    // "unknown" when it cannot give one. No new inference here.
    std::string type_of_(std::string_view code) {
        std::string trimmed(code);
        while (!trimmed.empty() && std::isspace(static_cast<unsigned char>(trimmed.front())))
            trimmed.erase(trimmed.begin());
        while (!trimmed.empty() && std::isspace(static_cast<unsigned char>(trimmed.back())))
            trimmed.pop_back();
        if (bare_ident_(trimmed)) {
            if (auto sig = lookup_type_sig_(trimmed); sig && *sig != "unknown")
                return *sig;
        }
        return type_info_(code).type;
    }
    void remember_session_type_(const std::string& name, const std::string& display) {
        if (name.empty() || display.empty() || display == "unknown" || display == "undefined")
            return;
        type_sigs_[name] = display;
        cs_.evaluator().set_declared_type_sig(name, injectable_type_(display));
        hint_cache_.erase(name);
    }
    void load_std_type_sigs_() {
        if (std_type_loaded_)
            return;
        std_type_loaded_ = true;
        std::vector<std::string> mods{"list", "string", "hash", "math"};
        for (const auto& m : required_mods_)
            mods.push_back(m);
        std::vector<std::filesystem::path> dirs{std::filesystem::path("lib/std")};
        if (const char* rt = ::aura::config::raw(::aura::config::Key::AURA_RUNTIME_DIR); rt && *rt)
            dirs.emplace_back(std::filesystem::path(rt) / "lib" / "std");
        for (const auto& mod : mods) {
            for (const auto& dir : dirs) {
                std::ifstream in(dir / (mod + ".aura-type"));
                if (!in)
                    continue;
                std::string line;
                while (std::getline(in, line)) {
                    while (!line.empty() && std::isspace(static_cast<unsigned char>(line.back())))
                        line.pop_back();
                    if (line.empty() || line.starts_with(";;"))
                        continue;
                    const auto colon = line.find(':');
                    if (colon == std::string::npos)
                        continue;
                    std::string name = line.substr(0, colon);
                    std::string rest = line.substr(colon + 1);
                    while (!name.empty() && std::isspace(static_cast<unsigned char>(name.back())))
                        name.pop_back();
                    while (!rest.empty() && std::isspace(static_cast<unsigned char>(rest.front())))
                        rest.erase(rest.begin());
                    if (!name.empty() && !rest.empty() && !std_type_sigs_.contains(name))
                        std_type_sigs_[name] = canonical_type_(rest);
                }
                break;
            }
        }
    }
    std::optional<std::string> lookup_type_sig_(const std::string& name) {
        if (const auto it = explicit_sigs_.find(name); it != explicit_sigs_.end())
            return it->second;
        if (const auto it = type_sigs_.find(name); it != type_sigs_.end())
            return it->second;
        const auto& prims = cs_.evaluator().primitives();
        const auto slot = prims.slot_for_name(name);
        if (slot < prims.slot_count()) {
            const auto& schema = prims.meta_for_slot(slot).schema;
            if (!schema.empty())
                return canonical_schema_(schema);
        }
        if (const auto sig = cs_.evaluator().declared_type_sig(name); sig && !sig->empty())
            return canonical_type_(*sig);
        return std::nullopt;
    }
    std::optional<std::string> lookup_std_type_sig_(const std::string& name) {
        load_std_type_sigs_();
        if (const auto it = std_type_sigs_.find(name); it != std_type_sigs_.end())
            return it->second;
        return std::nullopt;
    }
    static bool bare_ident_(std::string_view s) {
        if (s.empty())
            return false;
        for (const char c : s) {
            const auto u = static_cast<unsigned char>(c);
            if (std::isalnum(u) == 0 && c != '-' && c != '?' && c != '!' && c != '*' && c != '/' &&
                c != '>' && c != '<' && c != '=' && c != '_')
                return false;
        }
        return true;
    }
    bool parse_explicit_decl_(const std::string& line, std::string& name, std::string& display) {
        const std::string_view s = line;
        std::size_t p = skip_ws(s, 0);
        if (p >= s.size() || s[p] != '(')
            return false;
        p = skip_ws(s, p + 1);
        const std::size_t kw_end = datum_end(s, p);
        if (s.substr(p, kw_end - p) != ":")
            return false;
        p = skip_ws(s, kw_end);
        const std::size_t name_end = datum_end(s, p);
        if (name_end <= p)
            return false;
        std::string nm(s.substr(p, name_end - p));
        if (nm.empty() || nm[0] == '(' || nm[0] == '[')
            return false;
        p = skip_ws(s, name_end);
        const std::size_t type_end = datum_end(s, p);
        if (type_end <= p)
            return false;
        const std::string display_out = canonical_type_(s.substr(p, type_end - p));
        if (display_out == "unknown")
            return false;
        name = std::move(nm);
        display = display_out;
        return true;
    }
    template <class R> void print_record_(const std::string& code, const R& r) {
        const bool char_lit = char_literal_input_(code);
        std::string wrote = "(";
        // #5239: a parse/eval failure wrote nothing. The old record listed
        // the names the splitter guessed from the broken text ("wrote" ("k")
        // for an unclosed (define (k x)).
        if (r) {
            for (const auto& n : repl_defined_names(code)) {
                if (wrote.size() > 1)
                    wrote += ' ';
                wrote += '"';
                wrote += repl_record_escape(n);
                wrote += '"';
            }
        }
        wrote += ')';
        std::string rec;
        if (!r) {
            const auto& d = r.error();
            rec = "(hash \"status\" \"error\" \"message\" \"";
            rec += repl_record_escape(d.message);
            rec += '"';
            if (d.location.line > 0) {
                rec += " \"line\" ";
                rec += std::to_string(d.location.line);
            }
            if (d.location.column > 0) {
                rec += " \"column\" ";
                rec += std::to_string(d.location.column);
            }
        } else {
            const auto& v = *r;
            // #5234: an uncaught error value is a failure, not a value. The
            // record used to say status ok value "car: not a pair" and the
            // editor overlay printed it as a result.
            const bool err_value =
                aura::compiler::types::is_error(v) && !aura::compiler::types::is_string(v);
            // A top-level define answers the driver with void: the per-form
            // face hands back the bound cell value, which is not the form's.
            const bool statement = !repl_defined_names(code).empty() && !err_value;
            if (err_value) {
                rec = "(hash \"status\" \"error\" \"message\" \"";
                rec += repl_record_escape(cs_.evaluator().soft_error_message(v));
                rec += '"';
            } else {
                std::string val;
                if (statement || aura::compiler::types::is_void(v))
                    val.clear();
                else if (char_lit && aura::compiler::types::is_int(v))
                    val = char_literal_text_(aura::compiler::types::as_int(v));
                else
                    val = format_(v);
                const std::string ty = (statement || aura::compiler::types::is_void(v))
                                           ? "void"
                                           : (char_lit ? "Char" : type_of_(code));
                rec = "(hash \"status\" \"ok\" \"value\" \"";
                rec += repl_record_escape(val);
                rec += "\" \"type\" \"";
                rec += repl_record_escape(ty);
                rec += '"';
            }
        }
        rec += " \"wrote\" ";
        rec += wrote;
        rec += " \"focus\" ";
        if (focus_)
            rec += '"' + repl_record_escape(*focus_) + '"';
        else
            rec += "#f";
        rec += ')';
        std::fprintf(stdout, "%s\n", rec.c_str());
        std::fflush(stdout);
    }
    void eval_and_print_(const std::string& line) {
        if (line.find('(') != std::string::npos) {
            const auto forms = split_forms(line);
            if (forms.size() > 1) {
                for (const auto& form : forms)
                    eval_and_print_(form.text);
                return;
            }
        }
        const bool char_lit = char_literal_input_(line);
        note_requires_(line);
        std::string decl_name;
        std::string decl_type;
        const bool has_decl = parse_explicit_decl_(line, decl_name, decl_type);
        auto r = cs_.eval(line);
        // Issue #5045: the last round's message, for :context.
        if (r)
            last_error_.clear();
        else
            last_error_ = r.error().message;
        const bool soft_error =
            r && aura::compiler::types::is_error(*r) && !aura::compiler::types::is_string(*r);
        std::optional<std::pair<std::string, Def>> def_info;
        std::string def_sig;
        if (r && !soft_error) {
            if (has_decl) {
                explicit_sigs_[decl_name] = decl_type;
                remember_session_type_(decl_name, decl_type);
            } else if (auto def = parse_define_line_(line)) {
                def_info = def;
                def_sig = infer_define_signature_(def->first, def->second);
                remember_session_type_(def->first, def_sig);
            }
        }
        // Issue #5043: the pipe face answers one evaluation with exactly one
        // record on stdout and nothing on stderr. A TTY keeps the human line
        // and adds the record only under AURA_REPL_RECORD.
        if (pipe_mode_ || ::aura::config::raw(::aura::config::Key::AURA_REPL_RECORD) != nullptr)
            print_record_(line, r);
        if (pipe_mode_)
            return;
        if (!r) {
            std::fprintf(stderr, "%s: error: %s\n", line.c_str(),
                         r.error().format_with_source(line).c_str());
            std::fflush(stderr);
            // Issue (lyapunov-fact demo 2026-07-28): emit an empty line
            // on stdout so the runner (one readline per eval) can proceed.
            std::fprintf(stdout, "\n");
            std::fflush(stdout);
            return;
        }
        if (has_decl && !soft_error) {
            std::fprintf(stdout, "\n");
            std::fflush(stdout);
            return;
        }
        if (def_info && !soft_error) {
            const std::string& name = def_info->first;
            const auto& d = def_info->second;
            if (d.is_fn) {
                std::fprintf(stdout, "%s : %s\n", name.c_str(), def_sig.c_str());
            } else {
                auto val = *r;
                if (aura::compiler::types::is_void(val)) {
                    if (auto bound = cs_.evaluator().top_env().lookup(name)) {
                        val = *bound;
                        if (aura::compiler::types::is_cell(val)) {
                            const auto ci = aura::compiler::types::as_cell_id(val);
                            if (ci < cs_.evaluator().cells().size())
                                val = cs_.evaluator().cells()[ci];
                        }
                    }
                }
                std::fprintf(stdout, "%s : %s = %s\n", name.c_str(), def_sig.c_str(),
                             format_(val).c_str());
            }
            std::fflush(stdout);
            return;
        }
        if (soft_error) {
            // Issue #5049: an error VALUE (a refused `set-code`, `(car 5)`)
            // printed a bare `<error>` and swallowed its cause.
            const std::string val = cs_.evaluator().soft_error_message(*r);
            std::fprintf(stdout, "- : unknown = %s\n", val.c_str());
            std::fflush(stdout);
            return;
        }
        if (aura::compiler::types::is_void(*r)) {
            // Void result (e.g. `set!`): still emit an empty line so the
            // runner's per-form readline gets a response.
            std::fprintf(stdout, "\n");
            std::fflush(stdout);
            return;
        }
        // Issue #5038: the TTY prints the checker's type with the value,
        // in the OCaml shape: "- : Int = 3".
        std::string ty = type_of_(line);
        std::string out_val = format_(*r);
        if (char_lit && aura::compiler::types::is_int(*r)) {
            ty = "Char";
            out_val = char_literal_text_(aura::compiler::types::as_int(*r));
        }
        std::fprintf(stdout, "- : %s = %s\n", ty.c_str(), out_val.c_str());
        std::fflush(stdout);
    }
    void run() {
        const bool is_tty = ::isatty(STDIN_FILENO) != 0;
        pipe_mode_ = !is_tty; // Issue #5043
        // Issue #2292 / lyapunov-fact: pipe-mode drivers send forms one line
        // at a time over a long-lived subprocess PIPE. linenoise's non-TTY
        // path hangs on such pipes (no response, no prompt). Use plain
        // getline + fprintf for pipe mode; keep linenoise only for real TTYs.
        if (!is_tty) {
            std::string pending;
            auto trim_trailing = [](std::string& s) {
                while (!s.empty() && (s.back() == '\n' || s.back() == '\r'))
                    s.pop_back();
            };
            std::string line;
            while (std::getline(std::cin, line)) {
                if (line == "(quit)" || line == "(exit)") {
                    pending.clear();
                    break;
                }
                if (pending.empty() && line.empty())
                    continue;
                if (line.front() == ':') {
                    if (!pending.empty()) {
                        trim_trailing(pending);
                        eval_and_print_(pending);
                        pending.clear();
                    }
                    command_(line);
                    continue;
                }
                pending += line;
                pending += '\n';
                if (repl_phrase_incomplete(pending))
                    continue;
                trim_trailing(pending);
                const std::string phrase = pending;
                pending.clear();
                eval_and_print_(phrase);
            }
            if (!pending.empty()) {
                trim_trailing(pending);
                eval_and_print_(pending);
            }
            return;
        }
        const char* home = std::getenv("HOME");
        if (!home)
            home = ".";
        history_path_ = std::string(home) + "/.config/aura/history";
        std::filesystem::create_directories(std::filesystem::path(history_path_).parent_path());
        linenoiseHistoryLoad(history_path_.c_str());
        // Issue #5036: the banner carries the same version token as
        // `aura --version` and the same tagline as `aura --help`. The old
        // hand-written "v0.2" never moved with AURA_BUILD_VERSION.
        std::fprintf(stdout, "aura %s \u2014 an AI-native Lisp\n", AURA_BUILD_VERSION);
        std::fprintf(stdout, "  (quit) to exit, Ctrl+D for EOF, :help for REPL commands\n");
        std::fflush(stdout);
        // Issue #5039: keep reading while the phrase is open, with a `..`
        // prompt, and evaluate the joined lines once. Ctrl-C (errno EAGAIN)
        // drops the open phrase; Ctrl-D keeps its end-of-file meaning.
        std::string pending;
        while (true) {
            errno = 0;
            prompt_buf_ = prompt_();
            char* raw = linenoise(pending.empty() ? prompt_buf_.c_str() : ".. ");
            if (!raw) {
                last_completion_key_.clear();
                if (errno == EAGAIN) {
                    pending.clear();
                    continue;
                }
                break;
            }
            last_completion_key_.clear();
            std::string line(raw);
            std::free(raw);
            if (line == "(quit)" || line == "(exit)") {
                pending.clear();
                break;
            }
            if (pending.empty() && line.empty())
                continue;
            if (!pending.empty() && !line.empty() && line.front() == ':') {
                std::fprintf(stdout, "abandoned unfinished input; running command\n");
                std::fflush(stdout);
                pending.clear();
                linenoiseHistoryAdd(line.c_str());
                command_(line);
                continue;
            }
            if (pending.empty() && line.front() == ':') {
                linenoiseHistoryAdd(line.c_str());
                command_(line);
                continue;
            }
            pending += line;
            pending += '\n';
            if (repl_phrase_incomplete(pending))
                continue;
            while (!pending.empty() && (pending.back() == '\n' || pending.back() == '\r'))
                pending.pop_back();
            std::string phrase = pending;
            pending.clear();
            linenoiseHistoryAdd(phrase.c_str());
            eval_and_print_(phrase);
        }
        std::fprintf(stdout, "\n");
        std::fflush(stdout);
    }
    // ── Issue #4911: hot reload + worldline commands ─────────────────────
    // `:load FILE` evaluates every top-level form and remembers each define's
    // text; `:reload [FILE]` re-reads it and only touches defines whose text
    // changed (via mutate:rebind, so live data such as generated prices stays
    // bound). Top-level expressions are not re-run on :reload.
    struct Form {
        std::string text;
        int line = 1;
    };
    struct Def {
        std::string file;
        int line = 0;
        std::string text;  // whitespace-normalized define form
        std::string value; // rebind payload: value expr, or (lambda …) for sugar
        bool is_fn = false;
        std::string src; // the define form as written (re-evaluated on redefine)
    };
    // Split source into balanced top-level forms (strings, ; and #| |#
    // comments, and #\x character literals are skipped).
    static std::vector<Form> split_forms(std::string_view src) {
        std::vector<Form> out;
        int depth = 0, line = 1, start_line = 1;
        std::size_t start = std::string_view::npos;
        for (std::size_t i = 0; i < src.size(); ++i) {
            const char c = src[i];
            if (c == '\n') {
                ++line;
                continue;
            }
            if (c == ';') {
                while (i + 1 < src.size() && src[i + 1] != '\n')
                    ++i;
                continue;
            }
            if (c == '#' && i + 1 < src.size() && src[i + 1] == '|') {
                for (i += 2; i + 1 < src.size() && !(src[i] == '|' && src[i + 1] == '#'); ++i)
                    if (src[i] == '\n')
                        ++line;
                ++i;
                continue;
            }
            if (std::isspace(static_cast<unsigned char>(c)) && depth == 0)
                continue;
            if (start == std::string_view::npos) {
                start = i;
                start_line = line;
            }
            if (c == '#' && i + 2 < src.size() && src[i + 1] == '\\') {
                i += 2;
                continue;
            }
            if (c == '"') {
                for (++i; i < src.size() && src[i] != '"'; ++i) {
                    if (src[i] == '\\')
                        ++i;
                    else if (src[i] == '\n')
                        ++line;
                }
            } else if (c == '(' || c == '[') {
                ++depth;
            } else if (c == ')' || c == ']') {
                --depth;
            }
            const bool atom_end =
                depth == 0 &&
                (i + 1 >= src.size() || std::isspace(static_cast<unsigned char>(src[i + 1])) ||
                 src[i + 1] == '(' || src[i + 1] == ')' || src[i + 1] == ';');
            const bool prefix = c == '\'' || c == '`' || c == ',' || c == '@' || c == '#';
            if (depth <= 0 && (c == ')' || c == ']' || c == '"' || (atom_end && !prefix))) {
                out.push_back({std::string(src.substr(start, i + 1 - start)), start_line});
                start = std::string_view::npos;
                depth = 0;
            }
        }
        if (start != std::string_view::npos)
            out.push_back({std::string(src.substr(start)), start_line});
        return out;
    }
    // Collapse whitespace outside strings so re-indenting is not a "change".
    static std::string normalize(std::string_view s) {
        std::string out;
        bool space = false;
        for (std::size_t i = 0; i < s.size(); ++i) {
            const char c = s[i];
            if (c == ';') {
                while (i + 1 < s.size() && s[i + 1] != '\n')
                    ++i;
                space = true;
                continue;
            }
            if (c == '"') {
                if (space && !out.empty())
                    out += ' ';
                space = false;
                out += c;
                for (++i; i < s.size() && s[i] != '"'; ++i) {
                    out += s[i];
                    if (s[i] == '\\' && i + 1 < s.size())
                        out += s[++i];
                }
                if (i < s.size())
                    out += '"';
                continue;
            }
            if (std::isspace(static_cast<unsigned char>(c))) {
                space = true;
                continue;
            }
            if (space && !out.empty() && out.back() != '(' && c != ')')
                out += ' ';
            space = false;
            out += c;
        }
        return out;
    }
    // Skip whitespace/comments; return index of next token start.
    static std::size_t skip_ws(std::string_view s, std::size_t i) {
        while (i < s.size()) {
            if (std::isspace(static_cast<unsigned char>(s[i]))) {
                ++i;
            } else if (s[i] == ';') {
                while (i < s.size() && s[i] != '\n')
                    ++i;
            } else {
                break;
            }
        }
        return i;
    }
    // End index (exclusive) of the datum starting at i.
    static std::size_t datum_end(std::string_view s, std::size_t i) {
        if (i >= s.size())
            return i;
        if (s[i] == '(' || s[i] == '[') {
            int d = 0;
            for (; i < s.size(); ++i) {
                if (s[i] == '"') {
                    for (++i; i < s.size() && s[i] != '"'; ++i)
                        if (s[i] == '\\')
                            ++i;
                } else if (s[i] == ';') {
                    while (i < s.size() && s[i] != '\n')
                        ++i;
                } else if (s[i] == '#' && i + 2 < s.size() && s[i + 1] == '\\') {
                    i += 2;
                } else if (s[i] == '(' || s[i] == '[') {
                    ++d;
                } else if ((s[i] == ')' || s[i] == ']') && --d == 0) {
                    return i + 1;
                }
            }
            return s.size();
        }
        while (i < s.size() && !std::isspace(static_cast<unsigned char>(s[i])) && s[i] != '(' &&
               s[i] != ')')
            ++i;
        return i;
    }
    // (define name expr) / (define (name . params) body…) → name + rebind value.
    static std::optional<std::pair<std::string, Def>> parse_define(const Form& f) {
        std::string_view s = f.text;
        std::size_t i = skip_ws(s, 0);
        if (i >= s.size() || s[i] != '(')
            return std::nullopt;
        i = skip_ws(s, i + 1);
        const std::size_t kw_end = datum_end(s, i);
        if (s.substr(i, kw_end - i) != "define")
            return std::nullopt;
        i = skip_ws(s, kw_end);
        Def d;
        d.line = f.line;
        d.src = f.text;
        d.text = normalize(s);
        std::string name;
        if (i < s.size() && s[i] == '(') {
            const std::size_t sig_end = datum_end(s, i);
            std::size_t j = skip_ws(s, i + 1);
            const std::size_t n_end = datum_end(s, j);
            name = std::string(s.substr(j, n_end - j));
            std::string_view ps = s.substr(n_end, sig_end - 1 - n_end);
            ps.remove_prefix(std::min(ps.size(), skip_ws(ps, 0)));
            // (define (f . rest) …) → (lambda rest …)
            std::string params =
                ps.starts_with(". ") ? std::string(ps.substr(2)) : "(" + std::string(ps) + ")";
            std::size_t body_end = s.rfind(')');
            if (body_end == std::string_view::npos || body_end < sig_end)
                return std::nullopt;
            d.value = "(lambda " + params + " " +
                      std::string(s.substr(sig_end, body_end - sig_end)) + ")";
            d.is_fn = true;
        } else {
            const std::size_t n_end = datum_end(s, i);
            name = std::string(s.substr(i, n_end - i));
            const std::size_t v = skip_ws(s, n_end);
            const std::size_t v_end = datum_end(s, v);
            d.value = std::string(s.substr(v, v_end - v));
            d.is_fn = d.value.starts_with("(lambda");
        }
        if (name.empty())
            return std::nullopt;
        return std::pair{std::move(name), std::move(d)};
    }
    std::optional<std::pair<std::string, Def>> parse_define_line_(const std::string& line) {
        for (const auto& form : split_forms(line)) {
            if (auto d = parse_define(form))
                return d;
        }
        return std::nullopt;
    }
    std::string infer_define_signature_(const std::string& name, const Def& def) {
        if (const auto it = explicit_sigs_.find(name); it != explicit_sigs_.end())
            return it->second;
        const bool collapse_single = !def.is_fn;
        const std::string wrapped = "(begin " + def.src + " " + name + ")";
        TypeInfo wi = type_info_(wrapped, collapse_single);
        std::string sig = wi.type;
        const bool poor = wi.unbound || sig == "unknown" || sig == "undefined" || sig == "Any" ||
                          sig.find('?') != std::string::npos;
        if (poor) {
            TypeInfo di = type_info_(def.value, collapse_single);
            if (!di.unbound && di.type != "unknown" && di.type != "undefined")
                sig = di.type;
        }
        if (sig.empty() || sig == "undefined")
            return "unknown";
        return sig;
    }
    static std::string quote_(std::string_view s) {
        std::string out = "\"";
        for (char c : s) {
            if (c == '"' || c == '\\')
                out += '\\';
            if (c == '\n') {
                out += "\\n";
                continue;
            }
            out += c;
        }
        return out + "\"";
    }
    // Evaluate without printing; returns "" on success, else the error text.
    // Issue #5241: `refused` reports the structured kind of a sandbox /
    // mutation refusal, so callers do not classify the displayed text.
    std::string eval_quiet_(const std::string& code, std::string* shown = nullptr,
                            bool* refused = nullptr) {
        auto r = cs_.eval(code);
        if (!r) {
            if (refused) {
                const auto kind = r.error().display_kind();
                *refused = kind == aura::diag::ErrorKind::EffectDenied ||
                           kind == aura::diag::ErrorKind::MutationRefused;
            }
            return r.error().format_with_source(code);
        }
        if (refused) {
            const bool err_value =
                aura::compiler::types::is_error(*r) && !aura::compiler::types::is_string(*r);
            const auto kind =
                err_value ? cs_.evaluator().error_value_kind(*r) : aura::diag::ErrorKind::TypeError;
            *refused = err_value && (kind == aura::diag::ErrorKind::EffectDenied ||
                                     kind == aura::diag::ErrorKind::MutationRefused);
        }
        if (shown && !aura::compiler::types::is_void(*r))
            *shown = format_(*r);
        return {};
    }
    static bool value_matches_printer_type_(const std::string& type,
                                            const aura::compiler::types::EvalValue& v) {
        if (type == "Int")
            return aura::compiler::types::is_int(v);
        if (type == "String")
            return aura::compiler::types::is_string(v);
        if (type == "Bool")
            return aura::compiler::types::is_bool(v);
        if (type == "Float")
            return aura::compiler::types::is_float(v);
        if (type == "Symbol")
            return aura::compiler::types::is_symbol(v);
        if (type == "Keyword")
            return aura::compiler::types::is_keyword(v);
        if (type == "Vector")
            return aura::compiler::types::is_vector(v);
        if (type == "Hash")
            return aura::compiler::types::is_hash(v);
        if (type == "Pair" || type == "List")
            return aura::compiler::types::is_pair(v) || aura::compiler::types::is_void(v);
        if (type == "Fn" || type == "Closure" || type == "Function" || type == "Procedure")
            return aura::compiler::types::is_closure(v) || aura::compiler::types::is_primitive(v);
        if (type == "Void")
            return aura::compiler::types::is_void(v);
        if (type == "Any" || type == "Dynamic")
            return true;
        return false;
    }
    std::optional<std::string> custom_print_(const aura::compiler::types::EvalValue& v) {
        if (printers_.empty())
            return std::nullopt;
        auto& ev = cs_.evaluator();
        auto attempt = [&](const std::string& fn_name) -> std::optional<std::string> {
            auto bound = ev.top_env().lookup(fn_name);
            if (!bound)
                return std::nullopt;
            auto fn = *bound;
            if (aura::compiler::types::is_cell(fn)) {
                const auto ci = aura::compiler::types::as_cell_id(fn);
                if (ci >= ev.cells().size())
                    return std::nullopt;
                fn = ev.cells()[ci];
            }
            if (!aura::compiler::types::is_closure(fn))
                return std::nullopt;
            const aura::compiler::types::EvalValue arg = v;
            auto result =
                ev.apply_closure(aura::compiler::types::as_closure_id(fn),
                                 std::span<const aura::compiler::types::EvalValue>(&arg, 1));
            if (!result)
                return std::nullopt;
            if (aura::compiler::types::is_error(*result) &&
                !aura::compiler::types::is_string(*result))
                return std::nullopt;
            if (!aura::compiler::types::is_string(*result))
                return std::nullopt;
            const std::string rendered =
                aura::compiler::format_value(*result, ev.primitives().string_heap(), ev.pairs());
            if (rendered.size() < 2 || rendered.front() != '"' || rendered.back() != '"')
                return std::nullopt;
            return rendered.substr(1, rendered.size() - 2);
        };
        for (const auto& [type, fn] : printers_) {
            if (type == "Any" || type == "Dynamic")
                continue;
            if (value_matches_printer_type_(type, v))
                if (auto out = attempt(fn); out)
                    return out;
        }
        for (const auto& [type, fn] : printers_) {
            if (type != "Any" && type != "Dynamic")
                continue;
            if (auto out = attempt(fn); out)
                return out;
        }
        return std::nullopt;
    }
    std::string truncate_lines_(std::string s) const {
        if (print_lines_ <= 0)
            return s;
        std::size_t lines = 1;
        for (const char c : s)
            if (c == '\n')
                ++lines;
        if (lines <= static_cast<std::size_t>(print_lines_))
            return s;
        std::size_t pos = 0;
        for (int i = 0; i < print_lines_ && pos < s.size(); ++i) {
            pos = s.find('\n', pos);
            if (pos == std::string::npos)
                return s;
            ++pos;
        }
        const std::size_t remaining = lines - static_cast<std::size_t>(print_lines_);
        std::string out = s.substr(0, pos);
        if (!out.empty() && out.back() != '\n')
            out += '\n';
        return out + "... (" + std::to_string(remaining) + " more lines)";
    }
    std::string format_limited_(aura::compiler::types::EvalValue v, int depth,
                                const std::vector<std::string>& keywords,
                                const std::vector<std::string>& symbols) {
        auto& ev = cs_.evaluator();
        auto default_fmt = [&] {
            return aura::compiler::format_value(v, ev.primitives().string_heap(), ev.pairs(), 0,
                                                &ev.primitives(), keywords, ev.vector_heap(),
                                                symbols);
        };
        if (depth >= print_depth_ &&
            (aura::compiler::types::is_pair(v) || aura::compiler::types::is_vector(v)))
            return "...";
        if (aura::compiler::types::is_pair(v)) {
            std::vector<std::string> parts;
            auto cur = v;
            std::size_t shown = 0;
            std::size_t more = 0;
            bool malformed = false;
            const std::size_t max_items =
                print_length_ > 0 ? static_cast<std::size_t>(print_length_) : 0;
            while (aura::compiler::types::is_pair(cur)) {
                const auto idx = aura::compiler::types::as_pair_idx(cur);
                const auto car = ev.eval_pair_field_for_tier(idx, true);
                const auto cdr = ev.eval_pair_field_for_tier(idx, false);
                if (!car || !cdr) {
                    malformed = true;
                    break;
                }
                if (shown < max_items) {
                    parts.push_back(format_limited_(*car, depth + 1, keywords, symbols));
                    ++shown;
                } else {
                    ++more;
                }
                cur = *cdr;
            }
            if (more > 0)
                parts.push_back("... (" + std::to_string(more) + " more)");
            std::string result = "(";
            for (std::size_t i = 0; i < parts.size(); ++i) {
                if (i > 0)
                    result += ' ';
                result += parts[i];
            }
            if (malformed) {
                if (!parts.empty())
                    result += ' ';
                result += "...";
            } else if (!aura::compiler::types::is_pair(cur) &&
                       !aura::compiler::types::is_void(cur)) {
                if (!parts.empty())
                    result += " . ";
                result += format_limited_(cur, depth + 1, keywords, symbols);
            }
            return result + ")";
        }
        if (aura::compiler::types::is_vector(v)) {
            const auto idx = aura::compiler::types::as_vector_idx(v);
            const auto vecs = ev.vector_heap();
            if (idx >= vecs.size())
                return default_fmt();
            const auto& elems = vecs[idx];
            const std::size_t total = elems.size();
            const std::size_t keep =
                print_length_ > 0 ? std::min(total, static_cast<std::size_t>(print_length_)) : 0;
            std::string out = "#(";
            for (std::size_t i = 0; i < keep; ++i) {
                if (i > 0)
                    out += ' ';
                out += format_limited_(elems[i], depth + 1, keywords, symbols);
            }
            if (total > keep) {
                if (keep > 0)
                    out += ' ';
                out += "... (" + std::to_string(total - keep) + " more)";
            }
            return out + ")";
        }
        if (aura::compiler::types::is_string(v) && print_length_ > 0) {
            const std::string rendered = default_fmt();
            if (rendered.size() >= 2 && rendered.front() == '"' && rendered.back() == '"') {
                const std::string content = rendered.substr(1, rendered.size() - 2);
                if (content.size() > static_cast<std::size_t>(print_length_)) {
                    const std::size_t rem =
                        content.size() - static_cast<std::size_t>(print_length_);
                    return "\"" + content.substr(0, static_cast<std::size_t>(print_length_)) +
                           "... (" + std::to_string(rem) + " more chars)\"";
                }
            }
        }
        return default_fmt();
    }
    std::string format_(aura::compiler::types::EvalValue v) {
        if (auto custom = custom_print_(v); custom)
            return truncate_lines_(std::move(*custom));
        // Issue #5476: snapshot the append-only tables like main's fmt_val so
        // fiber bodies cannot reallocate them while this formats.
        const auto keywords = cs_.evaluator().keyword_table_snapshot();
        const auto symbols = cs_.evaluator().symbol_table_snapshot();
        return truncate_lines_(format_limited_(v, 0, keywords, symbols));
    }
    static std::optional<std::string> slurp_(const std::string& path) {
        std::FILE* f = std::fopen(path.c_str(), "rb");
        if (!f)
            return std::nullopt;
        std::string s;
        char buf[8192];
        for (std::size_t n; (n = std::fread(buf, 1, sizeof buf, f)) > 0;)
            s.append(buf, n);
        std::fclose(f);
        return s;
    }
    static std::string canon_(const std::string& p) {
        std::error_code ec;
        auto c = std::filesystem::weakly_canonical(p, ec);
        return ec ? p : c.string();
    }
    // Record (without evaluating) the defines of every file `file` requires,
    // so `:reload lib.aura` on a module that was loaded through (require …)
    // diffs against what is live and rebinds only the changed defines.
    void baseline_requires_(const std::string& file, const std::string& src, int depth = 0) {
        namespace fs = std::filesystem;
        if (depth > 32)
            return;
        const fs::path dir = fs::path(file).parent_path();
        for (auto& f : split_forms(src)) {
            if (!f.text.starts_with("(require"))
                continue;
            const auto a = f.text.find('"');
            const auto b = a == std::string::npos ? a : f.text.find('"', a + 1);
            if (b == std::string::npos)
                continue;
            const std::string spec = f.text.substr(a + 1, b - a - 1);
            std::string found;
            for (const fs::path& cand : {dir / spec, dir / (spec + ".aura")}) {
                std::error_code ec;
                if (fs::is_regular_file(cand, ec)) {
                    found = canon_(cand.string());
                    break;
                }
            }
            if (found.empty() || !baselined_.insert(found).second)
                continue;
            auto msrc = slurp_(found);
            if (!msrc)
                continue;
            for (auto& mf : split_forms(*msrc)) {
                auto d = parse_define(mf);
                if (!d || defs_.contains(d->first))
                    continue;
                d->second.file = found;
                def_order_.push_back(d->first);
                defs_[d->first] = std::move(d->second);
            }
            baseline_requires_(found, *msrc, depth + 1);
        }
    }

public:
    // `:load FILE` — evaluate every form, remember define texts. Returns false
    // when the file is missing or a form fails (later forms still run).
    bool load(const std::string& shown_path) {
        const std::string path = canon_(shown_path);
        auto src = slurp_(path);
        if (!src) {
            std::fprintf(stderr, ":load: cannot read %s\n", shown_path.c_str());
            std::fflush(stderr);
            return false;
        }
        last_file_ = path;
        bool ok = true;
        int defs = 0;
        for (auto& f : split_forms(*src)) {
            auto d = parse_define(f);
            if (auto err = eval_quiet_(f.text); !err.empty()) {
                std::fprintf(stderr, "%s:%d: error: %s\n", path.c_str(), f.line, err.c_str());
                ok = false;
                continue;
            }
            if (d) {
                d->second.file = path;
                if (!defs_.contains(d->first))
                    def_order_.push_back(d->first);
                defs_[d->first] = std::move(d->second);
                ++defs;
            }
        }
        baselined_.insert(path);
        baseline_requires_(path, *src);
        std::fprintf(stdout, "loaded %s: %d define(s)\n", shown_path.c_str(), defs);
        events_.push_back(std::format("load {} ({} define(s))", shown_path, defs));
        std::fflush(stdout);
        std::fflush(stderr);
        return ok;
    }
    // Replace the live binding of an existing define `name` with `def`.
    // Procedures go through mutate:rebind (every other live binding, e.g.
    // generated data, stays). A define that is not a live workspace node
    // (one that came in via (require …)) is redefined in place instead
    // (`redefined` = true); a sandbox denial stays an error. Values
    // (mutate :rebind is procedure-only) re-evaluate just this define.
    std::string apply_def_(const std::string& name, const Def& def, bool live_is_fn,
                           bool& redefined) {
        redefined = false;
        if (!def.is_fn || !live_is_fn)
            return eval_quiet_(def.src);
        // Only a define that is a node of the live workspace goes through
        // mutate:rebind. Once the program has a workspace (set-code), rebind
        // of a name outside it still answers #t, but a later ast:snapshot /
        // ast:restore + eval-current then lowers a stale node id (abort in
        // lower_flat_expr) — the kit's `:reload backtest.aura` + evolve!.
        std::string node;
        eval_quiet_("(qr:find-define " + quote_(name) + ")", &node);
        if (node.empty()) {
            auto err = eval_quiet_(def.src);
            redefined = err.empty();
            return err;
        }
        std::string shown;
        bool refused = false;
        auto err = eval_quiet_("(mutate :rebind " + quote_(name) + " " + quote_(def.value) +
                                   " \"repl :reload\")",
                               &shown, &refused);
        if (!err.empty() || shown == "#t")
            return err;
        if (refused)
            return "mutate:rebind refused: " + shown;
        err = eval_quiet_(def.src);
        redefined = err.empty();
        return err;
    }
    // `:reload [FILE]` — rebind changed defines, add new ones, keep the rest.
    bool reload(std::string path) {
        path = path.empty() ? last_file_ : canon_(path);
        if (path.empty()) {
            std::fprintf(stderr, ":reload: no file loaded yet (use :load FILE)\n");
            std::fflush(stderr);
            return false;
        }
        if (!std::ranges::any_of(defs_, [&](auto& kv) { return kv.second.file == path; }) &&
            path != last_file_)
            return load(path);
        auto src = slurp_(path);
        if (!src) {
            std::fprintf(stderr, ":reload: cannot read %s\n", path.c_str());
            std::fflush(stderr);
            return false;
        }
        last_file_ = path;
        std::vector<std::string> changed, added, failed, redefined;
        struct DiffBlock {
            std::string name, before, after;
            bool file_only = false;
        };
        std::vector<DiffBlock> blocks;
        int same = 0, skipped = 0;
        for (auto& f : split_forms(*src)) {
            auto d = parse_define(f);
            if (!d) {
                ++skipped;
                continue;
            }
            auto& [name, def] = *d;
            def.file = path;
            auto it = defs_.find(name);
            if (it != defs_.end() && it->second.text == def.text) {
                it->second.line = def.line;
                ++same;
                continue;
            }
            std::string err;
            std::string before_src = live_source_of_(name);
            if (before_src.empty() && it != defs_.end())
                before_src = it->second.src;
            if (it == defs_.end()) {
                err = eval_quiet_(f.text);
                if (err.empty()) {
                    added.push_back(name);
                    def_order_.push_back(name);
                }
            } else {
                bool redef = false;
                err = apply_def_(name, def, it->second.is_fn, redef);
                if (err.empty()) {
                    changed.push_back(name);
                    if (redef)
                        redefined.push_back(name);
                }
            }
            if (!err.empty()) {
                std::fprintf(stderr, "%s:%d: error: %s: %s\n", path.c_str(), def.line, name.c_str(),
                             err.c_str());
                failed.push_back(name);
                continue;
            }
            std::string after_src = live_source_of_(name);
            if (after_src.empty())
                after_src = def.src;
            blocks.push_back({name, before_src, after_src, !in_workspace_(name)});
            defs_[name] = std::move(def);
        }
        auto join = [](const std::vector<std::string>& v) {
            std::string s;
            for (auto& x : v)
                s += (s.empty() ? "" : " ") + x;
            return s.empty() ? std::string("-") : s;
        };
        // Issue #5046: a block per rewritten name, the summary last.
        for (const auto& b : blocks)
            print_diff_(b.name, b.before, b.after, "KEEP", b.file_only);
        std::fprintf(stdout,
                     "reloaded %s: changed [%s] added [%s] unchanged %d, skipped %d top-level "
                     "expression(s)%s\n",
                     path.c_str(), join(changed).c_str(), join(added).c_str(), same, skipped,
                     failed.empty() ? "" : (" failed [" + join(failed) + "]").c_str());
        if (!redefined.empty())
            std::fprintf(
                stdout,
                "  (not live workspace nodes, redefined in place: [%s]; :snapshot/:restore "
                "do not cover them)\n",
                join(redefined).c_str());
        events_.push_back(std::format("reload {}: changed [{}] added [{}]{}", path, join(changed),
                                      join(added),
                                      failed.empty() ? "" : " failed [" + join(failed) + "]"));
        std::fflush(stdout);
        std::fflush(stderr);
        return failed.empty();
    }

private:
    void ws_() {
        if (def_order_.empty()) {
            std::fprintf(stdout, "(no definitions loaded via :load)\n");
        }
        for (auto& n : def_order_) {
            auto it = defs_.find(n);
            if (it == defs_.end())
                continue;
            std::string node;
            eval_quiet_("(qr:find-define " + quote_(n) + ")", &node);
            std::fprintf(stdout, "%-24s %-5s %s:%d%s\n", n.c_str(),
                         it->second.is_fn ? "fn" : "value", it->second.file.c_str(),
                         it->second.line, it->second.is_fn && node.empty() ? "  (not live)" : "");
        }
        std::fflush(stdout);
    }
    void history_() {
        for (std::size_t i = 0; i < events_.size(); ++i)
            std::fprintf(stdout, "#%zu %s\n", i + 1, events_[i].c_str());
        std::string out;
        if (auto err = eval_quiet_(
                "(let ((h (qr:mutation-log-summary)))"
                " (if (hash? h)"
                "  (format \"total ~a, committed ~a, rolled-back ~a, last #~a ~a\""
                "   (hash-ref h \"total\") (hash-ref h \"committed\") (hash-ref h \"rolled-back\")"
                "   (hash-ref h \"last-mutation-id\") (hash-ref h \"last-operator\"))"
                "  \"(no workspace)\"))",
                &out);
            !err.empty())
            out = "error: " + err;
        if (out.size() >= 2 && out.front() == '"' && out.back() == '"')
            out = out.substr(1, out.size() - 2);
        std::fprintf(stdout, "mutation-log: %s\n", out.empty() ? "(empty)" : out.c_str());
        if (snapshots_.empty())
            std::fprintf(stdout, "snapshots: (none; take one with :snapshot)\n");
        for (auto& sn : snapshots_)
            std::fprintf(stdout, "snapshot %s  %s (%zu define(s))\n", sn.id.c_str(),
                         sn.label.c_str(), sn.defs.size());
        std::fflush(stdout);
    }
    void command_(const std::string& line) {
        std::string_view rest = line;
        const auto sp = rest.find_first_of(" \t");
        const std::string cmd(rest.substr(0, sp));
        std::string arg;
        if (sp != std::string_view::npos) {
            auto a = rest.substr(sp);
            const auto b = a.find_first_not_of(" \t");
            const auto e = a.find_last_not_of(" \t");
            if (b != std::string_view::npos)
                arg = std::string(a.substr(b, e + 1 - b));
        }
        if (cmd == ":load" && !arg.empty()) {
            load(arg);
        } else if (cmd == ":reload") {
            reload(arg);
        } else if (cmd == ":ws") {
            ws_();
        } else if (cmd == ":worldline" || cmd == ":history") {
            history_();
        } else if (cmd == ":snapshot") {
            // REPL-level snapshot of every define this session tracks. (A raw
            // ast:restore leaves REPL-compiled definitions on stale node ids.)
            const std::string id = std::to_string(snapshots_.size() + 1);
            snapshots_.push_back({id, arg, defs_});
            events_.push_back("snapshot " + id + (arg.empty() ? "" : " " + arg));
            std::fprintf(stdout, "snapshot %s\n", id.c_str());
        } else if (cmd == ":restore" && !arg.empty()) {
            auto sn = std::ranges::find(snapshots_, arg, &Snapshot::id);
            if (sn == snapshots_.end()) {
                std::fprintf(stderr, ":restore %s: no such snapshot (see :worldline)\n",
                             arg.c_str());
            } else {
                std::vector<std::string> back, failed;
                std::vector<std::array<std::string, 3>> blocks;
                for (auto& [name, def] : sn->defs) {
                    auto it = defs_.find(name);
                    if (it != defs_.end() && it->second.text == def.text)
                        continue;
                    const std::string before_src = live_source_of_(name);
                    bool redef = false;
                    auto err = apply_def_(name, def, it == defs_.end() || it->second.is_fn, redef);
                    if (!err.empty()) {
                        std::fprintf(stderr, ":restore %s: %s: %s\n", arg.c_str(), name.c_str(),
                                     err.c_str());
                        failed.push_back(name);
                        continue;
                    }
                    defs_[name] = def;
                    std::string after_src = live_source_of_(name);
                    if (after_src.empty())
                        after_src = def.src;
                    blocks.push_back({name, before_src, after_src});
                    back.push_back(name);
                }
                std::ranges::sort(back);
                std::string list;
                for (auto& n : back)
                    list += (list.empty() ? "" : " ") + n;
                for (const auto& b : blocks)
                    print_diff_(b[0], b[1], b[2], "ROLLBACK", false);
                std::fprintf(stdout, "restored snapshot %s: [%s]%s\n", arg.c_str(),
                             list.empty() ? "-" : list.c_str(),
                             failed.empty() ? "" : " (some failed)");
                events_.push_back("restore " + arg + " [" + (list.empty() ? "-" : list) + "]");
            }
        } else if (cmd == ":ask" && !arg.empty()) {
            ask_(arg);
        } else if (cmd == ":context") {
            std::fprintf(stdout, "%s\n", context_line_().c_str());
            std::fflush(stdout);
        } else if (cmd == ":undo") {
            undo_redo_(arg, -1);
        } else if (cmd == ":redo") {
            undo_redo_(arg, 1);
        } else if (cmd == ":at") {
            at_(arg);
        } else if (cmd == ":src") {
            const auto name = arg.empty() ? focus_name_() : std::optional<std::string>(arg);
            if (!name) {
                std::fprintf(stdout, "no-focus\n");
            } else {
                last_src_name_ = *name;
                const auto src = live_source_of_(*name);
                std::fprintf(stdout, "%s\n", src.empty() ? "no-workspace" : src.c_str());
            }
        } else if (cmd == ":gate") {
            if (!arg.empty())
                gate_ = arg;
            if (gate_.empty())
                std::fprintf(stdout, "gate: (none)\n");
            else
                std::fprintf(stdout, "gate: %s\n", gate_.c_str());
        } else if (cmd == ":print") {
            std::istringstream iss(arg);
            std::string key, value;
            iss >> key >> value;
            if (arg.empty()) {
                std::fprintf(stdout, "print depth %d length %d lines %d\n", print_depth_,
                             print_length_, print_lines_);
            } else if ((key == "depth" || key == "length" || key == "lines") && !value.empty()) {
                try {
                    const int n = std::stoi(value);
                    if (n < 1)
                        throw std::invalid_argument("non-positive");
                    if (key == "depth")
                        print_depth_ = n;
                    else if (key == "length")
                        print_length_ = n;
                    else
                        print_lines_ = n;
                    std::fprintf(stdout, "print %s %d\n", key.c_str(), n);
                } catch (...) {
                    std::fprintf(stdout, ":print: invalid value '%s' for %s\n", value.c_str(),
                                 key.c_str());
                }
            } else {
                std::fprintf(stdout, ":print: usage: :print depth|length|lines N\n");
            }
        } else if (cmd == ":printer") {
            std::istringstream iss(arg);
            std::string type_name, fn_name;
            iss >> type_name >> fn_name;
            if (type_name.empty()) {
                if (printers_.empty())
                    std::fprintf(stdout, ":printer: no printers registered\n");
                else
                    for (const auto& [type, fn] : printers_)
                        std::fprintf(stdout, "printer %s = %s\n", type.c_str(), fn.c_str());
            } else if (type_name == "--remove") {
                if (fn_name.empty()) {
                    std::fprintf(stdout, ":printer: usage: :printer --remove TYPE\n");
                } else if (printers_.erase(fn_name) > 0) {
                    std::fprintf(stdout, "printer %s removed\n", fn_name.c_str());
                } else {
                    std::fprintf(stdout, "printer %s not found\n", fn_name.c_str());
                }
            } else if (fn_name.empty()) {
                std::fprintf(stdout,
                             ":printer: usage: :printer TYPE FN | :printer --remove TYPE\n");
            } else {
                printers_[type_name] = fn_name;
                std::fprintf(stdout, "printer %s = %s\n", type_name.c_str(), fn_name.c_str());
            }
        } else if (cmd == ":fuel") {
            if (!arg.empty()) {
                try {
                    fuel_ = std::stol(arg);
                } catch (...) {
                }
            }
            std::fprintf(stdout, "fuel: %ld\n", fuel_);
        } else if (cmd == ":propose") {
            propose_(arg);
        } else if (cmd == ":focus") {
            // Issue #5048: the screen names the definition being edited.
            if (arg.empty() && !focus_) {
                std::fprintf(stdout, "no-focus\n");
            } else if (arg.empty()) {
                std::fprintf(stdout, "%s %d\n", focus_->c_str(), steps_for_(*focus_));
            } else {
                focus_ = arg;
                if (!worldline_.contains(arg)) {
                    worldline_[arg] = {live_source_of_(arg)};
                    wl_pos_[arg] = 0;
                }
                std::fprintf(stdout, "%s %d\n", arg.c_str(), steps_for_(arg));
            }
        } else if (cmd == ":doc") {
            // Issue #5037: the description a primitive already carries.
            const auto& prims = cs_.evaluator().primitives();
            const auto slot = prims.slot_for_name(arg);
            if (arg.empty()) {
                std::fprintf(stdout, ":doc: usage: :doc NAME\n");
            } else if (slot >= prims.slot_count()) {
                std::fprintf(stdout, ":doc %s: no such primitive (try :type)\n", arg.c_str());
            } else if (const auto& doc = prims.meta_for_slot(slot).doc; doc.empty()) {
                std::fprintf(stdout, ":doc %s: no description (try :type)\n", arg.c_str());
            } else {
                std::fprintf(stdout, "%s\n", doc.c_str());
            }
        } else if (cmd == ":type") {
            // Issue #5038 / #6277: ask the checker only; the argument is never run.
            if (arg.empty()) {
                std::fprintf(stdout, ":type: usage: :type EXPR\n");
            } else if (bare_ident_(arg)) {
                if (auto sig = lookup_type_sig_(arg); sig && *sig != "unknown") {
                    std::fprintf(stdout, "- : %s\n", sig->c_str());
                } else {
                    const TypeInfo info = type_info_(arg);
                    const bool concrete = !info.unbound && info.type != "unknown" &&
                                          info.type != "undefined" && info.type != "Any";
                    if (concrete) {
                        std::fprintf(stdout, "- : %s\n", info.type.c_str());
                    } else if (auto std_sig = lookup_std_type_sig_(arg); std_sig) {
                        std::fprintf(stdout, "- : %s\n", std_sig->c_str());
                    } else if (info.unbound || info.type == "undefined") {
                        std::fprintf(stdout, "- : undefined\n");
                    } else if (info.type == "unknown") {
                        const auto& prims = cs_.evaluator().primitives();
                        const auto slot = prims.slot_for_name(arg);
                        if (slot < prims.slot_count()) {
                            const auto arity = prims.meta_for_slot(slot).arity;
                            std::printf("- : %s/%s\n", arg.c_str(),
                                        arity == 255 ? "*" : std::to_string(arity).c_str());
                        } else {
                            std::fprintf(stdout, "- : undefined\n");
                        }
                    } else {
                        std::fprintf(stdout, "- : %s\n", info.type.c_str());
                    }
                }
            } else {
                const TypeInfo info = type_info_(arg);
                if (info.unbound || info.type == "undefined")
                    std::fprintf(stdout, "- : undefined\n");
                else
                    std::fprintf(stdout, "- : %s\n", info.type.c_str());
            }
        } else {
            std::fprintf(stdout,
                         "REPL commands:\n"
                         "  :load FILE      evaluate FILE, remember its defines\n"
                         "  :reload [FILE]  re-read FILE; rebind only changed defines\n"
                         "  :ws             list live definitions and where they came from\n"
                         "  :worldline      mutation-log summary + snapshots (:history)\n"
                         "  :snapshot [LBL] remember every tracked define\n"
                         "  :restore ID     put changed defines back as of snapshot ID\n"
                         "  :type EXPR      print EXPR's type without running it\n"
                         "  :doc NAME       print a primitive's description\n"
                         "  :print [depth|length|lines N]  show or set result truncation\n"
                         "  :printer TYPE FN  register a custom top-level value printer\n"
                         "  :printer --remove TYPE  remove a custom printer\n"
                         "  :focus [NAME]   name the definition the prompt shows\n"
                         "  :src [NAME]     live workspace source of NAME (or the focus)\n"
                         "  :propose NAME CODE  snapshot, rebind, eval, keep or roll back\n"
                         "  :gate EXPR      check an accepted proposal must not return #f\n"
                         "  :fuel N         step budget for a proposal (default 100000)\n"
                         "  :ask TEXT       ask the model for one definition, then :propose it\n");
        }
        // Pipe drivers read one response line per input line.
        std::fflush(stdout);
        std::fflush(stderr);
    }
    std::string last_file_;
    std::unordered_map<std::string, Def> defs_;
    std::vector<std::string> def_order_;
    struct Snapshot {
        std::string id, label;
        std::unordered_map<std::string, Def> defs;
    };
    std::vector<Snapshot> snapshots_;
    std::vector<std::string> events_; // this session's :load/:reload/:snapshot/:restore
    std::unordered_set<std::string> baselined_;

public:
    using CompletionCallback = std::function<std::vector<std::string>(std::string_view)>;
    void set_completion_callback(CompletionCallback cb) { completion_ = std::move(cb); }

private:
    aura::compiler::CompilerService& cs_;
    CompletionCallback completion_;
    std::string history_path_;
    bool pipe_mode_ = false;           // Issue #5043: pipe answers with a record
    std::string prompt_buf_;           // Issue #5048: linenoise keeps the prompt pointer
    std::string last_completion_key_;  // Issue #6280: list candidates once per buffer/pos
    std::optional<std::string> focus_; // Issue #5048
    // Issue #5047: per-name worldline; index 0 is the source when it entered
    // focus, each decision (KEEP, ROLLBACK, undo, redo) appends one step.
    std::map<std::string, std::vector<std::string>> worldline_;
    std::map<std::string, std::size_t> wl_pos_;
    std::map<std::string, int> focus_steps_;            // Issue #5048: steps shown in the prompt
    std::string last_error_;                            // Issue #5045
    std::vector<std::array<std::string, 3>> decisions_; // {name, source, decision}
    std::optional<std::string> last_src_name_;          // Issue #5045
    std::string gate_;                                  // Issue #5042
    long fuel_ = 100000;                                // Issue #5042
    std::unordered_map<std::string, std::string> hint_cache_;                // Issue #5038
    std::unordered_map<std::string, std::string> type_sigs_;                 // Issue #6277
    std::unordered_map<std::string, std::string> explicit_sigs_;             // Issue #6277
    std::unordered_map<std::string, std::string> std_type_sigs_;             // Issue #6277
    bool std_type_loaded_ = false;                                           // Issue #6277
    std::unordered_map<std::string, std::string> printers_;                  // Issue #6278
    int print_depth_ = 8;                                                    // Issue #6278
    int print_length_ = 64;                                                  // Issue #6278
    int print_lines_ = 24;                                                   // Issue #6278
    std::set<std::string> required_mods_;                                    // Issue #5040
    std::unordered_map<std::string, std::vector<std::string>> export_cache_; // Issue #5040
    std::string exports_key_;                                                // Issue #5040
    std::vector<std::string> exports_cache_;                                 // Issue #5040
    static inline Repl* g_repl_ = nullptr;
};
} // namespace aura
