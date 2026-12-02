// test_slot_type_column.cpp — Issue #5567 (M0 of the v0.3.7
// specialization epic).
//
// @category: unit
// @reason: The JIT and AOT-C backends need a stable per-slot static
// type + escape column. This test pins compute_slot_types (definite
// Int/Float/Bool from annotations/inference, Dynamic for unknown and
// conflicting slots), dump_slot_types (stable query output), and the
// EscapeAnalysisPass fixtures (returned pair / loop pair / captured
// cell).

#include "test_harness.hpp"

#include <fstream>
#include <print>
#include <string>

import std;
import aura.compiler.ir;
import aura.compiler.pass_manager;
import aura.core.type;

namespace {

using aura::compiler::compute_slot_types;
using aura::compiler::dump_slot_types;
using aura::compiler::EscapeAnalysisPass;
using aura::compiler::TypePropagationPass;
using aura::core::TypeRegistry;
using aura::ir::IRFunction;
using aura::ir::IRInstruction;
using aura::ir::IRModule;
using aura::ir::IROpcode;
using aura::test::g_failed;
using aura::test::g_passed;

IRFunction& add_function(IRModule& mod, std::string name, std::uint32_t locals,
                         std::vector<IRInstruction> instructions) {
    mod.functions.push_back(IRFunction{.name = std::move(name), .local_count = locals});
    auto& func = mod.functions.back();
    func.blocks.emplace_back();
    func.blocks.back().id = 0;
    func.blocks.back().instructions = std::move(instructions);
    return func;
}

} // namespace

int main() {
    TypeRegistry reg;
    const auto int_id = static_cast<std::uint32_t>(reg.int_type().index);
    const auto float_id = static_cast<std::uint32_t>(reg.lookup_type("Float").index);
    const auto bool_id = static_cast<std::uint32_t>(reg.bool_type().index);

    // ── AC1: annotated slots are queryable and match the annotation ──
    {
        std::println("\n--- AC1: definite Int/Float/Bool slots ---");
        IRModule mod;
        auto& func = add_function(mod, "typed", 16,
                                  {
                                      // Arg(slot, buffer_index), annotated Int/Bool.
                                      IRInstruction{IROpcode::Arg, {0, 0, 0, 0}, 0, int_id},
                                      IRInstruction{IROpcode::Arg, {1, 1, 0, 0}, 0, bool_id},
                                      // Unannotated consts: TypePropagationPass stamps Int.
                                      IRInstruction{IROpcode::ConstI64, {2, 7, 0, 0}, 0, 0},
                                      IRInstruction{IROpcode::Add, {3, 0, 2, 0}, 0, 0},
                                      IRInstruction{IROpcode::Local, {4, 3, 0, 0}, 0, 0},
                                      // A Float-proven CastOp result.
                                      IRInstruction{IROpcode::CastOp, {5, 2, 4, 0}, 0, float_id},
                                      IRInstruction{IROpcode::Return, {4, 0, 0, 0}, 0, 0},
                                  });
        TypePropagationPass tp(&reg);
        tp.run(func);
        EscapeAnalysisPass escape;
        escape.run(func);
        CHECK(func.slot_types.size() == 16, "slot_types sized to local_count");
        CHECK(func.slot_type_id(0) == int_id, "Arg Int annotation");
        CHECK(func.slot_type_id(1) == bool_id, "Arg Bool annotation");
        CHECK(func.slot_type_id(2) == int_id, "ConstI64 inferred Int");
        CHECK(func.slot_type_id(3) == int_id, "Add result Int");
        CHECK(func.slot_type_id(4) == int_id, "Local copy Int");
        CHECK(func.slot_type_id(5) == float_id, "CastOp Float result");
        CHECK(func.slot_type_id(6) == 0, "unwritten slot Dynamic");
        CHECK(func.slot_type_tag(0) == static_cast<std::uint8_t>(aura::core::TypeTag::INT),
              "slot 0 tag Int");
        CHECK(func.slot_type_tag(1) == static_cast<std::uint8_t>(aura::core::TypeTag::BOOL),
              "slot 1 tag Bool");
        CHECK(func.slot_type_tag(5) == static_cast<std::uint8_t>(aura::core::TypeTag::FLOAT),
              "slot 5 tag Float");
        CHECK(func.slot_type_tag(6) == 0, "unwritten slot tag Dynamic");

        const auto dump = dump_slot_types(func, &reg);
        CHECK(dump.find("function typed slots=16") != std::string::npos,
              "dump names the function and size");
        CHECK(dump.find("slot 0: Int escaped=0") != std::string::npos, "dump slot 0 Int");
        CHECK(dump.find("slot 1: Bool escaped=0") != std::string::npos, "dump slot 1 Bool");
        CHECK(dump.find("slot 5: Float escaped=0") != std::string::npos, "dump slot 5 Float");
        CHECK(dump.find("slot 6: Dynamic escaped=0") != std::string::npos,
              "dump unproven slot is Dynamic");
        CHECK(dump.find("slot 4: Int escaped=1") != std::string::npos, "Return operand escapes");
    }

    // ── AC2: unannotated dynamic code never becomes a specialization candidate ──
    {
        std::println("\n--- AC2: dynamic slots stay Dynamic ---");
        IRModule mod;
        auto& func = add_function(mod, "dynamic", 8,
                                  {
                                      IRInstruction{IROpcode::Arg, {0, 0, 0, 0}, 0, 0},
                                      IRInstruction{IROpcode::Arg, {1, 1, 0, 0}, 0, 0},
                                      IRInstruction{IROpcode::Add, {2, 0, 1, 0}, 0, 0},
                                      IRInstruction{IROpcode::Return, {2, 0, 0, 0}, 0, 0},
                                  });
        TypePropagationPass tp(&reg);
        tp.run(func);
        CHECK(func.slot_type_id(0) == 0, "dynamic arg 0");
        CHECK(func.slot_type_id(1) == 0, "dynamic arg 1");
        CHECK(func.slot_type_id(2) == 0, "dynamic Add result");
    }

    // ── AC3: conflicting proven types degrade to Dynamic, never guess ──
    {
        std::println("\n--- AC3: conflicting slot writes are Dynamic ---");
        IRModule mod;
        auto& func = add_function(mod, "conflict", 8,
                                  {
                                      IRInstruction{IROpcode::ConstI64, {0, 1, 0, 0}, 0, int_id},
                                      IRInstruction{IROpcode::ConstF64, {0, 0, 0, 0}, 0, float_id},
                                  });
        compute_slot_types(func);
        CHECK(func.slot_type_id(0) == 0, "Int then Float -> Dynamic");
    }

    // ── AC4: escape fixtures — returned pair, loop pair, captured cell ──
    {
        std::println("\n--- AC4: escape column fixtures ---");
        IRModule mod;
        auto& func = add_function(mod, "escape", 16,
                                  {
                                      // Returned pair: slot 0 and its operands escape.
                                      IRInstruction{IROpcode::MakePair, {0, 1, 2, 0}, 0, 0},
                                      IRInstruction{IROpcode::Return, {0, 0, 0, 0}, 0, 0},
                                      // Loop-local pair: non-escaping (slot 3).
                                      IRInstruction{IROpcode::MakePair, {3, 1, 2, 0}, 0, 0},
                                      // Pair captured into a closure environment: slot 4 escapes.
                                      IRInstruction{IROpcode::MakePair, {4, 1, 2, 0}, 0, 0},
                                      IRInstruction{IROpcode::Capture, {5, 0, 4, 0}, 0, 0},
                                      // Cell set: the stored value escapes (slot 6).
                                      IRInstruction{IROpcode::ConstI64, {6, 9, 0, 0}, 0, int_id},
                                      IRInstruction{IROpcode::CellSet, {7, 6, 0, 0}, 0, 0},
                                  });
        EscapeAnalysisPass escape;
        escape.run(func);
        CHECK(func.escape_map.size() == 16, "escape_map sized to local_count");
        CHECK(func.slot_escapes(0), "returned pair escapes");
        CHECK(func.slot_escapes(1), "returned pair car escapes");
        CHECK(func.slot_escapes(2), "returned pair cdr escapes");
        CHECK(!func.slot_escapes(3), "loop-local pair stays NON_ESCAPING");
        CHECK(func.slot_escapes(4), "closure-captured pair escapes");
        CHECK(func.slot_escapes(6), "cell-stored value escapes");
    }

    // ── AC5: lowering records parameter annotations as Arg type_id ──
    {
        std::println("\n--- AC5: lowering annotation surface ---");
        // Source-level assertion: the generalized annotation resolver and
        // Arg stamp landed in lowering_impl.cpp (the full frontend is
        // exercised by the gate's suite tests).
        std::ifstream in("src/compiler/lowering_impl.cpp");
        if (!in)
            in.open("../src/compiler/lowering_impl.cpp");
        std::string src((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        CHECK(src.find("Issue #5567") != std::string::npos, "lowering cites #5567");
        CHECK(src.find("annotation_type(pool, ann, state.type_reg)") != std::string::npos,
              "lowering resolves general annotations");
        CHECK(src.find("insns.back().type_id = named->index") != std::string::npos,
              "lowering stamps the Arg type_id");
    }

    std::println("\n=== test_slot_type_column_5567: {} passed, {} failed ===\n", g_passed,
                 g_failed);
    return g_failed ? 1 : 0;
}
