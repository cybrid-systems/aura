// @category: unit
// @reason: Issue #5662 P0-3 — TypeRegistry checkpoint/reclaim_to and the
// entry-arena rewind. A checkpoint must restore entries, the intern index,
// the name index, and the arena bytes; a generation change (compact) or a
// stale reclaim epoch must refuse instead of reclaiming newer entries.
// Issue #5663 AC: reusable-prefix reclaim restores bytes AND chunk count
// across repeated offload cycles, and never bumps the generation (#5633).
// Issue #5665: kPredefinedCount must match the 10 constructor registrations.
// Issue #5666: occurrence TypeIds carry the live registry generation, so
// tag_of/name_of resolve them (including after compact).

#include "test_harness.hpp"

#include <cstdint>
#include <print>
#include <vector>

import std;
import aura.core.ast;
import aura.core.type;
import aura.core.type_arena;
import aura.diag;
import aura.compiler.type_checker;

namespace {

using aura::core::TypeEntryArena;
using aura::core::TypeId;
using aura::core::TypeRegistry;
using aura::core::TypeTag;

void checkpoint_round_trip() {
    TypeRegistry reg;
    const auto size0 = reg.size();
    const auto bytes0 = reg.arena_bytes_used();
    const auto chunks0 = reg.arena_chunk_count();
    const auto intern0 = reg.intern_size();
    const auto names0 = reg.name_index_size();
    const auto cp = reg.checkpoint();
    CHECK(cp.size == size0, "checkpoint captures size");
    CHECK(cp.generation == reg.generation(), "checkpoint captures generation");
    CHECK(cp.arena.bytes_used == bytes0, "checkpoint captures arena bytes");

    auto named = reg.register_type(TypeTag::VARIANT, "CheckpointProbe");
    auto fn = reg.register_func({reg.int_type()}, reg.int_type());
    auto var = reg.make_var("__checkpoint_probe");
    CHECK(named.valid() && fn.valid() && var.valid(), "probe entries registered");
    CHECK(reg.size() > size0, "entries grew");
    CHECK(reg.arena_bytes_used() > bytes0, "arena grew");
    CHECK(reg.lookup_type("CheckpointProbe") == named, "name lookup sees probe");

    const auto before = static_cast<std::uint32_t>(reg.size());
    const auto reclaimed = reg.reclaim_to(cp);
    CHECK(reclaimed == before - cp.size, "reclaim count is the entry delta");
    CHECK(reg.size() == size0, "entries restored");
    CHECK(reg.arena_bytes_used() == bytes0, "arena bytes restored");
    CHECK(reg.arena_chunk_count() == chunks0, "arena chunks restored");
    CHECK(reg.arena_capacity() >= reg.arena_bytes_used(), "arena capacity is not below used");
    CHECK(reg.intern_size() == intern0, "intern index restored");
    CHECK(reg.name_index_size() == names0, "name index restored");
    CHECK(!reg.lookup_type("CheckpointProbe").valid(), "name lookup no longer sees probe");
    CHECK(reg.tag_of(named) == TypeTag::DYNAMIC, "reclaimed TypeId fails closed");
}

void compact_refuses_old_checkpoint() {
    TypeRegistry reg;
    auto cp = reg.checkpoint();
    reg.make_var("__pre_compact_var");
    reg.compact();
    const auto size_after_compact = reg.size();
    CHECK(reg.reclaim_to(cp) == 0, "checkpoint from the old generation is refused");
    CHECK(reg.size() == size_after_compact, "refused reclaim leaves entries alone");
    CHECK(reg.reclaim_refused_total() >= 1, "refusal is counted");
}

void reusable_prefix_reclaims() {
    TypeRegistry reg;
    reg.note_reusable_prefix();
    const auto size0 = reg.size();
    const auto bytes0 = reg.arena_bytes_used();
    const auto chunks0 = reg.arena_chunk_count();
    const auto intern0 = reg.intern_size();
    const auto gen0 = reg.generation();
    // Issue #5663: every offload job registers types above the primitive
    // prefix and reclaims them on recycle. The arena must return to the
    // same mark each time instead of ratcheting bytes/chunks upward.
    for (int round = 0; round < 3; ++round) {
        for (int i = 0; i < 16; ++i)
            (void)reg.make_var("__prefix_probe_" + std::to_string(round) + "_" + std::to_string(i));
        CHECK(reg.size() > size0, "prefix probe entries grew");
        const auto reclaimed = reg.reclaim_above_prefix();
        CHECK(reclaimed > 0, "prefix reclaim returns a count");
        CHECK(reg.size() == size0, "prefix size restored");
        CHECK(reg.arena_bytes_used() == bytes0, "prefix arena bytes restored");
        CHECK(reg.arena_chunk_count() == chunks0, "prefix arena chunks restored");
        CHECK(reg.intern_size() == intern0, "prefix intern restored");
        CHECK(reg.generation() == gen0, "prefix reclaim keeps the generation (#5633)");
    }
}

void overlay_scratch_registry() {
    TypeRegistry base;
    const auto global_func = base.register_func({base.int_type()}, base.int_type());
    TypeRegistry overlay(base, TypeRegistry::kScratchIndexBase);
    TypeRegistry::ReadGuard guard(base);

    // A structure that already exists globally interns to the global id.
    const auto same = overlay.register_func({overlay.int_type()}, overlay.int_type());
    CHECK(same.index == global_func.index, "overlay reuses a matching global func");

    const auto scratch = overlay.register_func({overlay.int_type()}, overlay.string_type());
    CHECK(scratch.index >= TypeRegistry::kScratchIndexBase, "new overlay entry is scratch");
    CHECK(overlay.contains(scratch.index), "overlay contains its scratch entry");
    CHECK(overlay.contains(global_func.index), "overlay contains base entries");
    CHECK(overlay.tag_of(scratch) == TypeTag::FUNC, "scratch entry dispatches");
    CHECK(overlay.lookup_type("Int").index == 1, "overlay lookup falls through to base");

    const auto cp = overlay.checkpoint();
    const auto local = overlay.make_var("__overlay_probe");
    CHECK(overlay.reclaim_to(cp) == 1, "overlay reclaims only its own tail");
    CHECK(!overlay.contains(local.index), "reclaimed scratch id is gone");
    CHECK(overlay.contains(scratch.index), "entry before the checkpoint survives");
}

// Issue #5665: the constructor registers 10 predefined types (Any, Int,
// Bool, String, Void, Type, Vector, Float, Pair, Hash). kPredefinedCount
// must match, or stats:get reports Hash as a user type.
// Issue #5666: the last_occurrence_vars_ collection used to rebuild
// TypeIds from the flat column with only .index set (generation 0), so
// tag_of / name_of / is_var failed closed. The collection now carries the
// registry generation (and maps through the TypeSink).
void occurrence_generation_is_current() {
    using aura::ast::FlatAST;
    using aura::ast::MutationRecord;
    using aura::ast::StringPool;
    using aura::compiler::TypeChecker;
    using aura::diag::DiagnosticCollector;

    TypeRegistry reg;
    TypeChecker tc(reg);
    DiagnosticCollector diag;
    StringPool pool;
    FlatAST flat;
    MutationRecord rec;

    constexpr auto kOcc = static_cast<std::uint8_t>(FlatAST::DirtyReason::kOccurrenceDirty);
    auto cond = flat.add_variable(pool.intern("c5666"));
    auto then_v = flat.add_literal(1);
    auto else_v = flat.add_literal(0);
    auto ifn = flat.add_if(cond, then_v, else_v);
    auto def = flat.add_define(pool.intern("f5666"), ifn);
    flat.root = def;
    flat.mark_dirty(ifn, kOcc);
    flat.mark_occurrence_stale(ifn);
    rec.target_node = def;
    rec.mutation_id = 1;

    (void)tc.infer_flat_partial(flat, pool, rec, diag);
    const auto& vars = tc.last_occurrence_vars();
    CHECK(!vars.empty(), "5666: occurrence target ids collected");
    // tag_of/name_of fail closed to Dynamic / "<invalid>" for a TypeId whose
    // generation is not current, so a non-Dynamic tag proves the id is live.
    for (const auto& t : vars) {
        CHECK(reg.tag_of(t) != aura::core::TypeTag::DYNAMIC || t.index == 0,
              "5666: occurrence TypeId generation is current");
        CHECK(reg.name_of(t) != "<invalid>", "5666: occurrence TypeId resolves");
    }
    // Generation != 1: compact bumps it. Rebuilding from the flat column
    // must use the live generation; a zero-generation TypeId stays stale.
    reg.compact();
    const auto raw = static_cast<std::uint32_t>(flat.get(ifn).type_id);
    if (raw != 0) {
        CHECK(reg.tag_of(TypeId{raw, reg.generation()}) != aura::core::TypeTag::DYNAMIC,
              "5666: current-generation rebuild resolves");
        CHECK(reg.tag_of(TypeId{raw, 0}) == aura::core::TypeTag::DYNAMIC,
              "5666: zero-generation rebuild fails closed");
    }
}

void predefined_count_matches_constructor() {
    CHECK(TypeRegistry::kPredefinedCount == 10, "5665: predefined count is 10");
    TypeRegistry reg;
    CHECK(reg.size() == TypeRegistry::kPredefinedCount,
          "5665: fresh registry size is the predefined count");
    CHECK(reg.lookup_type("Hash").valid(), "5665: Hash is predefined");
    reg.compact();
    CHECK(reg.size() == TypeRegistry::kPredefinedCount,
          "5665: compact restores the predefined count");
    CHECK(reg.lookup_type("Hash").valid(), "5665: Hash survives compact");
}

void arena_mark_rewind() {
    TypeEntryArena arena;
    struct Probe {
        int value = 0;
    };
    const auto mark = arena.mark();
    const auto bytes0 = arena.bytes_used();
    auto* a = arena.allocate(Probe{1});
    auto* b = arena.allocate(Probe{2});
    CHECK(arena.bytes_used() > bytes0, "arena uses bytes after allocate");
    arena.destroy(a);
    arena.destroy(b);
    arena.rewind(mark);
    CHECK(arena.bytes_used() == bytes0, "rewind restores bytes");
}

} // namespace

int main() {
    checkpoint_round_trip();
    compact_refuses_old_checkpoint();
    overlay_scratch_registry();
    reusable_prefix_reclaims();
    predefined_count_matches_constructor();
    occurrence_generation_is_current();
    arena_mark_rewind();
    std::println("test_type_registry_checkpoint: {} passed, {} failed", aura::test::g_passed,
                 aura::test::g_failed);
    return aura::test::g_failed == 0 ? 0 : 1;
}
