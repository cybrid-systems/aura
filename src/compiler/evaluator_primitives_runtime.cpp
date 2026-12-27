// evaluator_primitives_runtime.cpp — P0 step 26: equal? / gensym / apply / display / format / error
// / check-* primitives aura.compiler.evaluator module partition; registered via
// evaluator_primitives_registry.cpp.

module;
#include "core/scale_constants.hh"

#include "compiler/locked_string_heap.hh" // Issue #4717: StringPoolView
#include "primitives_detail.h"
#include "runtime_shared.h"
#include "compiler/process_exit.hh"        // Issue #5436: exit status for the drain
#include "float_repr.hh"                   // Issue #4468
#include "compiler/generic_error_words.hh" // #4936 B4 constexpr error tokens
#include "core/sandbox.hh"                 // Issue #5175: JIT pair face for apply
#include "core/provenance_tracker.hh"      // Issue #5175: multi_tenant_env_active()

module aura.compiler.evaluator;

import std;
import aura.compiler.evaluator_pure;
import aura.compiler.value;
import aura.diag; // Issue #5241: shared "kind: message" head for display errors

// Issue #4603: JIT-inlined display error arm (aura_jit_runtime.cpp). The
// evaluator owns error_values_ + the #4497 displayed-error counter.
extern "C" void aura_set_jit_error_display(void (*fn)(void*, std::int64_t), void* user);
// Issue #5176: JIT display of a vector walks this evaluator's vector heap.
// emit receives each element word. Return 1 when the slot exists (even if
// empty), 0 when the index is not a live vector.
extern "C" void aura_set_jit_vector_walk(int (*fn)(void* user, std::int64_t vec_word,
                                                   void (*emit)(std::int64_t elem, void* ctx),
                                                   void* ctx),
                                         void* user);
// Issue #2575: vector slots hold evaluator-heap strings. Display reads the
// JIT pool, so the walk re-interns the bytes before the element is printed.
extern "C" std::int64_t aura_alloc_string(const char* s);
extern "C" std::int64_t aura_alloc_string_len(const char* bytes, std::size_t len);
// Issue #5558: JIT catch (Local operands[2]==1) asks the owner for the cause.
extern "C" void aura_set_jit_error_cause(std::int64_t (*fn)(void*, std::int64_t), void* user);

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
using types::as_symbol_idx;
using types::as_vector_idx;
using types::EvalValue;
using types::is_bool;
using types::is_cell;
using types::is_closure;
using types::is_error;
using types::is_float;
using types::is_hash;
using types::is_imm_hash;
using types::is_imm_vector;
using types::is_int;
using types::is_pair;
using types::is_primitive;
using types::is_string;
using types::is_symbol;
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

using aura::compiler::pure::is_truthy;

namespace {
    // Issue #4497: errors consumed by display/write outside try. The file
    // runner (main.cpp) reads this to exit 1.
    std::atomic<std::uint64_t> g_displayed_errors{0};
    // Issue #5241: kind of the last displayed error (255 = none), so the
    // run's exit code uses the structured kind instead of a fixed 1.
    std::atomic<std::uint8_t> g_displayed_error_kind{::aura::scale::kMaskFF};

    // Returns false when the cause string is another principal's slot.
    // IsolationDeny is already recorded; the caller must not print the
    // bytes and must return the reader deny shape instead.
    // Issue #4691: error_values_ stores the caller value verbatim, so the
    // cause can name a foreign stamped string. Same fence as format,
    // before any byte copy. Soft/Off returns inside the consult.
    [[nodiscard]] bool note_displayed_error(Evaluator& ev, const EvalValue& v,
                                            std::string_view op) {
        std::string msg = "runtime error";
        const auto idx = types::as_error_idx(v);
        if (idx < ev.error_values_.size() && types::is_string(ev.error_values_[idx])) {
            const auto sidx = types::as_string_idx(ev.error_values_[idx]);
            if (!ev.inrange_string_tenant_allows(sidx, /*required_effects=*/0, op))
                return false;
            msg = ev.copy_string_heap_at(sidx);
        }
        // Issue #4909: in a program file, name where the error was produced
        // ("error: main.aura:3:11: car: not a pair"). The REPL and -e keep
        // the legacy unlocated line.
        std::string where;
        if (ev.require_failure_is_diagnostic()) {
            if (auto loc = ev.error_location(v))
                where = loc->format() + ": ";
        }
        // Issue #5241: the display face names the same category as the
        // located diagnostic face (type error: car: not a pair, not the
        // bare cause), read from the structured kind of the error value.
        const aura::diag::Diagnostic d{ev.error_value_kind(v), std::move(msg)};
        g_displayed_error_kind.store(static_cast<std::uint8_t>(d.display_kind()),
                                     std::memory_order_relaxed);
        std::fflush(stdout);
        std::print(stderr, "error: {}{}\n", where, d.format_head());
        std::fflush(stderr);
        g_displayed_errors.fetch_add(1, std::memory_order_relaxed);
        return true;
    }

    // Issue #2482: empty list is make_void() only (int 0 is a number).
    // Improper (1 . 0) prints as dotted, not as a one-element list.
    static bool is_end_of_list(const EvalValue& v) noexcept {
        return is_void(v);
    }
    // Issue #4965: Floyd cycle entrance on a pair spine. O(n) pair follows,
    // no heap allocation. nullopt means the spine ends (proper void, a
    // dotted non-pair, or an out-of-range index) before any index repeats.
    // The returned index is the first pair of the cycle. display/write both
    // use it so they stop on the same pair, after that pair's car has been
    // handled once.
    static bool inrange_pair_index(const EvalValue& v, const PairHeap& pairs,
                                   std::size_t& idx) noexcept {
        if (!is_pair(v))
            return false;
        idx = as_pair_idx(v);
        return idx < pairs.size();
    }
    static std::optional<std::size_t> list_spine_cycle_index(const EvalValue& head,
                                                             const PairHeap& pairs) noexcept {
        std::size_t head_idx = 0;
        if (!inrange_pair_index(head, pairs, head_idx))
            return std::nullopt;
        auto advance = [&](const EvalValue& v) noexcept -> std::optional<EvalValue> {
            std::size_t i = 0;
            if (!inrange_pair_index(v, pairs, i))
                return std::nullopt;
            return pairs.load_cdr(PairSlotId::from_size(i));
        };
        EvalValue slow = head;
        EvalValue fast = head;
        bool met = false;
        // One slow step per iteration. A cycle meets within O(spine) steps,
        // which is at most pairs.size(). The cap only stops a torn cdr.
        const std::size_t cap = pairs.size() + 1;
        for (std::size_t n = 0; n < cap; ++n) {
            const auto f1 = advance(fast);
            if (!f1)
                break;
            const auto f2 = advance(*f1);
            if (!f2)
                break;
            const auto s1 = advance(slow);
            if (!s1)
                break;
            fast = *f2;
            slow = *s1;
            std::size_t fi = 0;
            std::size_t si = 0;
            if (inrange_pair_index(fast, pairs, fi) && inrange_pair_index(slow, pairs, si) &&
                fi == si) {
                met = true;
                break;
            }
        }
        if (!met)
            return std::nullopt;
        slow = head;
        for (std::size_t n = 0; n < cap; ++n) {
            std::size_t si = 0;
            std::size_t fi = 0;
            if (!inrange_pair_index(slow, pairs, si) || !inrange_pair_index(fast, pairs, fi))
                return std::nullopt;
            if (si == fi)
                return si;
            const auto ns = advance(slow);
            const auto nf = advance(fast);
            if (!ns || !nf)
                return std::nullopt;
            slow = *ns;
            fast = *nf;
        }
        return std::nullopt;
    }
    // Format a value to string (same formatting as io_print_val but returns string)
    // Issue #4530: gate every string slot reachable from a format payload
    // (pairs / vectors) before fmt_val_to_string reads a byte. Returns true
    // on the FIRST foreign slot (the helper already recorded the one
    // IsolationDeny); the caller converts to the primitive error.
    static bool fmt_payload_denied(Evaluator& ev, ::aura::compiler::StringPoolView heap,
                                   const PairHeap& pairs,
                                   std::span<const ::aura::compiler::EvalVector> vectors,
                                   const EvalValue& v, int depth) {
        if (depth > ::aura::scale::kBits64)
            return false;
        if (is_string(v)) {
            auto idx = as_string_idx(v);
            return idx < heap.size() &&
                   !ev.inrange_string_tenant_allows(idx, /*required_effects=*/0, "format");
        }
        if (is_pair(v)) {
            auto idx = as_pair_idx(v);
            if (idx >= pairs.size())
                return false;
            if (fmt_payload_denied(ev, heap, pairs, vectors,
                                   pairs.load_car(PairSlotId::from_size(idx)), depth + 1))
                return true;
            auto cdr = pairs.load_cdr(PairSlotId::from_size(idx));
            while (is_pair(cdr)) {
                auto nidx = as_pair_idx(cdr);
                if (nidx >= pairs.size())
                    break;
                if (fmt_payload_denied(ev, heap, pairs, vectors,
                                       pairs.load_car(PairSlotId::from_size(nidx)), depth + 1))
                    return true;
                cdr = pairs.load_cdr(PairSlotId::from_size(nidx));
            }
            if (!is_end_of_list(cdr))
                return fmt_payload_denied(ev, heap, pairs, vectors, cdr, depth + 1);
            return false;
        }
        if (is_vector(v)) {
            auto idx = as_vector_idx(v);
            if (idx >= vectors.size())
                return false;
            for (const auto& el : vectors[idx])
                if (fmt_payload_denied(ev, heap, pairs, vectors, el, depth + 1))
                    return true;
        }
        return false;
    }

    static std::string fmt_val_to_string(const EvalValue& v, ::aura::compiler::StringPoolView heap,
                                         const PairHeap& pairs, bool quote, int depth,
                                         std::span<const ::aura::compiler::EvalVector> vectors,
                                         std::span<const std::string> symbols,
                                         std::span<const std::string> keywords = {}) {
        std::string out;
        auto app = [&](const auto&... args) { (out += ... += args); };
        if (depth > ::aura::scale::kBits64)
            return "...";
        if (is_void(v))
            return "()";
        if (types::is_unspecified(v))
            return "#<unspecified>";
        if (is_bool(v))
            return as_bool(v) ? "#t" : "#f";
        // Issue #4468: same shortest spelling as display / number->string.
        if (is_float(v))
            return aura::compiler::format_float_shortest(as_float(v));
        if (is_int(v))
            return std::to_string(as_int(v));
        if (is_string(v)) {
            auto idx = as_string_idx(v);
            if (idx < heap.size()) {
                if (quote)
                    return "\"" + heap[idx] + "\"";
                return heap[idx];
            }
            return "";
        }
        // Issue #4727: a symbol atom prints its interned name in both
        // display and write form (R7RS: write of a symbol is its name).
        if (is_symbol(v)) {
            const auto idx = as_symbol_idx(v);
            return idx < symbols.size() ? symbols[static_cast<std::size_t>(idx)]
                                        : std::format("<symbol[{}]>", idx);
        }
        // Issue #5151: display already prints the keyword name (the table
        // keeps the leading ':'). format fell through to "<unknown>", so
        // (format "~a" (query :snapshot-fail-reason)) hid :guard-reject,
        // :no-workspace, and :none.
        if (is_keyword(v)) {
            const auto kidx = as_keyword_idx(v);
            if (kidx < keywords.size())
                return keywords[static_cast<std::size_t>(kidx)];
            return std::format(":{}", static_cast<std::size_t>(kidx));
        }
        if (is_pair(v)) {
            auto idx = as_pair_idx(v);
            if (idx >= pairs.size())
                return "<pair>";
            out = "(";
            out += fmt_val_to_string(pairs.load_car(PairSlotId::from_size(idx)), heap, pairs, quote,
                                     depth + 1, vectors, symbols, keywords);
            auto cdr = pairs.load_cdr(PairSlotId::from_size(idx));
            while (is_pair(cdr)) {
                out += " ";
                auto nidx = as_pair_idx(cdr);
                if (nidx >= pairs.size()) {
                    out += "<pair>";
                    break;
                }
                out += fmt_val_to_string(pairs.load_car(PairSlotId::from_size(nidx)), heap, pairs,
                                         quote, depth + 1, vectors, symbols, keywords);
                cdr = pairs.load_cdr(PairSlotId::from_size(nidx));
            }
            if (!is_end_of_list(cdr)) {
                out += " . ";
                out += fmt_val_to_string(cdr, heap, pairs, quote, depth + 1, vectors, symbols,
                                         keywords);
            }
            out += ")";
            return out;
        }
        // Issue #4468: #(e1 e2 ...), same depth cap as lists. The index is a
        // heap slot, not the length, so it is not the external representation.
        if (is_vector(v)) {
            const auto idx = as_vector_idx(v);
            if (idx >= vectors.size())
                return "<vector>";
            const auto& elems = vectors[idx];
            out = "#(";
            for (std::size_t i = 0; i < elems.size(); ++i) {
                if (i > 0)
                    out += ' ';
                out += fmt_val_to_string(elems[i], heap, pairs, quote, depth + 1, vectors, symbols,
                                         keywords);
            }
            out += ')';
            return out;
        }
        if (is_hash(v)) {
            // Issue #3916: print occupancy, not the table index (Strand
            // saw <hash[2]> for an 8-key agent:loop-stats).
            const std::scoped_lock registry_lock(aura_hash_registry_mutex());
            const auto idx = as_hash_idx(v);
            std::size_t n = 0;
            if (idx < g_hash_tables.size() && g_hash_tables[idx])
                n = static_cast<std::size_t>(g_hash_tables[idx]->size);
            return std::format("<hash[{}]>", n);
        }
        if (is_closure(v))
            return "#<procedure>";
        return "<unknown>";
    }

    static void io_print_val(const EvalValue& v, ::aura::compiler::StringPoolView heap,
                             const PairHeap& pairs, bool quote, int depth,
                             std::span<const std::string> keywords,
                             std::span<const ::aura::compiler::EvalVector> vectors,
                             std::span<const std::string> symbols) {
        if (depth > ::aura::scale::kBits64) {
            std::print(stdout, "...");
            return;
        }
        if (is_void(v)) {
            std::print(stdout, "()");
            return;
        }
        if (types::is_unspecified(v)) {
            std::print(stdout, "#<unspecified>");
            return;
        }
        if (is_bool(v)) {
            std::print(stdout, "{}", as_bool(v) ? "#t" : "#f");
            return;
        }
        // IMPORTANT: Check is_string BEFORE is_keyword (Issue #96 bug fix;
        // pre-#181 encoding rationale). The v2 encoding (Issue #181)
        // uses (v & 3) == 2 as the dedicated string tag, so this is
        // no longer a correctness concern — but the ordering is kept
        // for semantic clarity (a string at idx N is never a keyword
        // at the same value).
        if (is_string(v) && !heap.empty()) {
            auto idx = as_string_idx(v);
            if (idx < heap.size()) {
                if (quote) {
                    // Issue #2574: Scheme write external rep — escape ", \,
                    // and common controls so the form is re-readable.
                    // Matches JIT aura_display_value write_mode path.
                    const auto& s = heap[idx];
                    std::fputc('"', stdout);
                    for (unsigned char c : s) {
                        switch (c) {
                            case '"':
                                std::fputs("\\\"", stdout);
                                break;
                            case '\\':
                                std::fputs("\\\\", stdout);
                                break;
                            case '\n':
                                std::fputs("\\n", stdout);
                                break;
                            case '\r':
                                std::fputs("\\r", stdout);
                                break;
                            case '\t':
                                std::fputs("\\t", stdout);
                                break;
                            default:
                                if (c < ::aura::scale::kMask20 || c == 0x7f)
                                    std::print(stdout, "\\x{:02X};", static_cast<unsigned>(c));
                                else
                                    std::fputc(static_cast<int>(c), stdout);
                                break;
                        }
                    }
                    std::fputc('"', stdout);
                } else {
                    std::print(stdout, "{}", heap[idx]);
                }
                return;
            }
        }
        // Issue #4727: symbol atom prints its interned name (display and
        // write agree — R7RS write of a symbol is the bare name).
        if (is_symbol(v)) {
            const auto sidx = as_symbol_idx(v);
            if (sidx < symbols.size())
                std::print(stdout, "{}", symbols[static_cast<std::size_t>(sidx)]);
            else
                std::print(stdout, "<symbol[{}]>", static_cast<std::size_t>(sidx));
            return;
        }
        if (is_keyword(v)) {
            auto kidx = as_keyword_idx(v);
            if (!keywords.empty() && kidx < keywords.size()) {
                auto kname = keywords[kidx];
                std::print(stdout, "{}", kname);
            } else {
                std::print(stdout, ":{}", static_cast<std::size_t>(kidx));
            }
            return;
        }
        if (is_float(v)) {
            // Issue #4468: %g keeps 6 digits, so write cannot be read back.
            const auto s = aura::compiler::format_float_shortest(as_float(v));
            std::fputs(s.c_str(), stdout);
            return;
        }
        if (is_int(v)) {
            std::print(stdout, "{}", static_cast<long>(as_int(v)));
            return;
        }
        if (is_pair(v) && !pairs.empty()) {
            auto idx = as_pair_idx(v);
            if (idx >= pairs.size()) {
                std::print(stdout, "<pair[{}]>", static_cast<std::size_t>(idx));
                return;
            }
            // Check if it's a proper list (cdr chain ends in void)
            auto cdr = pairs.load_cdr(PairSlotId::from_size(idx));
            if (is_end_of_list(cdr) && !quote) {
                // Single-element list: (x)
                std::print(stdout, "(");
                io_print_val(pairs.load_car(PairSlotId::from_size(idx)), heap, pairs, quote,
                             depth + 1, keywords, vectors, symbols);
                std::print(stdout, ")");
                return;
            }
            // Walk the chain to see if it's a proper list. Floyd (#4965)
            // names the cycle entrance in linear time and no extra heap.
            // Stop when that pair is reached again. Do not recurse into it.
            // Finite proper and dotted lists have no entrance, so their
            // spelling is unchanged. Every car is still printed at depth+1.
            const auto cycle_at = list_spine_cycle_index(v, pairs);
            std::vector<EvalValue> elements;
            elements.push_back(pairs.load_car(PairSlotId::from_size(idx)));
            auto next = cdr;
            bool cycle = false;
            bool lap = cycle_at && *cycle_at == idx;
            while (!is_end_of_list(next)) {
                if (!is_pair(next))
                    break;
                auto nidx = as_pair_idx(next);
                if (nidx >= pairs.size())
                    break;
                if (cycle_at && nidx == *cycle_at && lap) {
                    cycle = true;
                    break;
                }
                if (cycle_at && nidx == *cycle_at)
                    lap = true;
                elements.push_back(pairs.load_car(PairSlotId::from_size(nidx)));
                next = pairs.load_cdr(PairSlotId::from_size(nidx));
            }
            std::print(stdout, "(");
            for (std::size_t i = 0; i < elements.size(); ++i) {
                if (i > 0)
                    std::print(stdout, " ");
                io_print_val(elements[i], heap, pairs, quote, depth + 1, keywords, vectors,
                             symbols);
            }
            if (cycle) {
                std::print(stdout, " ...");
            } else if (!is_end_of_list(next)) {
                std::print(stdout, " . ");
                io_print_val(next, heap, pairs, quote, depth + 1, keywords, vectors, symbols);
            }
            std::print(stdout, ")");
            return;
        }
        if (is_vector(v)) {
            // Issue #4468: print elements, not the heap slot.
            const auto idx = as_vector_idx(v);
            if (idx >= vectors.size()) {
                std::fputs("<vector>", stdout);
                return;
            }
            const auto& elems = vectors[idx];
            std::fputs("#(", stdout);
            for (std::size_t i = 0; i < elems.size(); ++i) {
                if (i > 0)
                    std::fputc(' ', stdout);
                io_print_val(elems[i], heap, pairs, quote, depth + 1, keywords, vectors, symbols);
            }
            std::fputc(')', stdout);
            return;
        }
        if (is_hash(v)) {
            const std::scoped_lock registry_lock(aura_hash_registry_mutex());
            const auto idx = as_hash_idx(v);
            std::size_t n = 0;
            if (idx < g_hash_tables.size() && g_hash_tables[idx])
                n = static_cast<std::size_t>(g_hash_tables[idx]->size);
            std::print(stdout, "<hash[{}]>", n);
            return;
        }
        if (is_closure(v)) {
            std::print(stdout, "#<procedure>");
            std::print(stderr, "⚠ program returned an uncalled function\n");
            return;
        }
        if (is_cell(v)) {
            std::print(stdout, "<cell[{}]>", static_cast<std::size_t>(as_cell_id(v)));
            return;
        }
        std::print(stdout, "<unknown>");
    }

    // Issue #4505: fail-closed pre-walk for display / write. Returns false
    // before any byte is copied or reaches stdout when a pair, vector, or
    // string slot reachable from v is a foreign tenant's mint; the in-range
    // helpers record the IsolationDeny (op = the prim name). Mirrors the
    // io_print_val shape (same string/pair/vector arms; keywords and hashes
    // print no payload). Soft/Off the helpers return true before any stamp
    // load, so this stays a pure structural walk.
    //
    // Issue #4965: a proper/dotted list spine is not nesting. io_print_val
    // prints every car at the same depth+1, then the dotted tail at that
    // same depth. Recursing on cdr with depth+1 stopped the check at 64
    // while the printer still emitted later cars. The spine is iterative
    // at a constant depth. Floyd finds the cycle entrance in linear time
    // with no extra heap; this walk and the printer stop on the second
    // visit. depth>64 is only the nested truncation, where the printer
    // writes "..." and does not read a byte. Heaps arrive as spans from
    // the friend registration lambdas.
    static bool io_walk_tenant_allows(const EvalValue& v, Evaluator& ev,
                                      ::aura::compiler::StringPoolView heap, const PairHeap& pairs,
                                      std::span<const ::aura::compiler::EvalVector> vectors,
                                      std::string_view op, int depth) {
        if (depth > ::aura::scale::kBits64)
            return true; // nested truncation: printer emits "..." and reads no byte
        if (is_string(v)) {
            auto idx = as_string_idx(v);
            return idx >= heap.size() ||
                   ev.inrange_string_tenant_allows(idx, /*required_effects=*/0, op);
        }
        if (is_pair(v) && !pairs.empty()) {
            // Issue #4965: same Floyd entrance as io_print_val. Cars and a
            // dotted tail are checked at depth+1. Soft/Off pays no stamp
            // load: inrange_* returns before the stamp arrays are read.
            const auto cycle_at = list_spine_cycle_index(v, pairs);
            EvalValue node = v;
            bool lap = false;
            while (is_pair(node)) {
                const auto idx = as_pair_idx(node);
                if (idx >= pairs.size())
                    return true; // printer placeholder only, no payload bytes
                if (cycle_at && idx == *cycle_at && lap)
                    return true; // second visit: printer emits "..." and stops
                if (!ev.inrange_slot_tenant_allows(idx, /*vector_heap=*/false,
                                                   /*required_effects=*/0, op))
                    return false;
                if (!io_walk_tenant_allows(pairs.load_car(PairSlotId::from_size(idx)), ev, heap,
                                           pairs, vectors, op, depth + 1))
                    return false;
                if (cycle_at && idx == *cycle_at)
                    lap = true;
                node = pairs.load_cdr(PairSlotId::from_size(idx));
            }
            if (!is_end_of_list(node))
                return io_walk_tenant_allows(node, ev, heap, pairs, vectors, op, depth + 1);
            return true;
        }
        if (is_vector(v)) {
            auto idx = as_vector_idx(v);
            if (idx >= vectors.size())
                return true; // printer prints <vector> placeholder only
            if (!ev.inrange_slot_tenant_allows(idx, /*vector_heap=*/true,
                                               /*required_effects=*/0, op))
                return false;
            for (const auto& e : vectors[idx])
                if (!io_walk_tenant_allows(e, ev, heap, pairs, vectors, op, depth + 1))
                    return false;
            return true;
        }
        return true;
    }
} // namespace

// Issue #4628: R7RS structural equality — the comparison equal? already
// implements, now shared with the member primitive.
//
// equal? answers structural facts (R7RS 6.4: member compares the elements
// with equal?), but member used to compare elements by identity only, so a
// structurally equal pair, vector or float was never found. The walk below
// is the one equal? has always used: content compare for strings, value
// compare for numbers, structural compare for pairs and vectors.
struct StructuralEqual {
    Evaluator& e;
    std::string_view op;
    // Issue #4530: set on the first cross-tenant denial; one IsolationDeny
    // per denied call (the latch skips re-emits).
    mutable bool denied = false;
    // Issue #4780: set when the walk gave up (car/vector nesting deeper
    // than kMaxDepth, or a cdr spine longer than the pair heap, i.e. a
    // cycle). The caller raises a primitive error instead of answering;
    // the old cap silently answered #t past depth 64, and depth also grew
    // along the cdr spine, so any two lists sharing their first 64
    // elements compared equal.
    mutable bool overflow = false;
    static constexpr int kMaxDepth = 1024;
    bool operator()(const EvalValue& x, const EvalValue& y, int depth) const {
        if (denied || overflow)
            return false;
        if (depth > kMaxDepth) {
            overflow = true;
            return false;
        }
        if (x == y)
            return true;
        // Nested only: unify empty-list sentinels (void ↔ int 0) so
        // ADT zero-arg match patterns (equal? val (cons "Tag" 0)) work
        // while top-level (equal? 0 '()) stays #f (outer guard).
        if (depth > 0 && (is_void(x) || (is_int(x) && as_int(x) == 0)) &&
            (is_void(y) || (is_int(y) && as_int(y) == 0)))
            return true;
        if (is_int(x) && is_int(y))
            return as_int(x) == as_int(y);
        if (is_float(x) && is_float(y))
            return as_float(x) == as_float(y);
        if (is_bool(x) && is_bool(y))
            return as_bool(x) == as_bool(y);
        // Issue #5711: two bytes values (std/bytes, R7RS bytevectors) are
        // equal? when their contents are; other opaques stay identity.
        if (types::is_opaque(x) && types::is_opaque(y)) {
            const int be = RegSplitParts::bytes_equal(e, x, y);
            if (be >= 0)
                return be == 1;
        }
        // Issue #2568: quoted symbols are string-heap values; equal?
        // compares by content so same-name symbols/strings match even
        // if intern paths produced distinct indices (defense in depth).
        if (is_string(x) && is_string(y)) {
            auto xi = as_string_idx(x), yi = as_string_idx(y);
            if (xi == yi)
                return true;
            if (xi < e.string_heap().size() && yi < e.string_heap().size()) {
                // Issue #4530: content compare answers byte facts —
                // gate both operands before the compare.
                if (!denied && !e.inrange_string_tenant_allows(xi, /*required_effects=*/0, op)) {
                    denied = true;
                    return false;
                }
                if (!denied && !e.inrange_string_tenant_allows(yi, /*required_effects=*/0, op)) {
                    denied = true;
                    return false;
                }
                if (denied)
                    return false;
                return e.string_heap()[xi] == e.string_heap()[yi];
            }
            return false;
        }
        if (is_pair(x) && is_pair(y)) {
            // Issue #4780: walk the cdr spine iteratively at a constant
            // depth (only car / vector-element descent nests), so list
            // length is unbounded and never trips the depth cap.
            EvalValue cx = x, cy = y;
            const std::size_t spine_cap = e.pairs().size() + 1;
            std::size_t steps = 0;
            while (is_pair(cx) && is_pair(cy)) {
                if (cx == cy)
                    return true;
                auto xi = as_pair_idx(cx), yi = as_pair_idx(cy);
                // Concurrent pair mints grow pairs_ under alloc_storage_lock_;
                // copy both cells under the same lock so a reallocation cannot
                // free the element while this walk reads it.
                Pair px{}, py{};
                {
                    const std::scoped_lock lk(e.cells_storage_mutex());
                    if (xi >= e.pairs().size() || yi >= e.pairs().size())
                        return false;
                    px = e.pairs()[xi];
                    py = e.pairs()[yi];
                }
                // Issue #4530: the spine walk answers structural
                // facts — gate the visited slots like string-join.
                if (!e.inrange_slot_tenant_allows(xi, /*vector_heap=*/false,
                                                  /*required_effects=*/0, op) ||
                    !e.inrange_slot_tenant_allows(yi, /*vector_heap=*/false,
                                                  /*required_effects=*/0, op)) {
                    denied = true;
                    return false;
                }
                if (++steps > spine_cap) {
                    // More spine cells than the heap holds: a cycle.
                    overflow = true;
                    return false;
                }
                if (!(*this)(px.car, py.car, depth + 1))
                    return false;
                cx = px.cdr;
                cy = py.cdr;
            }
            // Tails (nil sentinel / improper tail / length mismatch) are
            // compared at nested depth so the void<->0 nil unification
            // above still applies, exactly as the recursive cdr did.
            return (*this)(cx, cy, depth + 1);
        }
        if (is_vector(x) && is_vector(y)) {
            auto xi = as_vector_idx(x), yi = as_vector_idx(y);
            // A concurrent vector mint can reallocate vector_heap_; snapshot
            // both elements under the allocation lock before walking them.
            EvalVector vx, vy;
            {
                const std::scoped_lock lk(e.cells_storage_mutex());
                if (xi >= e.vector_heap().size() || yi >= e.vector_heap().size())
                    return false;
                vx = e.vector_heap()[xi];
                vy = e.vector_heap()[yi];
            }
            if (vx.size() != vy.size())
                return false;
            for (std::size_t i = 0; i < vx.size(); ++i)
                if (!(*this)(vx[i], vy[i], depth + 1))
                    return false;
            return true;
        }
        // Issue #5741: persistent structures compare by content. Two
        // versions of the same structural-sharing structure are equal?
        // iff they hold the same entries under the same keys; a
        // persistent value is never equal? to a mutable hash/vector.
        if (is_imm_hash(x) && is_imm_hash(y)) {
            std::vector<EvalValue> kx, vx, ky, vy;
            if (!RegSplitParts::imm_hash_snapshot(x, kx, vx))
                return false;
            if (!RegSplitParts::imm_hash_snapshot(y, ky, vy))
                return false;
            if (kx.size() != ky.size())
                return false;
            const auto sh = ::aura::compiler::StringPoolView(e.string_heap());
            for (std::size_t i = 0; i < kx.size(); ++i) {
                EvalValue match{};
                if (!RegSplitParts::imm_hash_lookup_value(y, kx[i], sh, match))
                    return false;
                if (!(*this)(vx[i], match, depth + 1))
                    return false;
            }
            return true;
        }
        if (is_imm_vector(x) && is_imm_vector(y)) {
            std::vector<EvalValue> vx, vy;
            if (!RegSplitParts::imm_vector_snapshot(x, vx))
                return false;
            if (!RegSplitParts::imm_vector_snapshot(y, vy))
                return false;
            if (vx.size() != vy.size())
                return false;
            for (std::size_t i = 0; i < vx.size(); ++i)
                if (!(*this)(vx[i], vy[i], depth + 1))
                    return false;
            return true;
        }
        if (is_void(x) && is_void(y))
            return true;
        return false;
    }
};

// Issue #4628: shared entry point for the structural comparison. The
// denied out-parameter reports a cross-tenant read refusal (#4505) so the
// caller raises a primitive error instead of answering "not equal".
bool values_equal(Evaluator& ev, const EvalValue& x, const EvalValue& y, std::string_view op,
                  bool& denied, bool& overflow) {
    overflow = false;
    // Issue #1137: int vs empty-list (void) are never equal — including 0
    // vs '(). Must check before any deep walk; also equal? is not lowered
    // to IR Eq. Quote of () is void (kSpecialVoid); bare 0 is fixnum.
    if ((is_int(x) && is_void(y)) || (is_void(x) && is_int(y))) {
        denied = false;
        return false;
    }
    StructuralEqual eq{ev, op};
    const bool res = eq(x, y, 0);
    denied = eq.denied;
    overflow = eq.overflow;
    return res;
}

void register_runtime_primitives(PrimRegistrar add, Evaluator& ev) {
    // Issue #5033: registration order is the original single-function order.
    RegSplitParts::register_exit_primitive(add, ev);
    RegSplitParts::register_equal_primitive(add, ev);
    RegSplitParts::register_symbol_primitives(add, ev);
    RegSplitParts::register_apply_primitive(add, ev);
    RegSplitParts::register_print_primitives(add, ev);
    RegSplitParts::register_format_primitive(add, ev);
    RegSplitParts::register_error_primitives(add, ev);
    RegSplitParts::install_jit_error_hooks(ev);
}

// Issue #5033: (exit [code]) process termination.
void RegSplitParts::register_exit_primitive(PrimRegistrar add, Evaluator& ev) {
    // Issue #4496: (exit [code]) ends the process with that status
    // (default 0; #t => 0, #f => 1). Refused under a sandbox so a hosted
    // program cannot stop the server.
    add("exit", [&ev](std::span<const EvalValue> a) -> EvalValue {
        if (ev.sandbox_mode())
            return make_primitive_error(ev.string_heap_, ev.error_values_,
                                        "exit: not permitted in sandbox",
                                        ev.primitive_error_counter_ptr());
        int code = 0;
        if (!a.empty()) {
            if (types::is_int(a[0]))
                code = static_cast<int>(types::as_int(a[0]));
            else if (types::is_bool(a[0]))
                code = types::as_bool(a[0]) ? 0 : 1;
        }
        std::fflush(stdout);
        std::fflush(stderr);
        // Issue #4705: std::exit() does NOT unwind the stack, so the
        // owning CompilerService is never destroyed and its background
        // workers are never joined. The tier-JIT worker would keep
        // running LLVM codegen while the exit phase tears LLVM's global
        // state down -> double free / SIGSEGV on the worker thread.
        // Stop+join the workers BEFORE the exit phase starts.
        ev.quiesce_before_exit();
        // Issue #5413: a hard exit does not unwind the evaluator either.
        // CLI fiber bodies live on joinable std::threads registered for
        // ~Evaluator; if one is still registered when static destruction
        // destroys that registry, std::thread::~thread() calls
        // std::terminate -> SIGABRT. Join (or bounded-detach) them first.
        // Issue #5436: a body the drain has to abandon keeps evaluating
        // while std::exit runs static destruction. Note the status first:
        // the drain then ends the process itself (std::_Exit) instead.
        ::aura_note_process_exit(code);
        ev.drain_thread_fibers();
        std::exit(code);
    });
}

// Issue #5033: (equal? a b) structural comparison.
void RegSplitParts::register_equal_primitive(PrimRegistrar add, Evaluator& ev) {
    add("equal?", [&ev](std::span<const EvalValue> a) {
        if (a.size() < 2)
            return make_bool(true);

        // Issue #4628: the structural comparison is shared with the member
        // primitive (R7RS 6.4: member compares the elements with equal?).
        bool denied = false;
        bool overflow = false;
        const bool eq_res = values_equal(ev, a[0], a[1], "equal?", denied, overflow);
        if (denied)
            return ev.make_typed_error("equal?: cross-tenant string slot read denied (#4505)",
                                       aura::diag::ErrorKind::EffectDenied);
        // Issue #4780: a walk that gave up is an error, never a verdict.
        if (overflow)
            return make_primitive_error(ev.string_heap_, ev.error_values_,
                                        "equal?: structure nested too deep or cyclic (#4780)",
                                        ev.primitive_error_counter_ptr());
        return make_bool(eq_res);
    });
}

// Issue #5033: gensym / symbol-append symbol surface.
void RegSplitParts::register_symbol_primitives(PrimRegistrar add, Evaluator& ev) {

    add("gensym", [&ev](std::span<const EvalValue> a) -> EvalValue {
        static std::atomic<std::int64_t> gs_counter_{0};
        auto id = gs_counter_.fetch_add(1, std::memory_order_relaxed);
        std::string prefix = "G__";
        if (a.size() >= 1 && is_string(a[0])) {
            // Issue #4530: same reader gate as string-append — a foreign
            // prefix must not leak its bytes into a fresh gensym symbol.
            auto gpidx = as_string_idx(a[0]);
            if (gpidx < ev.string_heap_.size() &&
                !ev.inrange_string_tenant_allows(gpidx, /*required_effects=*/0, "gensym"))
                return ev.make_typed_error("gensym: cross-tenant string slot read denied (#4505)",
                                           aura::diag::ErrorKind::EffectDenied);
            // Issue #2652: snapshot under lock (multi-fiber).
            prefix = ev.copy_string_heap_at(as_string_idx(a[0]));
            if (!prefix.empty())
                prefix += "__";
            else
                prefix = "G__";
        }
        return make_string(
            static_cast<std::uint64_t>(ev.push_string_heap(prefix + std::to_string(id))));
    });

    // Issue #4727 deliberately adds NO conversion primitives: the public
    // symbol<->string surface stays in lib/std (Issue #1448 primitive-surface
    // freeze), and symbol->string renders through the printer there.

    add("symbol-append", [&ev](std::span<const EvalValue> a) -> EvalValue {
        // Issue #2652: lock string growth (same class as string-append).
        std::string result;
        for (auto& v : a) {
            if (is_string(v)) {
                // Issue #4530: reader gate before the concatenation copy
                // (same contract as string-append, #4505).
                auto sidx = as_string_idx(v);
                if (sidx < ev.string_heap_.size() &&
                    !ev.inrange_string_tenant_allows(sidx, /*required_effects=*/0, "symbol-append"))
                    return ev.make_typed_error(
                        "symbol-append: cross-tenant string slot read denied (#4505)",
                        aura::diag::ErrorKind::EffectDenied);
                result += ev.copy_string_heap_at(sidx);
            } else if (is_int(v))
                result += std::to_string(as_int(v));
        }
        return make_string(static_cast<std::uint64_t>(ev.push_string_heap(std::move(result))));
    });
}

// Issue #5033: (apply fn args) dispatch.
void RegSplitParts::register_apply_primitive(PrimRegistrar add, Evaluator& ev) {
    add("apply", [&ev](std::span<const EvalValue> a) -> EvalValue {
        if (a.size() < 2)
            return make_void();
        auto& fn = a[0];
        auto& arg_list = a[1];
        std::vector<EvalValue> args;
        auto current = arg_list;
        while (is_pair(current)) {
            auto idx = as_pair_idx(current);
            if (idx >= ev.pairs_.size()) {
                // Issue #5175 / #4567: JIT cons lives in g_pair_slots. Stopping
                // here used to call + with no args, so (apply + (list 1 2 3))
                // returned 0. Same #4111 face as car before the car is copied.
                if (idx >= g_pair_slots.size() || g_pair_slots[idx] == nullptr)
                    break;
                const bool prod_pair_face =
                    ev.effect_sandbox_mode() != 0 &&
                    (ev.effect_sandbox_mode() == 2 || ::aura::core::sandbox::is_strict() ||
                     ::aura::core::provenance::multi_tenant_env_active());
                if (prod_pair_face) {
                    const std::uint64_t slot_tenant = (idx < g_pair_slot_tenants.size())
                                                          ? g_pair_slot_tenants[idx]
                                                          : std::uint64_t{0};
                    if (slot_tenant != ev.capability_tenant_id()) {
                        (void)ev.check_workspace_isolation(ev.capability_tenant_id(), slot_tenant,
                                                           /*required_effects=*/0, "apply");
                        return ev.make_typed_error(
                            "apply: cross-tenant pair slot read denied (#4111)",
                            aura::diag::ErrorKind::EffectDenied);
                    }
                }
                args.push_back(EvalValue{g_pair_slots[idx]->car});
                current = EvalValue{g_pair_slots[idx]->cdr};
                continue;
            }
            // Issue #4518: apply copies pairs_.load_car(PairSlotId::from_size(idx)) into the callee
            // arg vector, but infer_required_effects_from_name infers kEffectNone for it, so
            // dispatch never choked a foreign mailbox ref. Compare the mint stamp BEFORE any car is
            // copied and before the arg vector is built; the helper records the IsolationDeny and
            // Soft/Off / record 0 / short stamps stay allow. Same reader
            // contract as list-ref (#4505); source slot unchanged.
            if (!ev.inrange_slot_tenant_allows(idx, /*vector_heap=*/false,
                                               /*required_effects=*/0, "apply"))
                return ev.make_typed_error("apply: cross-tenant pair slot read denied (#4505)",
                                           aura::diag::ErrorKind::EffectDenied);
            args.push_back(ev.pairs_.load_car(PairSlotId::from_size(idx)));
            current = ev.pairs_.load_cdr(PairSlotId::from_size(idx));
        }
        if (is_primitive(fn)) {
            auto slot = as_primitive_slot(fn);
            auto pfn = ev.primitives_.slot_lookup_fast(slot);
            if (pfn) {
                // Issue #479: per-slot fast-path hit. This is the
                // 4th wired site (apply in runtime); the other 3
                // are apply_unary/pred/binary in list.cpp.
                primitives_detail::prim_record_fastpath_hit_for_slot(
                    static_cast<CompilerMetrics*>(ev.compiler_metrics()), slot);
                return (*pfn)(args);
            }
        }
        if (is_closure(fn)) {
            auto cid = as_closure_id(fn);
            aura_clear_apply_densify_refuse();
            auto result = ev.apply_closure(cid, args);
            if (result)
                return *result;
            // Issue #4928: fail closed on a densify hard-refuse.
            if (aura_take_apply_densify_refuse())
                return make_primitive_error(
                    ev.string_heap_, ev.error_values_,
                    "apply: closure apply refused: Moving densify window incomplete (#4928)",
                    ev.primitive_error_counter_ptr());
        }
        return make_void();
    });
}

// Issue #5033: display / write / newline stdout surface.
void RegSplitParts::register_print_primitives(PrimRegistrar add, Evaluator& ev) {
    add("display", [&ev](std::span<const EvalValue> a) {
        if (a.empty())
            return make_void();
        // Issue #4497: display consumes an error-valued argument outside
        // try (#4456). Name it on stderr and mark the run failed, instead
        // of printing <unknown> and exiting 0.
        // Issue #4588: inside a try, return the error so catch sees it.
        // The tree walker returns before this call; IR display does not.
        if (is_error(a[0])) {
            if (ev.try_body_depth_ctx() > 0)
                return a[0];
            // Issue #4691: a foreign cause is the reader deny shape, not
            // a stderr dump of the other principal's bytes.
            if (!note_displayed_error(ev, a[0], "display")) {
                g_displayed_errors.fetch_add(1, std::memory_order_relaxed);
                return ev.make_typed_error("display: cross-tenant string slot read denied (#4505)",
                                           aura::diag::ErrorKind::EffectDenied);
            }
            return make_void();
        }
        // Issue #4505: tenant-check the whole printable structure before any
        // byte is copied or written; a foreign pair/vector/string prints
        // nothing and returns the reader deny shape.
        if (!io_walk_tenant_allows(a[0], ev, ev.string_heap_, ev.pairs_, ev.vector_heap_, "display",
                                   0)) {
            return ev.make_typed_error("display: cross-tenant payload read denied (#4505)",
                                       aura::diag::ErrorKind::EffectDenied);
        }
        // Issue #2652: snapshot string under lock before print so concurrent
        // string_heap_ reallocate cannot UAF; NUL-safe path in io_print_val.
        if (is_string(a[0])) {
            auto s = ev.copy_string_heap_at(as_string_idx(a[0]));
            // Display must not emit raw NULs (bash "ignored null byte" / log
            // corruption under overnight WAVE lines).
            for (unsigned char c : s) {
                if (c == 0)
                    continue; // skip embedded NULs
                std::fputc(static_cast<int>(c), stdout);
            }
            std::fflush(stdout);
            return make_void();
        }
        ev.with_symbol_and_keyword_tables([&](std::span<const std::string> syms,
                                              std::span<const std::string> kws) {
            io_print_val(a[0], ev.string_heap_, ev.pairs_, false, 0, kws, ev.vector_heap_, syms);
        });
        std::fflush(stdout);
        return make_void();
    });

    add("write", [&ev](std::span<const EvalValue> a) -> EvalValue {
        if (a.empty())
            return make_void();
        if (is_error(a[0])) {
            // Issue #4691: same cause fence as display.
            if (!note_displayed_error(ev, a[0], "write")) {
                g_displayed_errors.fetch_add(1, std::memory_order_relaxed);
                return ev.make_typed_error("write: cross-tenant string slot read denied (#4505)",
                                           aura::diag::ErrorKind::EffectDenied);
            }
            return make_void();
        }
        // Issue #4505: same fail-closed pre-walk as display, before the
        // quoted write copies the string bytes.
        if (!io_walk_tenant_allows(a[0], ev, ev.string_heap_, ev.pairs_, ev.vector_heap_, "write",
                                   0)) {
            return ev.make_typed_error("write: cross-tenant payload read denied (#4505)",
                                       aura::diag::ErrorKind::EffectDenied);
        }
        if (is_string(a[0])) {
            // Issue #2652: quoted write with escapes (incl. NUL as \x00;).
            auto s = ev.copy_string_heap_at(as_string_idx(a[0]));
            std::fputc('"', stdout);
            for (unsigned char c : s) {
                switch (c) {
                    case '"':
                        std::fputs("\\\"", stdout);
                        break;
                    case '\\':
                        std::fputs("\\\\", stdout);
                        break;
                    case '\n':
                        std::fputs("\\n", stdout);
                        break;
                    case '\r':
                        std::fputs("\\r", stdout);
                        break;
                    case '\t':
                        std::fputs("\\t", stdout);
                        break;
                    default:
                        if (c < ::aura::scale::kMask20 || c == 0x7f)
                            std::print(stdout, "\\x{:02X};", static_cast<unsigned>(c));
                        else
                            std::fputc(static_cast<int>(c), stdout);
                        break;
                }
            }
            std::fputc('"', stdout);
            std::fflush(stdout);
            return make_void();
        }
        ev.with_symbol_and_keyword_tables(
            [&](std::span<const std::string> syms, std::span<const std::string> kws) {
                io_print_val(a[0], ev.string_heap_, ev.pairs_, true, 0, kws, ev.vector_heap_, syms);
            });
        std::fflush(stdout);
        return make_void();
    });

    add("newline", [](const auto&) -> EvalValue {
        std::print(stdout, "\n");
        std::fflush(stdout);
        return make_void();
    });
}

// Issue #5033: (format template args) string formatting.
void RegSplitParts::register_format_primitive(PrimRegistrar add, Evaluator& ev) {
    // Issue #1138: bad args return void (format contract is string|void), not #f.
    add("format", [&ev](std::span<const EvalValue> a) -> EvalValue {
        if (a.empty() || !is_string(a[0]))
            return make_void();
        // Issue #4530: reader gate before the template bytes are copied.
        auto ftidx = as_string_idx(a[0]);
        if (ftidx < ev.string_heap_.size() &&
            !ev.inrange_string_tenant_allows(ftidx, /*required_effects=*/0, "format"))
            return ev.make_typed_error("format: cross-tenant string slot read denied (#4505)",
                                       aura::diag::ErrorKind::EffectDenied);
        // Issue #2652: snapshot template under lock; push result via locked helper.
        auto tmpl = ev.copy_string_heap_at(as_string_idx(a[0]));
        std::string result;
        std::size_t arg_idx = 1; // first arg in a[1..]
        for (std::size_t i = 0; i < tmpl.size(); ++i) {
            if (tmpl[i] == '~' && i + 1 < tmpl.size()) {
                switch (tmpl[i + 1]) {
                    case 'a': // display arg
                        if (arg_idx < a.size()) {
                            auto val = a[arg_idx++];
                            if (is_string(val)) {
                                // Issue #4530: gate before the snapshot copy.
                                auto fvidx = as_string_idx(val);
                                if (fvidx < ev.string_heap_.size() &&
                                    !ev.inrange_string_tenant_allows(fvidx,
                                                                     /*required_effects=*/0,
                                                                     "format"))
                                    return ev.make_typed_error(
                                        "format: cross-tenant string slot read denied (#4505)",
                                        aura::diag::ErrorKind::EffectDenied);
                                // Snapshot string args (avoid UAF during format).
                                result += ev.copy_string_heap_at(fvidx);
                            } else if (is_symbol(val)) {
                                const auto sidx = as_symbol_idx(val);
                                if (auto name = ev.symbol_name_at(sidx))
                                    result += *name;
                                else
                                    result += std::format("<symbol[{}]>", sidx);
                            } else {
                                if (fmt_payload_denied(ev, ev.string_heap_, ev.pairs_,
                                                       ev.vector_heap_, val, 0))
                                    return ev.make_typed_error(
                                        "format: cross-tenant string slot read denied (#4505)",
                                        aura::diag::ErrorKind::EffectDenied);
                                result += ev.with_symbol_and_keyword_tables(
                                    [&](std::span<const std::string> syms,
                                        std::span<const std::string> kws) {
                                        return fmt_val_to_string(val, ev.string_heap_, ev.pairs_,
                                                                 false, 0, ev.vector_heap_, syms,
                                                                 kws);
                                    });
                            }
                        }
                        ++i;
                        break;
                    case 's': // write arg (quoted)
                        if (arg_idx < a.size()) {
                            auto val = a[arg_idx++];
                            if (is_string(val)) {
                                // Issue #4530: gate before the snapshot copy.
                                auto fvidx = as_string_idx(val);
                                if (fvidx < ev.string_heap_.size() &&
                                    !ev.inrange_string_tenant_allows(fvidx,
                                                                     /*required_effects=*/0,
                                                                     "format"))
                                    return ev.make_typed_error(
                                        "format: cross-tenant string slot read denied (#4505)",
                                        aura::diag::ErrorKind::EffectDenied);
                                auto s = ev.copy_string_heap_at(fvidx);
                                result += '"';
                                for (unsigned char c : s) {
                                    if (c == 0)
                                        result += "\\x00;";
                                    else if (c == '"')
                                        result += "\\\"";
                                    else if (c == '\\')
                                        result += "\\\\";
                                    else
                                        result += static_cast<char>(c);
                                }
                                result += '"';
                            } else if (is_symbol(val)) {
                                const auto sidx = as_symbol_idx(val);
                                if (auto name = ev.symbol_name_at(sidx))
                                    result += *name;
                                else
                                    result += std::format("<symbol[{}]>", sidx);
                            } else {
                                if (fmt_payload_denied(ev, ev.string_heap_, ev.pairs_,
                                                       ev.vector_heap_, val, 0))
                                    return ev.make_typed_error(
                                        "format: cross-tenant string slot read denied (#4505)",
                                        aura::diag::ErrorKind::EffectDenied);
                                result += ev.with_symbol_and_keyword_tables(
                                    [&](std::span<const std::string> syms,
                                        std::span<const std::string> kws) {
                                        return fmt_val_to_string(val, ev.string_heap_, ev.pairs_,
                                                                 true, 0, ev.vector_heap_, syms,
                                                                 kws);
                                    });
                            }
                        }
                        ++i;
                        break;
                    case '%': // newline
                        result += '\n';
                        ++i;
                        break;
                    case '~': // literal ~
                        result += '~';
                        ++i;
                        break;
                    default:
                        result += tmpl[i];
                        break;
                }
            } else {
                result += tmpl[i];
            }
        }
        return make_string(static_cast<std::uint64_t>(ev.push_string_heap(std::move(result))));
    });
}

// Issue #5033: error values plus the assert/check surface.
void RegSplitParts::register_error_primitives(PrimRegistrar add, Evaluator& ev) {
    add("error", [&ev](std::span<const EvalValue> a) -> EvalValue {
        // Ensure ev.error_values_[0] always exists for default errors
        if (ev.error_values_.empty())
            (void)primitives_detail::push_error_cause(ev.error_values_, make_void());
        types::EvalValue cause = make_string(0); // default
        if (!a.empty())
            cause = a[0];
        // Issue #4863: (error "msg" irritant ...) dropped everything past
        // the first argument. The irritants are the most common way to carry
        // context, and losing them left an agent-join report or a log line
        // with only the bare message. Keep them: the message first, then the
        // irritants rendered the way `format` renders them.
        if (a.size() > 1) {
            std::string text = ev.with_symbol_and_keyword_tables(
                [&](std::span<const std::string> syms, std::span<const std::string> kws) {
                    std::string out =
                        fmt_val_to_string(a[0], ev.string_heap_, ev.pairs_,
                                          /*quote=*/false, /*depth=*/0, ev.vector_heap_, syms, kws);
                    for (std::size_t i = 1; i < a.size(); ++i) {
                        out += ' ';
                        out += fmt_val_to_string(a[i], ev.string_heap_, ev.pairs_, /*quote=*/true,
                                                 /*depth=*/0, ev.vector_heap_, syms, kws);
                    }
                    return out;
                });
            cause = make_string(static_cast<std::uint64_t>(ev.push_string_heap(std::move(text))));
        }
        auto eidx = primitives_detail::push_error_cause(ev.error_values_, cause);
        // Issue #4909: this is the program's own error, not a type error.
        const auto err = make_error(eidx);
        ev.mark_user_error(err);
        return err;
    });

    add("assert", [&ev](std::span<const EvalValue> a) -> EvalValue {
        if (!a.empty() && is_truthy(a[0]))
            return make_int(1);
        // Assertion failed — return error
        types::EvalValue cause = make_string(0);
        if (a.size() > 1)
            cause = a[1];
        auto eidx = primitives_detail::push_error_cause(ev.error_values_, cause);
        return make_error(eidx);
    });

    add("raise", [&ev](std::span<const EvalValue> a) -> EvalValue {
        auto cause = a.empty() ? make_void() : a[0];
        auto eidx = primitives_detail::push_error_cause(ev.error_values_, cause);
        const auto err = make_error(eidx);
        ev.mark_user_error(err); // Issue #4909
        return err;
    });

    add("error?", [&ev](std::span<const EvalValue> a) -> EvalValue {
        if (a.empty())
            return make_bool(false);
        // Guard against encoding collision: strings can accidentally pass is_error()
        return make_bool(is_error(a[0]) && !is_string(a[0]));
    });

    add("check", [&ev](std::span<const EvalValue> a) -> EvalValue {
        if (a.empty()) {
            auto sid = static_cast<std::uint64_t>(
                ev.push_string_heap("check failed: expected a truthy value, got no argument"));
            auto eidx = primitives_detail::push_error_cause(ev.error_values_, make_string(sid));
            return make_error(eidx);
        }
        if (is_truthy(a[0]))
            return make_int(1);
        // #5235: a raw failing value as the cause printed as "type error:
        // <error>" in file mode. Name the check and show the actual value.
        const std::string seen = ev.with_symbol_and_keyword_tables(
            [&](std::span<const std::string> syms, std::span<const std::string> kws) {
                return format_value(a[0], ev.string_heap_, ev.pairs_, 0, &ev.primitives_, kws,
                                    ev.vector_heap_, syms);
            });
        auto sid = static_cast<std::uint64_t>(
            ev.push_string_heap("check failed: expected a truthy value, got " + seen));
        auto eidx = primitives_detail::push_error_cause(ev.error_values_, make_string(sid));
        return make_error(eidx);
    });

    add("check=", [&ev](std::span<const EvalValue> a) -> EvalValue {
        if (a.size() < 2)
            return make_bool(false);
        if (types::is_void(a[0]) && types::is_void(a[1]))
            return make_int(1);
        if (types::is_int(a[0]) && types::is_int(a[1])) {
            if (types::as_int(a[0]) == types::as_int(a[1]))
                return make_int(1);
            // #5235: name the check and both values, not a bare <error>.
            const std::string detail = ev.with_symbol_and_keyword_tables(
                [&](std::span<const std::string> syms, std::span<const std::string> kws) {
                    return "check= failed: expected " +
                           format_value(a[1], ev.string_heap_, ev.pairs_, 0, &ev.primitives_, kws,
                                        ev.vector_heap_, syms) +
                           ", got " +
                           format_value(a[0], ev.string_heap_, ev.pairs_, 0, &ev.primitives_, kws,
                                        ev.vector_heap_, syms);
                });
            auto sid = static_cast<std::uint64_t>(ev.push_string_heap(detail));
            auto eidx = primitives_detail::push_error_cause(ev.error_values_, make_string(sid));
            return make_error(eidx);
        }
        if (types::is_float(a[0]) && types::is_float(a[1])) {
            if (types::as_float(a[0]) == types::as_float(a[1]))
                return make_int(1);
            const std::string detail = ev.with_symbol_and_keyword_tables(
                [&](std::span<const std::string> syms, std::span<const std::string> kws) {
                    return "check= failed: expected " +
                           format_value(a[1], ev.string_heap_, ev.pairs_, 0, &ev.primitives_, kws,
                                        ev.vector_heap_, syms) +
                           ", got " +
                           format_value(a[0], ev.string_heap_, ev.pairs_, 0, &ev.primitives_, kws,
                                        ev.vector_heap_, syms);
                });
            auto sid = static_cast<std::uint64_t>(ev.push_string_heap(detail));
            auto eidx = primitives_detail::push_error_cause(ev.error_values_, make_string(sid));
            return make_error(eidx);
        }
        if (types::is_string(a[0]) && types::is_string(a[1])) {
            auto i0 = types::as_string_idx(a[0]);
            auto i1 = types::as_string_idx(a[1]);
            if (i0 < ev.string_heap_.size() && i1 < ev.string_heap_.size() &&
                ev.string_at(i0) == ev.string_at(i1))
                return make_int(1);
            const std::string detail = ev.with_symbol_and_keyword_tables(
                [&](std::span<const std::string> syms, std::span<const std::string> kws) {
                    return "check= failed: expected " +
                           format_value(a[1], ev.string_heap_, ev.pairs_, 0, &ev.primitives_, kws,
                                        ev.vector_heap_, syms) +
                           ", got " +
                           format_value(a[0], ev.string_heap_, ev.pairs_, 0, &ev.primitives_, kws,
                                        ev.vector_heap_, syms);
                });
            auto sid = static_cast<std::uint64_t>(ev.push_string_heap(detail));
            auto eidx = primitives_detail::push_error_cause(ev.error_values_, make_string(sid));
            return make_error(eidx);
        }
        return make_bool(false);
    });

    if (false)
        add("check-success", [&ev](std::span<const EvalValue> a) -> EvalValue {
            if (a.size() < 2 || !is_string(a[0]) || !is_pair(a[1]))
                return make_bool(false);
            // Get normalized output (strip quotes)
            auto out_idx = as_string_idx(a[0]);
            if (out_idx >= ev.string_heap_.size())
                return make_bool(false);
            auto norm_out = ev.string_at(out_idx);
            // Strip surrounding quotes
            if (!norm_out.empty() && (norm_out[0] == '"' || norm_out[0] == '\''))
                norm_out = norm_out.substr(1);
            if (!norm_out.empty() && (norm_out.back() == '"' || norm_out.back() == '\''))
                norm_out.pop_back();
            // Detect if output looks like an error message
            auto lower = norm_out;
            for (auto& c : lower)
                c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            bool is_error_like = lower.find("error:") != std::string::npos ||
                                 lower.find("parse error") != std::string::npos ||
                                 lower.find("unbound variable") != std::string::npos ||
                                 lower.find("type error") != std::string::npos ||
                                 lower.find("syntax error") != std::string::npos ||
                                 lower.find("invalid syntax") != std::string::npos ||
                                 lower.find("expected expression") != std::string::npos ||
                                 (norm_out.size() > 1 && norm_out[0] == '(' && norm_out[1] == '"');
            // Iterate expected list
            auto pair_idx = as_pair_idx(a[1]);
            while (pair_idx < ev.pairs_.size()) {
                auto p = ev.pairs_.load_slot(PairSlotId::from_size(pair_idx));
                if (is_string(p.car)) {
                    auto kw_idx = as_string_idx(p.car);
                    if (kw_idx < ev.string_heap_.size()) {
                        auto& kw = ev.mutable_string_at(kw_idx);
                        if (!kw.empty() && norm_out.find(kw) != std::string::npos) {
                            // Guard: for error-like output with short keywords
                            if (is_error_like && kw.size() <= 5) {
                                // Generic error words that should never match in error output.
                                if (is_generic_error_word(kw)) {
                                    // Skip — too generic, likely part of error message
                                    if (is_pair(p.cdr)) {
                                        pair_idx = as_pair_idx(p.cdr);
                                        continue;
                                    }
                                    break;
                                }
                                // Word boundary check for other short keywords
                                auto pos = norm_out.find(kw);
                                bool word_boundary = true;
                                if (pos > 0) {
                                    char prev = norm_out[pos - 1];
                                    if (std::isalnum(static_cast<unsigned char>(prev)) ||
                                        prev == '_')
                                        word_boundary = false;
                                }
                                if (pos + kw.size() < norm_out.size()) {
                                    char next = norm_out[pos + kw.size()];
                                    if (std::isalnum(static_cast<unsigned char>(next)) ||
                                        next == '_')
                                        word_boundary = false;
                                }
                                if (!word_boundary) {
                                    // Move to next keyword
                                    if (is_pair(p.cdr)) {
                                        pair_idx = as_pair_idx(p.cdr);
                                        continue;
                                    }
                                    break;
                                }
                            }
                            return make_bool(true);
                        }
                    }
                }
                if (is_pair(p.cdr))
                    pair_idx = as_pair_idx(p.cdr);
                else
                    break;
            }
            return make_bool(false);
        });
}

// Issue #5033: JIT hooks sharing the display / hash-ref error shapes.
void RegSplitParts::install_jit_error_hooks(Evaluator& ev) {
    // Issue #4603: JIT-inlined display/write (aura_display_value) has no
    // error arm; an error value escaping native code printed its raw
    // RefError word. Route it through the same #4497 body the display prim
    // uses: name it on stderr and mark the run failed.
    aura_set_jit_error_display(
        [](void* user, std::int64_t val) {
            auto* evp = static_cast<Evaluator*>(user);
            if (!evp)
                return;
            // Issue #4691: JIT has no return channel. Name the deny, not
            // the foreign cause bytes, and still mark the run failed.
            if (!note_displayed_error(*evp, EvalValue{val}, "display")) {
                std::fflush(stdout);
                std::print(stderr,
                           "error: display: cross-tenant string slot read denied (#4505)\n");
                std::fflush(stderr);
                g_displayed_errors.fetch_add(1, std::memory_order_relaxed);
            }
        },
        static_cast<void*>(&ev));

    // Issue #4855: the JIT's inline hash-ref answers a missing key with the
    // void sentinel; the hash-ref primitive RAISES an error naming the key.
    // This hook mints the SAME error value for the JIT, so the eval, IR and
    // JIT faces agree on what a missing key does.
    aura_set_jit_hash_miss_error(
        [](void* user, std::int64_t key) -> std::int64_t {
            auto* evp = static_cast<Evaluator*>(user);
            if (!evp)
                return 11; // void sentinel (no evaluator)
            return evp->make_hash_ref_missing_error(EvalValue{key}).val;
        },
        static_cast<void*>(&ev));

    // Issue #5558: JIT + - * overflow stores the same error value the
    // interpreter does, so display reads "integer overflow".
    aura_set_jit_fixnum_overflow(
        [](void* user) -> std::int64_t {
            auto* evp = static_cast<Evaluator*>(user);
            if (!evp)
                return ::aura::scale::kThirtyThree; // RefError 0
            return evp->make_fixnum_overflow_error().val;
        },
        static_cast<void*>(&ev));

    // Issue #5933: a failed cast/typed boundary in JIT code mints the same
    // TypeError value the IR and tree walker produce. The hook receives the
    // base tag (0=Int, 1=String, 2=Bool, 4=Float) and line<<16|col blame.
    aura_set_jit_cast_error(
        [](void* user, std::int64_t tag, std::int64_t blame, std::int64_t value) -> std::int64_t {
            auto* evp = static_cast<Evaluator*>(user);
            if (!evp)
                return ::aura::scale::kThirtyThree; // RefError 0
            const char* expected = tag == 0   ? "Int"
                                   : tag == 1 ? "String"
                                   : tag == 2 ? "Bool"
                                   : tag == 4 ? "Float"
                                              : "Value";
            // Issue #5940: name the actual type, exactly like the IR face.
            const char* got = aura::compiler::pure::numeric_operand_type_name(EvalValue{value});
            std::string msg = std::string("runtime type mismatch: expected ") + expected +
                              ", got " + got + " — blame: caller";
            if (blame != 0) {
                const auto blame_bits = static_cast<std::uint64_t>(blame);
                msg += std::format(" at {}:{}", (blame_bits >> ::aura::scale::kBits16) & 0xFFFFu,
                                   blame_bits & 0xFFFFu);
            }
            return evp->make_typed_error(msg, aura::diag::ErrorKind::TypeError).val;
        },
        static_cast<void*>(&ev));

    // Issue #5940: a non-numeric arithmetic operand in JIT code used to
    // escape as a bare RefError ("runtime error"). Mint the interpreter's
    // TypeError text with the operation and failing argument.
    aura_set_jit_arith_error(
        [](void* user, std::int64_t op, std::int64_t a, std::int64_t b,
           std::int64_t blame) -> std::int64_t {
            auto* evp = static_cast<Evaluator*>(user);
            if (!evp)
                return ::aura::scale::kThirtyThree; // RefError 0
            auto is_num = [](EvalValue v) { return types::is_int(v) || types::is_float(v); };
            const EvalValue av{a};
            const EvalValue bv{b};
            const bool a_bad = !is_num(av);
            const EvalValue bad = a_bad ? av : bv;
            const std::size_t arg_index = a_bad ? 1 : 2;
            std::string text;
            if (types::is_string(bad)) {
                const auto sidx = types::as_string_idx(bad);
                if (sidx < evp->string_heap_.size())
                    text = evp->copy_string_heap_at(sidx);
            }
            const std::string_view op_name = op == 1 ? "-" : op == 2 ? "*" : op == 3 ? "/" : "+";
            std::string msg =
                aura::compiler::pure::numeric_type_mismatch_detail(bad, text) +
                aura::compiler::pure::numeric_type_mismatch_op_suffix(op_name, arg_index) +
                " — blame: caller";
            if (blame != 0) {
                const auto blame_bits = static_cast<std::uint64_t>(blame);
                msg += std::format(" at {}:{}", (blame_bits >> ::aura::scale::kBits16) & 0xFFFFu,
                                   blame_bits & 0xFFFFu);
            }
            return evp->make_typed_error(msg, aura::diag::ErrorKind::TypeError).val;
        },
        static_cast<void*>(&ev));

    // Issue #5558: catch binds the cause string (IR Local operands[2]==1).
    // The cause lives in this evaluator's string heap; display reads the
    // JIT pool, so re-intern the bytes the way the vector walk does.
    aura_set_jit_error_cause(
        [](void* user, std::int64_t val) -> std::int64_t {
            auto* evp = static_cast<Evaluator*>(user);
            if (!evp)
                return val;
            const auto cause = evp->error_cause_value(EvalValue{val});
            if (!is_string(cause))
                return cause.val;
            const auto sidx = as_string_idx(cause);
            const auto strings = evp->string_heap();
            if (sidx >= strings.size())
                return aura_alloc_string_len("", 0);
            const std::string_view content = strings.view(sidx);
            return aura_alloc_string_len(content.data(), content.size());
        },
        static_cast<void*>(&ev));

    // Issue #5176: (vector ...) stores elements in this evaluator's heap and
    // returns a tagged RefVector word. JIT display has no heap of its own, so
    // it was printing that word (141). Walk the same slot io_print_val uses.
    aura_set_jit_vector_walk(
        [](void* user, std::int64_t vec_word, void (*emit)(std::int64_t, void*), void* ctx) -> int {
            auto* evp = static_cast<Evaluator*>(user);
            if (!evp || !emit)
                return 0;
            const EvalValue v{vec_word};
            if (!is_vector(v))
                return 0;
            const auto idx = as_vector_idx(v);
            const auto heap = evp->vector_heap();
            if (idx >= heap.size())
                return 0;
            // Copy first. Nested display re-enters this walk and must not
            // invalidate the span being iterated.
            std::vector<std::int64_t> words;
            words.reserve(heap[idx].size());
            const auto strings = evp->string_heap();
            for (const auto& elem : heap[idx]) {
                // PrimCall stores evaluator string indices (#2575). The JIT
                // pool does not have those slots, so display would print "".
                if (is_string(elem)) {
                    const auto sidx = as_string_idx(elem);
                    if (sidx < strings.size()) {
                        const std::string_view content = strings.view(sidx);
                        words.push_back(aura_alloc_string_len(content.data(), content.size()));
                        continue;
                    }
                }
                words.push_back(elem.val);
            }
            for (const auto word : words)
                emit(word, ctx);
            return 1;
        },
        static_cast<void*>(&ev));
}

} // namespace aura::compiler::primitives_detail

extern "C" std::uint64_t aura_displayed_error_count() noexcept {
    return aura::compiler::primitives_detail::g_displayed_errors.load(std::memory_order_relaxed);
}

extern "C" std::uint8_t aura_displayed_error_kind() noexcept {
    return aura::compiler::primitives_detail::g_displayed_error_kind.load(
        std::memory_order_relaxed);
}
