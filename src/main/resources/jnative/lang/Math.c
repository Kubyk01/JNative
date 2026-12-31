#include "jnative_platform.h"
#include <stdint.h>

double __jnative_override_java_lang_Math_fma__DDD_D(double a, double b, double c) {
    return __builtin_fma(a, b, c);
}

float __jnative_override_java_lang_Math_fma__FFF_F(float a, float b, float c) {
    return __builtin_fmaf(a, b, c);
}
