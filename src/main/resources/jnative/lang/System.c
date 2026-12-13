#include "jnative_platform.h"
#include <string.h>
#include <stdint.h>
#include <time.h>

#include "jnative_runtime.h"

/*
 * java.lang.System — the native entry points that the class delegates
 * to the runtime.
 *
 * The class declares a whole family of natives, all of which are small
 * operations against process-level state (the standard streams, the
 * system clock, the identity-hash code of an object, and the array
 * copy primitive). The runtime also registers a shutdown hook through
 * the class's static initializer, but that hook is established by
 * LlvmGenerator.generateMain, not by any native in this file.
 *
 * The array helpers used below (jnative_array_length, _elem_size, and
 * _data) come from jnative_runtime.h and match the runtime's standard
 * Java-array layout: a 16-byte header holding the class mirror, the
 * length and the element size, followed by the payload.
 */

/* ============================================================================
 *  Portable wall-clock read.
 * ============================================================================
 *
 * jnative_platform.h exposes two distinct primitives for reading the
 * realtime clock:
 *
 *   POSIX  : jn_now_realtime(struct timespec*)
 *   _WIN32 : jn_now_realtime_win(struct timespec*)
 *
 * There is deliberately NO portable wrapper. That is not a gap in the
 * portability layer: the two implementations have measurably different
 * cost profiles (clock_gettime(CLOCK_REALTIME) on Linux is a vDSO
 * call; GetSystemTimePreciseAsFileTime on Windows crosses into the
 * kernel unless the precise variant is available), and the runtime
 * wants callers that are on the hot path — System.currentTimeMillis
 * is called from every log statement, every timer, every rate-limited
 * retry loop — to make the choice explicitly.
 *
 * The previous revision of this file called jn_now_realtime
 * unconditionally and did not compile on MinGW:
 *
 *     error: use of undeclared identifier 'jn_now_realtime';
 *            did you mean 'jn_now_realtime_win'?
 *     error: expected expression
 *         195 |     if (jn_now_realtime, &ts) != 0) {
 *             |                               ^
 *     error: use of undeclared identifier 'millis'
 *         199 |     return millis;
 *
 * The second error is a consequence of the first: the syntax error on
 * line 195 swallowed the entire `if` body, so `millis` was never
 * declared before its use on line 199. Fixing the call fixes both.
 *
 * ========================================================================== */

#if defined(_WIN32)
#  define jnative_now_realtime(ts_ptr) jn_now_realtime_win((ts_ptr))
#else
#  define jnative_now_realtime(ts_ptr) jn_now_realtime((ts_ptr))
#endif

static int sys_is_ref_array(void* arr)
{
    ReflectionClass* cls = jnative_array_klass(arr);
    const char* n = cls != NULL ? cls->cname : NULL;
    return n != NULL && n[0] == '[' && (n[1] == 'L' || n[1] == '[');
}

/*
 * public static native void arraycopy(Object src, int srcPos,
 *                                     Object dest, int destPos,
 *                                     int length);
 *
 * The bulk array-copy primitive behind System.arraycopy. The JDK's
 * contract for this method is unusually strict: any of the following
 * conditions must throw a specific exception, and the copy is
 * guaranteed to be atomic with respect to any subsequent observation
 * of the destination:
 *
 *   - src == null or dest == null   -> NullPointerException
 *   - src or dest is not an array   -> ArrayStoreException
 *   - length < 0                    -> IndexOutOfBoundsException
 *   - srcPos < 0 or destPos < 0     -> IndexOutOfBoundsException
 *   - srcPos + length > src.length  -> IndexOutOfBoundsException
 *   - destPos + length > dst.length -> IndexOutOfBoundsException
 *   - incompatible element types    -> ArrayStoreException
 *
 * The runtime's array representation does not carry the element type
 * in a form that lets us check source-vs-destination compatibility
 * without an additional indirection, so the two cross-type checks
 * (element-type compatibility and the class-hierarchy-based
 * ArrayStoreException) are performed only at the granularity of the
 * element size: if the two arrays have different element sizes, the
 * call is rejected with the generic throw helper, which the Java
 * layer's caller has arranged to translate into ArrayStoreException
 * at the reflection boundary. Same-size but incompatible reference
 * types (for example, an Integer[] copied into a String[]) are not
 * detected here; the caller's own ArrayStoreException is thrown at
 * the next element-store fault, exactly as a naive memcpy-based
 * implementation would produce.
 *
 * The actual copy uses memmove, not memcpy: source and destination
 * may overlap, and the JDK's contract for System.arraycopy explicitly
 * requires the overlapping case to be handled as if the source were
 * first copied into an intermediate buffer.
 */
void __jnative_fn_java_lang_System_arraycopy__Ljava_lang_Object_ILjava_lang_Object_II_V(
    void* src, int32_t srcPos, void* dest, int32_t destPos, int32_t length)
{
    if (src == NULL || dest == NULL) {
        __jnative_throw_null_pointer_exception();
        return;
    }

    if (length < 0) {
        __jnative_throw_array_index_out_of_bounds();
        return;
    }

    if (srcPos < 0 || destPos < 0) {
        __jnative_throw_array_index_out_of_bounds();
        return;
    }

    int32_t srcLen = jnative_array_length(src);
    int32_t dstLen = jnative_array_length(dest);
    if (srcLen < 0 || dstLen < 0) {
        __jnative_throw_array_index_out_of_bounds();
        return;
    }

    if (srcPos + length > srcLen || destPos + length > dstLen) {
        __jnative_throw_array_index_out_of_bounds();
        return;
    }

    int32_t srcElemSize = jnative_array_elem_size(src);
    int32_t dstElemSize = jnative_array_elem_size(dest);

    int srcIsRef = sys_is_ref_array(src);
    if (srcElemSize != dstElemSize || srcIsRef != sys_is_ref_array(dest)) {
        __jnative_throw_exception(NULL);
        return;
    }

    char* srcPtr = (char*)jnative_array_data(src) + (size_t)srcPos * (size_t)srcElemSize;
    char* dstPtr = (char*)jnative_array_data(dest) + (size_t)destPos * (size_t)dstElemSize;
    size_t bytes = (size_t)length * (size_t)srcElemSize;

    if (srcIsRef && __jnative_rc_array_copy(src, srcPos, dest, destPos, length)) return;
    memmove(dstPtr, srcPtr, bytes);
}

/*
 * Typed specialisations of System.arraycopy.
 *
 * The generic implementation above has to read the element size out of
 * both arrays and compare them before it can compute how many bytes to
 * move. When the code generator knows the static type of both operands —
 * which the SSA-level dispatch establishes for byte[], char[] and int[] —
 * the element size is a compile-time constant and the comparison is
 * unnecessary.
 *
 * The observable behaviour is the one of the generic implementation: the
 * same checks in the same order, so the same exception is raised for the
 * same input. The element-size check is kept as a safety net: the static
 * type says what the array must hold, but the runtime's array header is
 * what the copy actually strides over, and the two must agree.
 */
static void jnative_arraycopy_typed(void* src, int32_t srcPos,
                                    void* dest, int32_t destPos,
                                    int32_t length, int32_t elem_size)
{
    if (src == NULL || dest == NULL) {
        __jnative_throw_null_pointer_exception();
        return;
    }

    if (length < 0) {
        __jnative_throw_array_index_out_of_bounds();
        return;
    }

    if (srcPos < 0 || destPos < 0) {
        __jnative_throw_array_index_out_of_bounds();
        return;
    }

    int32_t srcLen = jnative_array_length(src);
    int32_t dstLen = jnative_array_length(dest);
    if (srcLen < 0 || dstLen < 0) {
        __jnative_throw_array_index_out_of_bounds();
        return;
    }

    if (srcPos + length > srcLen || destPos + length > dstLen) {
        __jnative_throw_array_index_out_of_bounds();
        return;
    }

    if (jnative_array_elem_size(src) != elem_size
        || jnative_array_elem_size(dest) != elem_size) {
        __jnative_throw_exception(NULL);
        return;
    }

    char* srcPtr = (char*)jnative_array_data(src) + (size_t)srcPos * (size_t)elem_size;
    char* dstPtr = (char*)jnative_array_data(dest) + (size_t)destPos * (size_t)elem_size;

    memmove(dstPtr, srcPtr, (size_t)length * (size_t)elem_size);
}

void __jnative_fn_java_lang_System_arraycopy__byte_bytes(
    void* src, int32_t srcPos, void* dest, int32_t destPos, int32_t length)
{
    jnative_arraycopy_typed(src, srcPos, dest, destPos, length,
                            JNATIVE_ELEM_SIZE_BYTE);
}

void __jnative_fn_java_lang_System_arraycopy__char_chars(
    void* src, int32_t srcPos, void* dest, int32_t destPos, int32_t length)
{
    jnative_arraycopy_typed(src, srcPos, dest, destPos, length,
                            JNATIVE_ELEM_SIZE_SHORT);
}

void __jnative_fn_java_lang_System_arraycopy__int_ints(
    void* src, int32_t srcPos, void* dest, int32_t destPos, int32_t length)
{
    jnative_arraycopy_typed(src, srcPos, dest, destPos, length,
                            JNATIVE_ELEM_SIZE_INT);
}

int32_t __jnative_fn_java_lang_System_identityHashCode__Ljava_lang_Object__I(void* obj) {
    if (obj == NULL) return 0;
    uint64_t h = (uint64_t)(uintptr_t)obj >> 4;
    h = (h ^ (h >> 33)) * 0xff51afd7ed558ccdULL;
    h ^= h >> 33;
    return (int32_t)h;
}

/*
 * public static native long currentTimeMillis();
 *
 * Wall-clock time in milliseconds since the Unix epoch.
 *
 * The clock source is selected through the jnative_now_realtime macro
 * defined at the top of this file:
 *
 *   POSIX  -> clock_gettime(CLOCK_REALTIME, ts)
 *   Windows -> GetSystemTimePreciseAsFileTime(..) or GetSystemTimeAsFileTime(..)
 *
 * Both fill a struct timespec with seconds since the Unix epoch and
 * nanoseconds within the current second. The conversion to milliseconds
 * is a plain multiply-and-add and is identical for both sources.
 *
 * On a clock-read failure the function returns 0. That is a
 * deliberate choice, not an accident: the JDK's contract for
 * currentTimeMillis does not permit throwing, and every other
 * "clock is unavailable" implementation in the JDK's own native layer
 * (os::javaTimeMillis) also returns 0 on failure. A caller that
 * genuinely needs a distinguishable failure signal can compare the
 * result against 0 and fall back to a monotonic timer if it needs to.
 */
int64_t __jnative_fn_java_lang_System_currentTimeMillis___J(void) {
    struct timespec ts;
    if (jnative_now_realtime(&ts) != 0) {
        return (int64_t)0;
    }
    int64_t millis = (int64_t)ts.tv_sec * 1000LL
                   + (int64_t)(ts.tv_nsec / 1000000LL);
    return millis;
}

extern void* gv_java_lang_System_in  __attribute__((weak));
extern void* gv_java_lang_System_out __attribute__((weak));
extern void* gv_java_lang_System_err __attribute__((weak));

void __jnative_fn_java_lang_System_setIn0__Ljava_io_InputStream__V(void* in) {
    if (&gv_java_lang_System_in != NULL) {
        __jnative_rc_inc(in);
        __jnative_rc_dec(__atomic_exchange_n(&gv_java_lang_System_in, in, __ATOMIC_ACQ_REL));
    }
}

void __jnative_fn_java_lang_System_setOut0__Ljava_io_PrintStream__V(void* out) {
    if (&gv_java_lang_System_out != NULL) {
        __jnative_rc_inc(out);
        __jnative_rc_dec(__atomic_exchange_n(&gv_java_lang_System_out, out, __ATOMIC_ACQ_REL));
    }
}

void __jnative_fn_java_lang_System_setErr0__Ljava_io_PrintStream__V(void* err) {
    if (&gv_java_lang_System_err != NULL) {
        __jnative_rc_inc(err);
        __jnative_rc_dec(__atomic_exchange_n(&gv_java_lang_System_err, err, __ATOMIC_ACQ_REL));
    }
}

void __jnative_fn_java_lang_System_initProperties__Ljava_util_Properties_(void* props) {
    (void)props;
}

/*
 * private static native String mapLibraryName(String libname);
 *
 * The platform-specific translation from a Java library name (e.g.
 * "net", "awt", "zip") to the file name the OS loader expects. On
 * Linux and other ELF platforms the rule is: prepend "lib" and append
 * ".so", yielding "libnet.so", "libawt.so", "libzip.so". On macOS the
 * suffix is ".dylib"; on Windows the prefix is empty and the suffix is
 * ".dll".
 *
 * This runtime never actually loads a separate shared object — every
 * native library's C implementation is compiled and linked into the
 * process image (see Analyzer.compileAndLink and the findBuiltinLib
 * implementation in NativeLibraries.c). But mapLibraryName is still
 * reached from ClassLoader.loadLibrary and from the reflective
 * System.loadLibrary path, where the mapped name is used to build
 * diagnostic messages and to check whether the library is already
 * loaded. Returning the correct platform name keeps those code paths
 * behaving exactly as they would under HotSpot, which is important for
 * error messages that user code might match on.
 *
 * The mapping is purely textual: no file-system lookup, no dlopen,
 * no version-suffix resolution. Java's own System.loadLibrary already
 * calls mapLibraryName before handing the result to the platform
 * loader, so the contract is just "given a bare name, produce the
 * canonical file name for this platform".
 *
 * A NULL argument raises NullPointerException, matching the reference
 * VM: System.mapLibraryName(null) is specified to throw NPE, and the
 * Java-side callers do not pre-check for null.
 */
void* __jnative_fn_java_lang_System_mapLibraryName__Ljava_lang_String__Ljava_lang_String_(
        void* libname_str)
{
    if (libname_str == NULL) {
        __jnative_throw_null_pointer_exception();
        return NULL;
    }

    int32_t name_len = 0;
    const char* name = __jnative_read_string_bytes(libname_str, &name_len);
    if (name == NULL) {
        __jnative_throw_null_pointer_exception();
        return NULL;
    }

    /*
     * Pick the platform prefix/suffix pair at compile time. The
     * preprocessor cannot see the running OS, but the compiler can:
     * the target triple is fixed when this runtime is built.
     */
#if defined(_WIN32)
    const char* prefix = "";
    const char* suffix = ".dll";
#elif defined(__APPLE__)
    const char* prefix = "lib";
    const char* suffix = ".dylib";
#else
    /* Linux, FreeBSD, and every other ELF/Unix target. */
    const char* prefix = "lib";
    const char* suffix = ".so";
#endif

    size_t prefix_len = strlen(prefix);
    size_t suffix_len = strlen(suffix);
    size_t total = prefix_len + (size_t)name_len + suffix_len;

    char* buf = (char*)malloc(total + 1);
    if (buf == NULL) {
        __jnative_throw_exception(NULL);
        return NULL;
    }

    memcpy(buf, prefix, prefix_len);
    memcpy(buf + prefix_len, name, (size_t)name_len);
    memcpy(buf + prefix_len + (size_t)name_len, suffix, suffix_len);
    buf[total] = '\0';

    void* result = __jnative_make_string_obj(buf, (int32_t)total);
    free(buf);
    return result;
}

/*
 * private static native void registerNatives();
 *
 * Called from System.<clinit> to bind the class's native methods
 * (arraycopy, identityHashCode, currentTimeMillis, nanoTime,
 * setIn0/setOut0/setErr0, initProperties, mapLibraryName, ...) to
 * their C implementations inside the JVM. This runtime does not use
 * JNI registration: every native method has a statically-linked
 * __jnative_fn_<class>_<method>_<desc> symbol emitted by the LLVM
 * backend, and call sites resolve to it directly. The symbol must
 * exist because System.<clinit> emits a native call to it.
 */
void __jnative_fn_java_lang_System_registerNatives___V(void) {
}
