#include "jnative_platform.h"
#include <stdint.h>

#include "jnative_runtime.h"
#include "jnative_bytes.h"

#define NEGATIVE UINT64_C(0x8080808080808080)

int32_t __jnative_override_java_lang_StringCoding_countPositives___BII_I(void* ba, int32_t off, int32_t len) {
    if (len <= 0) return len;
    if (ba == NULL) __jnative_throw_null_pointer_exception();
    int32_t length = jnative_array_length(ba);
    if (off < 0 || off >= length) __jnative_throw_array_index_out_of_bounds();
    const uint8_t* p = (const uint8_t*)jnative_array_data(ba) + off;
    int32_t end = len < length - off ? len : length - off, i = 0;
    for (; end - i >= 32; i += 32) {
        if ((jn_read8(p + i) | jn_read8(p + i + 8) | jn_read8(p + i + 16) | jn_read8(p + i + 24)) & NEGATIVE) break;
    }
    for (; end - i >= 8; i += 8) {
        uint64_t negative = jn_read8(p + i) & NEGATIVE;
        if (negative != 0) return i + jn_first_byte(negative);
    }
    for (; i < end; i++) if (p[i] & 0x80) return i;
    if (end < len) __jnative_throw_array_index_out_of_bounds();
    return len;
}
