# checksum: freestanding output for a kernel module or firmware (#5583)

`checksum.aura` computes Adler-32 over a caller-owned `Block` of up to 64
byte values. With `--freestanding` the generated C includes only
`stddef.h` and `stdint.h` and never calls libc:

```sh
aura --emit-c --no-runtime --freestanding checksum.aura checksum.c
cc -std=c17 -O2 -ffreestanding -nostdlib -fno-stack-protector -c checksum.c -o checksum.o
nm -u checksum.o          # U aura_sub_trap   (nothing else, on a 64-bit target)
```

On a 32-bit target (Cortex-M, riscv32, i686) Int is still `int64_t`, so
`nm -u` also lists the compiler runtime's 64-bit division and
multiplication helpers (`__aeabi_ldivmod`, `__aeabi_uldivmod`,
`__aeabi_lmul` or `__divdi3`, `__moddi3`, `__udivdi3`); link `-lgcc` or
compiler-rt's builtins library, as any bare-metal C program with 64-bit
arithmetic does.

CI compiles it this way and checks the undefined symbols; it does not load
anything into a real kernel or board.

## Embedding constraints

* Provide `void aura_sub_trap(int32_t code)`; it must not return (codes in
  `docs/subset-c.md#c-abi`). In a kernel module that is typically
  `panic("aura_sub_trap %d", code)` or `BUG()`; on bare metal a reset or an
  infinite loop with the code latched somewhere a debugger can read.
* The compiler may emit `memset`/`memcpy`/`memmove`/`memcmp` for large
  zeroing or copies even with `-ffreestanding`; kernels and most firmware
  runtimes provide them. Nothing else may appear in `nm -u` except, on
  32-bit targets, the 64-bit arithmetic helpers above.
* Memory comes from the caller (the `Block` you pass) or from
  `with-region` buffers on the stack: `wikipedia-check` uses a 1024-byte
  region, so budget stack accordingly (a Linux x86-64 kernel stack is 16 KiB).
* No floating point is used here; code that uses `Float` needs the
  target's FPU rules (in the Linux kernel, `kernel_fpu_begin/end`).
* Pass `-fno-stack-protector` (or provide `__stack_chk_fail`), and use the
  target's own flags (`-mcmodel=kernel -mno-red-zone` for x86-64 kernel code).

## Kernel module recipe (out-of-tree, not run in CI)

```make
# Kbuild
obj-m += aura_checksum.o
aura_checksum-y := checksum.o glue.o
ccflags-y += -std=gnu11
```

```c
/* glue.c */
#include <linux/module.h>
#include "checksum.h"
void aura_sub_trap(int32_t code) { panic("aura_sub_trap %d\n", code); }
static int __init demo_init(void)
{
    static Block b = { .len = 9, .bytes = { 87, 105, 107, 105, 112, 101, 100, 105, 97 } };
    pr_info("adler32 = %lld\n", (long long)adler32(&b));   /* 300286872 */
    return 0;
}
module_init(demo_init);
MODULE_LICENSE("GPL");
```

Generate `checksum.c` with `--freestanding` first; Kbuild compiles it with
the kernel's flags.
