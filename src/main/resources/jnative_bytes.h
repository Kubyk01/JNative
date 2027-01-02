#ifndef JNATIVE_BYTES_H
#define JNATIVE_BYTES_H

#include <stddef.h>
#include <stdint.h>
#include <string.h>

/* Reads at any address: one instruction where the processor can do it. */
static inline uint64_t jn_read8(const void* p) { uint64_t v; memcpy(&v, p, sizeof(v)); return v; }
static inline uint32_t jn_read4(const void* p) { uint32_t v; memcpy(&v, p, sizeof(v)); return v; }

/* The place of the first byte in memory that is not zero. */
static inline int jn_first_byte(uint64_t v) {
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
    return __builtin_clzll(v) >> 3;
#else
    return __builtin_ctzll(v) >> 3;
#endif
}

/* The number of equal bytes at the start; n must be a multiple of 8. */
static inline size_t jn_equal_bytes(const uint8_t* a, const uint8_t* b, size_t n) {
    size_t i = 0;
    for (; n - i >= 32; i += 32) {
        uint64_t differ = (jn_read8(a + i) ^ jn_read8(b + i)) | (jn_read8(a + i + 8) ^ jn_read8(b + i + 8))
                | (jn_read8(a + i + 16) ^ jn_read8(b + i + 16)) | (jn_read8(a + i + 24) ^ jn_read8(b + i + 24));
        if (differ != 0) break;
    }
    for (; i < n; i += 8) {
        uint64_t differ = jn_read8(a + i) ^ jn_read8(b + i);
        if (differ != 0) return i + (size_t)jn_first_byte(differ);
    }
    return n;
}

static inline int jn_same_bytes(const uint8_t* a, const uint8_t* b, size_t n) {
    if (n >= 8) {
        size_t whole = (n - 1) & ~(size_t)7;
        return jn_equal_bytes(a, b, whole) == whole && jn_read8(a + n - 8) == jn_read8(b + n - 8);
    }
    if (n >= 4) return ((jn_read4(a) ^ jn_read4(b)) | (jn_read4(a + n - 4) ^ jn_read4(b + n - 4))) == 0;
    while (n-- > 0) if (a[n] != b[n]) return 0;
    return 1;
}

#endif
