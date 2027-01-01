#include "core/scale_constants.hh"
#include "aura_build_info.h"       // Issue #6159: build-time generated git sha
#include "core/escape_analysis.hh" // Issue #5735: --dump-ir escape annotations
#include "core/boot_timing.hh"
#include "core/runtime_config.hh"
#include "core/startup_arena.hh" // Issue #6107: explicit startup phase
#include "core/transparent_string_hash.hh"
#include <chrono>
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <sstream>
#include <thread>
#include <sys/wait.h>
#if defined(__linux__)
#include <sys/prctl.h>
#endif
#include "bus/transport.hh"        // #5422: the supervisor's spawn loop
#include "../lib/aura_value_abi.h" // #4502: single encoding source
#include "compiler/aura_jit.h"
#include "compiler/cc_probe.h"      // #5559: host cc probe
#include "compiler/type_feedback.h" // #5570: PGO profile export
#include "compiler/messaging_bridge.h"
#include "compiler/process_exit.hh" // Issue #5436: exit status for the fiber drain
#include "compiler/runtime_shared.h"
#include "compiler/observability_snapshot.h"
#include "compiler/observability_metrics.h"
#include "compiler/observability_logger.h" // for snapshot_to_json
#include <unistd.h>
#include "compiler/json_escape.hh"    // #5234: one RFC 8259 escaper
#include "compiler/module_search.hh"  // #5258: one require search path (runtime + LSP)
#include "cli/package_manifest.hh"    // #5694: aura.toml package manifest
#include "cli/package_lock.hh"        // #5695: minimal version selection, aura.lock
#include "cli/package_commands.hh"    // #5703: add / remove / update / fetch / verify
#include "cli/package_doctor.hh"      // #5818: aura pkg doctor
#include "cli/package_trial.hh"       // #5704: aura evo pkg-trial / pkg-rollback
#include "cli/package_index.hh"       // #5697: sparse index read and publish line
#include "compiler/package_roots.hh"  // #5696: fetch, cache, vendor, require map
#include "compiler/package_native.hh" // #5698: native artifact build and call
#include "compiler/package_caps.hh"   // #5700: aura pkg audit and the grant formula
#include "compiler/package_lint.hh"   // #5815: aura pkg lint and publish's check
#include <cerrno>                     // #5258: LSP transport read errors
#include <poll.h>                     // #5258: LSP debounce without blocking reads
#include <signal.h>
#include <stdlib.h>
#if defined(__linux__) && !defined(__APPLE__)
#include <execinfo.h>
#include <dlfcn.h>
#include <fcntl.h> // Issue #4931: open(2) for /proc/self/maps in the crash handler
#endif
#include "core/allocator_reclaim.hh"
#if defined(__linux__)
#include <sys/prctl.h>
#endif
#if defined(__GLIBC__)
#include <malloc.h>
#endif
#include "serve/serve_async.h"
#include "serve/scheduler.h"
#include "serve/http_health.h"
#include "serve/aura_platform.h"
#include "serve/runtime_production_abi.h" // #2955 production ABI self-check
#include "compiler/runtime_paths.h"       // #906
#include "core/parse_number.hh"           // #4936 exception-free parse
#include "core/diag_print.hh"             // #4936 eprintln_nothrow
#include "core/ownership.hh"              // #4936 unique_file
#include "core/crash_handler.hh"          // #5211: shared fatal-signal handler
#include "compiler/ir_buffer_abi.h"       // #4936 IrBufferPtr
#include "core/transparent_string_hash.hh" // C++20 heterogeneous-lookup hash for std::unordered_map<std::string, V>
#include "reflect/node_tag_names.hh" // #5249: kind names for --query output
// Issue #2076 / #2053: production security defaults (must be before import std).
#include "compiler/security_defaults.hh"
#include "compiler/security_side_effect.hh" // #5560: one effect table for AOT grants
#include "compiler/jit_assumptions.hh"      // #4569 --jit-session stats
#include "compiler/write_scope.hh"          // #4912 write:out/
#include "compiler/read_scope.hh"           // #6240 read:DIR/
#include "compiler/scope_policy.hh"         // #6248 network:/exec:/ffi:
import std;
import aura.core;
import aura.compiler.service;
import aura.compiler.query;
import aura.compiler.lowering;
import aura.compiler.pass_manager;
import aura.compiler.ir_executor;
import aura.compiler.evaluator;
import aura.compiler.value;
import aura.compiler.type_checker;
import aura.core.type;
import aura.parser.parser;
import aura.parser.lexer; // SourceLineOrigin (#5347)
import aura.compiler.ir;
import aura.compiler.aot_c;
import aura.compiler.subset_c; // Issue #5574: --emit-c --no-runtime
import aura.diag;
import aura.compiler.cache;
import aura.compiler.value;
import aura.repl;
// C-linkage bridge to reflection-based --inspect
// (implemented in ir_reflect_serialize.cpp, compiled with -freflection).
// #4936: the returned buffer is held in aura::ir::IrBufferPtr
// (compiler/ir_buffer_abi.h, included above import std).
extern "C" bool aura_emit_object_file(const void* mod, const char* path);
extern "C" int aura_link_emitted_c(const char* c_path, const char* out_path);
extern "C" void aura_reset_runtime(); // Issue #137: cleanup at exit
extern "C" int aura_hygiene_expand_deny_blocks_eval(void) noexcept;
extern "C" std::uint64_t aura_jit_float_pool_size(); // Issue #4570 --jit-session
// Issue #243: defuse_version_ setter/getter so reemit and mangle
// can record the Evaluator's current emit epoch.
extern "C" void aura_set_aot_defuse_version(std::uint64_t v);
extern "C" std::uint64_t aura_get_aot_defuse_version(void);
// Issue #157 Phase 5: jit:metrics --serve command accessors.
// Exposes the runtime telemetry counters (bypass_count /
// unchecked_fastpath_count / deopt_count) to ops dashboards.
// After Phase 2, bypass_count stays at 0 in steady state and
// acts as a regression detector. unchecked_fastpath_count and
// deopt_count together show how often concurrent mutate defeats
// the L2 fastpath (multi-fiber serve).
extern "C" std::uint64_t aura_bypass_count();
extern "C" std::uint64_t aura_unchecked_fastpath_count();
extern "C" std::uint64_t aura_deopt_count();
extern "C" void aura_counters_reset();
// JSON pretty-printer (no external dependencies, safe for module TU)
static std::string prettify_json(const std::string& compact) {
    std::string out;
    out.reserve(compact.size() * 2);
    int indent = 0;
    bool in_string = false;
    bool escaped = false;
    for (std::size_t i = 0; i < compact.size(); ++i) {
        char c = compact[i];
        if (escaped) {
            escaped = false;
            out += c;
            continue;
        }
        if (c == '\\') {
            out += c;
            escaped = true;
            continue;
        }
        if (c == '"') {
            in_string = !in_string;
            out += c;
            continue;
        }
        if (in_string) {
            out += c;
            continue;
        }
        if (c == '{' || c == '[') {
            out += c;
            out += '\n';
            ++indent;
            out.append(static_cast<std::size_t>(indent * 2), ' ');
        } else if (c == '}' || c == ']') {
            out += '\n';
            --indent;
            if (indent < 0)
                indent = 0;
            out.append(static_cast<std::size_t>(indent * 2), ' ');
            out += c;
        } else if (c == ',') {
            out += c;
            out += '\n';
            out.append(static_cast<std::size_t>(indent * 2), ' ');
        } else if (c == ':') {
            out += ": ";
        } else if (!std::isspace(static_cast<unsigned char>(c))) {
            out += c;
        }
    }
    out += '\n';
    return out;
}
// Format helper: format EvalValue with access to string heap
static std::string fmt_val(const aura::compiler::types::EvalValue& v,
                           aura::compiler::CompilerService& cs) {
    // Issue #5476: fiber bodies can append to the keyword/symbol tables while
    // this prints; take locked copies instead of spans over the live vectors.
    const auto keywords = cs.evaluator().keyword_table_snapshot();
    const auto symbols = cs.evaluator().symbol_table_snapshot();
    return aura::compiler::format_value(v, cs.evaluator().primitives().string_heap(),
                                        cs.evaluator().pairs(), 0, &cs.evaluator().primitives(),
                                        keywords, cs.evaluator().vector_heap(), symbols);
}
// JSON helper: wrap a string value for JSON (escape quotes and backslashes)
static std::string json_escape(std::string_view s) {
    return aura::json::escape(s);
}
// #5240: machine-readable diagnostic (one JSON object, stderr).
// code is the stable kind_ident (not an enum ordinal); span is 1-based
// UTF-8 byte columns, end == start until the AST records an end.
static bool g_diag_json = false;
// #5240: CLI exit-code table (one-shot runs). 0 ok, 1 runtime,
// 2 usage, 3 parse, 4 static (type/unbound/effect/module).
// Issue #5940: --typecheck is a static-analysis tool, not a run: it keeps
// 0 (clean) / 1 (diagnostics found) and prints the type report.
// Issue #5940: --typecheck is a static-analysis tool, not a run: it keeps
// 0 (clean) / 1 (diagnostics found) and prints the type report.
static int g_run_exit_code = 1;
static int exit_code_for_kind(aura::diag::ErrorKind k) {
    using K = aura::diag::ErrorKind;
    switch (k) {
        case K::ParseError:
        case K::UnexpectedToken:
        case K::UnterminatedSExpr:
            return 3;
        case K::UnboundVariable:
        case K::InvalidClosure:
        case K::EffectDenied:
        case K::ModuleError:
        case K::MutationRefused:
        case K::StaleWorkspace:
            return 4;
        // TypeError and ArityMismatch stay runtime: a call-time operand
        // mismatch happens after the program started. #5241 types the
        // producer's kind (division by zero, refusal, module, I/O) where
        // the error is created, so those buckets are structural.
        default:
            return 1;
    }
}
static bool emit_diag_json(const aura::diag::Diagnostic& d, std::string_view source) {
    if (!g_diag_json)
        return false;
    std::string file;
    std::string_view text = source;
    if (d.location.file_id != 0) {
        if (auto sf = aura::diag::source_file(d.location.file_id)) {
            file = sf->path;
            text = sf->content;
        }
    } else if (auto sf = aura::diag::source_file(0)) {
        file = sf->path;
    }
    std::string snippet;
    if (d.location.line > 0) {
        std::size_t line = 1;
        std::size_t begin = 0;
        for (std::size_t i = 0; i < text.size() && line < d.location.line; ++i)
            if (text[i] == '\n') {
                ++line;
                begin = i + 1;
            }
        if (line == d.location.line) {
            auto end = text.find('\n', begin);
            snippet = std::string(text.substr(
                begin, end == std::string_view::npos ? std::string_view::npos : end - begin));
        }
    }
    const auto line = d.location.line;
    const auto column = d.location.column;
    std::string out = "{\"code\":\"" + aura::json::escape(aura::diag::kind_ident(d.kind)) + "\"";
    out += ",\"severity\":\"error\"";
    if (!file.empty())
        out += ",\"file\":\"" + aura::json::escape(file) + "\"";
    if (line > 0) {
        out += ",\"span\":{\"start\":{\"line\":" + std::to_string(line) +
               ",\"column\":" + std::to_string(column) +
               "},\"end\":{\"line\":" + std::to_string(line) +
               ",\"column\":" + std::to_string(column) + "}}";
    }
    out += ",\"message\":\"" + aura::json::escape(d.message) + "\"";
    if (!d.suggestion.empty())
        out += ",\"hint\":\"" + aura::json::escape(d.suggestion) + "\"";
    if (!d.context_stack.empty()) {
        out += ",\"notes\":[";
        for (std::size_t i = 0; i < d.context_stack.size(); ++i) {
            if (i != 0)
                out += ',';
            out += "\"" + aura::json::escape(d.context_stack[i]) + "\"";
        }
        out += ']';
    }
    if (!snippet.empty())
        out += ",\"snippet\":\"" + aura::json::escape(snippet) + "\"";
    out += "}";
    std::println(std::cerr, "{}", out);
    return true;
}
// Issue #147: stringify InvariantStatus enum for JSON output.
static std::string invariant_status_to_string(aura::ast::InvariantStatus st) {
    switch (st) {
        case aura::ast::InvariantStatus::Ok:
            return "Ok";
        case aura::ast::InvariantStatus::Warnings:
            return "Warnings";
        case aura::ast::InvariantStatus::Violations:
            return "Violations";
        case aura::ast::InvariantStatus::NotChecked:
        default:
            return "NotChecked";
    }
}
// Issue #147: serialize the diagnostics vector as a JSON array. Each
// entry is {"node":N,"kind":"...","message":"..."}. Returns "[]" when
// the vector is empty so callers can always concat the result.
static std::string
invariant_diagnostics_to_json(const std::vector<aura::compiler::OwnershipNote>& notes) {
    if (notes.empty())
        return "[]";
    std::string out = "[";
    bool first = true;
    for (auto& n : notes) {
        if (!first)
            out += ",";
        first = false;
        out += std::format(R"({{"node":{},"kind":"{}","message":"{}")", n.node, json_escape(n.kind),
                           json_escape(n.message));
        if (n.source_mutation_id)
            out += std::format(R"(,"mutation_id":{})", *n.source_mutation_id);
        if (n.blame) {
            const char* party = "implicit";
            switch (n.blame->party) {
                case aura::diag::BlameParty::Caller:
                    party = "caller";
                    break;
                case aura::diag::BlameParty::Annotation:
                    party = "annotation";
                    break;
                case aura::diag::BlameParty::System:
                    party = "system";
                    break;
                case aura::diag::BlameParty::Implicit:
                default:
                    break;
            }
            out += std::format(R"(,"blame":{{"party":"{}","annotation_src":"{}","phase":"{}"}})",
                               party, json_escape(n.blame->annotation_src),
                               json_escape(n.blame->phase));
        }
        out += "}";
    }
    out += "]";
    return out;
}
// Issue #147: print a typed-mutate JSON response with invariant
// diagnostics. Used by both --serve and --serve-async handlers so
// the protocol stays in sync.
static void print_typed_mutate_response(const aura::compiler::CompilerService::MutationResult& r) {
    auto ist = invariant_status_to_string(r.invariant_status);
    auto diags = invariant_diagnostics_to_json(r.invariant_diagnostics);
    if (r.success) {
        std::println(
            R"({{"status":"ok","mutation_id":{},"invariant_status":"{}","invariant_diagnostics":{}}})",
            r.mutation_id, ist, diags);
    } else {
        std::println(
            R"({{"status":"error","msg":"{}","invariant_status":"{}","invariant_diagnostics":{}}})",
            json_escape(r.error.empty() ? "mutation failed" : r.error), ist, diags);
    }
}
// Minimal JSON parser for --serve protocol messages.
// Only supports flat objects: {"key":"value","key2":"value2"}
// Returns an empty map on parse failure.
static std::unordered_map<std::string, std::string, aura::core::TransparentStringHash,
                          std::equal_to<>>
parse_json_command(std::string_view line) {
    std::unordered_map<std::string, std::string, aura::core::TransparentStringHash, std::equal_to<>>
        result;
    if (line.empty())
        return result;
    auto p = line.data();
    auto end = p + line.size();
    // Skip whitespace and opening brace
    auto skip_ws = [&]() {
        while (p < end && (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r'))
            ++p;
    };
    skip_ws();
    if (p >= end || *p != '{')
        return result;
    ++p;
    while (p < end) {
        skip_ws();
        if (p >= end || *p == '}')
            break;
        // Parse key
        if (*p != '"')
            return result;
        ++p;
        std::string key;
        while (p < end && *p != '"') {
            if (*p == '\\' && p + 1 < end) {
                ++p;
                key += *p;
            } else {
                key += *p;
            }
            ++p;
        }
        if (p >= end)
            return result;
        ++p; // skip closing quote
        skip_ws();
        if (p >= end || *p != ':')
            return result;
        ++p;
        skip_ws();
        // Parse value (string or number/bool/null)
        std::string value;
        if (*p == '"') {
            // Quoted string
            ++p;
            while (p < end && *p != '"') {
                if (*p == '\\' && p + 1 < end) {
                    ++p;
                    if (*p == 'n')
                        value += '\n';
                    else if (*p == 't')
                        value += '\t';
                    else if (*p == 'r')
                        value += '\r';
                    else if (*p == '"')
                        value += '"';
                    else if (*p == '\\')
                        value += '\\';
                    else
                        value += *p;
                } else {
                    value += *p;
                }
                ++p;
            }
            if (p >= end)
                return result;
            ++p; // skip closing quote
        } else if (*p == 't' || *p == 'f' || *p == 'n') {
            // true / false / null
            while (p < end && (*p != ',' && *p != '}' && *p != ' ' && *p != '\t' && *p != '\n' &&
                               *p != '\r')) {
                value += *p++;
            }
        } else {
            // Number (int or float)
            while (p < end && *p != ',' && *p != '}' && *p != ' ' && *p != '\t' && *p != '\n' &&
                   *p != '\r') {
                value += *p++;
            }
        }
        result[std::move(key)] = std::move(value);
        skip_ws();
        if (p >= end)
            break;
        if (*p == ',') {
            ++p;
            continue;
        }
        if (*p == '}')
            break;
        // Unexpected character
        return result;
    }
    return result;
}
// ── Lazy soft oneshot std prelude (#4178–#4219 follow-up) ───────────────
// The prelude auto-loads std/list, std/string, std/hash and std/math for
// every oneshot invocation (`aura -e` / file / pipe / --load). Loading all
// four eagerly costs ~28ms even when a program references none of them.
// This scan over-approximates which modules a program can possibly need:
//   * any identifier token equal to one of the module's (export …) names
//     triggers that module's require;
//   * programs using dynamic evaluation or module loading (eval/require/
//     import/use/read/load/string->symbol/macro forms) fall back to the
//     full eager prelude.
// Over-approximation only ever loads a module that the eager prelude would
// have loaded anyway, so observable semantics are unchanged; the relative
// load order (list, string, hash, math) is preserved. Any read/parse
// failure is treated as "may use" so the eager behaviour is the fallback.
static bool tokenize_identifiers(const std::string& s, std::set<std::string>& out) {
    std::string cur;
    auto flush = [&]() {
        if (!cur.empty()) {
            out.insert(cur);
            cur.clear();
        }
    };
    for (char c : s) {
        const unsigned char uc = static_cast<unsigned char>(c);
        const bool ident = std::isalnum(uc) || c == '_' || c == '-' || c == '?' || c == '!' ||
                           c == '*' || c == '<' || c == '>' || c == '=' || c == '+' || c == '%' ||
                           c == '&' || c == '|' || c == '^' || c == '~';
        if (ident)
            cur += c;
        else
            flush();
    }
    flush();
    return !out.empty();
}
static bool extract_module_export_names(const std::string& text, std::set<std::string>& out) {
    const auto p = text.find("(export");
    if (p == std::string::npos)
        return false;
    std::size_t i = p + 7; // past "(export"
    int depth = 1;
    bool in_str = false;
    std::string cur;
    auto flush = [&]() {
        if (!cur.empty()) {
            out.insert(cur);
            cur.clear();
        }
    };
    for (; i < text.size(); ++i) {
        char c = text[i];
        if (in_str) {
            if (c == '\\') {
                ++i;
                continue;
            }
            if (c == '"')
                in_str = false;
            continue;
        }
        if (c == ';') {
            while (i < text.size() && text[i] != '\n')
                ++i;
            continue;
        }
        if (c == '"') {
            in_str = true;
            flush();
            continue;
        }
        if (c == '(' || c == '[') {
            ++depth;
            flush();
            continue;
        }
        if (c == ')' || c == ']') {
            flush();
            if (--depth == 0)
                break;
            continue;
        }
        if (std::isspace(static_cast<unsigned char>(c))) {
            flush();
            continue;
        }
        cur += c;
    }
    return !out.empty();
}
static bool oneshot_source_may_use_module(const std::set<std::string>& source_tokens,
                                          const std::string& module_path) {
    std::ifstream mf(module_path);
    if (!mf)
        return true; // cannot inspect → keep eager (old semantics)
    std::string text((std::istreambuf_iterator<char>(mf)), std::istreambuf_iterator<char>());
    std::set<std::string> exports;
    if (!extract_module_export_names(text, exports))
        return true;
    for (const auto& name : exports) {
        if (source_tokens.count(name))
            return true;
    }
    return false;
}
// Build the oneshot std prelude, requiring only the modules the program can
// reference. Returns empty when no module is needed. Dynamic / module-loading
// programs keep the full eager prelude.
static std::string build_lazy_oneshot_std_prelude(const std::string& source) {
    static const std::string std_root = aura::compiler::paths::resolve_stdlib_root();
    static const std::set<std::string> kEagerFallbackTokens = {"eval",
                                                               "eval-current",
                                                               "read",
                                                               "load",
                                                               "require",
                                                               "import",
                                                               "use",
                                                               "string->symbol",
                                                               "symbol->string",
                                                               "macro",
                                                               "defmacro",
                                                               "define-macro",
                                                               "macroexpand",
                                                               "macroexpand-1",
                                                               "syntax-rules",
                                                               "define-syntax",
                                                               "quasiquote",
                                                               "unquote",
                                                               "unquote-splicing"};
    std::set<std::string> toks;
    tokenize_identifiers(source, toks);
    for (const auto& t : kEagerFallbackTokens) {
        if (toks.count(t)) {
            return "(require \"std/list\" all:)(require \"std/string\" all:)"
                   "(require \"std/hash\" all:)(require \"std/math\" all:)";
        }
    }
    std::string prelude;
    for (const char* mod : {"list", "string", "hash", "math"}) {
        if (oneshot_source_may_use_module(toks, std_root + mod + ".aura"))
            prelude += std::string("(require \"std/") + mod + "\" all:)";
    }
    return prelude;
}
// Issue #4497: defined in evaluator_primitives_runtime.cpp.
extern "C" std::uint64_t aura_displayed_error_count() noexcept;
// Issue #5241: kind (diag::ErrorKind ordinal) of the last displayed error;
// 255 when the display path recorded none.
extern "C" std::uint8_t aura_displayed_error_kind() noexcept;
// #5066: cap concurrent --load fiber bodies. 0 keeps them unlimited.
extern "C" void aura_set_cli_fiber_body_limit(int n) noexcept;
// Issue #5919: cap live OS threads for CLI thread-backend fiber bodies.
// 0 keeps the historical unlimited default; a positive value makes
// fiber:spawn answer #f at the cap.
extern "C" void aura_set_cli_thread_fiber_max(int n) noexcept;
// Issue #4622: length of the Scheme-style character literal that starts at
// 'i' in 'src' (src[i] == '#' and src[i+1] == '\\'), or 0 when those bytes
// do not open one. The lexer (src/parser/lexer_impl.cpp, read_character,
// #4129) reads a character literal as ONE atomic token:
//
//   #\x41 / #\X41  hex form -- 'x' plus up to six hex digits
//   #\( #\) #\" #\; #\[ #\] #\- #\0
//                   single-character form -- one non-alphabetic character
//   #\a #\space #\newline
//                   name form -- an alphabetic run of alphanumerics and '-'
//
// The CLI's top-level form splitter used to count the delimiter inside a
// literal as a real paren / quote / comment start: #\( unbalanced the scan
// (the whole file was refused with "no complete S-expression in program
// source"), #\" opened a string that never closed, and #\; started a comment
// that swallowed the rest of the line.
static std::size_t character_literal_length(std::string_view src, std::size_t i) {
    if (i + 1 >= src.size() || src[i] != '#' || src[i + 1] != '\\')
        return 0;
    std::size_t p = i + 2; // past the '#' and the '\'
    if (p >= src.size())
        return 0; // bare #\ at EOF -- malformed, the lexer reports it
    auto hex_val = [](char c) -> int {
        if (c >= '0' && c <= '9')
            return c - '0';
        if (c >= 'a' && c <= 'f')
            return 10 + (c - 'a');
        if (c >= 'A' && c <= 'F')
            return 10 + (c - 'A');
        return -1;
    };
    const char c = src[p];
    if ((c == 'x' || c == 'X') && p + 1 < src.size() && hex_val(src[p + 1]) >= 0) {
        ++p; // the 'x'
        int digits = 0;
        while (p < src.size() && digits < 6 && hex_val(src[p]) >= 0) {
            ++p;
            ++digits;
        }
        return p - i;
    }
    if (!std::isalpha(static_cast<unsigned char>(c)))
        return p + 1 - i; // single-character form
    while (p < src.size() && (std::isalnum(static_cast<unsigned char>(src[p])) || src[p] == '-'))
        ++p;
    return p - i;
}
// Issue #4892 (string_ref_walk_4320 bench regression): the #4865 form-by-form face used the
// permissive (Allow) policy for EVERY top-level form, so a top-level `while`
// / named-let loop that the IR used to keep (ForceSoa → ContinueIr) silently
// dropped to the tree-walker (string_ref_walk_4320: 11ms → 40ms on CI).
// Only a top-level VALUE define needs the walker escape hatch (#4865: a
// fiber:spawn / agent value define that is not IR-lowerable); a procedure
// define `(define (f ...) ...)` / `(define f (lambda ...))` and every plain
// expression stay on ForceSoa exactly as before #4865.
static bool is_value_define_form(std::string_view f) {
    auto ws = [](char c) { return c == ' ' || c == '\t' || c == '\r' || c == '\n'; };
    constexpr std::string_view kDef = "(define";
    if (f.size() <= kDef.size() || f.substr(0, kDef.size()) != kDef || !ws(f[kDef.size()]))
        return false;
    std::size_t i = kDef.size();
    while (i < f.size() && ws(f[i]))
        ++i;
    if (i >= f.size() || f[i] == '(')
        return false; // (define (f args) ...) — procedure define
    while (i < f.size() && !ws(f[i]) && f[i] != '(' && f[i] != ')')
        ++i; // the bound symbol
    while (i < f.size() && ws(f[i]))
        ++i;
    const std::string_view rest = f.substr(i);
    auto starts = [&](std::string_view k) {
        return rest.size() > k.size() && rest.substr(0, k.size()) == k &&
               (ws(rest[k.size()]) || rest[k.size()] == '(');
    };
    if (starts("(lambda") || starts("(λ"))
        return false; // (define f (lambda ...)) — procedure define
    return true;
}
// Issue #4892 (string_ref_walk_4320 bench regression): textual guard for the Begin-wrap below. A
// top-level form that creates a closure or a fiber / agent / scope task is
// left on the unwrapped #4865 path.
static bool form_builds_closure_or_task(std::string_view f) {
    for (std::string_view k : {"lambda", "\xCE\xBB" /* λ */, "fiber:", "orch:", "agent", "spawn",
                               "thread", "future", "delay", "call/cc", "call-with"}) {
        if (f.find(k) != std::string_view::npos)
            return true;
    }
    return false;
}
// Issue #4893: the Begin-wrap below must never wrap a definitional top-level
// form. Wrapping `(define-hygienic-macro ...)` / `(defmacro ...)` in a Begin
// made the macro registration a nested form, so later top-level forms saw
// `cannot call` / `unbound variable`. Decide on the form's head symbol (not a
// "(define " prefix): any def* head, plus the module/import/macro forms.
static bool form_head_is_definitional(std::string_view f) {
    auto ws = [](char c) { return c == ' ' || c == '\t' || c == '\r' || c == '\n'; };
    if (f.empty() || f[0] != '(')
        return false;
    std::size_t i = 1;
    while (i < f.size() && ws(f[i]))
        ++i;
    std::size_t j = i;
    while (j < f.size() && !ws(f[j]) && f[j] != '(' && f[j] != ')')
        ++j;
    const std::string_view head = f.substr(i, j - i);
    if (head.starts_with("def"))
        return true; // define, define-*, defmacro, defun, defrecord, ...
    for (std::string_view k : {"begin", "let-syntax", "letrec-syntax", "import", "require",
                               "module", "library", "include", "load", "export", "provide"}) {
        if (head == k)
            return true;
    }
    return false;
}
// Issue #4893: name bound by a top-level user macro definition
// (`(defmacro (m x) ...)`, `(define-hygienic-macro[*] (m a b) ...)`, or the
// `(defmacro m ...)` symbol spelling); empty for any other form.
static std::string user_macro_def_name(std::string_view f) {
    auto ws = [](char c) { return c == ' ' || c == '\t' || c == '\r' || c == '\n'; };
    std::string_view rest;
    for (std::string_view k : {"(defmacro", "(define-hygienic-macro*", "(define-hygienic-macro"}) {
        if (f.size() > k.size() && f.starts_with(k) && (ws(f[k.size()]) || f[k.size()] == '(')) {
            rest = f.substr(k.size());
            break;
        }
    }
    if (rest.empty())
        return {};
    std::size_t i = 0;
    while (i < rest.size() && (ws(rest[i]) || rest[i] == '('))
        ++i;
    std::size_t j = i;
    while (j < rest.size() && !ws(rest[j]) && rest[j] != '(' && rest[j] != ')')
        ++j;
    return std::string(rest.substr(i, j - i));
}
// Issue #4893: does `f` mention symbol `name` as a whole token? A top-level
// form that calls a user macro must keep the #4865 per-form face (Allow, no
// Begin-wrap): the ForceSoa IR route lowers the call as an ordinary
// application (`cannot call: m`) instead of expanding it.
static bool form_mentions_symbol(std::string_view f, std::string_view name) {
    if (name.empty())
        return false;
    auto delim = [](char c) {
        return c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '(' || c == ')' ||
               c == '\'' || c == '`' || c == ',' || c == '@';
    };
    for (std::size_t p = f.find(name); p != std::string_view::npos; p = f.find(name, p + 1)) {
        const bool left_ok = p == 0 || delim(f[p - 1]);
        const std::size_t e = p + name.size();
        const bool right_ok = e >= f.size() || delim(f[e]);
        if (left_ok && right_ok)
            return true;
    }
    return false;
}
// Issue #4899 follow-up: form-relative location for a top-level form's error
// VALUE on the force-soa per-form faces. The value's recorded location can
// belong to another form's flat (a procedure defined by an earlier form), so
// the per-form coordinates would point at the wrong text; name the failing
// top-level form's head instead (1:2 for "(define x (car 5))", the same
// column the whole-program face reports for a statement).
// Issue #4916 / #4918: the program file given on the command line is the
// entry file. Its diagnostics read "main.aura:L:C" and "./x" requires in
// it resolve against its directory (not the cwd).
static void register_entry_file(const char* path, std::string content) {
    std::string p(path);
    // #4936: canonical() is realpath(3) without the malloc'd buffer.
    std::error_code ec;
    if (auto real = std::filesystem::canonical(path, ec); !ec)
        p = real.string();
    aura::diag::set_entry_source_file(
        aura::diag::register_source_file(std::move(p), std::move(content)));
}
// Issue #4916: an error inside a required module also names the entry form
// that called into it ("at helper.aura:4:4 <- main.aura:4:2"), so a call chain
// across files is not reduced to the innermost frame. The entry position is
// the head of that top-level form.
static void print_module_backtrace(const aura::diag::SourceLocation& err, std::uint32_t line,
                                   std::uint32_t col, std::string_view form_text) {
    if (!err.valid() || err.file_id == 0 || line == 0)
        return;
    const auto entry = aura::diag::display_source_path(aura::diag::source_file_path(0));
    if (entry.empty())
        return;
    if (!form_text.empty() && form_text[0] == '(')
        ++col;
    std::println(std::cerr, "  at {} \u2190 {}:{}:{}", err.format(), entry, line, col);
}
// Same, for a whole-program run: `at` is the stamped top-level form.
static void print_module_backtrace_at(const aura::diag::SourceLocation& err,
                                      const aura::diag::SourceLocation& at, std::string_view src) {
    if (!at.valid() || at.file_id != 0)
        return;
    std::size_t off = 0;
    for (std::uint32_t ln = 1; off < src.size() && ln < at.line; ++off)
        if (src[off] == '\n')
            ++ln;
    off += at.column > 0 ? at.column - 1 : 0;
    if (off > src.size())
        return;
    print_module_backtrace(err, at.line, at.column, src.substr(off));
}
static aura::diag::SourceLocation per_form_error_value_location(std::string_view form) {
    return aura::diag::SourceLocation{1u, (!form.empty() && form[0] == '(') ? 2u : 1u, 0};
}
// Issue #4865: split top-level forms so force-soa can evaluate them one at a
// time. The define must run/register its evaluator value cell before a later
// form's inline lambda is lowered; a single whole-file eval lowers every form
// first and the lambda captured a different cell.
struct TopLevelForm {
    std::string text;
    // Issue #4875: 1-based position of text[0] in the whole source, so a
    // form-relative diagnostic can be mapped back when the splitter skipped
    // comments/whitespace before it.
    std::uint32_t line = 1;
    std::uint32_t column = 1;
};
// Issue #4908: the form's text preceded by the newlines/spaces that put it
// at its real file position. Evaluating this instead of the bare text makes
// every location the parser records (this form's, and those of procedures
// it defines that fail in a later form) file-absolute, so force-soa reports
// the same line:col as the whole-program faces.
static std::string positioned_form(std::uint32_t line, std::uint32_t column,
                                   std::string_view prefix, std::string_view text,
                                   std::string_view suffix) {
    std::string out(static_cast<std::size_t>(line > 0 ? line - 1 : 0), '\n');
    out.append(static_cast<std::size_t>(column > 0 ? column - 1 : 0), ' ');
    out += prefix;
    out += text;
    out += suffix;
    return out;
}
// Issue #5501: a project's aura.toml may raise capabilities only when the
// user asked for the project face - `aura run` chdirs to the project root
// and sets this. A plain `aura file.aura` / `aura --load f` must never let
// the working directory (or the file's own directory) choose its sandbox.
static bool g_trust_project = false;
// Issue #4912: `preset = "dev"` from ./aura.toml, and only on the trusted
// project face. Issue #5501: the entry file's own aura.toml is never read -
// running someone's file must not import their capability choice. Only that
// one key is read; anything else is ignored.
static std::string read_toml_preset([[maybe_unused]] const std::string& entry_path) {
    if (!g_trust_project)
        return {};
    const std::vector<std::filesystem::path> candidates{std::filesystem::path("aura.toml")};
    for (const auto& c : candidates) {
        std::ifstream in(c);
        if (!in)
            continue;
        std::string line;
        while (std::getline(in, line)) {
            auto t = std::string_view(line);
            while (!t.empty() && (t.front() == ' ' || t.front() == '\t'))
                t.remove_prefix(1);
            if (!t.starts_with("preset"))
                continue;
            t.remove_prefix(6);
            while (!t.empty() && (t.front() == ' ' || t.front() == '\t'))
                t.remove_prefix(1);
            if (t.empty() || t.front() != '=')
                continue;
            t.remove_prefix(1);
            auto q1 = t.find('"');
            auto q2 = q1 == std::string_view::npos ? q1 : t.find('"', q1 + 1);
            if (q2 != std::string_view::npos)
                return std::string(t.substr(q1 + 1, q2 - q1 - 1));
        }
    }
    return {};
}
// Issue #5501: the ci preset's write root must stay inside the project.
// An absolute path or a ".." component would turn ci into unscoped write.
static bool trusted_out_dir(std::string_view out) {
    const std::filesystem::path p{std::string(out)};
    if (p.is_absolute())
        return false;
    for (const auto& part : p) {
        if (part == "..")
            return false;
    }
    return true;
}
// Issue #4913: one flat `key = "value"` from an aura.toml.
static std::string read_toml_key(const std::filesystem::path& toml, std::string_view key) {
    std::ifstream in(toml);
    std::string line;
    while (in && std::getline(in, line)) {
        std::string_view t(line);
        while (!t.empty() && (t.front() == ' ' || t.front() == '\t'))
            t.remove_prefix(1);
        if (!t.starts_with(key))
            continue;
        t.remove_prefix(key.size());
        while (!t.empty() && (t.front() == ' ' || t.front() == '\t'))
            t.remove_prefix(1);
        if (t.empty() || t.front() != '=')
            continue;
        const auto q1 = t.find('"');
        const auto q2 = q1 == std::string_view::npos ? q1 : t.find('"', q1 + 1);
        if (q2 != std::string_view::npos)
            return std::string(t.substr(q1 + 1, q2 - q1 - 1));
    }
    return {};
}
// Issue #4913: the nearest directory at or above `start` holding aura.toml.
static std::optional<std::filesystem::path> find_project_root(std::filesystem::path start) {
    std::error_code ec;
    start = std::filesystem::weakly_canonical(std::filesystem::absolute(start, ec), ec);
    for (auto p = start;; p = p.parent_path()) {
        if (std::filesystem::is_regular_file(p / "aura.toml", ec))
            return p;
        if (p == p.parent_path())
            return std::nullopt;
    }
}
static std::string sh_quote(std::string_view s) {
    std::string out = "'";
    for (const char c : s) {
        if (c == '\'')
            out += "'\\''";
        else
            out += c;
    }
    out += '\'';
    return out;
}
static std::string slurp_a(const std::filesystem::path& p) {
    std::ifstream in(p, std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}
#include "cli_templates.inc"
#ifndef AURA_BUILD_VERSION
#define AURA_BUILD_VERSION "dev"
#endif
// Issue #4913: the image tag a new project's CI runs and its aura.toml pins:
// a release build (`X.Y.Z`) uses its own tag; nightly and local builds use
// `nightly` (published on every main push, unlike `latest`, which exists only
// once a release does).
static std::string project_channel() {
    const std::string_view v(AURA_BUILD_VERSION);
    int dots = 0;
    bool ok = !v.empty();
    for (const char c : v) {
        if (c == '.')
            ++dots;
        else if (c < '0' || c > '9')
            ok = false;
    }
    return ok && dots == 2 && v.front() != '.' && v.back() != '.' ? std::string(v) : "nightly";
}
#include "cli_evo.inc"
// Issue #5397: `aura bus-repro FILE` — re-run a KEEP's admission
// decision from its reproduction package, offline.
#include "cli_bus_repro.inc"
// Issue #5400: `aura agent` — a bus peer runner for planner/worker/
// supervisor, with a deterministic mock model for CI.
#include "cli_agent.inc"
// Issue #5263: the formatter is included first — the language server's
// formatting handlers call cli_fmt::reindent() directly (one C++
// interface, no shell out, no new Aura primitive).
#include "cli_fmt.inc" // Issue #5263: --fmt scanner / conservative reindent
#include "cli_lsp.inc"
#include "cli_subset_c.inc"    // Issue #5574: --emit-c --no-runtime
#include "cli_migrate_if.inc"  // Issue #5752: --migrate-if (#5676 migration)
#include "cli_migrate_std.inc" // Issue #5814: --migrate-std (leaving std forwards)
// Write one template's files under dir, substituting {{name}} / {{channel}}.
// Returns the file count, or -1 after printing the write error.
static int write_template(std::string_view tpl, const std::filesystem::path& dir,
                          std::string_view name) {
    namespace fs = std::filesystem;
    std::error_code ec;
    const auto channel = project_channel();
    std::string ident(name);
    for (char& c : ident)
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9')))
            c = '_';
    if (!ident.empty() && ident.front() >= '0' && ident.front() <= '9')
        ident.insert(0, 1, '_');
    int n = 0;
    for (const auto& f : kTemplateFiles) {
        if (f.tpl != tpl)
            continue;
        std::string body(f.body);
        for (std::size_t p = 0; (p = body.find("{{name}}", p)) != std::string::npos;)
            body.replace(p, 8, name);
        for (std::size_t p = 0; (p = body.find("{{channel}}", p)) != std::string::npos;)
            body.replace(p, 11, channel);
        // {{ident}}: the name as a C identifier (native-package probe symbol).
        for (std::size_t p = 0; (p = body.find("{{ident}}", p)) != std::string::npos;)
            body.replace(p, 9, ident);
        const fs::path dst = dir / fs::path(f.path);
        fs::create_directories(dst.parent_path(), ec);
        std::ofstream out(dst, std::ios::binary);
        out << body;
        if (!out) {
            std::println(std::cerr, "error: cannot write {}", dst.string());
            return -1;
        }
        ++n;
    }
    return n;
}
// Temporary project for `aura demo`; removed on exit.
static std::string g_demo_dir;
static void cleanup_demo() {
    if (!g_demo_dir.empty()) {
        std::error_code ec;
        std::filesystem::remove_all(g_demo_dir, ec);
    }
}
// Materialise a template outside the user's tree so `aura demo` runs the
// same source as `aura new <tpl> && aura run`.
static std::optional<std::filesystem::path> make_demo(std::string_view tpl) {
    namespace fs = std::filesystem;
    std::error_code ec;
    const auto dir =
        fs::temp_directory_path(ec) / std::format("aura-demo-{}", static_cast<long>(::getpid()));
    if (ec)
        return std::nullopt;
    fs::remove_all(dir, ec);
    if (write_template(tpl, dir, "demo") < 0)
        return std::nullopt;
    g_demo_dir = dir.string();
    std::atexit(cleanup_demo);
    return dir;
}
// `aura new [app|evolve|evolve-moo|agent|package|native-package] <dir>`;
// `--template NAME` is the same as the positional template.
static int aura_new(int argc, char** argv) {
    auto known = [](std::string_view t) {
        for (const auto& f : kTemplateFiles)
            if (f.tpl == t)
                return true;
        return false;
    };
    std::string tpl = "app";
    std::string dir;
    if (argc == 5 && std::string_view(argv[2]) == "--template") {
        tpl = argv[3];
        dir = argv[4];
    } else if (argc == 5 && std::string_view(argv[3]) == "--template") {
        tpl = argv[4];
        dir = argv[2];
    } else if (argc == 3 && !known(argv[2])) {
        dir = argv[2];
    } else if (argc == 4) {
        tpl = argv[2];
        dir = argv[3];
    } else {
        std::println(std::cerr,
                     "usage: aura new [app|evolve|evolve-moo|agent|package|native-package] <dir>");
        return 1;
    }
    if (dir.starts_with("-") || tpl.starts_with("-")) {
        std::println(std::cerr, "error: unknown option '{}'", dir.starts_with("-") ? dir : tpl);
        std::println(std::cerr,
                     "usage: aura new [app|evolve|evolve-moo|agent|package|native-package] <dir>");
        return 1;
    }
    if (!known(tpl)) {
        std::println(std::cerr, "error: unknown template '{}'", tpl);
        std::println(std::cerr, "hint: app (modules + tests), evolve (prints KEEP / ROLLBACK "
                                "in the terminal), evolve-moo (multi-objective + QD, no LLM), "
                                "agent (two orch roles in a dialogue), package (a publishable "
                                "package), native-package (a package with native/ext.c)");
        return 1;
    }
    namespace fs = std::filesystem;
    std::error_code ec;
    if (fs::exists(dir, ec) && !fs::is_empty(dir, ec)) {
        std::println(std::cerr, "error: '{}' already exists and is not empty", dir);
        return 1;
    }
    auto name = fs::weakly_canonical(fs::absolute(dir, ec), ec).filename().string();
    if (name.empty())
        name = "aura-project";
    const int n = write_template(tpl, fs::path(dir), name);
    if (n < 0)
        return 1;
    std::println("created {} ({} template, {} files)", dir, tpl, n);
    std::println("next: cd {} && {} run", dir, "aura");
    return 0;
}
static bool caps_flag_with_value(std::string_view a) {
    return a == "--preset" || a == "--grant" || a == "--deny" || a == "--allow" ||
           a == "--fiber-backend" || a == "--fiber-threads";
}
// Capabilities the package manifest declares, as `aura test` --grant tokens.
// The test child is the application, so the package's own code is allowed
// exactly what that package declares. preset prod rejects --grant, and a
// caller-supplied --grant is left alone. self-evo has no grant token.
static std::string package_test_grant(const std::filesystem::path& root) {
    std::ifstream input(root / "aura.toml");
    if (!input)
        return {};
    const std::string text((std::istreambuf_iterator<char>(input)),
                           std::istreambuf_iterator<char>());
    const aura::cli::ManifestResult parsed = aura::cli::parse_manifest(text);
    if (!parsed.ok() || !parsed.manifest().package.has_capabilities)
        return {};
    std::string joined;
    for (const std::string& capability : parsed.manifest().package.capabilities) {
        std::string_view token;
        if (capability == "io-read")
            token = "read";
        else if (capability == "io-write")
            token = "write";
        else if (capability == "exec" || capability == "network" || capability == "ffi" ||
                 capability == "mutate")
            token = capability;
        else
            continue;
        if (!joined.empty())
            joined.push_back(',');
        joined.append(token);
    }
    return joined;
}
// `aura test [--update] [options] [tests/x.aura …]`: run each test with
// cwd = project root and compare its stdout with the .golden beside it.
static int aura_test_a(const std::filesystem::path& root, const std::vector<std::string>& opts,
                       const std::vector<std::string>& picks, bool update) {
    namespace fs = std::filesystem;
    std::error_code ec;
    std::vector<fs::path> tests;
    if (!picks.empty()) {
        for (const auto& p : picks)
            tests.push_back(fs::relative(fs::absolute(p, ec), root, ec));
    } else if (fs::is_directory(root / "tests", ec)) {
        for (const auto& e : fs::recursive_directory_iterator(root / "tests", ec))
            if (e.is_regular_file() && e.path().extension() == ".aura")
                tests.push_back(fs::relative(e.path(), root, ec));
        std::ranges::sort(tests);
    }
    if (tests.empty()) {
        std::println("no tests (tests/*.aura)");
        return 0;
    }
    // Issue #4907: in the prebuilt bundle /proc/self/exe is the bundled
    // loader (rt/ld.so); its bin/aura launcher exports itself as AURA_SELF.
    std::string self;
    if (const char* s = ::aura::config::raw(::aura::config::Key::AURA_SELF);
        s && *s && ::access(s, X_OK) == 0)
        self = s;
    else if (auto p = fs::read_symlink("/proc/self/exe", ec); !ec)
        self = p.string();
    else if (const char* b = ::aura::config::raw(::aura::config::Key::AURA_BIN))
        self = b;
    const auto tmp =
        fs::temp_directory_path(ec) / std::format("aura-test-{}", static_cast<long>(::getpid()));
    fs::create_directories(tmp, ec);
    // Issue #5828: each test child is a plain single-file run, so it does not
    // read the project's aura.toml preset. Resolve it here with the same
    // precedence as `aura run` — CLI --preset, then AURA_PRESET, then
    // aura.toml — and hand it over explicitly. --grant/--deny still layer on
    // top of that preset.
    bool cli_preset = false;
    for (const auto& o : opts) {
        if (o == "--preset" || o.starts_with("--preset=")) {
            cli_preset = true;
            break;
        }
    }
    std::vector<std::string> child_opts = opts;
    if (!cli_preset) {
        std::string preset;
        if (const char* env = std::getenv("AURA_PRESET"); env != nullptr && env[0] != '\0')
            preset = env;
        else
            preset = aura::compiler::pkgcap::project_preset(root.string());
        if (!preset.empty()) {
            child_opts.insert(child_opts.begin(), std::string("--preset"));
            child_opts.insert(child_opts.begin() + 1, std::move(preset));
        }
    }
    bool caller_grant = false;
    bool preset_prod = false;
    for (std::size_t index = 0; index < child_opts.size(); ++index) {
        const std::string& opt = child_opts[index];
        if (opt == "--grant" || opt.starts_with("--grant="))
            caller_grant = true;
        if (opt == "--preset" && index + 1 < child_opts.size() && child_opts[index + 1] == "prod")
            preset_prod = true;
        else if (opt == "--preset=prod")
            preset_prod = true;
    }
    if (!caller_grant && !preset_prod) {
        std::string grant = package_test_grant(root);
        if (!grant.empty()) {
            child_opts.push_back("--grant");
            child_opts.push_back(std::move(grant));
        }
    }
    int failed = 0;
    for (std::size_t i = 0; i < tests.size(); ++i) {
        const auto& t = tests[i];
        const auto out_p = tmp / std::format("{}.out", i);
        const auto err_p = tmp / std::format("{}.err", i);
        std::string cmd = sh_quote(self) + " --quiet";
        for (const auto& o : child_opts)
            cmd += " " + sh_quote(o);
        cmd += " " + sh_quote(t.string()) + " </dev/null >" + sh_quote(out_p.string()) + " 2>" +
               sh_quote(err_p.string());
        const auto t0 = std::chrono::steady_clock::now();
        const int st = std::system(cmd.c_str());
        const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                            std::chrono::steady_clock::now() - t0)
                            .count();
        const int rc = st == -1 ? -1 : WEXITSTATUS(st);
        const std::string got = slurp_a(out_p);
        auto golden = t;
        golden.replace_extension(".golden");
        std::string why;
        if (update && rc == 0) {
            std::ofstream(golden, std::ios::binary) << got;
        } else if (fs::exists(golden, ec)) {
            const std::string want = slurp_a(golden);
            if (got != want) {
                std::size_t line = 1, k = 0;
                while (k < got.size() && k < want.size() && got[k] == want[k])
                    line += got[k++] == '\n';
                auto line_at = [](const std::string& s, std::size_t k) {
                    auto b = s.rfind('\n', k == 0 ? 0 : k - 1);
                    b = (b == std::string::npos || k == 0) ? 0 : b + 1;
                    auto e = s.find('\n', b);
                    return s.substr(b, e == std::string::npos ? std::string::npos : e - b);
                };
                why = std::format("stdout differs from {} at line {}:\n    want: {}\n    got:  {}",
                                  golden.string(), line, line_at(want, k), line_at(got, k));
            }
        }
        if (why.empty() && rc != 0)
            why = std::format("exit {}", rc);
        if (why.empty()) {
            std::println("ok   {} ({} ms)", t.string(), ms);
            continue;
        }
        ++failed;
        std::println("FAIL {} — {}", t.string(), why);
        std::istringstream err(slurp_a(err_p));
        std::string l;
        for (int shown = 0; shown < 8 && std::getline(err, l); ++shown)
            std::println("    {}", l);
    }
    fs::remove_all(tmp, ec);
    std::println("{} passed, {} failed", tests.size() - static_cast<std::size_t>(failed), failed);
    return failed == 0 ? 0 : 1;
}
#ifndef AURA_BUILD_VERSION
#define AURA_BUILD_VERSION "dev"
#endif
// Issue #4935: CLI help. Usage text names the program `aura` (never the
// libexec path of the bundled binary); `--help` prints a short overview on
// stdout, `aura help <cmd>` / `aura <cmd> --help` the command's own usage,
// `aura help --all` the full reference.
struct SubHelp {
    std::string_view name;
    std::string_view summary;
    std::string_view usage;
};
inline constexpr SubHelp kSubHelp[] = {
    {"new", "create a project (aura.toml, tests, CI, README)",
     "usage: aura new [app|evolve|evolve-moo|agent|package|native-package] <dir>\n"
     "\n"
     "Scaffold a project in <dir> (must not exist or be empty).\n"
     "  app             modules + tests (default)\n"
     "  evolve          live AST: each KEEP / ROLLBACK printed in the terminal\n"
     "  evolve-moo      multi-objective + QD search (mock proposer, no LLM)\n"
     "  agent           orchestrated workflow\n"
     "  package         a publishable package ([package], tests, CI)\n"
     "  native-package  a package with native/ext.c and MANIFEST.json\n"
     "  --template NAME is the same as the positional template.\n"},
    {"demo", "watch a definition evolve in the terminal",
     "usage: aura demo [evolve|agent]\n"
     "\n"
     "Run the signature example from a temporary project (nothing to create):\n"
     "  (no arg)  four fixed candidates: KEEP, ROLLBACK, and the live source\n"
     "  agent     two roles propose and check a definition\n"},
    {"run", "run the project entry with its aura.toml preset",
     "usage: aura run [entry.aura] [options] [args…]\n"
     "\n"
     "Run the entry of the enclosing project (aura.toml `entry`, default main.aura).\n"
     "  --preset dev|ci|prod, --grant CAPS, --deny CAPS, --quiet, --keep-going\n"
     "  --locked  fail when aura.lock disagrees with the manifest\n"
     "  --frozen  do not write aura.lock or use the network\n"
     "  --deny-std-leaving  old std requires are errors (or AURA_STD_LEAVING=deny)\n"},
    {"test", "run tests/*.aura against tests/*.golden",
     "usage: aura test [--update] [options] [tests/x.aura …]\n"
     "\n"
     "Each test runs with the project's aura.toml preset (the flag wins, then\n"
     "AURA_PRESET, then the file), the same precedence as aura run.\n"
     "  --update  rewrite the .golden files from the current output\n"
     "  --preset dev|ci|prod, --grant CAPS, --deny CAPS, --quiet\n"
     "  --locked  fail when aura.lock disagrees with the manifest\n"
     "  --frozen  do not write aura.lock or use the network\n"},
    {"add", "add a dependency and update aura.lock",
     "usage: aura add <name>[@<req>] [--git URL] [--path DIR] [--locked] [--frozen] [--offline] "
     "[--json]\n"
     "\n"
     "Write the dependency into aura.toml [dependencies], resolve aura.lock, and\n"
     "fetch it. Without @<req>, the newest published version becomes ^X.Y.Z.\n"
     "A failed resolution or fetch leaves aura.toml and aura.lock unchanged.\n"},
    {"remove", "remove a dependency and update aura.lock",
     "usage: aura remove <name> [--locked] [--frozen] [--offline] [--json]\n"},
    {"update", "raise version constraints to the newest published release",
     "usage: aura update [<name>] [--locked] [--frozen] [--offline] [--json]\n"
     "\n"
     "Raise each constraint's floor to the newest published version it allows\n"
     "(^0.1 -> ^0.1.4) and re-resolve aura.lock; prints old -> new. =X.Y.Z pins\n"
     "and path dependencies stay.\n"},
    {"fetch", "fetch every locked package into the cache",
     "usage: aura fetch [--locked] [--frozen] [--offline] [--json]\n"},
    {"verify", "re-check locked packages against aura.lock",
     "usage: aura verify [--locked] [--frozen] [--offline] [--json] [--deny-yanked]\n"
     "\n"
     "Re-hash the vendor copy, path source, or cache copy of every locked package\n"
     "and the host native artifact; a missing package fails. Does not fetch.\n"
     "A yanked locked version prints its name, version, and aura update <pkg>.\n"
     "--deny-yanked exits non-zero. The default exit code is unchanged.\n"},
    {"tree", "list locked packages by dependency edges",
     "usage: aura tree [--depth N] [--json]\n"
     "\n"
     "List each locked package along the edges from aura.toml and the index.\n"
     "A node already shown is marked duplicate and is not expanded again.\n"
     "  --depth N  stop after N edges from the application\n"
     "Does not write aura.lock and does not use the network.\n"},
    {"why", "explain why a locked package is at its version",
     "usage: aura why <pkg> [--json]\n"
     "\n"
     "Print every path from the application to <pkg> and the constraint that\n"
     "set the version's lower bound: who wrote it and the text they wrote.\n"
     "Does not write aura.lock and does not use the network.\n"},
    {"outdated", "compare locked versions with newer published releases",
     "usage: aura outdated [--json]\n"
     "\n"
     "For each locked package, print the locked version, the newest version\n"
     "still inside every constraint, and the newest version of any major.\n"
     "Does not write aura.lock and does not use the network.\n"},
    {"vendor", "copy locked packages into ./vendor",
     "usage: aura vendor [--frozen]\n"
     "\n"
     "Copy every package in aura.lock into ./vendor and write vendor/MANIFEST.\n"
     "The current target's native artifact is included. Later runs prefer\n"
     "vendor/ over the cache. --frozen and AURA_PKG_OFFLINE=1 do not fetch.\n"
     "Waits for the project lock; a busy lock names the holder pid.\n"},
    {"cache", "list, prune, or verify the package cache",
     "usage: aura cache ls [--json] [--dry-run]\n"
     "       aura cache prune --tmp [--json] [--dry-run]\n"
     "       aura cache prune --older-than DAYS [--json] [--dry-run]\n"
     "       aura cache clean [--json] [--dry-run]\n"
     "       aura cache verify [--json] [--dry-run]\n"
     "\n"
     "Operate on ~/.aura/pkg. ls prints name, version, tree hash, size, and\n"
     "last use. prune --tmp drops crashed install directories. prune\n"
     "--older-than deletes entries last used more than DAYS days ago. clean\n"
     "deletes the cache after restoring write permission. verify recomputes\n"
     "each tree hash and reports a tampered directory without deleting it.\n"},
    {"publish", "open the index pull request for this package",
     "usage: aura publish [--dry-run] [--index DIR] [--sig HEX] [--no-pr] [--json]\n"
     "\n"
     "Print one index line for this package. The tag vX.Y.Z must be the current\n"
     "commit and the worktree must be clean. With GITHUB_TOKEN or a gh login it\n"
     "forks the index, puts the line on branch publish/<name>-<version> of the\n"
     "fork and opens (or updates) the pull request; running it again is safe.\n"
     "Without credentials, or with --no-pr, it prints the line and the manual\n"
     "steps and exits 0. --index appends the line under DIR instead; the same\n"
     "commit and tree is left unchanged. --dry-run checks the same rules and\n"
     "prints the line without writing. --dry-run and a real publish both run\n"
     "aura pkg lint first; an under-declaration is an error and prints no index\n"
     "line. --json prints one object.\n"},
    {"index", "fetch the package index into the local cache",
     "usage: aura index update [--json] [--accept-keys] [--offline]\n"
     "\n"
     "Fetch config.json into ~/.aura/index/<source>/. aura add, update, and fetch\n"
     "download the package files they use. A local AURA_PKG_INDEX directory is\n"
     "read in place. --accept-keys replaces the cached trust root when keys change.\n"
     "  --offline  read the cache only\n"
     "  --json     print one JSON object\n"},
    {"pkg", "build, call, or audit a package",
     "usage: aura pkg build [--target TARGET] [--dest DIR]\n"
     "       aura pkg call <package> <symbol>\n"
     "       aura pkg audit [--preset P] [--grant CAP] [--deny-yanked]\n"
     "       aura pkg doctor [--json]\n"
     "       aura pkg lint [DIR] [--json]\n"
     "\n"
     "build compiles native/ext.c into <name>-<version>-<target>.tar.zst and\n"
     "writes aura.lock.local. It does not change aura.lock and it does not upload.\n"
     "call loads the locked host artifact and prints one integer.\n"
     "audit lists each dependency's declared capabilities and the ones this\n"
     "application allows. It does not fetch and it does not write aura.lock.\n"
     "doctor checks git, curl, tar, zstd, libzstd, the AURA_PKG_* settings and\n"
     "the cache, and lists what this project still needs. It installs nothing;\n"
     "it exits 1 when a check fails.\n"
     "lint infers effects along the require closure and compares them with\n"
     "[package] capabilities. An effect that is used and not declared is an\n"
     "error. A declaration with no call site is a warning. aura publish\n"
     "refuses an under-declaration.\n"},
    {"repl", "interactive REPL with hot reload",
     "usage: aura repl [--preset P] [file.aura]\n"
     "\n"
     "Commands inside: :load FILE, :reload FILE, :ws, :worldline, :snapshot,\n"
     ":restore ID, :help\n"},
    {"agent", "attach a planner/worker/supervisor bus peer",
     "usage: aura agent --role planner|worker|supervisor [options]\n"
     "\n"
     "Attach the bus peer runner (lib/std/bus_agent_cli.aura) as role\n"
     "4 planner, 5 worker or 6 supervisor. A worker claims a task,\n"
     "calls the model (or --mock), heartbeats and completes/fails.\n"
     "\n"
     "  --workspace N, --path PATH, --lease-ms N, --tasks N\n"
     "  --contract, --requirement TEXT, --prompt FILE, --mock, --preset P\n"
     "  --spawn, --spawn-once, --interval-ms N, --spawn-batch N, --drain-ms N\n"
     "\n"
     "The supervisor asks the host for its real CPU/memory slack; the\n"
     "host decides the worker count (no fixed cap) and audits it.\n"
     "With --spawn it also starts/waits for the worker processes and\n"
     "audits each spawn/shrink cycle.\n"},
    {"bus-repro", "re-run a bus KEEP's admission decision from its repro package",
     "usage: aura bus-repro FILE [--json]\n"
     "\n"
     "  FILE holds one reproduction package per line (the `bus:repro` verb\n"
     "  emits them). The decision is re-run offline and compared with the\n"
     "  recorded verdict. Exit 0 when every package reproduces.\n"},
    {"evo", "inspect a project's evolution worldline",
     "usage: aura evo log [--json] [--all] [--run ID|last] [--front] "
     "[--lineage ID]\n"
     "       aura evo report --html DIR\n"
     "       aura evo pkg-trial NEW.lock [--runs N] [--bus FILE] [--json]\n"
     "       aura evo pkg-rollback [SHA256] [--json]\n"
     "\n"
     "  log --front       only the non-dominated candidates (first two objectives)\n"
     "  log --lineage ID  ancestor chain of one record, root -> ID\n"
     "                    ID is a record id (<run>#<seq>), the #<seq> suffix,\n"
     "                    or a candidate name (v2 \"candidate\" or the target column).\n"
     "                    An unknown id is an error when the log has records.\n"
     "  report            score curve, Pareto scatter, HV curve, QD heat map,\n"
     "                    lineage tree, candidate folds, surrogate pre-screen\n"
     "  pkg-trial         replay the project under NEW.lock; keep it only when\n"
     "                    the baseline and every candidate run pass (#5704)\n"
     "  pkg-rollback      switch aura.lock back to a lock pkg-trial saved\n"},
    {"lsp", "language server on stdio (see docs/editor.md)", "usage: aura lsp\n"},
    {"config", "list AURA_* runtime knobs and their current values",
     "usage: aura config [--set] [--json]\n"
     "\n"
     "Print the typed runtime-config table (name, type, default, doc) and the\n"
     "value in effect for this process. The table is the same one the runtime\n"
     "parses once at startup (Issue #5245).\n"
     "  --set   only knobs set in the environment\n"
     "  --json  one JSON object per line\n"},
    {"soft", "run a file with Restricted Mutate on its workspace",
     "usage: aura soft [--allow ffi,write] [--load] file.aura\n"
     "\n"
     "  --allow CAPS  explicit opt-in; never implied\n"},
    {"help", "show help for a command", "usage: aura help [command|--all]\n"},
};
static const SubHelp* find_sub(std::string_view n) {
    for (const auto& h : kSubHelp)
        if (h.name == n)
            return &h;
    return nullptr;
}
static void print_top_help() {
    std::println("aura {} — an AI-native Lisp", AURA_BUILD_VERSION);
    std::println("");
    std::println("usage: aura <command> [args]     project commands");
    std::println("       aura demo                  watch a definition evolve in the terminal");
    std::println("       aura [options] file.aura   run one file (or stdin, or -e EXPR)");
    std::println("");
    std::println("Commands:");
    for (const auto& h : kSubHelp)
        std::println("  {:<6} {}", h.name, h.summary);
    std::println("");
    std::println("Common options:");
    std::println("  -e, --eval EXPR    evaluate EXPR");
    std::println("  --preset dev|ci|prod, --grant CAPS, --deny CAPS   capabilities");
    std::println("  --strict-types       static gate first (exit 4 on error) + runtime contracts");
    std::println("  --error-format json|text   one JSON diagnostic object (file runs)");
    std::println("  --heap-max SIZE            process memory budget (AURA_HEAP_MAX), e.g. 2G");
    std::println("  --fmt, --typecheck, --query Q, --inspect           tools");
    std::println(
        "  A tool positional that exists as a file is that file; any other is source text.");
    std::println("  -V, --version      print version");
    std::println("");
    std::println("Exit codes: 0 ok, 1 runtime, 2 usage, 3 parse, 4 static; --typecheck: 0 clean / "
                 "1 diagnostics");
    std::println("");
    std::println("'aura help <command>' for details; 'aura help --all' for every option.");
}
static std::size_t edit_distance_a(std::string_view a, std::string_view b) {
    std::vector<std::size_t> row(b.size() + 1);
    for (std::size_t j = 0; j <= b.size(); ++j)
        row[j] = j;
    for (std::size_t i = 1; i <= a.size(); ++i) {
        std::size_t prev = row[0];
        row[0] = i;
        for (std::size_t j = 1; j <= b.size(); ++j) {
            const std::size_t cur = row[j];
            row[j] =
                std::min({row[j] + 1, row[j - 1] + 1, prev + (a[i - 1] != b[j - 1] ? 1U : 0U)});
            prev = cur;
        }
    }
    return row[b.size()];
}
// Issue #5245: `aura config` — the typed AURA_* table and the values this
// process resolved, printed from the table the runtime itself parses.
static const char* config_kind_name(::aura::config::Kind k) {
    using ::aura::config::Kind;
    switch (k) {
        case Kind::Flag:
            return "flag";
        case Kind::Integer:
            return "integer";
        case Kind::Real:
            return "real";
        case Kind::Text:
            return "text";
        case Kind::Path:
            return "path";
        case Kind::Size:
            return "size";
        case Kind::Duration:
            return "duration";
    }
    return "text";
}
static std::string config_escape(std::string_view s) {
    std::string out;
    out.reserve(s.size() + 2);
    for (const char c : s) {
        if (c == '"' || c == '\\')
            out.push_back('\\');
        out.push_back(c);
    }
    return out;
}
static int cmd_config(int argc, char* argv[]) {
    bool json = false;
    bool only_set = false;
    for (int i = 2; i < argc; ++i) {
        const std::string_view a(argv[i]);
        if (a == "--json")
            json = true;
        else if (a == "--set")
            only_set = true;
        else if (a == "--help" || a == "-h") {
            std::print("{}", find_sub("config")->usage);
            return 0;
        } else {
            std::println(std::cerr, "error: unknown option '{}'", a);
            std::print(std::cerr, "{}", find_sub("config")->usage);
            return 2;
        }
    }
    ::aura::config::initialize();
    if (!json)
        std::println("{:<46} {:<9} {:<8} {}", "NAME", "TYPE", "SET", "VALUE");
    for (const auto& e : ::aura::config::entries()) {
        const char* v = ::aura::config::raw(e.key);
        const bool set = v != nullptr;
        if (only_set && !set)
            continue;
        if (json) {
            std::println(
                R"({{"name":"{}","type":"{}","default":"{}","set":{},"value":"{}","doc":"{}"}})",
                e.name, config_kind_name(e.kind), config_escape(e.default_value),
                set ? "true" : "false", config_escape(v ? v : ""), config_escape(e.doc));
            continue;
        }
        std::println("{:<46} {:<9} {:<8} {}", e.name, config_kind_name(e.kind), set ? "yes" : "no",
                     set ? v : std::string_view("(default)"));
    }
    return 0;
}
// Issue #4913: project front door. Returns an exit code for the commands it
// finishes itself (new, test); otherwise rewrites argv for the normal path
// (run → `aura [opts] <entry>`, soft/caps + --load → the file face, which the
// #4908 gate holds to the same semantics as --load).
static std::vector<std::string> g_front_args;
static std::vector<char*> g_front_argv;
// Issue #4911: `aura repl [FILE]` — REPL even on a pipe, FILE pre-:load'ed.
static bool g_repl = false;
static std::string g_repl_file;
static std::optional<int> front_door(int& argc, char**& argv) {
    if (argc < 2)
        return std::nullopt;
    auto rewrite = [&](std::vector<std::string> args) {
        g_front_args = std::move(args);
        g_front_argv.clear();
        for (auto& s : g_front_args)
            g_front_argv.push_back(s.data());
        g_front_argv.push_back(nullptr);
        argc = static_cast<int>(g_front_args.size());
        argv = g_front_argv.data();
    };
    const std::string_view sub(argv[1]);
    // Issue #5245: read-only environment/config dump.
    if (sub == "config")
        return cmd_config(argc, argv);
    // Issue #4934: `aura --version` / `-V` → "aura <version> (<git sha>)".
    // AURA_BUILD_VERSION is `nightly`, `X.Y.Z` (release tag) or `dev`.
    if (sub == "--version" || sub == "-V") {
        std::println("aura {} ({})", AURA_BUILD_VERSION, AURA_BUILD_GIT_SHA);
        return 0;
    }
    // Issue #4935: help never falls through to a command's side effects.
    if (sub == "--help" || sub == "-h" || (sub == "help" && argc == 2)) {
        print_top_help();
        return 0;
    }
    // #5559: `aura doctor` is the C compiler probe, not a project command.
    // A file of that name is `aura ./doctor`.
    if (sub == "doctor")
        return std::nullopt;
    if (sub == "help") {
        const std::string_view what(argv[2]);
        if (what == "--all" || what == "-a") {
            rewrite({argv[0], "--help-all"});
            return std::nullopt;
        }
        if (what == "--help" || what == "-h") {
            std::print("{}", find_sub("help")->usage);
            return 0;
        }
        if (const auto* h = find_sub(what)) {
            std::print("{}", h->usage);
            return 0;
        }
        std::println(std::cerr, "error: unknown command '{}'", what);
        std::println(std::cerr, "hint: 'aura --help' lists the commands");
        return 1;
    }
    if (const auto* h = find_sub(sub)) {
        for (int i = 2; i < argc; ++i) {
            const std::string_view a(argv[i]);
            if (a == "--")
                break;
            if (a == "--help" || a == "-h") {
                std::print("{}", h->usage);
                return 0;
            }
        }
    } else if (!sub.empty() && sub[0] != '-' && sub.find('/') == std::string_view::npos &&
               sub.find('.') == std::string_view::npos) {
        // A bare word that is no command and no file: say so instead of
        // "cannot open program file".
        std::error_code ec;
        if (!std::filesystem::exists(std::string(sub), ec)) {
            std::println(std::cerr, "error: unknown command '{}'", sub);
            const SubHelp* best = nullptr;
            std::size_t bd = 3;
            for (const auto& h : kSubHelp)
                if (const auto d = edit_distance_a(sub, h.name); d < bd)
                    bd = d, best = &h;
            if (best)
                std::println(std::cerr, "hint: did you mean 'aura {}'?", best->name);
            std::println(std::cerr,
                         "hint: 'aura --help' lists the commands; 'aura {}.aura' runs a file", sub);
            return 1;
        }
    }
    if (sub == "agent") {
        int code = 0;
        auto args = agent_argv(argc, argv, &code);
        if (!args)
            return code;
        rewrite(std::move(*args));
        return std::nullopt;
    }
    if (sub == "new")
        return aura_new(argc, argv);
    if (sub == "demo") {
        if (argc > 3) {
            std::println(std::cerr, "usage: aura demo [evolve|agent]");
            return 1;
        }
        const std::string_view tpl = argc == 3 ? argv[2] : "evolve";
        if (tpl != "evolve" && tpl != "agent") {
            std::println(std::cerr, "error: unknown demo '{}'", tpl);
            std::println(std::cerr,
                         "hint: evolve (KEEP / ROLLBACK worldline) or agent (two roles)");
            return 1;
        }
        const auto dir = make_demo(tpl);
        if (!dir)
            return 1;
        std::error_code ec;
        std::filesystem::current_path(*dir, ec);
        if (ec) {
            std::println(std::cerr, "error: cannot enter {}: {}", dir->string(), ec.message());
            return 1;
        }
        // Same file face as `aura main.aura`, with the preset the template's
        // aura.toml names, so the record matches `aura new … && aura run`.
        rewrite({argv[0], "--preset", "dev", "main.aura"});
        return std::nullopt;
    }
    if (sub == "evo")
        return aura_evo(argc, argv);
    if (sub == "bus-repro")
        return aura_bus_repro(argc, argv);
    if (sub == "index")
        return aura::cli::run_index_command(argc, argv);
    if (sub == "cache")
        return aura::cli::run_cache_command(argc, argv);
    if (aura::cli::is_package_command(sub)) {
        std::error_code pkg_cmd_ec;
        const auto pkg_cmd_cwd = std::filesystem::current_path(pkg_cmd_ec);
        const auto pkg_cmd_root = find_project_root(pkg_cmd_cwd);
        if (!pkg_cmd_root) {
            std::println(std::cerr, "error: no aura.toml in {} or any parent directory",
                         pkg_cmd_cwd.string());
            return 1;
        }
        return aura::cli::run_package_command(*pkg_cmd_root, argc, argv);
    }
    if (sub == "vendor") {
        bool frozen = false;
        for (int i = 2; i < argc; ++i) {
            const std::string_view flag(argv[i]);
            if (flag == "--frozen") {
                frozen = true;
            } else {
                std::println(std::cerr, "usage: aura vendor [--frozen]");
                return 1;
            }
        }
        std::error_code vendor_ec;
        const auto vendor_cwd = std::filesystem::current_path(vendor_ec);
        const auto vendor_root = find_project_root(vendor_cwd);
        if (!vendor_root) {
            std::println(std::cerr, "error: no aura.toml in {} or any parent directory",
                         vendor_cwd.string());
            return 1;
        }
        aura::cli::ProjectEditLock project_lock;
        std::string lock_error;
        if (!project_lock.acquire(*vendor_root, lock_error)) {
            std::println(std::cerr, "{}", lock_error);
            return 1;
        }
        std::string vendor_error;
        if (!aura::pkg::vendor_project(*vendor_root, frozen, vendor_error)) {
            std::println(std::cerr, "{}", vendor_error);
            return 1;
        }
        return 0;
    }
    if (sub == "publish") {
        std::string index_dir;
        std::string signature;
        bool write_index = false;
        bool dry_run = false;
        bool no_pr = false;
        bool publish_json = false;
        for (int i = 2; i < argc; ++i) {
            const std::string_view flag(argv[i]);
            if (flag == "--dry-run") {
                dry_run = true;
            } else if (flag == "--no-pr") {
                no_pr = true;
            } else if (flag == "--json") {
                publish_json = true;
            } else if (flag == "--index") {
                if (i + 1 >= argc) {
                    std::println(std::cerr, "usage: aura publish [--dry-run] [--index DIR] [--sig "
                                            "HEX] [--no-pr] [--json]");
                    return 1;
                }
                index_dir = argv[++i];
                write_index = true;
            } else if (flag == "--sig") {
                if (i + 1 >= argc) {
                    std::println(std::cerr, "usage: aura publish [--dry-run] [--index DIR] [--sig "
                                            "HEX] [--no-pr] [--json]");
                    return 1;
                }
                signature = argv[++i];
            } else {
                std::println(
                    std::cerr,
                    "usage: aura publish [--dry-run] [--index DIR] [--sig HEX] [--no-pr] [--json]");
                return 1;
            }
        }
        std::error_code publish_ec;
        const auto publish_cwd = std::filesystem::current_path(publish_ec);
        const auto publish_root = find_project_root(publish_cwd);
        if (!publish_root) {
            std::println(std::cerr, "error: no aura.toml in {} or any parent directory",
                         publish_cwd.string());
            return 1;
        }
        std::string line;
        std::string publish_error;
        // Issue #5821: no --index / --dry-run means "publish": open the index
        // pull request with the publisher's own credentials when there are any.
        std::string token;
        std::string token_source;
        const auto quote = [](std::string_view value) {
            return std::format("\"{}\"", json_escape(value));
        };
        const bool open_pr =
            !write_index && !dry_run && !no_pr && aura::cli::publisher_token(token, token_source);
        if (open_pr) {
            aura::cli::PublishPr pr;
            const bool opened = aura::cli::publish_pull_request(*publish_root, signature, token,
                                                                line, pr, publish_error);
            std::ranges::fill(token, '\0');
            if (!opened) {
                std::println(std::cerr, "{}", publish_error);
                return 1;
            }
            if (publish_json) {
                std::println("{{\"line\":{},\"pr\":{{\"url\":{},\"number\":{},\"state\":{},"
                             "\"branch\":{},\"fork\":{},\"credentials\":{}}}}}",
                             line, quote(pr.url),
                             pr.number.empty() ? std::string("null") : pr.number, quote(pr.state),
                             quote(pr.branch), quote(pr.fork), quote(token_source));
            } else {
                std::println("{}", line);
                std::println("pull request ({}): {}", pr.state, pr.url);
            }
            return 0;
        }
        if (!aura::cli::publish_index_line(*publish_root, index_dir, write_index && !dry_run,
                                           signature, line, publish_error)) {
            std::println(std::cerr, "{}", publish_error);
            return 1;
        }
        const bool manual = !write_index && !dry_run;
        if (publish_json) {
            std::string steps = "[";
            if (manual) {
                bool first = true;
                for (const std::string& step : aura::cli::publish_manual_steps(line)) {
                    if (!first)
                        steps.push_back(',');
                    first = false;
                    steps += quote(step);
                }
            }
            steps.push_back(']');
            std::println("{{\"line\":{},\"pr\":null,\"manual\":{}}}", line, steps);
            return 0;
        }
        std::println("{}", line);
        if (manual) {
            std::println(std::cerr, "{}",
                         no_pr ? "note: --no-pr; open the index pull request by hand:"
                               : "note: no GitHub credentials (GITHUB_TOKEN or a gh login); "
                                 "open the index pull request by hand:");
            int step_no = 0;
            for (const std::string& step : aura::cli::publish_manual_steps(line))
                std::println(std::cerr, "  {}. {}", ++step_no, step);
        }
        return 0;
    }
    if (sub == "pkg") {
        const auto* pkg_help = find_sub("pkg");
        auto usage = [&]() {
            std::print(std::cerr, "{}", pkg_help->usage);
            return 1;
        };
        if (argc < 3)
            return usage();
        const std::string_view action(argv[2]);
        if (action == "lint") {
            bool as_json = false;
            std::string lint_dir;
            for (int index = 3; index < argc; ++index) {
                const std::string_view flag(argv[index]);
                if (flag == "--json") {
                    as_json = true;
                    continue;
                }
                if (flag.starts_with('-') || !lint_dir.empty())
                    return usage();
                lint_dir = std::string(flag);
            }
            std::filesystem::path lint_root;
            if (!lint_dir.empty()) {
                std::error_code lint_ec;
                if (!std::filesystem::is_directory(lint_dir, lint_ec)) {
                    std::println(std::cerr, "error: {} is not a directory", lint_dir);
                    return 1;
                }
                lint_root = lint_dir;
            } else {
                std::error_code lint_ec;
                const auto lint_cwd = std::filesystem::current_path(lint_ec);
                const auto found = find_project_root(lint_cwd);
                if (!found) {
                    std::println(std::cerr, "error: no aura.toml in {} or any parent directory",
                                 lint_cwd.string());
                    return 1;
                }
                lint_root = *found;
            }
            const auto report = aura::compiler::pkglint::lint_package(lint_root);
            if (as_json) {
                std::println("{}", report.json);
                return report.ok ? 0 : 1;
            }
            if (!report.errors.empty())
                std::print(std::cerr, "{}", report.errors);
            if (!report.warnings.empty())
                std::print(std::cerr, "{}", report.warnings);
            if (!report.unknown.empty())
                std::print(std::cerr, "{}", report.unknown);
            if (!report.summary.empty())
                std::println("{}", report.summary);
            return report.ok ? 0 : 1;
        }
        std::error_code pkg_ec;
        const auto pkg_cwd = std::filesystem::current_path(pkg_ec);
        const auto pkg_root = find_project_root(pkg_cwd);
        if (action == "doctor") {
            // Issue #5818: works outside a project too.
            bool doctor_json = false;
            for (int i = 3; i < argc; ++i) {
                if (std::string_view(argv[i]) != "--json")
                    return usage();
                doctor_json = true;
            }
            return aura::cli::run_pkg_doctor(pkg_root, doctor_json);
        }
        if (!pkg_root) {
            std::println(std::cerr, "error: no aura.toml in {} or any parent directory",
                         pkg_cwd.string());
            return 1;
        }
        if (action == "build") {
            std::string target;
            std::filesystem::path dest;
            for (int i = 3; i < argc; ++i) {
                const std::string_view flag(argv[i]);
                if (flag != "--target" && flag != "--dest")
                    return usage();
                if (i + 1 >= argc)
                    return usage();
                if (flag == "--target")
                    target = argv[++i];
                else
                    dest = argv[++i];
            }
            aura::pkg::BuiltArtifact built;
            std::string pkg_error;
            if (!aura::pkg::build_native_package(*pkg_root, target, dest, built, pkg_error)) {
                std::println(std::cerr, "{}", pkg_error);
                return 1;
            }
            std::println("{{\"target\":\"{}\",\"url\":\"{}\",\"sha256\":\"{}\"}}",
                         json_escape(built.target), json_escape(built.url),
                         json_escape(built.sha256));
            return 0;
        }
        if (action == "call") {
            if (argc != 5)
                return usage();
            int value = 0;
            std::string pkg_error;
            if (!aura::pkg::call_locked_native(*pkg_root, argv[3], argv[4], value, pkg_error)) {
                std::println(std::cerr, "{}", pkg_error);
                return 1;
            }
            std::println("{}", value);
            return 0;
        }
        if (action == "audit") {
            std::string preset_flag;
            std::string grants;
            bool saw_preset = false;
            bool deny_yanked = false;
            for (int i = 3; i < argc; ++i) {
                const std::string_view flag(argv[i]);
                std::string_view name = flag;
                std::string_view inline_value;
                bool inline_form = false;
                if (flag.starts_with("--")) {
                    const auto eq = flag.find('=');
                    if (eq != std::string_view::npos) {
                        name = flag.substr(0, eq);
                        inline_value = flag.substr(eq + 1);
                        inline_form = true;
                    }
                }
                auto take_value = [&](std::string& dest) -> bool {
                    if (inline_form) {
                        dest = std::string(inline_value);
                        return true;
                    }
                    if (i + 1 >= argc)
                        return false;
                    dest = argv[++i];
                    return true;
                };
                if (name == "--preset") {
                    std::string value;
                    if (!take_value(value))
                        return usage();
                    preset_flag = std::move(value);
                    saw_preset = true;
                } else if (name == "--grant") {
                    std::string value;
                    if (!take_value(value))
                        return usage();
                    if (!grants.empty())
                        grants.push_back(',');
                    grants += value;
                } else if (name == "--deny-yanked") {
                    if (inline_form)
                        return usage();
                    deny_yanked = true;
                } else {
                    return usage();
                }
            }
            std::string preset = preset_flag;
            if (!saw_preset) {
                if (const char* env = std::getenv("AURA_PRESET"); env != nullptr && env[0] != '\0')
                    preset = env;
                else
                    preset = aura::compiler::pkgcap::project_preset(pkg_root->string());
            }
            bool sandbox_off = false;
            if (preset == "dev")
                if (const char* sandbox = std::getenv("AURA_SANDBOX");
                    sandbox != nullptr && std::string_view(sandbox) == "off")
                    sandbox_off = true;
            const auto decided =
                aura::compiler::pkgcap::grant_from_preset(preset, grants, sandbox_off);
            if (!decided.ok) {
                std::print(std::cerr, "{}", decided.error);
                return 1;
            }
            const auto rows = aura::compiler::pkgcap::audit_packages(pkg_root->string());
            const auto text = aura::compiler::pkgcap::format_audit(rows, decided.bits);
            if (!text.empty())
                std::print("{}", text);
            std::vector<aura::cli::YankHit> hits;
            bool index_known = false;
            std::string yank_error;
            if (!aura::cli::yanked_locks(*pkg_root, hits, index_known, yank_error)) {
                std::println(std::cerr, "{}", yank_error);
                return 1;
            }
            if (index_known)
                aura::cli::warn_yanked(hits);
            if (deny_yanked && !hits.empty())
                return 1;
            return 0;
        }
        return usage();
    }
    if (sub == "lsp")
        return aura_lsp();
    if (sub == "repl") {
        // `aura repl [--preset P|--grant C|--deny C|…] [FILE]`: options pass
        // through to the normal parser; FILE is :load'ed by the REPL itself.
        g_repl = true;
        std::vector<std::string> args{argv[0]};
        for (int i = 2; i < argc; ++i) {
            const std::string_view a(argv[i]);
            if (!a.starts_with("-")) {
                g_repl_file = argv[i];
                continue;
            }
            args.emplace_back(a);
            if ((a == "--preset" || a == "--grant" || a == "--deny") && i + 1 < argc)
                args.emplace_back(argv[++i]);
        }
        rewrite(std::move(args));
        return std::nullopt;
    }
    namespace fs = std::filesystem;
    if (sub == "run" || sub == "test") {
        std::vector<std::string> opts, pos;
        bool quiet = false, update = false, want_locked = false, want_frozen = false;
        for (int i = 2; i < argc; ++i) {
            const std::string_view a(argv[i]);
            if (a == "--update" && sub == "test") {
                update = true;
            } else if (a == "--locked") {
                want_locked = true;
            } else if (a == "--frozen") {
                want_frozen = true;
            } else if (a == "--deny-std-leaving") {
                cli_migrate_std::deny_std_leaving();
            } else if (!a.empty() && a[0] == '-') {
                quiet = quiet || a == "--quiet";
                opts.emplace_back(a);
                if (caps_flag_with_value(a) && i + 1 < argc)
                    opts.emplace_back(argv[++i]);
            } else {
                pos.emplace_back(a);
            }
        }
        std::error_code ec;
        const auto cwd = fs::current_path(ec);
        const fs::path start =
            (sub == "run" && !pos.empty()) ? fs::absolute(pos[0], ec).parent_path() : cwd;
        const auto root = find_project_root(start);
        if (!root) {
            std::println(std::cerr, "error: no aura.toml in {} or any parent directory",
                         start.string());
            std::println(std::cerr,
                         "hint: '{} new app <dir>' creates a project; '{} file.aura' "
                         "runs a single file",
                         "aura", "aura");
            return 1;
        }
        std::vector<std::string> abs_pos;
        for (const auto& p : pos)
            abs_pos.push_back(fs::absolute(p, ec).string());
        fs::current_path(*root, ec);
        if (ec) {
            std::println(std::cerr, "error: cannot enter {}: {}", root->string(), ec.message());
            return 1;
        }
        // Issue #5501: the project face is the one place aura.toml may pick
        // the preset (the user pointed at this project). A single-file run
        // stays on the Restricted default.
        g_trust_project = true;
        // Module paths are project-root relative: (require "lib/x").
        std::string ap = root->string();
        if (const char* old = ::aura::config::raw(::aura::config::Key::AURA_PATH); old && *old)
            ap += std::string(":") + old;
        ::setenv("AURA_PATH", ap.c_str(), 1);
        ::aura::config::reload(); // Issue #5245: same single-parse snapshot
        const auto toml = *root / "aura.toml";
        // Issue #5694: only this project face checks the manifest. A
        // single-file run does not. Dump prints the struct and returns
        // before entry resolution, so it does not run the program.
        switch (aura::cli::check_project_manifest(toml)) {
            case aura::cli::ManifestCheck::Fail:
                return 1;
            case aura::cli::ManifestCheck::Dump:
                return 0;
            case aura::cli::ManifestCheck::Ok:
                break;
        }
        // Issue #5695: load aura.lock on this project face. A moved tag or a
        // mismatched tree or artifact hash fails before the program runs.
        // No catalog and no lock keeps the previous record-only behavior.
        aura::cli::LockMode lock_mode = aura::cli::LockMode::Update;
        if (want_locked)
            lock_mode = aura::cli::LockMode::Locked;
        if (want_frozen)
            lock_mode = aura::cli::LockMode::Frozen;
        if (aura::cli::check_project_lock(*root, lock_mode) == aura::cli::LockCheck::Fail)
            return 1;
        // #5696: require maps locked packages from this project. --frozen
        // reads the vendor directory and the cache and does not fetch.
        ::setenv("AURA_PKG_PROJECT", root->c_str(), 1);
        if (want_frozen)
            ::setenv("AURA_PKG_FROZEN", "1", 1);
        if (sub == "test")
            return aura_test_a(*root, opts, abs_pos, update);
        // Issue #4910: a project run keeps its worldline in .aura/evo/log.jsonl
        // (aura evo log / report read it). AURA_EVO_LOG= (empty) turns it off.
        if (!::aura::config::raw(::aura::config::Key::AURA_EVO_LOG)) {
            ::setenv("AURA_EVO_LOG", (*root / ".aura" / "evo" / "log.jsonl").c_str(), 1);
            ::aura::config::reload(); // Issue #5245: same single-parse snapshot
        }
        std::string entry = abs_pos.empty() ? read_toml_key(toml, "entry") : abs_pos[0];
        if (entry.empty())
            entry = "main.aura";
        if (!abs_pos.empty())
            entry = fs::relative(entry, *root, ec).string();
        if (!fs::is_regular_file(*root / entry, ec)) {
            std::println(std::cerr, "error: entry '{}' not found in {}", entry, root->string());
            std::println(std::cerr, "hint: set entry = \"main.aura\" in aura.toml");
            return 1;
        }
        if (!quiet) {
            const auto out = read_toml_key(toml, "out");
            std::println(std::cerr, "aura: project={} entry={}{}", root->string(), entry,
                         out.empty() ? std::string() : " out=" + (*root / out).string());
        }
        std::vector<std::string> args{argv[0]};
        args.insert(args.end(), opts.begin(), opts.end());
        args.push_back(entry);
        args.insert(args.end(), pos.begin() + (pos.empty() ? 0 : 1), pos.end());
        rewrite(std::move(args));
        return std::nullopt;
    }
    // soft / --preset / --grant … followed by --load f → the file face.
    std::vector<std::string> args{argv[0]};
    int i = 1;
    for (; i < argc; ++i) {
        const std::string_view a(argv[i]);
        if ((a == "soft" && i == 1) || a == "--quiet" || a == "--keep-going" ||
            a.starts_with("--preset=") || a.starts_with("--grant=") || a.starts_with("--deny=") ||
            a.starts_with("--allow=")) {
            args.emplace_back(a);
            continue;
        }
        if (caps_flag_with_value(a) && i + 1 < argc) {
            args.emplace_back(a);
            args.emplace_back(argv[++i]);
            continue;
        }
        break;
    }
    if (i > 1 && i < argc && std::string_view(argv[i]) == "--load") {
        for (++i; i < argc; ++i)
            args.emplace_back(argv[i]);
        rewrite(std::move(args));
        return std::nullopt;
    }
    // Issue #4908 / #4912: a plain `--load f` must honour the same preset as
    // `aura f` (AURA_PRESET, or preset = "..." in ./aura.toml or next to f).
    // The snapshot face never resolves presets, so the Restricted default
    // denied what the file face granted. Route it through the file face,
    // exactly as an explicit `--preset dev --load f` already is. Under
    // AURA_SANDBOX=off a preset grants nothing, so keep the snapshot face.
    if (i == 1 && argc > 2 && std::string_view(argv[1]) == "--load") {
        const char* sb = ::aura::config::raw(::aura::config::Key::AURA_SANDBOX);
        const char* ev = ::aura::config::raw(::aura::config::Key::AURA_PRESET);
        // AURA_SANDBOX=off is ignored on the default face, so it must not
        // keep an explicit preset (AURA_PRESET) off the file face either.
        (void)sb;
        if ((ev && *ev) || !read_toml_preset(argv[2]).empty()) {
            for (int j = 2; j < argc; ++j)
                args.emplace_back(argv[j]);
            rewrite(std::move(args));
        }
    }
    return std::nullopt;
}
// Issue #4908: a producer location the evaluator really recorded. 1:1 of the
// root source is the "no location" stamp (an `error` call without a
// recorded producer), not the first column of the file.
template <class OptLoc> static bool recorded_loc(const OptLoc& el) {
    if (!el || !el->valid())
        return false;
    return el->file_id != 0 || el->line != 1 || el->column != 1;
}
static std::vector<TopLevelForm> split_top_level_forms_a(std::string_view src) {
    // Issue #4869: reader-aware top-level form split. The caller has already
    // parsed the whole source successfully, so this only has to find form
    // boundaries under the reader's lexical rules: strings with escapes,
    // #\ character literals (including #\ ( and #\"), |...| symbols,
    // ; comments, quote prefixes, and #( vectors. The old hand counter
    // treated #\ ( as a list open and '()' in a block comment as code.
    std::vector<TopLevelForm> out;
    const std::size_t n = src.size();
    std::size_t form_start = std::string_view::npos;
    std::uint32_t line = 1;
    std::size_t line_start = 0;
    std::uint32_t form_line = 1;
    std::uint32_t form_col = 1;
    int depth = 0;
    auto start_form = [&](std::size_t at) {
        if (form_start == std::string_view::npos) {
            form_start = at;
            form_line = line;
            form_col = static_cast<std::uint32_t>(at - line_start) + 1;
        }
    };
    auto flush_atom = [&](std::size_t end) {
        if (depth == 0 && form_start != std::string_view::npos) {
            out.push_back(
                {std::string(src.substr(form_start, end - form_start)), form_line, form_col});
            form_start = std::string_view::npos;
        }
    };
    for (std::size_t i = 0; i < n;) {
        char c = src[i];
        if (c == '\n') {
            ++i;
            ++line;
            line_start = i;
            continue;
        }
        if (c == ' ' || c == '\t' || c == '\r') {
            ++i;
            continue;
        }
        if (c == ';') {
            while (i < n && src[i] != '\n')
                ++i;
            continue;
        }
        if (c == '#' && i + 1 < n && src[i + 1] == '|') {
            // Issue #4875: R7RS block comment. A complete one is whitespace
            // between forms; an unterminated one stays in the current chunk
            // so the parser reports it and no later-looking form runs.
            const std::size_t comment_start = i;
            i += 2;
            int nest = 1; // R7RS: block comments nest
            bool closed = false;
            while (i < n) {
                if (src[i] == '#' && i + 1 < n && src[i + 1] == '|') {
                    i += 2;
                    ++nest;
                    continue;
                }
                if (src[i] == '|' && i + 1 < n && src[i + 1] == '#') {
                    i += 2;
                    if (--nest == 0) {
                        closed = true;
                        break;
                    }
                    continue;
                }
                if (src[i] == '\n') {
                    ++line;
                    line_start = i + 1;
                }
                ++i;
            }
            if (closed)
                continue;
            // Unterminated: keep the remainder as the current chunk.
            start_form(comment_start);
            continue;
        }
        if (c == '"') {
            start_form(i);
            ++i;
            while (i < n) {
                if (src[i] == '\\') {
                    i += (i + 1 < n) ? 2 : 1;
                    continue;
                }
                if (src[i] == '"') {
                    ++i;
                    break;
                }
                if (src[i] == '\n') {
                    ++line;
                    line_start = i + 1;
                }
                ++i;
            }
            flush_atom(i);
            continue;
        }
        if (c == '#' && i + 1 < n && src[i + 1] == '\\') {
            start_form(i);
            i += 2;
            if (i < n) {
                if (std::isalpha(static_cast<unsigned char>(src[i]))) {
                    while (i < n &&
                           (std::isalnum(static_cast<unsigned char>(src[i])) || src[i] == '-'))
                        ++i;
                } else {
                    ++i; // the literal character itself, even ( ) " ; space
                }
            }
            flush_atom(i);
            continue;
        }
        if (c == '|') {
            start_form(i);
            ++i;
            while (i < n) {
                if (src[i] == '\\') {
                    i += (i + 1 < n) ? 2 : 1;
                    continue;
                }
                if (src[i] == '|') {
                    ++i;
                    break;
                }
                if (src[i] == '\n') {
                    ++line;
                    line_start = i + 1;
                }
                ++i;
            }
            flush_atom(i);
            continue;
        }
        if (c == '\'' || c == '`' || c == ',') {
            start_form(i);
            ++i;
            if (c == ',' && i < n && src[i] == '@')
                ++i;
            continue;
        }
        if (c == '(' || c == '[') {
            start_form(i);
            ++depth;
            ++i;
            continue;
        }
        if (c == '#' && i + 1 < n && src[i + 1] == '(') {
            start_form(i);
            ++depth;
            i += 2;
            continue;
        }
        if (c == ')' || c == ']') {
            if (depth > 0)
                --depth;
            ++i;
            if (depth == 0)
                flush_atom(i);
            continue;
        }
        // Atom (identifier, number, #t/#f, dotted tail, ...).
        start_form(i);
        ++i;
        while (i < n) {
            char d = src[i];
            if (d == ' ' || d == '\t' || d == '\r' || d == '\n' || d == '(' || d == ')' ||
                d == '[' || d == ']' || d == ';' || d == '"' || d == '\'' || d == '`' || d == ',' ||
                d == '|')
                break;
            if (d == '#' && i + 1 < n && (src[i + 1] == '\\' || src[i + 1] == '('))
                break;
            ++i;
        }
        flush_atom(i);
    }
    if (form_start != std::string_view::npos)
        out.push_back({std::string(src.substr(form_start)), form_line, form_col});
    return out;
}
// Sync --serve protocol, extracted from aura_main. The dispatcher only
// selects the mode. Session ownership, the workspace tree, and every JSON
// reply stay in these helpers.
struct SyncServeState {
    bool soft_shared_graph = false;
    void* shared_workspace_tree = nullptr;
    std::unordered_map<std::string, aura::compiler::CompilerService,
                       aura::core::TransparentStringHash, std::equal_to<>>
        sessions;
    std::unordered_set<std::string> session_names;
    std::string active_session = "default";
    aura::compiler::CompilerService& resolve() {
        if (soft_shared_graph)
            return sessions.at("default");
        return sessions[active_session];
    }
};
using ServeCmd = std::unordered_map<std::string, std::string, aura::core::TransparentStringHash,
                                    std::equal_to<>>;
static void serve_json_session(SyncServeState& st, ServeCmd& cmd) {
    auto act_it = cmd.find("action");
    auto action = (act_it != cmd.end()) ? act_it->second : std::string{};
    if (action == "list") {
        std::println("{{\"status\":\"ok\",\"sessions\":[");
        bool first = true;
        for (const auto& sn : st.session_names) {
            if (!first)
                std::println(",");
            first = false;
            std::print("  \"{}\"", json_escape(sn));
        }
        std::println("],\"active\":\"{}\"}}", json_escape(st.active_session));
        return;
    }
    if (action == "delete") {
        auto name_it = cmd.find("name");
        if (name_it == cmd.end() || name_it->second == "default") {
            std::println("{{\"status\":\"error\",\"msg\":\"cannot delete default "
                         "session\"}}");
            return;
        }
        auto& sname = name_it->second;
        // Issue #955: drop process-global registry entry BEFORE
        // destroying the CompilerService (UAF otherwise).
        if (st.session_names.count(sname)) {
            aura::compiler::CompilerService::unregister_session(sname);
            // Issue #955 observability (via active session metrics if present)
            st.resolve().metrics().session_registry_unregisters_total.fetch_add(
                1, std::memory_order_relaxed);
            st.session_names.erase(sname);
            if (!st.soft_shared_graph)
                st.sessions.erase(sname);
            if (st.active_session == sname) {
                st.active_session = "default";
            }
            std::println("{{\"status\":\"deleted\",\"session\":\"{}\"}}", json_escape(sname));
        } else {
            std::println("{{\"status\":\"error\",\"msg\":\"session not found\"}}");
        }
        return;
    }
    // Default: activate / create session
    auto name_it = cmd.find("name");
    if (name_it == cmd.end()) {
        std::println("{{\"status\":\"error\",\"msg\":\"missing name field\"}}");
        return;
    }
    auto& sname = name_it->second;
    auto real_name = (sname.find("new:") == 0) ? sname.substr(4) : sname;
    bool created = st.session_names.insert(real_name).second;
    if (created) {
        if (st.soft_shared_graph) {
            // Soft (#4047 B): alias named session → shared default CS
            aura::compiler::CompilerService::register_session(real_name,
                                                              &st.sessions.at("default"));
        } else {
            auto [it, _] = st.sessions.try_emplace(real_name);
            it->second.set_session_id(real_name);
            it->second.set_workspace_tree(st.shared_workspace_tree);
            aura::compiler::CompilerService::register_session(real_name, &it->second);
        }
    }
    if (created)
        std::println("{{\"status\":\"created\",\"session\":\"{}\"}}", json_escape(real_name));
    else
        std::println("{{\"status\":\"ok\",\"session\":\"{}\"}}", json_escape(real_name));
    st.active_session = real_name;
    return;
}
static void serve_json_module(aura::compiler::CompilerService& cs, ServeCmd& cmd) {
    auto action_it = cmd.find("action");
    auto name_it = cmd.find("name");
    if (action_it == cmd.end()) {
        std::println("{{\"status\":\"error\",\"msg\":\"missing action field\"}}");
        return;
    }
    auto& action = action_it->second;
    if (action == "compile") {
        auto code_it = cmd.find("code");
        if (name_it == cmd.end() || code_it == cmd.end()) {
            std::println("{{\"status\":\"error\",\"msg\":\"missing name or code field\"}}");
            return;
        }
        auto result = cs.compile_module(name_it->second, code_it->second);
        if (result) {
            std::println("{{\"status\":\"ok\",\"module\":\"{}\"}}", json_escape(name_it->second));
        } else {
            std::println("{{\"status\":\"error\",\"msg\":\"{}\"}}",
                         json_escape(result.error().message));
        }
    } else if (action == "unload") {
        if (name_it == cmd.end()) {
            std::println("{{\"status\":\"error\",\"msg\":\"missing name field\"}}");
            return;
        }
        cs.unload_module(name_it->second);
        std::println("{{\"status\":\"ok\",\"unloaded\":\"{}\"}}", json_escape(name_it->second));
    } else if (action == "reload") {
        if (name_it == cmd.end()) {
            std::println("{{\"status\":\"error\",\"msg\":\"missing name field\"}}");
            return;
        }
        auto result = cs.reload_module(name_it->second);
        if (result) {
            std::println("{{\"status\":\"ok\",\"reloaded\":\"{}\"}}", json_escape(name_it->second));
        } else {
            std::println("{{\"status\":\"error\",\"msg\":\"{}\"}}",
                         json_escape(result.error().message));
        }
    } else if (action == "list") {
        auto modules = cs.loaded_modules();
        std::println("{{\"status\":\"ok\",\"modules\":[");
        bool first = true;
        for (auto& m : modules) {
            if (!first)
                std::println(",");
            first = false;
            std::print("  \"{}\"", json_escape(m));
        }
        std::println("]}}");
    } else if (action == "stats") {
        auto stats = cs.module_memory_stats();
        std::println("{{\"status\":\"ok\",\"arenas\":[");
        bool first = true;
        for (auto& [name, s] : stats) {
            if (!first)
                std::println(",");
            first = false;
            std::print("  {{\"name\":\"{}\",\"used\":{},\"capacity\":{}}}", json_escape(name),
                       s.used, s.capacity);
        }
        std::println("]}}");
    } else {
        std::println("{{\"status\":\"error\",\"msg\":\"unknown action: {}\"}}",
                     json_escape(action));
    }
    return;
}
// Commands that do not take a code field. False means the verb still needs
// the code-bearing dispatcher.
static bool serve_json_immediate(aura::compiler::CompilerService& cs, ServeCmd& cmd,
                                 const std::string& type) {
    if (type == "mutate") {
        // {"cmd": "mutate", "op": "record-patch", "node": 0, "op-name": "replace-type",
        // "summary": "change type"}
        auto op_it = cmd.find("op");      // mutation op name
        auto node_it = cmd.find("node");  // target node ID
        auto val_it = cmd.find("value");  // for replace-value
        auto on_it = cmd.find("op-name"); // for record-patch: recorded op name
        auto sum_it = cmd.find("summary");
        if (op_it == cmd.end() || node_it == cmd.end()) {
            std::println("{{\"status\":\"error\",\"msg\":\"missing op or node\"}}");
        } else {
            auto op_name = op_it->second;
            auto node = std::stoll(node_it->second);
            std::string sexpr;
            if (op_name == "mutate:record-patch") {
                // (mutate :record-patch node op-name summary)
                std::string on = on_it != cmd.end() ? on_it->second : "patch";
                std::string s = sum_it != cmd.end() ? sum_it->second : "";
                sexpr = std::format("(mutate :record-patch {} \"{}\" \"{}\")", node, on, s);
            } else if (op_name == "mutate:replace-value") {
                // (mutate :replace-value node new-value summary)
                std::string v = val_it != cmd.end() ? val_it->second : "0";
                std::string s = sum_it != cmd.end() ? sum_it->second : "";
                sexpr = std::format("(mutate :replace-value {} {} \"{}\")", node, v, s);
            } else if (op_name == "mutate:replace-type") {
                // (mutate :replace-type node type-string)
                std::string t = val_it != cmd.end() ? val_it->second : "Dyn";
                sexpr = std::format("(mutate :replace-type {} \"{}\")", node, t);
            } else {
                // Generic: pass through with all fields
                std::string v = val_it != cmd.end() ? val_it->second : "0";
                std::string s = sum_it != cmd.end() ? sum_it->second : "";
                sexpr = std::format("({} {} {} \"{}\")", op_name, node, v, s);
            }
            auto mut_result = cs.typed_mutate(sexpr);
            // Issue #147: typed-mutate response now
            // includes invariant_status + invariant_diagnostics.
            print_typed_mutate_response(mut_result);
        }
        return true;
    }
    if (type == "rollback") {
        // {"cmd": "rollback", "id": 1}
        auto id_it = cmd.find("id");
        if (id_it == cmd.end()) {
            std::println("{{\"status\":\"error\",\"msg\":\"missing id\"}}");
        } else {
            auto sexpr = std::format("(rollback {})", id_it->second);
            auto result = cs.eval_on_current(sexpr);
            std::println("{{\"status\":\"ok\",\"rolled_back\":{}}}",
                         result
                             ? (is_bool(*result) ? (as_bool(*result) ? "true" : "false") : "false")
                             : "false");
        }
        return true;
    }
    if (type == "mutation-log") {
        // {"cmd": "mutation-log", "node": 0}
        auto node_it = cmd.find("node");
        if (node_it == cmd.end()) {
            std::println("{{\"status\":\"error\",\"msg\":\"missing node\"}}");
        } else {
            auto node = static_cast<aura::ast::NodeId>(std::stoul(node_it->second));
            auto entries = cs.query_mutation_log(node);
            std::println("{{\"status\":\"ok\",\"log\":[");
            bool first = true;
            for (auto& e : entries) {
                if (!first)
                    std::println(",");
                first = false;
                std::print("  {{\"id\":{},\"ts\":{},\"node\":{},\"op\":\"{}\","
                           "\"old_type\":\"{}\",\"new_type\":\"{}\","
                           "\"summary\":\"{}\",\"status\":\"{}\","
                           "\"invariant_status\":\"{}\"}}",
                           e.mutation_id, e.timestamp_ms, e.target_node,
                           json_escape(e.operator_name), json_escape(e.old_type),
                           json_escape(e.new_type), json_escape(e.summary), json_escape(e.status),
                           json_escape(e.invariant_status));
            }
            std::println("]}}");
        }
        return true;
    }
    // Issue #157 Phase 5: jit:metrics --serve command.
    // Reports the runtime telemetry counters (bypass_count
    // / unchecked_fastpath_count / deopt_count). After
    // Phase 2, bypass_count stays at 0 in steady state
    // and acts as a regression detector — if a future
    // change adds a new bypass site, the counter will
    // tick and ops dashboards can flag it. Pass
    // {"reset": true} to read + reset in one call (the
    // response shows the pre-reset values).
    if (type == "jit:metrics") {
        auto reset_it = cmd.find("reset");
        bool do_reset =
            (reset_it != cmd.end() && (reset_it->second == "true" || reset_it->second == "1"));
        auto bypass = aura_bypass_count();
        auto fastpath = aura_unchecked_fastpath_count();
        auto deopt = aura_deopt_count();
        if (do_reset) {
            aura_counters_reset();
        }
        std::println("{{\"status\":\"ok\",\"metrics\":{{\"bypass_count\":{},"
                     "\"unchecked_fastpath_count\":{},\"deopt_count\":{}}},"
                     "\"reset\":{}}}",
                     bypass, fastpath, deopt, do_reset ? "true" : "false");
        return true;
    }
    // ── Configuration commands ─────────────────────────────
    if (type == "config") {
        auto key_it = cmd.find("key");
        auto val_it = cmd.find("value");
        if (key_it != cmd.end() && val_it != cmd.end()) {
            auto& key = key_it->second;
            if (key == "strict") {
                cs.set_strict_mode(val_it->second == "true" || val_it->second == "1");
                auto val_str = val_it->second == "true" ? "true" : "false";
                std::string out =
                    "{\"status\":\"ok\",\"config\":{\"" + json_escape(key) + "\":" + val_str + "}}";
                std::println("{}", out);
                return true;
            }
            std::println("{{\"status\":\"error\",\"msg\":\"unknown config key: {}\"}}",
                         json_escape(key));
        } else {
            std::println("{{\"status\":\"error\",\"msg\":\"missing key or value fields\"}}");
        }
        return true;
    }
    return false;
}
// Issue #5168: the #2213 walker refusal is a session policy, not an
// internal fault. The oneshot wording stays in service.ixx for --load.
static void serve_user_level_walker_policy(aura::diag::Diagnostic& d) {
    if (d.kind == aura::diag::ErrorKind::InternalError &&
        d.message.find("tree-walker fallback forbidden") != std::string::npos) {
        d.kind = aura::diag::ErrorKind::UserError;
        d.message = "this session forbids the tree walker; unset "
                    "AURA_PIPELINE_STRICT or set it to 0";
    }
}
// Issue #5172: cs.exec_with_cache returns a runtime error as a value, so
// the JSON exec/query arms used to print status=ok value="<error>" and
// drop the cause. The s-expression arm already turns that value into the
// sync error line (#5168). A string is not an error value, so a program
// that returns the text "<error>" stays status=ok.
// #5234: serve replies are one JSON object per line. Program stdout used to
// land in front of it ("still{\"status\":…}"). Capture the request's stdout
// into a temp file, restore fd 1 before the reply, and forward the captured
// text to stderr.
class ScopedServeStdout {
public:
    ScopedServeStdout() {
        std::fflush(stdout);
        tmp_ = std::tmpfile();
        if (tmp_ == nullptr)
            return;
        saved_ = ::dup(STDOUT_FILENO);
        if (saved_ < 0) {
            std::fclose(tmp_);
            tmp_ = nullptr;
            return;
        }
        ::dup2(::fileno(tmp_), STDOUT_FILENO);
    }
    ScopedServeStdout(const ScopedServeStdout&) = delete;
    ScopedServeStdout& operator=(const ScopedServeStdout&) = delete;
    std::string finish() {
        if (saved_ < 0 || tmp_ == nullptr)
            return {};
        std::fflush(stdout);
        ::dup2(saved_, STDOUT_FILENO);
        ::close(saved_);
        saved_ = -1;
        std::string out;
        std::rewind(tmp_);
        char buf[4096];
        std::size_t n = 0;
        while ((n = std::fread(buf, 1, sizeof buf, tmp_)) > 0)
            out.append(buf, n);
        std::fclose(tmp_);
        tmp_ = nullptr;
        return out;
    }
    ~ScopedServeStdout() {
        const std::string rest = finish();
        if (!rest.empty()) {
            std::fwrite(rest.data(), 1, rest.size(), stderr);
            std::fflush(stderr);
        }
    }

private:
    int saved_ = -1;
    FILE* tmp_ = nullptr;
};
// #5240: the shared machine-readable diagnostic fields, on top of whatever
// shell a face adds. `code` is the stable kind ident (never an enum
// ordinal); span lines and columns are 1-based, columns in UTF-8 bytes.
static std::string diag_json_fields(const aura::diag::Diagnostic& d) {
    std::string out = ",\"code\":\"" + json_escape(aura::diag::kind_ident(d.kind)) + "\"";
    out += ",\"message\":\"" + json_escape(d.message) + "\"";
    if (d.location.line > 0) {
        out += ",\"span\":{\"start\":{\"line\":" + std::to_string(d.location.line) +
               ",\"column\":" + std::to_string(d.location.column) +
               "},\"end\":{\"line\":" + std::to_string(d.location.line) +
               ",\"column\":" + std::to_string(d.location.column) + "}}";
    }
    if (!d.suggestion.empty())
        out += ",\"hint\":\"" + json_escape(d.suggestion) + "\"";
    if (!d.context_stack.empty()) {
        out += ",\"notes\":[";
        for (std::size_t i = 0; i < d.context_stack.size(); ++i) {
            if (i != 0)
                out += ',';
            out += "\"" + json_escape(d.context_stack[i]) + "\"";
        }
        out += ']';
    }
    return out;
}
// #5240: one serve error reply. `kind` is the stable ident, not the enum
// ordinal it used to be, and the meaningless `node_id` (~0u) is gone; the
// human text stays in `msg`.
static void serve_emit_diag(const aura::diag::Diagnostic& d) {
    std::println("{{\"status\":\"error\",\"kind\":\"{}\",\"msg\":\"{}\"{}}}",
                 json_escape(aura::diag::kind_ident(d.kind)), json_escape(d.format()),
                 diag_json_fields(d));
}
static bool serve_reply_error_value(aura::compiler::CompilerService& cs,
                                    const aura::compiler::types::EvalValue& v) {
    if (!aura::compiler::types::is_error(v) || aura::compiler::types::is_string(v))
        return false;
    aura::diag::Diagnostic d{cs.evaluator().error_value_kind(v),
                             cs.evaluator().soft_error_message(v)};
    // #5240: carry the producer location the evaluator recorded.
    if (auto loc = cs.evaluator().error_location(v))
        d.location = *loc;
    serve_user_level_walker_policy(d);
    serve_emit_diag(d);
    return true;
}
static void serve_json_code(aura::compiler::CompilerService& cs, ServeCmd& cmd,
                            const std::string& type) {
    auto code_it = cmd.find("code");
    if (code_it == cmd.end()) {
        std::println("{{\"status\":\"error\",\"msg\":\"missing code field\"}}");
        return;
    }
    auto& code = code_it->second;
    if (type == "defmacro") {
        auto result = cs.define_function(code);
        if (result) {
            auto name = cmd.count("name") ? cmd["name"] : "<macro>";
            std::println("{{\"status\":\"defined\",\"name\":\"{}\"}}", json_escape(name));
        } else {
            serve_emit_diag(result.error());
        }
    } else if (type == "define") {
        auto result = cs.define_function(code);
        if (result) {
            auto name = cmd.count("name") ? cmd["name"] : "<lambda>";
            std::println("{{\"status\":\"defined\",\"name\":\"{}\"}}", json_escape(name));
        } else {
            serve_emit_diag(result.error());
        }
    } else if (type == "exec") {
        // Issue #4702: split the chunk into its top-level
        // forms and evaluate them one at a time. A
        // multi-form chunk used to be evaluated as ONE
        // program: the compiler lowers a multi-form program
        // (Begin root) to IR, where the top-level defines
        // become IR-local cells that die with the IR module
        // — so the defines never reached the session env
        // and the NEXT exec failed with "unbound variable".
        // One form per eval makes every top-level define a
        // single-form program, which the compiler binds in
        // the session env. An unbalanced chunk is rejected
        // before anything runs (it used to be accepted
        // silently and to swallow the forms after it).
        auto split = aura::serve::detail::split_top_level_forms(code);
        if (!split.ok()) {
            std::println("{{\"status\":\"error\",\"msg\":\"{}\"}}", json_escape(split.error));
            return;
        }
        // Timeout-based eval: run in async future, wait up to 30s
        int timeout_sec = ::aura::scale::kThirty;
        auto timeout_it = cmd.find("timeout");
        if (timeout_it != cmd.end()) {
            timeout_sec =
                aura::core::parse_leading_int<int>(timeout_it->second).value_or(timeout_sec);
        }
        const auto displayed_before = aura_displayed_error_count();
        ScopedServeStdout out_cap;
        auto future = std::async(std::launch::async, [&]() {
            return aura::serve::detail::eval_top_level_forms(
                split.forms, [&](std::string_view form) { return cs.exec_with_cache(form); });
        });
        auto status = future.wait_for(std::chrono::seconds(timeout_sec));
        const std::string printed = out_cap.finish();
        if (!printed.empty()) {
            std::fwrite(printed.data(), 1, printed.size(), stderr);
            std::fflush(stderr);
        }
        if (status == std::future_status::timeout) {
            std::println("{{\"status\":\"timeout\",\"msg\":\"exec timed out ({}s)\"}}",
                         timeout_sec);
        } else {
            auto result = future.get();
            if (!result) {
                // The chunk held no top-level form.
                std::println("{{\"status\":\"error\",\"msg\":\"parse error: no "
                             "complete form in exec chunk\"}}");
            } else if (!*result) {
                auto& d = (*result).error();
                serve_user_level_walker_policy(d);
                serve_emit_diag(d);
            } else {
                try {
                    auto& v = **result;
                    // Issue #5172: an error value is status=error, not "<error>".
                    if (!serve_reply_error_value(cs, v)) {
                        // #5234: a displayed error value is a failure even
                        // when the form's value is ().
                        if (aura_displayed_error_count() > displayed_before) {
                            std::println("{{\"status\":\"error\",\"msg\":\"runtime error: an error "
                                         "value was displayed (see stderr)\"}}");
                            return;
                        }
                        if (aura::compiler::types::is_closure(v)) {
                            std::println("{{\"status\":\"closure\",\"value\":\"#<"
                                         "procedure>\"}}");
                        } else {
                            std::println("{{\"status\":\"ok\",\"value\":\"{}\"}}",
                                         json_escape(fmt_val(v, cs)));
                        }
                    }
                } catch (const std::bad_alloc&) {
                    std::println("{{\"status\":\"error\",\"msg\":\"out of memory\"}}");
                }
            }
        }
    } else if (type == "redefine") {
        auto name = cmd.count("name") ? cmd["name"] : "<lambda>";
        auto result = cs.define_function(code);
        if (result) {
            std::println("{{\"status\":\"redefined\",\"name\":\"{}\"}}", json_escape(name));
        } else {
            serve_emit_diag(result.error());
        }
    } else if (type == "unparse") {
        auto alloc = cs.arena().allocator();
        aura::ast::StringPool pool(alloc);
        aura::ast::FlatAST flat(alloc);
        auto ux_pr = aura::parser::parse_to_flat(code, flat, pool);
        if (!ux_pr.success) {
            std::println("{{\"status\":\"error\",\"msg\":\"parse error\"}}");
        } else {
            flat.root = ux_pr.root;
            auto src = aura::compiler::unparse_node(flat, pool, flat.root);
            std::println("{{\"status\":\"ok\",\"source\":\"{}\"}}", json_escape(src));
        }
    } else if (type == "write") {
        auto write_path = cmd.count("file") ? cmd["file"] : "";
        if (write_path.empty()) {
            std::println("{{\"status\":\"error\",\"msg\":\"missing file field\"}}");
        } else {
            auto w_alloc = cs.arena().allocator();
            aura::ast::StringPool w_pool(w_alloc);
            aura::ast::FlatAST w_flat(w_alloc);
            auto w_pr = aura::parser::parse_to_flat(code, w_flat, w_pool);
            if (!w_pr.success) {
                std::println("{{\"status\":\"error\",\"msg\":\"parse error\"}}");
            } else {
                w_flat.root = w_pr.root;
                auto w_src = aura::compiler::unparse_node(w_flat, w_pool, w_flat.root);
                std::ofstream w_f(write_path);
                if (w_f) {
                    w_f << w_src << "\n";
                    std::println("{{\"status\":\"ok\",\"file\":\"{}\"}}", json_escape(write_path));
                } else {
                    std::println("{{\"status\":\"error\",\"msg\":\"cannot write: {}\"}}",
                                 json_escape(write_path));
                }
            }
        }
    } else if (type == "query") {
        // Eval code and return result (like exec, but simpler)
        auto future = std::async(std::launch::async, [&]() { return cs.exec_with_cache(code); });
        auto status = future.wait_for(std::chrono::seconds(::aura::scale::kThirty));
        if (status == std::future_status::timeout) {
            std::println("{{\"status\":\"timeout\",\"msg\":\"query timed out (30s)\"}}");
        } else {
            auto result = future.get();
            if (result) {
                auto& v = *result;
                // Issue #5172: query eval uses the same error line as exec.
                if (!serve_reply_error_value(cs, v)) {
                    if (aura::compiler::types::is_closure(v)) {
                        std::println("{{\"status\":\"ok\",\"value\":\"#<procedure>\"}}");
                    } else {
                        std::println("{{\"status\":\"ok\",\"value\":\"{}\"}}",
                                     json_escape(fmt_val(v, cs)));
                    }
                }
            } else {
                auto& d = result.error();
                serve_user_level_walker_policy(d);
                serve_emit_diag(d);
            }
        }
    } else if (type == "mutate") {
        // {"cmd": "mutate", "op": "replace-value", "node": 0, "value": 42,
        // "summary": "change x"}
        auto op_it = cmd.find("op");
        auto node_it = cmd.find("node");
        auto val_it = cmd.find("value");
        auto sum_it = cmd.find("summary");
        if (op_it == cmd.end() || node_it == cmd.end()) {
            std::println("{{\"status\":\"error\",\"msg\":\"missing op or node\"}}");
        } else {
            auto node = std::stoll(node_it->second);
            auto sexpr = std::format(
                "({} {} {}{}{})", op_it->second, node, val_it != cmd.end() ? val_it->second : "0",
                sum_it != cmd.end() ? " \"" + sum_it->second + "\"" : " \"\"", "");
            // Evaluate mutation against the persistent AST
            auto mut_result = cs.typed_mutate(sexpr);
            // Issue #147: typed-mutate response now
            // includes invariant_status + invariant_diagnostics.
            print_typed_mutate_response(mut_result);
        }
    } else if (type == "rollback") {
        // {"cmd": "rollback", "id": 1}
        auto id_it = cmd.find("id");
        if (id_it == cmd.end()) {
            std::println("{{\"status\":\"error\",\"msg\":\"missing id\"}}");
        } else {
            auto sexpr = std::format("(rollback {})", id_it->second);
            auto result = cs.eval_on_current(sexpr);
            std::println("{{\"status\":\"ok\",\"rolled_back\":{}}}",
                         result
                             ? (is_bool(*result) ? (as_bool(*result) ? "true" : "false") : "false")
                             : "false");
        }
    } else if (type == "mutation-log") {
        // {"cmd": "mutation-log", "node": 0}
        auto node_it = cmd.find("node");
        if (node_it == cmd.end()) {
            std::println("{{\"status\":\"error\",\"msg\":\"missing node\"}}");
        } else {
            auto node = static_cast<aura::ast::NodeId>(std::stoul(node_it->second));
            auto entries = cs.query_mutation_log(node);
            std::println("{{\"status\":\"ok\",\"log\":[");
            bool first = true;
            for (auto& e : entries) {
                if (!first)
                    std::println(",");
                first = false;
                std::print("  {{\"id\":{},\"ts\":{},\"node\":{},\"op\":\"{}\","
                           "\"old_type\":\"{}\",\"new_type\":\"{}\","
                           "\"summary\":\"{}\",\"status\":\"{}\","
                           "\"invariant_status\":\"{}\"}}",
                           e.mutation_id, e.timestamp_ms, e.target_node,
                           json_escape(e.operator_name), json_escape(e.old_type),
                           json_escape(e.new_type), json_escape(e.summary), json_escape(e.status),
                           json_escape(e.invariant_status));
            }
            std::println("]}}");
        }
    } else {
        std::println("{{\"status\":\"error\",\"msg\":\"unknown command: {}\"}}", json_escape(type));
    }
}
struct OneshotLaunch {
    int status = -1;
    std::string all_input;
    bool source_from_argv = false;
    bool stop_first = false;
    // Issue #5919: file/`aura run` may ask for scheduler fibers instead of
    // the one-OS-thread-per-fiber fallback. Default (false) is the
    // historical thread backend.
    bool fiber_backend_scheduler = false;
    // Issue #5919: positive cap on live thread-backend fibers; 0 unlimited.
    int fiber_threads = 0;
    bool soft_launch = false;
    bool soft_explicit = false;
    std::uint16_t soft_extra = 0;
    std::string preset_a;
    bool quiet_a = false;
    bool grant_seen_a = false;
    std::uint16_t deny_bits = 0;
    std::string soft_allow_list;
    // Issue #5885: mutate:rebind is not the Mutate bit. soft_without_mutate
    // is prod's network grant (Read|Network, no Mutate).
    bool rebind_grant = false;
    bool soft_without_mutate = false;
    // Development presets (dev / ci) and `--grant macro` host-grant
    // MacroSelfEvo so user macros run without the AURA_SANDBOX=off hatch.
    bool macro_grant = false;
    // Issue #5943: --strict-types runs the static gate before any form
    // (exit 4 on errors) and enables the runtime boundary contracts.
    bool strict_types = false;
};
// Issue #4575 / #4912: mint the soft session and print the one caps line.
// Issue #5167: --serve calls this with the same OneshotLaunch the file
// face uses, so --preset / --grant / --deny are not oneshot-only.
// Issue #5885: mint the narrow rebind grant before any form runs.
// Bump Mutation epoch when it is still 0 so require_effect's hard-face
// peek has a join key (same as enter_soft_session). The posture row is
// the audit of the grant itself; each later allow joins it by reason.
static void arm_rebind_grant_a(const OneshotLaunch& launch) {
    if (!launch.rebind_grant)
        return;
    if (::aura::core::current_mutation_epoch() == 0)
        ::aura::core::bump_mutation_epoch();
    const auto epoch = ::aura::core::current_mutation_epoch();
    aura::core::capability::g_capability_registry().emit_rebind_grant(/*tenant=*/0, epoch, epoch);
}
static int apply_oneshot_soft_session(aura::compiler::CompilerService& cs,
                                      const OneshotLaunch& launch) {
    arm_rebind_grant_a(launch);
    bool soft_launch = launch.soft_launch;
    // Issue #4912: a preset under AURA_SANDBOX=off has nothing to grant.
    if (soft_launch && !launch.soft_explicit && cs.evaluator().effect_sandbox_mode() == 0) {
        soft_launch = false;
        if (!launch.quiet_a)
            std::println(std::cerr, "aura: preset={} sandbox=off (every capability)",
                         launch.preset_a.empty() ? "custom" : launch.preset_a);
    }
    if (!soft_launch) {
        // No preset banner was printed (fold only names a preset). Say
        // what the narrow grant opened.
        if (launch.rebind_grant && launch.preset_a.empty() && !launch.quiet_a)
            std::println(std::cerr,
                         "aura: preset=custom sandbox=restricted caps=read,mutate:rebind");
        return 0;
    }
    auto session =
        cs.evaluator().enter_soft_session(launch.soft_extra, !launch.soft_without_mutate);
    if (session.active && launch.macro_grant &&
        aura::core::capability::g_capability_registry().attach_host_macro_self_evo_to_soft_session(
            session.tenant)) {
        session.effects = static_cast<std::uint16_t>(
            session.effects |
            static_cast<std::uint16_t>(aura::core::capability::Effect::MacroSelfEvo));
    }
    if (!session.active) {
        const char* word = "restricted";
        if (cs.evaluator().effect_sandbox_mode() == 2)
            word = "strict";
        else if (cs.evaluator().effect_sandbox_mode() == 0)
            word = "off (dev escape hatch)";
        else if (const char* sb = ::aura::config::raw(::aura::config::Key::AURA_SANDBOX)) {
            const std::string_view sv(sb);
            if (sv == "off" || sv == "OFF" || sv == "Off")
                word = "off (dev escape hatch)";
            else if (sv == "strict" || sv == "STRICT" || sv == "Strict")
                word = "strict";
        }
        std::println(std::cerr, "aura: sandbox={}, soft auto-grant: refused", word);
        return 1;
    }
    std::string line =
        std::format("aura: sandbox=restricted, soft auto-grant: mutate(tenant={}, ws={}) "
                    "token=soft-auto-grant",
                    session.tenant, session.workspace_id);
    if (!launch.preset_a.empty() || launch.grant_seen_a || launch.deny_bits != 0) {
        // Issue #4912: one line naming the effective capability set.
        using aura::core::capability::Effect;
        std::string caps =
            launch.soft_without_mutate ? std::string("read") : std::string("mutate,read");
        const std::pair<Effect, const char*> names[] = {{Effect::Write, "write"},
                                                        {Effect::Ffi, "ffi"},
                                                        {Effect::Exec, "exec"},
                                                        {Effect::Network, "network"}};
        for (const auto& [e, n] : names)
            if ((session.effects & static_cast<std::uint16_t>(e)) != 0) {
                caps += ',';
                caps += n;
                // Issue #4912: name the scope (write:out/).
                if (e == Effect::Write && aura::compiler::security::write_scope_active()) {
                    caps += ':';
                    caps += aura::compiler::security::write_scope_label();
                }
            }
        if (launch.rebind_grant)
            caps += ",mutate:rebind";
        if ((session.effects &
             static_cast<std::uint16_t>(aura::core::capability::Effect::MacroSelfEvo)) != 0)
            caps += ",macro-self-evo";
        line = std::format("aura: preset={} sandbox=restricted caps={} (tenant={}, ws={})",
                           launch.preset_a.empty() ? "custom" : launch.preset_a, caps,
                           session.tenant, session.workspace_id);
    } else if (!launch.soft_allow_list.empty()) {
        line.push_back(' ');
        line += "allow=";
        line += launch.soft_allow_list;
    }
    if (!launch.quiet_a)
        std::println(std::cerr, "{}", line);
    return 0;
}
static int run_sync_serve(const OneshotLaunch& launch) {
    SyncServeState st;
    st.soft_shared_graph = !aura::serve::production_abi_selfcheck_required();
    st.shared_workspace_tree = aura::compiler::Evaluator::create_workspace_tree();
    st.sessions.try_emplace(st.active_session);
    st.session_names.insert(st.active_session);
    {
        auto& default_cs = st.sessions[st.active_session];
        default_cs.set_session_id(st.active_session);
        default_cs.set_workspace_tree(st.shared_workspace_tree);
        aura::compiler::CompilerService::register_session(st.active_session, &default_cs);
        // Issue #5167: the mode used to return before this grant existed.
        if (const int soft_rc = apply_oneshot_soft_session(default_cs, launch); soft_rc != 0) {
            aura::compiler::Evaluator::destroy_workspace_tree(st.shared_workspace_tree);
            return soft_rc;
        }
        // #5234: a oneshot program gets the std prelude (list/string/hash/
        // math); the sync serve session did not, so the same program that
        // runs as a file reported "unbound variable: make-hash" here.
        if (auto pre = default_cs.eval("(require \"std/list\" all:)"
                                       "(require \"std/string\" all:)"
                                       "(require \"std/hash\" all:)"
                                       "(require \"std/math\" all:)");
            !pre) {
            std::println(std::cerr, "aura: serve std prelude failed: {}", pre.error().format());
        }
    }
    // Issue #5168: same walker face as a file run (#4864) unless
    // AURA_PIPELINE_STRICT pins one. The production default forbade
    // set-code and eval-current before the capability check.
    if (const char* strict = ::aura::config::raw(::aura::config::Key::AURA_PIPELINE_STRICT);
        !(strict && *strict))
        aura::compiler::set_tree_walker_fallback_policy(
            aura::compiler::TreeWalkerFallbackPolicy::Allow);
    if (st.soft_shared_graph) {
        static bool soft_serve_b_logged = false;
        if (!soft_serve_b_logged) {
            soft_serve_b_logged = true;
            std::println(std::cerr, "aura: Soft shared_workspace (#4047 B): sync --serve named "
                                    "sessions share one CompilerService + workspace_tree — "
                                    "orch→project bindings visible. NOT production isolation.");
        }
    }
    std::string line;
    while (std::getline(std::cin, line)) {
        if (line.empty())
            continue;
        auto trimmed = line;
        auto first_non_space = trimmed.find_first_not_of(" \t");
        if (first_non_space != std::string::npos && trimmed[first_non_space] == '{') {
            // ── JSON command protocol ──────────────────────────
            auto json_input = trimmed.substr(first_non_space);
            auto cmd = parse_json_command(json_input);
            if (cmd.empty()) {
                std::println("{{\"status\":\"parse-error\",\"msg\":\"invalid JSON command\"}}");
                continue;
            }
            auto cmd_type = cmd.find("cmd");
            if (cmd_type == cmd.end()) {
                std::println("{{\"status\":\"error\",\"msg\":\"missing cmd field\"}}");
                continue;
            }
            auto& type = cmd_type->second;
            if (type == "session") {
                serve_json_session(st, cmd);
                continue;
            }
            if (type == "module") {
                serve_json_module(st.resolve(), cmd);
                continue;
            }
            auto& cs = st.resolve();
            aura::messaging::g_current_compiler_service = &cs;
            if (serve_json_immediate(cs, cmd, type))
                continue;
            serve_json_code(cs, cmd, type);
        } else {
            // ── Plain S-expression (backward compatible) ────────
            auto& cs = st.resolve();
            aura::messaging::g_current_compiler_service = &cs;
            const auto displayed_before = aura_displayed_error_count();
            ScopedServeStdout out_cap;
            auto r = cs.eval(line);
            const std::string printed = out_cap.finish();
            if (!printed.empty()) {
                std::fwrite(printed.data(), 1, printed.size(), stderr);
                std::fflush(stderr);
            }
            // Issue #5168 / #5172: a top-level error value printed as
            // status=ok "<error>" and hid the cause (#4273).
            if (r && serve_reply_error_value(cs, *r))
                continue;
            // #5234: display/write consumed an error value outside try. File
            // mode exits 1; serve must not report the () result as success.
            if (aura_displayed_error_count() > displayed_before) {
                std::println("{{\"status\":\"error\",\"msg\":\"runtime error: an error value was "
                             "displayed (see stderr)\"}}");
                continue;
            }
            if (r) {
                std::println("{{\"status\":\"ok\",\"value\":\"{}\"}}",
                             json_escape(fmt_val(*r, cs)));
            } else {
                auto& d = r.error();
                serve_user_level_walker_policy(d);
                serve_emit_diag(d);
                // Auto-fix path removed: it depended on the per-eval
                // `flat` / `pool` (now produced by cs.eval internally).
                // Without them, lower_to_ir / AutoFixEngine have no
                // FlatAST to operate on. Surfacing the error directly
                // is sufficient for the --serve JSON protocol.
            }
        }
    }
    aura::compiler::Evaluator::destroy_workspace_tree(st.shared_workspace_tree);
    return 0;
}
static bool inline_emit_module_sources(std::string& input, const std::string& from_path,
                                       std::vector<std::string>* visited_modules = nullptr,
                                       std::vector<std::string>* std_macro_names = nullptr) {
    // ── Resolve import/require: prepend module source (recursive) ──
    // Replace (import "std/name") / (require "std/name") with the
    // module's source code so defines are processed inline by eval_ir.
    // Recursively inline any nested requires too, so the prepended
    // block is self-contained and doesn't re-execute requires at
    // runtime (which would re-load modules, leak module arenas, and
    // can segfault the IR pipeline on CI).
    bool ok = true;
    {
        static const std::string std_root = aura::compiler::paths::resolve_stdlib_root();
        // Find the matching close paren starting from an open paren,
        // respecting string literals and nested parens.
        auto find_matching_close = [](const std::string& s, std::size_t open_paren) {
            std::size_t i = open_paren;
            int depth = 0;
            bool in_str = false;
            while (i < s.size()) {
                char c = s[i];
                if (in_str) {
                    if (c == '\\' && i + 1 < s.size()) {
                        i += 2;
                        continue;
                    }
                    if (c == '"')
                        in_str = false;
                } else {
                    if (c == '"')
                        in_str = true;
                    else if (c == '(')
                        depth++;
                    else if (c == ')') {
                        depth--;
                        if (depth == 0)
                            return i + 1;
                    }
                }
                i++;
            }
            return std::string::npos;
        };
        // Strip (export ...) — finds the first '(' matching its ')'.
        auto strip_export = [&](std::string& s) {
            auto p = s.find("(export");
            if (p == std::string::npos)
                return;
            auto end = find_matching_close(s, p);
            if (end == std::string::npos)
                return;
            s.erase(p, end - p);
        };
        // Resolve "std/name" or sym-like-name to a file path.
        // Issue #5678: a nested require is relative to the file that
        // contains it, exactly like the interpreter. The old rule joined
        // every non-std name to the cwd, so lib/a.aura's (require "./b")
        // looked for <cwd>/b.aura and the module was dropped.
        auto resolve_path = [&](std::string_view name, const std::string& from) -> std::string {
            if (name.starts_with("std/"))
                return std_root + std::string(name.substr(4)) + ".aura";
            std::string base(name);
            std::error_code ec;
            // Issue #5840: "<pkg>/mod" goes through the same package locator
            // as the interpreter's module search (aura::module_search::resolve):
            // an aura.lock / vendor pin, or the package's own name inside its
            // tree (#5823). This inliner used to know only std/, the requiring
            // file's directory and the cwd, so --jit / --emit-binary warned
            // "cannot open module" and fell back to the interpreter.
            {
                std::string base_dir;
                if (!from.empty()) {
                    const auto dir = std::filesystem::absolute(from, ec).parent_path();
                    if (!ec)
                        base_dir = dir.string();
                    ec.clear();
                }
                const aura::pkg::LocateResult located =
                    aura::pkg::locate_package_file(base, base_dir);
                if (located.kind == aura::pkg::LocateKind::Found) {
                    if (auto hit = aura::module_search::try_load(located.path))
                        return *hit;
                } else if (located.kind == aura::pkg::LocateKind::Refuse) {
                    std::println(std::cerr, "{}", located.error);
                }
            }
            if (!from.empty()) {
                const auto dir = std::filesystem::path(from).parent_path();
                if (!dir.empty()) {
                    const auto beside = dir / (base + ".aura");
                    if (std::filesystem::is_regular_file(beside, ec) && !ec)
                        return beside.string();
                }
            }
            const auto cwd_candidate = std::filesystem::path(base + ".aura");
            if (std::filesystem::is_regular_file(cwd_candidate, ec) && !ec)
                return cwd_candidate.string();
            if (!from.empty()) {
                const auto dir = std::filesystem::path(from).parent_path();
                if (!dir.empty())
                    return (dir / (base + ".aura")).string();
            }
            return base + ".aura";
        };
        // Recursively inline a module file. Replaces nested
        // (require X) / (import "X") forms with the inlined source
        // of X (depth-first, cycle-safe via `visited`).
        std::set<std::string> visited;
        std::function<std::string(const std::string&)> inline_module;
        inline_module = [&](const std::string& path) -> std::string {
            // Issue #6369: canonicalize the visited key so relative edges
            // (e.g. sub/b requiring "../a" while main requires "a") dedup.
            std::error_code key_ec;
            const auto canon = std::filesystem::weakly_canonical(path, key_ec);
            const std::string key = (!key_ec && !canon.empty())
                                        ? canon.string()
                                        : std::filesystem::path(path).lexically_normal().string();
            if (visited.count(key))
                return "";
            visited.insert(key);
            if (visited_modules)
                visited_modules->push_back(path);
            std::ifstream mf(path);
            if (!mf) {
                // Issue #5678: a dropped module used to leave emit
                // "successful" with a broken image. Record the failure and
                // let the caller refuse the emit.
                ok = false;
                std::println(std::cerr, "warning: cannot open module '{}'", path);
                return "";
            }
            std::string src((std::istreambuf_iterator<char>(mf)), std::istreambuf_iterator<char>());
            strip_export(src);
            std::string out;
            std::size_t pos = 0;
            while (pos < src.size()) {
                // Skip whitespace and comments at the top level
                while (pos < src.size() &&
                       (src[pos] == ' ' || src[pos] == '\n' || src[pos] == '\t' ||
                        src[pos] == '\r' || src[pos] == ';')) {
                    if (src[pos] == ';') {
                        // line comment
                        while (pos < src.size() && src[pos] != '\n')
                            pos++;
                    } else
                        pos++;
                }
                if (pos >= src.size() || src[pos] != '(') {
                    if (pos < src.size())
                        out += src[pos++];
                    else
                        break;
                    continue;
                }
                std::size_t form_start = pos;
                std::size_t form_end = find_matching_close(src, pos);
                if (form_end == std::string::npos) {
                    out += src.substr(pos);
                    break;
                }
                std::string form = src.substr(form_start, form_end - form_start);
                // Inspect the form's head
                std::string head;
                std::size_t h = form_start + 1;
                while (h < form_end &&
                       (src[h] == ' ' || src[h] == '\n' || src[h] == '\t' || src[h] == '\r'))
                    h++;
                while (h < form_end && src[h] != ' ' && src[h] != '\n' && src[h] != '\t' &&
                       src[h] != '\r' && src[h] != ')')
                    head += src[h++];
                if (head == "require" || head == "import" || head == "use") {
                    // Extract first arg (a symbol or string)
                    while (h < form_end &&
                           (src[h] == ' ' || src[h] == '\n' || src[h] == '\t' || src[h] == '\r'))
                        h++;
                    std::string arg;
                    bool in_str = false;
                    while (h < form_end) {
                        char c = src[h];
                        if (in_str) {
                            arg += c;
                            if (c == '"')
                                in_str = false;
                        } else if (c == '"') {
                            arg += c;
                            in_str = true;
                        } else if (c == ' ' || c == '\n' || c == '\t' || c == '\r' || c == ')') {
                            break;
                        } else {
                            arg += c;
                        }
                        h++;
                    }
                    // Strip surrounding quotes if present
                    if (arg.size() >= 2 && arg.front() == '"' && arg.back() == '"')
                        arg = arg.substr(1, arg.size() - 2);
                    if (!arg.empty()) {
                        std::string nested = resolve_path(arg, path);
                        out += inline_module(nested);
                        out += '\n';
                    }
                    // Skip the original form in src (don't copy it to out)
                } else {
                    // Issue #5766: name the std macros so the evaluator
                    // keeps them stdlib-owned (#5195) once inlined.
                    if (head == "defmacro" && std_macro_names && path.starts_with(std_root)) {
                        while (h < form_end && (src[h] == ' ' || src[h] == '\n' || src[h] == '\t' ||
                                                src[h] == '\r' || src[h] == '('))
                            h++;
                        std::string name;
                        while (h < form_end && src[h] != ' ' && src[h] != '\n' && src[h] != '\t' &&
                               src[h] != '\r' && src[h] != ')' && src[h] != '(')
                            name += src[h++];
                        if (!name.empty())
                            std_macro_names->push_back(std::move(name));
                    }
                    out += form;
                    out += '\n';
                }
                pos = form_end;
            }
            return out;
        };
        // Process the user input: for each top-level (import "X") or
        // (require "X"), inline the module and replace the form.
        std::string resolved;
        std::size_t pos = 0;
        while (pos < input.size()) {
            auto imp = input.find("(import \"", pos);
            auto req = input.find("(require \"", pos);
            std::size_t found = std::string::npos;
            bool has_imp = (imp != std::string::npos);
            bool has_req = (req != std::string::npos);
            if (!has_imp && !has_req) {
                resolved += input.substr(pos);
                break;
            }
            if (has_imp && (!has_req || imp < req))
                found = imp;
            else
                found = req;
            resolved += input.substr(pos, found - pos);
            auto quote_start = input.find('"', found);
            auto quote_end = input.find('"', quote_start + 1);
            if (quote_start == std::string::npos || quote_end == std::string::npos) {
                resolved += input.substr(found);
                break;
            }
            auto module_name = input.substr(quote_start + 1, quote_end - quote_start - 1);
            auto close_paren = input.find(')', quote_end);
            if (close_paren == std::string::npos) {
                resolved += input.substr(found);
                break;
            }
            std::string module_path = resolve_path(module_name, from_path);
            // Issue #6369: keep `visited` across top-level requires so a
            // diamond (main→A, B→A, C→A) inlines A once. Clearing here
            // re-inlined A's top-level defines on every edge and wiped
            // mutable state registered by earlier modules under --jit.
            resolved += inline_module(module_path);
            resolved += '\n';
            pos = close_paren + 1;
        }
        input = resolved;
    }
    return ok;
}
// Issue #5547: a primitive the standalone image actually implements.
// `newline` / `apply` lower to PrimCall, and `assoc` is the
// std/list function whose list-key path already matches the evaluator
// (#4640). A number/symbol/boolean key goes through `assv`, which has a
// wrapper below. Anything else in call position is refused before emit.
static bool aot_primitive_has_native_wrapper(std::string_view n) {
    static constexpr std::string_view kNames[] = {
        "+",
        "-",
        "*",
        "/",
        "=",
        "eq?",
        "eqv?",
        "equal?",
        "<",
        ">",
        "<=",
        ">=",
        "not",
        "append",
        "member",
        "map",
        "null?",
        "pair?",
        "number?",
        "integer?",
        "boolean?",
        "symbol?",
        "string?",
        "char?",
        "zero?",
        "cons",
        "car",
        "cdr",
        "length",
        "list-ref",
        "reverse",
        "list",
        "display",
        "filter",
        "foldl",
        "assv",
        // Issue #5547 follow-up: emit resolves these through constant
        // folding (the four integer/string primitives) or through the std
        // function the lazy prelude inlines (range, factorial, ...). A
        // dynamic call to one still hits the runtime stub if it is not
        // implemented there.
        "quotient",
        "remainder",
        "string-length",
        "string=?",
        "binary-search",
        "combinations",
        "sorted?",
        "factorial",
        "range",
        "merge-sorted",
        "unique",
    };
    for (const auto name : kNames) {
        if (n == name)
            return true;
    }
    return false;
}
static bool aot_call_head_is_form(std::string_view n) {
    static constexpr std::string_view kForms[] = {
        "define",
        "define-syntax",
        "defmacro",
        "lambda",
        "if",
        "cond",
        "case",
        "and",
        "or",
        "begin",
        "let",
        "let*",
        "letrec",
        "letrec*",
        "quote",
        "quasiquote",
        "unquote",
        "unquote-splicing",
        "set!",
        "do",
        "when",
        "unless",
        "delay",
        "else",
        "import",
        "require",
        "use",
        "export",
        "module",
        "include",
        "load",
        "provide",
        // Issue #5547 follow-up: the ownership/linear heads lower to nothing
        // at emit time (the value is discarded or moved). Refusing them
        // broke the M4 emit cases that used to print the value after them.
        "drop",
        "move",
        "&",
        "Linear",
    };
    for (const auto name : kForms) {
        if (n == name)
            return true;
    }
    return false;
}
namespace {
struct AotScan {
    std::string_view src;
    std::size_t i = 0;
    std::uint32_t line = 1;
    std::uint32_t col = 1;
    std::unordered_set<std::string> bound;
    std::string bad_name;
    std::uint32_t bad_line = 0;
    std::uint32_t bad_col = 0;
    // Issue #5560: when set, the walk refuses an ungranted effect and
    // ignores the native-wrapper question. `granted` is the emit-time mask.
    bool grant_only = false;
    std::uint16_t granted = 0;
    std::uint16_t bad_bits = 0;
};
bool aot_delim(char ch) {
    return ch == ' ' || ch == '\t' || ch == '\n' || ch == '\r' || ch == '(' || ch == ')' ||
           ch == '"' || ch == ';' || ch == '\'' || ch == '`' || ch == ',';
}
void aot_bump(AotScan& s) {
    if (s.i >= s.src.size())
        return;
    if (s.src[s.i] == '\n') {
        ++s.line;
        s.col = 1;
    } else {
        ++s.col;
    }
    ++s.i;
}
void aot_skip_string(AotScan& s) {
    aot_bump(s); // opening quote
    while (s.i < s.src.size()) {
        if (s.src[s.i] == '\\') {
            aot_bump(s);
            aot_bump(s);
            continue;
        }
        if (s.src[s.i] == '"') {
            aot_bump(s);
            return;
        }
        aot_bump(s);
    }
}
void aot_skip_ws(AotScan& s) {
    while (s.i < s.src.size()) {
        const char ch = s.src[s.i];
        if (ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n') {
            aot_bump(s);
            continue;
        }
        if (ch == ';') {
            while (s.i < s.src.size() && s.src[s.i] != '\n')
                aot_bump(s);
            continue;
        }
        break;
    }
}
bool aot_number_token(std::string_view text) {
    if (text.empty())
        return false;
    std::size_t k = 0;
    if (text[k] == '+' || text[k] == '-') {
        if (text.size() == 1)
            return false;
        ++k;
    }
    bool saw_digit = false;
    for (; k < text.size(); ++k) {
        const unsigned char ch = static_cast<unsigned char>(text[k]);
        if (std::isdigit(ch) || text[k] == '.')
            saw_digit = true;
        else
            return false;
    }
    return saw_digit;
}
void aot_skip_sexp(AotScan& s);
void aot_skip_balanced(AotScan& s);
void aot_skip_atom(AotScan& s) {
    if (s.i >= s.src.size())
        return;
    if (s.src[s.i] == '"') {
        aot_skip_string(s);
        return;
    }
    if (s.src[s.i] == '#') {
        if (const auto n = character_literal_length(s.src, s.i)) {
            for (std::size_t k = 0; k < n; ++k)
                aot_bump(s);
            return;
        }
    }
    while (s.i < s.src.size() && !aot_delim(s.src[s.i]))
        aot_bump(s);
}
void aot_skip_sexp(AotScan& s) {
    aot_skip_ws(s);
    if (s.i >= s.src.size())
        return;
    const char ch = s.src[s.i];
    if (ch == '\'' || ch == '`') {
        aot_bump(s);
        aot_skip_sexp(s);
        return;
    }
    if (ch == ',') {
        aot_bump(s);
        if (s.i < s.src.size() && s.src[s.i] == '@')
            aot_bump(s);
        aot_skip_sexp(s);
        return;
    }
    if (ch == '"') {
        aot_skip_string(s);
        return;
    }
    if (ch == '#' && s.i + 1 < s.src.size() && s.src[s.i + 1] == '(') {
        aot_bump(s);
        aot_skip_sexp(s);
        return;
    }
    if (ch != '(') {
        aot_skip_atom(s);
        return;
    }
    aot_bump(s);
    aot_skip_balanced(s);
}
// Consume through the ')' that matches the '(' already consumed.
void aot_skip_balanced(AotScan& s) {
    int depth = 1;
    while (s.i < s.src.size() && depth > 0) {
        const char c = s.src[s.i];
        if (c == '"') {
            aot_skip_string(s);
            continue;
        }
        if (c == ';') {
            while (s.i < s.src.size() && s.src[s.i] != '\n')
                aot_bump(s);
            continue;
        }
        if (c == '#') {
            if (const auto n = character_literal_length(s.src, s.i)) {
                for (std::size_t k = 0; k < n; ++k)
                    aot_bump(s);
                continue;
            }
        }
        if (c == '(')
            ++depth;
        else if (c == ')')
            --depth;
        aot_bump(s);
    }
}
// Read an identifier at `s`. Returns empty for numbers, strings, and reader
// tokens. On success, `line`/`col` are the identifier's start.
std::string aot_read_name(AotScan& s, std::uint32_t& line, std::uint32_t& col) {
    aot_skip_ws(s);
    line = s.line;
    col = s.col;
    if (s.i >= s.src.size() || aot_delim(s.src[s.i]))
        return {};
    if (s.src[s.i] == '#') {
        aot_skip_atom(s);
        return {};
    }
    const std::size_t start = s.i;
    while (s.i < s.src.size() && !aot_delim(s.src[s.i]))
        aot_bump(s);
    const auto text = std::string(s.src.substr(start, s.i - start));
    if (aot_number_token(text))
        return {};
    return text;
}
void aot_bind_names_until_close(AotScan& s) {
    while (s.i < s.src.size()) {
        aot_skip_ws(s);
        if (s.i >= s.src.size())
            return;
        if (s.src[s.i] == ')') {
            aot_bump(s);
            return;
        }
        if (s.src[s.i] == '(' || s.src[s.i] == '\'' || s.src[s.i] == '`' || s.src[s.i] == '"' ||
            s.src[s.i] == ',') {
            aot_skip_sexp(s);
            continue;
        }
        std::uint32_t line = 0;
        std::uint32_t col = 0;
        auto name = aot_read_name(s, line, col);
        if (!name.empty() && name != ".")
            s.bound.insert(std::move(name));
    }
}
void aot_collect_one(AotScan& s);
void aot_bind_let_pairs(AotScan& s) {
    aot_skip_ws(s);
    if (s.i >= s.src.size() || s.src[s.i] != '(')
        return;
    aot_bump(s);
    while (s.i < s.src.size()) {
        aot_skip_ws(s);
        if (s.i >= s.src.size())
            return;
        if (s.src[s.i] == ')') {
            aot_bump(s);
            return;
        }
        if (s.src[s.i] != '(') {
            aot_skip_sexp(s);
            continue;
        }
        aot_bump(s);
        std::uint32_t line = 0;
        std::uint32_t col = 0;
        auto name = aot_read_name(s, line, col);
        if (!name.empty())
            s.bound.insert(std::move(name));
        aot_skip_ws(s);
        if (s.i < s.src.size() && s.src[s.i] != ')')
            aot_collect_one(s); // init: a lambda parameter inside it is bound
        aot_skip_ws(s);
        if (s.i < s.src.size() && s.src[s.i] == ')')
            aot_bump(s);
    }
}
// One sexp. Binders are recorded; quoted data is not walked.
void aot_collect_one(AotScan& s) {
    aot_skip_ws(s);
    if (s.i >= s.src.size())
        return;
    const char ch = s.src[s.i];
    if (ch == '\'' || ch == '`' || ch == ',' || ch == '"' ||
        (ch == '#' && s.i + 1 < s.src.size() && s.src[s.i + 1] == '(') || ch != '(') {
        aot_skip_sexp(s);
        return;
    }
    aot_bump(s);
    std::uint32_t line = 0;
    std::uint32_t col = 0;
    aot_skip_ws(s);
    std::string head;
    if (s.i < s.src.size() && s.src[s.i] != '(' && s.src[s.i] != '\'' && s.src[s.i] != '`' &&
        s.src[s.i] != ',' && s.src[s.i] != '"' && s.src[s.i] != ')')
        head = aot_read_name(s, line, col);
    if (head == "quote") {
        aot_skip_balanced(s);
        return;
    }
    if (head == "define") {
        aot_skip_ws(s);
        if (s.i < s.src.size() && s.src[s.i] == '(') {
            aot_bump(s);
            auto name = aot_read_name(s, line, col);
            if (!name.empty())
                s.bound.insert(std::move(name));
            aot_bind_names_until_close(s);
        } else {
            auto name = aot_read_name(s, line, col);
            if (!name.empty())
                s.bound.insert(std::move(name));
        }
    } else if (head == "lambda") {
        aot_skip_ws(s);
        if (s.i < s.src.size() && s.src[s.i] == '(') {
            aot_bump(s);
            aot_bind_names_until_close(s);
        } else {
            auto name = aot_read_name(s, line, col);
            if (!name.empty())
                s.bound.insert(std::move(name));
        }
    } else if (head == "let" || head == "let*" || head == "letrec" || head == "letrec*") {
        aot_skip_ws(s);
        if (s.i < s.src.size() && s.src[s.i] != '(') {
            auto name = aot_read_name(s, line, col);
            if (!name.empty())
                s.bound.insert(std::move(name));
        }
        aot_bind_let_pairs(s);
    }
    while (s.i < s.src.size()) {
        aot_skip_ws(s);
        if (s.i >= s.src.size())
            return;
        if (s.src[s.i] == ')') {
            aot_bump(s);
            return;
        }
        aot_collect_one(s);
    }
}
// Binding pass. Call heads are checked only after this fills `bound`.
void aot_collect_bindings(AotScan& s) {
    while (s.i < s.src.size()) {
        aot_skip_ws(s);
        if (s.i >= s.src.size())
            return;
        aot_collect_one(s);
    }
}
bool aot_head_allowed(const std::string& name, const AotScan& s) {
    if (aot_call_head_is_form(name) || aot_primitive_has_native_wrapper(name))
        return true;
    if (name == "newline" || name == "apply" || name == "assoc")
        return true;
    return s.bound.contains(name);
}
// One call form. The first unsupported head wins; its column is the
// identifier in the user's source (the std prelude is not in this text).
bool aot_check_one(AotScan& s) {
    aot_skip_ws(s);
    if (s.i >= s.src.size())
        return true;
    const char ch = s.src[s.i];
    if (ch == '\'' || ch == '`' || ch == ',' || ch == '"' ||
        (ch == '#' && s.i + 1 < s.src.size() && s.src[s.i + 1] == '(') || ch != '(') {
        aot_skip_sexp(s);
        return s.bad_line == 0;
    }
    aot_bump(s);
    aot_skip_ws(s);
    if (s.i < s.src.size() && s.src[s.i] == ')') {
        aot_bump(s);
        return true;
    }
    if (s.i < s.src.size() && s.src[s.i] != '(' && s.src[s.i] != '\'' && s.src[s.i] != '`' &&
        s.src[s.i] != ',' && s.src[s.i] != '"') {
        std::uint32_t line = 0;
        std::uint32_t col = 0;
        const auto name = aot_read_name(s, line, col);
        if (name == "quote") {
            aot_skip_balanced(s);
            return true;
        }
        // Issue #5560: classification is infer_required_effects_from_name.
        // A user binding is not that primitive. Forms (require, if, …) are not.
        if (s.grant_only) {
            if (!name.empty() && !s.bound.contains(name) && !aot_call_head_is_form(name)) {
                const auto bits = aura::compiler::infer_required_effects_from_name(name);
                if (bits != 0 && (bits & static_cast<std::uint16_t>(~s.granted)) != 0) {
                    s.bad_name = std::move(name);
                    s.bad_bits = bits;
                    s.bad_line = line;
                    s.bad_col = col;
                    return false;
                }
            }
        } else if (!name.empty() && !aot_head_allowed(name, s)) {
            s.bad_name = name;
            s.bad_line = line;
            s.bad_col = col;
            return false;
        }
    } else if (!aot_check_one(s)) {
        return false;
    }
    while (s.i < s.src.size()) {
        aot_skip_ws(s);
        if (s.i >= s.src.size())
            return s.bad_line == 0;
        if (s.src[s.i] == ')') {
            aot_bump(s);
            return s.bad_line == 0;
        }
        if (!aot_check_one(s))
            return false;
    }
    return s.bad_line == 0;
}
bool aot_check_calls(AotScan& s) {
    while (s.i < s.src.size() && !s.bad_line) {
        aot_skip_ws(s);
        if (s.i >= s.src.size())
            break;
        if (!aot_check_one(s))
            return false;
    }
    return s.bad_line == 0;
}
} // namespace
// Refuse a user call the image cannot implement. `user_source` is the
// program before the std prelude is spliced in, so the line and column
// are the user's. Returns 0 when every call head is allowed.
static int aot_refuse_unimplemented_call(std::string_view user_source, const std::string& path) {
    AotScan scan;
    scan.src = user_source;
    aot_collect_bindings(scan);
    scan.i = 0;
    scan.line = 1;
    scan.col = 1;
    if (aot_check_calls(scan))
        return 0;
    if (!path.empty()) {
        std::println(
            std::cerr, "error: {}:{}:{}: cannot AOT-compile: {} (no native implementation)",
            aura::diag::display_source_path(path), scan.bad_line, scan.bad_col, scan.bad_name);
    } else {
        std::println(std::cerr, "error: {}:{}: cannot AOT-compile: {} (no native implementation)",
                     scan.bad_line, scan.bad_col, scan.bad_name);
    }
    return 1;
}
// Issue #5560: an effect the emit-time grant does not include is refused
// before the image is written and before eval_ir runs the call. The name
// comes from infer_required_effects_from_name (security_side_effect.hh),
// not a second table. The message is the interpreter's effect-denied line.
// Returns 0 when nothing is refused, 4 when an effect is denied.
// Issue #5766: the name of the first top-level-looking (defmacro ...) in
// program text outside strings and comments, or "" when there is none.
static std::string find_legacy_defmacro(std::string_view text) {
    bool in_str = false;
    for (std::size_t i = 0; i < text.size(); ++i) {
        const char c = text[i];
        if (in_str) {
            if (c == '\\')
                ++i;
            else if (c == '"')
                in_str = false;
            continue;
        }
        if (c == '"') {
            in_str = true;
        } else if (c == ';') {
            while (i < text.size() && text[i] != '\n')
                ++i;
        } else if (c == '(' && text.substr(i + 1).starts_with("defmacro") && i + 9 < text.size() &&
                   (text[i + 9] == ' ' || text[i + 9] == '\n' || text[i + 9] == '\t')) {
            std::size_t h = i + 9;
            while (h < text.size() && (text[h] == ' ' || text[h] == '\n' || text[h] == '\t' ||
                                       text[h] == '\r' || text[h] == '('))
                ++h;
            std::string name;
            while (h < text.size() && text[h] != ' ' && text[h] != '\n' && text[h] != '\t' &&
                   text[h] != '\r' && text[h] != ')' && text[h] != '(')
                name += text[h++];
            return name.empty() ? std::string("defmacro") : name;
        }
    }
    return {};
}
static int aot_refuse_ungranted_effect(std::string_view user_source, const std::string& path,
                                       std::uint16_t granted, bool enforce) {
    if (!enforce)
        return 0;
    AotScan scan;
    scan.src = user_source;
    scan.grant_only = true;
    scan.granted = granted;
    aot_collect_bindings(scan);
    // Issue #5766: std/csub's forms are the subset's syntax and contract
    // check, not std/ffi's c-* host calls; requiring std/csub binds them, as
    // in the interpreter.
    if (user_source.contains("\"std/csub\""))
        for (const char* name : {"c-sig", "c-struct", "c-extern", "c-export", "c-export-runtime",
                                 "c-prefix", "c-assert"})
            scan.bound.insert(name);
    scan.i = 0;
    scan.line = 1;
    scan.col = 1;
    if (aot_check_calls(scan))
        return 0;
    aura::diag::SourceLocation loc;
    loc.line = scan.bad_line;
    loc.column = scan.bad_col == 0 ? 1 : scan.bad_col;
    if (!path.empty()) {
        loc.file_id = aura::diag::register_source_file(path, std::string(user_source));
        aura::diag::set_entry_source_file(loc.file_id);
    }
    const aura::diag::Diagnostic diag{
        aura::diag::ErrorKind::EffectDenied,
        aura::compiler::security::format_deny_reason(scan.bad_bits, /*tenant=*/0, scan.bad_name),
        loc};
    if (!emit_diag_json(diag, user_source))
        std::println(std::cerr, "error: {}", diag.format_with_source(user_source));
    return 4;
}
static std::size_t match_close_paren(const std::string& s, std::size_t open_paren) {
    std::size_t i = open_paren;
    int depth = 0;
    bool in_str = false;
    while (i < s.size()) {
        const char c = s[i];
        if (in_str) {
            if (c == '\\' && i + 1 < s.size()) {
                i += 2;
                continue;
            }
            if (c == '"')
                in_str = false;
            ++i;
            continue;
        }
        if (c == '"')
            in_str = true;
        else if (c == '(')
            ++depth;
        else if (c == ')') {
            --depth;
            if (depth == 0)
                return i + 1;
        }
        ++i;
    }
    return std::string::npos;
}
static void blank_form_keep_newlines(std::string& text, std::size_t begin, std::size_t end) {
    if (end > text.size())
        end = text.size();
    for (std::size_t i = begin; i < end; ++i) {
        if (text[i] != '\n')
            text[i] = ' ';
    }
}
static bool form_head_is_module_load(const std::string& src, std::size_t form_start,
                                     std::size_t form_end) {
    std::size_t h = form_start + 1;
    while (h < form_end && (src[h] == ' ' || src[h] == '\n' || src[h] == '\t' || src[h] == '\r'))
        ++h;
    std::string head;
    while (h < form_end && src[h] != ' ' && src[h] != '\n' && src[h] != '\t' && src[h] != '\r' &&
           src[h] != ')' && src[h] != '(')
        head.push_back(src[h++]);
    return head == "require" || head == "import" || head == "use";
}
// Move top-level require/import/use onto `lifted` and blank them in `user`.
// Newlines stay, so a later form keeps the line number from the user file.
// The lifted text is inlined after the auto prelude, and a require nested
// inside a lambda stays in the user text.
static void lift_top_level_module_forms(std::string& user, std::string& lifted) {
    std::size_t pos = 0;
    while (pos < user.size()) {
        while (pos < user.size() &&
               (user[pos] == ' ' || user[pos] == '\n' || user[pos] == '\t' || user[pos] == '\r'))
            ++pos;
        if (pos >= user.size())
            break;
        if (user[pos] == ';') {
            while (pos < user.size() && user[pos] != '\n')
                ++pos;
            continue;
        }
        if (user[pos] == '"') {
            ++pos;
            while (pos < user.size()) {
                if (user[pos] == '\\' && pos + 1 < user.size()) {
                    pos += 2;
                    continue;
                }
                if (user[pos] == '"') {
                    ++pos;
                    break;
                }
                ++pos;
            }
            continue;
        }
        if (user[pos] != '(') {
            while (pos < user.size() && user[pos] != ' ' && user[pos] != '\n' &&
                   user[pos] != '\t' && user[pos] != '\r' && user[pos] != '(')
                ++pos;
            continue;
        }
        const std::size_t form_end = match_close_paren(user, pos);
        if (form_end == std::string::npos)
            break;
        if (form_head_is_module_load(user, pos, form_end)) {
            lifted.append(user, pos, form_end - pos);
            lifted.push_back('\n');
            blank_form_keep_newlines(user, pos, form_end);
        }
        pos = form_end;
    }
}
// Issue #5560: capability flags on --emit-c / --emit-binary. The mask is
// the oneshot soft session (prod / default grants nothing but the kernel
// Render bit; dev and ci add mutate, read, and write; --grant adds the
// same tokens). Sandbox off does not enforce: require_effect is a no-op.
struct EmitArgs {
    std::vector<char*> positional;
    std::uint16_t granted = aura::compiler::security::kEffectRender;
    bool enforce = true;
    std::string profile_path; // #5570: optional PGO profile
    // dev / ci (or `--grant macro`) host-grant MacroSelfEvo for static macros.
    bool macro_grant = false;
};
static bool aot_sandbox_off() {
    using aura::core::capability::EffectSandboxMode;
    using aura::core::capability::g_capability_registry;
    return g_capability_registry().sandbox_mode.load(std::memory_order_acquire) ==
           EffectSandboxMode::Off;
}
// Same admission as Evaluator::kernel_self_single_tenant: a dev/ci soft
// session exists only for single-tenant Restricted. Strict and multi-tenant
// refuse the session, so the emit mask stays the Restricted default.
static bool aot_soft_session_admitted() {
    using aura::core::capability::EffectSandboxMode;
    using aura::core::capability::g_capability_registry;
    if (g_capability_registry().sandbox_mode.load(std::memory_order_acquire) !=
        EffectSandboxMode::Restricted)
        return false;
    if (aura::core::sandbox::is_strict())
        return false;
    if (aura::core::provenance::hard_capture_tenant_active() ||
        aura::core::provenance::multi_tenant_env_active())
        return false;
    return true;
}
static int parse_emit_args(int argc, char** argv, EmitArgs& out) {
    using aura::compiler::security::kEffectExec;
    using aura::compiler::security::kEffectFfi;
    using aura::compiler::security::kEffectMutate;
    using aura::compiler::security::kEffectNetwork;
    using aura::compiler::security::kEffectRead;
    using aura::compiler::security::kEffectRender;
    using aura::compiler::security::kEffectWrite;
    std::string preset;
    bool preset_from_flag = false;
    bool preset_bad = false;
    bool grant_seen = false;
    bool broad_grant = false;
    bool deny_mutate = false;
    bool token_bad = false;
    std::string token_bad_tok;
    std::uint16_t extra = 0;
    std::uint16_t deny = 0;
    bool macro_grant = false;
    bool deny_macro = false;
    auto take_list = [&](std::string_view list, bool denying) {
        std::size_t p = 0;
        while (p < list.size()) {
            while (p < list.size() && (list[p] == ' ' || list[p] == ','))
                ++p;
            if (p >= list.size())
                break;
            auto j = p;
            while (j < list.size() && list[j] != ',')
                ++j;
            auto tok = list.substr(p, j - p);
            while (!tok.empty() && (tok.back() == ' ' || tok.back() == '\t'))
                tok.remove_suffix(1);
            p = j < list.size() ? j + 1 : j;
            if (tok.empty())
                continue;
            if (tok == "mutate") {
                if (denying)
                    deny_mutate = true;
                else
                    broad_grant = true;
                continue;
            }
            // Issue #5885: not an AOT effect bit. The interpreter admits
            // the one primitive; emit keeps the Mutate mask closed.
            if (!denying && tok == "mutate:rebind")
                continue;
            std::uint16_t bit = 0;
            if (tok == "ffi")
                bit = kEffectFfi;
            // write:<dir> is a grant token. --deny accepts only the bare bit,
            // matching the oneshot deny list.
            else if (tok == "write" || (!denying && tok.starts_with("write:") && tok.size() > 6))
                bit = kEffectWrite;
            else if (tok == "exec" || tok == "shell")
                bit = kEffectExec;
            else if (tok == "network" || tok == "net")
                bit = kEffectNetwork;
            else if (!denying && tok == "read")
                bit = kEffectRead;
            else if (tok == "macro" || tok == "macro-self-evo") {
                if (denying)
                    deny_macro = true;
                else {
                    macro_grant = true;
                    broad_grant = true;
                }
                continue;
            } else {
                token_bad = true;
                token_bad_tok = std::string(tok);
                return;
            }
            // network|net and ffi are accepted on prod. write, exec, and
            // read are not.
            if (!denying && tok != "network" && tok != "net" && tok != "ffi")
                broad_grant = true;
            if (denying)
                deny = static_cast<std::uint16_t>(deny | bit);
            else
                extra = static_cast<std::uint16_t>(extra | bit);
        }
    };
    auto flag_value = [&](int& i, std::string_view a, std::string_view name,
                          std::string_view& value) -> bool {
        if (a == name) {
            if (i + 1 >= argc)
                return false;
            value = argv[++i];
            return true;
        }
        value = a.substr(name.size() + 1);
        return true;
    };
    for (int i = 1; i < argc; ++i) {
        const std::string_view a(argv[i]);
        if (a == "--emit-c" || a == "--emit-binary" || a == "--doctor")
            continue;
        if (a == "--quiet" || a == "--keep-going" || a == "--no-arena" || a == "--strict-types")
            continue;
        if (a == "--profile" || a.starts_with("--profile=")) {
            std::string_view v;
            if (!flag_value(i, a, "--profile", v)) {
                std::println(std::cerr, "error: --profile needs a path");
                return 1;
            }
            out.profile_path = std::string(v);
            continue;
        }
        if (a == "--preset" || a.starts_with("--preset=")) {
            std::string_view v;
            if (!flag_value(i, a, "--preset", v) || (v != "dev" && v != "ci" && v != "prod")) {
                preset_bad = true;
                preset = std::string(v);
                preset_from_flag = true;
                break;
            }
            preset = std::string(v);
            preset_from_flag = true;
            continue;
        }
        if (a == "--grant" || a.starts_with("--grant=")) {
            std::string_view v;
            if (!flag_value(i, a, "--grant", v)) {
                token_bad = true;
                token_bad_tok = "--grant";
                break;
            }
            grant_seen = true;
            take_list(v, false);
            if (token_bad)
                break;
            continue;
        }
        if (a == "--deny" || a.starts_with("--deny=")) {
            std::string_view v;
            if (!flag_value(i, a, "--deny", v)) {
                token_bad = true;
                token_bad_tok = "--deny";
                break;
            }
            take_list(v, true);
            if (token_bad)
                break;
            continue;
        }
        if (a == "--allow" || a.starts_with("--allow=") || a == "--worker-threads" ||
            a.starts_with("--worker-threads=") || a == "--health-port" ||
            a.starts_with("--health-port=") || a == "--error-format" ||
            a.starts_with("--error-format=")) {
            if (!a.contains('=') && i + 1 < argc)
                ++i;
            continue;
        }
        out.positional.push_back(argv[i]);
    }
    if (token_bad) {
        std::println(std::cerr, "error: unknown capability token '{}'", token_bad_tok);
        if (token_bad_tok == "tenant-admin" || token_bad_tok == "syscall")
            std::println(std::cerr,
                         "hint: {} is never granted from the command line (it stays a "
                         "host-side grant; #4912)",
                         token_bad_tok);
        else
            std::println(std::cerr,
                         "hint: mutate, mutate:rebind, read, write, ffi, exec|shell, network|net");
        std::println(std::cerr, "hint: 'aura --help' for usage");
        return 1;
    }
    if (!preset_from_flag) {
        if (const char* ev = ::aura::config::raw(::aura::config::Key::AURA_PRESET); ev && *ev)
            preset = ev;
    }
    if (preset_bad || (!preset.empty() && preset != "dev" && preset != "ci" && preset != "prod")) {
        if (preset_from_flag)
            std::println(std::cerr, "error: unknown --preset '{}'", preset);
        else
            std::println(std::cerr, "error: unknown preset '{}' (AURA_PRESET / aura.toml)", preset);
        std::println(std::cerr, "hint: --preset dev | ci | prod");
        return 1;
    }
    if (preset == "prod" && grant_seen && broad_grant) {
        std::println(std::cerr, "error: --preset prod takes no --grant (it is the Restricted "
                                "default)");
        std::println(std::cerr, "hint: prod accepts only mutate:rebind, network|net, and ffi");
        return 1;
    }
    out.enforce = !aot_sandbox_off();
    std::uint16_t mask = kEffectRender;
    bool soft = preset == "dev" || preset == "ci";
    if (soft)
        extra = static_cast<std::uint16_t>(extra | kEffectWrite);
    // network/ffi outside prod still open the AOT Mutate mask, matching
    // aura run. ffi is not "broad" on prod (#5904), but it is a soft-session
    // grant everywhere else.
    if (preset != "prod" && (broad_grant || (extra & (kEffectNetwork | kEffectFfi)) != 0))
        soft = true;
    extra = static_cast<std::uint16_t>(extra & static_cast<std::uint16_t>(~deny));
    // A lone mutate:rebind does not open the AOT Mutate mask. network and
    // ffi on prod are Read|Network|Ffi and do not add Mutate (#5885/#5904).
    if (preset == "prod" && !broad_grant) {
        const std::uint16_t prod_extra =
            static_cast<std::uint16_t>(extra & (kEffectNetwork | kEffectFfi));
        if (prod_extra != 0)
            mask = static_cast<std::uint16_t>(mask | kEffectRead | prod_extra);
    }
    if (deny_mutate)
        soft = false;
    if (soft && aot_soft_session_admitted()) {
        const auto allow = static_cast<std::uint16_t>(kEffectRead | kEffectWrite | kEffectExec |
                                                      kEffectNetwork | kEffectFfi);
        mask = static_cast<std::uint16_t>(mask | kEffectMutate | kEffectRead | (extra & allow));
    }
    out.macro_grant =
        !deny_macro && preset != "prod" && (macro_grant || preset == "dev" || preset == "ci");
    // agent:/synthesize:/strategy: calls require Mutate | MacroSelfEvo.
    // The host MacroSelfEvo grant of dev / ci (or --grant macro) counts for
    // the pre-eval AOT scan too, as it does once the soft session is armed.
    if (out.macro_grant && soft && aot_soft_session_admitted())
        mask = static_cast<std::uint16_t>(mask | aura::compiler::security::kEffectMacroSelfEvo);
    out.granted = mask;
    return 0;
}
// Positionals are the sources and the output, after capability flags.
// One positional reads stdin. A first positional that starts with '(' is
// an inline program and the next positional is the output.
// Issue #5671: a lone positional that names an existing .aura file is
// the INPUT. The old code always read stdin and treated it as the output
// path, so `aura --emit-c prog.aura` rewrote (and on failure unlinked)
// the user's source. A .aura name can never be the default output: the
// output is prog.c for --emit-c and prog for --emit-binary.
static bool emit_source_path(const char* path) {
    if (path == nullptr || path[0] == '\0')
        return false;
    std::string_view name(path);
    if (!name.ends_with(".aura"))
        return false;
    std::error_code error;
    return std::filesystem::is_regular_file(path, error) && !error;
}
static std::string emit_default_output(const char* path, bool binary) {
    std::string_view name(path);
    if (name.ends_with(".aura"))
        name.remove_suffix(5);
    std::string out(name);
    if (!binary)
        out += ".c";
    return out;
}
static int emit_read_positionals(const std::vector<char*>& pos, std::string& input,
                                 std::string& out_path, std::string& src_path,
                                 std::string* origin) {
    if (pos.empty())
        return 2;
    if (pos.size() == 1) {
        if (emit_source_path(pos[0])) {
            std::ifstream file(pos[0]);
            if (!file) {
                std::println(std::cerr, "error: cannot open '{}'", pos[0]);
                return 1;
            }
            input.assign(std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>());
            out_path = emit_default_output(pos[0], /*binary=*/false);
            src_path = pos[0];
            if (origin != nullptr)
                *origin = pos[0];
        } else {
            std::ostringstream buf;
            buf << std::cin.rdbuf();
            input = buf.str();
            out_path = pos[0];
            if (origin != nullptr)
                *origin = "<stdin>";
        }
    } else if (pos[0][0] == '(') {
        input = pos[0];
        out_path = pos[1];
        if (origin != nullptr)
            *origin = "<inline>";
    } else {
        for (std::size_t index = 0; index + 1 < pos.size(); ++index) {
            std::ifstream file(pos[index]);
            if (!file) {
                std::println(std::cerr, "error: cannot open '{}'", pos[index]);
                return 1;
            }
            input += std::string((std::istreambuf_iterator<char>(file)),
                                 std::istreambuf_iterator<char>());
            input += '\n';
        }
        out_path = pos.back();
        if (pos.size() == 2)
            src_path = pos[0];
        if (origin != nullptr)
            *origin = pos[0];
    }
    if (input.empty()) {
        std::println(std::cerr, "error: no input");
        // #5671: never unlink here. out_path may be a pre-existing file
        // the user named; removing it turns a typo into data loss.
        return 1;
    }
    return 0;
}
// Issue #5549: the front half matches --emit-binary (lazy std prelude,
// inlined modules, eval_ir). The back half writes one C17 TU. Forms the
// LLVM image refuses stay available here; an opcode the emitter cannot
// translate is a file:line:col error instead.
// Issue #5570: declarations live above the emit entry point; the full
// profile reader/writer definitions are next to the JIT CLI.
struct PgoProfileRead {
    bool ok = false;
    bool stale = false;
    std::string error;
    std::vector<std::string> hot;
};
static std::uint64_t pgo_fnv1a(std::string_view text);
static PgoProfileRead pgo_read_profile(const std::string& path, std::uint64_t source_hash);
// Issue #5683: drop inlined std defines the user program cannot reach.
// Without this, a five-line program that calls one std function lowers the
// whole module (std/list was ~4.9 MB of C). Non-define top-level forms are
// kept, so macros and module-level side effects stay.
static void collect_identifiers(std::string_view text, std::unordered_set<std::string>& out) {
    std::size_t i = 0;
    const auto ident = [](char c) {
        return std::isalnum(static_cast<unsigned char>(c)) != 0 || c == '_' || c == '-' ||
               c == '?' || c == '!' || c == ':' || c == '+' || c == '*' || c == '/' || c == '<' ||
               c == '>' || c == '=' || c == '.' || c == '%';
    };
    while (i < text.size()) {
        const char c = text[i];
        if (c == ';') {
            while (i < text.size() && text[i] != '\n')
                ++i;
            continue;
        }
        if (c == '"') {
            ++i;
            while (i < text.size()) {
                if (text[i] == '\\') {
                    i += 2;
                    continue;
                }
                if (text[i] == '"') {
                    ++i;
                    break;
                }
                ++i;
            }
            continue;
        }
        if (ident(c)) {
            const std::size_t start = i;
            while (i < text.size() && ident(text[i]))
                ++i;
            out.emplace(text.substr(start, i - start));
            continue;
        }
        ++i;
    }
}
static std::string prune_unused_prelude_defines(const std::string& program,
                                                std::size_t user_begin) {
    struct Form {
        std::size_t begin = 0;
        std::size_t end = 0;
        std::string name;
        bool define = false;
        bool keep = false;
    };
    std::vector<Form> forms;
    std::size_t i = 0;
    while (i < user_begin) {
        const char c = program[i];
        if (c == ';') {
            while (i < user_begin && program[i] != '\n')
                ++i;
            continue;
        }
        if (c != '(') {
            ++i;
            continue;
        }
        const std::size_t start = i;
        int depth = 0;
        bool in_str = false;
        std::size_t j = i;
        for (; j < user_begin; ++j) {
            const char d = program[j];
            if (in_str) {
                if (d == '\\' && j + 1 < user_begin) {
                    ++j;
                    continue;
                }
                if (d == '"')
                    in_str = false;
                continue;
            }
            if (d == '"') {
                in_str = true;
            } else if (d == ';') {
                while (j < user_begin && program[j] != '\n')
                    ++j;
            } else if (d == '(') {
                ++depth;
            } else if (d == ')' && --depth == 0) {
                ++j;
                break;
            }
        }
        if (depth != 0)
            break;
        Form form;
        form.begin = start;
        form.end = j;
        // (define (name ...) ...) or (define name ...)
        std::string_view text(program.data() + start, j - start);
        std::size_t p = 1;
        while (p < text.size() && (text[p] == ' ' || text[p] == '\n' || text[p] == '\t'))
            ++p;
        constexpr std::string_view kDefine = "define";
        // Only plain define; keep define-type / define-syntax / defmacro.
        const bool plain_define =
            text.substr(p, kDefine.size()) == kDefine &&
            (p + kDefine.size() == text.size() || text[p + kDefine.size()] == ' ' ||
             text[p + kDefine.size()] == '\n' || text[p + kDefine.size()] == '\t');
        if (plain_define) {
            p += kDefine.size();
            while (p < text.size() && (text[p] == ' ' || text[p] == '\n' || text[p] == '\t'))
                ++p;
            if (p < text.size() && text[p] == '(') {
                ++p;
                while (p < text.size() && (text[p] == ' ' || text[p] == '\n' || text[p] == '\t'))
                    ++p;
            }
            const std::size_t name_start = p;
            while (p < text.size() && text[p] != ' ' && text[p] != '\n' && text[p] != '\t' &&
                   text[p] != ')' && text[p] != '(')
                ++p;
            if (p > name_start) {
                form.name = std::string(text.substr(name_start, p - name_start));
                form.define = true;
            }
        }
        forms.push_back(std::move(form));
        i = j;
    }
    if (forms.empty())
        return program;
    std::unordered_set<std::string> needed;
    collect_identifiers(std::string_view(program).substr(user_begin), needed);
    // Issue #5766: code the program loads or evaluates at run time (load,
    // eval, a nested require) may call any std define, and nothing here can
    // see its text: keep the whole prelude.
    for (const char* dynamic : {"load", "eval", "eval-current", "require", "import", "use"})
        if (needed.contains(dynamic))
            return program;
    // Issue #5766: a kept non-define form runs too. A defmacro body calls
    // string->symbol / symbol->string when the user's macro call expands, so
    // its names are roots like the user's own.
    for (const auto& form : forms)
        if (!form.define)
            collect_identifiers(std::string_view(program).substr(form.begin, form.end - form.begin),
                                needed);
    bool changed = true;
    while (changed) {
        changed = false;
        for (auto& form : forms) {
            if (!form.define || form.keep || !needed.contains(form.name))
                continue;
            form.keep = true;
            collect_identifiers(std::string_view(program).substr(form.begin, form.end - form.begin),
                                needed);
            changed = true;
        }
    }
    std::string out;
    std::size_t kept = 0;
    for (const auto& form : forms) {
        if (!form.define || form.keep) {
            out.append(program, form.begin, form.end - form.begin);
            out.push_back('\n');
            ++kept;
        }
    }
    if (const char* trace = std::getenv("AURA_AOT_INLINE_TRACE");
        trace != nullptr && trace[0] == '1') {
        std::println(std::cerr, "aot-inline: kept {} of {} prelude forms ({} bytes)", kept,
                     forms.size(), out.size());
    }
    out.append(program, user_begin, std::string::npos);
    return out;
}
static int emit_c_translation(int argc, char** argv) {
    // Issue #5574: the no-runtime subset has its own checker and emitter.
    if (cli_subset_c::wants_no_runtime(argc, argv))
        return cli_subset_c::run(argc, argv);
    EmitArgs spec;
    if (const int parsed = parse_emit_args(argc, argv, spec); parsed != 0)
        return parsed;
    if (spec.positional.empty()) {
        std::println(std::cerr, "usage: aura --emit-c <src...> <out.c>");
        std::println(std::cerr, "       aura --emit-c prog.aura      # writes prog.c");
        std::println(std::cerr, "       echo '(+ 1 2)' | aura --emit-c out.c");
        return 1;
    }
    aura::compiler::CompilerService cs;
    ::aura::boot_timing::mark_evaluator_ready();
    std::string input;
    std::string out_path;
    std::string origin = "<stdin>";
    std::string src_path;
    if (const int read = emit_read_positionals(spec.positional, input, out_path, src_path, &origin);
        read != 0) {
        if (read == 2) {
            std::println(std::cerr, "usage: aura --emit-c <src...> <out.c>");
            std::println(std::cerr, "       aura --emit-c prog.aura      # writes prog.c");
            std::println(std::cerr, "       echo '(+ 1 2)' | aura --emit-c out.c");
        }
        return 1;
    }
    // #5671: remember whether the output existed before this run. Every
    // failure path below must leave a pre-existing file alone; deleting
    // it is how `--emit-c prog.aura` destroyed a source file.
    std::error_code out_ec;
    const bool out_existed =
        !out_path.empty() && std::filesystem::exists(out_path, out_ec) && !out_ec;
    const auto discard_new_output = [&] {
        if (!out_path.empty() && !out_existed)
            ::unlink(out_path.c_str());
    };
    const std::string user_source = input;
    // Issue #5560: refuse an ungranted effect before eval_ir runs it.
    if (const int denied =
            aot_refuse_ungranted_effect(user_source, src_path, spec.granted, spec.enforce);
        denied != 0) {
        discard_new_output();
        return denied;
    }
    // Blank top-level require/import/use in the user text and inline them
    // after the auto prelude. The walk then sees module primitives as
    // prelude, and a later user call keeps the user's line and column.
    std::string user_body = user_source;
    std::string lifted_requires;
    lift_top_level_module_forms(user_body, lifted_requires);
    std::vector<std::string> inlined_modules;
    {
        std::string prelude = build_lazy_oneshot_std_prelude(user_source);
        if (!lifted_requires.empty())
            prelude += lifted_requires;
        if (!prelude.empty()) {
            // Issue #5678: a module the AOT prelude cannot open makes the
            // image wrong at run time; refuse the emit instead of writing
            // a file with the module silently missing.
            std::vector<std::string> std_macros;
            if (!inline_emit_module_sources(prelude, src_path, &inlined_modules, &std_macros)) {
                std::println(std::cerr,
                             "error: cannot emit C: required module could not be inlined");
                discard_new_output();
                return 1;
            }
            cs.evaluator().note_inlined_stdlib_macros(std::move(std_macros));
            if (prelude.empty() || prelude.back() != '\n')
                prelude.push_back('\n');
            input = prelude + user_body;
        } else {
            input = user_body;
        }
    }
    // Issue #5719: inlining std/ffi skips Evaluator's require path, which
    // enforces std/ffi's load-time ffi capability fence and registers the
    // deferred c-* host primitives so IR lowering sees Primitive slots instead
    // of unbound top-refs.
    for (const auto& mod_path : inlined_modules) {
        // Issue #5711: std/bytes has no fence; its host prims only need to
        // be registered so lowering sees Primitive slots (lib/rt/ffi.c
        // implements them in the image).
        if (mod_path.find("/std/bytes.") != std::string::npos || mod_path == "std/bytes") {
            (void)cs.evaluator().ensure_std_host_prims(mod_path);
            continue;
        }
        if (mod_path.find("/std/ffi") == std::string::npos && mod_path != "std/ffi")
            continue;
        if (spec.enforce && (spec.granted & aura::compiler::security::kEffectFfi) == 0) {
            std::println(std::cerr, "error: {}",
                         aura::compiler::security::format_deny_reason(
                             aura::compiler::security::kEffectFfi, 0, "std/ffi"));
            discard_new_output();
            return 4;
        }
        if (spec.enforce)
            (void)cs.evaluator().enter_soft_session(spec.granted);
        const auto gate = cs.evaluator().ensure_std_host_prims(mod_path);
        if (aura::compiler::types::is_error(gate)) {
            std::println(std::cerr, "error: {}", cs.evaluator().soft_error_message(gate));
            discard_new_output();
            return exit_code_for_kind(cs.evaluator().error_value_kind(gate));
        }
    }
    const bool user_is_suffix =
        input.size() >= user_body.size() &&
        input.compare(input.size() - user_body.size(), user_body.size(), user_body) == 0;
    std::uint32_t prefix_lines = 0;
    if (user_is_suffix) {
        // Issue #5683: keep only the inlined std defines the program reaches.
        input = prune_unused_prelude_defines(input, input.size() - user_body.size());
        const auto prefix_len = input.size() - user_body.size();
        const auto prefix_end =
            input.begin() + static_cast<std::string::difference_type>(prefix_len);
        prefix_lines = static_cast<std::uint32_t>(std::count(input.begin(), prefix_end, '\n'));
    }
    std::uint32_t user_file_id = 0;
    if (user_is_suffix && !src_path.empty())
        user_file_id = aura::diag::register_source_file(src_path, user_source);
    // Issue #5766: a legacy defmacro (std/csub's c-sig, c-struct, ... or the
    // user's own) expands at run time and has no IR, so eval_ir would run the
    // whole program on the walker and then find no module. Refuse before
    // anything runs, and name the macro and the modes that do work.
    if (const auto at = find_legacy_defmacro(input); !at.empty()) {
        std::println(std::cerr,
                     "error: cannot emit C with the runtime: '{}' is a defmacro, which expands "
                     "at run time and has no IR; run the file with aura, --jit or --ir, or "
                     "compile a no-runtime subset file with --emit-c --no-runtime",
                     at);
        discard_new_output();
        return 1;
    }
    // Static macros expand in the host, then eval_ir lowers that program
    // instead of stopping at the tree-walker fallback. User macros need
    // MacroSelfEvo, which dev / ci host-grant like the interpreter face.
    if (spec.enforce && (spec.granted & aura::compiler::security::kEffectMutate) != 0 &&
        aot_soft_session_admitted()) {
        const auto st = cs.evaluator().enter_soft_session(spec.granted);
        if (st.active && spec.macro_grant)
            (void)aura::core::capability::g_capability_registry()
                .attach_host_macro_self_evo_to_soft_session(st.tenant);
    }
    ::setenv("AURA_EMIT_C_LOWER", "1", 1);
    auto eval_result = cs.eval_ir(input);
    // eval_ir also runs the module. A program whose result is an error
    // value or an arity failure still has a lowered module; emit that.
    // A failure before the module is stored (parse, denied effect) does not.
    const auto& mod = cs.last_ir_module();
    if (!mod || mod->functions.empty()) {
        if (!eval_result) {
            aura::diag::Diagnostic err = eval_result.error();
            if (user_is_suffix && err.location.file_id == 0 && err.location.line > prefix_lines) {
                err.location.line -= prefix_lines;
                if (user_file_id != 0)
                    err.location.file_id = user_file_id;
            }
            std::println(std::cerr, "error: {}", err.format());
        } else {
            std::println(std::cerr, "error: no IR module generated");
        }
        discard_new_output();
        return 1;
    }
    std::vector<std::string> prim_names;
    const auto slot_count = cs.evaluator().primitives().slot_count();
    prim_names.reserve(slot_count);
    for (std::size_t slot = 0; slot < slot_count; ++slot)
        prim_names.push_back(cs.evaluator().primitives().name_for_slot(slot));
    aura::compiler::AotCRequest request;
    request.set_module(&(*mod));
    request.set_origin(origin);
    request.set_prelude_lines(prefix_lines);
    request.set_prim_names(std::move(prim_names));
    request.set_var_names(&cs.emit_c_var_names());
    request.set_defined_names(&cs.emit_c_defined_names());
    // Issue #5569: AOT-C static-type specialization (on by default). The
    // env switch lets the diff gate emit the generic aura_v body from the
    // same source and compare the two images.
    {
        bool specialize = true;
        if (const char* env = std::getenv("AURA_AOT_C_SPECIALIZE"); env != nullptr && env[0] == '0')
            specialize = false;
        request.set_specialize_static(specialize);
    }
    // Issue #5570: a matching profile selects which statically-proven
    // functions take the typed body. A stale hash is ignored; the
    // static #5569 behaviour remains the fallback.
    if (!spec.profile_path.empty()) {
        auto prof = pgo_read_profile(spec.profile_path, pgo_fnv1a(user_source));
        if (!prof.ok) {
            std::println(std::cerr, "warning: profile ignored: {}", prof.error);
        } else if (prof.stale) {
            std::println(std::cerr,
                         "warning: profile ignored: source hash mismatch (stale profile)");
        } else {
            request.set_profile_hot(std::move(prof.hot));
        }
    }
    // Issue #5551: refuse from the coverage table before the TU is written.
    // Opcode refusals stay inside emit_aot_c. This walk is not that scanner.
    const auto support = aura::compiler::check_aot_c_support(request);
    if (support.exit_code() != 0) {
        for (const auto& refusal : support.refusals()) {
            aura::diag::SourceLocation loc;
            loc.line = refusal.line();
            loc.column = refusal.column() == 0 ? 1 : refusal.column();
            if (refusal.line() > 0 && user_file_id != 0)
                loc.file_id = user_file_id;
            const aura::diag::Diagnostic diag{refusal.unbound()
                                                  ? aura::diag::ErrorKind::UnboundVariable
                                                  : aura::diag::ErrorKind::TypeError,
                                              refusal.message(), loc};
            if (!emit_diag_json(diag, user_source))
                std::println(std::cerr, "error: {}", diag.format());
        }
        discard_new_output();
        return support.exit_code();
    }
    const auto emitted = aura::compiler::emit_aot_c(request);
    if (!emitted.succeeded()) {
        if (emitted.diagnostics().empty())
            std::println(std::cerr, "error: cannot emit C");
        for (const auto& diagnostic : emitted.diagnostics())
            std::println(std::cerr, "{}", diagnostic.format());
        discard_new_output();
        return 1;
    }
    {
        // #5671: write a sibling temp file and rename on success, so a
        // failed emit never truncates an existing output and a crash
        // cannot leave a half-written .c where the old one was.
        const std::string temp_path =
            out_path + ".tmp." + std::to_string(static_cast<long long>(::getpid()));
        std::ofstream out_file(temp_path, std::ios::binary);
        if (!out_file) {
            std::println(std::cerr, "error: cannot open '{}' for write", temp_path);
            return 1;
        }
        out_file << aura_cc_probe_macros() << emitted.source();
        out_file.close();
        if (!out_file) {
            std::println(std::cerr, "error: write to '{}' failed", temp_path);
            ::unlink(temp_path.c_str());
            return 1;
        }
        std::error_code rename_ec;
        std::filesystem::rename(temp_path, out_path, rename_ec);
        if (rename_ec) {
            std::println(std::cerr, "error: cannot replace '{}': {}", out_path,
                         rename_ec.message());
            ::unlink(temp_path.c_str());
            return 1;
        }
    }
    std::println("emitted C: {}", out_path);
    return 0;
}
static int emit_standalone_binary(int argc, char** argv) {
    // #5559: the dependency error is the whole stderr. Do not read stdin
    // and do not compile.
    if (!aura_cc_probe().found) {
        std::println(std::cerr, "{}", aura_cc_missing_message());
        return 1;
    }
    // Issue #5560: same capability parse as --emit-c. Flags are not
    // filenames. The cc probe stays first so a missing compiler is the
    // whole stderr, ahead of a preset or grant error.
    EmitArgs spec;
    if (const int parsed = parse_emit_args(argc, argv, spec); parsed != 0)
        return parsed;
    if (spec.positional.empty()) {
        std::println(std::cerr, "usage: aura --emit-binary <src...> <out>");
        std::println(std::cerr, "       aura --emit-binary prog.aura  # writes ./prog");
        std::println(std::cerr, "       echo '(+ 1 2)' | aura --emit-binary myapp");
        return 1;
    }
    // The last positional is the binary, except an inline program whose
    // second positional is the output. emit_c_translation reads the
    // sources, so this function must not consume stdin first.
    //
    // #5671: a lone `prog.aura` is the source, and the binary defaults to
    // `prog`. Feed emit_c_translation an explicit `prog.c` positional so
    // the source is never mistaken for the output path.
    std::vector<char*> args(argv, argv + argc);
    std::string out_path;
    std::string c_path;
    if (spec.positional.size() == 1 && emit_source_path(spec.positional[0])) {
        out_path = emit_default_output(spec.positional[0], /*binary=*/true);
        c_path = out_path + ".c";
        args.push_back(c_path.data());
    } else {
        char* out_slot = spec.positional.back();
        if (spec.positional.size() >= 2 && spec.positional[0][0] == '(')
            out_slot = spec.positional[1];
        out_path = out_slot;
        c_path = out_path + ".c";
        bool replaced = false;
        for (int i = 1; i < argc; ++i) {
            if (argv[i] == out_slot) {
                args[static_cast<std::size_t>(i)] = c_path.data();
                replaced = true;
                break;
            }
        }
        if (!replaced)
            return 1;
    }
    std::error_code exists_ec;
    const bool out_existed = std::filesystem::exists(out_path, exists_ec) && !exists_ec;
    // #5562: the image is the C backend plus libaura_rt. Effect grants
    // and located refusals stay inside emit_c_translation. A failed
    // compile exits 1. There is no shell script and no printf binary.
    const int emitted = emit_c_translation(static_cast<int>(args.size()), args.data());
    if (emitted != 0) {
        std::remove(c_path.c_str());
        return emitted;
    }
    const int linked = aura_link_emitted_c(c_path.c_str(), out_path.c_str());
    std::remove(c_path.c_str());
    if (linked != 0) {
        // #5671: only discard what this run created; a pre-existing
        // binary at the destination survives a failed link.
        if (!out_existed)
            std::remove(out_path.c_str());
        return 1;
    }
    std::println("emitted binary: {}", out_path);
    return 0;
}
static const char* cc_probe_yes_no(bool enabled) {
    return enabled ? "yes" : "no";
}
// #5559: cc path, version, triple, and which extensions compiled.
// Exit 1 when no compiler resolved; the dependency sentence is on stderr.
static int run_cli_doctor() {
    const AuraCcProbe& probe = aura_cc_probe();
    std::println("cc: {}", probe.found ? probe.path : "not found");
    std::println("version: {}", probe.version.empty() ? "-" : probe.version);
    std::println("target: {}", probe.triple.empty() ? "-" : probe.triple);
    std::println("c17: {}", cc_probe_yes_no(probe.c17));
    std::println("builtin-overflow: {}", cc_probe_yes_no(probe.builtin_overflow));
    std::println("musttail: {}", cc_probe_yes_no(probe.musttail));
    std::println("pic: -fPIC");
    if (!probe.found) {
        std::println(std::cerr, "{}", aura_cc_missing_message());
        return 1;
    }
    return 0;
}
static void print_denseness_usage(const char*, std::ostream& out = std::cerr) {
    const char* prog = "aura"; // #4935: never the libexec path
    std::println(out, "usage: {} [options] [file.aura …]", prog);
    std::println(out, "       {} -e '(+ 1 2)'", prog);
    std::println(out, "       {} soft [--allow ffi,write] [--load] [file.aura …]", prog);
    std::println(out, "       echo '(+ 1 2)' | {}", prog);
    std::println(out, "       {} < file.aura", prog);
    std::println(out, "");
    std::println(out, "Projects (#4913):");
    std::println(
        out,
        "  {} new [app|evolve|evolve-moo|agent|package|native-package] <dir>  scaffold aura.toml, "
        "tests/, CI, README",
        prog);
    std::println(out,
                 "  {} run [entry.aura] [options]    run the project entry with its "
                 "aura.toml preset",
                 prog);
    std::println(out,
                 "  {} test [--update] [tests/x.aura] run tests/*.aura against "
                 "tests/*.golden",
                 prog);
    std::println(out,
                 "  {} demo [evolve|agent]            run the signature example in a "
                 "temporary project",
                 prog);
    std::println(out, "  (require \"lib/x\") in a project resolves from the project root.");
    std::println(out, "Evolution (#4910):");
    std::println(out,
                 "  {} evo log [--json] [--front] [--lineage ID]  worldline: KEEP/ROLLBACK, "
                 "reason, evidence, diff",
                 prog);
    std::println(out, "  {} evo report --html DIR  Pareto/HV/QD/lineage SVG + score curve + diffs",
                 prog);
    std::println(out, "REPL (#4911):");
    std::println(out,
                 "  {} repl [file.aura]   REPL; :load/:reload FILE, :ws, :worldline, "
                 ":snapshot, :restore ID, :help",
                 prog);
    std::println(out,
                 "  {} lsp                stdio language server (diagnostics, "
                 "goto-definition); see docs/editor.md",
                 prog);
    std::println(out, "Options:");
    std::println(out, "  -e, --eval EXPR     evaluate EXPR (repeatable)");
    std::println(out, "  --load FILE         run FILE (same semantics as '{} FILE')", prog);
    std::println(out, "  --keep-going        keep running forms after a top-level error");
    std::println(out, "  --preset P, --grant CAPS, --deny CAPS, --quiet   capabilities "
                      "(below)");
    std::println(out, "  --no-arena, --worker-threads N, --health-port N");
    std::println(out, "Tools (one rule: file, source text, or stdin):");
    std::println(out, "  An existing file is read. Any other positional is source text.");
    std::println(out, "  A missing path (a slash, or a .aura name) is an error.");
    std::println(out, "  --fmt [--check] [-i] | --unparse   format; --check exits 1 when not "
                      "formatted");
    std::println(out, "  --fmt reindents only: comments (';', '#| |#'), string and character "
                      "literals, and (define (f x) ...) are kept byte for byte");
    std::println(out, "  --unparse re-prints the AST instead: it drops comments and desugars");
    std::println(out,
                 "  --migrate-if [--write] PATH...   (if C T E1 E2) -> (if C T (begin E1 E2))");
    std::println(out, "  --migrate-std [--write] PATH...  std/<moved> -> <package>/<module>");
    std::println(out, "  --deny-std-leaving  leaving and merged std requires are errors "
                      "(AURA_STD_LEAVING=deny)");
    std::println(out, "  --typecheck | --auto-fix | --ir    diagnostics, fixes, evaluation");
    std::println(out, "  --query Q | --query-and-fix        queries over that same program");
    std::println(out, "  --evo-explain                 explain an evolution step (AURA_OBS=1)");
    std::println(out, "  --inspect [ir|…], --ir, --jit, --jit-session   compiler views");
    std::println(out, "  --env, --env-json             runtime environment report");
    std::println(out,
                 "  --freeze, --emit-binary, --emit-c, --doctor, --cache, --cache-open, --write   "
                 "artifacts");
    std::println(out, "  --serve, --serve-async, --health-server, --strategy, --hot-swap  "
                      "services");
    std::println(out, "");
    std::println(out, "Programs are read from stdin when no file/-e is given.");
    std::println(out, "A program file stops at its first top-level error (rc=1);");
    std::println(out, "  --keep-going (or AURA_KEEP_GOING=1) runs the remaining forms too.");
    std::println(out, "Fiber backend (file / 'aura run'):");
    std::println(out, "  --fiber-backend scheduler   M:N fibers on a worker pool (Linux epoll)");
    std::println(
        out,
        "  --fiber-backend thread      one OS thread per fiber (default; prod uses scheduler)");
    std::println(out, "  --fiber-threads N           cap live thread-backend fiber threads (0 = "
                      "unlimited)");
    std::println(out, "  Also AURA_FIBER_BACKEND / AURA_FIBER_THREADS.");
    std::println(out, "Capability presets (#4912):");
    std::println(out,
                 "  {} --preset dev file.aura   mutate + read + write (self-evolving "
                 "programs)",
                 prog);
    std::println(out,
                 "  {} --preset ci  file.aura   same as dev (write not yet "
                 "path-scoped)",
                 prog);
    std::println(out, "  {} --preset prod file.aura  the Restricted default", prog);
    std::println(out, "  --grant mutate,write,ffi,exec,network / --deny … adjust it; "
                      "--quiet drops the caps line.");
    std::println(out, "  Also AURA_PRESET=dev or preset = \"dev\" in aura.toml.");
    std::println(out, "Soft experiments (#4575):");
    std::println(out, "  {} soft file.aura              Restricted Mutate on this workspace", prog);
    std::println(out, "  {} soft --allow ffi,write      explicit opt-in; never implied", prog);
    std::println(out, "Denseness / span host env (soft multi-module probes):");
    std::println(out, "  export AURA_BIN=…/build/aura   absolute path (#2772 multi-process)");
    std::println(out, "  export AURA_PATH=…/lib[:extra] module search path");
    std::println(out, "  export AURA_PIPELINE_STRICT=0  allow tree-walker fallback (#2213)");
    std::println(out, "Multi-process: shell children inherit only exported vars.");
    std::println(out, "  Prefer: (shell (string-append (getenv \"AURA_BIN\") \" …\"))");
    std::println(out, "  Or:     (shell (string-append (aura-executable-path) \" …\"))");
    std::println(out, "  (aura seeds AURA_BIN from self when unset — still export in runners)");
    std::println(out, "Serve line protocol (#5158): one request per line on stdin.");
    std::println(out, "  A line whose first non-space is {{ is JSON; any other line is an");
    std::println(out, "  s-expression. --serve and --serve-async both accept:");
    std::println(out, "    {{\"cmd\":\"exec\",\"code\":\"(+ 1 2)\"}}");
    std::println(out, "    {{\"cmd\":\"session\",\"action\":\"list\"}}");
    std::println(out, "    {{\"cmd\":\"session\",\"action\":\"create\",\"name\":\"s\"}}");
    std::println(out, "    (+ 1 2)                         plain s-expression");
    std::println(out, "  --serve reply: {{\"status\":\"ok\",\"value\":\"...\"}} or "
                      "{{\"status\":\"error\",\"msg\":\"...\"}}");
    std::println(out, "  --serve-async adds \"session\": "
                      "{{\"session\":\"default\",\"status\":\"ok\",\"value\":\"...\"}}");
    std::println(out, "  list replies status ok, a sessions array, and active. "
                      "docs/embedding.md");
    std::println(out, "  Async-only: session-send, session-recv. Sync-only: session delete.");
    std::println(out, "  Edit loop (#5168): (set-code \"...\") then (eval-current).");
    std::println(out, "    {} --serve --preset dev   grants mutate. The mode may follow", prog);
    std::println(out, "    the options ({} --preset dev --serve is the same command).", prog);
    std::println(out, "    Same walker face as a file run unless AURA_PIPELINE_STRICT");
    std::println(out, "    pins Forbidden or force-soa.");
    std::println(out, "Special modes: --serve, --serve-async, --ir, --jit, --help");
}
// Issue #5334: a top-level for-each / map with an inline callback must not
// run on the tree-walker first. A callback that recurses past the walker's
// 512 C-stack frames aborts after its side effects, and the file face then
// re-runs the failing form on the IR path (every display / set! twice).
// Take the form-by-form face from the start for such programs so the call
// is lowered to IR and the recursion lives on the heap.
static std::string_view toplevel_form_head(std::string_view f) {
    const auto is_ws = [](char c) {
        return c == ::aura::scale::kBits32 || c == 9 || c == 13 || c == 10;
    };
    std::size_t s = 0;
    while (s < f.size() && is_ws(f[s]))
        ++s;
    if (s == f.size() || f[s] != '(')
        return {};
    f.remove_prefix(s + 1);
    std::size_t e = 0;
    while (e < f.size() && !is_ws(f[e]) && f[e] != '(' && f[e] != ')')
        ++e;
    return f.substr(0, e);
}
static bool is_toplevel_hof(std::string_view form) {
    const auto head = toplevel_form_head(form);
    return head == "for-each" || head == "map";
}
static bool oneshot_toplevel_hof(const std::string& all_input) {
    for (const auto& tf : split_top_level_forms_a(all_input)) {
        if (is_toplevel_hof(tf.text))
            return true;
    }
    return false;
}
// force-soa oneshot face. -1 means this process is not in that mode and the
// caller should keep the single cs.eval path. force_face takes the same
// form-by-form route without the env var (Issue #5334).
static int eval_oneshot_force_soa(aura::compiler::CompilerService& cs, const std::string& all_input,
                                  bool stop_first, bool force_face = false,
                                  bool allow_walker = false) {
    {
        const char* strict_env2 = ::aura::config::raw(::aura::config::Key::AURA_PIPELINE_STRICT);
        const std::string_view strict_v2 =
            strict_env2 ? std::string_view(strict_env2) : std::string_view{};
        if (force_face || strict_v2 == "force-soa" || strict_v2 == "force_soa" ||
            strict_v2 == "soa") {
            // Issue #4865: same face as --load force-soa. A value define the
            // IR path cannot lower (fiber:spawn / agent forms) must still run
            // with correct semantics; block-forcing it would silently drop
            // the body instead of executing it.
            // Issue #4892 (string_ref_walk_4320 bench regression): Allow only for value defines
            // (set per form below); everything else keeps ForceSoa so loops
            // stay on the IR instead of the tree-walker.
            aura::ast::ASTArena parse_arena;
            auto parse_alloc = parse_arena.allocator();
            aura::ast::StringPool parse_pool(parse_alloc);
            aura::ast::FlatAST parse_flat(parse_alloc);
            auto pr = aura::parser::parse_to_flat(all_input, parse_flat, parse_pool);
            if (!pr.success || pr.root == aura::ast::NULL_NODE) {
                // Issue #5420: the whole-program face owns parse diagnostics
                // (source caret + \"parse error:\" prefix). Fall through instead
                // of printing the bare splitter message.
                if (allow_walker)
                    return -1;
                std::println(std::cerr, "error: {}", pr.error.empty() ? "parse error" : pr.error);
                return 1;
            }
            std::string last_out;
            bool last_closure = false; // Issue #4908: see below
            bool any_error = false;
            std::vector<std::string> user_macros;
            for (auto& tf : split_top_level_forms_a(all_input)) {
                const std::string& form = tf.text;
                bool uses_user_macro = false;
                for (const auto& m : user_macros) {
                    if (form_mentions_symbol(form, m)) {
                        uses_user_macro = true;
                        break;
                    }
                }
                if (auto mname = user_macro_def_name(form); !mname.empty())
                    user_macros.push_back(std::move(mname));
                const bool value_define = is_value_define_form(form) || uses_user_macro;
                // Issue #4893: a macro / record / syntax definition registers in
                // the evaluator's expander tables, which the IR does not lower.
                // Under ForceSoa the walker escape is blocked and the
                // registration was silently dropped (later forms: `cannot
                // call` / `unbound variable`). Give every definitional form
                // other than a plain procedure define the #4865 Allow face.
                const bool special_define =
                    form_head_is_definitional(form) && !form.starts_with("(define ") &&
                    !form.starts_with("(define\n") && !form.starts_with("(define\t") &&
                    !form.starts_with("(begin");
                aura::compiler::set_tree_walker_fallback_policy(
                    allow_walker || value_define || special_define
                        ? aura::compiler::TreeWalkerFallbackPolicy::Allow
                        : aura::compiler::TreeWalkerFallbackPolicy::ForceSoa);
                // Issue #4892 (string_ref_walk_4320 bench regression): a lone top-level form whose
                // root is a primitive call — `(display ...)`, `(while ...)` —
                // takes the #2213 registered-prim-root walker shortcut on
                // every face, so `(while (< i n) ...)` ran in the tree-walker
                // (the old whole-program eval had a Begin root and never hit
                // it). Evaluate non-define list forms as a one-child Begin so
                // they get the same sequential IR routing as before #4865.
                // Forms that build closures or touch fibers / agents keep the
                // exact #4865 face (their bodies must see live top-level
                // cells; the walker shortcut is what gives them that).
                const bool wrap_begin = !allow_walker && !value_define && !form.empty() &&
                                        form[0] == '(' && !form_head_is_definitional(form) &&
                                        !is_toplevel_hof(form) &&
                                        !form_builds_closure_or_task(form);
                constexpr std::string_view kBeginPrefix = "(begin ";
                auto fr = cs.eval(positioned_form(
                    tf.line, tf.column, wrap_begin ? kBeginPrefix : std::string_view{}, form,
                    wrap_begin ? std::string_view{")"} : std::string_view{}));
                bool loc_absolute = true; // Issue #4908: positioned eval
                // Issue #4896: a Restricted dispatch deny that came back as
                // the form's error VALUE (top-level `(set-car! q 5)`) was
                // dropped here as an ordinary result: no diagnostic, rc=0.
                // The whole-program face raises it; do the same.
                // Issue #4899 follow-up: the same holds for EVERY error value
                // a top-level form returns. The whole-program face turns a
                // statement's error value into a located diagnostic (walker
                // #4465, IR entry #4899); the per-form face only did so for
                // effect-denied, so `(define x (car 5))` (the IR value-define
                // bind returns the cell value) printed nothing and exited 0.
                if (fr && aura::compiler::types::is_error(*fr) &&
                    !aura::compiler::types::is_string(*fr)) {
                    auto msg = cs.evaluator().soft_error_message(*fr);
                    aura::diag::Diagnostic d{cs.evaluator().error_value_kind(*fr), std::move(msg)};
                    // Issue #4909: a refusal without a recorded producer
                    // still gets the form's location (it printed none).
                    // Issue #4916: a producer inside a module keeps its file.
                    // Issue #4908: the positioned eval made a recorded
                    // producer location file-absolute (an earlier define's
                    // body included), so keep it on every face.
                    const auto el = cs.evaluator().error_location(*fr);
                    if (recorded_loc(el))
                        d.location = *el;
                    else {
                        d.location = per_form_error_value_location(form);
                        loc_absolute = false;
                    }
                    fr = std::unexpected(std::move(d));
                }
                if (!fr && wrap_begin) {
                    // Map the location back onto the unwrapped form text.
                    auto& loc = fr.error().location;
                    const std::uint32_t first_col = tf.column + kBeginPrefix.size();
                    if (loc_absolute && loc.file_id == 0 && loc.line == tf.line &&
                        loc.column >= first_col)
                        loc.column -= static_cast<std::uint32_t>(kBeginPrefix.size());
                }
                if (!fr) {
                    // Issue #4460/#4467: a failing top-level form is a located
                    // diagnostic, not the end of the file — the whole-program
                    // face prints it once, keeps running the forms after it,
                    // and exits 1. Keep that contract on the form-by-form
                    // force-soa face too (otherwise "after" is never printed
                    // and later forms' arity diagnostics are lost).
                    // Issue #4875: map the form-relative position back onto
                    // the real file coordinates so the diagnostic points at
                    // the actual line/column (e.g. after a block comment).
                    auto& loc = fr.error().location;
                    if (!loc_absolute && loc.valid() && loc.file_id == 0) {
                        if (loc.line == 1 && loc.column > 0 && tf.column > 1)
                            loc.column += tf.column - 1;
                        loc.line += tf.line - 1;
                    }
                    std::string ctx(static_cast<std::size_t>(tf.line - 1), '\n');
                    ctx.append(static_cast<std::size_t>(tf.column - 1), ' ');
                    ctx += form;
                    std::println(std::cerr, "error: {}", fr.error().format_with_source(ctx));
                    print_module_backtrace(loc, tf.line, tf.column, form); // #4916
                    any_error = true;
                    // Issue #4876: a refused user macro is fatal, as on the
                    // whole-program face. Running on printed a cascade of
                    // `unbound variable: <macro>` / `cannot call` for every
                    // later use of the macro the deny never registered.
                    if (fr.error().message.find("macro-self-evo not granted") != std::string::npos)
                        break;
                    if (stop_first) { // Issue #4909: first error stops a file
                        // The value of the form before the error is not the
                        // program's value: print nothing (the default face).
                        last_out.clear();
                        last_closure = false;
                        break;
                    }
                    continue;
                }
                // Mirror the whole-program face: only the LAST top-level
                // form's value is printed, and a void last form prints
                // nothing (an earlier non-void form must not leak out).
                // Issue #4908: format_value warns "program returned an
                // uncalled function" as it formats a closure, so formatting
                // every form's value warned for an intermediate
                // (eval-current) / lambda value the whole-program face never
                // prints. Defer a top-level closure to the end.
                last_closure = !is_void(*fr) && aura::compiler::types::is_closure(*fr);
                last_out = is_void(*fr) || last_closure ? std::string{} : fmt_val(*fr, cs);
                if (value_define || special_define)
                    cs.sync_soft_export_cells_for_ir();
            }
            if (last_closure) {
                std::println(std::cerr, "⚠ program returned an uncalled function");
                last_out = "#<procedure>";
            }
            if (!last_out.empty())
                std::println("{}", last_out);
            return (any_error || aura_displayed_error_count() > 0) ? 1 : 0;
        }
    }
    return -1;
}
static int fold_oneshot_capabilities(OneshotLaunch& out, std::string& all_input,
                                     bool source_from_argv, bool from_file_a, bool keep_going,
                                     bool& soft_launch, std::uint16_t& soft_extra,
                                     std::string& preset_a, bool quiet_a, bool grant_seen_a,
                                     std::uint16_t deny_bits, bool deny_mutate_a, bool preset_bad_a,
                                     bool soft_allow_bad, const std::string& soft_allow_bad_tok,
                                     std::vector<std::string>& write_dirs, bool& write_unscoped,
                                     std::vector<std::string>& read_dirs, bool& read_unscoped,
                                     std::string& entry_path_a, std::string& soft_allow_list,
                                     bool rebind_grant, bool broad_grant_a) {
    const bool stop_first = from_file_a && !keep_going;
    if (preset_bad_a) {
        std::println(std::cerr, "error: unknown --preset '{}'", preset_a);
        std::println(std::cerr, "hint: --preset dev | ci | prod");
        out.status = 1;
        return 1;
    }
    if (soft_allow_bad) {
        std::println(std::cerr, "error: unknown capability token '{}'", soft_allow_bad_tok);
        if (soft_allow_bad_tok == "tenant-admin" || soft_allow_bad_tok == "syscall")
            std::println(std::cerr,
                         "hint: {} is never granted from the command line (it stays a "
                         "host-side grant; #4912)",
                         soft_allow_bad_tok);
        else
            std::println(std::cerr,
                         "hint: mutate, mutate:rebind, read, write, ffi, exec|shell, network|net");
        std::println(std::cerr, "hint: 'aura --help' for usage");
        out.status = 1;
        return 1;
    }
    // Issue #4912: resolve the preset (flag > AURA_PRESET > ./aura.toml on
    // the trusted project face) and fold it into the soft session.
    // Issue #4911: the REPL is a development face, so it defaults to dev
    // (:reload needs mutate). Issue #5501: it no longer imports the preset
    // of a FILE argument's directory.
    if (preset_a.empty()) {
        if (const char* ev = ::aura::config::raw(::aura::config::Key::AURA_PRESET); ev && *ev)
            preset_a = ev;
        else
            preset_a = read_toml_preset(entry_path_a);
        if (preset_a.empty() && g_repl)
            preset_a = "dev";
        if (!preset_a.empty() && preset_a != "dev" && preset_a != "ci" && preset_a != "prod") {
            std::println(std::cerr, "error: unknown preset '{}' (AURA_PRESET / aura.toml)",
                         preset_a);
            std::println(std::cerr, "hint: dev | ci | prod");
            out.status = 1;
            return 1;
        }
    }
    // Issue #6241: AURA_SANDBOX=off is a dev-only hatch. Production and the
    // default Restricted face ignore it and re-arm production checks.
    {
        const char* sandbox_env = ::aura::config::raw(::aura::config::Key::AURA_SANDBOX);
        const bool env_off = sandbox_env && *sandbox_env && std::string_view(sandbox_env) == "off";
        if (env_off && (preset_a.empty() || preset_a == "prod")) {
            if (!quiet_a)
                std::println(std::cerr,
                             "aura: ignoring AURA_SANDBOX=off; sandbox checks remain enabled "
                             "(preset={}, sandbox=restricted)",
                             preset_a.empty() ? "default" : preset_a);
            aura::compiler::security::apply_production_security_defaults(
                /*ignore_sandbox_off=*/true);
        }
    }
    // Issue #5885 / #5904: prod rejects write / mutate / exec. mutate:rebind,
    // network|net, and ffi are the grants that stay closed around them.
    if (preset_a == "prod") {
        ::aura::memory::set_prod_preset_active(true);
        // Issue #6242: prod uses FailOnStale for macro-introduced stable refs.
        aura::core::provenance::g_provenance_tracker().set_policy(
            aura::core::provenance::AutoRefreshPolicy::FailOnStale);
    }
    if (preset_a == "prod" && broad_grant_a) {
        std::println(std::cerr, "error: --preset prod takes no --grant (it is the Restricted "
                                "default)");
        std::println(std::cerr, "hint: prod accepts only mutate:rebind, network|net, and ffi");
        out.status = 1;
        return 1;
    }
    const bool soft_explicit = soft_launch;
    if (preset_a == "dev" || preset_a == "ci") {
        soft_launch = true;
        soft_extra = static_cast<std::uint16_t>(
            soft_extra | static_cast<std::uint16_t>(aura::core::capability::Effect::Write));
    }
    // Issue #4912: ci = host paths read-only, Write only under the project's
    // out directory (aura.toml `out`, default out/; `aura run` runs from the
    // project root). dev / a bare `--grant write` keep Write on every path.
    if (preset_a == "ci") {
        // Issue #5501: `out` comes from the same trusted aura.toml that
        // supplied the preset (aura run), and must stay under the project.
        auto out_dir = g_trust_project ? read_toml_key("aura.toml", "out") : std::string{};
        if (!out_dir.empty() && !trusted_out_dir(out_dir)) {
            std::println(std::cerr,
                         "error: aura.toml out = \"{}\" must be a relative path inside the "
                         "project (no absolute path, no '..')",
                         out_dir);
            out.status = 1;
            return 1;
        }
        write_dirs.push_back(out_dir.empty() ? std::string("out") : out_dir);
    }
    if (preset_a == "dev")
        write_unscoped = true;
    if (!write_unscoped && !write_dirs.empty())
        aura::compiler::security::set_write_scope(write_dirs);
    // Issue #6240: production/default Restricted reads stay under the
    // project root (cwd + entry dir) or AURA_TENANT_FS_ROOT. dev/ci keep
    // local development readability unless an explicit read:DIR/ narrows it.
    {
        const bool prod_like = preset_a != "dev" && preset_a != "ci";
        std::vector<std::string> read_roots = read_dirs;
        if (prod_like && !read_unscoped) {
            read_roots.push_back(".");
            if (!entry_path_a.empty()) {
                const auto parent = std::filesystem::path(entry_path_a).parent_path();
                if (!parent.empty())
                    read_roots.push_back(parent.string());
            }
            if (const char* tenant_root =
                    ::aura::config::raw(::aura::config::Key::AURA_TENANT_FS_ROOT);
                tenant_root && *tenant_root)
                read_roots.push_back(tenant_root);
        }
        if (read_unscoped)
            aura::compiler::security::clear_read_scope();
        else if (!read_roots.empty())
            aura::compiler::security::set_read_scope(read_roots);
        else
            aura::compiler::security::clear_read_scope();
    }
    const std::uint16_t network_ffi_bits = static_cast<std::uint16_t>(
        static_cast<std::uint16_t>(aura::core::capability::Effect::Network) |
        static_cast<std::uint16_t>(aura::core::capability::Effect::Ffi) |
        static_cast<std::uint16_t>(aura::core::capability::Effect::Exec));
    // A lone mutate:rebind must not start the full soft session (#5885).
    // network/ffi outside prod still do: `--grant network,ffi` keeps
    // Mutate|Read|Network|Ffi.
    if (preset_a != "prod" && (broad_grant_a || (soft_extra & network_ffi_bits) != 0))
        soft_launch = true;
    soft_extra = static_cast<std::uint16_t>(soft_extra & ~deny_bits);
    if (deny_mutate_a) {
        soft_launch = false;
        rebind_grant = false;
    }
    bool soft_without_mutate = false;
    const std::uint16_t prod_session_bits = static_cast<std::uint16_t>(
        static_cast<std::uint16_t>(aura::core::capability::Effect::Network) |
        static_cast<std::uint16_t>(aura::core::capability::Effect::Ffi) |
        static_cast<std::uint16_t>(aura::core::capability::Effect::Exec));
    if (preset_a == "prod" && !broad_grant_a && (soft_extra & prod_session_bits) != 0) {
        soft_launch = true;
        soft_without_mutate = true;
    }
    if (!soft_launch && !preset_a.empty() && !quiet_a) {
        std::string caps = "read";
        if (rebind_grant)
            caps += ",mutate:rebind";
        if (rebind_grant)
            std::println(std::cerr, "aura: preset={} sandbox=restricted caps={}", preset_a, caps);
        else
            std::println(std::cerr, "aura: preset={} sandbox=restricted caps=read (default)",
                         preset_a);
    }
    out.all_input = std::move(all_input);
    out.source_from_argv = source_from_argv;
    out.stop_first = stop_first;
    out.soft_launch = soft_launch;
    out.soft_explicit = soft_explicit;
    out.soft_extra = soft_extra;
    out.preset_a = std::move(preset_a);
    out.quiet_a = quiet_a;
    out.grant_seen_a = grant_seen_a;
    out.deny_bits = deny_bits;
    out.soft_allow_list = std::move(soft_allow_list);
    out.rebind_grant = rebind_grant;
    out.soft_without_mutate = soft_without_mutate;
    return 0;
}
static OneshotLaunch parse_oneshot_launch(int argc, char** argv) {
    OneshotLaunch out;
    // Issue #2767: collect program source from -e / --eval / file args
    // before falling through to REPL or pipe mode. Leave special flags
    // (--serve, --ir, …) to earlier branches (they return).
    std::string all_input;
    bool source_from_argv = false;
    // Issue #4909: a program file stops at its first uncaught top-level
    // error (one diagnostic, rc=1) instead of running the rest of the file
    // into a cascade of follow-on errors. --keep-going / AURA_KEEP_GOING=1
    // restores the run-every-form contract (#4460/#4467). -e / stdin keep it.
    bool from_file_a = false;
    bool keep_going = [] {
        const char* v = ::aura::config::raw(::aura::config::Key::AURA_KEEP_GOING);
        if (!v)
            return false;
        const std::string_view s(v);
        return s == "1" || s == "true" || s == "yes";
    }();
    // Issue #4575: `aura soft` is the launcher. It is not an env var.
    // `--allow` is recognized only after `soft`. Plain `aura --allow`
    // stays an unknown option.
    bool soft_launch = false;
    std::uint16_t soft_extra = 0;
    std::string soft_allow_list;
    bool soft_allow_bad = false;
    std::string soft_allow_bad_tok;
    // Issue #5885: mutate:rebind is not the Mutate bit. broad_grant is
    // any other --grant token (write, network, the bare mutate, …).
    bool rebind_grant = false;
    bool broad_grant_a = false;
    bool macro_grant_a = false;
    bool deny_macro_a = false;
    // Issue #4912: `write:<dir>/` grants Write under <dir> only; a bare
    // `write` (or the dev preset) is every path and wins over the scope.
    std::vector<std::string> write_dirs;
    bool write_unscoped = false;
    std::vector<std::string> read_dirs;
    bool read_unscoped = false;
    auto take_allow = [&](std::string_view list) {
        using aura::core::capability::Effect;
        std::size_t p = 0;
        while (p < list.size()) {
            while (p < list.size() && (list[p] == ' ' || list[p] == ','))
                ++p;
            if (p >= list.size())
                break;
            auto j = p;
            while (j < list.size() && list[j] != ',')
                ++j;
            auto tok = list.substr(p, j - p);
            while (!tok.empty() && (tok.back() == ' ' || tok.back() == '\t'))
                tok.remove_suffix(1);
            p = j < list.size() ? j + 1 : j;
            if (tok.empty())
                continue;
            if (tok == "mutate") { // Issue #4912: always part of a soft/preset session
                broad_grant_a = true;
                continue;
            }
            if (tok == "mutate:rebind") { // Issue #5885: one primitive, not Effect::Mutate
                rebind_grant = true;
                continue;
            }
            std::uint16_t bit = 0;
            if (tok == "ffi") {
                bit = static_cast<std::uint16_t>(Effect::Ffi);
                aura::compiler::security::add_ffi_scope("*");
            } else if (tok.starts_with("ffi:") && tok.size() > 4) {
                bit = static_cast<std::uint16_t>(Effect::Ffi);
                aura::compiler::security::add_ffi_scope(tok.substr(4));
            } else if (tok == "write") {
                bit = static_cast<std::uint16_t>(Effect::Write);
                write_unscoped = true;
            } else if (tok.starts_with("write:") && tok.size() > 6) {
                bit = static_cast<std::uint16_t>(Effect::Write);
                write_dirs.emplace_back(tok.substr(6));
            } else if (tok == "exec" || tok == "shell") {
                bit = static_cast<std::uint16_t>(Effect::Exec);
                aura::compiler::security::add_exec_scope("*");
            } else if (tok.starts_with("exec:") && tok.size() > 5) {
                bit = static_cast<std::uint16_t>(Effect::Exec);
                aura::compiler::security::add_exec_scope(tok.substr(5));
            } else if (tok.starts_with("shell:") && tok.size() > 6) {
                bit = static_cast<std::uint16_t>(Effect::Exec);
                aura::compiler::security::add_exec_scope(tok.substr(6));
            } else if (tok == "network" || tok == "net") {
                bit = static_cast<std::uint16_t>(Effect::Network);
                aura::compiler::security::add_net_scope("*");
            } else if (tok.starts_with("network:") && tok.size() > 8) {
                bit = static_cast<std::uint16_t>(Effect::Network);
                aura::compiler::security::add_net_scope(tok.substr(8));
            } else if (tok.starts_with("net:") && tok.size() > 4) {
                bit = static_cast<std::uint16_t>(Effect::Network);
                aura::compiler::security::add_net_scope(tok.substr(4));
            } else if (tok == "read") {
                bit = static_cast<std::uint16_t>(Effect::Read);
                read_unscoped = true;
            } else if (tok.starts_with("read:") && tok.size() > 5) {
                bit = static_cast<std::uint16_t>(Effect::Read);
                read_dirs.emplace_back(tok.substr(5));
            } else if (tok == "macro" || tok == "macro-self-evo") {
                // Host-side MacroSelfEvo grant for user macros. Attached to
                // the Soft session after it is minted; prod rejects it below
                // because it is a broad grant.
                macro_grant_a = true;
                broad_grant_a = true;
                continue;
            } else {
                // mutate is the default, not an opt-in. tenant-admin,
                // syscall, and unknown tokens fail closed.
                soft_allow_bad = true;
                soft_allow_bad_tok = std::string(tok);
                return;
            }
            // Issue #5885 / #5904: network|net and ffi are prod grants.
            // Every other extra (write, exec, read) stays broad and prod
            // rejects it.
            if (tok != "network" && tok != "net" && tok != "ffi" &&
                !(tok.starts_with("read:") && tok.size() > 5) &&
                !(tok.starts_with("network:") && tok.size() > 8) &&
                !(tok.starts_with("net:") && tok.size() > 4) &&
                !(tok.starts_with("exec:") && tok.size() > 5 &&
                  tok.substr(5).find('*') == std::string_view::npos) &&
                !(tok.starts_with("shell:") && tok.size() > 6 &&
                  tok.substr(6).find('*') == std::string_view::npos) &&
                !(tok.starts_with("ffi:") && tok.size() > 4))
                broad_grant_a = true;
            soft_extra = static_cast<std::uint16_t>(soft_extra | bit);
            if (!soft_allow_list.empty())
                soft_allow_list.push_back(',');
            soft_allow_list.append(tok);
        }
    };
    // Issue #4912: capability presets. `--preset dev|ci|prod` (or
    // AURA_PRESET, or `preset = "..."` in ./aura.toml) picks the session;
    // `--grant` / `--deny` adjust it; `--quiet` drops the caps banner.
    std::string preset_a;
    bool preset_bad_a = false;
    bool quiet_a = false;
    bool strict_types = false;
    bool grant_seen_a = false;
    bool deny_mutate_a = false;
    std::uint16_t deny_bits = 0;
    std::string entry_path_a;
    // Issue #5919: `--fiber-backend=scheduler|thread|auto` selects the
    // file/`aura run` fiber backend; `--fiber-threads=N` caps the thread
    // fallback (AURA_FIBER_THREADS is the env form).
    bool fiber_backend_seen = false;
    bool fiber_backend_auto = false;
    bool fiber_backend_env_seen = false;
    bool fiber_backend_env_auto = false;
    bool fiber_threads_seen = false;
    auto take_deny = [&](std::string_view list) {
        using aura::core::capability::Effect;
        std::size_t p = 0;
        while (p < list.size()) {
            auto j = list.find(',', p);
            if (j == std::string_view::npos)
                j = list.size();
            auto tok = list.substr(p, j - p);
            p = j + 1;
            while (!tok.empty() && tok.front() == ' ')
                tok.remove_prefix(1);
            while (!tok.empty() && tok.back() == ' ')
                tok.remove_suffix(1);
            if (tok.empty())
                continue;
            if (tok == "mutate")
                deny_mutate_a = true;
            else if (tok == "ffi")
                deny_bits |= static_cast<std::uint16_t>(Effect::Ffi);
            else if (tok == "write")
                deny_bits |= static_cast<std::uint16_t>(Effect::Write);
            else if (tok == "exec" || tok == "shell")
                deny_bits |= static_cast<std::uint16_t>(Effect::Exec);
            else if (tok == "network" || tok == "net")
                deny_bits |= static_cast<std::uint16_t>(Effect::Network);
            else if (tok == "macro" || tok == "macro-self-evo")
                deny_macro_a = true;
            else {
                soft_allow_bad = true;
                soft_allow_bad_tok = std::string(tok);
                return;
            }
        }
    };
    auto flag_value_a = [&](int& i, std::string_view a, std::string_view name,
                            std::string_view& out) -> bool {
        if (a == name) {
            if (i + 1 >= argc)
                return false;
            out = argv[++i];
            return true;
        }
        out = a.substr(name.size() + 1);
        return true;
    };
    if (argc > 1) {
        for (int i = 1; i < argc; ++i) {
            std::string_view a(argv[i]);
            if (a == "--error-format" || a.starts_with("--error-format=")) {
                std::string_view v;
                if (flag_value_a(i, a, "--error-format", v))
                    g_diag_json = (v == "json");
                continue;
            }
            if (a == "--quiet") { // Issue #4912
                quiet_a = true;
                continue;
            }
            if (a == "--strict-types") { // Issue #5943
                strict_types = true;
                continue;
            }
            if (a == "--preset" || a.starts_with("--preset=")) { // Issue #4912
                std::string_view v;
                if (!flag_value_a(i, a, "--preset", v) ||
                    (v != "dev" && v != "ci" && v != "prod")) {
                    preset_bad_a = true;
                    preset_a = std::string(v);
                    break;
                }
                preset_a = std::string(v);
                continue;
            }
            if (a == "--grant" || a.starts_with("--grant=")) { // Issue #4912
                std::string_view v;
                if (!flag_value_a(i, a, "--grant", v)) {
                    soft_allow_bad = true;
                    soft_allow_bad_tok = "--grant";
                    break;
                }
                grant_seen_a = true;
                take_allow(v);
                if (soft_allow_bad)
                    break;
                continue;
            }
            if (a == "--deny" || a.starts_with("--deny=")) { // Issue #4912
                std::string_view v;
                if (!flag_value_a(i, a, "--deny", v)) {
                    soft_allow_bad = true;
                    soft_allow_bad_tok = "--deny";
                    break;
                }
                take_deny(v);
                if (soft_allow_bad)
                    break;
                continue;
            }
            if (a == "-h" || a == "--help" || a == "--help-all") {
                print_denseness_usage(argv[0], std::cout);
                out.status = 0;
                return out;
            }
            if (a == "-e" || a == "--eval") {
                if (i + 1 >= argc) {
                    std::println(std::cerr, "error: {} requires an expression argument", a);
                    std::println(std::cerr, "hint: 'aura --help' for usage");
                    out.status = 1;
                    return out;
                }
                if (!all_input.empty())
                    all_input += '\n';
                all_input += argv[++i];
                source_from_argv = true;
                continue;
            }
            // Already consumed in the pre-parse loop (sets g_use_arena=false).
            if (a == "--no-arena")
                continue;
            // Issue #5742: --heap-max SIZE is the CLI face of AURA_HEAP_MAX;
            // the budget is read lazily by the first allocation, so setenv here
            // is early enough for the one-shot run.
            if (a == "--heap-max" || a.starts_with("--heap-max=")) {
                std::string_view size;
                if (a.starts_with("--heap-max=")) {
                    size = a.substr(std::string_view("--heap-max=").size());
                } else if (i + 1 < argc) {
                    size = argv[++i];
                }
                if (size.empty()) {
                    std::println(std::cerr, "error: --heap-max requires a size (e.g. 2G)");
                    std::println(std::cerr, "hint: 'aura --help' for usage");
                    out.status = 2;
                    return out;
                }
                // Use the config override (not setenv): the typed snapshot may
                // already be built by the time option parsing runs, and the
                // override reloads it so the budget sees the CLI value.
                ::aura::config::set_override(::aura::config::Key::AURA_HEAP_MAX, size);
                continue;
            }
            if (a == "--keep-going") { // Issue #4909
                keep_going = true;
                continue;
            }
            if (a == "--fiber-backend" || a.starts_with("--fiber-backend=")) {
                std::string_view v;
                if (!flag_value_a(i, a, "--fiber-backend", v)) {
                    std::println(std::cerr, "error: --fiber-backend requires a value");
                    std::println(std::cerr, "hint: --fiber-backend scheduler | thread | auto");
                    out.status = 2;
                    return out;
                }
                if (v == "scheduler") {
                    out.fiber_backend_scheduler = true;
                    fiber_backend_auto = false;
                } else if (v == "thread") {
                    out.fiber_backend_scheduler = false;
                    fiber_backend_auto = false;
                } else if (v == "auto") {
                    out.fiber_backend_scheduler = false;
                    fiber_backend_auto = true;
                } else {
                    std::println(std::cerr, "error: unknown --fiber-backend '{}'", v);
                    std::println(std::cerr, "hint: --fiber-backend scheduler | thread | auto");
                    out.status = 2;
                    return out;
                }
                fiber_backend_seen = true;
                continue;
            }
            if (a == "--fiber-threads" || a.starts_with("--fiber-threads=")) {
                std::string_view v;
                if (!flag_value_a(i, a, "--fiber-threads", v)) {
                    std::println(std::cerr, "error: --fiber-threads requires a count");
                    std::println(std::cerr, "hint: --fiber-threads N (0 = unlimited)");
                    out.status = 2;
                    return out;
                }
                int n = 0;
                bool ok = !v.empty();
                for (const char c : v) {
                    if (c < '0' || c > '9' || n > ::aura::scale::kOneMillion) {
                        ok = false;
                        break;
                    }
                    n = n * 10 + (c - '0');
                }
                if (!ok) {
                    std::println(std::cerr,
                                 "error: --fiber-threads expects a non-negative "
                                 "integer, got '{}'",
                                 v);
                    out.status = 2;
                    return out;
                }
                out.fiber_threads = n;
                fiber_threads_seen = true;
                continue;
            }
            if (a == "--deny-std-leaving") { // Issue #5814
                cli_migrate_std::deny_std_leaving();
                continue;
            }
            // Health / worker flags may appear before denseness source args.
            if (a == "--worker-threads") {
                if (i + 1 < argc)
                    ++i; // skip value
                continue;
            }
            if (a.starts_with("--worker-threads="))
                continue;
            // #5063: --load is a normal option. The dedicated path handles
            // `aura --load FILE` (argv[1]). Flags before it used to make the
            // oneshot parser call --load unknown.
            if (a == "--load") {
                if (i + 1 >= argc) {
                    std::println(std::cerr, "error: --load requires a file argument");
                    std::println(std::cerr, "hint: 'aura --help' for usage");
                    out.status = 1;
                    return out;
                }
                ++i;
                a = argv[i];
                // Fall through to the bare-path reader below.
            } else if (a == "--health-port") {
                if (i + 1 < argc)
                    ++i;
                continue;
            }
            if (a.starts_with("--health-port="))
                continue;
            // Issue #4575: first bare arg `soft` is the subcommand.
            // `aura ./soft` remains a file. `--allow` is only valid here.
            if (a == "soft" && i == 1 && !soft_launch) {
                soft_launch = true;
                continue;
            }
            if (soft_launch && (a == "--allow" || a.starts_with("--allow="))) {
                std::string_view list;
                if (a == "--allow") {
                    if (i + 1 >= argc) {
                        soft_allow_bad = true;
                        soft_allow_bad_tok = "--allow";
                        break;
                    }
                    list = argv[++i];
                } else {
                    list = a.substr(std::string_view("--allow=").size());
                }
                take_allow(list);
                if (soft_allow_bad)
                    break;
                continue;
            }
            if (!a.empty() && a[0] == '-') {
                std::println(std::cerr, "error: unknown option '{}'", a);
                std::println(std::cerr, "hint: 'aura --help' for usage");
                // Issue #5240: usage errors use the one-shot exit table (2).
                out.status = 2;
                return out;
            }
            // Bare path: read file contents (denseness sugar for `./aura < file`).
            std::ifstream f(argv[i]);
            if (!f) {
                std::println(std::cerr, "error: cannot open program file '{}'", argv[i]);
                std::println(std::cerr, "hint: programs default to stdin — try: aura < {}",
                             argv[i]);
                std::println(std::cerr, "hint: 'aura --help' for usage");
                // Issue #5240: unreadable program path is a usage error (2).
                out.status = 2;
                return out;
            }
            if (!all_input.empty())
                all_input += '\n';
            std::string file_text((std::istreambuf_iterator<char>(f)),
                                  std::istreambuf_iterator<char>());
            // Issue #4916: exactly one program file is the entry file.
            if (!source_from_argv) {
                register_entry_file(argv[i], file_text);
                entry_path_a = argv[i];
            } else
                aura::diag::set_entry_source_file(0);
            all_input += file_text;
            source_from_argv = true;
            from_file_a = true;
        }
    }
    // Issue #5919: AURA_FIBER_THREADS is the env spelling of the thread cap;
    // an explicit flag wins. AURA_FIBER_BACKEND selects the backend.
    if (!fiber_threads_seen) {
        if (const char* ev = std::getenv("AURA_FIBER_THREADS"); ev && *ev) {
            char* end = nullptr;
            const long n = std::strtol(ev, &end, 10);
            if (end != ev && n >= 0 && n <= ::aura::scale::kOneMillion)
                out.fiber_threads = static_cast<int>(n);
        }
    }
    if (!fiber_backend_seen) {
        if (const char* ev = std::getenv("AURA_FIBER_BACKEND"); ev && *ev) {
            const std::string_view sv(ev);
            fiber_backend_env_seen = true;
            if (sv == "scheduler") {
                out.fiber_backend_scheduler = true;
            } else if (sv == "thread") {
                out.fiber_backend_scheduler = false;
            } else if (sv == "auto") {
                out.fiber_backend_scheduler = false;
                fiber_backend_env_auto = true;
            }
        }
    }
    if (fold_oneshot_capabilities(
            out, all_input, source_from_argv, from_file_a, keep_going, soft_launch, soft_extra,
            preset_a, quiet_a, grant_seen_a, deny_bits, deny_mutate_a, preset_bad_a, soft_allow_bad,
            soft_allow_bad_tok, write_dirs, write_unscoped, read_dirs, read_unscoped, entry_path_a,
            soft_allow_list, rebind_grant, broad_grant_a) != 0)
        return out;
    // dev / ci (and `--grant macro`) host-grant MacroSelfEvo; prod and the
    // default Restricted face never do, and `--deny macro` removes it.
    out.macro_grant = !deny_macro_a && out.preset_a != "prod" &&
                      (macro_grant_a || out.preset_a == "dev" || out.preset_a == "ci");
    // Issue #6017: service preset (`--preset prod`) defaults to the bounded
    // scheduler M:N backend so `std/webhook` / `std/websocket` connection
    // fibers do not become one OS thread each. Explicit --fiber-backend or
    // AURA_FIBER_BACKEND (including thread) still wins.
#if AURA_HAVE_EPOLL
    if (!g_repl && out.preset_a == "prod" &&
        (fiber_backend_auto || fiber_backend_env_auto ||
         (!fiber_backend_seen && !fiber_backend_env_seen)))
        out.fiber_backend_scheduler = true;
#endif
    out.strict_types = strict_types;
    return out;
}
// Issue #5167: argv[1] is the mode token. The rest is the oneshot launch
// (--preset / --grant / --deny / --quiet), which used to be skipped entirely.
static int run_sync_serve_from_args(int argc, char** argv) {
    std::vector<char*> args;
    args.reserve(static_cast<std::size_t>(argc));
    args.push_back(argv[0]);
    for (int i = 2; i < argc; ++i)
        args.push_back(argv[i]);
    const OneshotLaunch launch = parse_oneshot_launch(static_cast<int>(args.size()), args.data());
    if (launch.status >= 0)
        return launch.status;
    return run_sync_serve(launch);
}
static std::optional<std::vector<std::string>> split_oneshot_forms(const std::string& all_input) {
    // Split into balanced S-expressions by tracking paren balance
    // Also track string literals to avoid counting parens inside strings
    std::vector<std::string> exprs;
    std::string current;
    int depth = 0;
    bool in_string = false;
    // Issue #5199: every unmatched '(' / '['. The diagnostic names the
    // opener, not EOF. "(;" is a real list whose rest-of-line is a comment.
    struct OpenSite {
        std::size_t line = 1;
        std::size_t col = 1;
        bool semi = false;
    };
    std::vector<OpenSite> opens;
    // Issue #5638: line/col ride the single scan. Recounting from byte 0
    // on every '(' / '[' is O(openers × file length).
    std::size_t cur_line = 1;
    std::size_t cur_col = 1;
    std::size_t noted = 0;
    auto sync_to = [&](std::size_t end) {
        if (end > all_input.size())
            end = all_input.size();
        for (std::size_t k = noted; k < end; ++k) {
            if (all_input[k] == '\n') {
                ++cur_line;
                cur_col = 1;
            } else {
                ++cur_col;
            }
        }
        noted = end;
    };
    for (std::size_t i = 0; i < all_input.size(); ++i) {
        sync_to(i);
        auto c = all_input[i];
        if (in_string) {
            current += c;
            if (c == '\\' && i + 1 < all_input.size()) {
                // Skip escaped character
                ++i;
                current += all_input[i];
            } else if (c == '"') {
                in_string = false;
            }
            continue;
        }
        // Issue #4622: a #\x character literal is one atomic token, so a
        // delimiter inside it (#\( #\) #\" #\; #\[ #\]) is not a delimiter
        // here either -- skip the whole literal instead of counting it.
        if (c == '#') {
            const std::size_t lit = character_literal_length(all_input, i);
            if (lit > 0) {
                current.append(all_input, i, lit);
                i += lit - 1;
                continue;
            }
        }
        // Issue #4875: a (nested) #| block comment |# is not code: a ( or "
        // inside it must not move the paren depth. Keep it verbatim inside
        // a form (the reader skips it there); between forms it is just a
        // separator. An unterminated one stays in the chunk so the reader
        // reports it at its own position and nothing after it runs.
        if (c == '#' && i + 1 < all_input.size() && all_input[i + 1] == '|') {
            std::size_t j = i + 2;
            int nest = 1;
            while (j < all_input.size() && nest > 0) {
                if (all_input[j] == '#' && j + 1 < all_input.size() && all_input[j + 1] == '|') {
                    j += 2;
                    ++nest;
                } else if (all_input[j] == '|' && j + 1 < all_input.size() &&
                           all_input[j + 1] == '#') {
                    j += 2;
                    --nest;
                } else {
                    ++j;
                }
            }
            if (nest > 0 && depth == 0) {
                // Between forms: the reader reports it at its own position
                // after the complete prefix ran (#4875 direct contract).
                current.append(all_input, i, std::string::npos);
                break;
            }
            if (nest > 0) {
                // Inside a form: same contract as an unclosed list (#4866),
                // but name the real cause instead of a missing ')'.
                // #5239: the parser owns the diagnostic. cur_line/cur_col is
                // the opener; it is not printed here.
                (void)cur_line;
                (void)cur_col;
                return std::vector<std::string>{all_input};
            }
            if (depth > 0)
                current.append(all_input, i, j - i);
            else
                current += ' ';
            i = j - 1;
            continue;
        }
        if (c == ';') {
            // Line comment: skip to end of line. Issue #5757: inside a form
            // keep the comment text verbatim (the reader skips it). The
            // recovery walk anchors each form by finding its text in the
            // file; a form whose comment text was dropped was not found, so
            // its parse error kept form-relative lines (2:3 for 3:3) and
            // every later form lost its anchor too.
            const std::size_t start = i;
            while (i + 1 < all_input.size() && all_input[i + 1] != '\n') {
                ++i;
            }
            if (depth > 0)
                current.append(all_input, start, i - start + 1);
            continue;
        }
        if (c == '"') {
            current += c;
            in_string = true;
            continue;
        }
        if (c == '(' || c == '[') {
            if (depth == 0 && !current.empty()) {
                // Prefix characters (' ` ,) before ( form a single expression
                // e.g. '(+ 1 2), `(1 ,x 3), ,(+ 1 2)
                bool is_prefix = false;
                for (auto pc : current) {
                    if (pc == '\'' || pc == '`' || pc == ',') {
                        is_prefix = true;
                        break;
                    }
                    if (!std::isspace(static_cast<unsigned char>(pc))) {
                        is_prefix = false;
                        break;
                    }
                }
                if (!is_prefix) {
                    // Start of a new expression while we had non-whitespace leftover?
                    // Push current as complete
                    auto trimmed = current;
                    auto pos = trimmed.find_first_not_of(" \t\r\n");
                    if (pos != std::string::npos) {
                        trimmed = trimmed.substr(pos);
                        auto end = trimmed.find_last_not_of(" \t\r\n");
                        if (end != std::string::npos)
                            trimmed = trimmed.substr(0, end + 1);
                        exprs.push_back(trimmed);
                    }
                    current.clear();
                }
            }
            current += c;
            OpenSite site{cur_line, cur_col, false};
            site.semi = c == '(' && i + 1 < all_input.size() && all_input[i + 1] == ';';
            opens.push_back(site);
            ++depth;
            continue;
        }
        if ((c == ')' || c == ']') && depth == 0) {
            // Issue #3917: extra close at file/form top level is a hard
            // read error. Do not evaluate a already-split prefix — a
            // truncated named-let would run with rewritten control flow
            // (n becomes (1)/(), infinite back-off).
            // #5239: parser is the single source of parse diagnostics.
            (void)cur_line;
            (void)cur_col;
            (void)c;
            return std::vector<std::string>{all_input};
        }
        if ((c == ')' || c == ']') && depth > 0) {
            current += c;
            --depth;
            if (!opens.empty())
                opens.pop_back();
            if (depth == 0) {
                // Complete expression found
                auto trimmed = current;
                auto pos = trimmed.find_first_not_of(" \t\r\n");
                if (pos != std::string::npos) {
                    trimmed = trimmed.substr(pos);
                    auto end = trimmed.find_last_not_of(" \t\r\n");
                    if (end != std::string::npos)
                        trimmed = trimmed.substr(0, end + 1);
                    exprs.push_back(trimmed);
                }
                current.clear();
            }
            continue;
        }
        current += c;
    }
    // If there's leftover text, try it as a complete expression
    if (!current.empty()) {
        auto trimmed = current;
        auto pos = trimmed.find_first_not_of(" \t\r\n");
        if (pos != std::string::npos) {
            trimmed = trimmed.substr(pos);
            auto end = trimmed.find_last_not_of(" \t\r\n");
            if (end != std::string::npos)
                trimmed = trimmed.substr(0, end + 1);
            if (!trimmed.empty() && depth == 0)
                exprs.push_back(trimmed);
            else if (!trimmed.empty()) {
                // Issue #4866: the direct-run path used to warn and then
                // evaluate the complete prefix, exiting 0. Match --load:
                // a missing ')' is a located parse error and no part of
                // the file runs.
                // Issue #5199: name the opener. EOF alone sends people to
                // the last line. "(;" is a real list, not a CL comment.
                OpenSite site;
                if (!opens.empty())
                    site = opens.back();
                else {
                    sync_to(all_input.size());
                    site = OpenSite{cur_line, cur_col, false};
                }
                // #5239: the parser owns this diagnostic (it knows whether the
                // real cause is an unclosed list or an unterminated string,
                // and it carries the file/snippet).
                (void)site;
                return std::vector<std::string>{all_input};
            }
        }
    }
    if (exprs.empty()) {
        // Issue #2767: no balanced S-expression after split.
        std::println(std::cerr, "error: no complete S-expression in program source");
        std::println(std::cerr, "hint: 'aura --help' for usage");
        return std::nullopt;
    }
    return exprs;
}
static void recover_oneshot_eval_error(aura::compiler::CompilerService& cs,
                                       const std::string& all_input,
                                       std::vector<std::string>& exprs, bool stop_first, bool& err,
                                       const aura::diag::Diagnostic& eval_error) {
    // The single pass already ran every form before the failing one
    // (display, set!, set-code). Re-walking those forms repeats side
    // effects and, after set-code, rebuilds closures so later calls
    // throw invalid closure (Issue #4355).
    //
    // Issue #4471: a runtime error inside a procedure is located at
    // that body, which may be an earlier define. Resume after the
    // top-level form that was executing (file_resume_form), not after
    // the form that contains the diagnostic. Print the first diagnostic
    // once against the whole program. Later forms are evaluated alone,
    // so their locations are shifted back onto all_input. A parse
    // failure happens before any form runs, so the historical
    // per-expression walk still covers it (diag:parse-error-*).
    struct FormAnchor {
        std::size_t offset = std::string::npos;
        std::uint32_t line = 1;
        std::uint32_t col = 1;
    };
    std::vector<FormAnchor> anchors(exprs.size());
    {
        std::size_t search = 0;
        for (std::size_t i = 0; i < exprs.size(); ++i) {
            const auto pos = all_input.find(exprs[i], search);
            if (pos == std::string::npos)
                break;
            std::uint32_t ln = 1;
            std::uint32_t cl = 1;
            for (std::size_t k = 0; k < pos; ++k) {
                if (all_input[k] == '\n') {
                    ++ln;
                    cl = 1;
                } else {
                    ++cl;
                }
            }
            anchors[i] = {pos, ln, cl};
            search = pos + exprs[i].size();
        }
    }
    auto offset_of = [&](aura::diag::SourceLocation loc) -> std::size_t {
        if (!loc.valid())
            return 0;
        std::size_t off = 0;
        std::uint32_t line = 1;
        for (std::size_t k = 0; k < all_input.size() && line < loc.line; ++k) {
            if (all_input[k] == '\n')
                ++line;
            off = k + 1;
        }
        if (loc.column > 0)
            off += static_cast<std::size_t>(loc.column - 1);
        if (off > all_input.size())
            off = all_input.size();
        return off;
    };
    const auto& diag = eval_error;
    // Issue #4876: a capability deny during macro expansion is fatal for
    // the program. Print it once and do not resume form-by-form: the
    // unexpanded call would otherwise report a misleading unbound name.
    const bool macro_deny = aura_hygiene_expand_deny_blocks_eval() != 0 ||
                            diag.message.find("macro-self-evo") != std::string::npos;
    if (macro_deny) {
        if (!emit_diag_json(diag, all_input))
            std::println(std::cerr, "error: {}", diag.format_with_source(all_input));
        g_run_exit_code = exit_code_for_kind(diag.kind);
        err = true;
    }
    const bool parse_fail = diag.kind == aura::diag::ErrorKind::ParseError ||
                            diag.kind == aura::diag::ErrorKind::UnexpectedToken ||
                            diag.kind == aura::diag::ErrorKind::UnterminatedSExpr;
    std::size_t resume_at = 0;
    bool file_resume = false;
    // Issue #4909: a runtime diagnostic without a location used to
    // fall through to the recovery walk from form 0, so every form
    // before the failure ran TWICE (output printed twice) and the
    // error came out unlocated. The executing top-level form is
    // stamped; when even that is missing, report once and stop.
    // A location inside a required module (file_id != 0) says nothing
    // about which entry form was running, so it cannot pick the resume
    // point either.
    const auto stamped_form = cs.evaluator().file_resume_form();
    const bool entry_loc = diag.location.valid() && diag.location.file_id == 0;
    // Issue #4909: the whole-file eval may run on the tree-walker (a
    // sibling define is not known at gate time), whose C-stack guard
    // stops non-tail recursion at 512 frames. That is a limit of the
    // walker, not of the program: the per-form path runs the same code
    // on the IR (heap frames, AURA_IR_MAX_CALL_DEPTH). This used to be
    // recovered by silently re-running every form (output twice). Now:
    // re-bind the earlier procedure defines (no side effects) on the
    // per-form path and resume AT the failing form, reporting nothing.
    bool walker_depth_resume = false;
    if (!parse_fail && !macro_deny && diag.kind == aura::diag::ErrorKind::InternalError &&
        diag.message.starts_with("recursion depth exceeded") &&
        diag.message.find("fiber=") != std::string::npos && (entry_loc || stamped_form.valid())) {
        const std::size_t err_off = offset_of(stamped_form.valid() ? stamped_form : diag.location);
        std::size_t failing = exprs.size();
        for (std::size_t i = 0; i < exprs.size(); ++i) {
            if (anchors[i].offset == std::string::npos)
                break;
            if (anchors[i].offset <= err_off)
                failing = i;
            else
                break;
        }
        if (failing < exprs.size()) {
            const auto is_proc_define = [](std::string_view f) {
                const auto s = f.find_first_not_of(" \t\r\n");
                if (s == std::string_view::npos)
                    return false;
                f.remove_prefix(s);
                if (f.starts_with("(define ("))
                    return true;
                if (!f.starts_with("(define "))
                    return false;
                f.remove_prefix(8);
                const auto e = f.find_first_of(" \t\r\n()");
                if (e == std::string_view::npos)
                    return false;
                f.remove_prefix(e);
                const auto b = f.find_first_not_of(" \t\r\n");
                return b != std::string_view::npos && f.substr(b).starts_with("(lambda ");
            };
            for (std::size_t i = 0; i < failing; ++i) {
                if (is_proc_define(exprs[i]))
                    (void)cs.eval(exprs[i]);
            }
            resume_at = failing;
            walker_depth_resume = true;
        }
    }
    if (!walker_depth_resume && !parse_fail && !macro_deny && !entry_loc && !stamped_form.valid()) {
        if (!emit_diag_json(diag, all_input))
            std::println(std::cerr, "error: {}", diag.format_with_source(all_input));
        g_run_exit_code = exit_code_for_kind(diag.kind);
        err = true;
        resume_at = exprs.size();
    }
    if (!walker_depth_resume && !parse_fail && !macro_deny && (entry_loc || stamped_form.valid())) {
        auto resume_loc = diag.location;
        const auto stamped = stamped_form;
        if (stamped.valid())
            resume_loc = stamped;
        const std::size_t err_off = offset_of(resume_loc);
        for (std::size_t i = 0; i < exprs.size(); ++i) {
            if (anchors[i].offset == std::string::npos)
                break;
            if (anchors[i].offset <= err_off)
                resume_at = i + 1;
            else
                break;
        }
        auto shown = diag;
        if (!shown.location.valid())
            shown.location = stamped_form; // Issue #4909: never unlocated
        if (!emit_diag_json(shown, all_input))
            std::println(std::cerr, "error: {}", shown.format_with_source(all_input));
        g_run_exit_code = exit_code_for_kind(shown.kind);
        if (resume_at > 0 && resume_at <= exprs.size() &&
            anchors[resume_at - 1].offset != std::string::npos) {
            const auto& a = anchors[resume_at - 1];
            print_module_backtrace(shown.location, a.line, a.col,
                                   std::string_view(all_input).substr(a.offset)); // Issue #4916
        }
        err = true;
        file_resume = true;
        if (stop_first) // Issue #4909: first error stops a file
            resume_at = exprs.size();
    }
    for (std::size_t i = resume_at; !macro_deny && i < exprs.size(); ++i) {
        auto& e = exprs[i];
        auto s = e.find_first_not_of(" \t\r\n");
        if (s == std::string::npos)
            continue;
        e = e.substr(s);
        auto r2 = cs.eval(e);
        if (!r2) {
            // Issue #4875: shift a form-relative location onto all_input
            // for parse errors too (the recovery walk runs after a parse
            // failure), not only for file_resume runtime errors.
            if (anchors[i].offset != std::string::npos && r2.error().location.valid()) {
                auto d = r2.error();
                // Line 1 of a trimmed form is shifted by the form's
                // start column. Later lines keep their own columns.
                // Issue #4916: a module location is already in that
                // file's coordinates.
                if (d.location.file_id == 0) {
                    if (d.location.line == 1 && d.location.column > 0 && anchors[i].col > 0)
                        d.location.column += anchors[i].col - 1;
                    d.location.line += anchors[i].line - 1;
                }
                if (!emit_diag_json(d, all_input))
                    std::println(std::cerr, "error: {}", d.format_with_source(all_input));
                g_run_exit_code = exit_code_for_kind(d.kind);
                print_module_backtrace(d.location, anchors[i].line, anchors[i].col, e);
            } else {
                if (!emit_diag_json(r2.error(), e))
                    std::println(std::cerr, "error: {}", r2.error().format_with_source(e));
                g_run_exit_code = exit_code_for_kind(r2.error().kind);
            }
            err = true;
            if (stop_first) // Issue #4909: first error stops a file
                break;
            // Issue #4875: a reader/parse error means the source at this
            // point could not be read, so later-looking forms are not a
            // trustworthy suffix (a bare '#' must stop the file). Runtime
            // errors keep the #4460/#4467 resume contract.
            const auto kind = r2.error().kind;
            if (kind == aura::diag::ErrorKind::ParseError ||
                kind == aura::diag::ErrorKind::UnexpectedToken ||
                kind == aura::diag::ErrorKind::UnterminatedSExpr)
                break;
        } else if (i + 1 == exprs.size() && !is_void(*r2))
            std::println("{}", fmt_val(*r2, cs));
    }
}
// Issue #5436: the status is a CliExitStatus so that `return rc;` notes it
// while the service is still alive. A fiber body still running when the
// service is destroyed then ends the process with that status instead of
// tearing the evaluator down under it.
static aura::compiler::CliExitStatus run_oneshot_or_file(int argc, char** argv, int num_workers) {
    // ── Normal REPL / pipe / file / -e mode ─────────────────────
    // Issue #2767: denseness span runners (Aether/Hephaestus/Hermes)
    // hit two footguns that look like product bugs:
    //   1. argv / -e printed bare "usage: echo … | ./aura" and exited
    //   2. AURA_PIPELINE_STRICT production default needs =0 for soft denseness
    // Issue #2772: multi-process child via (shell …) needs *exported*
    // AURA_BIN (or rely on process-seed + (aura-executable-path)).
    // Accept file paths and -e EXPR as sugar; keep stdin pipe default.
    // Issue #4131: an ancestor that ignored SIGTERM (daemonized holder,
    // nohup-style batch runner) leaks SIG_IGN into this image — POSIX
    // carries ignored dispositions across execve, so a hung oneshot
    // (pathological list recursion / while spin) then survives the
    // host's timeout SIGTERM and only killpg(SIGKILL) reclaims it.
    // Oneshot faces reset TERM to default here so `aura file.aura`
    // always honors SIGTERM promptly. --serve/--serve-async return from
    // earlier branches and manage their own lifecycle — untouched.
    ::signal(SIGTERM, SIG_DFL);
    // Issue #5049: a bare `aura` on a TTY is the same interactive face as
    // `aura repl` — one soft session, one std prelude, one preset default.
    // Non-TTY stays the oneshot pipe (#2322), so gate on the terminal.
    if (argc == 1 && ::isatty(STDIN_FILENO))
        g_repl = true;
    const OneshotLaunch launch = parse_oneshot_launch(argc, argv);
    if (launch.status >= 0)
        return launch.status;
    // Issue #5919: apply the thread-fiber cap before any form can spawn.
    aura_set_cli_thread_fiber_max(launch.fiber_threads);
    const bool scheduler_backend = launch.fiber_backend_scheduler;
    std::string all_input = std::move(launch.all_input);
    const bool source_from_argv = launch.source_from_argv;
    const bool stop_first = launch.stop_first;
    bool soft_launch = launch.soft_launch;
    const std::uint16_t soft_extra = launch.soft_extra;
    const std::string& preset_a = launch.preset_a;
    const bool quiet_a = launch.quiet_a;
    aura::compiler::CompilerService cs;
    ::aura::boot_timing::mark_evaluator_ready();
    // Issue #4864: the oneshot file / expression face is the SAME script face
    // as --load (#4848), not the production serve pipeline. The pack default
    // (Forbidden) vetoed ordinary forms the IR path cannot express
    // (let-bound closures, named let, set!, do, try, internal defines,
    // hygienic macros), so `aura file.aura` rejected a program that
    // `aura --load file.aura` ran. Take the same permissive walker face
    // --load takes, exactly as --serve-async-bench does (#4844). Operators
    // can still pin a face explicitly via AURA_PIPELINE_STRICT.
    if (const char* strict = ::aura::config::raw(::aura::config::Key::AURA_PIPELINE_STRICT);
        !(strict && *strict))
        aura::compiler::set_tree_walker_fallback_policy(
            aura::compiler::TreeWalkerFallbackPolicy::Allow);
    // Issue #4575: AURA_SANDBOX=off stays the dev hatch and says so once.
    // --serve / --ir / --jit returned above. `aura soft` prints its own
    // refuse line instead of this one.
    if (!soft_launch) {
        if (const char* sb = ::aura::config::raw(::aura::config::Key::AURA_SANDBOX)) {
            const std::string_view sv(sb);
            if ((sv == "off" || sv == "OFF" || sv == "Off") &&
                // Issue #4575 follow-up (asan-verify): the hatch note is for
                // the human at a REPL. Piped runs (CI, case harnesses) merge
                // stderr into the compared output — the banner on cerr fails
                // every text comparison in tests/run-tests.sh (281 cases).
                // Interactive faces keep the note; pipes stay clean.
                // AURA_FORCE_HATCH=1 opts a piped harness back in (the plain-off
                // "warning once" AC pins the once-semantics; default under
                // pipes stays silent for the text-compare contracts).
                (::isatty(::fileno(stderr)) ||
                 ::aura::config::raw(::aura::config::Key::AURA_FORCE_HATCH) != nullptr))
                std::println(std::cerr, "aura: sandbox=off (dev escape hatch)");
        }
    }
    cs.set_session_id("default");
    aura::compiler::CompilerService::register_session("default", &cs);
    // Issue (lyapunov-fact demo 2026-07-28): use Repl for pipe mode too.
    // The previous batch fallback (`buf << std::cin.rdbuf()`) blocked
    // until stdin EOF, which never happens for the demo runner (it
    // sends forms one at a time over a long-running subprocess PIPE
    // and reads stdout incrementally). Repl::run() already uses C
    // stdio fprintf + explicit fflush, so stdout flushes per line in
    // pipe mode (line buffering via setvbuf at main() top). Banner is
    // suppressed in non-TTY mode by Repl itself.
    //
    // Issue #2322: `bool interactive = (argc == 1)` was true for any
    // no-arg invocation, including piped stdin from CI harnesses.
    // Repl's pipe path reads stdin one line at a time via
    // `std::getline`, which silently breaks multi-line expressions
    // like `(define (loop n acc) ...body on next line...)` — only the
    // first line is fed to the parser, the rest are parsed as
    // separate (incomplete) S-expressions, and the failure cascades
    // into "unbound variable" errors on subsequent lines + REPL
    // swallowing eval failures (returns 0 instead of 1).
    //
    // Fix: only enter Repl when stdin is actually a TTY. When stdin
    // is piped, fall through to the pipe-mode handler below, which
    // reads the entire input, splits balanced S-expressions via paren
    // depth tracking, evaluates each, and returns 1 on the first eval
    // failure (line 2817). This restores correct behavior for
    //   - issue_135_define_loop_n_acc (expected '5150')
    //   - issue_135_define_sum_0_define (expected '210')
    //   - err_unbound × 4 (expected exit 1)
    // while preserving interactive TTY behavior unchanged.
    // Issue #2767: never enter interactive REPL when -e / file supplied.
    bool interactive = (argc == 1) && ::isatty(STDIN_FILENO) && !source_from_argv;
    if ((interactive || g_repl) && scheduler_backend) {
        std::println(std::cerr, "error: --fiber-backend=scheduler runs a file or -e program, "
                                "not an interactive REPL");
        std::println(std::cerr, "hint: --fiber-backend thread for the REPL");
        return 2;
    }
    if (interactive || g_repl) {
        // Issue #4911: `aura repl` honours the preset / grants like a file run.
        if (g_repl)
            arm_rebind_grant_a(launch);
        if (g_repl && soft_launch && cs.evaluator().effect_sandbox_mode() != 0) {
            const auto st =
                cs.evaluator().enter_soft_session(soft_extra, !launch.soft_without_mutate);
            if (st.active && launch.macro_grant)
                (void)aura::core::capability::g_capability_registry()
                    .attach_host_macro_self_evo_to_soft_session(st.tenant);
            if (!quiet_a) {
                const char* caps = "refused";
                if (st.active)
                    caps = launch.soft_without_mutate ? "read" : "mutate,read";
                std::println(std::cerr, "aura: repl preset={} soft auto-grant: {}",
                             preset_a.empty() ? "custom" : preset_a, caps);
            }
        }
        aura::Repl repl(cs);
        if (g_repl) {
            // Interactive input can name any std binding (assq, string-join,
            // …), so load the full prelude a file run would load lazily.
            if (auto pre = cs.eval("(require \"std/list\" all:)(require \"std/string\" all:)"
                                   "(require \"std/hash\" all:)(require \"std/math\" all:)");
                !pre)
                std::println(std::cerr, "aura: repl std prelude failed: {}",
                             pre.error().format_with_source("prelude"));
        }
        if (!g_repl_file.empty())
            repl.load(g_repl_file);
        repl.run();
        return 0;
    }
    // ── Pipe / file / -e mode: read all input, split into S-expressions ──
    // Join all lines to support multi-line expressions. File/-e already
    // filled all_input above (#2767).
    if (!source_from_argv) {
        std::ostringstream buf;
        buf << std::cin.rdbuf();
        all_input = buf.str();
    }
    if (all_input.empty()) {
        // Issue #2767: explicit stdin-only hint (was bare usage only).
        std::println(std::cerr, "error: no program source (stdin empty and no file/-e given)");
        std::println(std::cerr, "hint: 'aura --help' for usage");
        return 2;
    }
    // Issue #4575: mint only once we have a program. Refuse exits before
    // any form runs. The banner is the one stderr line for this launch.
    if (const int soft_rc = apply_oneshot_soft_session(cs, launch); soft_rc != 0)
        return soft_rc;
    ::aura::boot_timing::mark_sandbox_ready();
    // Issue #5894: prod grants mutate:rebind and refuses set-code, so a
    // file / -e / --load program has to enter the rebind workspace here.
    // The install is audited. set-code and mutate:set-body stay denied.
    if (launch.rebind_grant)
        (void)cs.evaluator().adopt_loaded_source_workspace(all_input);
    auto oneshot_forms = split_oneshot_forms(all_input);
    if (!oneshot_forms)
        return 1;
    std::vector<std::string> exprs = std::move(*oneshot_forms);
    bool err = false;
    int forced_status = -1;
    cs.evaluator().set_suppress_import_warnings(true);
    // Soft oneshot std prelude (#4178–#4219): auto-load Soft std list /
    // string / hash / math so bare oneshot (`aura -e` / file / pipe) binds
    // foldr, any/all, string-take/drop/pad/trim/split/replace/case,
    // starts-with?/ends-with?/contains?, make-list, list-tail, last,
    // hash-for-each/fold/empty?/->list, make-hash, even? — matching Soft
    // std semantics. Prefer Soft std auto-load over aura-build soft_*.aura
    // host fills (three-layer: Soft runtime/std, not gold host workarounds).
    {
        std::string prelude = build_lazy_oneshot_std_prelude(all_input);
        if (!prelude.empty()) {
            if (auto pre = cs.eval(prelude); !pre) {
                std::println(std::cerr, "error: Soft oneshot std prelude failed: {}",
                             pre.error().format_with_source(prelude));
                return 1;
            }
            // Issue #4228: Soft TW std/math preds must resolve via TopCellLoad
            // for native filter/map (IR MakeClosure stubs return empty).
            cs.sync_soft_export_cells_for_ir();
        }
    }
    // Issue #5198: suppress import warnings only for the auto-loaded Soft
    // prelude. The user's own require forms must still report overwrite
    // warnings (and exit 0) as the public contract says.
    cs.evaluator().set_suppress_import_warnings(false);
    // #3918 follow-up (CI cheap/medium red): evaluate the whole program in
    // ONE cs.eval pass, matching the --load entry. Per-expression eval
    // split pipeline state across calls and broke fiber:spawn parameter
    // capture inside defines — issue_135_define_loop_n_acc printed 0 from
    // stdin while the same source via --load printed 5150.
    // Issue #4460: failed require is a located diagnostic. This loop then
    // prints it once, runs forms after that location, and exits 1.
    cs.set_require_failure_is_diagnostic(true);
    // Issue #4865: force-soa lowers every top-level form before any of them
    // runs, so a fiber/agent body captures a stale copy of a top-level value
    // cell (set! / hash-set! / channel:send lost). Evaluate form by form under
    // force-soa, exactly as --load does, so each define publishes its live
    // cell before a later form's closure is lowered.
    // Issue #5420: the form-by-form face is not just a force-soa escape.
    // It is what lets a top-level define publish its IR closure before a
    // later form calls it. The old whole-program path evaluated the Begin
    // on the tree walker, which overwrote the cached IR bindings and left
    // every file / -e / load hot loop at ir-calls=0.
    // Issue #5420 regression: the form-by-form IR publication can bind a
    // closure whose MakeClosure func id no longer matches the define when
    // the file has several defines (4356 read-line/fiber, evolve-moo).
    // Keep the pre-#5420 whole-program face; the IR cache still fills, but
    // env bindings stay on the tree walker.
    // Issue #5943: --strict-types runs the static gate before any top-level
    // form executes. A type error prints the diagnostics and exits 4
    // (static bucket); the runtime boundary contracts then default on.
    if (launch.strict_types) {
        cs.evaluator().set_strict_runtime_types(true);
        auto tc = cs.typecheck_full(all_input);
        if (tc.has_errors) {
            std::print("{}", tc.output);
            return 4;
        }
    }
    auto eval_program = [&]() {
        ::aura::boot_timing::mark_entry_eval_start();
        struct EntryEvalEndGuard {
            aura::compiler::CompilerService* service;
            ~EntryEvalEndGuard() noexcept {
                ::aura::boot_timing::mark_entry_eval_end();
                if (service != nullptr)
                    service->evaluator().end_startup_phase();
                else
                    ::aura::core::end_startup_phase();
            }
        } entry_eval_end_guard{&cs};
        if (const int forced =
                eval_oneshot_force_soa(cs, all_input, stop_first, oneshot_toplevel_hof(all_input));
            forced >= 0) {
            forced_status = forced;
            return;
        }
        if (auto r = cs.eval(all_input)) {
            if (!is_void(*r))
                std::println("{}", fmt_val(*r, cs));
        } else {
            recover_oneshot_eval_error(cs, all_input, exprs, stop_first, err, r.error());
        }
    };
    // Issue #6107: the startup phase covers evaluator/stdio/module bootstrap;
    // steady-state program/fiber execution must resume normal GC scheduling.
    cs.evaluator().end_startup_phase();
    // Issue #5919: `--fiber-backend=scheduler` (or AURA_FIBER_BACKEND)
    // evaluates the script as one scheduler fiber, so fiber:spawn builds an
    // M:N fiber instead of one OS thread per body. The main thread runs the
    // scheduler's IO loop; background service fibers (http / websocket
    // accept loops) stay runnable until the script itself returns.
    if (scheduler_backend) {
#if AURA_HAVE_EPOLL
        int worker_count = num_workers;
        // Match the Soft serve faces: a shared Evaluator without production
        // ABI is single-worker unless the operator opts in.
        if (worker_count == 0 && !aura::serve::production_abi_selfcheck_required())
            worker_count = 1;
        std::optional<aura::serve::Scheduler> sched;
        sched.emplace(worker_count);
        // Issue #4048/#5919: the Soft shared Evaluator is not safe across
        // workers (parent/child affinity and the body mutex only cover the
        // one-worker denseness); the production ABI opts into multi-worker.
        // Pin script spawns for Soft, exactly like --serve-async/#4877.
        const bool pin_script_spawns = !aura::serve::production_abi_selfcheck_required();
        aura::serve::install_script_scheduler_bridges(*sched, pin_script_spawns);
        auto* root = sched->spawn([&]() {
            // A body that unwinds must still stop the IO loop; otherwise
            // sched->run() waits forever for a program that is gone.
            struct StopSchedulerOnExit {
                aura::serve::Scheduler* sched;
                ~StopSchedulerOnExit() { sched->stop(); }
            } stop_guard{sched.operator->()};
            aura::messaging::g_current_compiler_service = &cs;
            if (auto* fiber = aura::serve::g_current_fiber)
                cs.set_wake_eventfd(fiber->eventfd());
            // Issue #5140: this fiber body is the file face's top-level
            // program, so it arms the same located-diagnostic root --load
            // uses.
            cs.set_file_diag_in_fiber_body(true);
            eval_program();
        });
        if (root == nullptr) {
            aura::serve::uninstall_script_scheduler_bridges();
            std::println(std::cerr, "error: --fiber-backend=scheduler could not spawn the "
                                    "program fiber");
            return 1;
        }
        sched->run();
        aura::serve::uninstall_script_scheduler_bridges();
#else
        std::println(std::cerr, "aura: --fiber-backend=scheduler needs epoll (Linux); "
                                "this build uses the thread backend");
        return 2;
#endif
    } else {
        // Issue #4356: hold the thread-fiber body mutex for this oneshot
        // eval. read-line, read-byte, and fiber:join drop it while they
        // block, then take it back before touching the Evaluator. Destroyed
        // before ~cs drains still-running workers (they need the mutex to
        // finish).
        aura::messaging::CliMainEvalBodyLock cli_body_lock;
        eval_program();
    }
    if (forced_status >= 0)
        return forced_status;
    // Clear messaging bridge to prevent dangling pointer access during
    // static destruction (the CompilerService captures 'this' in lambdas
    // and is about to go out of scope).
    aura::messaging::g_current_compiler_service = nullptr;
    aura::messaging::g_messaging_bridge.send = nullptr;
    aura::messaging::g_messaging_bridge.recv = nullptr;
    aura::messaging::g_messaging_bridge.my_id = nullptr;
    aura::messaging::g_mailbox_read = nullptr;
    aura::messaging::g_mailbox_last_sender = nullptr;
    aura::messaging::g_mailbox_count = nullptr;
    aura::messaging::g_session_id = nullptr;
    aura::messaging::g_session_exists = nullptr;
    aura::messaging::g_reset_arena = nullptr;
    aura::messaging::g_http_post_async = nullptr;
    aura::messaging::g_fiber_spawn = {}; // std::function
    aura::messaging::g_fiber_yield = nullptr;
    aura::messaging::g_fiber_block = nullptr;
    aura::messaging::g_session_create = nullptr;
    // Issue #4497: an error consumed by display/write also fails the run.
    if (err)
        return g_run_exit_code;
    if (aura_displayed_error_count() > 0) {
        // Issue #5241: the display path records the structured kind, so a
        // denial keeps the #5240 static bucket instead of collapsing to 1.
        const auto k = aura_displayed_error_kind();
        if (k != ::aura::scale::kMaskFF)
            return exit_code_for_kind(static_cast<aura::diag::ErrorKind>(k));
        return 1;
    }
    return 0;
}
static int run_cli_health_server(int argc, char** argv, int health_port) {
    const int port = (argc > 2) ? std::atoi(argv[2]) : (health_port > 0 ? health_port : 8080);
    if (port <= 0) {
        std::println(std::cerr, "usage: aura --health-server [PORT]");
        return 1;
    }
    if (health_port <= 0) {
        static std::atomic<bool> health_ready{true};
        aura::serve::http::HealthConfig cfg;
        cfg.ready = &health_ready;
        cfg.metrics_prometheus = [] { return aura::serve::prometheus_scheduler_metrics(); };
        cfg.runtime_resolved = [] { return aura::serve::http::runtime_c_resolved(); };
        aura::serve::http::start_health_server(port, cfg);
    }
    std::println(std::cout, "aura health server listening on :{}", port);
    for (;;)
        ::pause();
}
static int run_cli_serve_async(int num_workers) {
#if AURA_HAVE_EPOLL
    // Issue #4048: Soft Ready auto (num_workers==0) defaults to 1 worker.
    // Soft shared Evaluator denseness is unsafe across workers even with
    // affinity pins (parent may still run on the pre-pin worker until the
    // first join yield). Explicit --worker-threads=N keeps multi-worker;
    // denseness then relies on affinity inherit + body mutex (#4048).
    if (num_workers == 0 && !aura::serve::production_abi_selfcheck_required())
        num_workers = 1;
    aura::serve::run_serve_async(num_workers);
#else
    std::println(std::cerr, "aura: --serve-async not supported on macOS (requires epoll)");
#endif
    return 0;
}
static int run_cli_concurrent_metrics(int num_workers) {
#if AURA_HAVE_EPOLL
    aura::serve::Scheduler sched(num_workers);
    constexpr int N = 200;
    std::atomic<int> completed{0};
    // Pattern 1: burst of CPU-bound fibers
    for (int i = 0; i < N; ++i) {
        sched.spawn([&completed]() {
            volatile int sum = 0;
            for (int j = 0; j < 50000; ++j)
                sum += j;
            completed.fetch_add(1);
        });
    }
    // Pattern 2: fibers that yield (simulate IO-bound)
    for (int i = 0; i < N; ++i) {
        sched.spawn([&completed]() {
            for (int k = 0; k < 3; ++k) {
                volatile int sum = 0;
                for (int j = 0; j < ::aura::scale::kTenThousand; ++j)
                    sum += j;
                aura::serve::Fiber::yield();
            }
            completed.fetch_add(1);
        });
    }
    sched.run();
    std::println("Completed: {}/{}", completed.load(), N * 2);
    sched.metrics().dump();
#else
    std::println(std::cerr, "aura: --concurrent-metrics not supported on macOS (requires epoll)");
#endif
    return 0;
}
static int run_cli_serve_async_bench(int argc, char** argv, int num_workers) {
#if AURA_HAVE_EPOLL
    // Issue #4877: bench must honor the same Soft auto rule as
    // --serve-async (#4048): one worker for the shared Evaluator. It
    // passed num_workers=0 straight to Scheduler, which auto-sized to
    // hardware_concurrency(), while the Soft Ready banner announced
    // "Auto workers=1" and the shared-Evaluator safety rationale.
    // Explicit --worker-threads=N still opts into multi-worker.
    if (num_workers == 0 && !aura::serve::production_abi_selfcheck_required())
        num_workers = 1;
    std::string file_path = (argc > 2) ? argv[2] : "tests/bench.aura";
    // Issue #4916: same "file:line:col" face as --load (#4856 parity).
    if (std::ifstream bf(file_path); bf)
        register_entry_file(file_path.c_str(), std::string((std::istreambuf_iterator<char>(bf)),
                                                           std::istreambuf_iterator<char>()));
    aura::serve::run_serve_async_bench(file_path, num_workers);
    return aura::serve::serve_async_bench_failed() ? 1 : 0;
#else
    std::println(std::cerr, "aura: --serve-async-bench not supported on macOS (requires epoll)");
#endif
    return 0;
}
// Issue #5171: --fmt/--unparse read a positional as a path, while
// --typecheck/--auto-fix/--ir/--query read it as source text. One rule:
// an existing file is that file; a missing path-shaped token is a read
// error; anything else is source text. No positional still means stdin.
struct CliToolProgram {
    bool from_file = false;
    bool missing = false;
    std::string path;
    std::string text;
};
static bool cli_tool_path_shaped(std::string_view a) {
    if (a.empty())
        return false;
    // A source form is never a missing path, even when it contains a slash.
    const char c = a.front();
    if (c == '(' || c == '#' || c == '"' || c == '\'' || c == '`' || c == ';')
        return false;
    if (a.find('/') != std::string_view::npos)
        return true;
    return a.ends_with(".aura") || a.ends_with(".scm") || a.ends_with(".ss");
}
static CliToolProgram cli_tool_program(const char* arg) {
    CliToolProgram out;
    const std::filesystem::path path(arg);
    std::error_code ec;
    if (std::filesystem::is_regular_file(path, ec) && !ec) {
        std::ifstream in(path, std::ios::binary);
        if (!in) {
            out.missing = true;
            out.path = arg;
            return out;
        }
        out.from_file = true;
        out.path = arg;
        out.text.assign(std::istreambuf_iterator<char>(in), {});
        return out;
    }
    if (cli_tool_path_shaped(arg)) {
        out.missing = true;
        out.path = arg;
        return out;
    }
    out.text = arg;
    return out;
}
static int cli_tool_missing(const CliToolProgram& prog) {
    std::println(std::cerr, "error: cannot read {}", prog.path);
    return 1;
}
// Defined with the other #5170 helpers. --ir needs it to tell a capability
// flag from the program token.
static int cli_leading_option(std::string_view a);
// Issue #5675: an error value at the top level is a failed run, and the
// user needs the same located diagnostic the file face prints instead of
// a bare "<error>".
static void print_top_level_error(aura::compiler::CompilerService& cs,
                                  aura::compiler::types::EvalValue value, std::string_view source) {
    auto& evaluator = cs.evaluator();
    std::string message = evaluator.soft_error_message(value);
    const auto maybe_location = evaluator.error_location(value);
    const aura::diag::SourceLocation location =
        maybe_location ? *maybe_location : aura::diag::SourceLocation{};
    aura::diag::Diagnostic diagnostic{evaluator.error_value_kind(value), std::move(message),
                                      location};
    std::println(std::cerr, "error: {}", diagnostic.format_with_source(source));
}
static int run_cli_ir(int argc, char** argv) {
    aura::compiler::CompilerService cs;
    // #5167: --preset / --grant / --deny mint the same soft session as the
    // file face. The program token does not go through that parser. The
    // oneshot reader treats every bare arg as a file (#5240, exit 2), which
    // rejected inline source (`aura --ir '(+ 1 2)'`) and a missing path
    // (`cannot read`, exit 1). Options after --ir (`--preset dev --ir`) were
    // also taken as the program, so stdin never ran.
    // An existing file is still handed to the oneshot parser so the entry
    // path and aura.toml preset stay in effect. Anything else is #5171:
    // missing path-shaped token, source text, or stdin.
    const char* program = nullptr;
    std::vector<std::string> cap_args;
    cap_args.reserve(static_cast<std::size_t>(argc) + 1);
    cap_args.emplace_back(argv[0]);
    for (int i = 1; i < argc; ++i) {
        const std::string_view a(argv[i]);
        if (a == "--ir")
            continue;
        const int skip = cli_leading_option(a);
        if (skip == 2) {
            cap_args.emplace_back(argv[i]);
            if (i + 1 < argc)
                cap_args.emplace_back(argv[++i]);
            continue;
        }
        if (skip == 1) {
            cap_args.emplace_back(argv[i]);
            continue;
        }
        if (a == "--error-format") {
            cap_args.emplace_back(argv[i]);
            if (i + 1 < argc)
                cap_args.emplace_back(argv[++i]);
            continue;
        }
        if (a.starts_with("--error-format=") || a == "-h" || a == "--help" || a == "--help-all") {
            cap_args.emplace_back(argv[i]);
            continue;
        }
        if (!a.empty() && a.front() == '-') {
            cap_args.emplace_back(argv[i]);
            continue;
        }
        if (!program) {
            program = argv[i];
            continue;
        }
        cap_args.emplace_back(argv[i]);
    }
    if (program) {
        std::error_code ec;
        if (std::filesystem::is_regular_file(program, ec) && !ec)
            cap_args.emplace_back(program);
    }
    OneshotLaunch launch;
    {
        std::vector<char*> cap_argv;
        cap_argv.reserve(cap_args.size() + 1);
        for (auto& arg : cap_args)
            cap_argv.push_back(arg.data());
        cap_argv.push_back(nullptr);
        launch = parse_oneshot_launch(static_cast<int>(cap_args.size()), cap_argv.data());
        if (launch.status >= 0)
            return launch.status;
        if (const int rc = apply_oneshot_soft_session(cs, launch); rc != 0)
            return rc;
    }
    std::string source = launch.all_input;
    if (source.empty()) {
        if (program) {
            const CliToolProgram prog = cli_tool_program(program);
            if (prog.missing)
                return cli_tool_missing(prog);
            source = prog.text;
        } else {
            std::ostringstream buf;
            buf << std::cin.rdbuf();
            source = buf.str();
        }
    }
    // Same lazy std prelude as the file face. sort / assoc / list-tail
    // live in std, so --ir used to report "cannot call" for them (#5557).
    cs.evaluator().set_suppress_import_warnings(true);
    {
        std::string prelude = build_lazy_oneshot_std_prelude(source);
        if (!prelude.empty()) {
            if (auto pre = cs.eval(prelude); !pre) {
                std::println(std::cerr, "error: Soft oneshot std prelude failed: {}",
                             pre.error().format_with_source(prelude));
                return 1;
            }
            cs.sync_soft_export_cells_for_ir();
        }
    }
    cs.evaluator().set_suppress_import_warnings(false);
    auto result = cs.eval_ir(source);
    if (!result) {
        std::println(std::cerr, "error: {}", result.error().format_with_source(source));
        return 1;
    }
    if (aura::compiler::types::is_error(*result)) {
        print_top_level_error(cs, *result, source);
        return 1;
    }
    if (!is_void(*result))
        std::println("{}", fmt_val(*result, cs));
    // Issue #5235: an error consumed by display fails the IR run, matching
    // the file and --jit faces.
    return aura_displayed_error_count() > 0 ? 1 : 0;
}
// Issue #5735: --dump-ir — lower + run escape analysis without executing
// side effects, and print human-readable IR with [NoEscape] / [FiberLocal] /
// [Escape] annotations on every allocation site.
static int run_cli_dump_ir(int argc, char** argv) {
    std::string source;
    std::string src_path;
    for (int i = 2; i < argc; ++i) {
        std::string_view arg(argv[i]);
        if (arg == "--quiet" || arg == "--no-arena")
            continue;
        if ((arg == "-e" || arg == "--eval") && i + 1 < argc) {
            source = argv[++i];
            continue;
        }
        if (src_path.empty())
            src_path = std::string(arg);
    }
    if (source.empty()) {
        if (!src_path.empty()) {
            std::ifstream ifs(src_path);
            if (!ifs) {
                std::println(std::cerr, "error: cannot open {}", src_path);
                return 1;
            }
            std::ostringstream ss;
            ss << ifs.rdbuf();
            source = ss.str();
        } else {
            std::ostringstream ss;
            ss << std::cin.rdbuf();
            source = ss.str();
        }
    }
    if (source.empty())
        return 0;
    aura::compiler::CompilerService cs;
    const char* prev_lower = std::getenv("AURA_EMIT_C_LOWER");
    std::string saved_lower = prev_lower ? prev_lower : "";
    ::setenv("AURA_EMIT_C_LOWER", "1", 1);
    auto eval_res = cs.eval_ir(source);
    if (prev_lower)
        ::setenv("AURA_EMIT_C_LOWER", saved_lower.c_str(), 1);
    else
        ::unsetenv("AURA_EMIT_C_LOWER");
    const auto& mod_opt = cs.last_ir_module();
    if (!mod_opt || mod_opt->functions.empty()) {
        if (!eval_res)
            std::println(std::cerr, "error: {}", eval_res.error().format_with_source(source));
        else
            std::println(std::cerr, "dump-ir: no IR module available");
        return 1;
    }
    const auto& mod = *mod_opt;
    const auto& summaries = cs.last_escape_summaries();
    const auto& prims = cs.evaluator().primitives();
    std::uint64_t total_no_esc = 0;
    std::uint64_t total_fiber_loc = 0;
    std::uint64_t total_esc = 0;
    const bool esc_on = aura::escape::escape_enabled();
    for (std::size_t fi = 0; fi < mod.functions.size(); ++fi) {
        const auto& fn = mod.functions[fi];
        const bool fl_safe = (fi < summaries.size()) ? summaries[fi].fiber_local_safe : false;
        std::println("func[{}] {} (args={}, locals={}, fiber_local_safe={}, escape_enabled={}):",
                     fn.id, fn.name.empty() ? "<anon>" : fn.name, fn.arg_count, fn.local_count,
                     fl_safe ? 1 : 0, esc_on ? 1 : 0);
        for (const auto& blk : fn.blocks) {
            std::println("  bb_{}:", blk.id);
            for (std::size_t ii = 0; ii < blk.instructions.size(); ++ii) {
                const auto& ins = blk.instructions[ii];
                const auto* info = aura::ir::lookup_opcode(ins.opcode);
                const std::string_view opname = info ? info->name : "unknown";
                std::string detail;
                if (ins.opcode == aura::ir::IROpcode::PrimCall) {
                    const auto pid = ins.operands[0];
                    const std::string_view pname =
                        pid < std::size(aura::ir::kPrimNames) ? aura::ir::kPrimNames[pid] : "?";
                    detail = std::format("prim-call {} base=r{} argc={} -> r{}", pname,
                                         ins.operands[1], ins.operands[2], ins.operands[3]);
                } else if (ins.opcode == aura::ir::IROpcode::Primitive) {
                    const auto pslot = ins.operands[1];
                    const std::string_view pname =
                        pslot < prims.slot_count() ? std::string_view(prims.name_for_slot(pslot))
                                                   : std::string_view("?");
                    detail =
                        std::format("primitive r{}, {} (slot {})", ins.operands[0], pname, pslot);
                } else if (ins.opcode == aura::ir::IROpcode::MakeClosure) {
                    detail = std::format("make-closure r{}, func[{}], env={}", ins.operands[0],
                                         ins.operands[1], ins.operands[2]);
                } else if (ins.opcode == aura::ir::IROpcode::MakePair) {
                    detail = std::format("make-pair r{}, r{}, r{}", ins.operands[0],
                                         ins.operands[1], ins.operands[2]);
                } else {
                    detail = std::format("{} {}, {}, {}, {}", opname, ins.operands[0],
                                         ins.operands[1], ins.operands[2], ins.operands[3]);
                }
                std::string tag;
                const auto op_num = static_cast<std::uint32_t>(ins.opcode);
                if (aura::escape::is_alloc_opcode(op_num, ins.operands[0])) {
                    const std::uint32_t dst = (ins.opcode == aura::ir::IROpcode::PrimCall)
                                                  ? ins.operands[3]
                                                  : ins.operands[0];
                    const std::uint8_t raw =
                        dst < fn.escape_map.size()
                            ? fn.escape_map[dst]
                            : aura::escape::tier_to_byte(aura::escape::EscapeTier::Escape);
                    if (aura::escape::is_no_escape(raw))
                        ++total_no_esc;
                    else if (aura::escape::is_fiber_local(raw))
                        ++total_fiber_loc;
                    else
                        ++total_esc;
                    tag = std::format("  [{}]", aura::escape::tier_name_byte(raw));
                }
                std::println("    {:3}: {}{}", ii, detail, tag);
            }
        }
    }
    std::println("escape-summary: no-escape={} fiber-local={} escape={}", total_no_esc,
                 total_fiber_loc, total_esc);
    return 0;
}
static int run_cli_inspect_state(int argc, char** argv) {
    aura::compiler::CompilerService cs;
    std::string mode = (argc > 2) ? argv[2] : "ir";
    if (mode == "cache-open") {
        // Load from cache file instead of evaluating stdin
        if (argc < 4) {
            std::println(std::cerr, "usage: {} --inspect cache-open <file.abc>", argv[0]);
            return 1;
        }
        auto mc = aura::compiler::cache::open_cache(argv[3]);
        if (!mc.valid()) {
            std::println(std::cerr, "error: cannot open cache file {}", argv[3]);
            return 1;
        }
        std::println("cache: {} nodes, root={}", mc.size(), mc.root());
        if (mc.has_ir()) {
            aura::ir::IRModule cached_mod;
            for (auto& fn : mc.ir_functions())
                cached_mod.add_function(fn);
            cached_mod.set_entry(mc.ir_entry());
            cached_mod.string_pool.assign(mc.ir_strings().begin(), mc.ir_strings().end());
            aura::compiler::ComputeKindWrap ck;
            aura::compiler::ArityWrap ar;
            aura::compiler::ConstantFoldingWrap cf;
            std::println(std::cerr, "PM: running {}->{}->{}", ck.name(), ar.name(), cf.name());
            ck.run(cached_mod);
            ar.run(cached_mod);
            cf.run(cached_mod);
            // Debug print removed (#63723): was polluting
            // test framework stream redirect for tests like
            // edsl-ir-cache:cascade-after-mutate. The folded
            // count is already in metrics_ via cf_pass metrics.
            (void)cf.folded_count();
            std::size_t json_size = 0;
            const aura::ir::IrBufferPtr json_data{aura_inspect_ir_json(&cached_mod, &json_size)};
            std::string_view json_str(json_data.get(), json_size);
            std::println("{}", prettify_json(std::string(json_str)));
        } else {
            std::println("no IR cache in {}", argv[3]);
        }
        return 0;
    }
    // Evaluate the input first (stdin)
    {
        std::ostringstream buf;
        buf << std::cin.rdbuf();
        auto input = buf.str();
        if (!input.empty()) {
            auto result = cs.eval_ir(input);
            if (!result) {
                std::println(std::cerr, "error: {}", result.error().format());
                return 1;
            }
        }
    }
    // Dump inspection output
    if (mode == "ir" || mode == "pretty" || mode == "all") {
        auto& last_mod = cs.last_ir_module();
        if (last_mod) {
            std::size_t json_size = 0;
            const aura::ir::IrBufferPtr json_data{aura_inspect_ir_json(&*last_mod, &json_size)};
            std::string_view json_str(json_data.get(), json_size);
            if (mode == "pretty") {
                std::println("{}", prettify_json(std::string(json_str)));
            } else {
                std::println("{}", json_str);
            }
        } else {
            std::println(std::cerr, "inspect: no IR module available");
        }
    }
    if (mode == "closures" || mode == "all") {
        auto closures = cs.last_closures();
        std::println("closures: {}", closures.size());
        for (auto& c : closures) {
            std::println("  [{}] func[{}] '{}': env[{}]", c.id, c.func_id, c.func_name,
                         c.env.size());
        }
    }
    if (mode == "cache" || mode == "all") {
        std::println("cached functions: {}", cs.cached_function_count());
    }
    if (mode == "evaluator" || mode == "all") {
        std::print("{}", cs.inspect_env());
    }
    if (mode == "typecheck" || mode == "all") {
        aura::core::TypeRegistry treg;
        aura::compiler::TypeChecker tc(treg);
        aura::diag::DiagnosticCollector diag;
        auto& flat = const_cast<aura::ast::FlatAST&>(cs.last_flat());
        auto& pool = const_cast<aura::ast::StringPool&>(cs.last_pool());
        if (flat.root < flat.size()) {
            auto result = tc.infer_flat(flat, pool, flat.root, diag);
            std::println("typecheck result: {}", treg.format_type(result));
            std::println("nodes: {}", flat.size());
            // Dump type for each node that has one
            for (aura::ast::NodeId nid = 0; nid < flat.size(); ++nid) {
                auto tid = flat.type_id(nid);
                if (tid > 0 && tid < treg.size()) {
                    auto ttype = aura::core::TypeId{tid, 1};
                    std::println("  node[{}]: {} (type_id={})", nid, treg.format_type(ttype), tid);
                }
            }
            if (!diag.diagnostics().empty()) {
                std::println("diagnostics:");
                for (auto& d : diag.diagnostics())
                    std::println("  {}", d.format());
            }
        } else {
            std::println(std::cerr, "inspect: no AST available");
        }
    }
    return 0;
}
static int run_cli_query(int argc, char** argv) {
    aura::ast::ASTArena arena;
    auto alloc = arena.allocator();
    aura::ast::StringPool pool(alloc);
    aura::ast::FlatAST flat(alloc);
    std::string input;
    if (argc > 3) {
        const CliToolProgram prog = cli_tool_program(argv[3]);
        if (prog.missing)
            return cli_tool_missing(prog);
        input = prog.text;
    } else {
        std::getline(std::cin, input);
    }
    auto pr = aura::parser::parse_to_flat(input, flat, pool);
    if (!pr.success || pr.root == aura::ast::NULL_NODE) {
        std::println(std::cerr, "parse error{}", pr.error.empty() ? "" : ": " + pr.error);
        return 1;
    }
    flat.root = pr.root;
    aura::core::TypeRegistry tr;
    flat.resolve_type_ids(tr, pool);
    aura::compiler::QueryEngine engine(flat, pool);
    // Issue #62 Iter 4: parse the query first, check if it's
    // a global observability kind, and route to
    // execute_global() if so. Otherwise fall through to the
    // per-node execute() path.
    auto qexpr = engine.parse(argv[2]);
    if (qexpr.kind == aura::compiler::QueryExpr::Kind::DeoptCount ||
        qexpr.kind == aura::compiler::QueryExpr::Kind::ArenaUsage ||
        qexpr.kind == aura::compiler::QueryExpr::Kind::SpecializationCount) {
        // Live metrics from the singleton CompilerService.
        // The provider is non-owning; safe because the CLI exits
        // immediately after.
        struct LiveProvider : aura::compiler::QueryEngine::MetricsProvider {
            aura::compiler::CompilerService* cs;
            std::uint64_t deopt_count() const {
                return cs->metrics().deopt_count.load(std::memory_order_relaxed);
            }
            std::uint64_t arena_bytes_used() const {
                return cs->metrics().arena_bytes_used.load(std::memory_order_relaxed);
            }
            std::uint64_t jit_compilations() const {
                return cs->metrics().jit_compilations.load(std::memory_order_relaxed);
            }
        };
        aura::compiler::CompilerService cs;
        LiveProvider lp = LiveProvider{{}, &cs};
        engine.set_metrics_provider(&lp);
        std::uint64_t v = engine.execute_global(qexpr);
        std::println("{}: {}", argv[2], v);
    } else {
        auto results = engine.execute(qexpr);
        std::println("query: {} matches", results.size());
        // Issue #5249: print the node kind NAME, not only the integer tag.
        // Agents and scripts read this line; `tag=2` forced them to carry a
        // copy of the NodeTag enum. kNodeTagNames is the shared Wave B1
        // table (the same one query:node-types and (query :node) use).
        for (auto id : results) {
            const auto nv = flat.get(id);
            const auto tag_i = static_cast<std::size_t>(nv.tag);
            std::string_view kind = "<gap>";
            if (tag_i >= 1 && tag_i <= aura::ast::kNodeTagNameCount)
                kind = aura::ast::kNodeTagNames[tag_i - 1];
            std::println("  node[{}]: {} (tag={})", id, kind, static_cast<int>(nv.tag));
        }
    }
    return 0;
}
static int run_cli_query_and_fix(int argc, char** argv) {
    aura::ast::ASTArena arena;
    auto alloc = arena.allocator();
    aura::ast::StringPool pool(alloc);
    aura::ast::FlatAST flat(alloc);
    std::string input;
    if (argc > 4) {
        input = argv[4];
    } else {
        std::getline(std::cin, input);
    }
    auto pr = aura::parser::parse_to_flat(input, flat, pool);
    if (!pr.success || pr.root == aura::ast::NULL_NODE) {
        std::println(std::cerr, "parse error{}", pr.error.empty() ? "" : ": " + pr.error);
        return 1;
    }
    flat.root = pr.root;
    aura::core::TypeRegistry tr;
    flat.resolve_type_ids(tr, pool);
    aura::compiler::QueryEngine engine(flat, pool);
    aura::compiler::TransformEngine xform(flat, pool);
    auto result = xform.query_and_fix(engine, argv[2], argv[3]);
    std::println("transform: {} matches, {} patches, applied={}", result.match_count,
                 result.patch_count, result.applied);
    return result.applied ? 0 : 1;
}
// Issue #5250: --typecheck follows (require ...).
//
// The static face used to parse the entry file alone, so every name a
// required module defines read as `unbound variable` while the same program
// ran fine through the evaluator (and the LSP worked around it by
// concatenating the files itself). Same resolution as the LSP (#4911):
// dependencies first, each file once, resolved like the runtime (relative to
// the requiring file, then the project root). The (require ...) forms are
// blanked to spaces so they do not read as calls, and newlines are kept so a
// diagnostic maps back to its file by line offset.
struct TypecheckSegment {
    int first_line = 1; // 1-based line of this segment's first line in the buffer
    std::string path;
    std::size_t offset = 0; // byte where this file starts in the combined text
};
static void typecheck_collect(const std::string& path, std::vector<std::string>& order,
                              std::unordered_set<std::string>& seen, int depth = 0) {
    if (depth > ::aura::scale::kBits32 || !seen.insert(path).second)
        return;
    if (auto text = lsp::read_file(path))
        for (auto& r : lsp::find_requires(*text))
            if (auto dep = lsp::resolve(path, r.spec))
                typecheck_collect(*dep, order, seen, depth + 1);
    order.push_back(path);
}
// "" when the entry file has nothing to follow (the caller keeps the old
// single-file face byte for byte).
static std::string typecheck_combined(const std::string& entry,
                                      std::vector<TypecheckSegment>& segs) {
    std::vector<std::string> order;
    std::unordered_set<std::string> seen;
    typecheck_collect(entry, order, seen);
    if (order.size() <= 1)
        return {};
    std::string combined;
    int line = 1;
    std::size_t offset = 0;
    for (auto& path : order) {
        auto text = lsp::read_file(path).value_or("");
        for (auto& r : lsp::find_requires(text))
            for (std::size_t i = r.begin; i < r.end; ++i)
                if (text[i] != '\n')
                    text[i] = ' ';
        if (text.empty() || text.back() != '\n')
            text += '\n';
        segs.push_back({line, path, offset});
        line += static_cast<int>(std::ranges::count(text, '\n'));
        offset += text.size();
        combined += text;
    }
    return combined;
}
static int run_cli_typecheck(int argc, char** argv) {
    aura::compiler::CompilerService cs;
    std::string input;
    std::string entry;
    if (argc > 2) {
        const CliToolProgram prog = cli_tool_program(argv[2]);
        if (prog.missing)
            return cli_tool_missing(prog);
        input = prog.text;
        if (prog.from_file)
            entry = prog.path;
    } else {
        // Issue #4911: the whole program, not just its first line.
        input.assign(std::istreambuf_iterator<char>(std::cin), {});
    }
    // Issue #5250: follow (require ...) so the static face sees the same
    // program the evaluator runs. A file with nothing to follow keeps the
    // old single-file output byte for byte (cli_tool_file.py pins it).
    std::vector<TypecheckSegment> segs;
    if (!entry.empty()) {
        if (auto combined = typecheck_combined(entry, segs); !combined.empty())
            input = std::move(combined);
        else
            segs.clear();
    }
    // Issue #79: use the structured result so we can return a proper
    // exit code. The old code parsed the output for "diagnostics:"
    // which the formatter never produces (always returned 0).
    // #5347: the parser numbers message text from each file's own baseline.
    // Locations stay buffer lines so the segment map below is unchanged.
    std::vector<aura::parser::SourceLineOrigin> origins;
    origins.reserve(segs.size());
    for (const auto& s : segs)
        origins.push_back({s.offset, 1});
    // #5347: a missing ')' in an earlier segment swallows everything spliced
    // after it, so the combined parse blames the wrong file. Diagnose each
    // file against its own text first. A blank slice is a masked (require …).
    if (segs.size() > 1) {
        bool failed = false;
        for (std::size_t i = 0; i < segs.size(); ++i) {
            const std::size_t begin = segs[i].offset;
            const std::size_t end = (i + 1 < segs.size()) ? segs[i + 1].offset : input.size();
            const std::string_view slice(input.data() + begin, end - begin);
            const bool blank = std::ranges::all_of(
                slice, [](char c) { return c == ' ' || c == '\n' || c == '\t' || c == '\r'; });
            if (blank)
                continue;
            aura::ast::ASTArena arena;
            auto alloc = arena.allocator();
            aura::ast::StringPool pool(alloc);
            aura::ast::FlatAST flat(alloc);
            auto pr = aura::parser::parse_to_flat(slice, flat, pool);
            if (pr.success && pr.root != aura::ast::NULL_NODE)
                continue;
            failed = true;
            const aura::diag::Diagnostic d =
                pr.errors.empty()
                    ? aura::diag::Diagnostic{aura::diag::ErrorKind::ParseError,
                                             pr.error.empty() ? "parse error" : pr.error}
                    : aura::diag::Diagnostic{aura::diag::ErrorKind::ParseError,
                                             pr.errors[0].message, pr.errors[0].location};
            if (d.location.valid())
                std::print("{}{}\n", segs[i].path + ":", d.format());
            else
                std::print("{}: {}\n", segs[i].path, d.format());
        }
        if (failed)
            return 1;
    }
    auto result = cs.typecheck_full(input, origins);
    if (segs.empty()) {
        std::print("{}", result.output);
        return result.has_errors ? 1 : 0;
    }
    // Multi-file program: name the file each diagnostic came from, with the
    // line local to that file (the combined text keeps every segment's
    // newlines, so a global line maps back by segment offset). A parse
    // failure used to print the buffer coordinate; the message is already
    // the file's line, and the same map fixes the location prefix.
    if (result.output.rfind("type: ", 0) == 0) {
        const auto type_eol = result.output.find('\n');
        if (type_eol != std::string::npos)
            std::print("{}\n", result.output.substr(0, type_eol));
    } else if (result.diagnostics.empty()) {
        std::print("{}", result.output);
        return result.has_errors ? 1 : 0;
    }
    if (result.diagnostics.empty()) {
        std::print("no errors\n");
        return 0;
    }
    for (const auto& d : result.diagnostics) {
        const int global_line = static_cast<int>(d.location.line);
        const TypecheckSegment* owner = &segs.front();
        for (const auto& s : segs)
            if (global_line > 0 && s.first_line <= global_line)
                owner = &s;
        const int local_line = global_line > 0 ? global_line - owner->first_line + 1 : 0;
        // #5240: keep the single-file face's shape ("<line>:<col>: <kind>:
        // <message>") and only prefix the owning file.
        std::string text = d.format();
        if (local_line > 0) {
            const auto sep = text.find(':');
            if (sep != std::string::npos)
                text = std::to_string(local_line) + text.substr(sep);
            std::print("{}{}\n", owner->path + ":", text);
        } else {
            std::print("{}: {}\n", owner->path, text);
        }
    }
    return result.has_errors ? 1 : 0;
}
static int run_cli_auto_fix(int argc, char** argv) {
    aura::ast::ASTArena arena;
    auto alloc = arena.allocator();
    aura::ast::StringPool pool(alloc);
    aura::ast::FlatAST flat(alloc);
    std::string input;
    if (argc > 2) {
        const CliToolProgram prog = cli_tool_program(argv[2]);
        if (prog.missing)
            return cli_tool_missing(prog);
        input = prog.text;
    } else {
        std::getline(std::cin, input);
    }
    auto pr = aura::parser::parse_to_flat(input, flat, pool);
    if (!pr.success || pr.root == aura::ast::NULL_NODE) {
        std::println(std::cerr, "parse error{}", pr.error.empty() ? "" : ": " + pr.error);
        return 1;
    }
    flat.root = pr.root;
    aura::core::TypeRegistry tr;
    flat.resolve_type_ids(tr, pool);
    aura::compiler::AutoFixEngine fixer(flat, pool);
    fixer.add_default_rules();
    auto patches = fixer.run_all();
    std::println("auto-fix: {} patches applied", patches);
    auto mod = aura::compiler::lower_to_ir(flat, pool, arena);
    aura::compiler::Primitives prims;
    aura::compiler::IRContext ctx(prims);
    aura::compiler::IRInterpreter interp(mod, ctx);
    auto eval = interp.execute();
    if (eval)
        std::println("result: {}", aura::compiler::types::format_value(*eval));
    return 0;
}
static int run_cli_fmt(int argc, char** argv) {
    bool in_place = false;
    bool check_only = false;
    std::string in_path, input;
    const char* program = nullptr;
    for (int i = 2; i < argc; ++i) {
        const std::string_view a(argv[i]);
        if (a == "-i")
            in_place = true;
        else if (a == "--check")
            check_only = true;
        else if (!a.empty() && a.front() != '-')
            program = argv[i];
    }
    if (program) {
        // Issue #5171: same file-or-source rule as --typecheck.
        const CliToolProgram prog = cli_tool_program(program);
        if (prog.missing)
            return cli_tool_missing(prog);
        input = prog.text;
        if (prog.from_file)
            in_path = prog.path;
    } else {
        // Issue #5263: --fmt is line-oriented, so it needs the whole program.
        // getline() used to hand the formatter only the first line, which
        // silently truncated a multi-line stdin program.
        std::ostringstream stdin_buf;
        stdin_buf << std::cin.rdbuf();
        input = stdin_buf.str();
    }
    if (input.empty())
        return 1;
    // Issue #5263: --fmt is the comment-preserving reindent; --unparse keeps
    // the old de-sugaring unparser (its contract is the AST, not the source).
    // Both still require a readable program: a file the reader rejects is
    // never rewritten, and exits nonzero.
    const bool unparse_mode = std::string_view(argv[1]) == "--unparse";
    std::string source;
    if (unparse_mode) {
        aura::compiler::CompilerService cs;
        auto alloc = cs.arena().allocator();
        aura::ast::StringPool pool(alloc);
        aura::ast::FlatAST flat(alloc);
        auto pr = aura::parser::parse_to_flat(input, flat, pool);
        if (!pr.success || pr.root == aura::ast::NULL_NODE) {
            std::println(std::cerr, "parse error{}", pr.error.empty() ? "" : ": " + pr.error);
            return 1;
        }
        flat.root = pr.root;
        source = aura::compiler::unparse_node(flat, pool, flat.root);
        source += "\n";
    } else {
        // Same gate as the language server's formatting request.
        std::string err;
        if (!cli_fmt::parses(input, &err)) {
            std::println(std::cerr, "parse error{}", err.empty() ? "" : ": " + err);
            return 1;
        }
        source = cli_fmt::reindent(input);
    }
    if (check_only) {
        if (source == input) {
            std::println(std::cerr, "formatted OK");
            return 0;
        }
        std::println(std::cerr, "needs formatting");
        return 1;
    }
    if (in_place && !in_path.empty()) {
        std::ofstream f(in_path);
        if (!f) {
            std::println(std::cerr, "error: cannot write {}", in_path);
            return 1;
        }
        f << source;
        std::println(std::cerr, "formatted {}", in_path);
    } else if (!in_path.empty()) {
        std::ofstream f(in_path + ".fmt");
        if (!f) {
            std::println(std::cerr, "error: cannot write {}.fmt", in_path);
            return 1;
        }
        f << source;
        std::println(std::cerr, "written to {}.fmt", in_path);
    } else {
        std::print("{}", source);
    }
    return 0;
}
static int run_cli_write(char** argv) {
    std::string input;
    std::getline(std::cin, input);
    std::ofstream f(argv[2]);
    if (!f) {
        std::println(std::cerr, "error: cannot write {}", argv[2]);
        return 1;
    }
    f << input << "\n";
    std::println(std::cerr, "written to {}", argv[2]);
    return 0;
}
static int run_cli_cache(int argc, char** argv) {
    std::string input;
    if (argc > 3) {
        input = argv[3];
    } else {
        std::getline(std::cin, input);
    }
    if (input.empty()) {
        std::println(std::cerr, "error: empty input");
        return 1;
    }
    aura::ast::ASTArena arena;
    aura::ast::StringPool pool(arena.allocator());
    aura::ast::FlatAST flat(arena.allocator());
    auto pr = aura::parser::parse_to_flat(input, flat, pool);
    if (pr.error.size()) {
        std::println(std::cerr, "parse error: {}", pr.error);
        return 1;
    }
    flat.root = pr.root;
    // Lower to IR and run passes
    auto ir_mod = aura::compiler::lower_to_ir(flat, pool, arena);
    aura::compiler::ComputeKindWrap ck;
    aura::compiler::ArityWrap ar;
    aura::compiler::ConstantFoldingWrap cf;
    ck.run(ir_mod);
    ar.run(ir_mod);
    cf.run(ir_mod);
    // Write cache with IR
    if (!aura::compiler::cache::write_cache(argv[2], flat, pool, pr.root, 0, &ir_mod, nullptr)) {
        std::println(std::cerr, "error: cannot write cache file {}", argv[2]);
        return 1;
    }
    std::println(std::cerr, "cache written to {} ({} ir functions, {} ir strings)", argv[2],
                 ir_mod.functions.size(), ir_mod.string_pool.size());
    // Evaluate normally
    aura::compiler::CompilerService cs;
    auto result = cs.eval_ir(input);
    if (!result) {
        std::println(std::cerr, "eval error: {}", result.error().format());
        return 1;
    }
    if (!is_void(*result))
        if (!is_void(*result))
            std::println("{}", fmt_val(*result, cs));
    return 0;
}
static int run_cli_cache_open(char** argv) {
    auto mc = aura::compiler::cache::open_cache(argv[2]);
    if (!mc.valid()) {
        std::println(std::cerr, "error: cannot open cache file {}", argv[2]);
        return 1;
    }
    std::println("cache: {} nodes, root={}, version=3 (O(1) resolve)", mc.size(), mc.root());
    // Show first few nodes with sym resolution
    auto show_n = std::min<std::size_t>(mc.size(), 6);
    for (std::uint32_t i = 0; i < show_n; ++i) {
        auto nv = mc.get(i);
        auto tag_int = static_cast<int>(nv.tag);
        std::string sym;
        if (nv.sym_id == 0xFFFFFFFFu) {
            sym = "(none)";
        } else {
            auto sv = mc.resolve(nv.sym_id);
            sym = sv.empty() ? "(unresolved)" : std::string(sv);
        }
        std::println("  [{}] tag={} sym_id={} sym='{}' int={}", i, tag_int, nv.sym_id, sym,
                     nv.int_value);
    }
    // Show embedded type signatures
    if (mc.has_sig()) {
        auto sig = mc.sig_data();
        std::println("Type signatures ({} bytes):", sig.size());
        // Print each line with indentation
        std::size_t start = 0;
        while (start < sig.size()) {
            auto end = sig.find('\n', start);
            if (end == std::string_view::npos)
                end = sig.size();
            std::println("  {}", sig.substr(start, end - start));
            start = end + 1;
        }
    }
    // Show IR cache info
    if (mc.has_ir()) {
        std::println("IR cache: {} functions, {} strings", mc.ir_functions().size(),
                     mc.ir_strings().size());
        for (auto& fn : mc.ir_functions()) {
            std::println("  func[{}] '{}': {} blocks, {} params, {} locals, {} args", fn.id,
                         fn.name, fn.blocks.size(), fn.params.size(), fn.local_count, fn.arg_count);
        }
        // Build IRModule from cached functions
        aura::ir::IRModule cached_mod;
        for (auto& fn : mc.ir_functions())
            cached_mod.add_function(fn);
        cached_mod.set_entry(mc.ir_entry());
        cached_mod.string_pool.assign(mc.ir_strings().begin(), mc.ir_strings().end());
        // Run passes
        aura::compiler::ComputeKindWrap ck;
        aura::compiler::ArityWrap ar;
        aura::compiler::ConstantFoldingWrap cf;
        std::println(std::cerr, "PM: running {}->{}->{}", ck.name(), ar.name(), cf.name());
        ck.run(cached_mod);
        ar.run(cached_mod);
        cf.run(cached_mod);
        if (ar.has_error()) {
            std::println(std::cerr, "arity check failed from cache");
            return 1;
        }
        if (false) {
            // Debug print removed (#63723): was polluting
            // test framework stream redirect.
            (void)cf.folded_count();
        }
        // Execute
        aura::compiler::CompilerService cs_tmp;
        aura::compiler::IRContext ctx(cs_tmp.evaluator().primitives());
        aura::compiler::IRInterpreter interp(cached_mod, ctx);
        auto result = interp.execute();
        if (!result) {
            std::println(std::cerr, "error: {}", result.error().format());
            return 1;
        }
        std::println("{}", fmt_val(*result, cs_tmp));
        return 0;
    } else {
        std::println("no IR cache available \u2014 use --cache instead");
        return 1;
    }
}
static int run_cli_strategy(int argc, char** argv) {
    // Note: strategy parsing is simple placeholder
    aura::compiler::CompilerService cs;
    if (argc > 2) {
        aura::compiler::EvalStrategy s;
        if (std::string_view(argv[2]) == "no-inline")
            s.enable_inlining = false;
        if (std::string_view(argv[2]) == "specialize")
            s.enable_specialization = true;
        cs.set_strategy(s);
    }
    // Forward remaining args would re-dispatch to --ir
    // (not yet implemented — full strategy CLI / config passthrough pending)
    // Re-dispatch to --ir with the modified CompilerService
    // For now, fall through to --ir
    // This is a stub — full strategy CLI will come with proper arg parsing
    std::println(std::cerr, "strategy set, re-run with --ir or --inspect");
    return 0;
}
static int run_cli_hot_swap(int argc, char** argv) {
    aura::compiler::CompilerService cs;
    std::string input;
    if (argc > 2) {
        input = argv[2];
    } else {
        std::getline(std::cin, input);
    }
    auto result = cs.hot_swap(input);
    if (!result) {
        std::println(std::cerr, "error: {}", result.error().format_with_source(input));
        return 1;
    }
    std::println("{}", fmt_val(*result, cs));
    return 0;
}
static int run_cli_jit_session(int argc, char** argv) {
#ifdef AURA_HAVE_LLVM
    aura::compiler::CompilerService cs;
    {
        std::vector<std::string> cap_args;
        cap_args.reserve(static_cast<std::size_t>(argc) + 1);
        cap_args.emplace_back(argv[0]);
        for (int i = 1; i < argc; ++i) {
            const std::string_view a(argv[i]);
            if (a == "--jit-session")
                continue;
            const int skip = cli_leading_option(a);
            if (skip == 2) {
                cap_args.emplace_back(argv[i]);
                if (i + 1 < argc)
                    cap_args.emplace_back(argv[++i]);
                continue;
            }
            if (skip == 1) {
                cap_args.emplace_back(argv[i]);
                continue;
            }
        }
        if (cap_args.size() > 1) {
            std::vector<char*> cap_argv;
            cap_argv.reserve(cap_args.size() + 1);
            for (auto& arg : cap_args)
                cap_argv.push_back(arg.data());
            cap_argv.push_back(nullptr);
            const OneshotLaunch launch =
                parse_oneshot_launch(static_cast<int>(cap_args.size()), cap_argv.data());
            if (launch.status >= 0)
                return launch.status;
            if (const int rc = apply_oneshot_soft_session(cs, launch); rc != 0)
                return rc;
        }
    }
    std::string line;
    int rc = 0;
    while (std::getline(std::cin, line)) {
        if (line.empty())
            continue;
        if (line.starts_with(";;invalidate ")) {
            cs.public_invalidate_function(line.substr(13));
            continue;
        }
        if (line.starts_with(";;storm ")) {
            // Issue #4600 §4: drive the deopt-storm policy directly —
            // note NAME N times (default: the threshold) so the next
            // compile probe of NAME drops shape speculation.
            const auto rest = std::string(line.substr(8));
            std::string name = rest;
            std::uint32_t n = aura::compiler::jit_assume::DeoptStorms::threshold();
            if (const auto sp = rest.find(' '); sp != std::string::npos) {
                name = rest.substr(0, sp);
                const long v = std::strtol(rest.c_str() + sp + 1, nullptr, 10);
                n = v > 0 ? static_cast<std::uint32_t>(v) : n;
            }
            for (std::uint32_t i = 0; i < n; ++i)
                aura::compiler::jit_assume::DeoptStorms::instance().note(name);
            std::println("stormed={} count={}",
                         aura::compiler::jit_assume::DeoptStorms::instance().stormed(name),
                         aura::compiler::jit_assume::DeoptStorms::instance().count(name));
            continue;
        }
        if (line == ";;stats") {
            std::println("compiles={} {}", cs.snapshot().jit_compilations,
                         aura::compiler::jit_assume::format_stats());
            continue;
        }
        if (line == ";;floatpool") {
            std::println("floatpool={}", aura_jit_float_pool_size());
            continue;
        }
        if (line.starts_with(";;ir ")) {
            std::println("{}", cs.public_jit_function_ir(line.substr(5)));
            continue;
        }
        if (line == ";;events") {
            std::println("{}", aura::compiler::jit_assume::format_events());
            continue;
        }
        if (line.starts_with(";;"))
            continue;
        auto result = cs.exec_jit(line);
        if (!result) {
            std::println("error: {}", result.error().format());
            rc = 1;
            continue;
        }
        std::println("{}", is_void(*result) ? std::string("#<void>") : fmt_val(*result, cs));
    }
    return rc;
#else
    std::println(std::cerr, "JIT not available — rebuild with LLVM");
    return 1;
#endif
}
// ── Issue #5570: manual PGO profile export/import ─────────────
// The file is deliberately line-oriented so the manual loop is easy to
// inspect: header, source FNV-1a, then one row per observed function.
static std::uint64_t pgo_fnv1a(std::string_view text) {
    // The JIT face reads a file verbatim; the emit face appends one
    // newline per concatenated source. Hash the canonical body so the
    // manual loop does not call a matching profile stale.
    while (!text.empty() && (text.back() == '\n' || text.back() == '\r'))
        text.remove_suffix(1);
    std::uint64_t hash = 1469598103934665603ull;
    for (unsigned char c : text) {
        hash ^= c;
        hash *= 1099511628211ull;
    }
    return hash;
}
static bool pgo_write_profile(const std::string& path, std::string_view source) {
    std::ofstream out(path, std::ios::trunc);
    if (!out)
        return false;
    out << "aura-profile 1\n";
    out << "origin jit\n";
    out << "source " << std::hex << pgo_fnv1a(source) << std::dec << '\n';
    for (const auto& row : aura::compiler::feedback::snapshot_all()) {
        if (row.name.empty())
            continue;
        out << "fn " << row.name << ' ' << row.arg_count << ' ' << row.entries << ' '
            << row.back_edges << ' ' << row.free_count;
        for (std::uint32_t i = 0; i < aura::compiler::feedback::kMaxUserArgs; ++i)
            out << ' ' << static_cast<unsigned>(row.arg_lat[i]);
        out << ' ' << row.site_count << '\n';
    }
    return static_cast<bool>(out);
}
static PgoProfileRead pgo_read_profile(const std::string& path, std::uint64_t source_hash) {
    PgoProfileRead out;
    std::ifstream in(path);
    if (!in) {
        out.error = "cannot open profile";
        return out;
    }
    std::string line;
    if (!std::getline(in, line) || line != "aura-profile 1") {
        out.error = "unsupported profile header";
        return out;
    }
    std::uint64_t hash = 0;
    bool have_hash = false;
    while (std::getline(in, line)) {
        if (line.starts_with("source ")) {
            hash = std::strtoull(line.c_str() + 7, nullptr, ::aura::scale::kBits16);
            have_hash = true;
            continue;
        }
        if (!line.starts_with("fn "))
            continue;
        std::istringstream row(line);
        std::string tag;
        std::string name;
        std::uint32_t argc = 0;
        std::uint32_t entries = 0;
        std::uint32_t back_edges = 0;
        std::uint32_t free_count = 0;
        row >> tag >> name >> argc >> entries >> back_edges >> free_count;
        if (!row || name.empty())
            continue;
        bool other = false;
        for (std::uint32_t i = 0; i < aura::compiler::feedback::kMaxUserArgs; ++i) {
            unsigned lat = 0;
            row >> lat;
            if (lat == 3 /* feedback::kOther */)
                other = true;
        }
        if (!other && entries + back_edges > 0)
            out.hot.push_back(std::move(name));
    }
    if (!have_hash) {
        out.error = "profile has no source hash";
        return out;
    }
    out.ok = true;
    out.stale = hash != source_hash;
    return out;
}
static int run_cli_jit(int argc, char** argv) {
    aura::compiler::CompilerService cs;
    // Issue #5718: honour --preset / --grant / --deny / --quiet via the same
    // OneshotLaunch + soft-session path as the file and --ir faces so every
    // mode enforces the exact same capability set.
    const char* program = nullptr;
    std::string profile_out;
    std::vector<std::string> cap_args;
    cap_args.reserve(static_cast<std::size_t>(argc) + 1);
    cap_args.emplace_back(argv[0]);
    for (int i = 1; i < argc; ++i) {
        const std::string_view a(argv[i]);
        if (a == "--jit")
            continue;
        if (a == "--profile-out") {
            if (i + 1 >= argc) {
                std::println(std::cerr, "error: --profile-out needs a path");
                return 1;
            }
            profile_out = argv[++i];
            continue;
        }
        if (a.starts_with("--profile-out=")) {
            profile_out = std::string(a.substr(14));
            continue;
        }
        const int skip = cli_leading_option(a);
        if (skip == 2) {
            cap_args.emplace_back(argv[i]);
            if (i + 1 < argc)
                cap_args.emplace_back(argv[++i]);
            continue;
        }
        if (skip == 1) {
            cap_args.emplace_back(argv[i]);
            continue;
        }
        if (a == "--error-format") {
            cap_args.emplace_back(argv[i]);
            if (i + 1 < argc)
                cap_args.emplace_back(argv[++i]);
            continue;
        }
        if (a.starts_with("--error-format=") || a == "-h" || a == "--help" || a == "--help-all") {
            cap_args.emplace_back(argv[i]);
            continue;
        }
        if (!a.empty() && a.front() == '-') {
            cap_args.emplace_back(argv[i]);
            continue;
        }
        if (!program) {
            program = argv[i];
            continue;
        }
        cap_args.emplace_back(argv[i]);
    }
    bool program_is_file = false;
    if (program) {
        std::error_code ec;
        if (std::filesystem::is_regular_file(program, ec) && !ec) {
            program_is_file = true;
            cap_args.emplace_back(program);
        }
    }
    OneshotLaunch launch;
    {
        std::vector<char*> cap_argv;
        cap_argv.reserve(cap_args.size() + 1);
        for (auto& arg : cap_args)
            cap_argv.push_back(arg.data());
        cap_argv.push_back(nullptr);
        launch = parse_oneshot_launch(static_cast<int>(cap_args.size()), cap_argv.data());
        if (launch.status >= 0)
            return launch.status;
        if (const int rc = apply_oneshot_soft_session(cs, launch); rc != 0)
            return rc;
    }
    if (!profile_out.empty()) {
        // Issue #5570/#5674: the PGO rows come from the IR executor's entry
        // and back-edge counters. A fully specialized entry can run the
        // whole program natively and leave the profile empty, which made
        // the manual loop produce a header-only file. Profiling exports
        // hotness, not the specialization decision, so observe on the
        // generic path; the program's control flow is unchanged.
        ::setenv("AURA_JIT_FORCE_GENERIC", "1", /*overwrite=*/0);
        ::aura::config::reload();
    }
    std::string input = launch.all_input;
    std::string source_path;
    if (!input.empty()) {
        if (program_is_file)
            source_path = program;
    } else if (program) {
        // Issue #5235: a positional that names a file is read as a file,
        // the same rule --typecheck and --ir already follow.
        const CliToolProgram prog = cli_tool_program(program);
        if (prog.missing)
            return cli_tool_missing(prog);
        input = prog.text;
        if (prog.from_file)
            source_path = prog.path;
    } else {
        std::ostringstream buf;
        buf << std::cin.rdbuf();
        input = buf.str();
    }
    // Issue #4636: the --jit oneshot face must resolve the SAME std
    // bindings as the eval face (-e / file / pipe / --load): the lazy
    // oneshot std prelude auto-loads the std modules the program
    // references. make-hash / foldr / assoc / ... are std FUNCTIONS,
    // not primitives, so without the prelude every std binding reads
    // unbound under --jit while eval answers it: the JIT refuses the
    // program (#4607's unresolved-name refuse) and the tree walker
    // raises "unbound variable: make-hash" where eval prints 1.
    // Load the same prelude the other oneshot entries load. The
    // export-cell sync (sync_soft_export_cells_for_ir) is
    // deliberately NOT done here: it would make the JIT resolve a std
    // function to a tree-walker closure word, which the JIT's raw
    // closure-id calling convention cannot dispatch. The #4607
    // refuse sends the program to the tree walker, which resolves the
    // std binding the same way eval does.
    // Issue #5687: lower the std definitions with the program instead of
    // evaluating them into the tree walker. A separately evaluated prelude
    // leaves every std binding unbound to the JIT lowerer, so #4607 refuses
    // the whole program and --jit runs at interpreter speed. Inline the
    // modules and keep only the defines the program reaches (#5683).
    std::string jit_input = input;
    {
        std::string user_body = input;
        std::string lifted;
        lift_top_level_module_forms(user_body, lifted);
        std::string module_forms = build_lazy_oneshot_std_prelude(input);
        module_forms += lifted;
        std::vector<std::string> inlined_modules;
        std::vector<std::string> std_macros;
        // The #5570 PGO loop keys its rows by the user source; keep that
        // face's shape (a profile of the inlined std would poison the rows).
        if (!module_forms.empty() && profile_out.empty() &&
            inline_emit_module_sources(module_forms, source_path, &inlined_modules, &std_macros)) {
            cs.evaluator().note_inlined_stdlib_macros(std::move(std_macros));
            // Issue #5718: inlining a std module bypasses Evaluator's require
            // path, which normally installs deferred host prims (c-*, shell,
            // tcp-*, http-*, file-*) and enforces std/ffi's load-time fence.
            // Run the exact same gate for every inlined module before lowering.
            for (const auto& mod_path : inlined_modules) {
                const auto gate = cs.evaluator().ensure_std_host_prims(mod_path);
                if (aura::compiler::types::is_error(gate)) {
                    print_top_level_error(cs, gate, input);
                    return exit_code_for_kind(cs.evaluator().error_value_kind(gate));
                }
            }
            if (module_forms.empty() || module_forms.back() != '\n')
                module_forms.push_back('\n');
            std::string combined = module_forms + user_body;
            jit_input = prune_unused_prelude_defines(combined, combined.size() - user_body.size());
        } else {
            std::string prelude = build_lazy_oneshot_std_prelude(input);
            if (!prelude.empty()) {
                if (auto pre = cs.eval(prelude); !pre) {
                    std::println(std::cerr, "error: Soft oneshot std prelude failed: {}",
                                 pre.error().format_with_source(prelude));
                    return 1;
                }
            }
        }
    }
    // Issue #5687: diagnostics inside the inlined std prefix are library
    // code, not the user's; suppress them on the --jit face.
    std::uint32_t jit_prefix_lines = 0;
    if (jit_input.size() > input.size()) {
        const auto prefix_len = jit_input.size() - input.size();
        const auto lines =
            std::count(jit_input.begin(), jit_input.begin() + prefix_len, static_cast<char>(10));
        jit_prefix_lines = static_cast<std::uint32_t>(lines);
        cs.set_jit_type_warning_floor(jit_prefix_lines);
    }
// Quick test: compile empty function and call it
#ifdef AURA_HAVE_LLVM
    auto result = cs.exec_jit(jit_input);
    // Issue #5570: the manual PGO loop exports the observed profile
    // after the run; a failed program still keeps its partial feedback.
    if (!profile_out.empty() && !pgo_write_profile(profile_out, input)) {
        std::println(std::cerr, "warning: cannot write profile '{}'", profile_out);
    }
    if (!result) {
        // Issue #5766: a line in the user's text is reported against the
        // file, not the inlined std prefix (149 for the user's line 59).
        aura::diag::Diagnostic err = result.error();
        if (err.location.file_id == 0 && err.location.line > jit_prefix_lines)
            err.location.line -= jit_prefix_lines;
        std::println(std::cerr, "error: {}", err.format());
        // Issue #5241: same #5240 bucket as the eval faces.
        return exit_code_for_kind(err.kind);
    }
    if (aura::compiler::types::is_error(*result)) {
        print_top_level_error(cs, *result, input);
        return exit_code_for_kind(cs.evaluator().error_value_kind(*result));
    }
    if (!is_void(*result))
        std::println("{}", fmt_val(*result, cs));
    // Issue #4603: an error consumed by JIT-inlined display/write fails
    // the run, like the eval path's #4497 rule. `(car 5)` after the
    // non-pair deopt lands on aura_display_value's error arm, which
    // bumps the same counter the tree walker uses.
    // Issue #5241: use the kind that display path recorded, so a refusal
    // keeps the #5240 static bucket.
    if (aura_displayed_error_count() > 0) {
        const auto k = aura_displayed_error_kind();
        if (k != ::aura::scale::kMaskFF)
            return exit_code_for_kind(static_cast<aura::diag::ErrorKind>(k));
        return 1;
    }
    return 0;
#else
    std::println(std::cerr, "JIT not available — rebuild with LLVM");
    return 1;
#endif
}
static int run_cli_freeze(char** argv) {
    aura::compiler::CompilerService cs;
    std::ostringstream buf;
    buf << std::cin.rdbuf();
    auto input = buf.str();
    if (input.empty()) {
        std::println(std::cerr, "error: no input");
        return 1;
    }
    // Evaluate first (populates workspace env)
    auto result = cs.eval(input);
    if (!result) {
        std::println(std::cerr, "error: {}", result.error().format());
        return 1;
    }
    // Freeze: write source to snapshot file
    if (auto sf = aura::core::open_file(argv[2], "w")) {
        // #4936: a failed write or final flush used to report success.
        const bool wrote = std::fputs(input.c_str(), sf.get()) >= 0;
        if (!aura::core::close_file(sf) || !wrote) {
            std::println(std::cerr, "error: cannot write to {}", argv[2]);
            return 1;
        }
        std::println("frozen to {}", argv[2]);
    } else {
        std::println(std::cerr, "error: cannot write to {}", argv[2]);
        return 1;
    }
    return 0;
}
static aura::compiler::CliExitStatus run_cli_load(char** argv) {
    std::ifstream f(argv[2]);
    if (!f) {
        std::println(std::cerr, "error: cannot open {}", argv[2]);
        return 1;
    }
    std::string content((std::istreambuf_iterator<char>(f)), {});
    register_entry_file(argv[2], content);
    // Issue #6240 / #6241: the plain --load snapshot face is the default
    // Restricted face; ignore AURA_SANDBOX=off and keep host reads inside
    // the project/entry/tenant root.
    {
        if (const char* sb = ::aura::config::raw(::aura::config::Key::AURA_SANDBOX);
            sb && *sb && std::string_view(sb) == "off") {
            std::println(std::cerr,
                         "aura: ignoring AURA_SANDBOX=off; sandbox checks remain enabled "
                         "(preset=default, sandbox=restricted)");
            aura::compiler::security::apply_production_security_defaults(
                /*ignore_sandbox_off=*/true);
        }
        std::vector<std::string> roots{"."};
        if (const auto parent = std::filesystem::path(argv[2]).parent_path(); !parent.empty())
            roots.push_back(parent.string());
        if (const char* tenant_root = ::aura::config::raw(::aura::config::Key::AURA_TENANT_FS_ROOT);
            tenant_root && *tenant_root)
            roots.push_back(tenant_root);
        aura::compiler::security::set_read_scope(roots);
    }
    aura::compiler::CompilerService cs;
    // Issue #4848: --load is the script/denseness face, not the
    // production serve pipeline. The pack default (Forbidden) vetoed
    // ordinary forms the IR path cannot express (let-bound closures,
    // fiber:spawn lambdas, std bindings loaded after the gate) with a
    // generic internal error; the same scripts run under
    // AURA_PIPELINE_STRICT=0. Take that permissive walker face here,
    // exactly as --serve-async-bench does (#4844). Operators can still
    // pin a face explicitly via AURA_PIPELINE_STRICT.
    if (const char* strict = ::aura::config::raw(::aura::config::Key::AURA_PIPELINE_STRICT);
        !(strict && *strict))
        aura::compiler::set_tree_walker_fallback_policy(
            aura::compiler::TreeWalkerFallbackPolicy::Allow);
    // Soft oneshot std prelude (#4178–#4219) — same auto-load as -e/file,
    // now demand-loaded: only the std modules this program references are
    // evaluated (see build_lazy_oneshot_std_prelude).
    {
        std::string prelude = build_lazy_oneshot_std_prelude(content);
        if (!prelude.empty()) {
            if (auto pre = cs.eval(prelude); !pre) {
                std::println(std::cerr, "error: Soft oneshot std prelude failed: {}",
                             pre.error().format_with_source(prelude));
                return 1;
            }
            // Issue #4228: Soft TW std/math preds must resolve via TopCellLoad
            // for native filter/map (IR MakeClosure stubs return empty).
            cs.sync_soft_export_cells_for_ir();
        }
    }
    // Issue #4750: --load runs the same one-pass eval as the file entry
    // (aura program.aura). An error that escapes a top-level user call is
    // one located diagnostic with a non-zero exit status here too - the
    // old path printed the value formatter's <error> on stdout and exited
    // 0, so every harness that spawns Aura read a failed run as success.
    // #4465's file-mode gate is armed for the same root eval.
    cs.set_require_failure_is_diagnostic(true);
    cs.evaluator().end_startup_phase();
    const char* strict_env = ::aura::config::raw(::aura::config::Key::AURA_PIPELINE_STRICT);
    const std::string_view strict_v =
        strict_env ? std::string_view(strict_env) : std::string_view{};
    if (strict_v == "force-soa" || strict_v == "force_soa" || strict_v == "soa") {
        // Issue #4869: never split invalid source. Parse the whole file
        // first so unclosed lists, block comments, and malformed literals
        // fail with the same located diagnostic (and non-zero exit) as
        // the non-force-soa path instead of silently running a prefix.
        {
            aura::ast::ASTArena parse_arena;
            auto parse_alloc = parse_arena.allocator();
            aura::ast::StringPool parse_pool(parse_alloc);
            aura::ast::FlatAST parse_flat(parse_alloc);
            auto pr = aura::parser::parse_to_flat(content, parse_flat, parse_pool);
            if (!pr.success || pr.root == aura::ast::NULL_NODE) {
                std::println(std::cerr, "error: {}", pr.error.empty() ? "parse error" : pr.error);
                return 1;
            }
        }
        // Issue #4865: per-form eval so each define registers its value
        // cell before later forms lower. ForceSoa's value-define gate
        // would reject fiber:spawn/agent defines on the per-form path;
        // allow the walker for those forms (correct semantics, SoA only
        // for what the IR path can express).
        aura::compiler::set_tree_walker_fallback_policy(
            aura::compiler::TreeWalkerFallbackPolicy::Allow);
        for (auto& tf : split_top_level_forms_a(content)) {
            auto r = cs.eval(positioned_form(tf.line, tf.column, {}, tf.text, {}));
            bool loc_absolute = true; // Issue #4908: positioned eval
            // Issue #4899 follow-up: a top-level form's error value is a
            // located diagnostic, as on the whole-program --load face
            // (`(define x (car 5))`, `(f)` whose body fails). It used to
            // be dropped: no output, rc=0.
            if (r && aura::compiler::types::is_error(*r) && !aura::compiler::types::is_string(*r)) {
                aura::diag::Diagnostic d{cs.evaluator().error_value_kind(*r),
                                         cs.evaluator().soft_error_message(*r)};
                if (auto el = cs.evaluator().error_location(*r); recorded_loc(el))
                    d.location = *el; // #4916 module file / #4908 absolute
                else {
                    d.location = per_form_error_value_location(tf.text);
                    loc_absolute = false;
                }
                r = std::unexpected(std::move(d));
            }
            if (!r) {
                // Issue #4875: form-relative -> file coordinates (only the
                // per-form fallback location is form-relative now, #4908).
                // Issue #4916: a location in another file is already
                // in that file's coordinates.
                auto d = r.error();
                if (!loc_absolute && d.location.valid() && d.location.file_id == 0) {
                    if (d.location.line == 1 && d.location.column > 0 && tf.column > 1)
                        d.location.column += tf.column - 1;
                    d.location.line += tf.line - 1;
                }
                std::string ctx(static_cast<std::size_t>(tf.line - 1), '\n');
                ctx.append(static_cast<std::size_t>(tf.column - 1), ' ');
                ctx += tf.text;
                std::println(std::cerr, "error: {}", d.format_with_source(ctx));
                print_module_backtrace(d.location, tf.line, tf.column, tf.text);
                return 1;
            }
        }
        // Issue #4869: force-soa --load does not print the last form's
        // value; the other --load faces do not either.
        return aura_displayed_error_count() > 0 ? 1 : 0;
    }
    auto result = cs.eval(content);
    if (!result) {
        std::println(std::cerr, "error: {}", result.error().format_with_source(content));
        print_module_backtrace_at(result.error().location, cs.evaluator().file_resume_form(),
                                  content);
        return 1;
    }
    if (!is_void(*result))
        std::println("{}", fmt_val(*result, cs));
    // Issue #4497: an error value consumed by display/write outside try
    // already names itself on stderr and fails the run.
    return aura_displayed_error_count() > 0 ? 1 : 0;
}
static int run_cli_inspect_reflect(int argc, char** argv) {
    aura::compiler::CompilerService cs;
    std::string input;
    if (argc > 2) {
        input = argv[2];
    } else {
        std::getline(std::cin, input);
    }
    cs.set_strategy({.enable_inlining = true,
                     .enable_specialization = false,
                     .max_unroll = 3,
                     .verbose_inspect = true});
    auto result = cs.eval_ir(input);
    if (!result) {
        std::println(std::cerr, "error: {}", result.error().format_with_source(input));
    } else {
        std::println("result: {}", fmt_val(*result, cs));
    }
    // ── Environment dump ─────────────────────────────────────
    auto closures = cs.last_closures();
    auto cells = cs.last_cells();
    std::println("┌─ closures ({})", closures.size());
    for (auto& c : closures) {
        std::println("├ [{}] func[{}] '{}'", c.id, c.func_id, c.func_name);
        // Free variables (captured from enclosing scope)
        if (!c.func_free_vars.empty()) {
            std::println("│   free-vars:");
            for (std::size_t i = 0; i < c.func_free_vars.size() && i < c.env.size(); ++i) {
                std::println("│     {} : {}", c.func_free_vars[i], fmt_val(c.env[i], cs));
            }
        }
        // Parameters
        if (!c.func_params.empty()) {
            std::println("│   params:");
            for (auto& p : c.func_params) {
                std::println("│     {}", p);
            }
        }
        // Remaining env (non-free-var values)
        if (c.env.size() > c.func_free_vars.size()) {
            std::println("│   extra env slots:");
            for (std::size_t i = c.func_free_vars.size(); i < c.env.size(); ++i) {
                std::println("│     [{}] = {}", i, fmt_val(c.env[i], cs));
            }
        }
    }
    std::println("┌─ cells ({})", cells.size());
    for (auto& c : cells) {
        std::println("├ [{}] = {}", c.id, fmt_val(c.value, cs));
    }
    return result ? 0 : 1;
}
static int run_cli_env(int argc, char** argv) {
    aura::compiler::CompilerService cs;
    std::string input;
    if (argc > 2) {
        input = argv[2];
    } else {
        std::getline(std::cin, input);
    }
    auto result = cs.eval_ir(input);
    if (result) {
        std::println("result: {}", fmt_val(*result, cs));
    } else {
        std::println(std::cerr, "error: {}", result.error().format_with_source(input));
    }
    auto closures = cs.last_closures();
    auto cells = cs.last_cells();
    for (auto& c : closures) {
        std::println("closure [{}] = func[{}] '{}'", c.id, c.func_id, c.func_name);
        for (std::size_t i = 0; i < c.env.size(); ++i) {
            auto label = i < c.func_free_vars.size() ? c.func_free_vars[i] : std::format("[{}]", i);
            std::println("  {} = {}", label, fmt_val(c.env[i], cs));
        }
    }
    for (auto& c : cells) {
        std::println("cell [{}] = {}", c.id, fmt_val(c.value, cs));
    }
    return result ? 0 : 1;
}
static int run_cli_env_json(int argc, char** argv) {
    aura::compiler::CompilerService cs;
    std::string input;
    if (argc > 2) {
        input = argv[2];
    } else {
        std::getline(std::cin, input);
    }
    auto result = cs.eval_ir(input);
    auto closures = cs.last_closures();
    auto cells = cs.last_cells();
    std::println("{{\"status\":\"{}\",\"result\":{},\"closures\":[", result ? "ok" : "error",
                 result ? fmt_val(*result, cs) : std::string("null"));
    for (std::size_t i = 0; i < closures.size(); ++i) {
        auto& c = closures[i];
        std::println("  {{\"id\":{},\"func_id\":{},\"func\":\"{}\",", c.id, c.func_id, c.func_name);
        std::println("   \"env\":[");
        for (std::size_t j = 0; j < c.env.size(); ++j) {
            auto label = j < c.func_free_vars.size() ? c.func_free_vars[j] : std::format("[{}]", j);
            std::println("    {{\"name\":\"{}\",\"value\":{}}}{}", label, fmt_val(c.env[j], cs),
                         j + 1 < c.env.size() ? "," : "");
        }
        std::println("   ]}}{}", i + 1 < closures.size() ? "," : "");
    }
    std::println("],\"cells\":[");
    for (std::size_t i = 0; i < cells.size(); ++i) {
        std::println("  {{\"id\":{},\"value\":{}}}{}", cells[i].id, fmt_val(cells[i].value, cs),
                     i + 1 < cells.size() ? "," : "");
    }
    std::println("]}}");
    return result ? 0 : 1;
}
static int run_cli_evo_explain(int argc, char** argv) {
    static const bool enabled = []() {
        const char* e = ::aura::config::raw(::aura::config::Key::AURA_OBS);
        return e && (e[0] == '1' || e[0] == 't' || e[0] == 'T');
    }();
    if (!enabled) {
        std::println(std::cerr, "evo-explain: disabled (set AURA_OBS=1 to enable)");
        return 0;
    }
    aura::compiler::CompilerService cs;
    cs.set_session_id("evo-explain");
    std::string input;
    if (argc > 2) {
        input = argv[2];
    } else {
        std::getline(std::cin, input);
    }
    // Run the program so the metrics are populated.
    auto _ = cs.eval_ir(input);
    auto snap = cs.snapshot();
    // Issue #62 Iter 3: dump the snapshot via the helper in
    // observability_json.cpp → to_json (aura-reflect / Wave A1).
    std::println("{}", snapshot_to_json(snap));
    return 0;
}
struct CliPrep {
    int status = -1;
    int num_workers = 0;
};
static CliPrep prepare_cli_runtime(int& argc, char** argv) {
    CliPrep prep;
    // Issue #2076 / #2053: production security defaults before any runtime:
    //   AURA_SANDBOX → Restricted (default) | off | strict
    //   AURA_MULTI_TENANT=1 → Strict
    //   TypedMutationAudit Full (AURA_TYPED_AUDIT override)
    //   AURA_MUTATION_AUDIT_WAL / AURA_PERSIST_DIR → enable WAL
    // Dev/test: AURA_SANDBOX=off restores Off + Sampled audit.
    aura::compiler::security::apply_production_security_defaults();
    // Issue #2955: production startup strong-symbol ABI self-check for
    // steal-complete / fiber evaluator_id / mutation held / depth-from-ptr.
    // Soft / AURA_SANDBOX=off / unit light-link: no-op. Production defaults
    // with missing strong hooks → abort (never multi-worker with weak no-ops).
    aura_runtime_require_production_abi_c();
    // Issue #3098: production multi-worker Ready must refuse Soft fall-through.
    // AND-s strong ABI + production_defaults_active. Only for actual
    // multi-worker entries (--serve-async / --worker-threads /
    // --concurrent-metrics). CLI eval / P0 / Soft sandbox stay on the
    // single-worker ABI check above (returns true under Soft without abort).
    //
    // Issue #4047 Soft Ready: when Soft / !production_defaults_active
    // (production_abi_selfcheck_required() == false), do NOT call
    // aura_runtime_require_production_multi_worker — that would FATAL with
    // fail_bits=0x10 only. Enter serve-async under an honest Soft Ready
    // profile (fiber/epoll unchanged). Production path unchanged: when
    // selfcheck is required, multi-worker Ready still aborts on Soft.
    // Do NOT latch g_production_multi_worker_latched on the Soft path.
    bool multi_worker_entry = false;
    for (int i = 1; i < argc; ++i) {
        const std::string_view a(argv[i]);
        if (a == "--serve-async" || a == "--concurrent-metrics" || a == "--serve-async-bench" ||
            a == "--worker-threads" || a.starts_with("--worker-threads=")) {
            multi_worker_entry = true;
            break;
        }
    }
    if (multi_worker_entry) {
        if (aura::serve::production_abi_selfcheck_required()) {
            aura_runtime_require_production_multi_worker_c();
        } else {
            // Soft Ready banner once. Wording avoids aura-build Soft Ready
            // refuse fingerprints ("production multi-worker Ready self-check
            // failed", exact "Soft (AURA_SANDBOX=off)", "fail_bits=") so
            // consumers can stamp serve_mode=async from measurement only.
            static bool soft_ready_logged = false;
            if (!soft_ready_logged) {
                soft_ready_logged = true;
                // Keep profile tag (#4047/#4048) for CI AC1 needle; mention #4053/#4054 in body.
                std::fprintf(
                    stderr,
                    "aura: Soft Ready profile (#4047/#4048): Soft serve-async denseness "
                    "(fiber:spawn/join + async http-post #4053/#4054) under Soft contracts — NOT "
                    "production multi-worker Ready. Auto workers=1 for shared-Evaluator "
                    "safety; --worker-threads=N opts into multi-worker. Do not stamp "
                    "production Ready / production_defaults from this path.\n");
                std::fflush(stderr);
            }
            // Non-aborting ABI observability already ran via
            // aura_runtime_require_production_abi_c() above.
        }
    }
    // ── Parse common flags ───────────────────────────────
    int num_workers = 0;
    int arg_start = 1;
    // Check for --no-arena flag
    for (int i = 1; i < argc; ++i) {
        if (std::string_view(argv[i]) == "--no-arena") {
            g_use_arena = false;
            break;
        }
    }
    // Initialize TL arena (Issue #900: destroy at process exit)
    if (g_use_arena) {
        tl_arena_init(&g_tl_arena);
        std::atexit([] { tl_arena_destroy(&g_tl_arena); });
    }
    // Check for --worker-threads flag before the mode argument
    auto parse_worker_threads = [&]() {
        for (int i = 1; i < argc; ++i) {
            std::string_view a(argv[i]);
            if (a == "--worker-threads" && i + 1 < argc) {
                num_workers = std::atoi(argv[i + 1]);
                return i; // return index of --worker-threads
            }
            if (a.starts_with("--worker-threads=")) {
                num_workers = std::atoi(a.data() + ::aura::scale::kSeventeen);
                return i;
            }
        }
        return -1;
    };
    // Issue #677: HTTP health/metrics (AURA_HTTP_PORT or --health-port).
    auto parse_health_port = [&]() -> int {
        int port = aura::serve::http::port_from_env();
        for (int i = 1; i < argc; ++i) {
            const std::string_view a(argv[i]);
            if (a == "--health-port" && i + 1 < argc) {
                port = std::atoi(argv[i + 1]);
                break;
            }
            if (a.starts_with("--health-port=")) {
                port = std::atoi(a.data() + 13);
                break;
            }
        }
        return port;
    };
    const int health_port = parse_health_port();
    if (health_port > 0) {
        static std::atomic<bool> health_ready{true};
        aura::serve::http::HealthConfig cfg;
        cfg.ready = &health_ready;
        cfg.metrics_prometheus = [] { return aura::serve::prometheus_scheduler_metrics(); };
        cfg.runtime_resolved = [] { return aura::serve::http::runtime_c_resolved(); };
        aura::serve::http::start_health_server(health_port, cfg);
        static int health_atexit =
            (std::atexit(+[]() { aura::serve::http::stop_health_server(); }), 0);
        (void)health_atexit;
    }
    if (argc > 1 && std::string_view(argv[1]) == "--health-server") {
        prep.status = run_cli_health_server(argc, argv, health_port);
        return prep;
    }
    // #5063: this return used to be unconditional, so --worker-threads was
    // never stripped and num_workers stayed 0. `aura --worker-threads N
    // --load file` then fell through to the oneshot parser, which skipped
    // the flag and rejected --load as unknown. serve-async / bench never
    // saw an explicit worker count either.
    int wt_idx = parse_worker_threads();
    if (wt_idx >= 0) {
        // Shift remaining args to remove --worker-threads. Compact from the
        // flag's own slot (not from argv[1]): the old loop left argv[1]
        // untouched, so `aura --serve-async-bench file --worker-threads=2`
        // kept the flag as argv[1] and the following mode argument was
        // rewritten over --serve-async-bench ("cannot open
        // '--serve-async-bench'"). Both placements now dispatch normally,
        // which also makes the bench banner's --worker-threads=N opt-in
        // (#4877 / #4048) real.
        const int remove_count = (std::string_view(argv[wt_idx]) == "--worker-threads") ? 2 : 1;
        int dst = wt_idx;
        for (int i = wt_idx + remove_count; i < argc; ++i)
            argv[dst++] = argv[i];
        argv[dst] = nullptr;
        argc = dst;
    }
    prep.num_workers = num_workers;
    return prep;
}
// Issue #5170: --serve / --inspect / --typecheck / --ir / --query are tool
// modes, not "must be argv[1]". Options (--preset, --grant, --deny, --quiet)
// may precede them. Two modes is an error; the old chain kept argv[1] and
// dropped the other without a word.
static bool cli_tool_mode(std::string_view a) {
    // Issue #5673: --jit sits beside --ir in the help and must accept the
    // same leading --preset/--grant/--deny/--quiet options.
    return a == "--serve" || a == "--inspect" || a == "--dump-ir" || a == "--typecheck" ||
           a == "--ir" || a == "--query" || a == "--emit-c" || a == "--emit-binary" ||
           a == "--doctor" || a == "--jit" || a == "--jit-session";
}
static bool cli_dispatch_mode(std::string_view a) {
    return cli_tool_mode(a) || a == "--serve-async" || a == "--concurrent-metrics" ||
           a == "--serve-async-bench" || a == "--query-and-fix" || a == "--auto-fix" ||
           a == "--fmt" || a == "--unparse" || a == "--write" || a == "--cache" ||
           a == "--cache-open" || a == "--strategy" || a == "--hot-swap" || a == "--jit-session" ||
           a == "--jit" || a == "--freeze" || a == "--load" || a == "--emit-binary" ||
           a == "--emit-c" || a == "--env" || a == "--env-json" || a == "--evo-explain" ||
           a == "--migrate-if" || a == "--migrate-std";
}
// 0 = not one of the options that may sit in front of a tool mode.
// 1 = drop this token. 2 = drop this token and the following value.
static int cli_leading_option(std::string_view a) {
    if (a == "--quiet" || a == "--no-arena" || a == "--keep-going" || a == "--strict-types" ||
        a.starts_with("--preset=") || a.starts_with("--grant=") || a.starts_with("--deny=") ||
        a.starts_with("--worker-threads=") || a.starts_with("--health-port="))
        return 1;
    if (a == "--preset" || a == "--grant" || a == "--deny" || a == "--worker-threads" ||
        a == "--health-port" || a == "-e" || a == "--eval" || a == "--allow")
        return 2;
    return 0;
}
// Move the single tool mode to argv[1] so the existing dispatch (which keys
// off argv[1]) runs. --serve keeps the options; its launcher parses them.
// The other modes take a positional in argv[2], so the options are removed
// instead of being read as the program.
static int normalize_tool_mode(int& argc, char** argv) {
    struct Hit {
        int index = -1;
        std::string_view name;
    };
    Hit first, second;
    int count = 0;
    for (int i = 1; i < argc; ++i) {
        const std::string_view a(argv[i]);
        const int skip = cli_leading_option(a);
        if (skip == 2 && i + 1 < argc) {
            ++i;
            continue;
        }
        if (skip == 1)
            continue;
        if (!cli_tool_mode(a))
            continue;
        if (count == 0)
            first = Hit{i, a};
        else if (count == 1)
            second = Hit{i, a};
        ++count;
    }
    if (count > 1) {
        std::println(std::cerr, "error: conflicting modes '{}' and '{}'", first.name, second.name);
        std::println(std::cerr, "hint: 'aura --help' for usage");
        return 1;
    }
    if (count == 0)
        return 0;
    if (argc > 1) {
        const std::string_view head(argv[1]);
        if (head != first.name && cli_dispatch_mode(head)) {
            std::println(std::cerr, "error: conflicting modes '{}' and '{}'", head, first.name);
            std::println(std::cerr, "hint: 'aura --help' for usage");
            return 1;
        }
    }
    if (first.index != 1) {
        char* mode = argv[first.index];
        for (int i = first.index; i > 1; --i)
            argv[i] = argv[i - 1];
        argv[1] = mode;
    }
    // Issue #5560: --emit-c / --emit-binary keep --preset / --grant / --deny
    // the way --serve and --ir do. Stripping them made the image ignore the
    // capability set the interpreter would have used.
    if (first.name == "--serve" || first.name == "--ir" || first.name == "--emit-c" ||
        first.name == "--emit-binary" || first.name == "--jit" || first.name == "--jit-session")
        return 0;
    int dst = 2;
    for (int i = 2; i < argc; ++i) {
        const std::string_view a(argv[i]);
        const int skip = cli_leading_option(a);
        if (skip == 2) {
            if (i + 1 < argc)
                ++i;
            continue;
        }
        if (skip == 1)
            continue;
        argv[dst++] = argv[i];
    }
    argv[dst] = nullptr;
    argc = dst;
    return 0;
}
static int aura_main(int argc, char* argv[]) {
    // Issue #5965: --no-jit is a modifier for every face (file / run /
    // serve / --preset prod). Write AURA_JIT=0 before any service is
    // constructed and drop the token so the face parsers see a plain
    // command line.
    for (int i = 1; i < argc; ++i) {
        if (std::string_view(argv[i]) != "--no-jit")
            continue;
        ::aura::config::set_override(::aura::config::Key::AURA_JIT, "0");
        for (int j = i; j + 1 < argc; ++j)
            argv[j] = argv[j + 1];
        --argc;
        --i;
    }
    // Issue #5907: `aura run` is the long-lived project-server face. Its
    // webhook/WS fibers publish and apply under one process-wide Moving
    // densify window; one fiber's rebind can leave that window red and every
    // later closure apply is fail-closed forever. Moving compaction is a
    // performance optimization, not semantics: opt the project-server face
    // out by default, while `aura test`/`-e`/one-shot evaluation keep it.
    if (argc > 1 && std::string_view(argv[1]) == "run" &&
        ::getenv("AURA_ARENA_MOVING_COMPACT") == nullptr) {
        ::setenv("AURA_ARENA_MOVING_COMPACT", "0", 0);
    }
    // Issue #5907: the CLI thread backend creates one native std::thread per
    // fired fiber. The libstdc++ default 8 MiB stack dominates RSS when an
    // HTTP server fires hundreds of short connection fibers; 4 MiB keeps the
    // evaluator's thin frames safe while halving that high-water.
    {
        ::pthread_attr_t attr{};
        if (::pthread_attr_init(&attr) == 0) {
            if (::pthread_attr_setstacksize(&attr, 4U * 1024U * 1024U) == 0)
                (void)::pthread_setattr_default_np(&attr);
            (void)::pthread_attr_destroy(&attr);
        }
    }
    // Issue #5245: parse every AURA_* knob once before any module reads it.
    ::aura::config::initialize();
    // Issue #6139: production warns once about TestOnly switches in the env.
    for (const auto& config_entry : ::aura::config::entries()) {
        if (::aura::config::tier(config_entry.key) == ::aura::config::ConfigTier::TestOnly &&
            ::aura::config::is_set(config_entry.key)) {
            std::println(stderr,
                         "aura: warning: test-only switch {} is set in this process; "
                         "production deployments should leave it unset",
                         config_entry.name);
        }
    }
    // Issue #137: register an atexit handler that frees the
    // runtime's hash tables. The `hash` primitive in the
    // evaluator creates these via FlatHashTable::create; they
    // are normally only freed by (gc-heap). Test scripts that
    // create a hash and exit without calling gc-heap (e.g. all
    // 33 hash tests in tests/run-tests.sh) would otherwise
    // leak them, which LeakSanitizer flags as test failures.
    // aura_reset_runtime also clears the string/float pools
    // and JIT caches, so it's the canonical cleanup point.
    static int dummy = (std::atexit(+[]() { aura_reset_runtime(); }), 0);
    (void)dummy;
    // Issue (lyapunov-fact demo 2026-07-28): force line-buffered stdout
    // so the REPL runner (which reads stdout one line at a time via
    // readline + select with a 30s timeout) sees each response
    // immediately when stdin is a long-running pipe. Default block
    // buffering (when stdout is not a TTY) waits for buffer full or
    // stdin EOF before flushing, so the runner times out.
    std::setvbuf(stdout, nullptr, _IOLBF, 0);
    // Issue #2772: denseness multi-process — child (shell …) only inherits
    // *exported* env. Span runners often set AURA_BIN as a non-exported
    // shell variable; seed process environ from self path so getenv and
    // child shells see the absolute binary (avoids "aura: not found" / 127).
    aura::compiler::paths::ensure_aura_bin_environ(argc > 0 ? argv[0] : nullptr);
    // Issue #5155: `aura lsp` returns from the front door, before
    // prepare_cli_runtime used to install this handler. A stack overflow
    // in the language server then died with an empty stderr.
    aura::core::install_fatal_signal_handlers();
    // Issue #4913: aura new / run / test / help and `soft --load`.
    if (auto rc = front_door(argc, argv))
        return *rc;
    const CliPrep prep = prepare_cli_runtime(argc, argv);
    if (prep.status >= 0)
        return prep.status;
    const int num_workers = prep.num_workers;
    // #5066: --load fiber bodies are OS threads. A positive --worker-threads
    // caps how many of those bodies run at once. 0 stays unlimited.
    aura_set_cli_fiber_body_limit(num_workers);
    // Issue #5170: `aura --preset dev --serve` is the same mode as
    // `aura --serve --preset dev`. Two tool modes name the conflict.
    if (const int mode_rc = normalize_tool_mode(argc, argv); mode_rc != 0)
        return mode_rc;
    // ── --serve-async: fiber-based async JSON-line protocol ─
    // Uses ucontext fibers + epoll for non-blocking multi-session support.
    // Same JSON-line protocol as --serve, but with non-blocking I/O.
    if (argc > 1 && std::string_view(argv[1]) == "--serve-async")
        return run_cli_serve_async(num_workers);
    // ── --concurrent-metrics: run concurrency benchmark and dump metrics ─
    // Spawns fibers under various load patterns and prints scheduler metrics.
    // Usage: ./build/aura --concurrent-metrics [--worker-threads=N]
    if (argc > 1 && std::string_view(argv[1]) == "--concurrent-metrics")
        return run_cli_concurrent_metrics(num_workers);
    // ── --serve-async-bench: run bench.aura in serve-async mode ─
    // Loads and evaluates an Aura file directly in the serve-async runtime,
    // enabling fiber:spawn parallelism without going through the JSON protocol.
    // Usage: ./build/aura --serve-async-bench tests/bench.aura
    if (argc > 1 && std::string_view(argv[1]) == "--serve-async-bench")
        return run_cli_serve_async_bench(argc, argv, num_workers);
    // ── --serve: persistent JSON-line compile-fix loop ─────────
    // Each line of output is JSON. Agent reads with JSON.parse(line).
    // Messages: ok, error, fix, fixed, fix-fail
    if (argc > 1 && std::string_view(argv[1]) == "--serve")
        return run_sync_serve_from_args(argc, argv);
    // ── --ir: lower to IR and execute ─────────────────────────────
    if (argc > 1 && std::string_view(argv[1]) == "--ir")
        return run_cli_ir(argc, argv);
    // ── --dump-ir: dump IR with 3-tier escape analysis tags (#5735)
    if (argc > 1 && std::string_view(argv[1]) == "--dump-ir")
        return run_cli_dump_ir(argc, argv);
    // ── --inspect: evaluate and dump compiler state as JSON ───────
    // Usage: ./aura --inspect [mode] [cache-file]
    //   echo '(+ 1 2)' | ./aura --inspect
    //   ./aura --inspect cache-open out.abc
    if (argc > 1 && std::string_view(argv[1]) == "--inspect")
        return run_cli_inspect_state(argc, argv);
    // ── --query: run AuraQuery on parsed AST ─────────────────────
    if (argc > 2 && std::string_view(argv[1]) == "--query")
        return run_cli_query(argc, argv);
    // ── --query-and-fix: query + transform on parsed AST ─────────
    // Issue #3352: offline throwaway FlatAST — no Evaluator is attached
    // (query_and_fix ev=nullptr). Do not hand this mutated tree to a live
    // Evaluator without full re-bind / re-load; in-process hosts pass &ev.
    if (argc > 3 && std::string_view(argv[1]) == "--query-and-fix")
        return run_cli_query_and_fix(argc, argv);
    // ── --typecheck: run compile-time type checking ────────────
    if (argc > 1 && std::string_view(argv[1]) == "--typecheck")
        return run_cli_typecheck(argc, argv);
    // ── --auto-fix: run built-in optimization fixes ──────────────
    // Issue #3352: offline throwaway FlatAST — run_all(ev=nullptr).
    // Subsequent lower_to_ir is a fresh IR build, not an Evaluator handoff.
    // Do not pass this mutated FlatAST into a live Evaluator without re-load.
    if (argc > 1 && std::string_view(argv[1]) == "--auto-fix")
        return run_cli_auto_fix(argc, argv);
    // ── --fmt / --unparse: parse, format (reindent), output ─────
    // Usage: ./aura --fmt file.aura    → stdout
    //        ./aura --fmt -i file.aura  → in-place rewrite
    //        ./aura --fmt --check file.aura → CI mode (exit 1 if unformatted)
    if (argc > 1 &&
        (std::string_view(argv[1]) == "--fmt" || std::string_view(argv[1]) == "--unparse"))
        return run_cli_fmt(argc, argv);
    // ── --migrate-if: rewrite (if C T E1 E2 ...) for #5676 (#5752) ─
    // Usage: ./aura --migrate-if [--write] PATH...
    if (argc > 1 && std::string_view(argv[1]) == "--migrate-if")
        return cli_migrate_if::run(argc, argv);
    // ── --migrate-std: rewrite require "std/<moved>" (#5814) ─
    // Usage: ./aura --migrate-std [--write] PATH...
    if (argc > 1 && std::string_view(argv[1]) == "--migrate-std")
        return cli_migrate_std::run(argc, argv);
    // ── --write: write stdin content to file ──────────────────────
    // Usage: ./aura --write <file>
    if (argc > 2 && std::string_view(argv[1]) == "--write")
        return run_cli_write(argv);
    // ── --cache: parse stdin and write FlatAST+StringPool+IR cache file ─
    // Usage: echo '(+ 1 2)' | ./aura --cache out.abc
    // Parses stdin to FlatAST, lowers to IR, writes cache (with IR), then evaluates.
    if (argc > 2 && std::string_view(argv[1]) == "--cache")
        return run_cli_cache(argc, argv);
    // ── --cache-open: load and inspect a cache file ───────────────
    // Usage: ./aura --cache-open out.abc
    // Prints cache stats (AST + IR if available).
    if (argc > 2 && std::string_view(argv[1]) == "--cache-open")
        return run_cli_cache_open(argv);
    // ── --strategy: set eval strategy before executing ─────────────
    // Usage: echo '(let ...)' | ./aura --strategy 'max_unroll=5' --ir
    if (argc > 1 && std::string_view(argv[1]) == "--strategy")
        return run_cli_strategy(argc, argv);
    // ── --hot-swap: replace function in cached IR module with new code ─
    // First call seeds the cache like --ir; subsequent calls hot-swap.
    if (argc > 1 && std::string_view(argv[1]) == "--hot-swap")
        return run_cli_hot_swap(argc, argv);
    // ── --jit-session: many exec_jit calls in ONE CompilerService ──
    // Issue #4569: the JIT cache only pays off across calls, and
    // `--jit` runs one. Each stdin line is one program (exec_jit);
    // lines starting with ";;" are directives:
    //   ;;invalidate NAME  — rebind cascade entry (invalidate_function)
    //   ;;storm NAME [N]   — deopt-storm policy notes, N defaults to the
    //                        threshold (#4600; next compile drops speculation)
    //   ;;stats            — "compiles=N <jit-assume stats>"
    //   ;;events           — assumption invalidation events
    //   ;;ir NAME          — optimized LLVM IR of NAME (#4570)
    //   ;;floatpool        — JIT float-pool size (#4570)
    // Output: one line per program (value or "error: ...").
    if (argc > 1 && std::string_view(argv[1]) == "--jit-session")
        return run_cli_jit_session(argc, argv);
    // ── --jit: compile and execute via LLVM ORC JIT ─────────────
    if (argc > 1 && std::string_view(argv[1]) == "--jit")
        return run_cli_jit(argc, argv);
    // ── --freeze: write the program source to a snapshot file ───
    // Usage: echo '(define (f x) (+ x 1))(display (f 41))' | ./aura --freeze out.aura
    // Then:  ./aura --load out.aura
    // The file is source text for --load. A binary IR cache is
    // `aura --cache out.abc`, opened with `aura --cache-open out.abc`.
    if (argc > 2 && std::string_view(argv[1]) == "--freeze")
        return run_cli_freeze(argv);
    // ── --load: load and run a frozen snapshot ───────────────────
    // Usage: ./aura --load frozen.aura
    if (argc > 2 && std::string_view(argv[1]) == "--load")
        return run_cli_load(argv);
    // ── --emit-binary: compile to a standalone native binary ────
    // Usage: echo '(+ 1 2)' | ./aura --emit-binary myapp
    //
    // Pipeline (#5562):
    //   1. The same front end as --emit-c (prelude, grants, refusals)
    //   2. One C17 translation unit
    //   3. cc links that unit with lib/rt (libaura_rt)
    //
    // A missing compiler or a failed cc exits 1. LLVM is not used.
    if (argc > 1 &&
        (std::string_view(argv[1]) == "--doctor" || std::string_view(argv[1]) == "doctor"))
        return run_cli_doctor();
    if (argc > 1 && std::string_view(argv[1]) == "--emit-c")
        return emit_c_translation(argc, argv);
    if (argc > 2 && std::string_view(argv[1]) == "--emit-binary")
        return emit_standalone_binary(argc, argv);
    // ── --inspect: eval with full runtime reflection dump ────────
    if (argc > 1 && std::string_view(argv[1]) == "--inspect")
        return run_cli_inspect_reflect(argc, argv);
    // ── --env: compact cell/closure state dump ───────────────────
    if (argc > 1 && std::string_view(argv[1]) == "--env")
        return run_cli_env(argc, argv);
    // ── --env-json: machine-readable JSON env dump ────────────────
    if (argc > 1 && std::string_view(argv[1]) == "--env-json")
        return run_cli_env_json(argc, argv);
    // ── --evo-explain: emit a JSON snapshot of the observability
    // state (Issue #62 Iter 3). Runs the program (argv[2] or
    // stdin), then dumps CompilerSnapshot via the reflect
    // framework's auto_to_json. Off by default; set AURA_OBS=1
    // to enable.
    if (argc > 1 && std::string_view(argv[1]) == "--evo-explain")
        return run_cli_evo_explain(argc, argv);
    return run_oneshot_or_file(argc, argv, num_workers);
}
// Issue #4936 (Core Guidelines E.12 / bugprone-exception-escape): an exception
// that escapes main calls std::terminate with no message. Report it and exit
// with EX_SOFTWARE (70) instead.
namespace {
#if defined(__GNUC__) || defined(__clang__)
__attribute__((constructor(101)))
#endif
void aura_early_memory_policy_init() noexcept {
#if defined(__linux__) && defined(PR_SET_THP_DISABLE)
    // Issue #6339: disable Linux transparent huge pages as early as possible
    // (before C++/LLVM static constructors touch the heap) so sparse 4 KiB
    // arena allocations under THP=always do not pin 2 MiB huge pages
    // (overridable via AURA_ALLOW_THP=1).
    const char* allow_thp = std::getenv("AURA_ALLOW_THP");
    if (!(allow_thp != nullptr && allow_thp[0] == '1' && allow_thp[1] == '\0')) {
        (void)::prctl(PR_SET_THP_DISABLE, 1, 0, 0, 0);
    }
#endif
#if defined(__GLIBC__) && defined(M_MMAP_THRESHOLD) && defined(M_TRIM_THRESHOLD)
    // Issue #6339: pin glibc M_MMAP_THRESHOLD / M_TRIM_THRESHOLD (default
    // 128 KiB, overridable via AURA_MALLOC_MMAP_THRESHOLD_KB; 0 keeps glibc
    // dynamic behavior). Explicit mallopt() disables dynamic threshold
    // ratcheting up to 32 MiB so burst buffers munmap() back to the OS on
    // free() instead of fragmenting multi-arena heaps.
    int mmap_kb = 128;
    if (const char* env_mmap = std::getenv("AURA_MALLOC_MMAP_THRESHOLD_KB")) {
        char* end = nullptr;
        const long parsed = std::strtol(env_mmap, &end, 10);
        if (end != env_mmap && *end == '\0' && parsed >= 0 && parsed <= 32768)
            mmap_kb = static_cast<int>(parsed);
    }
    if (mmap_kb > 0) {
        const int bytes = mmap_kb * 1024;
        (void)::mallopt(M_MMAP_THRESHOLD, bytes);
        (void)::mallopt(M_TRIM_THRESHOLD, bytes);
    }
#endif
#if defined(__GLIBC__) && defined(M_ARENA_MAX)
    // Issue #6016: the thread fiber backend can create one OS thread per
    // fiber (50 WS -> ~100 threads). glibc's default arena cap (8*nproc)
    // gives those short-lived threads one 64 MiB malloc arena each, which
    // retained multi-GB RSS / exhausted AURA_HEAP_MAX in the server soak.
    // Keep a small bounded arena pool; an explicit override remains
    // available for operators.
    int arena_max = 2;
    if (const char* env_arena = std::getenv("AURA_MALLOC_ARENA_MAX")) {
        const long parsed = std::strtol(env_arena, nullptr, 10);
        if (parsed >= 1 && parsed <= ::aura::scale::kOneTwentyEight)
            arena_max = static_cast<int>(parsed);
    }
    (void)::mallopt(M_ARENA_MAX, arena_max);
#endif
}
} // namespace

int main(int argc, char* argv[]) {
    ::aura::boot_timing::mark_process_entry();
    ::aura::core::begin_startup_phase();
    try {
        const int rc = aura_main(argc, argv);
        ::aura::core::end_startup_phase();
        ::aura::boot_timing::emit_exit_timeline_once();
        return rc;
    } catch (const std::exception& e) {
        ::aura::core::eprintln_nothrow("aura: fatal: uncaught exception: {}", e.what());
    } catch (...) {
        ::aura::core::eprintln_nothrow("aura: fatal: uncaught non-standard exception");
    }
    return 70;
}
