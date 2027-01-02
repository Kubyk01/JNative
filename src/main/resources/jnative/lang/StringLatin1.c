#include "jnative_platform.h"
#include <stdint.h>
#include <string.h>

#include "jnative_runtime.h"
#include "jnative_bytes.h"

int32_t __jnative_override_java_lang_StringLatin1_equals___B_B_Z(void* value, void* other) {
    if (value == NULL || other == NULL) __jnative_throw_null_pointer_exception();
    int32_t length = jnative_array_length(value);
    return length == jnative_array_length(other)
        && jn_same_bytes((const uint8_t*)jnative_array_data(value), (const uint8_t*)jnative_array_data(other), (size_t)length);
}

int32_t __jnative_override_java_lang_StringLatin1_indexOfChar___BIII_I(void* value, int32_t ch, int32_t fromIndex, int32_t max) {
    if (fromIndex >= max) return -1;
    if (value == NULL) __jnative_throw_null_pointer_exception();
    int32_t length = jnative_array_length(value), end = max < length ? max : length;
    if (fromIndex < 0) __jnative_throw_array_index_out_of_bounds();
    if (fromIndex < end) {
        const uint8_t* bytes = (const uint8_t*)jnative_array_data(value);
        const uint8_t* found = (const uint8_t*)memchr(bytes + fromIndex, (uint8_t)ch, (size_t)(end - fromIndex));
        if (found != NULL) return (int32_t)(found - bytes);
    }
    if (end < max) __jnative_throw_array_index_out_of_bounds();
    return -1;
}
