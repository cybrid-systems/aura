// offload/ext_offload_bridge.cpp — Issue #5702
//
// Runs a BLOCKING aura_ext primitive (or a host offload() request) on the
// OffloadService pool and parks the calling scheduler fiber until it ends.
// The evaluator side (ffi_primitives_impl.cpp) only sees the C hook it
// installs through aura_ext_set_offload_park; this TU is linked into the
// aura binary only, beside offload_eval_bridge.cpp.
#include "offload/offload_service.h"

#include "core/perf_obs.hh"
#include "serve/fiber.h"

#include <memory>
#include <stop_token>

extern "C" int aura_fiber_cancel_peek_current() noexcept;
extern "C" void aura_ext_set_offload_park(int (*park)(void (*run)(void*), void* ctx,
                                                      int cancellable));

namespace aura::offload {
namespace {

    bool terminal(Status status) noexcept {
        return status == Status::Done || status == Status::Failed || status == Status::Cancelled ||
               status == Status::Rejected;
    }

    // Contract (aura_ext_set_offload_park):
    //   -1  no pool or not a scheduler fiber; run is never called.
    //    0  run(ctx) was called exactly once and has returned.
    //    1  the waiter saw fiber:cancel first (cancellable only); run(ctx) is
    //       called exactly once and may still be running.
    int park(void (*run)(void*), void* ctx, int cancellable) {
        auto& service = OffloadService::instance();
        auto* fiber = aura::serve::g_current_fiber;
        if (run == nullptr || !service.active() || fiber == nullptr ||
            fiber->owner_sched() == nullptr)
            return -1;
        auto job = [run, ctx](const SnapshotInput&, std::stop_token) {
            run(ctx);
            return Result{};
        };
        auto input = std::make_shared<const SnapshotInput>();
        auto sub = service.submit(std::move(job), std::move(input), OffloadClass::Interactive);
        if (sub.status != SubmitStatus::Accepted) {
            // Queue full or quota: the job was dropped unrun. Run it here so
            // the caller still gets exactly one call.
            run(ctx);
            return 0;
        }
        const auto& ticket = sub.ticket;
        // Same park as OffloadService::await: a scheduler yield, so sibling
        // fibers on this worker keep running. No body-lock wait guard: that
        // guard is for an OS-thread wait (#4711), and releasing the eval
        // mutex across a fiber yield inverts its order with the body lock.
        ::aura::perf_obs::FiberBlockScope block_scope(::aura::perf_obs::BlockCategory::Offload,
                                                      "ext:blocking");
        while (!terminal(ticket->status.load(std::memory_order_acquire))) {
            if (cancellable != 0 && aura_fiber_cancel_peek_current() != 0)
                return 1;
            fiber->begin_offload_park_handoff();
            fiber->set_state(aura::serve::FiberState::Waiting);
            if (terminal(ticket->status.load(std::memory_order_acquire))) {
                fiber->cancel_offload_park_handoff();
                fiber->set_state(aura::serve::FiberState::Running);
                break;
            }
            aura::serve::Fiber::yield();
            fiber->cancel_offload_park_handoff();
        }
        return 0;
    }

} // namespace

void install_ext_offload_park() {
    aura_ext_set_offload_park(&park);
}

void uninstall_ext_offload_park() {
    aura_ext_set_offload_park(nullptr);
}

} // namespace aura::offload
