// Issue #5549: IRModule → one ISO C17 translation unit.
//
// Each IRFunction becomes `static aura_v fn_N(AuraCAct* aura_c_act)`.
// Blocks are labels and Branch/Jump are goto. Every IROpcode is written
// out; an opcode outside the 55-wide enum is a located refusal. The same
// module emits the same bytes (no clocks, no heap addresses).
module;
#include "core/scale_constants.hh"
#include "core/escape_analysis.hh" // Issue #5735: NoEscape stack allocation in AOT-C
#include "core/transparent_string_hash.hh"
#include <cctype>
#include <cstdint>
#include <cstdlib>
#include <fstream>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>
export module aura.compiler.aot_c;
import std;
import aura.compiler.ir;
import aura.core.type;
namespace aura::compiler {
export class AotCDiagnostic {
public:
    void set_path(std::string path) { path_ = std::move(path); }
    void set_line(std::uint32_t line) noexcept { line_ = line; }
    void set_column(std::uint32_t column) noexcept { column_ = column; }
    void set_opcode(std::string opcode) { opcode_ = std::move(opcode); }
    void set_detail(std::string detail) { detail_ = std::move(detail); }
    [[nodiscard]] std::string format() const {
        const char* shown = path_.empty() ? "-" : path_.c_str();
        return std::format("error: {}:{}:{}: cannot emit C: {} ({})", shown, line_, column_,
                           opcode_, detail_);
    }

private:
    std::string path_;
    std::uint32_t line_ = 1;
    std::uint32_t column_ = 1;
    std::string opcode_;
    std::string detail_;
};
export class AotCResult {
public:
    [[nodiscard]] bool succeeded() const noexcept {
        return diagnostics_.empty() && !source_.empty();
    }
    [[nodiscard]] const std::string& source() const noexcept { return source_; }
    [[nodiscard]] const std::vector<AotCDiagnostic>& diagnostics() const noexcept {
        return diagnostics_;
    }
    void add(AotCDiagnostic diagnostic) { diagnostics_.push_back(std::move(diagnostic)); }
    void set_source(std::string source) { source_ = std::move(source); }

private:
    std::string source_;
    std::vector<AotCDiagnostic> diagnostics_;
};
export class AotCRequest {
public:
    void set_module(const aura::ir::IRModule* module) noexcept { module_ = module; }
    void set_origin(std::string_view origin) { origin_ = std::string(origin); }
    void set_prelude_lines(std::uint32_t lines) noexcept { prelude_lines_ = lines; }
    void set_prim_names(std::vector<std::string> names) { prim_names_ = std::move(names); }
    // Variable node → name. Null when the caller has no flat. Used so a
    // user cell-get of a shadowed primitive (`(define sqrt sqrt)` in the
    // inlined prelude) still reports that name.
    void set_var_names(const std::unordered_map<std::uint32_t, std::string>* names) noexcept {
        var_names_ = names;
    }
    // Issue #5680: names the user's source defines at the top level. A
    // family prefix (hash-, workspace, ...) must not classify one of these
    // as an unimplemented primitive.
    void set_defined_names(const std::unordered_set<std::string, aura::core::TransparentStringHash,
                                                    std::equal_to<>>* names) noexcept {
        defined_names_ = names;
    }
    // Issue #5569: emit native int64_t/double locals for slots whose
    // static type is proven. On by default; AURA_AOT_C_SPECIALIZE=0 (or
    // a test request) restores the generic aura_v body for a diff run.
    void set_specialize_static(bool enabled) noexcept { specialize_static_ = enabled; }
    // Issue #5570: profile-selected hot functions. When active, only a
    // hot function takes the typed body; everything else stays generic.
    void set_profile_hot(std::vector<std::string> names) {
        profile_hot_.clear();
        for (auto& name : names)
            profile_hot_.insert(std::move(name));
        profile_active_ = true;
    }
    [[nodiscard]] const aura::ir::IRModule* module() const noexcept { return module_; }
    [[nodiscard]] std::string_view origin() const noexcept { return origin_; }
    [[nodiscard]] std::uint32_t prelude_lines() const noexcept { return prelude_lines_; }
    [[nodiscard]] const std::vector<std::string>& prim_names() const noexcept {
        return prim_names_;
    }
    [[nodiscard]] const std::unordered_map<std::uint32_t, std::string>* var_names() const noexcept {
        return var_names_;
    }
    [[nodiscard]] const std::unordered_set<std::string, aura::core::TransparentStringHash,
                                           std::equal_to<>>*
    defined_names() const noexcept {
        return defined_names_;
    }
    [[nodiscard]] bool specialize_static() const noexcept { return specialize_static_; }
    [[nodiscard]] bool profile_active() const noexcept { return profile_active_; }
    [[nodiscard]] bool profile_hot(std::string_view name) const {
        return profile_hot_.contains(name);
    }

private:
    const aura::ir::IRModule* module_ = nullptr;
    std::string origin_;
    std::uint32_t prelude_lines_ = 0;
    std::vector<std::string> prim_names_;
    const std::unordered_map<std::uint32_t, std::string>* var_names_ = nullptr;
    const std::unordered_set<std::string, aura::core::TransparentStringHash, std::equal_to<>>*
        defined_names_ = nullptr;
    bool specialize_static_ = true;
    bool profile_active_ = false;
    std::unordered_set<std::string, aura::core::TransparentStringHash, std::equal_to<>>
        profile_hot_;
};
// Issue #5551: one located refusal from the coverage walk. `unbound` selects
// UnboundVariable (exit 4); every other row is a type error (exit 1).
export class AotCRefusal {
public:
    void set_message(std::string message) { message_ = std::move(message); }
    void set_line(std::uint32_t line) noexcept { line_ = line; }
    void set_column(std::uint32_t column) noexcept { column_ = column; }
    void set_unbound(bool unbound) noexcept { unbound_ = unbound; }
    [[nodiscard]] const std::string& message() const noexcept { return message_; }
    [[nodiscard]] std::uint32_t line() const noexcept { return line_; }
    [[nodiscard]] std::uint32_t column() const noexcept { return column_; }
    [[nodiscard]] bool unbound() const noexcept { return unbound_; }

private:
    std::string message_;
    std::uint32_t line_ = 0;
    std::uint32_t column_ = 0;
    bool unbound_ = false;
};
export class AotCSupportResult {
public:
    void add(AotCRefusal refusal) { refusals_.push_back(std::move(refusal)); }
    void set_exit_code(int code) noexcept { exit_code_ = code; }
    [[nodiscard]] const std::vector<AotCRefusal>& refusals() const noexcept { return refusals_; }
    [[nodiscard]] int exit_code() const noexcept { return exit_code_; }

private:
    std::vector<AotCRefusal> refusals_;
    int exit_code_ = 0;
};
namespace {
    class Site {
    public:
        void set_path(std::string path) { path_ = std::move(path); }
        void set_line(std::uint32_t line) noexcept { line_ = line; }
        void set_column(std::uint32_t column) noexcept { column_ = column; }
        [[nodiscard]] const std::string& path() const noexcept { return path_; }
        [[nodiscard]] std::uint32_t line() const noexcept { return line_; }
        [[nodiscard]] std::uint32_t column() const noexcept { return column_; }

    private:
        std::string path_;
        std::uint32_t line_ = 1;
        std::uint32_t column_ = 1;
    };
    [[nodiscard]] std::string c_escape(std::string_view text) {
        std::string out;
        out.reserve(text.size() + 8);
        for (const unsigned char byte : text) {
            switch (byte) {
                case '\\':
                    out += R"(\\)";
                    break;
                case '"':
                    out += R"(\")";
                    break;
                case '\n':
                    out += R"(\n)";
                    break;
                case '\r':
                    out += R"(\r)";
                    break;
                case '\t':
                    out += R"(\t)";
                    break;
                default:
                    if (byte < ::aura::scale::kBits32 || byte > 126) {
                        out += std::format("\\{:03o}", static_cast<unsigned>(byte));
                    } else {
                        out.push_back(static_cast<char>(byte));
                    }
                    break;
            }
        }
        return out;
    }
    [[nodiscard]] std::string comment_text(std::string_view text) {
        std::string out;
        out.reserve(text.size());
        for (std::size_t idx = 0; idx < text.size(); ++idx) {
            const auto byte = static_cast<unsigned char>(text[idx]);
            if (byte == static_cast<unsigned char>('*') && idx + 1 < text.size() &&
                static_cast<unsigned char>(text[idx + 1]) == static_cast<unsigned char>('/')) {
                out += "* ";
                continue;
            }
            if (byte < ::aura::scale::kBits32 || byte == ::aura::scale::kOneTwentySeven)
                out.push_back(' ');
            else
                out.push_back(static_cast<char>(byte));
        }
        return out;
    }
    // func_and_node packs the function index in the high half and the AST node
    // in the low half. origin sits between the two integers so they are not
    // adjacent parameters.
    [[nodiscard]] Site locate(const aura::ir::IRModule& mod, std::uint64_t func_and_node,
                              std::string_view origin, std::uint32_t prelude_lines) {
        const auto func_index = static_cast<std::uint32_t>(func_and_node >> 32u);
        const auto node = static_cast<std::uint32_t>(func_and_node & 0xffffffffu);
        Site site;
        site.set_path(std::string(origin));
        const aura::ir::ClosureBridgeData::NodeLoc* found = nullptr;
        const auto scan = [&](const aura::ir::ClosureBridgeData& bridge) {
            if (found != nullptr || node == 0)
                return;
            for (const auto& loc : bridge.node_locs) {
                if (loc.node == node) {
                    found = &loc;
                    return;
                }
            }
        };
        if (func_index < mod.closure_bridge.size())
            scan(mod.closure_bridge[func_index]);
        if (found == nullptr) {
            for (const auto& bridge : mod.closure_bridge)
                scan(bridge);
        }
        if (found == nullptr)
            return site;
        site.set_line(found->line == 0 ? 1u : found->line);
        site.set_column(found->col == 0 ? 1u : found->col);
        if (prelude_lines > 0 && site.line() <= prelude_lines) {
            site.set_path("<prelude>");
            return site;
        }
        if (prelude_lines > 0 && site.line() > prelude_lines)
            site.set_line(site.line() - prelude_lines);
        return site;
    }
    // A node the bridge did not record, or a node inside the spliced
    // prelude, is not a user error. Line 1 column 1 from a missing node
    // stays on the origin and must not be reported.
    struct UserSite {
        Site site;
        bool user = false;
    };
    [[nodiscard]] UserSite user_site(const aura::ir::IRModule& mod, std::uint32_t func_index,
                                     std::uint32_t node, std::string_view origin,
                                     std::uint32_t prelude_lines) {
        UserSite located;
        if (node == 0)
            return located;
        const aura::ir::ClosureBridgeData::NodeLoc* found = nullptr;
        if (func_index < mod.closure_bridge.size())
            found = aura::ir::find_bridge_node_loc(mod.closure_bridge[func_index], node);
        if (found == nullptr) {
            for (const auto& bridge : mod.closure_bridge) {
                found = aura::ir::find_bridge_node_loc(bridge, node);
                if (found != nullptr)
                    break;
            }
        }
        if (found == nullptr)
            return located;
        const auto packed = (static_cast<std::uint64_t>(func_index) << 32u) | node;
        located.site = locate(mod, packed, origin, prelude_lines);
        located.user = located.site.path() != "<prelude>";
        return located;
    }
    [[nodiscard]] const char* opcode_name(aura::ir::IROpcode opcode) {
        const auto* info = aura::ir::lookup_opcode(opcode);
        return info != nullptr ? info->name.data() : "opcode";
    }
    void refuse(AotCResult& result, const Site& site, std::string op_name,
                std::string_view detail) {
        AotCDiagnostic diagnostic;
        diagnostic.set_path(site.path());
        diagnostic.set_line(site.line());
        diagnostic.set_column(site.column());
        diagnostic.set_opcode(op_name.empty() ? std::string("opcode") : std::move(op_name));
        diagnostic.set_detail(std::string(detail));
        result.add(std::move(diagnostic));
    }
    [[nodiscard]] bool block_exists(const aura::ir::IRFunction& func, std::uint32_t block_id) {
        for (const auto& block : func.blocks) {
            if (block.id == block_id)
                return true;
        }
        return false;
    }
    [[nodiscard]] bool block_ids_unique(const aura::ir::IRFunction& func) {
        for (std::size_t left = 0; left < func.blocks.size(); ++left) {
            for (std::size_t right = left + 1; right < func.blocks.size(); ++right) {
                if (func.blocks[left].id == func.blocks[right].id)
                    return false;
            }
        }
        return true;
    }
    [[nodiscard]] std::uint32_t slot_span(const aura::ir::IRFunction& func) {
        std::uint32_t span = func.local_count == 0 ? 1u : func.local_count;
        const auto note_slot = [&span](std::uint32_t slot) {
            if (slot < 1000000u && slot + 1 > span)
                span = slot + 1;
        };
        // base is the high half and count is the low half.
        const auto note_range = [&note_slot](std::uint64_t packed) {
            const auto base = static_cast<std::uint32_t>(packed >> 32u);
            const auto count = static_cast<std::uint32_t>(packed & 0xffffffffu);
            if (count > 100000u)
                return;
            for (std::uint32_t step = 0; step < count; ++step) {
                if (base > 1000000u - step)
                    break;
                note_slot(base + step);
            }
        };
        for (const auto& block : func.blocks) {
            for (const auto& inst : block.instructions) {
                const auto& ops = inst.operands;
                using aura::ir::IROpcode;
                switch (inst.opcode) {
                    case IROpcode::Nop:
                    case IROpcode::Jump:
                    case IROpcode::TryBegin:
                        break;
                    case IROpcode::Arg:
                    case IROpcode::ConstI64:
                    case IROpcode::ConstF64:
                    case IROpcode::ConstString:
                    case IROpcode::ConstBool:
                    case IROpcode::ConstVoid:
                    case IROpcode::Primitive:
                    case IROpcode::NewCell:
                    case IROpcode::Return:
                    case IROpcode::TryEnd:
                    case IROpcode::DropOp:
                    case IROpcode::ArenaPop:
                        note_slot(ops[0]);
                        break;
                    case IROpcode::Local:
                    case IROpcode::Not:
                    case IROpcode::CellGet:
                    case IROpcode::CellSet:
                    case IROpcode::Car:
                    case IROpcode::Cdr:
                    case IROpcode::Raise:
                    case IROpcode::IsError:
                    case IROpcode::LinearWrap:
                    case IROpcode::MoveOp:
                    case IROpcode::BorrowOp:
                    case IROpcode::MutBorrowOp:
                    case IROpcode::RefCountOp:
                    case IROpcode::TopCellLoad:
                        note_slot(ops[0]);
                        note_slot(ops[1]);
                        break;
                    case IROpcode::Add:
                    case IROpcode::Sub:
                    case IROpcode::Mul:
                    case IROpcode::Div:
                    case IROpcode::Eq:
                    case IROpcode::Lt:
                    case IROpcode::Gt:
                    case IROpcode::Le:
                    case IROpcode::Ge:
                    case IROpcode::And:
                    case IROpcode::Or:
                    case IROpcode::MakePair:
                    case IROpcode::CastOp:
                    case IROpcode::HashRef:
                    case IROpcode::HashSet:
                    case IROpcode::HashRemove:
                        note_slot(ops[0]);
                        note_slot(ops[1]);
                        note_slot(ops[2]);
                        break;
                    case IROpcode::Branch:
                        note_slot(ops[0]);
                        break;
                    case IROpcode::Call:
                        note_slot(ops[0]);
                        note_slot(ops[3]);
                        note_slot(ops[1]);
                        note_range((static_cast<std::uint64_t>(ops[1]) << 32u) | ops[2]);
                        break;
                    case IROpcode::MakeClosure:
                        note_slot(ops[0]);
                        break;
                    case IROpcode::Capture:
                    case IROpcode::CaptureRef:
                        note_slot(ops[0]);
                        note_slot(ops[2]);
                        break;
                    case IROpcode::Apply:
                        note_slot(ops[0]);
                        note_slot(ops[2]);
                        if (ops[0] < 1000000u)
                            note_slot(ops[0] + 1u);
                        if (ops[1] > 0 && ops[1] < 100000u && ops[0] < 1000000u)
                            note_range((static_cast<std::uint64_t>(ops[0] + 1u) << 32u) | ops[1]);
                        break;
                    case IROpcode::PrimCall:
                        note_slot(ops[3]);
                        note_slot(ops[1]);
                        note_range((static_cast<std::uint64_t>(ops[1]) << 32u) | ops[2]);
                        break;
                    case IROpcode::ArenaPush:
                    case IROpcode::GuardShape:
                        note_slot(ops[0]);
                        note_slot(ops[1]);
                        break;
                    case IROpcode::TopCellStore:
                        note_slot(ops[1]);
                        break;
                    default:
                        break;
                }
            }
        }
        if (span == 0)
            span = 1;
        return span;
    }
    [[nodiscard]] std::string i64_literal(std::int64_t value) {
        if (value == std::numeric_limits<std::int64_t>::min())
            return "(-9223372036854775807LL-1)";
        return std::format("{}LL", value);
    }
    void append_stmt(std::string& out, const Site& site, const char* op_name,
                     std::string_view stmt) {
        out += "  /* ";
        const std::string_view shown = site.path().empty() ? std::string_view{"-"} : site.path();
        out += comment_text(shown);
        out += std::format(":{}:{} {} */\n  aura_c_line = {}u;\n  aura_c_col = {}u;\n  ",
                           site.line(), site.column(), op_name == nullptr ? "opcode" : op_name,
                           site.line(), site.column());
        out += stmt;
        out.push_back('\n');
    }
    constexpr const char* kPreamble = R"AOTC(
#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include "aura_rt.h"
typedef int64_t aura_v;
#define AURA_V_FALSE 3LL
#define AURA_V_TRUE 7LL
#define AURA_V_VOID 11LL
#define AURA_V_UNSPEC 15LL
#define AURA_FIXNUM_MAX ((long long)((1ULL << 62) - 1))
#define AURA_FIXNUM_MIN (-AURA_FIXNUM_MAX - 1)
#define AURA_I64_MAX 9223372036854775807LL
#define AURA_I64_MIN (-AURA_I64_MAX - 1)
/* 1: __builtin_*_overflow. 0: handwritten range checks (#5558). */
#ifndef AURA_C_OVERFLOW_BUILTIN
#define AURA_C_OVERFLOW_BUILTIN 1
#endif
#define AURA_C_IS_FIXNUM(v) ((((long long)(v)) & 1) == 0)
#define AURA_C_IS_REF(v) ((((long long)(v)) & 3) == 1)
#define AURA_C_REF(ty, idx) \
    ((aura_v)((((unsigned long long)(idx)) << 6) | (((unsigned long long)(ty)) << 2) | 1ULL))
#define AURA_C_REF_TYPE(v) ((unsigned)((((unsigned long long)(v)) >> 2) & 15ULL))
#define AURA_C_REF_IDX(v) (((unsigned long long)(v)) >> 6)
#define AURA_C_MAKE_FLOAT(i) ((aura_v)((((unsigned long long)(i)) << 8) | 35ULL))
#define AURA_C_MAKE_STRING(i) ((aura_v)((((unsigned long long)(i)) << 8) | 39ULL))
#define AURA_C_MAKE_SYMBOL(i) ((aura_v)((((unsigned long long)(i)) << 8) | 43ULL))
#define AURA_C_IS_FLOAT(v) (aura_abi_is_float((uint64_t)(v)) != 0)
#define AURA_C_IS_STRING(v) ((((long long)(v)) & 255) == 39)
#define AURA_C_IS_SYMBOL(v) ((((long long)(v)) & 255) == 43)
#define AURA_C_PAYLOAD(v) (((unsigned long long)(v)) >> 8)
#define AURA_C_TY_PAIR 0u
#define AURA_C_TY_CLOSURE 1u
#define AURA_C_TY_CELL 2u
#define AURA_C_TY_VECTOR 3u
#define AURA_C_TY_HASH 4u
#define AURA_C_TY_PRIM 5u
#define AURA_C_TY_OPAQUE 6u
#define AURA_C_TY_FFI_FN 7u
#define AURA_C_TY_ERROR 8u
#define AURA_C_TY_VIEW 9u
#define AURA_C_TY_LINEAR 10u
/* Tag 12u is reserved for IMM_TY (immutable-hash) in lib/rt/prim.c. */
#define AURA_C_TY_SPAIR 13u
#define AURA_C_TY_SHASH 14u
#define AURA_C_TY_SCLOSURE 15u
#define AURA_C_CAP 4096u
#define AURA_C_SPAIR_CAP 4096u
#define AURA_C_SHASH_CAP 64u
#define AURA_C_SHASH_SLOTS 32u
#define AURA_C_SCLOSURE_CAP 128u
#define AURA_C_SCLOSURE_ENV 16u
/* Issue #5735: Stack-discipline bump pools for compile-time NoEscape pairs,
 * local hashes, and internal closures — zero heap allocation, LIFO unwind on
 * function exit, and visited by aura_c_visit_roots for GC root soundness. */
static aura_v aura_c_sp_pool[AURA_C_SPAIR_CAP * 2u];
static uint32_t aura_c_sp_top;
static aura_v aura_c_sh_keys[AURA_C_SHASH_CAP * AURA_C_SHASH_SLOTS];
static aura_v aura_c_sh_vals[AURA_C_SHASH_CAP * AURA_C_SHASH_SLOTS];
static uint32_t aura_c_sh_len[AURA_C_SHASH_CAP];
static aura_v aura_c_sh_overflow[AURA_C_SHASH_CAP];
static uint32_t aura_c_sh_top;
static uint32_t aura_c_sc_func[AURA_C_SCLOSURE_CAP];
static uint32_t aura_c_sc_env_n[AURA_C_SCLOSURE_CAP];
static aura_v aura_c_sc_env[AURA_C_SCLOSURE_CAP * AURA_C_SCLOSURE_ENV];
static uint32_t aura_c_sc_top;
static uint32_t aura_c_depth;
static int aura_c_depth_hit;
static aura_v aura_c_tail_buf[64];
static uint32_t aura_c_tail_argc;
static uint32_t aura_c_tail_func;
static uint32_t aura_c_tail_env_n;
static int64_t* aura_c_tail_env;
static int aura_c_tail_on;
static int aura_c_hold;
static volatile uint32_t aura_c_keep;
static uint32_t aura_c_try_depth;
static int aura_c_displayed_error;
static uint32_t aura_c_line;
static uint32_t aura_c_col;
static const char* aura_c_origin;
static const char* aura_c_lit_lookup(uint64_t idx);
static uint32_t aura_c_lit_count(void);
static aura_v aura_c_arg_at(aura_v* base, uint32_t argc, uint32_t idx);
/* Issue #5679: runtime strings grow instead of living in 128 fixed
 * 160-byte slots. The payload is the literal count plus this table's
 * index; mutable strings keep a separate index space above
 * AURA_C_DYN_LIMIT so a growing table can never collide with them. */
typedef struct { char* bytes; uint32_t len; } AuraCDynStr;
static AuraCDynStr* aura_c_dyn;
static uint32_t aura_c_dyn_n;
static uint32_t aura_c_dyn_cap;
#define AURA_C_DYN_LIMIT (1u << 24)
static char aura_c_mut_store[64][160];
static uint32_t aura_c_mut_len[64];
static uint32_t aura_c_mut_n;
static char aura_c_lit_shadow_buf[32][160];
static uint32_t aura_c_lit_shadow_len[32];
static uint32_t aura_c_lit_shadow_idx[32];
static uint32_t aura_c_lit_shadow_n;
static const char* aura_c_err_msg[AURA_C_CAP];
static uint32_t aura_c_err_line[AURA_C_CAP];
static uint32_t aura_c_err_col[AURA_C_CAP];
static unsigned char aura_c_err_kind[AURA_C_CAP];
static void aura_c_depth_fail(void) {
    if (aura_c_depth_hit)
        return;
    aura_c_depth_hit = 1;
    fprintf(stderr, "error: internal error: recursion depth exceeded (>1048576)\n");
    fflush(stderr);
}
/* One heap activation. The C stack cannot reach the interpreter cap
 * (1048576 frames); the driver in the image loops these instead. The
 * act is never realloc'd, so the embedded AuraRtFrame address stays
 * stable for the collector. Slots are a separate block. */
typedef struct AuraCAct AuraCAct;
struct AuraCAct {
    AuraCAct* parent;
    AuraCAct* link_next;
    AuraCAct* link_prev;
    aura_v* slots;
    uint32_t span;
    uint32_t cap_n;
    uint32_t func;
    uint32_t pc;
    uint32_t argc;
    uint32_t try_h[32];
    uint32_t try_p[32];
    uint32_t try_sp;
    uint32_t req_base;
    uint32_t req_argc;
    uint32_t req_dst;
    int susp;
    aura_v req_callee;
    aura_v result;
    uint32_t sp_mark;
    uint32_t sh_mark;
    uint32_t sc_mark;
    int marks_set;
    AuraRtFrame frame;
};
static AuraCAct* aura_c_live;
static aura_v aura_c_pack[65];
static aura_v aura_c_ret;
static aura_v aura_c_err_cause[AURA_C_CAP];
static uint32_t aura_c_err_n;
static aura_v aura_c_tops[AURA_C_CAP];
static aura_v aura_c_linear[AURA_C_CAP];
static uint32_t aura_c_linear_n;
static int aura_c_truthy(aura_v val) { return val != AURA_V_FALSE; }
static aura_v aura_c_box_i64(long long num) {
    if (num > AURA_FIXNUM_MAX || num < AURA_FIXNUM_MIN)
        return aura_rt_box_f64((double)num);
    return (aura_v)((unsigned long long)num << 1);
}
static long long aura_c_unbox_i64(aura_v val) { return (long long)val >> 1; }
static int aura_c_as_num(aura_v val, double* out) {
    if (AURA_C_IS_FIXNUM(val)) {
        *out = (double)aura_c_unbox_i64(val);
        return 1;
    }
    if (AURA_C_IS_FLOAT(val)) {
        *out = aura_rt_float_of(val);
        return 1;
    }
    return 0;
}
static const char* aura_c_bytes_n(aura_v val, size_t* len) {
    unsigned long long idx;
    int is_str = AURA_C_IS_STRING(val);
    uint32_t s;
    const char* lit;
    if (!is_str && !AURA_C_IS_SYMBOL(val)) {
        if (len != 0)
            *len = 0;
        return 0;
    }
    idx = AURA_C_PAYLOAD(val);
    if (idx < aura_c_lit_count()) {
        if (is_str) {
            for (s = 0; s < aura_c_lit_shadow_n; ++s) {
                if (aura_c_lit_shadow_idx[s] == (uint32_t)idx) {
                    if (len != 0)
                        *len = aura_c_lit_shadow_len[s];
                    return aura_c_lit_shadow_buf[s];
                }
            }
        }
        lit = aura_c_lit_lookup(idx);
        if (len != 0)
            *len = lit == 0 ? 0 : strlen(lit);
        return lit;
    }
    idx -= aura_c_lit_count();
    if (idx < AURA_C_DYN_LIMIT) {
        if (idx >= aura_c_dyn_n || aura_c_dyn[idx].bytes == 0) {
            if (len != 0)
                *len = 0;
            return 0;
        }
        if (len != 0)
            *len = aura_c_dyn[idx].len;
        return aura_c_dyn[idx].bytes;
    }
    idx -= AURA_C_DYN_LIMIT;
    if (is_str && idx < aura_c_mut_n) {
        if (len != 0)
            *len = aura_c_mut_len[idx];
        return aura_c_mut_store[idx];
    }
    if (len != 0)
        *len = 0;
    return 0;
}
static const char* aura_c_bytes(aura_v val) { return aura_c_bytes_n(val, 0); }
/* Issue #5679: grow the dynamic table. Each entry owns its bytes, so a
 * caller can file any length (the old fixed 160-byte slot could not). */
static int aura_c_dyn_reserve(uint32_t need) {
    uint32_t cap;
    AuraCDynStr* grown;
    if (need <= aura_c_dyn_cap)
        return 1;
    cap = aura_c_dyn_cap == 0 ? 64u : aura_c_dyn_cap;
    while (cap < need) {
        if (cap > AURA_C_DYN_LIMIT / 2u)
            return 0;
        cap *= 2u;
    }
    grown = (AuraCDynStr*)realloc(aura_c_dyn, (size_t)cap * sizeof *grown);
    if (grown == 0)
        return 0;
    aura_c_dyn = grown;
    aura_c_dyn_cap = cap;
    return 1;
}
/* Return 0 when the pool cannot grow; the caller turns that into a real
 * "string pool exhausted" diagnostic. It must never alias literal 0. */
static aura_v aura_c_intern_n(const char* text, size_t n, int allow_trunc) {
    uint32_t i;
    char* copy;
    (void)allow_trunc;
    if (text == 0) {
        text = "";
        n = 0;
    }
    if (n > 0xFFFFFFFFu)
        return 0;
    for (i = 0; i < aura_c_dyn_n; ++i) {
        if (aura_c_dyn[i].len == (uint32_t)n && memcmp(aura_c_dyn[i].bytes, text, n) == 0)
            return AURA_C_MAKE_STRING(aura_c_lit_count() + i);
    }
    if (aura_c_dyn_n >= AURA_C_DYN_LIMIT || !aura_c_dyn_reserve(aura_c_dyn_n + 1))
        return 0;
    copy = (char*)malloc(n + 1u);
    if (copy == 0)
        return 0;
    if (n > 0)
        memcpy(copy, text, n);
    copy[n] = 0;
    aura_c_dyn[aura_c_dyn_n].bytes = copy;
    aura_c_dyn[aura_c_dyn_n].len = (uint32_t)n;
    i = aura_c_dyn_n++;
    return AURA_C_MAKE_STRING(aura_c_lit_count() + i);
}
static aura_v aura_c_dyn_string(const char* text) {
    if (text == 0)
        text = "";
    return aura_c_intern_n(text, strlen(text), 1);
}
/* kind 0: bare (fixnum overflow). Display keeps the historical line.
 * kind 1: type error. kind 2: the program's own error or raise. */
static aura_v aura_c_push_error(aura_v cause, const char* msg, unsigned char kind) {
    uint32_t idx;
    if (aura_c_err_n >= AURA_C_CAP)
        return AURA_V_VOID;
    idx = aura_c_err_n++;
    aura_c_err_cause[idx] = cause;
    aura_c_err_msg[idx] = msg;
    aura_c_err_kind[idx] = kind;
    if (aura_c_line != 0u) {
        aura_c_err_line[idx] = aura_c_line;
        aura_c_err_col[idx] = aura_c_col == 0u ? 1u : aura_c_col;
    } else {
        aura_c_err_line[idx] = 0u;
        aura_c_err_col[idx] = 0u;
    }
    return AURA_C_REF(AURA_C_TY_ERROR, idx);
}
static aura_v aura_c_make_error(aura_v cause) { return aura_c_push_error(cause, 0, 0); }
static aura_v aura_c_type_error(const char* msg) {
    return aura_c_push_error(aura_c_dyn_string(msg), 0, 1);
}
/* Fixnum overflow stays unlocated, matching the interpreter display. */
static aura_v aura_c_overflow_error(void) {
    uint32_t saved_line = aura_c_line;
    uint32_t saved_col = aura_c_col;
    aura_v err;
    aura_c_line = 0u;
    aura_c_col = 0u;
    err = aura_c_type_error("integer overflow");
    aura_c_line = saved_line;
    aura_c_col = saved_col;
    return err;
}
static aura_v aura_c_user_error(aura_v cause) { return aura_c_push_error(cause, 0, 2); }
static int aura_c_is_error(aura_v val) {
    return AURA_C_IS_REF(val) && AURA_C_REF_TYPE(val) == AURA_C_TY_ERROR;
}
static aura_v aura_c_error_cause(aura_v val) {
    unsigned long long idx;
    if (!aura_c_is_error(val))
        return val;
    idx = AURA_C_REF_IDX(val);
    if (idx >= aura_c_err_n)
        return AURA_V_VOID;
    return aura_c_err_cause[idx];
}
static const char* aura_c_err_text(uint32_t idx, int display_face) {
    const char* lit;
    if (aura_c_err_kind[idx] == 0)
        return display_face ? "runtime error" : "<error>";
    lit = aura_c_bytes(aura_c_err_cause[idx]);
    if (lit != 0)
        return lit;
    if (aura_c_err_msg[idx] != 0)
        return aura_c_err_msg[idx];
    return "<error>";
}
static void aura_c_report(aura_v val, int display_face) {
    unsigned long long idx;
    const char* text;
    const char* phrase;
    uint32_t line;
    uint32_t col;
    if (!aura_c_is_error(val))
        return;
    idx = AURA_C_REF_IDX(val);
    if (idx >= aura_c_err_n)
        return;
    if (aura_c_err_kind[idx] == 0 && display_face) {
        fprintf(stderr, "error: type error: runtime error\n");
        fflush(stderr);
        aura_c_displayed_error = 1;
        return;
    }
    text = aura_c_err_text((uint32_t)idx, display_face);
    phrase = aura_c_err_kind[idx] == 2 ? "error" : "type error";
    line = aura_c_err_line[idx];
    col = aura_c_err_col[idx];
    if (line != 0u && aura_c_origin != 0 && aura_c_origin[0] != 0)
        fprintf(stderr, "error: %s:%u:%u: %s: %s\n", aura_c_origin, line, col, phrase, text);
    else
        fprintf(stderr, "error: %s: %s\n", phrase, text);
    fflush(stderr);
    aura_c_displayed_error = 1;
}
static int aura_c_oom_reported;
static void aura_c_note_oom(void) {
    if (aura_c_oom_reported == 0) {
        fprintf(stderr, "error: out of memory\n");
        aura_c_oom_reported = 1;
    }
}
static aura_v aura_c_cons(aura_v car, aura_v cdr) {
    int64_t out = 0;
    if (aura_rt_cons(car, cdr, &out) != 0) {
        aura_c_note_oom();
        return aura_c_make_error(AURA_V_VOID);
    }
    return out;
}
static aura_v aura_c_spair_cons(aura_v car, aura_v cdr) {
    if (aura_c_sp_top < AURA_C_SPAIR_CAP) {
        uint32_t idx = aura_c_sp_top++;
        aura_c_sp_pool[idx * 2u] = car;
        aura_c_sp_pool[idx * 2u + 1u] = cdr;
        return AURA_C_REF(AURA_C_TY_SPAIR, idx);
    }
    return aura_c_cons(car, cdr);
}
static int aura_c_act_fit(AuraCAct* act, uint32_t span) {
    aura_v* slots;
    if (act == 0 || span == 0u || span > 100000u)
        return 0;
    if (act->slots != 0 && span <= act->cap_n) {
        act->span = span;
        return 1;
    }
    slots = (aura_v*)calloc((size_t)span, sizeof *slots);
    if (slots == 0) {
        aura_c_note_oom();
        return 0;
    }
    free(act->slots);
    act->slots = slots;
    act->span = span;
    act->cap_n = span;
    return 1;
}
static AuraCAct* aura_c_act_alloc(void) {
    AuraCAct* act = (AuraCAct*)calloc(1, sizeof *act);
    if (act == 0) {
        aura_c_note_oom();
        return 0;
    }
    act->link_next = aura_c_live;
    if (aura_c_live != 0)
        aura_c_live->link_prev = act;
    aura_c_live = act;
    return act;
}
static void aura_c_act_free(AuraCAct* act) {
    if (act == 0)
        return;
    aura_rt_frame_pop(&act->frame);
    if (act->link_prev != 0)
        act->link_prev->link_next = act->link_next;
    else
        aura_c_live = act->link_next;
    if (act->link_next != 0)
        act->link_next->link_prev = act->link_prev;
    free(act->slots);
    free(act);
}
static aura_v aura_c_car(aura_v val) {
    int64_t out = 0;
    if (AURA_C_IS_REF(val) && AURA_C_REF_TYPE(val) == AURA_C_TY_SPAIR) {
        unsigned long long idx = AURA_C_REF_IDX(val);
        if (idx < (unsigned long long)aura_c_sp_top)
            return aura_c_sp_pool[idx * 2u];
        return aura_c_type_error("car: stack pair out of range");
    }
    if (aura_rt_car(val, &out) != 0)
        return aura_c_type_error("car: not a pair");
    return out;
}
static aura_v aura_c_cdr(aura_v val) {
    int64_t out = 0;
    if (AURA_C_IS_REF(val) && AURA_C_REF_TYPE(val) == AURA_C_TY_SPAIR) {
        unsigned long long idx = AURA_C_REF_IDX(val);
        if (idx < (unsigned long long)aura_c_sp_top)
            return aura_c_sp_pool[idx * 2u + 1u];
        return aura_c_type_error("cdr: stack pair out of range");
    }
    if (aura_rt_cdr(val, &out) != 0)
        return aura_c_type_error("cdr: not a pair");
    return out;
}
static aura_v aura_c_make_closure(uint32_t func, uint32_t env_n) {
    int64_t out = 0;
    if (aura_rt_closure_new(func, env_n, &out) != 0)
        return aura_c_make_error(AURA_V_VOID);
    return out;
}
static aura_v aura_c_sclosure_new(uint32_t func, uint32_t env_n) {
    if (env_n <= AURA_C_SCLOSURE_ENV && aura_c_sc_top < AURA_C_SCLOSURE_CAP) {
        uint32_t idx = aura_c_sc_top++;
        uint32_t k;
        aura_c_sc_func[idx] = func;
        aura_c_sc_env_n[idx] = env_n;
        for (k = 0; k < env_n; ++k)
            aura_c_sc_env[idx * AURA_C_SCLOSURE_ENV + k] = AURA_V_VOID;
        return AURA_C_REF(AURA_C_TY_SCLOSURE, idx);
    }
    return aura_c_make_closure(func, env_n);
}
static int aura_c_closure_open(aura_v callee, uint32_t* func, int64_t** env, uint32_t* env_n) {
    if (AURA_C_IS_REF(callee) && AURA_C_REF_TYPE(callee) == AURA_C_TY_SCLOSURE) {
        unsigned long long idx = AURA_C_REF_IDX(callee);
        if (idx < (unsigned long long)aura_c_sc_top) {
            *func = aura_c_sc_func[idx];
            *env_n = aura_c_sc_env_n[idx];
            *env = &aura_c_sc_env[idx * AURA_C_SCLOSURE_ENV];
            return 0;
        }
        return -1;
    }
    return aura_rt_closure_open(callee, func, env, env_n);
}
static void aura_c_capture(aura_v clos_v, uint32_t env_idx, aura_v val) {
    if (AURA_C_IS_REF(clos_v) && AURA_C_REF_TYPE(clos_v) == AURA_C_TY_SCLOSURE) {
        unsigned long long idx = AURA_C_REF_IDX(clos_v);
        if (idx < (unsigned long long)aura_c_sc_top && env_idx < AURA_C_SCLOSURE_ENV)
            aura_c_sc_env[idx * AURA_C_SCLOSURE_ENV + env_idx] = val;
        return;
    }
    aura_rt_closure_capture(clos_v, env_idx, val);
}
static aura_v aura_c_cell_new(void) {
    int64_t out = 0;
    if (aura_rt_cell_new(&out) != 0)
        return aura_c_make_error(AURA_V_VOID);
    return out;
}
static void aura_c_cell_set(aura_v cell, aura_v val) { aura_rt_cell_set(cell, val); }
static aura_v aura_c_cell_get(aura_v cell) {
    int64_t out = 0;
    if (aura_rt_cell_get(cell, &out) != 0)
        return AURA_V_VOID;
    return out;
}
static aura_v aura_c_top_load(uint32_t idx) {
    if (idx >= AURA_C_CAP)
        return AURA_V_VOID;
    return aura_c_tops[idx];
}
static void aura_c_top_store(uint32_t idx, aura_v val) {
    if (idx < AURA_C_CAP)
        aura_c_tops[idx] = val;
}
static aura_v aura_c_vec_new(aura_v* base, uint32_t argc) {
    int64_t out = 0;
    if (aura_rt_vec_new(base, argc, &out) != 0)
        return aura_c_make_error(AURA_V_VOID);
    return out;
}
static aura_v aura_c_vec_ref_slow(aura_v vec_v, aura_v idx_v) {
    int64_t out = 0;
    uint32_t len = 0;
    char buf[96];
    if (!(AURA_C_IS_REF(vec_v) && AURA_C_REF_TYPE(vec_v) == AURA_C_TY_VECTOR))
        return aura_c_type_error("vector-ref: not a vector");
    if (!AURA_C_IS_FIXNUM(idx_v))
        return aura_c_type_error("vector-ref: index must be an integer");
    if (aura_rt_vec_ref(vec_v, idx_v, &out) != 0) {
        if (aura_rt_vec_len(vec_v, &len) != 0)
            len = 0;
        snprintf(buf, sizeof buf, "vector-ref: index %lld out of range for vector of length %u",
                 aura_c_unbox_i64(idx_v), len);
        return aura_c_type_error(buf);
    }
    return out;
}
static inline aura_v aura_c_vec_ref(aura_v vec_v, aura_v idx_v) {
    if (AURA_C_IS_REF(vec_v) && AURA_C_REF_TYPE(vec_v) == AURA_C_TY_VECTOR &&
        AURA_C_IS_FIXNUM(idx_v)) {
        const uint32_t vid = (uint32_t)AURA_C_REF_IDX(vec_v);
        const long long idx = aura_c_unbox_i64(idx_v);
        if (vid < aura_rt_vec_count && idx >= 0 && (uint32_t)idx < aura_rt_vecs[vid].len)
            return aura_rt_vecs[vid].item[idx];
    }
    return aura_c_vec_ref_slow(vec_v, idx_v);
}
static aura_v aura_c_vec_set_slow(aura_v vec_v, aura_v idx_v, aura_v val) {
    if (!(AURA_C_IS_REF(vec_v) && AURA_C_REF_TYPE(vec_v) == AURA_C_TY_VECTOR))
        return aura_c_make_error(vec_v);
    if (aura_rt_vec_set(vec_v, idx_v, val) != 0)
        return aura_c_make_error(idx_v);
    return val;
}
static inline aura_v aura_c_vec_set(aura_v vec_v, aura_v idx_v, aura_v val) {
    if (AURA_C_IS_REF(vec_v) && AURA_C_REF_TYPE(vec_v) == AURA_C_TY_VECTOR &&
        AURA_C_IS_FIXNUM(idx_v) && aura_rt_write_barrier_hook == 0) {
        const uint32_t vid = (uint32_t)AURA_C_REF_IDX(vec_v);
        const long long idx = aura_c_unbox_i64(idx_v);
        if (vid < aura_rt_vec_count && idx >= 0 && (uint32_t)idx < aura_rt_vecs[vid].len) {
            aura_rt_vecs[vid].item[idx] = val;
            if (aura_rt_vecs[vid].layout == 0u && (val & 1) != 0 && (val & 3) != 3)
                aura_rt_vecs[vid].layout = 1u;
            return val;
        }
    }
    return aura_c_vec_set_slow(vec_v, idx_v, val);
}
static inline aura_v aura_c_vec_len(aura_v vec_v) {
    if (AURA_C_IS_REF(vec_v) && AURA_C_REF_TYPE(vec_v) == AURA_C_TY_VECTOR) {
        const uint32_t vid = (uint32_t)AURA_C_REF_IDX(vec_v);
        if (vid < aura_rt_vec_count)
            return aura_c_box_i64((long long)aura_rt_vecs[vid].len);
    }
    return aura_c_make_error(vec_v);
}
static int aura_c_same(aura_v lhs, aura_v rhs) {
    const char* ls;
    const char* rs;
    size_t ln = 0;
    size_t rn = 0;
    if (lhs == rhs)
        return 1;
    if (AURA_C_IS_STRING(lhs) && AURA_C_IS_STRING(rhs)) {
        ls = aura_c_bytes_n(lhs, &ln);
        rs = aura_c_bytes_n(rhs, &rn);
        return ls != 0 && rs != 0 && ln == rn && memcmp(ls, rs, ln) == 0;
    }
    return 0;
}
static uint64_t aura_c_key_hash(int64_t key, void* ctx) {
    const char* text;
    uint64_t hash = 14695981039346656037ull;
    (void)ctx;
    if (AURA_C_IS_STRING(key)) {
        text = aura_c_bytes(key);
        if (text == 0)
            return hash;
        for (; *text != 0; ++text) {
            hash ^= (unsigned char)*text;
            hash *= 1099511628211ull;
        }
        return hash;
    }
    hash = (uint64_t)key + 0x9e3779b97f4a7c15ull;
    hash = (hash ^ (hash >> 30)) * 0xbf58476d1ce4e5b9ull;
    hash = (hash ^ (hash >> 27)) * 0x94d049bb133111ebull;
    return hash ^ (hash >> 31);
}
static int aura_c_key_same(int64_t left, int64_t right, void* ctx) {
    (void)ctx;
    return aura_c_same(left, right);
}
static int aura_c_hash_id(aura_v hash_v, uint32_t* id) {
    unsigned long long hid;
    if (!(AURA_C_IS_REF(hash_v) && AURA_C_REF_TYPE(hash_v) == AURA_C_TY_HASH))
        return 0;
    hid = AURA_C_REF_IDX(hash_v);
    if (hid > 0xffffffffull)
        return 0;
    *id = (uint32_t)hid;
    return 1;
}
static aura_v aura_c_hash_new(void) {
    uint32_t id = aura_rt_hash_new(aura_c_key_hash, aura_c_key_same, 0);
    if (id == UINT32_MAX)
        return aura_c_make_error(AURA_V_VOID);
    return AURA_C_REF(AURA_C_TY_HASH, id);
}
static int aura_c_shash_set_kv(uint32_t sid, aura_v key, aura_v val);
static aura_v aura_c_shash_new(aura_v* base, uint32_t argc) {
    uint32_t sid;
    uint32_t i;
    if ((argc % 2u) != 0u)
        return aura_c_type_error(
            "hash: odd number of arguments (expects key/value pairs: (hash k1 v1 k2 v2 ...))");
    if (aura_c_sh_top < AURA_C_SHASH_CAP && (argc / 2u) <= AURA_C_SHASH_SLOTS) {
        sid = aura_c_sh_top++;
        aura_c_sh_len[sid] = 0u;
        aura_c_sh_overflow[sid] = AURA_V_VOID;
        for (i = 0; i + 1u < argc; i += 2u) {
            if (aura_c_shash_set_kv(sid, aura_c_arg_at(base, argc, i),
                                    aura_c_arg_at(base, argc, i + 1u)) != 0)
                return aura_c_make_error(AURA_V_VOID);
        }
        return AURA_C_REF(AURA_C_TY_SHASH, sid);
    }
    {
        aura_v table = aura_c_hash_new();
        if (aura_c_is_error(table))
            return table;
        for (i = 0; i + 1u < argc; i += 2u) {
            uint32_t hid;
            if (!aura_c_hash_id(table, &hid) ||
                aura_rt_hash_set(hid, aura_c_arg_at(base, argc, i),
                                 aura_c_arg_at(base, argc, i + 1u)) != 0)
                return aura_c_make_error(table);
        }
        return table;
    }
}
static int aura_c_shash_ref_kv(uint32_t sid, aura_v key, int64_t* out) {
    uint32_t i;
    uint32_t n;
    aura_v* ks;
    aura_v* vs;
    if (sid >= aura_c_sh_top)
        return -1;
    if (aura_c_sh_overflow[sid] != AURA_V_VOID) {
        uint32_t hid;
        if (!aura_c_hash_id(aura_c_sh_overflow[sid], &hid))
            return -1;
        return aura_rt_hash_ref(hid, key, out);
    }
    n = aura_c_sh_len[sid];
    ks = &aura_c_sh_keys[sid * AURA_C_SHASH_SLOTS];
    vs = &aura_c_sh_vals[sid * AURA_C_SHASH_SLOTS];
    for (i = 0; i < n; ++i) {
        if (aura_c_same(ks[i], key)) {
            *out = vs[i];
            return 0;
        }
    }
    return -1;
}
static int aura_c_shash_set_kv(uint32_t sid, aura_v key, aura_v val) {
    uint32_t i;
    uint32_t n;
    aura_v* ks;
    aura_v* vs;
    if (sid >= aura_c_sh_top)
        return -1;
    if (aura_c_sh_overflow[sid] != AURA_V_VOID) {
        uint32_t hid;
        if (!aura_c_hash_id(aura_c_sh_overflow[sid], &hid))
            return -1;
        return aura_rt_hash_set(hid, key, val);
    }
    n = aura_c_sh_len[sid];
    ks = &aura_c_sh_keys[sid * AURA_C_SHASH_SLOTS];
    vs = &aura_c_sh_vals[sid * AURA_C_SHASH_SLOTS];
    for (i = 0; i < n; ++i) {
        if (aura_c_same(ks[i], key)) {
            vs[i] = val;
            return 0;
        }
    }
    if (n < AURA_C_SHASH_SLOTS) {
        ks[n] = key;
        vs[n] = val;
        aura_c_sh_len[sid] = n + 1u;
        return 0;
    }
    {
        aura_v heap_h = aura_c_hash_new();
        uint32_t hid;
        if (aura_c_is_error(heap_h) || !aura_c_hash_id(heap_h, &hid))
            return -1;
        for (i = 0; i < n; ++i) {
            if (aura_rt_hash_set(hid, ks[i], vs[i]) != 0)
                return -1;
        }
        if (aura_rt_hash_set(hid, key, val) != 0)
            return -1;
        aura_c_sh_overflow[sid] = heap_h;
        return 0;
    }
}
static int aura_c_shash_del_kv(uint32_t sid, aura_v key) {
    uint32_t i;
    uint32_t n;
    aura_v* ks;
    aura_v* vs;
    if (sid >= aura_c_sh_top)
        return -1;
    if (aura_c_sh_overflow[sid] != AURA_V_VOID) {
        uint32_t hid;
        if (!aura_c_hash_id(aura_c_sh_overflow[sid], &hid))
            return -1;
        return aura_rt_hash_del(hid, key);
    }
    n = aura_c_sh_len[sid];
    ks = &aura_c_sh_keys[sid * AURA_C_SHASH_SLOTS];
    vs = &aura_c_sh_vals[sid * AURA_C_SHASH_SLOTS];
    for (i = 0; i < n; ++i) {
        if (aura_c_same(ks[i], key)) {
            ks[i] = ks[n - 1u];
            vs[i] = vs[n - 1u];
            aura_c_sh_len[sid] = n - 1u;
            return 0;
        }
    }
    return 0;
}
static aura_v aura_c_hash_ref(aura_v hash_v, aura_v key) {
    uint32_t id;
    int64_t got = 0;
    if (AURA_C_IS_REF(hash_v) && AURA_C_REF_TYPE(hash_v) == AURA_C_TY_SHASH) {
        if (aura_c_shash_ref_kv((uint32_t)AURA_C_REF_IDX(hash_v), key, &got) != 0)
            return AURA_V_VOID;
        return got;
    }
    if (!aura_c_hash_id(hash_v, &id))
        return AURA_V_VOID;
    if (aura_rt_hash_ref(id, key, &got) != 0)
        return AURA_V_VOID;
    return got;
}
static aura_v aura_c_hash_set(aura_v hash_v, aura_v pair) {
    aura_v key = aura_c_car(pair);
    aura_v val = aura_c_cdr(pair);
    uint32_t id;
    if (aura_c_is_error(key))
        return key;
    if (AURA_C_IS_REF(hash_v) && AURA_C_REF_TYPE(hash_v) == AURA_C_TY_SHASH) {
        if (aura_c_shash_set_kv((uint32_t)AURA_C_REF_IDX(hash_v), key, val) != 0)
            return aura_c_make_error(hash_v);
        return hash_v;
    }
    if (!aura_c_hash_id(hash_v, &id))
        return aura_c_make_error(hash_v);
    if (aura_rt_hash_set(id, key, val) != 0)
        return aura_c_make_error(hash_v);
    return hash_v;
}
static aura_v aura_c_hash_remove(aura_v hash_v, aura_v key) {
    uint32_t id;
    if (AURA_C_IS_REF(hash_v) && AURA_C_REF_TYPE(hash_v) == AURA_C_TY_SHASH) {
        (void)aura_c_shash_del_kv((uint32_t)AURA_C_REF_IDX(hash_v), key);
        return hash_v;
    }
    if (!aura_c_hash_id(hash_v, &id))
        return AURA_V_VOID;
    if (aura_rt_hash_del(id, key) != 0)
        return AURA_V_VOID;
    return hash_v;
}
static void aura_c_display(aura_v val, int depth, int quote);
static void aura_c_display_pair(aura_v val, int depth, int quote) {
    int first = 1;
    fputc('(', stdout);
    while (AURA_C_IS_REF(val) &&
           (AURA_C_REF_TYPE(val) == AURA_C_TY_PAIR || AURA_C_REF_TYPE(val) == AURA_C_TY_SPAIR) &&
           depth > 0) {
        if (!first)
            fputc(' ', stdout);
        first = 0;
        aura_c_display(aura_c_car(val), depth - 1, quote);
        val = aura_c_cdr(val);
    }
    if (val != AURA_V_VOID && val != AURA_V_UNSPEC) {
        fputs(" . ", stdout);
        aura_c_display(val, depth - 1, quote);
    }
    fputc(')', stdout);
}
static void aura_c_display(aura_v val, int depth, int quote) {
    const char* lit;
    char text[64];
    if (depth <= 0) {
        fputs("...", stdout);
        return;
    }
    if (AURA_C_IS_FIXNUM(val)) {
        printf("%lld", aura_c_unbox_i64(val));
        return;
    }
    if (val == AURA_V_TRUE) {
        fputs("#t", stdout);
        return;
    }
    if (val == AURA_V_FALSE) {
        fputs("#f", stdout);
        return;
    }
    if (val == AURA_V_VOID || val == AURA_V_UNSPEC) {
        fputs("()", stdout);
        return;
    }
    if (AURA_C_IS_STRING(val)) {
        size_t n = 0;
        lit = aura_c_bytes_n(val, &n);
        if (lit == 0)
            return;
        if (quote)
            aura_rt_write_string(lit, stdout);
        else
            fwrite(lit, 1, n, stdout);
        return;
    }
    if (AURA_C_IS_SYMBOL(val)) {
        size_t n = 0;
        lit = aura_c_bytes_n(val, &n);
        if (lit != 0 && n > 0)
            fwrite(lit, 1, n, stdout);
        return;
    }
    if (AURA_C_IS_FLOAT(val)) {
        aura_rt_format_float(text, sizeof text, aura_rt_float_of(val));
        fputs(text, stdout);
        return;
    }
    if (AURA_C_IS_REF(val) &&
        (AURA_C_REF_TYPE(val) == AURA_C_TY_PAIR || AURA_C_REF_TYPE(val) == AURA_C_TY_SPAIR)) {
        aura_c_display_pair(val, depth, quote);
        return;
    }
    if (aura_c_is_error(val)) {
        fputs("#<error ", stdout);
        aura_c_display(aura_c_error_cause(val), depth - 1, quote);
        fputc('>', stdout);
        return;
    }
    if (AURA_C_IS_REF(val) && AURA_C_REF_TYPE(val) == AURA_C_TY_VECTOR) {
        uint32_t len = 0;
        uint32_t i;
        int64_t item = 0;
        if (aura_rt_vec_len(val, &len) != 0)
            len = 0;
        fputs("#(", stdout);
        for (i = 0; i < len; ++i) {
            if (i != 0u)
                fputc(' ', stdout);
            if (aura_rt_vec_ref(val, aura_c_box_i64((long long)i), &item) != 0)
                item = AURA_V_VOID;
            aura_c_display(item, depth - 1, quote);
        }
        fputc(')', stdout);
        return;
    }
    if (AURA_C_IS_REF(val) && AURA_C_REF_TYPE(val) == AURA_C_TY_FFI_FN) {
        fputs("#<ffi-func>", stdout);
        return;
    }
    if (AURA_C_IS_REF(val) && AURA_C_REF_TYPE(val) == AURA_C_TY_OPAQUE) {
        fputs("#<opaque>", stdout);
        return;
    }
    if (AURA_C_IS_REF(val) && AURA_C_REF_TYPE(val) == AURA_C_TY_VIEW) {
        fputs("#<c-view>", stdout);
        return;
    }
    fputs("#<value>", stdout);
}
static aura_v aura_c_newline(void) {
    fputc('\n', stdout);
    return AURA_V_VOID;
}
static aura_v aura_c_note_displayed_error(aura_v val) {
    fflush(stdout);
    aura_c_report(val, 1);
    return AURA_V_VOID;
}
static void aura_c_append_text(char* buf, size_t cap, const char* text) {
    size_t used;
    size_t n;
    if (buf == 0 || text == 0 || cap == 0)
        return;
    used = strlen(buf);
    if (used + 1 >= cap)
        return;
    n = strlen(text);
    if (used + n >= cap)
        n = cap - used - 1;
    memcpy(buf + used, text, n);
    buf[used + n] = 0;
}
static void aura_c_append_shown(char* buf, size_t cap, aura_v val, int quote) {
    char tmp[64];
    const char* lit;
    if (AURA_C_IS_FIXNUM(val)) {
        snprintf(tmp, sizeof tmp, "%lld", aura_c_unbox_i64(val));
        aura_c_append_text(buf, cap, tmp);
        return;
    }
    lit = aura_c_bytes(val);
    if (lit != 0) {
        if (quote)
            aura_c_append_text(buf, cap, "\"");
        aura_c_append_text(buf, cap, lit);
        if (quote)
            aura_c_append_text(buf, cap, "\"");
        return;
    }
    if (val == AURA_V_TRUE)
        aura_c_append_text(buf, cap, "#t");
    else if (val == AURA_V_FALSE)
        aura_c_append_text(buf, cap, "#f");
    else if (val == AURA_V_VOID || val == AURA_V_UNSPEC)
        aura_c_append_text(buf, cap, "()");
    else
        aura_c_append_text(buf, cap, "#<value>");
}
static aura_v aura_c_error_args(aura_v* base, uint32_t argc) {
    char buf[160];
    uint32_t i;
    if (argc <= 1)
        return aura_c_user_error(argc == 0 ? aura_c_dyn_string("") : aura_c_arg_at(base, argc, 0));
    buf[0] = 0;
    aura_c_append_shown(buf, sizeof buf, aura_c_arg_at(base, argc, 0), 0);
    for (i = 1; i < argc; ++i) {
        aura_c_append_text(buf, sizeof buf, " ");
        aura_c_append_shown(buf, sizeof buf, aura_c_arg_at(base, argc, i), 1);
    }
    return aura_c_user_error(aura_c_dyn_string(buf));
}
static int aura_c_iadd(long long x, long long y, long long* out) {
#if AURA_C_OVERFLOW_BUILTIN
    if (__builtin_add_overflow(x, y, out))
        return 1;
    return *out > AURA_FIXNUM_MAX || *out < AURA_FIXNUM_MIN;
#else
    if (y > 0) {
        if (x > AURA_FIXNUM_MAX - y)
            return 1;
    } else if (y < 0) {
        if (x < AURA_FIXNUM_MIN - y)
            return 1;
    }
    *out = x + y;
    return 0;
#endif
}
static int aura_c_isub(long long x, long long y, long long* out) {
#if AURA_C_OVERFLOW_BUILTIN
    if (__builtin_sub_overflow(x, y, out))
        return 1;
    return *out > AURA_FIXNUM_MAX || *out < AURA_FIXNUM_MIN;
#else
    if (y > 0) {
        if (x < AURA_FIXNUM_MIN + y)
            return 1;
    } else if (y < 0) {
        if (x > AURA_FIXNUM_MAX + y)
            return 1;
    }
    *out = x - y;
    return 0;
#endif
}
#if !AURA_C_OVERFLOW_BUILTIN
static unsigned long long aura_c_uabs(long long n);
#endif
static int aura_c_imul(long long x, long long y, long long* out) {
#if AURA_C_OVERFLOW_BUILTIN
    if (__builtin_mul_overflow(x, y, out))
        return 1;
    return *out > AURA_FIXNUM_MAX || *out < AURA_FIXNUM_MIN;
#else
    unsigned long long ax;
    unsigned long long ay;
    unsigned long long prod;
    int neg;
    if (x == 0 || y == 0) {
        *out = 0;
        return 0;
    }
    neg = (x < 0) != (y < 0);
    ax = aura_c_uabs(x);
    ay = aura_c_uabs(y);
    if (ay > (~0ULL) / ax)
        return 1;
    prod = ax * ay;
    if (!neg) {
        if (prod > (unsigned long long)AURA_FIXNUM_MAX)
            return 1;
        *out = (long long)prod;
        return 0;
    }
    if (prod > (unsigned long long)AURA_FIXNUM_MAX + 1ULL)
        return 1;
    if (prod == (unsigned long long)AURA_FIXNUM_MAX + 1ULL) {
        *out = AURA_FIXNUM_MIN;
        return 0;
    }
    *out = -(long long)prod;
    return 0;
#endif
}
static inline aura_v aura_c_add(aura_v lhs, aura_v rhs) {
    double dl;
    double dr;
    long long r;
    if (AURA_C_IS_FIXNUM(lhs) && AURA_C_IS_FIXNUM(rhs)) {
        if (aura_c_iadd(aura_c_unbox_i64(lhs), aura_c_unbox_i64(rhs), &r))
            return aura_c_overflow_error();
        return aura_c_box_i64(r);
    }
    if (!aura_c_as_num(lhs, &dl) || !aura_c_as_num(rhs, &dr))
        return aura_c_make_error(lhs);
    return aura_rt_box_f64(dl + dr);
}
static inline aura_v aura_c_sub(aura_v lhs, aura_v rhs) {
    double dl;
    double dr;
    long long r;
    if (AURA_C_IS_FIXNUM(lhs) && AURA_C_IS_FIXNUM(rhs)) {
        if (aura_c_isub(aura_c_unbox_i64(lhs), aura_c_unbox_i64(rhs), &r))
            return aura_c_overflow_error();
        return aura_c_box_i64(r);
    }
    if (!aura_c_as_num(lhs, &dl) || !aura_c_as_num(rhs, &dr))
        return aura_c_make_error(lhs);
    return aura_rt_box_f64(dl - dr);
}
#if !AURA_C_OVERFLOW_BUILTIN
static unsigned long long aura_c_uabs(long long n) {
    if (n >= 0)
        return (unsigned long long)n;
    return (unsigned long long)(-(n + 1)) + 1ULL;
}
#endif
static inline aura_v aura_c_mul(aura_v lhs, aura_v rhs) {
    double dl;
    double dr;
    long long r;
    if (AURA_C_IS_FIXNUM(lhs) && AURA_C_IS_FIXNUM(rhs)) {
        if (aura_c_imul(aura_c_unbox_i64(lhs), aura_c_unbox_i64(rhs), &r))
            return aura_c_overflow_error();
        return aura_c_box_i64(r);
    }
    if (!aura_c_as_num(lhs, &dl) || !aura_c_as_num(rhs, &dr))
        return aura_c_make_error(lhs);
    return aura_rt_box_f64(dl * dr);
}
static inline aura_v aura_c_div(aura_v lhs, aura_v rhs) {
    double dl;
    double dr;
    long long yl;
    if (AURA_C_IS_FIXNUM(lhs) && AURA_C_IS_FIXNUM(rhs)) {
        yl = aura_c_unbox_i64(rhs);
        if (yl == 0)
            return aura_c_make_error(rhs);
        return aura_c_box_i64(aura_c_unbox_i64(lhs) / yl);
    }
    if (!aura_c_as_num(lhs, &dl) || !aura_c_as_num(rhs, &dr))
        return aura_c_make_error(lhs);
    if (dr == 0.0)
        return aura_c_make_error(rhs);
    return aura_rt_box_f64(dl / dr);
}
/* quotient saturates into the fixnum range. INT64_MIN/-1 is the one error. */
static int aura_c_as_i64(aura_v v, long long* out) {
    double d;
    if (AURA_C_IS_FIXNUM(v)) {
        *out = aura_c_unbox_i64(v);
        return 1;
    }
    if (!AURA_C_IS_FLOAT(v))
        return 0;
    d = aura_rt_float_of(v);
    if (!(d == d) || d >= 9223372036854775808.0) {
        *out = AURA_I64_MAX;
        return 1;
    }
    if (d <= -9223372036854775808.0) {
        *out = AURA_I64_MIN;
        return 1;
    }
    *out = (long long)d;
    return 1;
}
static aura_v aura_c_sat_box(long long n) {
    if (n > AURA_FIXNUM_MAX)
        n = AURA_FIXNUM_MAX;
    else if (n < AURA_FIXNUM_MIN)
        n = AURA_FIXNUM_MIN;
    return aura_c_box_i64(n);
}
static inline aura_v aura_c_quotient(aura_v lhs, aura_v rhs) {
    long long n;
    long long d;
    if (AURA_C_IS_FIXNUM(lhs) && AURA_C_IS_FIXNUM(rhs)) {
        n = aura_c_unbox_i64(lhs);
        d = aura_c_unbox_i64(rhs);
        if (d == 0)
            return aura_c_type_error("quotient: division by zero");
        return aura_c_sat_box(n / d);
    }
    if (!aura_c_as_i64(lhs, &n) || !aura_c_as_i64(rhs, &d))
        return aura_c_type_error("quotient: expected number");
    if (d == 0)
        return aura_c_type_error("quotient: division by zero");
    if (n == AURA_I64_MIN && d == -1)
        return aura_c_type_error("quotient: integer overflow (INT64_MIN/-1)");
    return aura_c_sat_box(n / d);
}
static inline aura_v aura_c_remainder(aura_v lhs, aura_v rhs) {
    long long yl;
    if (!AURA_C_IS_FIXNUM(lhs) || !AURA_C_IS_FIXNUM(rhs))
        return aura_c_make_error(lhs);
    yl = aura_c_unbox_i64(rhs);
    if (yl == 0)
        return aura_c_make_error(rhs);
    return aura_c_box_i64(aura_c_unbox_i64(lhs) % yl);
}
static inline aura_v aura_c_modulo(aura_v lhs, aura_v rhs) {
    if (AURA_C_IS_FIXNUM(lhs) && AURA_C_IS_FIXNUM(rhs)) {
        const long long x = aura_c_unbox_i64(lhs);
        const long long d = aura_c_unbox_i64(rhs);
        long long r;
        if (d == 0)
            return aura_c_type_error("modulo: division by zero");
        r = x % d;
        if (r != 0 && ((r < 0) != (d < 0)))
            r += d;
        return aura_c_box_i64(r);
    }
    {
        double dx;
        double dd;
        long long x;
        long long d;
        long long r;
        if (!aura_c_as_num(lhs, &dx) || !aura_c_as_num(rhs, &dd))
            return aura_c_type_error("modulo: expected number");
        x = AURA_C_IS_FIXNUM(lhs) ? aura_c_unbox_i64(lhs) : (long long)dx;
        d = AURA_C_IS_FIXNUM(rhs) ? aura_c_unbox_i64(rhs) : (long long)dd;
        if (d == 0)
            return aura_c_type_error("modulo: division by zero");
        if (x == AURA_I64_MIN && d == -1)
            return aura_c_box_i64(0);
        r = x % d;
        if (r != 0 && ((r < 0) != (d < 0)))
            r += d;
        return aura_c_box_i64(r);
    }
}
static inline aura_v aura_c_bitwise_and2(aura_v lhs, aura_v rhs) {
    if (AURA_C_IS_FIXNUM(lhs) && AURA_C_IS_FIXNUM(rhs))
        return lhs & rhs;
    return AURA_V_VOID;
}
static inline aura_v aura_c_bitwise_ior2(aura_v lhs, aura_v rhs) {
    if (AURA_C_IS_FIXNUM(lhs) && AURA_C_IS_FIXNUM(rhs))
        return lhs | rhs;
    return AURA_V_VOID;
}
static inline aura_v aura_c_bitwise_xor2(aura_v lhs, aura_v rhs) {
    if (AURA_C_IS_FIXNUM(lhs) && AURA_C_IS_FIXNUM(rhs))
        return lhs ^ rhs;
    return AURA_V_VOID;
}
static inline aura_v aura_c_bitwise_not1(aura_v val) {
    if (AURA_C_IS_FIXNUM(val))
        return aura_c_box_i64(~aura_c_unbox_i64(val));
    return AURA_V_VOID;
}
static inline aura_v aura_c_ash2(aura_v val, aura_v shift) {
    long long count;
    if (!AURA_C_IS_FIXNUM(val) || !AURA_C_IS_FIXNUM(shift))
        return AURA_V_VOID;
    count = aura_c_unbox_i64(shift);
    if (count >= 64 || count <= -64)
        return aura_c_type_error("arithmetic-shift: shift out of range");
    if (count >= 0)
        return aura_c_box_i64((long long)((uint64_t)aura_c_unbox_i64(val) << (uint32_t)count));
    return aura_c_box_i64(aura_c_unbox_i64(val) >> (uint32_t)(-count));
}
static inline aura_v aura_c_abs1(aura_v val) {
    if (AURA_C_IS_FIXNUM(val)) {
        const long long n = aura_c_unbox_i64(val);
        return aura_c_box_i64(n == AURA_FIXNUM_MIN ? AURA_FIXNUM_MAX : (n < 0 ? -n : n));
    }
    if (AURA_C_IS_FLOAT(val)) {
        const double d = aura_rt_float_of(val);
        return aura_rt_box_f64(d < 0.0 ? -d : d);
    }
    return aura_c_type_error("abs: expected number");
}
static inline aura_v aura_c_is_number(aura_v val) {
    return (AURA_C_IS_FIXNUM(val) || AURA_C_IS_FLOAT(val)) ? AURA_V_TRUE : AURA_V_FALSE;
}
static inline aura_v aura_c_cmp(aura_v lhs, aura_v rhs, int kind, int numeric) {
    double dl;
    double dr;
    int result = 0;
    if (AURA_C_IS_FIXNUM(lhs) && AURA_C_IS_FIXNUM(rhs)) {
        if (kind == 0)
            return lhs == rhs ? AURA_V_TRUE : AURA_V_FALSE;
        if (kind == 1)
            return lhs < rhs ? AURA_V_TRUE : AURA_V_FALSE;
        if (kind == 2)
            return lhs > rhs ? AURA_V_TRUE : AURA_V_FALSE;
        if (kind == 3)
            return lhs <= rhs ? AURA_V_TRUE : AURA_V_FALSE;
        return lhs >= rhs ? AURA_V_TRUE : AURA_V_FALSE;
    }
    if (numeric || AURA_C_IS_FLOAT(lhs) || AURA_C_IS_FLOAT(rhs)) {
        if (!aura_c_as_num(lhs, &dl) || !aura_c_as_num(rhs, &dr))
            return aura_c_make_error(AURA_C_IS_FIXNUM(lhs) || AURA_C_IS_FLOAT(lhs) ? rhs : lhs);
        if (kind == 0)
            result = dl == dr;
        else if (kind == 1)
            result = dl < dr;
        else if (kind == 2)
            result = dl > dr;
        else if (kind == 3)
            result = dl <= dr;
        else
            result = dl >= dr;
        return result ? AURA_V_TRUE : AURA_V_FALSE;
    }
    if (kind == 0)
        return aura_c_same(lhs, rhs) ? AURA_V_TRUE : AURA_V_FALSE;
    if (!aura_c_as_num(lhs, &dl) || !aura_c_as_num(rhs, &dr))
        return aura_c_make_error(lhs);
    if (kind == 1)
        result = dl < dr;
    else if (kind == 2)
        result = dl > dr;
    else if (kind == 3)
        result = dl <= dr;
    else
        result = dl >= dr;
    return result ? AURA_V_TRUE : AURA_V_FALSE;
}
static aura_v aura_c_arg_at(aura_v* base, uint32_t argc, uint32_t idx) {
    if (base == 0 || idx >= argc)
        return AURA_V_VOID;
    return base[idx];
}
static uint32_t aura_c_length(aura_v val) {
    uint32_t count = 0;
    while (AURA_C_IS_REF(val) &&
           (AURA_C_REF_TYPE(val) == AURA_C_TY_PAIR || AURA_C_REF_TYPE(val) == AURA_C_TY_SPAIR) &&
           count < AURA_C_CAP) {
        count++;
        val = aura_c_cdr(val);
    }
    return count;
}
static int aura_c_is_stack_ref(aura_v val) {
    unsigned long long ty;
    if (!AURA_C_IS_REF(val))
        return 0;
    ty = AURA_C_REF_TYPE(val);
    return ty == AURA_C_TY_SPAIR || ty == AURA_C_TY_SHASH || ty == AURA_C_TY_SCLOSURE;
}
static aura_v aura_c_materialize_rt(aura_v val, int depth) {
    unsigned long long ty;
    unsigned long long idx;
    if (depth <= 0 || !AURA_C_IS_REF(val))
        return val;
    ty = AURA_C_REF_TYPE(val);
    idx = AURA_C_REF_IDX(val);
    if (ty == AURA_C_TY_SPAIR) {
        if (idx < (unsigned long long)aura_c_sp_top) {
            aura_v mc = aura_c_materialize_rt(aura_c_sp_pool[idx * 2u], depth - 1);
            aura_v md = aura_c_materialize_rt(aura_c_sp_pool[idx * 2u + 1u], depth - 1);
            return aura_c_cons(mc, md);
        }
        return AURA_V_VOID;
    }
    if (ty == AURA_C_TY_SHASH) {
        uint32_t sid = (uint32_t)idx;
        if (sid < aura_c_sh_top) {
            aura_v heap_h;
            uint32_t hid;
            uint32_t i;
            uint32_t n;
            aura_v* ks;
            aura_v* vs;
            if (aura_c_sh_overflow[sid] != AURA_V_VOID)
                return aura_c_sh_overflow[sid];
            heap_h = aura_c_hash_new();
            if (aura_c_is_error(heap_h) || !aura_c_hash_id(heap_h, &hid))
                return heap_h;
            n = aura_c_sh_len[sid];
            ks = &aura_c_sh_keys[sid * AURA_C_SHASH_SLOTS];
            vs = &aura_c_sh_vals[sid * AURA_C_SHASH_SLOTS];
            for (i = 0; i < n; ++i) {
                aura_v mk = aura_c_materialize_rt(ks[i], depth - 1);
                aura_v mv = aura_c_materialize_rt(vs[i], depth - 1);
                if (aura_rt_hash_set(hid, mk, mv) != 0)
                    return aura_c_make_error(heap_h);
            }
            return heap_h;
        }
        return AURA_V_VOID;
    }
    if (ty == AURA_C_TY_SCLOSURE) {
        if (idx < (unsigned long long)aura_c_sc_top) {
            uint32_t env_n = aura_c_sc_env_n[idx];
            aura_v hc = aura_c_make_closure(aura_c_sc_func[idx], env_n);
            uint32_t k;
            if (aura_c_is_error(hc))
                return hc;
            for (k = 0; k < env_n; ++k) {
                aura_v mv = aura_c_materialize_rt(
                    aura_c_sc_env[idx * AURA_C_SCLOSURE_ENV + k], depth - 1);
                aura_rt_closure_capture(hc, k, mv);
            }
            return hc;
        }
        return AURA_V_VOID;
    }
    return val;
}
static aura_v aura_c_prim_name(const char* name, aura_v* base, uint32_t argc) {
    aura_v a0 = aura_c_arg_at(base, argc, 0);
    aura_v a1 = aura_c_arg_at(base, argc, 1);
    aura_v a2 = aura_c_arg_at(base, argc, 2);
    const char* lit_s = 0;
    size_t lit_n = 0;
    if (name == 0)
        return AURA_V_VOID;
    if (strcmp(name, "drop") == 0) {
        /* (drop x) is the ownership discard; (drop lst k) is R7RS list drop. */
        long long n;
        aura_v v = a0;
        if (argc < 2)
            return AURA_V_VOID;
        if (!AURA_C_IS_FIXNUM(a1))
            return aura_c_make_error(a1);
        n = aura_c_unbox_i64(a1);
        if (n < 0)
            return aura_c_make_error(a1);
        while (n-- > 0) {
            if (v == AURA_V_VOID || v == AURA_V_UNSPEC)
                return AURA_V_VOID;
            if (!(AURA_C_IS_REF(v) &&
                  (AURA_C_REF_TYPE(v) == AURA_C_TY_PAIR || AURA_C_REF_TYPE(v) == AURA_C_TY_SPAIR)))
                return aura_c_make_error(v);
            v = aura_c_cdr(v);
        }
        return v;
    }
    if (aura_rt_prim_known(name)) {
        int has_stack = 0;
        uint32_t mi;
        for (mi = 0; mi < argc; ++mi) {
            if (aura_c_is_stack_ref(base[mi])) {
                has_stack = 1;
                break;
            }
        }
        if (!has_stack)
            return aura_rt_prim_apply(name, base, argc);
        if (argc <= 16u) {
            aura_v mbuf[16];
            for (mi = 0; mi < argc; ++mi)
                mbuf[mi] = aura_c_materialize_rt(base[mi], 128);
            return aura_rt_prim_apply(name, mbuf, argc);
        } else {
            aura_v* mbuf = (aura_v*)malloc((size_t)argc * sizeof *mbuf);
            aura_v res;
            if (mbuf == 0)
                return aura_c_make_error(AURA_V_VOID);
            for (mi = 0; mi < argc; ++mi)
                mbuf[mi] = aura_c_materialize_rt(base[mi], 128);
            res = aura_rt_prim_apply(name, mbuf, argc);
            free(mbuf);
            return res;
        }
    }
    if (strcmp(name, "display") == 0) {
        if (argc > 0 && aura_c_is_error(a0)) {
            if (aura_c_try_depth > 0)
                return a0;
            return aura_c_note_displayed_error(a0);
        }
        if (argc > 0)
            aura_c_display(a0, 32, 0);
        return AURA_V_VOID;
    }
    if (strcmp(name, "write") == 0) {
        if (argc > 0 && aura_c_is_error(a0))
            return aura_c_note_displayed_error(a0);
        if (argc > 0)
            aura_c_display(a0, 32, 1);
        return AURA_V_VOID;
    }
    if (strcmp(name, "newline") == 0)
        return aura_c_newline();
    if (strcmp(name, "car") == 0)
        return aura_c_car(a0);
    if (strcmp(name, "cdr") == 0)
        return aura_c_cdr(a0);
    if (strcmp(name, "cons") == 0)
        return aura_c_cons(a0, a1);
    if (strcmp(name, "list") == 0) {
        aura_v tail = AURA_V_VOID;
        uint32_t idx = argc;
        while (idx > 0) {
            idx--;
            tail = aura_c_cons(aura_c_arg_at(base, argc, idx), tail);
        }
        return tail;
    }
    if (strcmp(name, "length") == 0 || strcmp(name, "list-length") == 0)
        return aura_c_box_i64((long long)aura_c_length(a0));
    if (strcmp(name, "null?") == 0)
        return (a0 == AURA_V_VOID) ? AURA_V_TRUE : AURA_V_FALSE;
    if (strcmp(name, "pair?") == 0)
        return (AURA_C_IS_REF(a0) &&
                (AURA_C_REF_TYPE(a0) == AURA_C_TY_PAIR || AURA_C_REF_TYPE(a0) == AURA_C_TY_SPAIR))
                   ? AURA_V_TRUE
                   : AURA_V_FALSE;
    if (strcmp(name, "error?") == 0)
        return aura_c_is_error(a0) ? AURA_V_TRUE : AURA_V_FALSE;
    if (strcmp(name, "raise") == 0)
        return aura_c_user_error(argc > 0 ? a0 : AURA_V_VOID);
    if (strcmp(name, "error") == 0)
        return aura_c_error_args(base, argc);
    if (strcmp(name, "not") == 0)
        return aura_c_truthy(a0) ? AURA_V_FALSE : AURA_V_TRUE;
    /* apply and other dynamic calls pass the whole argc. A direct
     * (+ a b c) is already nested in the IR, so argc <= 2 stays the
     * binary operator. Past that, fold left and stop on an error. */
    if (strcmp(name, "+") == 0) {
        aura_v acc = aura_c_add(a0, a1);
        uint32_t i;
        for (i = 2; i < argc; ++i) {
            if (aura_c_is_error(acc))
                return acc;
            acc = aura_c_add(acc, aura_c_arg_at(base, argc, i));
        }
        return acc;
    }
    if (strcmp(name, "-") == 0) {
        aura_v acc = argc < 2 ? aura_c_sub(aura_c_box_i64(0), a0) : aura_c_sub(a0, a1);
        uint32_t i;
        for (i = 2; i < argc; ++i) {
            if (aura_c_is_error(acc))
                return acc;
            acc = aura_c_sub(acc, aura_c_arg_at(base, argc, i));
        }
        return acc;
    }
    if (strcmp(name, "*") == 0) {
        aura_v acc = aura_c_mul(a0, a1);
        uint32_t i;
        for (i = 2; i < argc; ++i) {
            if (aura_c_is_error(acc))
                return acc;
            acc = aura_c_mul(acc, aura_c_arg_at(base, argc, i));
        }
        return acc;
    }
    if (strcmp(name, "/") == 0) {
        aura_v acc = aura_c_div(a0, a1);
        uint32_t i;
        for (i = 2; i < argc; ++i) {
            if (aura_c_is_error(acc))
                return acc;
            acc = aura_c_div(acc, aura_c_arg_at(base, argc, i));
        }
        return acc;
    }
    if (strcmp(name, "quotient") == 0)
        return aura_c_quotient(a0, a1);
    if (strcmp(name, "remainder") == 0) {
        long long yl;
        if (!AURA_C_IS_FIXNUM(a0) || !AURA_C_IS_FIXNUM(a1))
            return aura_c_make_error(a0);
        yl = aura_c_unbox_i64(a1);
        if (yl == 0)
            return aura_c_make_error(a1);
        return aura_c_box_i64(aura_c_unbox_i64(a0) % yl);
    }
    if (strcmp(name, "=") == 0 || strcmp(name, "eq?") == 0 || strcmp(name, "eqv?") == 0 ||
        strcmp(name, "equal?") == 0)
        return aura_c_cmp(a0, a1, 0, strcmp(name, "=") == 0);
    if (strcmp(name, "<") == 0)
        return aura_c_cmp(a0, a1, 1, 1);
    if (strcmp(name, ">") == 0)
        return aura_c_cmp(a0, a1, 2, 1);
    if (strcmp(name, "<=") == 0)
        return aura_c_cmp(a0, a1, 3, 1);
    if (strcmp(name, ">=") == 0)
        return aura_c_cmp(a0, a1, 4, 1);
    if (strcmp(name, "vector") == 0)
        return aura_c_vec_new(base, argc);
    if (strcmp(name, "vector-ref") == 0)
        return aura_c_vec_ref(a0, a1);
    if (strcmp(name, "vector-set!") == 0)
        return aura_c_vec_set(a0, a1, a2);
    if (strcmp(name, "vector-length") == 0) {
        uint32_t len = 0;
        if (aura_rt_vec_len(a0, &len) != 0)
            return aura_c_make_error(a0);
        return aura_c_box_i64((long long)len);
    }
    if (strcmp(name, "vector?") == 0)
        return (AURA_C_IS_REF(a0) && AURA_C_REF_TYPE(a0) == AURA_C_TY_VECTOR) ? AURA_V_TRUE
                                                                              : AURA_V_FALSE;
    if (strcmp(name, "hash") == 0) {
        aura_v table;
        uint32_t i;
        if ((argc % 2u) != 0u)
            return aura_c_type_error(
                "hash: odd number of arguments (expects key/value pairs: (hash k1 v1 k2 v2 ...))");
        table = aura_c_hash_new();
        if (aura_c_is_error(table))
            return table;
        for (i = 0; i + 1u < argc; i += 2u) {
            aura_v pair =
                aura_c_cons(aura_c_arg_at(base, argc, i), aura_c_arg_at(base, argc, i + 1u));
            aura_v stored = aura_c_hash_set(table, pair);
            if (aura_c_is_error(stored))
                return stored;
        }
        return table;
    }
    if (strcmp(name, "hash-ref") == 0) {
        uint32_t id;
        int64_t got = 0;
        if (AURA_C_IS_REF(a0) && AURA_C_REF_TYPE(a0) == AURA_C_TY_SHASH) {
            if (aura_c_shash_ref_kv((uint32_t)AURA_C_REF_IDX(a0), a1, &got) != 0) {
                if (argc >= 3u)
                    return a2;
                return aura_c_type_error("hash-ref: key not found");
            }
            return got;
        }
        /* A missing key with a third argument is that default. Two
         * arguments and a missing key are an error, matching the
         * interpreter (#4855). A stored value of void is a hit. */
        if (!aura_c_hash_id(a0, &id) || aura_rt_hash_ref(id, a1, &got) != 0) {
            if (argc >= 3u)
                return a2;
            return aura_c_type_error("hash-ref: key not found");
        }
        return got;
    }
    if (strcmp(name, "hash-set!") == 0) {
        if (AURA_C_IS_REF(a0) && AURA_C_REF_TYPE(a0) == AURA_C_TY_SHASH) {
            if (aura_c_shash_set_kv((uint32_t)AURA_C_REF_IDX(a0), a1, a2) != 0)
                return aura_c_make_error(a0);
            return a0;
        }
        aura_v pair = aura_c_cons(a1, a2);
        return aura_c_hash_set(a0, pair);
    }
    if (strcmp(name, "hash-remove!") == 0)
        return aura_c_hash_remove(a0, a1);
    if (strcmp(name, "hash-has-key?") == 0) {
        int64_t got = 0;
        uint32_t id;
        if (AURA_C_IS_REF(a0) && AURA_C_REF_TYPE(a0) == AURA_C_TY_SHASH)
            return aura_c_shash_ref_kv((uint32_t)AURA_C_REF_IDX(a0), a1, &got) == 0 ? AURA_V_TRUE
                                                                                    : AURA_V_FALSE;
        if (aura_c_hash_id(a0, &id) && aura_rt_hash_ref(id, a1, &got) == 0)
            return AURA_V_TRUE;
        return AURA_V_FALSE;
    }
    if (strcmp(name, "hash-length") == 0 || strcmp(name, "hash-count") == 0) {
        if (AURA_C_IS_REF(a0) && AURA_C_REF_TYPE(a0) == AURA_C_TY_SHASH) {
            uint32_t sid = (uint32_t)AURA_C_REF_IDX(a0);
            if (sid < aura_c_sh_top && aura_c_sh_overflow[sid] == AURA_V_VOID)
                return aura_c_box_i64((long long)aura_c_sh_len[sid]);
        }
        return aura_c_box_i64(0);
    }
    if (strcmp(name, "hash?") == 0)
        return (AURA_C_IS_REF(a0) &&
                (AURA_C_REF_TYPE(a0) == AURA_C_TY_HASH || AURA_C_REF_TYPE(a0) == AURA_C_TY_SHASH))
                   ? AURA_V_TRUE
                   : AURA_V_FALSE;
    if (strcmp(name, "string-length") == 0) {
        if (!AURA_C_IS_STRING(a0))
            return aura_c_box_i64(0);
        lit_s = aura_c_bytes_n(a0, &lit_n);
        if (lit_s == 0)
            return aura_c_box_i64(0);
        return aura_c_box_i64((long long)aura_rt_utf8_count(lit_s, lit_n));
    }
    if (strcmp(name, "string-ref") == 0) {
        long long index;
        int point;
        if (!AURA_C_IS_STRING(a0) || !AURA_C_IS_FIXNUM(a1))
            return aura_c_make_error(a0);
        lit_s = aura_c_bytes_n(a0, &lit_n);
        index = aura_c_unbox_i64(a1);
        if (lit_s == 0 || index < 0)
            return aura_c_make_error(a1);
        point = aura_rt_utf8_at(lit_s, lit_n, (size_t)index);
        if (point < 0)
            return aura_c_make_error(a1);
        return aura_c_box_i64(point);
    }
    (void)a2;
    return AURA_V_VOID;
}
static const char* aura_c_prim_at(uint32_t idx);
static uint32_t aura_c_prim_count(void);
/* Issue #5891: dispatch a primitive by its compile-time index (a prim value
 * reference) or tag (PrimCall), so the AOT image does not pay the runtime
 * name scan on every call. Both fall back to aura_c_prim_name for the
 * primitives the C backend has no inline form for. */
static aura_v aura_c_prim_apply_idx(uint32_t idx, aura_v* base, uint32_t argc);
static aura_v aura_c_prim_apply_tag(uint8_t tag, const char* name, aura_v* base, uint32_t argc);
static int aura_c_arm_tail(aura_v callee, aura_v* user, uint32_t user_n, uint32_t self_id,
                           uint32_t self_env, int variadic, uint32_t try_sp, uint32_t* out_argc);
/* Primitives only. A closure returns to aura_c_drive so the C stack
 * stays flat. Nesting invoke here is what SIGSEGV'd near 8000 frames. */
static aura_v aura_c_call_value(aura_v callee, aura_v* base, uint32_t argc) {
    unsigned long long idx;
    if (aura_c_depth_hit)
        return AURA_V_VOID;
    if (AURA_C_IS_REF(callee) && AURA_C_REF_TYPE(callee) == AURA_C_TY_PRIM) {
        idx = AURA_C_REF_IDX(callee);
        if (idx < aura_c_prim_count())
            return aura_c_prim_apply_idx((uint32_t)idx, base, argc);
        return AURA_V_VOID;
    }
    if (AURA_C_IS_REF(callee) && AURA_C_REF_TYPE(callee) == AURA_C_TY_FFI_FN)
        return aura_rt_ffi_call(callee, base, argc);
    return aura_c_make_error(callee);
}
static aura_v aura_c_cast(aura_v val, uint32_t tag) {
    double num;
    if (tag == 3u)
        return val;
    if (tag == 2u)
        return aura_c_truthy(val) ? AURA_V_TRUE : AURA_V_FALSE;
    if (tag == 0u) {
        if (AURA_C_IS_FIXNUM(val))
            return val;
        if (aura_c_as_num(val, &num))
            return aura_c_box_i64((long long)num);
        return aura_c_box_i64(0);
    }
    if (tag == 4u) {
        if (AURA_C_IS_FLOAT(val))
            return val;
        if (aura_c_as_num(val, &num))
            return aura_rt_box_f64(num);
        return aura_rt_box_f64(0.0);
    }
    return val;
}
static aura_v aura_c_linear_wrap(aura_v inner) {
    if (aura_c_linear_n >= AURA_C_CAP)
        return aura_c_make_error(inner);
    aura_c_linear[aura_c_linear_n] = inner;
    return AURA_C_REF(AURA_C_TY_LINEAR, aura_c_linear_n++);
}
static void aura_c_visit_roots(aura_rt_slot_fn visit, void* ctx, void* root_ctx) {
    uint32_t i;
    (void)root_ctx;
    if (visit == 0)
        return;
    for (i = 0; i < aura_c_err_n; ++i)
        visit(&aura_c_err_cause[i], ctx);
    for (i = 0; i < aura_c_linear_n; ++i)
        visit(&aura_c_linear[i], ctx);
    for (i = 0; i < AURA_C_CAP; ++i)
        visit(&aura_c_tops[i], ctx);
    for (i = 0; i < 64u; ++i)
        visit(&aura_c_tail_buf[i], ctx);
    for (i = 0; i < 65u; ++i)
        visit(&aura_c_pack[i], ctx);
    visit(&aura_c_ret, ctx);
    {
        AuraCAct* act;
        uint32_t n;
        for (act = aura_c_live; act != 0; act = act->link_next) {
            if (act->slots == 0)
                continue;
            for (n = 0; n < act->span; ++n)
                visit(&act->slots[n], ctx);
            visit(&act->req_callee, ctx);
            visit(&act->result, ctx);
        }
    }
    {
        uint32_t n;
        for (n = 0; n < aura_c_sp_top * 2u; ++n)
            visit(&aura_c_sp_pool[n], ctx);
        for (n = 0; n < aura_c_sh_top; ++n) {
            uint32_t k;
            visit(&aura_c_sh_overflow[n], ctx);
            for (k = 0; k < aura_c_sh_len[n]; ++k) {
                visit(&aura_c_sh_keys[n * AURA_C_SHASH_SLOTS + k], ctx);
                visit(&aura_c_sh_vals[n * AURA_C_SHASH_SLOTS + k], ctx);
            }
        }
        for (n = 0; n < aura_c_sc_top; ++n) {
            uint32_t k;
            for (k = 0; k < aura_c_sc_env_n[n]; ++k)
                visit(&aura_c_sc_env[n * AURA_C_SCLOSURE_ENV + k], ctx);
        }
    }
}
static void aura_c_use_runtime(void) {
    aura_v scratch[4];
    /* #5556 still owns error propagation. The image drives calls on the heap. */
    aura_rt_set_roots(aura_c_visit_roots, 0);
    aura_rt_gc_safepoint();
    aura_rt_note_tail();
    aura_rt_error_boundary();
    /* A read keeps the per-function slot sink live for -Wunused-but-set-variable. */
    (void)aura_c_keep;
    if (aura_c_hold == 0)
        return;
    scratch[0] = aura_c_box_i64(1);
    scratch[1] = aura_c_box_i64(2);
    scratch[2] = aura_rt_box_f64_bits(0);
    scratch[3] = aura_c_make_error(scratch[0]);
    (void)aura_c_truthy(scratch[0]);
    (void)aura_c_unbox_i64(scratch[0]);
    (void)aura_rt_float_of(scratch[2]);
    (void)aura_c_is_error(scratch[3]);
    (void)aura_c_error_cause(scratch[3]);
    scratch[0] = aura_c_cons(scratch[0], scratch[1]);
    scratch[0] = aura_c_spair_cons(scratch[0], scratch[1]);
    (void)aura_c_car(scratch[0]);
    (void)aura_c_cdr(scratch[0]);
    scratch[0] = aura_c_make_closure(0, 0);
    scratch[0] = aura_c_sclosure_new(0, 0);
    aura_c_capture(scratch[0], 0, scratch[1]);
    scratch[1] = aura_c_cell_new();
    aura_c_cell_set(scratch[1], scratch[0]);
    (void)aura_c_cell_get(scratch[1]);
    aura_c_top_store(0, scratch[0]);
    (void)aura_c_top_load(0);
    scratch[0] = aura_c_vec_new(scratch, 1);
    (void)aura_c_vec_ref(scratch[0], aura_c_box_i64(0));
    (void)aura_c_vec_set(scratch[0], aura_c_box_i64(0), AURA_V_VOID);
    scratch[0] = aura_c_hash_new();
    scratch[0] = aura_c_shash_new(scratch, 0);
    (void)aura_c_hash_ref(scratch[0], AURA_V_VOID);
    (void)aura_c_hash_set(scratch[0], aura_c_cons(AURA_V_TRUE, AURA_V_FALSE));
    (void)aura_c_hash_remove(scratch[0], AURA_V_TRUE);
    aura_c_display(AURA_V_VOID, 1, 0);
    (void)aura_c_newline();
    (void)aura_c_add(scratch[1], scratch[1]);
    (void)aura_c_sub(scratch[1], scratch[1]);
    (void)aura_c_mul(scratch[1], scratch[1]);
    (void)aura_c_div(scratch[1], aura_c_box_i64(1));
    (void)aura_c_cmp(scratch[1], scratch[1], 0, 1);
    (void)aura_c_vec_len(AURA_V_VOID);
    (void)aura_c_remainder(aura_c_box_i64(1), aura_c_box_i64(1));
    (void)aura_c_modulo(aura_c_box_i64(1), aura_c_box_i64(1));
    (void)aura_c_bitwise_and2(aura_c_box_i64(1), aura_c_box_i64(1));
    (void)aura_c_bitwise_ior2(aura_c_box_i64(1), aura_c_box_i64(1));
    (void)aura_c_bitwise_xor2(aura_c_box_i64(1), aura_c_box_i64(1));
    (void)aura_c_bitwise_not1(aura_c_box_i64(1));
    (void)aura_c_ash2(aura_c_box_i64(1), aura_c_box_i64(1));
    (void)aura_c_abs1(aura_c_box_i64(1));
    (void)aura_c_is_number(aura_c_box_i64(1));
    (void)aura_c_length(AURA_V_VOID);
    (void)aura_c_prim_name("newline", scratch, 0);
    (void)aura_c_prim_apply_idx(0u, scratch, 0);
    (void)aura_c_prim_apply_tag(0u, "newline", scratch, 0);
    (void)aura_c_call_value(AURA_V_VOID, scratch, 0);
    (void)aura_c_arm_tail(AURA_V_VOID, scratch, 0, 0u, 0u, 0, 0u, &aura_c_tail_argc);
    (void)aura_c_cast(AURA_V_TRUE, 2);
    (void)aura_c_linear_wrap(AURA_V_VOID);
    (void)aura_rt_lit_at(0);
}
)AOTC";
    // Issue #5891: the primitives the emitted C can dispatch without the
    // runtime name scan. 0 = no inline form (the name path). Keep in sync
    // with the aura_c_prim_apply_tag switch emitted below.
    [[nodiscard]] static std::uint8_t prim_tag(std::string_view name) {
        if (name == "abs")
            return 1; // AURA_C_PT_ABS
        if (name == "vector-ref")
            return 2; // AURA_C_PT_VECTOR_REF
        if (name == "vector-set!")
            return 3; // AURA_C_PT_VECTOR_SET
        if (name == "vector-length")
            return 4; // AURA_C_PT_VECTOR_LENGTH
        if (name == "vector?")
            return 5; // AURA_C_PT_VECTOR_P
        if (name == "modulo" || name == "mod")
            return 6; // AURA_C_PT_MODULO
        if (name == "quotient")
            return 7; // AURA_C_PT_QUOTIENT
        if (name == "remainder")
            return 8; // AURA_C_PT_REMAINDER
        if (name == "bitwise-and")
            return 9; // AURA_C_PT_BITWISE_AND
        if (name == "bitwise-ior")
            return 10; // AURA_C_PT_BITWISE_IOR
        if (name == "bitwise-xor")
            return 11; // AURA_C_PT_BITWISE_XOR
        if (name == "bitwise-not")
            return 12; // AURA_C_PT_BITWISE_NOT
        if (name == "arithmetic-shift")
            return 13; // AURA_C_PT_ASH
        if (name == "number?")
            return 14; // AURA_C_PT_NUMBER_P
        if (name == "boolean?")
            return 15; // AURA_C_PT_BOOLEAN_P
        if (name == "null?")
            return 16; // AURA_C_PT_NULL_P
        if (name == "pair?")
            return 17; // AURA_C_PT_PAIR_P
        if (name == "car")
            return 18; // AURA_C_PT_CAR
        if (name == "cdr")
            return 19; // AURA_C_PT_CDR
        if (name == "cons")
            return 20; // AURA_C_PT_CONS
        return 0;
    }
    [[nodiscard]] static std::vector<std::uint8_t>
    compute_unboxed_cells(const aura::ir::IRFunction& func, std::uint32_t span) {
        std::vector<std::uint8_t> has_new(span, 0);
        std::vector<std::uint8_t> disq(span, 0);
        const auto mark_disq = [&](std::uint32_t slot_idx) {
            if (slot_idx < span)
                disq[slot_idx] = 1;
        };
        const auto mark_range_disq = [&](std::uint32_t base, std::uint32_t count) {
            for (std::uint32_t step = 0; step < count; ++step) {
                if (base > 1000000u - step)
                    break;
                mark_disq(base + step);
            }
        };
        for (const auto& block : func.blocks) {
            for (const auto& inst : block.instructions) {
                const auto& ops = inst.operands;
                using aura::ir::IROpcode;
                switch (inst.opcode) {
                    case IROpcode::Nop:
                    case IROpcode::Jump:
                    case IROpcode::TryBegin:
                        break;
                    case IROpcode::NewCell:
                        if (ops[0] < span)
                            has_new[ops[0]] = 1;
                        break;
                    case IROpcode::CellSet:
                        mark_disq(ops[1]);
                        break;
                    case IROpcode::CellGet:
                    case IROpcode::Arg:
                    case IROpcode::ConstI64:
                    case IROpcode::ConstF64:
                    case IROpcode::ConstString:
                    case IROpcode::ConstBool:
                    case IROpcode::ConstVoid:
                    case IROpcode::Primitive:
                    case IROpcode::Return:
                    case IROpcode::TryEnd:
                    case IROpcode::DropOp:
                    case IROpcode::ArenaPop:
                    case IROpcode::Branch:
                    case IROpcode::MakeClosure:
                    case IROpcode::TopCellLoad:
                        mark_disq(ops[0]);
                        break;
                    case IROpcode::TopCellStore:
                        mark_disq(ops[1]);
                        break;
                    case IROpcode::Local:
                    case IROpcode::Not:
                    case IROpcode::Car:
                    case IROpcode::Cdr:
                    case IROpcode::Raise:
                    case IROpcode::IsError:
                    case IROpcode::LinearWrap:
                    case IROpcode::MoveOp:
                    case IROpcode::BorrowOp:
                    case IROpcode::MutBorrowOp:
                    case IROpcode::RefCountOp:
                    case IROpcode::CastOp:
                    case IROpcode::ArenaPush:
                    case IROpcode::GuardShape:
                        mark_disq(ops[0]);
                        mark_disq(ops[1]);
                        break;
                    case IROpcode::Add:
                    case IROpcode::Sub:
                    case IROpcode::Mul:
                    case IROpcode::Div:
                    case IROpcode::Eq:
                    case IROpcode::Lt:
                    case IROpcode::Gt:
                    case IROpcode::Le:
                    case IROpcode::Ge:
                    case IROpcode::And:
                    case IROpcode::Or:
                    case IROpcode::MakePair:
                    case IROpcode::HashRef:
                    case IROpcode::HashSet:
                    case IROpcode::HashRemove:
                        mark_disq(ops[0]);
                        mark_disq(ops[1]);
                        mark_disq(ops[2]);
                        break;
                    case IROpcode::Capture:
                    case IROpcode::CaptureRef:
                        mark_disq(ops[0]);
                        mark_disq(ops[2]);
                        break;
                    case IROpcode::Call:
                        mark_disq(ops[0]);
                        mark_disq(ops[3]);
                        mark_range_disq(ops[1], ops[2]);
                        break;
                    case IROpcode::Apply:
                        mark_disq(ops[0]);
                        mark_disq(ops[2]);
                        if (ops[1] > 0 && ops[1] < 100000u && ops[0] < 1000000u)
                            mark_range_disq(ops[0] + 1u, ops[1]);
                        break;
                    case IROpcode::PrimCall:
                        mark_disq(ops[3]);
                        mark_range_disq(ops[1], ops[2]);
                        break;
                    default:
                        for (const auto operand : ops)
                            mark_disq(operand);
                        break;
                }
            }
        }
        std::vector<std::uint8_t> unboxed(span, 0);
        for (std::uint32_t slot_idx = 0; slot_idx < span; ++slot_idx) {
            if (has_new[slot_idx] && !disq[slot_idx])
                unboxed[slot_idx] = 1;
        }
        return unboxed;
    }
    // Same predicate as ir_call_is_tail: a call is tail when every later
    // instruction only copies the result slot and returns it. fact-style
    // `(* n (fact …))` stays a real frame.
    [[nodiscard]] bool call_is_tail(const aura::ir::IRFunction& func, std::uint32_t block_idx,
                                    std::size_t instr_idx, std::uint32_t result_slot) {
        if (block_idx >= func.blocks.size())
            return false;
        struct Step {
            std::uint32_t block;
            std::size_t index;
            std::uint32_t slot;
        };
        std::vector<Step> work;
        std::vector<std::uint8_t> seen(func.blocks.size(), 0);
        work.push_back({block_idx, instr_idx + 1, result_slot});
        // Issue #6361: nested if/let chains emit Local+Jump per level,
        // exceeding the old 16-step cap. Visited-block tracking guarantees
        // termination without a fixed step cap.
        while (!work.empty()) {
            const Step step = work.back();
            work.pop_back();
            if (step.block >= func.blocks.size() || seen[step.block])
                return false;
            seen[step.block] = 1;
            const auto& ins = func.blocks[step.block].instructions;
            std::uint32_t slot = step.slot;
            for (std::size_t i = step.index; i < ins.size(); ++i) {
                const auto& instruction = ins[i];
                if (instruction.opcode == aura::ir::IROpcode::Return)
                    return instruction.operands[0] == slot && work.empty();
                if (instruction.opcode == aura::ir::IROpcode::Local &&
                    instruction.operands[1] == slot) {
                    slot = instruction.operands[0];
                    continue;
                }
                if (instruction.opcode == aura::ir::IROpcode::Jump) {
                    work.push_back({instruction.operands[0], 0, slot});
                    break;
                }
                return false;
            }
        }
        return false;
    }
    [[nodiscard]] std::string emit_instruction(const aura::ir::IRInstruction& inst,
                                               const Site& site, const aura::ir::IRModule& mod,
                                               AotCResult& result, const aura::ir::IRFunction& func,
                                               std::uint32_t func_index, std::uint32_t span,
                                               bool tail, std::uint32_t resume_id,
                                               const std::vector<std::uint8_t>& unboxed_cells) {
        using aura::ir::IROpcode;
        const auto& ops = inst.operands;
        const char* name = opcode_name(inst.opcode);
        const auto slot = [](std::uint32_t idx) { return std::format("slot[{}]", idx); };
        std::string stmt;
        switch (inst.opcode) {
            case IROpcode::Nop:
                stmt = "(void)0;";
                break;
            case IROpcode::ConstI64: {
                const auto bits = static_cast<std::uint64_t>(ops[1]) |
                                  (static_cast<std::uint64_t>(ops[2]) << 32u);
                stmt = std::format("{} = aura_c_box_i64({});", slot(ops[0]),
                                   i64_literal(static_cast<std::int64_t>(bits)));
                break;
            }
            case IROpcode::ConstF64: {
                const auto bits = static_cast<std::uint64_t>(ops[1]) |
                                  (static_cast<std::uint64_t>(ops[2]) << 32u);
                stmt = std::format("{} = aura_rt_box_f64_bits({}ULL);", slot(ops[0]), bits);
                break;
            }
            case IROpcode::ConstBool:
                stmt = std::format("{} = {};", slot(ops[0]),
                                   ops[1] != 0 ? "AURA_V_TRUE" : "AURA_V_FALSE");
                break;
            case IROpcode::ConstVoid:
                stmt = std::format("{} = {};", slot(ops[0]),
                                   ops[1] == 1 ? "AURA_V_UNSPEC" : "AURA_V_VOID");
                break;
            case IROpcode::ConstString:
                if (ops[2] == 1 || ops[2] == 2)
                    stmt = std::format("{} = AURA_C_MAKE_SYMBOL({});", slot(ops[0]), ops[1]);
                else
                    stmt = std::format("{} = AURA_C_MAKE_STRING({});", slot(ops[0]), ops[1]);
                break;
            case IROpcode::Local:
                if (ops[2] == 1)
                    stmt = std::format("{} = aura_c_error_cause({});", slot(ops[0]), slot(ops[1]));
                else
                    stmt = std::format("{} = {};", slot(ops[0]), slot(ops[1]));
                break;
            case IROpcode::Arg:
                stmt = std::format("{} = (args != 0 && {}u < argc) ? args[{}] : AURA_V_VOID;",
                                   slot(ops[0]), ops[1], ops[1]);
                break;
            case IROpcode::Add:
                stmt = std::format("{} = aura_c_add({}, {});", slot(ops[0]), slot(ops[1]),
                                   slot(ops[2]));
                break;
            case IROpcode::Sub:
                stmt = std::format("{} = aura_c_sub({}, {});", slot(ops[0]), slot(ops[1]),
                                   slot(ops[2]));
                break;
            case IROpcode::Mul:
                stmt = std::format("{} = aura_c_mul({}, {});", slot(ops[0]), slot(ops[1]),
                                   slot(ops[2]));
                break;
            case IROpcode::Div:
                stmt = std::format("{} = aura_c_div({}, {});", slot(ops[0]), slot(ops[1]),
                                   slot(ops[2]));
                break;
            case IROpcode::Eq:
                stmt = std::format("{} = aura_c_cmp({}, {}, 0, {});", slot(ops[0]), slot(ops[1]),
                                   slot(ops[2]), ops[3] != 0 ? 1 : 0);
                break;
            case IROpcode::Lt:
                stmt = std::format("{} = aura_c_cmp({}, {}, 1, 1);", slot(ops[0]), slot(ops[1]),
                                   slot(ops[2]));
                break;
            case IROpcode::Gt:
                stmt = std::format("{} = aura_c_cmp({}, {}, 2, 1);", slot(ops[0]), slot(ops[1]),
                                   slot(ops[2]));
                break;
            case IROpcode::Le:
                stmt = std::format("{} = aura_c_cmp({}, {}, 3, 1);", slot(ops[0]), slot(ops[1]),
                                   slot(ops[2]));
                break;
            case IROpcode::Ge:
                stmt = std::format("{} = aura_c_cmp({}, {}, 4, 1);", slot(ops[0]), slot(ops[1]),
                                   slot(ops[2]));
                break;
            case IROpcode::And:
                stmt = std::format("{} = aura_c_truthy({}) ? {} : {};", slot(ops[0]), slot(ops[1]),
                                   slot(ops[2]), slot(ops[1]));
                break;
            case IROpcode::Or:
                stmt = std::format("{} = aura_c_truthy({}) ? {} : {};", slot(ops[0]), slot(ops[1]),
                                   slot(ops[1]), slot(ops[2]));
                break;
            case IROpcode::Not:
                stmt = std::format("{} = aura_c_truthy({}) ? AURA_V_FALSE : AURA_V_TRUE;",
                                   slot(ops[0]), slot(ops[1]));
                break;
            case IROpcode::Branch:
                if (!block_exists(func, ops[1]) || !block_exists(func, ops[2])) {
                    refuse(result, site, name, "branch target is not a block");
                    return {};
                }
                stmt = std::format(
                    "if (aura_c_is_error({})) {{ aura_c_result = {}; goto aura_c_leave; }}\n"
                    "  if (aura_c_truthy({})) goto bb_{}; else goto bb_{};",
                    slot(ops[0]), slot(ops[0]), slot(ops[0]), ops[1], ops[2]);
                break;
            case IROpcode::Jump:
                if (!block_exists(func, ops[0])) {
                    refuse(result, site, name, "jump target is not a block");
                    return {};
                }
                stmt = std::format("goto bb_{};", ops[0]);
                break;
            case IROpcode::Return:
                stmt = std::format("aura_c_result = {}; goto aura_c_leave;", slot(ops[0]));
                break;
            case IROpcode::Call:
            case IROpcode::Apply: {
                const bool is_apply = inst.opcode == IROpcode::Apply;
                const std::string callee = slot(ops[0]);
                const auto arg_base = is_apply ? ops[0] + 1 : ops[1];
                const auto argc_n = is_apply ? ops[1] : ops[2];
                const auto dst = is_apply ? ops[2] : ops[3];
                const std::string args_expr = std::format("&slot[{}]", arg_base);
                // The call returns to the driver. The resume label is where
                // the result is stored, so a depth error unwinds before display.
                const std::string setup = std::format("aura_c_act->req_callee = {};\n"
                                                      "  aura_c_act->req_base = {}u;\n"
                                                      "  aura_c_act->req_argc = {}u;\n"
                                                      "  aura_c_act->req_dst = {}u;\n"
                                                      "  aura_c_act->pc = {}u;\n"
                                                      "  aura_c_act->susp = 1;\n"
                                                      "  return AURA_V_VOID;",
                                                      callee, arg_base, argc_n, dst, resume_id);
                const std::string resume =
                    std::format("aura_c_resume_{}:\n"
                                "  slot[{}] = aura_c_ret;\n"
                                "  if (aura_c_depth_hit) {{ aura_c_result = AURA_V_VOID; "
                                "goto aura_c_leave; }}",
                                resume_id, dst);
                if (!tail) {
                    stmt = setup;
                    stmt += "\n";
                    stmt += resume;
                    break;
                }
                const auto env_n = static_cast<std::uint32_t>(func.free_vars.size());
                stmt = "{\n";
                stmt += std::format("    uint32_t aura_c_tn = 0;\n"
                                    "    int aura_c_tk = aura_c_arm_tail({}, {}, {}, {}u, {}u, {}, "
                                    "aura_c_try_sp, &aura_c_tn);\n",
                                    callee, args_expr, argc_n, func_index, env_n,
                                    func.variadic ? 1 : 0);
                stmt += "    if (aura_c_tk == 1) {\n";
                stmt += "#if defined(__clang__) && defined(AURA_C_USE_MUSTTAIL)\n";
                stmt += "      aura_rt_frame_pop(&aura_c_frame);\n";
                stmt += "      for (aura_c_i = 0; aura_c_i < aura_c_tn && aura_c_i < 64u; "
                        "++aura_c_i)\n";
                stmt += "        aura_c_pack[aura_c_i] = aura_c_tail_buf[aura_c_i];\n";
                stmt += "      aura_c_act->argc = aura_c_tn;\n";
                stmt += "      aura_c_act->pc = 0;\n";
                stmt += std::format("      __attribute__((musttail)) return fn_{}(aura_c_act);\n",
                                    func_index);
                stmt += "#else\n";
                stmt += std::format("      for (aura_c_i = 0; aura_c_i < {}u; ++aura_c_i) "
                                    "slot[aura_c_i] = AURA_V_VOID;\n",
                                    span);
                stmt += "      args = aura_c_tail_buf;\n";
                stmt += "      argc = aura_c_tn;\n";
                stmt += "      aura_c_act->pc = 0;\n";
                stmt += std::format("      goto bb_{};\n", func.entry_block);
                stmt += "#endif\n";
                stmt += "    }\n";
                stmt += "    if (aura_c_tk == 2) { aura_c_result = AURA_V_VOID; goto "
                        "aura_c_leave; }\n";
                stmt += "    ";
                stmt += setup;
                stmt += "\n  }\n";
                stmt += resume;
                break;
            }
            case IROpcode::MakeClosure:
                if (ops[1] >= mod.functions.size()) {
                    refuse(result, site, name, "closure function id is outside the module");
                    return {};
                }
                if (aura::escape::escape_enabled() && ops[0] < func.escape_map.size() &&
                    aura::escape::is_no_escape(func.escape_map[ops[0]]) && ops[2] <= 16u) {
                    stmt = std::format("/* [NoEscape] */ {} = aura_c_sclosure_new({}, {});",
                                       slot(ops[0]), ops[1], ops[2]);
                } else {
                    stmt = std::format("{} = aura_c_make_closure({}, {});", slot(ops[0]), ops[1],
                                       ops[2]);
                }
                break;
            case IROpcode::Capture:
            case IROpcode::CaptureRef:
                stmt =
                    std::format("aura_c_capture({}, {}, {});", slot(ops[0]), ops[1], slot(ops[2]));
                break;
            case IROpcode::NewCell:
                if (ops[0] < unboxed_cells.size() && unboxed_cells[ops[0]] != 0)
                    stmt = std::format("{} = AURA_V_VOID;", slot(ops[0]));
                else
                    stmt = std::format("{} = aura_c_cell_new();", slot(ops[0]));
                break;
            case IROpcode::CellSet:
                if (ops[0] < unboxed_cells.size() && unboxed_cells[ops[0]] != 0)
                    stmt = std::format("{} = {};", slot(ops[0]), slot(ops[1]));
                else
                    stmt = std::format("aura_c_cell_set({}, {});", slot(ops[0]), slot(ops[1]));
                break;
            case IROpcode::CellGet:
                if (ops[1] < unboxed_cells.size() && unboxed_cells[ops[1]] != 0)
                    stmt = std::format("{} = {};", slot(ops[0]), slot(ops[1]));
                else
                    stmt = std::format("{} = aura_c_cell_get({});", slot(ops[0]), slot(ops[1]));
                break;
            case IROpcode::CastOp:
                stmt = std::format("{} = aura_c_cast({}, {});", slot(ops[0]), slot(ops[1]), ops[2]);
                break;
            case IROpcode::Primitive:
                stmt = std::format("{} = AURA_C_REF(AURA_C_TY_PRIM, {});", slot(ops[0]), ops[1]);
                break;
            case IROpcode::PrimCall: {
                const auto prim = ops[0];
                const char* pname = "unknown-prim";
                const auto prim_names = std::span{aura::ir::kPrimNames};
                if (prim < prim_names.size())
                    pname = prim_names[prim].data();
                if (prim == static_cast<std::uint32_t>(aura::ir::PrimId::Hash) &&
                    aura::escape::escape_enabled() && ops[3] < func.escape_map.size() &&
                    aura::escape::is_no_escape(func.escape_map[ops[3]])) {
                    stmt = std::format("/* [NoEscape] */ {} = aura_c_shash_new(&{}, {});",
                                       slot(ops[3]), slot(ops[1]), ops[2]);
                } else {
                    const auto tag = prim_tag(pname);
                    const auto base = ops[1];
                    const auto argc = ops[2];
                    const auto dst = ops[3];
                    if (tag == 2 && argc == 2u) {
                        stmt = std::format("{} = aura_c_vec_ref({}, {});", slot(dst), slot(base),
                                           slot(base + 1u));
                    } else if (tag == 3 && argc == 3u) {
                        stmt = std::format("{} = aura_c_vec_set({}, {}, {});", slot(dst),
                                           slot(base), slot(base + 1u), slot(base + 2u));
                    } else if (tag == 4 && argc == 1u) {
                        stmt = std::format("{} = aura_c_vec_len({});", slot(dst), slot(base));
                    } else if (tag == 5 && argc == 1u) {
                        stmt = std::format(
                            "{} = (AURA_C_IS_REF({}) && AURA_C_REF_TYPE({}) == AURA_C_TY_VECTOR) ? "
                            "AURA_V_TRUE : AURA_V_FALSE;",
                            slot(dst), slot(base), slot(base));
                    } else if (tag == 6 && argc == 2u) {
                        stmt = std::format("{} = aura_c_modulo({}, {});", slot(dst), slot(base),
                                           slot(base + 1u));
                    } else if (tag == 7 && argc == 2u) {
                        stmt = std::format("{} = aura_c_quotient({}, {});", slot(dst), slot(base),
                                           slot(base + 1u));
                    } else if (tag == 8 && argc == 2u) {
                        stmt = std::format("{} = aura_c_remainder({}, {});", slot(dst), slot(base),
                                           slot(base + 1u));
                    } else if (tag == 9 && argc == 2u) {
                        stmt = std::format("{} = aura_c_bitwise_and2({}, {});", slot(dst),
                                           slot(base), slot(base + 1u));
                    } else if (tag == 10 && argc == 2u) {
                        stmt = std::format("{} = aura_c_bitwise_ior2({}, {});", slot(dst),
                                           slot(base), slot(base + 1u));
                    } else if (tag == 11 && argc == 2u) {
                        stmt = std::format("{} = aura_c_bitwise_xor2({}, {});", slot(dst),
                                           slot(base), slot(base + 1u));
                    } else if (tag == 12 && argc == 1u) {
                        stmt = std::format("{} = aura_c_bitwise_not1({});", slot(dst), slot(base));
                    } else if (tag == 13 && argc == 2u) {
                        stmt = std::format("{} = aura_c_ash2({}, {});", slot(dst), slot(base),
                                           slot(base + 1u));
                    } else if (tag == 1 && argc == 1u) {
                        stmt = std::format("{} = aura_c_abs1({});", slot(dst), slot(base));
                    } else if (tag == 14 && argc == 1u) {
                        stmt = std::format("{} = aura_c_is_number({});", slot(dst), slot(base));
                    } else if (tag == 15 && argc == 1u) {
                        stmt = std::format(
                            "{} = ({} == AURA_V_TRUE || {} == AURA_V_FALSE) ? AURA_V_TRUE : "
                            "AURA_V_FALSE;",
                            slot(dst), slot(base), slot(base));
                    } else if (tag == 16 && argc == 1u) {
                        stmt = std::format("{} = ({} == AURA_V_VOID) ? AURA_V_TRUE : AURA_V_FALSE;",
                                           slot(dst), slot(base));
                    } else if (tag == 17 && argc == 1u) {
                        stmt = std::format(
                            "{} = (AURA_C_IS_REF({}) && (AURA_C_REF_TYPE({}) == AURA_C_TY_PAIR || "
                            "AURA_C_REF_TYPE({}) == AURA_C_TY_SPAIR)) ? AURA_V_TRUE : "
                            "AURA_V_FALSE;",
                            slot(dst), slot(base), slot(base), slot(base));
                    } else if (tag == 18 && argc == 1u) {
                        stmt = std::format("{} = aura_c_car({});", slot(dst), slot(base));
                    } else if (tag == 19 && argc == 1u) {
                        stmt = std::format("{} = aura_c_cdr({});", slot(dst), slot(base));
                    } else if (tag == 20 && argc == 2u) {
                        stmt = std::format("{} = aura_c_cons({}, {});", slot(dst), slot(base),
                                           slot(base + 1u));
                    } else {
                        stmt = std::format("{} = aura_c_prim_apply_tag({}u, \"{}\", &{}, {});",
                                           slot(dst), tag, c_escape(pname), slot(base), argc);
                    }
                }
                break;
            }
            case IROpcode::MakePair:
                if (aura::escape::escape_enabled() && ops[0] < func.escape_map.size() &&
                    aura::escape::is_no_escape(func.escape_map[ops[0]])) {
                    stmt = std::format("/* [NoEscape] */ {} = aura_c_spair_cons({}, {});",
                                       slot(ops[0]), slot(ops[1]), slot(ops[2]));
                } else {
                    stmt = std::format("{} = aura_c_cons({}, {});", slot(ops[0]), slot(ops[1]),
                                       slot(ops[2]));
                }
                break;
            case IROpcode::Car:
                stmt = std::format("{} = aura_c_car({});", slot(ops[0]), slot(ops[1]));
                break;
            case IROpcode::Cdr:
                stmt = std::format("{} = aura_c_cdr({});", slot(ops[0]), slot(ops[1]));
                break;
            case IROpcode::Raise:
                stmt =
                    std::format("if (aura_c_try_sp == 0) {{ aura_c_result = aura_c_make_error({}); "
                                "goto aura_c_leave; }}\n"
                                "  aura_c_try_sp--;\n"
                                "  aura_c_try_depth--;\n"
                                "  {} = {};\n"
                                "  switch (aura_c_try_h[aura_c_try_sp]) {{\n",
                                slot(ops[1]), slot(ops[0]), slot(ops[1]));
                for (const auto& block : func.blocks) {
                    stmt += std::format("    case {}: goto bb_{};\n", block.id, block.id);
                }
                stmt += "    default: aura_c_result = aura_c_make_error(AURA_V_VOID); goto "
                        "aura_c_leave;\n  }";
                break;
            case IROpcode::IsError:
                stmt = std::format("{} = aura_c_is_error({}) ? AURA_V_TRUE : AURA_V_FALSE;",
                                   slot(ops[0]), slot(ops[1]));
                break;
            case IROpcode::TryBegin:
                if (!block_exists(func, ops[0])) {
                    refuse(result, site, name, "try handler is not a block");
                    return {};
                }
                stmt = std::format("if (aura_c_try_sp < 32u) {{\n"
                                   "    aura_c_try_h[aura_c_try_sp] = {};\n"
                                   "    aura_c_try_p[aura_c_try_sp] = {};\n"
                                   "    aura_c_try_sp++;\n"
                                   "    aura_c_try_depth++;\n"
                                   "  }}",
                                   ops[0], ops[2]);
                break;
            case IROpcode::TryEnd:
                stmt = std::format("if (aura_c_try_sp > 0) {{\n"
                                   "    aura_c_try_sp--;\n"
                                   "    aura_c_try_depth--;\n"
                                   "  }}\n"
                                   "  (void){};",
                                   slot(ops[0]));
                break;
            case IROpcode::HashRef:
                stmt = std::format("{} = aura_c_hash_ref({}, {});", slot(ops[0]), slot(ops[1]),
                                   slot(ops[2]));
                break;
            case IROpcode::HashSet:
                stmt = std::format("{} = aura_c_hash_set({}, {});", slot(ops[0]), slot(ops[1]),
                                   slot(ops[2]));
                break;
            case IROpcode::HashRemove:
                stmt = std::format("{} = aura_c_hash_remove({}, {});", slot(ops[0]), slot(ops[1]),
                                   slot(ops[2]));
                break;
            case IROpcode::LinearWrap:
                stmt = std::format("{} = aura_c_linear_wrap({});", slot(ops[0]), slot(ops[1]));
                break;
            case IROpcode::MoveOp:
                stmt = std::format("{} = {}; {} = aura_c_box_i64(0);", slot(ops[0]), slot(ops[1]),
                                   slot(ops[1]));
                break;
            case IROpcode::BorrowOp:
            case IROpcode::MutBorrowOp:
            case IROpcode::RefCountOp:
                stmt = std::format("{} = {};", slot(ops[0]), slot(ops[1]));
                break;
            case IROpcode::DropOp:
                stmt = std::format("(void){};", slot(ops[0]));
                break;
            case IROpcode::ArenaPush:
                stmt = std::format("{} = aura_c_box_i64(0);", slot(ops[0]));
                break;
            case IROpcode::ArenaPop:
                stmt = std::format("(void){};", slot(ops[0]));
                break;
            case IROpcode::GuardShape:
                // No shape oracle in the C subset: take the generic side. The
                // following branch reads this boolean.
                stmt = std::format("{} = AURA_V_FALSE;", slot(ops[0]));
                break;
            case IROpcode::TopCellLoad:
                stmt = std::format("{} = aura_c_top_load({});", slot(ops[0]), ops[1]);
                break;
            case IROpcode::TopCellStore:
                stmt = std::format("aura_c_top_store({}, {});", ops[0], slot(ops[1]));
                break;
        }
        std::string line;
        append_stmt(line, site, name, stmt);
        return line;
    }
    // Issue #5569: AOT-C static-type specialization. A function whose
    // every referenced slot has a proven Int/Float/Bool type and whose
    // opcodes are in the scalar subset gets native C locals. Arguments
    // are unboxed at entry and the result is boxed at the ABI boundary;
    // every other function stays on the generic aura_v body.
    enum class AotCNativeKind : std::uint8_t { Dynamic = 0, Int, Float, Bool };
    AotCNativeKind aot_c_native_kind(std::uint8_t tag) {
        using aura::core::TypeTag;
        if (tag == static_cast<std::uint8_t>(TypeTag::INT))
            return AotCNativeKind::Int;
        if (tag == static_cast<std::uint8_t>(TypeTag::FLOAT))
            return AotCNativeKind::Float;
        if (tag == static_cast<std::uint8_t>(TypeTag::BOOL))
            return AotCNativeKind::Bool;
        return AotCNativeKind::Dynamic;
    }
    const char* aot_c_native_ctype(AotCNativeKind kind) {
        switch (kind) {
            case AotCNativeKind::Int:
                return "int64_t";
            case AotCNativeKind::Float:
                return "double";
            case AotCNativeKind::Bool:
                return "int";
            default:
                return nullptr;
        }
    }
    bool try_emit_typed_function(std::string& out, const aura::ir::IRFunction& func,
                                 std::uint32_t index, bool profile_hot = false) {
        using aura::ir::IROpcode;
        if (func.slot_type_tags.size() != func.local_count || func.local_count == 0)
            return false;
        // The typed frame has no heap roots; a captured env would need
        // boxing at the entry boundary. Keep those functions generic.
        if (!func.free_vars.empty())
            return false;
        if (!block_ids_unique(func) ||
            (!func.blocks.empty() && !block_exists(func, func.entry_block)))
            return false;
        std::vector<AotCNativeKind> kinds(func.local_count, AotCNativeKind::Dynamic);
        for (std::uint32_t slot = 0; slot < func.local_count; ++slot)
            kinds[slot] = aot_c_native_kind(func.slot_type_tags[slot]);
        const auto kind_of = [&](std::uint32_t slot) {
            return slot < kinds.size() ? kinds[slot] : AotCNativeKind::Dynamic;
        };
        const auto is_scalar = [](AotCNativeKind kind) {
            return kind == AotCNativeKind::Int || kind == AotCNativeKind::Float ||
                   kind == AotCNativeKind::Bool;
        };
        // Comparisons / boolean combinators / IsError produce Bool even
        // when propagation did not stamp the result type. Record that
        // before validating the body so their consumers see the kind.
        for (const auto& block : func.blocks) {
            for (const auto& inst : block.instructions) {
                const auto& ops = inst.operands;
                switch (inst.opcode) {
                    case IROpcode::Eq:
                    case IROpcode::Lt:
                    case IROpcode::Gt:
                    case IROpcode::Le:
                    case IROpcode::Ge:
                        if (is_scalar(kind_of(ops[1])) && kind_of(ops[1]) == kind_of(ops[2]))
                            kinds[ops[0]] = AotCNativeKind::Bool;
                        break;
                    case IROpcode::Not:
                        if (kind_of(ops[1]) == AotCNativeKind::Bool)
                            kinds[ops[0]] = AotCNativeKind::Bool;
                        break;
                    case IROpcode::And:
                    case IROpcode::Or:
                        if (kind_of(ops[1]) == AotCNativeKind::Bool &&
                            kind_of(ops[2]) == AotCNativeKind::Bool)
                            kinds[ops[0]] = AotCNativeKind::Bool;
                        break;
                    case IROpcode::IsError:
                        if (is_scalar(kind_of(ops[1])))
                            kinds[ops[0]] = AotCNativeKind::Bool;
                        break;
                    default:
                        break;
                }
            }
        }
        std::unordered_set<std::uint32_t> used_labels{func.entry_block};
        for (const auto& block : func.blocks) {
            for (const auto& inst : block.instructions) {
                if (inst.opcode == IROpcode::Branch) {
                    used_labels.insert(inst.operands[1]);
                    used_labels.insert(inst.operands[2]);
                } else if (inst.opcode == IROpcode::Jump) {
                    used_labels.insert(inst.operands[0]);
                }
            }
        }
        std::string body;
        body += std::format("/* function {} {} (static-specialized{}) */\n", index,
                            comment_text(func.name), profile_hot ? ", profile-hot" : "");
        body += std::format("static aura_v fn_{}(AuraCAct* aura_c_act) {{\n", index);
        body += "  aura_v aura_c_result = AURA_V_VOID;\n";
        body += "  aura_v* args = aura_c_pack;\n";
        body += "  (void)args;\n";
        for (std::uint32_t slot = 0; slot < func.local_count; ++slot) {
            if (!is_scalar(kinds[slot]))
                continue;
            body += std::format("  {} n_{} = 0;\n", aot_c_native_ctype(kinds[slot]), slot);
            body += std::format("  (void)n_{};\n", slot);
        }
        if (block_exists(func, func.entry_block))
            body += std::format("  goto bb_{};\n", func.entry_block);
        for (const auto& block : func.blocks) {
            body += std::format("bb_{}:;\n", block.id);
            bool terminated = false;
            for (const auto& inst : block.instructions) {
                const auto& ops = inst.operands;
                switch (inst.opcode) {
                    case IROpcode::Nop:
                        break;
                    case IROpcode::CastOp:
                        // Issue #5952: a typed boundary between two slots of
                        // the same scalar kind is an identity in the typed
                        // body (the Arg unbox already produced that C type).
                        if (!is_scalar(kind_of(ops[0])) || kind_of(ops[0]) != kind_of(ops[1]))
                            return false;
                        body += std::format("  n_{} = n_{};\n", ops[0], ops[1]);
                        break;
                    case IROpcode::Arg: {
                        const auto dst = ops[0];
                        const auto buf = ops[1];
                        const auto kind = kind_of(dst);
                        if (!is_scalar(kind) || buf >= 65)
                            return false;
                        body +=
                            std::format("  if (aura_c_act->argc <= {}u) {{ aura_c_act->result = "
                                        "AURA_V_VOID; return AURA_V_VOID; }}\n",
                                        buf);
                        // Preserve error propagation at the boxed
                        // boundary; a typed slot can never hold one after
                        // this check (arithmetic returns early on overflow).
                        body +=
                            std::format("  if (aura_c_is_error(args[{}])) {{ aura_c_act->result = "
                                        "args[{}]; return args[{}]; }}\n",
                                        buf, buf, buf);
                        if (kind == AotCNativeKind::Int)
                            body += std::format("  n_{} = (int64_t)aura_c_unbox_i64(args[{}]);\n",
                                                dst, buf);
                        else if (kind == AotCNativeKind::Float)
                            body += std::format("  n_{} = aura_rt_float_of(args[{}]);\n", dst, buf);
                        else
                            body += std::format("  n_{} = aura_c_truthy(args[{}]);\n", dst, buf);
                        break;
                    }
                    case IROpcode::ConstI64: {
                        if (kind_of(ops[0]) != AotCNativeKind::Int)
                            return false;
                        const auto bits = static_cast<std::uint64_t>(ops[1]) |
                                          (static_cast<std::uint64_t>(ops[2]) << 32u);
                        body += std::format("  n_{} = (int64_t)0x{:X}ULL;\n", ops[0], bits);
                        break;
                    }
                    case IROpcode::ConstF64: {
                        if (kind_of(ops[0]) != AotCNativeKind::Float)
                            return false;
                        const auto bits = static_cast<std::uint64_t>(ops[1]) |
                                          (static_cast<std::uint64_t>(ops[2]) << 32u);
                        const auto value = std::bit_cast<double>(bits);
                        if (!std::isfinite(value))
                            return false;
                        auto literal = std::format("{:.17g}", value);
                        if (literal.find('.') == std::string::npos &&
                            literal.find('e') == std::string::npos &&
                            literal.find('E') == std::string::npos)
                            literal += ".0";
                        body += std::format("  n_{} = {};\n", ops[0], literal);
                        break;
                    }
                    case IROpcode::ConstBool:
                        if (kind_of(ops[0]) != AotCNativeKind::Bool)
                            return false;
                        body += std::format("  n_{} = {};\n", ops[0], ops[1] != 0 ? 1 : 0);
                        break;
                    case IROpcode::Local: {
                        const auto dst = ops[0];
                        const auto src = ops[1];
                        if (!is_scalar(kind_of(dst)) || kind_of(dst) != kind_of(src))
                            return false;
                        body += std::format("  n_{} = n_{};\n", dst, src);
                        break;
                    }
                    case IROpcode::Add:
                    case IROpcode::Sub:
                    case IROpcode::Mul: {
                        const auto dst = ops[0];
                        const auto lhs = ops[1];
                        const auto rhs = ops[2];
                        const auto kind = kind_of(dst);
                        if (!is_scalar(kind) || kind_of(lhs) != kind || kind_of(rhs) != kind)
                            return false;
                        if (kind == AotCNativeKind::Int) {
                            const std::string_view helper =
                                // NOLINTNEXTLINE(cppcoreguidelines-pro-bounds-array-to-pointer-decay)
                                inst.opcode == IROpcode::Add
                                    ? "aura_c_iadd"
                                    : (inst.opcode == IROpcode::Sub ? "aura_c_isub"
                                                                    : "aura_c_imul");
                            body += std::format(
                                "  {{ long long aura_c_tmp; if ({}(n_{}, n_{}, &aura_c_tmp)) {{ "
                                "aura_c_act->result = aura_c_overflow_error(); return "
                                "aura_c_act->result; }} n_{} = aura_c_tmp; }}\n",
                                helper, lhs, rhs, dst);
                        } else if (kind == AotCNativeKind::Float) {
                            const std::string_view op_text =
                                // NOLINTNEXTLINE(cppcoreguidelines-pro-bounds-array-to-pointer-decay)
                                inst.opcode == IROpcode::Add
                                    ? "+"
                                    : (inst.opcode == IROpcode::Sub ? "-" : "*");
                            body += std::format("  n_{} = n_{} {} n_{};\n", dst, lhs, op_text, rhs);
                        } else {
                            return false;
                        }
                        break;
                    }
                    case IROpcode::Div:
                        if (kind_of(ops[0]) != AotCNativeKind::Float ||
                            kind_of(ops[1]) != AotCNativeKind::Float ||
                            kind_of(ops[2]) != AotCNativeKind::Float)
                            return false;
                        body += std::format("  n_{} = n_{} / n_{};\n", ops[0], ops[1], ops[2]);
                        break;
                    case IROpcode::Eq:
                    case IROpcode::Lt:
                    case IROpcode::Gt:
                    case IROpcode::Le:
                    case IROpcode::Ge: {
                        const auto kind = kind_of(ops[1]);
                        if (!is_scalar(kind) || kind_of(ops[2]) != kind ||
                            kind_of(ops[0]) != AotCNativeKind::Bool)
                            return false;
                        const std::string_view op_text =
                            inst.opcode == IROpcode::Eq
                                ? "=="
                                : (inst.opcode == IROpcode::Lt
                                       ? "<"
                                       : (inst.opcode == IROpcode::Gt
                                              ? ">"
                                              : (inst.opcode == IROpcode::Le ? "<=" : ">=")));
                        body += std::format("  n_{} = (n_{} {} n_{}) ? 1 : 0;\n", ops[0], ops[1],
                                            op_text, ops[2]);
                        break;
                    }
                    case IROpcode::Not:
                        if (kind_of(ops[0]) != AotCNativeKind::Bool ||
                            kind_of(ops[1]) != AotCNativeKind::Bool)
                            return false;
                        body += std::format("  n_{} = n_{} ? 0 : 1;\n", ops[0], ops[1]);
                        break;
                    case IROpcode::IsError:
                        // Typed slots are never error values after the
                        // entry guards above; the error-propagation
                        // branches around this result are dead.
                        if (kind_of(ops[0]) != AotCNativeKind::Bool || !is_scalar(kind_of(ops[1])))
                            return false;
                        body += std::format("  n_{} = 0;\n", ops[0]);
                        break;
                    case IROpcode::And:
                    case IROpcode::Or:
                        if (kind_of(ops[0]) != AotCNativeKind::Bool ||
                            kind_of(ops[1]) != AotCNativeKind::Bool ||
                            kind_of(ops[2]) != AotCNativeKind::Bool)
                            return false;
                        body += std::format("  n_{} = (n_{} {} n_{}) ? 1 : 0;\n", ops[0], ops[1],
                                            inst.opcode == IROpcode::And ? "&&" : "||", ops[2]);
                        break;
                    case IROpcode::Branch:
                        if (kind_of(ops[0]) != AotCNativeKind::Bool ||
                            !block_exists(func, ops[1]) || !block_exists(func, ops[2]))
                            return false;
                        body += std::format("  if (n_{}) goto bb_{}; else goto bb_{};\n", ops[0],
                                            ops[1], ops[2]);
                        terminated = true;
                        break;
                    case IROpcode::Jump:
                        if (!block_exists(func, ops[0]))
                            return false;
                        body += std::format("  goto bb_{};\n", ops[0]);
                        terminated = true;
                        break;
                    case IROpcode::Return:
                        if (!is_scalar(kind_of(ops[0])))
                            return false;
                        if (kind_of(ops[0]) == AotCNativeKind::Int)
                            body +=
                                std::format("  aura_c_result = aura_c_box_i64(n_{});\n", ops[0]);
                        else if (kind_of(ops[0]) == AotCNativeKind::Float)
                            body +=
                                std::format("  aura_c_result = aura_rt_box_f64(n_{});\n", ops[0]);
                        else
                            body += std::format(
                                "  aura_c_result = n_{} ? AURA_V_TRUE : AURA_V_FALSE;\n", ops[0]);
                        body += "  goto aura_c_leave;\n";
                        terminated = true;
                        break;
                    default:
                        return false;
                }
            }
            if (!terminated)
                body += "  goto aura_c_leave;\n";
        }
        // Keep -Wunused-label quiet for blocks no branch reaches; the
        // dummy edge is dead but is a real reference in C17.
        for (const auto& block : func.blocks) {
            if (used_labels.find(block.id) == used_labels.end())
                body += std::format("  if (0) goto bb_{};\n", block.id);
        }
        body += "aura_c_leave:;\n";
        body += "  aura_c_act->result = aura_c_result;\n";
        body += "  return aura_c_result;\n";
        body += "}\n\n";
        out += body;
        return true;
    }
    void emit_function(std::string& out, const aura::ir::IRModule& mod, std::string_view origin,
                       std::uint32_t index, AotCResult& result, std::uint32_t prelude_lines,
                       bool specialize_static = true, bool profile_active = false,
                       bool profile_hot = false) {
        const auto& func = mod.functions[index];
        const auto site_for = [&](std::uint32_t node) {
            const auto packed = (static_cast<std::uint64_t>(index) << 32u) | node;
            return locate(mod, packed, origin, prelude_lines);
        };
        const auto span = slot_span(func);
        if (span == 0 || span > 100000u) {
            refuse(result, site_for(0), "function", "local slot span is outside 1..100000");
            return;
        }
        if (!block_ids_unique(func)) {
            refuse(result, site_for(0), "function", "block ids are not unique");
            return;
        }
        if (!block_exists(func, func.entry_block) && !func.blocks.empty()) {
            refuse(result, site_for(0), "function", "entry block is missing");
            return;
        }
        // Issue #5569: prove the whole function first; the typed body is
        // buffered and only appended when every opcode/slot qualifies.
        // Issue #5570: a matching profile narrows this to its hot rows;
        // cold statically-proven functions stay generic.
        if (specialize_static && (!profile_active || profile_hot) &&
            try_emit_typed_function(out, func, index, profile_hot))
            return;
        out += std::format("/* function {} {} */\n", index, comment_text(func.name));
        out += std::format("static aura_v fn_{}(AuraCAct* aura_c_act) {{\n", index);
        out += "  aura_v* slot;\n";
        out += "  aura_v* args;\n";
        out += "  uint32_t argc;\n";
        out += "  aura_v aura_c_result;\n";
        out += "  uint32_t aura_c_i;\n";
        out += "#define aura_c_try_sp aura_c_act->try_sp\n";
        out += "#define aura_c_try_h aura_c_act->try_h\n";
        out += "#define aura_c_try_p aura_c_act->try_p\n";
        out += "#define aura_c_frame aura_c_act->frame\n";
        out += "  slot = aura_c_act->slots;\n";
        out += "  args = aura_c_pack;\n";
        out += "  argc = aura_c_act->argc;\n";
        out += "  (void)argc;\n  (void)args;\n";
        out += "  aura_c_result = AURA_V_VOID;\n";
        out += "  if (aura_c_act->pc != 0) goto aura_c_resume_dispatch;\n";
        out += "  if (!aura_c_act->marks_set) {\n";
        out += "    aura_c_act->sp_mark = aura_c_sp_top;\n";
        out += "    aura_c_act->sh_mark = aura_c_sh_top;\n";
        out += "    aura_c_act->sc_mark = aura_c_sc_top;\n";
        out += "    aura_c_act->marks_set = 1;\n";
        out += "  }\n";
        out += "  for (aura_c_i = 0; aura_c_i < ";
        out += std::format("{}u; ++aura_c_i) slot[aura_c_i] = AURA_V_VOID;\n", span);
        out += std::format("  aura_rt_frame_push(&aura_c_frame, slot, {}u);\n", span);
        out += "  aura_c_keep = (uint32_t)slot[0];\n";
        out += "  aura_c_keep = aura_c_try_h[0];\n";
        out += "  aura_c_keep = aura_c_try_p[0];\n";
        out += "  aura_c_keep = aura_c_try_sp;\n";
        if (!func.blocks.empty())
            out += std::format("  goto bb_{};\n", func.entry_block);
        else
            out += "  goto aura_c_leave;\n";
        const auto unboxed_cells = compute_unboxed_cells(func, span);
        std::vector<std::uint32_t> resume_ids;
        std::uint32_t resume_next = 0;
        for (std::size_t bi = 0; bi < func.blocks.size(); ++bi) {
            const auto& block = func.blocks[bi];
            out += std::format("bb_{}:;\n", block.id);
            for (std::size_t ii = 0; ii < block.instructions.size(); ++ii) {
                const auto& inst = block.instructions[ii];
                const auto ordinal = static_cast<std::uint32_t>(inst.opcode);
                const Site site = site_for(inst.source_ast_node_id);
                if (ordinal >= aura::ir::kIROpcodeCount) {
                    refuse(result, site, std::format("opcode-{}", ordinal),
                           "opcode is outside the 55-wide IROpcode enum");
                    continue;
                }
                bool tail = false;
                std::uint32_t resume_id = 0;
                if (inst.opcode == aura::ir::IROpcode::Call ||
                    inst.opcode == aura::ir::IROpcode::Apply) {
                    resume_id = ++resume_next;
                    resume_ids.push_back(resume_id);
                    const auto result_slot = inst.opcode == aura::ir::IROpcode::Apply
                                                 ? inst.operands[2]
                                                 : inst.operands[3];
                    tail = call_is_tail(func, static_cast<std::uint32_t>(bi), ii, result_slot);
                }
                out += emit_instruction(inst, site, mod, result, func, index, span, tail, resume_id,
                                        unboxed_cells);
            }
        }
        // A fall-through function never names the label. GCC -Wunused-label
        // only counts a goto, so every function references it.
        out += "  goto aura_c_leave;\n";
        out += "aura_c_resume_dispatch:\n";
        for (const auto resume_id : resume_ids) {
            out += std::format("  if (aura_c_act->pc == {}u) goto aura_c_resume_{};\n", resume_id,
                               resume_id);
        }
        out += "  goto aura_c_leave;\n";
        out += "aura_c_leave:\n";
        out += "  while (aura_c_try_sp > 0) {\n";
        out += "    aura_c_try_sp--;\n";
        out += "    aura_c_try_depth--;\n";
        out += "  }\n";
        out += "  aura_rt_frame_pop(&aura_c_frame);\n";
        out += "  if (aura_c_tail_on == 0) {\n";
        out += "    aura_c_sp_top = aura_c_act->sp_mark;\n";
        out += "    aura_c_sh_top = aura_c_act->sh_mark;\n";
        out += "    aura_c_sc_top = aura_c_act->sc_mark;\n";
        out += "  }\n";
        out += "  aura_c_act->result = aura_c_result;\n";
        out += "  return aura_c_result;\n";
        out += "#undef aura_c_try_sp\n";
        out += "#undef aura_c_try_h\n";
        out += "#undef aura_c_try_p\n";
        out += "#undef aura_c_frame\n";
        out += "}\n\n";
    }
    // Issue #5551: the coverage table is the only refusal basis. Exact
    // inventory rows win; prefix_rules cover a name the inventory has not
    // listed yet (llm: has no row).
    constexpr std::size_t kAotCRefusalCap = 32;
    constexpr int kAotCParentHops = 12;
    enum class CovKind { Native, Reject, Todo, Missing };
    struct CovHit {
        CovKind kind = CovKind::Missing;
        std::string detail;
        // Issue #5680: true when the hit came from a family prefix
        // (hash-, string-, workspace, ...) rather than an exact row.
        bool prefix = false;
    };
    struct CovPrefix {
        std::string prefix;
        CovHit hit;
    };
    struct CovTable {
        std::unordered_map<std::string, CovHit, aura::core::TransparentStringHash, std::equal_to<>>
            exact;
        std::vector<CovPrefix> prefixes;
    };
    class JsonCursor {
    public:
        explicit JsonCursor(std::string_view text)
            : text_(text) {}
        void skip() {
            while (pos_ < text_.size()) {
                const char ch = text_[pos_];
                if (ch != ' ' && ch != '\n' && ch != '\r' && ch != '\t')
                    break;
                ++pos_;
            }
        }
        [[nodiscard]] bool consume(char ch) {
            skip();
            if (pos_ < text_.size() && text_[pos_] == ch) {
                ++pos_;
                return true;
            }
            return false;
        }
        [[nodiscard]] bool starts_string() {
            skip();
            return pos_ < text_.size() && text_[pos_] == '"';
        }
        [[nodiscard]] bool parse_string(std::string& out) {
            skip();
            if (pos_ >= text_.size() || text_[pos_] != '"')
                return false;
            ++pos_;
            out.clear();
            while (pos_ < text_.size()) {
                const char ch = text_[pos_++];
                if (ch == '"')
                    return true;
                if (ch != '\\') {
                    out.push_back(ch);
                    continue;
                }
                if (pos_ >= text_.size())
                    return false;
                const char escaped = text_[pos_++];
                switch (escaped) {
                    case '"':
                    case '\\':
                    case '/':
                        out.push_back(escaped);
                        break;
                    case 'b':
                        out.push_back('\b');
                        break;
                    case 'f':
                        out.push_back('\f');
                        break;
                    case 'n':
                        out.push_back('\n');
                        break;
                    case 'r':
                        out.push_back('\r');
                        break;
                    case 't':
                        out.push_back('\t');
                        break;
                    case 'u':
                        if (!append_unicode(out))
                            return false;
                        break;
                    default:
                        return false;
                }
            }
            return false;
        }
        [[nodiscard]] bool skip_value() {
            skip();
            if (pos_ >= text_.size())
                return false;
            const char ch = text_[pos_];
            if (ch == '"') {
                std::string discarded;
                return parse_string(discarded);
            }
            if (ch == '{')
                return skip_group('{', '}');
            if (ch == '[')
                return skip_group('[', ']');
            if (ch == 't' || ch == 'f' || ch == 'n') {
                while (pos_ < text_.size() &&
                       (std::isalpha(static_cast<unsigned char>(text_[pos_])) != 0))
                    ++pos_;
                return true;
            }
            if (ch == '-' || (ch >= '0' && ch <= '9')) {
                ++pos_;
                while (pos_ < text_.size()) {
                    const char digit = text_[pos_];
                    if ((digit >= '0' && digit <= '9') || digit == '.' || digit == 'e' ||
                        digit == 'E' || digit == '+' || digit == '-') {
                        ++pos_;
                        continue;
                    }
                    break;
                }
                return true;
            }
            return false;
        }

    private:
        [[nodiscard]] bool append_unicode(std::string& out) {
            if (pos_ + 4 > text_.size())
                return false;
            unsigned code = 0;
            for (int nibble = 0; nibble < 4; ++nibble) {
                const char hex = text_[pos_++];
                code <<= 4u;
                if (hex >= '0' && hex <= '9')
                    code += static_cast<unsigned>(hex - '0');
                else if (hex >= 'a' && hex <= 'f')
                    code += static_cast<unsigned>(hex - 'a' + 10);
                else if (hex >= 'A' && hex <= 'F')
                    code += static_cast<unsigned>(hex - 'A' + 10);
                else
                    return false;
            }
            if (code < 0x80u) {
                out.push_back(static_cast<char>(code));
            } else if (code < 0x800u) {
                out.push_back(static_cast<char>(0xC0u | (code >> 6u)));
                out.push_back(static_cast<char>(0x80u | (code & 0x3Fu)));
            } else {
                out.push_back(static_cast<char>(0xE0u | (code >> 12u)));
                out.push_back(static_cast<char>(0x80u | ((code >> 6u) & 0x3Fu)));
                out.push_back(static_cast<char>(0x80u | (code & 0x3Fu)));
            }
            return true;
        }
        [[nodiscard]] bool skip_group(char open, char close) {
            if (pos_ >= text_.size() || text_[pos_] != open)
                return false;
            ++pos_;
            int depth = 1;
            while (pos_ < text_.size() && depth > 0) {
                const char ch = text_[pos_];
                if (ch == '"') {
                    std::string discarded;
                    if (!parse_string(discarded))
                        return false;
                    continue;
                }
                ++pos_;
                if (ch == open)
                    ++depth;
                else if (ch == close)
                    --depth;
            }
            return depth == 0;
        }
        std::string_view text_;
        std::size_t pos_ = 0;
    };
    [[nodiscard]] CovHit
    hit_from_fields(const std::unordered_map<std::string, std::string>& fields) {
        CovHit hit;
        const auto klass = fields.find("class");
        if (klass == fields.end())
            return hit;
        if (klass->second == "native") {
            hit.kind = CovKind::Native;
        } else if (klass->second == "reject-nontarget") {
            hit.kind = CovKind::Reject;
            if (const auto category = fields.find("category"); category != fields.end())
                hit.detail = category->second;
        } else if (klass->second == "todo") {
            hit.kind = CovKind::Todo;
        }
        return hit;
    }
    [[nodiscard]] std::optional<std::unordered_map<std::string, std::string>>
    parse_string_object(JsonCursor& cursor) {
        if (!cursor.consume('{'))
            return std::nullopt;
        std::unordered_map<std::string, std::string> fields;
        if (cursor.consume('}'))
            return fields;
        for (;;) {
            std::string key;
            if (!cursor.parse_string(key) || !cursor.consume(':'))
                return std::nullopt;
            if (cursor.starts_string()) {
                std::string value;
                if (!cursor.parse_string(value))
                    return std::nullopt;
                fields.emplace(std::move(key), std::move(value));
            } else if (!cursor.skip_value()) {
                return std::nullopt;
            }
            if (cursor.consume('}'))
                return fields;
            if (!cursor.consume(','))
                return std::nullopt;
        }
    }
    [[nodiscard]] bool parse_rule_array(JsonCursor& cursor, CovTable& table, bool prefixes) {
        if (!cursor.consume('['))
            return false;
        if (cursor.consume(']'))
            return true;
        for (;;) {
            auto fields = parse_string_object(cursor);
            if (!fields)
                return false;
            if (prefixes) {
                const auto prefix = fields->find("prefix");
                const auto hit = hit_from_fields(*fields);
                if (prefix != fields->end() && !prefix->second.empty() &&
                    hit.kind != CovKind::Missing) {
                    CovPrefix rule;
                    rule.prefix = prefix->second;
                    rule.hit = hit;
                    table.prefixes.push_back(std::move(rule));
                }
            } else {
                const auto name = fields->find("name");
                const auto hit = hit_from_fields(*fields);
                if (name != fields->end() && hit.kind != CovKind::Missing)
                    table.exact.emplace(name->second, hit);
            }
            if (cursor.consume(']'))
                return true;
            if (!cursor.consume(','))
                return false;
        }
    }
    [[nodiscard]] std::optional<CovTable> parse_coverage(std::string_view text) {
        JsonCursor cursor(text);
        if (!cursor.consume('{'))
            return std::nullopt;
        CovTable table;
        bool saw_entries = false;
        if (cursor.consume('}'))
            return std::nullopt;
        for (;;) {
            std::string key;
            if (!cursor.parse_string(key) || !cursor.consume(':'))
                return std::nullopt;
            if (key == "entries" || key == "prefix_rules") {
                if (!parse_rule_array(cursor, table, key == "prefix_rules"))
                    return std::nullopt;
                if (key == "entries")
                    saw_entries = true;
            } else if (!cursor.skip_value()) {
                return std::nullopt;
            }
            if (cursor.consume('}'))
                break;
            if (!cursor.consume(','))
                return std::nullopt;
        }
        if (!saw_entries || table.exact.empty())
            return std::nullopt;
        return table;
    }
    [[nodiscard]] std::optional<std::filesystem::path> coverage_table_path() {
        if (const char* override_path = std::getenv("AURA_AOT_C_COVERAGE");
            override_path != nullptr && override_path[0] != '\0')
            return std::filesystem::path(override_path);
        std::vector<std::filesystem::path> roots;
        std::error_code error;
        const auto exe = std::filesystem::read_symlink("/proc/self/exe", error);
        if (!error)
            roots.push_back(exe.parent_path());
        const auto cwd = std::filesystem::current_path(error);
        if (!error)
            roots.push_back(cwd);
        for (auto root : roots) {
            for (int hop = 0; hop < kAotCParentHops && !root.empty(); ++hop) {
                // Issue #5669: a release bundle ships the table under
                // lib/ (it has no docs/ tree). Check that first, then
                // keep the source-checkout path for developers.
                const auto bundled = root / "lib" / "aot-c-coverage.json";
                if (std::filesystem::is_regular_file(bundled, error) && !error)
                    return bundled;
                const auto candidate = root / "docs" / "generated" / "aot-c-coverage.json";
                if (std::filesystem::is_regular_file(candidate, error) && !error)
                    return candidate;
                const auto parent = root.parent_path();
                if (parent == root)
                    break;
                root = parent;
            }
        }
        return std::nullopt;
    }
    [[nodiscard]] std::optional<CovTable> load_coverage_table() {
        const auto path = coverage_table_path();
        if (!path)
            return std::nullopt;
        std::ifstream input(*path, std::ios::binary);
        if (!input)
            return std::nullopt;
        std::ostringstream buffer;
        buffer << input.rdbuf();
        if (!input && !input.eof())
            return std::nullopt;
        return parse_coverage(buffer.str());
    }
    [[nodiscard]] CovHit lookup_cov(const CovTable& table, std::string_view name) {
        if (const auto found = table.exact.find(name); found != table.exact.end())
            return found->second;
        for (const auto& rule : table.prefixes) {
            if (!rule.prefix.empty() && name.starts_with(rule.prefix)) {
                CovHit hit = rule.hit;
                hit.prefix = true;
                return hit;
            }
        }
        return {};
    }
    void note_refusal(AotCSupportResult& result, bool& saw_unbound, bool& saw_other,
                      const Site& site, bool unbound, std::string message) {
        if (unbound)
            saw_unbound = true;
        else
            saw_other = true;
        if (result.refusals().size() >= kAotCRefusalCap)
            return;
        AotCRefusal refusal;
        refusal.set_message(std::move(message));
        refusal.set_line(site.line());
        refusal.set_column(site.column() == 0 ? 1u : site.column());
        refusal.set_unbound(unbound);
        result.add(std::move(refusal));
    }
    // Operators are evaluator slots and are not inventory rows. apply is the
    // same: std/string's string-join calls it, and it is not a coverage name.
    // Issue #5719: std/ffi primitives implemented natively in lib/rt/ffi.c are
    // deferred std host prims (not in the core coverage JSON), so accept them.
    [[nodiscard]] bool aot_c_kernel_prim(std::string_view name) {
        return name == "+" || name == "-" || name == "*" || name == "/" || name == "<" ||
               name == ">" || name == "<=" || name == ">=" || name == "=" || name == "eq?" ||
               name == "not" || name == "and" || name == "or" || name == "apply" ||
               name == "c-load" || name == "c-func" || name == "c-alloc" || name == "c-free" ||
               name == "c-opaque" || name == "c-opaque?" || name == "c-opaque->int" ||
               name == "c-struct-size" || name == "c-struct-set!" || name == "c-struct-ref" ||
               name == "c-view" || name == "c-view?" || name == "c-view-length" ||
               name == "c-view-ref" || name == "c-view-set!" || name == "c-handle" ||
               name == "c-close!" || name == "c-handle-live?" || name == "c-handle-tag" ||
               name == "ext:load" || name == "ext:func" || name == "ext:registered?" ||
               name == "ac:build" || name == "ac:find-all" || name == "ac:pattern-count" ||
               name == "ac:release!" || name == "vec:f32-pack" || name == "vec:f64-pack" ||
               name == "vec:f32-matrix" || name == "vec:f64-matrix" || name == "vec:top-k" ||
               name == "vec:cosine" || name == "vec:l2" || name == "vec:release!" ||
               name == "vec:dot" || name == "vec:norm" || name == "vec:axpy" ||
               // Issue #5711: std/bytes, native in lib/rt/ffi.c.
               name == "make-bytes" || name == "bytes?" || name == "bytes-length" ||
               name == "bytes-ref" || name == "bytes-set!" || name == "bytes-slice" ||
               name == "bytes-append" || name == "bytes-copy!" || name == "bytes-compare" ||
               name == "bytes=?" || name == "bytes->list" || name == "string->bytes" ||
               name == "bytes->string";
    }
    void consider_name(AotCSupportResult& result, bool& saw_unbound, bool& saw_other,
                       const std::unordered_set<std::string, aura::core::TransparentStringHash,
                                                std::equal_to<>>& slots,
                       const std::unordered_set<std::string, aura::core::TransparentStringHash,
                                                std::equal_to<>>& user_defines,
                       const CovTable& table, const Site& site, std::string_view name,
                       bool has_slot) {
        if (name.empty() || aot_c_kernel_prim(name))
            return;
        const auto hit = lookup_cov(table, name);
        if (hit.kind == CovKind::Native)
            return;
        // Issue #5680: a family prefix only covers primitives. A top-level
        // user define named hash-rows / string-rows / workspace-name is a
        // binding, not an unimplemented primitive; only an actual primitive
        // name (has_slot) may be refused through the prefix rule. An
        // undefined name in call position still hits the rule below.
        if (hit.prefix && !has_slot && user_defines.contains(name))
            return;
        if (hit.kind == CovKind::Reject) {
            note_refusal(result, saw_unbound, saw_other, site, false,
                         std::format("cannot emit C: {} (reject-nontarget: {})", name, hit.detail));
            return;
        }
        if (hit.kind == CovKind::Todo || has_slot) {
            note_refusal(result, saw_unbound, saw_other, site, false,
                         std::format("cannot emit C: {} (no native implementation)", name));
            return;
        }
        note_refusal(result, saw_unbound, saw_other, site, true, std::string(name));
    }
    struct SlotFact {
        enum class Kind { None, Prim, Text, Top, Cell, Closure };
        Kind kind = Kind::None;
        std::string name;
        bool defined_user = false;
        bool reported = false;
        Site lookup;
        bool lookup_user = false;
        std::uint32_t cell_id = 0;
        std::uint32_t func_id = 0;
    };
    void remember_slot(std::vector<SlotFact>& slots, std::uint32_t slot, SlotFact fact) {
        if (slot >= slots.size())
            slots.resize(static_cast<std::size_t>(slot) + 1);
        slots[slot] = std::move(fact);
    }
    [[nodiscard]] std::string_view ir_prim_name(std::uint32_t prim) {
        const auto names = std::span{aura::ir::kPrimNames};
        if (prim >= names.size())
            return {};
        return names[prim];
    }
    [[nodiscard]] const SlotFact* fact_at(const std::vector<SlotFact>& facts, std::uint32_t slot) {
        if (slot >= facts.size())
            return nullptr;
        return &facts[slot];
    }
    void mark_top_reported(std::vector<SlotFact>& facts, std::string_view name) {
        for (auto& fact : facts) {
            if (fact.kind == SlotFact::Kind::Top && fact.name == name)
                fact.reported = true;
        }
    }
    [[nodiscard]] std::string_view
    var_name_at(const std::unordered_map<std::uint32_t, std::string>* names, std::uint32_t node) {
        if (names == nullptr || node == 0)
            return {};
        const auto found = names->find(node);
        if (found == names->end())
            return {};
        return found->second;
    }
    // A coverage hit or an evaluator slot is a name the walk may refuse.
    // A user variable (make-hash's `h`, a std function name) is neither.
    // A done-batch prefix still classifies `char-upper-case?` and `hash-set`
    // as todo. Those are module functions, so the caller looks them up in
    // the module before treating the prefix as a missing primitive.
    [[nodiscard]] bool
    named_in_support(const CovTable& table,
                     const std::unordered_set<std::string, aura::core::TransparentStringHash,
                                              std::equal_to<>>& known,
                     std::string_view name) {
        if (name.empty())
            return false;
        if (lookup_cov(table, name).kind != CovKind::Missing)
            return true;
        return known.contains(name);
    }
    // Defines keep their names. Sentinels are not callable std functions.
    [[nodiscard]] std::unordered_map<std::string, std::uint32_t, aura::core::TransparentStringHash,
                                     std::equal_to<>>
    user_functions(const aura::ir::IRModule& mod) {
        std::unordered_map<std::string, std::uint32_t, aura::core::TransparentStringHash,
                           std::equal_to<>>
            found;
        for (std::uint32_t index = 0; index < mod.functions.size(); ++index) {
            const auto& name = mod.functions[index].name;
            if (name.empty() || name == "__top__" || name == "__lambda__" ||
                name == "__self_placeholder__")
                continue;
            found[name] = index;
        }
        return found;
    }
    // True when `name` is a module function. `blocker` is the first
    // non-native primitive in that function, or empty when the body is
    // only native primitives and other calls.
    [[nodiscard]] bool module_function(
        const std::unordered_map<std::string, std::uint32_t, aura::core::TransparentStringHash,
                                 std::equal_to<>>& user_funcs,
        const std::vector<std::string>& blockers, std::string_view name, std::string& blocker) {
        blocker.clear();
        if (name.empty())
            return false;
        const auto found = user_funcs.find(name);
        if (found == user_funcs.end())
            return false;
        if (found->second < blockers.size())
            blocker = blockers[found->second];
        return true;
    }
    // First non-native primitive used by this function's own instructions.
    // A user call of that closure is refused at the call. make-hash's body
    // is only `hash`, which is native, so it stays allowed.
    [[nodiscard]] std::string blocked_prim_in(const std::vector<std::string>& prim_names,
                                              const CovTable& table,
                                              const aura::ir::IRFunction& func) {
        for (const auto& block : func.blocks) {
            for (const auto& inst : block.instructions) {
                const auto* ops = inst.operands.data();
                std::string_view name;
                if (inst.opcode == aura::ir::IROpcode::Primitive) {
                    if (ops[1] < prim_names.size())
                        name = prim_names[ops[1]];
                    if (name.empty() || name == "top-ref")
                        continue;
                } else if (inst.opcode == aura::ir::IROpcode::PrimCall) {
                    name = ir_prim_name(ops[0]);
                    if (name.empty())
                        continue;
                } else {
                    continue;
                }
                if (aot_c_kernel_prim(name))
                    continue;
                if (lookup_cov(table, name).kind != CovKind::Native)
                    return std::string(name);
            }
        }
        return {};
    }
    void walk_function(
        AotCSupportResult& result, bool& saw_unbound, bool& saw_other,
        const std::vector<std::string>& prim_names,
        const std::unordered_set<std::string, aura::core::TransparentStringHash, std::equal_to<>>&
            known,
        const std::unordered_set<std::string, aura::core::TransparentStringHash, std::equal_to<>>&
            user_defines,
        const CovTable& table, const std::vector<std::string>& blockers,
        const std::unordered_map<std::string, std::uint32_t, aura::core::TransparentStringHash,
                                 std::equal_to<>>& user_funcs,
        const std::unordered_map<std::uint32_t, std::string>* var_names,
        const aura::ir::IRModule& mod, std::uint32_t func_index, std::string_view origin,
        std::uint32_t prelude_lines) {
        const auto& func = mod.functions[func_index];
        std::vector<SlotFact> facts;
        std::unordered_map<std::uint32_t, SlotFact> cell_values;
        for (const auto& block : func.blocks) {
            for (const auto& inst : block.instructions) {
                const auto where =
                    user_site(mod, func_index, inst.source_ast_node_id, origin, prelude_lines);
                const auto* ops = inst.operands.data();
                switch (inst.opcode) {
                    case aura::ir::IROpcode::ConstString: {
                        if (ops[1] >= mod.string_pool.size())
                            break;
                        SlotFact fact;
                        fact.kind = SlotFact::Kind::Text;
                        fact.name = mod.string_pool[ops[1]];
                        remember_slot(facts, ops[0], std::move(fact));
                        break;
                    }
                    case aura::ir::IROpcode::Local: {
                        if (ops[1] < facts.size())
                            remember_slot(facts, ops[0], facts[ops[1]]);
                        break;
                    }
                    case aura::ir::IROpcode::NewCell: {
                        SlotFact fact;
                        fact.kind = SlotFact::Kind::Cell;
                        fact.cell_id = ops[0];
                        remember_slot(facts, ops[0], std::move(fact));
                        break;
                    }
                    case aura::ir::IROpcode::MakeClosure: {
                        SlotFact fact;
                        fact.kind = SlotFact::Kind::Closure;
                        fact.func_id = ops[1];
                        fact.defined_user = where.user;
                        remember_slot(facts, ops[0], std::move(fact));
                        break;
                    }
                    case aura::ir::IROpcode::CellSet: {
                        const auto* cell = fact_at(facts, ops[0]);
                        if (cell == nullptr || cell->kind != SlotFact::Kind::Cell)
                            break;
                        SlotFact stored;
                        if (const auto* value = fact_at(facts, ops[1]); value != nullptr)
                            stored = *value;
                        cell_values[cell->cell_id] = std::move(stored);
                        break;
                    }
                    case aura::ir::IROpcode::CellGet: {
                        const auto* cell = fact_at(facts, ops[1]);
                        SlotFact loaded;
                        if (cell != nullptr && cell->kind == SlotFact::Kind::Cell) {
                            if (const auto found = cell_values.find(cell->cell_id);
                                found != cell_values.end())
                                loaded = found->second;
                        }
                        const bool tracked = loaded.kind == SlotFact::Kind::Prim ||
                                             loaded.kind == SlotFact::Kind::Closure;
                        // A captured std function arrives as an Arg, which this
                        // walk does not track. The cell's variable is the define
                        // name. Stamp that closure so the call checks the body
                        // instead of the batch prefix (`char`, `hash`, ...).
                        if (where.user && !tracked) {
                            const auto name = var_name_at(var_names, inst.source_ast_node_id);
                            const auto found =
                                name.empty() ? user_funcs.end() : user_funcs.find(name);
                            if (found != user_funcs.end()) {
                                loaded.kind = SlotFact::Kind::Closure;
                                loaded.func_id = found->second;
                                loaded.defined_user = false;
                                loaded.name = std::string(name);
                            } else if (named_in_support(table, known, name)) {
                                consider_name(result, saw_unbound, saw_other, known, user_defines,
                                              table, where.site, name, known.contains(name));
                            }
                        }
                        remember_slot(facts, ops[0], loaded);
                        break;
                    }
                    case aura::ir::IROpcode::Primitive: {
                        std::string name;
                        if (ops[1] < prim_names.size())
                            name = prim_names[ops[1]];
                        SlotFact fact;
                        fact.kind = SlotFact::Kind::Prim;
                        fact.name = name;
                        fact.defined_user = where.user;
                        remember_slot(facts, ops[0], fact);
                        if (where.user && !name.empty() && name != "top-ref")
                            consider_name(result, saw_unbound, saw_other, known, user_defines,
                                          table, where.site, name, true);
                        break;
                    }
                    case aura::ir::IROpcode::PrimCall: {
                        if (!where.user)
                            break;
                        const auto pname = ir_prim_name(ops[0]);
                        if (pname.empty())
                            break;
                        consider_name(result, saw_unbound, saw_other, known, user_defines, table,
                                      where.site, pname, known.contains(pname));
                        break;
                    }
                    case aura::ir::IROpcode::Call: {
                        const auto* callee = fact_at(facts, ops[0]);
                        if (callee != nullptr && callee->kind == SlotFact::Kind::Prim &&
                            callee->name == "top-ref" && ops[2] >= 1) {
                            SlotFact produced;
                            produced.kind = SlotFact::Kind::Top;
                            if (const auto* argument = fact_at(facts, ops[1]);
                                argument != nullptr && argument->kind == SlotFact::Kind::Text)
                                produced.name = argument->name;
                            produced.lookup = where.site;
                            produced.lookup_user = where.user;
                            remember_slot(facts, ops[3], std::move(produced));
                            break;
                        }
                        if (callee != nullptr && callee->kind == SlotFact::Kind::Top &&
                            where.user && !callee->name.empty()) {
                            std::string blocker;
                            if (module_function(user_funcs, blockers, callee->name, blocker)) {
                                if (!blocker.empty())
                                    consider_name(result, saw_unbound, saw_other, known,
                                                  user_defines, table, where.site, blocker, true);
                            } else {
                                consider_name(result, saw_unbound, saw_other, known, user_defines,
                                              table, where.site, callee->name,
                                              known.contains(callee->name));
                            }
                            mark_top_reported(facts, callee->name);
                        } else if (callee != nullptr && callee->kind == SlotFact::Kind::Prim &&
                                   where.user && !callee->defined_user && !callee->name.empty() &&
                                   callee->name != "top-ref") {
                            consider_name(result, saw_unbound, saw_other, known, user_defines,
                                          table, where.site, callee->name, true);
                        } else if (callee != nullptr && callee->kind == SlotFact::Kind::Closure &&
                                   where.user && !callee->defined_user &&
                                   callee->func_id < blockers.size() &&
                                   !blockers[callee->func_id].empty()) {
                            consider_name(result, saw_unbound, saw_other, known, user_defines,
                                          table, where.site, blockers[callee->func_id], true);
                        }
                        break;
                    }
                    default:
                        break;
                }
            }
        }
        for (const auto& fact : facts) {
            if (fact.kind != SlotFact::Kind::Top || !fact.lookup_user || fact.reported ||
                fact.name.empty())
                continue;
            std::string blocker;
            if (module_function(user_funcs, blockers, fact.name, blocker)) {
                if (!blocker.empty())
                    consider_name(result, saw_unbound, saw_other, known, user_defines, table,
                                  fact.lookup, blocker, true);
                continue;
            }
            consider_name(result, saw_unbound, saw_other, known, user_defines, table, fact.lookup,
                          fact.name, known.contains(fact.name));
        }
    }
    void collect_aot_c_support(const AotCRequest& request, AotCSupportResult& result) {
        if (request.module() == nullptr)
            return;
        const auto table = load_coverage_table();
        if (!table) {
            AotCRefusal refusal;
            refusal.set_message("cannot emit C: coverage table not found (looked for "
                                "lib/aot-c-coverage.json and docs/generated/aot-c-coverage.json; "
                                "set AURA_AOT_C_COVERAGE=<path>)");
            result.add(std::move(refusal));
            result.set_exit_code(1);
            return;
        }
        const std::unordered_set<std::string, aura::core::TransparentStringHash, std::equal_to<>>
            known(request.prim_names().begin(), request.prim_names().end());
        const std::unordered_set<std::string, aura::core::TransparentStringHash, std::equal_to<>>
            no_user_defines;
        const auto& user_defines =
            request.defined_names() != nullptr ? *request.defined_names() : no_user_defines;
        bool saw_unbound = false;
        bool saw_other = false;
        const auto& mod = *request.module();
        std::vector<std::string> blockers(mod.functions.size());
        for (std::uint32_t index = 0; index < mod.functions.size(); ++index)
            blockers[index] = blocked_prim_in(request.prim_names(), *table, mod.functions[index]);
        const auto user_funcs = user_functions(mod);
        for (std::uint32_t index = 0; index < mod.functions.size(); ++index) {
            walk_function(result, saw_unbound, saw_other, request.prim_names(), known, user_defines,
                          *table, blockers, user_funcs, request.var_names(), mod, index,
                          request.origin(), request.prelude_lines());
        }
        if (saw_unbound)
            result.set_exit_code(4);
        else if (saw_other)
            result.set_exit_code(1);
    }
} // namespace
export [[nodiscard]] AotCResult emit_aot_c(const AotCRequest& request) {
    AotCResult result;
    if (request.module() == nullptr || request.module()->functions.empty()) {
        Site site;
        site.set_path(std::string(request.origin()));
        refuse(result, site, "module", "no IR function to emit");
        return result;
    }
    const auto& mod = *request.module();
    std::string body;
    body.reserve(::aura::scale::kFourK + mod.functions.size() * ::aura::scale::kTwoHundredFiftySix);
    body += "/* Generated by aura --emit-c. ISO C17. */\n";
    body += kPreamble;
    body += "static const char* aura_c_lits[] = {\n";
    if (mod.string_pool.empty()) {
        body += "  \"\"\n";
    } else {
        for (const auto& text : mod.string_pool) {
            body += "  \"";
            body += c_escape(text);
            body += "\",\n";
        }
    }
    body += "};\n";
    body += std::format(
        "static const uint32_t aura_c_lit_n = {}u;\n"
        "static const char* aura_c_lit_lookup(uint64_t idx) {{\n"
        "  if (idx < aura_c_lit_n) return aura_c_lits[idx];\n"
        "  return 0;\n}}\n"
        "static uint32_t aura_c_lit_count(void) {{ return aura_c_lit_n; }}\n",
        mod.string_pool.empty() ? 0u : static_cast<std::uint32_t>(mod.string_pool.size()));
    body += "static const char* aura_c_prim_names[] = {\n";
    if (request.prim_names().empty()) {
        body += "  \"\"\n";
    } else {
        for (const auto& name : request.prim_names()) {
            body += "  \"";
            body += c_escape(name);
            body += "\",\n";
        }
    }
    body += "};\n";
    body += std::format("static const uint32_t aura_c_prim_n = {}u;\n"
                        "static uint32_t aura_c_prim_count(void) {{ return aura_c_prim_n; }}\n"
                        "static const char* aura_c_prim_at(uint32_t idx) {{\n"
                        "  if (idx >= aura_c_prim_n || aura_c_prim_names[idx] == 0) return 0;\n"
                        "  return aura_c_prim_names[idx];\n}}\n\n",
                        static_cast<std::uint32_t>(request.prim_names().size()));
    // Issue #5891: one tag per prim_names row. A tagged primitive is
    // dispatched inline; everything else still takes aura_c_prim_name.
    body += "enum { AURA_C_PT_NONE = 0, AURA_C_PT_ABS = 1 };\n";
    body += "static const uint8_t aura_c_prim_tag[] = {";
    if (request.prim_names().empty()) {
        body += "AURA_C_PT_NONE";
    } else {
        bool first = true;
        for (const auto& name : request.prim_names()) {
            body += std::format("{}{}u", first ? "" : ", ", static_cast<unsigned>(prim_tag(name)));
            first = false;
        }
    }
    body += "};\n";
    body += R"AOTP(static aura_v aura_c_prim_apply_tag(uint8_t tag, const char* name, aura_v* base,
                                         uint32_t argc) {
    if (tag == AURA_C_PT_ABS && argc == 1u && base != 0 && AURA_C_IS_FIXNUM(base[0])) {
        const long long val = aura_c_unbox_i64(base[0]);
        return aura_c_box_i64(val == AURA_FIXNUM_MIN ? AURA_FIXNUM_MAX : (val < 0 ? -val : val));
    }
    return aura_c_prim_name(name, base, argc);
}
static aura_v aura_c_prim_apply_idx(uint32_t idx, aura_v* base, uint32_t argc) {
    if (idx >= aura_c_prim_count())
        return AURA_V_VOID;
    return aura_c_prim_apply_tag(aura_c_prim_tag[idx], aura_c_prim_at(idx), base, argc);
}
)AOTP";
    for (std::uint32_t index = 0; index < mod.functions.size(); ++index)
        body += std::format("static aura_v fn_{}(AuraCAct* aura_c_act);\n", index);
    body += "\nstatic const uint8_t aura_c_fn_var[] = {";
    for (std::uint32_t index = 0; index < mod.functions.size(); ++index)
        body += std::format("{}{}", index == 0 ? "" : ", ", mod.functions[index].variadic ? 1 : 0);
    body += "};\nstatic const uint32_t aura_c_fn_arity[] = {";
    for (std::uint32_t index = 0; index < mod.functions.size(); ++index)
        body += std::format("{}{}", index == 0 ? "" : ", ", mod.functions[index].arg_count);
    body += "};\nstatic const uint32_t aura_c_fn_span[] = {";
    for (std::uint32_t index = 0; index < mod.functions.size(); ++index)
        body += std::format("{}{}", index == 0 ? "" : ", ", slot_span(mod.functions[index]));
    body += "};\nstatic const uint32_t aura_c_fn_n = ";
    body += std::format("{}u;\n\n", static_cast<std::uint32_t>(mod.functions.size()));
    body += "static int aura_c_arm_tail(aura_v callee, aura_v* user, uint32_t user_n, uint32_t "
            "self_id,\n";
    body += "                           uint32_t self_env, int variadic, uint32_t try_sp,\n";
    body += "                           uint32_t* out_argc) {\n";
    body += "  uint32_t func = 0;\n  uint32_t env_n = 0;\n  uint32_t i;\n  int64_t* env = 0;\n";
    body += "  if (try_sp != 0 || aura_c_depth_hit || out_argc == 0) return 0;\n";
    body += "  if (!AURA_C_IS_REF(callee) || (AURA_C_REF_TYPE(callee) != AURA_C_TY_CLOSURE && "
            "AURA_C_REF_TYPE(callee) != AURA_C_TY_SCLOSURE))\n";
    body += "    return 0;\n";
    body += "  if (aura_c_closure_open(callee, &func, &env, &env_n) != 0) return 0;\n";
    body += "  if (func >= aura_c_fn_n || user_n > 64u || env_n > 64u) return 0;\n";
    body += "  if (user_n > 0 && user == 0) return 0;\n";
    body += "  if (variadic == 0 && func == self_id && env_n == self_env &&\n";
    body += "      env_n + user_n <= 64u && (env_n == 0 || env != 0)) {\n";
    body += "    for (i = 0; i < env_n; ++i) aura_c_tail_buf[i] = env[i];\n";
    body += "    for (i = 0; i < user_n; ++i) aura_c_tail_buf[env_n + i] = user[i];\n";
    body += "    *out_argc = env_n + user_n;\n";
    body += "    return 1;\n";
    body += "  }\n";
    body += "  for (i = 0; i < user_n; ++i) aura_c_tail_buf[i] = user[i];\n";
    body += "  aura_c_tail_func = func;\n  aura_c_tail_env_n = env_n;\n";
    body += "  aura_c_tail_env = env;\n  aura_c_tail_argc = user_n;\n";
    body += "  aura_c_tail_on = 1;\n  return 2;\n}\n\n";
    body +=
        R"DRV(static int aura_c_bind(AuraCAct* act, uint32_t func, aura_v* user, uint32_t user_n,
                       aura_v* env, uint32_t env_n) {
    uint32_t count = 0;
    uint32_t idx;
    uint32_t named;
    uint32_t span;
    if (act == 0 || func >= aura_c_fn_n)
        return 0;
    span = aura_c_fn_span[func];
    if (span == 0u)
        span = 1u;
    if (aura_c_act_fit(act, span) == 0)
        return 0;
    for (idx = 0; idx < 65u; ++idx)
        aura_c_pack[idx] = AURA_V_VOID;
    if (env != 0) {
        for (idx = 0; idx < env_n && count < 64u; ++idx)
            aura_c_pack[count++] = env[idx];
    }
    if (user == 0)
        user_n = 0u;
    if (aura_c_fn_var[func]) {
        named = aura_c_fn_arity[func] == 0u ? 0u : aura_c_fn_arity[func] - 1u;
        for (idx = 0; idx < named && idx < user_n && count < 64u; ++idx)
            aura_c_pack[count++] = user[idx];
        idx = user_n;
        while (idx > named) {
            idx--;
            aura_c_pack[64] = aura_c_cons(user[idx], aura_c_pack[64]);
        }
        if (count < 64u)
            aura_c_pack[count++] = aura_c_pack[64];
    } else {
        for (idx = 0; idx < user_n && count < 64u; ++idx)
            aura_c_pack[count++] = user[idx];
    }
    act->func = func;
    act->pc = 0;
    act->susp = 0;
    act->try_sp = 0;
    act->argc = count;
    act->result = AURA_V_VOID;
    return 1;
}
static aura_v aura_c_drive(uint32_t func, aura_v* user, uint32_t user_n, aura_v* env,
                           uint32_t env_n) {
    AuraCAct* cur;
    AuraCAct* child;
    AuraCAct* parent;
    aura_v ret;
    aura_v* hop_user;
    aura_v* hop_env;
    uint32_t hop;
    uint32_t hop_user_n;
    uint32_t hop_env_n;
    uint32_t cfunc;
    uint32_t cenv_n;
    int64_t* cenv;
    unsigned long long pidx;
    if (aura_c_depth_hit)
        return AURA_V_VOID;
    if (func >= aura_c_fn_n)
        return aura_c_make_error(AURA_V_VOID);
    if (aura_c_fn_var[func]) {
        uint32_t named = aura_c_fn_arity[func] == 0u ? 0u : aura_c_fn_arity[func] - 1u;
        if (user_n < named)
            return aura_c_type_error("arity mismatch");
    } else if (user_n != aura_c_fn_arity[func]) {
        return aura_c_type_error("arity mismatch");
    }
    /* Same cap as the IR interpreter default (kIrDefaultMaxCallDepth). */
    if (aura_c_depth >= 1048576u) {
        aura_c_depth_fail();
        return AURA_V_VOID;
    }
    cur = aura_c_act_alloc();
    if (cur == 0)
        return aura_c_make_error(AURA_V_VOID);
    if (aura_c_bind(cur, func, user, user_n, env, env_n) == 0) {
        aura_c_act_free(cur);
        return aura_c_make_error(AURA_V_VOID);
    }
    aura_c_depth++;
    while (cur != 0) {
        ret = AURA_V_VOID;
        aura_c_tail_on = 0;
        switch (cur->func) {
)DRV";
    for (std::uint32_t index = 0; index < mod.functions.size(); ++index)
        body += std::format("            case {}: ret = fn_{}(cur); break;\n", index, index);
    body += R"DRV(            default: ret = aura_c_make_error(AURA_V_VOID); break;
        }
        if (cur->susp == 1) {
            cur->susp = 0;
            if (aura_c_depth_hit != 0 || aura_c_depth >= 1048576u) {
                aura_c_depth_fail();
                aura_c_ret = AURA_V_VOID;
                continue;
            }
            if (AURA_C_IS_REF(cur->req_callee) &&
                AURA_C_REF_TYPE(cur->req_callee) == AURA_C_TY_PRIM) {
                pidx = AURA_C_REF_IDX(cur->req_callee);
                if (pidx < aura_c_prim_count() && cur->slots != 0 && cur->req_base < cur->span &&
                    cur->req_argc <= cur->span - cur->req_base)
                    aura_c_ret = aura_c_prim_apply_idx((uint32_t)pidx,
                                                       &cur->slots[cur->req_base],
                                                       cur->req_argc);
                else
                    aura_c_ret = AURA_V_VOID;
                continue;
            }
            if (AURA_C_IS_REF(cur->req_callee) &&
                AURA_C_REF_TYPE(cur->req_callee) == AURA_C_TY_FFI_FN) {
                if (cur->slots != 0 && cur->req_base < cur->span &&
                    cur->req_argc <= cur->span - cur->req_base)
                    aura_c_ret = aura_rt_ffi_call(cur->req_callee, &cur->slots[cur->req_base],
                                                  cur->req_argc);
                else
                    aura_c_ret = aura_rt_ffi_call(cur->req_callee, 0, 0);
                continue;
            }
            if (AURA_C_IS_REF(cur->req_callee) &&
                (AURA_C_REF_TYPE(cur->req_callee) == AURA_C_TY_CLOSURE ||
                 AURA_C_REF_TYPE(cur->req_callee) == AURA_C_TY_SCLOSURE)) {
                cfunc = 0;
                cenv_n = 0;
                cenv = 0;
                if (aura_c_closure_open(cur->req_callee, &cfunc, &cenv, &cenv_n) != 0) {
                    aura_c_ret = aura_c_make_error(cur->req_callee);
                    continue;
                }
                if (cfunc >= aura_c_fn_n) {
                    aura_c_ret = aura_c_make_error(AURA_V_VOID);
                    continue;
                }
                child = aura_c_act_alloc();
                if (child == 0) {
                    aura_c_ret = aura_c_make_error(AURA_V_VOID);
                    continue;
                }
                hop_user = 0;
                hop_user_n = cur->req_argc;
                if (cur->slots != 0 && cur->req_base < cur->span &&
                    hop_user_n <= cur->span - cur->req_base)
                    hop_user = &cur->slots[cur->req_base];
                else
                    hop_user_n = 0u;
                if (aura_c_bind(child, cfunc, hop_user, hop_user_n, (aura_v*)cenv, cenv_n) == 0) {
                    aura_c_act_free(child);
                    aura_c_ret = aura_c_make_error(AURA_V_VOID);
                    continue;
                }
                child->parent = cur;
                aura_c_depth++;
                cur = child;
                continue;
            }
            aura_c_ret = aura_c_make_error(cur->req_callee);
            continue;
        }
        if (aura_c_tail_on) {
            hop = aura_c_tail_func;
            hop_user_n = aura_c_tail_argc;
            hop_env_n = aura_c_tail_env_n;
            hop_user = aura_c_tail_buf;
            hop_env = (aura_v*)aura_c_tail_env;
            aura_c_tail_on = 0;
            if (hop >= aura_c_fn_n ||
                (aura_c_fn_var[hop]
                     ? hop_user_n < (aura_c_fn_arity[hop] == 0u ? 0u : aura_c_fn_arity[hop] - 1u)
                     : hop_user_n != aura_c_fn_arity[hop])) {
                ret = aura_c_type_error("arity mismatch");
            } else if (aura_c_depth_hit == 0 &&
                       aura_c_bind(cur, hop, hop_user, hop_user_n, hop_env, hop_env_n) != 0) {
                continue;
            } else {
                ret = aura_c_make_error(AURA_V_VOID);
            }
        }
        if (cur->marks_set) {
            aura_c_sp_top = cur->sp_mark;
            aura_c_sh_top = cur->sh_mark;
            aura_c_sc_top = cur->sc_mark;
        }
        parent = cur->parent;
        aura_c_act_free(cur);
        if (aura_c_depth > 0u)
            aura_c_depth--;
        if (parent == 0)
            return ret;
        aura_c_ret = ret;
        cur = parent;
    }
    return AURA_V_VOID;
}
)DRV";
    for (std::uint32_t index = 0; index < mod.functions.size(); ++index) {
        const bool profile_active = request.profile_active();
        const bool profile_hot = profile_active && request.profile_hot(mod.functions[index].name);
        emit_function(body, mod, request.origin(), index, result, request.prelude_lines(),
                      request.specialize_static(), profile_active, profile_hot);
    }
    body += R"HOST(
static const char* aura_c_host_bytes(int64_t val, size_t* len) { return aura_c_bytes_n(val, len); }
static int64_t aura_c_host_string(const char* text, size_t len) {
    aura_v made;
    made = aura_c_intern_n(text, len, 0);
    if (made == 0)
        return aura_c_type_error("string pool exhausted");
    return made;
}
static int64_t aura_c_host_string_mut(const char* text, size_t len) {
    uint32_t slot;
    if (text == 0)
        text = "";
    if (len > 160u || aura_c_mut_n >= 64u)
        return aura_c_type_error("string: too long");
    slot = aura_c_mut_n++;
    if (len > 0)
        memcpy(aura_c_mut_store[slot], text, len);
    if (len < 160u)
        aura_c_mut_store[slot][len] = 0;
    aura_c_mut_len[slot] = (uint32_t)len;
    return AURA_C_MAKE_STRING(aura_c_lit_count() + AURA_C_DYN_LIMIT + slot);
}
static int aura_c_host_store(int64_t val, const char* text, size_t len) {
    unsigned long long idx;
    uint32_t slot;
    if (!AURA_C_IS_STRING(val) || text == 0 || len >= 160u)
        return -1;
    idx = AURA_C_PAYLOAD(val);
    if (idx < aura_c_lit_count()) {
        for (slot = 0; slot < aura_c_lit_shadow_n; ++slot) {
            if (aura_c_lit_shadow_idx[slot] == (uint32_t)idx)
                break;
        }
        if (slot == aura_c_lit_shadow_n) {
            if (aura_c_lit_shadow_n >= 32u)
                return -1;
            aura_c_lit_shadow_idx[slot] = (uint32_t)idx;
            aura_c_lit_shadow_n++;
        }
        if (len > 0)
            memcpy(aura_c_lit_shadow_buf[slot], text, len);
        if (len < 160u)
            aura_c_lit_shadow_buf[slot][len] = 0;
        aura_c_lit_shadow_len[slot] = (uint32_t)len;
        return 0;
    }
    idx -= aura_c_lit_count();
    if (idx < AURA_C_DYN_LIMIT) {
        char* grown;
        if (idx >= aura_c_dyn_n)
            return -1;
        grown = (char*)realloc(aura_c_dyn[idx].bytes, len + 1u);
        if (grown == 0)
            return -1;
        if (len > 0)
            memcpy(grown, text, len);
        grown[len] = 0;
        aura_c_dyn[idx].bytes = grown;
        aura_c_dyn[idx].len = (uint32_t)len;
        return 0;
    }
    idx -= AURA_C_DYN_LIMIT;
    if (idx >= aura_c_mut_n)
        return -1;
    if (len > 0)
        memcpy(aura_c_mut_store[idx], text, len);
    if (len < 160u)
        aura_c_mut_store[idx][len] = 0;
    aura_c_mut_len[idx] = (uint32_t)len;
    return 0;
}
static int64_t aura_c_host_type_error(const char* msg) { return aura_c_type_error(msg); }
static int64_t aura_c_host_bare_error(void) { return aura_c_make_error(AURA_V_VOID); }
static int aura_c_host_is_error(int64_t val) { return aura_c_is_error(val); }
static int aura_c_host_is_proc(int64_t val) {
    unsigned ty;
    if (!AURA_C_IS_REF(val))
        return 0;
    ty = AURA_C_REF_TYPE(val);
    return ty == AURA_C_TY_CLOSURE || ty == AURA_C_TY_SCLOSURE || ty == AURA_C_TY_PRIM ||
           ty == AURA_C_TY_CELL || ty == AURA_C_TY_FFI_FN;
}
static int64_t aura_c_host_call(int64_t callee, int64_t* args, uint32_t argc) {
    unsigned long long idx;
    uint32_t func;
    uint32_t env_n;
    int64_t* env;
    int64_t inner;
    if (AURA_C_IS_REF(callee) && AURA_C_REF_TYPE(callee) == AURA_C_TY_PRIM) {
        idx = AURA_C_REF_IDX(callee);
        if (idx < aura_c_prim_count())
            return aura_c_prim_apply_idx((uint32_t)idx, args, argc);
        return AURA_V_VOID;
    }
    if (AURA_C_IS_REF(callee) && AURA_C_REF_TYPE(callee) == AURA_C_TY_FFI_FN)
        return aura_rt_ffi_call(callee, args, argc);
    if (AURA_C_IS_REF(callee) &&
        (AURA_C_REF_TYPE(callee) == AURA_C_TY_CLOSURE ||
         AURA_C_REF_TYPE(callee) == AURA_C_TY_SCLOSURE)) {
        func = 0;
        env_n = 0;
        env = 0;
        if (aura_c_closure_open(callee, &func, &env, &env_n) != 0)
            return aura_c_make_error(callee);
        return aura_c_drive(func, args, argc, (aura_v*)env, env_n);
    }
    if (AURA_C_IS_REF(callee) && AURA_C_REF_TYPE(callee) == AURA_C_TY_CELL) {
        inner = AURA_V_VOID;
        if (aura_rt_cell_get(callee, &inner) != 0)
            return aura_c_make_error(callee);
        return aura_c_host_call(inner, args, argc);
    }
    return aura_c_make_error(callee);
}
static void aura_c_prim_boot(void) {
    AuraRtPrimHost host;
    host.bytes = aura_c_host_bytes;
    host.string = aura_c_host_string;
    host.string_mut = aura_c_host_string_mut;
    host.store = aura_c_host_store;
    host.type_error = aura_c_host_type_error;
    host.bare_error = aura_c_host_bare_error;
    host.is_error = aura_c_host_is_error;
    host.is_proc = aura_c_host_is_proc;
    host.call = aura_c_host_call;
    aura_rt_prim_set_host(&host);
}
)HOST";
    const auto entry = mod.entry_function_id < mod.functions.size() ? mod.entry_function_id : 0u;
    body += "int main(void) {\n";
    body += "  uint32_t idx;\n";
    body += "  aura_v aura_c_main_v;\n";
    body += "  for (idx = 0; idx < AURA_C_CAP; ++idx) aura_c_tops[idx] = AURA_V_VOID;\n";
    body += "  for (idx = 0; idx < 64u; ++idx) aura_c_tail_buf[idx] = AURA_V_VOID;\n";
    body += "  for (idx = 0; idx < 65u; ++idx) aura_c_pack[idx] = AURA_V_VOID;\n";
    body += "  aura_c_ret = AURA_V_VOID;\n";
    body += "  aura_c_origin = \"";
    body += c_escape(request.origin());
    body += "\";\n";
    body += "  aura_rt_set_literals(aura_c_lits, aura_c_lit_n);\n";
    body += "  aura_c_prim_boot();\n";
    body += "  aura_c_use_runtime();\n";
    body +=
        std::format("  aura_c_main_v = aura_c_drive({}u, 0, 0, 0, 0);\n"
                    "  if (aura_c_displayed_error == 0 && aura_c_is_error(aura_c_main_v))\n"
                    "    aura_c_report(aura_c_main_v, 0);\n"
                    "  else if (aura_c_displayed_error == 0 && aura_c_main_v != AURA_V_VOID &&\n"
                    "           aura_c_main_v != AURA_V_UNSPEC) {{\n"
                    "    aura_c_display(aura_c_main_v, 32, 0);\n"
                    "    fputc('\\n', stdout);\n"
                    "  }}\n"
                    "  return (aura_c_displayed_error || aura_c_depth_hit) ? 1 : 0;\n}}\n",
                    entry);
    if (!result.diagnostics().empty())
        return result;
    result.set_source(std::move(body));
    return result;
}
export [[nodiscard]] AotCSupportResult check_aot_c_support(const AotCRequest& request) {
    AotCSupportResult result;
    collect_aot_c_support(request, result);
    return result;
}
} // namespace aura::compiler
