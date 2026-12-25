#define _GNU_SOURCE
#include "jnative_platform.h"
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <stdio.h>
#include "jnative_runtime.h"
#include "jnative_portability.h"

/* ==========================================================================
 *  From a vtable to its class
 *
 *  Built once, on first use, and never changed afterwards: neither the set of
 *  classes in reflect_all_classes[] nor their vtables change after the start of
 *  the program. Open addressing with linear probing; the pointer hash is a
 *  MurmurHash3 finalizer because vtables lie back to back.
 * ========================================================================== */

typedef struct {
    const void*             key;
    struct ReflectionClass* cls;
} PtrToClassEntry;

typedef struct {
    PtrToClassEntry* entries;
    size_t           capacity;   /* power of two; 0 => not built */
    size_t           size;
} PtrToClassMap;

static PtrToClassMap    vtable_to_class_map;
static jn_once_t        vtable_map_once = JN_ONCE_INIT;

static inline uintptr_t jnative_hash_pointer(const void* p) {
    uintptr_t h = (uintptr_t)p;
    h ^= h >> 33;
    h *= 0xff51afd7ed558ccdULL;
    h ^= h >> 33;
    h *= 0xc4ceb9fe1a85ec53ULL;
    h ^= h >> 33;
    return h;
}

static struct ReflectionClass* ptr_map_lookup(const PtrToClassMap* m,
                                              const void* key) {
    if (m->capacity == 0 || key == NULL) return NULL;
    size_t mask = m->capacity - 1;
    size_t idx = (size_t)(jnative_hash_pointer(key) & mask);
    for (;;) {
        const PtrToClassEntry* e = &m->entries[idx];
        if (e->key == NULL) return NULL;
        if (e->key == key) return e->cls;
        idx = (idx + 1) & mask;
    }
}

static void ptr_map_insert(PtrToClassMap* m, const void* key,
                           struct ReflectionClass* cls) {
    if (m->capacity == 0 || key == NULL) return;
    size_t mask = m->capacity - 1;
    size_t idx = (size_t)(jnative_hash_pointer(key) & mask);
    while (m->entries[idx].key != NULL) {
        if (m->entries[idx].key == key) {
            /* Already present. Keep the first entry -- in case two classes
             * ever share one vtable in the future (they do not in the image
             * emitted today, but guarding against it is cheaper than
             * debugging table corruption). */
            return;
        }
        idx = (idx + 1) & mask;
    }
    m->entries[idx].key = key;
    m->entries[idx].cls = cls;
    m->size++;
}

/*
 * Resolves the vtable of the class described by cls. Delegates to the
 * runtime's canonical __jnative_own_class_vtable(), which relies on the
 * generator-side invariant that __type_info_X[0] is X's own vtable.
 */
static void *get_class_vtable(struct ReflectionClass *cls) {
    if (cls == NULL || cls->cname == NULL) return NULL;
    return __jnative_own_class_vtable(cls->cname);
}

/*
 * The table is sized to the next power of two not less than twice the number of
 * classes, so the expected probe length is below 2. If its allocation fails,
 * capacity stays 0 and lookups walk the registry.
 */
static void build_vtable_map(void) {
    size_t class_count = 0;
    while (reflect_all_classes[class_count] != NULL) class_count++;
    if (class_count == 0) return;

    size_t capacity = 16;
    while (capacity < class_count * 2) capacity <<= 1;

    vtable_to_class_map.entries = (PtrToClassEntry*)calloc(
        capacity, sizeof(PtrToClassEntry));
    if (vtable_to_class_map.entries == NULL) return;
    vtable_to_class_map.capacity = capacity;

    for (size_t i = 0; i < class_count; i++) {
        struct ReflectionClass* cls = reflect_all_classes[i];
        void* vtable = get_class_vtable(cls);
        if (vtable != NULL) ptr_map_insert(&vtable_to_class_map, vtable, cls);
    }
}

/* The class whose instances have this vtable. __jnative_class_of asks once per class. */
void* __jnative_class_of_vtable(void *vtable) {
    if (vtable == NULL) return NULL;

    jn_once(&vtable_map_once, build_vtable_map);

    if (vtable_to_class_map.capacity > 0) {
        return ptr_map_lookup(&vtable_to_class_map, vtable);
    }

    /* Fallback under memory exhaustion: walk the registry, resolve each
     * class's vtable, and look for a match. Slow but correct. */
    struct ReflectionClass **pp = reflect_all_classes;
    while (pp != NULL && *pp != NULL) {
        struct ReflectionClass *cls = *pp++;
        void *cls_vtable = get_class_vtable(cls);
        if (cls_vtable == vtable) return cls;
    }
    return NULL;
}

/* Checks whether a class implements Cloneable. */
static int is_cloneable(struct ReflectionClass *cls) {
    if (!cls) return 0;
    struct ReflectionClass **iface = cls->interfaces;
    while (iface && *iface) {
        const char *name = (*iface)->cname;
        if (name && strcmp(name, "java/lang/Cloneable") == 0)
            return 1;
        iface++;
    }
    if (cls->superclass)
        return is_cloneable(cls->superclass);
    return 0;
}

/* ---- Object methods ---- */

// public final native Class<?> getClass();
void *__jnative_fn_java_lang_Object_getClass___Ljava_lang_Class_(void *obj) {
    if (!obj) {
        __jnative_throw_null_pointer_exception();
        return NULL;
    }
    void *cls = __jnative_class_of(obj);
    return cls;
}

// public native int hashCode();
int __jnative_fn_java_lang_Object_hashCode___I(void *obj) {
    if (!obj) return 0;
    uint64_t h = (uint64_t)(uintptr_t)obj >> 4;
    h = (h ^ (h >> 33)) * 0xff51afd7ed558ccdULL;
    h ^= h >> 33;
    return (int)h;
}

// protected native Object clone() throws CloneNotSupportedException;
void *__jnative_fn_java_lang_Object_clone___Ljava_lang_Object_(void *obj) {
    if (!obj) {
        __jnative_throw_null_pointer_exception();
        return NULL;
    }

    void *first_word = jn_obj_class(obj);
    struct ReflectionClass *cls = __jnative_class_of(obj);

    // An array names its class directly.
    if (cls != NULL && (void *)cls == first_word) {
        int32_t length    = *(int32_t *)((char *)obj + JAVA_ARR_LENGTH_OFFSET);
        int32_t elem_size = jnative_array_elem_size(obj);

        if (length < 0 || elem_size <= 0 || elem_size > 16) {
            __jnative_throw_clone_not_supported_exception();
            return NULL;
        }

        void *copy = jnative_array_alloc_with_class(cls, length, elem_size);
        if (!copy) {
            __jnative_throw_out_of_memory_error_ctx("Object.clone");
            return NULL;
        }
        memcpy((char *)copy + JAVA_ARR_HDR, (char *)obj + JAVA_ARR_HDR, (size_t)length * (size_t)elem_size);
        __jnative_rc_cloned(copy, obj);
        return copy;
    }

    static __thread struct ReflectionClass *known[64];
    size_t slot = ((uintptr_t)cls >> 4) & 63;
    if (cls == NULL || (known[slot] != cls && !is_cloneable(cls)) || cls->object_size <= 0) {
        __jnative_throw_clone_not_supported_exception();
        return NULL;
    }
    known[slot] = cls;

    size_t size = (size_t)cls->object_size;
    void *copy = __jnative_native_new(size, first_word);
    if (!copy) {
        __jnative_throw_out_of_memory_error_ctx("Object.clone");
        return NULL;
    }
    memcpy((char *)copy + OBJECT_HEADER_SIZE, (char *)obj + OBJECT_HEADER_SIZE, size - OBJECT_HEADER_SIZE);
    __jnative_rc_cloned(copy, obj);
    return copy;
}

void __jnative_fn_java_lang_Object_notify___V(void *obj) {
    __jnative_monitor_notify(obj, 0);
}

void __jnative_fn_java_lang_Object_notifyAll___V(void *obj) {
    __jnative_monitor_notify(obj, 1);
}

void __jnative_fn_java_lang_Object_wait0__J_V(void *obj, int64_t timeoutMillis) {
    __jnative_monitor_wait(obj, timeoutMillis);
}

/* ---- System.nanoTime() ---- */

int64_t __jnative_fn_java_lang_System_nanoTime___J(void) {
    struct timespec ts;
    jn_now_monotonic(&ts);
    return (int64_t)ts.tv_sec * 1000000000L + ts.tv_nsec;
}