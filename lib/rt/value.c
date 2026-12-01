#include "aura_rt.h"

int64_t aura_rt_box_fixnum(int64_t number) {
    if (number > AURA_FIXNUM_MAX || number < AURA_FIXNUM_MIN)
        return AURA_V_VOID;
    return (int64_t)((uint64_t)number << 1);
}

int64_t aura_rt_unbox_fixnum(int64_t value) { return value >> 1; }
