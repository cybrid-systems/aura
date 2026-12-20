// @category: unit
// @reason: Issue #6026 - type/value feedback lattice widening, per-arg value
// state machine, call-target UnitKey + DefineVersion staleness, stable
// serialization and monotonic concurrent widening.

#include "test_harness.hpp"

#include "compiler/jit_assumptions.hh"
#include "compiler/type_feedback.h"
#include "compiler/value_tags.h"

#include <atomic>
#include <cstdint>
#include <print>
#include <thread>
#include <vector>

namespace {
using aura::compiler::feedback::CallTarget;
using aura::compiler::feedback::RowSnapshot;
using aura::compiler::feedback::ValueSample;
using aura::test::g_failed;
using aura::test::g_passed;

RowSnapshot snap_of(const std::string& name, std::vector<RowSnapshot>& all) {
    all = aura::compiler::feedback::snapshot_all();
    for (const auto& row : all) {
        if (row.name == name)
            return row;
    }
    return {};
}

ValueSample tagged_int(std::int64_t n) {
    ValueSample s;
    s.kind = aura::compiler::feedback::kValKindFixnum;
    s.word = static_cast<std::uint64_t>(n) << aura::compiler::types::kFixnumShift;
    return s;
}
} // namespace

int main() {
    namespace fb = aura::compiler::feedback;
    using aura::compiler::jit_assume::DefineVersions;

    // 1. Value profile / lattice: fixnum 1 + constant 8, float -> {fixnum,float},
    //    string -> Other and stop recording.
    fb::reset_name("ut_f6026");
    int key_f = 0;
    auto rec = fb::enter_named(&key_f, "ut_f6026", 2);
    CHECK(rec.on && rec.row != nullptr, "f row created");
    auto row = fb::find_row("ut_f6026");
    CHECK(row != nullptr, "find_row resolves f");
    if (row) {
        const auto s1 = tagged_int(1);
        const auto s8 = tagged_int(8);
        for (int i = 0; i < 1000; ++i) {
            fb::note_arg_profile(row.get(), {0, 0, fb::kFixnum}, &s1);
            fb::note_arg_profile(row.get(), {1, 0, fb::kFixnum}, &s8);
        }
        std::vector<RowSnapshot> all;
        auto snap = snap_of("ut_f6026", all);
        CHECK(snap.arg_lat[0] == fb::kFixnum, "x is fixnum monomorphic");
        CHECK(snap.arg_lat[1] == fb::kFixnum, "k is fixnum monomorphic");
        CHECK(snap.arg_val[0].state == fb::kValStateSingle &&
                  snap.arg_val[0].kind == fb::kValKindFixnum && fb::value_word(snap, 0) == "1",
              "x value single 1");
        CHECK(snap.arg_val[1].state == fb::kValStateSingle && fb::value_word(snap, 1) == "8",
              "k value single 8");
        const auto text_a = fb::render("ut_f6026");
        CHECK(text_a.find("arg0=fixnum") != std::string::npos &&
                  text_a.find("arg1-value=8") != std::string::npos,
              "render reports fixnum x and k=8");

        const ValueSample flt{};
        fb::note_arg_profile(row.get(), {0, 0, fb::kFloat}, &flt);
        snap = snap_of("ut_f6026", all);
        CHECK(snap.arg_lat[0] == fb::kLatTrackedMask, "x widens to {fixnum,float}");
        CHECK(snap.arg_val[0].state == fb::kValStateMulti, "x value widens to multi");
        CHECK(snap.arg_val[1].state == fb::kValStateSingle && fb::value_word(snap, 1) == "8",
              "k stays single 8 after float x");
        const auto text_b = fb::render("ut_f6026");
        CHECK(text_b.find("arg0={fixnum,float}") != std::string::npos, "render widens x");
        CHECK(text_b.find("arg1-value=8") != std::string::npos, "render keeps k=8");

        ValueSample str;
        str.kind = fb::kValKindShortString;
        str.word = 0x1234;
        str.len = 3;
        fb::note_arg_profile(row.get(), {0, 0, fb::kOther}, &str);
        snap = snap_of("ut_f6026", all);
        CHECK(snap.arg_lat[0] == fb::kOther, "string x makes Other");
        CHECK(snap.arg_val[1].state == fb::kValStateSingle && fb::value_word(snap, 1) == "8",
              "k unaffected by x Other");
        fb::note_arg_profile(row.get(), {0, 0, fb::kFixnum}, &s1);
        snap = snap_of("ut_f6026", all);
        CHECK(snap.arg_lat[0] == fb::kOther, "Other is terminal; no downgrade to fixnum");
        const auto text_c = fb::render("ut_f6026");
        CHECK(text_c.find("arg0=other") != std::string::npos, "render reports Other");
    }

    // 2. Bool / symbol / short-string single values and multi transition.
    fb::reset_name("ut_v6026");
    int key_v = 0;
    auto rec_v = fb::enter_named(&key_v, "ut_v6026", 3);
    if (rec_v.row) {
        ValueSample bt;
        bt.kind = fb::kValKindBool;
        bt.word = aura::compiler::types::kSpecialTrue;
        ValueSample sym;
        sym.kind = fb::kValKindSymbol;
        sym.word = 42;
        ValueSample str;
        str.kind = fb::kValKindShortString;
        str.word = 99;
        str.len = 2;
        fb::note_arg_profile(rec_v.row, {0, 0, fb::kOther}, &bt);
        fb::note_arg_profile(rec_v.row, {1, 0, fb::kOther}, &sym);
        fb::note_arg_profile(rec_v.row, {2, 0, fb::kOther}, &str);
        std::vector<RowSnapshot> v_all;
        auto snap = snap_of("ut_v6026", v_all);
        CHECK(fb::value_word(snap, 0) == "#t", "bool value #t");
        CHECK(fb::value_word(snap, 1) == "sym#42", "symbol value rendered");
        CHECK(fb::value_word(snap, 2) == "str#2:99", "short string value rendered");
        // Bool value kind is terminal type-Other; lattice becomes Other, stop.
        fb::note_arg_profile(rec_v.row, {0, 0, fb::kOther}, &str);
        snap = snap_of("ut_v6026", v_all);
        CHECK(snap.arg_lat[0] == fb::kOther, "Other stays terminal for bool arg");
    }

    // 3. Call-target UnitKey + DefineVersion staleness.
    fb::reset_name("ut_call6026");
    int key_c = 0;
    auto rec_c = fb::enter_named(&key_c, "ut_call6026", 1);
    auto& dv = DefineVersions::instance();
    auto* word = dv.word("ut_callee6026");
    const auto v0 = word->v.load(std::memory_order_acquire);
    CallTarget target;
    target.id = 7;
    target.unit = aura::compiler::hotness::UnitKey{11, 22, 33, 44};
    target.version_cell = &word->v;
    target.define_version = v0;
    if (rec_c.row)
        fb::note_call_target(rec_c.row, 0, target);
    std::vector<RowSnapshot> all;
    auto call_snap = snap_of("ut_call6026", all);
    CHECK(call_snap.targets.size() == 1, "one call target recorded");
    if (!call_snap.targets.empty()) {
        CHECK(call_snap.targets[0].unit.source_id == 11 &&
                  call_snap.targets[0].unit.define_sym == 22 &&
                  call_snap.targets[0].unit.source_node == 33 &&
                  call_snap.targets[0].unit.body_id == 44,
              "target UnitKey captured");
        CHECK(!call_snap.targets[0].stale, "fresh target is not stale");
    }
    dv.bump("ut_callee6026");
    call_snap = snap_of("ut_call6026", all);
    CHECK(!call_snap.targets.empty() && call_snap.targets[0].stale,
          "DefineVersion bump makes target stale");
    const auto call_text = fb::render("ut_call6026");
    CHECK(call_text.find("call-target-stale=1") != std::string::npos,
          "render exposes stale target");

    // 4. Stable serialization summary.
    const auto bytes1 = fb::serialize_all();
    const auto bytes2 = fb::serialize_all();
    CHECK(!bytes1.empty() && bytes1 == bytes2, "profile summary serialization is stable");

    // 5. Multi-thread monotonic widening: never Other -> monomorphic.
    fb::reset_name("ut_mt6026");
    int key_mt = 0;
    auto rec_mt = fb::enter_named(&key_mt, "ut_mt6026", 1);
    if (rec_mt.row) {
        std::vector<std::thread> workers;
        for (int ti = 0; ti < 8; ++ti) {
            workers.emplace_back([&, ti]() {
                const ValueSample si = tagged_int(ti);
                const ValueSample flt{};
                for (int i = 0; i < 5000; ++i) {
                    const int mode = (i + ti) % 3;
                    if (mode == 0)
                        fb::note_arg_profile(rec_mt.row, {0, 0, fb::kFixnum}, &si);
                    else if (mode == 1)
                        fb::note_arg_profile(rec_mt.row, {0, 0, fb::kFloat}, &flt);
                    else
                        fb::note_arg_profile(rec_mt.row, {0, 0, fb::kOther}, nullptr);
                }
            });
        }
        for (auto& w : workers)
            w.join();
        auto mt = snap_of("ut_mt6026", all);
        CHECK(mt.arg_lat[0] == fb::kOther, "concurrent profile reaches terminal Other");
        const auto one = tagged_int(1);
        fb::note_arg_profile(rec_mt.row, {0, 0, fb::kFixnum}, &one);
        mt = snap_of("ut_mt6026", all);
        CHECK(mt.arg_lat[0] == fb::kOther, "Other never narrows back after contention");
    }

    // 6. Issue #6096: 512-slot direct-mapped named TLS cache (>16 distinct
    // functions) + args_saturated cooling fast-path + epoch invalidation.
    {
        constexpr int kNumFns = 64;
        std::array<int, kNumFns> keys{};
        std::vector<std::string> names;
        names.reserve(kNumFns);
        for (int i = 0; i < kNumFns; ++i) {
            names.push_back("ut_fast6096_" + std::to_string(i));
            fb::reset_name(names.back());
        }
        const ValueSample s1 = tagged_int(42);
        const ValueSample s2{};
        for (int round = 0; round < 80; ++round) {
            for (int i = 0; i < kNumFns; ++i) {
                bool on = false;
                fb::Row* row = fb::enter_named_fast(&keys[i], names[i], 1, on);
                if (row != nullptr) {
                    if (on)
                        fb::note_arg(row, 0, {0, 0, fb::kFixnum}, &s1);
                    else
                        fb::note_arg_profile(row, {0, 0, fb::kFixnum}, &s1);
                }
            }
        }
        // Cooled, but arg 0 is still monomorphic fixnum/single -> NOT saturated.
        CHECK(fb::known_off(&keys[0]), "#6096: named row cools after entry budget");
        CHECK(!fb::known_off_and_saturated(&keys[0], 1),
              "#6096: monomorphic cooled row is not marked saturated");
        // Now feed terminal (Other, Multi) to all 64 functions.
        for (int i = 0; i < kNumFns; ++i) {
            bool on = false;
            fb::Row* row = fb::enter_named_fast(&keys[i], names[i], 1, on);
            if (row != nullptr) {
                fb::note_arg_profile(row, {0, 0, fb::kOther}, &s2);
                (void)fb::row_args_saturated(row, 1);
            }
        }
        CHECK(fb::known_off_and_saturated(&keys[0], 1) &&
                  fb::known_off_and_saturated(&keys[kNumFns - 1], 1),
              "#6096: terminal cooled rows mark args_saturated across 64 functions");
        // Epoch bump via reset_name invalidates named TLS cache.
        fb::reset_name(names[0]);
        CHECK(!fb::known_off(&keys[0]), "#6096: reset_name invalidates named TLS cache");
    }

    std::println("test_feedback_profile_6026: {}/{} passed", g_passed, g_passed + g_failed);
    return g_failed == 0 ? 0 : 1;
}
