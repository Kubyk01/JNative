#include "jnative_platform.h"
#include <stdint.h>
#include <string.h>
#include <math.h>

#include "jnative_runtime.h"

/* The operations of jdk.incubator.vector. HotSpot has instructions for them, and the Java code behind them calls a
 * lambda for each lane. So that code asks these functions first (VectorSupportRewriter); after NULL it does the work.
 * A vector keeps its lanes in an array: of its element type, or boolean for a mask. Neither ever changes. */

enum {
    OP_ABS, OP_NEG, OP_SQRT, OP_BIT_COUNT, OP_ADD, OP_SUB, OP_MUL, OP_DIV, OP_MIN, OP_MAX, OP_AND, OP_OR, OP_XOR, OP_FMA,
    OP_LSHIFT, OP_RSHIFT, OP_URSHIFT, OP_CAST, OP_UCAST, OP_REINTERPRET,
    OP_TRUECOUNT, OP_FIRSTTRUE, OP_LASTTRUE, OP_TOLONG, OP_LROTATE, OP_RROTATE,
    OP_TZ_COUNT = 29, OP_LZ_COUNT, OP_REVERSE, OP_REVERSE_BYTES,
    OP_SADD = 119, OP_SSUB, OP_SUADD, OP_SUSUB, OP_UMIN, OP_UMAX
};

enum { IS_EQ = 0, IS_GT = 1, IS_LT = 3, IS_NE = 4, IS_LE = 5, IS_GE = 7, UNSIGNED = 16 };

#define MOST 256    /* bytes in a vector */

#define LANES_OF(v) JN_FIELD_REF(v, VECTOR_PAYLOAD_OFFSET)

static inline char* data_of(void* array) { return (char*)array + JAVA_ARR_HDR; }
static inline int   length_of(void* array) { return *(int32_t*)((char*)array + JAVA_ARR_LENGTH_OFFSET); }
static inline int   size_of(void* array) { return *(int32_t*)((char*)array + JAVA_ARR_ELEM_SIZE_OFFSET) & 15; }
static inline char  type_of(void* array) { return ((ReflectionClass*)jn_obj_class(array))->cname[1]; }

static inline void* new_like(void* array) {
    return __jnative_native_array(jn_obj_class(array), length_of(array), size_of(array));
}

static inline void* new_vector(void* vtable, void* array) {
    void* v = __jnative_native_new((size_t)VECTOR_PAYLOAD_OFFSET + sizeof(void*), vtable);
    __jnative_rc_store_fresh((char*)v + VECTOR_PAYLOAD_OFFSET, array, v);
    return v;
}

/* ---------------------------------------------------------------- classes */

typedef struct Known {
    void*         cls;
    void*         vtable;
    void*         array;     /* class of its lanes */
    int           size;
    int           mask;
    struct Known* next;
} Known;

static Known* known[64];

static const struct { const char* name; const char* array; int size; } PRIMITIVES[] = {
    {"double", "[D", 8}, {"float", "[F", 4}, {"int", "[I", 4}, {"long", "[J", 8}, {"short", "[S", 2}, {"byte", "[B", 1}
};

static __attribute__((noinline)) const Known* learn(void* cls, void* element, Known** list) {
    ReflectionClass* c = cls;
    const char* name = ((ReflectionClass*)element)->cname;
    if (strstr(c->cname, "Shuffle") != NULL) return NULL;
    Known k = {.cls = cls, .mask = strstr(c->cname, "Mask") != NULL, .vtable = jnative_lookup_class_vtable(c)};
    if (k.mask) {
        k.array = jnative_class_by_name("[Z");
        k.size = 1;
    } else {
        for (size_t i = 0; i < sizeof(PRIMITIVES) / sizeof(*PRIMITIVES); i++) {
            if (strcmp(name, PRIMITIVES[i].name) != 0) continue;
            k.array = jnative_class_by_name(PRIMITIVES[i].array);
            k.size = PRIMITIVES[i].size;
        }
    }
    if (k.vtable == NULL || k.array == NULL) return NULL;
    Known* own = malloc(sizeof(Known));
    if (own == NULL) return NULL;
    *own = k;
    own->next = __atomic_load_n(list, __ATOMIC_ACQUIRE);
    while (!__atomic_compare_exchange_n(list, &own->next, own, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {}
    return own;
}

/* A vector class always comes with the same element type. */
static inline const Known* class_of(void* cls, void* element) {
    Known** list = &known[((uintptr_t)cls >> 4) % 64];
    for (const Known* k = __atomic_load_n(list, __ATOMIC_ACQUIRE); k != NULL; k = k->next)
        if (k->cls == cls) return k;
    return learn(cls, element, list);
}

/* ---------------------------------------------------------------- lanes */

/* Sixteen bytes at a time, so the compiler sees loops of a fixed length. */
#define EACH(T, X) do { \
    T* restrict r = (T*)to; \
    const T* restrict a = (const T*)from; \
    const T* restrict b = (const T*)other; \
    (void)b; \
    if (bytes >= 16) { \
        for (int n = bytes / 16; n > 0; n--, r += 16 / sizeof(T), a += 16 / sizeof(T), b += 16 / sizeof(T)) \
            for (int i = 0; i < 16 / (int)sizeof(T); i++) r[i] = (T)(X); \
    } else { \
        for (int i = 0; i < 8 / (int)sizeof(T); i++) r[i] = (T)(X); \
    } \
    return 1; \
} while (0)

#define A ((W)a[i])
#define B ((W)b[i])

#define INTEGERS(NAME, T, U, WIDE, BITS) \
static int binary_##NAME(int op, char* to, const char* from, const char* other, int bytes) { \
    typedef WIDE W; \
    enum { LOW = BITS - 1 }; \
    switch (op) { \
    case OP_ADD: EACH(T, A + B); \
    case OP_SUB: EACH(T, A - B); \
    case OP_MUL: EACH(T, A * B); \
    case OP_DIV: \
        for (int i = 0; i < bytes / (int)sizeof(T); i++) if (((const T*)other)[i] == 0) return 0; \
        EACH(T, b[i] == -1 ? (T)(0 - A) : (T)(a[i] / b[i])); \
    case OP_MIN: EACH(T, a[i] < b[i] ? a[i] : b[i]); \
    case OP_MAX: EACH(T, a[i] > b[i] ? a[i] : b[i]); \
    case OP_AND: EACH(T, a[i] & b[i]); \
    case OP_OR:  EACH(T, a[i] | b[i]); \
    case OP_XOR: EACH(T, a[i] ^ b[i]); \
    case OP_LSHIFT:  EACH(T, A << (b[i] & LOW)); \
    case OP_RSHIFT:  EACH(T, a[i] >> (b[i] & LOW)); \
    case OP_URSHIFT: EACH(T, (U)a[i] >> (b[i] & LOW)); \
    case OP_LROTATE: EACH(T, (U)((W)(U)a[i] << (b[i] & LOW)) | (U)((U)a[i] >> (-b[i] & LOW))); \
    case OP_RROTATE: EACH(T, (U)((U)a[i] >> (b[i] & LOW)) | (U)((W)(U)a[i] << (-b[i] & LOW))); \
    case OP_UMIN:  EACH(T, (U)a[i] < (U)b[i] ? a[i] : b[i]); \
    case OP_UMAX:  EACH(T, (U)a[i] > (U)b[i] ? a[i] : b[i]); \
    case OP_SADD:  EACH(T, __builtin_elementwise_add_sat(a[i], b[i])); \
    case OP_SSUB:  EACH(T, __builtin_elementwise_sub_sat(a[i], b[i])); \
    case OP_SUADD: EACH(T, __builtin_elementwise_add_sat((U)a[i], (U)b[i])); \
    case OP_SUSUB: EACH(T, __builtin_elementwise_sub_sat((U)a[i], (U)b[i])); \
    } \
    return 0; \
} \
static int unary_##NAME(int op, char* to, const char* from, int bytes) { \
    typedef WIDE W; \
    const char* other = from; \
    switch (op) { \
    case OP_NEG: EACH(T, 0 - A); \
    case OP_ABS: EACH(T, a[i] < 0 ? (T)(0 - A) : a[i]); \
    case OP_BIT_COUNT: EACH(T, __builtin_popcountg((U)a[i])); \
    case OP_TZ_COUNT:  EACH(T, __builtin_ctzg((U)a[i], BITS)); \
    case OP_LZ_COUNT:  EACH(T, __builtin_clzg((U)a[i], BITS)); \
    case OP_REVERSE:   EACH(T, __builtin_elementwise_bitreverse(a[i])); \
    case OP_REVERSE_BYTES: EACH(T, BITS == 8 ? a[i] : BITS == 16 ? __builtin_bswap16((uint16_t)a[i]) \
                                   : BITS == 32 ? (int64_t)__builtin_bswap32((uint32_t)a[i]) : (int64_t)__builtin_bswap64((uint64_t)a[i])); \
    } \
    return 0; \
} \
static int64_t reduce_##NAME(int op, const char* from, const uint8_t* mask, int lanes) { \
    typedef WIDE W; \
    const T* a = (const T*)from; \
    T r = op == OP_MUL ? 1 : op == OP_AND || op == OP_UMIN ? -1 : op == OP_MIN ? (T)((U)-1 >> 1) : op == OP_MAX ? (T)((U)1 << (BITS - 1)) : 0; \
    for (int i = 0; i < lanes; i++) { \
        if (mask != NULL && !mask[i]) continue; \
        switch (op) { \
        case OP_ADD:  r = (T)((W)r + A); break; \
        case OP_MUL:  r = (T)((W)r * A); break; \
        case OP_MIN:  if (a[i] < r) r = a[i]; break; \
        case OP_MAX:  if (a[i] > r) r = a[i]; break; \
        case OP_UMIN: if ((U)a[i] < (U)r) r = a[i]; break; \
        case OP_UMAX: if ((U)a[i] > (U)r) r = a[i]; break; \
        case OP_AND:  r &= a[i]; break; \
        case OP_OR:   r |= a[i]; break; \
        case OP_XOR:  r ^= a[i]; break; \
        } \
    } \
    return r; \
} \
static int compare_##NAME(int is, uint8_t* to, const char* from, const char* other, int lanes) { \
    const T* a = (const T*)from; \
    const T* b = (const T*)other; \
    switch (is) { \
    case IS_EQ: for (int i = 0; i < lanes; i++) to[i] = a[i] == b[i]; return 1; \
    case IS_NE: for (int i = 0; i < lanes; i++) to[i] = a[i] != b[i]; return 1; \
    case IS_LT: for (int i = 0; i < lanes; i++) to[i] = a[i] < b[i]; return 1; \
    case IS_LE: for (int i = 0; i < lanes; i++) to[i] = a[i] <= b[i]; return 1; \
    case IS_GT: for (int i = 0; i < lanes; i++) to[i] = a[i] > b[i]; return 1; \
    case IS_GE: for (int i = 0; i < lanes; i++) to[i] = a[i] >= b[i]; return 1; \
    case IS_LT | UNSIGNED: for (int i = 0; i < lanes; i++) to[i] = (U)a[i] < (U)b[i]; return 1; \
    case IS_LE | UNSIGNED: for (int i = 0; i < lanes; i++) to[i] = (U)a[i] <= (U)b[i]; return 1; \
    case IS_GT | UNSIGNED: for (int i = 0; i < lanes; i++) to[i] = (U)a[i] > (U)b[i]; return 1; \
    case IS_GE | UNSIGNED: for (int i = 0; i < lanes; i++) to[i] = (U)a[i] >= (U)b[i]; return 1; \
    } \
    return 0; \
}

INTEGERS(byte,  int8_t,  uint8_t,  uint32_t, 8)
INTEGERS(short, int16_t, uint16_t, uint32_t, 16)
INTEGERS(int,   int32_t, uint32_t, uint32_t, 32)
INTEGERS(long,  int64_t, uint64_t, uint64_t, 64)

#define FLOATS(NAME, T, SQRT, ABS) \
static int binary_##NAME(int op, char* to, const char* from, const char* other, int bytes) { \
    switch (op) { \
    case OP_ADD: EACH(T, a[i] + b[i]); \
    case OP_SUB: EACH(T, a[i] - b[i]); \
    case OP_MUL: EACH(T, a[i] * b[i]); \
    case OP_DIV: EACH(T, a[i] / b[i]); \
    case OP_MIN: EACH(T, __builtin_elementwise_minimum(a[i], b[i])); \
    case OP_MAX: EACH(T, __builtin_elementwise_maximum(a[i], b[i])); \
    } \
    return 0; \
} \
static int unary_##NAME(int op, char* to, const char* from, int bytes) { \
    const char* other = from; \
    switch (op) { \
    case OP_NEG:  EACH(T, -a[i]); \
    case OP_ABS:  EACH(T, ABS(a[i])); \
    case OP_SQRT: EACH(T, SQRT(a[i])); \
    } \
    return 0; \
} \
/* In order: another one rounds differently. */ \
static T reduce_##NAME(int op, const char* from, const uint8_t* mask, int lanes) { \
    const T* a = (const T*)from; \
    T r = op == OP_MUL ? 1 : op == OP_MIN ? (T)INFINITY : op == OP_MAX ? (T)-INFINITY : 0; \
    for (int i = 0; i < lanes; i++) { \
        if (mask != NULL && !mask[i]) continue; \
        switch (op) { \
        case OP_ADD: r += a[i]; break; \
        case OP_MUL: r *= a[i]; break; \
        case OP_MIN: r = __builtin_elementwise_minimum(r, a[i]); break; \
        case OP_MAX: r = __builtin_elementwise_maximum(r, a[i]); break; \
        } \
    } \
    return r; \
} \
static int compare_##NAME(int is, uint8_t* to, const char* from, const char* other, int lanes) { \
    const T* a = (const T*)from; \
    const T* b = (const T*)other; \
    switch (is) { \
    case IS_EQ: for (int i = 0; i < lanes; i++) to[i] = a[i] == b[i]; return 1; \
    case IS_NE: for (int i = 0; i < lanes; i++) to[i] = a[i] != b[i]; return 1; \
    case IS_LT: for (int i = 0; i < lanes; i++) to[i] = a[i] < b[i]; return 1; \
    case IS_LE: for (int i = 0; i < lanes; i++) to[i] = a[i] <= b[i]; return 1; \
    case IS_GT: for (int i = 0; i < lanes; i++) to[i] = a[i] > b[i]; return 1; \
    case IS_GE: for (int i = 0; i < lanes; i++) to[i] = a[i] >= b[i]; return 1; \
    } \
    return 0; \
}

FLOATS(float,  float,  __builtin_sqrtf, __builtin_fabsf)
FLOATS(double, double, __builtin_sqrt,  __builtin_fabs)

#define FUSED(NAME, ATTRIBUTE) \
ATTRIBUTE static void NAME(char type, char* to, const char* x, const char* y, const char* z, int bytes) { \
    if (type == 'D') { \
        double* restrict r = (double*)to; const double *a = (const double*)x, *b = (const double*)y, *c = (const double*)z; \
        for (int i = 0; i < bytes / 8; i++) r[i] = __builtin_fma(a[i], b[i], c[i]); \
    } else { \
        float* restrict r = (float*)to; const float *a = (const float*)x, *b = (const float*)y, *c = (const float*)z; \
        for (int i = 0; i < bytes / 4; i++) r[i] = __builtin_fmaf(a[i], b[i], c[i]); \
    } \
}
FUSED(fused, )

#if defined(__x86_64__) && !defined(_WIN32)
#include <cpuid.h>

FUSED(fused_fast, __attribute__((target("avx2,fma"))))

/* Bytes in the largest vector that the processor and the system can handle; 16, 32 or 64. */
static int widest(void) {
    static int size;
    if (size != 0) return size;
    unsigned a, b, c, d, f = 0, e = 0, x = 0;
    int is = 16;
    if (__get_cpuid(1, &a, &b, &c, &d) && (c >> 27 & 1)) {
        __asm__("xgetbv" : "=a"(x), "=d"(d) : "c"(0));
        f = c >> 12 & 1;
        if (__get_cpuid_count(7, 0, &a, &e, &c, &d) && (e >> 5 & 1) && f && (x & 6) == 6) is = 32;
        const unsigned all = 1u << 16 | 1u << 17 | 1u << 28 | 1u << 30 | 1u << 31;    /* F, DQ, CD, BW, VL */
        if (is == 32 && (e & all) == all && (x & 0xe6) == 0xe6) is = 64;
    }
    return size = is;
}

static void fuse(char type, char* to, const char* x, const char* y, const char* z, int bytes) {
    (widest() >= 32 ? fused_fast : fused)(type, to, x, y, z, bytes);
}
#else
static int widest(void) { return 16; }
#define fuse fused
#endif

static int binary(char type, int op, char* to, const char* from, const char* other, int bytes) {
    switch (type) {
    case 'D': return binary_double(op, to, from, other, bytes);
    case 'F': return binary_float(op, to, from, other, bytes);
    case 'I': return binary_int(op, to, from, other, bytes);
    case 'J': return binary_long(op, to, from, other, bytes);
    case 'S': return binary_short(op, to, from, other, bytes);
    case 'B': return binary_byte(op, to, from, other, bytes);
    case 'Z':
        for (int i = 0; i < bytes; i++) to[i] = op == OP_AND ? from[i] & other[i] : op == OP_OR ? from[i] | other[i] : from[i] ^ other[i];
        return op == OP_AND || op == OP_OR || op == OP_XOR;
    }
    return 0;
}

/* Lanes that the mask does not select keep their value. */
static void keep(char* to, const char* from, void* mask, int size) {
    if (mask == NULL) return;
    void* set = LANES_OF(mask);
    const uint8_t* m = (const uint8_t*)data_of(set);
    int lanes = length_of(set);
    switch (size) {
    case 8: for (int i = 0; i < lanes; i++) if (!m[i]) ((int64_t*)to)[i] = ((const int64_t*)from)[i]; break;
    case 4: for (int i = 0; i < lanes; i++) if (!m[i]) ((int32_t*)to)[i] = ((const int32_t*)from)[i]; break;
    case 2: for (int i = 0; i < lanes; i++) if (!m[i]) ((int16_t*)to)[i] = ((const int16_t*)from)[i]; break;
    case 1: for (int i = 0; i < lanes; i++) if (!m[i]) to[i] = from[i]; break;
    }
}

#undef A
#undef B

/* ---------------------------------------------------------------- operations of one type */

/* What add, mul and so on ask first. NULL if the vectors are of different classes, or if Java has to throw. */
static inline __attribute__((always_inline)) void* quick_at(int work(int, char*, const char*, const char*, int), int op, void* v, void* a, const char* b, int length, int size) {
    void* r = __jnative_vector_array(jn_obj_class(a), length, size);
    if (r == NULL || !work(op, data_of(r), data_of(a), b, length * size)) return NULL;
    return __jnative_vector_like(v, r);
}

/* Most vectors have 16 or 32 bytes: with a known length there is no loop. */
#define QUICK_AT(work, op, v, a, b, size) do { \
    int length = length_of(a); \
    if (length * (size) == 32) return quick_at(work, op, v, a, b, 32 / (size), size); \
    if (length * (size) == 16) return quick_at(work, op, v, a, b, 16 / (size), size); \
    return quick_at(work, op, v, a, b, length, size); \
} while (0)

#define QUICK_NAME(NAME, D, FORM) __jnative_fn_jdk_internal_vm_vector_VectorSupport_quick##NAME##D##0__Ljava_lang_Object_##FORM##_Ljava_lang_Object_

#define QUICK_TWO(NAME, D, OP, T, WORK) \
void* QUICK_NAME(NAME, D, Ljava_lang_Object_)(void* v, void* w) { \
    if (w == NULL || jn_obj_class(v) != jn_obj_class(w)) return NULL; \
    void* a = LANES_OF(v); \
    const char* b = data_of(LANES_OF(w)); \
    QUICK_AT(WORK, OP, v, a, b, (int)sizeof(T)); \
} \
void* QUICK_NAME(NAME, D, D)(void* v, T x) { \
    T all[MOST / sizeof(T)] __attribute__((aligned(16))); \
    void* a = LANES_OF(v); \
    int lanes = length_of(a); \
    if (lanes * (int)sizeof(T) == 32) { \
        for (int i = 0; i < 32 / (int)sizeof(T); i++) all[i] = x; \
    } else if (lanes * (int)sizeof(T) <= MOST) { \
        for (int i = 0; i < lanes; i++) all[i] = x; \
    } else { \
        return NULL; \
    } \
    QUICK_AT(WORK, OP, v, a, (const char*)all, (int)sizeof(T)); \
}

#define QUICK_ONE(NAME, D, OP, T, WORK) \
static int quick_##NAME##D(int op, char* to, const char* from, const char* other, int bytes) { (void)other; return WORK(op, to, from, bytes); } \
void* __jnative_fn_jdk_internal_vm_vector_VectorSupport_quick##NAME##D##0__Ljava_lang_Object__Ljava_lang_Object_(void* v) { \
    void* a = LANES_OF(v); \
    QUICK_AT(quick_##NAME##D, OP, v, a, NULL, (int)sizeof(T)); \
}

#define QUICK_ALL(D, T, NAME) \
QUICK_TWO(Add, D, OP_ADD, T, binary_##NAME) QUICK_TWO(Sub, D, OP_SUB, T, binary_##NAME) QUICK_TWO(Mul, D, OP_MUL, T, binary_##NAME) \
QUICK_TWO(Min, D, OP_MIN, T, binary_##NAME) QUICK_TWO(Max, D, OP_MAX, T, binary_##NAME) \
QUICK_ONE(Neg, D, OP_NEG, T, unary_##NAME) QUICK_ONE(Abs, D, OP_ABS, T, unary_##NAME)

#define QUICK_FLOATS(D, T, NAME, TYPE) \
QUICK_ALL(D, T, NAME) QUICK_TWO(Div, D, OP_DIV, T, binary_##NAME) QUICK_ONE(Sqrt, D, OP_SQRT, T, unary_##NAME) \
void* QUICK_NAME(Fma, D, Ljava_lang_Object_Ljava_lang_Object_)(void* v, void* w, void* x) { \
    if (w == NULL || x == NULL || jn_obj_class(v) != jn_obj_class(w) || jn_obj_class(v) != jn_obj_class(x)) return NULL; \
    void* a = LANES_OF(v); \
    void* r = __jnative_vector_array(jn_obj_class(a), length_of(a), (int)sizeof(T)); \
    if (r == NULL) return NULL; \
    fuse(TYPE, data_of(r), data_of(a), data_of(LANES_OF(w)), data_of(LANES_OF(x)), length_of(a) * (int)sizeof(T)); \
    return __jnative_vector_like(v, r); \
}

#define QUICK_INTEGERS(D, T, NAME) \
QUICK_ALL(D, T, NAME) QUICK_TWO(And, D, OP_AND, T, binary_##NAME) QUICK_TWO(Or, D, OP_OR, T, binary_##NAME)

QUICK_FLOATS(D, double, double, 'D')
QUICK_FLOATS(F, float, float, 'F')
QUICK_INTEGERS(J, int64_t, long)
QUICK_INTEGERS(I, int32_t, int)
QUICK_INTEGERS(S, int16_t, short)
QUICK_INTEGERS(B, int8_t, byte)

/* ---------------------------------------------------------------- operations */

void* __jnative_fn_jdk_internal_vm_vector_VectorSupport_binaryOp0__ILjava_lang_Object_Ljava_lang_Object_Ljava_lang_Object__Ljava_lang_Object_(
        int32_t op, void* v1, void* v2, void* m) {
    void* a = LANES_OF(v1);
    void* b = LANES_OF(v2);
    int size = size_of(a), bytes = length_of(a) * size;
    void* r = new_like(a);
    if (r == NULL || !binary(type_of(a), op, data_of(r), data_of(a), data_of(b), bytes)) return NULL;
    keep(data_of(r), data_of(a), m, size);
    return new_vector(jn_obj_class(v1), r);
}

void* __jnative_fn_jdk_internal_vm_vector_VectorSupport_broadcastInt0__ILjava_lang_Object_ILjava_lang_Object__Ljava_lang_Object_(
        int32_t op, void* v, int32_t n, void* m) {
    void* a = LANES_OF(v);
    int size = size_of(a), bytes = length_of(a) * size;
    if (bytes > MOST) return NULL;
    char all[MOST] __attribute__((aligned(16)));
    switch (size) {
    case 8: for (int i = 0; i < bytes / 8; i++) ((int64_t*)all)[i] = n; break;
    case 4: for (int i = 0; i < bytes / 4; i++) ((int32_t*)all)[i] = n; break;
    case 2: for (int i = 0; i < bytes / 2; i++) ((int16_t*)all)[i] = (int16_t)n; break;
    default: memset(all, n, (size_t)bytes);
    }
    void* r = new_like(a);
    if (r == NULL || !binary(type_of(a), op, data_of(r), data_of(a), all, bytes)) return NULL;
    keep(data_of(r), data_of(a), m, size);
    return new_vector(jn_obj_class(v), r);
}

void* __jnative_fn_jdk_internal_vm_vector_VectorSupport_unaryOp0__ILjava_lang_Object_Ljava_lang_Object__Ljava_lang_Object_(
        int32_t op, void* v, void* m) {
    void* a = LANES_OF(v);
    int size = size_of(a), bytes = length_of(a) * size, done = 0;
    void* r = new_like(a);
    if (r == NULL) return NULL;
    switch (type_of(a)) {
    case 'D': done = unary_double(op, data_of(r), data_of(a), bytes); break;
    case 'F': done = unary_float(op, data_of(r), data_of(a), bytes); break;
    case 'I': done = unary_int(op, data_of(r), data_of(a), bytes); break;
    case 'J': done = unary_long(op, data_of(r), data_of(a), bytes); break;
    case 'S': done = unary_short(op, data_of(r), data_of(a), bytes); break;
    case 'B': done = unary_byte(op, data_of(r), data_of(a), bytes); break;
    }
    if (!done) return NULL;
    keep(data_of(r), data_of(a), m, size);
    return new_vector(jn_obj_class(v), r);
}

void* __jnative_fn_jdk_internal_vm_vector_VectorSupport_ternaryOp0__ILjava_lang_Object_Ljava_lang_Object_Ljava_lang_Object_Ljava_lang_Object__Ljava_lang_Object_(
        int32_t op, void* v1, void* v2, void* v3, void* m) {
    void* a = LANES_OF(v1);
    char type = type_of(a);
    if (op != OP_FMA || (type != 'D' && type != 'F')) return NULL;
    int size = size_of(a);
    void* b = LANES_OF(v2);
    void* c = LANES_OF(v3);
    void* r = new_like(a);
    if (r == NULL) return NULL;
    fuse(type, data_of(r), data_of(a), data_of(b), data_of(c), length_of(a) * size);
    keep(data_of(r), data_of(a), m, size);
    return new_vector(jn_obj_class(v1), r);
}

static inline int64_t bits_of_double(double x) { int64_t r; memcpy(&r, &x, 8); return r; }
static inline int64_t bits_of_float(float x) { int32_t r; memcpy(&r, &x, 4); return r; }

int64_t __jnative_fn_jdk_internal_vm_vector_VectorSupport_reductionCoerced0__ILjava_lang_Object_Ljava_lang_Object__J(int32_t op, void* v, void* m) {
    void* a = LANES_OF(v);
    const char* from = data_of(a);
    int lanes = length_of(a);
    const uint8_t* mask = m != NULL ? (const uint8_t*)data_of(LANES_OF(m)) : NULL;
    switch (type_of(a)) {
    case 'D': {
        if (op == OP_ADD && mask == NULL && lanes == 4) {
            const double* x = (const double*)from;
            return bits_of_double(0.0 + x[0] + x[1] + x[2] + x[3]);
        }
        return bits_of_double(reduce_double(op, from, mask, lanes));
    }
    case 'F': return bits_of_float(reduce_float(op, from, mask, lanes));
    case 'I': return reduce_int(op, from, mask, lanes);
    case 'J': return reduce_long(op, from, mask, lanes);
    case 'S': return reduce_short(op, from, mask, lanes);
    default:  return reduce_byte(op, from, mask, lanes);
    }
}

int64_t __jnative_fn_jdk_internal_vm_vector_VectorSupport_extract0__Ljava_lang_Object_I_J(void* v, int32_t i) {
    void* a = LANES_OF(v);
    const char* from = data_of(a);
    switch (size_of(a)) {
    case 8:  return ((const int64_t*)from)[i];
    case 4:  return ((const int32_t*)from)[i];
    case 2:  return ((const int16_t*)from)[i];
    default: return ((const int8_t*)from)[i];
    }
}

static void put_lanes(char* to, int size, int from, int end, int64_t bits) {
    switch (size) {
    case 8:  for (int i = from; i < end; i++) ((int64_t*)to)[i] = bits; break;
    case 4:  for (int i = from; i < end; i++) ((int32_t*)to)[i] = (int32_t)bits; break;
    case 2:  for (int i = from; i < end; i++) ((int16_t*)to)[i] = (int16_t)bits; break;
    default: for (int i = from; i < end; i++) to[i] = (char)bits;
    }
}

void* __jnative_fn_jdk_internal_vm_vector_VectorSupport_insert0__Ljava_lang_Object_IJ_Ljava_lang_Object_(void* v, int32_t i, int64_t bits) {
    void* a = LANES_OF(v);
    void* r = new_like(a);
    if (r == NULL) return NULL;
    memcpy(data_of(r), data_of(a), (size_t)length_of(a) * (size_t)size_of(a));
    put_lanes(data_of(r), size_of(a), i, i + 1, bits);
    return new_vector(jn_obj_class(v), r);
}

void* __jnative_fn_jdk_internal_vm_vector_VectorSupport_fromBitsCoerced0__Ljava_lang_Class_Ljava_lang_Class_IJI_Ljava_lang_Object_(
        void* cls, void* element, int32_t length, int64_t bits, int32_t mode) {
    const Known* k = class_of(cls, element);
    if (k == NULL || (mode != 0 && !k->mask)) return NULL;
    void* r = __jnative_native_array(k->array, length, k->size);
    if (r == NULL) return NULL;
    char* to = data_of(r);
    if (!k->mask) put_lanes(to, k->size, 0, length, bits);
    else if (mode == 0) memset(to, bits != 0, (size_t)length);
    else for (int i = 0; i < length; i++) to[i] = bits >> i & 1;
    return new_vector(k->vtable, r);
}

void* __jnative_fn_jdk_internal_vm_vector_VectorSupport_load0__Ljava_lang_Class_Ljava_lang_Class_ILjava_lang_Object_J_Ljava_lang_Object_(
        void* cls, void* element, int32_t length, void* base, int64_t offset) {
    const Known* k = class_of(cls, element);
    if (k == NULL) return NULL;
    void* r = __jnative_native_array(k->array, length, k->size);
    if (r == NULL) return NULL;
    memcpy(data_of(r), (const char*)base + offset, (size_t)length * (size_t)k->size);
    return new_vector(k->vtable, r);
}

void __jnative_fn_jdk_internal_vm_vector_VectorSupport_store0__Ljava_lang_Object_JLjava_lang_Object__V(void* base, int64_t offset, void* v) {
    void* a = LANES_OF(v);
    memcpy((char*)base + offset, data_of(a), (size_t)length_of(a) * (size_t)size_of(a));
}

static int count(const uint8_t* m, int lanes) {
    int n = 0;
    for (int i = 0; i < lanes; i++) n += m[i] != 0;
    return n;
}

int32_t __jnative_fn_jdk_internal_vm_vector_VectorSupport_test0__ILjava_lang_Object__Z(int32_t is, void* m) {
    void* a = LANES_OF(m);
    int n = count((const uint8_t*)data_of(a), length_of(a));
    return is == IS_NE ? n > 0 : n == length_of(a);
}

int64_t __jnative_fn_jdk_internal_vm_vector_VectorSupport_maskReductionCoerced0__ILjava_lang_Object__J(int32_t op, void* mask) {
    void* a = LANES_OF(mask);
    const uint8_t* m = (const uint8_t*)data_of(a);
    int lanes = length_of(a), i;
    switch (op) {
    case OP_TRUECOUNT: return count(m, lanes);
    case OP_FIRSTTRUE:
        for (i = 0; i < lanes && !m[i]; i++) {}
        return i;
    case OP_LASTTRUE:
        for (i = lanes - 1; i >= 0 && !m[i]; i--) {}
        return i;
    default: {
        uint64_t bits = 0;
        for (i = 0; i < lanes && i < 64; i++) bits |= (uint64_t)(m[i] != 0) << i;
        return (int64_t)bits;
    }
    }
}

void* __jnative_fn_jdk_internal_vm_vector_VectorSupport_compare0__ILjava_lang_Class_Ljava_lang_Class_Ljava_lang_Object_Ljava_lang_Object_Ljava_lang_Object__Ljava_lang_Object_(
        int32_t is, void* cls, void* element, void* v1, void* v2, void* m) {
    const Known* k = class_of(cls, element);
    if (k == NULL || !k->mask) return NULL;
    void* a = LANES_OF(v1);
    const char* x = data_of(a);
    const char* y = data_of(LANES_OF(v2));
    int lanes = length_of(a), done = 0;
    void* r = __jnative_native_array(k->array, lanes, 1);
    if (r == NULL) return NULL;
    uint8_t* to = (uint8_t*)data_of(r);
    switch (type_of(a)) {
    case 'D': done = compare_double(is, to, x, y, lanes); break;
    case 'F': done = compare_float(is, to, x, y, lanes); break;
    case 'I': done = compare_int(is, to, x, y, lanes); break;
    case 'J': done = compare_long(is, to, x, y, lanes); break;
    case 'S': done = compare_short(is, to, x, y, lanes); break;
    case 'B': done = compare_byte(is, to, x, y, lanes); break;
    }
    if (!done) return NULL;
    if (m != NULL) {
        const uint8_t* only = (const uint8_t*)data_of(LANES_OF(m));
        for (int i = 0; i < lanes; i++) to[i] &= only[i];
    }
    return new_vector(k->vtable, r);
}

void* __jnative_fn_jdk_internal_vm_vector_VectorSupport_blend0__Ljava_lang_Object_Ljava_lang_Object_Ljava_lang_Object__Ljava_lang_Object_(
        void* v1, void* v2, void* m) {
    if (m == NULL) return NULL;
    void* a = LANES_OF(v1);
    void* b = LANES_OF(v2);
    void* r = new_like(a);
    if (r == NULL) return NULL;
    memcpy(data_of(r), data_of(b), (size_t)length_of(a) * (size_t)size_of(a));
    keep(data_of(r), data_of(a), m, size_of(a));
    return new_vector(jn_obj_class(v1), r);
}

static int source(const char* from, int size, int i) {
    return size == 8 ? (int)((const int64_t*)from)[i] : size == 4 ? ((const int32_t*)from)[i] : size == 2 ? ((const int16_t*)from)[i] : from[i];
}

void* __jnative_fn_jdk_internal_vm_vector_VectorSupport_rearrangeOp0__Ljava_lang_Object_Ljava_lang_Object_Ljava_lang_Object__Ljava_lang_Object_(
        void* v, void* shuffle, void* m) {
    void* a = LANES_OF(v);
    void* order = LANES_OF(shuffle);
    int lanes = length_of(a), size = size_of(a), by = size_of(order);
    if (m != NULL || (lanes & (lanes - 1)) != 0) return NULL;
    const char* from = data_of(a);
    const char* at = data_of(order);
    void* r = new_like(a);
    if (r == NULL) return NULL;
    char* to = data_of(r);
    switch (size) {
    case 8:  for (int i = 0; i < lanes; i++) ((int64_t*)to)[i] = ((const int64_t*)from)[source(at, by, i) & (lanes - 1)]; break;
    case 4:  for (int i = 0; i < lanes; i++) ((int32_t*)to)[i] = ((const int32_t*)from)[source(at, by, i) & (lanes - 1)]; break;
    case 2:  for (int i = 0; i < lanes; i++) ((int16_t*)to)[i] = ((const int16_t*)from)[source(at, by, i) & (lanes - 1)]; break;
    default: for (int i = 0; i < lanes; i++) to[i] = from[source(at, by, i) & (lanes - 1)];
    }
    return new_vector(jn_obj_class(v), r);
}

/* Casts of Java: what does not fit becomes the nearest value, NaN becomes 0. */
static inline int32_t int_of(double x) { return x != x ? 0 : x >= 2147483647.0 ? INT32_MAX : x <= -2147483648.0 ? INT32_MIN : (int32_t)x; }
static inline int64_t long_of(double x) { return x != x ? 0 : x >= 9223372036854775807.0 ? INT64_MAX : x <= -9223372036854775808.0 ? INT64_MIN : (int64_t)x; }

#define CAST_TO(F, T, X) for (int i = 0; i < lanes; i++) ((T*)to)[i] = (T)(X(((const F*)from)[i])); return 1
#define CASTS(NAME, F, SMALL, LARGE) \
static int cast_##NAME(char type, char* restrict to, const char* restrict from, int lanes) { \
    switch (type) { \
    case 'D': CAST_TO(F, double, ); \
    case 'F': CAST_TO(F, float, ); \
    case 'J': CAST_TO(F, int64_t, LARGE); \
    case 'I': CAST_TO(F, int32_t, SMALL); \
    case 'S': CAST_TO(F, int16_t, SMALL); \
    case 'B': CAST_TO(F, int8_t, SMALL); \
    } \
    return 0; \
}
CASTS(double, double, int_of, long_of)
CASTS(float, float, int_of, long_of)
CASTS(long, int64_t, , )
CASTS(int, int32_t, , )
CASTS(short, int16_t, , )
CASTS(byte, int8_t, , )
CASTS(uint, uint32_t, , )
CASTS(ushort, uint16_t, , )
CASTS(ubyte, uint8_t, , )

void* __jnative_fn_jdk_internal_vm_vector_VectorSupport_convert0__ILjava_lang_Class_Ljava_lang_Class_ILjava_lang_Object__Ljava_lang_Object_(
        int32_t op, void* cls, void* element, int32_t length, void* v) {
    const Known* k = class_of(cls, element);
    void* a = LANES_OF(v);
    char type = type_of(a);
    if (k == NULL || k->mask != (type == 'Z')) return NULL;
    int lanes = length_of(a);
    if (k->mask) return op == OP_CAST && lanes == length ? new_vector(k->vtable, a) : NULL;
    const char* from = data_of(a);
    void* r = __jnative_native_array(k->array, length, k->size);
    if (r == NULL) return NULL;
    char* to = data_of(r);
    int bytes = length * k->size, had = lanes * size_of(a);
    memset(to, 0, (size_t)bytes);
    if (op == OP_REINTERPRET) {
        memcpy(to, from, (size_t)(had < bytes ? had : bytes));
        return new_vector(k->vtable, r);
    }
    if (op != OP_CAST && op != OP_UCAST) return NULL;
    char want = ((ReflectionClass*)k->array)->cname[1];
    int done = 0, as_unsigned = op == OP_UCAST;
    if (as_unsigned && (type == 'D' || type == 'F' || want == 'D' || want == 'F')) return NULL;
    if (length < lanes) lanes = length;
    switch (type) {
    case 'D': done = cast_double(want, to, from, lanes); break;
    case 'F': done = cast_float(want, to, from, lanes); break;
    case 'J': done = cast_long(want, to, from, lanes); break;
    case 'I': done = (as_unsigned ? cast_uint : cast_int)(want, to, from, lanes); break;
    case 'S': done = (as_unsigned ? cast_ushort : cast_short)(want, to, from, lanes); break;
    case 'B': done = (as_unsigned ? cast_ubyte : cast_byte)(want, to, from, lanes); break;
    }
    return done ? new_vector(k->vtable, r) : NULL;
}

/* ---------------------------------------------------------------- what the processor can do */

int32_t __jnative_fn_jdk_internal_vm_vector_VectorSupport_registerNatives___I(void) {
    return 0;
}

/* Only the choice of a library for sin, cos and so on looks at it. There is none here, the Java code does those. */
void* __jnative_fn_jdk_internal_vm_vector_VectorSupport_getCPUFeatures___Ljava_lang_String_(void) {
    return jnative_string("");
}

int32_t __jnative_fn_jdk_internal_vm_vector_VectorSupport_getMaxLaneCount__Ljava_lang_Class__I(void* element) {
    const char* name = ((ReflectionClass*)element)->cname;
    for (size_t i = 0; i < sizeof(PRIMITIVES) / sizeof(*PRIMITIVES); i++)
        if (strcmp(name, PRIMITIVES[i].name) == 0) return widest() / PRIMITIVES[i].size;
    return -1;
}
