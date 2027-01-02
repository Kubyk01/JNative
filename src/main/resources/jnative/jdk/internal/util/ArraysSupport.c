#include "jnative_platform.h"
#include <stdint.h>

#include "jnative_runtime.h"
#include "jnative_bytes.h"

static inline const uint8_t* address(void* base, int64_t offset) {
    return base == NULL ? (const uint8_t*)(uintptr_t)offset : (const uint8_t*)base + offset;
}

int32_t __jnative_override_jdk_internal_util_ArraysSupport_vectorizedMismatch__Ljava_lang_Object_JLjava_lang_Object_JII_I(
        void* a, int64_t aOffset, void* b, int64_t bOffset, int32_t length, int32_t scale) {
    const uint8_t* x = address(a, aOffset);
    const uint8_t* y = address(b, bOffset);
    size_t bytes = (size_t)(uint32_t)length << scale, whole = bytes & ~(size_t)7;
    size_t same = jn_equal_bytes(x, y, whole);
    if (same < whole) return (int32_t)(same >> scale);
    int32_t tail = (int32_t)((bytes - whole) >> scale);
    if (scale < 2 && bytes - whole >= 4) {
        uint32_t differ = jn_read4(x + whole) ^ jn_read4(y + whole);
        if (differ != 0) {
            size_t at = 0;
            while (x[whole + at] == y[whole + at]) at++;
            return (int32_t)((whole + at) >> scale);
        }
        tail -= 4 >> scale;
    }
    return ~tail;
}

/* Four elements in one step: they do not wait for each other. */
#define HASH(T) do { \
        const T* p = (const T*)jnative_array_data(array) + fromIndex; \
        for (; length >= 4; length -= 4, p += 4) \
            hash = hash * 923521u + (uint32_t)p[0] * 29791u + (uint32_t)p[1] * 961u + (uint32_t)p[2] * 31u + (uint32_t)p[3]; \
        for (; length > 0; length--) hash = hash * 31u + (uint32_t)*p++; \
    } while (0)

int32_t __jnative_override_jdk_internal_util_ArraysSupport_vectorizedHashCode__Ljava_lang_Object_IIII_I(
        void* array, int32_t fromIndex, int32_t length, int32_t initialValue, int32_t type) {
    uint32_t hash = (uint32_t)initialValue;
    switch (type) {
        case 4:  HASH(uint8_t); break;
        case 5:  HASH(uint16_t); break;
        case 8:  HASH(int8_t); break;
        case 9:  HASH(int16_t); break;
        default: HASH(int32_t); break;
    }
    return (int32_t)hash;
}
