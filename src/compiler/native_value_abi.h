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
#include <span>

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

// Entry-guard contract (#5748). The guard runs once, before the native body;
// any non-Ok result means the whole call returns to the interpreter. There is
// no mid-function deopt in the A route.
enum class NativeArgKind : std::uint8_t {
    Tagged = 0, // any ABI-4 value (refs allowed)
    Fixnum = 1,
    Float = 2, // boxed float immediate (AURA_KIND_FLOAT)
};

enum class NativeEntryStatus : std::uint8_t {
    Ok = 0,
    Arity = 1,
    ArgTag = 2,
    SelfWord = 3,
    DeoptArmed = 4,
};

[[nodiscard]] inline bool native_arg_matches(native_value_t value, NativeArgKind kind) noexcept {
    switch (kind) {
        case NativeArgKind::Tagged:
            return true;
        case NativeArgKind::Fixnum:
            return AURA_IS_FIXNUM(value) != 0;
        case NativeArgKind::Float:
            return AURA_IS_FLOAT(value) != 0;
    }
    return false;
}

// kinds[i] describes args[i]; expected_argc == kinds.size(). self_ok is false
// when a closure/self word changed; deopt_armed is the existing outer-deopt
// host check. The caller implements the interpreter fallback; this function
// only decides.
[[nodiscard]] inline NativeEntryStatus native_entry_check(std::span<const native_value_t> args,
                                                          std::span<const NativeArgKind> kinds,
                                                          std::uint32_t expected_argc, bool self_ok,
                                                          bool deopt_armed) noexcept {
    if (deopt_armed)
        return NativeEntryStatus::DeoptArmed;
    if (args.size() != expected_argc || kinds.size() != expected_argc)
        return NativeEntryStatus::Arity;
    for (std::size_t i = 0; i < args.size(); ++i)
        if (!native_arg_matches(args[i], kinds[i]))
            return NativeEntryStatus::ArgTag;
    if (!self_ok)
        return NativeEntryStatus::SelfWord;
    return NativeEntryStatus::Ok;
}

static_assert(AURA_VALUE_ABI == 4, "native_value_abi.h is compiled against a different value ABI");
static_assert(sizeof(native_value_t) == sizeof(std::int64_t),
              "native_value_t must stay the EvalValue tagged word");
static_assert(sizeof(native_value_t) == 8, "tagged native values are 64-bit");

} // namespace aura::compiler

#endif // AURA_COMPILER_NATIVE_VALUE_ABI_H
