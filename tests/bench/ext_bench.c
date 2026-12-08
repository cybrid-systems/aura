/* Issue #5721: aura_ext call-overhead microbenchmark extension.
 *
 * The perf gate compiles this beside the primitive loop and compares the
 * tagged ext call against the built-in primitive in the same JIT process.
 * (gcc -shared -fPIC -O2 -I include tests/bench/ext_bench.c -o ext.so)
 */
#include "aura_ext.h"

const uint32_t aura_ext_abi = AURA_EXT_ABI;
const uint32_t aura_ext_value_abi = AURA_VALUE_ABI;

static aura_v bench_id(const aura_v* args, size_t nargs) {
    (void)nargs;
    return args[0];
}

int aura_ext_init(const aura_host_api* host, void (*reg)(const aura_prim_desc*)) {
    aura_prim_desc desc;
    (void)host;
    if (reg == 0)
        return 1;
    desc.name = "id";
    desc.sig = "(Int) -> Int";
    desc.effects = 0;
    desc.flags = AURA_EXT_PURE | AURA_EXT_NO_ALLOC;
    desc.fn = bench_id;
    reg(&desc);
    return 0;
}
