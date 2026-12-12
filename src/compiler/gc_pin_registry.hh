// Issue #5909: cells a subsystem uses but no Env or fiber segment names.
//
// The #5491 native tier keeps a closure word in one evaluator cell for the
// duration of a native call. That cell is not a binding, so the mark could
// not see it: the sweep reused its id and the tier then wrote a closure word
// into (and restored void over) whatever now owned the slot. A pinned id is
// pushed into every mark's work list as make_cell(id), so both the cell and
// its content survive.
//
// The registry is shared_ptr-owned: an IRDefineEnvBinding released after the
// Evaluator still unpins into live storage instead of a destroyed mutex.
#pragma once

#include <cstdint>
#include <mutex>
#include <vector>

namespace aura::compiler {

struct GcPinRegistry {
    std::mutex mu;
    std::vector<std::uint32_t> cells;
};

} // namespace aura::compiler
