#define _GNU_SOURCE
#include "jnative_platform.h"
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <setjmp.h>
#include "jnative_runtime.h"

extern void* __jnative_fn_java_lang_Object_getClass___Ljava_lang_Class_(void* obj);
extern void* __jnative_get_exception_object(void);
extern _Bool __jnative_fn_java_lang_Class_isInstance__Ljava_lang_Object__Z(void* cls, void* obj);

extern void* fn_java_lang_Boolean_valueOf__Z_Ljava_lang_Boolean_(_Bool)        __attribute__((weak));
extern void* fn_java_lang_Byte_valueOf__B_Ljava_lang_Byte_(int8_t)             __attribute__((weak));
extern void* fn_java_lang_Short_valueOf__S_Ljava_lang_Short_(int16_t)          __attribute__((weak));
extern void* fn_java_lang_Character_valueOf__C_Ljava_lang_Character_(uint16_t) __attribute__((weak));
extern void* fn_java_lang_Integer_valueOf__I_Ljava_lang_Integer_(int32_t)      __attribute__((weak));
extern void* fn_java_lang_Long_valueOf__J_Ljava_lang_Long_(int64_t)            __attribute__((weak));
extern void* fn_java_lang_Float_valueOf__F_Ljava_lang_Float_(float)            __attribute__((weak));
extern void* fn_java_lang_Double_valueOf__D_Ljava_lang_Double_(double)         __attribute__((weak));
extern void fn_java_lang_reflect_InvocationTargetException__init___Ljava_lang_Throwable__V(void*, void*) __attribute__((weak));

#define REFLECT_ACC_PRIVATE 0x0002
#define REFLECT_ACC_STATIC  0x0008

JNATIVE_NORETURN static void reflect_throw(const char* vtable_symbol, const char* msg)
{
    __jnative_throw_exception(__jnative_construct_exception(vtable_symbol, msg));
}

static char reflect_kind(const char* n)
{
    switch (n[0]) {
        case 'b': return strcmp(n, "boolean") == 0 ? 'Z' : strcmp(n, "byte") == 0 ? 'B' : 0;
        case 'c': return strcmp(n, "char") == 0 ? 'C' : 0;
        case 's': return strcmp(n, "short") == 0 ? 'S' : 0;
        case 'i': return strcmp(n, "int") == 0 ? 'I' : 0;
        case 'l': return strcmp(n, "long") == 0 ? 'J' : 0;
        case 'f': return strcmp(n, "float") == 0 ? 'F' : 0;
        case 'd': return strcmp(n, "double") == 0 ? 'D' : 0;
        case 'v': return strcmp(n, "void") == 0 ? 'V' : 0;
        default:  return 0;
    }
}

static char reflect_primitive_code(ReflectionClass* cls)
{
    return cls == NULL || cls->cname == NULL ? 0 : reflect_kind(cls->cname);
}

static char reflect_wrapper_code(void* boxed)
{
    ReflectionClass* cls =
        (ReflectionClass*)__jnative_fn_java_lang_Object_getClass___Ljava_lang_Class_(boxed);
    if (cls == NULL || cls->cname == NULL || strncmp(cls->cname, "java/lang/", 10) != 0) return 0;
    const char* n = cls->cname + 10;
    switch (n[0]) {
        case 'B': return strcmp(n, "Boolean") == 0 ? 'Z' : strcmp(n, "Byte") == 0 ? 'B' : 0;
        case 'C': return strcmp(n, "Character") == 0 ? 'C' : 0;
        case 'S': return strcmp(n, "Short") == 0 ? 'S' : 0;
        case 'I': return strcmp(n, "Integer") == 0 ? 'I' : 0;
        case 'L': return strcmp(n, "Long") == 0 ? 'J' : 0;
        case 'F': return strcmp(n, "Float") == 0 ? 'F' : 0;
        case 'D': return strcmp(n, "Double") == 0 ? 'D' : 0;
        default:  return 0;
    }
}

static int reflect_read_integral(char src, const char* p, int64_t* out)
{
    switch (src) {
        case 'B': *out = *(const int8_t*)p;   return 1;
        case 'S': *out = *(const int16_t*)p;  return 1;
        case 'C': *out = *(const uint16_t*)p; return 1;
        case 'I': *out = *(const int32_t*)p;  return 1;
        case 'J': *out = *(const int64_t*)p;  return 1;
        default:  return 0;
    }
}

static int reflect_boxed_value_offset(char src)
{
    switch (src) {
        case 'Z': return JN_OFF(Boolean_value);
        case 'B': return JN_OFF(Byte_value);
        case 'C': return JN_OFF(Character_value);
        case 'S': return JN_OFF(Short_value);
        case 'I': return JN_OFF(Integer_value);
        case 'J': return JN_OFF(Long_value);
        case 'F': return JN_OFF(Float_value);
        default:  return JN_OFF(Double_value);
    }
}

static int reflect_unbox_widen(void* boxed, char dst, void** slot)
{
    if (boxed == NULL) return 0;
    char src = reflect_wrapper_code(boxed);
    if (src == 0) return 0;
    const char* p = (const char*)boxed + reflect_boxed_value_offset(src);
    int64_t iv = 0;
    int integral = reflect_read_integral(src, p, &iv);
    *slot = NULL;
    switch (dst) {
        case 'Z':
            if (src != 'Z') return 0;
            *(int8_t*)slot = (int8_t)(*(const int8_t*)p != 0);
            return 1;
        case 'B':
            if (src != 'B') return 0;
            *(int8_t*)slot = (int8_t)iv;
            return 1;
        case 'C':
            if (src != 'C') return 0;
            *(uint16_t*)slot = (uint16_t)iv;
            return 1;
        case 'S':
            if (src != 'S' && src != 'B') return 0;
            *(int16_t*)slot = (int16_t)iv;
            return 1;
        case 'I':
            if (src != 'B' && src != 'S' && src != 'C' && src != 'I') return 0;
            *(int32_t*)slot = (int32_t)iv;
            return 1;
        case 'J':
            if (!integral) return 0;
            *(int64_t*)slot = iv;
            return 1;
        case 'F':
            if (integral)        *(float*)slot = (float)iv;
            else if (src == 'F') *(float*)slot = *(const float*)p;
            else return 0;
            return 1;
        case 'D':
            if (integral)        *(double*)slot = (double)iv;
            else if (src == 'F') *(double*)slot = (double)*(const float*)p;
            else if (src == 'D') *(double*)slot = *(const double*)p;
            else return 0;
            return 1;
        default:
            return 0;
    }
}

static void* reflect_box(char code, const void* mem)
{
    void* r = NULL;
    switch (code) {
        case 'Z': if (fn_java_lang_Boolean_valueOf__Z_Ljava_lang_Boolean_)
                      r = fn_java_lang_Boolean_valueOf__Z_Ljava_lang_Boolean_(*(const _Bool*)mem);
                  break;
        case 'B': if (fn_java_lang_Byte_valueOf__B_Ljava_lang_Byte_)
                      r = fn_java_lang_Byte_valueOf__B_Ljava_lang_Byte_(*(const int8_t*)mem);
                  break;
        case 'S': if (fn_java_lang_Short_valueOf__S_Ljava_lang_Short_)
                      r = fn_java_lang_Short_valueOf__S_Ljava_lang_Short_(*(const int16_t*)mem);
                  break;
        case 'C': if (fn_java_lang_Character_valueOf__C_Ljava_lang_Character_)
                      r = fn_java_lang_Character_valueOf__C_Ljava_lang_Character_(*(const uint16_t*)mem);
                  break;
        case 'I': if (fn_java_lang_Integer_valueOf__I_Ljava_lang_Integer_)
                      r = fn_java_lang_Integer_valueOf__I_Ljava_lang_Integer_(*(const int32_t*)mem);
                  break;
        case 'J': if (fn_java_lang_Long_valueOf__J_Ljava_lang_Long_)
                      r = fn_java_lang_Long_valueOf__J_Ljava_lang_Long_(*(const int64_t*)mem);
                  break;
        case 'F': if (fn_java_lang_Float_valueOf__F_Ljava_lang_Float_)
                      r = fn_java_lang_Float_valueOf__F_Ljava_lang_Float_(*(const float*)mem);
                  break;
        case 'D': if (fn_java_lang_Double_valueOf__D_Ljava_lang_Double_)
                      r = fn_java_lang_Double_valueOf__D_Ljava_lang_Double_(*(const double*)mem);
                  break;
        default: break;
    }
    if (r == NULL) {
        reflect_throw("vtable_java_lang_InternalError",
                      "primitive wrapper valueOf is not available");
    }
    return r;
}

static void** reflect_prepare_args(void* parameter_types_array, void* args_array)
{
    int32_t expected = parameter_types_array != NULL
        ? jnative_array_length(parameter_types_array) : 0;
    int32_t actual = args_array != NULL ? jnative_array_length(args_array) : 0;
    if (expected != actual) {
        char msg[96];
        snprintf(msg, sizeof(msg), "wrong number of arguments: %d expected: %d",
                 (int)actual, (int)expected);
        reflect_throw("vtable_java_lang_IllegalArgumentException", msg);
    }
    if (expected == 0) return NULL;

    void** slots = (void**)calloc((size_t)expected, sizeof(void*));
    if (slots == NULL) __jnative_throw_out_of_memory_error();
    for (int32_t i = 0; i < expected; i++) {
        char code = reflect_primitive_code((ReflectionClass*)jn_arr_get(parameter_types_array, i));
        void* value = jn_arr_get(args_array, i);
        if (code == 0) {
            slots[i] = value;
        } else if (!reflect_unbox_widen(value, code, &slots[i])) {
            free(slots);
            reflect_throw("vtable_java_lang_IllegalArgumentException",
                          "argument type mismatch");
        }
    }
    return slots;
}

JNATIVE_NORETURN static void reflect_throw_invocation_target(void* target)
{
    ReflectionClass* cls =
        jnative_class_by_name("java/lang/reflect/InvocationTargetException");
    void* ite = NULL;
    if (cls != NULL
        && fn_java_lang_reflect_InvocationTargetException__init___Ljava_lang_Throwable__V != NULL) {
        ite = jnative_alloc_object(cls);
    }
    if (ite == NULL) {
        __jnative_throw_exception(target);
    }
    fn_java_lang_reflect_InvocationTargetException__init___Ljava_lang_Throwable__V(ite, target);
    __jnative_throw_exception(ite);
}

typedef void* (*reflect_method_adaptor_t)(void*, void**);
typedef void* (*reflect_ctor_adaptor_t)(void**);

static void* reflect_call_method(reflect_method_adaptor_t fn, void* obj, void** args)
{
    jmp_buf jb;
    void* volatile result = NULL;
    if (setjmp(jb) == 0) {
        __jnative_push_catch(&jb, NULL);
        result = fn(obj, args);
        __jnative_pop_catch();
        if (args != NULL) free(args);
        return result;
    }
    __jnative_pop_catch();
    free(args);
    reflect_throw_invocation_target(__jnative_get_exception_object());
}

static void* reflect_call_ctor(reflect_ctor_adaptor_t fn, void** args)
{
    jmp_buf jb;
    void* volatile result = NULL;
    if (setjmp(jb) == 0) {
        __jnative_push_catch(&jb, NULL);
        result = fn(args);
        __jnative_pop_catch();
        free(args);
        return result;
    }
    __jnative_pop_catch();
    free(args);
    reflect_throw_invocation_target(__jnative_get_exception_object());
}

#define REFLECT_TARGETS 256

static __thread struct {
    ReflectionClass* cls;
    ReflectionMethod* declared;
    ReflectionMethod* target;
} reflect_targets[REFLECT_TARGETS];

static ReflectionMethod* reflect_find_override(ReflectionClass* cls, ReflectionMethod* declared)
{
    for (; cls != NULL; cls = cls->superclass) {
        if (cls->methods == NULL) continue;
        for (ReflectionMethod** p = cls->methods; *p != NULL; p++) {
            ReflectionMethod* m = *p;
            if (m == declared || (m->name != NULL && m->descriptor != NULL
                && strcmp((const char*)m->name, (const char*)declared->name) == 0
                && strcmp((const char*)m->descriptor, (const char*)declared->descriptor) == 0)) {
                if (m->adaptor != NULL
                    && (m->modifiers & (REFLECT_ACC_STATIC | REFLECT_ACC_PRIVATE)) == 0) return m;
                break;
            }
        }
    }
    return declared;
}

static ReflectionMethod* reflect_resolve_virtual(void* obj, ReflectionClass* declaring, ReflectionMethod* declared)
{
    ReflectionClass* cls =
        (ReflectionClass*)__jnative_fn_java_lang_Object_getClass___Ljava_lang_Class_(obj);
    if (cls == declaring && declared->adaptor != NULL) return declared;
    uintptr_t h = ((uintptr_t)cls >> 4) * 31 + ((uintptr_t)declared >> 4);
    size_t i = (h ^ (h >> 8)) & (REFLECT_TARGETS - 1);
    if (reflect_targets[i].cls != cls || reflect_targets[i].declared != declared) {
        reflect_targets[i].target = reflect_find_override(cls, declared);
        reflect_targets[i].cls = cls;
        reflect_targets[i].declared = declared;
    }
    return reflect_targets[i].target;
}

static void* reflect_result(char code, void* raw)
{
    if (code == 'V') return NULL;
    if (code == 0) return raw;
    void* boxed = reflect_box(code, raw);
    free(raw);
    return boxed;
}

/* Calls without arguments that have passed all checks, of getters above all. What this points to belongs to classes and stays. */
static __thread struct {
    ReflectionMethod* declared;
    void* receiver;     /* the class word of the object */
    ReflectionMethod* target;
    char ret_code;
} reflect_getters[REFLECT_TARGETS];

void* __jnative_fn_jdk_internal_reflect_NativeMethodAccessorImpl_invoke0__Ljava_lang_reflect_Method_Ljava_lang_Object__Ljava_lang_Object__Ljava_lang_Object_(
        void* method_obj, void* obj, void* args_array)
{
    if (method_obj == NULL) {
        __jnative_throw_null_pointer_exception();
    }

    void* clazz = JN_FIELD_REF(method_obj, JNATIVE_METHOD_CLAZZ_OFFSET);
    int32_t slot = *(int32_t*)((char*)method_obj + JNATIVE_METHOD_SLOT_OFFSET);
    ReflectionMethod** methods = clazz != NULL ? ((ReflectionClass*)clazz)->methods : NULL;
    ReflectionMethod* m = methods != NULL && slot >= 0 ? methods[slot] : NULL;
    ReflectionMethod* declared = obj != NULL && (args_array == NULL || jnative_array_length(args_array) == 0) ? m : NULL;
    void* receiver = declared != NULL ? jn_obj_class(obj) : NULL;
    uintptr_t h = ((uintptr_t)receiver >> 4) * 31 + ((uintptr_t)declared >> 4);
    size_t known = (h ^ (h >> 8)) & (REFLECT_TARGETS - 1);
    if (declared != NULL && reflect_getters[known].declared == declared && reflect_getters[known].receiver == receiver) {
        char code = reflect_getters[known].ret_code;
        return reflect_result(code, reflect_call_method((reflect_method_adaptor_t)reflect_getters[known].target->adaptor, obj, NULL));
    }
    void* name_str = JN_FIELD_REF(method_obj, JNATIVE_METHOD_NAME_OFFSET);
    void* return_class =
        JN_FIELD_REF(method_obj, JNATIVE_METHOD_RETURN_TYPE_OFFSET);
    void* parameter_types_array =
        JN_FIELD_REF(method_obj, JNATIVE_METHOD_PARAM_TYPES_OFFSET);
    int32_t modifiers =
        *(int32_t*)((char*)method_obj + JNATIVE_METHOD_MODIFIERS_OFFSET);

    if (clazz == NULL || name_str == NULL) {
        __jnative_throw_null_pointer_exception();
    }

    int is_static = (modifiers & REFLECT_ACC_STATIC) != 0;
    if (!is_static && obj == NULL) {
        __jnative_throw_null_pointer_exception();
    }
    /* DirectMethodHandleAccessor.checkReceiver: without it a mismatched
     * receiver is dispatched anyway and crashes inside the target (e.g. H2
     * invoking com.sun.management.OperatingSystemMXBean methods on the base
     * java.lang.management OS bean). */
    if (!is_static
        && !__jnative_fn_java_lang_Class_isInstance__Ljava_lang_Object__Z(clazz, obj)) {
        reflect_throw("vtable_java_lang_IllegalArgumentException",
                      "object is not an instance of declaring class");
    }

    if (m != NULL && m->name != NULL && m->descriptor != NULL
        && (modifiers & (REFLECT_ACC_STATIC | REFLECT_ACC_PRIVATE)) == 0) {
        m = reflect_resolve_virtual(obj, (ReflectionClass*)clazz, m);
    }
    if (m == NULL || m->adaptor == NULL) {
        char msg[1400];
        const char* cname = ((ReflectionClass*)clazz)->cname;
        const char* name = __jnative_read_string_bytes(name_str, NULL);
        snprintf(msg, sizeof(msg), "no reflective entry point for method %s.%s%s",
                 cname != NULL ? cname : "?", name != NULL ? name : "?",
                 m != NULL && m->descriptor != NULL ? (const char*)m->descriptor : "");
        reflect_throw("vtable_java_lang_InternalError", msg);
    }

    void* volatile kept = args_array;
    (void)kept;
    void** args = reflect_prepare_args(parameter_types_array, args_array);
    void* raw = reflect_call_method((reflect_method_adaptor_t)m->adaptor,
                                    is_static ? NULL : obj, args);

    char ret_code = reflect_primitive_code((ReflectionClass*)return_class);
    if (declared != NULL && !is_static) {
        reflect_getters[known].declared = declared;
        reflect_getters[known].receiver = receiver;
        reflect_getters[known].target = m;
        reflect_getters[known].ret_code = ret_code;
    }
    return reflect_result(ret_code, raw);
}

/* --------------------------------------------------------------------------
 * NativeConstructorAccessorImpl.newInstance0 — implementation.
 * --------------------------------------------------------------------------
 *
 * The public mangled symbol
 *
 *     __jnative_fn_jdk_internal_reflect_NativeConstructorAccessorImpl_newInstance0__…
 *
 * is defined by the forwarding shim in NativeConstructorAccessorImpl.c.
 * That shim has three responsibilities:
 *
 *   1. It satisfies BytecodeToIr.findJNativeFileOwner and
 *      Compiler.hasNativeSupport, both of which decide "does class C
 *      have a JNative implementation?" by probing for a C file whose
 *      name matches <package>/<SimpleClassName>.c.
 *
 *   2. It keeps the single definition of that symbol unambiguous —
 *      there is exactly one function whose name is the mangled form.
 *
 *   3. It keeps the actual logic in this file, where it can share the
 *      argument helpers with invoke0.
 *
 * The implementation itself is unchanged; only the function's external
 * symbol name has changed, from the mangled form to a plain
 * __jnative_impl_* identifier that no tool treats specially. The
 * forwarding shim in NativeConstructorAccessorImpl.c is the only
 * caller, and DirectConstructorHandleAccessor.c forwards through the
 * same shim, so the whole delegation chain (NativeConstructorAccessorImpl
 * -> DirectConstructorHandleAccessor -> this implementation) remains
 * intact.
 *
 * The consequences of the previous arrangement — where the mangled
 * symbol was defined here, in a file named after a sibling class — were:
 *
 *   - both the reachability probe and the JNI fallback thought
 *     NativeConstructorAccessorImpl had no JNative implementation;
 *
 *   - BytecodeToIr produced a JNI symbol
 *     Java_jdk_internal_reflect_NativeConstructorAccessorImpl_newInstance0;
 *
 *   - the compiler's JNI-native discovery found no C file to satisfy
 *     it, so the link step failed with:
 *
 *         ld.lld: error: undefined symbol:
 *             Java_jdk_internal_reflect_NativeConstructorAccessorImpl_newInstance0
 *
 * Renaming the implementation and providing the shim in the correct
 * file keeps everything together without that mismatch.
 * ------------------------------------------------------------------------ */
void* __jnative_impl_reflect_NativeConstructorAccessorImpl_newInstance0__(
        void* constructor_obj, void* args_array)
{
    if (constructor_obj == NULL) {
        __jnative_throw_null_pointer_exception();
    }

    void* clazz = JN_FIELD_REF(constructor_obj, JNATIVE_CTOR_CLAZZ_OFFSET);
    void* parameter_types_array =
        JN_FIELD_REF(constructor_obj, JNATIVE_CTOR_PARAM_TYPES_OFFSET);

    if (clazz == NULL) {
        __jnative_throw_null_pointer_exception();
    }

    ReflectionClass* rc = (ReflectionClass*)clazz;

    int32_t slot = *(int32_t*)((char*)constructor_obj + JNATIVE_CTOR_SLOT_OFFSET);
    ReflectionConstructor* c = rc->constructors != NULL && slot >= 0
        ? ((ReflectionConstructor**)rc->constructors)[slot] : NULL;

    if (c == NULL || c->adaptor == NULL) {
        char msg[1024];
        snprintf(msg, sizeof(msg), "no reflective entry point for constructor %s (slot %d)",
                 rc->cname != NULL ? rc->cname : "?", (int)slot);
        reflect_throw("vtable_java_lang_InternalError", msg);
    }

    void* volatile kept = args_array;
    (void)kept;
    void** args = reflect_prepare_args(parameter_types_array, args_array);
    return reflect_call_ctor((reflect_ctor_adaptor_t)c->adaptor, args);
}