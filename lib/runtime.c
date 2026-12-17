#define _GNU_SOURCE
// Aura standalone runtime
// Linked with LLVM-compiled .o to produce native binary.
// Uses Bump Allocator (Arena) for fast bulk allocation + reset.
// Drop functions + Free List for objects needing individual release.
//
// Build: gcc -c runtime.c -o runtime.o
// Link:  gcc program.o runtime.o -o program -lm

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <sys/resource.h>

// ── Pointer tagging: value representation ──────────────────
// bit 0 = 0: Fixnum (signed int, value >> 1)
// bits 1-0 = 01: Pair (index = val >> 2)
// bits 1-0 = 11: Special (tag = (val >> 2) & 3)
//   tag 0 = #f (= 0b11 = 3)
//   tag 1 = #t (= 0b111 = 7)
//   tag 2 = void () (= 0b1011 = 11)

// Issue #287: AOT module version stubs.
// The generated registration .c (aura_aot_register_fns)
// emits `aura_set_module_version(v)` at the top of its
// constructor. In the host (interpreter / JIT) process
// this symbol is provided by src/compiler/aura_jit_bridge.cpp.
// In a standalone AOT-linked binary the host-side bridge
// is NOT linked, so we need a C-linkage stub here to
// satisfy the linker. The standalone AOT binary has no
// hot-reload, so the stub is a no-op.
static unsigned long long g_aot_module_version = 0;
void aura_set_module_version(unsigned long long v) {
    g_aot_module_version = v;
}
unsigned long long aura_get_module_version(void) {
    return g_aot_module_version;
}

// Issue #1485 C2-wire: standalone-AOT impl of
// aura_set/get_current_bridge_epoch. Mirrors the
// aura_set_module_version pattern above — production
// (host + JIT) binary uses the impl in aura_jit_bridge.cpp
// (wired by service.ixx::bump_bridge_epoch); standalone AOT
// has no host-side bridge so we provide a local impl here.
// Default 0 — standalone AOT is single-threaded so the 2-check
// (closure.bridge_epoch vs current, closure.defuse_version vs
// current) is degenerate; closures always stamp 0, current
// stays 0, the check always passes vacuously. This is correct
// for standalone AOT — the safety net is only meaningful under
// the host's concurrent-mutation regime.
static _Atomic unsigned long long g_current_bridge_epoch = 0;
void aura_set_current_bridge_epoch(unsigned long long v) {
    atomic_store_explicit(&g_current_bridge_epoch, v, memory_order_release);
}
unsigned long long aura_get_current_bridge_epoch(void) {
    return atomic_load_explicit(&g_current_bridge_epoch, memory_order_acquire);
}

// Issue #1485 C2: standalone-AOT stubs for defuse_version (same
// pattern as module_version / bridge_epoch). Host process uses
// aura_jit_bridge.cpp; standalone AOT has no concurrent mutation
// so default 0 always matches closure stamps at alloc.
static unsigned long long g_aot_defuse_version = 0;
void aura_set_aot_defuse_version(unsigned long long v) {
    g_aot_defuse_version = v;
}
unsigned long long aura_get_aot_defuse_version(void) {
    return g_aot_defuse_version;
}

// ── Host/JIT symbols kept for the runtime-c harness (#1535) ──
// These used to satisfy LLVM .o files linked by --emit-binary.
// #5562 links lib/rt instead, so this file is not on that path.
// The weak definitions stay: the runtime-c harness still compiles
// this file, and a host strong definition overrides them. #5517's
// apply path below passes the real 256-slot buffer.
//
// A runtime-c image is single-threaded with no host mutation epoch, so:
//   - epoch acquire is a no-op
//   - safety check always reports safe (return 0)
//   - deopt_inc is a no-op (no JIT deopt counter)
// Host/JIT builds provide strong defs in aura_jit_bridge.cpp /
// aura_jit_runtime.cpp that override these weak symbols.
__attribute__((weak)) void aura_jit_epoch_acquire_fence(void) {}

__attribute__((weak)) int aura_jit_linear_epoch_safety_check(const char* fn_name,
                                                             unsigned char linear_state,
                                                             unsigned int opcode) {
    (void)fn_name;
    (void)linear_state;
    (void)opcode;
    return 0; // not stale
}

__attribute__((weak)) void aura_deopt_inc(void) {}

// Issue #2407 / #2293: OpLinearWrap emits aura_jit_pin_linear_root;
// OpMoveOp / OpDropOp emit aura_jit_unpin_linear_root. Standalone
// --emit-binary does not link aura_jit_runtime.cpp, so weak stubs
// satisfy the linker. Host/JIT provides strong defs that override.
// Standalone AOT has no Moving densify linear-root registry — no-ops
// preserve AC (move/Linear/drop of Copy literals compile to real ELF).
// Null / non-pointer payloads are safe (real pin early-returns on null).
__attribute__((weak)) void aura_jit_pin_linear_root(unsigned long long obj_id) {
    (void)obj_id;
}
__attribute__((weak)) void aura_jit_unpin_linear_root(unsigned long long obj_id) {
    (void)obj_id;
}
// asan-verify emit:borrow: Borrow lowering emits the #3186 / #3224
// production gates (aura_jit_bridge.cpp). Standalone --emit-binary has no
// typed-audit state or production profile, so both gates are open (the
// Soft/Off answer); the host's strong definitions override these.
__attribute__((weak)) int aura_jit_linear_move_drop_elision_ok(void) {
    return 1;
}
__attribute__((weak)) int aura_jit_ir_typed_entry_commit_readiness_ok(void) {
    return 1;
}
// Issue #4671: the per-op typed-entry readiness sample (CastOp /
// non-linear Apply) is emitted into the AOT IR the same way the entry
// gate above is. Standalone --emit-binary has no typed-audit state or
// production profile, so this gate is open (the Soft/Off answer); the
// host's strong definition (aura_jit_bridge.cpp) overrides this weak
// one. Without it the standalone AOT link fails with an undefined
// reference and --emit-binary produces no binary.
__attribute__((weak)) int aura_jit_linear_per_op_typed_entry_readiness_ok(void) {
    return 1;
}

// Issue #4502 step 1: the encoding lives in lib/aura_value_abi.h (single
// source shared with value_tags.h, the AOT preamble and kernel C code).
#include "aura_value_abi.h"
_Static_assert(AURA_VALUE_ABI == 4, "runtime.c is written for value ABI 4");
#define IS_PAIR(v) AURA_IS_PAIR(v)
#define IS_SPECIAL(v) AURA_IS_SPECIAL(v)
#define IS_FIXNUM(v) AURA_IS_FIXNUM(v)
#define PAIR_INDEX(v) ((v) >> 2)
#define IS_STRING(v) AURA_IS_STRING(v)
#define STRING_IDX(v) ((int)AURA_STRING_IDX(v))
#define MAKE_STRING_SENTINEL(i) AURA_MAKE_STRING(i)
#define SPECIAL_TAG(v) AURA_IMM_KIND(v)
#define IS_UNSPEC(v) ((v) == AURA_V_UNSPEC) // #4502 step 4

// ── Enum-compatible tag values (use static const instead of macros to avoid enum conflict)
static const int KWD_FALSE = AURA_KIND_FALSE;
static const int KWD_TRUE = AURA_KIND_TRUE;
static const int KWD_VOID = AURA_KIND_VOID;

// ── Type tags for aura_display_val (kept for backward compat) ─
enum ValueTag {
    TAG_INT = 0,
    TAG_BOOL = 1,
    TAG_PAIR = 2,
    TAG_CLOSURE = 3,
    TAG_STRING = 4,
    TAG_VOID = 5,
    TAG_DYNAMIC = 255,
};

// ═══════════════════════════════════════════════════════════
// Bump Allocator (Arena) — primary memory manager
// ═══════════════════════════════════════════════════════════
// Fast bump-pointer allocation. Entire arena reset at function end.
// Long-lived objects can optionally use Free List (see Drop section).

#define BUMP_ARENA_SIZE (64 * 1024 * 1024) // 64MB default arena

static uint8_t* bump_arena = NULL;
static size_t bump_offset = 0;
static size_t bump_capacity = BUMP_ARENA_SIZE;

// Initialize bump arena (called at function entry by compiler).
void aura_bump_init(void) {
    if (!bump_arena) {
        bump_arena = (uint8_t*)malloc(bump_capacity);
        if (!bump_arena) {
            fprintf(stderr, "runtime: bump arena alloc failed\n");
            exit(1);
        }
    }
    bump_offset = 0; // Reset for fresh execution
}

// Allocate from bump arena (called by all alloc functions internally).
static void* aura_bump_alloc_slow(size_t size, size_t align) {
    size_t aligned = (bump_offset + align - 1) & ~(align - 1);
    if (aligned + size > bump_capacity) {
        // Try to double the arena
        size_t new_cap = bump_capacity * 2;
        uint8_t* new_arena = (uint8_t*)realloc(bump_arena, new_cap);
        if (!new_arena) {
            fprintf(stderr, "runtime: bump arena overflow\n");
            exit(1);
        }
        bump_arena = new_arena;
        bump_capacity = new_cap;
    }
    size_t aligned2 = (bump_offset + align - 1) & ~(align - 1);
    void* ptr = bump_arena + aligned2;
    bump_offset = aligned2 + size;
    return ptr;
}

// Inline-friendly wrapper (compiler can inline this).
void* aura_bump_alloc(size_t size, size_t align) {
    size_t aligned = (bump_offset + align - 1) & ~(align - 1);
    if (aligned + size > bump_capacity)
        return aura_bump_alloc_slow(size, align);
    void* ptr = bump_arena + aligned;
    bump_offset = aligned + size;
    return ptr;
}

// Reset bump arena (called at function exit by compiler).
// Frees all bump-allocated memory in one shot.
void aura_bump_reset(void) {
    bump_offset = 0;
}

// ═══════════════════════════════════════════════════════════
// Free List (for objects requiring individual drop)
// ═══════════════════════════════════════════════════════════
// Used when a specific object must be released before arena reset
// (e.g. long-lived objects spanning multiple function calls).

#define FREE_LIST_CAP 4096

// Pair free list
static int64_t pair_free_list[FREE_LIST_CAP];
static uint64_t pair_free_count = 0;

// Cell free list
static int64_t cell_free_list[FREE_LIST_CAP];
static uint64_t cell_free_count = 0;

// Closure free list
static int64_t closure_free_list[FREE_LIST_CAP];
static uint64_t closure_free_count = 0;

// ═══════════════════════════════════════════════════════════
// Pair heap
// ═══════════════════════════════════════════════════════════

#define MAX_PAIRS 1048576
typedef struct {
    int64_t car, cdr;
    bool live;
} AuraPair;
static AuraPair* pairs = NULL;
static uint64_t pair_count = 0;
static uint64_t pair_capacity = 0;

static AuraPair* get_pairs(void) {
    if (!pairs) {
        pair_capacity = 65536;
        pairs = (AuraPair*)calloc(pair_capacity, sizeof(AuraPair));
    }
    return pairs;
}

static uint64_t pair_alloc_slot(void) {
    // Try free list first
    if (pair_free_count > 0) {
        uint64_t id = (uint64_t)pair_free_list[--pair_free_count];
        pairs[id].live = true;
        return id;
    }
    // Bump allocate
    if (pair_count >= pair_capacity) {
        uint64_t new_cap = pair_capacity ? pair_capacity * 2 : 65536;
        pairs = (AuraPair*)realloc(pairs, new_cap * sizeof(AuraPair));
        if (!pairs) {
            fprintf(stderr, "runtime: pair OOM\n");
            exit(1);
        }
        memset(pairs + pair_capacity, 0, (new_cap - pair_capacity) * sizeof(AuraPair));
        pair_capacity = new_cap;
    }
    uint64_t id = pair_count++;
    pairs[id].live = true;
    return id;
}

// Issue #5518: the JIT emits these at every native entry and return so
// the in-process sweep can see frame roots. Standalone --emit-binary
// links this file instead of src/compiler/runtime_ssot.cpp, and a
// standalone binary has no evaluator sweep, so the stubs are no-ops.
void aura_jit_frame_enter(void) {}
void aura_jit_frame_leave(void) {}
void aura_pair_roots_push(const int64_t* slots, uint32_t count) {
    (void)slots;
    (void)count;
}
void aura_pair_roots_pop(void) {}

// Pointer Tagging encoding: aura_alloc_pair returns (id << 2) | 1
// bit 0 = 1 marks non-fixnum; bit 1 = 0 marks pair (low 2 bits = 01).
// Decode: internal_id = pair_val >> 2
//
// This replaces the old negative-sentinel encoding (-(id+1)).

int64_t aura_alloc_pair(int64_t car, int64_t cdr) {
    get_pairs();
    uint64_t id = pair_alloc_slot();
    pairs[id].car = car;
    pairs[id].cdr = cdr;
    return ((int64_t)id << 2) | 1;
}

// Issue #5222: dotted rest parameter of an AOT-emitted variadic
// function. locals[start..start+count-1] are the trailing actual
// arguments (the frame already holds the env prefix below `start`).
// No trailing arguments is the empty list (AURA_V_VOID), not fixnum 0.
int64_t aura_pack_rest(int64_t* locals, int64_t start, int64_t count) {
    int64_t list = AURA_V_VOID;
    if (count < 0)
        count = 0;
    for (int64_t i = count - 1; i >= 0; --i)
        list = aura_alloc_pair(locals[start + i], list);
    return list;
}

int64_t aura_pair_car(int64_t pair_val) {
    uint64_t id = (uint64_t)(pair_val >> 2);
    if (id >= pair_count || !pairs[id].live)
        return 0;
    return pairs[id].car;
}

int64_t aura_pair_cdr(int64_t pair_val) {
    uint64_t id = (uint64_t)(pair_val >> 2);
    if (id >= pair_count || !pairs[id].live)
        return 0;
    return pairs[id].cdr;
}

// L2 specialization: unchecked pair access (skips the live-flag check + lock).
// The bounds check is NOT skipped — it's a single unsigned compare and
// protects against segfaults when pair_val is a non-pair value
// (string sentinel, integer, special sentinel, or out-of-range pair id).
// The "unchecked" name refers to the live-flag check (drop semantics)
// and the lock (concurrency), not the array bounds — those are
// architecture-dependent and missing them causes x86_64 to segfault
// while aarch64 may happen to read mapped-but-garbage memory.
//
// Why the bounds check stays: aura_pair_car_unchecked is called from
// the L2 SHAPE_PAIR fast path (OpCar / OpCdr) when the shape guard
// passes. The shape guard is correct in the JIT pipeline but the
// Aura runtime can call this same C entry point with arbitrary
// user-supplied values (e.g. when (car non-pair) is invoked from
// generated primitive code like aura_append, aura_member, aura_map).
// On aarch64 those reads may read mapped memory (silently corrupted);
// on x86_64 they segfault. The bounds check makes the fast path
// safe across architectures at the cost of one comparison.
int64_t aura_pair_car_unchecked(int64_t pair_val) {
    uint64_t id = (uint64_t)(pair_val >> 2);
    if (id >= pair_count)
        return 0;
    return pairs[id].car;
}

int64_t aura_pair_cdr_unchecked(int64_t pair_val) {
    uint64_t id = (uint64_t)(pair_val >> 2);
    if (id >= pair_count)
        return 0;
    return pairs[id].cdr;
}

void aura_drop_pair(int64_t pair_val) {
    uint64_t id = (uint64_t)(pair_val >> 2);
    if (id >= pair_count || !pairs[id].live)
        return;
    // Issue #106: recursively drop the car and cdr if they're
    // pairs. The pair heap is the only heap with low-bit tagging
    // that lets us detect the type from the value alone (cells /
    // closures are raw int64_t IDs without tag bits, so the
    // caller has to dispatch aura_drop_cell / aura_drop_closure
    // explicitly via the lowering path; we don't try to detect
    // them here). Nested pair drops must be done FIRST to avoid
    // an inconsistent state if a recursive drop itself fails.
    int64_t car = pairs[id].car;
    int64_t cdr = pairs[id].cdr;
    pairs[id].live = false; // mark self dead before recursing
    if (pair_free_count < FREE_LIST_CAP)
        pair_free_list[pair_free_count++] = (int64_t)id;
    if (IS_PAIR(car))
        aura_drop_pair(car);
    if (IS_PAIR(cdr))
        aura_drop_pair(cdr);
}

// ═══════════════════════════════════════════════════════════
// Cell heap
// ═══════════════════════════════════════════════════════════

#define MAX_CELLS 262144
typedef struct {
    int64_t value;
    bool live;
} AuraCell;
static AuraCell* cell_heap = NULL;
static uint64_t cell_count = 0;
static uint64_t cell_capacity = 0;

static AuraCell* get_cells(void) {
    if (!cell_heap) {
        cell_capacity = 65536;
        cell_heap = (AuraCell*)calloc(cell_capacity, sizeof(AuraCell));
    }
    return cell_heap;
}

int64_t aura_new_cell(void) {
    get_cells();
    // Try free list first
    if (cell_free_count > 0) {
        uint64_t id = (uint64_t)cell_free_list[--cell_free_count];
        cell_heap[id].value = 0;
        cell_heap[id].live = true;
        return (int64_t)id;
    }
    if (cell_count >= cell_capacity) {
        uint64_t new_cap = cell_capacity ? cell_capacity * 2 : 65536;
        cell_heap = (AuraCell*)realloc(cell_heap, new_cap * sizeof(AuraCell));
        if (!cell_heap) {
            fprintf(stderr, "runtime: cell OOM\n");
            exit(1);
        }
        memset(cell_heap + cell_capacity, 0, (new_cap - cell_capacity) * sizeof(AuraCell));
        cell_capacity = new_cap;
    }
    uint64_t id = cell_count++;
    cell_heap[id].live = true;
    return (int64_t)id;
}

int64_t aura_cell_get(int64_t cell_id) {
    uint64_t id = (uint64_t)cell_id;
    if (id >= cell_count || !cell_heap[id].live)
        return 0;
    return cell_heap[id].value;
}

void aura_cell_set(int64_t cell_id, int64_t val) {
    uint64_t id = (uint64_t)cell_id;
    if (id >= cell_count || !cell_heap[id].live)
        return;
    cell_heap[id].value = val;
}

// Issue #5173: the JIT emits a define / let / letrec init as a CellSet
// with the bind-init flag, and that opcode calls aura_cell_set_jit_bind
// (the loader-plumbing entry that skips the user Mutate choke) instead
// of aura_cell_set. Before #5173 every AOT-emitted init called
// aura_cell_set, which this file has always defined, so the standalone
// --emit-binary link resolved. The rename left the new symbol defined
// only in src/compiler/aura_jit_runtime.cpp (host JIT), which the
// standalone link does NOT compile, so the link failed with
// "undefined reference to aura_cell_set_jit_bind" and --emit-binary
// produced no binary (the emit:* cases in tests/python/run-tests.sh
// failed with "(no binary)").
//
// Standalone AOT has no Mutate choke and no tenant gate at all, so the
// bind entry must do exactly what aura_cell_set does here: store into
// the same cell heap the AOT IR reads back through aura_cell_get.
__attribute__((weak)) void aura_cell_set_jit_bind(int64_t cell_id, int64_t val) {
    aura_cell_set(cell_id, val);
}

/* Issue #5640: language-level set! entry used by the JIT/AOT lowering. The
 * standalone AOT runtime has no EDSL mutate choke, so this is the same store. */
__attribute__((weak)) void aura_cell_set_jit_lang(int64_t cell_id, int64_t val) {
    aura_cell_set(cell_id, val);
}

void aura_drop_cell(int64_t cell_id) {
    uint64_t id = (uint64_t)cell_id;
    if (id >= cell_count || !cell_heap[id].live)
        return;
    cell_heap[id].live = false;
    if (cell_free_count < FREE_LIST_CAP)
        cell_free_list[cell_free_count++] = (int64_t)id;
}

// ═══════════════════════════════════════════════════════════
// Closure table
// ═══════════════════════════════════════════════════════════

#define MAX_CLOSURES 4096
#define MAX_CLOSURE_ENV 8
#define MAX_FUNCTIONS 4096

typedef int64_t (*ScalarFn)(int64_t*, uint32_t);

typedef struct {
    ScalarFn fn;
    uint32_t local_count;
    int64_t env[MAX_CLOSURE_ENV];
    uint32_t env_count;
    bool live;
    // Issue #1485 C2: per-closure captured bridge_epoch + defuse_version_
    // for the aura_closure_call 2-check (bridge_epoch mismatch +
    // defuse_version_ mismatch → refuse to dispatch, caller falls back).
    // Stamped at aura_alloc_closure time from the current C-runtime
    // values (aura_get_current_bridge_epoch + aura_get_aot_defuse_version),
    // which the C++ side updates via aura_set_current_bridge_epoch
    // (in service.ixx's bump_bridge_epoch) + aura_set_aot_defuse_version
    // (existing bridge). Per-closure stamping happens in aura_alloc_closure
    // — no struct ABI break for existing AOT callers (they don't touch the
    // struct directly, only via the interface functions).
    uint64_t bridge_epoch;
    uint64_t defuse_version;
} AuraClosure;

// Function pointer table: maps func_id → compiled function pointer
// Set up by AOT registration code before main() runs.
static ScalarFn s_func_table[MAX_FUNCTIONS] = {NULL};

// Issue #708: tracked registration for refcount-safe hot-reload swap.
// Weak default no-op so that runtime.c-only builds (e.g. the
// standalone unit-test harness `tests/runtime_test_harness.c` which
// only links lib/runtime.c + the harness) compile cleanly. When the
// full aura binary is linked, src/compiler/aura_jit_bridge.cpp
// provides a strong definition that overrides this weak one — the
// linker resolves the strong symbol at link time, so no runtime
// cost.
__attribute__((weak)) void aura_register_fn_tracked(int64_t func_id, int64_t fn_ptr) {
    (void)func_id;
    (void)fn_ptr;
}

// Issue #4387: the product constructor calls this 2-arg aura_register_fn,
// which is defined in the AOT image. That definition wins over the host
// 5-arg symbol, so a same-name call never reaches the host table. A
// differently named weak hook does: the host strong definition (in
// aura_jit_runtime.cpp) stages into g_jit_fns while a reload is open.
// Standalone runtime.c keeps this no-op.
__attribute__((weak)) void aura_note_aot_constructor_jit_fn(int64_t func_id, int64_t fn_ptr) {
    (void)func_id;
    (void)fn_ptr;
}

// Issue #4405: generated registration calls this with the define name.
// Weak no-op so a runtime.c-only AOT link succeeds. The host strong
// definition binds the IR func_id for the next define drop.
__attribute__((weak)) void aura_note_ir_func_define(int64_t func_id, const char* name) {
    (void)func_id;
    (void)name;
}

// Register a function pointer for a given func_id.
// Called by AOT registration code (generated .c file) before main().
void aura_register_fn(int64_t func_id, int64_t fn_ptr) {
    uint64_t id = (uint64_t)func_id;
    if (id < MAX_FUNCTIONS) {
        s_func_table[id] = (ScalarFn)(intptr_t)fn_ptr;
        aura_register_fn_tracked(func_id, fn_ptr);
        aura_note_aot_constructor_jit_fn(func_id, fn_ptr);
    }
}

static AuraClosure* closure_heap = NULL;
static uint64_t closure_count = 0;
static uint64_t closure_capacity = 0;

static AuraClosure* get_closures(void) {
    if (!closure_heap) {
        closure_capacity = 1024;
        closure_heap = (AuraClosure*)calloc(closure_capacity, sizeof(AuraClosure));
    }
    return closure_heap;
}

int64_t aura_alloc_closure(int64_t func_id) {
    get_closures();
    // Try free list first
    if (closure_free_count > 0) {
        uint64_t id = (uint64_t)closure_free_list[--closure_free_count];
        closure_heap[id].fn = NULL;
        closure_heap[id].local_count = 0;
        closure_heap[id].env_count = 0;
        closure_heap[id].live = true;
        // Issue #1485 C2: stamp bridge_epoch + defuse_version_ at alloc.
        closure_heap[id].bridge_epoch = aura_get_current_bridge_epoch();
        closure_heap[id].defuse_version = aura_get_aot_defuse_version();
        // Set function pointer from func_table
        uint64_t fid = (uint64_t)func_id;
        if (fid < MAX_FUNCTIONS && s_func_table[fid]) {
            closure_heap[id].fn = s_func_table[fid];
        }
        return (int64_t)id;
    }
    if (closure_count >= closure_capacity) {
        uint64_t new_cap = closure_capacity ? closure_capacity * 2 : 1024;
        closure_heap = (AuraClosure*)realloc(closure_heap, new_cap * sizeof(AuraClosure));
        if (!closure_heap) {
            fprintf(stderr, "runtime: closure OOM\n");
            exit(1);
        }
        memset(closure_heap + closure_capacity, 0,
               (new_cap - closure_capacity) * sizeof(AuraClosure));
        closure_capacity = new_cap;
    }
    uint64_t id = closure_count++;
    closure_heap[id].live = true;
    // Issue #1485 C2: stamp bridge_epoch + defuse_version_ at alloc.
    closure_heap[id].bridge_epoch = aura_get_current_bridge_epoch();
    closure_heap[id].defuse_version = aura_get_aot_defuse_version();
    // Set function pointer from func_table
    uint64_t fid = (uint64_t)func_id;
    if (fid < MAX_FUNCTIONS && s_func_table[fid]) {
        closure_heap[id].fn = s_func_table[fid];
    }
    return (int64_t)id;
}

void aura_register_closure_fn(int64_t closure_id, int64_t fn_ptr, int32_t local_count) {
    uint64_t id = (uint64_t)closure_id;
    if (id >= closure_count || !closure_heap[id].live)
        return;
    closure_heap[id].fn = (ScalarFn)(intptr_t)fn_ptr;
    closure_heap[id].local_count = (uint32_t)local_count;
}

void aura_closure_capture(int64_t closure_id, int64_t idx, int64_t val) {
    uint64_t id = (uint64_t)closure_id;
    if (id >= closure_count || !closure_heap[id].live)
        return;
    uint32_t eidx = (uint32_t)idx;
    if (eidx < MAX_CLOSURE_ENV) {
        closure_heap[id].env[eidx] = val;
        if (eidx + 1 > closure_heap[id].env_count)
            closure_heap[id].env_count = eidx + 1;
    }
}

// Issue #5173: OpCapture / OpCaptureRef now call aura_closure_capture_jit
// (the loader-plumbing entry that skips the user Mutate choke) instead
// of aura_closure_capture. The rename left the new symbol defined only in
// src/compiler/aura_jit_runtime.cpp (host JIT), which the standalone
// --emit-binary link does NOT compile, so the link failed with
// "undefined reference to aura_closure_capture_jit" and --emit-binary
// produced no binary.
//
// Standalone AOT has no Mutate choke and no tenant gate at all, so the
// jit entry must do exactly what aura_closure_capture does here: publish
// into the same closure env the AOT IR reads back through
// aura_closure_call.
__attribute__((weak)) void aura_closure_capture_jit(int64_t closure_id, int64_t idx, int64_t val) {
    aura_closure_capture(closure_id, idx, val);
}

// Forward declarations for primitive dispatch (used by aura_closure_call)
#define MAX_PRIM_SLOTS 256
typedef int64_t (*PrimFn)(int64_t* args, int32_t argc);
static PrimFn s_prim_fns[MAX_PRIM_SLOTS];

// Env offset for test functions (set before fn call, defined in test harness)
int g_env_offset = 0; // env offset for closure calls (used by test fn)

// Issue #1485 C2-wire: per-closure captured bridge_epoch +
// defuse_version_ for the aura_closure_call 2-check.
// Definitions for aura_set/get_current_bridge_epoch live at
// the top of this file (alongside aura_set_module_version)
// for the standalone-AOT use case; the host (full aura binary)
// uses the impl in aura_jit_bridge.cpp which is wired by
// service.ixx::bump_bridge_epoch. Just before
// aura_closure_call's 2-check below — see use sites at
// lib/runtime.c:398 (aura_closure_call body).

// Issue #5546: AOT lowers every call, including a self-tail call, to a
// real C frame. The JIT self-call loop is host-only and is not in this
// image. A few tens of thousands of frames fill the default stack and
// the process dies with SIGSEGV and no text. Stop while a reserve is
// left and print the interpreter's recursion-depth line (no fiber=
// suffix: that wording is the tree-walker guard, which the host
// resumes onto IR). The limit follows RLIMIT_STACK so a larger stack
// still runs; an unlimited stack stays at 8 MiB so the process cannot
// grow until the kernel kills it.
static uintptr_t g_aot_stack_top = 0;
static size_t g_aot_stack_budget = 0;
static unsigned g_aot_call_depth = 0;

static void aot_stack_arm(uintptr_t sp) {
    size_t lim = (size_t)8 * 1024 * 1024;
    struct rlimit rl;
    if (getrlimit(RLIMIT_STACK, &rl) == 0 && rl.rlim_cur != RLIM_INFINITY && rl.rlim_cur > 0) {
        if (rl.rlim_cur > (rlim_t)SIZE_MAX)
            lim = SIZE_MAX;
        else
            lim = (size_t)rl.rlim_cur;
    }
    // One upcoming frame plus fprintf/exit. A thin frame is a few
    // hundred bytes; 128 KiB covers a much fatter closure frame too.
    const size_t reserve = (size_t)128 * 1024;
    g_aot_stack_top = sp;
    if (lim > reserve)
        g_aot_stack_budget = lim - reserve;
    else
        g_aot_stack_budget = lim / 2;
}

static void aot_depth_refuse(void) __attribute__((noreturn));
static void aot_depth_refuse(void) {
    fprintf(stderr, "error: internal error: recursion depth exceeded (>%u)\n", g_aot_call_depth);
    fflush(stderr);
    exit(1);
}

// Stack grows down. A pointer above the armed top is not a deeper
// frame (a test harness may call in before main arms).
static int aot_stack_low(void) {
    char here;
    uintptr_t sp = (uintptr_t)&here;
    if (g_aot_stack_top == 0) {
        aot_stack_arm(sp);
        return 0;
    }
    if (sp >= g_aot_stack_top)
        return 0;
    return (g_aot_stack_top - sp) > g_aot_stack_budget;
}

static int64_t aot_invoke(ScalarFn fn, int64_t* args, uint32_t argc) {
    if (aot_stack_low())
        aot_depth_refuse();
    ++g_aot_call_depth;
    int64_t result = fn(args, argc);
    --g_aot_call_depth;
    return result;
}

int64_t aura_closure_call(int64_t closure_id, int64_t* args, int64_t argc) {
    // AOT primitive dispatch: negative closure_id means this is an
    // evaluator primitive loaded via OpPrimitive (AOT mode).
    if (closure_id < 0) {
        int64_t prim_slot = -closure_id - 1;
        if (prim_slot >= 0 && prim_slot < MAX_PRIM_SLOTS && s_prim_fns[(uint64_t)prim_slot]) {
            return s_prim_fns[(uint64_t)prim_slot](args, (int32_t)argc);
        }
        return 0;
    }

    // Normal closure dispatch.
    uint64_t id = (uint64_t)closure_id;
    if (id >= closure_count || !closure_heap[id].live || !closure_heap[id].fn)
        return 0;

    // Issue #1485 C2: 2-check — bridge_epoch mismatch OR defuse_version_
    // mismatch → refuse (return 0, caller falls back to interpreter via
    // OpApply's deopt-to-interpreter path; see aura_jit.cpp OpApply
    // emit). bridge_epoch was stamped at aura_alloc_closure from the
    // current C-runtime tracker (aura_get_current_bridge_epoch), which
    // the C++ service.ixx::bump_bridge_epoch keeps in sync via
    // aura_set_current_bridge_epoch. defuse_version_ was stamped at
    // alloc from aura_get_aot_defuse_version() (kept in sync by
    // aura_set_aot_defuse_version from the C++ side).
    if (closure_heap[id].bridge_epoch != aura_get_current_bridge_epoch()) {
        return 0;
    }
    if (closure_heap[id].defuse_version != aura_get_aot_defuse_version()) {
        return 0;
    }

    ScalarFn fn = closure_heap[id].fn;
    uint32_t env_count = closure_heap[id].env_count;

    if (env_count == 0) {
        // No captured env: call fn directly with args (backward compat for tests)
        return aot_invoke(fn, args, (uint32_t)argc);
    }

    // Set up locals from captured env + args.
    // The closure expects: locals[0..env_count-1] = env, locals[env_count..] = args.
    uint32_t nargs = (uint32_t)argc;
    uint32_t raw_locals = closure_heap[id].local_count;
    uint32_t nlocals = env_count + nargs;
    if (raw_locals > nlocals)
        nlocals = raw_locals;
    if (nlocals < 16)
        nlocals = 16;

    int64_t stack_buf[64];
    int64_t* locals = stack_buf;
    if (nlocals > 64) {
        locals = (int64_t*)malloc((size_t)nlocals * sizeof(int64_t));
        if (locals == NULL)
            return 11; // void: OOM must not dereference a null locals
    }
    for (uint32_t i = 0; i < nlocals; ++i)
        locals[i] = 0;

    for (uint32_t i = 0; i < env_count && i < closure_heap[id].env_count; ++i)
        locals[i] = closure_heap[id].env[i];

    for (uint32_t i = 0; i < nargs; ++i)
        locals[env_count + i] = args[i];

    // Set env offset for test functions (defined in runtime_test_harness.c)
    g_env_offset = (int)env_count;
    int64_t result = aot_invoke(fn, locals, nargs);

    if (nlocals > 64)
        free(locals);
    return result;
}

void aura_drop_closure(int64_t closure_id) {
    uint64_t id = (uint64_t)closure_id;
    if (id >= closure_count || !closure_heap[id].live)
        return;
    // Issue #106 sub-task 3: recurse on env slots before
    // marking self dead. Env slots can hold fixnums, pairs,
    // cells, or other closures. Dispatch by:
    //   1. IS_PAIR(v) — exact low-bit tag match
    //   2. in-range live cell id — bounds + live check
    //   3. same for closure id
    // Order-safe: env slots dropped before self is marked
    // dead. A fixnum that happens to land in an id range is
    // safe (the live check fails on unallocated slots).
    uint32_t env_count = closure_heap[id].env_count;
    for (uint32_t i = 0; i < env_count; ++i) {
        int64_t v = closure_heap[id].env[i];
        if (IS_PAIR(v)) {
            aura_drop_pair(v);
        } else if (v >= 0 && (uint64_t)v < cell_count && cell_heap[v].live) {
            aura_drop_cell(v);
        } else if (v >= 0 && (uint64_t)v < closure_count && closure_heap[v].live) {
            aura_drop_closure(v);
        }
        // else: fixnum or out-of-range id — no drop
    }
    closure_heap[id].live = false;
    if (closure_free_count < FREE_LIST_CAP)
        closure_free_list[closure_free_count++] = (int64_t)id;
}

// ═══════════════════════════════════════════════════════════
// String heap
// ═══════════════════════════════════════════════════════════

#define MAX_STRINGS 65536
static char** string_heap = NULL;
static uint64_t string_count = 0;
static uint64_t string_capacity = 0;

/* Issue #4502 F2: the legacy `id + 0x10000000` string encoding is gone
 * (even ids were fixnums, fixnums >= 2^27 displayed as strings). Runtime
 * strings use the shared boxed encoding MAKE_STRING_SENTINEL / STRING_IDX. */

int64_t aura_alloc_string(const char* s) {
    if (!string_heap) {
        string_capacity = 1024;
        string_heap = (char**)calloc(string_capacity, sizeof(char*));
    }
    if (string_count >= string_capacity) {
        uint64_t new_cap = string_capacity ? string_capacity * 2 : 1024;
        string_heap = (char**)realloc(string_heap, new_cap * sizeof(char*));
        if (!string_heap) {
            fprintf(stderr, "runtime: string OOM\n");
            exit(1);
        }
        memset(string_heap + string_capacity, 0, (new_cap - string_capacity) * sizeof(char*));
        string_capacity = new_cap;
    }
    uint64_t id = string_count++;
    string_heap[id] = s ? strdup(s) : strdup("");
    return MAKE_STRING_SENTINEL(id); // #4502 F2: boxed string (low2 11)
}

const char* aura_string_ref(int64_t str_id) {
    if (!IS_STRING(str_id))
        return "";
    uint64_t id = (uint64_t)STRING_IDX(str_id);
    if (id >= string_count)
        return "";
    return string_heap[id] ? string_heap[id] : "";
}

// ═══════════════════════════════════════════════════════════
// Type coercion (CastOp) — mirrors aura_jit_runtime.cpp:497
// Called by AOT-compiled lambdas when the IR's TypeSpecializationWrap
// pass inserts a CastOp instruction (e.g. (- n 1) inside a stdlib
// function body that's been inlined via (import "std/...")).
// type_tag: 0=Int, 1=String, 2=Bool, 3=Dynamic/Any, 4=Float
// Must match the IR interpreter's CastOp cases exactly.
// ═══════════════════════════════════════════════════════════
// Forward decls: these are defined further down in this file but
// we call them from the CastOp implementation below.
extern double aura_float_ref(int64_t val);
extern int64_t aura_alloc_float(double d);

int64_t aura_cast_op(int64_t val, int64_t type_tag) {
    int is_bool = (val == AURA_V_FALSE || val == AURA_V_TRUE);
    int is_string = IS_STRING(val);
    int is_fixnum = IS_FIXNUM(val); // #4482
    int is_float = AURA_IS_FLOAT(val);
    /* Issue #5933: tags 8..15 are the strict (checked) form used by typed
       parameter / annotation boundaries. The AOT runtime has no error
       value: a mismatch reports on stderr and yields 0 (same face as its
       other primitive failures). */
    int strict = type_tag >= 8;
    int base_tag = strict ? (int)(type_tag - 8) : (int)type_tag;

    switch (base_tag) {
        case 0: { // Coerce to Int
            if (is_fixnum)
                return val;
            if (strict) {
                fprintf(stderr, "error: type error: runtime type mismatch: expected Int\n");
                return 0;
            }
            if (is_bool)
                return (val == 7) ? 2 : 0;
            if (is_string) {
                const char* s = aura_string_ref(val);
                if (s && *s)
                    return (int64_t)atoll(s) << 1;
            }
            if (is_float) {
                // Delegate to aura_float_ref (same TU) to round-trip
                // the float, then convert to int.
                double d = aura_float_ref(val);
                return (int64_t)d << 1;
            }
            return 0;
        }
        case 1: { // Coerce to String
            if (is_string)
                return val;
            if (strict) {
                fprintf(stderr, "error: type error: runtime type mismatch: expected String\n");
                return 0;
            }
            char buf[64];
            if (is_fixnum)
                snprintf(buf, sizeof(buf), "%lld", (long long)(val >> 1));
            else if (is_bool)
                snprintf(buf, sizeof(buf), "%s", (val == 7) ? "#t" : "#f");
            else if (is_float) {
                double d = aura_float_ref(val);
                snprintf(buf, sizeof(buf), "%g", d);
            } else
                return val;
            return aura_alloc_string(buf);
        }
        case 2: { // Coerce to Bool
            if (strict && !is_bool) {
                fprintf(stderr, "error: type error: runtime type mismatch: expected Bool\n");
                return 0;
            }
            return (val == 3) ? 3 : 7;
        }
        case 4: { // Coerce to Float
            if (is_float)
                return val;
            if (strict) {
                fprintf(stderr, "error: type error: runtime type mismatch: expected Float\n");
                return 0;
            }
            if (is_fixnum) {
                // Allocate the float in the pool and return the
                // biased index. Uses aura_alloc_float (same TU).
                return aura_alloc_float((double)(val >> 1));
            }
            if (is_string) {
                const char* s = aura_string_ref(val);
                if (s && *s)
                    return aura_alloc_float(atof(s));
            }
            if (is_bool)
                return aura_alloc_float((val == 7) ? 1.0 : 0.0);
            return val;
        }
        default: // Dynamic / unknown: pass through
            return val;
    }
}

// ═══════════════════════════════════════════════════════════
// Primitive dispatch table (for primitives used as closures)
// ═══════════════════════════════════════════════════════════
// When OpPrimitive (AOT mode) stores a negative sentinel -(slot+1),
// aura_closure_call detects the negative value and dispatches
// to this table instead of the closure heap.
//
// The table is populated at startup by constructor code generated
// by the compiler (aura_set_prim_registration). The generated code
// calls aura_register_primitive_fn for each evaluator primitive slot.
// The dispatch function is also generated by the compiler to match
// the evaluator's exact slot numbering (which depends on C++
// unordered_map iteration order).

// Register a primitive function for a given slot.
// Called by aura_aot_register_prims() (generated by compiler).
static int g_prim_reg_count = 0;

// ── Float pool operations ──────────────────────────────
// Issue #613: v2 float encoding. Pre-#613 the encoding was
// `FLOAT_BIAS - idx` (no shift), which interleaved (v&3) values
// across all 4 tag slots once the v2 dispatch table (#571) was
// introduced. With the v2 shift, every encoded float has (v&3)==0
// (same shape as fixnums; the range check disambiguates). The
// pool index is stored shifted left by 2, so the max idx drops
// from 2^62 to 2^60 — still plenty.
#define IS_FLOAT(v) AURA_IS_FLOAT(v)
#define FLOAT_IDX(v) ((int)AURA_FLOAT_IDX(v))
#define MAKE_FLOAT_RAW(idx) AURA_MAKE_FLOAT(idx)

static double* float_pool = NULL;
static int float_count = 0;
static int float_capacity = 0;

double aura_float_ref(int64_t val) {
    if (!IS_FLOAT(val))
        return 0.0;
    if (!AURA_IS_POOLED_FLOAT(val)) {
        uint64_t bits = aura_abi_inline_float_bits((uint64_t)val);
        double out = 0.0;
        memcpy(&out, &bits, sizeof out);
        return out;
    }
    int idx = FLOAT_IDX(val);
    if (idx >= 0 && idx < float_count)
        return float_pool[idx];
    return 0.0;
}

int64_t aura_alloc_float(double d) {
    uint64_t bits = 0;
    memcpy(&bits, &d, sizeof bits);
    uint64_t inline_v = aura_abi_try_inline_float(bits);
    if (inline_v != 0)
        return (int64_t)inline_v;
    if (float_count >= float_capacity) {
        int new_cap = float_capacity == 0 ? 16 : float_capacity * 2;
        double* new_pool = (double*)realloc(float_pool, (size_t)new_cap * sizeof(double));
        if (!new_pool)
            return 0;
        float_pool = new_pool;
        float_capacity = new_cap;
    }
    int idx = float_count++;
    float_pool[idx] = d;
    return MAKE_FLOAT_RAW(idx);
}

// Issue #136: Reset string and float pools for session isolation.
// Called between serve-async sessions / fuzz iterations / multi-session
// tests. Without this, the pools grow without bound across sessions
// (string_heap, float_pool are never shrunk once allocated).
//
// Note: aura_bump_reset() resets only the bump arena. This function
// resets the long-lived pools. Callers wanting full session reset
// should call both.
void aura_reset_runtime(void) {
    // Strings: free each strdup'd buffer, then free the heap array
    if (string_heap) {
        for (uint64_t i = 0; i < string_count; ++i) {
            if (string_heap[i]) {
                free(string_heap[i]);
                string_heap[i] = NULL;
            }
        }
        string_count = 0;
        // Keep string_capacity for reuse; do NOT realloc to 0
        // (avoids the next alloc having to re-grow immediately).
    }
    // Floats: just reset count; keep capacity
    float_count = 0;
}

void aura_register_primitive_fn(int64_t slot, int64_t fn_ptr) {
    uint64_t s = (uint64_t)slot;
    if (s < MAX_PRIM_SLOTS && fn_ptr != 0) {
        s_prim_fns[s] = (PrimFn)(intptr_t)fn_ptr;
        g_prim_reg_count++;
    }
}

// Get registered primitive count (for debugging via display)
int64_t aura_prim_reg_count(void) {
    return (int64_t)g_prim_reg_count;
}

// Update aura_closure_call to dispatch primitives when called with
// a negative closure ID from OpPrimitive (AOT mode).
// Negative encoding: closure_id = -(prim_slot + 1)
// So prim_slot = -closure_id - 1

// ═══════════════════════════════════════════════════════════
// I/O primitives
// ═══════════════════════════════════════════════════════════

static int g_display_was_called = 0;

// ── Display a pair chain as proper/dotted list ────────────
static void aura_display_pair_chain(int64_t val) {
    putchar('(');
    int first = 1;
    while (IS_PAIR(val)) {
        if (!first)
            putchar(' ');
        first = 0;
        int64_t car_val = aura_pair_car(val);
        if (IS_PAIR(car_val))
            aura_display_pair_chain(car_val);
        else if (IS_SPECIAL(car_val))
            printf("%s", IS_UNSPEC(car_val)                 ? "#<unspecified>"
                         : SPECIAL_TAG(car_val) == KWD_TRUE ? "#t"
                         : SPECIAL_TAG(car_val) == KWD_VOID ? "()"
                                                            : "#f");
        else if (IS_FLOAT(car_val)) {
            printf("%g", aura_float_ref(car_val));
        } else if (IS_STRING(car_val))
            printf("%s", aura_string_ref(car_val));
        else
            printf("%ld", (long)(car_val >> 1));
        val = aura_pair_cdr(val);
    }
    if (IS_STRING(val))
        printf(" . %s", aura_string_ref(val));
    else if (val != 0 && !IS_PAIR(val) && !IS_SPECIAL(val))
        printf(" . %ld", (long)(val >> 1));
    else if (IS_SPECIAL(val) && SPECIAL_TAG(val) != KWD_VOID)
        printf(" . %s", IS_UNSPEC(val)                 ? "#<unspecified>"
                        : SPECIAL_TAG(val) == KWD_TRUE ? "#t"
                                                       : "#f");
    putchar(')');
}
// Issue #4727 follow-up: standalone AOT symbol table.
// #4727 makes a quoted identifier atom a first-class symbol whose payload
// indexes an evaluator-global name table; the emitter calls
// aura_intern_symbol(name) to build that payload. The host/JIT provides the
// definition in aura_jit_runtime.cpp, but --emit-binary links only this file,
// so every module using a quoted symbol failed to link with
//   undefined reference to aura_intern_symbol
// Keep a runtime-local name table: identity is still name identity inside one
// AOT binary, and printing can recover the name.
static char** g_aot_symbol_names = NULL;
static size_t g_aot_symbol_count = 0;
static size_t g_aot_symbol_cap = 0;

__attribute__((weak)) int64_t aura_intern_symbol(const char* name) {
    const char* n = name ? name : "";
    for (size_t i = 0; i < g_aot_symbol_count; ++i) {
        if (g_aot_symbol_names[i] && strcmp(g_aot_symbol_names[i], n) == 0)
            return AURA_MAKE_SYMBOL((long long)i);
    }
    if (g_aot_symbol_count == g_aot_symbol_cap) {
        size_t cap = g_aot_symbol_cap ? g_aot_symbol_cap * 2 : 64;
        char** grown = (char**)realloc(g_aot_symbol_names, cap * sizeof(char*));
        if (!grown)
            return AURA_MAKE_SYMBOL(0);
        g_aot_symbol_names = grown;
        g_aot_symbol_cap = cap;
    }
    size_t len = strlen(n);
    char* copy = (char*)malloc(len + 1);
    if (!copy)
        return AURA_MAKE_SYMBOL(0);
    memcpy(copy, n, len + 1);
    g_aot_symbol_names[g_aot_symbol_count] = copy;
    return AURA_MAKE_SYMBOL((long long)g_aot_symbol_count++);
}

__attribute__((weak)) const char* aura_symbol_name(int64_t idx) {
    if (idx < 0 || (size_t)idx >= g_aot_symbol_count)
        return NULL;
    return g_aot_symbol_names[idx];
}

// Issue #5547 / #5558: standalone LLVM AOT multiply outside
// [-2^62, 2^62-1]. The interpreter's user-visible line is this text.
// Strong: the emitted image calls it, and the host JIT does not.
void aura_aot_fixnum_overflow(void) {
    fprintf(stderr, "error: type error: integer overflow\n");
    fflush(stderr);
    exit(1);
}

// Issue #5558: add/sub overflow in the standalone image. The host JIT
// returns a catchable RefError word; the AOT image has no Error face, so
// use the same terminal path as AOT multiply.
int64_t aura_fixnum_overflow_error(void) {
    aura_aot_fixnum_overflow();
    return 0;
}

// Issue #5558: unwired AOT error-cause hook copies the word, matching the
// host JIT's "no hook installed" behavior.
int64_t aura_jit_error_cause(int64_t val) {
    return val;
}

int64_t aura_display_int(int64_t val) {
    // Check float before string since float-encoded values look like strings
    if (IS_FLOAT(val)) {
        double d = aura_float_ref(val);
        printf("%g", d);
    } else if (IS_STRING(val)) {
        printf("%s", aura_string_ref(val));
    } else if (AURA_IS_SYMBOL(val)) {
        const char* sym = aura_symbol_name((int64_t)AURA_SYMBOL_IDX(val));
        printf("%s", sym ? sym : "?");
    } else if (IS_PAIR(val)) {
        aura_display_pair_chain(val);
    } else if (IS_UNSPEC(val)) {
        printf("#<unspecified>");
    } else if (IS_SPECIAL(val)) {
        int st = SPECIAL_TAG(val);
        if (st == KWD_TRUE)
            printf("#t");
        else if (st == KWD_FALSE)
            printf("#f");
        else
            printf("()");
    } else if (val == 0) {
        printf("()");
    } else if (IS_FIXNUM(val)) {
        printf("%ld", (long)(val >> 1));
    } else {
        printf("%ld", (long)val);
    }
    fflush(stdout);
    g_display_was_called = 1;
    return val;
}

// ── Type-aware display ─────────────────────────────────
// Called by AOT codegen when type info is available.
// Falls back to aura_display_int for TAG_DYNAMIC.
int64_t aura_display_val(int64_t val, int type_tag) {
    switch (type_tag) {
        case TAG_BOOL:
            printf("%s", val ? "#t" : "#f");
            break;
        case TAG_VOID:
            printf("()");
            break;
        case TAG_PAIR:
            aura_display_pair_chain(val);
            break;
        case TAG_INT:
        default:
            if (IS_PAIR(val))
                aura_display_pair_chain(val);
            else if (IS_UNSPEC(val))
                printf("#<unspecified>");
            else if (IS_SPECIAL(val) && SPECIAL_TAG(val) == KWD_VOID)
                printf("()");
            else if (IS_SPECIAL(val))
                printf("%s", SPECIAL_TAG(val) == KWD_TRUE ? "#t" : "#f");
            else if (IS_STRING(val)) {
                const char* sp = aura_string_ref(val);
                printf("%s", sp ? sp : "<?>");
            } else if (val == 0)
                printf("()");
            else if (IS_FIXNUM(val))
                printf("%ld", (long)(val >> 1));
            else
                printf("%ld", (long)val);
            break;
    }
    fflush(stdout);
    g_display_was_called = 1;
    return val;
}

int64_t aura_display_char(int64_t val) {
    putchar((int)val);
    fflush(stdout);
    return val;
}

// Issue #2574: Scheme `write` string external form (quotes + escapes).
static void aura_fputs_scheme_write_string(const char* s) {
    if (!s)
        s = "";
    putchar('"');
    for (const unsigned char* p = (const unsigned char*)s; *p; ++p) {
        switch (*p) {
            case '"':
                fputs("\\\"", stdout);
                break;
            case '\\':
                fputs("\\\\", stdout);
                break;
            case '\n':
                fputs("\\n", stdout);
                break;
            case '\r':
                fputs("\\r", stdout);
                break;
            case '\t':
                fputs("\\t", stdout);
                break;
            default:
                if (*p < 0x20 || *p == 0x7f)
                    printf("\\x%02X;", (unsigned)*p);
                else
                    putchar((int)*p);
                break;
        }
    }
    putchar('"');
}

// Issue #2572 / #2575: JIT PrimCall Display/Write fast-path emits
// `aura_display_value(val, write_mode)` (i64 ABI). Host/JIT provides a
// strong def in aura_jit_runtime.cpp; standalone --emit-binary only
// links this runtime.c — without this symbol link fails:
//   undefined reference to `aura_display_value'
// write_mode: 0 = display (raw), 1 = write (quoted strings).
// AOT uses runtime.c tag macros (pairs / fixnums / specials / strings);
// reuse aura_display_int for the display path.
void aura_display_value(int64_t val, int64_t write_mode) {
    if (write_mode) {
        // write: quote string contents; other tags share display form
        const char* s = NULL;
        if (IS_STRING(val))
            s = aura_string_ref(val);
        if (s) {
            aura_fputs_scheme_write_string(s);
            fflush(stdout);
            g_display_was_called = 1;
            return;
        }
    }
    (void)aura_display_int(val);
}

void aura_newline(void) {
    putchar('\n');
    fflush(stdout);
}

// ── Primitive call dispatcher for AOT binaries ──────────────
// Called from LLVM-compiled code for non-inlined primitives.
// Signature must match LLVM IR: (prim_id, a1, a2, arg_count)
//
// Primitive IDs match the PrimId enum in the IR module:
//   8=display, 9=write, 10=newline, 30=quotient, 31=remainder
//   (other primitives use the evaluator's dispatch table)
//
// For AOT, we implement commonly-used primitives directly.
// Full primitive support is handled by the evaluator (JIT path).

// Internal: check if an int64_t value is a pair (a.k.a. cons cell)
// In Aura's tag scheme: heap objects (pairs/strings/closures) have low bit = 1
// Pairs and strings have the same tag format: (id << 2) | 1
static int is_pair_val(int64_t v) {
    return IS_PAIR(v);
}

// Issue #4472: one UTF-8 scalar, or one ill-formed byte. *adv is bytes
// consumed (at least 1 when i < n). The raw byte is the unit when the
// sequence is ill-formed, so a later well-formed sequence is not split.
static uint32_t utf8_unit_at_c(const char* s, size_t n, size_t i, size_t* adv) {
    unsigned char c0;
    int need;
    uint32_t cp;
    uint32_t minc;
    int k;
    if (!s || i >= n) {
        *adv = 0;
        return 0;
    }
    c0 = (unsigned char)s[i];
    *adv = 1;
    if (c0 < 0x80)
        return c0;
    need = 0;
    cp = 0;
    minc = 0;
    if (c0 >= 0xC2 && c0 <= 0xDF) {
        need = 2;
        cp = c0 & 0x1Fu;
        minc = 0x80;
    } else if (c0 >= 0xE0 && c0 <= 0xEF) {
        need = 3;
        cp = c0 & 0x0Fu;
        minc = 0x800;
    } else if (c0 >= 0xF0 && c0 <= 0xF4) {
        need = 4;
        cp = c0 & 0x07u;
        minc = 0x10000;
    } else {
        return c0;
    }
    if (i + (size_t)need > n)
        return c0;
    for (k = 1; k < need; ++k) {
        unsigned char ck = (unsigned char)s[i + (size_t)k];
        if ((ck & 0xC0u) != 0x80u)
            return c0;
        cp = (cp << 6) | (ck & 0x3Fu);
    }
    if (cp < minc || cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF))
        return c0;
    *adv = (size_t)need;
    return cp;
}

static size_t utf8_unit_count_c(const char* s) {
    size_t n, i, count, adv;
    if (!s)
        return 0;
    n = strlen(s);
    i = 0;
    count = 0;
    while (i < n) {
        (void)utf8_unit_at_c(s, n, i, &adv);
        if (adv == 0)
            break;
        i += adv;
        count++;
    }
    return count;
}

static size_t utf8_byte_offset_c(const char* s, size_t cp_index) {
    size_t n, i, seen, adv;
    if (!s)
        return 0;
    n = strlen(s);
    i = 0;
    seen = 0;
    while (seen < cp_index && i < n) {
        (void)utf8_unit_at_c(s, n, i, &adv);
        if (adv == 0)
            break;
        i += adv;
        seen++;
    }
    return i;
}

static int utf8_cp_at_c(const char* s, size_t cp_index, uint32_t* out) {
    size_t n, i, seen, adv;
    if (!s)
        return 0;
    n = strlen(s);
    i = 0;
    seen = 0;
    while (i < n) {
        uint32_t cp = utf8_unit_at_c(s, n, i, &adv);
        if (adv == 0)
            return 0;
        if (seen == cp_index) {
            *out = cp;
            return 1;
        }
        i += adv;
        seen++;
    }
    return 0;
}

// aura_prim_call: slow-path primitive dispatch for AOT-compiled binaries.
//
// Issue #2576: ABI is (prim_id, args*, count) — full N-arg vector.
// PrimId values MUST match the C++ PrimId enum in src/compiler/ir.ixx.
// If you add/remove/reorder a PrimId entry there, mirror it here.
//
// The fast-path prims (Display, Write, Newline, Quotient, Remainder,
// PairP, NullP) are inlined by the LLVM builder in src/compiler/aura_jit.cpp
// and rarely reach this function. Everything else falls through here.
int64_t aura_prim_call(int64_t prim_id, int64_t* args, int64_t argc) {
    int64_t a1 = (args && argc > 0) ? args[0] : 0;
    int64_t a2 = (args && argc > 1) ? args[1] : 0;
    int64_t a3 = (args && argc > 2) ? args[2] : 0;

    // Guard against corrupt prim_id: Aura PrimId has 44 entries (0..43).
    // An out-of-range value would otherwise hit the default branch and
    // hide the bug; bail early with 0 to surface the discrepancy.
    if (prim_id < 0 || prim_id > 43)
        return 0;

    switch (prim_id) {
        case 5: { // StringAppend — concatenate argc strings (Issue #2576 N-arg)
            size_t total = 0;
            for (int64_t i = 0; i < argc; ++i) {
                const char* s = aura_string_ref(args ? args[i] : 0);
                if (s)
                    total += strlen(s);
            }
            char* buf = (char*)malloc(total + 1);
            if (!buf)
                return aura_alloc_string("");
            size_t off = 0;
            for (int64_t i = 0; i < argc; ++i) {
                const char* s = aura_string_ref(args ? args[i] : 0);
                if (s && *s) {
                    size_t L = strlen(s);
                    memcpy(buf + off, s, L);
                    off += L;
                } else if (s) {
                    /* empty string contributes nothing */
                }
            }
            buf[off] = 0;
            int64_t result = aura_alloc_string(buf);
            free(buf);
            return result;
        }
        case 6: // StringLength — code points, fixnum-encoded (#4472)
            return ((int64_t)utf8_unit_count_c(aura_string_ref(a1))) << 1;
        case 7: { // StringRef — code point at a character index (#4472)
            const char* s = aura_string_ref(a1);
            int64_t idx = a2;
            uint32_t cp = 0;
            // a2 may be fixnum-encoded
            if ((idx & 1) == 0)
                idx >>= 1;
            if (idx < 0 || !utf8_cp_at_c(s, (size_t)idx, &cp))
                return 0;
            return (int64_t)cp;
        }
        case 8: { // Substring(s, start, end) — code-point bounds (#4472)
            const char* s = aura_string_ref(a1);
            int64_t start = a2;
            int64_t end = a3;
            size_t sb, eb, sub_len;
            char* buf;
            int64_t result;
            if ((start & 1) == 0)
                start >>= 1;
            if ((end & 1) == 0)
                end >>= 1;
            if (!s)
                return aura_alloc_string("");
            if (start < 0)
                start = 0;
            if (end < 0)
                end = 0;
            sb = utf8_byte_offset_c(s, (size_t)start);
            eb = utf8_byte_offset_c(s, (size_t)end);
            if (sb >= eb)
                return aura_alloc_string("");
            sub_len = eb - sb;
            buf = (char*)malloc(sub_len + 1);
            if (!buf)
                return aura_alloc_string("");
            memcpy(buf, s + sb, sub_len);
            buf[sub_len] = 0;
            result = aura_alloc_string(buf);
            free(buf);
            return result;
        }
        case 9: // StringEq — return pointer-tagged bool
            return strcmp(aura_string_ref(a1), aura_string_ref(a2)) == 0 ? 7 : 3;
        case 10: // StringLt — return pointer-tagged bool
            return strcmp(aura_string_ref(a1), aura_string_ref(a2)) < 0 ? 7 : 3;
        case 11: { // NumberToString — optional radix 2..36 (#4472)
            char buf[80];
            long val = IS_FIXNUM(a1) ? (a1 >> 1) : (long)a1;
            int radix = 10;
            int neg, i;
            unsigned long mag;
            char tmp[72];
            size_t o;
            if (argc > 1) {
                long r = IS_FIXNUM(a2) ? (a2 >> 1) : (long)a2;
                if (r < 2 || r > 36)
                    return 0;
                radix = (int)r;
            }
            if (radix == 10) {
                snprintf(buf, sizeof(buf), "%ld", val);
                return aura_alloc_string(buf);
            }
            neg = val < 0;
            mag = neg ? (unsigned long)(-(val + 1)) + 1UL : (unsigned long)val;
            if (mag == 0)
                return aura_alloc_string("0");
            i = 0;
            while (mag && i < (int)sizeof(tmp)) {
                unsigned d = (unsigned)(mag % (unsigned)radix);
                tmp[i++] = (char)(d < 10 ? '0' + d : 'a' + (d - 10));
                mag /= (unsigned)radix;
            }
            o = 0;
            if (neg && o + 1 < sizeof(buf))
                buf[o++] = '-';
            while (i > 0 && o + 1 < sizeof(buf))
                buf[o++] = tmp[--i];
            buf[o] = 0;
            return aura_alloc_string(buf);
        }
        case 12: { // StringToNumber — optional radix (#4472)
            const char* s = aura_string_ref(a1);
            int base = 10;
            char* end = NULL;
            long val;
            if (!s || !*s)
                return 0;
            if (argc > 1) {
                long r = IS_FIXNUM(a2) ? (a2 >> 1) : (long)a2;
                if (r < 2 || r > 36)
                    return 0;
                base = (int)r;
            }
            val = strtol(s, &end, base);
            return (int64_t)val;
        }
        case 13: // Display (fast-pathed, but keep as fallback)
            aura_display_int(a1);
            return a1;
        case 14: // Write
            printf("%ld", (long)a1);
            return a1;
        case 15: // Newline
            aura_newline();
            return 0;
        case 16: // Error
            fprintf(stderr, "error: %ld\n", (long)a1);
            fflush(stderr);
            return 0;
        case 17: // Assert
            if (a1 == 0)
                fprintf(stderr, "assertion failed\n");
            return a1;
        case 18: // Read
            // TODO: real stdin read; AOT path rarely hits this slow-path
            return 0;
        case 19: // ReadFile
            return 0;
        case 20: // WriteFile
            return 0;
        case 21:      // FileExists
            return 3; // #f
        case 22: {    // Gensym
            static int64_t gensym_counter = 0;
            char buf[64];
            snprintf(buf, sizeof(buf), "g%ld", (long)(++gensym_counter));
            return aura_alloc_string(buf);
        }
        case 23: {            // Apply: (apply f args) — call f with args from list
            int64_t f = a1;   // the function/closure/primitive
            int64_t lst = a2; // the argument list
            int64_t buf[256]; // argument buffer
            int count = 0;
            while (lst != 0 && IS_PAIR(lst) && count < 256) {
                buf[count++] = aura_pair_car(lst);
                lst = aura_pair_cdr(lst);
            }
            // Issue #5517: pass the real 256-slot buffer. The old 8-element
            // copy left aura_closure_call reading args[8..count-1] past the
            // array, exposing stack words as Aura values.
            return aura_closure_call(f, buf, count);
        }
        case 24:
        case 25:
        case 26:
        case 27:
        case 28:
        case 29:       // Vector primitives
            return 0;  // AOT path delegates vector ops via generated wrappers; stub
        case 30:       // Import
            return 11; // void
        case 31:
        case 32:
        case 33:
        case 34:       // Char primitives
            return a1; // pass through
        case 35:       // Quotient
            if (a2 == 0)
                return 0;
            return a1 / a2;
        case 36: // Remainder
            if (a2 == 0)
                return 0;
            return a1 % a2;
        case 37: { // ListLength — count elements in a pair chain (list)
            int64_t count = 0;
            int64_t val = a1;
            while (val != 0 && IS_PAIR(val)) { // heap pointer with tag=01
                count++;
                val = aura_pair_cdr(val);
            }
            return count << 1; // fixnum-encode
        }
        case 38: { // ListRef — nth element of a list
            int64_t val = a1;
            int64_t idx = a2 >> 1; // fixnum-decode
            int64_t i = 0;
            while (val != 0 && IS_PAIR(val) && i < idx) {
                val = aura_pair_cdr(val);
                i++;
            }
            if (val != 0 && IS_PAIR(val) && i == idx)
                return aura_pair_car(val);
            return 0;
        }
        case 39: { // ListReverse — reverse a pair chain
            int64_t input = a1;
            int64_t result = AURA_V_VOID; // empty list (#4502: was 0, a fixnum)
            while (IS_PAIR(input)) {
                int64_t car_val = aura_pair_car(input);
                result = aura_alloc_pair(car_val, result);
                input = aura_pair_cdr(input);
            }
            return result;
        }
        case 40: // Raise
            fprintf(stderr, "raise: %ld\n", (long)a1);
            return 0;
        case 41: // ErrorP
            // Tag check: raised values are stored as negative sentinels or
            // a special pair; for now treat any non-zero value as not-error.
            return a1 ? 3 : 7;
        case 42: // PairP (reached via OpPrimCall slow-path)
            return IS_PAIR(a1) ? 7 : 3;
        case 43: // NullP
            return (a1 == 0 || a1 == 11) ? 7 : 3;
        default:
            // Hash (0-4) and any unhandled prim: return 0 to avoid spurious output.
            return 0;
    }
}

// Extern: env offset for test functions (set before fn call)
// ═══════════════════════════════════════════════════════════
// Main entry point
// ═══════════════════════════════════════════════════════════
// __top__ is the entry function generated by LLVM compilation.
#ifdef TEST_BUILD
// Stub for unit test build (no LLVM compiled __top__ available)
int64_t __top__(int64_t* args, uint32_t argc) {
    (void)args;
    (void)argc;
    return 0;
}
#else
int64_t __top__(int64_t* args, uint32_t argc);
#endif

// ═══════════════════════════════════════════════════════════════════════
// Issue #1995 (B-012 / B-020): weak stubs for 17 aura_* runtime symbols
// referenced by the LLVM-emitted .o from aura_jit.cpp (ExternalLinkage
// Function* + lower() CreateCall per matched opcode). Standalone AOT
// links only runtime.o + the LLVM-emitted .o + registration .c; the
// host-side bridge (aura_jit_bridge.cpp) is NOT linked, so every aura_*
// reference in the emitted IR must be resolvable from runtime.c.
//
// All stubs are marked __attribute__((weak)) so the host-build bridge
// (aura_jit_bridge.cpp) wins when both are linked (no double-def).
// Standalone-AOT falls through to these no-op / safe-default impls —
// standalone AOT is single-threaded so all concurrency / bridge-epoch
// probes return safe defaults (0 / NULL).
// ═══════════════════════════════════════════════════════════════════════

// OpMakePair L2 pair alloc — standalone AOT: pair alloc unsupported
// (bump allocator doesn't model pair cells in standalone AOT path).
__attribute__((weak)) void* aura_alloc_pair_arena(void* arena, unsigned long sz) {
    (void)arena;
    (void)sz;
    return (void*)0;
}

// OpMakeClosure arena path — standalone AOT: closure arena unsupported.
__attribute__((weak)) void* aura_alloc_closure_arena(void* arena, unsigned long sz) {
    (void)arena;
    (void)sz;
    return (void*)0;
}

// OpArenaPush / OpArenaPop — bump allocator already exists in runtime.c
// (aura_bump_*); standalone AOT emits these for explicit arena opcodes
// but the standalone runtime doesn't model arena depth — no-op.
__attribute__((weak)) void aura_arena_push(void* arena, uint32_t v) {
    (void)arena;
    (void)v;
}
__attribute__((weak)) void aura_arena_pop(void* arena) {
    (void)arena;
}

// OpTopCellLoad — standalone AOT has no TopCell model; return 0.
__attribute__((weak)) int64_t aura_top_cell_get(uint32_t cell_id) {
    (void)cell_id;
    return 0;
}

// OpHashRef / OpHashSet / OpHashRemove — standalone AOT has no
// hash table model; return NULL / 0. The hash refs are inlined
// into the emitted IR via aura_hash_ref (JIT inlines); the
// bridge-internal helpers aura_hash_get_flat_table / aura_hash_key_eq
// are referenced from OpHashRef inline-scan code paths.
__attribute__((weak)) void* aura_hash_get_flat_table(void* env_ptr, uint32_t env_id) {
    (void)env_ptr;
    (void)env_id;
    return (void*)0;
}
__attribute__((weak)) int aura_hash_key_eq(uint64_t a, uint64_t b) {
    return a == b;
}
__attribute__((weak)) void* aura_hash_ref(void* tbl, uint64_t key) {
    (void)tbl;
    (void)key;
    return (void*)0;
}

// Issue #4855: the emitted IR calls this when a hash-ref key is absent.
// The standalone AOT runtime has no evaluator hook wired, so the missing
// key keeps the void sentinel (11) -- the same shape the light-link stub
// (src/compiler/runtime_bridge_stub.cpp) returns. Without the symbol here
// the AOT link fails with "undefined reference to
// aura_hash_ref_miss_error" and --emit-binary produces no binary.
__attribute__((weak)) int64_t aura_hash_ref_miss_error(int64_t key_val) {
    (void)key_val;
    return 11; // void sentinel (no evaluator wired)
}

// Issue #5175: OpHashRef's inline scan now falls through to the
// evaluator's hash-ref primitive on a miss (aura_jit_eval_hash_ref)
// instead of calling aura_hash_ref_miss_error directly. That renamed
// the emitted symbol, and the new one is defined only in the host TUs
// (src/compiler/service.ixx strong, src/compiler/aura_jit_prim_dispatch_stub.cpp
// weak) - neither of which the standalone --emit-binary link compiles.
// So the emitted .o referenced a symbol no one defines, the link failed
// with "undefined reference to aura_jit_eval_hash_ref", and --emit-binary
// produced no binary for every emit:* case that reaches a hash-ref.
//
// Standalone AOT has no evaluator and no owner wired, so this must do
// exactly what the host does with no owner: fall through to the
// missing-key error, which this file already provides. Same value the
// AOT path produced before the rename, so the emit:* results are
// unchanged.
__attribute__((weak)) int64_t aura_jit_eval_hash_ref(int64_t hash_val, int64_t key_val) {
    (void)hash_val;
    return aura_hash_ref_miss_error(key_val);
}
__attribute__((weak)) int aura_hash_set(void* tbl, uint64_t key, void* val) {
    (void)tbl;
    (void)key;
    (void)val;
    return 0;
}
__attribute__((weak)) int aura_hash_remove(void* tbl, uint64_t key) {
    (void)tbl;
    (void)key;
    return 0;
}

// Issue #4640 follow-up: the OpHashRef / OpHashSet inline-scan code
// paths call aura_hash_splitmix64 (the per-key hash) and
// aura_hash_probe_slot (the linear probe) as EXTERNAL symbols
// (src/compiler/aura_jit.cpp declares them ExternalLinkage). The
// in-process JIT resolves them from aura_jit_runtime.cpp; the
// standalone AOT image links lib/runtime.c, which never grew the
// pair -- so an emit whose image contains a hash function (the
// std/hash module is inlined by the std prelude) failed to LINK
// with "undefined reference to aura_hash_splitmix64" and no binary
// was produced at all.
//
// The math mirrors aura_jit_runtime.cpp exactly (same splitmix64
// finalizer, same (h + i) % cap probe), so an AOT image that grows a
// real hash table later hashes identically to the interpreter.
__attribute__((weak)) uint64_t aura_hash_splitmix64(int64_t key) {
    uint64_t x = (uint64_t)key;
    x ^= x >> 33;
    x *= 0xff51afd7ed558ccdULL;
    x ^= x >> 33;
    x *= 0xc4ceb9fe1a85ec53ULL;
    x ^= x >> 33;
    return x;
}
__attribute__((weak)) uint64_t aura_hash_probe_slot(uint64_t h, uint64_t i, uint64_t cap) {
    if (cap == 0)
        return 0;
    return (h + i) % cap;
}

// OpGuardShape — return 0 (no guard invalidation in standalone AOT).
__attribute__((weak)) int aura_jit_guard_shape_epoch_check(const char* fn_name) {
    (void)fn_name;
    return 0;
}

// OpApply prologue / deopt path — return 0 (no stale-epoch detection
// in standalone AOT; single-threaded, no host bridge to deopt to).
__attribute__((weak)) int aura_jit_is_fn_epoch_stale(const char* fn_name,
                                                     unsigned long long current_bridge_epoch) {
    (void)fn_name;
    (void)current_bridge_epoch;
    return 0;
}
__attribute__((weak)) long long aura_jit_deopt_to_interpreter(const char* fn_name) {
    (void)fn_name;
    return 0;
}

// Issue #4451: OpCall / OpApply peek the prologue-deopt sentinel after
// aura_closure_call and return 0 when the callee refused. Standalone
// --emit-binary links only this file, so the symbol must exist here.
// No host TLS in standalone AOT: peek stays 0 and the call result is
// published. aura_jit_bridge.cpp's strong def overrides this in-process.
__attribute__((weak)) int aura_jit_peek_prologue_deopt_sentinel(void) {
    return 0;
}

// Issue #3988: OpJump back-edge hold-budget / force-safepoint poll —
// return 0 (no safepoint requested, keep running). Standalone AOT is
// single-threaded with no Fiber scheduler / hold budget to yield to;
// the strong host def (evaluator_fiber_mutation.cpp) wins when linked.
__attribute__((weak)) int aura_jit_poll_hold_budget_safepoint(void) {
    return 0;
}

// OpApply — return current bridge epoch from the standalone AOT store
// (mirrors aura_get_current_bridge_epoch; some call sites use the
// aura_jit_-prefixed variant).
extern unsigned long long aura_get_current_bridge_epoch(void);
__attribute__((weak)) unsigned long long aura_jit_get_current_bridge_epoch(void) {
    return aura_get_current_bridge_epoch();
}

// L2 SHAPE_PAIR defuse check — return standalone AOT defuse version.
extern unsigned long long aura_get_aot_defuse_version(void);
__attribute__((weak)) unsigned long long aura_get_defuse_version(void) {
    return aura_get_aot_defuse_version();
}

// OpHashRef inline scan body / tail — lock / unlock hooks for the
// hash-table probe loop. Standalone AOT is single-threaded; no-op.
__attribute__((weak)) void aura_lock_workspace_read(void* ws) {
    (void)ws;
}
__attribute__((weak)) void aura_unlock_workspace_read(void* ws) {
    (void)ws;
}

#ifndef TEST_BUILD
int main(int argc, char** argv) {
    (void)argc;
    (void)argv;
    char anchor;
    aot_stack_arm((uintptr_t)&anchor);
    aura_bump_init();
    int64_t args[8] = {0};
    int64_t result = __top__(args, 0);
    aura_bump_reset();
    if (!g_display_was_called) {
        // Use type-aware display for the top-level result.
        // This handles bool sentinels (#t → INT64_MIN), pairs, and ints.
        if (result != 0)
            aura_display_int(result);
        printf("\n");
    } else if (result != 0) {
        printf("\n"); // newline after display output
    }
    return 0;
}
#endif
