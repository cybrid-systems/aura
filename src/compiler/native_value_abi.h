// native_value_abi.h -- the tagged-value native calling convention (#5746).
//
// The source of truth for the bits is lib/aura_value_abi.h (ABI 4). This
// header only fixes the *call* convention so the per-binding tier, the
// whole-module JIT/AOT backend and aura_ext can share one signature:
//
//   aura_value_t = the 64-bit tagged value already carried by EvalValue::val
//   NativeValueFn = tagged general signature (the default for new code)
//
// Unboxed int64/double signatures are optional specializations selected by
// the entry guard (#5748); they are not a second value representation. The
// tagged path is the fallback and the only path allowed to carry refs.
#ifndef AURA_COMPILER_NATIVE_VALUE_ABI_H
#define AURA_COMPILER_NATIVE_VALUE_ABI_H

#include <cstdint>

#include "../../lib/aura_value_abi.h"

namespace aura::compiler {

using native_value_t = std::int64_t;

// Tagged general signature. args points at argc consecutive tagged values;
// the callee must not retain the array or any ref index without the native
// frame's stack-root publication (#5749).
using NativeValueFn = native_value_t (*)(const native_value_t* args, std::uint32_t argc);

// Optional unboxed specializations. The entry guard (#5748) proves the
// actual tags before the call; a mismatch returns to the interpreter.
using NativeIntFn = std::int64_t (*)(const std::int64_t* args, std::uint32_t argc);
using NativeDoubleFn = double (*)(const double* args, std::uint32_t argc);

static_assert(AURA_VALUE_ABI == 4, "native_value_abi.h is compiled against a different value ABI");
static_assert(sizeof(native_value_t) == sizeof(std::int64_t),
              "native_value_t must stay the EvalValue tagged word");
static_assert(sizeof(native_value_t) == 8, "tagged native values are 64-bit");

} // namespace aura::compiler

#endif // AURA_COMPILER_NATIVE_VALUE_ABI_H
