// @category: unit
// @reason: Issue #6133 - capacity exhaustion must never look like a legal
// value (void/fixnum 0/empty cause) and narrow packing fields must reject or
// widen values beyond their old bit widths.
//
// Covers:
// - error-cause store upper-1 / upper / upper+1 with AURA_ERROR_STORE_SLOTS
// - JIT pair id exhaustion returns an explicit error ref + counter
// - tag-arity keys wider than 16 bits do not alias smaller arities
// - dirty/tag/site-key packing boundary round-trips and contracts

#include "test_harness.hpp"

#include "compiler/castop_typed_meta.h"
#include "compiler/dce_elided_deopt_meta.h"
#include "compiler/runtime_shared.h"

#include <cstdint>
#include <cstdlib>
#include <cstdio>
#include <string>

import std;
import aura.compiler.service;
import aura.compiler.value;
import aura.compiler.dirty_propagation;
import aura.core.ast;
import aura.diag;

namespace {

using aura::ast::FlatAST;
using aura::ast::NodeTag;
using aura::compiler::CompilerService;
using aura::compiler::dirty::decode_block_dep_node;
using aura::compiler::dirty::decode_block_node;
using aura::compiler::dirty::encode_ast_dep_node;
using aura::compiler::dirty::encode_block_dep_node;
using aura::compiler::dirty::encode_block_node;
using aura::compiler::dirty::encode_fn_node;
using aura::compiler::types::EvalValue;
using aura::compiler::types::is_error;
using aura::compiler::types::make_void;
using aura::diag::ErrorKind;
using aura::test::g_failed;
using aura::test::g_passed;

extern "C" std::int64_t aura_alloc_pair(std::int64_t car, std::int64_t cdr);
extern "C" std::int64_t aura_alloc_float(double value);
extern "C" std::int64_t aura_alloc_string_len(const char* bytes, std::size_t len);

void run_pack_boundaries() {
    std::println("\n--- #6133 AC3: narrow packing boundaries ---");
    {
        const auto node = encode_block_node(0x7FFFu, 0xFFFFu);
        const auto [func_idx, block_idx] = decode_block_node(node);
        CHECK(func_idx == 0x7FFFu && block_idx == 0xFFFFu, "6133: max block node round-trips");
        CHECK(!aura::compiler::dirty::is_fn_node(node), "6133: max block node keeps bit31 clear");
    }
    {
        const auto dep = encode_block_dep_node(0x7FFFu, 0x7Fu, 0xFFu);
        const auto d = decode_block_dep_node(dep);
        CHECK(d.caller_slot == 0x7FFFu && d.func_idx == 0x7Fu && d.block_idx == 0xFFu,
              "6133: max block-dep node round-trips");
    }
    CHECK(aura::compiler::dirty::decode_fn_slot(encode_fn_node(0x7FFFFFFFu)) == 0x7FFFFFFFu,
          "6133: max fn node slot round-trips");
    CHECK(aura::compiler::dirty::decode_ast_dep_node(encode_ast_dep_node(0x1FFFFFFFu)) ==
              0x1FFFFFFFu,
          "6133: max AST dep node round-trips");
    {
        const auto expected = (static_cast<std::uint64_t>(0x00FFFFFFu) << 40) |
                              (static_cast<std::uint64_t>(0x00FFFFFFu) << 16) | 0xFFFFu;
        CHECK(aura::compiler::castop_meta::make_site_key(0x00FFFFFFu, 0x00FFFFFFu, 0xFFFFu) ==
                  expected,
              "6133: castop site key max width exact");
        CHECK(aura::compiler::dce_deopt::make_site_key(0x00FFFFFFu, 0x00FFFFFFu, 0xFFFFu) ==
                  expected,
              "6133: dce site key max width exact");
    }
    {
        FlatAST flat;
        const auto root = flat.add_node(NodeTag::Begin);
        const auto a = flat.add_node(NodeTag::LiteralInt);
        const auto b = flat.add_node(NodeTag::LiteralInt);
        flat.root = root;
        flat.insert_child(root, 0, a);
        flat.insert_child(root, 1, b);
        const auto begin_tag = static_cast<std::uint32_t>(NodeTag::Begin);
        CHECK(flat.find_by_tag_arity(begin_tag, 2, 2).size() == 1,
              "6133: exact arity 2 bucket present");
        // Pre-fix unpack truncated the key to 16 bits: 2 + 65536 aliased 2.
        CHECK(flat.find_by_tag_arity(begin_tag, 2u + 65536u, 2u + 65536u).empty(),
              "6133: arity > 65535 does not alias arity 2");
        CHECK(flat.find_by_tag_arity(begin_tag, 65536u, 65538u).empty(),
              "6133: >16-bit arity range does not match small buckets");
    }
}

void run_error_store_child() {
    std::println("\n--- #6133 AC2: error-cause store upper-1 / upper / upper+1 ---");
    CompilerService cs;
    auto& ev = cs.evaluator();
    for (int i = 0; i < 2; ++i) {
        const auto err = ev.make_typed_error("probe", ErrorKind::TypeError);
        CHECK(ev.soft_error_message(err) == "probe", "6133: error below capacity keeps cause");
        CHECK(ev.primitive_error_exhausted_total() == 0, "6133: no exhaustion below cap");
    }
    const auto at_cap = ev.make_typed_error("probe", ErrorKind::TypeError);
    CHECK(ev.soft_error_message(at_cap) == "probe", "6133: error at capacity keeps cause");
    CHECK(ev.primitive_error_exhausted_total() == 0, "6133: at-capacity is not exhaustion");

    const auto over = ev.make_typed_error("probe", ErrorKind::TypeError);
    const auto msg = ev.soft_error_message(over);
    CHECK(msg.find("resource exhausted") != std::string::npos,
          "6133: upper+1 returns explicit resource-exhausted error cause");
    CHECK(msg.find("error-cause store") != std::string::npos,
          "6133: exhaustion cause names the store");
    CHECK(ev.primitive_error_exhausted_total() == 1, "6133: exhaustion counter increments");
    CHECK(is_error(over), "6133: overflow remains an error value");

    const auto over2 = ev.make_typed_error("probe", ErrorKind::TypeError);
    CHECK(is_error(over2), "6133: repeated overflow stays an explicit error");
    CHECK(ev.primitive_error_exhausted_total() == 2, "6133: repeated exhaustion counted");
}

void run_float_pool_child() {
    std::println("\n--- #6133 AC2: float pool exhaustion returns explicit error ---");
    CompilerService cs;
    auto& ev = cs.evaluator();
    std::int64_t raw_error = 0;
    std::size_t ok = 0;
    for (int i = 0; i < 32; ++i) {
        const auto raw = aura_alloc_float(1.0e300 + i * 0.1234567);
        if (is_error(EvalValue{raw})) {
            raw_error = raw;
            break;
        }
        ++ok;
    }
    CHECK(ok == 4, "6133: float pool cap admits exactly four boxed slots");
    CHECK(is_error(EvalValue{raw_error}), "6133: float pool exhaustion is an explicit error");
    CHECK(EvalValue{raw_error}.val != make_void().val, "6133: float pool exhaustion is not void");
    CHECK(aura_float_pool_capacity_exhausted_total() > 0,
          "6133: float pool exhaustion counter increments");
    CHECK(ev.soft_error_message(EvalValue{raw_error}).find("resource exhausted") !=
              std::string::npos,
          "6133: float pool exhaustion has explicit resource-exhausted cause");
}

void run_jit_string_pool_child() {
    std::println("\n--- #6133 AC2: JIT string pool exhaustion returns explicit error ---");
    CompilerService cs;
    auto& ev = cs.evaluator();
    std::int64_t raw_error = 0;
    std::size_t ok = 0;
    for (int i = 0; i < 32; ++i) {
        const std::string text = "cap-str-" + std::to_string(i);
        const auto raw = aura_alloc_string_len(text.data(), text.size());
        if (is_error(EvalValue{raw})) {
            raw_error = raw;
            break;
        }
        ++ok;
    }
    CHECK(ok == 4, "6133: JIT string pool cap admits exactly four slots");
    CHECK(is_error(EvalValue{raw_error}), "6133: JIT string pool exhaustion is an explicit error");
    CHECK(EvalValue{raw_error}.val != make_void().val,
          "6133: JIT string pool exhaustion is not void");
    CHECK(aura_jit_string_pool_capacity_exhausted_total() > 0,
          "6133: JIT string pool exhaustion counter increments");
    CHECK(ev.soft_error_message(EvalValue{raw_error}).find("resource exhausted") !=
              std::string::npos,
          "6133: JIT string pool exhaustion has explicit resource-exhausted cause");
}

void run_pair_child() {
    std::println("\n--- #6133 AC2: pair id exhaustion returns explicit error ---");
    CompilerService cs;
    auto& ev = cs.evaluator();
    std::int64_t raw_error = 0;
    std::size_t ok = 0;
    for (int i = 0; i < 256; ++i) {
        const auto raw = aura_alloc_pair(1, 2);
        if (is_error(EvalValue{raw})) {
            raw_error = raw;
            break;
        }
        CHECK(EvalValue{raw}.val != make_void().val,
              "6133: pair allocation never yields void on success");
        ++ok;
    }
    CHECK(ok > 0, "6133: small capped pair table admits some pairs before cap");
    CHECK(raw_error != 0, "6133: capped pair allocation returns an error");
    CHECK(is_error(EvalValue{raw_error}), "6133: exhausted pair allocation is an error value");
    CHECK(EvalValue{raw_error}.val != static_cast<std::int64_t>(0),
          "6133: exhausted pair allocation is not fixnum 0");
    CHECK(aura_pair_capacity_exhausted_total() > 0,
          "6133: pair capacity exhaustion counter increments");
    const auto msg = ev.soft_error_message(EvalValue{raw_error});
    CHECK(msg.find("resource exhausted") != std::string::npos,
          "6133: pair exhaustion error has explicit resource-exhausted cause");
}

int run_child_mode(const char* mode) {
    if (std::string_view(mode) == "error")
        run_error_store_child();
    else if (std::string_view(mode) == "pair")
        run_pair_child();
    else if (std::string_view(mode) == "float")
        run_float_pool_child();
    else if (std::string_view(mode) == "string")
        run_jit_string_pool_child();
    else
        CHECK(false, "6133: unknown child mode");
    std::println("\n=== #6133 child ({}): {} passed, {} failed ===", mode, g_passed, g_failed);
    return g_failed ? 1 : 0;
}

std::string self_exe(const char* argv0) {
    std::error_code ec;
    const auto resolved = std::filesystem::read_symlink("/proc/self/exe", ec);
    if (!ec && !resolved.empty())
        return resolved.string();
    return argv0 != nullptr ? argv0 : "./test_capacity_exhaustion_explicit_errors";
}

} // namespace

int main(int argc, char** argv) {
    if (const char* child = std::getenv("AURA_CAPACITY_CHILD"))
        return run_child_mode(child);

    std::println("=== Issue #6133: capacity exhaustion & bit-packing boundaries ===");
    run_pack_boundaries();

    const std::string exe = self_exe(argc > 0 ? argv[0] : nullptr);
    {
        const std::string cmd =
            std::format("env AURA_CAPACITY_CHILD=error AURA_ERROR_STORE_SLOTS=4 '{}'", exe);
        CHECK(std::system(cmd.c_str()) == 0, "6133: error-store boundary child passes");
    }
    {
        const std::string cmd =
            std::format("env AURA_CAPACITY_CHILD=pair AURA_PAIR_MAX_IDS=64 '{}'", exe);
        CHECK(std::system(cmd.c_str()) == 0, "6133: pair-id capacity child passes");
    }
    {
        const std::string cmd =
            std::format("env AURA_CAPACITY_CHILD=float AURA_FLOAT_POOL_MAX_SLOTS=4 '{}'", exe);
        CHECK(std::system(cmd.c_str()) == 0, "6133: float-pool capacity child passes");
    }
    {
        const std::string cmd = std::format(
            "env AURA_CAPACITY_CHILD=string AURA_JIT_STRING_POOL_MAX_SLOTS=4 '{}'", exe);
        CHECK(std::system(cmd.c_str()) == 0, "6133: JIT string-pool capacity child passes");
    }

    std::println("\n=== #6133 results: {} passed, {} failed ===", g_passed, g_failed);
    return g_failed ? 1 : 0;
}
