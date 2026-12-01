#include "aura_rt.h"

/* Same unit rules as src/compiler/utf8_scalar.hh. A well-formed scalar
 * is one unit. An ill-formed lead, a truncated sequence, an overlong,
 * or a surrogate is one byte, so the rest of the string stays aligned. */

static int aura_rt_utf8_unit(const unsigned char* bytes, size_t len, size_t at, size_t* step,
                             uint32_t* cp) {
    unsigned char lead;
    unsigned need;
    uint32_t minc;
    uint32_t value;
    unsigned k;
    if (at >= len)
        return 0;
    lead = bytes[at];
    *cp = lead;
    *step = 1;
    if (lead < 0x80u)
        return 1;
    if (lead >= 0xC2u && lead <= 0xDFu) {
        need = 2;
        value = lead & 0x1Fu;
        minc = 0x80u;
    } else if (lead >= 0xE0u && lead <= 0xEFu) {
        need = 3;
        value = lead & 0x0Fu;
        minc = 0x800u;
    } else if (lead >= 0xF0u && lead <= 0xF4u) {
        need = 4;
        value = lead & 0x07u;
        minc = 0x10000u;
    } else {
        return 1;
    }
    if (at + need > len)
        return 1;
    for (k = 1; k < need; ++k) {
        unsigned char cont = bytes[at + k];
        if ((cont & 0xC0u) != 0x80u)
            return 1;
        value = (value << 6) | (cont & 0x3Fu);
    }
    if (value < minc || value > 0x10FFFFu || (value >= 0xD800u && value <= 0xDFFFu))
        return 1;
    *cp = value;
    *step = need;
    return 1;
}

size_t aura_rt_utf8_count(const char* bytes, size_t len) {
    const unsigned char* raw = (const unsigned char*)bytes;
    size_t at = 0;
    size_t count = 0;
    size_t step = 0;
    uint32_t cp = 0;
    if (raw == 0)
        return 0;
    while (aura_rt_utf8_unit(raw, len, at, &step, &cp)) {
        at += step;
        ++count;
    }
    return count;
}

int aura_rt_utf8_at(const char* bytes, size_t len, size_t index) {
    const unsigned char* raw = (const unsigned char*)bytes;
    size_t at = 0;
    size_t n = 0;
    size_t step = 0;
    uint32_t cp = 0;
    if (raw == 0)
        return -1;
    while (aura_rt_utf8_unit(raw, len, at, &step, &cp)) {
        if (n == index)
            return (int)cp;
        at += step;
        ++n;
    }
    return -1;
}
