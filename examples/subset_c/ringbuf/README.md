# ringbuf: an embeddable C library from Aura (#5583)

`ringbuf.aura` is a fixed-size ring buffer of 16 Ints. The caller owns the
storage (`Ring rb;`), so the library never allocates.

```sh
aura ringbuf.aura                                   # runs in the interpreter
aura --emit-c --no-runtime ringbuf.aura ringbuf.c   # writes ringbuf.c, ringbuf.h, ringbuf.map.json
cc -std=c17 -O2 -Wall -Wextra -Werror ringbuf.c main.c -o ringbuf
./ringbuf                                           # ringbuf ok count=15 next=3
```

The build needs only a C compiler: no Aura headers besides the generated
`ringbuf.h`, no `libaura_rt`. `nm ringbuf.o` shows no `aura_*` imports;
the only libc call is `abort()` on a trap (define `AURA_SUB_USER_TRAP` and
provide `aura_sub_trap` to replace it). A compiler that enables
`-fstack-protector-strong` by default (Ubuntu, Fedora) also adds
`__stack_chk_fail` (and on some targets `__stack_chk_guard`), because region
buffers live on the stack; build with `-fno-stack-protector` if your target
has no canary support.

What the C side sees:

```c
typedef struct Ring Ring;          /* slots[16], head, count */
void ring_reset(Ring *);
int64_t ring_count(const Ring *);
aura_sub_bool ring_push(Ring *, int64_t);   /* false when full */
int64_t ring_pop(Ring *);                   /* traps (code 4) when empty */
int64_t ring_sum(const Ring *);
```

`ring-pop` on an empty ring is a contract violation (`c-assert`), not a
made-up value. `ring-demo` runs a whole scenario so the interpreter and the
C build can be compared call by call (the `;; call:` lines).
