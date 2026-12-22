/* lib/rt/ext.c — load aura_ext ABI 1 shared libraries into one primitive table.
 *
 * Linked into the aura process and compiled again into each --emit-binary
 * image (every C file under lib/rt). Host callbacks are installed by the process via
 * aura_ext_set_host; this file does not mint evaluator or AOT values itself.
 *
 * Strict C17. Function symbols are copied with memcpy.
 */
#define _GNU_SOURCE

#include "ext_loader.h"

#include <dlfcn.h>
#include <errno.h>
#include <poll.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct ExtPrim {
    char* name;
    char* sig;
    uint32_t effects;
    uint32_t flags;
    uint32_t nargs;
    void* fn;
    int image;
    int from_cfunc;
} ExtPrim;

typedef struct ExtImage {
    void* lib;
    char* owner;
    int live;
} ExtImage;

typedef struct ExtLoad {
    int image;
    const char* owner;
    uint32_t mark;
    int failed;
    char err[256];
} ExtLoad;

static ExtPrim* g_prims;
static uint32_t g_prim_n;
static uint32_t g_prim_cap;

static ExtImage* g_images;
static uint32_t g_image_n;
static uint32_t g_image_cap;

static aura_host_api g_host_copy;
static int g_host_ready;

static _Thread_local ExtLoad* tls_load;

/* Issue #6184: the extension table is process-global, but first loads and
 * lookups now run concurrently from multiple scheduler fibers/sessions.
 * Serialize every table access with one recursive spinlock: the lock is a
 * release/acquire publish barrier for the fully-registered image, and
 * ext_load_locked() reuses an existing live image for the same owner
 * (single-flight). The recursion depth is per-thread so an extension init
 * callback that re-enters the loader does not deadlock. */
static atomic_flag g_ext_lock = ATOMIC_FLAG_INIT;
static _Thread_local int t_ext_lock_depth = 0;

static void ext_lock(void) {
    if (t_ext_lock_depth > 0) {
        t_ext_lock_depth += 1;
        return;
    }
    while (atomic_flag_test_and_set_explicit(&g_ext_lock, memory_order_acquire)) {
#if defined(__aarch64__)
        __asm__ __volatile__("yield" ::: "memory");
#elif defined(__x86_64__)
        __builtin_ia32_pause();
#endif
    }
    t_ext_lock_depth = 1;
}

static void ext_unlock(void) {
    if (t_ext_lock_depth <= 0)
        return;
    t_ext_lock_depth -= 1;
    if (t_ext_lock_depth == 0)
        atomic_flag_clear_explicit(&g_ext_lock, memory_order_release);
}

static void set_err(char* err, size_t cap, const char* msg) {
    if (msg == 0)
        msg = "error: extension load failed";
    if (err != 0 && cap > 0) {
        snprintf(err, cap, "%s", msg);
        err[cap - 1] = '\0';
    }
    fprintf(stderr, "%s\n", msg);
}

static int name_ok(const char* text) {
    size_t i;
    if (text == 0 || text[0] == '\0')
        return 0;
    if (strlen(text) >= (size_t)AURA_EXT_NAME_CAP)
        return 0;
    for (i = 0; text[i] != '\0'; ++i) {
        unsigned char c = (unsigned char)text[i];
        if (c <= 32u || c == ':' || c == '/')
            return 0;
    }
    return 1;
}

static int qualify(char* out, size_t cap, const char* owner, const char* name) {
    size_t owner_n;
    size_t name_n;
    if (name == 0 || name[0] == '\0' || strlen(name) >= cap)
        return -1;
    if (strchr(name, ':') != 0) {
        memcpy(out, name, strlen(name) + 1);
        return 0;
    }
    if (!name_ok(owner))
        return -1;
    owner_n = strlen(owner);
    name_n = strlen(name);
    if (owner_n + 1 + name_n >= cap)
        return -1;
    memcpy(out, owner, owner_n);
    out[owner_n] = ':';
    memcpy(out + owner_n + 1, name, name_n + 1);
    return 0;
}

static int find_name(const char* qualified) {
    uint32_t i;
    if (qualified == 0)
        return -1;
    for (i = 0; i < g_prim_n; ++i) {
        if (g_prims[i].name != 0 && strcmp(g_prims[i].name, qualified) == 0)
            return (int)i;
    }
    return -1;
}

static int grow_prims(void) {
    uint32_t cap = g_prim_cap == 0 ? 16u : g_prim_cap * 2u;
    ExtPrim* grown = (ExtPrim*)realloc(g_prims, (size_t)cap * sizeof *grown);
    if (grown == 0)
        return -1;
    g_prims = grown;
    g_prim_cap = cap;
    return 0;
}

static void drop_prims_from(uint32_t mark) {
    while (g_prim_n > mark) {
        g_prim_n -= 1;
        free(g_prims[g_prim_n].name);
        free(g_prims[g_prim_n].sig);
        g_prims[g_prim_n].name = 0;
        g_prims[g_prim_n].sig = 0;
        g_prims[g_prim_n].fn = 0;
    }
}

static char* dup_text(const char* text) {
    size_t n;
    char* out;
    if (text == 0)
        text = "";
    n = strlen(text);
    out = (char*)malloc(n + 1);
    if (out == 0)
        return 0;
    memcpy(out, text, n + 1);
    return out;
}

static void reg_one(const aura_prim_desc* desc) {
    ExtLoad* load = tls_load;
    char qualified[AURA_EXT_NAME_CAP];
    char message[256];
    ExtPrim* row;
    if (load == 0 || load->failed)
        return;
    if (desc == 0 || desc->fn == 0 || desc->name == 0) {
        load->failed = 1;
        snprintf(load->err, sizeof load->err, "error: bad primitive descriptor");
        return;
    }
    if (qualify(qualified, sizeof qualified, load->owner, desc->name) != 0) {
        load->failed = 1;
        snprintf(load->err, sizeof load->err, "error: bad primitive name");
        return;
    }
    if (find_name(qualified) >= 0) {
        load->failed = 1;
        snprintf(message, sizeof message, "error: duplicate primitive \"%s\"", qualified);
        snprintf(load->err, sizeof load->err, "%s", message);
        return;
    }
    if (g_prim_n == g_prim_cap && grow_prims() != 0) {
        load->failed = 1;
        snprintf(load->err, sizeof load->err, "error: out of memory");
        return;
    }
    row = &g_prims[g_prim_n];
    memset(row, 0, sizeof *row);
    row->name = dup_text(qualified);
    row->sig = dup_text(desc->sig != 0 ? desc->sig : "() -> Void");
    if (row->name == 0 || row->sig == 0) {
        free(row->name);
        free(row->sig);
        load->failed = 1;
        snprintf(load->err, sizeof load->err, "error: out of memory");
        return;
    }
    row->effects = desc->effects;
    row->flags = desc->flags;
    row->nargs = aura_ext_count_args(row->sig);
    /* Function pointer to object pointer: memcpy, same as lib/rt/ffi.c. */
    _Static_assert(sizeof(desc->fn) == sizeof(row->fn), "ext fn pointer width");
    memcpy(&row->fn, &desc->fn, sizeof row->fn);
    row->image = load->image;
    row->from_cfunc = 0;
    g_prim_n += 1;
}

uint32_t aura_ext_count_args(const char* sig) {
    const char* open;
    const char* close;
    const char* cursor;
    char first[32];
    size_t first_n = 0;
    uint32_t count = 0;
    int in_token = 0;
    if (sig == 0)
        return 0;
    open = strchr(sig, '(');
    close = strchr(sig, ')');
    if (open == 0 || close == 0 || close < open)
        return 0;
    first[0] = '\0';
    for (cursor = open + 1; cursor < close; ++cursor) {
        if (*cursor == ' ' || *cursor == '\t') {
            if (in_token) {
                count += 1;
                in_token = 0;
            }
            continue;
        }
        if (!in_token) {
            in_token = 1;
            if (count == 0)
                first_n = 0;
        }
        if (count == 0 && first_n + 1 < sizeof first)
            first[first_n++] = *cursor;
    }
    if (in_token)
        count += 1;
    first[first_n] = '\0';
    if (count == 1 && strcmp(first, "Void") == 0)
        return 0;
    return count;
}

static int read_u32_symbol(void* lib, const char* name, uint32_t* out) {
    void* sym = dlsym(lib, name);
    if (sym == 0)
        return -1;
    memcpy(out, sym, sizeof *out);
    return 0;
}

static int ext_load_locked(const char* path, const char* owner, char* err, size_t err_cap) {
    void* lib;
    uint32_t abi = 0;
    uint32_t value_abi = 0;
    void* init_sym = 0;
    int (*init_fn)(const aura_host_api*, void (*)(const aura_prim_desc*));
    ExtLoad load;
    uint32_t image_index;
    char message[256];
    int init_rc;
    if (err != 0 && err_cap > 0)
        err[0] = '\0';
    if (path == 0 || path[0] == '\0') {
        set_err(err, err_cap, "error: missing extension path");
        return 0;
    }
    if (!name_ok(owner)) {
        set_err(err, err_cap, "error: bad package name");
        return 0;
    }
    if (!g_host_ready) {
        set_err(err, err_cap, "error: extension host is not installed");
        return 0;
    }
    /* Single-flight per owner: a concurrent first load that loses the race
     * observes the fully published image instead of dlopening/registering a
     * duplicate (which used to corrupt g_prims / fail duplicate names). */
    {
        uint32_t existing;
        for (existing = 1; existing < g_image_n; ++existing) {
            if (g_images[existing].live && g_images[existing].owner != 0 &&
                strcmp(g_images[existing].owner, owner) == 0)
                return (int)existing;
        }
    }
    lib = dlopen(path, RTLD_NOW | RTLD_LOCAL);
    if (lib == 0) {
        const char* why = dlerror();
        snprintf(message, sizeof message, "error: dlopen failed%s%s", why != 0 ? ": " : "",
                 why != 0 ? why : "");
        set_err(err, err_cap, message);
        return 0;
    }
    dlerror();
    if (read_u32_symbol(lib, "aura_ext_abi", &abi) != 0 ||
        read_u32_symbol(lib, "aura_ext_value_abi", &value_abi) != 0) {
        dlclose(lib);
        set_err(err, err_cap, "error: abi symbol missing");
        return 0;
    }
    if (abi != (uint32_t)AURA_EXT_ABI) {
        dlclose(lib);
        snprintf(message, sizeof message, "error: abi %u does not match %u", abi,
                 (unsigned)AURA_EXT_ABI);
        set_err(err, err_cap, message);
        return 0;
    }
    if (value_abi != (uint32_t)AURA_VALUE_ABI) {
        dlclose(lib);
        snprintf(message, sizeof message, "error: value_abi %u does not match %u", value_abi,
                 (unsigned)AURA_VALUE_ABI);
        set_err(err, err_cap, message);
        return 0;
    }
    init_sym = dlsym(lib, "aura_ext_init");
    if (init_sym == 0) {
        dlclose(lib);
        set_err(err, err_cap, "error: missing aura_ext_init");
        return 0;
    }
    _Static_assert(sizeof init_fn == sizeof init_sym, "ext init pointer width");
    memcpy(&init_fn, &init_sym, sizeof init_fn);
    if (g_image_n == g_image_cap) {
        uint32_t cap = g_image_cap == 0 ? 4u : g_image_cap * 2u;
        ExtImage* grown = (ExtImage*)realloc(g_images, (size_t)cap * sizeof *grown);
        if (grown == 0) {
            dlclose(lib);
            set_err(err, err_cap, "error: out of memory");
            return 0;
        }
        g_images = grown;
        g_image_cap = cap;
    }
    if (g_image_n == 0) {
        memset(&g_images[0], 0, sizeof g_images[0]);
        g_image_n = 1;
    }
    image_index = g_image_n++;
    memset(&g_images[image_index], 0, sizeof g_images[image_index]);
    g_images[image_index].lib = lib;
    g_images[image_index].owner = dup_text(owner);
    g_images[image_index].live = 1;
    if (g_images[image_index].owner == 0) {
        g_images[image_index].live = 0;
        g_image_n -= 1;
        dlclose(lib);
        set_err(err, err_cap, "error: out of memory");
        return 0;
    }
    memset(&load, 0, sizeof load);
    load.image = (int)image_index;
    load.owner = owner;
    load.mark = g_prim_n;
    tls_load = &load;
    init_rc = init_fn(&g_host_copy, reg_one);
    tls_load = 0;
    if (init_rc != 0 || load.failed) {
        const char* why = load.failed ? load.err : "error: aura_ext_init failed";
        drop_prims_from(load.mark);
        g_images[image_index].live = 0;
        free(g_images[image_index].owner);
        g_images[image_index].owner = 0;
        g_images[image_index].lib = 0;
        dlclose(lib);
        set_err(err, err_cap, why);
        return 0;
    }
    return (int)image_index;
}

int aura_ext_load(const char* path, const char* owner, char* err, size_t err_cap) {
    int image;
    ext_lock();
    image = ext_load_locked(path, owner, err, err_cap);
    ext_unlock();
    return image;
}

static int ext_lookup_locked(int image, const char* name, aura_ext_sym* out) {
    char qualified[AURA_EXT_NAME_CAP];
    int found;
    ExtPrim* row;
    if (out == 0 || image <= 0 || (uint32_t)image >= g_image_n || !g_images[image].live)
        return 0;
    if (qualify(qualified, sizeof qualified, g_images[image].owner, name) != 0)
        return 0;
    found = find_name(qualified);
    if (found < 0)
        return 0;
    row = &g_prims[found];
    if (row->image != image || row->fn == 0)
        return 0;
    memset(out, 0, sizeof *out);
    snprintf(out->name, sizeof out->name, "%s", row->name);
    snprintf(out->sig, sizeof out->sig, "%s", row->sig != 0 ? row->sig : "");
    out->effects = row->effects;
    out->flags = row->flags;
    out->nargs = row->nargs;
    out->fn = row->fn;
    out->image = row->image;
    out->from_cfunc = row->from_cfunc;
    return 1;
}

int aura_ext_lookup(int image, const char* name, aura_ext_sym* out) {
    int found;
    ext_lock();
    found = ext_lookup_locked(image, name, out);
    ext_unlock();
    return found;
}

/* Issue #5709: the live image an owner loaded, or 0. A bundled package
 * (aura-git) loads once per process; later evaluators reuse the image. */
static int ext_image_of_locked(const char* owner) {
    uint32_t index;
    if (owner == 0)
        return 0;
    for (index = 1; index < g_image_n; ++index) {
        if (g_images[index].live && g_images[index].owner != 0 &&
            strcmp(g_images[index].owner, owner) == 0)
            return (int)index;
    }
    return 0;
}

int aura_ext_image_of(const char* owner) {
    int image;
    ext_lock();
    image = ext_image_of_locked(owner);
    ext_unlock();
    return image;
}

int aura_ext_is_registered(const char* qualified) {
    int registered;
    ext_lock();
    registered = find_name(qualified) >= 0 ? 1 : 0;
    ext_unlock();
    return registered;
}

static void ext_note_cfunc_locked(const char* name, const char* sig, void* fn) {
    char qualified[AURA_EXT_NAME_CAP];
    ExtPrim* row;
    if (name == 0 || name[0] == '\0' || fn == 0)
        return;
    if (strchr(name, ':') != 0) {
        if (strlen(name) >= sizeof qualified)
            return;
        memcpy(qualified, name, strlen(name) + 1);
    } else {
        if (strlen(name) + 2 >= sizeof qualified)
            return;
        memcpy(qualified, "c:", 2);
        memcpy(qualified + 2, name, strlen(name) + 1);
    }
    if (find_name(qualified) >= 0)
        return;
    if (g_prim_n == g_prim_cap && grow_prims() != 0)
        return;
    row = &g_prims[g_prim_n];
    memset(row, 0, sizeof *row);
    row->name = dup_text(qualified);
    row->sig = dup_text(sig != 0 ? sig : "() -> Void");
    if (row->name == 0 || row->sig == 0) {
        free(row->name);
        free(row->sig);
        return;
    }
    row->nargs = aura_ext_count_args(row->sig);
    row->fn = fn;
    row->from_cfunc = 1;
    row->image = 0;
    g_prim_n += 1;
}

void aura_ext_note_cfunc(const char* name, const char* sig, void* fn) {
    ext_lock();
    ext_note_cfunc_locked(name, sig, fn);
    ext_unlock();
}

static void ext_set_host_locked(const aura_host_api* host) {
    size_t bytes;
    memset(&g_host_copy, 0, sizeof g_host_copy);
    g_host_ready = 0;
    if (host == 0)
        return;
    bytes = host->size == 0 ? sizeof g_host_copy : (size_t)host->size;
    if (bytes > sizeof g_host_copy)
        bytes = sizeof g_host_copy;
    memcpy(&g_host_copy, host, bytes);
    g_host_copy.size = (uint32_t)sizeof g_host_copy;
    g_host_ready = 1;
}

void aura_ext_set_host(const aura_host_api* host) {
    ext_lock();
    ext_set_host_locked(host);
    ext_unlock();
}

const aura_host_api* aura_ext_host(void) {
    const aura_host_api* host;
    ext_lock();
    host = g_host_ready ? &g_host_copy : 0;
    ext_unlock();
    return host;
}

int aura_ext_wait_fd_poll(int fd, uint32_t events, int64_t timeout_ms) {
    struct pollfd pfd;
    int wait_ms;
    int rc;
    if (fd < 0 || events == 0u || (events & ~(AURA_EXT_FD_READ | AURA_EXT_FD_WRITE)) != 0u)
        return AURA_EXT_EINVAL;
    wait_ms = timeout_ms < 0 ? -1 : (timeout_ms > 3600000 ? 3600000 : (int)timeout_ms);
    memset(&pfd, 0, sizeof pfd);
    pfd.fd = fd;
    pfd.events = (short)(((events & AURA_EXT_FD_READ) != 0u ? POLLIN : 0) |
                         ((events & AURA_EXT_FD_WRITE) != 0u ? POLLOUT : 0));
    do {
        rc = poll(&pfd, 1, wait_ms);
    } while (rc < 0 && errno == EINTR);
    if (rc > 0)
        return AURA_EXT_OK;
    return rc == 0 ? AURA_EXT_ETIMEDOUT : AURA_EXT_EIO;
}

int aura_ext_offload_inline(void (*fn)(void* arg), void* arg) {
    if (fn != 0)
        fn(arg);
    return AURA_EXT_OK;
}
