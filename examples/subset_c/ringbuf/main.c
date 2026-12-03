/* Hand-written host program for the ringbuf example (#5583).
   Build (no libaura_rt, no Aura headers besides the generated one):
     aura --emit-c --no-runtime ringbuf.aura ringbuf.c
     cc -std=c17 -O2 -Wall -Wextra -Werror ringbuf.c main.c -o ringbuf
     ./ringbuf            # prints "ringbuf ok count=15 next=3" and exits 0 */
#include <assert.h>
#include <stdio.h>

#include "ringbuf.h"

int main(void)
{
    Ring rb;
    int64_t i;
    ring_reset(&rb);
    for (i = 1; i <= 20; ++i) {
        (void)ring_push(&rb, i);       /* 17..20 are dropped: capacity 16 */
    }
    assert(ring_count(&rb) == 16);
    assert(!ring_push(&rb, 99));
    assert(ring_pop(&rb) == 1);
    assert(ring_pop(&rb) == 2);
    assert(ring_push(&rb, 17));
    assert(ring_sum(&rb) == (136 - 1 - 2 + 17));
    {
        const long long count = (long long)ring_count(&rb);
        const long long next = (long long)ring_pop(&rb);
        printf("ringbuf ok count=%lld next=%lld\n", count, next);
    }
    return 0;
}
