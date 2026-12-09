// Regression for the #5722 soak crash: CellHeap::ensure_block used to index
// blocks_[i >> kBlockShift] with no upper bound. At the 16,777,216-cell cap
// the out-of-bounds atomic load returned 0x1000000 as a Block*, and
// push_back's store segfaulted with si_addr=0x1000000.
//
// This test only exercises the heap's index arithmetic, so it supplies the
// same single-int64 EvalValue layout instead of pulling the compiler modules
// (a header-only, pure-standard-library test).

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <print>
#include <stdexcept>
#include <vector>

namespace aura::compiler::types {
struct EvalValue {
    std::int64_t val = 0;
};
inline EvalValue make_void() noexcept {
    return EvalValue{};
}
} // namespace aura::compiler::types

#include "compiler/cell_heap.hh"

int main() {
    using aura::compiler::CellHeap;
    using aura::compiler::types::EvalValue;
    using aura::compiler::types::make_void;

    CellHeap heap;
    bool resize_rejected = false;
    try {
        heap.resize(CellHeap::kMaxCells + 1);
    } catch (const std::length_error&) {
        resize_rejected = true;
    }
    if (!resize_rejected) {
        std::println("FAIL: cap+1 resize did not raise length_error");
        return 1;
    }

    // Reaching the cap itself is legal; the next push_back must be rejected
    // before ensure_block can index blocks_[kMaxBlocks].
    try {
        heap.resize(CellHeap::kMaxCells);
    } catch (const std::bad_alloc&) {
        std::println("SKIP: 128 MiB CellHeap allocation unavailable");
        return 0;
    }
    bool push_rejected = false;
    try {
        heap.push_back(make_void());
    } catch (const std::length_error&) {
        push_rejected = true;
    }
    if (!push_rejected) {
        std::println("FAIL: cap push_back did not raise length_error");
        return 1;
    }
    // 2026-12-09 review: a stale / foreign cell id must fail closed.
    // CellHeap::block_at used to index blocks_ with no upper bound, and
    // get()/write() dereferenced a possibly-null block. Both now return a
    // void value / drop the write, matching CellBitmap::get's policy.
    {
        CellHeap small;
        small.resize(4);
        // Ref is the public write surface (CellHeap::write is private).
        CellHeap::Ref(small, 2) = EvalValue{7};
        const std::size_t far = CellHeap::kMaxCells + 12345;
        if (small.get(far).val != 0) {
            std::println("FAIL: out-of-range cell read did not fail closed");
            return 1;
        }
        CellHeap::Ref(small, far) = EvalValue{99}; // dropped, must not touch a live slot
        if (small.get(2).val != 7) {
            std::println("FAIL: out-of-range cell write clobbered a live slot");
            return 1;
        }
        if (small.get(CellHeap::kMaxBlocks << CellHeap::kBlockShift).val != 0) {
            std::println("FAIL: block-directory boundary read did not fail closed");
            return 1;
        }
    }

    std::println("PASS: CellHeap cap raises length_error");
    return 0;
}
