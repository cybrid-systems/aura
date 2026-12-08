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
    std::println("PASS: CellHeap cap raises length_error");
    return 0;
}
