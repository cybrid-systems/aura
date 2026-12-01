#include "aura_rt.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

/* Host libc %f / %e digits, then the shorter of the fixed and scientific
 * forms. Equal length keeps the scientific form only when its mantissa
 * has a single digit (std::to_chars on 1e-4 versus 0.00012). A finite
 * value with neither '.' nor an exponent gains ".0". */

static int aura_rt_same_bits(double left, double right) {
    unsigned long long a = 0;
    unsigned long long b = 0;
    memcpy(&a, &left, sizeof a);
    memcpy(&b, &right, sizeof b);
    return a == b;
}

static int aura_rt_roundtrip(const char* text, double value) {
    char* end = 0;
    double back = strtod(text, &end);
    return end != 0 && *end == '\0' && aura_rt_same_bits(back, value);
}

static void aura_rt_strip_exponent(char* text) {
    char* exp = strchr(text, 'e');
    char* dot;
    char* last;
    if (exp == 0)
        return;
    dot = strchr(text, '.');
    if (dot == 0 || dot > exp)
        return;
    last = exp - 1;
    while (last > dot && *last == '0')
        --last;
    if (*last == '.')
        --last;
    memmove(last + 1, exp, strlen(exp) + 1u);
}

static int aura_rt_fixed(double value, char* buf, size_t cap) {
    int digits;
    for (digits = 0; digits <= 20; ++digits) {
        if (snprintf(buf, cap, "%.*f", digits, value) < 0)
            return 0;
        if (aura_rt_roundtrip(buf, value))
            return 1;
    }
    return 0;
}

static int aura_rt_scientific(double value, char* buf, size_t cap) {
    int digits;
    for (digits = 0; digits <= 17; ++digits) {
        if (snprintf(buf, cap, "%.*e", digits, value) < 0)
            return 0;
        aura_rt_strip_exponent(buf);
        if (aura_rt_roundtrip(buf, value))
            return 1;
    }
    return 0;
}

static void aura_rt_finish_float(char* text, size_t cap) {
    size_t n;
    if (strstr(text, "inf") != 0 || strstr(text, "nan") != 0)
        return;
    if (strchr(text, '.') != 0 || strchr(text, 'e') != 0 || strchr(text, 'E') != 0)
        return;
    n = strlen(text);
    if (n + 2u >= cap)
        return;
    text[n] = '.';
    text[n + 1u] = '0';
    text[n + 2u] = '\0';
}

size_t aura_rt_format_float(char* out, size_t cap, double value) {
    char fixed[128];
    char scientific[128];
    const char* pick;
    size_t n;
    int have_fixed;
    int have_scientific;
    if (out == 0 || cap == 0)
        return 0;
    out[0] = '\0';
    if (isnan(value)) {
        pick = "nan";
    } else if (isinf(value)) {
        pick = signbit(value) ? "-inf" : "inf";
    } else {
        have_fixed = aura_rt_fixed(value, fixed, sizeof fixed);
        have_scientific = aura_rt_scientific(value, scientific, sizeof scientific);
        if (have_fixed && have_scientific) {
            if (strlen(scientific) < strlen(fixed))
                pick = scientific;
            else if (strlen(scientific) > strlen(fixed))
                pick = fixed;
            else
                pick = strchr(scientific, '.') == 0 ? scientific : fixed;
        } else if (have_fixed) {
            pick = fixed;
        } else if (have_scientific) {
            pick = scientific;
        } else {
            pick = "nan";
        }
        if (pick == fixed)
            aura_rt_finish_float(fixed, sizeof fixed);
        else if (pick == scientific)
            aura_rt_finish_float(scientific, sizeof scientific);
    }
    n = strlen(pick);
    if (n >= cap)
        n = cap - 1u;
    memcpy(out, pick, n);
    out[n] = '\0';
    return n;
}

void aura_rt_write_string(const char* bytes, FILE* out) {
    const unsigned char* cursor;
    if (out == 0)
        return;
    if (bytes == 0)
        bytes = "";
    fputc('"', out);
    for (cursor = (const unsigned char*)bytes; *cursor != 0; ++cursor) {
        switch (*cursor) {
        case '"':
            fputs("\\\"", out);
            break;
        case '\\':
            fputs("\\\\", out);
            break;
        case '\n':
            fputs("\\n", out);
            break;
        case '\r':
            fputs("\\r", out);
            break;
        case '\t':
            fputs("\\t", out);
            break;
        default:
            if (*cursor < 0x20u || *cursor == 0x7fu)
                fprintf(out, "\\x%02X;", (unsigned)*cursor);
            else
                fputc((int)*cursor, out);
            break;
        }
    }
    fputc('"', out);
}
