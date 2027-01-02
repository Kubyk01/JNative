// One instruction each, or the C library picks it. The results are the same, bit for bit.
double __jnative_override_java_lang_StrictMath_sqrt__D_D(double x) {
    return __builtin_sqrt(x);
}

double __jnative_override_java_lang_StrictMath_floor__D_D(double x) {
    return __builtin_floor(x);
}

double __jnative_override_java_lang_StrictMath_ceil__D_D(double x) {
    return __builtin_ceil(x);
}

double __jnative_override_java_lang_StrictMath_rint__D_D(double x) {
    return __builtin_rint(x);
}
