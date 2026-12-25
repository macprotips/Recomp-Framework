// PathCanonicalizeW for UTF-16 paths: resolves "." and "..", never above the root; an empty result is "\". Returns 0
// if it doesn't fit in cap. Shared by misc.c and win32/tests/pathcanon_test.c.
#pragma once
#include <stddef.h>
#include <stdint.h>

static inline int path_canonicalize_w(const uint16_t *src, uint16_t *dst, size_t cap) {
    size_t n = 0, root = 0, starts[130];
    int depth = 0;
    const uint16_t *p = src;
#define PUT(ch)                                                                                                        \
    do {                                                                                                               \
        if (n + 1 >= cap)                                                                                              \
            return 0;                                                                                                  \
        dst[n++] = (ch);                                                                                               \
    } while (0)
    if (p[0] && p[1] == ':' && p[2] == '\\') {
        PUT(p[0]); PUT(':'); PUT('\\');
        p += 3;
    } else if (p[0] == '\\' && p[1] == '\\') {
        PUT('\\'); PUT('\\');
        p += 2;
    } else if (p[0] == '\\') {
        PUT('\\');
        p += 1;
    }
    root = n;
    int trailing = 0;
    while (*p) {
        const uint16_t *end = p;
        while (*end && *end != '\\')
            end++;
        size_t length = (size_t)(end - p);
        trailing = *end == '\\';
        if (length == 1 && p[0] == '.') {
        } else if (length == 2 && p[0] == '.' && p[1] == '.') {
            if (depth > 0)
                n = starts[--depth];
        } else if (length) {
            if (depth == (int)(sizeof starts / sizeof *starts))
                return 0;
            starts[depth++] = n;
            if (n > root)
                PUT('\\');
            for (size_t i = 0; i < length; i++)
                PUT(p[i]);
        }
        p = *end ? end + 1 : end;
    }
    if (trailing && depth > 0)
        PUT('\\');
    if (n == 0)
        PUT('\\');
    dst[n] = 0;
    return 1;
#undef PUT
}
