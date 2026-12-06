// Host-mode AOT .so ABI (#5561). Generated code links these symbols from the
// aura process. It does not link libaura_rt or lib/runtime.c.
#ifndef AURA_COMPILER_AOT_HOST_ABI_H
#define AURA_COMPILER_AOT_HOST_ABI_H

#include <cstdint>

extern "C" {

// Stackful resume binds the fiber's pair-root token. CLI threads leave it
// null and frames are keyed by thread id. Strong def in aot_host_abi.cpp;
// weak no-op in fiber_bridge.cpp for embeds that do not load host AOT.
void aura_host_bind_owner(void* token);

// Re-entrant. A nested bind keeps the outer Evaluator.
void aura_host_bind_eval(void* evaluator);
void aura_host_unbind_eval(void);
void* aura_host_current_eval(void);

void aura_host_frame_push(std::int64_t* slots, std::uint32_t n);
void aura_host_frame_pop(void);
// Mark this owner's frames, wait out a host GC, then the serve safepoint.
// Does not park the CLI fiber-body counter.
void aura_host_safepoint(void);

// Quiesce non-collector frames, snapshot slot words, leave the pause up.
// Returns false when this thread is already collecting or another collector
// holds the pause; the caller stands down and must not call the end.
bool aura_host_gc_begin(void);
void aura_host_gc_end(void);
void aura_host_gc_for_each_snapshot(void (*callback)(std::int64_t bits, void* userdata),
                                    void* userdata);
// Rewrite or read live slots. A null callback still quiesces and loads each
// slot so a concurrent safepoint synchronizes on the frame mutex.
void aura_host_gc_visit_slots(void (*callback)(std::int64_t* slot, void* userdata), void* userdata);

std::uint64_t aura_host_dispatch_count(void);
void aura_host_note_dispatch(void);
std::uint64_t aura_host_gc_scan_count(void);

// Arity the host .so was frozen with. -1 when this id was not noted.
void aura_host_note_arity(std::uint32_t func_id, std::uint32_t nparams);
int aura_host_arity(std::uint32_t func_id);
// Issue #5838: true once any host arity was noted. Until then no host slot
// can dispatch (aura_host_arity is -1 for every id), so the interpreter's
// per-call slot probe (name build + id map lock) is skipped.
bool aura_host_any_arity_noted(void);

// Name-level slot clear. Does not bump the func-table epoch.
void aura_host_invalidate_reloaded_name(const char* name, void* owner);

// Write c_src to a sibling .c and cc -shared -fPIC it. 0 on success.
// Missing cc prints aura_cc_missing_message() and returns non-zero.
int aura_host_write_and_compile(const char* c_src, const char* so_path);

std::int64_t aura_host_call(const char* name, std::int64_t* args, std::uint32_t n);
std::int64_t aura_host_intern_string(const char* bytes, std::uint32_t n);

// Strong in fiber.cpp. Host safepoint calls it without including fiber.h.
void aura_host_fiber_check_gc_safepoint(void);
}

#endif
