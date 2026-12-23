module;
#include "core/scale_constants.hh"
#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <limits>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>
#include "core/transparent_string_hash.hh" // C++20 heterogeneous-lookup hash for std::unordered_map<std::string, V>
#include "reflect/opcode_display_names.hh" // Wave A3: shared IROpcode display names

export module aura.compiler.ir;
import std;
import aura.core;

namespace aura::ir {

export enum class IROpcode : std::uint8_t {
    Nop,
    // Data
    ConstI64, // load int64 constant
    ConstF64, // load double constant
    Local,    // load local variable (slot index)
    Arg,      // load function argument (slot index)
    // Arithmetic
    Add,
    Sub,
    Mul,
    Div,
    // Comparison (return 0 or 1)
    Eq,
    Lt,
    Gt,
    Le,
    Ge,
    // Logic
    And,
    Or,
    Not,
    // Control flow
    Branch, // conditional branch: cond, true_target, false_target
    Jump,   // unconditional branch: target
    Call,   // function call: callee_expr, arg_count, result_slot
    Return, // return: value_slot
    // Closures
    MakeClosure, // create closure: func_slot, env_size
    Capture,     // capture variable: closure_slot, env_idx, var_slot
    CaptureRef,  // capture by reference: closure_slot, env_idx, cell_slot
    Apply,       // apply closure: closure_slot, arg_count, result_slot
    // Mutable cells (for letrec)
    NewCell, // allocate mutable cell: result_slot
    CellSet, // write to cell: cell_id, value_slot
    CellGet, // read from cell: result_slot, cell_id
    // Type coercion (L6.6b)
    CastOp, // runtime type check: result_slot, value_slot, type_tag
    // String support.
    // operands[2] == 0: string. operands[2] == 1: keyword literal (#4321).
    // The flag stays outside kOpcodeInfo operand_count so DCE does not
    // treat the 1 as a local slot. A string whose text starts with ':'
    // is still a string; only this flag interns a keyword.
    ConstString, // load string constant: result_slot, string_index, keyword?
    // Primitive call (for non-arithmetic primitives like string ops)
    PrimCall, // call prim by id: prim_id, packed_args(arg_begin, arg_count), result_slot
    // Primitive value (load a primitive function value)
    Primitive, // load primitive value: result_slot, prim_slot_index
    // Boolean constant
    ConstBool, // load boolean constant: result_slot, value(0 or 1)
    // Void constant (empty list)
    ConstVoid, // load void: result_slot
    // Pair operations (native, avoids PrimCall dispatch)
    MakePair, // create pair: result_slot, car_slot, cdr_slot
    Car,      // car: result_slot, pair_slot
    Cdr,      // cdr: result_slot, pair_slot
    // Error handling
    Raise,   // raise error: result_slot, cause_slot
    IsError, // check if error: result_slot, value_slot
    // Issue #124: exception-handling opcodes for try/catch blocks.
    // TryBegin pushes an exception frame onto the runtime
    // exception stack; Raise unwinds to the nearest matching
    // TryBegin; TryEnd pops the frame. The interpreter (and
    // future JIT backend) maintains a stack of active try
    // regions to make Raise O(1) to find the handler.
    TryBegin, // start try: handler_block (branch target on Raise)
    TryEnd,   // end try (pop frame): result_slot
    // Catch is implicit: the TryBegin's handler_block is the
    // catch body. We don't have a separate Catch opcode because
    // the catch is structurally a regular block that starts
    // with a bound error variable. The handler_block's first
    // instruction is typically a Local that reads the exception
    // payload from a runtime slot.
    // Hash operations (inline, avoids PrimCall dispatch)
    HashRef,    // hash-ref: result, hash, key
    HashSet,    // hash-set!: result, hash, key, val
    HashRemove, // hash-remove!: result, hash, key
    // M4 Linear ownership
    LinearWrap,  // wrap linear value: result_slot, inner_slot
    MoveOp,      // move ownership: result_slot, inner_slot
    BorrowOp,    // immutable borrow: result_slot, inner_slot
    MutBorrowOp, // mutable borrow: result_slot, inner_slot
    DropOp,      // explicit destruct: inner_slot
    // Issue #2829: operands[2] distinguishes share vs consume —
    //   1 = inc (share; does NOT consume source for linear ownership)
    //   0 = dec (consume; marks source moved)
    // LinearOwnership is_consuming must inspect operands[2], not treat
    // every RefCountOp as consume (false UaM after legitimate share+read).
    RefCountOp, // runtime refcount: result_slot, inner_slot, inc(1)/dec(0)
    ArenaPush,  // push TL arena frame: result_slot (saved offset), size
    ArenaPop,   // pop TL arena frame: saved_offset_slot
    // Issue #61 Iter 2: lazy-deopt guard. Inserted at the entry
    // of a function specialized for a particular shape. The
    // expected shape id is in operands[2]; operands[3] is the
    // generic-trampoline block id (branch target on mismatch).
    // The guard writes a bool to operands[0]: 1 = matches, 0 = deopt.
    GuardShape, // deopt guard: result, arg_slot, expected_shape, generic_block
    // Issue #272 Cycle 3: load top-level value binding from evaluator cell heap.
    TopCellLoad, // TopCellLoad: result_slot, cell_index
    // Issue #4865: write a top-level value cell from an inline lambda body.
    TopCellStore, // TopCellStore: cell_index, value_slot
};

// Issue #910 Phase 1: opcode count for dispatch-table migration.
export inline constexpr std::size_t kIROpcodeCount = 55;

// Issue #910 Phase 2: dense opcode class table for table-driven
// dispatch (hot path can branch on class then dense secondary
// switch, instead of one 54-way switch). Index = IROpcode ordinal.
export enum class IROpcodeClass : std::uint8_t {
    Nop = 0,
    Const,
    Load,    // Local / Arg / TopCellLoad
    Arith,   // Add Sub Mul Div
    Compare, // Eq Lt Gt Le Ge
    Logic,   // And Or Not
    Control, // Branch Jump Call Return Apply
    Closure, // MakeClosure Capture CaptureRef
    Cell,    // NewCell CellSet CellGet
    Cast,
    Pair,      // MakePair Car Cdr
    Exception, // Raise IsError TryBegin TryEnd
    Hash,      // HashRef HashSet HashRemove
    Linear,    // LinearWrap MoveOp BorrowOp MutBorrowOp DropOp RefCountOp
    Arena,     // ArenaPush ArenaPop
    Guard,     // GuardShape
    Prim,      // PrimCall Primitive
};

// Must stay in enum order of IROpcode (see above).
export inline constexpr IROpcodeClass kIROpcodeClass[kIROpcodeCount] = {
    IROpcodeClass::Nop,       // Nop
    IROpcodeClass::Const,     // ConstI64
    IROpcodeClass::Const,     // ConstF64
    IROpcodeClass::Load,      // Local
    IROpcodeClass::Load,      // Arg
    IROpcodeClass::Arith,     // Add
    IROpcodeClass::Arith,     // Sub
    IROpcodeClass::Arith,     // Mul
    IROpcodeClass::Arith,     // Div
    IROpcodeClass::Compare,   // Eq
    IROpcodeClass::Compare,   // Lt
    IROpcodeClass::Compare,   // Gt
    IROpcodeClass::Compare,   // Le
    IROpcodeClass::Compare,   // Ge
    IROpcodeClass::Logic,     // And
    IROpcodeClass::Logic,     // Or
    IROpcodeClass::Logic,     // Not
    IROpcodeClass::Control,   // Branch
    IROpcodeClass::Control,   // Jump
    IROpcodeClass::Control,   // Call
    IROpcodeClass::Control,   // Return
    IROpcodeClass::Closure,   // MakeClosure
    IROpcodeClass::Closure,   // Capture
    IROpcodeClass::Closure,   // CaptureRef
    IROpcodeClass::Control,   // Apply
    IROpcodeClass::Cell,      // NewCell
    IROpcodeClass::Cell,      // CellSet
    IROpcodeClass::Cell,      // CellGet
    IROpcodeClass::Cast,      // CastOp
    IROpcodeClass::Const,     // ConstString
    IROpcodeClass::Prim,      // PrimCall
    IROpcodeClass::Prim,      // Primitive
    IROpcodeClass::Const,     // ConstBool
    IROpcodeClass::Const,     // ConstVoid
    IROpcodeClass::Pair,      // MakePair
    IROpcodeClass::Pair,      // Car
    IROpcodeClass::Pair,      // Cdr
    IROpcodeClass::Exception, // Raise
    IROpcodeClass::Exception, // IsError
    IROpcodeClass::Exception, // TryBegin
    IROpcodeClass::Exception, // TryEnd
    IROpcodeClass::Hash,      // HashRef
    IROpcodeClass::Hash,      // HashSet
    IROpcodeClass::Hash,      // HashRemove
    IROpcodeClass::Linear,    // LinearWrap
    IROpcodeClass::Linear,    // MoveOp
    IROpcodeClass::Linear,    // BorrowOp
    IROpcodeClass::Linear,    // MutBorrowOp
    IROpcodeClass::Linear,    // DropOp
    IROpcodeClass::Linear,    // RefCountOp
    IROpcodeClass::Arena,     // ArenaPush
    IROpcodeClass::Arena,     // ArenaPop
    IROpcodeClass::Guard,     // GuardShape
    IROpcodeClass::Load,      // TopCellLoad
    IROpcodeClass::Cell,      // TopCellStore
};

export inline constexpr IROpcodeClass opcode_class(IROpcode op) noexcept {
    const auto i = static_cast<std::size_t>(op);
    return i < kIROpcodeCount ? kIROpcodeClass[i] : IROpcodeClass::Nop;
}


// ── Phase 4 reflection (#2291): pure-POD IR wire path ────────
//
// Wire path lives in aura-reflect (non-import-std + -freflection).
// g++ 16.1.0: import std and <meta> cannot share a TU; this module
// imports std, so IR types are mirrored under ir_pod_reflect.hh.
//
//   ir_pod_reflect.hh / ir_reflect_serialize.cpp /
//   tests/reflect/test_ir_pod_phase4.cpp
//
// Next types: same POD + auto_serialize pattern; C ABI back to
// module code. Nested IRModule still bin_write. Display names live
// in opcode_display_names.hh (Wave A3); arity stays in kOpcodeInfo.

export struct IRInstruction {
    IROpcode opcode;
    std::array<std::uint32_t, 4> operands = {};
    std::uint32_t source_ast_node_id = 0;
    std::uint32_t type_id = 0; // 0 = unknown/dynamic, from FlatAST type_id
    // Issue #60 Iter 1: shape_id from the per-function shape_map
    // (populated by FlatFnBuilder at IR-build time). 0 = unknown
    // or Dynamic. The JIT consumes this for L1 fast paths
    // (OpAdd etc.) and for L2 layout specialization
    // (OpPairAlloc, OpVectorRef, etc.).
    std::uint32_t shape_id = 0;

    // Issue #149 Phase 1: rich type metadata for specialization,
    // monomorphization, and GuardShape precision. All three
    // fields are 0/unknown by default — populated by the
    // lowering pass (Phase 2) when the inferred type carries
    // the corresponding information. Consumers (the
    // TypeSpecializationWrap pass, GuardShape, JIT) check
    // the field before using it; a 0 value is always "no
    // info, fall back to existing behavior".
    //
    // linear_ownership_state: 0=untracked, 1=Owned, 2=Borrowed,
    // 3=MutBorrowed, 4=Moved. Set on values that are linear-
    // typed (per the M4 Linear typing from OwnershipEnv).
    // Consumers: TypeSpecializationWrap elides MoveOp on
    // owned values; GuardShape treats a value known to be
    // linear-typed as non-Dynamic for the purposes of the
    // dynamic-check fast path.
    std::uint8_t linear_ownership_state = 0;
    // adt_variant_id: 0 = not an ADT or unknown variant.
    // Non-zero: the discriminant of the specific ADT variant
    // this instruction produces (OpCons) or expects (OpCar/
    // OpCdr matching). Set by the ADT-specialization pass
    // (Phase 3) when the variant is statically known.
    // Consumers: TypeSpecializationWrap can replace a generic
    // ADT call with a variant-specific block when this is set.
    std::uint32_t adt_variant_id = 0;
    // narrow_evidence: 0 = no narrowing evidence (use default
    // type). Non-zero: a bitmask of narrowing predicates that
    // have been applied to produce this value's type
    // (1 = number?, 2 = string?, 4 = list?, etc.). Set when
    // occurrence-narrowing has been applied in the if-then
    // branch. Consumers: TypeSpecializationWrap can skip
    // generic type-checks for predicates in the evidence
    // mask; the JIT can use precise unboxed representations.
    std::uint32_t narrow_evidence = 0;
    // Issue #455 / #1610: per-instruction SyntaxMarker snapshot
    // (0=User, 1=MacroIntroduced, 2=BoolLiteral). Populated
    // by the lowering pass from the source AST node's marker
    // (aura::ast::FlatAST::marker). The inliner consults this
    // to apply macro-hygiene policy at the call-site level
    // (in addition to the existing per-function check on
    // IRFunction::marker). A call site marked MacroIntroduced
    // is not inlined into user code by default. JIT FlatInstruction
    // mirrors this for conservative deopt / specialization policy.
    std::uint8_t source_marker = 0;
    // Issue #1610: AST provenance id (0 = none). Stamped from
    // FlatAST::provenance(source node) so IR/JIT/AOT can correlate
    // MacroIntroduced instructions back to macro expansion origin.
    std::uint32_t provenance = 0;
};

// ── Opcode metadata table ─────────────────────────────────────
// Describes properties of each IROpcode. Indexed by IROpcode enum value.
// Order MUST match the IROpcode enum exactly.
export struct OpcodeInfo {
    std::string_view name;
    std::uint8_t operand_count; // 0-4, how many operands are meaningful
    bool has_result_slot;       // true if operands[0] is the result slot
};

// Wave A3: .name from kIrOpcodeDisplayNames; arity/has_result stay here.
export constexpr OpcodeInfo kOpcodeInfo[] = {
    {kIrOpcodeDisplayNames[0], 0, false},  // Nop
    {kIrOpcodeDisplayNames[1], 1, true},   // ConstI64
    {kIrOpcodeDisplayNames[2], 1, true},   // ConstF64
    {kIrOpcodeDisplayNames[3], 2, true},   // Local
    {kIrOpcodeDisplayNames[4], 2, true},   // Arg
    {kIrOpcodeDisplayNames[5], 3, true},   // Add
    {kIrOpcodeDisplayNames[6], 3, true},   // Sub
    {kIrOpcodeDisplayNames[7], 3, true},   // Mul
    {kIrOpcodeDisplayNames[8], 3, true},   // Div
    {kIrOpcodeDisplayNames[9], 3, true},   // Eq
    {kIrOpcodeDisplayNames[10], 3, true},  // Lt
    {kIrOpcodeDisplayNames[11], 3, true},  // Gt
    {kIrOpcodeDisplayNames[12], 3, true},  // Le
    {kIrOpcodeDisplayNames[13], 3, true},  // Ge
    {kIrOpcodeDisplayNames[14], 3, true},  // And
    {kIrOpcodeDisplayNames[15], 3, true},  // Or
    {kIrOpcodeDisplayNames[16], 2, true},  // Not
    {kIrOpcodeDisplayNames[17], 3, false}, // Branch
    {kIrOpcodeDisplayNames[18], 1, false}, // Jump
    {kIrOpcodeDisplayNames[19], 4, false}, // Call
    {kIrOpcodeDisplayNames[20], 1, false}, // Return
    {kIrOpcodeDisplayNames[21], 3, true},  // MakeClosure
    {kIrOpcodeDisplayNames[22], 3, false}, // Capture
    {kIrOpcodeDisplayNames[23], 3, false}, // CaptureRef
    {kIrOpcodeDisplayNames[24], 4, false}, // Apply
    {kIrOpcodeDisplayNames[25], 1, true},  // NewCell
    {kIrOpcodeDisplayNames[26], 2, false}, // CellSet
    {kIrOpcodeDisplayNames[27], 2, true},  // CellGet
    {kIrOpcodeDisplayNames[28], 3, true},  // CastOp
    {kIrOpcodeDisplayNames[29], 2, true},  // ConstString (ops[2]=1 keyword, #4321)
    {kIrOpcodeDisplayNames[30], 3, true},  // PrimCall
    {kIrOpcodeDisplayNames[31], 2, true},  // Primitive
    {kIrOpcodeDisplayNames[32], 2, true},  // ConstBool
    {kIrOpcodeDisplayNames[33], 1, true},  // ConstVoid
    {kIrOpcodeDisplayNames[34], 3, true},  // MakePair
    {kIrOpcodeDisplayNames[35], 2, true},  // Car
    {kIrOpcodeDisplayNames[36], 2, true},  // Cdr
    {kIrOpcodeDisplayNames[37], 2, true},  // Raise
    {kIrOpcodeDisplayNames[38], 2, true},  // IsError
    {kIrOpcodeDisplayNames[39], 1, false}, // TryBegin
    {kIrOpcodeDisplayNames[40], 1, true},  // TryEnd
    {kIrOpcodeDisplayNames[41], 3, true},  // HashRef
    {kIrOpcodeDisplayNames[42], 3, true},  // HashSet
    {kIrOpcodeDisplayNames[43], 3, true},  // HashRemove
    {kIrOpcodeDisplayNames[44], 2, true},  // LinearWrap
    {kIrOpcodeDisplayNames[45], 2, true},  // MoveOp
    {kIrOpcodeDisplayNames[46], 2, true},  // BorrowOp
    {kIrOpcodeDisplayNames[47], 2, true},  // MutBorrowOp
    {kIrOpcodeDisplayNames[48], 1, false}, // DropOp
    {kIrOpcodeDisplayNames[49], 3, true},  // RefCountOp
    {kIrOpcodeDisplayNames[50], 2, true},  // ArenaPush
    {kIrOpcodeDisplayNames[51], 1, false}, // ArenaPop
    {kIrOpcodeDisplayNames[52], 4, true},  // GuardShape
    {kIrOpcodeDisplayNames[53], 2, true},  // TopCellLoad
    {kIrOpcodeDisplayNames[54], 2, false}, // TopCellStore
};

static_assert(std::size(kOpcodeInfo) == kIrOpcodeDisplayNameCount,
              "kOpcodeInfo must match kIrOpcodeDisplayNames");
static_assert(std::size(kOpcodeInfo) == kIROpcodeCount,
              "kOpcodeInfo must have exactly one entry per IROpcode");
// Name pointers must alias the shared table (no drift).
static_assert(kOpcodeInfo[0].name.data() == kIrOpcodeDisplayNames[0].data());
static_assert(kOpcodeInfo[28].name == "cast");
static_assert(kOpcodeInfo[53].name == "top-cell-load");
static_assert(kOpcodeInfo[54].name == "top-cell-store");

// Helper: look up opcode info by IROpcode enum value
export inline const OpcodeInfo* lookup_opcode(IROpcode op) {
    auto idx = static_cast<std::size_t>(op);
    return idx < std::size(kOpcodeInfo) ? &kOpcodeInfo[idx] : nullptr;
}

// Primitive IDs for PrimCall opcode
export enum class PrimId : std::uint8_t {
    Hash,
    HashLength,
    HashHasKey,
    HashKeys,
    HashValues,
    StringAppend,
    StringLength,
    StringRef,
    Substring,
    StringEq,
    StringLt,
    NumberToString,
    StringToNumber,
    Display,
    Write,
    Newline,
    Error,
    Assert,
    Read,
    ReadFile,
    WriteFile,
    FileExists,
    Gensym,
    // Apply: (apply fn list) — call fn with list elements as args
    Apply,
    // Vector primitives
    Vector,
    VectorRef,
    VectorSet,
    VectorLength,
    VectorP,
    MakeVector,
    // Module primitives
    Import,
    // Character operations (chars are integers in Aura)
    CharEq,
    CharLt,
    CharToInteger,
    IntegerToChar,
    // Arithmetic
    Quotient,
    Remainder,
    // List primitives
    ListLength,
    ListRef,
    ListReverse,
    // Error handling
    Raise,
    ErrorP,
    // Type predicates
    PairP,
    NullP,
    // Issue #4175: R7RS string comparison completion. Appended after the
    // original 44 entries (not beside StringLt) so existing PrimId numeric
    // values stay stable for already-compiled artifacts and caches.
    StringGt,
    StringGe,
    StringLe,
};

// Names for each PrimId, indexed by enum value.
// Must match PrimId enum order exactly.
export constexpr std::string_view kPrimNames[] = {
    "hash",          "hash-length",    "hash-has-key?",  "hash-keys",     "hash-values",
    "string-append", "string-length",  "string-ref",     "substring",     "string=?",
    "string<?",      "number->string", "string->number", "display",       "write",
    "newline",       "error",          "assert",         "read",          "read-file",
    "write-file",    "file-exists?",   "gensym",         "apply",         "vector",
    "vector-ref",    "vector-set!",    "vector-length",  "vector?",       "make-vector",
    "import",        "char=?",         "char<?",         "char->integer", "integer->char",
    "quotient",      "remainder",      "length",         "list-ref",      "reverse",
    "raise",         "error?",         "pair?",          "null?",         "string>?",
    "string>=?",     "string<=?",
};

static_assert(std::size(kPrimNames) == 47, "kPrimNames must have exactly one entry per PrimId");

// Helper: pack two uint32 into one (for Call: args_begin << 16 | arg_count)
export constexpr std::uint32_t pack_pair(std::uint32_t hi, std::uint32_t lo) {
    return (hi << ::aura::scale::kBits16) | (lo & 0xFFFF);
}
export constexpr std::uint32_t unpack_hi(std::uint32_t p) {
    return p >> ::aura::scale::kBits16;
}
export constexpr std::uint32_t unpack_lo(std::uint32_t p) {
    return p & 0xFFFF;
}

export struct BasicBlock {
    std::uint32_t id = 0;
    std::vector<IRInstruction> instructions;
    std::vector<std::uint32_t> successors;
};

export enum class Region : std::uint8_t {
    Default = 0,
    Performance = 1,
    Evolution = 2,
};

// Issue #151 P0 — Tiered Compilation Strategy. The tier
// chosen for an IRFunction determines the codegen path.
// Today's AOT / JIT / Interpreter all live in separate
// compilation units (aura_jit.cpp, aura_jit_bridge.cpp,
// ir_executor_impl.cpp); the dispatch decision is the
// follow-up. This enum + tier_for_region is the
// classification scheme that the dispatch will consult.
export enum class CompilationTier : std::uint8_t {
    AOT = 0,         // ahead-of-time: persistent cache, O3
    JIT = 1,         // just-in-time: ORC, full shape guards
    Interpreter = 2, // IR interpreter: dynamic fallback
};

// Issue #151: map Region -> CompilationTier. The mapping
// is the heart of the tiered strategy:
//   - Performance: AOT (stable, hot, benefits most from
//     O3 + persistent cache; GuardShape deopts minimized)
//   - Evolution:   JIT (full shape guards, easier
//     invalidation on mutation; the AOT path's persistent
//     cache would be invalidated too often for evolving code)
//   - Default:     JIT (balanced — the existing default path)
//
// Returns the tier for a given region. Callers consult
// this when deciding the codegen path for a function.
export constexpr CompilationTier tier_for_region(Region r) {
    switch (r) {
        case Region::Performance:
            return CompilationTier::AOT;
        case Region::Evolution:
            return CompilationTier::JIT;
        case Region::Default:
        default:
            return CompilationTier::JIT;
    }
}

// Issue #150 P0 — Static/Dynamic Region Analysis. The
// Region enum above is the data model; today the
// FlatFunction::region field (set by the parser / IR
// builder) is mostly 0 (Default) because no caller
// explicitly sets it. Issue #150 Phase 1 (lightweight
// annotations) would wire:
//   (performance-region (define (hot-compute ...) ...))
//   (evolution-region (define (self-modify ...) ...))
// Aura forms that the parser recognizes and sets the
// corresponding Region value on the FlatFunction / IRFunction.
//
// Full 3-phase roadmap (estimated 4-6 commits, like #148
// and #149):
//   Phase 1: explicit Aura forms (performance-region /
//     evolution-region) + parser / lowering support to
//     set FlatFunction::region accordingly.
//   Phase 2: automatic inference pass — walk the call
//     graph, detect mutate:* / eval-current / ast:* calls,
//     and set region on functions that escape mutation.
//     Functions only called from performance regions
//     inherit Performance.
//   Phase 3: mutation impact analysis — detect which
//     functions are affected by a specific mutate:rebind
//     and only invalidate/recompile those (not global cache).
//
// Today ships Phase 0 (prep): the enum + a 28-line design
// comment. The existing Region field is preserved (Default
// is the current behavior for everything not annotated).
// No behavior change.

export struct IRFunction {
    std::uint32_t id = 0;
    std::string name;
    std::uint32_t entry_block = 0;
    std::vector<BasicBlock> blocks;
    std::vector<std::string> params;
    std::vector<std::string> free_vars;
    std::uint32_t local_count = 0; // number of local slots needed
    std::uint32_t arg_count = 0;   // number of arguments
    bool variadic = false;         // dotted rest param
    Region region = Region::Default;
    // Issue #246: SyntaxMarker from the source AST node that
    // produced this IRFunction. 0 = User (default), 1 =
    // MacroIntroduced (lambda body inserted by a hygienic
    // macro via clone_macro_body), 2 = BoolLiteral.
    // Mirrors aura::ast::SyntaxMarker. The InlinePass consults
    // this to decide whether to be conservative with macro-
    // introduced code (respect_macro_hygiene_ flag, default on).
    std::uint8_t marker = 0;
    // Issue #61 Iter 1: shape this function was specialized for.
    // 0 = no specialization (generic version). When non-zero, the
    // IRFunction entry must contain a GuardShape (Iter 2) that
    // checks the actual arg shape against this and deopts to
    // generic_id on mismatch.
    std::uint32_t specialized_for = 0;
    // Index into IRModule.functions[] of the un-specialized
    // counterpart. 0xFFFFFFFF = "no generic version" (deopt
    // falls back to the interpreter). When the function is itself
    // generic (specialized_for == 0), generic_id is ignored.
    std::uint32_t generic_id = 0xFFFFFFFF;

    // Issue #160: escape analysis result. Filled by
    // EscapeAnalysisPass. Size = local_count. 0 = NON_ESCAPING
    // (slot is only used locally), 1 = ESCAPED (slot is returned,
    // passed to a call, stored in a cell/hash, captured in a
    // closure, etc.). Consumers (JIT, arena-aware allocation,
    // future stack promotion) check this map to enable
    // optimizations — e.g., a non-escaping pair can be
    // arena-allocated instead of heap-allocated.
    std::vector<std::uint8_t> escape_map;
    // Issue #5567: stable per-slot static type column, shared by the
    // JIT and the AOT-C backend. Size = local_count. 0 = Dynamic /
    // not proven. Non-zero values are TypeRegistry type indices
    // proven by annotations, inference, occurrence typing, or a
    // contract invariant. The pass recomputes it from the
    // instruction type_id column after propagation; a slot written
    // with two different proven types is reset to Dynamic.
    std::vector<std::uint32_t> slot_types;
    // Issue #5569: TypeTag for each slot of slot_types, filled by the
    // same pass. Kept beside the index so AOT-C can classify Int/Float/
    // Bool without a TypeRegistry at emit time. 0 = Dynamic.
    std::vector<std::uint8_t> slot_type_tags;
    // Issue #6025: hotness unit key provenance from lowering. source_id is
    // the owning FlatAST name_res_uid (0 = synthetic / no source identity);
    // define_sym is 0xffffffff for anonymous lambdas and named-let loops.
    // NOLINTNEXTLINE(misc-non-private-member-variables-in-classes)
    std::uint64_t hot_source_id = 0;
    // NOLINTNEXTLINE(misc-non-private-member-variables-in-classes)
    std::uint32_t hot_define_sym = 0xffffffffu;
    // NOLINTNEXTLINE(misc-non-private-member-variables-in-classes)
    std::uint32_t hot_source_node = 0xffffffffu;
    // NOLINTNEXTLINE(misc-non-private-member-variables-in-classes)
    std::uint32_t hot_body_id = 0xffffffffu;

    // Issue #5567: query helpers for the per-slot columns.
    [[nodiscard]] std::uint32_t slot_type_id(std::uint32_t slot) const noexcept {
        return slot < slot_types.size() ? slot_types[slot] : 0u;
    }
    [[nodiscard]] std::uint8_t slot_type_tag(std::uint32_t slot) const noexcept {
        return slot < slot_type_tags.size() ? slot_type_tags[slot] : 0u;
    }
    [[nodiscard]] bool slot_escapes(std::uint32_t slot) const noexcept {
        return slot < escape_map.size() && escape_map[slot] != 0;
    }
};

// Closure bridge data: original tree-walker info for IR closures.
// Only populated when the lowered closure has corresponding FlatAST data
// (i.e. for lambda forms, not for cached defines).
//
// Issue #224 Cycle 2: shared_ptr-based ownership. The shared_ptr
// keeps the FlatAST/StringPool alive as long as any bridge holds
// a reference — even after `arena_.reset()`. The arena is the
// actual owner; the shared_ptr is a non-owning view (constructed
// with a no-op deleter). This makes the bridge's lifetime
// independent of the lowering arena, avoiding use-after-free
// when a long-lived closure outlives the arena that produced it.
export struct ClosureBridgeData {
    std::shared_ptr<const ast::FlatAST> flat;    // shared view of arena-owned FlatAST
    std::shared_ptr<const ast::StringPool> pool; // same
    ast::NodeId body_id = ast::NULL_NODE;
    std::string body_source; // serialized source for bridge fallback re-parse
    // Issue #223: epoch captured at bridge construction. If the
    // service's bridge_epoch() returns a different value, the
    // bridge's flat*/pool* are stale (arena was reset, or a major
    // mutation invalidated the captured pointers). The bridge
    // callback / apply_closure compares this against the current
    // epoch and either re-parses from body_source or invalidates
    // the closure. Default 0 = "unset" (legacy bridge); Cycle 1
    // captures the current epoch explicitly via set_closure_bridge.
    std::uint64_t bridge_epoch = 0;
    // Issue #1616: SyntaxMarker + provenance from lambda/macro body AST
    // (0=User, 1=MacroIntroduced). Propagated into IRClosure at MakeClosure.
    std::uint8_t source_marker = 0;
    std::uint32_t provenance = 0;

    // Issue #4931: owned source locations for the nodes of this function's
    // body, captured while the lowering flat is definitely alive.
    //
    // flat/pool above are NON-OWNING views of arena memory: mutate:rebind
    // rebuilds the workspace AST in the evaluator's temp arena and lowers
    // from that copy, so the FlatAST a bridge points at is freed as soon as
    // the mutation finishes — while the bridge (and its matching epoch)
    // outlives it. Dereferencing it to turn an instruction's source id into
    // a line/column is therefore a use-after-free; it surfaced as a
    // SIGSEGV inside FlatAST::assemble_nodeview on the 4363 soft arm under a
    // 512K stack. The diagnostic path reads this table instead (the file id
    // still comes from the pointer-keyed source_file_for_flat table, which
    // never dereferences the flat).
    struct NodeLoc {
        std::uint32_t node = 0;
        std::uint32_t line = 0;
        std::uint32_t col = 1;
    };
    std::vector<NodeLoc> node_locs; // sorted by node id
};

// Issue #4931: capture/lookup for the bridge's owned node locations. These
// stay free functions so ClosureBridgeData remains a plain aggregate and its
// public members stay the bridge's documented contract (a member function
// would make clang-tidy classify every one of them as non-private).
export inline void capture_bridge_node_locs(ClosureBridgeData& bridge) {
    bridge.node_locs.clear();
    if (!bridge.flat || bridge.body_id == ast::NULL_NODE || bridge.body_id >= bridge.flat->size())
        return;
    bridge.flat->walk_subtree(
        bridge.body_id,
        [&](ast::NodeId node_id) {
            const auto node_view = bridge.flat->get(node_id);
            if (node_view.line == 0)
                return;
            bridge.node_locs.push_back(
                ClosureBridgeData::NodeLoc{static_cast<std::uint32_t>(node_id), node_view.line,
                                           node_view.col == 0 ? 1u : node_view.col});
        },
        bridge.flat->size());
    std::sort(bridge.node_locs.begin(), bridge.node_locs.end(),
              [](const ClosureBridgeData::NodeLoc& lhs, const ClosureBridgeData::NodeLoc& rhs) {
                  return lhs.node < rhs.node;
              });
}

export [[nodiscard]] inline const ClosureBridgeData::NodeLoc*
find_bridge_node_loc(const ClosureBridgeData& bridge, std::uint32_t node_id) noexcept {
    const auto iter = std::lower_bound(bridge.node_locs.begin(), bridge.node_locs.end(), node_id,
                                       [](const ClosureBridgeData::NodeLoc& loc,
                                          std::uint32_t value) { return loc.node < value; });
    if (iter == bridge.node_locs.end() || iter->node != node_id)
        return nullptr;
    return &*iter;
}

export struct IRModule {

    // Issue #2254: residual AoS dual-emit/dual-read paths are gated
    // behind AURA_IR_SOA_ONLY (default ON in production per
    // ir_soa.ixx). Pass + evaluator hot paths should take
    // IRFunctionSoA / IRInstructionView (zero ownership) instead.
    // Dual-emit bridges are a residual cost; production must never
    // bump the residual_aos_bridge_total counter.

    std::vector<IRFunction> functions;
    std::vector<ClosureBridgeData> closure_bridge; // indexed by func_id
    std::uint32_t entry_function_id = 0;

    std::uint32_t add_function(IRFunction func) {
        const auto id = static_cast<std::uint32_t>(functions.size());
        func.id = id;
        functions.push_back(std::move(func));
        // Ensure closure_bridge is in sync
        if (closure_bridge.size() < functions.size())
            closure_bridge.resize(functions.size());
        return id;
    }

    // Set bridge data for a function (for cross-evaluator lambda calls)
    // Issue #223: epoch is the bridge_epoch_ captured at this point;
    // a future mismatch with the service's bridge_epoch() signals
    // the bridge's flat*/pool* are stale.
    //
    // Issue #224 Cycle 2: takes shared_ptr by value. The shared_ptr
    // is a non-owning view (constructed with a no-op deleter at
    // the call site) that keeps the FlatAST alive as long as the
    // bridge exists.
    void set_closure_bridge(std::uint32_t func_id, std::shared_ptr<const ast::FlatAST> flat,
                            std::shared_ptr<const ast::StringPool> pool, ast::NodeId body_id,
                            std::uint64_t epoch = 0) {
        if (func_id < functions.size()) {
            ClosureBridgeData bd;
            bd.flat = std::move(flat);
            bd.pool = std::move(pool);
            bd.body_id = body_id;
            bd.bridge_epoch = epoch;
            // Issue #1616: stamp SyntaxMarker + provenance from body AST.
            if (bd.flat && body_id != ast::NULL_NODE && body_id < bd.flat->size()) {
                bd.source_marker = static_cast<std::uint8_t>(bd.flat->marker(body_id));
                bd.provenance = bd.flat->provenance(body_id);
            } else if (func_id < functions.size()) {
                bd.source_marker = functions[func_id].marker;
            }
            closure_bridge[func_id] = std::move(bd);
            capture_bridge_node_locs(closure_bridge[func_id]);
        }
    }

    // Set bridge data by pointer (for cached function injection)
    // Issue #224 Cycle 2: takes shared_ptr by value. The shared_ptr
    // is a non-owning view (constructed with a no-op deleter at
    // the call site).
    void set_closure_bridge_ptr(std::uint32_t func_id, std::shared_ptr<const ast::FlatAST> flat,
                                std::shared_ptr<const ast::StringPool> pool, ast::NodeId body_id,
                                std::uint64_t epoch = 0) {
        if (func_id < closure_bridge.size()) {
            ClosureBridgeData bd;
            bd.flat = std::move(flat);
            bd.pool = std::move(pool);
            bd.body_id = body_id;
            bd.bridge_epoch = epoch;
            // Issue #1616: stamp SyntaxMarker + provenance from body AST.
            if (bd.flat && body_id != ast::NULL_NODE && body_id < bd.flat->size()) {
                bd.source_marker = static_cast<std::uint8_t>(bd.flat->marker(body_id));
                bd.provenance = bd.flat->provenance(body_id);
            } else if (func_id < functions.size()) {
                bd.source_marker = functions[func_id].marker;
            }
            closure_bridge[func_id] = std::move(bd);
            capture_bridge_node_locs(closure_bridge[func_id]);
        }
    }

    void set_closure_body_source(std::uint32_t func_id, const std::string& src) {
        if (func_id < closure_bridge.size()) {
            closure_bridge[func_id].body_source = src;
        }
    }

    std::vector<std::string> string_pool; // string constants (for ConstString opcode)

    // Deduplicated string pool (Phase 4e: JIT hash string keys)
    std::unordered_map<std::string, std::uint32_t, aura::core::TransparentStringHash,
                       std::equal_to<>>
        string_map_;

    std::uint32_t add_string(std::string s) {
        auto it = string_map_.find(s);
        if (it != string_map_.end())
            return it->second;
        auto id = static_cast<std::uint32_t>(string_pool.size());
        string_pool.push_back(s);
        string_map_[std::move(s)] = id;
        return id;
    }

    void set_entry(std::uint32_t id) { entry_function_id = id; }
    IRFunction& entry() { return functions[entry_function_id]; }
    const IRFunction& entry() const { return functions[entry_function_id]; }

    // Hot-swap a function: replace the body while keeping the same id
    // All existing closures referencing func_id will use the new code
    // on their next invocation.
    bool hot_swap_function(std::uint32_t func_id, IRFunction new_func) {
        if (func_id >= functions.size())
            return false;
        new_func.id = func_id;
        functions[func_id] = std::move(new_func);
        return true;
    }

    // ── 类型驱动 IR 优化 ───────────────────────────────────
    // 基于 type_id 信息消除冗余 CastOp。当值类型已知且匹配目标
    // 类型时，CastOp 是多余的，直接替换引用为原始值。
    // 同时传播类型信息，减少运行时类型检查。
    void optimize_type_info() {
        for (auto& func : functions) {
            for (auto& block : func.blocks) {
                // First pass: collect known type for each slot
                struct SlotType {
                    std::uint32_t type_id = 0;
                    std::uint32_t source_slot = 0; // 0 = self
                    bool is_cast = false;
                };
                std::vector<SlotType> slot_types(func.local_count + func.arg_count + 4);
                std::vector<std::uint32_t> slot_remap; // result_slot -> source_slot
                slot_remap.resize(func.local_count + func.arg_count + 4,
                                  std::numeric_limits<std::uint32_t>::max());

                for (auto& instr : block.instructions) {
                    // Record known type for this instruction's result
                    if (auto* info = lookup_opcode(instr.opcode)) {
                        if (info->has_result_slot && instr.operands[0] < slot_types.size()) {
                            auto& st = slot_types[instr.operands[0]];
                            if (instr.type_id != 0) {
                                st.type_id = instr.type_id;
                                st.source_slot = instr.operands[0];
                            }
                        }
                    }

                    // Eliminate redundant CastOp
                    if (instr.opcode == IROpcode::CastOp) {
                        auto val_slot = instr.operands[1];
                        auto target_tag = instr.operands[2];
                        auto result_slot = instr.operands[0];

                        // Check if value already has the target type
                        bool redundant = false;
                        if (val_slot < slot_types.size() && slot_types[val_slot].type_id != 0) {
                            if (slot_types[val_slot].type_id == target_tag) {
                                redundant = true;
                            }
                        }

                        if (redundant) {
                            // Mark for replacement: result_slot -> val_slot
                            if (result_slot < slot_remap.size())
                                slot_remap[result_slot] = val_slot;
                            // Also propagate type
                            if (result_slot < slot_types.size() && val_slot < slot_types.size())
                                slot_types[result_slot] = slot_types[val_slot];
                        }
                    }
                }

                // Apply remapping: replace all uses of redundant cast results
                // with the original source slot
                for (auto& instr : block.instructions) {
                    if (instr.opcode == IROpcode::CastOp)
                        continue; // skip CastOps we already marked
                    // Don't skip op==0 — a valid slot can be 0
                    for (auto& op : instr.operands) {
                        if (op < slot_remap.size() &&
                            slot_remap[op] != std::numeric_limits<std::uint32_t>::max() &&
                            slot_remap[op] != op) {
                            // Issue #2471: follow remap chain until sentinel (MAX)
                            // or self-map. Do NOT terminate on remap==0 — slot 0
                            // is a valid intermediate (e.g. X→0→5→MAX).
                            auto src = slot_remap[op];
                            while (src < slot_remap.size() &&
                                   slot_remap[src] != std::numeric_limits<std::uint32_t>::max() &&
                                   slot_remap[src] != src)
                                src = slot_remap[src];
                            op = src;
                        }
                    }
                }

                // Second pass: remove redundant CastOps (no operands reference them)
                std::erase_if(block.instructions, [&](const IRInstruction& instr) {
                    if (instr.opcode == IROpcode::CastOp) {
                        auto result_slot = instr.operands[0];
                        return result_slot < slot_remap.size() &&
                               slot_remap[result_slot] != std::numeric_limits<std::uint32_t>::max();
                    }
                    return false;
                });
            }
        }
    }

    // Find all Call/MakeClosure instructions that reference a function
    std::vector<std::pair<std::uint32_t, std::uint32_t>>
    find_callers_of(std::uint32_t func_id) const {
        std::vector<std::pair<std::uint32_t, std::uint32_t>> result;
        for (std::size_t fi = 0; fi < functions.size(); ++fi) {
            auto& f = functions[fi];
            for (std::size_t bi = 0; bi < f.blocks.size(); ++bi) {
                auto& b = f.blocks[bi];
                for (std::size_t ii = 0; ii < b.instructions.size(); ++ii) {
                    auto& instr = b.instructions[ii];
                    if (instr.opcode == IROpcode::MakeClosure && instr.operands.size() > 1 &&
                        instr.operands[1] == func_id) {
                        result.emplace_back(static_cast<std::uint32_t>(fi),
                                            static_cast<std::uint32_t>(ii));
                    }
                }
            }
        }
        return result;
    }
};

// Issue #5213: structural gate for IR loaded from an untrusted disk cache.
// Fresh lowering does not pass through here. A false result is a cache miss
// and a recompile, so the checks stay inside what the executor indexes.
export [[nodiscard]] inline bool validate_ir_module(const IRModule& mod,
                                                    std::uint32_t function_count = 0) {
    const std::uint32_t module_function_count =
        function_count != 0 ? function_count : static_cast<std::uint32_t>(mod.functions.size());
    if (mod.functions.empty() || mod.entry_function_id >= module_function_count)
        return false;
    const auto slot_ok = [](const IRFunction& ir_fn, std::uint32_t slot) {
        return slot < ir_fn.local_count;
    };
    const auto block_ok = [](const IRFunction& ir_fn, std::uint32_t block_index) {
        return block_index < ir_fn.blocks.size();
    };
    const auto args_fit = [](const IRFunction& ir_fn, std::uint32_t base, std::uint32_t count) {
        if (count == 0)
            return true;
        const auto end = static_cast<std::uint64_t>(base) + count;
        return end <= ir_fn.local_count;
    };
    for (const auto& ir_fn : mod.functions) {
        const auto region = static_cast<std::uint8_t>(ir_fn.region);
        if (region > static_cast<std::uint8_t>(Region::Evolution))
            return false;
        if (ir_fn.generic_id != 0xFFFFFFFFu && ir_fn.generic_id >= module_function_count)
            return false;
        if (!block_ok(ir_fn, ir_fn.entry_block))
            return false;
        for (const auto& block : ir_fn.blocks) {
            for (const auto succ : block.successors) {
                if (!block_ok(ir_fn, succ))
                    return false;
            }
            for (const auto& instr : block.instructions) {
                if (lookup_opcode(instr.opcode) == nullptr)
                    return false;
                const auto& ops = instr.operands;
                switch (instr.opcode) {
                    case IROpcode::Nop:
                    case IROpcode::ArenaPop:
                        break;
                    case IROpcode::Jump:
                        if (!block_ok(ir_fn, ops[0]))
                            return false;
                        break;
                    case IROpcode::Branch:
                        if (!slot_ok(ir_fn, ops[0]) || !block_ok(ir_fn, ops[1]) ||
                            !block_ok(ir_fn, ops[2]))
                            return false;
                        break;
                    case IROpcode::TryBegin:
                        if (!block_ok(ir_fn, ops[0]) || !slot_ok(ir_fn, ops[1]) ||
                            !slot_ok(ir_fn, ops[2]))
                            return false;
                        break;
                    case IROpcode::GuardShape:
                        if (!slot_ok(ir_fn, ops[0]) || !slot_ok(ir_fn, ops[1]) ||
                            !block_ok(ir_fn, ops[3]))
                            return false;
                        break;
                    case IROpcode::ConstString:
                        if (!slot_ok(ir_fn, ops[0]) || ops[1] >= mod.string_pool.size() ||
                            ops[2] > 2)
                            return false;
                        break;
                    case IROpcode::MakeClosure:
                        if (!slot_ok(ir_fn, ops[0]) || ops[1] >= module_function_count ||
                            ops[2] > 100000u)
                            return false;
                        break;
                    case IROpcode::Call:
                        if (!slot_ok(ir_fn, ops[0]) || !slot_ok(ir_fn, ops[3]) ||
                            !args_fit(ir_fn, ops[1], ops[2]))
                            return false;
                        break;
                    case IROpcode::PrimCall:
                        if (ops[0] >= std::size(kPrimNames) || !slot_ok(ir_fn, ops[3]) ||
                            !args_fit(ir_fn, ops[1], ops[2]))
                            return false;
                        break;
                    case IROpcode::Apply:
                        if (!slot_ok(ir_fn, ops[0]) || !slot_ok(ir_fn, ops[2]))
                            return false;
                        if (ops[1] > 0) {
                            const auto last = static_cast<std::uint64_t>(ops[0]) + ops[1];
                            if (last >= ir_fn.local_count)
                                return false;
                        }
                        break;
                    case IROpcode::ConstI64:
                    case IROpcode::ConstF64:
                    case IROpcode::Arg:
                    case IROpcode::Return:
                    case IROpcode::NewCell:
                    case IROpcode::ConstBool:
                    case IROpcode::ConstVoid:
                    case IROpcode::TryEnd:
                    case IROpcode::DropOp:
                    case IROpcode::ArenaPush:
                    case IROpcode::Primitive:
                        if (!slot_ok(ir_fn, ops[0]))
                            return false;
                        break;
                    case IROpcode::TopCellLoad:
                        if (!slot_ok(ir_fn, ops[0]))
                            return false;
                        break;
                    case IROpcode::TopCellStore:
                        if (!slot_ok(ir_fn, ops[1]))
                            return false;
                        break;
                    case IROpcode::CaptureRef:
                        if (!slot_ok(ir_fn, ops[0]))
                            return false;
                        break;
                    case IROpcode::Capture:
                        if (!slot_ok(ir_fn, ops[0]) || !slot_ok(ir_fn, ops[2]))
                            return false;
                        break;
                    case IROpcode::Local:
                    case IROpcode::Not:
                    case IROpcode::CellSet:
                    case IROpcode::CellGet:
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
                        if (!slot_ok(ir_fn, ops[0]) || !slot_ok(ir_fn, ops[1]))
                            return false;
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
                        if (!slot_ok(ir_fn, ops[0]) || !slot_ok(ir_fn, ops[1]) ||
                            !slot_ok(ir_fn, ops[2]))
                            return false;
                        break;
                    default:
                        return false;
                }
            }
        }
    }
    return true;
}

// ── Issue #375: IR encoding observability snapshot ──
//
// Free function + struct pair that captures the AoS-vs-compact
// encoding characteristics of an IRModule. Used by:
//   - CompilerService: snapshots the last compiled module's
//     stats whenever last_ir_mod_ is set, so the
//     (compile:ir-stats) Aura primitive + the C++ test API
//     both read consistent numbers (no "primitive sees its
//     own IR" clobber problem).
//   - test_issue_375: verifies the field values on known
//     workloads.
//
// The "compact projection" here is a *baseline estimate*
// (variable-length: 2-byte header + 4 bytes per used operand
// rounded to 4 bytes), not a shipped encoding. The follow-up
// #375 Slice B (compact dual view) will define the actual
// production encoding; this estimate is enough to validate
// the ≥30% size-reduction AC1.
export struct IRStatsSnapshot {
    std::uint64_t total_instructions = 0;
    std::uint64_t total_functions = 0;
    std::uint64_t total_blocks = 0;
    // Operand count distribution: index = operand count (0..4),
    // value = how many instructions use that many operands.
    std::array<std::uint64_t, 5> operand_count_distribution = {0, 0, 0, 0, 0};
    // Opcode histogram: index = IROpcode enum value, value = count.
    // 54 opcodes today (see kOpcodeInfo).
    std::array<std::uint64_t, 54> opcode_histogram = {};
    std::uint64_t operands_used_sum = 0;
    // AoS layout: 40 bytes per IRInstruction (1 opcode + 16 ops
    // + 4 src + 4 type + 4 shape + 1 linear + 3 pad + 4 adt + 4
    // narrow + 1 marker = 40). Verified by counting fields in
    // IRInstruction; matches sizeof on aarch64.
    static constexpr std::uint64_t AOS_BYTES_PER_INSTRUCTION = 40;
    static constexpr std::uint64_t PADDING_BYTES_PER_INSTRUCTION = 3;
    std::uint64_t aos_bytes_total = 0;
    std::uint64_t padding_bytes_total = 0;
    std::uint64_t unused_operand_bytes_total = 0;
    // Compact projection: variable-length (2-byte header +
    // 4 bytes per used operand, rounded to 4-byte alignment).
    // Metadata sidecar (type_id, shape_id, adt_variant_id,
    // narrow_evidence, source_marker, linear_state) lives in
    // a separate column that passes touch but the interpreter
    // switch dispatch doesn't.
    std::uint64_t compact_bytes_projection = 0;
    // compact / aos in basis points (0-10000). 3000 bp = compact
    // is 30% of aos (i.e. 70% reduction). The #375 AC is
    // "≥30% size reduction" so a ratio ≤ 7000 bp is a pass.
    std::uint64_t compact_ratio_bp = 0;
};

export inline IRStatsSnapshot compute_ir_stats(const IRModule& mod) {
    IRStatsSnapshot s;
    s.total_functions = mod.functions.size();
    for (const auto& func : mod.functions) {
        for (const auto& block : func.blocks) {
            ++s.total_blocks;
            for (const auto& instr : block.instructions) {
                ++s.total_instructions;
                auto op_idx = static_cast<std::size_t>(instr.opcode);
                if (op_idx < s.opcode_histogram.size()) {
                    ++s.opcode_histogram[op_idx];
                }
                std::uint8_t used = 0;
                if (op_idx < 54) {
                    // Trust kOpcodeInfo for known opcodes (Branch etc.
                    // put target IDs in operands that can be 0 — the
                    // "count non-zero trailing operands" heuristic
                    // would miscount them).
                    used = kOpcodeInfo[op_idx].operand_count;
                } else {
                    // Out-of-range opcode: fall back to a trailing-
                    // non-zero heuristic.
                    if (instr.operands[0] != 0)
                        used = std::max<std::uint8_t>(used, 1);
                    if (instr.operands[1] != 0)
                        used = std::max<std::uint8_t>(used, 2);
                    if (instr.operands[2] != 0)
                        used = std::max<std::uint8_t>(used, 3);
                    if (instr.operands[3] != 0)
                        used = std::max<std::uint8_t>(used, 4);
                }
                if (used > 4)
                    used = 4;
                s.operand_count_distribution[used] += 1;
                s.operands_used_sum += used;
            }
        }
    }
    s.aos_bytes_total = s.total_instructions * IRStatsSnapshot::AOS_BYTES_PER_INSTRUCTION;
    s.padding_bytes_total = s.total_instructions * IRStatsSnapshot::PADDING_BYTES_PER_INSTRUCTION;
    s.unused_operand_bytes_total = (s.total_instructions * 4u - s.operands_used_sum) * 4u;
    for (std::size_t i = 0; i < 5; ++i) {
        std::uint64_t per_inst = 2 + static_cast<std::uint64_t>(i) * 4;
        per_inst = (per_inst + 3) & ~std::uint64_t(3);
        s.compact_bytes_projection += per_inst * s.operand_count_distribution[i];
    }
    s.compact_ratio_bp =
        s.aos_bytes_total ? (s.compact_bytes_projection * 10000u / s.aos_bytes_total) : 0;
    return s;
}

} // namespace aura::ir
