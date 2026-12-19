/*
 * jnative_runtime.c — the C runtime that backs every native call
 * emitted by the LLVM backend.
 *
 * This revision fixes the two MinGW compile errors reported after the
 * previous build:
 *
 *   1. The _WIN32 branch used SYMBOL_INFO / PSYMBOL_INFO / SYMOPT_*
 *      directly, all of which are declared only in <dbghelp.h>, which
 *      MinGW does not ship. DbgHelp is loaded dynamically with
 *      LoadLibraryA + GetProcAddress, so the header is not actually
 *      required — but the binary layouts of the structs and the numeric
 *      values of the flags are. They are declared locally below as
 *      JNATIVE_SYMBOL_INFO and JNATIVE_SYMOPT_*, both byte-for-byte
 *      compatible with what the Microsoft SDK ships.
 *
 *   2. __declspec(allocate(".CRT$XCU")) is an MSVC extension. Clang
 *      targeting MinGW expands __declspec(x) to __attribute__((x)),
 *      which does not recognise "allocate", and the registration was
 *      ignored with a warning — meaning the runtime's startup
 *      initialiser never actually ran. The MSVC path is now guarded
 *      with #if defined(_MSC_VER), and MinGW / clang use
 *      __attribute__((constructor)) instead. Both mechanisms end up
 *      invoking __jnative_auto_init_win() before main().
 *
 * The rest of the file is unchanged.
 */

#define _GNU_SOURCE
#include "jnative_platform.h"
#include "jnative_portability.h"
#include <setjmp.h>
#include <stdarg.h>
#include <ctype.h>

#if defined(__linux__)
#  include <link.h>     /* dl_iterate_phdr, struct dl_phdr_info,
                          ElfW(Phdr), PT_LOAD, PF_W */
#  include <unistd.h>
#  include <sys/syscall.h>
#  include <linux/membarrier.h>
#endif

#include "jnative_runtime.h"
#define JN_LINE(T, name, ...) static union { T v; char pad[64]; } __attribute__((aligned(64))) name##_line = { __VA_ARGS__ }
#if defined(__GLIBC__)
#include <malloc.h>
#endif

/* ========================================================================
 *  POSIX process-image handle for symbol lookup.
 * ====================================================================== */
#ifndef _WIN32

void* jn_dlsym_default = NULL;

#endif /* !_WIN32 */

/* ========================================================================
 *  TLS access model.
 *
 *  Every _Thread_local in this file belongs to a symbol defined inside
 *  the main executable itself.  Initial-exec collapses every access to
 *  a single %fs:offset load/store.  There is no scenario in which this
 *  model is unsafe for the runtime: the .so-style dlopen of a library
 *  that itself uses initial-exec TLS against a symbol defined in the
 *  main binary is not a runtime use case, because jnative symbols are
 *  statically linked.
 * ====================================================================== */

/* ========================================================================
 *  Virtual dispatch
 * ====================================================================== */

void** __jnative_lookup_itable(JNativeIfaceMap* ifacemap, int32_t iface_id) {
    if (ifacemap == NULL) return NULL;
    int32_t n = ifacemap->count;
    JNativeIfaceMapEntry* e = ifacemap->entries;
    if (e == NULL) return NULL;
    // Generated interface maps are immutable and have image lifetime.
    typedef struct { JNativeIfaceMap* map; int32_t id; void** table; } Entry;
    static __thread Entry cache[128];
    Entry* slot = &cache[(((uintptr_t)ifacemap >> 4) ^ (uint32_t)iface_id) & 127];
    if (slot->map == ifacemap && slot->id == iface_id) return slot->table;
    for (int32_t i = 0; i < n; i++) {
        if (e[i].id == iface_id) {
            *slot = (Entry){ifacemap, iface_id, e[i].itable};
            return slot->table;
        }
    }
    return NULL;
}

static const char* __jnative_vtable_class_name(void* vtable) {
    if (vtable == NULL) return NULL;
    return ((JNativeVTable*)vtable)->name;
}

/* ========================================================================
 *  Class-name hash map
 * ====================================================================== */

typedef struct {
    const char*      name;
    ReflectionClass* cls;
} ClassNameEntry;

typedef struct {
    ClassNameEntry* entries;
    size_t          capacity;
} ClassNameMap;

static ClassNameMap    class_name_map      = { NULL, 0 };
static jn_once_t  class_name_map_once = JN_ONCE_INIT;

static ReflectionClass* jnative_byte_array_class = NULL;
static jn_once_t   jnative_byte_array_class_once = JN_ONCE_INIT;

static uint32_t hash_class_name(const char* s) {
    uint32_t h = 2166136261u;
    for (const char* p = s; *p; p++) {
        h ^= (unsigned char)*p;
        h *= 16777619u;
    }
    return h;
}

static void build_class_name_map(void) {

    size_t count = 0;
    while (reflect_all_classes[count] != NULL) count++;
    if (count == 0) return;

    size_t cap = 64;
    while (cap < count * 2) cap <<= 1;

    ClassNameEntry* entries =
        (ClassNameEntry*)calloc(cap, sizeof(ClassNameEntry));
    if (entries == NULL) return;

    size_t mask = cap - 1;
    for (size_t i = 0; i < count; i++) {
        ReflectionClass* cls = reflect_all_classes[i];
        if (cls == NULL || cls->cname == NULL) continue;

        uint32_t h = hash_class_name(cls->cname);
        size_t idx = (size_t)(h & mask);
        while (entries[idx].name != NULL) {
            if (strcmp(entries[idx].name, cls->cname) == 0) break;
            idx = (idx + 1) & mask;
        }
        if (entries[idx].name == NULL) {
            entries[idx].name = cls->cname;
            entries[idx].cls  = cls;
        }
    }

    class_name_map.entries  = entries;
    class_name_map.capacity = cap;
}

int __jnative_layout_cache[JN_FIELD_COUNT + 1];

static const char* const jn_layout_names[JN_FIELD_COUNT + 1][2] = {
#define JN_LAYOUT_NAME(sym, cls, field) { cls, field },
    JN_LAYOUT_FIELDS(JN_LAYOUT_NAME)
#undef JN_LAYOUT_NAME
    { NULL, NULL }
};

int __jnative_layout_offset(int id) {
    if (id < 0 || id >= JN_FIELD_COUNT) return -1;
    int off = __atomic_load_n(&__jnative_layout_cache[id], __ATOMIC_RELAXED);
    if (off != 0) return off;
    off = jnative_field_offset_in(jnative_class_by_name(jn_layout_names[id][0]), jn_layout_names[id][1]);
    if (off <= 0) off = -1;
    __atomic_store_n(&__jnative_layout_cache[id], off, __ATOMIC_RELAXED);
    return off;
}

ReflectionClass* jnative_class_by_name(const char* name) {
    if (name == NULL) return NULL;

    jn_once(&class_name_map_once, build_class_name_map);

    if (class_name_map.capacity == 0) {
        ReflectionClass** pp = reflect_all_classes;
        while (*pp != NULL) {
            if ((*pp)->cname != NULL && strcmp((*pp)->cname, name) == 0) {
                return *pp;
            }
            pp++;
        }
        return NULL;
    }

    size_t mask = class_name_map.capacity - 1;
    uint32_t h = hash_class_name(name);
    size_t idx = (size_t)(h & mask);
    while (class_name_map.entries[idx].name != NULL) {
        if (strcmp(class_name_map.entries[idx].name, name) == 0) {
            return class_name_map.entries[idx].cls;
        }
        idx = (idx + 1) & mask;
    }
    return NULL;
}

ReflectionClass* jnative_class_by_dotted_name(const char* name) {
    if (name == NULL) return NULL;
    ReflectionClass* cls = jnative_class_by_name(name);
    if (cls != NULL) return cls;

    char buf[512];
    size_t n = strlen(name);
    if (n >= sizeof(buf)) return NULL;
    memcpy(buf, name, n + 1);
    for (char* p = buf; *p; p++) {
        if (*p == '.') *p = '/';
    }
    return jnative_class_by_name(buf);
}

static void init_byte_array_class(void) {
    jnative_byte_array_class = jnative_class_by_name("[B");
}

ReflectionClass* jnative_get_byte_array_class(void) {
    jn_once(&jnative_byte_array_class_once, init_byte_array_class);
    return jnative_byte_array_class;
}

/* ========================================================================
 *  Safe deallocation and cycle-safe destruction.
 * ====================================================================== */

static uintptr_t     jnative_static_low  = 0;
static uintptr_t     jnative_static_high = 0;

#if defined(__linux__)
static int jnative_collect_main_segments(struct dl_phdr_info* info,
                                         size_t size, void* data) {
    (void)size;
    (void)data;
    if (info->dlpi_name != NULL && info->dlpi_name[0] != '\0') return 0;
    for (int i = 0; i < info->dlpi_phnum; i++) {
        const ElfW(Phdr)* ph = &info->dlpi_phdr[i];
        if (ph->p_type != PT_LOAD) continue;
        uintptr_t lo = (uintptr_t)info->dlpi_addr + (uintptr_t)ph->p_vaddr;
        uintptr_t hi = lo + (uintptr_t)ph->p_memsz;
        if (jnative_static_low  == 0 || lo < jnative_static_low)  jnative_static_low  = lo;
        if (jnative_static_high == 0 || hi > jnative_static_high) jnative_static_high = hi;
    }
    return 0;
}
#endif

static void jnative_build_static_range(void) {
#if defined(_WIN32)
    HMODULE self = GetModuleHandleA(NULL);
    if (self == NULL) return;
    PIMAGE_DOS_HEADER dos = (PIMAGE_DOS_HEADER)self;
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) return;
    PIMAGE_NT_HEADERS nt = (PIMAGE_NT_HEADERS)((char*)self + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE) return;
    jnative_static_low  = (uintptr_t)self;
    jnative_static_high = (uintptr_t)self + nt->OptionalHeader.SizeOfImage;
#elif defined(__linux__)
    dl_iterate_phdr(jnative_collect_main_segments, NULL);
    {
        extern char __data_start[] __attribute__((weak));
        extern char _end[]        __attribute__((weak));
        if (__data_start != NULL && _end != NULL) {
            uintptr_t lo = (uintptr_t)__data_start;
            uintptr_t hi = (uintptr_t)_end;
            if (lo != 0 && hi > lo) {
                if (jnative_static_low  == 0 || lo < jnative_static_low)  jnative_static_low  = lo;
                if (jnative_static_high == 0 || hi > jnative_static_high) jnative_static_high = hi;
            }
        }
    }
#endif
}

typedef struct {
    void* slot;
    void* target;
} JNativeRefFixup;

static void jnative_apply_ref_fixups(void) {
#if defined(_WIN64) && defined(__x86_64__)
    const uint64_t* rvas = (const uint64_t*)jn_dlsym_default("__jnative_ref_rvas");
    if (rvas != NULL) {
        extern const unsigned char jn_image_base __asm__("__ImageBase");
        uintptr_t base = (uintptr_t)&jn_image_base;
        const uint32_t* pair = (const uint32_t*)(rvas + 1);
        for (uint64_t i = 0; i < *rvas; ++i, pair += 2)
            jn_ref_put((void*)(base + pair[0]), (void*)(base + pair[1]));
        return;
    }
#endif
    const JNativeRefFixup* fixups = (const JNativeRefFixup*)jn_dlsym_default("__jnative_ref_fixups");
    const int64_t* count = (const int64_t*)jn_dlsym_default("__jnative_ref_fixups_count");
    if (fixups == NULL || count == NULL) return;
    for (int64_t i = 0; i < *count; i++) jn_ref_put(fixups[i].slot, fixups[i].target);
}

volatile int gv_jnative_in_shutdown = 0;

int __jnative_is_shutdown(void) {
    return __atomic_load_n(&gv_jnative_in_shutdown, __ATOMIC_RELAXED);
}

void __jnative_begin_shutdown(void) {
    __atomic_store_n(&gv_jnative_in_shutdown, 1, __ATOMIC_RELEASE);
}

/* --- Freed-address set (permanent for the process lifetime) ------------- */

typedef struct {
    uintptr_t* slots;
    size_t     capacity;
    size_t     size;
} JNativeFreedSet;

#define JNATIVE_FREED_INITIAL_CAPACITY ((size_t)1 << 12)

static JNativeFreedSet jnative_freed_set  = { NULL, 0, 0 };
static jn_mutex_t jnative_freed_lock = JN_MUTEX_INITIALIZER;

static inline __attribute__((always_inline)) uintptr_t jnative_mix(uintptr_t p) {
    p ^= p >> 33;
    p *= 0xff51afd7ed558ccdULL;
    p ^= p >> 33;
    p *= 0xc4ceb9fe1a85ec53ULL;
    p ^= p >> 33;
    return p;
}

static int jnative_freed_grow_locked(void) {
    size_t new_cap = (jnative_freed_set.capacity == 0)
        ? JNATIVE_FREED_INITIAL_CAPACITY
        : jnative_freed_set.capacity * 2;
    uintptr_t* new_slots = (uintptr_t*)calloc(new_cap, sizeof(uintptr_t));
    if (new_slots == NULL) return 0;
    if (jnative_freed_set.slots != NULL) {
        for (size_t i = 0; i < jnative_freed_set.capacity; i++) {
            uintptr_t v = jnative_freed_set.slots[i];
            if (v == 0) continue;
            size_t j = (size_t)(jnative_mix(v) & (new_cap - 1));
            while (new_slots[j] != 0) j = (j + 1) & (new_cap - 1);
            new_slots[j] = v;
        }
        free(jnative_freed_set.slots);
    }
    jnative_freed_set.slots    = new_slots;
    jnative_freed_set.capacity = new_cap;
    return 1;
}

static int jnative_freed_insert(uintptr_t p) {
    if (p == 0) return 0;
    jn_mutex_lock(&jnative_freed_lock);
    if (jnative_freed_set.capacity == 0) {
        if (!jnative_freed_grow_locked()) {
            jn_mutex_unlock(&jnative_freed_lock);
            return 1;
        }
    }
    if (jnative_freed_set.size * 2 >= jnative_freed_set.capacity) {
        (void)jnative_freed_grow_locked();
    }
    size_t idx = (size_t)(jnative_mix(p) & (jnative_freed_set.capacity - 1));
    while (jnative_freed_set.slots[idx] != 0) {
        if (jnative_freed_set.slots[idx] == p) {
            jn_mutex_unlock(&jnative_freed_lock);
            return 0;
        }
        idx = (idx + 1) & (jnative_freed_set.capacity - 1);
    }
    jnative_freed_set.slots[idx] = p;
    jnative_freed_set.size++;
    jn_mutex_unlock(&jnative_freed_lock);
    return 1;
}

static int jnative_freed_contains(uintptr_t p) {
    if (p == 0) return 0;
    jn_mutex_lock(&jnative_freed_lock);
    if (jnative_freed_set.capacity == 0) {
        jn_mutex_unlock(&jnative_freed_lock);
        return 0;
    }
    size_t idx = (size_t)(jnative_mix(p) & (jnative_freed_set.capacity - 1));
    while (jnative_freed_set.slots[idx] != 0) {
        if (jnative_freed_set.slots[idx] == p) {
            jn_mutex_unlock(&jnative_freed_lock);
            return 1;
        }
        idx = (idx + 1) & (jnative_freed_set.capacity - 1);
    }
    jn_mutex_unlock(&jnative_freed_lock);
    return 0;
}

/* --- Thread-local claim stack ------------------------------------------- */

typedef struct {
    uintptr_t* slots;
    size_t     depth;
    size_t     capacity;
} JNativeClaimStack;

static JN_TLS JNativeClaimStack jnative_claim_stack = { NULL, 0, 0 };

static int jnative_claim_push(uintptr_t p) {
    if (jnative_claim_stack.depth == jnative_claim_stack.capacity) {
        size_t new_cap = (jnative_claim_stack.capacity == 0)
            ? 64
            : jnative_claim_stack.capacity * 2;
        uintptr_t* grown = (uintptr_t*)realloc(
            jnative_claim_stack.slots, new_cap * sizeof(uintptr_t));
        if (grown == NULL) return 0;
        jnative_claim_stack.slots    = grown;
        jnative_claim_stack.capacity = new_cap;
    }
    jnative_claim_stack.slots[jnative_claim_stack.depth++] = p;
    return 1;
}

static int jnative_claim_contains(uintptr_t p) {
    for (size_t i = 0; i < jnative_claim_stack.depth; i++) {
        if (jnative_claim_stack.slots[i] == p) return 1;
    }
    return 0;
}

static void jnative_claim_remove(uintptr_t p) {
    for (size_t i = jnative_claim_stack.depth; i > 0; i--) {
        if (jnative_claim_stack.slots[i - 1] == p) {
            jnative_claim_stack.slots[i - 1] =
                jnative_claim_stack.slots[jnative_claim_stack.depth - 1];
            jnative_claim_stack.depth--;
            return;
        }
    }
}

/* --- Public destructor entry / unclaim ---------------------------------- */

int __jnative_dtor_enter(void* this_obj) {
    if (this_obj == NULL) return 0;
    if (!gv_jnative_in_shutdown) return 1;
    uintptr_t p = (uintptr_t)this_obj;
    if (jnative_freed_contains(p))     return 0;
    if (jnative_claim_contains(p))     return 0;
    if (!jnative_claim_push(p))        return 1;
    return 1;
}

void __jnative_dtor_unclaim(void* this_obj) {
    if (this_obj == NULL) return;
    if (!gv_jnative_in_shutdown) return;
    jnative_claim_remove((uintptr_t)this_obj);
}

/* --- Public deallocation entry point ------------------------------------ */

static uint32_t* jn_rc_word_locked(void* p);
static int jn_rc_managed_array(void* p);
static void jn_rc_array_unregister(void* p);
static void jn_ref_acquire_at(void* self, void* slot, void* v);
static void jn_ref_release_at(void* self, void* slot, void* v);
static void jn_rc_static_drop(void* p);
static void jn_ref_acquire(void* self, void* v);
static void jn_ref_release(void* self, void* v);

#if defined(__SANITIZE_ADDRESS__)
#define JN_ASAN 1
#elif defined(__has_feature)
#if __has_feature(address_sanitizer)
#define JN_ASAN 1
#endif
#endif
#ifndef JN_ASAN
#define JN_ASAN 0
#endif

#if JN_ASAN
#include <sanitizer/asan_interface.h>
#define JN_POISON(p, n)   __asan_poison_memory_region((p), (n))
#define JN_UNPOISON(p, n) __asan_unpoison_memory_region((p), (n))
#else
#define JN_POISON(p, n)   ((void)0)
#define JN_UNPOISON(p, n) ((void)0)
#endif

#define JN_HEAP_LIMIT       ((uintptr_t)JN_HEAP_LIMIT_GB << 30)
#define JN_HEAP_START       ((uintptr_t)JN_HEAP_START_GB << 30)
#define JN_HEAP_CHUNK       ((uintptr_t)1 << 20)
#ifdef _WIN32
#define JN_HEAP_COMMIT      ((uintptr_t)4 << 20)
#else
#define JN_HEAP_COMMIT      ((uintptr_t)64 << 20)
#endif
#define JN_HEAP_PAGE        ((uintptr_t)4096)
#define JN_OBJ_SMALL        16
#define JN_OBJ_MEDIUM       24
#define JN_OBJ_CLASSES      (JN_OBJ_SMALL + JN_OBJ_MEDIUM)
#define JN_OBJ_MAX          16384
#define JN_OBJ_REFILL_BYTES ((size_t)64 << 10)
#define JN_OBJ_FREE_BATCH   1024
#define JN_LARGE_HDR        16
#define JN_LARGE_MAGIC      0x4a4e4c4152474521ULL
#define JN_CHUNK_LARGE      0xFF
#define JN_CHUNK_ARENA      0xFE
#define JN_ASAN_QUARANTINE  ((size_t)1 << 16)
#define JN_LARGE_DISCARD    ((size_t)256 << 10)

static const uint32_t jn_obj_medium_sizes[JN_OBJ_MEDIUM] = {
    320, 384, 448, 512, 640, 768, 896, 1024, 1280, 1536, 1792, 2048,
    2560, 3072, 3584, 4096, 5120, 6144, 7168, 8192, 10240, 12288, 14336, 16384
};

static inline uint32_t jn_obj_class_size(unsigned c) {
    return c < JN_OBJ_SMALL ? (uint32_t)(c + 1) * 16u : jn_obj_medium_sizes[c - JN_OBJ_SMALL];
}

static inline unsigned jn_obj_class_of(size_t size) {
    if (size <= 256) return (unsigned)((size - 1) >> 4);
    // Four equal bins per octave above 256 bytes. Subtract one so an
    // exact boundary remains in the lower bin.
    unsigned x = (unsigned)size - 1;
    unsigned octave = 31u - (unsigned)__builtin_clz(x) - 8u;
    return JN_OBJ_SMALL + 4u * octave + ((x >> (octave + 6u)) & 3u);
}

typedef struct JnObjFree {
    struct JnObjFree* next;
} JnObjFree;

#define JN_OBJ_BLOCK_SHIFT 16
#define JN_OBJ_BLOCK       ((uintptr_t)1 << JN_OBJ_BLOCK_SHIFT)
#define JN_OBJ_BUCKETS     8

typedef struct {
    JnObjFree* head;
    JnObjFree* tail;
    uint32_t   n;
    uint32_t   prev;
    uint32_t   next;
    uint8_t    bucket;
} JnObjBlock;

typedef struct {
    uintptr_t   cur;
    uintptr_t   end;
    uint32_t    buckets[JN_OBJ_BUCKETS];
    jn_mutex_t  lock;
} __attribute__((aligned(64))) JnObjClass;

typedef struct {
    uintptr_t start;
    size_t    pages;
    size_t    dirty;
} JnLargeRun;

static uintptr_t   jn_obj_lo;
static uintptr_t   jn_obj_hi;
static int         jn_obj_state;
static jn_mutex_t  jn_obj_init_lock = JN_MUTEX_INITIALIZER;
static jn_mutex_t  jn_heap_lock = JN_MUTEX_INITIALIZER;
static uintptr_t   jn_heap_bump;
static uintptr_t   jn_heap_committed;
static uintptr_t   jn_large_lo;
static uint8_t*    jn_chunk_cls;
static JnLargeRun* jn_large_runs;
static size_t      jn_large_runs_n;
static size_t      jn_large_runs_cap;
static JnObjClass  jn_obj_cls[JN_OBJ_CLASSES];
static JnObjBlock* jn_obj_blocks;
static __thread JnObjFree* jn_obj_local[JN_OBJ_CLASSES];
static __thread size_t     jn_obj_local_n[JN_OBJ_CLASSES];
static __thread uintptr_t jn_fresh_next[JN_OBJ_CLASSES], jn_fresh_end[JN_OBJ_CLASSES];
// Start cold classes at one page. Grow on depletion and shrink on overflow.
static __thread uint32_t jn_refill_bytes[JN_OBJ_CLASSES];
static __thread uint32_t jn_obj_free_limit[JN_OBJ_CLASSES];
#if JN_ASAN
static __thread void**     jn_asan_ring;
static __thread size_t     jn_asan_pos;
#endif

#define JN_SITE_DEPTH 6
#define JN_SITE_CAP   ((size_t)1 << 20)

typedef struct {
    uint64_t born, live, peak, inc, dec, arb, edge_add, edge_remove, bins[48];
    uint64_t reported;
} JnLife;

typedef struct {
    uint64_t  key;
    uintptr_t pc[JN_SITE_DEPTH];
    JnLife* life;
} JnSite;

static int       jn_sites_on;
static uint32_t* jn_site_of;
static JnSite*   jn_sites;
// One timestamp per aligned allocation base. Allocate pages only for
// touched heap regions and reuse them across object generations.
#define JN_BIRTH_PAGE 8192
static uint64_t** jn_birth;
static uint64_t jn_life_dropped;

static void jn_life_begin(size_t cell, uint32_t site) {
    if (!site) goto drop;
    uint64_t** slot = &jn_birth[cell / JN_BIRTH_PAGE];
    uint64_t* page = __atomic_load_n(slot, __ATOMIC_ACQUIRE);
    if (!page) {
        uint64_t* fresh = calloc(JN_BIRTH_PAGE, sizeof(*fresh));
        if (!fresh) goto drop;
        if (__atomic_compare_exchange_n(slot, &page, fresh, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) page = fresh;
        else free(fresh);
    }
    JnLife** entry = &jn_sites[site - 1].life;
    JnLife* life = __atomic_load_n(entry, __ATOMIC_ACQUIRE);
    if (!life) {
        JnLife* fresh = calloc(1, sizeof(*fresh));
        if (!fresh) goto drop;
        if (__atomic_compare_exchange_n(entry, &life, fresh, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) life = fresh;
        else free(fresh);
    }
    page[cell % JN_BIRTH_PAGE] = jn_clock_monotonic_ns();
    uint64_t n = __atomic_add_fetch(&life->live, 1, __ATOMIC_RELAXED);
    uint64_t peak = __atomic_load_n(&life->peak, __ATOMIC_RELAXED);
    while (peak < n && !__atomic_compare_exchange_n(&life->peak, &peak, n, 1, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {}
    __atomic_add_fetch(&life->born, 1, __ATOMIC_RELAXED);
    return;
drop:
    __atomic_add_fetch(&jn_life_dropped, 1, __ATOMIC_RELAXED);
}

static void jn_life_end(void* base) {
    size_t cell = ((uintptr_t)base - jn_obj_lo) >> 4;
    uint32_t site = __atomic_load_n(&jn_site_of[cell], __ATOMIC_RELAXED);
    if (!site) return;
    uint64_t* page = __atomic_load_n(&jn_birth[cell / JN_BIRTH_PAGE], __ATOMIC_ACQUIRE);
    if (!page || !page[cell % JN_BIRTH_PAGE]) return;
    uint64_t ns = jn_clock_monotonic_ns() - page[cell % JN_BIRTH_PAGE];
    page[cell % JN_BIRTH_PAGE] = 0;
    JnLife* life = __atomic_load_n(&jn_sites[site - 1].life, __ATOMIC_ACQUIRE);
    unsigned bin = ns ? 64 - __builtin_clzll(ns) : 0;
    __atomic_add_fetch(&life->bins[bin < 48 ? bin : 47], 1, __ATOMIC_RELAXED);
    __atomic_sub_fetch(&life->live, 1, __ATOMIC_RELAXED);
}

static void jn_sites_start(void) {
    int lifetime = getenv("JN_RC_LIFETIME") != NULL && getenv("JN_RC_STATS") != NULL;
    if (!lifetime && getenv("JN_RC_SITES") == NULL) return;
    size_t bytes = (size_t)((jn_obj_hi - jn_obj_lo) >> 4) * sizeof(uint32_t);
    void* table = jn_vm_reserve(bytes);
    jn_sites = (JnSite*)calloc(JN_SITE_CAP, sizeof(JnSite));
    if (table == NULL || jn_sites == NULL || !jn_vm_commit(table, bytes)) return;
    jn_site_of = (uint32_t*)table;
    if (lifetime) {
        size_t cells = bytes / sizeof(uint32_t);
        jn_birth = calloc((cells + JN_BIRTH_PAGE - 1) / JN_BIRTH_PAGE, sizeof(*jn_birth));
        if (!jn_birth) fprintf(stderr, "jnative: lifetime profiling unavailable\n");
    }
    jn_sites_on = 1;
    fprintf(stderr, "jnative: JN_RC_SITES on\n");
}

static uint32_t jn_site_intern(const uintptr_t* pc) {
    uint64_t h = 0x9e3779b97f4a7c15ULL;
    for (int i = 0; i < JN_SITE_DEPTH; i++) h = (h ^ (uint64_t)pc[i]) * 0xff51afd7ed558ccdULL;
    h |= 1;
    size_t i = (size_t)(h >> 32) & (JN_SITE_CAP - 1);
    for (size_t n = 0; n < JN_SITE_CAP; n++, i = (i + 1) & (JN_SITE_CAP - 1)) {
        uint64_t k = __atomic_load_n(&jn_sites[i].key, __ATOMIC_ACQUIRE);
        if (k == 0) {
            uint64_t expected = 0;
            if (__atomic_compare_exchange_n(&jn_sites[i].key, &expected, 2, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
                memcpy(jn_sites[i].pc, pc, sizeof(jn_sites[i].pc));
                __atomic_store_n(&jn_sites[i].key, h, __ATOMIC_RELEASE);
                return (uint32_t)i + 1;
            }
            k = expected;
        }
        while (k == 2) k = __atomic_load_n(&jn_sites[i].key, __ATOMIC_ACQUIRE);
        if (k == h && !memcmp(jn_sites[i].pc, pc, sizeof(jn_sites[i].pc))) return (uint32_t)i + 1;
    }
    return 0;
}

__attribute__((noinline)) static void jn_site_note(void* p) {
    uintptr_t pc[JN_SITE_DEPTH] = {0};
    uintptr_t* fp = (uintptr_t*)__builtin_frame_address(0);
    for (int i = 0; i < JN_SITE_DEPTH; i++) {
        pc[i] = fp[1];
        uintptr_t* next = (uintptr_t*)fp[0];
        if (next <= fp || (uintptr_t)next - (uintptr_t)fp > ((uintptr_t)1 << 20) || ((uintptr_t)next & 7)) break;
        fp = next;
    }
    size_t cell = ((uintptr_t)p - jn_obj_lo) >> 4;
    uint32_t site = jn_site_intern(pc);
    __atomic_store_n(&jn_site_of[cell], site, __ATOMIC_RELEASE);
    if (jn_birth) jn_life_begin(cell, site);
}

static void jn_pages_start(void);

static int jn_obj_ready_slow(void);

static inline int jn_obj_ready(void) {
    int st = __atomic_load_n(&jn_obj_state, __ATOMIC_ACQUIRE);
    if (__builtin_expect(st == 1, 1)) return 1;
    return st == 0 ? jn_obj_ready_slow() : 0;
}

static __attribute__((noinline, cold)) int jn_obj_ready_slow(void) {
    int st = __atomic_load_n(&jn_obj_state, __ATOMIC_ACQUIRE);
    if (st != 0) return st == 1;
    jn_mutex_lock(&jn_obj_init_lock);
    st = jn_obj_state;
    if (st == 0) {
        st = 2;
        uintptr_t image = (uintptr_t)&jn_obj_init_lock;
        uintptr_t start = JN_HEAP_START;
        if (image < JN_HEAP_LIMIT && image + ((uintptr_t)1 << 30) > start) {
            start = (image + ((uintptr_t)2 << 30)) & ~(((uintptr_t)1 << 30) - 1);
        }
        for (; start + ((uintptr_t)8 << 30) <= JN_HEAP_LIMIT; start += (uintptr_t)1 << 30) {
            size_t size = (size_t)(JN_HEAP_LIMIT - start);
            if (jn_vm_reserve_at((void*)start, size) == NULL) continue;
            size_t chunks = size / JN_HEAP_CHUNK;
            jn_chunk_cls = (uint8_t*)calloc(chunks, 1);
            if (jn_chunk_cls == NULL) break;
            size_t block_bytes = (size_t)(size >> JN_OBJ_BLOCK_SHIFT) * sizeof(JnObjBlock);
            jn_obj_blocks = (JnObjBlock*)jn_vm_reserve(block_bytes);
            if (jn_obj_blocks == NULL) break;
#ifndef _WIN32
            if (!jn_vm_commit(jn_obj_blocks, block_bytes)) break;
#endif
            jn_obj_lo = start;
            jn_obj_hi = start + size;
            jn_heap_bump = start;
            jn_heap_committed = start;
            jn_large_lo = jn_obj_hi;
            for (int c = 0; c < JN_OBJ_CLASSES; c++) {
                jn_mutex_t init = JN_MUTEX_INITIALIZER;
                jn_obj_cls[c].lock = init;
            }
            st = 1;
            jn_sites_start();
            jn_pages_start();
            break;
        }
        if (st != 1) fprintf(stderr, "jnative: could not reserve the Java heap below %d GB; objects fall back to malloc\n", JN_HEAP_LIMIT_GB);
        __atomic_store_n(&jn_obj_state, st, __ATOMIC_RELEASE);
    }
    jn_mutex_unlock(&jn_obj_init_lock);
    return st == 1;
}

static int jn_extend_heap_tables(size_t offset, size_t bytes);

static uintptr_t jn_heap_chunk_locked(void) {
    if (jn_heap_bump + JN_HEAP_CHUNK > jn_large_lo) return 0;
    while (jn_heap_bump + JN_HEAP_CHUNK > jn_heap_committed) {
        uintptr_t step = JN_HEAP_COMMIT;
        if (jn_heap_committed + step > jn_large_lo) step = jn_large_lo - jn_heap_committed;
        if (step == 0 || !jn_extend_heap_tables(jn_heap_committed - jn_obj_lo, step)
            || !jn_vm_commit((void*)jn_heap_committed, (size_t)step)) return 0;
        jn_heap_committed += step;
    }
    uintptr_t c = jn_heap_bump;
    __atomic_store_n(&jn_heap_bump, c + JN_HEAP_CHUNK, __ATOMIC_RELEASE);
    return c;
}

#define JN_OBJ_FREE_TAG 0x4a4e465245454c4cULL

static inline void jn_obj_tag_free(void* p, size_t sz) {
    if (sz >= 2 * sizeof(JnObjFree)) ((uint64_t*)p)[1] = JN_OBJ_FREE_TAG;
}

#define JN_PAGE_NORMAL   0
#define JN_PAGE_BUSY     1
#define JN_PAGE_GONE     2
#define JN_IDLE_UNTOUCHED 2
#define JN_PAGE_LOCKS    256
#define JN_PAGE_SWEEP_MS 1000

// Slab links are null or 16-byte aligned pointers within the Java heap.
// Keep the full encoding if a custom heap layout exceeds 64 GiB.
#if JN_HEAP_LIMIT_GB <= 64
typedef uint32_t JnSavedLink;
#else
typedef uintptr_t JnSavedLink;
#endif
typedef struct {
    uint32_t n;
    uint64_t tags[4];
    JnSavedLink next[];
} JnPageSaved;

static int           jn_pages_on;
static uint16_t*     jn_page_live;
static uint8_t*      jn_page_state;
static uint8_t*      jn_page_idle;
static JnPageSaved** jn_page_saved;
static jn_mutex_t    jn_page_locks[JN_PAGE_LOCKS];

// Commit tracking arrays before publishing the new bump to the sweeper.
// Windows charges committed pages even when they have never been touched.
static int jn_extend_tables(uint16_t* live, uint8_t* state, uint8_t* idle,
                            void* saved, size_t offset, size_t bytes) {
#ifdef _WIN32
    size_t i = offset / JN_HEAP_PAGE, n = bytes / JN_HEAP_PAGE;
    return jn_vm_commit(live + i, n * sizeof(*live))
        && jn_vm_commit(state + i, n)
        && jn_vm_commit(idle + i, n)
        && jn_vm_commit((char*)saved + i * sizeof(void*), n * sizeof(void*));
#else
    return 1;
#endif
}

static int jn_extend_heap_tables(size_t offset, size_t bytes) {
#ifdef _WIN32
    // The heap lock serializes growth. Commit descriptors before exposing
    // their chunks, even when the optional page sweeper is disabled.
    if (!jn_vm_commit(jn_obj_blocks + (offset >> JN_OBJ_BLOCK_SHIFT),
                      (bytes >> JN_OBJ_BLOCK_SHIFT) * sizeof(JnObjBlock))) return 0;
#endif
    if (!jn_pages_on) return 1;
    if (!jn_extend_tables(jn_page_live, jn_page_state, jn_page_idle,
                          jn_page_saved, offset, bytes)) return 0;
    // The first claim clears this marker before writing any free-list link.
    // Sweeping a fresh chunk must not fault in every page just to save zeros.
    memset(jn_page_idle + offset / JN_HEAP_PAGE, JN_IDLE_UNTOUCHED, bytes / JN_HEAP_PAGE);
    return 1;
}

// Only discard full pages whose free-list links have been saved and whose
// state is BUSY. A claim waits until GONE before accessing the backing page.
static void jn_release_idle_pages(void* base, size_t bytes) {
#ifdef _WIN32
    if (VirtualFree(base, bytes, MEM_DECOMMIT)) return;
#endif
    jn_vm_discard(base, bytes);
}

static void jn_restore_idle_page(void* base) {
#ifdef _WIN32
    // MEM_COMMIT also succeeds if the discard fell back to MEM_RESET.
    if (!jn_vm_commit(base, JN_HEAP_PAGE)) {
        fprintf(stderr, "jnative: cannot recommit heap page %p (Windows error %lu)\n",
                base, (unsigned long)GetLastError());
        abort();
    }
#else
    (void)base;
#endif
}

static size_t jn_page_cells(size_t pg, uintptr_t* first, size_t* size) {
    uintptr_t page = jn_obj_lo + (uintptr_t)pg * JN_HEAP_PAGE;
    uintptr_t chunk = page & ~(JN_HEAP_CHUNK - 1);
    uint8_t cls = __atomic_load_n(&jn_chunk_cls[(chunk - jn_obj_lo) / JN_HEAP_CHUNK], __ATOMIC_ACQUIRE);
    *size = 0;
    if (cls == 0 || cls == JN_CHUNK_ARENA || cls == JN_CHUNK_LARGE) return 0;
    size_t sz = jn_obj_class_size((unsigned)cls - 1);
    uintptr_t cell = chunk + ((page - chunk + sz - 1) / sz) * sz;
    size_t n = 0;
    for (uintptr_t c = cell; c < page + JN_HEAP_PAGE && c + sz <= chunk + JN_HEAP_CHUNK; c += sz) n++;
    *first = cell;
    *size = sz;
    return n;
}

static void jn_page_restore(size_t pg) {
    for (;;) {
        uint8_t st = __atomic_load_n(&jn_page_state[pg], __ATOMIC_SEQ_CST);
        if (st == JN_PAGE_NORMAL) return;
        if (st == JN_PAGE_BUSY) {
            jn_yield();
            continue;
        }
        jn_mutex_t* m = &jn_page_locks[pg & (JN_PAGE_LOCKS - 1)];
        jn_mutex_lock(m);
        if (__atomic_load_n(&jn_page_state[pg], __ATOMIC_ACQUIRE) == JN_PAGE_GONE) {
            jn_restore_idle_page((void*)(jn_obj_lo + pg * JN_HEAP_PAGE));
            JnPageSaved* saved = jn_page_saved[pg];
            if (saved != NULL) {
                uintptr_t cell;
                size_t sz;
                jn_page_cells(pg, &cell, &sz);
                for (uint32_t i = 0; i < saved->n; i++, cell += sz) {
                    ((uint64_t*)cell)[1] = (saved->tags[i >> 6] >> (i & 63)) & 1 ? JN_OBJ_FREE_TAG : 0;
                    ((JnObjFree*)cell)->next = (JnObjFree*)((uintptr_t)saved->next[i] << 4);
                }
                jn_page_saved[pg] = NULL;
                free(saved);
            }
            __atomic_store_n(&jn_page_state[pg], JN_PAGE_NORMAL, __ATOMIC_SEQ_CST);
        }
        jn_mutex_unlock(m);
        return;
    }
}

static inline void jn_page_claim(uintptr_t a, size_t sz) {
    if (!jn_pages_on) return;
    size_t first = (a - jn_obj_lo) / JN_HEAP_PAGE;
    size_t last = (a + sz - 1 - jn_obj_lo) / JN_HEAP_PAGE;
    for (size_t pg = first; pg <= last; pg++) {
        __atomic_add_fetch(&jn_page_live[pg], 1, __ATOMIC_SEQ_CST);
        if (__atomic_load_n(&jn_page_state[pg], __ATOMIC_SEQ_CST) != JN_PAGE_NORMAL) jn_page_restore(pg);
        if (__atomic_load_n(&jn_page_idle[pg], __ATOMIC_RELAXED)) __atomic_store_n(&jn_page_idle[pg], 0, __ATOMIC_RELAXED);
    }
}

static void jn_page_add(size_t pg, uint32_t k) {
    __atomic_add_fetch(&jn_page_live[pg], (uint16_t)k, __ATOMIC_SEQ_CST);
    if (__atomic_load_n(&jn_page_state[pg], __ATOMIC_SEQ_CST) != JN_PAGE_NORMAL) jn_page_restore(pg);
    if (__atomic_load_n(&jn_page_idle[pg], __ATOMIC_RELAXED)) __atomic_store_n(&jn_page_idle[pg], 0, __ATOMIC_RELAXED);
}

static void jn_page_claim_run(uintptr_t a, size_t n, size_t sz) {
    if (!jn_pages_on) return;
    size_t cur = SIZE_MAX;
    uint32_t k = 0;
    for (size_t i = 0; i < n; i++, a += sz) {
        size_t first = (a - jn_obj_lo) / JN_HEAP_PAGE;
        size_t last = (a + sz - 1 - jn_obj_lo) / JN_HEAP_PAGE;
        for (size_t pg = first; pg <= last; pg++) {
            if (pg != cur) {
                if (k) jn_page_add(cur, k);
                cur = pg;
                k = 0;
            }
            k++;
        }
    }
    if (k) jn_page_add(cur, k);
}

static inline void jn_page_unclaim(uintptr_t a, size_t sz) {
    if (!jn_pages_on) return;
    size_t first = (a - jn_obj_lo) / JN_HEAP_PAGE;
    size_t last = (a + sz - 1 - jn_obj_lo) / JN_HEAP_PAGE;
    for (size_t pg = first; pg <= last; pg++) __atomic_sub_fetch(&jn_page_live[pg], 1, __ATOMIC_SEQ_CST);
}

static int jn_page_take(size_t pg) {
    uintptr_t cell;
    size_t sz;
    size_t n = jn_page_cells(pg, &cell, &sz);
    if (sz == 0) return 0;
    JnPageSaved* saved = NULL;
    if (n > 0 && __atomic_load_n(&jn_page_idle[pg], __ATOMIC_RELAXED) != JN_IDLE_UNTOUCHED) {
        saved = (JnPageSaved*)calloc(1, sizeof(JnPageSaved) + n * sizeof(JnSavedLink));
        if (saved == NULL) return 0;
        saved->n = (uint32_t)n;
    }
    jn_mutex_t* m = &jn_page_locks[pg & (JN_PAGE_LOCKS - 1)];
    jn_mutex_lock(m);
    if (__atomic_load_n(&jn_page_state[pg], __ATOMIC_SEQ_CST) != JN_PAGE_NORMAL) {
        jn_mutex_unlock(m);
        free(saved);
        return 0;
    }
    __atomic_store_n(&jn_page_state[pg], JN_PAGE_BUSY, __ATOMIC_SEQ_CST);
    // A first claim may have completed while we were acquiring the lock.
    if (__atomic_load_n(&jn_page_live[pg], __ATOMIC_SEQ_CST) != 0
        || (n && !saved && __atomic_load_n(&jn_page_idle[pg], __ATOMIC_ACQUIRE) != JN_IDLE_UNTOUCHED)) {
        __atomic_store_n(&jn_page_state[pg], JN_PAGE_NORMAL, __ATOMIC_SEQ_CST);
        jn_mutex_unlock(m);
        free(saved);
        return 0;
    }
    for (uint32_t i = 0; saved && i < (uint32_t)n; i++, cell += sz) {
        saved->next[i] = (JnSavedLink)((uintptr_t)((JnObjFree*)cell)->next >> 4);
        if (((uint64_t*)cell)[1] == JN_OBJ_FREE_TAG) saved->tags[i >> 6] |= (uint64_t)1 << (i & 63);
    }
    jn_page_saved[pg] = saved;
    jn_mutex_unlock(m);
    return 1;
}

static void jn_page_sweep(void) {
    uintptr_t bump = __atomic_load_n(&jn_heap_bump, __ATOMIC_ACQUIRE);
    size_t per_chunk = JN_HEAP_CHUNK / JN_HEAP_PAGE;
    for (uintptr_t chunk = jn_obj_lo; chunk + JN_HEAP_CHUNK <= bump; chunk += JN_HEAP_CHUNK) {
        uint8_t cls = __atomic_load_n(&jn_chunk_cls[(chunk - jn_obj_lo) / JN_HEAP_CHUNK], __ATOMIC_ACQUIRE);
        if (cls == 0 || cls == JN_CHUNK_ARENA || cls == JN_CHUNK_LARGE) continue;
        size_t base = (chunk - jn_obj_lo) / JN_HEAP_PAGE;
        size_t run = 0;
        for (size_t i = 0; i <= per_chunk; i++) {
            size_t pg = base + i;
            int taken = 0;
            if (i < per_chunk
                && __atomic_load_n(&jn_page_live[pg], __ATOMIC_RELAXED) == 0
                && __atomic_load_n(&jn_page_state[pg], __ATOMIC_RELAXED) == JN_PAGE_NORMAL) {
                if (!__atomic_load_n(&jn_page_idle[pg], __ATOMIC_RELAXED)) {
                    __atomic_store_n(&jn_page_idle[pg], 1, __ATOMIC_RELAXED);
                } else {
                    taken = jn_page_take(pg);
                }
            }
            if (taken) {
                run++;
                continue;
            }
            if (run == 0) continue;
            size_t start = pg - run;
            jn_release_idle_pages((void*)(jn_obj_lo + (uintptr_t)start * JN_HEAP_PAGE), run * JN_HEAP_PAGE);
            for (size_t q = start; q < pg; q++) __atomic_store_n(&jn_page_state[q], JN_PAGE_GONE, __ATOMIC_SEQ_CST);
            run = 0;
        }
    }
}

static void jn_pools_sweep(void);

static void jn_large_sweep(void) {
    jn_mutex_lock(&jn_heap_lock);
    for (size_t i = 0; i < jn_large_runs_n; i++) {
        if (jn_large_runs[i].dirty == 0) continue;
        jn_vm_discard((void*)jn_large_runs[i].start, jn_large_runs[i].pages * JN_HEAP_PAGE);
        jn_large_runs[i].dirty = 0;
    }
    jn_mutex_unlock(&jn_heap_lock);
}

static void jn_idle_reconcile(void);

static void* jn_page_sweeper(void* arg) {
    (void)arg;
    for (unsigned tick = 1;; tick++) {
#if defined(_WIN32)
        Sleep(JN_PAGE_SWEEP_MS);
#else
        struct timespec ts = { JN_PAGE_SWEEP_MS / 1000, (long)(JN_PAGE_SWEEP_MS % 1000) * 1000000L };
        nanosleep(&ts, NULL);
#endif
        jn_idle_reconcile();
        jn_page_sweep();
        jn_large_sweep();
        jn_pools_sweep();
#if defined(__GLIBC__)
        if (tick % 10 == 0) malloc_trim(0);
#endif
    }
    return NULL;
}

static void* jn_page_table(size_t bytes) {
    void* p = jn_vm_reserve(bytes);
#ifndef _WIN32
    if (p == NULL || !jn_vm_commit(p, bytes)) return NULL;
#endif
    return p;
}

static void jn_pages_start(void) {
    size_t pages = (size_t)((jn_obj_hi - jn_obj_lo) / JN_HEAP_PAGE);
    jn_page_live = (uint16_t*)jn_page_table(pages * sizeof(uint16_t));
    jn_page_state = (uint8_t*)jn_page_table(pages);
    jn_page_idle = (uint8_t*)jn_page_table(pages);
    jn_page_saved = (JnPageSaved**)jn_page_table(pages * sizeof(JnPageSaved*));
    if (jn_page_live == NULL || jn_page_state == NULL || jn_page_idle == NULL || jn_page_saved == NULL) {
        fprintf(stderr, "jnative: could not reserve heap page tables; empty slab pages stay resident\n");
        return;
    }
    for (int i = 0; i < JN_PAGE_LOCKS; i++) {
        jn_mutex_t init = JN_MUTEX_INITIALIZER;
        jn_page_locks[i] = init;
    }
    jn_pages_on = 1;
    jn_thread_t th;
    if (jn_thread_create(&th, NULL, jn_page_sweeper, NULL) != 0) {
        fprintf(stderr, "jnative: could not start the heap page sweeper; empty slab pages stay resident\n");
    }
}

static inline size_t jn_obj_block_of(uintptr_t a) {
    return (size_t)((a - jn_obj_lo) >> JN_OBJ_BLOCK_SHIFT);
}

static unsigned jn_obj_bucket(const JnObjBlock* b, size_t sz) {
    size_t cells = JN_OBJ_BLOCK / sz;
    if (cells == 0) cells = 1;
    size_t q = (size_t)b->n * JN_OBJ_BUCKETS / cells;
    return q >= JN_OBJ_BUCKETS ? JN_OBJ_BUCKETS - 1 : (unsigned)q;
}

static void jn_obj_block_unlink(JnObjClass* k, size_t i) {
    JnObjBlock* b = &jn_obj_blocks[i];
    if (b->bucket == 0) return;
    if (b->prev != 0) jn_obj_blocks[b->prev - 1].next = b->next;
    else k->buckets[b->bucket - 1] = b->next;
    if (b->next != 0) jn_obj_blocks[b->next - 1].prev = b->prev;
    b->prev = 0;
    b->next = 0;
    b->bucket = 0;
}

static void jn_obj_block_link(JnObjClass* k, size_t i, size_t sz) {
    JnObjBlock* b = &jn_obj_blocks[i];
    unsigned q = jn_obj_bucket(b, sz);
    if (b->bucket == q + 1) return;
    jn_obj_block_unlink(k, i);
    b->bucket = (uint8_t)(q + 1);
    b->prev = 0;
    b->next = k->buckets[q];
    if (b->next != 0) jn_obj_blocks[b->next - 1].prev = (uint32_t)i + 1;
    k->buckets[q] = (uint32_t)i + 1;
}

static inline void jn_obj_set_next(JnObjFree* f, JnObjFree* next, size_t sz) {
    jn_page_claim((uintptr_t)f, sz);
    f->next = next;
    jn_page_unclaim((uintptr_t)f, sz);
}

static JnObjFree* jn_obj_take_blocks(JnObjClass* k, size_t sz, size_t want, size_t* got) {
    JnObjFree* head = NULL;
    JnObjFree* tail = NULL;
    size_t n = 0;
    for (unsigned q = 0; q < JN_OBJ_BUCKETS && n < want; q++) {
        while (k->buckets[q] != 0 && n < want) {
            size_t i = k->buckets[q] - 1;
            JnObjBlock* b = &jn_obj_blocks[i];
            jn_obj_block_unlink(k, i);
            if (head == NULL) head = b->head;
            else jn_obj_set_next(tail, b->head, sz);
            tail = b->tail;
            n += b->n;
            b->head = NULL;
            b->tail = NULL;
            b->n = 0;
        }
    }
    *got = n;
    return head;
}

static int jn_obj_refill(unsigned c) {
    JnObjClass* k = &jn_obj_cls[c];
    size_t sz = jn_obj_class_size(c);
    size_t budget = jn_refill_bytes[c] ? jn_refill_bytes[c] : JN_HEAP_PAGE;
    jn_refill_bytes[c] = (uint32_t)(budget < JN_OBJ_REFILL_BYTES ? budget * 2 : budget);
    jn_obj_free_limit[c] = 0;
    size_t want = budget / sz;
    if (want == 0) want = 1;
    jn_mutex_lock(&k->lock);
    size_t got = 0;
    JnObjFree* taken = jn_obj_take_blocks(k, sz, want, &got);
    if (taken != NULL) {
        jn_mutex_unlock(&k->lock);
        for (JnObjFree* f = taken; f != NULL; ) {
            jn_page_claim((uintptr_t)f, sz);
            f = f->next;
        }
        jn_obj_local[c] = taken;
        jn_obj_local_n[c] = got;
        return 1;
    }
    if (k->cur + sz > k->end) {
        jn_mutex_lock(&jn_heap_lock);
        uintptr_t chunk = jn_heap_chunk_locked();
        jn_mutex_unlock(&jn_heap_lock);
        if (chunk == 0) {
            jn_mutex_unlock(&k->lock);
            return 0;
        }
        __atomic_store_n(&jn_chunk_cls[(chunk - jn_obj_lo) / JN_HEAP_CHUNK], (uint8_t)(c + 1), __ATOMIC_RELEASE);
        k->cur = chunk;
        k->end = chunk + JN_HEAP_CHUNK;
    }
    size_t room = (size_t)((k->end - k->cur) / sz);
    size_t n = want < room ? want : room;
    uintptr_t start = k->cur;
    k->cur += n * sz;
    jn_mutex_unlock(&k->lock);
    // Reserve addresses only. The first allocation claims the backing
    // page before touching it, even if it was decommitted while idle.
    jn_page_claim_run(start, n, sz);
    jn_fresh_next[c] = start;
    jn_fresh_end[c] = start + n * sz;
    return 1;
}

static size_t jn_large_find_locked(uintptr_t start) {
    size_t lo = 0, hi = jn_large_runs_n;
    while (lo < hi) {
        size_t mid = (lo + hi) / 2;
        if (jn_large_runs[mid].start < start) lo = mid + 1;
        else hi = mid;
    }
    return lo;
}

static long jn_large_insert_locked(uintptr_t start, size_t pages, size_t dirty) {
    size_t i = jn_large_find_locked(start);
    int merge_prev = i > 0 && jn_large_runs[i - 1].start + jn_large_runs[i - 1].pages * JN_HEAP_PAGE == start;
    int merge_next = i < jn_large_runs_n && start + pages * JN_HEAP_PAGE == jn_large_runs[i].start;
    if (merge_prev && merge_next) {
        jn_large_runs[i - 1].pages += pages + jn_large_runs[i].pages;
        jn_large_runs[i - 1].dirty += dirty + jn_large_runs[i].dirty;
        memmove(&jn_large_runs[i], &jn_large_runs[i + 1], (jn_large_runs_n - i - 1) * sizeof(JnLargeRun));
        jn_large_runs_n--;
        return (long)(i - 1);
    }
    if (merge_prev) {
        jn_large_runs[i - 1].pages += pages;
        jn_large_runs[i - 1].dirty += dirty;
        return (long)(i - 1);
    }
    if (merge_next) {
        jn_large_runs[i].start = start;
        jn_large_runs[i].pages += pages;
        jn_large_runs[i].dirty += dirty;
        return (long)i;
    }
    if (jn_large_runs_n == jn_large_runs_cap) {
        size_t cap = jn_large_runs_cap == 0 ? 256 : jn_large_runs_cap * 2;
        JnLargeRun* grown = (JnLargeRun*)realloc(jn_large_runs, cap * sizeof(JnLargeRun));
        if (grown == NULL) return -1;
        jn_large_runs = grown;
        jn_large_runs_cap = cap;
    }
    memmove(&jn_large_runs[i + 1], &jn_large_runs[i], (jn_large_runs_n - i) * sizeof(JnLargeRun));
    jn_large_runs[i].start = start;
    jn_large_runs[i].pages = pages;
    jn_large_runs[i].dirty = dirty;
    jn_large_runs_n++;
    return (long)i;
}

static void* jn_large_alloc(size_t size) {
    size_t total = size + JN_LARGE_HDR;
    size_t pages = (total + JN_HEAP_PAGE - 1) / JN_HEAP_PAGE;
    uintptr_t base = 0;
    jn_mutex_lock(&jn_heap_lock);
    for (size_t i = 0; i < jn_large_runs_n; i++) {
        if (jn_large_runs[i].pages < pages) continue;
        base = jn_large_runs[i].start;
        jn_large_runs[i].start += pages * JN_HEAP_PAGE;
        jn_large_runs[i].pages -= pages;
        if (jn_large_runs[i].dirty > jn_large_runs[i].pages) jn_large_runs[i].dirty = jn_large_runs[i].pages;
        if (jn_large_runs[i].pages == 0) {
            memmove(&jn_large_runs[i], &jn_large_runs[i + 1], (jn_large_runs_n - i - 1) * sizeof(JnLargeRun));
            jn_large_runs_n--;
        }
        break;
    }
    if (base == 0) {
        uintptr_t bytes = ((uintptr_t)pages * JN_HEAP_PAGE + JN_HEAP_CHUNK - 1) & ~(JN_HEAP_CHUNK - 1);
        if (jn_large_lo < jn_obj_lo + bytes || jn_large_lo - bytes < jn_heap_committed
            || !jn_vm_commit((void*)(jn_large_lo - bytes), (size_t)bytes)) {
            jn_mutex_unlock(&jn_heap_lock);
            return NULL;
        }
        uintptr_t lo = jn_large_lo - bytes;
        for (uintptr_t c = lo; c < jn_large_lo; c += JN_HEAP_CHUNK) {
            __atomic_store_n(&jn_chunk_cls[(c - jn_obj_lo) / JN_HEAP_CHUNK], (uint8_t)JN_CHUNK_LARGE, __ATOMIC_RELEASE);
        }
        size_t spare = (size_t)(bytes / JN_HEAP_PAGE) - pages;
        if (spare > 0) jn_large_insert_locked(lo + pages * JN_HEAP_PAGE, spare, 0);
        jn_large_lo = lo;
        base = lo;
    }
    jn_mutex_unlock(&jn_heap_lock);
    JN_UNPOISON((void*)base, pages * JN_HEAP_PAGE);
    memset((void*)base, 0, total);
    ((uint64_t*)base)[0] = (uint64_t)pages;
    ((uint64_t*)base)[1] = JN_LARGE_MAGIC;
    return (void*)(base + JN_LARGE_HDR);
}

static void __jnative_unwind_with_backtrace(int skip);

static void jn_large_free(void* p) {
    uintptr_t base = (uintptr_t)p - JN_LARGE_HDR;
    size_t pages = (size_t)((uint64_t*)base)[0];
    if (((uint64_t*)base)[1] != JN_LARGE_MAGIC || pages == 0) {
        fprintf(stderr, "jnative: corrupt large object header at %p\n", p);
        fflush(stderr);
        __jnative_unwind_with_backtrace(0);
        abort();
    }
    ((uint64_t*)base)[1] = 0;
    size_t dirty = pages;
    if (pages * JN_HEAP_PAGE >= JN_LARGE_DISCARD) {
        jn_vm_discard((void*)base, pages * JN_HEAP_PAGE);
        dirty = 0;
    }
    JN_POISON((void*)base, pages * JN_HEAP_PAGE);
    jn_mutex_lock(&jn_heap_lock);
    long at = jn_large_insert_locked(base, pages, dirty);
    int ok = at >= 0;
    if (ok && jn_large_runs[at].dirty * JN_HEAP_PAGE >= JN_LARGE_DISCARD) {
        jn_vm_discard((void*)jn_large_runs[at].start, jn_large_runs[at].pages * JN_HEAP_PAGE);
        jn_large_runs[at].dirty = 0;
    }
    if (ok && jn_large_runs_n > 0 && jn_large_runs[0].start == jn_large_lo) {
        uintptr_t run_end = jn_large_runs[0].start + jn_large_runs[0].pages * JN_HEAP_PAGE;
        uintptr_t new_lo = run_end & ~(JN_HEAP_CHUNK - 1);
        if (new_lo > jn_large_lo) {
            // This range leaves the large-object allocator. Future growth
            // commits it again before publishing the allocation.
            jn_release_idle_pages((void*)jn_large_lo, (size_t)(new_lo - jn_large_lo));
            for (uintptr_t c = jn_large_lo; c < new_lo; c += JN_HEAP_CHUNK) {
                __atomic_store_n(&jn_chunk_cls[(c - jn_obj_lo) / JN_HEAP_CHUNK], (uint8_t)0, __ATOMIC_RELEASE);
            }
            size_t released = (size_t)((new_lo - jn_large_lo) / JN_HEAP_PAGE);
            jn_large_runs[0].start = new_lo;
            jn_large_runs[0].pages -= released;
            if (jn_large_runs[0].dirty > jn_large_runs[0].pages) jn_large_runs[0].dirty = jn_large_runs[0].pages;
            if (jn_large_runs[0].pages == 0) {
                memmove(&jn_large_runs[0], &jn_large_runs[1], (jn_large_runs_n - 1) * sizeof(JnLargeRun));
                jn_large_runs_n--;
            }
            jn_large_lo = new_lo;
        }
    }
    jn_mutex_unlock(&jn_heap_lock);
    if (!ok) {
        fprintf(stderr, "jnative: out of memory tracking free heap runs\n");
        abort();
    }
}

static inline int jn_obj_in_heap(const void* p) {
    uintptr_t a = (uintptr_t)p;
    return a >= jn_obj_lo && a < jn_obj_hi;
}

static size_t jn_obj_usable_size(void* p) {
    uintptr_t a = (uintptr_t)p;
    uint8_t cls = __atomic_load_n(&jn_chunk_cls[(a - jn_obj_lo) / JN_HEAP_CHUNK], __ATOMIC_ACQUIRE);
    if (cls == JN_CHUNK_LARGE) {
        uintptr_t base = a - JN_LARGE_HDR;
        return (size_t)((uint64_t*)base)[0] * JN_HEAP_PAGE - JN_LARGE_HDR;
    }
    return cls == 0 || cls == JN_CHUNK_ARENA ? 0 : jn_obj_class_size((unsigned)cls - 1);
}

static int jn_stats_on;
static uint64_t jn_live_bytes;
JN_LINE(uint64_t, jn_stat_obj_allocs, 0);
#define jn_stat_obj_allocs (jn_stat_obj_allocs_line.v)
JN_LINE(uint64_t, jn_stat_obj_frees, 0);
#define jn_stat_obj_frees (jn_stat_obj_frees_line.v)

static inline void* jn_zero_cell(void* p, size_t n) {
    if (__builtin_constant_p(n) || n > 16u * JN_OBJ_SMALL) return memset(p, 0, n);
    uint64_t* w = (uint64_t*)p;
    switch (n >> 4) {
    case 16: w[30] = 0; w[31] = 0; __attribute__((fallthrough));
    case 15: w[28] = 0; w[29] = 0; __attribute__((fallthrough));
    case 14: w[26] = 0; w[27] = 0; __attribute__((fallthrough));
    case 13: w[24] = 0; w[25] = 0; __attribute__((fallthrough));
    case 12: w[22] = 0; w[23] = 0; __attribute__((fallthrough));
    case 11: w[20] = 0; w[21] = 0; __attribute__((fallthrough));
    case 10: w[18] = 0; w[19] = 0; __attribute__((fallthrough));
    case 9: w[16] = 0; w[17] = 0; __attribute__((fallthrough));
    case 8: w[14] = 0; w[15] = 0; __attribute__((fallthrough));
    case 7: w[12] = 0; w[13] = 0; __attribute__((fallthrough));
    case 6: w[10] = 0; w[11] = 0; __attribute__((fallthrough));
    case 5: w[8] = 0; w[9] = 0; __attribute__((fallthrough));
    case 4: w[6] = 0; w[7] = 0; __attribute__((fallthrough));
    case 3: w[4] = 0; w[5] = 0; __attribute__((fallthrough));
    case 2: w[2] = 0; w[3] = 0; __attribute__((fallthrough));
    case 1: w[0] = 0; w[1] = 0;
    }
    return p;
}

static __attribute__((noinline)) void* jn_obj_alloc_slow(size_t size);

void* __jnative_obj_alloc(size_t size) {
    if (__builtin_expect(size - 1 < JN_OBJ_MAX && !jn_stats_on && !jn_sites_on
            && __atomic_load_n(&jn_obj_state, __ATOMIC_ACQUIRE) == 1, 1)) {
        unsigned c = jn_obj_class_of(size);
        size_t capacity = jn_obj_class_size(c);
        JnObjFree* f = jn_obj_local[c];
        if (f != NULL) {
            JN_UNPOISON(f, capacity);
            jn_obj_local[c] = f->next;
            jn_obj_local_n[c]--;
            return jn_zero_cell(f, capacity);
        }
        uintptr_t next = jn_fresh_next[c];
        if (next != jn_fresh_end[c]) {
            jn_fresh_next[c] = next + capacity;
            JN_UNPOISON((void*)next, capacity);
            return jn_zero_cell((void*)next, capacity);
        }
    }
    return jn_obj_alloc_slow(size);
}

static void* jn_obj_alloc_slow(size_t size) {
    if (size == 0) size = 1;
    if (!jn_obj_ready()) return calloc(1, size);
    void* p;
    if (size > JN_OBJ_MAX) {
        p = jn_large_alloc(size);
        if (p == NULL) return NULL;
    } else {
        unsigned c = jn_obj_class_of(size);
        size_t capacity = jn_obj_class_size(c);
        if (!jn_obj_local[c] && jn_fresh_next[c] == jn_fresh_end[c] && !jn_obj_refill(c)) return NULL;
        JnObjFree* f = jn_obj_local[c];
        int recycled = f != NULL;
        if (!recycled) {
            f = (JnObjFree*)jn_fresh_next[c];
            jn_fresh_next[c] += capacity;
        }
        JN_UNPOISON(f, capacity);
        if (recycled) {
            jn_obj_local[c] = f->next;
            jn_obj_local_n[c]--;
        }
        memset(f, 0, capacity);
        p = f;
    }
    if (jn_stats_on) {
        __atomic_add_fetch(&jn_stat_obj_allocs, 1, __ATOMIC_RELAXED);
        __atomic_add_fetch(&jn_live_bytes, jn_obj_usable_size(p), __ATOMIC_RELAXED);
    }
    if (jn_sites_on) jn_site_note(p);
    return p;
}

static int jn_obj_addr_cmp(const void* a, const void* b) {
    uintptr_t x = (uintptr_t)*(JnObjFree* const*)a;
    uintptr_t y = (uintptr_t)*(JnObjFree* const*)b;
    return x < y ? -1 : x > y;
}

static void jn_obj_publish(unsigned c, size_t count) {
    JnObjFree* cells[JN_OBJ_FREE_BATCH];
    JnObjFree* p = jn_obj_local[c];
    if (p == NULL || count == 0) return;
    if (count > JN_OBJ_FREE_BATCH) count = JN_OBJ_FREE_BATCH;
    size_t sz = jn_obj_class_size(c);
    size_t n = 0;
    while (p != NULL && n < count) {
        cells[n++] = p;
        p = p->next;
    }
    jn_obj_local[c] = p;
    jn_obj_local_n[c] -= n;
    qsort(cells, n, sizeof(JnObjFree*), jn_obj_addr_cmp);
    for (size_t i = 0; i < n; i++) {
        int last = i + 1 == n || jn_obj_block_of((uintptr_t)cells[i + 1]) != jn_obj_block_of((uintptr_t)cells[i]);
        jn_obj_set_next(cells[i], last ? NULL : cells[i + 1], sz);
    }
    JnObjClass* k = &jn_obj_cls[c];
    jn_mutex_lock(&k->lock);
    size_t i = 0;
    while (i < n) {
        size_t blk = jn_obj_block_of((uintptr_t)cells[i]);
        size_t j = i + 1;
        while (j < n && jn_obj_block_of((uintptr_t)cells[j]) == blk) j++;
        JnObjBlock* b = &jn_obj_blocks[blk];
        if (b->n == 0) {
            b->tail = cells[j - 1];
        } else {
            jn_obj_set_next(cells[j - 1], b->head, sz);
        }
        b->head = cells[i];
        b->n += (uint32_t)(j - i);
        jn_obj_block_link(k, blk, sz);
        i = j;
    }
    jn_mutex_unlock(&k->lock);
    if (!jn_pages_on) return;
    size_t cur = SIZE_MAX;
    uint32_t dec = 0;
    for (size_t q = 0; q < n; q++) {
        uintptr_t a = (uintptr_t)cells[q];
        size_t first = (a - jn_obj_lo) / JN_HEAP_PAGE;
        size_t last = (a + sz - 1 - jn_obj_lo) / JN_HEAP_PAGE;
        for (size_t pg = first; pg <= last; pg++) {
            if (pg != cur) {
                if (dec) __atomic_sub_fetch(&jn_page_live[cur], (uint16_t)dec, __ATOMIC_SEQ_CST);
                cur = pg;
                dec = 0;
            }
            dec++;
        }
    }
    if (dec) __atomic_sub_fetch(&jn_page_live[cur], (uint16_t)dec, __ATOMIC_SEQ_CST);
}

#define JN_CHECK_QUARANTINE ((size_t)1 << 18)
#define JN_CHECK_SPAN       ((uintptr_t)1 << 20)

static int             jn_check_on;
static uintptr_t       jn_poison;
static __thread void** jn_check_ring;
static __thread size_t jn_check_pos;

__attribute__((constructor)) static void jn_check_start(void) {
    if (getenv("JN_RC_CHECK") == NULL) return;
    char* region = (char*)jn_vm_reserve((size_t)JN_CHECK_SPAN);
    if (region == NULL) return;
    jn_poison = (uintptr_t)region + JN_CHECK_SPAN / 2;
    jn_check_on = 1;
    fprintf(stderr, "jnative: JN_RC_CHECK on, freed objects poisoned with %p\n", (void*)jn_poison);
}

static void jn_obj_release(void* p);

static void jn_check_free(void* p) {
    uintptr_t a = (uintptr_t)p;
    size_t size;
    if (jn_obj_in_heap(p)) {
        size = jn_obj_usable_size(p);
    } else {
#if defined(__GLIBC__)
        size = malloc_usable_size(p);
#else
        size = 16;
#endif
    }
    uintptr_t* w = (uintptr_t*)p;
    if (size >= sizeof(uintptr_t) && w[0] == jn_poison) {
        fprintf(stderr, "jnative: JN_RC_CHECK double free of %p\n", p);
        *(volatile uintptr_t*)(jn_poison - 4096) = a;
    }
    for (size_t i = 0; i < size / sizeof(uintptr_t); i++) w[i] = jn_poison;
    if (jn_check_ring == NULL) {
        jn_check_ring = (void**)calloc(JN_CHECK_QUARANTINE, sizeof(void*));
        if (jn_check_ring == NULL) {
            jn_obj_release(p);
            return;
        }
    }
    void* old = jn_check_ring[jn_check_pos];
    jn_check_ring[jn_check_pos] = p;
    jn_check_pos = (jn_check_pos + 1) & (JN_CHECK_QUARANTINE - 1);
    if (old != NULL) jn_obj_release(old);
}

static __attribute__((noinline)) void jn_obj_free_slow(void* p) {
    if (jn_check_on) {
        jn_check_free(p);
        return;
    }
    jn_obj_release(p);
}

// Bound retained bytes per size class, including large, rarely reused cells.
static __attribute__((noinline)) void jn_obj_recycle_limit(unsigned c) {
    size_t budget = jn_refill_bytes[c] ? jn_refill_bytes[c] : JN_HEAP_PAGE;
    size_t batch = budget / jn_obj_class_size(c);
    if (batch > JN_OBJ_FREE_BATCH) batch = JN_OBJ_FREE_BATCH;
    if (batch < 2) batch = 2;
    if (jn_obj_local_n[c] >= 2 * batch) {
        jn_obj_publish(c, batch);
        if (budget > JN_HEAP_PAGE) {
            jn_refill_bytes[c] = (uint32_t)(budget / 2);
            jn_obj_free_limit[c] = 0;
            return;
        }
    }
    jn_obj_free_limit[c] = (uint32_t)(2 * batch);
}

static inline void jn_obj_push_local(void* p, unsigned c) {
    jn_obj_tag_free(p, jn_obj_class_size(c));
    JnObjFree* f = (JnObjFree*)p;
    f->next = jn_obj_local[c];
    jn_obj_local[c] = f;
    if (++jn_obj_local_n[c] >= jn_obj_free_limit[c]) jn_obj_recycle_limit(c);
}

static void jn_obj_recycle(void* p) {
    uintptr_t a = (uintptr_t)p;
    uint8_t cls = __atomic_load_n(&jn_chunk_cls[(a - jn_obj_lo) / JN_HEAP_CHUNK], __ATOMIC_ACQUIRE);
    if (cls == JN_CHUNK_LARGE) {
        jn_large_free(p);
        return;
    }
    if (cls == 0 || cls == JN_CHUNK_ARENA) {
        fprintf(stderr, "jnative: free of %p inside a %s heap chunk\n", p, cls == 0 ? "unused" : "frame arena");
        abort();
    }
    unsigned c = (unsigned)cls - 1;
    JN_POISON(p, jn_obj_class_size(c));
    JN_UNPOISON(p, 2 * sizeof(JnObjFree));
    jn_obj_push_local(p, c);
}

static void jn_obj_release(void* p) {
    if (!jn_obj_in_heap(p)) {
        free(p);
        return;
    }
    if (jn_birth) jn_life_end(p);
    if (jn_stats_on) {
        __atomic_add_fetch(&jn_stat_obj_frees, 1, __ATOMIC_RELAXED);
        __atomic_sub_fetch(&jn_live_bytes, jn_obj_usable_size(p), __ATOMIC_RELAXED);
    }
#if JN_ASAN
    size_t size = jn_obj_usable_size(p);
    JN_POISON(p, size);
    if (jn_asan_ring == NULL) jn_asan_ring = (void**)calloc(JN_ASAN_QUARANTINE, sizeof(void*));
    if (jn_asan_ring != NULL) {
        void* old = jn_asan_ring[jn_asan_pos];
        jn_asan_ring[jn_asan_pos] = p;
        jn_asan_pos = (jn_asan_pos + 1) & (JN_ASAN_QUARANTINE - 1);
        if (old == NULL) return;
        JN_UNPOISON(old, jn_obj_usable_size(old));
        p = old;
    }
#endif
    jn_obj_recycle(p);
}

static inline void jn_obj_free(void* p) {
#if !JN_ASAN
    if (__builtin_expect(!jn_check_on && !jn_stats_on && jn_obj_in_heap(p), 1)) {
        uint8_t cls = __atomic_load_n(&jn_chunk_cls[((uintptr_t)p - jn_obj_lo) / JN_HEAP_CHUNK], __ATOMIC_ACQUIRE);
        if (__builtin_expect(cls != 0 && cls < JN_CHUNK_ARENA, 1)) {
            jn_obj_push_local(p, (unsigned)cls - 1);
            return;
        }
    }
#endif
    jn_obj_free_slow(p);
}

void __jnative_obj_free(void* p) {
    if (p != NULL) jn_obj_free(p);
}

static void jn_obj_thread_exit(void) {
    for (unsigned c = 0; c < JN_OBJ_CLASSES; c++) {
        uintptr_t start = jn_fresh_next[c], end = jn_fresh_end[c];
        if (start < end) {
            size_t sz = jn_obj_class_size(c);
            for (uintptr_t a = start; a < end; a += sz) {
                JnObjFree* f = (JnObjFree*)a;
                jn_obj_tag_free(f, sz);
                f->next = jn_obj_local[c];
                jn_obj_local[c] = f;
                jn_obj_local_n[c]++;
            }
            jn_fresh_next[c] = end;
        }
        while (jn_obj_local[c] != NULL) {
            size_t before = jn_obj_local_n[c];
            jn_obj_publish(c, JN_OBJ_FREE_BATCH);
            if (jn_obj_local_n[c] == before) break;
        }
    }
}

typedef struct JnArena {
    uintptr_t       start;
    uintptr_t       top;
    uintptr_t       end;
    struct JnArena* next;
} JnArena;

static jn_mutex_t       jn_arena_lock = JN_MUTEX_INITIALIZER;
static JnArena*         jn_arena_pool;
static __thread JnArena* jn_arena_first;
static __thread JnArena* jn_arena_cur;

static JnArena* jn_arena_chunk(void) {
    jn_mutex_lock(&jn_arena_lock);
    JnArena* a = jn_arena_pool;
    if (a != NULL) jn_arena_pool = a->next;
    jn_mutex_unlock(&jn_arena_lock);
    if (a == NULL) {
        if (!jn_obj_ready()) return NULL;
        a = (JnArena*)malloc(sizeof(JnArena));
        if (a == NULL) return NULL;
        jn_mutex_lock(&jn_heap_lock);
        uintptr_t chunk = jn_heap_chunk_locked();
        jn_mutex_unlock(&jn_heap_lock);
        if (chunk == 0) {
            free(a);
            return NULL;
        }
        __atomic_store_n(&jn_chunk_cls[(chunk - jn_obj_lo) / JN_HEAP_CHUNK], (uint8_t)JN_CHUNK_ARENA, __ATOMIC_RELEASE);
        a->start = chunk;
        a->end = chunk + JN_HEAP_CHUNK;
    }
    a->top = a->start;
    a->next = NULL;
    return a;
}

void* __jnative_stack_alloc(size_t size) {
    size = (size + 15) & ~(size_t)15;
    if (size == 0) size = 16;
    if (size > JN_HEAP_CHUNK) {
        fprintf(stderr, "jnative: stack object of %zu bytes exceeds the frame arena chunk\n", size);
        abort();
    }
    JnArena* a = jn_arena_cur;
    if (a == NULL) {
        a = jn_arena_chunk();
        if (a == NULL) __jnative_throw_out_of_memory_error_ctx("frame arena");
        jn_arena_first = a;
        jn_arena_cur = a;
    }
    while (a->top + size > a->end) {
        if (a->next == NULL) {
            JnArena* fresh = jn_arena_chunk();
            if (fresh == NULL) __jnative_throw_out_of_memory_error_ctx("frame arena");
            a->next = fresh;
        }
        a = a->next;
        a->top = a->start;
        jn_arena_cur = a;
    }
    void* p = (void*)a->top;
    a->top += size;
    return p;
}

static void jn_arena_mark(void** arena, uintptr_t* top) {
    *arena = jn_arena_cur;
    *top = jn_arena_cur != NULL ? jn_arena_cur->top : 0;
}

static void jn_arena_reset(void* arena, uintptr_t top) {
    JnArena* a = (JnArena*)arena;
    if (a == NULL) {
        if (jn_arena_first != NULL) jn_arena_first->top = jn_arena_first->start;
        jn_arena_cur = jn_arena_first;
        return;
    }
    a->top = top;
    jn_arena_cur = a;
}

static void jn_arena_thread_exit(void) {
    JnArena* a = jn_arena_first;
    jn_arena_first = NULL;
    jn_arena_cur = NULL;
    while (a != NULL) {
        JnArena* next = a->next;
        jn_mutex_lock(&jn_arena_lock);
        a->next = jn_arena_pool;
        jn_arena_pool = a;
        jn_mutex_unlock(&jn_arena_lock);
        a = next;
    }
}

static void jn_heap_stats(unsigned long long* small, unsigned long long* large,
                          unsigned long long* large_free, unsigned long long* runs) {
    *small = *large = *large_free = *runs = 0;
    if (__atomic_load_n(&jn_obj_state, __ATOMIC_ACQUIRE) != 1) return;
    jn_mutex_lock(&jn_heap_lock);
    *small = (unsigned long long)(jn_heap_bump - jn_obj_lo);
    *large = (unsigned long long)(jn_obj_hi - jn_large_lo);
    for (size_t i = 0; i < jn_large_runs_n; i++) *large_free += (unsigned long long)jn_large_runs[i].pages * JN_HEAP_PAGE;
    *runs = (unsigned long long)jn_large_runs_n;
    jn_mutex_unlock(&jn_heap_lock);
}

static unsigned long long jn_obj_committed_bytes(void) {
    if (__atomic_load_n(&jn_obj_state, __ATOMIC_ACQUIRE) != 1) return 0;
    jn_mutex_lock(&jn_heap_lock);
    unsigned long long total = (unsigned long long)(jn_heap_committed - jn_obj_lo)
                             + (unsigned long long)(jn_obj_hi - jn_large_lo);
    jn_mutex_unlock(&jn_heap_lock);
    return total;
}

static void* jn_array_base(void* p) {
    int32_t f = *(int32_t*)((char*)p + JAVA_ARR_ELEM_SIZE_OFFSET);
    return (f & JAVA_ARR_FLAG_PREFIXED) ? (char*)p - JAVA_ARR_PREFIX : p;
}

static void jn_free_raw(void* p) {
    if (p == NULL) return;
    uintptr_t addr = (uintptr_t)p;
    if (jnative_static_low != 0
        && jnative_static_high != 0
        && addr >= jnative_static_low
        && addr <  jnative_static_high) {
        return;
    }
    if (gv_jnative_in_shutdown) {
        if (!jnative_freed_insert(addr)) return;
    }
    void* first = jn_obj_class(p);
    if (first != NULL && __jnative_is_class_mirror(first)) {
        if (jn_rc_managed_array(p)) jn_rc_array_unregister(p);
        p = jn_array_base(p);
    }
    jn_obj_free(p);
}

static inline int jn_free_unshared_skip(void* p) {
    uintptr_t addr = (uintptr_t)p;
    if (addr >= jnative_static_low && addr < jnative_static_high && jnative_static_low != 0) return 1;
    return gv_jnative_in_shutdown && !jnative_freed_insert(addr);
}

void __jnative_free_unshared(void* p) {
    if (p == NULL || jn_free_unshared_skip(p)) return;
    void* first = jn_obj_class(p);
    if (first != NULL && __jnative_is_class_mirror(first)) p = jn_array_base(p);
    jn_obj_free(p);
}

void __jnative_free_unshared_object(void* p) {
    if (p == NULL || jn_free_unshared_skip(p)) return;
    jn_obj_free(p);
}

void __jnative_free_unshared_array(void* p) {
    if (p == NULL || jn_free_unshared_skip(p)) return;
    jn_obj_free(jn_array_base(p));
}

void __jnative_free(void* p) {
    if (p == NULL) return;
    if (jn_rc_word_locked(p) != NULL) {
        if (jn_rc_managed_array(p)) jn_rc_static_drop(p);
        else __jnative_rc_dec(p);
        return;
    }
    jn_free_raw(p);
}

void __jnative_free_fast(void* p) {
    if (p == NULL) return;
    if (jn_rc_word_locked(p) != NULL) {
        if (jn_rc_managed_array(p)) jn_rc_static_drop(p);
        else __jnative_rc_dec(p);
        return;
    }
    uintptr_t addr = (uintptr_t)p;
    uintptr_t lo = jnative_static_low;
    uintptr_t hi = jnative_static_high;
    if (lo != 0 && hi != 0 && addr >= lo && addr < hi) return;
    void* first = jn_obj_class(p);
    if (first != NULL && __jnative_is_class_mirror(first)) p = jn_array_base(p);
    jn_obj_free(p);
}

typedef void (*jnative_destructor_fn)(void*);
static jnative_destructor_fn jnative_destructor_for(void* key);
static int jn_rc_managed_array(void* p);

typedef struct {
    uintptr_t key;
    int64_t   extra;
} JNativeShareSlot;

JN_LINE(jn_mutex_t, jnative_share_lock, JN_MUTEX_INITIALIZER);
#define jnative_share_lock (jnative_share_lock_line.v)
static JNativeShareSlot* jnative_share_slots;
static size_t            jnative_share_cap;
static size_t            jnative_share_used;
JN_LINE(int64_t, jnative_share_live, 0);
#define jnative_share_live (jnative_share_live_line.v)

static int jnative_share_grow(void) {
    size_t new_cap = jnative_share_cap == 0 ? 1024 : jnative_share_cap * 2;
    JNativeShareSlot* fresh = (JNativeShareSlot*)calloc(new_cap, sizeof(JNativeShareSlot));
    if (fresh == NULL) return 0;
    for (size_t i = 0; i < jnative_share_cap; i++) {
        uintptr_t k = jnative_share_slots[i].key;
        if (k == 0) continue;
        size_t idx = (size_t)(jnative_mix(k) & (new_cap - 1));
        while (fresh[idx].key != 0) idx = (idx + 1) & (new_cap - 1);
        fresh[idx] = jnative_share_slots[i];
    }
    free(jnative_share_slots);
    jnative_share_slots = fresh;
    jnative_share_cap = new_cap;
    return 1;
}

static void jnative_share_remove_at(size_t idx) {
    size_t mask = jnative_share_cap - 1;
    size_t hole = idx;
    size_t j = idx;
    for (;;) {
        j = (j + 1) & mask;
        uintptr_t k = jnative_share_slots[j].key;
        if (k == 0) break;
        size_t home = (size_t)(jnative_mix(k) & mask);
        if (((j - home) & mask) >= ((j - hole) & mask)) {
            jnative_share_slots[hole] = jnative_share_slots[j];
            hole = j;
        }
    }
    jnative_share_slots[hole].key = 0;
    jnative_share_slots[hole].extra = 0;
    jnative_share_used--;
    __atomic_store_n(&jnative_share_live, (int64_t)jnative_share_used, __ATOMIC_RELEASE);
}

void __jnative_share(void* p) {
    if (p == NULL) return;
    if (jn_rc_managed_array(p)) return;
    uintptr_t addr = (uintptr_t)p;
    if (jnative_static_low != 0 && jnative_static_high != 0
        && addr >= jnative_static_low && addr < jnative_static_high) {
        return;
    }
    void* type_word = jn_obj_class(p);
    if (type_word == NULL || jnative_destructor_for(type_word) == NULL) return;
    jn_mutex_lock(&jnative_share_lock);
    if ((jnative_share_used + 1) * 2 > jnative_share_cap && !jnative_share_grow()) {
        jn_mutex_unlock(&jnative_share_lock);
        __jnative_throw_out_of_memory_error_ctx("__jnative_share");
    }
    size_t mask = jnative_share_cap - 1;
    size_t idx = (size_t)(jnative_mix(addr) & mask);
    while (jnative_share_slots[idx].key != 0 && jnative_share_slots[idx].key != addr) {
        idx = (idx + 1) & mask;
    }
    if (jnative_share_slots[idx].key == 0) {
        jnative_share_slots[idx].key = addr;
        jnative_share_slots[idx].extra = 0;
        jnative_share_used++;
        __atomic_store_n(&jnative_share_live, (int64_t)jnative_share_used, __ATOMIC_RELEASE);
    }
    jnative_share_slots[idx].extra++;
    jn_mutex_unlock(&jnative_share_lock);
}

int32_t __jnative_release_owner(void* p) {
    if (p == NULL) return 0;
    if (jn_rc_managed_array(p)) {
        jn_rc_static_drop(p);
        return 0;
    }
    if (__atomic_load_n(&jnative_share_live, __ATOMIC_ACQUIRE) == 0) return 1;
    uintptr_t addr = (uintptr_t)p;
    jn_mutex_lock(&jnative_share_lock);
    int32_t last_owner = 1;
    if (jnative_share_cap != 0) {
        size_t mask = jnative_share_cap - 1;
        size_t idx = (size_t)(jnative_mix(addr) & mask);
        while (jnative_share_slots[idx].key != 0) {
            if (jnative_share_slots[idx].key == addr) {
                last_owner = 0;
                if (--jnative_share_slots[idx].extra == 0) jnative_share_remove_at(idx);
                break;
            }
            idx = (idx + 1) & mask;
        }
    }
    jn_mutex_unlock(&jnative_share_lock);
    return last_owner;
}

void __jnative_free_owned(void* p) {
    if (__jnative_release_owner(p)) __jnative_free(p);
}

enum {
    JN_BOX_ARRAY_FIELD,
    JN_BOX_HASH_TABLE
};

typedef struct {
    const char* class_name;
    const char* field_name;
    int         kind;
    void*       vtable;
    int         offset;
} JNativeContainerKind;

static JNativeContainerKind jnative_containers[] = {
    { "java/util/ArrayList",       "elementData", JN_BOX_ARRAY_FIELD, NULL, -1 },
    { "java/util/ArrayDeque",      "elements",    JN_BOX_ARRAY_FIELD, NULL, -1 },
    { "java/util/PriorityQueue",   "queue",       JN_BOX_ARRAY_FIELD, NULL, -1 },
    { "java/util/IdentityHashMap", "table",       JN_BOX_ARRAY_FIELD, NULL, -1 },
    { "java/lang/StringBuilder",   "value",       JN_BOX_ARRAY_FIELD, NULL, -1 },
    { "java/util/HashMap",         "table",       JN_BOX_HASH_TABLE,  NULL, -1 },
    { "java/util/LinkedHashMap",   "table",       JN_BOX_HASH_TABLE,  NULL, -1 },
};

#define JN_CONTAINER_COUNT ((int)(sizeof(jnative_containers) / sizeof(jnative_containers[0])))

static jn_once_t jnative_containers_once = JN_ONCE_INIT;

static void jnative_containers_init(void) {
    for (int i = 0; i < JN_CONTAINER_COUNT; i++) {
        JNativeContainerKind* k = &jnative_containers[i];
        ReflectionClass* cls = jnative_class_by_name(k->class_name);
        if (cls == NULL) continue;
        int off = jnative_field_offset_in(cls, k->field_name);
        if (off <= 0) continue;
        void* vt = jnative_lookup_class_vtable(cls);
        if (vt == NULL) continue;
        k->offset = off;
        k->vtable = vt;
    }
    if (JN_OFF(HashMapNode_next) <= 0) {
        for (int i = 0; i < JN_CONTAINER_COUNT; i++) {
            if (jnative_containers[i].kind == JN_BOX_HASH_TABLE) jnative_containers[i].vtable = NULL;
        }
    }
}

static void jnative_free_array_rc(void* arr);
static void jnative_rc_release_fields(void* obj);

static int jn_array_has_storage(void* arr) {
    // Shared empty sentinels lack the compiler's container ownership bit.
    return *(int32_t*)((char*)arr + JAVA_ARR_LENGTH_OFFSET) > 0
        || (*(int32_t*)((char*)arr + JAVA_ARR_ELEM_SIZE_OFFSET) & JAVA_ARR_FLAG_OWNED);
}

static void jnative_free_array_storage(void* arr) {
    if (arr == NULL) return;
    if (!jn_array_has_storage(arr)) return;
    jnative_free_array_rc(arr);
}

static uint32_t* jn_rc_word_locked(void* p);

static void jnative_free_hash_table(void* table) {
    if (table == NULL) return;
    int32_t len = *(int32_t*)((char*)table + JAVA_ARR_LENGTH_OFFSET);
    if (!jn_array_has_storage(table)) return;
    jn_ref_t* slots = jn_arr_slots(table);
    int next_off = JN_OFF(HashMapNode_next);
    for (int32_t i = 0; i < len; i++) {
        void* node = jn_ref_get(&slots[i]);
        if (node != NULL && jn_rc_word_locked(node) != NULL) {
            jn_ref_put(&slots[i], NULL);
            __jnative_rc_dec(node);
            continue;
        }
        while (node != NULL) {
            void* next = JN_FIELD_REF(node, next_off);
            jnative_rc_release_fields(node);
            jn_free_raw(node);
            node = next;
        }
    }
    jn_free_raw(table);
}

typedef struct {
    void*     owner;
    uintptr_t frame;
} JNativeBorrow;

typedef struct {
    void* owner;
    void* array;
} JNativeRetired;

#define JN_DEATH_BUCKETS (1 << 20)

typedef struct JNativeDeathNode {
    void* owner;
    void* array;
    struct JNativeDeathNode* next;
} JNativeDeathNode;

#define JN_DEATH_STRIPES 1024

static JNativeDeathNode*  jnative_death[JN_DEATH_BUCKETS];
static int                jnative_death_locks[JN_DEATH_STRIPES][16];
static int64_t            jnative_death_live;

static void jn_spin_lock(int* lock);
static void jn_spin_unlock(int* lock);

static __thread JNativeBorrow*  jnative_borrows;
static __thread int             jnative_borrow_n;
static __thread int             jnative_borrow_cap;
static __thread JNativeRetired* jnative_retired;
static __thread int             jnative_retired_n;
static __thread int             jnative_retired_cap;

typedef struct {
    uintptr_t* a;
    uintptr_t* b;
    int32_t*   count;
    size_t     cap;
    size_t     n;
} JnBorrowMap;

static __thread JnBorrowMap jnative_borrow_owners;
static __thread JnBorrowMap jnative_borrow_pairs;

static size_t jn_bm_slot(JnBorrowMap* m, uintptr_t a, uintptr_t b) {
    size_t mask = m->cap - 1;
    size_t i = (size_t)((jnative_mix(a) ^ (jnative_mix(b) * 31u)) & mask);
    while (m->a[i] != 0 && (m->a[i] != a || m->b[i] != b)) i = (i + 1) & mask;
    return i;
}

static int jn_bm_grow(JnBorrowMap* m) {
    size_t cap = m->cap == 0 ? 64 : m->cap * 2;
    uintptr_t* na = (uintptr_t*)calloc(cap, sizeof(uintptr_t));
    uintptr_t* nb = (uintptr_t*)calloc(cap, sizeof(uintptr_t));
    int32_t* nc = (int32_t*)calloc(cap, sizeof(int32_t));
    if (na == NULL || nb == NULL || nc == NULL) {
        free(na);
        free(nb);
        free(nc);
        return 0;
    }
    JnBorrowMap old = *m;
    m->a = na;
    m->b = nb;
    m->count = nc;
    m->cap = cap;
    m->n = 0;
    for (size_t i = 0; i < old.cap; i++) {
        if (old.a[i] == 0) continue;
        size_t j = jn_bm_slot(m, old.a[i], old.b[i]);
        m->a[j] = old.a[i];
        m->b[j] = old.b[i];
        m->count[j] = old.count[i];
        m->n++;
    }
    free(old.a);
    free(old.b);
    free(old.count);
    return 1;
}

static void jn_bm_free(JnBorrowMap* m) {
    free(m->a);
    free(m->b);
    free(m->count);
    memset(m, 0, sizeof(*m));
}

static int32_t jn_bm_get(JnBorrowMap* m, uintptr_t a, uintptr_t b) {
    if (m->cap == 0) return 0;
    size_t i = jn_bm_slot(m, a, b);
    return m->a[i] == 0 ? 0 : m->count[i];
}

static int jn_bm_add(JnBorrowMap* m, uintptr_t a, uintptr_t b) {
    if ((m->n + 1) * 2 > m->cap && !jn_bm_grow(m)) return 0;
    size_t i = jn_bm_slot(m, a, b);
    if (m->a[i] == 0) {
        m->a[i] = a;
        m->b[i] = b;
        m->count[i] = 0;
        m->n++;
    }
    m->count[i]++;
    return 1;
}

static void jn_bm_remove(JnBorrowMap* m, uintptr_t a, uintptr_t b) {
    if (m->cap == 0) return;
    size_t mask = m->cap - 1;
    size_t i = jn_bm_slot(m, a, b);
    if (m->a[i] == 0) return;
    if (--m->count[i] > 0) return;
    m->a[i] = 0;
    m->b[i] = 0;
    m->n--;
    size_t j = i;
    for (;;) {
        j = (j + 1) & mask;
        if (m->a[j] == 0) break;
        size_t home = (size_t)((jnative_mix(m->a[j]) ^ (jnative_mix(m->b[j]) * 31u)) & mask);
        int between = i <= j ? (home > i && home <= j) : (home > i || home <= j);
        if (between) continue;
        m->a[i] = m->a[j];
        m->b[i] = m->b[j];
        m->count[i] = m->count[j];
        m->a[j] = 0;
        m->b[j] = 0;
        m->count[j] = 0;
        i = j;
    }
}

typedef struct JnRetiredNode {
    void*                 array;
    struct JnRetiredNode* next;
} JnRetiredNode;

typedef struct {
    uintptr_t*      keys;
    JnRetiredNode** heads;
    size_t          cap;
    size_t          n;
} JnRetiredMap;

static __thread JnRetiredMap jnative_retired_map;

static size_t jn_rm_slot(JnRetiredMap* m, uintptr_t key) {
    size_t mask = m->cap - 1;
    size_t i = (size_t)(jnative_mix(key) & mask);
    while (m->keys[i] != 0 && m->keys[i] != key) i = (i + 1) & mask;
    return i;
}

static int jn_rm_grow(JnRetiredMap* m) {
    size_t cap = m->cap == 0 ? 64 : m->cap * 2;
    uintptr_t* keys = (uintptr_t*)calloc(cap, sizeof(uintptr_t));
    JnRetiredNode** heads = (JnRetiredNode**)calloc(cap, sizeof(JnRetiredNode*));
    if (keys == NULL || heads == NULL) {
        free(keys);
        free(heads);
        return 0;
    }
    JnRetiredMap old = *m;
    m->keys = keys;
    m->heads = heads;
    m->cap = cap;
    m->n = 0;
    for (size_t i = 0; i < old.cap; i++) {
        if (old.keys[i] == 0) continue;
        size_t j = jn_rm_slot(m, old.keys[i]);
        m->keys[j] = old.keys[i];
        m->heads[j] = old.heads[i];
        m->n++;
    }
    free(old.keys);
    free(old.heads);
    return 1;
}

static JnRetiredNode* jn_rm_take(JnRetiredMap* m, uintptr_t key) {
    if (m->cap == 0 || m->n == 0) return NULL;
    size_t mask = m->cap - 1;
    size_t i = jn_rm_slot(m, key);
    if (m->keys[i] == 0) return NULL;
    JnRetiredNode* head = m->heads[i];
    m->keys[i] = 0;
    m->heads[i] = NULL;
    m->n--;
    size_t j = i;
    for (;;) {
        j = (j + 1) & mask;
        if (m->keys[j] == 0) break;
        size_t home = (size_t)(jnative_mix(m->keys[j]) & mask);
        int between = i <= j ? (home > i && home <= j) : (home > i || home <= j);
        if (between) continue;
        m->keys[i] = m->keys[j];
        m->heads[i] = m->heads[j];
        m->keys[j] = 0;
        m->heads[j] = NULL;
        i = j;
    }
    return head;
}

static void jnative_free_retired_of(void* owner) {
    JnRetiredNode* n = jn_rm_take(&jnative_retired_map, (uintptr_t)owner);
    while (n != NULL) {
        JnRetiredNode* next = n->next;
        jnative_retired_n--;
        jnative_free_array_rc(n->array);
        jn_obj_free(n);
        n = next;
    }
}

static void jnative_drop_borrows_below(uintptr_t frame, int inclusive) {
    while (jnative_borrow_n > 0) {
        JNativeBorrow* top = &jnative_borrows[jnative_borrow_n - 1];
        if (!(top->frame < frame || (inclusive && top->frame == frame))) break;
        void* owner = top->owner;
        jn_bm_remove(&jnative_borrow_owners, (uintptr_t)owner, 0);
        jn_bm_remove(&jnative_borrow_pairs, (uintptr_t)owner, top->frame);
        jnative_borrow_n--;
        if (jnative_retired_n != 0 && jn_bm_get(&jnative_borrow_owners, (uintptr_t)owner, 0) == 0) {
            jnative_free_retired_of(owner);
        }
    }
}

static int jnative_borrowed(void* owner) {
    return jnative_borrow_n != 0 && jn_bm_get(&jnative_borrow_owners, (uintptr_t)owner, 0) > 0;
}

static void jnative_defer_until_death(void* owner, void* array) {
    JNativeDeathNode* node = (JNativeDeathNode*)__jnative_obj_alloc(sizeof(JNativeDeathNode));
    if (node == NULL) return;
    node->owner = owner;
    node->array = array;
    size_t b = (size_t)(jnative_mix((uintptr_t)owner) & (JN_DEATH_BUCKETS - 1));
    int* lock = jnative_death_locks[b & (JN_DEATH_STRIPES - 1)];
    jn_spin_lock(lock);
    node->next = jnative_death[b];
    __atomic_store_n(&jnative_death[b], node, __ATOMIC_RELEASE);
    __atomic_add_fetch(&jnative_death_live, 1, __ATOMIC_RELEASE);
    jn_spin_unlock(lock);
}

__attribute__((noinline)) void __jnative_borrow_enter(void* owner) {
    if (owner == NULL) return;
    uintptr_t frame = JN_CALLER_FRAME();
    jnative_drop_borrows_below(frame, 0);
    if (jn_bm_get(&jnative_borrow_pairs, (uintptr_t)owner, frame) > 0) return;
    if (jnative_borrow_n == jnative_borrow_cap) {
        int cap = jnative_borrow_cap == 0 ? 16 : jnative_borrow_cap * 2;
        JNativeBorrow* grown = (JNativeBorrow*)realloc(jnative_borrows, (size_t)cap * sizeof(JNativeBorrow));
        if (grown == NULL) return;
        jnative_borrows = grown;
        jnative_borrow_cap = cap;
    }
    if (!jn_bm_add(&jnative_borrow_owners, (uintptr_t)owner, 0)) return;
    if (!jn_bm_add(&jnative_borrow_pairs, (uintptr_t)owner, frame)) {
        jn_bm_remove(&jnative_borrow_owners, (uintptr_t)owner, 0);
        return;
    }
    jnative_borrows[jnative_borrow_n].owner = owner;
    jnative_borrows[jnative_borrow_n].frame = frame;
    jnative_borrow_n++;
}

__attribute__((noinline)) void __jnative_borrow_exit(void) {
    if (jnative_borrow_n == 0 && jnative_retired_n == 0) return;
    uintptr_t frame = JN_CALLER_FRAME();
    jnative_drop_borrows_below(frame, 1);
}

static void jnative_retire(void* owner, void* array) {
    JnRetiredMap* m = &jnative_retired_map;
    if ((m->n + 1) * 2 > m->cap && !jn_rm_grow(m)) return;
    JnRetiredNode* node = (JnRetiredNode*)__jnative_obj_alloc(sizeof(JnRetiredNode));
    if (node == NULL) return;
    size_t i = jn_rm_slot(m, (uintptr_t)owner);
    if (m->keys[i] == 0) {
        m->keys[i] = (uintptr_t)owner;
        m->heads[i] = NULL;
        m->n++;
    }
    node->array = array;
    node->next = m->heads[i];
    m->heads[i] = node;
    jnative_retired_n++;
}

__attribute__((noinline)) void __jnative_replace_array(void* owner, void* old, void* replacement, int32_t mode) {
    if (old == NULL || old == replacement) return;
    if (jn_rc_managed_array(old)) return;
    uintptr_t addr = (uintptr_t)old;
    if (jnative_static_low != 0 && jnative_static_high != 0
        && addr >= jnative_static_low && addr < jnative_static_high) {
        return;
    }
    if (!jn_array_has_storage(old)) return;
    if (!__jnative_release_owner(old)) return;
    uintptr_t frame = JN_CALLER_FRAME();
    jnative_drop_borrows_below(frame, 0);
    if (mode == 0) {
        jnative_defer_until_death(owner, old);
        return;
    }
    if (!jnative_borrowed(owner)) {
        jnative_free_array_rc(old);
        return;
    }
    jnative_retire(owner, old);
}

void __jnative_release_array_field(void* owner, void* array) {
    if (jn_rc_managed_array(array)) jn_rc_static_drop(array);
    else __jnative_replace_array(owner, array, NULL, 1);
}

static void jnative_release_retired(void* owner) {
    int borrowed = jnative_borrowed(owner);
    if (jnative_retired_n != 0 && !borrowed) jnative_free_retired_of(owner);
    if (__atomic_load_n(&jnative_death_live, __ATOMIC_ACQUIRE) == 0) return;
    size_t b = (size_t)(jnative_mix((uintptr_t)owner) & (JN_DEATH_BUCKETS - 1));
    if (__atomic_load_n(&jnative_death[b], __ATOMIC_ACQUIRE) == NULL) return;
    JNativeDeathNode* found = NULL;
    int* lock = jnative_death_locks[b & (JN_DEATH_STRIPES - 1)];
    jn_spin_lock(lock);
    JNativeDeathNode** pp = &jnative_death[b];
    while (*pp != NULL) {
        JNativeDeathNode* n = *pp;
        if (n->owner == owner) {
            *pp = n->next;
            n->next = found;
            found = n;
            __atomic_sub_fetch(&jnative_death_live, 1, __ATOMIC_RELEASE);
        } else {
            pp = &n->next;
        }
    }
    jn_spin_unlock(lock);
    while (found != NULL) {
        JNativeDeathNode* next = found->next;
        if (borrowed) jnative_retire(owner, found->array);
        else jnative_free_array_rc(found->array);
        jn_obj_free(found);
        found = next;
    }
}

static void jnative_release_storage(void* p);

typedef struct JnEbrThread {
    uint64_t epoch;
    int32_t active;
    int32_t used;
    struct JnEbrThread* next;
} JnEbrThread;

typedef struct {
    void* ptr;
    uint64_t epoch;
} JnEbrRetired;

static JnEbrThread*            jn_ebr_threads;
JN_LINE(uint64_t, jn_ebr_global, 2);
#define jn_ebr_global (jn_ebr_global_line.v)
static __thread JnEbrThread*   jn_ebr_self;
static __thread uintptr_t*     jn_ebr_frames;
static __thread int            jn_ebr_frame_n;
static __thread int            jn_ebr_frame_cap;
static __thread JnEbrRetired*  jn_ebr_retired;
static __thread int            jn_ebr_retired_n;
static __thread int            jn_ebr_retired_cap;
static __thread uint32_t       jn_ebr_ticks;
JN_LINE(jn_mutex_t, jn_ebr_orphan_lock, JN_MUTEX_INITIALIZER);
#define jn_ebr_orphan_lock (jn_ebr_orphan_lock_line.v)
static JnEbrRetired*           jn_ebr_orphans;
static int                     jn_ebr_orphans_n;
static int                     jn_ebr_orphans_cap;

static JnEbrThread* jn_ebr_thread(void) {
    JnEbrThread* t = jn_ebr_self;
    if (t != NULL) return t;
    for (t = __atomic_load_n(&jn_ebr_threads, __ATOMIC_ACQUIRE); t != NULL; t = t->next) {
        int32_t expected = 0;
        if (__atomic_compare_exchange_n(&t->used, &expected, 1, 0, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
            jn_ebr_self = t;
            return t;
        }
    }
    t = (JnEbrThread*)calloc(1, sizeof(JnEbrThread));
    if (t == NULL) __jnative_throw_out_of_memory_error_ctx("__jnative_ebr");
    t->used = 1;
    JnEbrThread* head = __atomic_load_n(&jn_ebr_threads, __ATOMIC_ACQUIRE);
    do {
        t->next = head;
    } while (!__atomic_compare_exchange_n(&jn_ebr_threads, &head, t, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE));
    jn_ebr_self = t;
    return t;
}

static void jn_ebr_drop_frames(uintptr_t frame, int inclusive) {
    int w = 0;
    for (int i = 0; i < jn_ebr_frame_n; i++) {
        uintptr_t f = jn_ebr_frames[i];
        if (f < frame || (inclusive && f == frame)) continue;
        jn_ebr_frames[w++] = f;
    }
    jn_ebr_frame_n = w;
}

static void jn_ebr_collect(void) {
    uint64_t g = __atomic_load_n(&jn_ebr_global, __ATOMIC_SEQ_CST);
    int blocked = 0;
    for (JnEbrThread* t = __atomic_load_n(&jn_ebr_threads, __ATOMIC_ACQUIRE); t != NULL; t = t->next) {
        if (__atomic_load_n(&t->active, __ATOMIC_SEQ_CST) && __atomic_load_n(&t->epoch, __ATOMIC_SEQ_CST) != g) {
            blocked = 1;
            break;
        }
    }
    if (!blocked) {
        uint64_t expected = g;
        __atomic_compare_exchange_n(&jn_ebr_global, &expected, g + 1, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
    }
    g = __atomic_load_n(&jn_ebr_global, __ATOMIC_SEQ_CST);
    int w = 0;
    int n = jn_ebr_retired_n;
    JnEbrRetired* due = NULL;
    int due_n = 0;
    for (int i = 0; i < n; i++) {
        JnEbrRetired r = jn_ebr_retired[i];
        if (r.epoch + 2 <= g) {
            if (due == NULL) due = (JnEbrRetired*)malloc((size_t)n * sizeof(JnEbrRetired));
            if (due != NULL) due[due_n++] = r;
            else jn_ebr_retired[w++] = r;
        } else {
            jn_ebr_retired[w++] = r;
        }
    }
    jn_ebr_retired_n = w;
    for (int i = 0; i < due_n; i++) {
        jnative_free_array_rc(due[i].ptr);
    }
    free(due);
    if (__atomic_load_n(&jn_ebr_orphans_n, __ATOMIC_ACQUIRE) == 0) return;
    jn_mutex_lock(&jn_ebr_orphan_lock);
    int on = jn_ebr_orphans_n;
    JnEbrRetired* odue = (JnEbrRetired*)malloc((size_t)on * sizeof(JnEbrRetired));
    int odue_n = 0;
    int ow = 0;
    for (int i = 0; i < on; i++) {
        JnEbrRetired r = jn_ebr_orphans[i];
        if (odue != NULL && r.epoch + 2 <= g) odue[odue_n++] = r;
        else jn_ebr_orphans[ow++] = r;
    }
    __atomic_store_n(&jn_ebr_orphans_n, ow, __ATOMIC_RELEASE);
    jn_mutex_unlock(&jn_ebr_orphan_lock);
    for (int i = 0; i < odue_n; i++) jnative_free_array_rc(odue[i].ptr);
    free(odue);
}

static void jn_ebr_thread_exit(void) {
    JnEbrThread* t = jn_ebr_self;
    jn_ebr_frame_n = 0;
    if (t != NULL) __atomic_store_n(&t->active, 0, __ATOMIC_SEQ_CST);
    if (jn_ebr_retired_n != 0) jn_ebr_collect();
    if (t != NULL) {
        jn_ebr_self = NULL;
        __atomic_store_n(&t->used, 0, __ATOMIC_RELEASE);
    }
    if (jn_ebr_retired_n != 0) {
        jn_mutex_lock(&jn_ebr_orphan_lock);
        int need = jn_ebr_orphans_n + jn_ebr_retired_n;
        if (need > jn_ebr_orphans_cap) {
            int cap = jn_ebr_orphans_cap == 0 ? 64 : jn_ebr_orphans_cap;
            while (cap < need) cap *= 2;
            JnEbrRetired* grown = (JnEbrRetired*)realloc(jn_ebr_orphans, (size_t)cap * sizeof(JnEbrRetired));
            if (grown == NULL) {
                jn_mutex_unlock(&jn_ebr_orphan_lock);
                fprintf(stderr, "jnative: out of memory handing off retired arrays\n");
                abort();
            }
            jn_ebr_orphans = grown;
            jn_ebr_orphans_cap = cap;
        }
        memcpy(jn_ebr_orphans + jn_ebr_orphans_n, jn_ebr_retired, (size_t)jn_ebr_retired_n * sizeof(JnEbrRetired));
        __atomic_store_n(&jn_ebr_orphans_n, need, __ATOMIC_RELEASE);
        jn_mutex_unlock(&jn_ebr_orphan_lock);
    }
    free(jn_ebr_retired);
    jn_ebr_retired = NULL;
    jn_ebr_retired_n = 0;
    jn_ebr_retired_cap = 0;
    free(jn_ebr_frames);
    jn_ebr_frames = NULL;
    jn_ebr_frame_cap = 0;
}

__attribute__((noinline)) void __jnative_ebr_pin(void) {
    uintptr_t frame = JN_CALLER_FRAME();
    JnEbrThread* t = jn_ebr_thread();
    jn_ebr_drop_frames(frame, 0);
    for (int i = jn_ebr_frame_n - 1; i >= 0; i--) {
        if (jn_ebr_frames[i] == frame) return;
    }
    if (jn_ebr_frame_n == jn_ebr_frame_cap) {
        int cap = jn_ebr_frame_cap == 0 ? 16 : jn_ebr_frame_cap * 2;
        uintptr_t* grown = (uintptr_t*)realloc(jn_ebr_frames, (size_t)cap * sizeof(uintptr_t));
        if (grown == NULL) __jnative_throw_out_of_memory_error_ctx("__jnative_ebr_pin");
        jn_ebr_frames = grown;
        jn_ebr_frame_cap = cap;
    }
    jn_ebr_frames[jn_ebr_frame_n++] = frame;
    if (!__atomic_load_n(&t->active, __ATOMIC_RELAXED)) {
        __atomic_store_n(&t->epoch, __atomic_load_n(&jn_ebr_global, __ATOMIC_SEQ_CST), __ATOMIC_SEQ_CST);
        __atomic_store_n(&t->active, 1, __ATOMIC_SEQ_CST);
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
        __atomic_store_n(&t->epoch, __atomic_load_n(&jn_ebr_global, __ATOMIC_SEQ_CST), __ATOMIC_SEQ_CST);
    }
}

__attribute__((noinline)) void __jnative_ebr_unpin(void) {
    JnEbrThread* t = jn_ebr_self;
    if (t == NULL) return;
    uintptr_t frame = JN_CALLER_FRAME();
    jn_ebr_drop_frames(frame, 1);
    if (jn_ebr_frame_n == 0 && __atomic_load_n(&t->active, __ATOMIC_RELAXED)) {
        __atomic_store_n(&t->active, 0, __ATOMIC_SEQ_CST);
        if (jn_ebr_retired_n != 0 && (++jn_ebr_ticks & 63) == 0) jn_ebr_collect();
    }
}

static void jn_ebr_retire(void* p) {
    if (p == NULL || jn_rc_managed_array(p)) return;
    uintptr_t addr = (uintptr_t)p;
    if (jnative_static_low != 0 && jnative_static_high != 0
        && addr >= jnative_static_low && addr < jnative_static_high) {
        return;
    }
    if (!jn_array_has_storage(p)) return;
    if (!__jnative_release_owner(p)) return;
    jn_ebr_thread();
    if (jn_ebr_retired_n == jn_ebr_retired_cap) {
        int cap = jn_ebr_retired_cap == 0 ? 64 : jn_ebr_retired_cap * 2;
        JnEbrRetired* grown = (JnEbrRetired*)realloc(jn_ebr_retired, (size_t)cap * sizeof(JnEbrRetired));
        if (grown == NULL) return;
        jn_ebr_retired = grown;
        jn_ebr_retired_cap = cap;
    }
    jn_ebr_retired[jn_ebr_retired_n].ptr = p;
    jn_ebr_retired[jn_ebr_retired_n].epoch = __atomic_load_n(&jn_ebr_global, __ATOMIC_SEQ_CST);
    jn_ebr_retired_n++;
    if (jn_ebr_retired_n >= 64 && (jn_ebr_retired_n & 31) == 0) jn_ebr_collect();
}

__attribute__((noinline)) void __jnative_ebr_retire_if(int32_t ok, void* old) {
    if (ok) jn_ebr_retire(old);
}

__attribute__((noinline)) void __jnative_ebr_retire_if_same(void* witness, void* old) {
    if (witness == old) jn_ebr_retire(old);
}

__attribute__((noinline)) void __jnative_ebr_retire(void* old) {
    jn_ebr_retire(old);
}

__attribute__((noinline)) void __jnative_ebr_discard_if(int32_t published, void* unpublished) {
    if (published || unpublished == NULL || jn_rc_managed_array(unpublished)) return;
    uintptr_t addr = (uintptr_t)unpublished;
    if (jnative_static_low != 0 && jnative_static_high != 0
        && addr >= jnative_static_low && addr < jnative_static_high) {
        return;
    }
    if (__jnative_release_owner(unpublished)) jnative_free_array_rc(unpublished);
}

#define JN_RC_RETIRED   0x80000000u
#define JN_RC_STACK     0x40000000u
#define JN_RC_CYCLIC    0x20000000u
#define JN_RC_ZCT       0x10000000u
#define JN_RC_IMMORTAL  0x08000000u
#define JN_RC_SEEN      0x04000000u
#define JN_RC_TOUCHED   0x02000000u
#define JN_RC_COUNT     0x01ffffffu

static int jn_stats_on;
static __thread void**  jn_zct;
static __thread size_t  jn_zct_n;
static __thread size_t  jn_zct_cap;
static __thread int     jn_recon_active;
static void**           jn_recon_set;
static size_t           jn_recon_mask;
JN_LINE(uint64_t, jn_stat_zct_pushes, 0);
#define jn_stat_zct_pushes (jn_stat_zct_pushes_line.v)
JN_LINE(uint64_t, jn_stat_zct_consumed, 0);
#define jn_stat_zct_consumed (jn_stat_zct_consumed_line.v)
JN_LINE(uint64_t, jn_stat_recon_runs, 0);
#define jn_stat_recon_runs (jn_stat_recon_runs_line.v)
JN_LINE(uint64_t, jn_stat_recon_freed, 0);
#define jn_stat_recon_freed (jn_stat_recon_freed_line.v)
JN_LINE(uint64_t, jn_stat_recon_kept, 0);
#define jn_stat_recon_kept (jn_stat_recon_kept_line.v)
JN_LINE(uint64_t, jn_stat_recon_waits, 0);
#define jn_stat_recon_waits (jn_stat_recon_waits_line.v)

static void jn_zct_append(void* p) {
    if (jn_zct_n == jn_zct_cap) {
        size_t cap = jn_zct_cap == 0 ? 4096 : jn_zct_cap * 2;
        void** grown = (void**)realloc(jn_zct, cap * sizeof(void*));
        if (grown == NULL) {
            fprintf(stderr, "jnative: out of memory growing the zero-count table\n");
            abort();
        }
        jn_zct = grown;
        jn_zct_cap = cap;
    }
    jn_zct[jn_zct_n++] = p;
    if (jn_stats_on) __atomic_add_fetch(&jn_stat_zct_pushes, 1, __ATOMIC_RELAXED);
}

static int jn_recon_held(void* p) {
    if (jn_recon_set == NULL) return 1;
    size_t mask = jn_recon_mask;
    for (size_t i = (size_t)jnative_mix((uintptr_t)p) & mask;; i = (i + 1) & mask) {
        void* k = jn_recon_set[i];
        if (k == p) return 1;
        if (k == NULL) return 0;
    }
}
#define JN_RC_REF_ARRAY 1
#define JN_RC_REFERENCE 2
#define JN_RC_ARB       8
#define JN_RC_SOFT      32
#define JN_RC_IS_ARRAY  64
#define JN_RC_SLOTS     262144
#define JN_WEAK_BUCKETS 65536

typedef struct {
    int32_t          offset;
    int32_t          flags;
    const int32_t*   fields;
    const int32_t*   weak;
    size_t           size;
    int32_t          arbslot;
    const int32_t*   acyclic;
    void*            stateless_lambda;
} JnRcInfo;

typedef struct JnWeakNode {
    void*              referent;
    jn_ref_t*          slot;
    struct JnWeakNode* next;
} JnWeakNode;

static void*      jn_rc_keys[JN_RC_SLOTS];
static JnRcInfo*  jn_rc_vals[JN_RC_SLOTS];
static jn_mutex_t jn_rc_lock = JN_MUTEX_INITIALIZER;
static JnRcInfo   jn_rc_plain = { -1, 0, NULL, NULL, 0, -1 };
static JnRcInfo   jn_rc_plain_array = { -1, JN_RC_IS_ARRAY, NULL, NULL, 0, -1 };
static JnWeakNode* jn_weak[JN_WEAK_BUCKETS];
#define JN_WEAK_STRIPES 256
static jn_mutex_t jn_weak_locks[JN_WEAK_STRIPES] = { [0 ... JN_WEAK_STRIPES - 1] = JN_MUTEX_INITIALIZER };

static inline void jn_spin_pause(unsigned attempt) {
    if (attempt < 32) {
#if defined(__x86_64__) || defined(__i386__)
        __builtin_ia32_pause();
        return;
#elif defined(__aarch64__)
        __asm__ volatile("yield");
        return;
#endif
    }
    jn_yield();
}

static void jn_spin_lock(int* lock) {
    while (__atomic_exchange_n(lock, 1, __ATOMIC_ACQUIRE)) {
        for (unsigned i = 0; __atomic_load_n(lock, __ATOMIC_RELAXED); i++) jn_spin_pause(i);
    }
}

static void jn_spin_unlock(int* lock) {
    __atomic_store_n(lock, 0, __ATOMIC_RELEASE);
}

static void jn_rc_array_drop(void* p);

static void jn_rc_array_unregister(void* p) {
    jn_rc_array_drop(p);
}

static uint32_t* jn_rc_array_word(void* p) {
    int32_t f = __atomic_load_n((int32_t*)((char*)p + JAVA_ARR_ELEM_SIZE_OFFSET), __ATOMIC_ACQUIRE);
    return (f & JAVA_ARR_FLAG_MANAGED) ? (uint32_t*)((char*)p + JAVA_ARR_RC_OFFSET) : NULL;
}

static int jn_rc_array_add(void* p, uint32_t state) {
    int32_t* fp = (int32_t*)((char*)p + JAVA_ARR_ELEM_SIZE_OFFSET);
    __atomic_store_n((uint32_t*)((char*)p + JAVA_ARR_RC_OFFSET), state, __ATOMIC_RELAXED);
    __atomic_fetch_or(fp, (int32_t)JAVA_ARR_FLAG_MANAGED, __ATOMIC_RELEASE);
    return 1;
}

static void jn_rc_array_drop(void* p) {
    int32_t* fp = (int32_t*)((char*)p + JAVA_ARR_ELEM_SIZE_OFFSET);
    int32_t f = __atomic_load_n(fp, __ATOMIC_ACQUIRE);
    if (!(f & JAVA_ARR_FLAG_MANAGED)) return;
    __atomic_fetch_and(fp, (int32_t)~JAVA_ARR_FLAG_MANAGED, __ATOMIC_RELEASE);
    __atomic_store_n((uint32_t*)((char*)p + JAVA_ARR_RC_OFFSET), 0, __ATOMIC_RELAXED);
}

static JnRcInfo* jn_rc_info(void* key);
static int jn_rc_in_static(void* p);

static int jn_rc_managed_array(void* p) {
    if (p == NULL || jn_rc_in_static(p)) return 0;
    void* klass = jn_obj_class(p);
    if (klass == NULL || !(jn_rc_info(klass)->flags & JN_RC_IS_ARRAY)) return 0;
    return jn_rc_array_word(p) != NULL;
}

jn_ref_t* __jnative_referent_slot(void* ref) {
    return (jn_ref_t*)((char*)ref + JN_OFF(Reference_referent));
}

static int jn_rc_in_static(void* p) {
    uintptr_t addr = (uintptr_t)p;
    return jnative_static_low != 0 && jnative_static_high != 0
        && addr >= jnative_static_low && addr < jnative_static_high;
}

static size_t jn_rc_symbol(char* out, size_t cap, const char* prefix, const char* name) {
    size_t pos = 0;
    for (const char* c = prefix; *c != '\0'; c++) {
        if (pos + 1 >= cap) return 0;
        out[pos++] = *c;
    }
    for (const char* c = name; *c != '\0'; c++) {
        if (pos + 1 >= cap) return 0;
        char ch = *c;
        int keep = (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9') || ch == '_' || ch == '$';
        out[pos++] = keep ? ch : '_';
    }
    out[pos] = '\0';
    return pos;
}

typedef struct {
    const char* name;
    const void* addr;
} JnRcIndexEntry;

static const JnRcIndexEntry* jn_rc_index;
static uint64_t jn_rc_index_mask;
static int jn_rc_index_state;

static void* jn_rc_sym(const char* name) {
    int state = __atomic_load_n(&jn_rc_index_state, __ATOMIC_ACQUIRE);
    if (state == 0) {
        const JnRcIndexEntry* index = (const JnRcIndexEntry*)jn_dlsym_default("__jnative_rc_index");
        const uint64_t* mask = (const uint64_t*)jn_dlsym_default("__jnative_rc_index_mask");
        state = 2;
        if (index != NULL && mask != NULL) {
            __atomic_store_n(&jn_rc_index, index, __ATOMIC_RELAXED);
            __atomic_store_n(&jn_rc_index_mask, *mask, __ATOMIC_RELAXED);
            state = 1;
        }
        __atomic_store_n(&jn_rc_index_state, state, __ATOMIC_RELEASE);
    }
    if (state == 2) return jn_dlsym_default(name);
    const JnRcIndexEntry* index = __atomic_load_n(&jn_rc_index, __ATOMIC_RELAXED);
    uint64_t mask = __atomic_load_n(&jn_rc_index_mask, __ATOMIC_RELAXED);
    uint32_t h = 0x811C9DC5u;
    for (const unsigned char* c = (const unsigned char*)name; *c != '\0'; c++) {
        h ^= *c;
        h *= 0x01000193u;
    }
    for (uint64_t i = h & mask, n = 0; n <= mask; i = (i + 1) & mask, n++) {
        const char* entry = index[i].name;
        if (entry == NULL) return NULL;
        if (strcmp(entry, name) == 0) return (void*)index[i].addr;
    }
    return NULL;
}

static JnRcInfo* jn_rc_resolve(void* key) {
    char symbol[1100];
    if (__jnative_is_class_mirror(key)) {
        ReflectionClass* m = (ReflectionClass*)key;
        if (m->cname == NULL) return &jn_rc_plain_array;
        int32_t flags = 0;
        if (jn_rc_symbol(symbol, sizeof(symbol), "__jnative_rcarray_", m->cname) && jn_rc_sym(symbol) != NULL) {
            flags |= JN_RC_REF_ARRAY;
        }
        if (jn_rc_symbol(symbol, sizeof(symbol), "__jnative_arbarray_", m->cname) && jn_rc_sym(symbol) != NULL) {
            flags |= JN_RC_ARB | JN_RC_REF_ARRAY;
        }
        if (flags == 0) return &jn_rc_plain_array;
        JnRcInfo* info = (JnRcInfo*)calloc(1, sizeof(JnRcInfo));
        if (info == NULL) return &jn_rc_plain_array;
        info->offset = -1;
        info->arbslot = -1;
        info->flags = flags | JN_RC_IS_ARRAY;
        return info;
    }
    JNativeVTable* vt = (JNativeVTable*)key;
    if (vt->name == NULL) return &jn_rc_plain;
    JnRcInfo* info = (JnRcInfo*)calloc(1, sizeof(JnRcInfo));
    if (info == NULL) return &jn_rc_plain;
    info->offset = -1;
    info->arbslot = -1;
    if (jn_rc_symbol(symbol, sizeof(symbol), "__jnative_arbslot_", vt->name)) {
        const int32_t* slot = (const int32_t*)jn_rc_sym(symbol);
        if (slot != NULL) info->arbslot = *slot;
    }
    if (jn_rc_symbol(symbol, sizeof(symbol), "__jnative_rcoff_", vt->name)) {
        const int32_t* off = (const int32_t*)jn_rc_sym(symbol);
        if (off != NULL) info->offset = OBJECT_RC_OFFSET;
    }
    if (jn_rc_symbol(symbol, sizeof(symbol), "__jnative_rcfields_", vt->name)) {
        info->fields = (const int32_t*)jn_rc_sym(symbol);
    }
    if (jn_rc_symbol(symbol, sizeof(symbol), "__jnative_rcweak_", vt->name)) {
        info->weak = (const int32_t*)jn_rc_sym(symbol);
    }
    if (jn_rc_symbol(symbol, sizeof(symbol), "__jnative_rcacyclic_", vt->name)) {
        info->acyclic = (const int32_t*)jn_rc_sym(symbol);
    }
    if (jn_rc_symbol(symbol, sizeof(symbol), "__jnative_arb_", vt->name) && jn_rc_sym(symbol) != NULL) {
        info->flags |= JN_RC_ARB;
    }
    ReflectionClass* own = jnative_class_by_name(vt->name);
    if (own != NULL && own->object_size > 0) info->size = (size_t)own->object_size;
    for (ReflectionClass* c = own; c != NULL; c = c->superclass) {
        if (c->cname != NULL && strcmp(c->cname, "java/lang/ref/SoftReference") == 0) {
            info->flags |= JN_RC_SOFT;
        }
        if (c->cname != NULL && strcmp(c->cname, "java/lang/ref/Reference") == 0) {
            info->flags |= JN_RC_REFERENCE;
            break;
        }
    }
    if (info->offset < 0 && info->fields == NULL && info->weak == NULL && info->flags == 0) {
        free(info);
        return &jn_rc_plain;
    }
    return info;
}

static JnRcInfo* jn_rc_info_slow(void* key);
JN_LINE(void*, jn_rc_class_vt, 0);
#define jn_rc_class_vt (jn_rc_class_vt_line.v)
#define JN_RC_MCACHE 1024
static __thread struct {
    void* key;
    JnRcInfo* info;
} jn_rc_mcache[JN_RC_MCACHE];

static JnRcInfo* jn_rc_info_miss(void* key) {
    void* cv = __atomic_load_n(&jn_rc_class_vt, __ATOMIC_ACQUIRE);
    if (cv == NULL) {
        cv = jn_dlsym_default("vtable_java_lang_Class");
        if (cv == NULL) cv = (void*)1;
        __atomic_store_n(&jn_rc_class_vt, cv, __ATOMIC_RELEASE);
    }
    if (cv != (void*)1 && jn_obj_class(key) != cv) {
        JNativeVTable* vt = (JNativeVTable*)key;
        JnRcInfo* cached = (JnRcInfo*)__atomic_load_n(&vt->rc_cache, __ATOMIC_ACQUIRE);
        if (cached != NULL) return cached;
        cached = jn_rc_info_slow(key);
        __atomic_store_n(&vt->rc_cache, (void*)cached, __ATOMIC_RELEASE);
        return cached;
    }
    return jn_rc_info_slow(key);
}

static inline JnRcInfo* jn_rc_info(void* key) {
    // Both vtables and array mirrors are stable class identities. A hit
    // avoids decoding the class of the key and following its cache pointer.
    if (key == NULL) return &jn_rc_plain;
    uintptr_t addr = (uintptr_t)key;
    size_t slot = ((addr >> 4) ^ (addr >> 12)) & (JN_RC_MCACHE - 1);
    if (jn_rc_mcache[slot].key == key) return jn_rc_mcache[slot].info;
    JnRcInfo* info = jn_rc_info_miss(key);
    jn_rc_mcache[slot].info = info;
    jn_rc_mcache[slot].key = key;
    return info;
}

static JnRcInfo* jn_rc_info_slow(void* key) {
    size_t mask = JN_RC_SLOTS - 1;
    size_t start = (size_t)(jnative_mix((uintptr_t)key) & mask);
    size_t i = start;
    for (size_t probe = 0; probe < JN_RC_SLOTS; probe++, i = (i + 1) & mask) {
        void* k = __atomic_load_n(&jn_rc_keys[i], __ATOMIC_ACQUIRE);
        if (k == key) return __atomic_load_n(&jn_rc_vals[i], __ATOMIC_RELAXED);
        if (k == NULL) break;
    }
    JnRcInfo* info = jn_rc_resolve(key);
    jn_mutex_lock(&jn_rc_lock);
    i = start;
    for (size_t probe = 0; probe < JN_RC_SLOTS; probe++, i = (i + 1) & mask) {
        void* k = __atomic_load_n(&jn_rc_keys[i], __ATOMIC_ACQUIRE);
        if (k == key) {
            JnRcInfo* existing = __atomic_load_n(&jn_rc_vals[i], __ATOMIC_RELAXED);
            jn_mutex_unlock(&jn_rc_lock);
            if (info != &jn_rc_plain && info != &jn_rc_plain_array && info != existing) free(info);
            return existing;
        }
        if (k != NULL) continue;
        __atomic_store_n(&jn_rc_vals[i], info, __ATOMIC_RELAXED);
        __atomic_store_n(&jn_rc_keys[i], key, __ATOMIC_RELEASE);
        break;
    }
    jn_mutex_unlock(&jn_rc_lock);
    return info;
}

static inline JnRcInfo* jn_rc_of(void* p) {
    if (p == NULL || jn_rc_in_static(p)) return NULL;
    void* vt = jn_obj_class(p);
    if (vt == NULL) return NULL;
    return jn_rc_info(vt);
}

typedef struct {
    JnRcInfo* info;
    uint32_t* word;
} JnRcRef;

static inline int jn_rc_get_known(void* p, JnRcInfo* info, JnRcRef* r) {
    r->info = info;
    r->word = NULL;
    if (r->info == NULL) return 0;
    if (r->info->offset >= 0) {
        r->word = (uint32_t*)((char*)p + r->info->offset);
        return 1;
    }
    if (!(r->info->flags & JN_RC_IS_ARRAY)) return 0;
    r->word = jn_rc_array_word(p);
    return r->word != NULL;
}

static inline __attribute__((always_inline)) int jn_rc_get(void* p, JnRcRef* r) {
    return jn_rc_get_known(p, jn_rc_of(p), r);
}

static inline int jn_rc_ref_tracked(JnRcRef* r) {
    return r->word != NULL && (r->info->flags & JN_RC_ARB) != 0
        && (__atomic_load_n(r->word, __ATOMIC_ACQUIRE) & JN_RC_CYCLIC) != 0;
}

static uint32_t* jn_rc_word_locked(void* p) {
    JnRcRef r;
    jn_rc_get(p, &r);
    return r.word;
}

static size_t jn_weak_bucket(void* referent) {
    return (size_t)(jnative_mix((uintptr_t)referent) & (JN_WEAK_BUCKETS - 1));
}

/* All registry operations and promotions share the lock with the hold snapshot. */
static void jn_weak_clear_locked(void* referent) {
    JnWeakNode** link = &jn_weak[jn_weak_bucket(referent)];
    while (*link != NULL) {
        JnWeakNode* node = *link;
        if (node->referent == referent) {
            jn_ref_put_rel(node->slot, NULL);
            *link = node->next;
            free(node);
        } else {
            link = &node->next;
        }
    }
}

static jn_mutex_t* jn_weak_lock_of(void* referent) {
    return referent == NULL ? NULL : &jn_weak_locks[jn_weak_bucket(referent) & (JN_WEAK_STRIPES - 1)];
}

static void jn_weak_lock2(jn_mutex_t* a, jn_mutex_t* b) {
    if (a == b) b = NULL;
    if (a != NULL && b != NULL && b < a) {
        jn_mutex_t* t = a;
        a = b;
        b = t;
    }
    if (a != NULL) jn_mutex_lock(a);
    if (b != NULL) jn_mutex_lock(b);
}

static void jn_weak_unlock2(jn_mutex_t* a, jn_mutex_t* b) {
    if (a == b) b = NULL;
    if (b != NULL) jn_mutex_unlock(b);
    if (a != NULL) jn_mutex_unlock(a);
}

static void* jn_weak_lock_slot(jn_ref_t* slot, void* x, jn_mutex_t** la, jn_mutex_t** lb) {
    for (;;) {
        void* old = jn_ref_get_acq(slot);
        jn_mutex_t* a = jn_weak_lock_of(old);
        jn_mutex_t* b = jn_weak_lock_of(x);
        jn_weak_lock2(a, b);
        if (jn_ref_get_acq(slot) == old) {
            *la = a;
            *lb = b;
            return old;
        }
        jn_weak_unlock2(a, b);
    }
}

static void jn_weak_clear(void* referent) {
    if (__atomic_load_n(&jn_weak[jn_weak_bucket(referent)], __ATOMIC_ACQUIRE) == NULL) return;
    jn_mutex_t* m = jn_weak_lock_of(referent);
    jn_mutex_lock(m);
    jn_weak_clear_locked(referent);
    jn_mutex_unlock(m);
}

static JnWeakNode* jn_weak_node(jn_ref_t* slot, void* referent) {
    if (referent == NULL || jn_rc_word_locked(referent) == NULL) return NULL;
    JnWeakNode* node = (JnWeakNode*)malloc(sizeof(JnWeakNode));
    if (node == NULL) __jnative_throw_out_of_memory_error_ctx("weak reference");
    node->slot = slot;
    node->referent = referent;
    return node;
}

static void jn_weak_put_locked(jn_ref_t* slot, void* referent, JnWeakNode* node) {
    void* old = jn_ref_get_acq(slot);
    if (old != NULL) {
        JnWeakNode** link = &jn_weak[jn_weak_bucket(old)];
        while (*link != NULL) {
            JnWeakNode* item = *link;
            if (item->slot == slot) {
                *link = item->next;
                free(item);
                break;
            }
            link = &item->next;
        }
    }
    if (node != NULL) {
        size_t b = jn_weak_bucket(referent);
        node->next = jn_weak[b];
        __atomic_store_n(&jn_weak[b], node, __ATOMIC_RELEASE);
    }
    jn_ref_put_rel(slot, referent);
}

void __jnative_weak_store_ref(void* addr, void* referent) {
    jn_ref_t* slot = (jn_ref_t*)addr;
    JnWeakNode* node = jn_weak_node(slot, referent);
    jn_mutex_t* a;
    jn_mutex_t* b;
    jn_weak_lock_slot(slot, referent, &a, &b);
    jn_weak_put_locked(slot, referent, node);
    jn_weak_unlock2(a, b);
}

void __jnative_rc_store_ref(void* slot, void* value, void* self);

static int jn_stats_on;
static uint64_t jn_stats_soft;

int32_t __jnative_referent_is_soft(void* ref) {
    JnRcInfo* info = ref == NULL ? NULL : jn_rc_of(ref);
    return info != NULL && (info->flags & JN_RC_SOFT) != 0;
}

void __jnative_referent_store(void* ref, void* value) {
    if (ref == NULL) return;
    jn_ref_t* slot = __jnative_referent_slot(ref);
    if (__jnative_referent_is_soft(ref)) {
        if (jn_stats_on && value != NULL) __atomic_add_fetch(&jn_stats_soft, 1, __ATOMIC_RELAXED);
        __jnative_rc_store_ref(slot, value, NULL);
        return;
    }
    __jnative_weak_store_ref(slot, value);
}

void __jnative_weak_forget(void* ref) {
    __jnative_referent_store(ref, NULL);
}

static void jn_hold_assign(void** hold, void* counted);
static int jn_rc_try_inc(void* p);

static int jn_rc_mark_seen(void* p) {
    uint32_t* word = jn_rc_word_locked(p);
    if (word == NULL) return 1;
    uint32_t w = __atomic_load_n(word, __ATOMIC_SEQ_CST);
    for (;;) {
        if (w & JN_RC_RETIRED) return 0;
        if (w & (JN_RC_SEEN | JN_RC_STACK | JN_RC_IMMORTAL)) return 1;
        if (__atomic_compare_exchange_n(word, &w, w | JN_RC_SEEN, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)) return 1;
    }
}

void* __jnative_weak_load_ref(void* slot, void** hold) {
    jn_mutex_t* a;
    jn_mutex_t* b;
    void* value = jn_weak_lock_slot((jn_ref_t*)slot, NULL, &a, &b);
    if (value != NULL && !jn_rc_mark_seen(value)) value = NULL;
    jn_weak_unlock2(a, b);
    jn_hold_assign(hold, value);
    return value;
}

int32_t __jnative_weak_cas_ref(void* addr, void* expected, void* x) {
    jn_ref_t* slot = (jn_ref_t*)addr;
    JnWeakNode* node = jn_weak_node(slot, x);
    jn_mutex_t* a;
    jn_mutex_t* b;
    int ok = jn_weak_lock_slot(slot, x, &a, &b) == expected;
    if (ok) jn_weak_put_locked(slot, x, node);
    jn_weak_unlock2(a, b);
    if (!ok) free(node);
    return ok;
}

void* __jnative_weak_exchange_ref(void* addr, void* expected, void* x, int32_t conditional, void** hold) {
    jn_ref_t* slot = (jn_ref_t*)addr;
    JnWeakNode* node = jn_weak_node(slot, x);
    jn_mutex_t* a;
    jn_mutex_t* b;
    void* witness = jn_weak_lock_slot(slot, x, &a, &b);
    if (witness != NULL && !jn_rc_mark_seen(witness)) witness = NULL;
    int swap = !conditional || witness == expected;
    if (swap) jn_weak_put_locked(slot, x, node);
    jn_weak_unlock2(a, b);
    if (!swap) free(node);
    if (hold != NULL) jn_hold_assign(hold, witness);
    return witness;
}

static int jn_rc_offset_weak(JnRcInfo* info, int64_t offset) {
    if (info == NULL || info->weak == NULL) return 0;
    for (int32_t i = 1; i <= info->weak[0]; i++) {
        if ((int64_t)info->weak[i] == offset) return 1;
    }
    return 0;
}

int32_t __jnative_ref_slot_weak(void* obj, void* slot) {
    if (obj == NULL || slot == NULL) return 0;
    return jn_rc_offset_weak(jn_rc_of(obj), (int64_t)((char*)slot - (char*)obj));
}

void __jnative_referent_store(void* ref, void* value);

void __jnative_ref_store(void* obj, void* slot, void* x) {
    JnRcInfo* owner = obj == NULL ? NULL : jn_rc_of(obj);
    if (owner != NULL && (owner->flags & JN_RC_REFERENCE) && slot == (void*)__jnative_referent_slot(obj)) {
        __jnative_referent_store(obj, x);
        return;
    }
    if (obj != NULL && slot != NULL && jn_rc_offset_weak(owner, (int64_t)((char*)slot - (char*)obj))) {
        __jnative_weak_store_ref(slot, x);
        return;
    }
    jn_ref_acquire_at(obj, slot, x);
    void* old = jn_ref_xchg(slot, x);
    jn_ref_release_at(obj, slot, old);
}

static JnLife* jn_life_for(void* p, JnRcInfo* info) {
    if (!jn_obj_in_heap(p)) return NULL;
    if (!info) info = jn_rc_of(p);
    if (info && (info->flags & JN_RC_IS_ARRAY)) p = jn_array_base(p);
    if (!jn_obj_in_heap(p)) return NULL;
    size_t cell = ((uintptr_t)p - jn_obj_lo) >> 4;
    uint32_t site = __atomic_load_n(&jn_site_of[cell], __ATOMIC_ACQUIRE);
    return site ? __atomic_load_n(&jn_sites[site - 1].life, __ATOMIC_ACQUIRE) : NULL;
}

static int jn_rc_word_inc(void* p, uint32_t* word) {
    uint32_t w = __atomic_load_n(word, __ATOMIC_RELAXED);
    for (;;) {
        if (w & (JN_RC_STACK | JN_RC_IMMORTAL)) return 1;
        if (w & JN_RC_RETIRED) return 0;
        int saturated = (w & JN_RC_COUNT) == JN_RC_COUNT;
        uint32_t next = saturated ? w | JN_RC_IMMORTAL : w + 1;
        if (__atomic_compare_exchange_n(word, &w, next, 1, __ATOMIC_SEQ_CST, __ATOMIC_RELAXED)) {
            if (jn_birth && !saturated) {
                JnLife* life = jn_life_for(p, NULL);
                if (life) __atomic_add_fetch(&life->inc, 1, __ATOMIC_RELAXED);
            }
            return saturated ? 1 : 2;
        }
    }
}

struct JnArbNode;
static struct JnArbNode* jn_arb_find(void* obj);
static struct JnArbNode* jn_arb_find_known(void* obj, JnRcInfo* info);
static int jn_arb_tracked(void* p);
static void jn_arb_root_zero_locked(void* p, uint32_t* word, JnRcInfo* info);
static void jn_arb_forget(void* obj);
static int jn_arb_forget_deferred(void* obj);
static void jn_arb_forget_flush(void);
static void jn_arb_thread_exit(void);
static void jn_arb_read_enter(void);
static void jn_arb_read_exit(void);
static void jn_arb_slow_all(void);
static void jn_arb_slow_flush(void);
static void jn_rc_release_now(void* p);
static void jn_rc_release_known(void* p, JnRcInfo* info);

static int jn_rc_claim_zero(void* p, uint32_t* word) {
    uint32_t w = __atomic_load_n(word, __ATOMIC_SEQ_CST);
    for (;;) {
        if (w & (JN_RC_COUNT | JN_RC_STACK | JN_RC_IMMORTAL | JN_RC_RETIRED | JN_RC_ZCT)) return 0;
        if (!jn_recon_active || (w & (JN_RC_SEEN | JN_RC_TOUCHED)) || jn_recon_held(p)) {
            uint32_t next = (w | JN_RC_ZCT) & ~(JN_RC_SEEN | JN_RC_TOUCHED);
            if (__atomic_compare_exchange_n(word, &w, next, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)) {
                jn_zct_append(p);
                return 0;
            }
            continue;
        }
        if (__atomic_compare_exchange_n(word, &w, (w & JN_RC_CYCLIC) | JN_RC_RETIRED, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)) return 1;
    }
}

static void jn_rc_unretire(uint32_t* word) {
    __atomic_and_fetch(word, ~JN_RC_RETIRED, __ATOMIC_SEQ_CST);
}

static int jn_rc_try_inc(void* p) {
    uint32_t* word = jn_rc_word_locked(p);
    return word == NULL ? 1 : jn_rc_word_inc(p, word);
}

static void jn_rc_inc_locked(void* p) {
    uint32_t* word = p == NULL ? NULL : jn_rc_word_locked(p);
    if (word != NULL) jn_rc_word_inc(p, word);
}

static void jn_rc_touch(uint32_t* word) {
    if (jn_recon_active) return;
    if (!(__atomic_load_n(word, __ATOMIC_RELAXED) & JN_RC_TOUCHED)) __atomic_fetch_or(word, JN_RC_TOUCHED, __ATOMIC_SEQ_CST);
}

static inline int jn_rc_commit_drop(uint32_t* word, uint32_t* w, uint32_t next, JnLife* life) {
    int counted = (*w & JN_RC_COUNT) != 0;
    if (!__atomic_compare_exchange_n(word, w, next, 1, __ATOMIC_SEQ_CST, __ATOMIC_RELAXED)) return 0;
    if (life && counted) __atomic_add_fetch(&life->dec, 1, __ATOMIC_RELAXED);
    return 1;
}

static void jn_rc_dec_ref(void* p, JnRcRef* r) {
    // Resolve the stable counter before publishing the last decrement.
    JnLife* life = jn_birth ? jn_life_for(p, r->info) : NULL;
    uint32_t* word = r->word;
    int tracked = jn_rc_ref_tracked(r);
    uint32_t w = __atomic_load_n(word, __ATOMIC_RELAXED);
    for (;;) {
        if (w & (JN_RC_IMMORTAL | JN_RC_STACK | JN_RC_RETIRED)) return;
        uint32_t next;
        if (w & JN_RC_COUNT) {
            next = w - 1;
            if (!jn_recon_active) next |= JN_RC_TOUCHED;
            if (next & JN_RC_COUNT) {
                if (jn_rc_commit_drop(word, &w, next, life)) return;
                continue;
            }
        } else {
            next = w;
        }
        if (next & JN_RC_ZCT) {
            if (next == w || jn_rc_commit_drop(word, &w, next, life)) return;
            continue;
        }
        if (jn_recon_active && !(next & (JN_RC_SEEN | JN_RC_TOUCHED)) && !jn_recon_held(p)) {
            if (tracked) {
                jn_arb_read_enter();
                if (next != w && !jn_rc_commit_drop(word, &w, next, life)) {
                    jn_arb_read_exit();
                    continue;
                }
                jn_arb_root_zero_locked(p, word, r->info);
                jn_arb_read_exit();
                return;
            }
            if (jn_rc_commit_drop(word, &w, (next & JN_RC_CYCLIC) | JN_RC_RETIRED, life)) {
                jn_rc_release_known(p, r->info);
                return;
            }
            continue;
        }
        uint32_t queued = (next | JN_RC_ZCT) & ~(JN_RC_SEEN | JN_RC_TOUCHED);
        if (jn_rc_commit_drop(word, &w, queued, life)) {
            jn_zct_append(p);
            return;
        }
    }
}

static void jn_rc_dec_now(void* p) {
    JnRcRef r;
    if (jn_rc_get(p, &r)) jn_rc_dec_ref(p, &r);
}

static void jn_zct_note(void* p) {
    JnRcRef r;
    if (!jn_rc_get(p, &r)) return;
    uint32_t w = __atomic_load_n(r.word, __ATOMIC_RELAXED);
    if (w & (JN_RC_COUNT | JN_RC_ZCT | JN_RC_STACK | JN_RC_IMMORTAL | JN_RC_RETIRED)) return;
    if (jn_rc_ref_tracked(&r) && jn_arb_find_known(p, r.info) != NULL) return;
    for (;;) {
        if (w & (JN_RC_COUNT | JN_RC_ZCT | JN_RC_STACK | JN_RC_IMMORTAL | JN_RC_RETIRED)) return;
        uint32_t next = (w | JN_RC_ZCT) & ~(JN_RC_SEEN | JN_RC_TOUCHED);
        if (__atomic_compare_exchange_n(r.word, &w, next, 1, __ATOMIC_SEQ_CST, __ATOMIC_RELAXED)) {
            jn_zct_append(p);
            return;
        }
    }
}

void __jnative_rc_inc(void* p) {
    if (p != NULL) jn_rc_inc_locked(p);
}

void __jnative_rc_temp_dead(void* p) {
    if (p != NULL) jn_zct_note(p);
}

void __jnative_rc_pin(void* p) {
    uint32_t* word = p == NULL ? NULL : jn_rc_word_locked(p);
    if (word != NULL && !(__atomic_load_n(word, __ATOMIC_RELAXED) & JN_RC_STACK)) {
        __atomic_fetch_or(word, JN_RC_IMMORTAL, __ATOMIC_SEQ_CST);
    }
}

static __thread uintptr_t jn_stack_lo;
static __thread uintptr_t jn_stack_hi;

static int jn_on_own_stack(const void* p) {
    if (jn_stack_hi == 0) {
        uintptr_t lo = UINTPTR_MAX;
        uintptr_t hi = UINTPTR_MAX;
#if defined(_WIN32)
        ULONG_PTR low = 0;
        ULONG_PTR high = 0;
        GetCurrentThreadStackLimits(&low, &high);
        if (high > low) {
            lo = (uintptr_t)low;
            hi = (uintptr_t)high;
        }
#elif defined(__APPLE__)
        pthread_t self = pthread_self();
        uintptr_t top = (uintptr_t)pthread_get_stackaddr_np(self);
        size_t size = pthread_get_stacksize_np(self);
        if (top > size) {
            lo = top - size;
            hi = top;
        }
#else
        pthread_attr_t attr;
        if (pthread_getattr_np(pthread_self(), &attr) == 0) {
            void* addr = NULL;
            size_t size = 0;
            if (pthread_attr_getstack(&attr, &addr, &size) == 0 && addr != NULL && size > 0) {
                lo = (uintptr_t)addr;
                hi = (uintptr_t)addr + size;
            }
            pthread_attr_destroy(&attr);
        }
#endif
        jn_stack_lo = lo;
        jn_stack_hi = hi;
    }
    uintptr_t a = (uintptr_t)p;
    return a >= jn_stack_lo && a < jn_stack_hi;
}

void __jnative_rc_capture(void* closure, void* value) {
    if (value == NULL) return;
    if (jn_on_own_stack(value)) {
        __jnative_rc_pin(closure);
        return;
    }
    jn_ref_acquire(closure, value);
}

#define JN_HOLD_CHUNK 32768

typedef struct JnHoldChunk {
    void**              slots;
    size_t              cap;
    size_t              top;
    struct JnHoldChunk* next;
} JnHoldChunk;

typedef struct JnStackDrop {
    void* object;
    struct JnStackDrop* next;
} JnStackDrop;

// Only lists proven private by the compiler register a buffer. Allocate it in
// the caller's arena: grow() and the constructor both return before the list dies.
#define JN_LIST_INLINE_LENGTH 10
typedef struct JnFrameList {
    JnStackDrop drop;
    struct JnFrameList* previous;
    void* buffer;
    _Alignas(16) unsigned char storage[JAVA_ARR_HDR + JN_LIST_INLINE_LENGTH * sizeof(jn_ref_t)];
} JnFrameList;
static __thread JnFrameList* jn_frame_lists;

typedef struct {
    JnHoldChunk* chunk;
    size_t       start;
    int32_t      n;
    void**       holds;
    JnStackDrop* drops;
    void**       pinned;
    int32_t      pinned_n;
    int32_t      pinned_cap;
    int32_t      native;
    void*        arena;
    uintptr_t    arena_top;
} JnHoldFrame;

#define JN_TS_RUNNING  0
#define JN_TS_NATIVE   1
#define JN_TS_SCANNING 2
#define JN_ZCT_BATCH   65536
#define JN_ZCT_HANDOFF 4096

typedef struct JnHoldThread {
    JnHoldChunk*         first;
    void*                ret;
    void*                loading;
    int                  live;
    struct JnHoldThread* next;
    uint64_t             acked;
    int                  state;
    void**               snap;
    size_t               snap_n;
    size_t               snap_cap;
    JnHoldFrame**        frames_pp;
    int*                 frame_n_p;
    void**               exc_pp;
} JnHoldThread;

JN_LINE(uint64_t, jn_epoch, 1);
#define jn_epoch (jn_epoch_line.v)
JN_LINE(jn_mutex_t, jn_orphan_lock, JN_MUTEX_INITIALIZER);
#define jn_orphan_lock (jn_orphan_lock_line.v)
static void**     jn_orphans;
JN_LINE(size_t, jn_orphans_n, 0);
#define jn_orphans_n (jn_orphans_n_line.v)
static size_t     jn_orphans_cap;
/* The hold-list lock protects the pending batch and serializes root collection. */
JN_LINE(uint64_t, jn_recon_target, 0);
#define jn_recon_target (jn_recon_target_line.v)
static void**     jn_sealed;
static size_t     jn_sealed_n;
JN_LINE(int, jn_recon_sweeping, 0);
#define jn_recon_sweeping (jn_recon_sweeping_line.v)
static void** jn_exc_slot(void);

static JnHoldThread*           jn_hold_threads;
// Registration records are reused, never freed. This hint only delays a
// retry. The locked pass still validates every live thread's snapshot.
static JnHoldThread* jn_recon_waiting_for;
JN_LINE(jn_mutex_t, jn_hold_list_lock, JN_MUTEX_INITIALIZER);
#define jn_hold_list_lock (jn_hold_list_lock_line.v)
static __thread JnHoldThread*  jn_hold_self;
static __thread JnHoldChunk*   jn_hold_cur;
static __thread JnHoldFrame*   jn_hold_frames;
static __thread int            jn_hold_frame_n;
static __thread int            jn_hold_frame_cap;

static void jn_snap_push(JnHoldThread* t, void* p) {
    if (t->snap_n && t->snap[t->snap_n - 1] == p) return;
    if (t->snap_n == t->snap_cap) {
        size_t cap = t->snap_cap == 0 ? 1024 : t->snap_cap * 2;
        void** grown = (void**)realloc(t->snap, cap * sizeof(void*));
        if (grown == NULL) {
            fprintf(stderr, "jnative: out of memory growing a root snapshot\n");
            abort();
        }
        t->snap = grown;
        t->snap_cap = cap;
    }
    t->snap[t->snap_n++] = p;
}

typedef void (*jn_root_fn)(void* ctx, void* p);

static void jn_roots_each(JnHoldThread* t, jn_root_fn fn, void* ctx) {
    JnHoldFrame* frames = *t->frames_pp;
    int n = *t->frame_n_p;
    for (int i = 0; i < n; i++) {
        JnHoldFrame* f = &frames[i];
        for (int32_t k = 0; k < f->n; k++) {
            void* v = f->holds[k];
            if (v != NULL) fn(ctx, v);
        }
    }
    void* r = t->ret;
    if (r != NULL) fn(ctx, r);
    void* e = t->exc_pp != NULL ? *t->exc_pp : NULL;
    if (e != NULL) fn(ctx, e);
}

static void jn_snap_root(void* ctx, void* p) {
    jn_snap_push((JnHoldThread*)ctx, p);
}

static void jn_ack(JnHoldThread* t) {
    uint64_t e = __atomic_load_n(&jn_epoch, __ATOMIC_SEQ_CST);
    /* The owner or a collector holding JN_TS_SCANNING publishes the snapshot. */
    t->snap_n = 0;
    jn_roots_each(t, jn_snap_root, t);
    __atomic_store_n(&t->acked, e, __ATOMIC_SEQ_CST);
}

static void jn_leave_native(JnHoldThread* t) {
    for (;;) {
        int st = JN_TS_NATIVE;
        if (__atomic_compare_exchange_n(&t->state, &st, JN_TS_RUNNING, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)) return;
        if (st == JN_TS_RUNNING) return;
        jn_yield();
    }
}

static void jn_enter_native(JnHoldThread* t) {
    __atomic_store_n(&t->state, JN_TS_NATIVE, __ATOMIC_SEQ_CST);
}

static void jn_orphan_move(void** items, size_t n) {
    if (n == 0) return;
    jn_mutex_lock(&jn_orphan_lock);
    size_t count = __atomic_load_n(&jn_orphans_n, __ATOMIC_RELAXED);
    if (count + n > jn_orphans_cap) {
        size_t cap = jn_orphans_cap == 0 ? 4096 : jn_orphans_cap;
        while (cap < count + n) cap *= 2;
        void** grown = (void**)realloc(jn_orphans, cap * sizeof(void*));
        if (grown == NULL) {
            jn_mutex_unlock(&jn_orphan_lock);
            fprintf(stderr, "jnative: out of memory moving zero-count entries\n");
            abort();
        }
        jn_orphans = grown;
        jn_orphans_cap = cap;
    }
    memcpy(jn_orphans + count, items, n * sizeof(void*));
    __atomic_store_n(&jn_orphans_n, count + n, __ATOMIC_RELAXED);
    jn_mutex_unlock(&jn_orphan_lock);
}

static void jn_zct_handoff(int all) {
    if (all || jn_zct_n >= JN_ZCT_HANDOFF) {
        jn_orphan_move(jn_zct, jn_zct_n);
        jn_zct_n = 0;
    }
}

static inline void jn_safepoint_ack(JnHoldThread* t) {
    if (__atomic_load_n(&jn_epoch, __ATOMIC_ACQUIRE) != __atomic_load_n(&t->acked, __ATOMIC_RELAXED)) jn_ack(t);
}

static int jn_recon_entry(void* p) {
    if (jn_stats_on) __atomic_add_fetch(&jn_stat_zct_consumed, 1, __ATOMIC_RELAXED);
    JnRcRef r;
    if (!jn_rc_get(p, &r)) return 0;
    uint32_t w = __atomic_load_n(r.word, __ATOMIC_SEQ_CST);
    for (;;) {
        if (!(w & JN_RC_ZCT)) return 0;
        if (w & (JN_RC_COUNT | JN_RC_STACK | JN_RC_IMMORTAL | JN_RC_RETIRED)) {
            if (__atomic_compare_exchange_n(r.word, &w, w & ~JN_RC_ZCT, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)) return 0;
        } else if ((w & (JN_RC_SEEN | JN_RC_TOUCHED)) || jn_recon_held(p)) {
            if (__atomic_compare_exchange_n(r.word, &w, w & ~(JN_RC_SEEN | JN_RC_TOUCHED), 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)) {
                jn_zct_append(p);
                return 1;
            }
        } else {
            int tracked = jn_rc_ref_tracked(&r);
            uint32_t next = tracked ? w & ~JN_RC_ZCT : (w & JN_RC_CYCLIC) | JN_RC_RETIRED;
            if (tracked) jn_arb_read_enter();
            if (__atomic_compare_exchange_n(r.word, &w, next, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)) {
                if (tracked) {
                    jn_arb_root_zero_locked(p, r.word, r.info);
                    jn_arb_read_exit();
                } else {
                    jn_rc_release_known(p, r.info);
                }
                return 0;
            }
            if (tracked) jn_arb_read_exit();
        }
    }
}

#define JN_RECON_CHUNK 512
static __thread int jn_recon_collect_sources;
static void jn_arb_finish_sources(void);

JN_LINE(size_t, jn_recon_next, 0);
#define jn_recon_next (jn_recon_next_line.v)
static int    jn_recon_workers;
static int    jn_recon_async;
JN_LINE(int, jn_recon_gate, 0);
#define jn_recon_gate (jn_recon_gate_line.v)

// A synchronous callback (for example a pool delivering a connection) may
// run on the only thread able to serve the next waiter. Share the sealed
// batch across safepoints instead of draining the entire batch in that call.
#define JN_RECON_SLICE 1024

static void jn_arb_progress(void);
static size_t jn_recon_drain(int background) {
    size_t kept = 0;
    size_t processed = 0;
    size_t total = __atomic_load_n(&jn_sealed_n, __ATOMIC_ACQUIRE);
    jn_recon_active = 1;
    while (processed < JN_RECON_SLICE) {
        size_t i = __atomic_fetch_add(&jn_recon_next, JN_RECON_CHUNK, __ATOMIC_RELAXED);
        if (i >= total) break;
        size_t end = total - i > JN_RECON_CHUNK ? i + JN_RECON_CHUNK : total;
        processed += end - i;
        jn_recon_collect_sources = 1;
        for (; i < end; i++) {
            if (i + 8 < end) __builtin_prefetch(jn_sealed[i + 8], 0, 1);
            kept += jn_recon_entry(jn_sealed[i]);
        }
        jn_recon_collect_sources = 0;
        jn_arb_finish_sources();
        if (background) jn_arb_progress();
    }
    if (__atomic_load_n(&jn_recon_next, __ATOMIC_RELAXED) >= total) jn_arb_slow_all();
    else jn_arb_slow_flush();
    jn_recon_active = 0;
    return kept;
}

static void jn_recon_leave(size_t kept) {
    if (jn_stats_on) __atomic_add_fetch(&jn_stat_recon_kept, kept, __ATOMIC_RELAXED);
    jn_mutex_lock(&jn_hold_list_lock);
    // Zero workers between slices is normal. Keep the candidate array and
    // root snapshot alive until every chunk is claimed and every worker left.
    if (--jn_recon_workers == 0
        && __atomic_load_n(&jn_recon_next, __ATOMIC_RELAXED) >= __atomic_load_n(&jn_sealed_n, __ATOMIC_RELAXED)) {
        free(jn_recon_set);
        jn_recon_set = NULL;
        free(jn_sealed);
        jn_sealed = NULL;
        __atomic_store_n(&jn_sealed_n, 0, __ATOMIC_RELEASE);
        __atomic_store_n(&jn_recon_sweeping, 0, __ATOMIC_RELEASE);
        if (jn_stats_on) __atomic_add_fetch(&jn_stat_recon_runs, 1, __ATOMIC_RELAXED);
    }
    jn_mutex_unlock(&jn_hold_list_lock);
}

static int jn_recon_open(void) {
    return __atomic_load_n(&jn_recon_sweeping, __ATOMIC_ACQUIRE)
        && __atomic_load_n(&jn_recon_next, __ATOMIC_RELAXED) < __atomic_load_n(&jn_sealed_n, __ATOMIC_RELAXED);
}

static void jn_recon_help(void) {
    jn_mutex_lock(&jn_hold_list_lock);
    int join = jn_recon_open();
    if (join) jn_recon_workers++;
    jn_mutex_unlock(&jn_hold_list_lock);
    if (join) jn_recon_leave(jn_recon_drain(0));
}

// The coordinator retains one worker reservation until the last slice has
// completed. A helper may claim the last chunk before the worker wakes.
// Never queue raw references independently of their sealed root snapshot.
#if defined(__linux__) || defined(_WIN32)
static pthread_t jn_reaper;
static pthread_cond_t jn_reaper_ready = PTHREAD_COND_INITIALIZER;
static int jn_reaper_started, jn_reaper_pending, jn_reaper_stop;
static void jn_arb_free_retired(void);

#define JN_REAPER_HELPERS_MAX 7
static pthread_t jn_reaper_helpers[JN_REAPER_HELPERS_MAX];
static int jn_reaper_helper_n;
static pthread_cond_t jn_reaper_assist = PTHREAD_COND_INITIALIZER;
static uint64_t jn_reaper_round;
static int jn_reaper_budget;

// Helpers join each sealed batch through the same worker accounting as mutators.
static void* jn_reaper_helper_main(void* unused) {
    (void)unused;
    uint64_t seen = 0;
    for (;;) {
        jn_mutex_lock(&jn_hold_list_lock);
        while (jn_reaper_round == seen && !jn_reaper_stop)
            pthread_cond_wait(&jn_reaper_assist, &jn_hold_list_lock);
        int stop = jn_reaper_stop;
        seen = jn_reaper_round;
        int join = !stop && jn_reaper_budget > 0 && jn_recon_open();
        if (join) {
            jn_reaper_budget--;
            jn_recon_workers++;
        }
        jn_mutex_unlock(&jn_hold_list_lock);
        if (stop) break;
        if (!join) continue;
        if (jn_hold_self) jn_leave_native(jn_hold_self);
        // Keep one reservation for the whole sealed batch, including TLS handoff.
        size_t kept = 0;
        while (jn_recon_open()) kept += jn_recon_drain(1);
        jn_arb_forget_flush();
        jn_arb_free_retired();
        jn_arb_slow_flush();
        jn_zct_handoff(1);
        if (jn_hold_self) jn_enter_native(jn_hold_self);
        jn_recon_leave(kept);
    }
    __jnative_rc_thread_exit();
    return NULL;
}

static void jn_reaper_start_helpers(int want) {
    while (jn_reaper_helper_n < want
            && pthread_create(&jn_reaper_helpers[jn_reaper_helper_n], NULL, jn_reaper_helper_main, NULL) == 0) {
        jn_reaper_helper_n++;
    }
}

static void* jn_reaper_main(void* unused) {
    (void)unused;
    for (;;) {
        jn_mutex_lock(&jn_hold_list_lock);
        while (!jn_reaper_pending && !jn_reaper_stop)
            pthread_cond_wait(&jn_reaper_ready, &jn_hold_list_lock);
        if (!jn_reaper_pending) {
            jn_mutex_unlock(&jn_hold_list_lock);
            break;
        }
        jn_reaper_pending = 0;
        jn_mutex_unlock(&jn_hold_list_lock);
        if (jn_hold_self) jn_leave_native(jn_hold_self);
        size_t kept = 0;
        while (jn_recon_open()) kept += jn_recon_drain(1);
        // A sleeping worker cannot rely on a future Java call to flush TLS.
        jn_arb_forget_flush();
        jn_arb_free_retired();
        jn_arb_slow_flush();
        jn_zct_handoff(1);
        if (jn_hold_self) jn_enter_native(jn_hold_self);
        jn_recon_leave(kept);
    }
    __jnative_rc_thread_exit();
    return NULL;
}

static void jn_reaper_shutdown(void) {
    if (pthread_equal(pthread_self(), jn_reaper)) return;
    jn_mutex_lock(&jn_hold_list_lock);
    jn_reaper_stop = 1;
    pthread_cond_signal(&jn_reaper_ready);
    pthread_cond_broadcast(&jn_reaper_assist);
    jn_mutex_unlock(&jn_hold_list_lock);
    pthread_join(jn_reaper, NULL);
    for (int i = 0; i < jn_reaper_helper_n; i++) {
        if (!pthread_equal(pthread_self(), jn_reaper_helpers[i])) pthread_join(jn_reaper_helpers[i], NULL);
    }
}

// Called with the snapshot lock held. There is only one outstanding epoch.
static int jn_reaper_start_locked(void) {
    if (jn_reaper_stop) return 0;
    if (!jn_reaper_started) {
        const char* mode = getenv("JNATIVE_ASYNC_RECON");
        if ((mode && strcmp(mode, "0") == 0) ||
            pthread_create(&jn_reaper, NULL, jn_reaper_main, NULL) != 0) {
            jn_reaper_stop = 1;
            return 0;
        }
        jn_reaper_started = 1;
        if (atexit(jn_reaper_shutdown) != 0) {
            jn_reaper_stop = 1;
#if defined(_WIN32) && !defined(__MINGW32__) && !defined(__MINGW64__)
            CloseHandle(jn_reaper.handle);
#else
            pthread_detach(jn_reaper);
#endif
            pthread_cond_signal(&jn_reaper_ready);
            return 0;
        }
    }
    return 1;
}

static int jn_reaper_submit_locked(void) {
    if (!jn_reaper_start_locked()) return 0;
    // Reserve several slices per worker to amortize wakeups and gate contention.
    size_t total = __atomic_load_n(&jn_sealed_n, __ATOMIC_RELAXED);
    size_t extra = total ? (total - 1) / (8 * JN_RECON_SLICE) : 0;
    int want = (jn_cpu_count() - 1) / 4;
    if (want > JN_REAPER_HELPERS_MAX) want = JN_REAPER_HELPERS_MAX;
    if (extra < (size_t)want) want = (int)extra;
    if (want > jn_reaper_helper_n) jn_reaper_start_helpers(want);
    jn_reaper_budget = want < jn_reaper_helper_n ? want : jn_reaper_helper_n;
    jn_reaper_pending = 1;
    if (jn_reaper_budget) jn_reaper_round++;
    pthread_cond_signal(&jn_reaper_ready);
    if (jn_reaper_budget == 1) pthread_cond_signal(&jn_reaper_assist);
    else if (jn_reaper_budget > 1) pthread_cond_broadcast(&jn_reaper_assist);
    return 1;
}
#else
static int jn_reaper_submit_locked(void) { return 0; }
#endif

static int jn_recon_try(JnHoldThread* self) {
    jn_mutex_lock(&jn_hold_list_lock);
#if defined(__linux__) || defined(_WIN32)
    if (!self && !jn_reaper_start_locked()) {
        jn_mutex_unlock(&jn_hold_list_lock);
        return 0;
    }
#endif
    if (__atomic_load_n(&jn_recon_sweeping, __ATOMIC_RELAXED)) {
        jn_mutex_unlock(&jn_hold_list_lock);
        return 0;
    }
    if (__atomic_load_n(&jn_recon_target, __ATOMIC_RELAXED) == 0) {
        if (jn_zct_n + __atomic_load_n(&jn_orphans_n, __ATOMIC_RELAXED) < (self ? JN_ZCT_BATCH : 1)) {
            jn_mutex_unlock(&jn_hold_list_lock);
            return 0;
        }
        jn_zct_handoff(1);
        jn_mutex_lock(&jn_orphan_lock);
        jn_sealed = jn_orphans;
        __atomic_store_n(&jn_sealed_n, __atomic_load_n(&jn_orphans_n, __ATOMIC_RELAXED), __ATOMIC_RELAXED);
        jn_orphans = NULL;
        jn_orphans_cap = 0;
        __atomic_store_n(&jn_orphans_n, 0, __ATOMIC_RELAXED);
        jn_mutex_unlock(&jn_orphan_lock);
        /* Seal the candidates before requesting snapshots from mutators. */
        uint64_t epoch = __atomic_add_fetch(&jn_epoch, 1, __ATOMIC_SEQ_CST);
        __atomic_store_n(&jn_recon_target, epoch, __ATOMIC_RELAXED);
    }
    if (self) jn_safepoint_ack(self);

    uint64_t target = __atomic_load_n(&jn_recon_target, __ATOMIC_RELAXED);
    size_t roots = 0;
    for (JnHoldThread* t = jn_hold_threads; t != NULL; t = t->next) {
        if (!t->live) continue;
        if (__atomic_load_n(&t->acked, __ATOMIC_SEQ_CST) != target) {
            int state = JN_TS_NATIVE;
            if (__atomic_compare_exchange_n(&t->state, &state, JN_TS_SCANNING, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)) {
                jn_ack(t);
                jn_enter_native(t);
            } else if (__atomic_load_n(&t->acked, __ATOMIC_SEQ_CST) != target) {
                __atomic_store_n(&jn_recon_waiting_for, t, __ATOMIC_RELEASE);
                if (jn_stats_on) __atomic_add_fetch(&jn_stat_recon_waits, 1, __ATOMIC_RELAXED);
                jn_mutex_unlock(&jn_hold_list_lock);
                return 0;
            }
        }
        roots += t->snap_n;
    }

    /* Each acknowledged snapshot is stable until the epoch advances again. */
    size_t cap = 16;
    while (cap / 2 < roots) cap *= 2;
    void** set = (void**)calloc(cap, sizeof(void*));
    if (set == NULL) {
        fprintf(stderr, "jnative: out of memory collecting root snapshots\n");
        abort();
    }
    size_t mask = cap - 1;
    for (JnHoldThread* t = jn_hold_threads; t != NULL; t = t->next) {
        if (!t->live) continue;
        for (size_t k = 0; k < t->snap_n; k++) {
            void* p = t->snap[k];
            size_t i = (size_t)jnative_mix((uintptr_t)p) & mask;
            while (set[i] != NULL && set[i] != p) i = (i + 1) & mask;
            set[i] = p;
        }
    }
    jn_recon_set = set;
    jn_recon_mask = mask;
    __atomic_store_n(&jn_recon_next, 0, __ATOMIC_RELAXED);
    jn_recon_workers = 1;
    int async = jn_reaper_submit_locked();
    __atomic_store_n(&jn_recon_async, async, __ATOMIC_RELAXED);
    __atomic_store_n(&jn_recon_target, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&jn_recon_sweeping, 1, __ATOMIC_RELEASE);
    jn_mutex_unlock(&jn_hold_list_lock);
    return !async;
}

static void jn_recon_step(JnHoldThread* self) {
    // Avoid contending on the gate and rescanning the list on every call
    // while the same mutator has yet to acknowledge, block or exit.
    JnHoldThread* pending = __atomic_load_n(&jn_recon_waiting_for, __ATOMIC_ACQUIRE);
    if (pending != NULL && __atomic_load_n(&pending->live, __ATOMIC_ACQUIRE)
        && __atomic_load_n(&pending->state, __ATOMIC_ACQUIRE) == JN_TS_RUNNING) {
        uint64_t target = __atomic_load_n(&jn_recon_target, __ATOMIC_ACQUIRE);
        if (target && __atomic_load_n(&pending->acked, __ATOMIC_ACQUIRE) != target) return;
    }
    if (__atomic_load_n(&jn_recon_gate, __ATOMIC_RELAXED)
        || __atomic_exchange_n(&jn_recon_gate, 1, __ATOMIC_ACQUIRE)) return;
    __atomic_store_n(&jn_recon_waiting_for, NULL, __ATOMIC_RELEASE);
    int started = jn_recon_try(self);
    __atomic_store_n(&jn_recon_gate, 0, __ATOMIC_RELEASE);
    if (started) jn_recon_leave(jn_recon_drain(0));
}

// The sweeper owns no Java roots. Seal a partial batch only after a quiet
// interval, using the same snapshot handshake as a mutator.
static void jn_idle_reconcile(void) {
#if defined(__linux__) || defined(_WIN32)
    static uint64_t previous;
    static size_t last_batch;
    static unsigned delay, remaining;
    uint64_t epoch = __atomic_load_n(&jn_epoch, __ATOMIC_ACQUIRE);
    size_t pending = __atomic_load_n(&jn_orphans_n, __ATOMIC_ACQUIRE);
    if (__atomic_load_n(&jn_recon_target, __ATOMIC_ACQUIRE)) {
        // Never delay an in-flight snapshot.
        jn_recon_step(NULL);
    } else if (!__atomic_load_n(&jn_recon_sweeping, __ATOMIC_ACQUIRE)) {
        if (!pending || pending != last_batch || pending >= JN_ZCT_BATCH) {
            delay = remaining = 0;
        }
        if (epoch == previous && pending) {
            if (remaining) --remaining;
            else {
                jn_recon_step(NULL);
                // Root changes need no allocation, so periodically retry even a stable queue.
                if (pending == last_batch && delay < 8) delay = delay ? delay * 2 : 1;
                remaining = delay;
                last_batch = pending;
            }
        }
    }
    previous = epoch;
#endif
}

static inline void jn_safepoint(JnHoldThread* t) {
    static __thread unsigned idle_budget;
    jn_safepoint_ack(t);
    if (jn_recon_active) return;
    // Coalesce idle scheduler polls only. Never defer an epoch handshake
    // or a full local batch, even in a tight loop on a single mutator.
    if (idle_budget && jn_zct_n + __atomic_load_n(&jn_orphans_n, __ATOMIC_RELAXED) < JN_ZCT_BATCH
        && !__atomic_load_n(&jn_recon_target, __ATOMIC_RELAXED)) {
        --idle_budget;
        return;
    }
    idle_budget = 0;
    if (__atomic_load_n(&jn_recon_sweeping, __ATOMIC_ACQUIRE)) {
        // Producers help only under pressure. No second snapshot can be
        // published until all participants have left this one.
        if ((!__atomic_load_n(&jn_recon_async, __ATOMIC_RELAXED)
             || jn_zct_n >= JN_ZCT_BATCH
             || __atomic_load_n(&jn_orphans_n, __ATOMIC_RELAXED) >= 2 * JN_ZCT_BATCH)
            && jn_recon_open()) jn_recon_help();
        return;
    }
    if (__atomic_load_n(&jn_recon_target, __ATOMIC_RELAXED) != 0
        || jn_zct_n + __atomic_load_n(&jn_orphans_n, __ATOMIC_RELAXED) >= JN_ZCT_BATCH) jn_recon_step(t);
    else idle_budget = 15;
}

void* __jnative_block_begin(void) {
    JnHoldThread* t = jn_hold_self;
    if (t == NULL || __atomic_load_n(&t->state, __ATOMIC_RELAXED) != JN_TS_RUNNING || jn_recon_active) return NULL;
    jn_zct_handoff(1);
    jn_arb_slow_flush();
    jn_arb_forget_flush();
    jn_enter_native(t);
    return t;
}

void __jnative_block_end(void* token) {
    if (token != NULL) jn_leave_native((JnHoldThread*)token);
}
static void jnative_release_storage(void* p);
static void jnative_rc_release_fields(void* obj);
static void jnative_rc_release_elements(void* arr);

static __thread void** jn_rc_dying;
static __thread size_t jn_rc_dying_n;
static __thread size_t jn_rc_dying_cap;
static __thread int    jn_rc_destroying;

static void jn_stats_destroyed(void* p);
static void jnative_rc_release_known_fields(void* obj, JnRcInfo* info);

static void jn_rc_destroy(void* p, JnRcInfo* info) {
    if (jn_stats_on) {
        jn_stats_destroyed(p);
        if (jn_recon_active) __atomic_add_fetch(&jn_stat_recon_freed, 1, __ATOMIC_RELAXED);
    }
    jn_weak_clear(p);
    int array = info != NULL && (info->flags & JN_RC_IS_ARRAY) != 0;
    if (array) {
        jnative_release_retired(p);
        jnative_rc_release_elements(p);
    } else {
        jnative_release_storage(p);
        jnative_rc_release_known_fields(p, info);
    }
    JnRcRef ref;
    int deferred = info != NULL && (info->flags & JN_RC_ARB)
        && jn_rc_get_known(p, info, &ref) && jn_rc_ref_tracked(&ref) && jn_arb_forget_deferred(p);
    if (array) jn_rc_array_drop(p);
    // The resolved layout already tells us whether a prefix is present.
    // Keep shutdown deduplication and unknown native layouts on the slow path.
    if (!deferred) {
        if (info && !gv_jnative_in_shutdown && jn_obj_in_heap(p))
            jn_obj_free(array ? jn_array_base(p) : p);
        else jn_free_raw(p);
    }
}

static void jn_rc_release_known(void* p, JnRcInfo* info) {
    // The first object can be destroyed directly. Only nested releases
    // need the explicit work stack to bound native call depth.
    if (!jn_rc_destroying) {
        jn_rc_destroying = 1;
        jn_rc_destroy(p, info);
        while (jn_rc_dying_n > 0) {
            void* child = jn_rc_dying[--jn_rc_dying_n];
            jn_rc_destroy(child, jn_rc_of(child));
        }
        jn_rc_destroying = 0;
        return;
    }
    if (jn_rc_dying_n == jn_rc_dying_cap) {
        size_t cap = jn_rc_dying_cap == 0 ? 256 : jn_rc_dying_cap * 2;
        void** grown = (void**)realloc(jn_rc_dying, cap * sizeof(void*));
        if (grown == NULL) {
            jn_rc_destroy(p, info ? info : jn_rc_of(p));
            return;
        }
        jn_rc_dying = grown;
        jn_rc_dying_cap = cap;
    }
    jn_rc_dying[jn_rc_dying_n++] = p;
}

static void jn_rc_release_now(void* p) {
    jn_rc_release_known(p, jn_rc_destroying ? NULL : jn_rc_of(p));
}

static void jn_rc_unwind(void) {
    if (!jn_rc_destroying) return;
    jn_rc_destroying = 0;
    if (jn_rc_dying_n == 0) return;
    void* p = jn_rc_dying[--jn_rc_dying_n];
    jn_rc_release_now(p);
}

static void jn_hold_assign(void** hold, void* value) {
    *hold = value;
}

static void jn_hold_set(void** hold, void* value) {
    if (*hold == value) return;
    *hold = value;
    if (value != NULL) jn_zct_note(value);
}

static JnHoldChunk* jn_hold_new_chunk(size_t cap) {
    JnHoldChunk* c = (JnHoldChunk*)calloc(1, sizeof(JnHoldChunk));
    void** slots = (void**)calloc(cap, sizeof(void*));
    if (c == NULL || slots == NULL) {
        free(c);
        free(slots);
        __jnative_throw_out_of_memory_error_ctx("__jnative_rc_frame_enter");
    }
    c->slots = slots;
    c->cap = cap;
    return c;
}

static __attribute__((cold,noinline)) JnHoldThread* jn_hold_register(void) {
    JnHoldThread* t;
    jn_mutex_lock(&jn_hold_list_lock);
    for (t = jn_hold_threads; t != NULL; t = t->next) {
        if (!t->live) break;
    }
    if (t == NULL) {
        t = (JnHoldThread*)calloc(1, sizeof(JnHoldThread));
        if (t == NULL) {
            jn_mutex_unlock(&jn_hold_list_lock);
            __jnative_throw_out_of_memory_error_ctx("__jnative_rc_frame_enter");
        }
        t->next = jn_hold_threads;
        __atomic_store_n(&jn_hold_threads, t, __ATOMIC_RELEASE);
    }
    t->frames_pp = &jn_hold_frames;
    t->frame_n_p = &jn_hold_frame_n;
    t->exc_pp = jn_exc_slot();
    t->snap_n = 0;
    __atomic_store_n(&t->state, JN_TS_RUNNING, __ATOMIC_SEQ_CST);
    __atomic_store_n(&t->acked, __atomic_load_n(&jn_epoch, __ATOMIC_SEQ_CST), __ATOMIC_SEQ_CST);
    __atomic_store_n(&t->live, 1, __ATOMIC_SEQ_CST);
    jn_mutex_unlock(&jn_hold_list_lock);
    if (t->first == NULL) t->first = jn_hold_new_chunk(JN_HOLD_CHUNK);
    jn_hold_cur = t->first;
    jn_hold_self = t;
    return t;
}

static inline JnHoldThread* jn_hold_thread(void) {
    return jn_hold_self != NULL ? jn_hold_self : jn_hold_register();
}

static inline void jn_hold_pop_plain(JnHoldFrame* f) {
    jn_hold_frame_n--;
    jn_arena_reset(f->arena, f->arena_top);
    switch (f->n) {
        case 4: f->holds[3] = NULL; /* fall through */
        case 3: f->holds[2] = NULL; /* fall through */
        case 2: f->holds[1] = NULL; /* fall through */
        case 1: f->holds[0] = NULL; break;
        case 0: break;
        default: memset(f->holds, 0, (size_t)f->n * sizeof(void*));
    }
    __atomic_store_n(&f->chunk->top, f->start, __ATOMIC_RELEASE);
    jn_hold_cur = f->chunk;
}

static void jn_frame_array_release(void* array) {
    jnative_release_retired(array);
    jnative_rc_release_elements(array);
    jn_weak_clear(array);
    jn_rc_array_drop(array);
    if (*(int32_t*)((char*)array + JAVA_ARR_ELEM_SIZE_OFFSET) & JAVA_ARR_FLAG_PREFIXED)
        jn_obj_free(jn_array_base(array));
}

static void jn_hold_pop_to(int keep) {
    while (jn_hold_frame_n > keep) {
        JnHoldFrame* f = &jn_hold_frames[jn_hold_frame_n - 1];
        // Ordinary Java frames have neither native pins nor stack destructors.
        if (f->drops == NULL && f->pinned == NULL) {
            jn_hold_pop_plain(f);
            continue;
        }
        while (f->drops != NULL) {
            JnStackDrop* drop = f->drops;
            void* object = drop->object;
            f->drops = f->drops->next;
            if (jn_rc_managed_array(object)) {
                jn_frame_array_release(object);
            } else {
                JnFrameList* list = jn_frame_lists;
                if (list && drop == &list->drop) jn_frame_lists = list->previous;
                else list = NULL;
                __jnative_free_container_storage(object);
                jn_weak_clear(object);
                if (jn_arb_tracked(object)) jn_arb_forget(object);
                if (list && list->buffer) jn_frame_array_release(list->buffer);
            }
            f = &jn_hold_frames[jn_hold_frame_n - 1];
        }
        JnHoldChunk* chunk = f->chunk;
        size_t start = f->start;
        void** holds = f->holds;
        int32_t n = f->n;
        void** pinned = f->pinned;
        int32_t pinned_n = f->pinned_n;
        void* arena = f->arena;
        uintptr_t arena_top = f->arena_top;
        f->pinned = NULL;
        f->pinned_n = 0;
        f->pinned_cap = 0;
        jn_hold_frame_n--;
        jn_arena_reset(arena, arena_top);
        if (n > 0) memset(holds, 0, (size_t)n * sizeof(void*));
        for (int32_t i = 0; i < pinned_n; i++) __jnative_rc_dec(pinned[i]);
        free(pinned);
        __atomic_store_n(&chunk->top, start, __ATOMIC_RELEASE);
        jn_hold_cur = chunk;
    }
}

static __attribute__((cold,noinline)) void jn_grow_frames(void) {
    int cap = jn_hold_frame_cap == 0 ? 64 : jn_hold_frame_cap * 2;
    JnHoldFrame* grown = (JnHoldFrame*)realloc(jn_hold_frames, (size_t)cap * sizeof(JnHoldFrame));
    if (grown == NULL) __jnative_throw_out_of_memory_error_ctx("__jnative_rc_frame_enter");
    jn_hold_frames = grown;
    jn_hold_frame_cap = cap;
}

static __attribute__((cold,noinline)) JnHoldChunk* jn_next_chunk(JnHoldChunk* c, size_t n) {
    JnHoldChunk* next = c->next;
    if (next == NULL || next->cap < n) {
        JnHoldChunk* fresh = jn_hold_new_chunk(n > JN_HOLD_CHUNK ? n : JN_HOLD_CHUNK);
        fresh->next = next;
        __atomic_store_n(&c->next, fresh, __ATOMIC_RELEASE);
        next = fresh;
    }
    __atomic_store_n(&next->top, 0, __ATOMIC_RELEASE);
    return next;
}

void** __jnative_rc_frame_enter(int32_t n) {
    JnHoldThread* self = jn_hold_thread();
    if (__atomic_load_n(&self->state, __ATOMIC_RELAXED) != JN_TS_RUNNING) jn_leave_native(self);
    jn_safepoint(self);
    if (jn_hold_frame_n == jn_hold_frame_cap) jn_grow_frames();
    JnHoldChunk* c = jn_hold_cur;
    if (c->top + (size_t)n > c->cap) c = jn_next_chunk(c, (size_t)n);
    JnHoldFrame* f = &jn_hold_frames[jn_hold_frame_n++];
    f->n = n;
    f->drops = NULL;
    f->pinned = NULL;
    f->pinned_n = 0;
    f->pinned_cap = 0;
    f->native = 0;
    jn_arena_mark(&f->arena, &f->arena_top);
    f->chunk = c;
    f->start = c->top;
    f->holds = &c->slots[c->top];
    __atomic_store_n(&c->top, c->top + (size_t)n, __ATOMIC_RELEASE);
    jn_hold_cur = c;
    return f->holds;
}

void __jnative_rc_stack_push(void* object, JnStackDrop* drop) {
    JnHoldFrame* frame = &jn_hold_frames[jn_hold_frame_n - 1];
    drop->object = object;
    drop->next = frame->drops;
    frame->drops = drop;
    JnRcInfo* info = jn_rc_of(object);
    if (info != NULL && info->offset >= 0) {
        uint32_t* word = (uint32_t*)((char*)object + info->offset);
        *word = JN_RC_STACK | (*word & JN_RC_CYCLIC);
    }
}

void __jnative_frame_list(void* object) {
    JnFrameList* list = __jnative_stack_alloc(sizeof(*list));
    list->previous = jn_frame_lists;
    list->buffer = NULL;
    __jnative_rc_stack_push(object, &list->drop);
    jn_frame_lists = list;
}

void __jnative_rc_hold(void** hold, void* object) {
    jn_hold_set(hold, object);
}

// Only freshly zeroed, unpublished objects with a known count header.
// Publish the frame root before adding the first zero-count entry.
void __jnative_rc_birth(void** hold, void* object, int32_t cyclic) {
    *hold = object;
    if (!object) return;
    __atomic_store_n(jn_obj_rc_word(object), JN_RC_ZCT | (cyclic ? JN_RC_CYCLIC : 0), __ATOMIC_RELEASE);
    jn_zct_append(object);
}

static void jn_hold_pin(JnHoldFrame* f, void* value) {
    if (value == NULL || jn_rc_try_inc(value) != 2) return;
    if (f->pinned_n == f->pinned_cap) {
        int32_t cap = f->pinned_cap == 0 ? 8 : f->pinned_cap * 2;
        void** grown = (void**)realloc(f->pinned, (size_t)cap * sizeof(void*));
        if (grown == NULL) {
            __jnative_rc_dec(value);
            __jnative_throw_out_of_memory_error_ctx("native frame");
        }
        f->pinned = grown;
        f->pinned_cap = cap;
    }
    f->pinned[f->pinned_n++] = value;
}

// A forwarding method has no live locals after its only call. Publish
// directly to the return root, including the native caller's pin.
void** __jnative_rc_forward_enter(void) {
    JnHoldThread* t = jn_hold_thread();
    if (!jn_hold_frame_n || jn_hold_frames[jn_hold_frame_n - 1].native ||
            __atomic_load_n(&t->state, __ATOMIC_RELAXED) != JN_TS_RUNNING)
        return __jnative_rc_frame_enter(1);
    jn_safepoint(t);
    return NULL;
}

void __jnative_rc_forward(void** frame, void* ret) {
    if (frame) {
        __jnative_rc_frame_exit(frame, 1, ret);
        return;
    }
    JnHoldThread* t = jn_hold_self;
    jn_hold_set(&t->ret, ret);
    jn_safepoint_ack(t);
}

static inline void jn_frame_return(void** holds, void* ret, int born) {
    JnHoldThread* t = jn_hold_self;
    if (t == NULL) return;
    // Birth already queued the allocation. Transfer the root before popping its frame.
    if (born) jn_hold_assign(&t->ret, ret);
    else jn_hold_set(&t->ret, ret);
    int keep = jn_hold_frame_n;
    JnHoldFrame* top = keep ? &jn_hold_frames[keep - 1] : NULL;
    if (top && top->holds == holds && !top->drops && !top->pinned) {
        jn_hold_pop_plain(top);
    } else {
        while (keep > 0 && jn_hold_frames[keep - 1].holds != holds) keep--;
        if (keep > 0) jn_hold_pop_to(keep - 1);
    }
    if (jn_hold_frame_n > 0 && jn_hold_frames[jn_hold_frame_n - 1].native) {
        jn_hold_pin(&jn_hold_frames[jn_hold_frame_n - 1], ret);
    }
    jn_safepoint_ack(t);
}

void __jnative_rc_frame_exit(void** holds, int32_t n, void* ret) {
    (void)n;
    jn_frame_return(holds, ret, 0);
}

void __jnative_rc_return_born(void** holds, void* ret) {
    jn_frame_return(holds, ret, 1);
}

void __jnative_native_born(void* obj) {
    if (obj == NULL || jn_hold_frame_n == 0 || jn_hold_frames == NULL) return;
    JnHoldFrame* f = &jn_hold_frames[jn_hold_frame_n - 1];
    if (f->native) jn_hold_pin(f, obj);
}

int32_t __jnative_rc_native_enter(void) {
    JnHoldThread* t = jn_hold_thread();
    int32_t depth = jn_hold_frame_n;
    __jnative_rc_frame_enter(0);
    jn_hold_frames[jn_hold_frame_n - 1].native = 1;
    (void)t;
    return depth;
}

void __jnative_rc_native_exit(int32_t depth, void* ret) {
    JnHoldThread* t = jn_hold_self;
    if (t == NULL) return;
    if (__atomic_load_n(&t->state, __ATOMIC_RELAXED) != JN_TS_RUNNING) jn_leave_native(t);
    if (ret != NULL && jn_hold_frame_n > depth) {
        JnHoldFrame* f = &jn_hold_frames[depth];
        for (int32_t i = 0; i < f->pinned_n; i++) {
            if (f->pinned[i] == ret) {
                jn_hold_set(&t->ret, ret);
                break;
            }
        }
    }
    if (jn_hold_frame_n > depth) jn_hold_pop_to(depth);
    jn_safepoint_ack(t);
}

void __jnative_rc_thread_attach(void) {
    jn_hold_thread();
}

void __jnative_rc_thread_exit(void) {
    JnHoldThread* t = jn_hold_self;
    if (t != NULL) {
        jn_leave_native(t);
        jn_hold_pop_to(0);
        jn_hold_set(&t->ret, NULL);
        for (JnHoldChunk* chunk = t->first; chunk != NULL;) {
            JnHoldChunk* next = chunk->next;
            free(chunk->slots);
            free(chunk);
            chunk = next;
        }
        t->first = NULL;
        free(jn_hold_frames);
        jn_hold_self = NULL;
        jn_hold_cur = NULL;
        jn_hold_frames = NULL;
        jn_hold_frame_n = 0;
        jn_hold_frame_cap = 0;
        __atomic_store_n(&t->loading, NULL, __ATOMIC_RELEASE);
        jn_mutex_lock(&jn_hold_list_lock);
        __atomic_store_n(&t->live, 0, __ATOMIC_SEQ_CST);
        jn_mutex_unlock(&jn_hold_list_lock);
    }
    jnative_drop_borrows_below(UINTPTR_MAX, 1);
    while (jnative_retired_map.n != 0) {
        for (size_t i = 0; i < jnative_retired_map.cap; i++) {
            if (jnative_retired_map.keys[i] != 0) {
                jnative_free_retired_of((void*)jnative_retired_map.keys[i]);
                break;
            }
        }
    }
    free(jnative_retired_map.keys);
    free(jnative_retired_map.heads);
    memset(&jnative_retired_map, 0, sizeof(jnative_retired_map));
    free(jnative_borrows);
    jnative_borrows = NULL;
    jnative_borrow_cap = 0;
    jn_bm_free(&jnative_borrow_owners);
    jn_bm_free(&jnative_borrow_pairs);
    jn_ebr_thread_exit();
    jn_arb_thread_exit();
    // Graph teardown can itself enqueue zero-count references.
    jn_zct_handoff(1);
    free(jn_zct);
    jn_zct = NULL;
    jn_zct_cap = 0;
    jn_obj_thread_exit();
    jn_arena_thread_exit();
    free(jn_rc_dying);
    jn_rc_dying = NULL;
    jn_rc_dying_n = 0;
    jn_rc_dying_cap = 0;
}

static void* jn_rc_acquire(void** addr, void** hold, JnHoldThread* t) {
    (void)t;
    void* v = __atomic_load_n(addr, __ATOMIC_SEQ_CST);
    *hold = v;
    return v;
}

void* __jnative_rc_load(void** addr, void** hold) {
    return jn_rc_acquire(addr, hold, jn_hold_thread());
}

void** __jnative_rc_ret_slot(void) {
    return &jn_hold_thread()->ret;
}

void* __jnative_rc_load_ret(void** addr) {
    JnHoldThread* t = jn_hold_thread();
    return jn_rc_acquire(addr, &t->ret, t);
}

static void* jn_rc_exchange_held(void** addr, void* expected, void* desired, void** hold, int* swapped) {
    void* witness = expected;
    *swapped = __atomic_compare_exchange_n(addr, &witness, desired, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
    if (hold != NULL) *hold = *swapped ? expected : witness;
    return witness;
}

void* __jnative_rc_cae(void** addr, void* expected, void* desired, void** hold) {
    if (expected == desired) {
        int swapped;
        return jn_rc_exchange_held(addr, expected, desired, hold, &swapped);
    }
    __jnative_rc_inc(desired);
    int swapped;
    void* witness = jn_rc_exchange_held(addr, expected, desired, hold, &swapped);
    __jnative_rc_dec(swapped ? expected : desired);
    return witness;
}

void* __jnative_rc_cae_in(void** addr, void* expected, void* desired, void** hold, void* self) {
    if (expected == desired) {
        int swapped;
        return jn_rc_exchange_held(addr, expected, desired, hold, &swapped);
    }
    jn_ref_acquire_at(self, addr, desired);
    int swapped;
    void* witness = jn_rc_exchange_held(addr, expected, desired, hold, &swapped);
    jn_ref_release_at(self, addr, swapped ? expected : desired);
    return witness;
}

int32_t __jnative_rc_cas_in(void** addr, void* expected, void* desired, void* self) {
    if (expected == desired)
        return __atomic_compare_exchange_n(addr, &expected, desired, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
    if (desired && __atomic_load_n(addr, __ATOMIC_SEQ_CST) != expected) return 0;
    jn_ref_acquire_at(self, addr, desired);
    void* witness = expected;
    int swapped = __atomic_compare_exchange_n(addr, &witness, desired, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
    jn_ref_release_at(self, addr, swapped ? expected : desired);
    return swapped;
}

void* __jnative_rc_swap_in(void** addr, void* value, void** hold, void* self) {
    jn_ref_acquire_at(self, addr, value);
    void* old = __atomic_exchange_n(addr, value, __ATOMIC_SEQ_CST);
    if (hold != NULL) jn_hold_set(hold, old);
    jn_ref_release_at(self, addr, old);
    return old;
}

void __jnative_rc_dec(void* p) {
    if (p != NULL) jn_rc_dec_now(p);
}

void* __jnative_rc_load_ref(void* slot, void** hold) {
    void* v = jn_decode(__atomic_load_n((jn_ref_t*)slot, __ATOMIC_SEQ_CST));
    *hold = v;
    return v;
}

void* __jnative_rc_load_ret_ref(void* slot) {
    JnHoldThread* t = jn_hold_thread();
    void* v = jn_decode(__atomic_load_n((jn_ref_t*)slot, __ATOMIC_SEQ_CST));
    t->ret = v;
    return v;
}

static void* jn_rc_exchange_held_ref(void* slot, void* expected, void* desired, void** hold, int* swapped) {
    jn_ref_t w = jn_encode(expected);
    *swapped = __atomic_compare_exchange_n((jn_ref_t*)slot, &w, jn_encode(desired), 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
    void* witness = *swapped ? expected : jn_decode(w);
    if (hold != NULL) *hold = witness;
    return witness;
}

void* __jnative_rc_cae_ref(void* slot, void* expected, void* desired, void** hold) {
    if (expected == desired) {
        int swapped;
        return jn_rc_exchange_held_ref(slot, expected, desired, hold, &swapped);
    }
    __jnative_rc_inc(desired);
    int swapped;
    void* witness = jn_rc_exchange_held_ref(slot, expected, desired, hold, &swapped);
    __jnative_rc_dec(swapped ? expected : desired);
    return witness;
}

void* __jnative_rc_cae_in_ref(void* slot, void* expected, void* desired, void** hold, void* self) {
    if (expected == desired) {
        int swapped;
        return jn_rc_exchange_held_ref(slot, expected, desired, hold, &swapped);
    }
    jn_ref_acquire_at(self, slot, desired);
    int swapped;
    void* witness = jn_rc_exchange_held_ref(slot, expected, desired, hold, &swapped);
    jn_ref_release_at(self, slot, swapped ? expected : desired);
    return witness;
}

int32_t __jnative_rc_cas_in_ref(void* slot, void* expected, void* desired, void* self) {
    if (expected == desired) return jn_ref_cas(slot, expected, desired);
    if (desired && __atomic_load_n((jn_ref_t*)slot, __ATOMIC_SEQ_CST) != jn_encode(expected)) return 0;
    jn_ref_acquire_at(self, slot, desired);
    int swapped = jn_ref_cas(slot, expected, desired);
    jn_ref_release_at(self, slot, swapped ? expected : desired);
    return swapped;
}

void* __jnative_rc_swap_in_ref(void* slot, void* value, void** hold, void* self) {
    jn_ref_acquire_at(self, slot, value);
    void* old = jn_ref_xchg(slot, value);
    if (hold != NULL) jn_hold_set(hold, old);
    jn_ref_release_at(self, slot, old);
    return old;
}

void __jnative_rc_store_ref(void* slot, void* value, void* self) {
    if (!value) {
        void* old = jn_ref_xchg(slot, NULL);
        if (old) jn_ref_release_at(self, slot, old);
        return;
    }
    jn_ref_t enc = jn_encode(value);
    if (__atomic_load_n((jn_ref_t*)slot, __ATOMIC_RELAXED) == enc) {
        jn_ref_t expected = enc;
        if (__atomic_compare_exchange_n((jn_ref_t*)slot, &expected, enc, 0, __ATOMIC_SEQ_CST, __ATOMIC_RELAXED)) return;
    }
    jn_ref_acquire_at(self, slot, value);
    void* old = jn_ref_xchg(slot, value);
    jn_ref_release_at(self, slot, old);
}

void __jnative_rc_store(void** addr, void* value, void* self) {
    if (!value) {
        void* old = __atomic_exchange_n(addr, (void*)NULL, __ATOMIC_SEQ_CST);
        if (old) jn_ref_release_at(self, addr, old);
        return;
    }
    if (__atomic_load_n(addr, __ATOMIC_RELAXED) == value) {
        void* expected = value;
        if (__atomic_compare_exchange_n(addr, &expected, value, 0, __ATOMIC_SEQ_CST, __ATOMIC_RELAXED)) return;
    }
    jn_ref_acquire_at(self, addr, value);
    void* old = __atomic_exchange_n(addr, value, __ATOMIC_SEQ_CST);
    jn_ref_release_at(self, addr, old);
}

void __jnative_rc_drop(void* p) {
    __jnative_rc_temp_dead(p);
}

static void jnative_rc_release_fields(void* obj) {
    jnative_rc_release_known_fields(obj, jn_rc_of(obj));
}

static void jnative_rc_release_known_fields(void* obj, JnRcInfo* info) {
    if (info == NULL) return;
    if (info->flags & JN_RC_REFERENCE) __jnative_weak_forget(obj);
    if (info->weak != NULL) {
        for (int32_t i = 1; i <= info->weak[0]; i++) __jnative_weak_store_ref((char*)obj + info->weak[i], NULL);
    }
    if (info->fields == NULL) return;
    int32_t n = info->fields[0];
    for (int32_t i = 1; i <= n; i++) {
        void* slot = (char*)obj + info->fields[i];
        void* v = jn_ref_xchg(slot, NULL);
        jn_ref_release_at(obj, slot, v);
    }
}

static void jnative_rc_release_elements(void* arr) {
    void* mirror = jn_obj_class(arr);
    if (mirror == NULL) return;
    JnRcInfo* info = jn_rc_info(mirror);
    if (!(info->flags & JN_RC_REF_ARRAY)) return;
    int32_t len = *(int32_t*)((char*)arr + JAVA_ARR_LENGTH_OFFSET);
    jn_ref_t* slots = jn_arr_slots(arr);
    for (int32_t i = 0; i < len; i++) {
        void* v = jn_ref_xchg(&slots[i], NULL);
        jn_ref_release(arr, v);
    }
}

#define JN_ARB_LOOSE   1u
#define JN_ARB_DEAD    2u
#define JN_ARB_QUEUED  4u
#define JN_ARB_TODO    8u
#define JN_ARB_SLOW    32u
#define JN_ARB_GONE    64u

typedef struct JnArbNode JnArbNode;

typedef struct JnArbRef {
    jn_ref_t from;
    jn_ref_t to;
    jn_ref_t next_in;
    jn_ref_t prev_in;
    jn_ref_t next_out;
    jn_ref_t prev_out;
    uint32_t n;
} JnArbRef;

typedef struct {
    size_t mask;
    JnArbRef* slots[];
} JnArbRefIndex;

struct JnArbNode {
    int64_t    rank;
    jn_ref_t   obj;
    jn_ref_t   parent;
    jn_ref_t   incoming;
    jn_ref_t   outgoing;
    jn_ref_t   incoming_index;
    uint32_t   children;
    uint32_t   nrefs;
    uint8_t    state;
    uint8_t    lock;
    uint16_t   rc_offset_plus_one;
};

_Static_assert(sizeof(JnArbNode) == 40, "JnArbNode layout");
_Static_assert(sizeof(JnArbRef) == 28, "JnArbRef layout");

#define JN_ARB_NODE(r) ((JnArbNode*)jn_pool_at(jn_arb_node_pool.base, (r), sizeof(JnArbNode)))
#define JN_ARB_REF(r)  ((JnArbRef*)jn_pool_at(jn_arb_ref_pool.base, (r), sizeof(JnArbRef)))
#define JN_ARB_IDX(r)  ((JnArbRefIndex*)jn_decode(r))
#define JN_ARB_OBJ(r)  (jn_decode(r))

#define JN_ARB_SHARD_BITS 10
#define JN_ARB_TOMB ((void*)1)

typedef struct __attribute__((aligned(64))) {
    int         lock;
    size_t      cap;
    size_t      used;
    void**      keys;
    JnArbNode** nodes;
} JnArbShard;

static JnArbShard jn_arb_shards[1u << JN_ARB_SHARD_BITS];
JN_LINE(int64_t, jn_arb_birth_rank, 0);
#define jn_arb_birth_rank (jn_arb_birth_rank_line.v)

#define JN_ARB_READER_SLOTS 64

typedef struct __attribute__((aligned(64))) {
    int64_t n;
} JnArbReaders;

static JnArbReaders     jn_arb_readers[JN_ARB_READER_SLOTS];
JN_LINE(int, jn_arb_writer, 0);
#define jn_arb_writer (jn_arb_writer_line.v)
JN_LINE(jn_mutex_t, jn_arb_write_lock, JN_MUTEX_INITIALIZER);
#define jn_arb_write_lock (jn_arb_write_lock_line.v)
JN_LINE(jn_mutex_t, jn_arb_gate_lock, JN_MUTEX_INITIALIZER);
#define jn_arb_gate_lock (jn_arb_gate_lock_line.v)
static jn_cond_t        jn_arb_gate_cond = JN_COND_INITIALIZER;
static jn_cond_t        jn_arb_reader_done = JN_COND_INITIALIZER;
static int              jn_arb_wait_slot = -1;
JN_LINE(int, jn_arb_gate_waiters, 0);
#define jn_arb_gate_waiters (jn_arb_gate_waiters_line.v)
JN_LINE(int, jn_arb_slow_busy, 0);
#define jn_arb_slow_busy (jn_arb_slow_busy_line.v)
#define JN_ARB_SLOW_BATCH 4096
static int              jn_arb_slot_counter;
static __thread int     jn_arb_slot = -1;
static __thread int     jn_arb_read_depth;
static __thread int     jn_arb_writing;
static __thread int     jn_arb_local_repair;
static uint64_t jn_stat_arb_local, jn_stat_arb_global, jn_stat_arb_waits;
// Local repair fallbacks: 0 trylock contention, 1 node limit, 2 dead not gone, 3 state/rank, 4 source.
static uint64_t jn_stat_arb_fail[5];
static jn_mutex_t       jn_arb_slow_lock = JN_MUTEX_INITIALIZER;
#define JN_ARB_SLOW_LOCAL 256
static __thread JnArbNode* jn_arb_slow_local[JN_ARB_SLOW_LOCAL];
static __thread size_t  jn_arb_slow_local_n;
static JnArbNode**      jn_arb_slow;
static size_t           jn_arb_slow_n;
static size_t           jn_arb_slow_cap;
static size_t           jn_arb_slow_head;
static __thread void**  jn_arb_dead;
static __thread size_t  jn_arb_dead_n;
static __thread size_t  jn_arb_dead_cap;
static __thread int     jn_arb_draining;

static int jn_arb_tracked(void* p);
static void jn_arb_drain(void);
static void jn_arb_slow_all(void);
static void jn_arb_slow_batches(int limited);
static void jn_arb_process(int limited);

static int jn_arb_info_tracked(JnRcInfo* info) {
    return info != NULL && (info->flags & JN_RC_ARB) != 0;
}

static int jn_arb_tracked(void* p) {
    JnRcRef r;
    return jn_rc_get(p, &r) && jn_rc_ref_tracked(&r);
}

void __jnative_rc_cyclic(void* p) {
    uint32_t* word = p == NULL ? NULL : jn_rc_word_locked(p);
    if (word != NULL) __atomic_or_fetch(word, JN_RC_CYCLIC, __ATOMIC_SEQ_CST);
}

void __jnative_rc_cyclic_object(void* p) {
    __atomic_fetch_or(jn_obj_rc_word(p), JN_RC_CYCLIC, __ATOMIC_RELAXED);
}

void* __jnative_stateless_lambda(void* vt, size_t size) {
    JnRcInfo* info = jn_rc_info(vt);
    // Only a class-specific record can own a singleton.
    void* cached = info->offset < 0 ? NULL : __atomic_load_n(&info->stateless_lambda, __ATOMIC_ACQUIRE);
    if (cached) return cached;
    void* obj = __jnative_obj_alloc(size);
    if (!obj) __jnative_throw_out_of_memory_error_ctx("lambda");
    jn_obj_set_class(obj, vt);
    if (info->offset < 0) return obj;
    *jn_obj_rc_word(obj) = JN_RC_IMMORTAL;
    if (__atomic_compare_exchange_n(&info->stateless_lambda, &cached, obj, 0,
                                    __ATOMIC_RELEASE, __ATOMIC_ACQUIRE)) return obj;
    jn_free_raw(obj);
    return cached;
}

void __jnative_rc_conservative(void* p) {
    JnRcRef r;
    if (jn_rc_get(p, &r) && jn_arb_info_tracked(r.info))
        __atomic_or_fetch(r.word, JN_RC_CYCLIC, __ATOMIC_SEQ_CST);
}

static inline void jn_arb_drop_reader(JnArbReaders* r) {
    if (__atomic_sub_fetch(&r->n, 1, __ATOMIC_SEQ_CST) == 0
            && __atomic_load_n(&jn_arb_wait_slot, __ATOMIC_SEQ_CST) == jn_arb_slot) {
        jn_mutex_lock(&jn_arb_gate_lock);
        pthread_cond_signal(&jn_arb_reader_done);
        jn_mutex_unlock(&jn_arb_gate_lock);
    }
}

static void jn_arb_read_enter(void) {
    if (jn_arb_writing) return;
    if (jn_arb_read_depth++ > 0) return;
    if (jn_arb_slot < 0) jn_arb_slot = __atomic_fetch_add(&jn_arb_slot_counter, 1, __ATOMIC_RELAXED) & (JN_ARB_READER_SLOTS - 1);
    JnArbReaders* r = &jn_arb_readers[jn_arb_slot];
    for (;;) {
        __atomic_add_fetch(&r->n, 1, __ATOMIC_SEQ_CST);
        if (!__atomic_load_n(&jn_arb_writer, __ATOMIC_SEQ_CST)) return;
        jn_arb_drop_reader(r);
        if (!__atomic_load_n(&jn_arb_writer, __ATOMIC_SEQ_CST)) continue;
        jn_mutex_lock(&jn_arb_gate_lock);
        if (jn_stats_on) __atomic_add_fetch(&jn_stat_arb_waits, 1, __ATOMIC_RELAXED);
        __atomic_add_fetch(&jn_arb_gate_waiters, 1, __ATOMIC_SEQ_CST);
        while (__atomic_load_n(&jn_arb_writer, __ATOMIC_SEQ_CST)) pthread_cond_wait(&jn_arb_gate_cond, &jn_arb_gate_lock);
        __atomic_sub_fetch(&jn_arb_gate_waiters, 1, __ATOMIC_SEQ_CST);
        jn_mutex_unlock(&jn_arb_gate_lock);
    }
}

static int jn_arb_read_leave(void) {
    if (jn_arb_writing || --jn_arb_read_depth > 0) return 0;
    jn_arb_drop_reader(&jn_arb_readers[jn_arb_slot]);
    return 1;
}

static void jn_arb_progress(void) {
    if (__atomic_load_n(&jn_arb_slow_n, __ATOMIC_RELAXED) >= JN_ARB_SLOW_BATCH) jn_arb_process(1);
}

static void jn_arb_read_exit(void) {
    if (jn_arb_read_leave() && jn_arb_dead_n) jn_arb_drain();
}

static void jn_arb_write_enter(void) {
    jn_mutex_lock(&jn_arb_write_lock);
    __atomic_store_n(&jn_arb_writer, 1, __ATOMIC_SEQ_CST);
    for (int i = 0; i < JN_ARB_READER_SLOTS; i++) {
        for (unsigned spin = 0; __atomic_load_n(&jn_arb_readers[i].n, __ATOMIC_SEQ_CST); spin++) {
            if (spin < 32) {
                jn_spin_pause(spin);
                continue;
            }
            // Only one writer can wait. Publish the slot before rechecking the reader count.
            jn_mutex_lock(&jn_arb_gate_lock);
            __atomic_store_n(&jn_arb_wait_slot, i, __ATOMIC_SEQ_CST);
            while (__atomic_load_n(&jn_arb_readers[i].n, __ATOMIC_SEQ_CST))
                pthread_cond_wait(&jn_arb_reader_done, &jn_arb_gate_lock);
            __atomic_store_n(&jn_arb_wait_slot, -1, __ATOMIC_SEQ_CST);
            jn_mutex_unlock(&jn_arb_gate_lock);
            break;
        }
    }
    jn_arb_writing = 1;
}

static void jn_arb_write_exit(void) {
    jn_arb_writing = 0;
    __atomic_store_n(&jn_arb_writer, 0, __ATOMIC_SEQ_CST);
    if (__atomic_load_n(&jn_arb_gate_waiters, __ATOMIC_SEQ_CST) != 0) {
        jn_mutex_lock(&jn_arb_gate_lock);
        pthread_cond_broadcast(&jn_arb_gate_cond);
        jn_mutex_unlock(&jn_arb_gate_lock);
    }
    jn_mutex_unlock(&jn_arb_write_lock);
}

static void jn_arb_node_lock(JnArbNode* n) {
    while (__atomic_exchange_n(&n->lock, (uint8_t)1, __ATOMIC_ACQUIRE)) {
        for (unsigned i = 0; __atomic_load_n(&n->lock, __ATOMIC_RELAXED); i++) jn_spin_pause(i);
    }
}

static void jn_arb_node_unlock(JnArbNode* n) {
    __atomic_store_n(&n->lock, (uint8_t)0, __ATOMIC_RELEASE);
}

static int jn_arb_node_trylock(JnArbNode* n) {
    return !__atomic_load_n(&n->lock, __ATOMIC_RELAXED)
        && !__atomic_exchange_n(&n->lock, (uint8_t)1, __ATOMIC_ACQUIRE);
}

static JnArbShard* jn_arb_shard(uintptr_t h) {
    return &jn_arb_shards[h >> (sizeof(uintptr_t) * 8 - JN_ARB_SHARD_BITS)];
}

static size_t jn_arb_shard_find(JnArbShard* s, void* obj, uintptr_t h) {
    if (s->cap == 0) return SIZE_MAX;
    size_t mask = s->cap - 1;
    size_t i = (size_t)h & mask;
    for (size_t probe = 0; probe < s->cap; probe++, i = (i + 1) & mask) {
        void* k = s->keys[i];
        if (k == obj) return i;
        if (k == NULL) return SIZE_MAX;
    }
    return SIZE_MAX;
}

static int jn_arb_shard_grow(JnArbShard* s) {
    size_t cap = s->cap == 0 ? 64 : s->cap * 2;
    void** keys = (void**)calloc(cap, sizeof(void*));
    JnArbNode** nodes = (JnArbNode**)calloc(cap, sizeof(JnArbNode*));
    if (keys == NULL || nodes == NULL) {
        free(keys);
        free(nodes);
        return 0;
    }
    size_t used = 0;
    for (size_t i = 0; i < s->cap; i++) {
        void* k = s->keys[i];
        if (k == NULL || k == JN_ARB_TOMB) continue;
        size_t j = (size_t)jnative_mix((uintptr_t)k) & (cap - 1);
        while (keys[j] != NULL) j = (j + 1) & (cap - 1);
        keys[j] = k;
        nodes[j] = s->nodes[i];
        used++;
    }
    free(s->keys);
    free(s->nodes);
    s->keys = keys;
    s->nodes = nodes;
    s->cap = cap;
    s->used = used;
    return 1;
}

JN_LINE(uint64_t, jn_arb_live_nodes, 0);
#define jn_arb_live_nodes (jn_arb_live_nodes_line.v)

static inline jn_ref_t* jn_arb_objslot(void* obj, JnRcInfo* info) {
    if (info == NULL) return NULL;
    if (info->arbslot >= 0) return (jn_ref_t*)((char*)obj + info->arbslot);
    if (!(info->flags & JN_RC_IS_ARRAY)) return NULL;
    int32_t f = __atomic_load_n((int32_t*)((char*)obj + JAVA_ARR_ELEM_SIZE_OFFSET), __ATOMIC_ACQUIRE);
    return (f & JAVA_ARR_FLAG_PREFIXED) ? (jn_ref_t*)((char*)obj - JAVA_ARR_PREFIX_ARB_OFFSET) : NULL;
}

#define JN_POOL_FREE_BATCH 1024
#define JN_POOL_REFILL     4096
#define JN_POOL_MAX        ((uint64_t)1 << 32)

typedef struct JnPoolBatch {
    jn_ref_t            head;
    size_t              n;
    struct JnPoolBatch* next;
} JnPoolBatch;

typedef struct {
    uint32_t n;
    jn_ref_t next[];
} JnPoolSaved;

typedef struct {
    char*         base;
    size_t        size;
    uint64_t      bump;
    size_t        committed;
    JnPoolBatch*  batches;
    jn_mutex_t    lock;
    int           pages_on;
    uint16_t*     live;
    uint8_t*      state;
    uint8_t*      idle;
    JnPoolSaved** saved;
    jn_mutex_t*   locks;
} __attribute__((aligned(64))) JnPool;

typedef struct {
    jn_ref_t head;
    size_t   n;
} JnPoolLocal;

static JnPool jn_arb_node_pool = { .size = sizeof(JnArbNode), .lock = JN_MUTEX_INITIALIZER };
static JnPool jn_arb_ref_pool = { .size = sizeof(JnArbRef), .lock = JN_MUTEX_INITIALIZER };
static __thread JnPoolLocal jn_arb_node_local;
static __thread JnPoolLocal jn_arb_ref_local;

static inline __attribute__((always_inline)) void* jn_pool_at(char* base, jn_ref_t i, size_t size) {
    return i == 0 ? NULL : base + (size_t)i * size;
}

static inline __attribute__((always_inline)) jn_ref_t jn_pool_id(char* base, const void* p, size_t size) {
    return p == NULL ? 0 : (jn_ref_t)((size_t)((const char*)p - base) / size);
}

#define JN_ARB_NODE_ID(n) jn_pool_id(jn_arb_node_pool.base, (n), sizeof(JnArbNode))
#define JN_ARB_REF_ID(r)  jn_pool_id(jn_arb_ref_pool.base, (r), sizeof(JnArbRef))
#define JN_POOL_NEXT(p, i) (*(jn_ref_t*)((p)->base + (size_t)(i) * (p)->size))

static void jn_pool_pages_init(JnPool* p) {
    size_t pages = (size_t)((JN_POOL_MAX * p->size) / JN_HEAP_PAGE) + 1;
    uint16_t* live = (uint16_t*)jn_page_table(pages * sizeof(uint16_t));
    uint8_t* state = (uint8_t*)jn_page_table(pages);
    uint8_t* idle = (uint8_t*)jn_page_table(pages);
    JnPoolSaved** saved = (JnPoolSaved**)jn_page_table(pages * sizeof(JnPoolSaved*));
    jn_mutex_t* locks = (jn_mutex_t*)malloc(JN_PAGE_LOCKS * sizeof(jn_mutex_t));
    if (live == NULL || state == NULL || idle == NULL || saved == NULL || locks == NULL) {
        free(locks);
        return;
    }
    for (int i = 0; i < JN_PAGE_LOCKS; i++) {
        jn_mutex_t init = JN_MUTEX_INITIALIZER;
        locks[i] = init;
    }
    p->live = live;
    p->state = state;
    p->idle = idle;
    p->saved = saved;
    p->locks = locks;
    __atomic_store_n(&p->pages_on, 1, __ATOMIC_RELEASE);
}

static size_t jn_pool_page_elems(JnPool* p, size_t pg, uint64_t* first) {
    uint64_t lo = (uint64_t)pg * JN_HEAP_PAGE;
    uint64_t hi = lo + JN_HEAP_PAGE;
    uint64_t f = (lo + p->size - 1) / p->size;
    uint64_t e = (hi + p->size - 1) / p->size;
    if (f == 0) f = 1;
    *first = f;
    return e > f ? (size_t)(e - f) : 0;
}

static void jn_pool_page_restore(JnPool* p, size_t pg) {
    for (;;) {
        uint8_t st = __atomic_load_n(&p->state[pg], __ATOMIC_SEQ_CST);
        if (st == JN_PAGE_NORMAL) return;
        if (st == JN_PAGE_BUSY) {
            jn_yield();
            continue;
        }
        jn_mutex_t* m = &p->locks[pg & (JN_PAGE_LOCKS - 1)];
        jn_mutex_lock(m);
        if (__atomic_load_n(&p->state[pg], __ATOMIC_ACQUIRE) == JN_PAGE_GONE) {
            jn_restore_idle_page(p->base + pg * JN_HEAP_PAGE);
            JnPoolSaved* saved = p->saved[pg];
            if (saved != NULL) {
                uint64_t first;
                jn_pool_page_elems(p, pg, &first);
                for (uint32_t i = 0; i < saved->n; i++) JN_POOL_NEXT(p, first + i) = saved->next[i];
                p->saved[pg] = NULL;
                free(saved);
            }
            __atomic_store_n(&p->state[pg], JN_PAGE_NORMAL, __ATOMIC_SEQ_CST);
        }
        jn_mutex_unlock(m);
        return;
    }
}

static inline void jn_pool_claim(JnPool* p, uint64_t first, uint64_t count) {
    if (!__atomic_load_n(&p->pages_on, __ATOMIC_ACQUIRE) || count == 0) return;
    size_t a = (size_t)((first * p->size) / JN_HEAP_PAGE);
    size_t b = (size_t)(((first + count) * p->size - 1) / JN_HEAP_PAGE);
    for (size_t pg = a; pg <= b; pg++) {
        __atomic_add_fetch(&p->live[pg], 1, __ATOMIC_SEQ_CST);
        if (__atomic_load_n(&p->state[pg], __ATOMIC_SEQ_CST) != JN_PAGE_NORMAL) jn_pool_page_restore(p, pg);
        if (__atomic_load_n(&p->idle[pg], __ATOMIC_RELAXED)) __atomic_store_n(&p->idle[pg], 0, __ATOMIC_RELAXED);
    }
}

static inline void jn_pool_unclaim(JnPool* p, uint64_t first, uint64_t count) {
    if (!__atomic_load_n(&p->pages_on, __ATOMIC_ACQUIRE) || count == 0) return;
    size_t a = (size_t)((first * p->size) / JN_HEAP_PAGE);
    size_t b = (size_t)(((first + count) * p->size - 1) / JN_HEAP_PAGE);
    for (size_t pg = a; pg <= b; pg++) __atomic_sub_fetch(&p->live[pg], 1, __ATOMIC_SEQ_CST);
}

static int jn_pool_page_take(JnPool* p, size_t pg) {
    uint64_t first;
    size_t n = jn_pool_page_elems(p, pg, &first);
    JnPoolSaved* saved = NULL;
    if (n > 0) {
        saved = (JnPoolSaved*)malloc(sizeof(JnPoolSaved) + n * sizeof(jn_ref_t));
        if (saved == NULL) return 0;
        saved->n = (uint32_t)n;
    }
    jn_mutex_t* m = &p->locks[pg & (JN_PAGE_LOCKS - 1)];
    jn_mutex_lock(m);
    if (__atomic_load_n(&p->state[pg], __ATOMIC_SEQ_CST) != JN_PAGE_NORMAL) {
        jn_mutex_unlock(m);
        free(saved);
        return 0;
    }
    __atomic_store_n(&p->state[pg], JN_PAGE_BUSY, __ATOMIC_SEQ_CST);
    if (__atomic_load_n(&p->live[pg], __ATOMIC_SEQ_CST) != 0) {
        __atomic_store_n(&p->state[pg], JN_PAGE_NORMAL, __ATOMIC_SEQ_CST);
        jn_mutex_unlock(m);
        free(saved);
        return 0;
    }
    for (uint32_t i = 0; i < (uint32_t)n; i++) saved->next[i] = JN_POOL_NEXT(p, first + i);
    p->saved[pg] = saved;
    jn_mutex_unlock(m);
    return 1;
}

static void jn_pool_sweep(JnPool* p) {
    if (!__atomic_load_n(&p->pages_on, __ATOMIC_ACQUIRE)) return;
    uint64_t bump = __atomic_load_n(&p->bump, __ATOMIC_ACQUIRE);
    size_t pages = (size_t)((bump * p->size) / JN_HEAP_PAGE);
    size_t run = 0;
    for (size_t pg = 0; pg <= pages; pg++) {
        int taken = 0;
        if (pg < pages
            && __atomic_load_n(&p->live[pg], __ATOMIC_RELAXED) == 0
            && __atomic_load_n(&p->state[pg], __ATOMIC_RELAXED) == JN_PAGE_NORMAL) {
            if (!__atomic_load_n(&p->idle[pg], __ATOMIC_RELAXED)) {
                __atomic_store_n(&p->idle[pg], 1, __ATOMIC_RELAXED);
            } else {
                taken = jn_pool_page_take(p, pg);
            }
        }
        if (taken) {
            run++;
            continue;
        }
        if (run == 0) continue;
        size_t start = pg - run;
        jn_release_idle_pages(p->base + start * JN_HEAP_PAGE, run * JN_HEAP_PAGE);
        for (size_t q = start; q < pg; q++) __atomic_store_n(&p->state[q], JN_PAGE_GONE, __ATOMIC_SEQ_CST);
        run = 0;
    }
}

static int jn_pool_refill(JnPool* p, JnPoolLocal* l) {
    jn_mutex_lock(&p->lock);
    JnPoolBatch* b = p->batches;
    if (b != NULL) {
        p->batches = b->next;
        jn_mutex_unlock(&p->lock);
        l->head = b->head;
        l->n = b->n;
        free(b);
        return 1;
    }
    if (p->base == NULL) {
        char* base = (char*)jn_vm_reserve((size_t)(JN_POOL_MAX * p->size));
        if (base == NULL) {
            jn_mutex_unlock(&p->lock);
            return 0;
        }
        p->base = base;
        p->bump = 1;
        jn_pool_pages_init(p);
    }
    uint64_t first = p->bump;
    uint64_t end = first + JN_POOL_REFILL;
    if (end > JN_POOL_MAX) {
        jn_mutex_unlock(&p->lock);
        return 0;
    }
    size_t need = (size_t)(end * p->size);
    while (p->committed < need) {
        if ((p->pages_on && !jn_extend_tables(p->live, p->state, p->idle, p->saved,
                                              p->committed, JN_HEAP_COMMIT))
            || !jn_vm_commit(p->base + p->committed, (size_t)JN_HEAP_COMMIT)) {
            jn_mutex_unlock(&p->lock);
            return 0;
        }
        p->committed += (size_t)JN_HEAP_COMMIT;
    }
    jn_pool_claim(p, first, end - first);
    for (uint64_t i = first; i + 1 < end; i++) JN_POOL_NEXT(p, i) = (jn_ref_t)(i + 1);
    JN_POOL_NEXT(p, end - 1) = l->head;
    jn_pool_unclaim(p, first, end - first);
    l->head = (jn_ref_t)first;
    l->n += JN_POOL_REFILL;
    __atomic_store_n(&p->bump, end, __ATOMIC_RELEASE);
    jn_mutex_unlock(&p->lock);
    return 1;
}

static void* jn_pool_alloc(JnPool* p, JnPoolLocal* l) {
    if (l->head == 0 && !jn_pool_refill(p, l)) return NULL;
    jn_ref_t i = l->head;
    char* e = p->base + (size_t)i * p->size;
    jn_pool_claim(p, i, 1);
    l->head = *(jn_ref_t*)e;
    l->n--;
    memset(e, 0, p->size);
    return e;
}

static void jn_pool_publish(JnPool* p, jn_ref_t head, size_t n) {
    JnPoolBatch* b = (JnPoolBatch*)malloc(sizeof(JnPoolBatch));
    if (b == NULL) return;
    b->head = head;
    b->n = n;
    jn_mutex_lock(&p->lock);
    b->next = p->batches;
    p->batches = b;
    jn_mutex_unlock(&p->lock);
}

static void jn_pool_free(JnPool* p, JnPoolLocal* l, jn_ref_t i) {
    JN_POOL_NEXT(p, i) = l->head;
    jn_pool_unclaim(p, i, 1);
    l->head = i;
    l->n++;
    if (l->n < 2 * JN_POOL_FREE_BATCH) return;
    jn_ref_t tail = l->head;
    for (size_t k = 1; k < JN_POOL_FREE_BATCH; k++) {
        jn_pool_claim(p, tail, 1);
        jn_ref_t next = JN_POOL_NEXT(p, tail);
        jn_pool_unclaim(p, tail, 1);
        tail = next;
    }
    jn_ref_t head = l->head;
    jn_pool_claim(p, tail, 1);
    l->head = JN_POOL_NEXT(p, tail);
    l->n -= JN_POOL_FREE_BATCH;
    JN_POOL_NEXT(p, tail) = 0;
    jn_pool_unclaim(p, tail, 1);
    jn_pool_publish(p, head, JN_POOL_FREE_BATCH);
}

static void jn_pool_thread_exit(JnPool* p, JnPoolLocal* l) {
    if (l->head == 0) return;
    jn_pool_publish(p, l->head, l->n);
    l->head = 0;
    l->n = 0;
}

static void jn_arb_slab_free(JnArbNode* n) {
    __atomic_store_n(&n->obj, (jn_ref_t)0, __ATOMIC_RELAXED);
    jn_pool_free(&jn_arb_node_pool, &jn_arb_node_local, JN_ARB_NODE_ID(n));
}

static void jn_pools_sweep(void) {
    jn_pool_sweep(&jn_arb_node_pool);
    jn_pool_sweep(&jn_arb_ref_pool);
}

static void jn_arb_slab_thread_exit(void) {
    jn_pool_thread_exit(&jn_arb_node_pool, &jn_arb_node_local);
    jn_pool_thread_exit(&jn_arb_ref_pool, &jn_arb_ref_local);
}

static JnArbNode* jn_arb_new_node(void* obj, JnRcInfo* info) {
    JnArbNode* n = (JnArbNode*)jn_pool_alloc(&jn_arb_node_pool, &jn_arb_node_local);
    if (n == NULL) return NULL;
    n->obj = jn_encode(obj);
    // Cache immutable field offsets in node padding. Arrays still check their managed flag.
    n->rc_offset_plus_one = info->offset >= 0 && info->offset < UINT16_MAX ? info->offset + 1 : 0;
    n->rank = __atomic_sub_fetch(&jn_arb_birth_rank, 1, __ATOMIC_RELAXED);
    if (jn_stats_on) __atomic_add_fetch(&jn_arb_live_nodes, 1, __ATOMIC_RELAXED);
    return n;
}

static JnArbNode* jn_arb_find_known(void* obj, JnRcInfo* info) {
    jn_ref_t* slot = jn_arb_objslot(obj, info);
    if (slot != NULL) return JN_ARB_NODE(__atomic_load_n(slot, __ATOMIC_ACQUIRE));
    uintptr_t h = jnative_mix((uintptr_t)obj);
    JnArbShard* s = jn_arb_shard(h);
    jn_spin_lock(&s->lock);
    size_t i = jn_arb_shard_find(s, obj, h);
    JnArbNode* n = i == SIZE_MAX ? NULL : s->nodes[i];
    jn_spin_unlock(&s->lock);
    return n;
}

static JnArbNode* jn_arb_find(void* obj) {
    return jn_arb_find_known(obj, jn_rc_of(obj));
}

static void jn_arb_node_free(JnArbNode* n);

static void jn_life_registered(void* obj, JnRcInfo* info) {
    JnLife* life = jn_life_for(obj, info);
    if (life) __atomic_add_fetch(&life->arb, 1, __ATOMIC_RELAXED);
}

static JnArbNode* jn_arb_node(void* obj, JnRcInfo* info) {
    jn_ref_t* slot = jn_arb_objslot(obj, info);
    if (slot != NULL) {
        JnArbNode* found = JN_ARB_NODE(__atomic_load_n(slot, __ATOMIC_ACQUIRE));
        if (found != NULL) return found;
        JnArbNode* fresh = jn_arb_new_node(obj, info);
        if (fresh == NULL) return NULL;
        jn_ref_t expected = 0;
        if (__atomic_compare_exchange_n(slot, &expected, JN_ARB_NODE_ID(fresh), 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            if (jn_birth) jn_life_registered(obj, info);
            return fresh;
        }
        jn_arb_node_free(fresh);
        return JN_ARB_NODE(expected);
    }
    uintptr_t h = jnative_mix((uintptr_t)obj);
    JnArbShard* s = jn_arb_shard(h);
    jn_spin_lock(&s->lock);
    size_t i = jn_arb_shard_find(s, obj, h);
    if (i != SIZE_MAX) {
        JnArbNode* found = s->nodes[i];
        jn_spin_unlock(&s->lock);
        return found;
    }
    if ((s->used + 1) * 2 > s->cap && !jn_arb_shard_grow(s)) {
        jn_spin_unlock(&s->lock);
        return NULL;
    }
    JnArbNode* n = jn_arb_new_node(obj, info);
    if (n == NULL) {
        jn_spin_unlock(&s->lock);
        return NULL;
    }
    size_t mask = s->cap - 1;
    size_t j = (size_t)h & mask;
    while (s->keys[j] != NULL && s->keys[j] != JN_ARB_TOMB) j = (j + 1) & mask;
    if (s->keys[j] == NULL) s->used++;
    s->keys[j] = obj;
    s->nodes[j] = n;
    jn_spin_unlock(&s->lock);
    if (jn_birth) jn_life_registered(obj, info);
    return n;
}

static void jn_arb_unmap_known(JnArbNode* n, JnRcInfo* info) {
    void* obj = JN_ARB_OBJ(n->obj);
    jn_ref_t* slot = jn_arb_objslot(obj, info);
    if (slot != NULL) {
        jn_ref_t expected = JN_ARB_NODE_ID(n);
        __atomic_compare_exchange_n(slot, &expected, 0, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
        return;
    }
    uintptr_t h = jnative_mix((uintptr_t)obj);
    JnArbShard* s = jn_arb_shard(h);
    jn_spin_lock(&s->lock);
    size_t i = jn_arb_shard_find(s, obj, h);
    if (i != SIZE_MAX && s->nodes[i] == n) {
        s->keys[i] = JN_ARB_TOMB;
        s->nodes[i] = NULL;
    }
    jn_spin_unlock(&s->lock);
}

static void jn_arb_unmap(JnArbNode* n) {
    jn_arb_unmap_known(n, jn_rc_of(JN_ARB_OBJ(n->obj)));
}

static void jn_arb_node_free(JnArbNode* n) {
    if (jn_stats_on) __atomic_sub_fetch(&jn_arb_live_nodes, 1, __ATOMIC_RELAXED);
    jn_arb_slab_free(n);
}

static void jn_arb_trace(const char* what, JnArbNode* n, JnArbNode* root);

static inline uint32_t* jn_arb_word(JnArbNode* n) {
    void* obj = JN_ARB_OBJ(n->obj);
    if (!n->rc_offset_plus_one) return jn_rc_word_locked(obj);
    return (uint32_t*)((char*)obj + (n->rc_offset_plus_one - 1));
}

static uint32_t jn_arb_rc(JnArbNode* n) {
    uint32_t* word = jn_arb_word(n);
    if (word == NULL) return 1;
    uint32_t w = __atomic_load_n(word, __ATOMIC_SEQ_CST);
    if (w & (JN_RC_STACK | JN_RC_IMMORTAL)) return 1;
    return w & JN_RC_COUNT;
}

static int jn_arb_claim(JnArbNode* n) {
    uint32_t* word = jn_arb_word(n);
    if (word == NULL) return 0;
    return jn_rc_claim_zero(JN_ARB_OBJ(n->obj), word);
}

#define JN_ARB_REF_INDEX_THRESHOLD 8

static JnArbRef** jn_arb_ref_index_slot(JnArbRefIndex* index, JnArbNode* from) {
    jn_ref_t key = JN_ARB_NODE_ID(from);
    size_t i = (size_t)jnative_mix((uintptr_t)from) & index->mask;
    while (index->slots[i] != NULL && index->slots[i]->from != key) {
        i = (i + 1) & index->mask;
    }
    return &index->slots[i];
}

/* The incoming list owns the edges. The optional index only accelerates lookup. */
static int jn_arb_ref_reindex(JnArbNode* to) {
    size_t cap = 2 * JN_ARB_REF_INDEX_THRESHOLD;
    size_t max_cap = (SIZE_MAX - sizeof(JnArbRefIndex)) / sizeof(JnArbRef*);
    while (cap / 2 < to->nrefs) {
        if (cap > max_cap / 2) return 0;
        cap *= 2;
    }
    JnArbRefIndex* index = (JnArbRefIndex*)__jnative_obj_alloc(sizeof(*index) + cap * sizeof(JnArbRef*));
    if (index == NULL) return 0;
    memset(index, 0, sizeof(*index) + cap * sizeof(JnArbRef*));
    index->mask = cap - 1;
    for (JnArbRef* ref = JN_ARB_REF(to->incoming); ref != NULL; ref = JN_ARB_REF(ref->next_in)) {
        *jn_arb_ref_index_slot(index, JN_ARB_NODE(ref->from)) = ref;
    }
    jn_obj_free(JN_ARB_IDX(to->incoming_index));
    to->incoming_index = jn_encode(index);
    return 1;
}

static JnArbRef* jn_arb_ref_find(JnArbNode* from, JnArbNode* to) {
    if (JN_ARB_IDX(to->incoming_index) != NULL) return *jn_arb_ref_index_slot(JN_ARB_IDX(to->incoming_index), from);
    for (JnArbRef* ref = JN_ARB_REF(to->incoming); ref != NULL; ref = JN_ARB_REF(ref->next_in)) {
        if (JN_ARB_NODE(ref->from) == from) return ref;
    }
    return NULL;
}

/* Both endpoints are locked during a mutation, or the graph writer owns them. */
static void jn_arb_ref_link(JnArbRef* ref, JnArbNode* from, JnArbNode* to) {
    jn_ref_t self = JN_ARB_REF_ID(ref);
    *ref = (JnArbRef){
        .from = JN_ARB_NODE_ID(from), .to = JN_ARB_NODE_ID(to), .n = 1,
        .next_in = to->incoming, .prev_in = 0,
        .next_out = from->outgoing, .prev_out = 0
    };
    if (ref->next_in != 0) JN_ARB_REF(ref->next_in)->prev_in = self;
    if (ref->next_out != 0) JN_ARB_REF(ref->next_out)->prev_out = self;
    to->incoming = self;
    from->outgoing = self;
    to->nrefs++;

    JnArbRefIndex* index = JN_ARB_IDX(to->incoming_index);
    if (index != NULL && to->nrefs <= (index->mask + 1) / 2) {
        *jn_arb_ref_index_slot(index, from) = ref;
    } else if (to->nrefs >= JN_ARB_REF_INDEX_THRESHOLD && !jn_arb_ref_reindex(to)) {
        jn_obj_free(index);
        to->incoming_index = 0;
    }
}

static void jn_arb_ref_unlink(JnArbRef* ref) {
    JnArbNode* from = JN_ARB_NODE(ref->from);
    JnArbNode* to = JN_ARB_NODE(ref->to);
    if (ref->prev_in != 0) JN_ARB_REF(ref->prev_in)->next_in = ref->next_in;
    else to->incoming = ref->next_in;
    if (ref->next_in != 0) JN_ARB_REF(ref->next_in)->prev_in = ref->prev_in;
    if (ref->prev_out != 0) JN_ARB_REF(ref->prev_out)->next_out = ref->next_out;
    else from->outgoing = ref->next_out;
    if (ref->next_out != 0) JN_ARB_REF(ref->next_out)->prev_out = ref->prev_out;
    to->nrefs--;
    JnArbRefIndex* index = JN_ARB_IDX(to->incoming_index);
    if (index != NULL) {
        JnArbRef** removed = jn_arb_ref_index_slot(index, from);
        *removed = NULL;
        size_t i = ((size_t)(removed - index->slots) + 1) & index->mask;
        while (index->slots[i] != NULL) {
            JnArbRef* displaced = index->slots[i];
            index->slots[i] = NULL;
            *jn_arb_ref_index_slot(index, JN_ARB_NODE(displaced->from)) = displaced;
            i = (i + 1) & index->mask;
        }
        if (to->nrefs < JN_ARB_REF_INDEX_THRESHOLD / 2) {
            jn_obj_free(index);
            to->incoming_index = 0;
        } else if (to->nrefs <= (index->mask + 1) / 8) {
            jn_arb_ref_reindex(to);
        }
    }
    if (JN_ARB_NODE(to->parent) == from) {
        to->parent = 0;
        from->children--;
    }
    jn_pool_free(&jn_arb_ref_pool, &jn_arb_ref_local, JN_ARB_REF_ID(ref));
}

static void jn_arb_defer_dead(void* obj) {
    if (jn_arb_dead_n == jn_arb_dead_cap) {
        size_t cap = jn_arb_dead_cap == 0 ? 64 : jn_arb_dead_cap * 2;
        void** grown = (void**)realloc(jn_arb_dead, cap * sizeof(void*));
        if (grown == NULL) __jnative_throw_out_of_memory_error_ctx("arborescent reclamation");
        jn_arb_dead = grown;
        jn_arb_dead_cap = cap;
    }
    jn_arb_dead[jn_arb_dead_n++] = obj;
}

// The caller holds the node lock or exclusive graph access.
static void jn_arb_defer_slow_locked(JnArbNode* n) {
    if (n->state & (JN_ARB_SLOW | JN_ARB_DEAD)) return;
    n->state |= JN_ARB_SLOW;
    jn_arb_slow_local[jn_arb_slow_local_n++] = n;
    if (jn_arb_slow_local_n == JN_ARB_SLOW_LOCAL) jn_arb_slow_flush();
}

static void jn_arb_slow_flush(void) {
    size_t k = jn_arb_slow_local_n;
    if (k == 0) return;
    jn_mutex_lock(&jn_arb_slow_lock);
    size_t count = __atomic_load_n(&jn_arb_slow_n, __ATOMIC_RELAXED);
    if (count + k > jn_arb_slow_cap) {
        size_t cap = jn_arb_slow_cap == 0 ? 1024 : jn_arb_slow_cap;
        while (cap < count + k) cap *= 2;
        JnArbNode** grown = (JnArbNode**)realloc(jn_arb_slow, cap * sizeof(JnArbNode*));
        if (grown == NULL) {
            jn_mutex_unlock(&jn_arb_slow_lock);
            __jnative_throw_out_of_memory_error_ctx("arborescent repair");
        }
        // Unwrap the prefix into the new half before changing the ring modulus.
        if (jn_arb_slow_head + count > jn_arb_slow_cap)
            memcpy(grown + jn_arb_slow_cap, grown, (jn_arb_slow_head + count - jn_arb_slow_cap) * sizeof(*grown));
        jn_arb_slow = grown;
        jn_arb_slow_cap = cap;
    }
    size_t tail = (jn_arb_slow_head + count) % jn_arb_slow_cap;
    size_t first = jn_arb_slow_cap - tail;
    if (first > k) first = k;
    memcpy(jn_arb_slow + tail, jn_arb_slow_local, first * sizeof(*jn_arb_slow));
    if (first < k) memcpy(jn_arb_slow, jn_arb_slow_local + first, (k - first) * sizeof(*jn_arb_slow));
    __atomic_store_n(&jn_arb_slow_n, count + k, __ATOMIC_RELEASE);
    jn_arb_slow_local_n = 0;
    jn_mutex_unlock(&jn_arb_slow_lock);
}

static void jn_arb_drain(void) {
    if (jn_arb_draining || jn_arb_read_depth != 0 || jn_arb_writing) return;
    jn_arb_draining = 1;
    while (jn_arb_dead_n != 0) {
        void* obj = jn_arb_dead[--jn_arb_dead_n];
        jn_rc_release_now(obj);
    }
    jn_arb_draining = 0;
}

static void jn_arb_clear_slot(JnArbNode* from, jn_ref_t* slot) {
    void* value = jn_ref_get_acq(slot);
    if (value == NULL || value == JN_ARB_OBJ(from->obj)) return;
    JnArbRef* only = JN_ARB_REF(from->outgoing);
    if (only && !only->next_out) {
        if (JN_ARB_OBJ(JN_ARB_NODE(only->to)->obj) == value) jn_ref_put_rel(slot, NULL);
        return;
    }
    if (jn_arb_local_repair) {
        // A non-ARB field can reference an unrelated, unlocked component.
        // Search the locked source instead of probing that target's index.
        for (JnArbRef* r = JN_ARB_REF(from->outgoing); r; r = JN_ARB_REF(r->next_out)) {
            if (JN_ARB_OBJ(JN_ARB_NODE(r->to)->obj) == value) {
                jn_ref_put_rel(slot, NULL);
                break;
            }
        }
        return;
    }
    if (!jn_arb_tracked(value)) return;
    JnArbNode* to = jn_arb_find(value);
    if (to != NULL && jn_arb_ref_find(from, to) != NULL) {
        jn_ref_put_rel(slot, NULL);
    }
}

static void jn_arb_clear_slots(JnArbNode* node, JnRcInfo* info) {
    if (node->outgoing == 0) return;
    void* obj = JN_ARB_OBJ(node->obj);
    if (info == NULL) return;
    if (info->flags & JN_RC_IS_ARRAY) {
        if (!(info->flags & JN_RC_REF_ARRAY)) return;
        int32_t len = *(int32_t*)((char*)obj + JAVA_ARR_LENGTH_OFFSET);
        jn_ref_t* slots = jn_arr_slots(obj);
        for (int32_t i = 0; i < len; i++) jn_arb_clear_slot(node, &slots[i]);
        return;
    }
    if (info->fields == NULL) return;
    for (int32_t i = 1; i <= info->fields[0]; i++) {
        // The same target may also be owned by an ordinary counted
        // field. Leave that slot for the regular decrement at destruction.
        int counted = 0;
        if (info->acyclic) {
            for (int32_t j = 1; j <= info->acyclic[0]; j++) {
                if (info->acyclic[j] == info->fields[i]) { counted = 1; break; }
            }
        }
        if (counted) continue;
        jn_arb_clear_slot(node, (jn_ref_t*)((char*)obj + info->fields[i]));
    }
}

static int jn_arb_pending(JnArbNode* n) {
    return JN_ARB_NODE(n->parent) == NULL && jn_arb_rc(n) == 0;
}

#define JN_ARB_RANK_LIMIT (INT64_MAX / 4)

static int jn_arb_try_parent_locked(JnArbNode* child, JnArbNode* cand) {
    if (cand->rank < child->rank) {
        child->parent = JN_ARB_NODE_ID(cand);
        cand->children++;
        return 1;
    }
    if (child->children == 0 && cand->rank < JN_ARB_RANK_LIMIT) {
        child->rank = cand->rank + 1;
        child->parent = JN_ARB_NODE_ID(cand);
        cand->children++;
        return 1;
    }
    return 0;
}

static int jn_arb_try_source_locked(JnArbNode* root, int queued);

// Consumes the node lock. Retries must drop it before changing lock order.
static void jn_arb_reattach_locked(JnArbNode* n) {
    for (;;) {
        if ((n->state & JN_ARB_DEAD) || JN_ARB_NODE(n->parent) != NULL) {
            jn_arb_node_unlock(n);
            return;
        }
        // The sealed zero-count entry will revisit this root when its holds expire.
        uint32_t* word = jn_arb_word(n);
        if (!word || (__atomic_load_n(word, __ATOMIC_SEQ_CST)
                & (JN_RC_COUNT | JN_RC_STACK | JN_RC_IMMORTAL | JN_RC_ZCT))) {
            jn_arb_node_unlock(n);
            return;
        }
        if (n->nrefs == 0) {
            if (!jn_recon_active || !n->outgoing) {
                if (!jn_arb_claim(n)) {
                    jn_arb_node_unlock(n);
                    return;
                }
                jn_arb_trace("reattach-dead", n, NULL);
                n->state |= JN_ARB_DEAD;
                jn_arb_node_unlock(n);
                jn_arb_defer_dead(JN_ARB_OBJ(n->obj));
                return;
            }
            if (!(n->state & JN_ARB_SLOW) &&
                (!jn_recon_collect_sources || !jn_arb_try_source_locked(n, 0)))
                jn_arb_defer_slow_locked(n);
            jn_arb_node_unlock(n);
            return;
        }
        int restart = 0;
        for (JnArbRef* ref = JN_ARB_REF(n->incoming); ref != NULL; ref = JN_ARB_REF(ref->next_in)) {
            JnArbNode* cand = JN_ARB_NODE(ref->from);
            if (cand == n) continue;
            if ((uintptr_t)cand < (uintptr_t)n) {
                if (!jn_arb_node_trylock(cand)) {
                    restart = 1;
                    break;
                }
            } else {
                jn_arb_node_lock(cand);
            }
            int ok = !(cand->state & JN_ARB_DEAD) && !jn_arb_pending(cand)
                && jn_arb_try_parent_locked(n, cand);
            jn_arb_node_unlock(cand);
            if (ok) {
                jn_arb_node_unlock(n);
                return;
            }
        }
        // A mutator cannot collect this component without a sealed snapshot.
        // Schedule its root once instead of traversing the graph twice.
        if (!restart && !jn_recon_active) {
            jn_arb_claim(n);
            jn_arb_node_unlock(n);
            return;
        }
        if (!restart) jn_arb_defer_slow_locked(n);
        jn_arb_node_unlock(n);
        if (restart) {
            jn_yield();
            jn_arb_node_lock(n);
            continue;
        }
        return;
    }
}

static void jn_arb_lock_pair(JnArbNode* a, JnArbNode* b) {
    if ((uintptr_t)a < (uintptr_t)b) {
        jn_arb_node_lock(a);
        jn_arb_node_lock(b);
    } else {
        jn_arb_node_lock(b);
        jn_arb_node_lock(a);
    }
}

static void jn_arb_edge_add(void* src, void* dst, JnRcInfo* owner, JnRcInfo* value) {
    if (jn_birth) {
        JnLife* life = jn_life_for(src, owner);
        if (life) __atomic_add_fetch(&life->edge_add, 1, __ATOMIC_RELAXED);
    }
    jn_arb_read_enter();
    JnArbNode* s = jn_arb_node(src, owner);
    JnArbNode* d = s == NULL ? NULL : jn_arb_node(dst, value);
    if (d == NULL) {
        jn_arb_read_exit();
        __jnative_throw_out_of_memory_error_ctx("arborescent node");
    }
    jn_arb_lock_pair(s, d);
    JnArbRef* ref = jn_arb_ref_find(s, d);
    if (ref != NULL) {
        ref->n++;
    } else {
        ref = (JnArbRef*)jn_pool_alloc(&jn_arb_ref_pool, &jn_arb_ref_local);
        if (ref == NULL) {
            jn_arb_node_unlock(d);
            jn_arb_node_unlock(s);
            jn_arb_read_exit();
            __jnative_throw_out_of_memory_error_ctx("arborescent referrers");
        }
        jn_arb_ref_link(ref, s, d);
        // Link a new child while both endpoints are already locked.
        if (!d->parent && d->nrefs == 1 && !(s->state & JN_ARB_DEAD)
                && !(d->state & JN_ARB_DEAD) && !jn_arb_pending(s) && !jn_arb_rc(d))
            jn_arb_try_parent_locked(d, s);
    }
    jn_arb_node_unlock(d);
    jn_arb_node_unlock(s);
    jn_arb_read_exit();
}

static int jn_arb_edge_remove(void* src, void* dst, JnRcInfo* owner, JnRcInfo* value) {
    if (jn_birth) {
        JnLife* life = jn_life_for(src, owner);
        if (life) __atomic_add_fetch(&life->edge_remove, 1, __ATOMIC_RELAXED);
    }
    jn_arb_read_enter();
    JnArbNode* s = jn_arb_find_known(src, owner);
    JnArbNode* d = s == NULL ? NULL : jn_arb_find_known(dst, value);
    int found = 0;
    if (d != NULL) {
        jn_arb_lock_pair(s, d);
        JnArbRef* ref = jn_arb_ref_find(s, d);
        found = ref != NULL;
        int orphan = 0;
        if (ref != NULL && --ref->n == 0) {
            jn_arb_ref_unlink(ref);
            orphan = JN_ARB_NODE(d->parent) == NULL;
        }
        jn_arb_node_unlock(s);
        if (orphan) jn_arb_reattach_locked(d);
        else jn_arb_node_unlock(d);
    }
    jn_arb_read_exit();
    return found;
}

// The decrement and reconciliation paths already hold the graph read lock
// across the zero transition. Keep it until the node has been reattached.
static void jn_arb_root_zero_locked(void* p, uint32_t* word, JnRcInfo* info) {
    JnArbNode* n = jn_arb_find_known(p, info);
    if (!n && word && jn_rc_claim_zero(p, word)) {
        n = jn_arb_find_known(p, info);
        if (!n) jn_arb_defer_dead(p);
        else jn_rc_unretire(word);
    }
    if (n != NULL) {
        jn_arb_node_lock(n);
        jn_arb_reattach_locked(n);
    }
}

static void jn_arb_detach(JnArbNode* n) {
    while (JN_ARB_REF(n->incoming) != NULL) jn_arb_ref_unlink(JN_ARB_REF(n->incoming));
    while (JN_ARB_REF(n->outgoing) != NULL) {
        JnArbNode* target = JN_ARB_NODE(JN_ARB_REF(n->outgoing)->to);
        jn_arb_ref_unlink(JN_ARB_REF(n->outgoing));
        if (!(target->state & JN_ARB_DEAD) && JN_ARB_NODE(target->parent) == NULL && jn_arb_rc(target) == 0) {
            jn_arb_defer_slow_locked(target);
        }
    }
}

#define JN_ARB_RETIRE_BATCH 4096

static __thread JnArbNode** jn_arb_retired;
static __thread size_t      jn_arb_retired_n;
static __thread size_t      jn_arb_retired_cap;

static void jn_arb_retire_node(JnArbNode* n) {
    if (jn_arb_retired_n == jn_arb_retired_cap) {
        size_t cap = jn_arb_retired_cap == 0 ? 256 : jn_arb_retired_cap * 2;
        JnArbNode** grown = (JnArbNode**)realloc(jn_arb_retired, cap * sizeof(JnArbNode*));
        if (grown == NULL) __jnative_throw_out_of_memory_error_ctx("arborescent reclamation");
        jn_arb_retired = grown;
        jn_arb_retired_cap = cap;
    }
    jn_arb_retired[jn_arb_retired_n++] = n;
}

static void jn_arb_free_retired_locked(void) {
    while (jn_arb_retired_n != 0) jn_arb_node_free(jn_arb_retired[--jn_arb_retired_n]);
}

// Unmapped nodes cannot be acquired by new readers. Wait for each
// pre-existing slot to quiesce individually, without stopping arrivals
// on unrelated slots. Bound waiting on heavily shared slots.
static void jn_arb_reclaim_unmapped(void) {
    jn_mutex_lock(&jn_arb_write_lock);
    for (int i = 0; i < JN_ARB_READER_SLOTS; i++) {
        unsigned spins = 0;
        while (__atomic_load_n(&jn_arb_readers[i].n, __ATOMIC_SEQ_CST)) {
            if (++spins == 64) {
                jn_mutex_unlock(&jn_arb_write_lock);
                jn_arb_write_enter();
                jn_arb_free_retired_locked();
                jn_arb_write_exit();
                return;
            }
            jn_spin_pause(spins);
        }
    }
    jn_arb_free_retired_locked();
    jn_mutex_unlock(&jn_arb_write_lock);
}

static void jn_arb_free_retired(void) {
    if (jn_arb_retired_n == 0 || jn_arb_read_depth != 0 || jn_arb_writing) return;
    jn_arb_reclaim_unmapped();
}

// Inspect the node and, for deferred destruction, mark connected nodes dead
// in the same read section. A second lookup would race with graph repair.
static int jn_arb_forget_isolated(void* obj, int defer_connected) {
    jn_arb_read_enter();
    JnArbNode* n = jn_arb_find(obj);
    int done = 1;
    if (n != NULL) {
        jn_arb_node_lock(n);
        if (JN_ARB_REF(n->incoming) != NULL || JN_ARB_REF(n->outgoing) != NULL || (n->state & JN_ARB_DEAD)) {
            if (defer_connected) n->state |= JN_ARB_DEAD;
            jn_arb_node_unlock(n);
            done = 0;
        } else {
            n->state |= JN_ARB_DEAD | JN_ARB_GONE;
            int slow = (n->state & JN_ARB_SLOW) != 0;
            jn_arb_node_unlock(n);
            jn_arb_unmap(n);
            if (!slow) jn_arb_retire_node(n);
        }
    }
    jn_arb_read_exit();
    return done;
}

#define JN_ARB_FORGET_BATCH 256
static __thread void*  jn_arb_forgets[JN_ARB_FORGET_BATCH];
static __thread size_t jn_arb_forgets_n;

static int jn_arb_forget_deferred(void* obj) {
    if (jn_arb_find(obj) == NULL) return 0;
    if (jn_arb_writing || jn_arb_read_depth != 0) {
        jn_arb_forget(obj);
        return 0;
    }
    if (jn_arb_forget_isolated(obj, 1)) {
        if (jn_arb_retired_n >= JN_ARB_RETIRE_BATCH) jn_arb_free_retired();
        return 0;
    }
    jn_arb_forgets[jn_arb_forgets_n++] = obj;
    if (jn_arb_forgets_n == JN_ARB_FORGET_BATCH) jn_arb_forget_flush();
    return 1;
}

static void jn_arb_forget_flush(void) {
    size_t k = jn_arb_forgets_n;
    if (k == 0 || jn_arb_writing || jn_arb_read_depth != 0) return;
    void* objs[JN_ARB_FORGET_BATCH];
    memcpy(objs, jn_arb_forgets, k * sizeof(void*));
    jn_arb_forgets_n = 0;
    // Destruction has already released ordinary field references. Most
    // dead nodes are now isolated and need only a reader grace period.
    size_t pending = 0;
    jn_arb_read_enter();
    for (size_t i = 0; i < k; i++) {
        JnArbNode* n = jn_arb_find(objs[i]);
        if (n == NULL) continue;
        jn_arb_node_lock(n);
        if (n->incoming || n->outgoing) {
            void* tmp = objs[pending];
            objs[pending++] = objs[i];
            objs[i] = tmp;
        } else {
            n->state |= JN_ARB_DEAD | JN_ARB_GONE;
            jn_arb_unmap(n);
            if (!(n->state & JN_ARB_SLOW)) jn_arb_retire_node(n);
        }
        jn_arb_node_unlock(n);
    }
    jn_arb_read_leave();
    if (pending) {
        jn_arb_write_enter();
        for (size_t i = 0; i < pending; i++) {
            JnArbNode* n = jn_arb_find(objs[i]);
            if (!n) continue;
            n->state |= JN_ARB_DEAD | JN_ARB_GONE;
            jn_arb_detach(n);
            jn_arb_unmap(n);
            if (!(n->state & JN_ARB_SLOW)) jn_arb_node_free(n);
        }
        jn_arb_free_retired_locked();
        jn_arb_write_exit();
    } else {
        jn_arb_reclaim_unmapped();
    }
    for (size_t i = 0; i < k; i++) jn_free_raw(objs[i]);
}

static void jn_arb_forget(void* obj) {
    if (jn_arb_find(obj) == NULL) return;
    if (!jn_arb_writing && jn_arb_forget_isolated(obj, 0)) {
        if (jn_arb_retired_n >= JN_ARB_RETIRE_BATCH) jn_arb_free_retired();
        return;
    }
    jn_arb_write_enter();
    JnArbNode* n = jn_arb_find(obj);
    if (n != NULL) {
        n->state |= JN_ARB_DEAD | JN_ARB_GONE;
        jn_arb_detach(n);
        jn_arb_unmap(n);
        if (!(n->state & JN_ARB_SLOW)) jn_arb_node_free(n);
    }
    jn_arb_free_retired_locked();
    jn_arb_write_exit();
}

typedef struct {
    JnArbNode** items;
    size_t      head;
    size_t      n;
    size_t      cap;
    JnArbNode*  small[16];
} JnArbQueue;

static void jn_arb_q_push(JnArbQueue* q, JnArbNode* node) {
    if (q->n == q->cap) {
        if (q->head > 0) {
            memmove(q->items, q->items + q->head, (q->n - q->head) * sizeof(JnArbNode*));
            q->n -= q->head;
            q->head = 0;
        }
        if (q->n == q->cap) {
            size_t cap = q->cap == 0 ? 64 : q->cap * 2;
            JnArbNode** grown = (JnArbNode**)realloc(q->items == q->small ? NULL : q->items, cap * sizeof(JnArbNode*));
            if (grown == NULL) __jnative_throw_out_of_memory_error_ctx("arborescent repair");
            if (q->items == q->small) memcpy(grown, q->small, q->n * sizeof(*grown));
            q->items = grown;
            q->cap = cap;
        }
    }
    q->items[q->n++] = node;
}

static JnArbNode* jn_arb_q_pop(JnArbQueue* q) {
    if (q->head == q->n) {
        q->head = 0;
        q->n = 0;
        return NULL;
    }
    return q->items[q->head++];
}

static void jn_arb_q_enqueue(JnArbQueue* q, JnArbNode* node) {
    if (node->state & JN_ARB_QUEUED) return;
    node->state |= JN_ARB_QUEUED;
    jn_arb_q_push(q, node);
}

typedef struct {
    JnArbNode** items;
    size_t      n;
    size_t      cap;
    JnArbNode*  small[16];
} JnArbList;

static void jn_arb_list_add(JnArbList* l, JnArbNode* n) {
    if (l->n == l->cap) {
        size_t cap = l->cap == 0 ? 64 : l->cap * 2;
        JnArbNode** grown = (JnArbNode**)realloc(l->items == l->small ? NULL : l->items, cap * sizeof(JnArbNode*));
        if (grown == NULL) __jnative_throw_out_of_memory_error_ctx("arborescent repair");
        if (l->items == l->small) memcpy(grown, l->small, l->n * sizeof(*grown));
        l->items = grown;
        l->cap = cap;
    }
    l->items[l->n++] = n;
}

#define JN_ARB_RERANK_DEPTH 256
#define JN_ARB_RERANK_BUDGET 4096

static int jn_arb_rerank(JnArbNode* n, JnArbNode* origin, int64_t to, int depth) {
    if ((n->state & (JN_ARB_LOOSE | JN_ARB_DEAD)) || n == origin || depth > JN_ARB_RERANK_DEPTH) return 0;
    if (n->rank <= to) return 1;
    if (JN_ARB_NODE(n->parent) == NULL || JN_ARB_NODE(n->parent)->rank < to
        || jn_arb_rerank(JN_ARB_NODE(n->parent), origin, to - 1, depth + 1)) {
        n->rank = to;
        return 1;
    }
    return 0;
}

static int jn_arb_adopt_exclusive(JnArbNode* n, int rerank) {
    for (JnArbRef* ref = JN_ARB_REF(n->incoming); ref != NULL; ref = JN_ARB_REF(ref->next_in)) {
        JnArbNode* c = JN_ARB_NODE(ref->from);
        if (c == n || (c->state & (JN_ARB_LOOSE | JN_ARB_DEAD))) continue;
        if (c->rank < n->rank && !jn_arb_pending(c)) {
            n->parent = JN_ARB_NODE_ID(c);
            c->children++;
            return 1;
        }
    }
    if (!rerank) return 0;
    for (JnArbRef* ref = JN_ARB_REF(n->incoming); ref != NULL; ref = JN_ARB_REF(ref->next_in)) {
        JnArbNode* c = JN_ARB_NODE(ref->from);
        if (c == n || (c->state & (JN_ARB_LOOSE | JN_ARB_DEAD)) || jn_arb_pending(c)) continue;
        if (jn_arb_rerank(c, n, n->rank - 1, 0)) {
            n->parent = JN_ARB_NODE_ID(c);
            c->children++;
            return 1;
        }
    }
    return 0;
}

static void jn_arb_mark_loose(JnArbNode* c, JnArbList* loose) {
    c->state |= JN_ARB_LOOSE;
    jn_arb_list_add(loose, c);
}

static void jn_arb_drop_child(JnArbNode* parent, JnArbNode* c, JnArbList* loose, int* reranks) {
    if (JN_ARB_NODE(c->parent) != parent || (c->state & (JN_ARB_LOOSE | JN_ARB_DEAD))) return;
    c->parent = 0;
    parent->children--;
    if (jn_arb_rc(c) != 0) return;
    int rerank = *reranks < JN_ARB_RERANK_BUDGET;
    if (rerank) (*reranks)++;
    if (jn_arb_adopt_exclusive(c, rerank)) return;
    jn_arb_mark_loose(c, loose);
}

static void jn_arb_rebalance(void);

static void jn_arb_catch(JnArbQueue* anchors) {
    JnArbNode* a;
    while ((a = jn_arb_q_pop(anchors)) != NULL) {
        a->state &= ~JN_ARB_QUEUED;
        if (a->state & (JN_ARB_LOOSE | JN_ARB_DEAD)) continue;
        if (a->rank >= JN_ARB_RANK_LIMIT) jn_arb_rebalance();
        for (JnArbRef* ref = JN_ARB_REF(a->outgoing); ref != NULL; ref = JN_ARB_REF(ref->next_out)) {
            JnArbNode* t = JN_ARB_NODE(ref->to);
            if (!(t->state & JN_ARB_LOOSE)) continue;
            t->state &= ~JN_ARB_LOOSE;
            t->parent = JN_ARB_NODE_ID(a);
            t->rank = a->rank + 1;
            a->children++;
            jn_arb_q_enqueue(anchors, t);
        }
    }
}

static const char* jn_arb_cls(void* obj) {
    if (obj == NULL) return "null";
    void* first = jn_obj_class(obj);
    if (first == NULL) return "?";
    if (__jnative_is_class_mirror(first)) {
        ReflectionClass* m = (ReflectionClass*)first;
        return m->cname != NULL ? m->cname : "[?";
    }
    JNativeVTable* vt = (JNativeVTable*)first;
    return vt->name != NULL ? vt->name : "?";
}

static const char* jn_arb_trace_filter(void) {
    static int init;
    static const char* filter;
    if (!__atomic_load_n(&init, __ATOMIC_ACQUIRE)) {
        filter = getenv("JN_ARB_TRACE");
        __atomic_store_n(&init, 1, __ATOMIC_RELEASE);
    }
    return filter;
}

static void jn_arb_trace(const char* what, JnArbNode* n, JnArbNode* root) {
    const char* filter = jn_arb_trace_filter();
    if (filter == NULL) return;
    const char* cls = jn_arb_cls(JN_ARB_OBJ(n->obj));
    if (*filter != '*' && strstr(cls, filter) == NULL) return;
    fprintf(stderr, "ARB %s obj=%p cls=%s rank=%lld parent=%p children=%u state=%u rc=%u nrefs=%u root=%p(%s)\n",
            what, JN_ARB_OBJ(n->obj), cls, (long long)n->rank, JN_ARB_NODE(n->parent) != NULL ? JN_ARB_OBJ(JN_ARB_NODE(n->parent)->obj) : NULL, n->children,
            n->state, jn_arb_rc(n), n->nrefs, root != NULL ? JN_ARB_OBJ(root->obj) : NULL,
            root != NULL ? jn_arb_cls(JN_ARB_OBJ(root->obj)) : "-");
    for (JnArbRef* ref = JN_ARB_REF(n->incoming); ref != NULL; ref = JN_ARB_REF(ref->next_in)) {
        JnArbNode* f = JN_ARB_NODE(ref->from);
        fprintf(stderr, "    from obj=%p cls=%s n=%u state=%u rank=%lld parent=%p rc=%u\n",
                JN_ARB_OBJ(f->obj), jn_arb_cls(JN_ARB_OBJ(f->obj)), ref->n, f->state, (long long)f->rank,
                JN_ARB_NODE(f->parent) != NULL ? JN_ARB_OBJ(JN_ARB_NODE(f->parent)->obj) : NULL, jn_arb_rc(f));
    }
}

static uint64_t jn_stat_arb_repairs;
static uint64_t jn_stat_arb_repair_nodes;
static uint64_t jn_stat_arb_repair_freed;
static uint64_t jn_stat_arb_repair_max;
static const char* jn_stat_arb_repair_max_cls;

static void jn_arb_repair(JnArbNode* root) {
    if ((root->state & JN_ARB_DEAD) || JN_ARB_NODE(root->parent) != NULL || jn_arb_rc(root) != 0) return;
    if (jn_arb_adopt_exclusive(root, 1)) return;
    JnArbQueue anchors = {.items = anchors.small, .cap = sizeof(anchors.small) / sizeof(*anchors.small)};
    JnArbList loose = {.items = loose.small, .cap = sizeof(loose.small) / sizeof(*loose.small)};
    int reranks = 0;
    jn_arb_mark_loose(root, &loose);
    for (size_t cursor = 0; cursor < loose.n; cursor++) {
        JnArbNode* n = loose.items[cursor];
        if (!(n->state & JN_ARB_LOOSE)) continue;
        for (JnArbRef* ref = JN_ARB_REF(n->outgoing); ref != NULL; ref = JN_ARB_REF(ref->next_out)) {
            jn_arb_drop_child(n, JN_ARB_NODE(ref->to), &loose, &reranks);
        }
    }
    for (size_t i = 0; i < loose.n; i++) {
        JnArbNode* l = loose.items[i];
        if (!(l->state & JN_ARB_LOOSE)) continue;
        for (JnArbRef* ref = JN_ARB_REF(l->incoming); ref != NULL; ref = JN_ARB_REF(ref->next_in)) {
            JnArbNode* r = JN_ARB_NODE(ref->from);
            if (r == l || (r->state & (JN_ARB_LOOSE | JN_ARB_DEAD))) continue;
            l->state &= ~JN_ARB_LOOSE;
            l->parent = JN_ARB_NODE_ID(r);
            l->rank = r->rank + 1;
            r->children++;
            jn_arb_q_enqueue(&anchors, l);
            break;
        }
    }
    for (;;) {
        jn_arb_catch(&anchors);
        int revived = 0;
        for (size_t i = 0; i < loose.n; i++) {
            JnArbNode* l = loose.items[i];
            if (!(l->state & JN_ARB_LOOSE) || jn_arb_rc(l) == 0) continue;
            l->state &= ~JN_ARB_LOOSE;
            l->parent = 0;
            jn_arb_q_enqueue(&anchors, l);
            revived = 1;
        }
        if (!revived) break;
    }
    for (size_t i = 0; i < loose.n; i++) {
        JnArbNode* l = loose.items[i];
        if (!(l->state & JN_ARB_LOOSE)) continue;
        if (jn_arb_claim(l)) {
            l->state |= JN_ARB_TODO;
            continue;
        }
        l->state &= ~JN_ARB_LOOSE;
        l->parent = 0;
        jn_arb_q_enqueue(&anchors, l);
        jn_arb_catch(&anchors);
    }
    if (jn_stats_on) {
        __atomic_add_fetch(&jn_stat_arb_repairs, 1, __ATOMIC_RELAXED);
        __atomic_add_fetch(&jn_stat_arb_repair_nodes, loose.n, __ATOMIC_RELAXED);
        if (loose.n > __atomic_load_n(&jn_stat_arb_repair_max, __ATOMIC_RELAXED)) {
            __atomic_store_n(&jn_stat_arb_repair_max_cls, jn_arb_cls(JN_ARB_OBJ(root->obj)), __ATOMIC_RELAXED);
            __atomic_store_n(&jn_stat_arb_repair_max, loose.n, __ATOMIC_RELAXED);
        }
    }
    size_t w = 0;
    for (size_t i = 0; i < loose.n; i++) {
        JnArbNode* l = loose.items[i];
        if (l->state & JN_ARB_LOOSE) {
            loose.items[w++] = l;
            continue;
        }
        if (l->state & JN_ARB_TODO) {
            l->state &= ~JN_ARB_TODO;
            uint32_t* word = jn_arb_word(l);
            if (word != NULL) jn_rc_unretire(word);
        }
    }
    loose.n = w;
    if (jn_stats_on) __atomic_add_fetch(&jn_stat_arb_repair_freed, loose.n, __ATOMIC_RELAXED);
    for (size_t i = 0; i < loose.n; i++) jn_arb_trace("repair-dead", loose.items[i], root);
    /* Keep all endpoints mapped while clearing the dying objects' slots. */
    for (size_t i = 0; i < loose.n; i++) {
        JnArbNode* l = loose.items[i];
        jn_arb_clear_slots(l, jn_rc_of(JN_ARB_OBJ(l->obj)));
        l->state = JN_ARB_DEAD | JN_ARB_GONE | (l->state & JN_ARB_SLOW);
    }
    for (size_t i = 0; i < loose.n; i++) {
        JnArbNode* l = loose.items[i];
        jn_arb_detach(l);
        jn_arb_unmap(l);
        jn_arb_defer_dead(JN_ARB_OBJ(l->obj));
        if (!(l->state & JN_ARB_SLOW)) {
            if (jn_arb_local_repair) jn_arb_retire_node(l);
            else jn_arb_node_free(l);
        }
    }
    if (loose.items != loose.small) free(loose.items);
    if (anchors.items != anchors.small) free(anchors.items);
}

static void jn_arb_slow_all(void) {
    jn_arb_process(0);
}

static void jn_arb_process(int limited) {
    // Only workers with a sealed root snapshot can reclaim a component.
    if (limited && (!jn_recon_active || __atomic_load_n(&jn_arb_slow_busy, __ATOMIC_RELAXED))) return;
    jn_arb_slow_flush();
    if (jn_arb_read_depth != 0 || jn_arb_writing) return;
    jn_arb_forget_flush();
    while (__atomic_load_n(&jn_arb_slow_n, __ATOMIC_ACQUIRE) != 0
           && !__atomic_load_n(&jn_arb_slow_busy, __ATOMIC_RELAXED)
           && !__atomic_exchange_n(&jn_arb_slow_busy, 1, __ATOMIC_ACQUIRE)) {
        jn_arb_slow_batches(limited);
        __atomic_store_n(&jn_arb_slow_busy, 0, __ATOMIC_SEQ_CST);
        if (limited) return;
    }
}

// Never block while growing a repair's lock set. Fall back before editing the graph.
#define JN_ARB_LOCAL_MAX 512
// shortcut: JN_ARB_LOCAL_LIMIT env knob (default 16, max 512) is for tuning; fix the default once measured.
static size_t jn_arb_local_limit = 16;
__attribute__((constructor)) static void jn_arb_local_limit_init(void) {
    const char* env = getenv("JN_ARB_LOCAL_LIMIT");
    int v = env ? atoi(env) : 0;
    if (v > 0) jn_arb_local_limit = v < JN_ARB_LOCAL_MAX ? (size_t)v : JN_ARB_LOCAL_MAX;
}
static int jn_arb_local_lock(JnArbNode** nodes, size_t* count, JnArbNode* node) {
    for (size_t i = 0; i < *count; i++) if (nodes[i] == node) return 1;
    if (*count == jn_arb_local_limit || !jn_arb_node_trylock(node)) return 0;
    nodes[(*count)++] = node;
    return 1;
}

// Keep detached sources private until all readers of the old mappings
// have quiesced. Destructors may reenter the graph, so drain afterwards.
static __thread JnArbNode* jn_arb_sources[JN_RECON_CHUNK];
static __thread size_t jn_arb_sources_n;

static void jn_arb_finish_sources(void) {
    if (!jn_arb_sources_n) return;
    if (jn_stats_on) __atomic_add_fetch(&jn_stat_arb_local, jn_arb_sources_n, __ATOMIC_RELAXED);
    while (jn_arb_sources_n) {
        JnArbNode* root = jn_arb_sources[--jn_arb_sources_n];
        jn_arb_defer_dead(JN_ARB_OBJ(root->obj));
        jn_arb_retire_node(root);
    }
    jn_arb_reclaim_unmapped();
    jn_arb_drain();
}

// No incoming edges means no cycle through this source. Lock only its
// direct targets. Never block on another endpoint while holding the root.
static int jn_arb_try_source_locked(JnArbNode* root, int queued) {
    if (!queued && jn_arb_sources_n == JN_RECON_CHUNK) return 0;
    JnArbNode* nodes[JN_ARB_LOCAL_MAX] = {root};
    size_t count = 1;
    int handled = 0;
    for (JnArbRef* r = JN_ARB_REF(root->outgoing); r; r = JN_ARB_REF(r->next_out)) {
        JnArbNode* target = JN_ARB_NODE(r->to);
        if (!jn_arb_local_lock(nodes, &count, target) || (target->state & JN_ARB_DEAD)) goto done;
    }
    root->state &= ~JN_ARB_SLOW;
    if (jn_arb_claim(root)) {
        void* obj = JN_ARB_OBJ(root->obj);
        JnRcInfo* info = jn_rc_of(obj);
        jn_arb_local_repair = 1;
        jn_arb_clear_slots(root, info);
        root->state |= JN_ARB_DEAD | JN_ARB_GONE;
        jn_arb_detach(root);
        jn_arb_unmap_known(root, info);
        jn_arb_local_repair = 0;
        if (queued) {
            jn_arb_defer_dead(obj);
            jn_arb_retire_node(root);
        } else {
            jn_arb_sources[jn_arb_sources_n++] = root;
        }
    }
    handled = 1;
done:
    while (count > 1) jn_arb_node_unlock(nodes[--count]);
    return handled;
}

static int jn_arb_try_component(JnArbNode* root) {
    JnArbNode* nodes[JN_ARB_LOCAL_MAX];
    size_t count = 0;
    int handled = 0, why = 0;
    if (!jn_arb_local_lock(nodes, &count, root)) goto done;
    if (root->state & JN_ARB_DEAD) {
        // The slow pin kept this unmapped node alive. Retire after the reader grace period.
        if (root->state & JN_ARB_GONE) {
            root->state &= ~JN_ARB_SLOW;
            jn_arb_retire_node(root);
            handled = 1;
        }
        why = 2;
        goto done;
    }
    if (root->parent || jn_arb_rc(root)) {
        root->state &= ~JN_ARB_SLOW;
        handled = 1;
        goto done;
    }
    // A source with no incoming edge cannot belong to a cycle. Claim
    // just that source and queue any newly orphaned children. This also
    // handles short-lived owners pointing into a huge shared component.
    if (!root->incoming) {
        // Outside a sealed snapshot claim_zero can only enqueue, never reclaim.
        if (!jn_recon_active) {
            root->state &= ~JN_ARB_SLOW;
            jn_arb_claim(root);
            handled = 1;
            goto done;
        }
        handled = jn_arb_try_source_locked(root, 1);
        why = 4;
        goto done;
    }
    // Only the parent tree can become loose. Lock its incident edges and
    // the ancestor chains that adoption may rerank, including external parents.
    JnArbNode* tree[JN_ARB_LOCAL_MAX] = {root};
    size_t tree_n = 1;
    why = 1;
    for (size_t i = 0; i < tree_n; i++) {
        JnArbNode* v = tree[i];
        if (v->nrefs > jn_arb_local_limit) goto done;
        for (JnArbRef* r = JN_ARB_REF(v->incoming); r; r = JN_ARB_REF(r->next_in)) {
            JnArbNode* from = JN_ARB_NODE(r->from);
            for (size_t depth = 0; from; depth++) {
                if (depth == jn_arb_local_limit) goto done;
                if (!jn_arb_local_lock(nodes, &count, from)) { why = count == jn_arb_local_limit; goto done; }
                from = JN_ARB_NODE(from->parent);
            }
        }
        for (JnArbRef* r = JN_ARB_REF(v->outgoing); r; r = JN_ARB_REF(r->next_out)) {
            JnArbNode* to = JN_ARB_NODE(r->to);
            if (!jn_arb_local_lock(nodes, &count, to)) { why = count == jn_arb_local_limit; goto done; }
            if (JN_ARB_NODE(to->parent) == v) {
                if (tree_n == jn_arb_local_limit) goto done;
                tree[tree_n++] = to;
            }
        }
    }
    why = 3;
    for (size_t i = 0; i < count; i++) {
        if ((nodes[i]->state & (JN_ARB_DEAD | JN_ARB_LOOSE | JN_ARB_QUEUED))
                || nodes[i]->rank >= JN_ARB_RANK_LIMIT - JN_ARB_LOCAL_MAX) goto done;
    }
    root->state &= ~JN_ARB_SLOW;
    jn_arb_local_repair = 1;
    jn_arb_repair(root);
    jn_arb_local_repair = 0;
    handled = 1;
done:
    if (!handled && jn_stats_on) __atomic_add_fetch(&jn_stat_arb_fail[why], 1, __ATOMIC_RELAXED);
    while (count) jn_arb_node_unlock(nodes[--count]);
    return handled;
}

static void jn_arb_slow_batches(int limited) {
    JnArbNode* slice[JN_ARB_SLOW_LOCAL];
    for (;;) {
        jn_mutex_lock(&jn_arb_slow_lock);
        JnArbNode** batch = jn_arb_slow;
        size_t n = __atomic_load_n(&jn_arb_slow_n, __ATOMIC_RELAXED);
        if (n == 0) {
            jn_mutex_unlock(&jn_arb_slow_lock);
            return;
        }
        // Oldest first so newly orphaned children cannot starve earlier roots.
        size_t take = n < JN_ARB_SLOW_LOCAL ? n : JN_ARB_SLOW_LOCAL;
        size_t first = jn_arb_slow_cap - jn_arb_slow_head;
        if (first > take) first = take;
        memcpy(slice, batch + jn_arb_slow_head, first * sizeof(*slice));
        if (first < take) memcpy(slice + first, batch, (take - first) * sizeof(*slice));
        jn_arb_slow_head = (jn_arb_slow_head + take) % jn_arb_slow_cap;
        __atomic_store_n(&jn_arb_slow_n, n - take, __ATOMIC_RELEASE);
        batch = slice;
        n = take;
        jn_mutex_unlock(&jn_arb_slow_lock);
        // Keep a read reservation until all local locks are released.
        // The slow queue is single-consumer. Compact unresolved entries
        // in place and keep their SLOW pins until the writer takes over.
        size_t pending = 0;
        size_t dead_before = jn_arb_dead_n;
        jn_arb_read_enter();
        for (size_t i = 0; i < n; i++) {
            if (!jn_arb_try_component(batch[i])) batch[pending++] = batch[i];
        }
        if (jn_stats_on) {
            __atomic_add_fetch(&jn_stat_arb_local, n - pending, __ATOMIC_RELAXED);
            __atomic_add_fetch(&jn_stat_arb_global, pending, __ATOMIC_RELAXED);
        }
        n = pending;
        // Delay callbacks and object reuse until pre-existing readers
        // have left. A fallback writer below supplies the same barrier.
        jn_arb_read_leave();
        if (!n && (jn_arb_dead_n != dead_before || jn_arb_retired_n >= JN_ARB_RETIRE_BATCH)) {
            jn_arb_reclaim_unmapped();
        }
        while (n != 0) {
            // JN_ARB_SLOW pins the remaining entries. Let blocked readers
            // proceed between groups, never in the middle of one repair.
            jn_arb_write_enter();
            size_t processed = 0;
            do {
                JnArbNode* node = batch[--n];
                node->state &= ~JN_ARB_SLOW;
                if (node->state & JN_ARB_DEAD) {
                    if (node->state & JN_ARB_GONE) jn_arb_node_free(node);
                } else {
                    jn_arb_repair(node);
                }
                processed++;
            } while (n != 0 && (processed % 32 != 0
                     || !__atomic_load_n(&jn_arb_gate_waiters, __ATOMIC_RELAXED)));
            jn_arb_free_retired_locked();
            jn_arb_write_exit();
            if (n != 0) jn_yield();
        }
        jn_arb_drain();
        // A repair may have orphaned less than a full thread-local batch.
        // Publish it before testing the queue again, including on exit.
        jn_arb_slow_flush();
        if (limited) return;
    }
}

#define JN_ARB_SEEN 16u

static void jn_arb_rebalance(void) {
    JnArbList list = {0};
    __atomic_store_n(&jn_arb_birth_rank, 0, __ATOMIC_RELAXED);
    uint64_t nodes_end = __atomic_load_n(&jn_arb_node_pool.bump, __ATOMIC_ACQUIRE);
    for (uint64_t i = 1; i < nodes_end; i++) {
        // Free cells can reside on decommitted pages even with the graph
        // writer held. Live nodes retain their own claim after this probe.
        jn_pool_claim(&jn_arb_node_pool, i, 1);
        JnArbNode* n = JN_ARB_NODE((jn_ref_t)i);
        int root = n->obj != 0 && !(n->state & JN_ARB_DEAD) && !n->parent;
        jn_pool_unclaim(&jn_arb_node_pool, i, 1);
        if (!root) continue;
        n->rank = 0;
        n->state |= JN_ARB_SEEN;
        jn_arb_list_add(&list, n);
    }
    for (size_t cursor = 0; cursor < list.n; cursor++) {
        JnArbNode* parent = list.items[cursor];
        for (JnArbRef* ref = JN_ARB_REF(parent->outgoing); ref != NULL; ref = JN_ARB_REF(ref->next_out)) {
            JnArbNode* child = JN_ARB_NODE(ref->to);
            if (JN_ARB_NODE(child->parent) != parent || (child->state & (JN_ARB_SEEN | JN_ARB_DEAD))) continue;
            child->rank = parent->rank + 1;
            child->state |= JN_ARB_SEEN;
            jn_arb_list_add(&list, child);
        }
    }
    for (size_t i = 0; i < list.n; i++) list.items[i]->state &= ~JN_ARB_SEEN;
    free(list.items);
}

static int jn_rc_is_immortal(void* v) {
    uint32_t* word = jn_rc_word_locked(v);
    return word != NULL && (__atomic_load_n(word, __ATOMIC_ACQUIRE) & JN_RC_IMMORTAL) != 0;
}

static inline JnRcInfo* jn_ref_edge(void* self, void* slot, JnRcRef* rv) {
    if (self == NULL || !jn_rc_ref_tracked(rv)) return NULL;
    JnRcRef rs;
    if (!jn_rc_get(self, &rs) || !jn_rc_ref_tracked(&rs)) return NULL;
    // Only cyclic endpoints need an edge. Reuse the owner's resolved metadata.
    const int32_t* offsets = rs.info->acyclic;
    if (slot != NULL && offsets != NULL) {
        uintptr_t off = (uintptr_t)slot - (uintptr_t)self;
        for (int32_t i = 1; i <= offsets[0]; i++) {
            if ((uintptr_t)offsets[i] == off) return NULL;
        }
    }
    return rs.info;
}

static void jn_ref_acquire_at(void* self, void* slot, void* v) {
    if (v == NULL || v == self) return;
    JnRcRef rv;
    if (!jn_rc_get(v, &rv)) return;
    if (__atomic_load_n(rv.word, __ATOMIC_ACQUIRE) & JN_RC_IMMORTAL) return;
    JnRcInfo* owner = jn_ref_edge(self, slot, &rv);
    if (owner) jn_arb_edge_add(self, v, owner, rv.info);
    else jn_rc_word_inc(v, rv.word);
}

static void jn_ref_release_at(void* self, void* slot, void* v) {
    if (v == NULL || v == self) return;
    JnRcRef rv;
    if (!jn_rc_get(v, &rv)) return;
    JnRcInfo* owner = jn_ref_edge(self, slot, &rv);
    if (__atomic_load_n(rv.word, __ATOMIC_ACQUIRE) & JN_RC_IMMORTAL) {
        if (owner) jn_arb_edge_remove(self, v, owner, rv.info);
        return;
    }
    if (owner) {
        jn_rc_touch(rv.word);
        if (jn_arb_edge_remove(self, v, owner, rv.info)) return;
    }
    jn_rc_dec_ref(v, &rv);
}

static void jn_ref_acquire(void* self, void* v) {
    jn_ref_acquire_at(self, NULL, v);
}

static void jn_ref_release(void* self, void* v) {
    jn_ref_release_at(self, NULL, v);
}

void __jnative_ref_acquire(void* self, void* v) {
    jn_ref_acquire(self, v);
}

void __jnative_ref_release(void* self, void* v) {
    jn_ref_release(self, v);
}

void __jnative_ref_acquire_at(void* self, void* slot, void* v) {
    jn_ref_acquire_at(self, slot, v);
}

void __jnative_ref_release_at(void* self, void* slot, void* v) {
    jn_ref_release_at(self, slot, v);
}

static int jn_arb_static_release(void* p) {
    uint32_t* word = jn_rc_word_locked(p);
    if (word == NULL) return 1;
    jn_arb_read_enter();
    int release = 0;
    if (jn_arb_find(p) == NULL) {
        release = jn_rc_claim_zero(p, word);
        if (release && jn_arb_find(p) != NULL) {
            jn_rc_unretire(word);
            release = 0;
        }
    }
    if (release) jn_arb_defer_dead(p);
    jn_arb_read_exit();
    return 0;
}

static void jn_rc_static_drop(void* p) {
    JnRcRef r;
    if (!jn_rc_get(p, &r)) return;
    if (jn_rc_ref_tracked(&r)) {
        jn_arb_static_release(p);
        return;
    }
    if (jn_arb_info_tracked(r.info)) {
        if (jn_rc_claim_zero(p, r.word)) jn_rc_release_now(p);
        return;
    }
    jn_rc_dec_ref(p, &r);
}

static void jn_arb_thread_exit(void) {
    // Destruction may populate both TLS queues after the initial flush.
    // Publish remaining work even if another thread owns the slow queue.
    do {
        jn_arb_slow_all();
        jn_arb_drain();
        jn_arb_forget_flush();
        jn_arb_slow_flush();
    } while (jn_arb_dead_n || jn_arb_forgets_n);
    jn_arb_free_retired();
    free(jn_arb_retired);
    jn_arb_retired = NULL;
    jn_arb_retired_n = 0;
    jn_arb_retired_cap = 0;
    jn_arb_slab_thread_exit();
    free(jn_arb_dead);
    jn_arb_dead = NULL;
    jn_arb_dead_n = 0;
    jn_arb_dead_cap = 0;
}

void __jnative_array_born(void* arr) {
    if (arr == NULL) return;
    void* mirror = jn_obj_class(arr);
    if (mirror == NULL || !jn_arb_info_tracked(jn_rc_info(mirror))) return;
    if (jn_rc_word_locked(arr) != NULL) return;
    if (!jn_rc_array_add(arr, JN_RC_CYCLIC)) __jnative_throw_out_of_memory_error_ctx("ARC array");
}

static void jnative_free_array_rc(void* arr) {
    if (arr == NULL || jn_rc_in_static(arr)) return;
    if (jn_rc_managed_array(arr)) {
        jn_rc_static_drop(arr);
        return;
    }
    jnative_rc_release_elements(arr);
    jn_free_raw(arr);
}

void __jnative_rc_cloned(void* copy) {
    if (copy == NULL) return;
    void* first = jn_obj_class(copy);
    if (first == NULL) return;
    JnRcInfo* info = jn_rc_info(first);
    if (info->flags & JN_RC_REF_ARRAY) {
        __jnative_array_born(copy);
        int32_t len = *(int32_t*)((char*)copy + JAVA_ARR_LENGTH_OFFSET);
        jn_ref_t* slots = jn_arr_slots(copy);
        for (int32_t i = 0; i < len; i++) jn_ref_acquire(copy, jn_ref_get(&slots[i]));
        if (jn_rc_word_locked(copy) == NULL) jn_rc_array_add(copy, 0);
        return;
    }
    if (info->flags & JN_RC_IS_ARRAY) {
        if (jn_rc_word_locked(copy) == NULL) jn_rc_array_add(copy, 0);
        return;
    }
    if (info->offset >= 0) {
        uint32_t* word = (uint32_t*)((char*)copy + info->offset);
        __atomic_store_n(word, __atomic_load_n(word, __ATOMIC_RELAXED) & JN_RC_CYCLIC, __ATOMIC_RELAXED);
    }
    if (info->arbslot >= 0) jn_ref_put((char*)copy + info->arbslot, NULL);
    if (info->weak != NULL) {
        for (int32_t i = 1; i <= info->weak[0]; i++) {
            void* slot = (char*)copy + info->weak[i];
            void* v = jn_ref_get(slot);
            jn_ref_put(slot, NULL);
            __jnative_weak_store_ref(slot, v);
        }
    }
    if (info->fields != NULL) {
        int32_t n = info->fields[0];
        for (int32_t i = 1; i <= n; i++) {
            void* slot = (char*)copy + info->fields[i];
            jn_ref_acquire_at(copy, slot, jn_ref_get(slot));
        }
    }
}

int32_t __jnative_rc_array_copy(void* src, int32_t srcPos, void* dest, int32_t destPos, int32_t length) {
    if (src == NULL || dest == NULL || length <= 0) return 0;
    if (src == dest && srcPos == destPos) return 1;
    void* mirror = jn_obj_class(dest);
    if (mirror == NULL || !(jn_rc_info(mirror)->flags & JN_RC_REF_ARRAY)) return 0;
    jn_ref_t* s = jn_arr_slots(src) + srcPos;
    jn_ref_t* d = jn_arr_slots(dest) + destPos;
    int backward = src == dest && destPos > srcPos;
    for (int32_t k = 0; k < length; k++) {
        int32_t i = backward ? length - 1 - k : k;
        void* value = jn_decode(__atomic_load_n(&s[i], __ATOMIC_SEQ_CST));
        JnRcRef ref;
        int taken = value && jn_rc_get(value, &ref) && jn_rc_word_inc(value, ref.word) == 2;
        if (!taken) value = jn_ref_get_acq(&s[i]);
        if (jn_ref_get_acq(&d[i]) == value) {
            if (taken) jn_rc_dec_ref(value, &ref);
            continue;
        }
        if (!taken) {
            jn_ref_acquire(dest, value);
        } else if (value == dest) {
            jn_rc_dec_ref(value, &ref);
        } else {
            // Transfer the source pin to a counted slot. A graph edge replaces the pin.
            JnRcInfo* owner = jn_ref_edge(dest, &d[i], &ref);
            if (owner) {
                jn_arb_edge_add(dest, value, owner, ref.info);
                jn_rc_dec_ref(value, &ref);
            }
        }
        void* old = jn_ref_xchg(&d[i], value);
        jn_ref_release(dest, old);
    }
    return 1;
}

void __jnative_container_detach_clone(void* clone) {
    if (clone == NULL) return;
    void* vt = jn_obj_class(clone);
    if (vt == NULL) return;
    jn_once(&jnative_containers_once, jnative_containers_init);
    JNativeVTable* v = (JNativeVTable*)vt;
    ReflectionClass* cls = v->name != NULL ? jnative_class_by_name(v->name) : NULL;
    for (; cls != NULL; cls = cls->superclass) {
        if (cls->cname == NULL) continue;
        for (int i = 0; i < JN_CONTAINER_COUNT; i++) {
            JNativeContainerKind* k = &jnative_containers[i];
            if (k->offset > 0 && strcmp(k->class_name, cls->cname) == 0) {
                JN_SET_FIELD_REF(clone, k->offset, NULL);
            }
        }
    }
}

typedef void (*jnative_storage_fn)(void*);

#define JN_STORAGE_SLOTS 262144

static void*             jnative_storage_keys[JN_STORAGE_SLOTS];
static jnative_storage_fn jnative_storage_fns[JN_STORAGE_SLOTS];
static jn_mutex_t        jnative_storage_lock = JN_MUTEX_INITIALIZER;

static jnative_storage_fn jnative_resolve_storage(void* key) {
    if (__jnative_is_class_mirror(key)) return NULL;
    JNativeVTable* vt = (JNativeVTable*)key;
    if (vt->name == NULL) return NULL;
    static const char PREFIX[] = "__jnative_storage_";
    char symbol[1024];
    size_t pos = 0;
    for (size_t i = 0; PREFIX[i] != '\0'; i++) symbol[pos++] = PREFIX[i];
    for (const char* c = vt->name; *c != '\0'; c++) {
        if (pos + 1 >= sizeof(symbol)) return NULL;
        symbol[pos++] = (*c == '/' || *c == '.') ? '_' : *c;
    }
    symbol[pos] = '\0';
    return (jnative_storage_fn)jn_dlsym_default(symbol);
}

static jnative_storage_fn jnative_storage_for(void* key) {
    size_t mask = JN_STORAGE_SLOTS - 1;
    size_t start = (size_t)(jnative_mix((uintptr_t)key) & mask);
    size_t i = start;
    for (size_t probe = 0; probe < JN_STORAGE_SLOTS; probe++, i = (i + 1) & mask) {
        void* k = __atomic_load_n(&jnative_storage_keys[i], __ATOMIC_ACQUIRE);
        if (k == key) return __atomic_load_n(&jnative_storage_fns[i], __ATOMIC_RELAXED);
        if (k == NULL) break;
    }
    jnative_storage_fn fn = jnative_resolve_storage(key);
    jn_mutex_lock(&jnative_storage_lock);
    i = start;
    for (size_t probe = 0; probe < JN_STORAGE_SLOTS; probe++, i = (i + 1) & mask) {
        void* k = __atomic_load_n(&jnative_storage_keys[i], __ATOMIC_ACQUIRE);
        if (k == key) break;
        if (k != NULL) continue;
        __atomic_store_n(&jnative_storage_fns[i], fn, __ATOMIC_RELAXED);
        __atomic_store_n(&jnative_storage_keys[i], key, __ATOMIC_RELEASE);
        break;
    }
    jn_mutex_unlock(&jnative_storage_lock);
    return fn;
}

static void jnative_release_storage(void* p) {
    void* vt = jn_obj_class(p);
    if (vt != NULL) {
        jn_once(&jnative_containers_once, jnative_containers_init);
        for (int i = 0; i < JN_CONTAINER_COUNT; i++) {
            JNativeContainerKind* k = &jnative_containers[i];
            if (k->vtable != vt) continue;
            void* inner = JN_FIELD_REF(p, k->offset);
            if (jn_rc_managed_array(inner) || jn_arb_tracked(inner)) break;
            JN_SET_FIELD_REF(p, k->offset, NULL);
            if (k->kind == JN_BOX_HASH_TABLE) jnative_free_hash_table(inner);
            else jnative_free_array_storage(inner);
            break;
        }
        jnative_storage_fn fn = jnative_storage_for(vt);
        if (fn != NULL) {
            // Generated storage cleanup clears owned slots, so release counted array edges first.
            JnRcInfo* info = jn_rc_of(p);
            if (info && info->fields) {
                for (int32_t i = 1; i <= info->fields[0]; i++) {
                    void* slot = (char*)p + info->fields[i];
                    if (jn_rc_managed_array(jn_ref_get(slot)))
                        jn_ref_release_at(p, slot, jn_ref_xchg(slot, NULL));
                }
            }
            fn(p);
        }
    }
    jnative_release_retired(p);
}

void __jnative_free_container(void* p) {
    if (p == NULL) return;
    if (jn_rc_managed_array(p)) {
        __jnative_rc_drop(p);
        return;
    }
    uintptr_t addr = (uintptr_t)p;
    if (jnative_static_low != 0 && jnative_static_high != 0
        && addr >= jnative_static_low && addr < jnative_static_high) {
        return;
    }
    void* first = jn_obj_class(p);
    if (first != NULL && __jnative_is_class_mirror(first)) {
        jnative_free_array_rc(p);
        return;
    }
    JnRcInfo* info = jn_rc_of(p);
    if (info != NULL && info->offset >= 0) {
        __jnative_rc_drop(p);
        return;
    }
    jnative_release_storage(p);
    jnative_rc_release_fields(p);
    jn_free_raw(p);
}

void __jnative_free_container_storage(void* p) {
    if (p == NULL) return;
    jnative_release_storage(p);
    jnative_rc_release_fields(p);
}

/* ========================================================================
 *  Monitor table
 * ====================================================================== */

#define HASH_SIZE 65536

typedef struct MonitorEntry {
    void* obj;
    jn_mutex_t mutex;
    jn_cond_t entry_cond;
    jn_cond_t wait_cond;
    jn_thread_t owner;
    int count;
    int contenders;
    int waiters;
    int refs;
    struct MonitorEntry* next;
} MonitorEntry;

#define MONITOR_STRIPES 256

static MonitorEntry* monitor_table[HASH_SIZE] = {0};
static int monitor_stripe_lock[MONITOR_STRIPES][16];

static uint32_t hash_ptr(void* p) {
    uint64_t h = (uint64_t)(uintptr_t)p;
    h ^= h >> 33;
    h *= 0xff51afd7ed558ccdULL;
    h ^= h >> 33;
    return (uint32_t)h & (HASH_SIZE - 1);
}

static int* monitor_lock_for(void* obj) {
    return monitor_stripe_lock[hash_ptr(obj) & (MONITOR_STRIPES - 1)];
}

static MonitorEntry** find_entry(void* obj) {
    MonitorEntry** pp = &monitor_table[hash_ptr(obj)];
    while (*pp && (*pp)->obj != obj) pp = &(*pp)->next;
    return pp;
}

static MonitorEntry* monitor_free_list[MONITOR_STRIPES];

static MonitorEntry* monitor_pin(void* obj) {
    uint32_t h = hash_ptr(obj);
    int* lock = monitor_stripe_lock[h & (MONITOR_STRIPES - 1)];
    jn_spin_lock(lock);
    MonitorEntry* entry = *find_entry(obj);
    if (entry == NULL) {
        MonitorEntry** pool = &monitor_free_list[h & (MONITOR_STRIPES - 1)];
        entry = *pool;
        if (entry != NULL) {
            *pool = entry->next;
        } else {
            entry = calloc(1, sizeof(MonitorEntry));
            if (entry == NULL) {
                jn_spin_unlock(lock);
                __jnative_throw_out_of_memory_error_ctx("monitor");
                return NULL;
            }
            jn_mutex_init(&entry->mutex, NULL);
            jn_cond_init(&entry->entry_cond, NULL);
            jn_cond_init(&entry->wait_cond, NULL);
        }
        entry->obj = obj;
        entry->next = monitor_table[h];
        monitor_table[h] = entry;
    }
    entry->refs++;
    jn_spin_unlock(lock);
    return entry;
}

static void monitor_release_locked(MonitorEntry* entry) {
    if (--entry->refs > 0) return;
    uint32_t h = hash_ptr(entry->obj);
    MonitorEntry** pp = &monitor_table[h];
    while (*pp != entry) pp = &(*pp)->next;
    *pp = entry->next;
    entry->obj = NULL;
    entry->next = monitor_free_list[h & (MONITOR_STRIPES - 1)];
    monitor_free_list[h & (MONITOR_STRIPES - 1)] = entry;
}

static void monitor_unpin(MonitorEntry* entry) {
    int* lock = monitor_lock_for(entry->obj);
    jn_spin_lock(lock);
    monitor_release_locked(entry);
    jn_spin_unlock(lock);
}

static int monitor_owned_by(MonitorEntry* entry, jn_thread_t self) {
    return entry->count > 0 && jn_thread_equal(entry->owner, self);
}

static void monitor_take_locked(MonitorEntry* entry, jn_thread_t self, int count) {
    while (entry->count > 0) {
        entry->contenders++;
        jn_cond_wait(&entry->entry_cond, &entry->mutex);
        entry->contenders--;
    }
    entry->owner = self;
    entry->count = count;
}

void __jnative_monitor_enter(void* obj) {
    if (obj == NULL) {
        __jnative_throw_null_pointer_exception();
        return;
    }
    MonitorEntry* entry = monitor_pin(obj);
    if (entry == NULL) return;
    jn_thread_t self = jn_thread_self();
    jn_mutex_lock(&entry->mutex);
    if (monitor_owned_by(entry, self)) entry->count++;
    else monitor_take_locked(entry, self, 1);
    jn_mutex_unlock(&entry->mutex);
}

void __jnative_monitor_exit(void* obj) {
    if (obj == NULL) {
        __jnative_throw_null_pointer_exception();
        return;
    }
    jn_thread_t self = jn_thread_self();
    int* lock = monitor_lock_for(obj);
    jn_spin_lock(lock);
    MonitorEntry* entry = *find_entry(obj);
    if (entry != NULL) {
        jn_mutex_lock(&entry->mutex);
        int owned = monitor_owned_by(entry, self);
        if (owned && --entry->count == 0 && entry->contenders > 0) jn_cond_signal(&entry->entry_cond);
        jn_mutex_unlock(&entry->mutex);
        if (owned) monitor_release_locked(entry);
    }
    jn_spin_unlock(lock);
}

void __jnative_monitor_wait(void* obj, int64_t timeout_ms) {
    if (obj == NULL) {
        __jnative_throw_null_pointer_exception();
        return;
    }
    MonitorEntry* entry = monitor_pin(obj);
    if (entry == NULL) return;
    jn_thread_t self = jn_thread_self();
    jn_mutex_lock(&entry->mutex);
    int saved = 0;
    if (monitor_owned_by(entry, self)) {
        saved = entry->count;
        entry->count = 0;
        if (entry->contenders > 0) jn_cond_signal(&entry->entry_cond);
    }
    entry->waiters++;
    if (timeout_ms <= 0) {
        jn_cond_wait(&entry->wait_cond, &entry->mutex);
    } else {
        struct timespec ts;
        jn_now_realtime(&ts);
        ts.tv_sec += (time_t)(timeout_ms / 1000);
        ts.tv_nsec += (long)((timeout_ms % 1000) * 1000000L);
        if (ts.tv_nsec >= 1000000000L) {
            ts.tv_sec++;
            ts.tv_nsec -= 1000000000L;
        }
        jn_cond_timedwait(&entry->wait_cond, &entry->mutex, &ts);
    }
    entry->waiters--;
    if (saved > 0) monitor_take_locked(entry, self, saved);
    jn_mutex_unlock(&entry->mutex);
    monitor_unpin(entry);
}

void __jnative_monitor_notify(void* obj, int all) {
    if (obj == NULL) {
        __jnative_throw_null_pointer_exception();
        return;
    }
    int* lock = monitor_lock_for(obj);
    jn_spin_lock(lock);
    MonitorEntry* entry = *find_entry(obj);
    if (entry != NULL) {
        jn_mutex_lock(&entry->mutex);
        if (entry->waiters > 0) {
            if (all) jn_cond_broadcast(&entry->wait_cond);
            else jn_cond_signal(&entry->wait_cond);
        }
        jn_mutex_unlock(&entry->mutex);
    }
    jn_spin_unlock(lock);
}

/* ========================================================================
 *  Catch context stack
 * ====================================================================== */

typedef struct CatchContext {
    void*    type_info;
    void*    jmp_buf_ptr;
    uint64_t id;
    int      rc_depth;
} CatchContext;

#define CATCH_STACK_INITIAL 64

static JN_TLS CatchContext* catch_stack = NULL;
static JN_TLS int          catch_capacity = 0;
static JN_TLS int          catch_depth = 0;
static JN_TLS void*        current_exception = NULL;

static void** jn_exc_slot(void) {
    return &current_exception;
}
static JN_TLS uint64_t     jnative_catch_id_counter = 1;

static inline CatchContext* current_catch_ctx(void) {
    return catch_depth > 0 ? &catch_stack[catch_depth - 1] : NULL;
}

void __jnative_push_catch(void* jmp_buf_ptr, void* type_info) {
    if (catch_depth >= catch_capacity) {
        int cap = catch_capacity > 0 ? catch_capacity * 2 : CATCH_STACK_INITIAL;
        CatchContext* grown = (CatchContext*)realloc(catch_stack, (size_t)cap * sizeof(CatchContext));
        if (grown == NULL) {
            fprintf(stderr, "jnative: out of memory growing catch stack to %d\n", cap);
            abort();
        }
        catch_stack    = grown;
        catch_capacity = cap;
    }
    CatchContext* ctx = &catch_stack[catch_depth++];
    ctx->type_info   = type_info;
    ctx->jmp_buf_ptr = jmp_buf_ptr;
    ctx->id          = jnative_catch_id_counter++;
    ctx->rc_depth    = jn_hold_frame_n;
}

void __jnative_pop_catch(void) {
    if (catch_depth > 0) catch_depth--;
}

/* ========================================================================
 *  Lazy <clinit> state machine
 * ====================================================================== */

#define CLINIT_STATE_NOT_STARTED 0
#define CLINIT_STATE_IN_PROGRESS 1
#define CLINIT_STATE_DONE        2
#define CLINIT_STATE_FAILED      3

typedef struct ClinitEntry {
    char* name;
    int   state;
    struct ClinitEntry* next;
    jn_thread_t      initializing_thread;
    jn_cond_t done_cond;
} ClinitEntry;

static void mark_abandoned_clinits(CatchContext* target);

static JN_NORETURN void jn_catch_longjmp(void* buf) {
    CatchContext* ctx = current_catch_ctx();
    jn_rc_unwind();
    if (jn_hold_self != NULL) {
        jn_leave_native(jn_hold_self);
        __jnative_rc_hold(&jn_hold_self->ret, current_exception);
        jn_hold_pop_to(ctx->rc_depth);
        if (jn_hold_frame_n > 0 && jn_hold_frames[jn_hold_frame_n - 1].native) {
            jn_hold_pin(&jn_hold_frames[jn_hold_frame_n - 1], current_exception);
        }
    }
#ifdef _WIN64
    ((_JUMP_BUFFER*)buf)->Frame = 0;
#endif
    longjmp(*(jmp_buf*)buf, 1);
}

#define CLINIT_HASH_BUCKETS 1024

static ClinitEntry*    clinit_buckets[CLINIT_HASH_BUCKETS] = {0};
static jn_mutex_t clinit_lock = JN_MUTEX_INITIALIZER;

static uint32_t clinit_hash(const char* name) {
    uint32_t h = 2166136261u;
    for (const char* p = name; *p; p++) {
        h ^= (uint8_t)*p;
        h *= 16777619u;
    }
    return h;
}

typedef struct ClinitFrame {
    char*               name;
    struct ClinitFrame* prev;
    uint64_t            recorded_ctx_id;
} ClinitFrame;

static JN_TLS ClinitFrame* tls_clinit_stack = NULL;

static void clinit_stack_push(const char* name) {
    if (name == NULL) return;
    ClinitFrame* f = (ClinitFrame*)malloc(sizeof(ClinitFrame));
    if (f == NULL) return;
    f->name = strdup(name);
    if (f->name == NULL) { free(f); return; }
    f->prev = tls_clinit_stack;
    CatchContext* cc = current_catch_ctx();
    f->recorded_ctx_id = (cc != NULL) ? cc->id : 0;
    tls_clinit_stack = f;
}

static void clinit_stack_pop(void) {
    ClinitFrame* f = tls_clinit_stack;
    if (f == NULL) return;
    tls_clinit_stack = f->prev;
    free(f->name);
    free(f);
}

const char* __jnative_current_clinit_class(void) {
    return tls_clinit_stack != NULL ? tls_clinit_stack->name : NULL;
}

static ClinitEntry* clinit_lookup(const char* name) {
    uint32_t bucket = clinit_hash(name) & (CLINIT_HASH_BUCKETS - 1);
    for (ClinitEntry* e = clinit_buckets[bucket]; e; e = e->next) {
        if (strcmp(e->name, name) == 0) return e;
    }
    return NULL;
}

static ClinitEntry* clinit_lookup_or_create(const char* name) {
    uint32_t bucket = clinit_hash(name) & (CLINIT_HASH_BUCKETS - 1);
    for (ClinitEntry* e = clinit_buckets[bucket]; e; e = e->next) {
        if (strcmp(e->name, name) == 0) return e;
    }
    ClinitEntry* e = (ClinitEntry*)malloc(sizeof(ClinitEntry));
    if (e == NULL) return NULL;
    e->name = strdup(name);
    if (e->name == NULL) { free(e); return NULL; }
    e->state               = CLINIT_STATE_NOT_STARTED;
    e->initializing_thread = jn_thread_none();
    jn_cond_init(&e->done_cond, NULL);
    e->next = clinit_buckets[bucket];
    clinit_buckets[bucket] = e;
    return e;
}

__attribute__((noinline))
int32_t __jnative_clinit_enter(void* name_str) {
    const char* name = __jnative_read_string_bytes(name_str, NULL);
    int32_t len = (int32_t)strlen(name);
    if (len <= 0) return 0;

    jn_mutex_lock(&clinit_lock);
    ClinitEntry* e = clinit_lookup_or_create(name);
    if (e == NULL) { jn_mutex_unlock(&clinit_lock); return 0; }

    int32_t result = 0;
    for (;;) {
        if (e->state == CLINIT_STATE_DONE) { result = 1; break; }
        if (e->state == CLINIT_STATE_FAILED) {
            jn_mutex_unlock(&clinit_lock);
            char buf[600];
            snprintf(buf, sizeof(buf),
                     "Could not initialize class %.*s", (int)len, name);
            void* exc = __jnative_construct_exception(
                "vtable_java_lang_NoClassDefFoundError", buf);
            __jnative_throw_exception_ctx(exc, NULL);
        }
        if (e->state == CLINIT_STATE_IN_PROGRESS) {
            if (jn_thread_equal(e->initializing_thread, jn_thread_self())) {
                result = 1;
                break;
            }
            jn_cond_wait(&e->done_cond, &clinit_lock);
            continue;
        }
        e->state               = CLINIT_STATE_IN_PROGRESS;
        e->initializing_thread = jn_thread_self();
        result = 0;
        break;
    }
    jn_mutex_unlock(&clinit_lock);

    if (result == 0) clinit_stack_push(name);
    return result;
}

__attribute__((noinline))
void __jnative_clinit_exit(void* name_str) {
    const char* name = __jnative_read_string_bytes(name_str, NULL);
    if (name[0] == '\0') return;
    clinit_stack_pop();
    jn_mutex_lock(&clinit_lock);
    ClinitEntry* e = clinit_lookup(name);
    if (e != NULL) {
        e->state               = CLINIT_STATE_DONE;
        e->initializing_thread = jn_thread_none();
        jn_cond_broadcast(&e->done_cond);
    }
    jn_mutex_unlock(&clinit_lock);
}

static void mark_abandoned_clinits(CatchContext* target) {
    if (target == NULL || tls_clinit_stack == NULL) return;
    const char* exc_msg = NULL;
    if (current_exception != NULL) {
        void* msg_obj = JN_FIELD_REF(current_exception, JN_OFF(Throwable_detailMessage));
        if (msg_obj != NULL) {
            exc_msg = __jnative_read_string_bytes(msg_obj, NULL);
        }
    }
    jn_mutex_lock(&clinit_lock);
    while (tls_clinit_stack != NULL) {
        ClinitFrame* f = tls_clinit_stack;
        if (target->id > f->recorded_ctx_id) break;
        ClinitEntry* e = clinit_lookup(f->name);
        if (e != NULL && e->state == CLINIT_STATE_IN_PROGRESS) {
            e->state               = CLINIT_STATE_FAILED;
            e->initializing_thread = jn_thread_none();
            jn_cond_broadcast(&e->done_cond);
        }
        fprintf(stderr, "jnative: <clinit> of %s abandoned: %s\n",
                f->name, exc_msg != NULL ? exc_msg : "<no message>");
        tls_clinit_stack = f->prev;
        free(f->name);
        free(f);
    }
    jn_mutex_unlock(&clinit_lock);
}

/* ========================================================================
 *  Function index for stack walking
 * ====================================================================== */

typedef struct {
    uint32_t offset;
    uint32_t row;
} FunctionIndexSortedEntry;

static FunctionIndexSortedEntry* function_index_sorted = NULL;
static int64_t                   function_index_count  = 0;
static jn_once_t            function_index_once   = JN_ONCE_INIT;
static uintptr_t function_index_text_low  = 0;
static uintptr_t function_index_text_high = 0;
static int function_index_wide;

static inline uintptr_t function_pc(const FunctionIndexSortedEntry* e) {
    if (function_index_wide) return (uintptr_t)jnative_function_index[e->row].address;
    return function_index_text_low + e->offset;
}

#if defined(__linux__)
static int jnative_find_main_text_end(struct dl_phdr_info* info,
                                      size_t size, void* data) {
    (void)size;
    if (info->dlpi_name == NULL || info->dlpi_name[0] == '\0') {
        uintptr_t end = 0;
        for (int i = 0; i < info->dlpi_phnum; i++) {
            const ElfW(Phdr)* ph = &info->dlpi_phdr[i];
            if (ph->p_type == PT_LOAD && (ph->p_flags & PF_X)) {
                uintptr_t seg_end = (uintptr_t)info->dlpi_addr
                                  + (uintptr_t)ph->p_vaddr
                                  + (uintptr_t)ph->p_memsz;
                if (seg_end > end) end = seg_end;
            }
        }
        *(uintptr_t*)data = end;
        return 1;
    }
    return 0;
}
#endif

#define PAGE_SHIFT          12
#define PAGE_SIZE_BYTES     (1u << PAGE_SHIFT)
#define PAGE_MASK           (PAGE_SIZE_BYTES - 1u)

typedef struct {
    uintptr_t page_number;
    int64_t   sorted_index;
} PageIndexEntry;

static PageIndexEntry* page_index      = NULL;
static size_t          page_index_size = 0;

static uintptr_t hash_page_number(uintptr_t p) {
    return (p * 0x9E3779B97F4A7C15ULL);
}

static int compare_function_entries(const void* a, const void* b) {
    uintptr_t aa = function_pc((const FunctionIndexSortedEntry*)a);
    uintptr_t bb = function_pc((const FunctionIndexSortedEntry*)b);
    if (aa < bb) return -1;
    if (aa > bb) return  1;
    return 0;
}

static void build_page_index(void) {
    if (function_index_sorted == NULL || function_index_count == 0) return;
    size_t distinct = 1;
    uintptr_t last_page = function_pc(function_index_sorted) >> PAGE_SHIFT;
    for (int64_t i = 1; i < function_index_count; i++) {
        uintptr_t p = function_pc(&function_index_sorted[i]) >> PAGE_SHIFT;
        if (p != last_page) { distinct++; last_page = p; }
    }
    size_t cap = 16;
    while (cap < distinct * 2) cap <<= 1;
    PageIndexEntry* table = calloc(cap, sizeof(*table));
    if (table == NULL) return;
    int64_t first_in_page = 0;
    uintptr_t current_page = function_pc(function_index_sorted) >> PAGE_SHIFT;
    for (int64_t i = 1; i <= function_index_count; i++) {
        uintptr_t p = (i < function_index_count)
            ? (function_pc(&function_index_sorted[i]) >> PAGE_SHIFT)
            : (uintptr_t)-1;
        if (p == current_page) continue;
        size_t slot = (size_t)(hash_page_number(current_page) & (cap - 1));
        while (table[slot].sorted_index != 0) slot = (slot + 1) & (cap - 1);
        table[slot].page_number  = current_page;
        table[slot].sorted_index = first_in_page + 1;
        if (i < function_index_count) { current_page = p; first_in_page = i; }
    }
    page_index      = table;
    page_index_size = cap;
}

static void build_function_index(void) {
    if ((uintptr_t)&jnative_function_index_size == 0) return;
    if ((uintptr_t)&jnative_function_index      == 0) return;
    int64_t n = jnative_function_index_size;
    if (n <= 0 || n > UINT32_MAX || (uint64_t)n > SIZE_MAX / sizeof(FunctionIndexSortedEntry)) return;
    FunctionIndexSortedEntry* arr = malloc((size_t)n * sizeof(*arr));
    if (arr == NULL) return;
    uintptr_t base = UINTPTR_MAX;
    for (int64_t i = 0; i < n; i++) {
        uintptr_t pc = (uintptr_t)jnative_function_index[i].address;
        if (pc < base) base = pc;
    }
    function_index_text_low = base;
    for (int64_t i = 0; i < n; i++) {
        uintptr_t offset = (uintptr_t)jnative_function_index[i].address - base;
        if (offset > UINT32_MAX) function_index_wide = 1;
        arr[i].offset = (uint32_t)offset;
        arr[i].row = (uint32_t)i;
    }
    qsort(arr, (size_t)n, sizeof(*arr), compare_function_entries);
    function_index_sorted = arr;
    function_index_count  = n;
#if defined(__linux__)
    {
        uintptr_t end = 0;
        dl_iterate_phdr(jnative_find_main_text_end, &end);
        function_index_text_high = end;
    }
#endif
    build_page_index();
}

static const FunctionIndexSortedEntry* function_index_lookup(uintptr_t pc) {
    if (function_index_sorted == NULL || function_index_count == 0) return NULL;
    if (function_index_text_high != 0
        && (pc < function_index_text_low || pc >= function_index_text_high)) {
        return NULL;
    }
    if (page_index != NULL && page_index_size > 0) {
        uintptr_t page = pc >> PAGE_SHIFT;
        size_t slot = (size_t)(hash_page_number(page) & (page_index_size - 1));
        while (page_index[slot].sorted_index != 0) {
            if (page_index[slot].page_number == page) {
                int64_t idx = page_index[slot].sorted_index - 1;
                while (idx > 0 && function_pc(&function_index_sorted[idx]) > pc) idx--;
                if (function_pc(&function_index_sorted[idx]) > pc) break;
                while (idx + 1 < function_index_count
                       && function_pc(&function_index_sorted[idx + 1]) <= pc) idx++;
                return &function_index_sorted[idx];
            }
            slot = (slot + 1) & (page_index_size - 1);
        }
    }
    int64_t lo = 0, hi = function_index_count;
    while (lo < hi) {
        int64_t mid = lo + (hi - lo) / 2;
        if (function_pc(&function_index_sorted[mid]) <= pc) lo = mid + 1;
        else                                          hi = mid;
    }
    if (lo == 0) return NULL;
    return &function_index_sorted[lo - 1];
}

int64_t __jnative_function_row(uintptr_t pc) {
    jn_once(&function_index_once, build_function_index);
    const FunctionIndexSortedEntry* e = function_index_lookup(pc);
    return e ? (int64_t)e->row : -1;
}

int __jnative_function_at_address(uintptr_t pc,
                                  const char** out_symbol,
                                  ReflectionClass** out_cls) {
    int64_t row = __jnative_function_row(pc);
    if (row < 0) return 0;
    const JNativeFunctionEntry* e = &jnative_function_index[row];
    if (e->symbol == NULL) return 0;
    if (out_symbol != NULL) *out_symbol = e->symbol;
    if (out_cls    != NULL) *out_cls    = e->cls;
    return 1;
}

/* ========================================================================
 *  Canonical own-class-vtable resolution / static field symbol names
 * ====================================================================== */

void* __jnative_own_class_vtable(const char* class_name) {
    if (class_name == NULL) return NULL;
    char symbol[512];
    jnative_type_info_name(class_name, symbol, sizeof(symbol));
    void** type_info = (void**)jn_dlsym_default(symbol);
    if (type_info == NULL) return NULL;
    return type_info[0];
}

static int jnative_is_word_char(unsigned char c) {
    return (c >= 'a' && c <= 'z')
        || (c >= 'A' && c <= 'Z')
        || (c >= '0' && c <= '9')
        || (c == '_');
}

int jnative_build_static_field_symbol(const char* owner,
                                      const char* name,
                                      int32_t name_len,
                                      char* out, size_t out_size)
{
    if (owner == NULL || name == NULL) return 0;
    if (name_len < 0) return 0;
    if (out_size < 4) return 0;
    size_t pos = 0;
    out[pos++] = 'g';
    out[pos++] = 'v';
    out[pos++] = '_';
    for (const char* p = owner; *p != '\0'; p++) {
        if (pos + 2 >= out_size) return 0;
        unsigned char c = (unsigned char)*p;
        out[pos++] = jnative_is_word_char(c) ? (char)c : '_';
    }
    if (pos + 2 >= out_size) return 0;
    out[pos++] = '_';
    for (int32_t i = 0; i < name_len; i++) {
        if (pos + 2 >= out_size) return 0;
        unsigned char c = (unsigned char)name[i];
        out[pos++] = jnative_is_word_char(c) ? (char)c : '_';
    }
    out[pos] = '\0';
    return 1;
}

void* jnative_static_field_address(const char* owner, const char* name) {
    char symbol[1024];
    if (!jnative_build_static_field_symbol(owner, name,
                                           (int32_t)strlen(name),
                                           symbol, sizeof(symbol))) {
        return NULL;
    }
    return jn_dlsym_default(symbol);
}

/* ========================================================================
 *  Symbol demangling and frame printing
 * ====================================================================== */

static const char* dotted_class_name(const char* internal, char* buf, size_t buf_size) {
    if (!internal) return NULL;
    strncpy(buf, internal, buf_size - 1);
    buf[buf_size - 1] = '\0';
    for (char* p = buf; *p; p++) if (*p == '/') *p = '.';
    return buf;
}

static void __jnative_demangle(const char* sym, char* out, size_t out_size) {
    if (!sym || !out || out_size == 0) { if (out) out[0] = '\0'; return; }
    while (*sym == '_') sym++;
    if (strncmp(sym, "fn_", 3) != 0) {
        size_t len = strlen(sym);
        if (len >= out_size) len = out_size - 1;
        memcpy(out, sym, len);
        out[len] = '\0';
        return;
    }
    sym += 3;
    const char* desc_sep   = strstr(sym, "__");
    const char* desc_start = desc_sep ? desc_sep + 2 : NULL;
    size_t cm_len          = desc_sep ? (size_t)(desc_sep - sym) : strlen(sym);
    const char* last_us = NULL;
    for (size_t i = 0; i < cm_len; i++) if (sym[i] == '_') last_us = &sym[i];
    size_t class_len  = last_us ? (size_t)(last_us - sym) : cm_len;
    size_t method_len = last_us ? (cm_len - class_len - 1) : 0;
    size_t w = 0;
#define PUT(c) do { if (w < out_size - 1) out[w++] = (char)(c); } while (0)
    for (size_t i = 0; i < class_len; i++) PUT(sym[i] == '_' ? '.' : sym[i]);
    if (method_len > 0) {
        PUT('.');
        for (size_t i = 0; i < method_len; i++) PUT(last_us[1 + i]);
    }
    if (desc_start) {
        PUT('(');
        for (const char* d = desc_start; *d; d++) {
            if (*d == '_' && (d[1]=='L' || d[1]=='I' || d[1]=='J' || d[1]=='B'
                            || d[1]=='S' || d[1]=='C' || d[1]=='F' || d[1]=='D'
                            || d[1]=='Z' || d[1]=='V' || d[1]=='_')) continue;
            PUT(*d);
        }
        PUT(')');
    }
    out[w] = '\0';
#undef PUT
}

static void __jnative_print_frame(uint64_t rip, int index);
static void __jnative_unwind_with_backtrace(int skip);

static void __jnative_print_frame(uint64_t rip, int index) {
    jn_dl_info dli;
    memset(&dli, 0, sizeof(dli));
    char line[4096];
    int n;
    if (jn_dladdr((void*)(uintptr_t)rip, &dli) && dli.dli_sname) {
        char demangled[1024];
        __jnative_demangle(dli.dli_sname, demangled, sizeof(demangled));
        ptrdiff_t off = dli.dli_saddr
            ? (ptrdiff_t)(rip - (uint64_t)(uintptr_t)dli.dli_saddr) : 0;
        const char* mod = dli.dli_fname ? dli.dli_fname : "?";
        const char* slash = strrchr(mod, '/');
        if (slash == NULL) slash = strrchr(mod, '\\');
        mod = slash ? slash + 1 : mod;
        n = snprintf(line, sizeof(line), "\t#%-2d  %s (%s+0x%lx)  [0x%lx]\n",
            index, demangled, mod, (unsigned long)off, (unsigned long)rip);
    } else {
        n = snprintf(line, sizeof(line), "\t#%-2d  <unknown>  [0x%lx]\n",
            index, (unsigned long)rip);
    }
    if (n > 0) (void)!write(2, line, (size_t)n);
    jn_dl_info_free(&dli);
}

/* ========================================================================
 *  Platform-specific unwinding.
 *
 *  The two definitions below are mutually exclusive: the POSIX version
 *  is compiled only when _WIN32 is not defined, and the Windows version
 *  only when it is.
 * ====================================================================== */

#if !defined(_WIN32)

static void __jnative_unwind_from_context(void* context) {
    uint64_t rip = 0, rsp = 0, rbp = 0;
    jn_get_context_regs(context, &rip, &rsp, &rbp);
    if (rip == 0) return;

    __jnative_print_frame(rip, 0);

#if defined(__x86_64__)
    uint64_t fp = rbp;
    int depth = 1;
    int fp_chain_ok = 1;
    for (; depth < 128 && fp != 0; depth++) {
        if (rsp != 0 && fp < rsp) { fp_chain_ok = 0; break; }
        if ((fp & 0x7) != 0) { fp_chain_ok = 0; break; }
        if (rsp != 0 && fp > rsp + (8ull << 20)) { fp_chain_ok = 0; break; }
        if (fp < 0x1000) { fp_chain_ok = 0; break; }
        uint64_t* frame = (uint64_t*)(uintptr_t)fp;
        uint64_t next_fp  = frame[0];
        uint64_t ret_addr = frame[1];
        if (ret_addr == 0) break;
        __jnative_print_frame(ret_addr, depth);
        if (next_fp <= fp) { fp_chain_ok = 0; break; }
        fp = next_fp;
    }
    if (!fp_chain_ok || depth < 3) {
        const char* msg = "\t-- frame-pointer chain broken, "
                          "falling back to .eh_frame unwinder --\n";
        (void)!write(2, msg, strlen(msg));
        __jnative_unwind_with_backtrace(1);
    }
#else
    (void)rsp; (void)rbp;
#endif
}

#else /* _WIN32 */

/*
 * =========================================================================
 *  DbgHelp structure and flag definitions.
 * =========================================================================
 *
 * The Windows DbgHelp API is loaded dynamically (LoadLibraryA +
 * GetProcAddress) so the runtime does not import dbghelp.dll at load
 * time. That removes any hard dependency, but it does not remove the
 * need for the two types the runtime passes across the dynamic boundary:
 * SYMBOL_INFO (the caller-supplied name buffer that SymFromAddr fills in)
 * and the SYMOPT_* flags that SymSetOptions consumes.
 *
 * Both are declared in <dbghelp.h>, which MinGW does not ship. They are
 * re-declared below under a JNATIVE_ prefix so the file compiles on
 * every Windows toolchain without touching the SDK. The binary layout of
 * the struct and the numeric values of the flags are frozen by the
 * DbgHelp ABI and have not changed since Windows 2000:
 *
 *   https://learn.microsoft.com/en-us/windows/win32/api/dbghelp/ns-dbghelp-symbol_info
 *
 * The layout below matches SYMBOL_INFO byte-for-byte on x86_64 (the
 * only target this runtime currently supports on Windows):
 *
 *     ULONG   SizeOfStruct     @ 0
 *     ULONG   TypeIndex        @ 4
 *     ULONG64 Reserved[2]      @ 8  (8-byte aligned)
 *     ULONG   Index            @ 24
 *     ULONG   Size             @ 28
 *     ULONG   ModBase          @ 32
 *     ULONG   Flags            @ 36
 *     ULONG64 Value            @ 40
 *     ULONG64 Address          @ 48
 *     ULONG   Register         @ 56
 *     ULONG   Scope            @ 60
 *     ULONG   Tag              @ 64
 *     ULONG   NameLen          @ 68
 *     ULONG   MaxNameLen       @ 72
 *     CHAR    Name[1]          @ 76
 *     (total header: 80 bytes, padded to 8)
 *
 * The actual name buffer must follow the struct in the caller's
 * allocation; the runtime uses a union of the struct and a raw byte
 * buffer of sizeof(struct) + 256 to provide that trailing space.
 * =========================================================================
 */
typedef struct {
    ULONG   SizeOfStruct;
    ULONG   TypeIndex;
    ULONG64 Reserved[2];
    ULONG   Index;
    ULONG   Size;
    ULONG   ModBase;
    ULONG   Flags;
    ULONG64 Value;
    ULONG64 Address;
    ULONG   Register;
    ULONG   Scope;
    ULONG   Tag;
    ULONG   NameLen;
    ULONG   MaxNameLen;
    CHAR    Name[1];
} JNATIVE_SYMBOL_INFO, *JNATIVE_PSYMBOL_INFO;

#define JNATIVE_SYMOPT_UNDNAME           0x00000002
#define JNATIVE_SYMOPT_DEFERRED_LOADS    0x00000004
#define JNATIVE_SYMOPT_LOAD_LINES        0x00000010

/*
 * DbgHelp delay-load state. The function pointers are resolved lazily by
 * jnative_load_dbghelp(); if any of them is NULL the frame printer
 * degrades to printing the raw address, which is still useful and cannot
 * crash.
 */
typedef struct {
    BOOL  (WINAPI *SymInitialize)(HANDLE, PCSTR, BOOL);
    BOOL  (WINAPI *SymFromAddr)(HANDLE, DWORD64, PDWORD64, JNATIVE_PSYMBOL_INFO);
    DWORD64 (WINAPI *SymGetModuleBase64)(HANDLE, DWORD64);
    DWORD (WINAPI *SymSetOptions)(DWORD);
    BOOL  (WINAPI *SymCleanup)(HANDLE);
    HMODULE dbghelp;
} JNativeDbgHelp;

static JNativeDbgHelp jnative_dbghelp = { NULL };
static jn_once_t      jnative_dbghelp_once = JN_ONCE_INIT;

static void jnative_load_dbghelp(void) {
    jnative_dbghelp.dbghelp = LoadLibraryA("dbghelp.dll");
    if (jnative_dbghelp.dbghelp == NULL) return;

    jnative_dbghelp.SymInitialize =
        (BOOL (WINAPI *)(HANDLE, PCSTR, BOOL))
            GetProcAddress(jnative_dbghelp.dbghelp, "SymInitialize");
    jnative_dbghelp.SymFromAddr =
        (BOOL (WINAPI *)(HANDLE, DWORD64, PDWORD64, JNATIVE_PSYMBOL_INFO))
            GetProcAddress(jnative_dbghelp.dbghelp, "SymFromAddr");
    jnative_dbghelp.SymGetModuleBase64 =
        (DWORD64 (WINAPI *)(HANDLE, DWORD64))
            GetProcAddress(jnative_dbghelp.dbghelp, "SymGetModuleBase64");
    jnative_dbghelp.SymSetOptions =
        (DWORD (WINAPI *)(DWORD))
            GetProcAddress(jnative_dbghelp.dbghelp, "SymSetOptions");
    jnative_dbghelp.SymCleanup =
        (BOOL (WINAPI *)(HANDLE))
            GetProcAddress(jnative_dbghelp.dbghelp, "SymCleanup");

    if (jnative_dbghelp.SymSetOptions != NULL) {
        jnative_dbghelp.SymSetOptions(
            JNATIVE_SYMOPT_UNDNAME
          | JNATIVE_SYMOPT_DEFERRED_LOADS
          | JNATIVE_SYMOPT_LOAD_LINES);
    }
    if (jnative_dbghelp.SymInitialize != NULL) {
        jnative_dbghelp.SymInitialize(GetCurrentProcess(), NULL, TRUE);
    }
}

static void __jnative_print_frame_win(uint64_t rip, int index) {
    if (jnative_dbghelp.SymFromAddr == NULL) {
        char line[256];
        int n = snprintf(line, sizeof(line),
                         "\t#%-2d  <unknown>  [0x%llx]\n",
                         index, (unsigned long long)rip);
        if (n > 0) (void)!write(2, line, (size_t)n);
        return;
    }

    /*
     * SYMBOL_INFO is a variable-length structure: the trailing
     * Name[] array is sized by MaxNameLen. Allocate it on the stack
     * with enough room for 255 characters and the terminating NUL,
     * which is the maximum DbgHelp will write.
     */
    union {
        JNATIVE_SYMBOL_INFO info;
        char raw[sizeof(JNATIVE_SYMBOL_INFO) + 256];
    } buf;
    JNATIVE_PSYMBOL_INFO sym = &buf.info;
    sym->SizeOfStruct = sizeof(JNATIVE_SYMBOL_INFO);
    sym->MaxNameLen   = 255;

    DWORD64 displacement = 0;
    char line[4096];
    int n;
    if (jnative_dbghelp.SymFromAddr(GetCurrentProcess(), rip,
                                    &displacement, sym)) {
        n = snprintf(line, sizeof(line),
                     "\t#%-2d  %s+0x%llx  [0x%llx]\n",
                     index, sym->Name,
                     (unsigned long long)displacement,
                     (unsigned long long)rip);
    } else {
        n = snprintf(line, sizeof(line),
                     "\t#%-2d  <unknown>  [0x%llx]\n",
                     index, (unsigned long long)rip);
    }
    if (n > 0) (void)!write(2, line, (size_t)n);
}

static void __jnative_unwind_from_context(void* context) {
    if (context == NULL) return;
    jn_once(&jnative_dbghelp_once, jnative_load_dbghelp);

    CONTEXT* ctx = (CONTEXT*)context;
    uint64_t rip = 0, rsp = 0, rbp = 0;
    jn_get_context_regs(context, &rip, &rsp, &rbp);
    (void)rsp; (void)rbp;

    __jnative_print_frame_win(rip, 0);

    CONTEXT local = *ctx;
    for (int depth = 1; depth < 128; depth++) {
        if (jnative_dbghelp.SymGetModuleBase64 == NULL) break;
        DWORD64 image_base =
            jnative_dbghelp.SymGetModuleBase64(GetCurrentProcess(), local.Rip);
        if (image_base == 0) break;

        PRUNTIME_FUNCTION rf = RtlLookupFunctionEntry(local.Rip,
                                                      &image_base, NULL);
        if (rf == NULL) break;

        PVOID handler_data = NULL;
        ULONG64 establisher_frame = 0;
        RtlVirtualUnwind(UNW_FLAG_NHANDLER,
                         image_base, local.Rip, rf,
                         &local, &handler_data, &establisher_frame, NULL);
        __jnative_print_frame_win(local.Rip, depth);
        if (local.Rip == 0) break;
    }
}

#endif /* _WIN32 */

/* ========================================================================
 *  Backtrace-based unwinding (both platforms)
 * ====================================================================== */

static void __jnative_unwind_with_backtrace(int skip) {
    void* frames[128];
    int n = jn_backtrace(frames, 128);
    if (n <= skip) return;
    for (int i = skip; i < n; i++) {
        __jnative_print_frame((uint64_t)(uintptr_t)frames[i], i - skip);
    }
}

/* ========================================================================
 *  Fatal signal handler and auto-init
 * ====================================================================== */

#ifdef _WIN32

static volatile LONG __jnative_in_fatal_handler_win = 0;

static LONG CALLBACK __jnative_vectored_handler(EXCEPTION_POINTERS* ep) {
    DWORD code = ep->ExceptionRecord->ExceptionCode;
    if ((code & 0xC0000000u) != 0xC0000000u) return EXCEPTION_CONTINUE_SEARCH;
    if (__jnative_in_fatal_handler_win) return EXCEPTION_CONTINUE_SEARCH;
    __jnative_in_fatal_handler_win = 1;

    ULONG_PTR fault = (ULONG_PTR)ep->ExceptionRecord->ExceptionInformation[1];
    const char* sig_desc;
    switch (code) {
        case EXCEPTION_ACCESS_VIOLATION:      sig_desc = "Access violation";          break;
        case EXCEPTION_ILLEGAL_INSTRUCTION:   sig_desc = "Illegal instruction";       break;
        case EXCEPTION_INT_DIVIDE_BY_ZERO:    sig_desc = "Integer divide by zero";    break;
        case EXCEPTION_PRIV_INSTRUCTION:      sig_desc = "Privileged instruction";    break;
        case EXCEPTION_STACK_OVERFLOW:        sig_desc = "Stack overflow";            break;
        default:                              sig_desc = "Fatal exception";           break;
    }
    char line[4096];
    int n = snprintf(line, sizeof(line),
        "\n=== JNative fatal error ===\nException : %s (0x%08lx)\nAddress   : %p\n",
        sig_desc, (unsigned long)code, (void*)fault);
    if (n > 0) (void)!write(2, line, (size_t)n);
    if (ep->ContextRecord != NULL) {
        n = snprintf(line, sizeof(line),
            "RIP : 0x%016llx\nRSP : 0x%016llx\nRBP : 0x%016llx\n",
            (unsigned long long)ep->ContextRecord->Rip,
            (unsigned long long)ep->ContextRecord->Rsp,
            (unsigned long long)ep->ContextRecord->Rbp);
        if (n > 0) (void)!write(2, line, (size_t)n);
        n = snprintf(line, sizeof(line),
                     "\nCall tree (from crash point, innermost first):\n");
        if (n > 0) (void)!write(2, line, (size_t)n);
        __jnative_unwind_from_context(ep->ContextRecord);
    }
    n = snprintf(line, sizeof(line), "\n=== end of JNative trace ===\n\n");
    if (n > 0) (void)!write(2, line, (size_t)n);
    return EXCEPTION_EXECUTE_HANDLER;
}

static void __jnative_install_fatal_handlers(void) {
    jn_once(&jnative_dbghelp_once, jnative_load_dbghelp);
    AddVectoredExceptionHandler(1, __jnative_vectored_handler);
}

/*
 * =========================================================================
 *  Windows startup initialiser.
 * =========================================================================
 *
 * Registers __jnative_auto_init_win() with the CRT so that it runs
 * before main():
 *
 *   - MSVC / clang-cl accept the standard `__declspec(allocate(".CRT$XCU"))`
 *     mechanism: a function pointer stored in the .CRT$XCU section is
 *     picked up by the CRT's own initialiser walk.
 *
 *   - MinGW (GCC or clang targeting x86_64-w64-windows-gnu) uses the
 *     GCC/ELF-style `__attribute__((constructor))`. The generated
 *     initialiser goes into the .ctors section, which MinGW's CRT also
 *     walks at startup. clang-gnu targeting Windows emits the same
 *     section entries.
 *
 * The two paths cover every Windows toolchain this runtime has been
 * built with. If a future toolchain falls outside both, the initialiser
 * will simply not run — but nothing in the runtime depends on it
 * running *early*: the first call to any runtime entry point
 * initialises whatever it needs lazily (jnative_build_static_range is
 * also invoked from __jnative_free's first call through the offset
 * check).
 * ====================================================================== */

static void __jnative_auto_init_win(void) {
    jnative_build_static_range();
    jnative_apply_ref_fixups();
#ifdef SIGPIPE
    signal(SIGPIPE, SIG_IGN);
#endif
    __jnative_install_fatal_handlers();
    __jnative_run_all_initializers();
}

#if defined(_MSC_VER) && !defined(__clang__)
typedef void (__cdecl* _PVFV)(void);
#pragma section(".CRT$XCU", read)
__declspec(allocate(".CRT$XCU"))
static _PVFV __jnative_auto_init_c = __jnative_auto_init_win;
#else
__attribute__((constructor))
static void __jnative_auto_init_win_attr(void) {
    __jnative_auto_init_win();
}
#endif

#else /* POSIX */

static volatile sig_atomic_t __jnative_in_fatal_handler = 0;
static __thread volatile sig_atomic_t jn_fatal_self = 0;

static void jn_fatal_hex(const char* label, uintptr_t v) {
    char buf[64];
    size_t n = 0;
    for (const char* c = label; *c != '\0' && n < 32; c++) buf[n++] = *c;
    buf[n++] = '0';
    buf[n++] = 'x';
    for (int shift = 60; shift >= 0; shift -= 4) buf[n++] = "0123456789abcdef"[(v >> shift) & 15];
    buf[n++] = '\n';
    (void)!write(2, buf, n);
}

static void __jnative_fatal_signal_handler(int sig, siginfo_t* info, void* ucontext) {
    if (jn_fatal_self) {
        const char* msg = "\n[jnative] fatal: crashed while reporting a crash\n";
        (void)!write(2, msg, strlen(msg));
        jn_fatal_hex("nested address: ", info ? (uintptr_t)info->si_addr : 0);
#if defined(__x86_64__) && defined(__linux__)
        if (ucontext) jn_fatal_hex("nested RIP    : ", (uintptr_t)((ucontext_t*)ucontext)->uc_mcontext.gregs[REG_RIP]);
#endif
        _exit(128 + sig);
    }
    jn_fatal_self = 1;
    if (__atomic_exchange_n(&__jnative_in_fatal_handler, 1, __ATOMIC_SEQ_CST)) {
        for (;;) pause();
    }
    const char* sig_desc;
    switch (sig) {
        case SIGSEGV: sig_desc = "Segmentation fault";       break;
        case SIGBUS:  sig_desc = "Bus error";                break;
        case SIGFPE:  sig_desc = "Floating point exception"; break;
        case SIGILL:  sig_desc = "Illegal instruction";      break;
        default:      sig_desc = "Fatal signal";             break;
    }
    char line[4096];
    int  n;
    uintptr_t fault_addr = info ? (uintptr_t)info->si_addr : 0;
    const char* fault_kind;
    if (fault_addr == 0) fault_kind = "NULL pointer dereference";
    else if (fault_addr < 0x1000) fault_kind = "near-NULL pointer dereference (likely NULL + offset)";
    else if (fault_addr < 0x10000) fault_kind = "small-offset pointer dereference";
    else if (jn_poison != 0 && fault_addr - (jn_poison - JN_CHECK_SPAN / 2) < JN_CHECK_SPAN)
        fault_kind = fault_addr == jn_poison - 4096 ? "double free (JN_RC_CHECK)" : "use of a freed object (JN_RC_CHECK poison)";
    else fault_kind = "invalid memory access";
    n = snprintf(line, sizeof(line),
        "\n=== JNative fatal error ===\nSignal  : %s (SIG%d)\nAddress : %p   (%s)\n",
        sig_desc, sig, info ? info->si_addr : NULL, fault_kind);
    if (n > 0) (void)!write(2, line, (size_t)n);
#if defined(__x86_64__)
    if (ucontext) {
        ucontext_t* uc = (ucontext_t*)ucontext;
        n = snprintf(line, sizeof(line),
            "RIP     : 0x%016lx\nRSP     : 0x%016lx\nRBP     : 0x%016lx\n",
            (unsigned long)uc->uc_mcontext.gregs[REG_RIP],
            (unsigned long)uc->uc_mcontext.gregs[REG_RSP],
            (unsigned long)uc->uc_mcontext.gregs[REG_RBP]);
        if (n > 0) (void)!write(2, line, (size_t)n);
    }
#endif
    if (current_exception) {
        n = snprintf(line, sizeof(line),
            "Thrown  : exception %p was being propagated\n", current_exception);
        if (n > 0) (void)!write(2, line, (size_t)n);
    }
    n = snprintf(line, sizeof(line),
                 "\nCall tree (from crash point, innermost first):\n");
    if (n > 0) (void)!write(2, line, (size_t)n);
#if defined(__x86_64__)
    if (ucontext) __jnative_unwind_from_context(ucontext);
    else __jnative_unwind_with_backtrace(0);
#else
    __jnative_unwind_with_backtrace(0);
#endif
    n = snprintf(line, sizeof(line), "\n=== end of JNative trace ===\n\n");
    if (n > 0) (void)!write(2, line, (size_t)n);
    signal(sig, SIG_DFL);
    raise(sig);
    _exit(128 + sig);
}

static void __jnative_install_fatal_handlers(void) {
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_sigaction = __jnative_fatal_signal_handler;
    sa.sa_flags     = SA_SIGINFO | SA_NODEFER | SA_RESTART;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGSEGV, &sa, NULL);
    sigaction(SIGBUS,  &sa, NULL);
    sigaction(SIGFPE,  &sa, NULL);
    sigaction(SIGILL,  &sa, NULL);
}

#if defined(__GLIBC__)
#include <malloc.h>
static void jnative_tune_malloc(void) {
    if (getenv("MALLOC_MMAP_THRESHOLD_") == NULL) mallopt(M_MMAP_THRESHOLD, 1024 * 1024);
    if (getenv("MALLOC_ARENA_MAX") == NULL) {
        long cpus = sysconf(_SC_NPROCESSORS_ONLN);
        mallopt(M_ARENA_MAX, cpus < 2 ? 2 : (int)cpus);
    }
    if (getenv("MALLOC_TOP_PAD_") == NULL) mallopt(M_TOP_PAD, 64 * 1024 * 1024);
    if (getenv("MALLOC_TRIM_THRESHOLD_") == NULL) mallopt(M_TRIM_THRESHOLD, 256 * 1024 * 1024);
}
#endif

__attribute__((constructor))
static void __jnative_auto_init(void) {
#if defined(__GLIBC__)
    jnative_tune_malloc();
#endif
    jn_dlsym_default = dlopen(NULL, RTLD_LAZY);
    jnative_build_static_range();
    jnative_apply_ref_fixups();
    signal(SIGPIPE, SIG_IGN);
    __jnative_install_fatal_handlers();
    __jnative_run_all_initializers();
}

#endif /* _WIN32 */

/* ========================================================================
 *  Exception object construction
 * ====================================================================== */


static JN_TLS char jnative_last_missing_vtable[256];

static JNativeVTable* __jnative_lookup_vtable_weak(const char* symbol) {
    void* handle = jn_dlsym_default;
    void* sym = handle != NULL ? dlsym(handle, symbol) : NULL;
    if (sym == NULL) snprintf(jnative_last_missing_vtable, sizeof(jnative_last_missing_vtable), "%s", symbol);
    return (JNativeVTable*)sym;
}

static void* __jnative_make_exception_object(const char* vtable_symbol,
                                             const char* message) {
    JNativeVTable* vt = __jnative_lookup_vtable_weak(vtable_symbol);
    if (vt == NULL) return NULL;
    ReflectionClass* cls = vt->name != NULL ? jnative_class_by_name(vt->name) : NULL;
    size_t size = cls != NULL && (size_t)cls->object_size > JN_EXCEPTION_FALLBACK_SIZE
        ? (size_t)cls->object_size : JN_EXCEPTION_FALLBACK_SIZE;
    void* exc = __jnative_obj_alloc(size);
    if (exc == NULL) return NULL;
    jn_obj_set_class(exc, vt);
    if (message != NULL) {
        void* msg = __jnative_make_string_obj(message, (int32_t)strlen(message));
        __jnative_rc_inc(msg);
        JN_SET_FIELD_REF(exc, JN_OFF(Throwable_detailMessage), msg);
    }
    __jnative_rc_conservative(exc);
    __jnative_native_born(exc);
    return exc;
}

void* __jnative_construct_exception(const char* vtable_symbol,
                                    const char* message) {
    if (vtable_symbol == NULL) return NULL;
    return __jnative_make_exception_object(vtable_symbol, message);
}

static void* __jnative_make_null_pointer_exception(const char* caller,
                                                   const char* var_desc) {
    char buf[512];
    char demangled[256];
    if (caller != NULL) __jnative_demangle(caller, demangled, sizeof(demangled));
    else { strncpy(demangled, "unknown method", sizeof(demangled) - 1);
           demangled[sizeof(demangled) - 1] = '\0'; }
    if (var_desc != NULL) {
        snprintf(buf, sizeof(buf),
            "Cannot invoke %s because %s is null", demangled, var_desc);
    } else {
        snprintf(buf, sizeof(buf),
            "Cannot invoke %s because of a null reference", demangled);
    }
    return __jnative_make_exception_object(
        "vtable_java_lang_NullPointerException", buf);
}

static void* __jnative_make_array_index_out_of_bounds_exception(const char* caller) {
    char buf[512];
    char demangled[256];
    if (caller != NULL) {
        __jnative_demangle(caller, demangled, sizeof(demangled));
        snprintf(buf, sizeof(buf), "Array index out of bounds in %s", demangled);
    } else snprintf(buf, sizeof(buf), "Array index out of bounds");
    return __jnative_make_exception_object(
        "vtable_java_lang_ArrayIndexOutOfBoundsException", buf);
}

static void* __jnative_make_class_cast_exception(const char* caller) {
    char buf[512];
    char demangled[256];
    if (caller != NULL) {
        __jnative_demangle(caller, demangled, sizeof(demangled));
        snprintf(buf, sizeof(buf), "Class cast failed in %s", demangled);
    } else snprintf(buf, sizeof(buf), "Class cast failed");
    return __jnative_make_exception_object(
        "vtable_java_lang_ClassCastException", buf);
}

static void* __jnative_make_arithmetic_exception(const char* caller) {
    char buf[512];
    char demangled[256];
    if (caller != NULL) {
        __jnative_demangle(caller, demangled, sizeof(demangled));
        snprintf(buf, sizeof(buf), "Arithmetic error in %s", demangled);
    } else snprintf(buf, sizeof(buf), "Arithmetic error");
    return __jnative_make_exception_object(
        "vtable_java_lang_ArithmeticException", buf);
}

/* ========================================================================
 *  Exception message extraction / unhandled reporting
 * ====================================================================== */

#define JNATIVE_MAX_CAUSE_DEPTH        32

static const char* __jnative_class_name_of(void* obj, char* buf, size_t buf_size) {
    if (obj == NULL) return NULL;
    void* vtable = jn_obj_class(obj);
    if (vtable == NULL) return NULL;
    const char* internal = __jnative_vtable_class_name(vtable);
    if (internal == NULL) return NULL;
    return dotted_class_name(internal, buf, buf_size);
}

static const char* __jnative_message_of(void* obj) {
    if (obj == NULL) return NULL;
    void* msg = JN_FIELD_REF(obj, JN_OFF(Throwable_detailMessage));
    if (msg == NULL) return NULL;
    return __jnative_read_string_bytes(msg, NULL);
}

__attribute__((noreturn))
static void __jnative_log_unhandled_exception(void* exc, const char* className,
                                              const char* caller, const char* extra) {
    void* chain[JNATIVE_MAX_CAUSE_DEPTH];
    int chain_len = 0;
    void* cursor = exc;
    while (cursor != NULL && chain_len < JNATIVE_MAX_CAUSE_DEPTH) {
        int seen = 0;
        for (int k = 0; k < chain_len; k++) {
            if (chain[k] == cursor) { seen = 1; break; }
        }
        if (seen) break;
        chain[chain_len++] = cursor;
        void* next = JN_FIELD_REF(cursor, JN_OFF(Throwable_cause));
        cursor = next == cursor ? NULL : next;
    }
    for (int i = 0; i < chain_len; i++) {
        void* cur = chain[i];
        char dottedBuf[256];
        const char* clsName = (i == 0 && className != NULL)
            ? className
            : __jnative_class_name_of(cur, dottedBuf, sizeof(dottedBuf));
        if (clsName == NULL) clsName = "java.lang.Throwable";
        const char* message = __jnative_message_of(cur);
        if (i == 0) {
            if (message != NULL)
                fprintf(stderr, "Exception in thread \"main\" %s: %s\n",
                        clsName, message);
            else
                fprintf(stderr, "Exception in thread \"main\" %s\n", clsName);
        } else {
            if (message != NULL)
                fprintf(stderr, "Caused by: %s: %s\n", clsName, message);
            else
                fprintf(stderr, "Caused by: %s\n", clsName);
        }
    }
    if (caller != NULL) {
        char demangled[1024];
        __jnative_demangle(caller, demangled, sizeof(demangled));
        fprintf(stderr, "\tat %s\n", demangled);
    }
    if (extra != NULL) fprintf(stderr, "\t(null value: %s)\n", extra);
    fflush(stderr);
    _exit(1);
}

void* __jnative_get_exception_object(void) { return current_exception; }

int __jnative_catch_matches(void* exc, void* type_info) {
    if (exc == NULL || type_info == NULL) return 0;
    void* vtable = jn_obj_class(exc);
    void** ti = (void**)type_info;
    while (*ti) { if (*ti == vtable) return 1; ti++; }

    if (getenv("JNATIVE_DEBUG_CATCH") != NULL) {
        const char* exc_name = "?";
        if (vtable != NULL) {
            const char* n = ((JNativeVTable*)vtable)->name;
            if (n != NULL) exc_name = n;
        }
        fprintf(stderr, "[catch] MISS: '%s' (vtable=%p) not in %p\n",
                exc_name, vtable, type_info);
        ti = (void**)type_info;
        int i = 0;
        while (*ti != NULL && i < 16) {
            const char* n = ((JNativeVTable*)*ti)->name;
            fprintf(stderr, "  [%d] %s\n", i, n ? n : "?");
            ti++; i++;
        }
    }
    return 0;
}

static void* jnative_universal_vtables[3];
static jn_once_t jnative_universal_vtables_once = JN_ONCE_INIT;

static void jnative_init_universal_vtables(void) {
    jnative_universal_vtables[0] =
        __jnative_own_class_vtable("java/lang/Object");
    jnative_universal_vtables[1] =
        __jnative_own_class_vtable("java/lang/Cloneable");
    jnative_universal_vtables[2] =
        __jnative_own_class_vtable("java/io/Serializable");
}

#define JN_IOF_CACHE 1024

typedef struct {
    void*  vt;
    void** ti;
    int    result;
} JnIofEntry;

static __thread JnIofEntry jn_iof_cache[JN_IOF_CACHE];

static int jn_instanceof_slow(void* first_word, void** type_info);

int __jnative_instanceof(void* obj, void** type_info) {
    if (obj == NULL || type_info == NULL) return 0;
    void* first_word = jn_obj_class(obj);
    if (*type_info == first_word) return 1;
    // Both keys are aligned. Fold their high bits into the index and still
    // compare the full pair before accepting either a positive or negative hit.
    uintptr_t hash = ((uintptr_t)first_word >> 3) ^ (((uintptr_t)type_info >> 3) * 2654435761u);
    size_t i = (hash ^ (hash >> 16)) & (JN_IOF_CACHE - 1);
    JnIofEntry* e = &jn_iof_cache[i];
    if (e->vt == first_word && e->ti == type_info) return e->result;
    int result = jn_instanceof_slow(first_word, type_info);
    e->vt = first_word;
    e->ti = type_info;
    e->result = result;
    return result;
}

static int jn_instanceof_slow(void* first_word, void** type_info) {
    void** ti = type_info;
    while (*ti) { if (*ti == first_word) return 1; ti++; }
    if (!__jnative_is_class_mirror(first_word)) return 0;
    jn_once(&jnative_universal_vtables_once, jnative_init_universal_vtables);
    for (int i = 0; i < 3; i++) {
        void* v = jnative_universal_vtables[i];
        if (v == NULL) continue;
        ti = type_info;
        while (*ti) { if (*ti == v) return 1; ti++; }
    }
    return 0;
}

/* ========================================================================
 *  Throw helpers
 * ====================================================================== */

__attribute__((noreturn))
void __jnative_throw_exception_ctx(void* exc, const char* caller) {
    if (exc == NULL) {
        char msg[512];
        snprintf(msg, sizeof(msg),
            "NULL exception object substituted by __jnative_throw_exception_ctx "
            "(caller: %s, last missing vtable: %s)",
            caller ? caller : "?",
            jnative_last_missing_vtable[0] ? jnative_last_missing_vtable : "none");
        exc = __jnative_make_exception_object("vtable_java_lang_Throwable", msg);
    }
    if (exc == NULL) {
        const char* msg = "jnative: fatal: NULL exception thrown and no "
                          "vtable_java_lang_Throwable available\n";
        (void)!write(2, msg, strlen(msg));
        _exit(1);
    }
    current_exception = exc;
    CatchContext* ctx = current_catch_ctx();
    if (ctx) {
        mark_abandoned_clinits(ctx);
        jn_catch_longjmp(ctx->jmp_buf_ptr);
    }
    __jnative_log_unhandled_exception(exc, NULL, caller, NULL);
}

__attribute__((noreturn))
void __jnative_throw_null_pointer_exception_ctx(const char* caller,
                                                const char* var_desc) {
    void* npe = __jnative_make_null_pointer_exception(caller, var_desc);
    current_exception = npe;
    CatchContext* ctx = current_catch_ctx();
    if (ctx) {
        mark_abandoned_clinits(ctx);
        jn_catch_longjmp(ctx->jmp_buf_ptr);
    }
    __jnative_log_unhandled_exception(npe, "java.lang.NullPointerException",
                                      caller, var_desc);
}

__attribute__((noreturn))
void __jnative_throw_array_index_out_of_bounds_ctx(const char* caller) {
    void* exc = __jnative_make_array_index_out_of_bounds_exception(caller);
    current_exception = exc;
    CatchContext* ctx = current_catch_ctx();
    if (ctx) { mark_abandoned_clinits(ctx); jn_catch_longjmp(ctx->jmp_buf_ptr); }
    __jnative_log_unhandled_exception(exc,
        "java.lang.ArrayIndexOutOfBoundsException", caller, NULL);
}

__attribute__((noreturn))
void __jnative_throw_class_cast_exception_ctx(const char* caller) {
    void* exc = __jnative_make_class_cast_exception(caller);
    current_exception = exc;
    CatchContext* ctx = current_catch_ctx();
    if (ctx) { mark_abandoned_clinits(ctx); jn_catch_longjmp(ctx->jmp_buf_ptr); }
    __jnative_log_unhandled_exception(exc,
        "java.lang.ClassCastException", caller, NULL);
}

__attribute__((noreturn))
void __jnative_throw_arithmetic_exception_ctx(const char* caller) {
    void* exc = __jnative_make_arithmetic_exception(caller);
    current_exception = exc;
    CatchContext* ctx = current_catch_ctx();
    if (ctx) { mark_abandoned_clinits(ctx); jn_catch_longjmp(ctx->jmp_buf_ptr); }
    __jnative_log_unhandled_exception(exc,
        "java.lang.ArithmeticException", caller, NULL);
}
__attribute__((noreturn))
void __jnative_throw_io_ctx(const char* extra, const char* caller) {
    char buf[512];
    char demangled[256];

    if (caller != NULL) {
        __jnative_demangle(caller, demangled, sizeof(demangled));
        if (extra != NULL) {
            snprintf(buf, sizeof(buf), "%s (in %s)", extra, demangled);
        } else {
            snprintf(buf, sizeof(buf), "I/O error in %s", demangled);
        }
    } else {
        if (extra != NULL) {
            snprintf(buf, sizeof(buf), "%s", extra);
        } else {
            snprintf(buf, sizeof(buf), "I/O error");
        }
    }

    void* exc = __jnative_make_exception_object(
        "vtable_java_io_IOException", buf);
    if (exc == NULL) {
        exc = __jnative_make_exception_object("vtable_java_lang_Throwable", buf);
    }
    if (exc == NULL) {
        const char* msg = "jnative: fatal: cannot construct IOException and "
                          "no Throwable vtable available\n";
        (void)!write(2, msg, strlen(msg));
        _exit(1);
    }
    current_exception = exc;
    CatchContext* ctx = current_catch_ctx();
    if (ctx) {
        mark_abandoned_clinits(ctx);
        jn_catch_longjmp(ctx->jmp_buf_ptr);
    }
    __jnative_log_unhandled_exception(exc, "java.io.IOException", caller, extra);
}

__attribute__((noreturn)) void __jnative_throw_exception(void* exc) {
    __jnative_throw_exception_ctx(exc, NULL);
}
__attribute__((noreturn)) void __jnative_throw_null_pointer_exception(void) {
    __jnative_throw_null_pointer_exception_ctx(NULL, NULL);
}
__attribute__((noreturn)) void __jnative_throw_array_index_out_of_bounds(void) {
    __jnative_throw_array_index_out_of_bounds_ctx(NULL);
}
__attribute__((noreturn)) void __jnative_throw_class_cast_exception(void) {
    __jnative_throw_class_cast_exception_ctx(NULL);
}
__attribute__((noreturn)) void __jnative_throw_arithmetic_exception(void) {
    __jnative_throw_arithmetic_exception_ctx(NULL);
}

/* ========================================================================
 *  CloneNotSupportedException / OutOfMemoryError / bad-vtable
 * ====================================================================== */

static void* __jnative_make_clone_not_supported_exception(const char* caller) {
    char buf[512];
    char demangled[256];
    if (caller != NULL) {
        __jnative_demangle(caller, demangled, sizeof(demangled));
        snprintf(buf, sizeof(buf), "Object.clone() not supported in %s", demangled);
    } else snprintf(buf, sizeof(buf), "Object.clone() not supported");
    void* exc = __jnative_make_exception_object(
        "vtable_java_lang_CloneNotSupportedException", buf);
    if (exc == NULL) {
        exc = __jnative_make_exception_object("vtable_java_lang_Throwable", buf);
    }
    return exc;
}

__attribute__((noreturn))
void __jnative_throw_clone_not_supported_exception_ctx(const char* caller) {
    void* exc = __jnative_make_clone_not_supported_exception(caller);
    if (exc == NULL) {
        const char* msg = "jnative: fatal: cannot construct "
                          "CloneNotSupportedException and no Throwable vtable\n";
        (void)!write(2, msg, strlen(msg));
        _exit(1);
    }
    current_exception = exc;
    CatchContext* ctx = current_catch_ctx();
    if (ctx) { mark_abandoned_clinits(ctx); jn_catch_longjmp(ctx->jmp_buf_ptr); }
    __jnative_log_unhandled_exception(exc,
        "java.lang.CloneNotSupportedException", caller, NULL);
}

__attribute__((noreturn))
void __jnative_throw_clone_not_supported_exception(void) {
    __jnative_throw_clone_not_supported_exception_ctx(NULL);
}

static void* __jnative_make_out_of_memory_error(const char* caller) {
    char buf[512];
    char demangled[256];
    if (caller != NULL) {
        __jnative_demangle(caller, demangled, sizeof(demangled));
        snprintf(buf, sizeof(buf), "Out of memory in %s", demangled);
    } else snprintf(buf, sizeof(buf), "Out of memory");
    void* exc = __jnative_make_exception_object(
        "vtable_java_lang_OutOfMemoryError", buf);
    if (exc == NULL) {
        exc = __jnative_make_exception_object("vtable_java_lang_Throwable", buf);
    }
    return exc;
}

__attribute__((noreturn))
void __jnative_throw_out_of_memory_error_ctx(const char* caller) {
    void* exc = __jnative_make_out_of_memory_error(caller);
    if (exc == NULL) {
        const char* msg = "jnative: fatal: cannot construct OutOfMemoryError "
                          "and no Throwable vtable\n";
        (void)!write(2, msg, strlen(msg));
        _exit(1);
    }
    current_exception = exc;
    CatchContext* ctx = current_catch_ctx();
    if (ctx) { mark_abandoned_clinits(ctx); jn_catch_longjmp(ctx->jmp_buf_ptr); }
    __jnative_log_unhandled_exception(exc, "java.lang.OutOfMemoryError",
                                      caller, NULL);
}

__attribute__((noreturn))
void __jnative_throw_out_of_memory_error(void) {
    __jnative_throw_out_of_memory_error_ctx(NULL);
}

__attribute__((noreturn))
void __jnative_throw_bad_vtable(void* method_name, void* obj) {
    char line[4096];
    int  n;
    n = snprintf(line, sizeof(line),
        "\n=== JNative bad vtable ===\nMethod  : %s\nReceiver: %p\n",
        method_name ? (const char*)method_name : "<null>", obj);
    if (n > 0) (void)!write(2, line, (size_t)n);
    if (obj != NULL) {
        void* first_word = jn_obj_class(obj);
        n = snprintf(line, sizeof(line),
                     "First word (vtable): %p\n", first_word);
        if (n > 0) (void)!write(2, line, (size_t)n);
    }
    n = snprintf(line, sizeof(line), "\nCall tree (from throw point):\n");
    if (n > 0) (void)!write(2, line, (size_t)n);
    __jnative_unwind_with_backtrace(0);
    fflush(stderr);
    signal(SIGABRT, SIG_DFL);
    abort();
}

/* ========================================================================
 *  Dispatch-receiver validation / unresolved slot
 * ====================================================================== */

#define JNATIVE_MIRROR_SET_BUCKETS 8192u
#define JNATIVE_MIRROR_SET_MASK    (JNATIVE_MIRROR_SET_BUCKETS - 1u)

typedef struct JNativeMirrorSetEntry {
    const void* ptr;
    struct JNativeMirrorSetEntry* next;
} JNativeMirrorSetEntry;

static JNativeMirrorSetEntry* jnative_mirror_set[JNATIVE_MIRROR_SET_BUCKETS];
static jn_once_t         jnative_mirror_set_once = JN_ONCE_INIT;

static uintptr_t jnative_hash_pointer(const void* p) {
    uintptr_t h = (uintptr_t)p;
    h ^= h >> 33; h *= 0xff51afd7ed558ccdULL;
    h ^= h >> 33; h *= 0xc4ceb9fe1a85ec53ULL;
    h ^= h >> 33;
    return h;
}

static void jnative_build_mirror_set(void) {
    ReflectionClass** pp = reflect_all_classes;
    while (*pp != NULL) {
        const void* ptr = (const void*)*pp;
        size_t bucket =
            (size_t)(jnative_hash_pointer(ptr) & JNATIVE_MIRROR_SET_MASK);
        JNativeMirrorSetEntry* e =
            (JNativeMirrorSetEntry*)malloc(sizeof(*e));
        if (e != NULL) {
            e->ptr  = ptr;
            e->next = jnative_mirror_set[bucket];
            jnative_mirror_set[bucket] = e;
        }
        pp++;
    }
}

int __jnative_is_class_mirror(const void* ptr) {
    if (ptr == NULL) return 0;
    // The generated mirror registry is immutable. Cache both outcomes
    // without dereferencing arbitrary pointers supplied by native callers.
    static __thread const void* keys[256];
    static __thread uint8_t values[256];
    size_t i = (((uintptr_t)ptr >> 4) ^ ((uintptr_t)ptr >> 12)) & 255;
    if (keys[i] == ptr) return values[i];
    jn_once(&jnative_mirror_set_once, jnative_build_mirror_set);
    size_t bucket =
        (size_t)(jnative_hash_pointer(ptr) & JNATIVE_MIRROR_SET_MASK);
    for (JNativeMirrorSetEntry* e = jnative_mirror_set[bucket]; e; e = e->next) {
        if (e->ptr == ptr) {
            values[i] = 1;
            keys[i] = ptr;
            return 1;
        }
    }
    values[i] = 0;
    keys[i] = ptr;
    return 0;
}

static JNativeVTable* jnative_cached_object_vtable = NULL;
static jn_once_t jnative_object_vtable_once  = JN_ONCE_INIT;

static void jnative_init_object_vtable(void) {
    jnative_cached_object_vtable =
        (JNativeVTable*)__jnative_own_class_vtable("java/lang/Object");
}

JNativeVTable* __jnative_resolve_dispatch_vtable(void* obj) {
    if (obj == NULL) { __jnative_throw_null_pointer_exception(); }
    void* first = jn_obj_class(obj);
    if (first == NULL) __jnative_throw_bad_vtable("virtual dispatch", obj);
    if (__jnative_is_class_mirror(first)) {
        jn_once(&jnative_object_vtable_once, jnative_init_object_vtable);
        if (jnative_cached_object_vtable == NULL) {
            __jnative_throw_bad_vtable(
                "virtual dispatch on array receiver "
                "(java/lang/Object has no registered vtable)", obj);
        }
        return jnative_cached_object_vtable;
    }
    return (JNativeVTable*)first;
}

__attribute__((noreturn))
void __jnative_throw_bad_dispatch(void* obj, int32_t slot,
                                  const char* caller) {
    char line[1024];
    int n = snprintf(line, sizeof(line),
        "\n=== JNative corrupted dispatch ===\n"
        "Caller : %s\nReceiver: %p\nSlot   : %d\n",
        caller != NULL ? caller : "<unknown>", obj, slot);
    if (n > 0) (void)!write(2, line, (size_t)n);
    if (obj != NULL) {
        void* first = jn_obj_class(obj);
        const char* kind;
        if (first == NULL) kind = "NULL (obj[0] was never written)";
        else if (__jnative_is_class_mirror(first)) kind = "registered class mirror";
        else kind = "not a registered class mirror";
        n = snprintf(line, sizeof(line),
                     "obj[0] : %p  (%s)\n", first, kind);
        if (n > 0) (void)!write(2, line, (size_t)n);
    }
    n = snprintf(line, sizeof(line),
                 "\nCall tree (from dispatch point):\n");
    if (n > 0) (void)!write(2, line, (size_t)n);
    __jnative_unwind_with_backtrace(0);
    fflush(stderr);
    signal(SIGABRT, SIG_DFL);
    abort();
}

__attribute__((noreturn))
void __jnative_unresolved_slot(const char* what) {
    char line[1024];
    int n = snprintf(line, sizeof(line),
        "\n=== JNative unresolved vtable/itable slot ===\n%s\n",
        what != NULL ? what : "<unknown slot>");
    if (n > 0) (void)!write(2, line, (size_t)n);
    n = snprintf(line, sizeof(line), "\nCall tree (from throw point):\n");
    if (n > 0) (void)!write(2, line, (size_t)n);
    __jnative_unwind_with_backtrace(0);
    fflush(stderr);
    signal(SIGABRT, SIG_DFL);
    abort();
}

/* ========================================================================
 *  String / array / reflection helpers
 * ====================================================================== */

void* __jnative_rc_new_array(void* mirror, int32_t length, int32_t elem_size, void** hold, int32_t cyclic) {
    if (length < 0) {
        __jnative_throw_exception(__jnative_make_exception_object(
            "vtable_java_lang_NegativeArraySizeException", "negative array size"));
    }
    void* array = jnative_array_alloc_raw((ReflectionClass*)mirror, length, elem_size, 1);
    if (array == NULL) __jnative_throw_out_of_memory_error_ctx("ARC array");
    jn_rc_array_add(array, JN_RC_ZCT | (cyclic ? JN_RC_CYCLIC : 0));
    *hold = array;
    jn_zct_append(array);
    __jnative_native_born(array);
    return array;
}

static void jn_init_frame_array(void* array, void* mirror, int32_t length, int32_t size) {
    memset(array, 0, JAVA_ARR_HDR + (size_t)length * size);
    jn_obj_set_class(array, mirror);
    *(int32_t*)((char*)array + JAVA_ARR_LENGTH_OFFSET) = length;
    *(int32_t*)((char*)array + JAVA_ARR_ELEM_SIZE_OFFSET) = size;
    jn_rc_array_add(array, JN_RC_STACK);
}

static void* jn_frame_large_array(void* mirror, int32_t length, int32_t size) {
    void* array = jnative_array_alloc_raw((ReflectionClass*)mirror, length, size, 1);
    if (!array) __jnative_throw_out_of_memory_error_ctx("frame array");
    jn_rc_array_add(array, JN_RC_STACK);
    return array;
}

void* __jnative_frame_array(void* mirror, int32_t length, int32_t size) {
    if (length < 0) __jnative_throw_exception(__jnative_make_exception_object(
        "vtable_java_lang_NegativeArraySizeException", "negative array size"));
    JnStackDrop* drop = __jnative_stack_alloc(sizeof(*drop));
    size_t bytes = JAVA_ARR_HDR + (size_t)length * size;
    void* array;
    if (bytes <= 4096) {
        array = __jnative_stack_alloc(bytes);
        jn_init_frame_array(array, mirror, length, size);
    } else {
        // Bound arena retention for variable-length buffers. The frame still owns the storage.
        array = jn_frame_large_array(mirror, length, size);
    }
    __jnative_rc_stack_push(array, drop);
    return array;
}

void* __jnative_list_array(void* mirror, int32_t length, int32_t size, void** hold,
                           int32_t cyclic, void* receiver) {
    if (length > 0 && size == sizeof(jn_ref_t)) {
        for (JnFrameList* list = jn_frame_lists; list; list = list->previous) {
            if (list->drop.object != receiver) continue;
            if (list->buffer) break;
            if (length <= JN_LIST_INLINE_LENGTH) {
                jn_init_frame_array(list->storage, mirror, length, size);
                list->buffer = list->storage;
            } else {
                list->buffer = jn_frame_large_array(mirror, length, size);
            }
            *hold = list->buffer;
            return list->buffer;
        }
    }
    return __jnative_rc_new_array(mirror, length, size, hold, cyclic);
}

void* __jnative_create_string_array(int argc, char** argv) {
    void* array = jnative_array_alloc("[Ljava/lang/String;",
                                      argc, JNATIVE_ELEM_SIZE_REFERENCE);
    if (!array) return NULL;
    for (int i = 0; i < argc; i++) {
        int len = (int)strlen(argv[i]);
        void* str = __jnative_make_string_obj(argv[i], len);
        __jnative_rc_inc(str);
        jn_arr_put(array, i, str);
    }
    return array;
}

static void* create_multi_array_rec(const char* desc, int last_dim,
                                    int* sizes, int current_dim,
                                    int elem_size) {
    int is_last = (current_dim == last_dim);
    int length = sizes[current_dim];
    int slot_size = is_last ? elem_size : JNATIVE_ELEM_SIZE_REFERENCE;
    for (int i = 0; i <= current_dim; i++) {
        if (desc[i] != '[') return NULL;
    }
    const char* sub_desc = desc + current_dim;
    void* array = jnative_array_alloc(sub_desc, length, slot_size);
    if (array == NULL) return NULL;
    if (!is_last) {
        for (int i = 0; i < length; i++) {
            void* sub = create_multi_array_rec(desc, last_dim, sizes,
                                               current_dim + 1, elem_size);
            __jnative_rc_inc(sub);
            jn_arr_put(array, i, sub);
        }
    }
    return array;
}

void* __jnative_new_multi_array(const char* desc, int dims,
                                int* sizes, int elem_size) {
    if (dims <= 0 || sizes == NULL) return NULL;
    int last_dim = dims - 1;
    return create_multi_array_rec(desc, last_dim, sizes, 0, elem_size);
}

void* __jnative_invoke_method(ReflectionMethod* method, void* obj,
                              void** args) {
    if (method == NULL || method->adaptor == NULL) return NULL;
    typedef void* (*adaptor_t)(void*, void**);
    adaptor_t adaptor = (adaptor_t)method->adaptor;
    return adaptor(obj, args);
}

void* __jnative_new_instance(ReflectionConstructor* ctor, void** args) {
    if (ctor == NULL || ctor->adaptor == NULL) return NULL;
    typedef void* (*adaptor_t)(void**);
    adaptor_t adaptor = (adaptor_t)ctor->adaptor;
    return adaptor(args);
}

extern JNativeVTable vtable_java_lang_String;

static int32_t jn_utf8_decode(const uint8_t* in, int32_t n, uint16_t* out) {
    int32_t r = 0, w = 0;
    while (r < n) {
        uint32_t b = in[r];
        uint32_t cp;
        int32_t need;
        uint32_t min;
        if (b < 0x80) { out[w++] = (uint16_t)b; r++; continue; }
        else if ((b & 0xE0) == 0xC0) { cp = b & 0x1F; need = 1; min = 0x80; }
        else if ((b & 0xF0) == 0xE0) { cp = b & 0x0F; need = 2; min = 0x800; }
        else if ((b & 0xF8) == 0xF0) { cp = b & 0x07; need = 3; min = 0x10000; }
        else { out[w++] = 0xFFFD; r++; continue; }
        int32_t k = 1;
        while (k <= need && r + k < n && (in[r + k] & 0xC0) == 0x80) {
            cp = (cp << 6) | (in[r + k] & 0x3F);
            k++;
        }
        if (k <= need || cp < min || cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF)) {
            out[w++] = 0xFFFD;
            r += k;
            continue;
        }
        r += k;
        if (cp >= 0x10000) {
            cp -= 0x10000;
            out[w++] = (uint16_t)(0xD800 | (cp >> 10));
            out[w++] = (uint16_t)(0xDC00 | (cp & 0x3FF));
        } else {
            out[w++] = (uint16_t)cp;
        }
    }
    return w;
}

static void* jn_make_string(const char* bytes, int32_t len, uint16_t* units, int32_t nunits);

void* __jnative_make_string_from_value(void* value, uint8_t coder) {
    static ReflectionClass* string_cls;
    ReflectionClass* scls = __atomic_load_n(&string_cls, __ATOMIC_ACQUIRE);
    if (scls == NULL) {
        scls = jnative_class_by_name("java/lang/String");
        __atomic_store_n(&string_cls, scls, __ATOMIC_RELEASE);
    }
    size_t ssize = scls != NULL && scls->object_size > 0 ? (size_t)scls->object_size : JN_STRING_FALLBACK_SIZE;
    void* s = __jnative_obj_alloc(ssize);
    if (s == NULL)
        __jnative_throw_out_of_memory_error_ctx("__jnative_make_string_obj");
    jn_obj_set_class(s, &vtable_java_lang_String);
    __jnative_rc_inc(value);
    JN_SET_FIELD_REF(s, JN_OFF(String_value), value);
    *(uint8_t*)((char*)s + JN_OFF(String_coder)) = coder;
    return s;
}

void* __jnative_make_string_obj(const char* bytes, int32_t len) {
    if (len < 0) len = 0;
    if (bytes == NULL) len = 0;
    for (int32_t i = 0; i < len; i++) {
        if ((uint8_t)bytes[i] & 0x80) {
            uint16_t* units = (uint16_t*)malloc((size_t)len * sizeof(uint16_t));
            if (units == NULL)
                __jnative_throw_out_of_memory_error_ctx("__jnative_make_string_obj");
            int32_t nunits = jn_utf8_decode((const uint8_t*)bytes, len, units);
            void* s = jn_make_string(NULL, 0, units, nunits);
            __jnative_native_born(s);
            return s;
        }
    }
    void* s = jn_make_string(bytes, len, NULL, 0);
    __jnative_native_born(s);
    return s;
}

void* __jnative_make_string_mutf8(const uint8_t* bytes, int32_t len) {
    if (bytes == NULL || len <= 0) return jn_make_string(NULL, 0, NULL, 0);
    uint16_t* units = (uint16_t*)malloc((size_t)len * sizeof(uint16_t));
    if (units == NULL)
        __jnative_throw_out_of_memory_error_ctx("__jnative_make_string_mutf8");
    int32_t n = 0;
    for (int32_t i = 0; i < len; ) {
        uint8_t c = bytes[i];
        if (c < 0x80) {
            units[n++] = c;
            i++;
        } else if ((c & 0xE0) == 0xC0 && i + 1 < len) {
            units[n++] = (uint16_t)(((c & 0x1F) << 6) | (bytes[i + 1] & 0x3F));
            i += 2;
        } else if ((c & 0xF0) == 0xE0 && i + 2 < len) {
            units[n++] = (uint16_t)(((c & 0x0F) << 12) | ((bytes[i + 1] & 0x3F) << 6) | (bytes[i + 2] & 0x3F));
            i += 3;
        } else {
            units[n++] = 0xFFFD;
            i++;
        }
    }
    return jn_make_string(NULL, 0, units, n);
}

static void* jn_make_string(const char* bytes, int32_t len, uint16_t* units, int32_t nunits) {
    uint8_t coder = 0;
    int32_t blen = len;
    if (units != NULL) {
        for (int32_t j = 0; j < nunits; j++) {
            if (units[j] > 0xFF) { coder = 1; break; }
        }
        blen = nunits << coder;
    }
    ReflectionClass* ba_cls = jnative_get_byte_array_class();
    void* value = jnative_array_alloc_ex(ba_cls, blen + 1, JNATIVE_ELEM_SIZE_BYTE, 1);
    if (value == NULL) {
        free(units);
        __jnative_throw_out_of_memory_error_ctx("jn_make_string");
    }
    jn_rc_array_add(value, 0);
    *(int32_t*)((char*)value + JAVA_ARR_LENGTH_OFFSET) = blen;
    uint8_t* payload = (uint8_t*)value + JAVA_ARR_HDR;
    if (units == NULL) {
        if (len > 0) memcpy(payload, bytes, (size_t)len);
    } else if (coder == 0) {
        for (int32_t j = 0; j < nunits; j++) payload[j] = (uint8_t)units[j];
    } else {
        for (int32_t j = 0; j < nunits; j++) {
            payload[j * 2]     = (uint8_t)(units[j] & 0xFF);
            payload[j * 2 + 1] = (uint8_t)(units[j] >> 8);
        }
    }
    free(units);
    payload[blen] = 0;

    return __jnative_make_string_from_value(value, coder);
}

#define JN_UTF8_RING 8

typedef struct { char* buf[JN_UTF8_RING]; size_t cap[JN_UTF8_RING]; int next; } JnUtf8Ring;

static jn_tls_key_t jn_utf8_ring_key;
static jn_once_t jn_utf8_ring_once = JN_ONCE_INIT;

static void jn_utf8_ring_destroy(void* p) {
    if (p == NULL) return;
    JnUtf8Ring* r = (JnUtf8Ring*)p;
    for (int i = 0; i < JN_UTF8_RING; i++) free(r->buf[i]);
    free(r);
}

static void jn_utf8_ring_init(void) {
    jn_tls_key_create(&jn_utf8_ring_key, jn_utf8_ring_destroy);
}

static int32_t jn_string_to_utf8(const uint8_t* src, int32_t blen, uint8_t coder, char* out) {
    int32_t w = 0;
    if (coder == 0) {
        for (int32_t i = 0; i < blen; i++) {
            uint8_t c = src[i];
            if (c < 0x80) {
                out[w++] = (char)c;
            } else {
                out[w++] = (char)(0xC0 | (c >> 6));
                out[w++] = (char)(0x80 | (c & 0x3F));
            }
        }
        return w;
    }
    int32_t n = blen / 2;
    for (int32_t i = 0; i < n; i++) {
        uint32_t c = (uint32_t)src[i * 2] | ((uint32_t)src[i * 2 + 1] << 8);
        if (c >= 0xD800 && c <= 0xDBFF && i + 1 < n) {
            uint32_t d = (uint32_t)src[i * 2 + 2] | ((uint32_t)src[i * 2 + 3] << 8);
            if (d >= 0xDC00 && d <= 0xDFFF) {
                uint32_t cp = 0x10000 + ((c - 0xD800) << 10) + (d - 0xDC00);
                out[w++] = (char)(0xF0 | (cp >> 18));
                out[w++] = (char)(0x80 | ((cp >> 12) & 0x3F));
                out[w++] = (char)(0x80 | ((cp >> 6) & 0x3F));
                out[w++] = (char)(0x80 | (cp & 0x3F));
                i++;
                continue;
            }
        }
        if (c >= 0xD800 && c <= 0xDFFF) {
            out[w++] = '?';
        } else if (c < 0x80) {
            out[w++] = (char)c;
        } else if (c < 0x800) {
            out[w++] = (char)(0xC0 | (c >> 6));
            out[w++] = (char)(0x80 | (c & 0x3F));
        } else {
            out[w++] = (char)(0xE0 | (c >> 12));
            out[w++] = (char)(0x80 | ((c >> 6) & 0x3F));
            out[w++] = (char)(0x80 | (c & 0x3F));
        }
    }
    return w;
}

const char* __jnative_read_string_bytes(void* s, int32_t* out_len) {
    if (out_len) *out_len = 0;
    if (s == NULL) return "";
    void* value = JN_FIELD_REF(s, JN_OFF(String_value));
    if (value == NULL) return "";
    int32_t blen = *(int32_t*)((char*)value + JAVA_ARR_LENGTH_OFFSET);
    if (blen < 0) blen = 0;
    uint8_t coder = *(uint8_t*)((char*)s + JN_OFF(String_coder));
    const uint8_t* src = (const uint8_t*)value + JAVA_ARR_HDR;
    int ascii = (coder == 0);
    for (int32_t i = 0; ascii && i < blen; i++) {
        if (src[i] & 0x80) ascii = 0;
    }
    if (ascii && out_len != NULL) {
        *out_len = blen;
        return (const char*)src;
    }
    jn_once(&jn_utf8_ring_once, jn_utf8_ring_init);
    JnUtf8Ring* ring = (JnUtf8Ring*)jn_tls_get(jn_utf8_ring_key);
    if (ring == NULL) {
        ring = (JnUtf8Ring*)calloc(1, sizeof(JnUtf8Ring));
        if (ring == NULL) return "";
        jn_tls_set(jn_utf8_ring_key, ring);
    }
    int slot = ring->next;
    ring->next = (slot + 1) % JN_UTF8_RING;
    size_t need = (size_t)blen * 2 + 1;
    if (ring->cap[slot] < need) {
        char* nb = (char*)realloc(ring->buf[slot], need);
        if (nb == NULL) return "";
        ring->buf[slot] = nb;
        ring->cap[slot] = need;
    }
    int32_t n = jn_string_to_utf8(src, blen, coder, ring->buf[slot]);
    ring->buf[slot][n] = '\0';
    if (out_len) *out_len = n;
    return ring->buf[slot];
}

int32_t __jnative_read_string_into(void* s, char* out, int32_t out_cap) {
    if (out == NULL || out_cap <= 0) return -1;
    out[0] = '\0';
    if (s == NULL) return -1;
    int32_t len = 0;
    const char* src = __jnative_read_string_bytes(s, &len);
    if (len >= out_cap) return -1;
    if (len > 0) memcpy(out, src, (size_t)len);
    out[len] = '\0';
    return len;
}

static jn_tls_key_t tls_cstr_key;
static jn_once_t tls_cstr_key_once = JN_ONCE_INIT;

typedef struct { char* buf; size_t cap; } TlsCstrBuf;

static void tls_cstr_destroy(void* p) {
    if (p != NULL) {
        TlsCstrBuf* t = (TlsCstrBuf*)p;
        free(t->buf);
        free(t);
    }
}

static void tls_cstr_key_init(void) {
    jn_tls_key_create(&tls_cstr_key, tls_cstr_destroy);
}

const char* __jnative_read_string_cstr(void* s, int32_t* out_len) {
    if (out_len != NULL) *out_len = 0;
    if (s == NULL) return "";
    int32_t len = 0;
    const char* src = __jnative_read_string_bytes(s, &len);
    jn_once(&tls_cstr_key_once, tls_cstr_key_init);
    TlsCstrBuf* tls = (TlsCstrBuf*)jn_tls_get(tls_cstr_key);
    if (tls == NULL) {
        tls = (TlsCstrBuf*)calloc(1, sizeof(TlsCstrBuf));
        if (tls == NULL) return NULL;
        jn_tls_set(tls_cstr_key, tls);
    }
    size_t need = (size_t)len + 1;
    if (tls->cap < need) {
        size_t new_cap = tls->cap ? tls->cap : 256;
        while (new_cap < need) new_cap <<= 1;
        char* nb = (char*)realloc(tls->buf, new_cap);
        if (nb == NULL) return NULL;
        tls->buf = nb;
        tls->cap = new_cap;
    }
    if (len > 0) memcpy(tls->buf, src, (size_t)len);
    tls->buf[len] = '\0';
    if (out_len != NULL) *out_len = len;
    return tls->buf;
}

static int32_t __jnative_string_eq(void* a, void* b) {
    int32_t la = 0, lb = 0;
    const char* ba = __jnative_read_string_bytes(a, &la);
    const char* bb = __jnative_read_string_bytes(b, &lb);
    return la == lb && memcmp(ba, bb, (size_t)la) == 0;
}

typedef struct JNativeInternEntry {
    void* str;
    struct JNativeInternEntry* next;
} JNativeInternEntry;

#define JNATIVE_INTERN_BUCKETS 65536
static JNativeInternEntry* __jnative_intern_table[JNATIVE_INTERN_BUCKETS];
static jn_mutex_t __jnative_intern_lock = JN_MUTEX_INITIALIZER;

static uint32_t __jnative_string_hash(void* s) {
    int32_t len = 0;
    const char* bytes = __jnative_read_string_bytes(s, &len);
    uint32_t h = 2166136261u;
    for (int32_t i = 0; i < len; i++) {
        h ^= (uint8_t)bytes[i];
        h *= 16777619u;
    }
    return h;
}

void* __jnative_concat_strings(int count, ...) {
    va_list args;
    va_start(args, count);
    size_t total = 0;
    for (int i = 0; i < count; i++) {
        void* s = va_arg(args, void*);
        int32_t len = 0;
        __jnative_read_string_bytes(s, &len);
        total += (size_t)len;
    }
    va_end(args);
    char* buf = malloc(total + 1);
    if (buf == NULL)
        __jnative_throw_null_pointer_exception_ctx(NULL, NULL);
    size_t pos = 0;
    va_start(args, count);
    for (int i = 0; i < count; i++) {
        void* s = va_arg(args, void*);
        int32_t len = 0;
        const char* bytes = __jnative_read_string_bytes(s, &len);
        if (len > 0) memcpy(buf + pos, bytes, (size_t)len);
        pos += (size_t)len;
    }
    va_end(args);
    buf[pos] = '\0';
    void* result = __jnative_make_string_obj(buf, (int32_t)pos);
    free(buf);
    return result;
}

extern const int32_t __jnative_tostring_slot;

void* __jnative_value_to_string_int(int32_t v) {
    char buf[16];
    int n = snprintf(buf, sizeof(buf), "%d", v);
    return __jnative_make_string_obj(buf, n);
}
void* __jnative_value_to_string_long(int64_t v) {
    char buf[32];
    int n = snprintf(buf, sizeof(buf), "%lld", (long long)v);
    return __jnative_make_string_obj(buf, n);
}
void* __jnative_value_to_string_float(float v) {
    char buf[32];
    int n = snprintf(buf, sizeof(buf), "%g", (double)v);
    return __jnative_make_string_obj(buf, n);
}
void* __jnative_value_to_string_double(double v) {
    char buf[32];
    int n = snprintf(buf, sizeof(buf), "%g", v);
    return __jnative_make_string_obj(buf, n);
}
void* __jnative_value_to_string_boolean(int32_t v) {
    return v ? __jnative_make_string_obj("true", 4)
             : __jnative_make_string_obj("false", 5);
}
void* __jnative_value_to_string_char(int32_t v) {
    char c = (char)(v & 0xFF);
    return __jnative_make_string_obj(&c, 1);
}
void* __jnative_value_to_string_byte(int32_t v) {
    return __jnative_value_to_string_int((int8_t)v);
}
void* __jnative_value_to_string_short(int32_t v) {
    return __jnative_value_to_string_int((int16_t)v);
}
void* __jnative_value_to_string_object(void* obj) {
    if (obj == NULL) return __jnative_make_string_obj("null", 4);
    JNativeVTable* vt = (JNativeVTable*)jn_obj_class(obj);
    if (vt == NULL) return __jnative_make_string_obj("null", 4);
    int32_t slot = __jnative_tostring_slot;
    if (slot < 0) return __jnative_make_string_obj("null", 4);
    void* entry = vt->methods[slot];
    if (entry == NULL) return __jnative_make_string_obj("null", 4);
    void* (*toString)(void*) = (void* (*)(void*))entry;
    return toString(obj);
}

// LlvmGlobalEmitter sorts literals using String.compareTo. Search the immutable
// pool directly, touching only the selected entries and preserving surrogates.
static int jn_literal_compare(void* a, void* b) {
    if (a == b) return 0;
    void* av = JN_FIELD_REF(a, JN_OFF(String_value));
    void* bv = JN_FIELD_REF(b, JN_OFF(String_value));
    unsigned ac = *(uint8_t*)((char*)a + JN_OFF(String_coder)) != 0;
    unsigned bc = *(uint8_t*)((char*)b + JN_OFF(String_coder)) != 0;
    int32_t an = av ? jnative_array_length(av) >> ac : 0;
    int32_t bn = bv ? jnative_array_length(bv) >> bc : 0;
    const uint8_t* ap = av ? (const uint8_t*)av + JAVA_ARR_HDR : NULL;
    const uint8_t* bp = bv ? (const uint8_t*)bv + JAVA_ARR_HDR : NULL;
    for (int32_t i = 0; i < an && i < bn; i++) {
        int x = ac ? ap[2*i] | (ap[2*i+1] << 8) : ap[i];
        int y = bc ? bp[2*i] | (bp[2*i+1] << 8) : bp[i];
        if (x != y) return x - y;
    }
    return an - bn;
}

void* __jnative_string_intern(void* this_str) {
    if (this_str == NULL) return NULL;
    int32_t lo = 0, hi = __jnative_literal_pool_size;
    while (lo < hi) {
        int32_t mid = lo + (hi - lo) / 2;
        void* literal = __jnative_literal_pool[mid];
        int cmp = jn_literal_compare(this_str, literal);
        if (!cmp) return literal;
        if (cmp < 0) hi = mid;
        else lo = mid + 1;
    }
    uint32_t h = __jnative_string_hash(this_str);
    uint32_t bucket = h % JNATIVE_INTERN_BUCKETS;
    jn_mutex_lock(&__jnative_intern_lock);
    for (JNativeInternEntry* e = __jnative_intern_table[bucket]; e;
         e = e->next) {
        if (__jnative_string_eq(e->str, this_str)) {
            void* found = e->str;
            jn_mutex_unlock(&__jnative_intern_lock);
            return found;
        }
    }
    JNativeInternEntry* ne = malloc(sizeof(JNativeInternEntry));
    if (ne != NULL) {
        __jnative_rc_inc(this_str);
        ne->str = this_str;
        ne->next = __jnative_intern_table[bucket];
        __jnative_intern_table[bucket] = ne;
    }
    jn_mutex_unlock(&__jnative_intern_lock);
    return this_str;
}

extern const int32_t __jnative_runnable_iface_id;
extern const int32_t __jnative_run_method_slot;

void __jnative_invoke_runnable(void* runnable) {
    if (runnable == NULL) return;
    const int32_t iface_id = __jnative_runnable_iface_id;
    const int32_t slot     = __jnative_run_method_slot;
    if (iface_id < 0 || slot < 0) return;
    JNativeVTable* vt = (JNativeVTable*)jn_obj_class(runnable);
    if (vt == NULL) return;
    void** itable = __jnative_lookup_itable(vt->ifacemap, iface_id);
    if (itable == NULL) return;
    void* entry = itable[slot];
    if (entry == NULL) return;
    void (*run)(void*) = (void (*)(void*))entry;
    run(runnable);
}

void __jnative_debug_clinit(const char* name) {
    static int enabled = -1;
    if (enabled < 0) {
        enabled = (getenv("JNATIVE_TRACE_CLINIT") != NULL) ? 1 : 0;
    }
    if (!enabled) return;
    fprintf(stderr, "[clinit] %s\n", name);
    fflush(stderr);
}

extern const JNativeAnnotationClass jnative_annotation_classes[] JNATIVE_WEAK;
extern const int64_t jnative_annotation_classes_size JNATIVE_WEAK;

static const JNativeAnnotationClass** jn_annot_table;
static size_t jn_annot_mask;
static int32_t** jn_annot_cp_offsets;
static jn_once_t jn_annot_once = JN_ONCE_INIT;
static jn_mutex_t jn_annot_cp_lock = JN_MUTEX_INITIALIZER;

static size_t jn_annot_hash(const void* p) {
    uintptr_t v = (uintptr_t)p;
    v ^= v >> 17;
    v *= (uintptr_t)0x9E3779B97F4A7C15ull;
    return (size_t)(v ^ (v >> 29));
}

static void jn_annot_init(void) {
    if ((uintptr_t)&jnative_annotation_classes_size == 0) return;
    int64_t n = jnative_annotation_classes_size;
    if (n <= 0) return;
    size_t cap = 16;
    while (cap < (size_t)n * 2) cap <<= 1;
    const JNativeAnnotationClass** table =
        (const JNativeAnnotationClass**)calloc(cap, sizeof(*table));
    int32_t** offsets = (int32_t**)calloc((size_t)n, sizeof(int32_t*));
    if (table == NULL || offsets == NULL) { free(table); free(offsets); return; }
    for (int64_t i = 0; i < n; i++) {
        const JNativeAnnotationClass* e = &jnative_annotation_classes[i];
        if (e->cls == NULL) continue;
        size_t h = jn_annot_hash(e->cls) & (cap - 1);
        while (table[h] != NULL) h = (h + 1) & (cap - 1);
        table[h] = e;
    }
    jn_annot_cp_offsets = offsets;
    jn_annot_mask = cap - 1;
    jn_annot_table = table;
}

const JNativeAnnotationClass* jnative_annotation_class(const ReflectionClass* cls) {
    if (cls == NULL) return NULL;
    jn_once(&jn_annot_once, jn_annot_init);
    if (jn_annot_table == NULL) return NULL;
    size_t h = jn_annot_hash(cls) & jn_annot_mask;
    while (jn_annot_table[h] != NULL) {
        if (jn_annot_table[h]->cls == cls) return jn_annot_table[h];
        h = (h + 1) & jn_annot_mask;
    }
    return NULL;
}

const JNativeAnnotationMember* jnative_annotation_member(const ReflectionClass* cls,
                                                         const char* name, const char* descriptor) {
    const JNativeAnnotationClass* e = jnative_annotation_class(cls);
    if (e == NULL || name == NULL || descriptor == NULL) return NULL;
    for (int32_t i = 0; i < e->member_count; i++) {
        const JNativeAnnotationMember* m = &e->members[i];
        if (strcmp(m->name, name) == 0 && strcmp(m->descriptor, descriptor) == 0) return m;
    }
    return NULL;
}

static int32_t* jn_annot_build_offsets(const JNativeAnnotationClass* e) {
    int32_t* off = (int32_t*)calloc((size_t)(e->constant_pool_count > 0 ? e->constant_pool_count : 1),
                                    sizeof(int32_t));
    if (off == NULL) return NULL;
    const uint8_t* cp = e->constant_pool;
    int32_t pos = 0;
    for (int32_t i = 1; i < e->constant_pool_count && pos < e->constant_pool_len; i++) {
        off[i] = pos;
        uint8_t tag = cp[pos];
        switch (tag) {
            case 1:  pos += 3 + ((cp[pos + 1] << 8) | cp[pos + 2]); break;
            case 3: case 4: case 9: case 10: case 11: case 12: case 17: case 18: pos += 5; break;
            case 5: case 6: pos += 9; i++; if (i < e->constant_pool_count) off[i] = -1; break;
            case 7: case 8: case 16: case 19: case 20: pos += 3; break;
            case 15: pos += 4; break;
            default: free(off); return NULL;
        }
    }
    return off;
}

const uint8_t* jnative_constant_pool_entry(const ReflectionClass* cls, int32_t index, uint8_t* tag) {
    const JNativeAnnotationClass* e = jnative_annotation_class(cls);
    if (e == NULL || index <= 0 || index >= e->constant_pool_count) return NULL;
    size_t slot = (size_t)(e - jnative_annotation_classes);
    jn_mutex_lock(&jn_annot_cp_lock);
    int32_t* off = jn_annot_cp_offsets[slot];
    if (off == NULL) {
        off = jn_annot_build_offsets(e);
        jn_annot_cp_offsets[slot] = off;
    }
    jn_mutex_unlock(&jn_annot_cp_lock);
    if (off == NULL || off[index] < 0) return NULL;
    const uint8_t* p = e->constant_pool + off[index];
    if (tag != NULL) *tag = p[0];
    return p + 1;
}

void* jnative_annotation_bytes(const uint8_t* data, int32_t len) {
    if (data == NULL || len <= 0) return NULL;
    void* arr = jnative_byte_array(data, len);
    if (arr == NULL) __jnative_throw_out_of_memory_error_ctx("annotation bytes");
    return arr;
}

const JNativeResourceEntry* jnative_find_resource(const char* path,
                                                  int32_t len) {
    if (path == NULL || len <= 0) return NULL;
    int32_t n = jnative_builtin_resources_count;
    for (int32_t i = 0; i < n; i++) {
        const char* p = jnative_builtin_resources[i].path;
        if (p == NULL) continue;
        size_t pl = strlen(p);
        if ((int32_t)pl == len && memcmp(p, path, (size_t)len) == 0) {
            return &jnative_builtin_resources[i];
        }
    }
    return NULL;
}

void* __jnative_make_byte_array_input_stream(void* bytes) {
    if (bytes == NULL)
        __jnative_throw_null_pointer_exception_ctx(
            "__jnative_make_byte_array_input_stream", "bytes");
    ReflectionClass* cls =
        jnative_class_by_name("java/io/ByteArrayInputStream");
    if (cls == NULL) {
        fprintf(stderr, "jnative: fatal: java.io.ByteArrayInputStream is not "
                        "registered\n");
        _exit(1);
    }
    void* bais = jnative_alloc_object(cls);
    if (bais == NULL)
        __jnative_throw_out_of_memory_error_ctx("Class.getResourceAsStream");
    int32_t len = jnative_array_length(bytes);
    __jnative_rc_inc(bytes);
    JN_SET_FIELD_REF(bais, JN_OFF(ByteArrayInputStream_buf), bytes);
    *(int32_t*)((char*)bais + JN_OFF(ByteArrayInputStream_count)) = len;
    return bais;
}

/* ========================================================================
 *  Parallel <clinit> scheduling
 * ====================================================================== */

typedef struct {
    void**  fns;
    int32_t start;
    int32_t end;
} JNativeParallelChunk;

static void jnative_run_parallel_chunk(JNativeParallelChunk* c) {
    for (int32_t i = c->start; i < c->end; i++) {
        ((void (*)(void))c->fns[i])();
    }
}

static void* jnative_parallel_worker(void* arg) {
    __jnative_rc_thread_attach();
    jnative_run_parallel_chunk((JNativeParallelChunk*)arg);
    __jnative_rc_thread_exit();
    return NULL;
}

void __jnative_run_parallel(void** fns, int32_t count) {
    if (fns == NULL || count <= 0) return;
    if (count == 1) {
        ((void (*)(void))fns[0])();
        return;
    }
#if defined(_WIN32)
    int32_t max_threads = (int32_t)jn_cpu_count();
#else
    int32_t max_threads = (int32_t)sysconf(_SC_NPROCESSORS_ONLN);
#endif
    if (max_threads <= 0) max_threads = 4;
    if (max_threads > count) max_threads = count;
    if (max_threads <= 1) {
        for (int32_t i = 0; i < count; i++) ((void (*)(void))fns[i])();
        return;
    }
    int32_t chunk_size = (count + max_threads - 1) / max_threads;
    int32_t n_chunks   = (count + chunk_size - 1) / chunk_size;
    jn_thread_t* threads =
        (jn_thread_t*)malloc((size_t)n_chunks * sizeof(jn_thread_t));
    JNativeParallelChunk* chunks =
        (JNativeParallelChunk*)malloc((size_t)n_chunks *
                                      sizeof(JNativeParallelChunk));
    if (threads == NULL || chunks == NULL) {
        free(threads);
        free(chunks);
        for (int32_t i = 0; i < count; i++) ((void (*)(void))fns[i])();
        return;
    }
    for (int32_t c = 0; c < n_chunks; c++) {
        chunks[c].fns   = fns;
        chunks[c].start = c * chunk_size;
        chunks[c].end   = (c + 1) * chunk_size;
        if (chunks[c].end > count) chunks[c].end = count;
        if (jn_thread_create(&threads[c], NULL, jnative_parallel_worker,
                             &chunks[c]) != 0) {
            threads[c] = jn_thread_none();
            jnative_run_parallel_chunk(&chunks[c]);
        }
    }
    for (int32_t c = 0; c < n_chunks; c++) {
        if (jn_thread_is_valid(threads[c])) jn_thread_join(threads[c], NULL);
    }
    free(threads);
    free(chunks);
}

/* ========================================================================
 *  Virtual destructor dispatch
 * ====================================================================== */

typedef void (*jnative_destructor_fn)(void*);

typedef struct JNativeDestructCacheEntry {
    void*                       key;
    jnative_destructor_fn       fn;
    struct JNativeDestructCacheEntry* next;
} JNativeDestructCacheEntry;

#define JNATIVE_DESTRUCT_BUCKETS 1024u
#define JNATIVE_DESTRUCT_MASK    (JNATIVE_DESTRUCT_BUCKETS - 1u)

static JNativeDestructCacheEntry*
    jnative_destruct_cache[JNATIVE_DESTRUCT_BUCKETS];
static jn_mutex_t jnative_destruct_lock = JN_MUTEX_INITIALIZER;

static uintptr_t jnative_destruct_hash(const void* p) {
    uintptr_t h = (uintptr_t)p;
    h ^= h >> 33; h *= 0xff51afd7ed558ccdULL;
    h ^= h >> 33; h *= 0xc4ceb9fe1a85ec53ULL;
    h ^= h >> 33;
    return h;
}

static int jnative_build_array_destructor_symbol(const char* desc,
                                                 char* out,
                                                 size_t out_size) {
    if (desc == NULL || desc[0] != '[' || out_size == 0) return 0;
    size_t pos = 0;
    static const char PREFIX[] = "__destruct_array_";
    for (size_t i = 0; PREFIX[i] != '\0'; i++) {
        if (pos + 1 >= out_size) return 0;
        out[pos++] = PREFIX[i];
    }
    int depth = 0;
    const char* p = desc;
    while (*p == '[') { depth++; p++; }
    if (depth == 0 || *p == '\0') return 0;
    char raw[1024];
    size_t rl = 0;
    for (int i = 0; i < depth; i++) {
        if (rl + 6 >= sizeof(raw)) return 0;
        memcpy(raw + rl, "array[", 6);
        rl += 6;
    }
    if (*p == 'L') {
        const char* semi = strchr(p, ';');
        if (semi == NULL) return 0;
        size_t inner_len = (size_t)(semi - p - 1);
        if (inner_len + 6 + rl >= sizeof(raw)) return 0;
        memcpy(raw + rl, "ref(", 4);
        rl += 4;
        memcpy(raw + rl, p + 1, inner_len);
        rl += inner_len;
        raw[rl++] = ')';
    } else {
        const char* pname = NULL;
        switch (*p) {
            case 'Z': pname = "boolean"; break;
            case 'B': pname = "byte";    break;
            case 'S': pname = "short";   break;
            case 'C': pname = "char";    break;
            case 'I': pname = "int";     break;
            case 'J': pname = "long";    break;
            case 'F': pname = "float";   break;
            case 'D': pname = "double";  break;
            case 'V': pname = "void";    break;
            default: return 0;
        }
        size_t n = strlen(pname);
        if (rl + n + 1 >= sizeof(raw)) return 0;
        memcpy(raw + rl, pname, n);
        rl += n;
    }
    for (int i = 0; i < depth; i++) {
        if (rl + 1 >= sizeof(raw)) return 0;
        raw[rl++] = ']';
    }
    raw[rl] = '\0';
    for (size_t i = 0; i < rl; i++) {
        unsigned char c = (unsigned char)raw[i];
        char r;
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z')
            || (c >= '0' && c <= '9') || c == '_' || c == '.') {
            r = (char)c;
        } else {
            r = '_';
        }
        if (pos + 1 >= out_size) return 0;
        out[pos++] = r;
    }
    out[pos] = '\0';
    return 1;
}

static jnative_destructor_fn jnative_resolve_destructor(void* key) {
    char symbol[1024];
    if (__jnative_is_class_mirror(key)) {
        ReflectionClass* mirror = (ReflectionClass*)key;
        if (mirror->cname == NULL) return NULL;
        if (!jnative_build_array_destructor_symbol(mirror->cname,
                                                   symbol,
                                                   sizeof(symbol))) {
            return NULL;
        }
    } else {
        JNativeVTable* vt = (JNativeVTable*)key;
        if (vt->name == NULL) return NULL;
        static const char PREFIX[] = "__destruct_";
        size_t pos = 0;
        for (size_t i = 0; PREFIX[i] != '\0'; i++) {
            if (pos + 1 >= sizeof(symbol)) return NULL;
            symbol[pos++] = PREFIX[i];
        }
        for (const char* p = vt->name; *p != '\0'; p++) {
            if (pos + 1 >= sizeof(symbol)) return NULL;
            char c = *p;
            symbol[pos++] = (c == '/' || c == '.') ? '_' : c;
        }
        symbol[pos] = '\0';
    }
    return (jnative_destructor_fn)jn_dlsym_default(symbol);
}

static jnative_destructor_fn jnative_destructor_for(void* key) {
    if (key == NULL) return NULL;
    size_t bucket =
        (size_t)(jnative_destruct_hash(key) & JNATIVE_DESTRUCT_MASK);
    for (JNativeDestructCacheEntry* e = __atomic_load_n(&jnative_destruct_cache[bucket], __ATOMIC_ACQUIRE); e;
         e = e->next) {
        if (e->key == key) return e->fn;
    }
    jnative_destructor_fn fn = jnative_resolve_destructor(key);
    jn_mutex_lock(&jnative_destruct_lock);
    for (JNativeDestructCacheEntry* e = jnative_destruct_cache[bucket]; e;
         e = e->next) {
        if (e->key == key) {
            fn = e->fn;
            jn_mutex_unlock(&jnative_destruct_lock);
            return fn;
        }
    }
    JNativeDestructCacheEntry* ne =
        (JNativeDestructCacheEntry*)malloc(sizeof(*ne));
    if (ne != NULL) {
        ne->key  = key;
        ne->fn   = fn;
        ne->next = jnative_destruct_cache[bucket];
        __atomic_store_n(&jnative_destruct_cache[bucket], ne, __ATOMIC_RELEASE);
    }
    jn_mutex_unlock(&jnative_destruct_lock);
    return fn;
}

void __jnative_destruct_dispatch(void* obj) {
    if (obj == NULL) return;
    void* first_word = jn_obj_class(obj);
    if (first_word == NULL) return;
    jnative_destructor_fn fn = jnative_destructor_for(first_word);
    if (fn != NULL) fn(obj);
}

#define JN_STATS_SLOTS 16384

static void*    jn_stats_keys[JN_STATS_SLOTS];
static uint64_t jn_stats_counts[JN_STATS_SLOTS];
static uint64_t jn_stats_destroyed_total;

static void jn_stats_destroyed(void* p) {
    void* key = jn_obj_class(p);
    __atomic_add_fetch(&jn_stats_destroyed_total, 1, __ATOMIC_RELAXED);
    if (key == NULL) return;
    size_t i = (size_t)(jnative_mix((uintptr_t)key) & (JN_STATS_SLOTS - 1));
    for (size_t probe = 0; probe < JN_STATS_SLOTS; probe++, i = (i + 1) & (JN_STATS_SLOTS - 1)) {
        void* k = __atomic_load_n(&jn_stats_keys[i], __ATOMIC_ACQUIRE);
        if (k == NULL) {
            void* expected = NULL;
            if (!__atomic_compare_exchange_n(&jn_stats_keys[i], &expected, key, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
                k = expected;
            } else {
                k = key;
            }
        }
        if (k == key) {
            __atomic_add_fetch(&jn_stats_counts[i], 1, __ATOMIC_RELAXED);
            return;
        }
    }
}

static const char* jn_stats_key_name(void* key) {
    if (key == NULL) return "?";
    if (__jnative_is_class_mirror(key)) {
        ReflectionClass* m = (ReflectionClass*)key;
        return m->cname != NULL ? m->cname : "[?";
    }
    JNativeVTable* vt = (JNativeVTable*)key;
    return vt->name != NULL ? vt->name : "?";
}

typedef struct {
    const char* name;
    uint64_t    count;
} JnStatsEntry;

typedef struct {
    JnStatsEntry* items;
    size_t        cap;
} JnStatsHist;

static void jn_stats_hist_add(JnStatsHist* h, const char* name, uint64_t n) {
    size_t i = (size_t)(jnative_mix((uintptr_t)name) & (h->cap - 1));
    for (size_t probe = 0; probe < h->cap; probe++, i = (i + 1) & (h->cap - 1)) {
        if (h->items[i].name == NULL) {
            h->items[i].name = name;
            h->items[i].count = n;
            return;
        }
        if (h->items[i].name == name) {
            h->items[i].count += n;
            return;
        }
    }
}

static int jn_stats_cmp(const void* a, const void* b) {
    uint64_t x = ((const JnStatsEntry*)a)->count;
    uint64_t y = ((const JnStatsEntry*)b)->count;
    return x < y ? 1 : x > y ? -1 : 0;
}

static void jn_stats_print_top(const char* title, JnStatsHist* h, int top) {
    qsort(h->items, h->cap, sizeof(JnStatsEntry), jn_stats_cmp);
    fprintf(stderr, "RCSTATS   top %s:", title);
    for (int i = 0; i < top && (size_t)i < h->cap && h->items[i].name != NULL; i++) {
        fprintf(stderr, " %s=%llu", h->items[i].name, (unsigned long long)h->items[i].count);
    }
    fprintf(stderr, "%s\n", h->cap == 0 || h->items[0].name == NULL ? " none" : "");
}

#define JN_LIVE_KEYS (1u << 18)
#define JN_LIVE_HIST (1u << 15)

static void**       jn_live_keys;
static const char** jn_live_names;
static size_t       jn_live_keys_n;

typedef struct {
    const char* name;
    uint64_t    n;
    uint64_t    bytes;
} JnLiveEntry;

static void jn_live_key_add(void* key, const char* name) {
    if (key == NULL || jn_live_keys_n >= JN_LIVE_KEYS / 2) return;
    size_t i = (size_t)(jnative_mix((uintptr_t)key) & (JN_LIVE_KEYS - 1));
    while (jn_live_keys[i] != NULL) {
        if (jn_live_keys[i] == key) return;
        i = (i + 1) & (JN_LIVE_KEYS - 1);
    }
    jn_live_keys[i] = key;
    jn_live_names[i] = name != NULL ? name : "?";
    jn_live_keys_n++;
}

static const char* jn_live_key_name(void* key) {
    if (key == NULL || jn_live_keys == NULL) return NULL;
    size_t i = (size_t)(jnative_mix((uintptr_t)key) & (JN_LIVE_KEYS - 1));
    while (jn_live_keys[i] != NULL) {
        if (jn_live_keys[i] == key) return jn_live_names[i];
        i = (i + 1) & (JN_LIVE_KEYS - 1);
    }
    return NULL;
}

static int jn_live_keys_refresh(void) {
    if (jn_live_keys == NULL) {
        jn_live_keys = (void**)calloc(JN_LIVE_KEYS, sizeof(void*));
        jn_live_names = (const char**)calloc(JN_LIVE_KEYS, sizeof(const char*));
        if (jn_live_keys == NULL || jn_live_names == NULL) {
            free(jn_live_keys);
            free(jn_live_names);
            jn_live_keys = NULL;
            jn_live_names = NULL;
            return 0;
        }
        for (ReflectionClass** pp = reflect_all_classes; *pp != NULL; pp++) {
            ReflectionClass* m = *pp;
            jn_live_key_add(m, m->cname != NULL ? m->cname : "[?");
            if (m->vtable != NULL) {
                JNativeVTable* vt = (JNativeVTable*)m->vtable;
                jn_live_key_add(vt, vt->name != NULL ? vt->name : m->cname);
            }
        }
    }
    for (size_t i = 0; i < JN_STATS_SLOTS; i++) {
        void* k = __atomic_load_n(&jn_stats_keys[i], __ATOMIC_ACQUIRE);
        if (k != NULL) jn_live_key_add(k, jn_stats_key_name(k));
    }
    return 1;
}

static void jn_live_add(JnLiveEntry* h, uintptr_t obj, size_t room, size_t bytes) {
    const char* name = NULL;
    if (room >= JAVA_ARR_PREFIX + JAVA_ARR_HDR) {
        int32_t f = __atomic_load_n((int32_t*)(obj + JAVA_ARR_PREFIX + JAVA_ARR_ELEM_SIZE_OFFSET), __ATOMIC_RELAXED);
        if (f & JAVA_ARR_FLAG_PREFIXED) name = jn_live_key_name(jn_obj_class((void*)(obj + JAVA_ARR_PREFIX)));
    }
    if (name == NULL) name = jn_live_key_name(jn_obj_class((void*)obj));
    if (name == NULL) name = "?unknown";
    size_t i = (size_t)(jnative_mix((uintptr_t)name) & (JN_LIVE_HIST - 1));
    for (size_t probe = 0; probe < JN_LIVE_HIST; probe++, i = (i + 1) & (JN_LIVE_HIST - 1)) {
        if (h[i].name == NULL) h[i].name = name;
        if (h[i].name == name) {
            h[i].n++;
            h[i].bytes += bytes;
            return;
        }
    }
}

static int jn_live_cmp(const void* a, const void* b) {
    uint64_t x = ((const JnLiveEntry*)a)->bytes;
    uint64_t y = ((const JnLiveEntry*)b)->bytes;
    return x < y ? 1 : x > y ? -1 : 0;
}

static int jn_site_runtime_frame(const char* s) {
    return strncmp(s, "__jnative_", 10) == 0 || strncmp(s, "jn_", 3) == 0 || strncmp(s, "jnative_", 8) == 0;
}

static uint64_t* jn_site_rc[5];

static void jn_site_rc_add(uint32_t k, uintptr_t obj, size_t room) {
    if (room >= JAVA_ARR_PREFIX + JAVA_ARR_HDR) {
        int32_t f = __atomic_load_n((int32_t*)(obj + JAVA_ARR_PREFIX + JAVA_ARR_ELEM_SIZE_OFFSET), __ATOMIC_RELAXED);
        if (f & JAVA_ARR_FLAG_PREFIXED) obj += JAVA_ARR_PREFIX;
    }
    JnRcRef r;
    if (jn_live_key_name(jn_obj_class((void*)obj)) == NULL || !jn_rc_get((void*)obj, &r) || r.word == NULL) {
        jn_site_rc[3][k]++;
        return;
    }
    uint32_t w = __atomic_load_n(r.word, __ATOMIC_RELAXED);
    if (w & JN_RC_CYCLIC) jn_site_rc[4][k]++;
    if (w & (JN_RC_COUNT | JN_RC_IMMORTAL | JN_RC_STACK)) jn_site_rc[0][k]++;
    else if (w & JN_RC_ZCT) jn_site_rc[1][k]++;
    else jn_site_rc[2][k]++;
}

static void jn_site_report(uint64_t* n, uint64_t* bytes) {
    for (int r = 0; r < 40; r++) {
        size_t best = 0;
        for (size_t i = 1; i <= JN_SITE_CAP; i++) if (bytes[i] > bytes[best]) best = i;
        if (bytes[best] == 0) break;
        char line[4096];
        int w = snprintf(line, sizeof(line), "RCSTATS   site: %llu/%lluMB", (unsigned long long)n[best], (unsigned long long)(bytes[best] >> 20));
        if (best == 0) w += snprintf(line + w, sizeof(line) - (size_t)w, " <untracked>");
        if (jn_site_rc[0] != NULL) {
            w += snprintf(line + w, sizeof(line) - (size_t)w, " [rc>0=%llu zct=%llu zero=%llu norc=%llu cyc=%llu]",
                          (unsigned long long)jn_site_rc[0][best], (unsigned long long)jn_site_rc[1][best],
                          (unsigned long long)jn_site_rc[2][best], (unsigned long long)jn_site_rc[3][best],
                          (unsigned long long)jn_site_rc[4][best]);
        }
        int shown = 0;
        for (int d = 0; best > 0 && d < JN_SITE_DEPTH && shown < 4 && w < (int)sizeof(line) - 1200; d++) {
            uintptr_t pc = jn_sites[best - 1].pc[d];
            if (pc == 0) break;
            jn_dl_info dli;
            memset(&dli, 0, sizeof(dli));
            if (jn_dladdr((void*)pc, &dli) && dli.dli_sname) {
                if (!jn_site_runtime_frame(dli.dli_sname)) {
                    char dem[1024];
                    __jnative_demangle(dli.dli_sname, dem, sizeof(dem));
                    w += snprintf(line + w, sizeof(line) - (size_t)w, "%s %.1000s", shown ? " <" : "", dem);
                    shown++;
                }
            } else {
                w += snprintf(line + w, sizeof(line) - (size_t)w, "%s 0x%lx", shown ? " <" : "", (unsigned long)pc);
                shown++;
            }
            jn_dl_info_free(&dli);
        }
        fprintf(stderr, "%s\n", line);
        bytes[best] = 0;
    }
}

static void jn_live_report(void) {
    if (__atomic_load_n(&jn_obj_state, __ATOMIC_ACQUIRE) != 1 || !jn_live_keys_refresh()) return;
    JnLiveEntry* h = (JnLiveEntry*)calloc(JN_LIVE_HIST, sizeof(JnLiveEntry));
    if (h == NULL) return;
    uint64_t* site_n = jn_sites_on ? (uint64_t*)calloc(JN_SITE_CAP + 1, sizeof(uint64_t)) : NULL;
    uint64_t* site_b = site_n != NULL ? (uint64_t*)calloc(JN_SITE_CAP + 1, sizeof(uint64_t)) : NULL;
    for (int i = 0; i < 5; i++) jn_site_rc[i] = site_b != NULL ? (uint64_t*)calloc(JN_SITE_CAP + 1, sizeof(uint64_t)) : NULL;
    for (int i = 0; i < 5; i++) if (jn_site_rc[i] == NULL) {
        for (int j = 0; j < 5; j++) {
            free(jn_site_rc[j]);
            jn_site_rc[j] = NULL;
        }
        break;
    }
    uint64_t total = 0, cells = 0;
    uintptr_t bump = __atomic_load_n(&jn_heap_bump, __ATOMIC_ACQUIRE);
    for (uintptr_t chunk = jn_obj_lo; chunk + JN_HEAP_CHUNK <= bump; chunk += JN_HEAP_CHUNK) {
        uint8_t cls = __atomic_load_n(&jn_chunk_cls[(chunk - jn_obj_lo) / JN_HEAP_CHUNK], __ATOMIC_ACQUIRE);
        if (cls == 0 || cls == JN_CHUNK_ARENA || cls == JN_CHUNK_LARGE) continue;
        size_t sz = jn_obj_class_size((unsigned)cls - 1);
        for (uintptr_t cell = chunk; cell + sz <= chunk + JN_HEAP_CHUNK; cell += sz) {
            uint64_t tag = __atomic_load_n((uint64_t*)cell + 1, __ATOMIC_RELAXED);
            uint32_t klass = __atomic_load_n((uint32_t*)cell, __ATOMIC_RELAXED);
            if (tag == JN_OBJ_FREE_TAG || (klass == 0 && tag == 0)) continue;
            jn_live_add(h, cell, sz, sz);
            if (site_b != NULL) {
                uint32_t k = __atomic_load_n(&jn_site_of[(cell - jn_obj_lo) >> 4], __ATOMIC_ACQUIRE);
                site_n[k]++;
                site_b[k] += sz;
                if (jn_site_rc[0] != NULL) jn_site_rc_add(k, cell, sz);
            }
            total += sz;
            cells++;
        }
    }
    uintptr_t large_lo = __atomic_load_n(&jn_large_lo, __ATOMIC_ACQUIRE);
    for (uintptr_t base = large_lo; base + JN_HEAP_PAGE <= jn_obj_hi;) {
        uint64_t magic = __atomic_load_n((uint64_t*)base + 1, __ATOMIC_RELAXED);
        uint64_t pages = __atomic_load_n((uint64_t*)base, __ATOMIC_RELAXED);
        if (magic != JN_LARGE_MAGIC || pages == 0 || pages > (jn_obj_hi - base) / JN_HEAP_PAGE) {
            base += JN_HEAP_PAGE;
            continue;
        }
        size_t bytes = (size_t)(pages * JN_HEAP_PAGE);
        jn_live_add(h, base + JN_LARGE_HDR, bytes - JN_LARGE_HDR, bytes);
        if (site_b != NULL) {
            uint32_t k = __atomic_load_n(&jn_site_of[(base + JN_LARGE_HDR - jn_obj_lo) >> 4], __ATOMIC_ACQUIRE);
            site_n[k]++;
            site_b[k] += bytes;
            if (jn_site_rc[0] != NULL) jn_site_rc_add(k, base + JN_LARGE_HDR, bytes - JN_LARGE_HDR);
        }
        total += bytes;
        cells++;
        base += bytes;
    }
    qsort(h, JN_LIVE_HIST, sizeof(JnLiveEntry), jn_live_cmp);
    fprintf(stderr, "RCSTATS   live: objects=%llu bytes=%lluMB | top by bytes:",
            (unsigned long long)cells, (unsigned long long)(total >> 20));
    for (int i = 0; i < 20 && h[i].name != NULL; i++) {
        fprintf(stderr, " %s=%llu/%lluMB", h[i].name, (unsigned long long)h[i].n, (unsigned long long)(h[i].bytes >> 20));
    }
    fprintf(stderr, "\n");
    free(h);
    if (site_b != NULL) jn_site_report(site_n, site_b);
    free(site_n);
    free(site_b);
    for (int i = 0; i < 5; i++) {
        free(jn_site_rc[i]);
        jn_site_rc[i] = NULL;
    }
}

typedef struct {
    jn_ref_t root;
    jn_ref_t sample;
    uint64_t n;
} JnWhyEntry;

typedef struct {
    const char* root;
    const char* parent;
    uint32_t    flags;
    uint32_t    depth;
    uint64_t    n;
} JnWhyKind;

static int jn_why_kind_cmp(const void* a, const void* b) {
    uint64_t x = ((const JnWhyKind*)a)->n;
    uint64_t y = ((const JnWhyKind*)b)->n;
    return x < y ? 1 : x > y ? -1 : 0;
}

static void jn_why_kind_add(JnWhyKind* t, size_t cap, const char* root, const char* parent, uint32_t flags, uint32_t depth) {
    size_t k = (size_t)(jnative_mix((uintptr_t)root ^ ((uintptr_t)parent << 1) ^ flags) & (cap - 1));
    for (size_t probe = 0; probe < cap; probe++, k = (k + 1) & (cap - 1)) {
        if (t[k].n == 0) {
            t[k].root = root;
            t[k].parent = parent;
            t[k].flags = flags;
        }
        if (t[k].root == root && t[k].parent == parent && t[k].flags == flags) {
            t[k].n++;
            if (depth > t[k].depth) t[k].depth = depth;
            return;
        }
    }
}

static int jn_why_cmp(const void* a, const void* b) {
    uint64_t x = ((const JnWhyEntry*)a)->n;
    uint64_t y = ((const JnWhyEntry*)b)->n;
    return x < y ? 1 : x > y ? -1 : 0;
}

static jn_ref_t jn_why_root(jn_ref_t id, uint64_t nodes_end, uint32_t* depth) {
    uint32_t steps = 0;
    for (;;) {
        jn_ref_t p = __atomic_load_n(&JN_ARB_NODE(id)->parent, __ATOMIC_RELAXED);
        if (p == 0) break;
        if ((uint64_t)p >= nodes_end || ++steps >= (1u << 22)) return 0;
        id = p;
    }
    *depth = steps;
    return id;
}

static void jn_why_report(uint64_t nodes_end) {
    static const char* filter;
    static int init;
    if (!init) {
        filter = getenv("JN_RC_WHY");
        init = 1;
    }
    if (filter == NULL || *filter == 0) return;
    size_t cap = (size_t)1 << 16;
    JnWhyEntry* t = (JnWhyEntry*)calloc(cap, sizeof(JnWhyEntry));
    size_t kcap = (size_t)1 << 14;
    JnWhyKind* kinds = (JnWhyKind*)calloc(kcap, sizeof(JnWhyKind));
    if (t == NULL || kinds == NULL) {
        free(t);
        free(kinds);
        return;
    }
    uint64_t matched = 0, broken = 0, overflow = 0;
    for (uint64_t i = 1; i < nodes_end; i++) {
        JnArbNode* n = JN_ARB_NODE((jn_ref_t)i);
        void* obj = JN_ARB_OBJ(__atomic_load_n(&n->obj, __ATOMIC_RELAXED));
        uint8_t state = __atomic_load_n(&n->state, __ATOMIC_RELAXED);
        if (obj == NULL || (state & (JN_ARB_GONE | JN_ARB_DEAD))) continue;
        if (strstr(jn_arb_cls(obj), filter) == NULL) continue;
        matched++;
        uint32_t depth = 0;
        jn_ref_t root = jn_why_root((jn_ref_t)i, nodes_end, &depth);
        if (root == 0) {
            broken++;
            continue;
        }
        JnArbNode* rn = JN_ARB_NODE(root);
        jn_ref_t pid = __atomic_load_n(&n->parent, __ATOMIC_RELAXED);
        const char* pcls = pid != 0 ? jn_arb_cls(JN_ARB_OBJ(__atomic_load_n(&JN_ARB_NODE(pid)->obj, __ATOMIC_RELAXED))) : "-";
        uint8_t rstate = __atomic_load_n(&rn->state, __ATOMIC_RELAXED);
        uint32_t flags = (jn_arb_rc(n) == 0 ? 1u : 0u) | (jn_arb_rc(rn) == 0 ? 2u : 0u)
                       | ((rstate & JN_ARB_SLOW) ? 4u : 0u) | ((rstate & JN_ARB_DEAD) ? 8u : 0u);
        jn_why_kind_add(kinds, kcap, jn_arb_cls(JN_ARB_OBJ(__atomic_load_n(&rn->obj, __ATOMIC_RELAXED))), pcls, flags, depth);
        size_t k = (size_t)(jnative_mix((uintptr_t)root) & (cap - 1));
        size_t probe = 0;
        for (; probe < cap; probe++, k = (k + 1) & (cap - 1)) {
            if (t[k].root == 0) {
                t[k].root = root;
                t[k].sample = (jn_ref_t)i;
            }
            if (t[k].root == root) {
                t[k].n++;
                break;
            }
        }
        if (probe == cap) overflow++;
    }
    qsort(t, cap, sizeof(JnWhyEntry), jn_why_cmp);
    fprintf(stderr, "RCSTATS   why %s: matched=%llu broken=%llu overflow=%llu\n", filter,
            (unsigned long long)matched, (unsigned long long)broken, (unsigned long long)overflow);
    for (int r = 0; r < 8 && t[r].n != 0; r++) {
        JnArbNode* root = JN_ARB_NODE(t[r].root);
        void* robj = JN_ARB_OBJ(__atomic_load_n(&root->obj, __ATOMIC_RELAXED));
        fprintf(stderr, "RCSTATS     root %p %s rc=%u held=%llu path:", robj, jn_arb_cls(robj), jn_arb_rc(root),
                (unsigned long long)t[r].n);
        jn_ref_t chain[16];
        int c = 0;
        uint32_t hops = 0;
        for (jn_ref_t id = t[r].sample; id != 0 && (uint64_t)id < nodes_end && hops < (1u << 22); hops++) {
            if (c < 16) chain[c++] = id;
            else {
                memmove(chain + 8, chain + 9, 7 * sizeof(jn_ref_t));
                chain[15] = id;
            }
            id = __atomic_load_n(&JN_ARB_NODE(id)->parent, __ATOMIC_RELAXED);
        }
        for (int i = 0; i < c; i++) {
            if (i == 8 && hops > 16) fprintf(stderr, " ..(%u)..", hops - 16);
            fprintf(stderr, " %s", jn_arb_cls(JN_ARB_OBJ(__atomic_load_n(&JN_ARB_NODE(chain[i])->obj, __ATOMIC_RELAXED))));
        }
        fprintf(stderr, "\n");
    }
    free(t);
    qsort(kinds, kcap, sizeof(JnWhyKind), jn_why_kind_cmp);
    for (int r = 0; r < 16 && kinds[r].n != 0; r++) {
        fprintf(stderr, "RCSTATS     kind n=%llu root=%s parent=%s self_rc0=%u root_rc0=%u root_slow=%u root_dead=%u max_depth=%u\n",
                (unsigned long long)kinds[r].n, kinds[r].root, kinds[r].parent,
                kinds[r].flags & 1u, (kinds[r].flags >> 1) & 1u, (kinds[r].flags >> 2) & 1u, (kinds[r].flags >> 3) & 1u,
                kinds[r].depth);
    }
    free(kinds);
}

static void jn_stats_report(uint64_t elapsed) {
    size_t cap = 1u << 15;
    JnStatsHist nodes = {(JnStatsEntry*)calloc(cap, sizeof(JnStatsEntry)), cap};
    JnStatsHist pending = {(JnStatsEntry*)calloc(cap, sizeof(JnStatsEntry)), cap};
    JnStatsHist dead = {(JnStatsEntry*)calloc(cap, sizeof(JnStatsEntry)), cap};
    if (nodes.items == NULL || pending.items == NULL || dead.items == NULL) {
        free(nodes.items);
        free(pending.items);
        free(dead.items);
        return;
    }
    uint64_t total = 0, npending = 0, ndead = 0, refs = 0;
    jn_live_keys_refresh();
    uint64_t nodes_end = __atomic_load_n(&jn_arb_node_pool.bump, __ATOMIC_ACQUIRE);
    for (uint64_t i = 1; i < nodes_end; i++) {
        JnArbNode* n = JN_ARB_NODE((jn_ref_t)i);
        void* obj = JN_ARB_OBJ(__atomic_load_n(&n->obj, __ATOMIC_RELAXED));
        uint8_t state = __atomic_load_n(&n->state, __ATOMIC_RELAXED);
        if (obj == NULL || (state & JN_ARB_GONE)) continue;
        const char* name = jn_live_key_name(jn_obj_class(obj));
        total++;
        refs += __atomic_load_n(&n->nrefs, __ATOMIC_RELAXED);
        jn_stats_hist_add(&nodes, name != NULL ? name : "?unknown", 1);
        if (state & JN_ARB_DEAD) {
            ndead++;
            jn_stats_hist_add(&dead, name != NULL ? name : "?unknown", 1);
        } else if (name != NULL && __atomic_load_n(&n->parent, __ATOMIC_RELAXED) == 0 && jn_arb_rc(n) == 0) {
            npending++;
            jn_stats_hist_add(&pending, name, 1);
        }
    }
    unsigned long long inuse = 0, freeb = 0, mmapb = 0;
#if defined(__GLIBC__)
    struct mallinfo2 mi = mallinfo2();
    inuse = (unsigned long long)mi.uordblks;
    freeb = (unsigned long long)mi.fordblks;
    mmapb = (unsigned long long)mi.hblkhd;
#endif
    fprintf(stderr, "RCSTATS t=%llus malloc_inuse=%lluMB malloc_free_in_arenas=%lluMB mmap=%lluMB obj_slab=%lluMB | arb_nodes=%llu table_nodes=%llu pending=%llu dead=%llu refs=%llu | destroyed=%llu soft_strong_stores=%llu\n",
            (unsigned long long)elapsed, inuse >> 20, freeb >> 20, mmapb >> 20, jn_obj_committed_bytes() >> 20,
            (unsigned long long)__atomic_load_n(&jn_arb_live_nodes, __ATOMIC_RELAXED),
            (unsigned long long)total, (unsigned long long)npending, (unsigned long long)ndead,
            (unsigned long long)refs,
            (unsigned long long)__atomic_load_n(&jn_stats_destroyed_total, __ATOMIC_RELAXED),
            (unsigned long long)__atomic_load_n(&jn_stats_soft, __ATOMIC_RELAXED));
    fprintf(stderr, "RCSTATS   arb-repair: repairs=%llu visited=%llu freed=%llu max=%llu max_root=%s\n",
            (unsigned long long)__atomic_load_n(&jn_stat_arb_repairs, __ATOMIC_RELAXED),
            (unsigned long long)__atomic_load_n(&jn_stat_arb_repair_nodes, __ATOMIC_RELAXED),
            (unsigned long long)__atomic_load_n(&jn_stat_arb_repair_freed, __ATOMIC_RELAXED),
            (unsigned long long)__atomic_load_n(&jn_stat_arb_repair_max, __ATOMIC_RELAXED),
            __atomic_load_n(&jn_stat_arb_repair_max_cls, __ATOMIC_RELAXED) != NULL
                ? __atomic_load_n(&jn_stat_arb_repair_max_cls, __ATOMIC_RELAXED) : "-");
    uint64_t pushes = __atomic_load_n(&jn_stat_zct_pushes, __ATOMIC_RELAXED);
    uint64_t consumed = __atomic_load_n(&jn_stat_zct_consumed, __ATOMIC_RELAXED);
    uint64_t oallocs = __atomic_load_n(&jn_stat_obj_allocs, __ATOMIC_RELAXED);
    uint64_t ofrees = __atomic_load_n(&jn_stat_obj_frees, __ATOMIC_RELAXED);
    fprintf(stderr, "RCSTATS   deferred: zct_backlog=%llu zct_pushes=%llu recon_runs=%llu recon_waits=%llu recon_freed=%llu recon_kept=%llu epoch=%llu | obj_live=%llu obj_allocs=%llu\n",
            (unsigned long long)(pushes > consumed ? pushes - consumed : 0), (unsigned long long)pushes,
            (unsigned long long)__atomic_load_n(&jn_stat_recon_runs, __ATOMIC_RELAXED),
            (unsigned long long)__atomic_load_n(&jn_stat_recon_waits, __ATOMIC_RELAXED),
            (unsigned long long)__atomic_load_n(&jn_stat_recon_freed, __ATOMIC_RELAXED),
            (unsigned long long)__atomic_load_n(&jn_stat_recon_kept, __ATOMIC_RELAXED),
            (unsigned long long)__atomic_load_n(&jn_epoch, __ATOMIC_RELAXED),
            (unsigned long long)(oallocs > ofrees ? oallocs - ofrees : 0), (unsigned long long)oallocs);
    unsigned long long hs, hl, hf, hr;
    jn_heap_stats(&hs, &hl, &hf, &hr);
    fprintf(stderr, "RCSTATS   heap: small_chunks=%lluMB large_area=%lluMB large_free=%lluMB large_runs=%llu region=%lluMB | arb_node_pool=%lluMB arb_ref_pool=%lluMB\n",
            hs >> 20, hl >> 20, hf >> 20, hr, (unsigned long long)((jn_obj_hi - jn_obj_lo) >> 20),
            (unsigned long long)(__atomic_load_n(&jn_arb_node_pool.committed, __ATOMIC_RELAXED) >> 20),
            (unsigned long long)(__atomic_load_n(&jn_arb_ref_pool.committed, __ATOMIC_RELAXED) >> 20));
    jn_stats_print_top("arb-nodes", &nodes, 12);
    jn_stats_print_top("arb-pending", &pending, 12);
    jn_stats_print_top("arb-dead", &dead, 8);
    jn_why_report(nodes_end);
    JnStatsHist destroyed = {nodes.items, cap};
    memset(destroyed.items, 0, cap * sizeof(JnStatsEntry));
    for (size_t i = 0; i < JN_STATS_SLOTS; i++) {
        void* k = __atomic_load_n(&jn_stats_keys[i], __ATOMIC_ACQUIRE);
        if (k == NULL) continue;
        jn_stats_hist_add(&destroyed, jn_stats_key_name(k), __atomic_load_n(&jn_stats_counts[i], __ATOMIC_RELAXED));
    }
    jn_stats_print_top("destroyed", &destroyed, 12);
    free(nodes.items);
    free(pending.items);
    free(dead.items);
    static unsigned report_no;
    if (report_no++ % 6 == 0) jn_live_report();
}

static unsigned long long jn_life_percentile(const uint64_t* bins, uint64_t total, unsigned pct) {
    if (!total) return 0;
    uint64_t rank = (total * pct + 99) / 100;
    for (unsigned i = 0; i < 47; i++) {
        if (rank <= bins[i]) return (1ULL << i) - 1;
        rank -= bins[i];
    }
    return UINT64_MAX;
}

static void jn_life_report(uint64_t elapsed) {
    for (size_t i = 0; i < JN_SITE_CAP; i++) {
        JnLife* l = __atomic_load_n(&jn_sites[i].life, __ATOMIC_ACQUIRE);
        if (!l) continue;
#define JN_LIFE_READ(x) ((unsigned long long)__atomic_load_n(&l->x, __ATOMIC_RELAXED))
        uint64_t bins[48], done = 0;
        for (int j = 0; j < 48; j++) done += (bins[j] = JN_LIFE_READ(bins[j]));
        unsigned long long born = JN_LIFE_READ(born), inc = JN_LIFE_READ(inc);
        unsigned long long dec = JN_LIFE_READ(dec), arb = JN_LIFE_READ(arb);
        unsigned long long adds = JN_LIFE_READ(edge_add), removes = JN_LIFE_READ(edge_remove);
        uint64_t events = born + done + inc + dec + arb + adds + removes;
        if (events == l->reported) continue;
        l->reported = events;
        uintptr_t* pc = jn_sites[i].pc;
        fprintf(stderr, "RCLIFE t=%llu site=%zu born=%llu freed=%llu live=%llu peak=%llu inc=%llu dec=%llu arb=%llu p50_ns_le=%llu p90_ns_le=%llu p99_ns_le=%llu pc=%p,%p,%p,%p,%p,%p p95_ns_le=%llu edge_add=%llu edge_remove=%llu\n",
                (unsigned long long)elapsed, i + 1, born, (unsigned long long)done,
                JN_LIFE_READ(live), JN_LIFE_READ(peak), inc, dec, arb,
                jn_life_percentile(bins, done, 50), jn_life_percentile(bins, done, 90),
                jn_life_percentile(bins, done, 99), (void*)pc[0], (void*)pc[1], (void*)pc[2],
                (void*)pc[3], (void*)pc[4], (void*)pc[5], jn_life_percentile(bins, done, 95), adds, removes);
#undef JN_LIFE_READ
    }
    fprintf(stderr, "RCLIFE_END t=%llu dropped=%llu\n", (unsigned long long)elapsed,
            (unsigned long long)__atomic_load_n(&jn_life_dropped, __ATOMIC_RELAXED));
}

static void* jn_stats_thread(void* arg) {
    unsigned seconds = (unsigned)(uintptr_t)arg;
    uint64_t elapsed = 0;
    for (;;) {
#ifdef _WIN32
        Sleep(seconds * 1000u);
#else
        sleep(seconds);
#endif
        elapsed += seconds;
        if (jn_birth) jn_life_report(elapsed);
#define JN_READ_STAT(v) ((unsigned long long)__atomic_load_n(&(v), __ATOMIC_RELAXED))
        fprintf(stderr, "RCSTATS arb_local=%llu arb_global=%llu arb_gate_slow=%llu repairs=%llu repair_nodes=%llu repair_freed=%llu queued=%llu"
                " fail_contended=%llu fail_limit=%llu fail_dead=%llu fail_state=%llu fail_source=%llu\n",
                JN_READ_STAT(jn_stat_arb_local), JN_READ_STAT(jn_stat_arb_global), JN_READ_STAT(jn_stat_arb_waits),
                JN_READ_STAT(jn_stat_arb_repairs), JN_READ_STAT(jn_stat_arb_repair_nodes),
                JN_READ_STAT(jn_stat_arb_repair_freed), JN_READ_STAT(jn_arb_slow_n),
                JN_READ_STAT(jn_stat_arb_fail[0]), JN_READ_STAT(jn_stat_arb_fail[1]), JN_READ_STAT(jn_stat_arb_fail[2]),
                JN_READ_STAT(jn_stat_arb_fail[3]), JN_READ_STAT(jn_stat_arb_fail[4]));
#ifdef _WIN32
        // Avoid walking mutable object graphs from a diagnostic thread.
        unsigned long long allocs = JN_READ_STAT(jn_stat_obj_allocs), frees = JN_READ_STAT(jn_stat_obj_frees);
        unsigned long long pushes = JN_READ_STAT(jn_stat_zct_pushes), consumed = JN_READ_STAT(jn_stat_zct_consumed);
        fprintf(stderr, "RCSTATS t=%llus obj_live=%llu live_bytes=%llu zct_backlog=%llu recon_runs=%llu recon_freed=%llu arb_nodes=%llu\n",
                (unsigned long long)elapsed, allocs > frees ? allocs - frees : 0,
                JN_READ_STAT(jn_live_bytes), pushes > consumed ? pushes - consumed : 0,
                JN_READ_STAT(jn_stat_recon_runs), JN_READ_STAT(jn_stat_recon_freed), JN_READ_STAT(jn_arb_live_nodes));
#undef JN_READ_STAT
#else
        jn_stats_report(elapsed);
#endif
    }
    return NULL;
}

__attribute__((constructor(101))) static void jn_stats_start(void) {
    const char* env = getenv("JN_RC_STATS");
    if (env == NULL) return;
    int seconds = atoi(env);
    if (seconds <= 0) return;
    jn_stats_on = 1;
    jn_thread_t th;
    if (jn_thread_create(&th, NULL, jn_stats_thread, (void*)(uintptr_t)seconds) != 0) {
        fprintf(stderr, "jnative: cannot start RC diagnostics\n");
    }
#ifndef _WIN32
    else pthread_detach(th);
#endif
}

