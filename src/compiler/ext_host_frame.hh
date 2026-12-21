// ext_host_frame.hh — Intrusive fiber-local frame for extension host bindings (Issue #6164)
#pragma once

namespace aura::compiler {

// Issue #6164: intrusive stack frame for logical-fiber extension host bindings.
// Lives on the caller/fiber C++ stack (zero heap allocation, zero fiber-switch
// copy). The active head pointer lives in Fiber::ext_host_binding_ when running
// inside a fiber, or in a thread_local fallback outside a fiber.
struct AuraExtHostFrame {
    void* runtime = nullptr;
    void* strings = nullptr;
    void* opaques = nullptr;
    const AuraExtHostFrame* prev = nullptr;
};

} // namespace aura::compiler

extern "C" bool aura_ext_host_push_frame_if_needed(aura::compiler::AuraExtHostFrame* frame,
                                                   void* runtime, void* strings,
                                                   void* opaques) noexcept;
extern "C" void aura_ext_host_pop_frame(const aura::compiler::AuraExtHostFrame* frame) noexcept;
