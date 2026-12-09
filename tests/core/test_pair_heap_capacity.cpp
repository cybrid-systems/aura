// Regression for the #5722 r2 soak crash: PairHeap::push_back used to call
// ensure_block_locked(blk_idx) without checking blk_idx < kMaxBlocks. At the
// 33,554,432-pair cap the out-of-bounds blocks_ load returned 0x2000000 as a
// Block*, and the store segfaulted with si_addr=0x2000000.
//
// The cap must reject resize/begin_bulk beyond kMaxPairs with length_error
// before any out-of-bounds access. No 536 MB allocation is needed.
#include "test_harness.hpp"

import std;
import aura.compiler.evaluator;

int main() {
    using aura::compiler::PairHeap;
    PairHeap heap;

    bool resize_rejected = false;
    try {
        heap.resize(PairHeap::kMaxPairs + 1);
    } catch (const std::length_error&) {
        resize_rejected = true;
    }
    CHECK(resize_rejected, "PairHeap resize cap raises length_error");

    bool bulk_rejected = false;
    try {
        auto bulk = heap.begin_bulk(PairHeap::kMaxPairs + 1);
        (void)bulk;
    } catch (const std::length_error&) {
        bulk_rejected = true;
    }
    CHECK(bulk_rejected, "PairHeap bulk cap raises length_error");

    return aura::test::g_failed == 0 ? 0 : 1;
}
