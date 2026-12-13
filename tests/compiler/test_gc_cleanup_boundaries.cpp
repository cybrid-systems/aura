// @category: unit
// @reason: Issue #5931 — cleanup and boundary fixes: the dead
// compact_pairs()/compact_strings() movers and their pair/string remap tables
// are gone; heap_budget::parse_bytes no longer wraps on overflow; the cgroup
// limit comes from the process's own v2 path, walking parents for the
// smallest memory.max; AURA_GC_CONCURRENT is documented as the PARALLEL-mark
// alias it is, with AURA_GC_PARALLEL_MARK as the new name.
//
//   AC1: parse_bytes rejects overflow (digits and shifts) instead of wrapping.
//   AC2: /proc/self/cgroup "0::" path parsing and the ancestor walk pick the
//        smallest limit (nested 256M over parent 512M over root 8G).
//   AC3: the dead pair/string movers and remaps are gone from the sources.
//   AC4: the parallel-mark knob exists and the old name is an alias.

#include "test_harness.hpp"

#include "core/heap_budget.hh"

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <print>
#include <string>
#include <system_error>
#include <unistd.h>

import std;
import aura.core.ast;
import aura.compiler.evaluator;
import aura.compiler.service;
import aura.compiler.value;

namespace {

using aura::test::g_failed;
using aura::test::g_passed;
namespace hb = aura::heap_budget;

std::string read_source(const char* rel) {
    const std::string rels(rel);
#ifdef AURA_SOURCE_DIR
    {
        std::ifstream in(std::string(AURA_SOURCE_DIR) + "/" + rels);
        if (in)
            return std::string((std::istreambuf_iterator<char>(in)),
                               std::istreambuf_iterator<char>());
    }
#endif
    std::ifstream in(rels);
    if (!in)
        return {};
    return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

void write_text(const std::filesystem::path& path, const char* text) {
    std::ofstream out(path, std::ios::trunc);
    out << text;
}

void ac5931_parse_bytes_rejects_overflow() {
    std::println("\n--- #5931 AC1: parse_bytes overflow is invalid ---");
    CHECK(hb::parse_bytes("1M") == (1ull << 20U), "5931: 1M");
    CHECK(hb::parse_bytes("512k") == (512ull << 10U), "5931: 512k");
    CHECK(hb::parse_bytes("18446744073709551615") == UINT64_MAX,
          "5931: the largest valid digit string parses");
    CHECK(hb::parse_bytes("18446744073709551616") == 0,
          "5931: a 20-digit value past the limit is invalid");
    CHECK(hb::parse_bytes("99999999999999999999G") == 0,
          "5931: a huge digit string with a suffix is invalid");
    CHECK(hb::parse_bytes("17179869184G") == 0, "5931: shifting past 64 bits is invalid");
    CHECK(hb::parse_bytes("max") == 0, "5931: max stays unset");
}

void ac5931_cgroup_path_and_ancestors() {
    std::println("\n--- #5931 AC2: cgroup v2 path and ancestor minimum ---");
    CHECK(hb::parse_cgroup_v2_path("1:name=systemd:/x\n0::/a/b\n4:cpu:/y\n") == "/a/b",
          "5931: parses the 0:: line");
    CHECK(hb::parse_cgroup_v2_path("1:name=systemd:/x\n").empty(), "5931: no v2 line is empty");

    namespace fs = std::filesystem;
    const fs::path base =
        fs::temp_directory_path() / ("aura_cgroup_5931_" + std::to_string(::getpid()));
    std::error_code ec;
    fs::remove_all(base, ec);
    fs::create_directories(base / "a" / "b", ec);
    CHECK(!ec, "5931: temp cgroup tree created");
    write_text(base / "memory.max", "8G");
    write_text(base / "a" / "memory.max", "512M");
    write_text(base / "a" / "b" / "memory.max", "256M");

    const auto root = base.string();
    CHECK(hb::cgroup_v2_limit(root, "/a/b") == (256ull << 20U),
          "5931: the nested 256M limit wins over 512M/8G");
    fs::remove(base / "a" / "b" / "memory.max", ec);
    CHECK(hb::cgroup_v2_limit(root, "/a/b") == (512ull << 20U),
          "5931: the parent 512M limit is used when the leaf is absent");
    write_text(base / "a" / "memory.max", "max");
    write_text(base / "a" / "b" / "memory.max", "max");
    write_text(base / "memory.max", "max");
    CHECK(hb::cgroup_v2_limit(root, "/a/b") == 0, "5931: an unlimited chain reports unset");
    fs::remove_all(base, ec);
}

void ac5931_compact_code_is_gone() {
    std::println("\n--- #5931 AC3: the dead pair/string movers are gone ---");
    const auto gc = read_source("src/compiler/evaluator_gc.cpp");
    const auto ixx = read_source("src/compiler/evaluator.ixx");
    CHECK(!gc.empty() && !ixx.empty(), "5931: sources are readable");
    CHECK(gc.find("Evaluator::compact_pairs") == std::string::npos,
          "5931: compact_pairs definition removed");
    CHECK(gc.find("Evaluator::compact_strings") == std::string::npos,
          "5931: compact_strings definition removed");
    CHECK(ixx.find("std::size_t compact_pairs(") == std::string::npos,
          "5931: compact_pairs declaration removed");
    CHECK(ixx.find("std::size_t compact_strings(") == std::string::npos,
          "5931: compact_strings declaration removed");
    CHECK(ixx.find("resolve_pair(") == std::string::npos, "5931: the pair remap accessor removed");
    CHECK(ixx.find("resolve_string(") == std::string::npos,
          "5931: the string remap accessor removed");
}

void ac5931_parallel_mark_name() {
    std::println("\n--- #5931 AC4: AURA_GC_PARALLEL_MARK with the old alias ---");
    const auto table = read_source("src/core/runtime_config_table.inc");
    const auto gc = read_source("src/compiler/evaluator_gc.cpp");
    CHECK(table.find("AURA_GC_PARALLEL_MARK") != std::string::npos,
          "5931: the parallel-mark knob is declared");
    CHECK(table.find("Compatibility alias for AURA_GC_PARALLEL_MARK") != std::string::npos,
          "5931: the old name is documented as an alias");
    CHECK(gc.find("Key::AURA_GC_PARALLEL_MARK") != std::string::npos,
          "5931: the reader prefers the new name");
}

} // namespace

int run_test_gc_cleanup_boundaries() {
    std::println("=== Issue #5931: GC cleanup and boundaries ===");
    ac5931_parse_bytes_rejects_overflow();
    ac5931_cgroup_path_and_ancestors();
    ac5931_compact_code_is_gone();
    ac5931_parallel_mark_name();
    std::println("\n=== Results: {} passed, {} failed ===", g_passed, g_failed);
    return g_failed ? 1 : 0;
}

#ifndef AURA_ISSUE_BATCH_MEMBER
int main() {
    return run_test_gc_cleanup_boundaries();
}
#endif
