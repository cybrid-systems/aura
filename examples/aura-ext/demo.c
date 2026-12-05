/* Example aura_ext ABI 1 library: adler32, a fixnum identity, and a
 * BLOCKING sleep_ms. sleep_ms calls nanosleep on this thread. The BLOCKING
 * flag is recorded for #5702; this .so does not schedule fibers.
 *
 *   gcc -shared -fPIC -O2 -I include examples/aura-ext/demo.c -o demo.so
 */
#define _POSIX_C_SOURCE 200809L

#include "aura_ext.h"

#include <time.h>

const uint32_t aura_ext_abi = AURA_EXT_ABI;
const uint32_t aura_ext_value_abi = AURA_VALUE_ABI;

static const aura_host_api* g_host;

static aura_v demo_adler32(const aura_v* args, size_t nargs) {
    const char* data = 0;
    size_t len = 0;
    size_t index;
    unsigned a = 1;
    unsigned b = 0;
    if (g_host == 0 || g_host->string_data == 0 || g_host->make_int == 0 || g_host->make_error == 0)
        return 0;
    if (nargs != 1 || g_host->string_data(args[0], &data, &len) != 0 || data == 0)
        return g_host->make_error("adler32: expected a string");
    for (index = 0; index < len; ++index) {
        a = (a + (unsigned char)data[index]) % 65521u;
        b = (b + a) % 65521u;
    }
    return g_host->make_int((int64_t)((b << 16) | a));
}

static aura_v demo_id(const aura_v* args, size_t nargs) {
    if (nargs != 1) {
        if (g_host != 0 && g_host->make_error != 0)
            return g_host->make_error("id: expected one value");
        return 0;
    }
    return args[0];
}

static aura_v demo_sleep_ms(const aura_v* args, size_t nargs) {
    int64_t ms = 0;
    struct timespec delay;
    if (g_host == 0 || g_host->as_int == 0 || g_host->make_int == 0 || g_host->make_error == 0)
        return 0;
    if (nargs != 1 || g_host->as_int(args[0], &ms) != 0 || ms < 0)
        return g_host->make_error("sleep_ms: expected a non-negative int");
    delay.tv_sec = (time_t)(ms / 1000);
    delay.tv_nsec = (long)((ms % 1000) * 1000000L);
    nanosleep(&delay, 0);
    return g_host->make_int(0);
}

static void publish(void (*reg)(const aura_prim_desc*), const char* name, const char* sig,
                    uint32_t flags, aura_v (*fn)(const aura_v*, size_t)) {
    aura_prim_desc desc;
    desc.name = name;
    desc.sig = sig;
    desc.effects = 0;
    desc.flags = flags;
    desc.fn = fn;
    reg(&desc);
}

int aura_ext_init(const aura_host_api* host, void (*reg)(const aura_prim_desc*)) {
    if (host == 0 || reg == 0)
        return 1;
    g_host = host;
    publish(reg, "adler32", "(String) -> Int", AURA_EXT_PURE, demo_adler32);
    publish(reg, "id", "(Int) -> Int", AURA_EXT_PURE | AURA_EXT_NO_ALLOC, demo_id);
    publish(reg, "sleep_ms", "(Int) -> Int", AURA_EXT_BLOCKING, demo_sleep_ms);
    return 0;
}
