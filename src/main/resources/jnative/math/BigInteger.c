#include "jnative_platform.h"

#include <stdint.h>
#include <stddef.h>

#include "jnative_runtime.h"

static inline int32_t* bigint_words(void* arr, int32_t* length) {
    if (arr == NULL) __jnative_throw_null_pointer_exception_ctx("java.math.BigInteger", NULL);
    *length = jnative_array_length(arr);
    return (int32_t*)jnative_array_data(arr);
}

void* __jnative_override_java_math_BigInteger_implMultiplyToLen(
        void* x_arr, int32_t xlen, void* y_arr, int32_t ylen, void* z_arr)
{
    int32_t xn, yn, zn;
    const int32_t* x = bigint_words(x_arr, &xn);
    const int32_t* y = bigint_words(y_arr, &yn);
    if (xlen <= 0 || ylen <= 0 || xlen > xn || ylen > yn) {
        __jnative_throw_array_index_out_of_bounds_ctx("java.math.BigInteger.implMultiplyToLen");
    }
    int64_t need = (int64_t)xlen + (int64_t)ylen;
    zn = z_arr == NULL ? -1 : jnative_array_length(z_arr);
    if (z_arr == NULL || zn < need) {
        z_arr = jnative_array_alloc("[I", (int32_t)need, JNATIVE_ELEM_SIZE_INT);
        if (z_arr == NULL) __jnative_throw_out_of_memory_error_ctx("java.math.BigInteger.implMultiplyToLen");
    }
    uint32_t* z = (uint32_t*)jnative_array_data(z_arr);
    const uint32_t* ux = (const uint32_t*)x;
    const uint32_t* uy = (const uint32_t*)y;
    int32_t xstart = xlen - 1;
    int32_t ystart = ylen - 1;

    uint64_t carry = 0;
    for (int32_t j = ystart, k = ystart + 1 + xstart; j >= 0; j--, k--) {
        uint64_t product = (uint64_t)uy[j] * (uint64_t)ux[xstart] + carry;
        z[k] = (uint32_t)product;
        carry = product >> 32;
    }
    z[xstart] = (uint32_t)carry;

    for (int32_t i = xstart - 1; i >= 0; i--) {
        uint64_t xi = ux[i];
        carry = 0;
        for (int32_t j = ystart, k = ystart + 1 + i; j >= 0; j--, k--) {
            uint64_t product = (uint64_t)uy[j] * xi + (uint64_t)z[k] + carry;
            z[k] = (uint32_t)product;
            carry = product >> 32;
        }
        z[i] = (uint32_t)carry;
    }
    return z_arr;
}

int32_t __jnative_override_java_math_BigInteger_implMulAdd(
        void* out_arr, void* in_arr, int32_t offset, int32_t len, int32_t k)
{
    int32_t outn, inn;
    uint32_t* out = (uint32_t*)bigint_words(out_arr, &outn);
    const uint32_t* in = (const uint32_t*)bigint_words(in_arr, &inn);
    int32_t pos = outn - offset - 1;
    if (len < 0 || len > inn || (len > 0 && (pos >= outn || pos - (len - 1) < 0))) {
        __jnative_throw_array_index_out_of_bounds_ctx("java.math.BigInteger.implMulAdd");
    }
    uint64_t klong = (uint32_t)k;
    uint64_t carry = 0;
    for (int32_t j = len - 1; j >= 0; j--) {
        uint64_t product = (uint64_t)in[j] * klong + (uint64_t)out[pos] + carry;
        out[pos--] = (uint32_t)product;
        carry = product >> 32;
    }
    return (int32_t)(uint32_t)carry;
}
