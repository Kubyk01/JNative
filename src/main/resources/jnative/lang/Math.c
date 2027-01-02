#include "jnative_platform.h"
#include <stdint.h>

double __jnative_override_java_lang_Math_fma__DDD_D(double a, double b, double c) {
    return __builtin_fma(a, b, c);
}

float __jnative_override_java_lang_Math_fma__FFF_F(float a, float b, float c) {
    return __builtin_fmaf(a, b, c);
}

// One instruction each, or the C library picks it. The results are the same, bit for bit.
double __jnative_override_java_lang_Math_sqrt__D_D(double x) {
    return __builtin_sqrt(x);
}

double __jnative_override_java_lang_Math_floor__D_D(double x) {
    return __builtin_floor(x);
}

double __jnative_override_java_lang_Math_ceil__D_D(double x) {
    return __builtin_ceil(x);
}

double __jnative_override_java_lang_Math_rint__D_D(double x) {
    return __builtin_rint(x);
}

int32_t __jnative_override_java_lang_Integer_numberOfLeadingZeros__I_I(int32_t x) {
    return x == 0 ? 32 : __builtin_clz((uint32_t)x);
}

int32_t __jnative_override_java_lang_Long_numberOfLeadingZeros__J_I(int64_t x) {
    return x == 0 ? 64 : __builtin_clzll((uint64_t)x);
}

#ifdef __SIZEOF_INT128__
int64_t __jnative_override_java_lang_Math_multiplyHigh__JJ_J(int64_t x, int64_t y) {
    return (int64_t)(((__int128)x * y) >> 64);
}

int64_t __jnative_override_java_lang_Math_unsignedMultiplyHigh__JJ_J(int64_t x, int64_t y) {
    return (int64_t)(((unsigned __int128)(uint64_t)x * (uint64_t)y) >> 64);
}
#endif
