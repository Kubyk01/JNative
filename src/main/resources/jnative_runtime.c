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
#if !defined(_WIN32)
#include <unwind.h>
#endif

#if defined(__linux__)
#  include <link.h>     /* dl_iterate_phdr, struct dl_phdr_info,
                          ElfW(Phdr), PT_LOAD, PF_W */
#  include <sys/epoll.h>
#  include <sys/uio.h>
#  include <netinet/tcp.h>
#  include <sched.h>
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
    // Generated interface maps are immutable and have image lifetime.
    typedef struct { JNativeIfaceMap* map; int32_t id; void** table; } Entry;
    static __thread Entry cache[256];
    Entry* slot = &cache[(((uintptr_t)ifacemap >> 4) ^ ((uint32_t)iface_id * 31u)) & 255];
    if (slot->map == ifacemap && slot->id == iface_id) return slot->table;
    if (ifacemap == NULL) return NULL;
    int32_t n = ifacemap->count;
    JNativeIfaceMapEntry* e = ifacemap->entries;
    if (e == NULL) return NULL;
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

static inline __attribute__((always_inline)) uint64_t jnative_mix(uint64_t p) {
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
static void jn_ref_acquire(void* v);
static void jn_ref_release(void* v);
static void jn_rc_static_drop(void* p);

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

#if UINTPTR_MAX > 0xffffffff
#define JN_HEAP_LIMIT       ((uintptr_t)JN_HEAP_LIMIT_GB << 30)
#define JN_HEAP_START       ((uintptr_t)JN_HEAP_START_GB << 30)
#else
#define JN_HEAP_LIMIT       ((uintptr_t)3 << 30)
#endif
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
#define JN_OBJ_LOCAL_BYTES  ((size_t)16 << 20)
#define JN_OBJ_LOCAL_TOTAL  ((size_t)32 << 20)
#define JN_OBJ_LOCAL_STEP   ((size_t)256 << 10)
#define JN_LARGE_HDR        16
#define JN_LARGE_MAGIC      0x4a4e4c4152474521ULL
#define JN_CHUNK_LARGE      0xFF
#define JN_CHUNK_ARENA      0xFE
#define JN_ASAN_QUARANTINE  ((size_t)1 << 16)
// So much freed memory of large objects waits for the next ones; the sweeper gives back what nobody takes within a second.
#define JN_LARGE_KEEP       ((size_t)64 << 20)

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

#define JN_OBJ_DEPOT_BYTES ((size_t)4 << 20)
#define JN_MAG_MIN         8
#define JN_MAG_AHEAD       8

typedef struct JnObjMag {
    struct JnObjMag* next;
    size_t           n;
    JnObjFree*       cells[JN_OBJ_FREE_BATCH];
} JnObjMag;

typedef struct {
    uintptr_t   cur;
    uintptr_t   end;
    uint32_t    buckets[JN_OBJ_BUCKETS];
    uint32_t    publishing;
    jn_mutex_t  lock;
    JnObjMag*   depot;
    JnObjMag*   empty;
    size_t      depot_n;
    size_t      depot_low;
    size_t      depot_bytes;
} __attribute__((aligned(64))) JnObjClass;

typedef struct {
    uintptr_t start;
    size_t    pages;
    size_t    dirty;
} JnLargeRun;

static uintptr_t   jn_obj_lo;
static uintptr_t   jn_obj_hi;
static int         jn_obj_state;
// Objects from here on are counted on the short path: the whole heap, or nothing before it
// exists and while lifetimes are traced.
static uintptr_t   jn_count_lo = UINTPTR_MAX;
static jn_mutex_t  jn_obj_init_lock = JN_MUTEX_INITIALIZER;
static jn_mutex_t  jn_heap_lock = JN_MUTEX_INITIALIZER;
static uintptr_t   jn_heap_bump;
static uintptr_t   jn_heap_committed;
static uintptr_t   jn_large_lo;
static uint8_t*    jn_chunk_cls;
static uint32_t*   jn_chunk_free;
static uintptr_t*  jn_free_chunks;
static size_t      jn_free_chunks_n;
static size_t      jn_free_chunks_cap;
static JnLargeRun* jn_large_runs;
static uint32_t*   jn_large_first;
static size_t      jn_large_runs_n;
static size_t      jn_large_runs_cap;
static size_t      jn_large_dirty; /* pages, never less than the sum over the runs */
static size_t      jn_large_taken, jn_large_taken_before; /* pages since the last sweep, and between the two before */
static JnObjClass  jn_obj_cls[JN_OBJ_CLASSES];
static JnObjBlock* jn_obj_blocks;

/* Objects up to JN_OBJ_MAX live in blocks of cells of one size: see jnative_runtime/arb/blocks.c. */
#define JN_CHUNK_BLOCKS  0xFD
#define JN_CHUNK_BLOCK_N ((size_t)(JN_HEAP_CHUNK / JN_OBJ_BLOCK))
#define JN_WORDS         ((unsigned)(JN_OBJ_BLOCK / 1024))
#define JN_AGE_BITS      4
#define JN_BLOCK_OFFER   4  /* a block is used again once 1 / JN_BLOCK_OFFER of its cells are free */
#ifndef JN_ROUND_KB
#define JN_ROUND_KB      2048
#endif
#ifndef JN_ROUND_KB_MAX
#define JN_ROUND_KB_MAX  65536
#endif
#ifndef JN_ROUND_KB_BUSY
#define JN_ROUND_KB_BUSY 262144     /* the same for a program that opens that much within a third of a second */
#endif

typedef struct {
    uint64_t free[JN_WORDS];                /* nobody uses these cells */
    uint64_t taken[JN_WORDS];               /* the thread got these when it opened the block */
    uint64_t young[JN_WORDS];               /* objects that a round looks at */
    uint64_t counted[JN_WORDS];             /* those of them that had a count at some time */
    uint64_t special[JN_WORDS];             /* objects whose death takes more than a free cell */
    uint64_t age[JN_AGE_BITS][JN_WORDS];    /* rounds survived, one bit of the number per map */
} JnBlock;

typedef struct {
    uint64_t round;
    uint32_t next, prev, cells;
    uint8_t  cls;       /* size class + 1, or 0 */
    uint8_t  open;      /* a thread takes cells from it */
    uint8_t  listed;    /* offered to the next thread that opens one */
    uint8_t  young;     /* may have young objects */
    uint8_t  stirred;   /* opened, or cells became free, since a round went over it */
    uint8_t  gone;      /* its memory was given back */
} JnBlockInfo;

typedef struct {
    jn_mutex_t lock;
    uint32_t   first;
} __attribute__((aligned(64))) JnBlockList;

typedef struct {
    uint64_t  word;     /* cells after base that this thread has not used yet */
    uintptr_t base;
    uint32_t  block;    /* the open one + 1, or 0 */
    uint32_t  at;
    uint64_t  given;    /* word as it was, without the cells that jn_newborn already knows or need not know */
    uint64_t  hidden;   /* takes the place of word while allocations are recorded */
} JnCursor;

static JnBlock*     jn_blocks;
static JnBlockInfo* jn_block_info;
static uint64_t*    jn_newborn;     /* by address, unlike the maps in a block */
static uint64_t*    jn_marks;
static uint64_t     jn_cell_masks[JN_OBJ_CLASSES][JN_WORDS];
static JnBlockList  jn_block_lists[JN_OBJ_CLASSES];
// The hand-written short paths name it, so it must keep its name.
__attribute__((used, visibility("hidden"))) __thread JnCursor jn_cursor[JN_OBJ_CLASSES];
// Objects below live in blocks and are born on the short path.
static uintptr_t    jn_plain_end;
/* How many bytes the threads have opened since the last round began, and how many start the next one:
 * enough that a round has something to free, little enough that the cells stay in the cache. */
JN_LINE(size_t, jn_young_fresh, 0);
#define jn_young_fresh (jn_young_fresh_line.v)
static size_t       jn_round_bytes = (size_t)JN_ROUND_KB << 10;
static size_t       jn_round_opened;    /* bytes the threads had opened when the current round began */
static int          jn_round_fixed;     /* the size was set from outside */

static inline unsigned jn_cell_word(uintptr_t a) { return (unsigned)(a >> 10) & (JN_WORDS - 1); }
static inline uint64_t jn_cell_bit(uintptr_t a) { return (uint64_t)1 << ((a >> 4) & 63); }
static inline uint64_t* jn_newborn_of(size_t b) { return jn_newborn + (jn_obj_lo >> 10) + b * JN_WORDS; }
static inline uint64_t* jn_marks_of(size_t b) { return jn_marks + (jn_obj_lo >> 10) + b * JN_WORDS; }

static inline int jn_marked(const void* p) {
    uintptr_t a = (uintptr_t)p;
    return (__atomic_load_n(&jn_marks[a >> 10], __ATOMIC_ACQUIRE) & jn_cell_bit(a)) != 0;
}

// Whether this was the first to mark it.
static inline int jn_mark(const void* p) {
    uintptr_t a = (uintptr_t)p;
    return !(__atomic_fetch_or(&jn_marks[a >> 10], jn_cell_bit(a), __ATOMIC_SEQ_CST) & jn_cell_bit(a));
}

static inline void jn_unmark(const void* p) {
    jn_marks[(uintptr_t)p >> 10] &= ~jn_cell_bit((uintptr_t)p);
}

static inline int jn_in_block(const void* p) {
    return __atomic_load_n(&jn_chunk_cls[((uintptr_t)p - jn_obj_lo) / JN_HEAP_CHUNK], __ATOMIC_ACQUIRE) == JN_CHUNK_BLOCKS;
}

static inline void jn_block_free(void* p) {
    uintptr_t a = (uintptr_t)p;
    size_t b = (a - jn_obj_lo) >> JN_OBJ_BLOCK_SHIFT;
    __atomic_fetch_or(&jn_blocks[b].free[jn_cell_word(a)], jn_cell_bit(a), __ATOMIC_RELEASE);
    if (!__atomic_load_n(&jn_block_info[b].stirred, __ATOMIC_RELAXED))
        __atomic_store_n(&jn_block_info[b].stirred, 1, __ATOMIC_RELAXED);
}

static int jn_blocks_commit(size_t offset, size_t bytes) {
    size_t b = offset >> JN_OBJ_BLOCK_SHIFT, n = bytes >> JN_OBJ_BLOCK_SHIFT;
    return jn_vm_commit(jn_blocks + b, n * sizeof(JnBlock)) && jn_vm_commit(jn_block_info + b, n * sizeof(JnBlockInfo))
        && jn_vm_commit(jn_newborn_of(b), n * JN_WORDS * sizeof(uint64_t))
        && jn_vm_commit(jn_marks_of(b), n * JN_WORDS * sizeof(uint64_t));
}

static int jn_blocks_start(size_t size) {
    size_t n = size >> JN_OBJ_BLOCK_SHIFT, map = (size_t)(JN_HEAP_LIMIT >> 10) * sizeof(uint64_t);
    jn_blocks = (JnBlock*)jn_vm_reserve(n * sizeof(JnBlock));
    jn_block_info = (JnBlockInfo*)jn_vm_reserve(n * sizeof(JnBlockInfo));
    jn_newborn = (uint64_t*)jn_vm_reserve(map);
    jn_marks = (uint64_t*)jn_vm_reserve(map);
    if (jn_blocks == NULL || jn_block_info == NULL || jn_newborn == NULL || jn_marks == NULL) return 0;
#ifndef _WIN32
    if (!jn_blocks_commit(0, size)) return 0;
#endif
    for (unsigned c = 0; c < JN_OBJ_CLASSES; c++) {
        jn_mutex_t init = JN_MUTEX_INITIALIZER;
        jn_block_lists[c].lock = init;
        size_t cell = jn_obj_class_size(c);
        for (uintptr_t a = 0; a + cell <= JN_OBJ_BLOCK; a += cell) jn_cell_masks[c][jn_cell_word(a)] |= jn_cell_bit(a);
    }
    const char* kb = getenv("JN_ROUND_KB");
    if (kb != NULL && atoi(kb) > 0) {
        jn_round_bytes = (size_t)atoi(kb) << 10;
        jn_round_fixed = 1;
    }
    return 1;
}
static __thread JnObjFree* jn_obj_local[JN_OBJ_CLASSES];
static __thread size_t     jn_obj_local_n[JN_OBJ_CLASSES];
static __thread JnObjMag*  jn_obj_mag[JN_OBJ_CLASSES];
static __thread JnObjMag*  jn_dead_mag[JN_OBJ_CLASSES];
static __thread size_t     jn_dead_mag_full[JN_OBJ_CLASSES];
static __thread uintptr_t jn_fresh_next[JN_OBJ_CLASSES], jn_fresh_end[JN_OBJ_CLASSES];
// Start cold classes at one page. Grow on depletion and shrink on overflow.
static __thread uint32_t jn_refill_bytes[JN_OBJ_CLASSES];
static __thread uint32_t jn_obj_free_limit[JN_OBJ_CLASSES];
static int jn_stats_set;
#define JN_DIAG(v) (__builtin_expect(jn_diag, 0) ? (v) : 0)
static int jn_diag;
#define jn_stats_on JN_DIAG(jn_stats_set)
static __thread int jn_obj_collector;
static uint64_t jn_stat_cells_fresh, jn_stat_cells_reused, jn_stat_cells_taken, jn_stat_cells_published;
static uint64_t jn_stat_frees_mutator, jn_stat_frees_collector;
#if JN_ASAN
static __thread void**     jn_asan_ring;
static __thread size_t     jn_asan_pos;
#endif

#define JN_SITE_DEPTH 6
#define JN_SITE_CAP   ((size_t)1 << 20)

typedef struct {
    uint64_t born, live, peak, inc, dec, arb, edge_add, edge_remove, bins[48];
    uint64_t foreign, cyclic;
    uint64_t reported;
} JnLife;

typedef struct {
    uint64_t  key;
    uintptr_t pc[JN_SITE_DEPTH];
    JnLife* life;
} JnSite;

static int       jn_sites_set;
#define jn_sites_on JN_DIAG(jn_sites_set)
static uint32_t* jn_site_of;
static JnSite*   jn_sites;
// One timestamp per aligned allocation base. Allocate pages only for
// touched heap regions and reuse them across object generations.
#define JN_BIRTH_PAGE 8192
static uint64_t** jn_birth_pages;
#define jn_birth JN_DIAG(jn_birth_pages)
static uint64_t jn_life_dropped;
static uint32_t jn_life_threads;
static __thread uint16_t jn_life_thread;
#define JN_LIFE_NS_MASK (UINT64_MAX >> 16)

static uint16_t jn_life_self(void) {
    if (!jn_life_thread)
        jn_life_thread = (uint16_t)(__atomic_fetch_add(&jn_life_threads, 1, __ATOMIC_RELAXED) % UINT16_MAX + 1);
    return jn_life_thread;
}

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
    page[cell % JN_BIRTH_PAGE] = ((uint64_t)jn_clock_monotonic_ns() << 16) | jn_life_self();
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
    uint64_t ns = ((uint64_t)jn_clock_monotonic_ns() - (page[cell % JN_BIRTH_PAGE] >> 16)) & JN_LIFE_NS_MASK;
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
        jn_count_lo = UINTPTR_MAX;
        jn_birth_pages = calloc((cells + JN_BIRTH_PAGE - 1) / JN_BIRTH_PAGE, sizeof(*jn_birth_pages));
        if (!jn_birth_pages) fprintf(stderr, "jnative: lifetime profiling unavailable\n");
    }
    jn_sites_set = 1;
    jn_diag = 1;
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
#ifdef JN_FRAME_PC
    uintptr_t* fp = (uintptr_t*)__builtin_frame_address(0);
    for (int i = 0; i < JN_SITE_DEPTH; i++) {
        pc[i] = fp[JN_FRAME_PC];
        uintptr_t* next = (uintptr_t*)fp[JN_FRAME_UP];
        if (next <= fp || (uintptr_t)next - (uintptr_t)fp > ((uintptr_t)1 << 20) || (uintptr_t)next % sizeof(void*)) break;
        fp = next;
    }
#else
    pc[0] = (uintptr_t)__builtin_return_address(0);
#endif
    size_t cell = ((uintptr_t)p - jn_obj_lo) >> 4;
    uint32_t site = jn_site_intern(pc);
    __atomic_store_n(&jn_site_of[cell], site, __ATOMIC_RELEASE);
    if (jn_birth) jn_life_begin(cell, site);
}

static void jn_pages_start(void);

// Both leave the registers of the caller alone, so they must not throw.
#if defined(__x86_64__) || defined(__aarch64__)
#define JN_SLOW_CALL __attribute__((cold,noinline,preserve_most))
#define JN_REF_SLOW __attribute__((noinline,preserve_most))
#else
#define JN_SLOW_CALL __attribute__((cold,noinline))
#define JN_REF_SLOW __attribute__((noinline))
#endif

static int jn_obj_ready_slow(void);

typedef struct JnClassStats JnClassStats;
static JnClassStats* jn_class_table;

static void jn_large_moved(uintptr_t lo) {
    jn_large_lo = lo;
    jn_plain_end = jn_class_table != NULL || jn_birth_pages != NULL ? 0 : lo;
}

static inline int jn_obj_ready(void) {
    int st = __atomic_load_n(&jn_obj_state, __ATOMIC_ACQUIRE);
    if (__builtin_expect(st == 1, 1)) return 1;
    return st == 0 ? jn_obj_ready_slow() : 0;
}

/* Reserves the address range of the Java heap; returns its size, 0 on failure. */
static size_t jn_heap_reserve(uintptr_t* at) {
    uintptr_t image = (uintptr_t)&jn_obj_init_lock;
#if UINTPTR_MAX > 0xffffffff
    uintptr_t start = JN_HEAP_START;
    if (image < JN_HEAP_LIMIT && image + ((uintptr_t)1 << 30) > start) {
        start = (image + ((uintptr_t)2 << 30)) & ~(((uintptr_t)1 << 30) - 1);
    }
    for (; start + ((uintptr_t)8 << 30) <= JN_HEAP_LIMIT; start += (uintptr_t)1 << 30) {
        if (jn_vm_reserve_at((void*)start, (size_t)(JN_HEAP_LIMIT - start)) == NULL) continue;
        *at = start;
        return (size_t)(JN_HEAP_LIMIT - start);
    }
#else
    /* The largest free range, with room for the program and for malloc below it. */
    const uintptr_t step = (uintptr_t)128 << 20;
    uintptr_t first = (image + 2 * step) & ~(step - 1);
    for (size_t size = (size_t)12 * step; size >= step; size -= step) {
        for (uintptr_t start = first; start + size <= JN_HEAP_LIMIT; start += step) {
            if (jn_vm_reserve_at((void*)start, size) == NULL) continue;
            *at = start;
            return size;
        }
    }
#endif
    return 0;
}

JN_SLOW __attribute__((noinline, cold)) int jn_obj_ready_slow(void) {
    int st = __atomic_load_n(&jn_obj_state, __ATOMIC_ACQUIRE);
    if (st != 0) return st == 1;
    jn_mutex_lock(&jn_obj_init_lock);
    st = jn_obj_state;
    if (st == 0) {
        st = 2;
        uintptr_t start = 0;
        size_t size = jn_heap_reserve(&start);
        while (size != 0) {
            size_t chunks = size / JN_HEAP_CHUNK;
            jn_chunk_cls = (uint8_t*)calloc(chunks, 1);
            if (jn_chunk_cls == NULL) break;
            jn_chunk_free = (uint32_t*)calloc(chunks, sizeof(uint32_t));
            if (jn_chunk_free == NULL) break;
            size_t block_bytes = (size_t)(size >> JN_OBJ_BLOCK_SHIFT) * sizeof(JnObjBlock);
            jn_obj_blocks = (JnObjBlock*)jn_vm_reserve(block_bytes);
            if (jn_obj_blocks == NULL) break;
#ifndef _WIN32
            if (!jn_vm_commit(jn_obj_blocks, block_bytes)) break;
#endif
            jn_large_first = (uint32_t*)jn_vm_reserve(size / JN_HEAP_PAGE * sizeof(uint32_t));
            if (jn_large_first == NULL) break;
#ifndef _WIN32
            if (!jn_vm_commit(jn_large_first, size / JN_HEAP_PAGE * sizeof(uint32_t))) break;
#endif
            jn_obj_lo = start;
            jn_obj_hi = start + size;
            jn_heap_bump = start;
            jn_heap_committed = start;
            jn_large_lo = jn_obj_hi;
            if (!jn_blocks_start(size)) {
                jn_obj_lo = jn_obj_hi = 0;
                break;
            }
            for (int c = 0; c < JN_OBJ_CLASSES; c++) {
                jn_mutex_t init = JN_MUTEX_INITIALIZER;
                jn_obj_cls[c].lock = init;
            }
            st = 1;
            jn_sites_start();
            jn_pages_start();
            break;
        }
        if (st != 1) fprintf(stderr, "jnative: could not reserve the Java heap below %d GB; objects fall back to malloc\n",
                             (int)(JN_HEAP_LIMIT >> 30));
        if (st == 1 && jn_birth_pages == NULL) jn_count_lo = jn_obj_lo;
        if (st == 1) jn_large_moved(jn_large_lo);
        __atomic_store_n(&jn_obj_state, st, __ATOMIC_RELEASE);
    }
    jn_mutex_unlock(&jn_obj_init_lock);
    return st == 1;
}

static int jn_extend_heap_tables(size_t offset, size_t bytes);

#define JN_HUGE_PAGE ((uintptr_t)2 << 20)

#if defined(__linux__)
static int jn_read_setting(const char* path, char* out, size_t cap) {
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return 0;
    ssize_t n = read(fd, out, cap - 1);
    close(fd);
    out[n > 0 ? n : 0] = '\0';
    return n > 0;
}

static int jn_huge_pages(void) {
    static int known;
    int state = __atomic_load_n(&known, __ATOMIC_RELAXED);
    if (state == 0) {
        char mode[64], size[32];
        state = jn_read_setting("/sys/kernel/mm/transparent_hugepage/enabled", mode, sizeof(mode))
            && strstr(mode, "[never]") == NULL
            && jn_read_setting("/sys/kernel/mm/transparent_hugepage/hpage_pmd_size", size, sizeof(size))
            && strtoull(size, NULL, 10) == JN_HUGE_PAGE ? 1 : 2;
        __atomic_store_n(&known, state, __ATOMIC_RELAXED);
    }
    return state == 1;
}

/* At the first touch the kernel takes a huge page only if it finds one soon enough. Here it makes one.
 * Before Linux 6.1 that fails, and everything stays as it is. */
static void jn_huge_now(uintptr_t lo, uintptr_t hi) {
#ifndef MADV_COLLAPSE
#define MADV_COLLAPSE 25
#endif
    for (; lo + JN_HUGE_PAGE <= hi; lo += JN_HUGE_PAGE) madvise((void*)lo, JN_HUGE_PAGE, MADV_COLLAPSE);
}

// Replaces a mapped range with an equal copy on huge pages. No other thread may run yet.
static void jn_huge_copy(uintptr_t lo, uintptr_t hi, int prot) {
    size_t n = hi - lo;
    char* raw = (char*)mmap(NULL, n + JN_HUGE_PAGE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (raw == (char*)MAP_FAILED) return;
    char* copy = (char*)(((uintptr_t)raw + JN_HUGE_PAGE - 1) & ~(JN_HUGE_PAGE - 1));
    if (madvise(copy, n, MADV_HUGEPAGE) == 0) {
        memcpy(copy, (void*)lo, n);
        jn_huge_now((uintptr_t)copy, (uintptr_t)copy + n);
        if (mprotect(copy, n, prot) == 0) mremap(copy, n, n, MREMAP_MAYMOVE | MREMAP_FIXED, (void*)lo);
    }
    munmap(raw, n + JN_HUGE_PAGE);
}

#define JN_HOT_CODE ((uintptr_t)16 << 20)

JN_SLOW JN_REF_SLOW void jn_store_shared(void* slot, void* value, void* self);

// With a function order the linker places hot functions first. Without one the compiler of the JIT comes
// first, and this file and the Java code follow. The first huge page usually also holds the end of the
// read-only data, which then becomes executable too.
static int jn_huge_code(struct dl_phdr_info* info, size_t size, void* data) {
    (void)size;
    (void)data;
    if (info->dlpi_name != NULL && info->dlpi_name[0] != '\0') return 0;
    uintptr_t page = (uintptr_t)sysconf(_SC_PAGESIZE), before_lo = 0, before_hi = 0;
    for (int i = 0; i < info->dlpi_phnum; i++) {
        const ElfW(Phdr)* ph = &info->dlpi_phdr[i];
        if (ph->p_type != PT_LOAD) continue;
        uintptr_t lo = ((uintptr_t)info->dlpi_addr + (uintptr_t)ph->p_vaddr) & ~(page - 1);
        uintptr_t hi = ((uintptr_t)info->dlpi_addr + (uintptr_t)ph->p_vaddr + (uintptr_t)ph->p_memsz + page - 1) & ~(page - 1);
        if (!(ph->p_flags & PF_X)) {
            before_lo = ph->p_flags & PF_W ? 0 : lo;
            before_hi = ph->p_flags & PF_W ? 0 : hi;
            continue;
        }
        uintptr_t from = lo & ~(JN_HUGE_PAGE - 1);
        if (from < lo && (before_hi != lo || before_lo > from)) from += JN_HUGE_PAGE;
        uintptr_t to = hi & ~(JN_HUGE_PAGE - 1), runtime = (uintptr_t)&jn_store_shared & ~(JN_HUGE_PAGE - 1);
        if (runtime >= from + JN_HOT_CODE && runtime < to) from = runtime;
        if (to > from + JN_HOT_CODE) to = from + JN_HOT_CODE;
        if (to > from) jn_huge_copy(from, to, PROT_READ | PROT_EXEC);
        return 1;
    }
    return 1;
}

/* Whether compiled code may use AVX2 (WideLoops.java). */
int32_t jn_cpu_wide;

#if defined(__x86_64__)
#include <cpuid.h>

__attribute__((constructor(101))) static void jn_cpu_wide_start(void) {
    unsigned a, b, c, d, more, low, high;
    const unsigned first = 1u << 12 | 1u << 22 | 1u << 27 | 1u << 28 | 1u << 29;    /* FMA, MOVBE, OSXSAVE, AVX, F16C */
    const unsigned second = 1u << 3 | 1u << 5 | 1u << 8;                            /* BMI1, AVX2, BMI2 */
    if (!__get_cpuid(1, &a, &b, &c, &d) || (c & first) != first) return;
    if (!__get_cpuid_count(7, 0, &a, &more, &c, &d) || (more & second) != second) return;
    if (!__get_cpuid(0x80000001u, &a, &b, &c, &d) || !(c >> 5 & 1)) return;         /* LZCNT */
    __asm__("xgetbv" : "=a"(low), "=d"(high) : "c"(0));
    (void)high;
    jn_cpu_wide = (low & 6) == 6;    /* the system saves the wide registers */
}
#endif

__attribute__((constructor(101))) static void jn_huge_start(void) {
    if (jn_huge_pages()) dl_iterate_phdr(jn_huge_code, NULL);
}

static void jn_huge_heap(uintptr_t lo, size_t bytes) {
    if (jn_huge_pages()) madvise((void*)lo, bytes, MADV_HUGEPAGE);
}
#else
static int jn_huge_pages(void) { return 0; }
static void jn_huge_now(uintptr_t lo, uintptr_t hi) { (void)lo; (void)hi; }
static void jn_huge_heap(uintptr_t lo, size_t bytes) { (void)lo; (void)bytes; }
#endif

static void jn_large_discard_locked(void);

static uintptr_t jn_heap_chunk_locked(void) {
    if (jn_free_chunks_n > 0) return jn_free_chunks[--jn_free_chunks_n];
    if (jn_heap_bump + JN_HEAP_CHUNK > jn_large_lo) jn_large_discard_locked();
    if (jn_heap_bump + JN_HEAP_CHUNK > jn_large_lo) return 0;
    while (jn_heap_bump + JN_HEAP_CHUNK > jn_heap_committed) {
        uintptr_t step = JN_HEAP_COMMIT;
        if (jn_heap_committed + step > jn_large_lo) step = jn_large_lo - jn_heap_committed;
        if (step == 0 || !jn_extend_heap_tables(jn_heap_committed - jn_obj_lo, step)
            || !jn_vm_commit((void*)jn_heap_committed, (size_t)step)) return 0;
        jn_huge_heap(jn_heap_committed, (size_t)step);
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

/* A heap that grows past its first step gets large pages for the rest of these tables: opening a block touches 4 KB in
 * them, and a page fault for each would cost more than the objects in the block. */
static void jn_huge_tables(size_t offset) {
    size_t b = offset >> JN_OBJ_BLOCK_SHIFT, n = (jn_large_lo - jn_obj_lo - offset) >> JN_OBJ_BLOCK_SHIFT;
    jn_huge_heap((uintptr_t)(jn_blocks + b), n * sizeof(JnBlock));
    jn_huge_heap((uintptr_t)jn_newborn_of(b), n * JN_WORDS * sizeof(uint64_t));
    jn_huge_heap((uintptr_t)jn_marks_of(b), n * JN_WORDS * sizeof(uint64_t));
}

static int jn_extend_heap_tables(size_t offset, size_t bytes) {
    if (offset == JN_HEAP_COMMIT) jn_huge_tables(offset);
#ifdef _WIN32
    // The heap lock serializes growth. Commit descriptors before exposing
    // their chunks, even when the optional page sweeper is disabled.
    if (!jn_vm_commit(jn_obj_blocks + (offset >> JN_OBJ_BLOCK_SHIFT),
                      (bytes >> JN_OBJ_BLOCK_SHIFT) * sizeof(JnObjBlock))) return 0;
    if (!jn_blocks_commit(offset, bytes)) return 0;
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
    if (cls == 0 || cls >= JN_CHUNK_BLOCKS) return 0;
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

static int jn_huge_idle(uintptr_t huge) {
    for (uintptr_t chunk = huge; chunk < huge + JN_HUGE_PAGE; chunk += JN_HEAP_CHUNK) {
        uint8_t cls = __atomic_load_n(&jn_chunk_cls[(chunk - jn_obj_lo) / JN_HEAP_CHUNK], __ATOMIC_ACQUIRE);
        if (cls == 0 || cls >= JN_CHUNK_BLOCKS) return 0;
    }
    size_t first = (huge - jn_obj_lo) / JN_HEAP_PAGE;
    for (size_t pg = first; pg < first + JN_HUGE_PAGE / JN_HEAP_PAGE; pg++) {
        if (__atomic_load_n(&jn_page_live[pg], __ATOMIC_RELAXED) != 0
            || __atomic_load_n(&jn_page_state[pg], __ATOMIC_RELAXED) != JN_PAGE_NORMAL
            || !__atomic_load_n(&jn_page_idle[pg], __ATOMIC_RELAXED)) return 0;
    }
    return 1;
}

static void jn_page_sweep(void) {
    uintptr_t bump = __atomic_load_n(&jn_heap_bump, __ATOMIC_ACQUIRE);
    size_t per_chunk = JN_HEAP_CHUNK / JN_HEAP_PAGE;
    int whole = 1;
    for (uintptr_t chunk = jn_obj_lo; chunk + JN_HEAP_CHUNK <= bump; chunk += JN_HEAP_CHUNK) {
        // Giving back a part of a huge page would split it.
        if (jn_huge_pages() && (chunk & (JN_HUGE_PAGE - 1)) == 0) whole = jn_huge_idle(chunk);
        uint8_t cls = __atomic_load_n(&jn_chunk_cls[(chunk - jn_obj_lo) / JN_HEAP_CHUNK], __ATOMIC_ACQUIRE);
        if (cls == 0 || cls >= JN_CHUNK_BLOCKS) continue;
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
                } else if (whole) {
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
static void jn_depot_trim(void);

static void jn_large_shrink_locked(void);

static void jn_large_discard_locked(void) {
    jn_large_shrink_locked();
    for (size_t i = 0; i < jn_large_runs_n; i++) {
        if (jn_large_runs[i].dirty == 0) continue;
        jn_vm_discard((void*)jn_large_runs[i].start, jn_large_runs[i].pages * JN_HEAP_PAGE);
        jn_large_runs[i].dirty = 0;
    }
    jn_large_dirty = 0;
}

static size_t jn_large_count_locked(void) {
    jn_large_dirty = 0;
    for (size_t i = 0; i < jn_large_runs_n; i++) jn_large_dirty += jn_large_runs[i].dirty;
    return jn_large_dirty;
}

static void jn_large_sweep(void) {
    jn_mutex_lock(&jn_heap_lock);
    if (jn_large_taken < jn_large_count_locked()) jn_large_discard_locked();
    jn_large_taken_before = jn_large_taken;
    jn_large_taken = 0;
    jn_mutex_unlock(&jn_heap_lock);
}

static void jn_idle_reconcile(void);
static void jn_blocks_trim(void);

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
        jn_depot_trim();
        jn_page_sweep();
        jn_large_sweep();
        jn_blocks_trim();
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
            jn_chunk_free[(i << JN_OBJ_BLOCK_SHIFT) / JN_HEAP_CHUNK] -= b->n;
            b->head = NULL;
            b->tail = NULL;
            b->n = 0;
        }
    }
    *got = n;
    return head;
}

// For a generic x86-64 target __builtin_prefetch(p, 1) only fetches the line for
// reading, so the first write has to go back to the core that freed the cell.
#if defined(__x86_64__)
#define JN_PREFETCHW(p) __asm__ volatile("prefetchw %0" :: "m"(*(const char*)(p)))
#else
#define JN_PREFETCHW(p) __builtin_prefetch((const void*)(p), 1)
#endif

static inline void jn_mag_prefetch(JnObjFree* f, size_t sz) {
    JN_PREFETCHW(f);
    if (sz > 64) JN_PREFETCHW((char*)f + 64);
}

static inline JnObjFree* jn_mag_pop(JnObjMag* m, size_t sz) {
    size_t n = --m->n;
    if (n >= JN_MAG_AHEAD) jn_mag_prefetch(m->cells[n - JN_MAG_AHEAD], sz);
    return m->cells[n];
}

static int jn_mag_take(unsigned c) {
    JnObjClass* k = &jn_obj_cls[c];
    if (__atomic_load_n(&k->depot, __ATOMIC_RELAXED) == NULL) return 0;
    size_t sz = jn_obj_class_size(c);
    jn_mutex_lock(&k->lock);
    JnObjMag* m = k->depot;
    if (m != NULL) {
        __atomic_store_n(&k->depot, m->next, __ATOMIC_RELAXED);
        k->depot_bytes -= m->n * sz;
        if (--k->depot_n < k->depot_low) k->depot_low = k->depot_n;
        JnObjMag* used = jn_obj_mag[c];
        if (used != NULL) {
            used->next = k->empty;
            k->empty = used;
        }
        jn_obj_mag[c] = m;
    }
    jn_mutex_unlock(&k->lock);
    if (m == NULL) return 0;
    if (jn_stats_on) __atomic_add_fetch(&jn_stat_cells_taken, (uint64_t)m->n * sz, __ATOMIC_RELAXED);
    for (size_t i = m->n; i > 0 && m->n - i < JN_MAG_AHEAD; i--) jn_mag_prefetch(m->cells[i - 1], sz);
    return 1;
}

static void jn_mag_publish_locked(JnObjClass* k, JnObjMag* m, size_t bytes) {
    m->next = k->depot;
    __atomic_store_n(&k->depot, m, __ATOMIC_RELAXED);
    k->depot_n++;
    k->depot_bytes += bytes;
}

static int jn_mag_put(unsigned c, JnObjFree** cells, size_t n) {
    JnObjClass* k = &jn_obj_cls[c];
    size_t bytes = n * jn_obj_class_size(c);
    if (n < JN_MAG_MIN) return 0;
    jn_mutex_lock(&k->lock);
    JnObjMag* m = NULL;
    if (k->depot_bytes + bytes <= JN_OBJ_DEPOT_BYTES) {
        m = k->empty;
        if (m != NULL) k->empty = m->next;
        else m = (JnObjMag*)malloc(sizeof(JnObjMag));
    }
    if (m != NULL) {
        memcpy(m->cells, cells, n * sizeof(*cells));
        m->n = n;
        jn_mag_publish_locked(k, m, bytes);
    }
    jn_mutex_unlock(&k->lock);
    return m != NULL;
}

static int jn_obj_refill(unsigned c) {
    if (jn_mag_take(c)) return 1;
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
        if (jn_stats_on) __atomic_add_fetch(&jn_stat_cells_taken, (uint64_t)got * sz, __ATOMIC_RELAXED);
        if (jn_pages_on) {
            // One claim restores a page before its links are read. The rest of its run is added at once.
            size_t cur = SIZE_MAX;
            uint32_t more = 0;
            for (JnObjFree* f = taken; f != NULL; f = f->next) {
                size_t first = ((uintptr_t)f - jn_obj_lo) / JN_HEAP_PAGE;
                size_t last = ((uintptr_t)f + sz - 1 - jn_obj_lo) / JN_HEAP_PAGE;
                for (size_t pg = first; pg <= last; pg++) {
                    if (pg == cur) {
                        more++;
                        continue;
                    }
                    if (more) jn_page_add(cur, more);
                    jn_page_add(pg, 1);
                    cur = pg;
                    more = 0;
                }
            }
            if (more) jn_page_add(cur, more);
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
    jn_large_taken += pages;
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
#ifdef _WIN32
            || !jn_vm_commit(jn_large_first + (jn_large_lo - bytes - jn_obj_lo) / JN_HEAP_PAGE, bytes / JN_HEAP_PAGE * sizeof(uint32_t))
#endif
            || !jn_vm_commit((void*)(jn_large_lo - bytes), (size_t)bytes)) {
            jn_mutex_unlock(&jn_heap_lock);
            return NULL;
        }
        uintptr_t lo = jn_large_lo - bytes;
        // All of it is written below, and a page fault for every 4 KB takes longer than that.
        if (bytes >= (uintptr_t)4 << 20) jn_huge_heap(lo, (size_t)bytes);
        for (uintptr_t c = lo; c < jn_large_lo; c += JN_HEAP_CHUNK) {
            __atomic_store_n(&jn_chunk_cls[(c - jn_obj_lo) / JN_HEAP_CHUNK], (uint8_t)JN_CHUNK_LARGE, __ATOMIC_RELEASE);
        }
        size_t spare = (size_t)(bytes / JN_HEAP_PAGE) - pages;
        if (spare > 0) jn_large_insert_locked(lo + pages * JN_HEAP_PAGE, spare, 0);
        jn_large_moved(lo);
        base = lo;
    }
    jn_mutex_unlock(&jn_heap_lock);
    JN_UNPOISON((void*)base, pages * JN_HEAP_PAGE);
    memset((void*)base, 0, total);
    ((uint64_t*)base)[0] = (uint64_t)pages;
    ((uint64_t*)base)[1] = JN_LARGE_MAGIC;
    size_t first = (base - jn_obj_lo) / JN_HEAP_PAGE;
    for (size_t i = 0; i < pages; i++) __atomic_store_n(&jn_large_first[first + i], (uint32_t)first + 1, __ATOMIC_RELEASE);
    return (void*)(base + JN_LARGE_HDR);
}

static void __jnative_unwind_with_backtrace(int skip);

static void jn_large_shrink_locked(void) {
    if (jn_large_runs_n > 0 && jn_large_runs[0].start == jn_large_lo) {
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
            jn_large_moved(new_lo);
        }
    }
}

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
    JN_POISON((void*)base, pages * JN_HEAP_PAGE);
    jn_mutex_lock(&jn_heap_lock);
    int ok = jn_large_insert_locked(base, pages, pages) >= 0;
    if (ok) jn_large_dirty += pages;
    // The running number does not notice when pages are taken again. What the program takes within a second or two stays:
    // a round can free more than the limit at once, and the kernel would have to clear all of it again.
    if (jn_large_dirty * JN_HEAP_PAGE >= JN_LARGE_KEEP && jn_large_dirty > jn_large_taken + jn_large_taken_before
        && jn_large_count_locked() * JN_HEAP_PAGE >= JN_LARGE_KEEP / 4 * 3) jn_large_discard_locked();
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

static uintptr_t jn_cell_of(uintptr_t a) {
    if (a < jn_obj_lo || a >= jn_obj_hi) return 0;
    size_t offset = a - jn_obj_lo;
    uint8_t cls = __atomic_load_n(&jn_chunk_cls[offset / JN_HEAP_CHUNK], __ATOMIC_ACQUIRE);
    if (cls == 0 || cls == JN_CHUNK_ARENA) return 0;
    if (cls == JN_CHUNK_LARGE) {
        uint32_t first = __atomic_load_n(&jn_large_first[offset / JN_HEAP_PAGE], __ATOMIC_ACQUIRE);
        return first ? jn_obj_lo + (uintptr_t)(first - 1) * JN_HEAP_PAGE : 0;
    }
    if (cls == JN_CHUNK_BLOCKS) {
        const JnBlockInfo* info = &jn_block_info[offset >> JN_OBJ_BLOCK_SHIFT];
        unsigned c = __atomic_load_n(&info->cls, __ATOMIC_ACQUIRE);
        if (c == 0) return 0;
        uint32_t in = (uint32_t)(offset % JN_OBJ_BLOCK), size = jn_obj_class_size(c - 1), rest = in % size;
        return in - rest + size <= JN_OBJ_BLOCK ? a - rest : 0;
    }
    size_t inside = offset % JN_HEAP_CHUNK;
    return a - inside % jn_obj_class_size((unsigned)cls - 1);
}

static inline void* jn_root_key(void* p) {
    uintptr_t cell = jn_cell_of((uintptr_t)p);
    return cell ? (void*)cell : p;
}

static size_t jn_obj_usable_size(void* p) {
    uintptr_t a = (uintptr_t)p;
    uint8_t cls = __atomic_load_n(&jn_chunk_cls[(a - jn_obj_lo) / JN_HEAP_CHUNK], __ATOMIC_ACQUIRE);
    if (cls == JN_CHUNK_LARGE) {
        uintptr_t base = a - JN_LARGE_HDR;
        return (size_t)((uint64_t*)base)[0] * JN_HEAP_PAGE - JN_LARGE_HDR;
    }
    if (cls == JN_CHUNK_BLOCKS) cls = jn_block_info[(a - jn_obj_lo) >> JN_OBJ_BLOCK_SHIFT].cls;
    return cls == 0 || cls == JN_CHUNK_ARENA ? 0 : jn_obj_class_size((unsigned)cls - 1);
}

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

JN_SLOW __attribute__((noinline)) void* jn_obj_alloc_slow(size_t size);

/* Allocating, registering and storing are calls although they are short: one request comes through
 * thousands of places that do it, and all of their code has to fit into the cache. Whatever is rare
 * is a call at the very end, so that the short path has no registers to save. */
#define JN_SHORT JN_REF_SLOW static

/* Where the compiler would need more registers than the one that is free here (r11), the short paths
 * are written by hand. */
#if defined(__x86_64__) && defined(__linux__) && !JN_ASAN
#define JN_BY_HAND 1
#else
#define JN_BY_HAND 0
#endif
#define JN_TEXT_(x) #x
#define JN_TEXT(x) JN_TEXT_(x)
#define JN_HAND JN_REF_SLOW __attribute__((naked)) static

// A free cell of that size, not zeroed yet, if the thread has one at hand.
static inline __attribute__((always_inline)) void* jn_cell_take(unsigned c, int object) {
    JnCursor* k = &jn_cursor[c];
    uint64_t word = k->word;
    if (__builtin_expect(word == 0, 0)) return NULL;
    k->word = word & (word - 1);
    if (!object) k->given &= ~(word & -word);
    void* p = (void*)(k->base + ((uintptr_t)__builtin_ctzll(word) << 4));
    JN_UNPOISON(p, jn_obj_class_size(c));
    return p;
}

// Without a call to memset, for which registers would have to be saved.
static inline __attribute__((always_inline)) void* jn_cell_zero(void* p, size_t n) {
#if defined(__x86_64__)
    if (!__builtin_constant_p(n)) {
        // Cells are aligned to 16 bytes and as long as a multiple of that. Two halves may overlap.
        typedef long long JnZero __attribute__((vector_size(16), aligned(16)));
#define JN_ZERO_AT(at) *(volatile JnZero*)((char*)p + (at)) = (JnZero){0, 0}
        if (n <= 32) {
            JN_ZERO_AT(0);
            JN_ZERO_AT(n - 16);
        } else if (n <= 64) {
            JN_ZERO_AT(0);
            JN_ZERO_AT(16);
            JN_ZERO_AT(n - 32);
            JN_ZERO_AT(n - 16);
        } else if (n <= 1024) {
            for (size_t at = 0; at < n - 64; at += 64) {
                JN_ZERO_AT(at);
                JN_ZERO_AT(at + 16);
                JN_ZERO_AT(at + 32);
                JN_ZERO_AT(at + 48);
            }
            JN_ZERO_AT(n - 64);
            JN_ZERO_AT(n - 48);
            JN_ZERO_AT(n - 32);
            JN_ZERO_AT(n - 16);
        } else {
            void* to = p;
            size_t words = n / 8;
            __asm__ volatile("rep stosq" : "+D"(to), "+c"(words) : "a"(0) : "memory", "cc");
        }
#undef JN_ZERO_AT
        return p;
    }
#endif
    return jn_zero_cell(p, n);
}

JN_SLOW JN_SLOW_CALL static void* jn_new_slow(size_t size) {
    return jn_obj_alloc_slow(size);
}

JN_SHORT void* jn_new_any(size_t size) {
    if (__builtin_expect(size - 1 < JN_OBJ_MAX, 1)) {
        unsigned c = jn_obj_class_of(size);
        void* p = jn_cell_take(c, 0);
        if (__builtin_expect(p != NULL, 1)) return jn_cell_zero(p, jn_obj_class_size(c));
    }
    return jn_new_slow(size);
}

#if UINTPTR_MAX <= 0xffffffff
void* __jnative_calloc(uint64_t n, uint64_t size) {
    return calloc((size_t)n, (size_t)size);
}
#endif

void* __jnative_obj_alloc(uint64_t size) {
    return jn_new_any(size);
}

// Block lists need contiguous runs, not an address ordering within a block.
static void jn_obj_group_blocks(JnObjFree** cells, size_t n) {
    size_t first = jn_obj_block_of((uintptr_t)cells[0]), varying = 0;
    for (size_t i = 1; i < n; i++) varying |= first ^ jn_obj_block_of((uintptr_t)cells[i]);
    if (!varying) return;
    JnObjFree* scratch[JN_OBJ_FREE_BATCH];
    JnObjFree** src = cells;
    for (unsigned shift = 0; varying; varying >>= 8, shift += 8) {
        if (!(varying & 255)) continue;
        size_t pos[257] = {0};
        for (size_t i = 0; i < n; i++)
            pos[1 + ((jn_obj_block_of((uintptr_t)src[i]) >> shift) & 255)]++;
        for (size_t i = 1; i < 256; i++) pos[i] += pos[i - 1];
        JnObjFree** dst = src == cells ? scratch : cells;
        for (size_t i = 0; i < n; i++)
            dst[pos[(jn_obj_block_of((uintptr_t)src[i]) >> shift) & 255]++] = src[i];
        src = dst;
    }
    if (src != cells) memcpy(cells, src, n * sizeof(*cells));
}

static void jn_obj_release_chunk(JnObjClass* k, uintptr_t chunk, size_t sz) {
    size_t ci = (chunk - jn_obj_lo) / JN_HEAP_CHUNK;
    if (jn_chunk_free[ci] != JN_HEAP_CHUNK / sz || k->end == chunk + JN_HEAP_CHUNK) return;
    size_t first = (chunk - jn_obj_lo) >> JN_OBJ_BLOCK_SHIFT;
    for (size_t b = first; b < first + JN_HEAP_CHUNK / JN_OBJ_BLOCK; b++) {
        jn_obj_block_unlink(k, b);
        jn_obj_blocks[b].head = NULL;
        jn_obj_blocks[b].tail = NULL;
        jn_obj_blocks[b].n = 0;
    }
    jn_chunk_free[ci] = 0;
    size_t pg0 = (chunk - jn_obj_lo) / JN_HEAP_PAGE;
    size_t pages = JN_HEAP_CHUNK / JN_HEAP_PAGE;
    if (jn_pages_on) for (size_t pg = pg0; pg < pg0 + pages; pg++) jn_page_add(pg, 1);
    __atomic_store_n(&jn_chunk_cls[ci], (uint8_t)0, __ATOMIC_RELEASE);
    if (jn_pages_on) {
        for (size_t pg = pg0; pg < pg0 + pages; pg++) {
            __atomic_sub_fetch(&jn_page_live[pg], 1, __ATOMIC_SEQ_CST);
        }
    }
    jn_mutex_lock(&jn_heap_lock);
    if (jn_free_chunks_n == jn_free_chunks_cap) {
        size_t cap = jn_free_chunks_cap ? jn_free_chunks_cap * 2 : 64;
        uintptr_t* grown = (uintptr_t*)realloc(jn_free_chunks, cap * sizeof(uintptr_t));
        if (grown == NULL) {
            jn_mutex_unlock(&jn_heap_lock);
            __atomic_store_n(&jn_chunk_cls[ci], (uint8_t)0, __ATOMIC_RELEASE);
            return;
        }
        jn_free_chunks = grown;
        jn_free_chunks_cap = cap;
    }
    jn_free_chunks[jn_free_chunks_n++] = chunk;
    jn_mutex_unlock(&jn_heap_lock);
}

static void jn_obj_publish_cells(unsigned c, JnObjFree** cells, size_t n) {
    if (n == 0) return;
    size_t sz = jn_obj_class_size(c);
    jn_obj_group_blocks(cells, n);
    for (size_t i = 0; i < n; i++) {
        int last = i + 1 == n || jn_obj_block_of((uintptr_t)cells[i + 1]) != jn_obj_block_of((uintptr_t)cells[i]);
        // Local cells still own their page claims until the batched decrement below.
        if (!last) cells[i]->next = cells[i + 1];
    }
    JnObjClass* k = &jn_obj_cls[c];
    jn_mutex_lock(&k->lock);
    k->publishing++;
    size_t i = 0;
    while (i < n) {
        size_t blk = jn_obj_block_of((uintptr_t)cells[i]);
        size_t j = i + 1;
        while (j < n && jn_obj_block_of((uintptr_t)cells[j]) == blk) j++;
        JnObjBlock* b = &jn_obj_blocks[blk];
        if (b->n == 0) {
            b->tail = cells[j - 1];
        }
        cells[j - 1]->next = b->head;
        b->head = cells[i];
        b->n += (uint32_t)(j - i);
        jn_chunk_free[(blk << JN_OBJ_BLOCK_SHIFT) / JN_HEAP_CHUNK] += (uint32_t)(j - i);
        jn_obj_block_link(k, blk, sz);
        i = j;
    }
    jn_mutex_unlock(&k->lock);
    if (jn_pages_on) {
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
    jn_mutex_lock(&k->lock);
    k->publishing--;
    if (k->publishing == 0) {
        uintptr_t prev = 0;
        for (size_t q = 0; q < n; q++) {
            uintptr_t chunk = (uintptr_t)cells[q] & ~(JN_HEAP_CHUNK - 1);
            if (chunk == prev) continue;
            prev = chunk;
            jn_obj_release_chunk(k, chunk, sz);
        }
    }
    jn_mutex_unlock(&k->lock);
}

static void jn_obj_publish(unsigned c, size_t count) {
    JnObjFree* cells[JN_OBJ_FREE_BATCH];
    JnObjFree* p = jn_obj_local[c];
    if (p == NULL || count == 0) return;
    if (count > JN_OBJ_FREE_BATCH) count = JN_OBJ_FREE_BATCH;
    size_t n = 0;
    while (p != NULL && n < count) {
        cells[n++] = p;
        p = p->next;
    }
    jn_obj_local[c] = p;
    jn_obj_local_n[c] -= n;
    if (jn_stats_on) __atomic_add_fetch(&jn_stat_cells_published, (uint64_t)n * jn_obj_class_size(c), __ATOMIC_RELAXED);
    if (!jn_mag_put(c, cells, n)) jn_obj_publish_cells(c, cells, n);
}

static void jn_depot_trim(void) {
    for (unsigned c = 0; c < JN_OBJ_CLASSES; c++) {
        JnObjClass* k = &jn_obj_cls[c];
        size_t sz = jn_obj_class_size(c);
        jn_mutex_lock(&k->lock);
        size_t keep = k->depot_n - k->depot_low;
        JnObjMag* spare = NULL;
        if (k->depot_low != 0) {
            if (keep == 0) {
                spare = k->depot;
                __atomic_store_n(&k->depot, (JnObjMag*)NULL, __ATOMIC_RELAXED);
            } else {
                JnObjMag* last = k->depot;
                for (size_t i = 1; i < keep; i++) last = last->next;
                spare = last->next;
                last->next = NULL;
            }
            for (JnObjMag* m = spare; m != NULL; m = m->next) k->depot_bytes -= m->n * sz;
        }
        k->depot_n = keep;
        k->depot_low = keep;
        JnObjMag* unused = k->empty;
        k->empty = NULL;
        jn_mutex_unlock(&k->lock);
        while (spare != NULL) {
            JnObjMag* next = spare->next;
            jn_obj_publish_cells(c, spare->cells, spare->n);
            free(spare);
            spare = next;
        }
        while (unused != NULL) {
            JnObjMag* next = unused->next;
            free(unused);
            unused = next;
        }
    }
}

#define JN_CHECK_QUARANTINE ((size_t)1 << 18)
#define JN_CHECK_SPAN       ((uintptr_t)1 << 20)

static int             jn_check_set;
#define jn_check_on JN_DIAG(jn_check_set)
static uintptr_t       jn_poison;
static __thread void** jn_check_ring;
static __thread size_t jn_check_pos;

__attribute__((constructor)) static void jn_check_start(void) {
    if (getenv("JN_RC_CHECK") == NULL) return;
    char* region = (char*)jn_vm_reserve((size_t)JN_CHECK_SPAN);
    if (region == NULL) return;
    jn_poison = (uintptr_t)region + JN_CHECK_SPAN / 2;
    jn_check_set = 1;
    jn_diag = 1;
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

JN_SLOW __attribute__((noinline)) void jn_obj_free_slow(void* p) {
    if (jn_check_on) {
        jn_check_free(p);
        return;
    }
    if (jn_stats_on && jn_obj_in_heap(p)) {
        size_t sz = jn_obj_usable_size(p);
        __atomic_add_fetch(jn_obj_collector ? &jn_stat_frees_collector : &jn_stat_frees_mutator, sz, __ATOMIC_RELAXED);
    }
    jn_obj_release(p);
}

// Bound retained bytes per size class, including large, rarely reused cells.
JN_SLOW __attribute__((noinline)) void jn_obj_recycle_limit(unsigned c) {
    size_t sz = jn_obj_class_size(c);
    size_t per_class = jn_obj_collector ? JN_OBJ_LOCAL_STEP : JN_OBJ_LOCAL_BYTES;
    size_t cap = jn_obj_collector ? 4 * JN_OBJ_LOCAL_STEP : JN_OBJ_LOCAL_TOTAL;
    size_t keep = per_class / sz;
    if (keep < 4) keep = 4;
    size_t batch = keep / 2 < JN_OBJ_FREE_BATCH ? keep / 2 : JN_OBJ_FREE_BATCH;
    size_t total = 0;
    for (unsigned i = 0; i < JN_OBJ_CLASSES; i++) total += jn_obj_local_n[i] * jn_obj_class_size(i);
    while (jn_obj_local_n[c] > 0 && (jn_obj_local_n[c] >= keep || total > cap)) {
        size_t before = jn_obj_local_n[c];
        jn_obj_publish(c, batch);
        size_t gone = before - jn_obj_local_n[c];
        if (gone == 0) break;
        total -= gone * sz;
    }
    size_t step = JN_OBJ_LOCAL_STEP / sz;
    if (step < 16) step = 16;
    size_t limit = jn_obj_local_n[c] + step;
    if (limit > keep) limit = keep;
    if (limit <= jn_obj_local_n[c]) limit = jn_obj_local_n[c] + 1;
    jn_obj_free_limit[c] = (uint32_t)limit;
}

// Collectors can fill the magazine directly, avoiding a second walk through cold cells.
JN_SLOW __attribute__((noinline)) JnObjMag* jn_dead_mag_open(unsigned c) {
    size_t full = JN_OBJ_LOCAL_STEP / 2 / jn_obj_class_size(c);
    if (full < JN_MAG_MIN) return NULL;
    jn_dead_mag_full[c] = full < JN_OBJ_FREE_BATCH ? full : JN_OBJ_FREE_BATCH;
    JnObjMag* m = (JnObjMag*)malloc(sizeof(JnObjMag));
    if (m != NULL) m->n = 0;
    jn_dead_mag[c] = m;
    return m;
}

JN_SLOW __attribute__((noinline)) void jn_dead_mag_close(unsigned c) {
    JnObjClass* k = &jn_obj_cls[c];
    JnObjMag* m = jn_dead_mag[c];
    size_t bytes = m->n * jn_obj_class_size(c);
    if (jn_stats_on) __atomic_add_fetch(&jn_stat_cells_published, (uint64_t)bytes, __ATOMIC_RELAXED);
    jn_mutex_lock(&k->lock);
    int kept = k->depot_bytes + bytes <= JN_OBJ_DEPOT_BYTES;
    if (kept) {
        jn_mag_publish_locked(k, m, bytes);
        m = k->empty;
        if (m != NULL) k->empty = m->next;
    }
    jn_mutex_unlock(&k->lock);
    if (!kept) jn_obj_publish_cells(c, m->cells, m->n);
    if (m != NULL) m->n = 0;
    jn_dead_mag[c] = m;
}

static inline void jn_obj_push_local(void* p, unsigned c) {
    jn_obj_tag_free(p, jn_obj_class_size(c));
    if (jn_obj_collector) {
        JnObjMag* m = jn_dead_mag[c];
        if (m == NULL) m = jn_dead_mag_open(c);
        if (m != NULL) {
            m->cells[m->n++] = (JnObjFree*)p;
            if (m->n == jn_dead_mag_full[c]) jn_dead_mag_close(c);
            return;
        }
    }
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
    if (cls == JN_CHUNK_BLOCKS) {
        JN_POISON(p, jn_obj_usable_size(p));
        jn_block_free(p);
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

#define JN_LAZY_CYCLES 1
_Static_assert(JN_LAZY_CYCLES || JN_ARR_PREFIXED, "edge tracking needs the array prefix");
static int              jn_cc_scan;
static int              jn_cc_full;
static size_t           jn_cc_pending;
static uint64_t         jn_stat_cc_rounds, jn_stat_cc_full, jn_stat_cc_visited, jn_stat_cc_freed;
static jn_mutex_t       jn_cc_park_lock = JN_MUTEX_INITIALIZER;
static void**           jn_cc_parked;
static size_t           jn_cc_parked_n, jn_cc_parked_cap;
static __thread int     jn_recon_active;

JN_SLOW __attribute__((noinline)) int jn_cc_park(void* p) {
    if (jn_recon_active || jn_obj_collector || !jn_obj_in_heap(p)) return 0;
    jn_mutex_lock(&jn_cc_park_lock);
    int park = __atomic_load_n(&jn_cc_scan, __ATOMIC_RELAXED);
    if (park) {
        if (jn_cc_parked_n == jn_cc_parked_cap) {
            size_t cap = jn_cc_parked_cap == 0 ? 1024 : jn_cc_parked_cap * 2;
            void** grown = (void**)realloc(jn_cc_parked, cap * sizeof(void*));
            if (grown == NULL) {
                fprintf(stderr, "jnative: out of memory deferring frees during a cycle scan\n");
                abort();
            }
            jn_cc_parked = grown;
            jn_cc_parked_cap = cap;
        }
        jn_cc_parked[jn_cc_parked_n++] = p;
    }
    jn_mutex_unlock(&jn_cc_park_lock);
    return park;
}

static void** jn_cc_unpark(size_t* n) {
    jn_mutex_lock(&jn_cc_park_lock);
    void** parked = jn_cc_parked;
    *n = jn_cc_parked_n;
    jn_cc_parked = NULL;
    jn_cc_parked_n = jn_cc_parked_cap = 0;
    __atomic_store_n(&jn_cc_scan, 0, __ATOMIC_SEQ_CST);
    jn_mutex_unlock(&jn_cc_park_lock);
    return parked;
}

static inline void jn_obj_free(void* p) {
    if (__builtin_expect(__atomic_load_n(&jn_cc_scan, __ATOMIC_ACQUIRE), 0) && jn_cc_park(p)) return;
#if !JN_ASAN
    if (__builtin_expect(!jn_diag && jn_obj_in_heap(p) && jn_in_block(p), 1)) {
        jn_block_free(p);
        return;
    }
#endif
    jn_obj_free_slow(p);
}

static int jn_main_exiting;

static void jn_obj_thread_exit(void) {
    if (__atomic_load_n(&jn_main_exiting, __ATOMIC_ACQUIRE)) return;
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
        if (jn_obj_mag[c] != NULL) {
            jn_obj_publish_cells(c, jn_obj_mag[c]->cells, jn_obj_mag[c]->n);
            free(jn_obj_mag[c]);
            jn_obj_mag[c] = NULL;
        }
        if (jn_dead_mag[c] != NULL) {
            jn_obj_publish_cells(c, jn_dead_mag[c]->cells, jn_dead_mag[c]->n);
            free(jn_dead_mag[c]);
            jn_dead_mag[c] = NULL;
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

static void jn_frame_arena_mark(void);

void* __jnative_stack_alloc(uint64_t size) {
    size = (size + 15) & ~(size_t)15;
    if (size == 0) size = 16;
    if (size > JN_HEAP_CHUNK) {
        fprintf(stderr, "jnative: stack object of %zu bytes exceeds the frame arena chunk\n", size);
        abort();
    }
    jn_frame_arena_mark();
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

void __jnative_free_plain(void* p) {
    if (p == NULL) return;
    uintptr_t addr = (uintptr_t)p;
    if (jnative_static_low != 0 && jnative_static_high != 0
        && addr >= jnative_static_low && addr < jnative_static_high) return;
    jn_obj_free(p);
}

typedef void (*jnative_destructor_fn)(void*);
static jnative_destructor_fn jnative_destructor_for(void* key);
static int jn_rc_managed_array(void* p);

int32_t __jnative_release_owner(void* p) {
    if (p == NULL) return 0;
    if (jn_rc_managed_array(p)) {
        jn_rc_static_drop(p);
        return 0;
    }
    return 1;
}

int32_t __jnative_release_owner_object(void* p) {
    return p != NULL;
}

void __jnative_free_owned(void* p) {
    if (__jnative_release_owner(p)) __jnative_free(p);
}

static void jnative_free_array_rc(void* arr);
static void jnative_rc_release_fields(void* obj);
static uint32_t* jn_rc_word_locked(void* p);
static void jn_spin_lock(int* lock);
static void jn_spin_unlock(int* lock);

// A round has to look at this object when it dies.
static void jn_special_note(void* p) {
    if (!jn_obj_in_heap(p) || !jn_in_block(p)) return;
    uintptr_t a = (uintptr_t)p;
    __atomic_fetch_or(&jn_blocks[(a - jn_obj_lo) >> JN_OBJ_BLOCK_SHIFT].special[jn_cell_word(a)], jn_cell_bit(a), __ATOMIC_SEQ_CST);
}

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
    // The shared empty arrays belong to nobody.
    if (*(int32_t*)((char*)p + JAVA_ARR_LENGTH_OFFSET) <= 0) return;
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
// Belongs to a frame. What it refers to is not counted: snapshots take it along with the stack.
#define JN_RC_PRIVATE   0x40000000u
#define JN_RC_CYCLIC    0x20000000u
#define JN_RC_ZCT       0x10000000u
#define JN_RC_IMMORTAL  0x08000000u
// Frame objects are never counted.
#define JN_RC_STACK     (JN_RC_PRIVATE | JN_RC_IMMORTAL)
#define JN_RC_SEEN      0x04000000u
#define JN_RC_TOUCHED   0x02000000u
#define JN_RC_INCD      0x01000000u
#define JN_RC_OLD       0x00800000u
// Not counted by frame objects and other young ones: see jnative_runtime/arb/young.c.
#define JN_RC_YOUNG     0x00400000u
// Only with JN_RC_YOUNG: it does not live in a block.
#define JN_RC_LISTED    JN_RC_OLD
// Stores into the object take no count: see jnative_runtime/arb/log.c. The threads use the two in turns.
#define JN_RC_LOG_A     0x00200000u
#define JN_RC_LOG_B     0x00100000u
#define JN_RC_LOGS      (JN_RC_LOG_A | JN_RC_LOG_B)
#define JN_RC_COUNT     0x000fffffu

static __thread void**  jn_zct;
static __thread size_t  jn_zct_n;
static __thread int     jn_quiet;
static __thread size_t  jn_zct_cap;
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
    if (__builtin_expect((jn_zct_n & 1023) == 0, 0)) __atomic_store_n(&jn_quiet, 0, __ATOMIC_RELAXED);
    if (jn_stats_on) __atomic_add_fetch(&jn_stat_zct_pushes, 1, __ATOMIC_RELAXED);
}

// Frame objects. The bit never changes behind the owner's back, so a plain load is enough.
static inline __attribute__((always_inline)) int jn_owned(void* self) {
    return self != NULL && (*jn_obj_rc_word(self) & JN_RC_PRIVATE) != 0;
}

static inline __attribute__((always_inline)) int jn_is_young(uint32_t w) {
    return (w & (JN_RC_YOUNG | JN_RC_ZCT | JN_RC_PRIVATE | JN_RC_RETIRED)) == (JN_RC_YOUNG | JN_RC_ZCT);
}

// Set while a round looks for the living young objects.
JN_LINE(int, jn_young_marking, 0);
#define jn_young_marking (jn_young_marking_line.v)
static inline uint32_t jn_log_bit(uint64_t epoch) {
    return epoch & 2 ? JN_RC_LOG_B : JN_RC_LOG_A;
}
/* Storing into an object takes no more than the store if its header has one of these bits. While a round
 * looks for the living, that is so only for frame objects. */
#define JN_PLAIN_MARKING JN_RC_PRIVATE
JN_LINE(uint32_t, jn_plain_mask, JN_RC_PRIVATE | JN_RC_YOUNG | JN_RC_LOG_B);
#define jn_plain_mask (jn_plain_mask_line.v)

static inline int jn_young_alive(void* v) {
    uint32_t w = __atomic_load_n(jn_obj_rc_word(v), __ATOMIC_ACQUIRE);
    return w & JN_RC_LISTED ? (w & JN_RC_SEEN) != 0 : jn_marked(v);
}

// Whether this was the first to mark it.
static inline int jn_young_claim(void* v, uint32_t w) {
    if (w & JN_RC_LISTED) return !(__atomic_fetch_or(jn_obj_rc_word(v), JN_RC_SEEN, __ATOMIC_SEQ_CST) & JN_RC_SEEN);
    return jn_mark(v);
}
static jn_mutex_t jn_young_lock = JN_MUTEX_INITIALIZER;
/* What the program shades during a round. A thread reserves a place first and fills it afterwards, so
 * nobody waits for a lock. From JN_SHADE_CLOSED on the round takes no more. */
#define JN_SHADE_PLACES 65536
#define JN_SHADE_CLOSED (SIZE_MAX / 4)
#define JN_SHADE_NOTHING ((jn_ref_t)1)
JN_LINE(size_t, jn_shade_n, JN_SHADE_CLOSED);
#define jn_shade_n (jn_shade_n_line.v)
static jn_ref_t   jn_shade_places[JN_SHADE_PLACES];
static jn_mutex_t jn_shade_more_lock = JN_MUTEX_INITIALIZER;
static void**     jn_shade_more;    /* what no longer had a place */
static size_t     jn_shade_more_n, jn_shade_more_cap;

JN_SLOW __attribute__((cold,noinline)) void jn_shade_add_more(void* v) {
    jn_mutex_lock(&jn_shade_more_lock);
    if (jn_shade_more_n == jn_shade_more_cap) {
        size_t cap = jn_shade_more_cap == 0 ? 1024 : jn_shade_more_cap * 2;
        void** grown = (void**)realloc(jn_shade_more, cap * sizeof(void*));
        if (grown == NULL) {
            fprintf(stderr, "jnative: out of memory growing the list of shaded objects\n");
            abort();
        }
        jn_shade_more = grown;
        jn_shade_more_cap = cap;
    }
    jn_shade_more[jn_shade_more_n++] = v;
    jn_mutex_unlock(&jn_shade_more_lock);
}

JN_SLOW JN_REF_SLOW void jn_young_shade_slow(void* v) {
    if (!jn_obj_in_heap(v)) return;
    uint32_t w = __atomic_load_n(jn_obj_rc_word(v), __ATOMIC_ACQUIRE);
    int young = jn_is_young(w);
    if ((w & (JN_RC_PRIVATE | JN_RC_IMMORTAL | JN_RC_RETIRED)) || (young && jn_young_alive(v))) return;
    size_t place = __atomic_fetch_add(&jn_shade_n, 1, __ATOMIC_SEQ_CST);
    if (place >= JN_SHADE_CLOSED) {
        // The last objects are being traced. The reference must not go before that is done.
        if (__atomic_load_n(&jn_young_marking, __ATOMIC_SEQ_CST)) {
            jn_mutex_lock(&jn_young_lock);
            jn_mutex_unlock(&jn_young_lock);
        }
        return;
    }
    // Marked only with a place reserved: a round that sees the mark also sees that something is to come.
    int known = young && !jn_young_claim(v, w);
    if (place < JN_SHADE_PLACES)
        __atomic_store_n(&jn_shade_places[place], known ? JN_SHADE_NOTHING : jn_encode(v), __ATOMIC_RELEASE);
    else jn_shade_add_more(known ? NULL : v);
}

static inline __attribute__((always_inline)) void jn_young_shade(void* v) {
    if (__builtin_expect(__atomic_load_n(&jn_young_marking, __ATOMIC_SEQ_CST), 0) && v != NULL) jn_young_shade_slow(v);
}

// A round finds the young objects that are counted by these notes.
static void jn_counted_note(void* v) {
    uintptr_t a = (uintptr_t)v;
    uint64_t* word = &jn_blocks[(a - jn_obj_lo) >> JN_OBJ_BLOCK_SHIFT].counted[jn_cell_word(a)];
    if (!(__atomic_load_n(word, __ATOMIC_SEQ_CST) & jn_cell_bit(a))) __atomic_fetch_or(word, jn_cell_bit(a), __ATOMIC_SEQ_CST);
}

/* Follows every new count; w is the header before it. Not only the first count notes the object: whoever took
 * that one may still be on the way to the note while a round already looks for it. */
static inline __attribute__((always_inline)) void jn_counted(void* v, uint32_t w) {
    if ((w & (JN_RC_YOUNG | JN_RC_LISTED)) == JN_RC_YOUNG) jn_counted_note(v);
}

JN_SLOW JN_REF_SLOW void jn_edge_inc(void* v);

static int jn_recon_held(void* p) {
    if (jn_recon_set == NULL) return 1;
    p = jn_root_key(p);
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
#define JN_RC_HOLDS_REFS 16
#define JN_RC_SOFT      32
#define JN_RC_IS_ARRAY  64
#define JN_RC_HAS_WEAK  256
#define JN_RC_LIGHT     512     /* the death of a young object takes nothing but freeing the cell */
#define JN_RC_SLOTS     262144
#define JN_WEAK_BUCKETS 65536

typedef struct {
    int32_t          offset;
    int32_t          flags;
    void*            mirror;    /* the class object, once somebody asked for it */
    const int32_t*   fields;
    const int32_t*   weak;
    size_t           size;
    const int32_t*   acyclic;
    const int32_t*   edges;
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
static JnRcInfo   jn_rc_plain = { .offset = -1 };
static JnRcInfo   jn_rc_plain_array = { .offset = -1, .flags = JN_RC_IS_ARRAY };
static JnRcInfo   jn_rc_plain_ref_array = { .offset = -1, .flags = JN_RC_IS_ARRAY | JN_RC_HOLDS_REFS | JN_RC_REF_ARRAY };
static JnWeakNode* jn_weak[JN_WEAK_BUCKETS];
#define JN_WEAK_STRIPES 256
static jn_mutex_t jn_weak_locks[JN_WEAK_STRIPES] = { [0 ... JN_WEAK_STRIPES - 1] = JN_MUTEX_INITIALIZER };

static inline void jn_spin_pause(unsigned attempt) {
    if (attempt < 32) {
#if defined(__x86_64__) || defined(__i386__)
        __builtin_ia32_pause();
        return;
#elif defined(__aarch64__) || defined(__arm__)
        __asm__ volatile("yield");
        return;
#elif defined(__riscv)
        __asm__ volatile(".insn i 0x0F, 0, x0, x0, 0x010");
        return;
#elif defined(__powerpc64__)
        __asm__ volatile("or 1, 1, 1\n\tor 2, 2, 2");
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

// Arrays and objects have their header at the same place.
_Static_assert(OBJECT_RC_OFFSET == JAVA_ARR_RC_OFFSET, "common RC header");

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

static inline __attribute__((always_inline)) JnRcInfo* jn_rc_info(void* key);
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
    return addr >= jnative_static_low && addr < jnative_static_high;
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

static int jn_rc_offset_weak(JnRcInfo* info, int64_t offset);

static int jn_rc_offset_edge(JnRcInfo* info, int32_t off) {
    if ((info->flags & JN_RC_REFERENCE) && off == JN_OFF(Reference_referent)) return 0;
    if (jn_rc_offset_weak(info, off)) return 0;
    for (int32_t i = 1; info->acyclic != NULL && i <= info->acyclic[0]; i++) if (info->acyclic[i] == off) return 0;
    return 1;
}

static const int32_t* jn_rc_edge_fields(JnRcInfo* info) {
    if (!(info->flags & JN_RC_ARB) || info->fields == NULL) return NULL;
    int32_t* edges = (int32_t*)malloc(((size_t)info->fields[0] + 1) * sizeof(int32_t));
    if (edges == NULL) {
        fprintf(stderr, "jnative: out of memory describing an object layout\n");
        abort();
    }
    edges[0] = 0;
    for (int32_t i = 1; i <= info->fields[0]; i++) {
        if (jn_rc_offset_edge(info, info->fields[i])) edges[++edges[0]] = info->fields[i];
    }
    return edges;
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
        // Listed are arrays with one and two dimensions; those with more are like those with two (RefCountPlan.isTrackedArray).
        const char* two = m->cname;
        while (two[0] == '[' && two[1] == '[' && two[2] == '[') two++;
        if (jn_rc_symbol(symbol, sizeof(symbol), "__jnative_arbarray_", two) && jn_rc_sym(symbol) != NULL) {
            flags |= JN_RC_ARB | JN_RC_REF_ARRAY;
        }
        int refs = m->cname[0] == '[' && (m->cname[1] == 'L' || m->cname[1] == '[');
        if (flags == 0) return refs ? &jn_rc_plain_ref_array : &jn_rc_plain_array;
        JnRcInfo* info = (JnRcInfo*)calloc(1, sizeof(JnRcInfo));
        if (info == NULL) return refs ? &jn_rc_plain_ref_array : &jn_rc_plain_array;
        info->offset = -1;
        info->flags = flags | JN_RC_IS_ARRAY | JN_RC_HOLDS_REFS;
        return info;
    }
    JNativeVTable* vt = (JNativeVTable*)key;
    if (vt->name == NULL) return &jn_rc_plain;
    JnRcInfo* info = (JnRcInfo*)calloc(1, sizeof(JnRcInfo));
    if (info == NULL) return &jn_rc_plain;
    info->offset = -1;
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
    if (info->offset >= 0 && info->weak == NULL && !(info->flags & JN_RC_REFERENCE)) info->flags |= JN_RC_LIGHT;
    info->edges = jn_rc_edge_fields(info);
    return info;
}

static void jn_rc_info_free(JnRcInfo* info) {
    if (info == &jn_rc_plain || info == &jn_rc_plain_array || info == &jn_rc_plain_ref_array) return;
    free((void*)info->edges);
    free(info);
}

static JnRcInfo* jn_rc_info_slow(void* key);
JN_LINE(void*, jn_rc_class_vt, 0);
#define jn_rc_class_vt (jn_rc_class_vt_line.v)
#define JN_RC_MCACHE 1024
// All mirrors lie in [lo, lo + span]. Covers everything until the set is built.
static struct { uintptr_t lo, span; } jnative_mirror_range = { 0, UINTPTR_MAX };

static inline __attribute__((always_inline)) int jnative_maybe_mirror(const void* p) {
    uintptr_t span = __atomic_load_n(&jnative_mirror_range.span, __ATOMIC_ACQUIRE);
    return (uintptr_t)p - __atomic_load_n(&jnative_mirror_range.lo, __ATOMIC_RELAXED) <= span;
}
static uint64_t jn_stat_layout_queries, jn_stat_layout_misses;
#define JN_STAT_INC(v) do { if (jn_stats_on) __atomic_add_fetch(&(v), 1, __ATOMIC_RELAXED); } while (0)

// Class names belong to stable mirrors/vtables. Never retain the allocation itself.
static const char* jn_arb_cls(void* obj);
enum { JN_BIRTH, JN_EDGE, JN_DESTROY, JN_EVENTS };
struct JnClassStats {
    const char* name;
    uint64_t count[JN_EVENTS], reported;
};
#define JN_CLASS_CAP 65536
#define jn_classes JN_DIAG(jn_class_table)
static uint64_t jn_class_dropped;

static void jn_class_event(void* obj, unsigned event) {
    const char* name = jn_arb_cls(obj);
    size_t i = ((uintptr_t)name >> 3) & (JN_CLASS_CAP - 1);
    for (size_t n = 0; n < JN_CLASS_CAP; n++, i = (i + 1) & (JN_CLASS_CAP - 1)) {
        JnClassStats* entry = &jn_classes[i];
        const char* key = __atomic_load_n(&entry->name, __ATOMIC_ACQUIRE);
        if (!key && __atomic_compare_exchange_n(&entry->name, &key, name, 0,
                                                __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) key = name;
        if (key == name) {
            __atomic_add_fetch(&entry->count[event], 1, __ATOMIC_RELAXED);
            return;
        }
    }
    JN_STAT_INC(jn_class_dropped);
}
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

JN_SLOW __attribute__((noinline)) JnRcInfo* jn_rc_fill_layout(void* key, size_t slot) {
    JN_STAT_INC(jn_stat_layout_misses);
    JnRcInfo* info = jn_rc_info_miss(key);
    jn_rc_mcache[slot].info = info;
    jn_rc_mcache[slot].key = key;
    return info;
}

static inline __attribute__((always_inline)) JnRcInfo* jn_rc_info(void* key) {
    // Both vtables and array mirrors are stable class identities. A hit
    // avoids decoding the class of the key and following its cache pointer.
    if (key == NULL) return &jn_rc_plain;
    if (__builtin_expect(!jnative_maybe_mirror(key), 1)) {
        JnRcInfo* info = (JnRcInfo*)__atomic_load_n(&((JNativeVTable*)key)->rc_cache, __ATOMIC_ACQUIRE);
        if (__builtin_expect(info != NULL, 1)) return info;
    }
    uintptr_t addr = (uintptr_t)key;
    size_t slot = ((addr >> 4) ^ (addr >> 12)) & (JN_RC_MCACHE - 1);
    JN_STAT_INC(jn_stat_layout_queries);
    if (__builtin_expect(jn_rc_mcache[slot].key == key, 1)) return jn_rc_mcache[slot].info;
    return jn_rc_fill_layout(key, slot);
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
            if (info != existing) jn_rc_info_free(info);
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

static inline __attribute__((always_inline)) JnRcInfo* jn_rc_of(void* p) {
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

static inline int jn_rc_ref_cyclic(JnRcRef* r) {
    return r->word != NULL && (r->info->flags & JN_RC_ARB) != 0
        && (__atomic_load_n(r->word, __ATOMIC_ACQUIRE) & JN_RC_CYCLIC) != 0;
}

static inline int jn_rc_ref_tracked(JnRcRef* r) {
    return !JN_LAZY_CYCLES && jn_rc_ref_cyclic(r);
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
            __atomic_store_n(link, node->next, __ATOMIC_RELEASE);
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
    // The caller holds the referent, so it cannot be found dead before the flag is visible.
    JnRcInfo* info = jn_rc_of(referent);
    if (!(__atomic_load_n(&info->flags, __ATOMIC_RELAXED) & JN_RC_HAS_WEAK))
        __atomic_fetch_or(&info->flags, JN_RC_HAS_WEAK, __ATOMIC_SEQ_CST);
    jn_special_note(referent);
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
                __atomic_store_n(link, item->next, __ATOMIC_RELEASE);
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
        if (jn_is_young(w)) {
            jn_young_shade(p);
            return 1;
        }
        if (w & (JN_RC_SEEN | JN_RC_STACK | JN_RC_IMMORTAL)) return 1;
        if (__atomic_compare_exchange_n(word, &w, w | JN_RC_SEEN, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)) return 1;
    }
}

static inline void* jn_weak_load_quiet(void* slot);

void* __jnative_weak_load_ref(void* slot, void** hold) {
    void* quiet = jn_weak_load_quiet(slot);
    if (__builtin_expect(quiet != NULL, 1)) {
        if (hold != NULL) jn_hold_assign(hold, quiet);
        return quiet;
    }
    jn_mutex_t* a;
    jn_mutex_t* b;
    void* value = jn_weak_lock_slot((jn_ref_t*)slot, NULL, &a, &b);
    if (value != NULL && !jn_rc_mark_seen(value)) value = NULL;
    jn_weak_unlock2(a, b);
    if (hold != NULL) jn_hold_assign(hold, value);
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
    __jnative_rc_store_ref(slot, x, obj);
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

static void jn_life_inc(void* p) {
    JnLife* life = jn_life_for(p, NULL);
    if (!life) return;
    __atomic_add_fetch(&life->inc, 1, __ATOMIC_RELAXED);
    JnRcInfo* info = jn_rc_of(p);
    if (info && (info->flags & JN_RC_IS_ARRAY)) p = jn_array_base(p);
    size_t cell = ((uintptr_t)p - jn_obj_lo) >> 4;
    uint64_t* page = __atomic_load_n(&jn_birth[cell / JN_BIRTH_PAGE], __ATOMIC_ACQUIRE);
    uint64_t born = page ? __atomic_load_n(&page[cell % JN_BIRTH_PAGE], __ATOMIC_RELAXED) : 0;
    if (born && (uint16_t)born != jn_life_self()) __atomic_add_fetch(&life->foreign, 1, __ATOMIC_RELAXED);
}

typedef void (*jn_ref_fn)(void* ctx, void* v);

static inline __attribute__((always_inline)) void jn_each_ref(void* o, jn_ref_fn fn, void* ctx) {
    JnRcInfo* info = jn_rc_info(jn_obj_class(o));
    if (info->flags & JN_RC_HOLDS_REFS) {
        int32_t len = *(int32_t*)((char*)o + JAVA_ARR_LENGTH_OFFSET);
        jn_ref_t* slots = jn_arr_slots(o);
        for (int32_t i = 0; i < len; i++) {
            void* v = jn_decode(slots[i]);
            if (v != NULL && v != o) fn(ctx, v);
        }
    } else if (info->fields != NULL) {
        for (int32_t i = 1; i <= info->fields[0]; i++) {
            void* v = jn_ref_get((char*)o + info->fields[i]);
            if (v != NULL && v != o) fn(ctx, v);
        }
    }
}

static int jn_rc_word_inc(void* p, uint32_t* word) {
    uint32_t w = __atomic_load_n(word, __ATOMIC_RELAXED);
    for (;;) {
        if (w & (JN_RC_STACK | JN_RC_IMMORTAL)) return 1;
        if (w & JN_RC_RETIRED) return 0;
        int saturated = (w & JN_RC_COUNT) == JN_RC_COUNT;
        uint32_t next = saturated ? w | JN_RC_IMMORTAL : (w + 1) | JN_RC_INCD;
        if (__atomic_compare_exchange_n(word, &w, next, 1, __ATOMIC_SEQ_CST, __ATOMIC_RELAXED)) {
            jn_counted(p, w);
            if (jn_birth && !saturated) jn_life_inc(p);
            return saturated ? 1 : 2;
        }
    }
}

#include "jnative_runtime/arb/arb.h"
static void jn_rc_release_known(void* p, JnRcInfo* info);

static int jn_rc_claim_zero(void* p, uint32_t* word) {
    uint32_t w = __atomic_load_n(word, __ATOMIC_SEQ_CST);
    for (;;) {
        if (w & (JN_RC_COUNT | JN_RC_STACK | JN_RC_IMMORTAL | JN_RC_RETIRED | JN_RC_ZCT)) return 0;
        if (!jn_recon_active || (w & (JN_RC_SEEN | JN_RC_TOUCHED | JN_RC_LOGS)) || jn_recon_held(p)) {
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

static void jn_rc_dec_unshaded(void* p, JnRcRef* r) {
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
                int root = JN_LAZY_CYCLES && !(next & JN_RC_ZCT) && jn_rc_ref_cyclic(r);
                if (root) next |= JN_RC_ZCT;
                if (!jn_rc_commit_drop(word, &w, next, life)) continue;
                if (root) jn_zct_append(p);
                return;
            }
        } else {
            next = w;
        }
        if (next & JN_RC_ZCT) {
            if (next == w || jn_rc_commit_drop(word, &w, next, life)) return;
            continue;
        }
        if (jn_recon_active && !(next & (JN_RC_SEEN | JN_RC_TOUCHED | JN_RC_LOGS)) && !jn_recon_held(p)) {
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

static void jn_rc_dec_ref(void* p, JnRcRef* r) {
    if (jn_recon_active) {
        jn_rc_dec_unshaded(p, r);
        return;
    }
    jn_young_shade(p);
    jn_rc_dec_unshaded(p, r);
}

static void jn_rc_dec_now(void* p) {
    JnRcRef r;
    if (jn_rc_get(p, &r)) jn_rc_dec_ref(p, &r);
}

void __jnative_rc_inc(void* p) {
    if (p != NULL) jn_rc_inc_locked(p);
}

void __jnative_rc_pin(void* p) {
    uint32_t* word = p == NULL ? NULL : jn_rc_word_locked(p);
    if (word == NULL || (__atomic_load_n(word, __ATOMIC_RELAXED) & JN_RC_IMMORTAL)) return;
    uint32_t w = __atomic_fetch_or(word, JN_RC_IMMORTAL, __ATOMIC_SEQ_CST);
    if ((w & (JN_RC_YOUNG | JN_RC_LISTED)) == JN_RC_YOUNG) jn_counted_note(p);
}

static __thread uintptr_t jn_stack_lo;
static __thread uintptr_t jn_stack_hi;
static __thread struct JnFiber* jn_fiber_self;    /* the stack of the virtual thread that runs here, or NULL */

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

#define JN_HOLD_CHUNK 32768

typedef struct JnHoldChunk {
    void**              slots;
    size_t              cap;
    void**              top;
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

#define JN_FRAME_NATIVE 1u
#define JN_FRAME_DROPS  2u
#define JN_FRAME_PINS   4u
#define JN_FRAME_ARENA  8u
#define JN_FRAME_CHUNK  16u

typedef struct {
    void**       top;
    uint32_t     flags;
    JnStackDrop* drops;
    void**       pinned;
    int32_t      pinned_n;
    int32_t      pinned_cap;
    void*        arena;
    uintptr_t    arena_top;
    JnHoldChunk* chunk;
} JnHoldFrame;

#define JN_SAVED_REGS  64
#define JN_CALLEE_REGS 18  /* the most that a processor has: jn_save_regs */
#define JN_TS_RUNNING  0
#define JN_TS_NATIVE   1
#define JN_TS_SCANNING 2
#define JN_ZCT_BATCH   65536
#define JN_ZCT_HANDOFF 4096
#define JN_ZCT_LIMIT   (16 * JN_ZCT_BATCH)
#define JN_FRESH_LIMIT ((size_t)128 << 20)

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
    void***              top_pp;
    JnHoldChunk**        cur_pp;
    void**               exc_pp;
    int*                 quiet_p;
    JnCursor*            cursors;
    struct JnLogChunk**  log_pp;
    JnArena**            arena_pp;
    JnArena**            arena_cur_pp;
    JnFrameList**        lists_pp;
    JnHoldFrame**        frames_pp;
    int*                 frames_n_p;
    uintptr_t            stack_from;
    uintptr_t            stack_to;
    uintptr_t            regs[JN_SAVED_REGS];
#ifdef JN_HOTCODE
    struct JnReloadThread* reload_p;
#endif
} JnHoldThread;

#ifdef JN_HOTCODE
/* Which generation of hot-reloaded code the thread runs, and the old frame that keeps it from moving on. */
typedef struct JnReloadThread {
    uint32_t         generation;
    const uintptr_t* blocked_at;
    uintptr_t        blocked_by;
    struct JnHusk*   husks;
    uint32_t         husk_count, husk_cap;
} JnReloadThread;
static __thread JnReloadThread jn_reload_thread;

/* A frame whose loop goes on in newer code and that only waits to pass on the result. */
typedef struct JnHusk {
    const uintptr_t* at;       /* where the return address into it lies */
    const uintptr_t* back;     /* where its own return address lies */
} JnHusk;

/* An exception has removed the frames below "stack". */
static inline void jn_husks_cut(const void* stack) {
    JnReloadThread* t = &jn_reload_thread;
    while (__builtin_expect(t->husk_count > 0, 0) && (const void*)t->husks[t->husk_count - 1].at < stack) t->husk_count--;
}

static void jn_husks_free(void) {
    free(jn_reload_thread.husks);
    jn_reload_thread.husks = NULL;
    jn_reload_thread.husk_count = jn_reload_thread.husk_cap = 0;
}
#else
#define jn_husks_cut(stack) ((void)0)
#endif

/* A round asks all threads for something twice, and each time this grows by one. An odd number only wants
 * to know that they have seen it: from then on they shade. An even one asks for their snapshot. */
JN_LINE(uint64_t, jn_epoch, 2);
#define jn_epoch (jn_epoch_line.v)
// A round costs every thread a snapshot, but its objects should still be in the cache.
#define JN_ZCT_SHARE   8192
#define JN_ZCT_FEEDS   1024
static size_t            jn_zct_feeders;
static __thread uint64_t jn_fed_epoch;
static __thread size_t   jn_fed_n;

static inline size_t jn_zct_start(void) {
    size_t n = __atomic_load_n(&jn_zct_feeders, __ATOMIC_RELAXED);
    return n >= JN_ZCT_BATCH / JN_ZCT_SHARE ? JN_ZCT_BATCH : n > 1 ? n * JN_ZCT_SHARE : JN_ZCT_SHARE;
}

static void jn_zct_fed(size_t n) {
    uint64_t epoch = __atomic_load_n(&jn_epoch, __ATOMIC_RELAXED);
    if (jn_fed_epoch != epoch) {
        jn_fed_epoch = epoch;
        jn_fed_n = 0;
    }
    if (jn_fed_n < JN_ZCT_FEEDS && jn_fed_n + n >= JN_ZCT_FEEDS) __atomic_add_fetch(&jn_zct_feeders, 1, __ATOMIC_RELAXED);
    jn_fed_n += n;
}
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
static size_t     jn_sealed_cap;
// The round whose snapshots are being taken, or 0. Guarded by the orphan lock.
static uint64_t   jn_seal_epoch;
static void**     jn_round_roots;
static size_t     jn_round_roots_n, jn_round_roots_cap;
static size_t     jn_young_pending;
static int        jn_log_any;       /* somebody has noted an object since the last round began */
static uint64_t   jn_stat_log_notes, jn_stat_log_helped;
static uint64_t   jn_stat_marking_ns[3];    /* until all threads know, until all snapshots are there, in total */
static int64_t    jn_marking_since;
static uint64_t   jn_stat_young_rounds, jn_stat_young_freed, jn_stat_young_seen, jn_stat_young_moved;
static uint64_t   jn_stat_young_old, jn_stat_young_roots;
static void       jn_young_round(void);
static size_t     jn_shade_taken;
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

/* Weak references are cleared, and what they led to is freed, only in a round, and a round gets there only after each
 * running thread has passed a safepoint. So while none is under way, a thread needs no lock to read one: what it finds
 * stays at least until its next safepoint. The order of the two questions matters: the marking ends inside the sweep.
 * NULL if the long way has to decide. */
static inline __attribute__((always_inline)) void* jn_weak_load_quiet(void* slot) {
    JnHoldThread* t = jn_hold_self;
    if (__builtin_expect(t == NULL || __atomic_load_n(&t->state, __ATOMIC_RELAXED) != JN_TS_RUNNING
            || __atomic_load_n(&jn_young_marking, __ATOMIC_SEQ_CST)
            || __atomic_load_n(&jn_recon_sweeping, __ATOMIC_SEQ_CST), 0)) return NULL;
    void* value = jn_ref_get_acq(slot);
    if (value == NULL || !jn_obj_in_heap(value)) return NULL;
    uint32_t w = __atomic_load_n(jn_obj_rc_word(value), __ATOMIC_ACQUIRE);
    return !(w & (JN_RC_RETIRED | JN_RC_PRIVATE)) && (w & (JN_RC_YOUNG | JN_RC_SEEN | JN_RC_IMMORTAL)) ? value : NULL;
}
static __thread JnHoldChunk*   jn_hold_cur;
static __thread void**         jn_hold_top;
static __thread void**         jn_hold_end;
static __thread JnHoldFrame*   jn_hold_frames;
static __thread int            jn_hold_frame_n;
static __thread int            jn_hold_frame_cap;
static __thread uintptr_t      jn_hold_special;

static JnHoldFrame* jn_current_frame(void);
static int jn_native_top(void);

static void jn_frame_arena_mark(void) {
    if (jn_hold_self == NULL) return;
    JnHoldFrame* f = jn_current_frame();
    if (f->flags & JN_FRAME_ARENA) return;
    jn_arena_mark(&f->arena, &f->arena_top);
    f->flags |= JN_FRAME_ARENA;
}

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
    JnHoldChunk* cur = *t->cur_pp;
    for (JnHoldChunk* c = t->first; c != NULL; c = c->next) {
        void** end = c == cur ? *t->top_pp : c->top;
        for (void** p = c->slots; p < end; p++) if (*p != NULL) fn(ctx, *p);
        if (c == cur) break;
    }
    void* r = t->ret;
    if (r != NULL) fn(ctx, r);
    void* e = t->exc_pp != NULL ? *t->exc_pp : NULL;
    if (e != NULL) fn(ctx, e);
}

static void jn_snap_root(void* ctx, void* p) {
    jn_snap_push((JnHoldThread*)ctx, jn_root_key(p));
}

static inline void jn_scan_word(JnHoldThread* t, uintptr_t word) {
    if (jn_obj_lo == 0) {
        if (word) jn_snap_push(t, (void*)word);
        return;
    }
    uintptr_t cell = jn_cell_of(word);
    if (cell) jn_snap_push(t, (void*)cell);
#if UINTPTR_MAX <= 0xffffffff
    if (word < (uintptr_t)1 << (32 - JN_REF_SHIFT) && (cell = jn_cell_of(word << JN_REF_SHIFT))) jn_snap_push(t, (void*)cell);
#else
    // Two spilled 32-bit values can look like one pointer, so the halves always count too.
    if ((cell = jn_cell_of((word & 0xffffffffu) << JN_REF_SHIFT))) jn_snap_push(t, (void*)cell);
    if ((cell = jn_cell_of((word >> 32) << JN_REF_SHIFT))) jn_snap_push(t, (void*)cell);
#endif
}

#if defined(__SANITIZE_ADDRESS__) || (defined(__has_feature) && __has_feature(address_sanitizer))
#define JN_SCAN_FN __attribute__((noinline,no_sanitize("address")))
#else
#define JN_SCAN_FN __attribute__((noinline))
#endif

static JN_SCAN_FN void jn_scan_stack(JnHoldThread* t) {
    for (int i = 0; i < JN_SAVED_REGS; i++) if (t->regs[i]) jn_scan_word(t, t->regs[i]);
    for (uintptr_t a = t->stack_from; a < t->stack_to; a += sizeof(uintptr_t))
        jn_scan_word(t, *(volatile uintptr_t*)a);
}

typedef void (*jn_word_fn)(void* ctx, uintptr_t word);

static void jn_frame_array_words(void* p, jn_word_fn fn, void* ctx) {
    if (!jn_obj_in_heap(p) || jn_chunk_cls[((uintptr_t)p - jn_obj_lo) / JN_HEAP_CHUNK] == JN_CHUNK_ARENA) return;
    JnRcInfo* info = jn_rc_of(p);
    if (info == NULL || !(info->flags & JN_RC_HOLDS_REFS)) return;
    int32_t len = *(int32_t*)((char*)p + JAVA_ARR_LENGTH_OFFSET);
    jn_ref_t* slots = jn_arr_slots(p);
    for (int32_t i = 0; i < len; i++) if (slots[i]) fn(ctx, (uintptr_t)jn_decode(slots[i]));
}

// What frame objects outside the native stack refer to: those in the frame arena, and
// large frame arrays in the heap.
static JN_SCAN_FN void jn_frame_words(JnHoldThread* t, jn_word_fn fn, void* ctx) {
    JnArena* cur = *t->arena_cur_pp;
    for (JnArena* a = cur != NULL ? *t->arena_pp : NULL; a != NULL; a = a->next) {
        for (uintptr_t w = a->start; w < a->top; w += sizeof(uintptr_t)) fn(ctx, *(volatile uintptr_t*)w);
        if (a == cur) break;
    }
    for (int i = 0; i < *t->frames_n_p; i++) {
        JnHoldFrame* f = &(*t->frames_pp)[i];
        if (!(f->flags & JN_FRAME_DROPS)) continue;
        for (JnStackDrop* d = f->drops; d != NULL; d = d->next) jn_frame_array_words(d->object, fn, ctx);
    }
    for (JnFrameList* l = *t->lists_pp; l != NULL; l = l->previous)
        if (l->buffer != NULL) jn_frame_array_words(l->buffer, fn, ctx);
}

static void jn_snap_word(void* ctx, uintptr_t word) {
    if (word) jn_scan_word((JnHoldThread*)ctx, word);
}

static inline __attribute__((always_inline)) void jn_save_regs(uintptr_t* r) {
#if defined(__x86_64__)
    __asm__ volatile("movq %%rbx, 0(%0)\n\tmovq %%rbp, 8(%0)\n\tmovq %%r12, 16(%0)\n\tmovq %%r13, 24(%0)\n\t"
                     "movq %%r14, 32(%0)\n\tmovq %%r15, 40(%0)\n\tmovq %%rsi, 48(%0)\n\tmovq %%rdi, 56(%0)"
                     : : "r"(r) : "memory");
#elif defined(__aarch64__)
    __asm__ volatile("stp x19, x20, [%0]\n\tstp x21, x22, [%0, #16]\n\tstp x23, x24, [%0, #32]\n\t"
                     "stp x25, x26, [%0, #48]\n\tstp x27, x28, [%0, #64]" : : "r"(r) : "memory");
#elif defined(__riscv) && __riscv_xlen == 64
    __asm__ volatile("sd s0, 0(%0)\n\tsd s1, 8(%0)\n\tsd s2, 16(%0)\n\tsd s3, 24(%0)\n\t"
                     "sd s4, 32(%0)\n\tsd s5, 40(%0)\n\tsd s6, 48(%0)\n\tsd s7, 56(%0)\n\t"
                     "sd s8, 64(%0)\n\tsd s9, 72(%0)\n\tsd s10, 80(%0)\n\tsd s11, 88(%0)" : : "r"(r) : "memory");
#elif defined(__powerpc64__)
    __asm__ volatile("std 14, 0(%0)\n\tstd 15, 8(%0)\n\tstd 16, 16(%0)\n\tstd 17, 24(%0)\n\t"
                     "std 18, 32(%0)\n\tstd 19, 40(%0)\n\tstd 20, 48(%0)\n\tstd 21, 56(%0)\n\t"
                     "std 22, 64(%0)\n\tstd 23, 72(%0)\n\tstd 24, 80(%0)\n\tstd 25, 88(%0)\n\t"
                     "std 26, 96(%0)\n\tstd 27, 104(%0)\n\tstd 28, 112(%0)\n\tstd 29, 120(%0)\n\t"
                     "std 30, 128(%0)\n\tstd 31, 136(%0)" : : "b"(r) : "memory");
#elif defined(__s390x__)
    __asm__ volatile("stmg %%r6, %%r15, 0(%0)" : : "a"(r) : "memory");
#elif defined(__i386__)
    __asm__ volatile("movl %%ebx, 0(%0)\n\tmovl %%esi, 4(%0)\n\tmovl %%edi, 8(%0)\n\tmovl %%ebp, 12(%0)"
                     : : "r"(r) : "memory");
#elif defined(__arm__)
    __asm__ volatile("stm %0, {r4-r11}" : : "r"(r) : "memory");
#else
#error "register roots are not implemented for this architecture"
#endif
}

static inline __attribute__((always_inline)) uintptr_t jn_stack_pointer(void) {
    uintptr_t sp;
#if defined(__x86_64__)
    __asm__ volatile("movq %%rsp, %0" : "=r"(sp));
#elif defined(__i386__)
    __asm__ volatile("movl %%esp, %0" : "=r"(sp));
#elif defined(__riscv)
    __asm__ volatile("mv %0, sp" : "=r"(sp));
#elif defined(__powerpc64__)
    __asm__ volatile("mr %0, 1" : "=r"(sp));
#elif defined(__s390x__)
    __asm__ volatile("lgr %0, %%r15" : "=r"(sp));
#else
    __asm__ volatile("mov %0, sp" : "=r"(sp));
#endif
    return sp;
}

JN_SLOW __attribute__((noinline)) void jn_ack_self(JnHoldThread* t);
static void jn_cursors_ack(JnCursor* cursors, uint64_t round);
static void jn_cursors_close(void);
static void jn_log_give(JnHoldThread* t);
static struct JnLogChunk** jn_log_slot_of_thread(void);

static void jn_zct_handoff(int all);

static void jn_ack(JnHoldThread* t) {
    uint64_t e = __atomic_load_n(&jn_epoch, __ATOMIC_SEQ_CST);
    if (e & 1) {
        __atomic_store_n(&t->acked, e, __ATOMIC_SEQ_CST);
        return;
    }
    // A thread hands its list over before it blocks, so only a running one still has entries.
    if (t == jn_hold_self) jn_zct_handoff(1);
    /* The owner or a collector holding JN_TS_SCANNING publishes the snapshot. */
    t->snap_n = 0;
    jn_roots_each(t, jn_snap_root, t);
    jn_scan_stack(t);
    jn_frame_words(t, jn_snap_word, t);
    jn_cursors_ack(t->cursors, e);
    jn_log_give(t);
    __atomic_store_n(&t->acked, e, __ATOMIC_SEQ_CST);
}

JN_SLOW __attribute__((noinline)) void jn_ack_self(JnHoldThread* t) {
    jn_save_regs(t->regs);
    t->stack_from = jn_stack_pointer();
    jn_ack(t);
}

JN_SLOW __attribute__((cold,noinline)) void jn_leave_native(JnHoldThread* t) {
    for (;;) {
        int st = JN_TS_NATIVE;
        if (__atomic_compare_exchange_n(&t->state, &st, JN_TS_RUNNING, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)) return;
        if (st == JN_TS_RUNNING) return;
        jn_yield();
    }
}

static void jn_enter_native(JnHoldThread* t) {
    if (t == jn_hold_self) __atomic_store_n(&jn_quiet, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&t->state, JN_TS_NATIVE, __ATOMIC_SEQ_CST);
}

// Callers hold the orphan lock.
static void jn_sealed_add(void** items, size_t n) {
    if (n == 0) return;
    if (jn_sealed_n + n > jn_sealed_cap) {
        size_t cap = jn_sealed_cap == 0 ? 4096 : jn_sealed_cap;
        while (cap < jn_sealed_n + n) cap *= 2;
        void** grown = (void**)realloc(jn_sealed, cap * sizeof(void*));
        if (grown == NULL) {
            fprintf(stderr, "jnative: out of memory growing the list of a round\n");
            abort();
        }
        jn_sealed = grown;
        jn_sealed_cap = cap;
    }
    memcpy(jn_sealed + jn_sealed_n, items, n * sizeof(void*));
    __atomic_store_n(&jn_sealed_n, jn_sealed_n + n, __ATOMIC_RELAXED);
}

static void jn_orphan_move(void** items, size_t n) {
    if (n == 0) return;
    jn_mutex_lock(&jn_orphan_lock);
    // What a thread shared before its snapshot belongs to the round that asked for it.
    JnHoldThread* t = jn_hold_self;
    if (jn_seal_epoch != 0 && (t == NULL || __atomic_load_n(&t->acked, __ATOMIC_RELAXED) != jn_seal_epoch)) {
        jn_sealed_add(items, n);
        jn_mutex_unlock(&jn_orphan_lock);
        return;
    }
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
        if (!jn_obj_collector) jn_zct_fed(jn_zct_n);
        jn_orphan_move(jn_zct, jn_zct_n);
        jn_zct_n = 0;
    }
}

static inline void jn_safepoint_ack(JnHoldThread* t) {
    if (__atomic_load_n(&jn_epoch, __ATOMIC_ACQUIRE) != __atomic_load_n(&t->acked, __ATOMIC_RELAXED)) jn_ack_self(t);
}

static void jn_cc_push(void* p, int later);
static void jn_cc_flush(void);
static void jn_cc_round(void);
typedef struct JnCcGraph JnCcGraph;
static JnCcGraph* jn_cc_shared;
static int jn_cc_share_workers;
static int jn_cc_share_open(void);
static void jn_cc_free_share(JnCcGraph* g);

static int jn_recon_entry(void* p) {
    if (jn_stats_on) __atomic_add_fetch(&jn_stat_zct_consumed, 1, __ATOMIC_RELAXED);
    JnRcRef r;
    if (!jn_rc_get(p, &r)) return 0;
    uint32_t w = __atomic_load_n(r.word, __ATOMIC_SEQ_CST);
    for (;;) {
        if (!(w & JN_RC_ZCT)) return 0;
        if (w & (JN_RC_COUNT | JN_RC_STACK | JN_RC_IMMORTAL | JN_RC_RETIRED)) {
            if (JN_LAZY_CYCLES && !(w & (JN_RC_STACK | JN_RC_IMMORTAL | JN_RC_RETIRED)) && jn_rc_ref_cyclic(&r)) {
                // Counted or used since the last round: nothing to decide before the next one.
                const uint32_t flags = JN_RC_INCD | JN_RC_TOUCHED | JN_RC_SEEN;
                int later = !(w & JN_RC_OLD) && (w & flags);
                if (later && !__atomic_compare_exchange_n(r.word, &w, w & ~flags, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)) continue;
                jn_cc_push(p, later);
                return 0;
            }
            if (__atomic_compare_exchange_n(r.word, &w, w & ~JN_RC_ZCT, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)) return 0;
        } else if ((w & (JN_RC_SEEN | JN_RC_TOUCHED | JN_RC_LOGS)) || jn_recon_held(p)) {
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
            if (i + 8 < end) JN_PREFETCHW(jn_sealed[i + 8]);
            kept += jn_recon_entry(jn_sealed[i]);
        }
        jn_recon_collect_sources = 0;
        jn_arb_finish_sources();
        if (background) jn_arb_progress();
    }
    if (__atomic_load_n(&jn_recon_next, __ATOMIC_RELAXED) >= total) jn_arb_slow_all();
    else jn_arb_slow_flush();
    jn_recon_active = 0;
    jn_cc_flush();
    return kept;
}

static void jn_recon_leave(size_t kept) {
    if (jn_stats_on) __atomic_add_fetch(&jn_stat_recon_kept, kept, __ATOMIC_RELAXED);
    void** parked = NULL;
    size_t parked_n = 0;
    jn_mutex_lock(&jn_hold_list_lock);
    if (JN_LAZY_CYCLES && jn_recon_workers == 1 && !__atomic_load_n(&jn_recon_async, __ATOMIC_RELAXED)
        && __atomic_load_n(&jn_recon_next, __ATOMIC_RELAXED) >= __atomic_load_n(&jn_sealed_n, __ATOMIC_RELAXED)) {
        jn_mutex_unlock(&jn_hold_list_lock);
        jn_cc_round();
        jn_mutex_lock(&jn_hold_list_lock);
    }
    // Zero workers between slices is normal. Keep the candidate array and
    // root snapshot alive until every chunk is claimed and every worker left.
    if (--jn_recon_workers == 0
        && __atomic_load_n(&jn_recon_next, __ATOMIC_RELAXED) >= __atomic_load_n(&jn_sealed_n, __ATOMIC_RELAXED)) {
        jn_recon_set = NULL;
        free(jn_sealed);
        jn_sealed = NULL;
        jn_sealed_cap = 0;
        __atomic_store_n(&jn_sealed_n, 0, __ATOMIC_RELEASE);
        if (JN_LAZY_CYCLES) parked = jn_cc_unpark(&parked_n);
        __atomic_store_n(&jn_recon_sweeping, 0, __ATOMIC_RELEASE);
        if (jn_stats_on) __atomic_add_fetch(&jn_stat_recon_runs, 1, __ATOMIC_RELAXED);
    }
    jn_mutex_unlock(&jn_hold_list_lock);
    for (size_t i = 0; i < parked_n; i++) jn_obj_free(parked[i]);
    free(parked);
}

static int jn_recon_open(void) {
    return __atomic_load_n(&jn_recon_sweeping, __ATOMIC_ACQUIRE)
        && __atomic_load_n(&jn_recon_next, __ATOMIC_RELAXED) < __atomic_load_n(&jn_sealed_n, __ATOMIC_RELAXED);
}

JN_SLOW __attribute__((noinline)) void jn_recon_help(void) {
    jn_mutex_lock(&jn_hold_list_lock);
    int join = jn_recon_open();
    if (join) jn_recon_workers++;
    jn_mutex_unlock(&jn_hold_list_lock);
    if (join) jn_recon_leave(jn_recon_drain(0));
}

static int jn_defer_enabled;
static unsigned jn_defer_count;
static uint64_t jn_stat_defer_edges, jn_stat_defer_drops, jn_stat_defer_cancelled;
static uint64_t jn_stat_defer_retries, jn_stat_defer_completed;
static void jn_defer_drain(void);
static void jn_defer_close(void);

// The coordinator retains one worker reservation until the last slice has
// completed. A helper may claim the last chunk before the worker wakes.
// Never queue raw references independently of their sealed root snapshot.
#if defined(__linux__) || defined(_WIN32)
static pthread_t jn_reaper;
static pthread_cond_t jn_reaper_ready = PTHREAD_COND_INITIALIZER;
static int jn_reaper_started, jn_reaper_pending, jn_reaper_stop;
static int jn_defer_pending;

static void jn_defer_wake(unsigned threshold) {
    if (__atomic_load_n(&jn_defer_count, __ATOMIC_RELAXED) < threshold ||
        __atomic_load_n(&jn_defer_pending, __ATOMIC_RELAXED)) return;
    jn_mutex_lock(&jn_hold_list_lock);
    if (!jn_reaper_stop && !jn_reaper_pending) {
        __atomic_store_n(&jn_defer_pending, 1, __ATOMIC_RELEASE);
        pthread_cond_signal(&jn_reaper_ready);
    }
    jn_mutex_unlock(&jn_hold_list_lock);
}

#define JN_REAPER_HELPERS_MAX 7
static pthread_t jn_reaper_helpers[JN_REAPER_HELPERS_MAX];
static int jn_reaper_helper_n;
static pthread_cond_t jn_reaper_assist = PTHREAD_COND_INITIALIZER;
static uint64_t jn_reaper_round;
static int jn_reaper_budget;

// Helpers join each sealed batch through the same worker accounting as mutators.
static void* jn_reaper_helper_main(void* unused) {
    (void)unused;
    jn_obj_collector = 1;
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
        JnCcGraph* shared = !stop && !join && jn_cc_share_open() ? jn_cc_shared : NULL;
        if (shared) jn_cc_share_workers++;
        jn_mutex_unlock(&jn_hold_list_lock);
        if (stop) break;
        if (!join && !shared) continue;
        if (jn_hold_self) jn_leave_native(jn_hold_self);
        // Keep one reservation for the whole sealed batch, including TLS handoff.
        size_t kept = 0;
        if (shared) jn_cc_free_share(shared);
        else while (jn_recon_open()) kept += jn_recon_drain(1);
        jn_arb_forget_flush();
        jn_arb_free_retired();
        jn_arb_slow_flush();
        jn_zct_handoff(1);
        if (jn_hold_self) jn_enter_native(jn_hold_self);
        if (shared) {
            jn_mutex_lock(&jn_hold_list_lock);
            jn_cc_share_workers--;
            jn_mutex_unlock(&jn_hold_list_lock);
        } else jn_recon_leave(kept);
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

#ifdef _WIN32
static void jn_round_tune(void) {}
#else
static uint64_t jn_cpu_ns(clockid_t clock) {
    struct timespec t;
    return clock_gettime(clock, &t) == 0 ? (uint64_t)t.tv_sec * 1000000000u + (uint64_t)t.tv_nsec : 0;
}

/* Sizes the rounds by what they cost. A round costs about the same whether much or little has been opened since
 * the last one, so larger ones cost less per object, but let more dead objects pile up in between. */
static void jn_round_tune(void) {
    static uint64_t mine, all, before, opened;
    if (jn_round_fixed) return;
    opened += jn_round_opened;
    uint64_t mine_now = jn_cpu_ns(CLOCK_THREAD_CPUTIME_ID), all_now = jn_cpu_ns(CLOCK_PROCESS_CPUTIME_ID);
    size_t size = jn_round_bytes;
    // Rounds of an idle program say nothing about the size.
    int counts = all != 0 && jn_round_opened >= size / 2;
    uint64_t cost = mine_now - mine, total = all_now - all;
    if (counts && total < 20000000) return;
    uint64_t now = jn_cpu_ns(CLOCK_MONOTONIC), passed = now - before;
    size_t most = (size_t)((double)opened * 333333333 / (double)(passed + 1));
    mine = mine_now;
    all = all_now;
    before = now;
    opened = 0;
    if (!counts) return;
    if (most < (size_t)JN_ROUND_KB_MAX << 10) most = (size_t)JN_ROUND_KB_MAX << 10;
    if (most > (size_t)JN_ROUND_KB_BUSY << 10) most = (size_t)JN_ROUND_KB_BUSY << 10;
    if (cost * 50 > total && size * 2 <= most) for (uint64_t k = cost * 50 / total; k > 0 && size * 2 <= most; k /= 2) size *= 2;
    else if ((cost * 200 < total || size > 2 * most) && size > (size_t)JN_ROUND_KB << 10) size /= 2;
    __atomic_store_n(&jn_round_bytes, size, __ATOMIC_RELAXED);
}
#endif

static void* jn_reaper_main(void* unused) {
    (void)unused;
    jn_obj_collector = 1;
    for (;;) {
        jn_mutex_lock(&jn_hold_list_lock);
        while (!jn_reaper_pending && !jn_reaper_stop && !__atomic_load_n(&jn_defer_pending, __ATOMIC_ACQUIRE))
            pthread_cond_wait(&jn_reaper_ready, &jn_hold_list_lock);
        if (!jn_reaper_pending && !__atomic_load_n(&jn_defer_pending, __ATOMIC_ACQUIRE)) {
            jn_mutex_unlock(&jn_hold_list_lock);
            break;
        }
        int sweep = jn_reaper_pending;
        jn_reaper_pending = 0;
        __atomic_store_n(&jn_defer_pending, 0, __ATOMIC_RELEASE);
        jn_mutex_unlock(&jn_hold_list_lock);
        if (jn_hold_self) jn_leave_native(jn_hold_self);
        size_t kept = 0;
        if (sweep) {
            jn_young_round();
            if (jn_recon_open() && jn_reaper_budget > 0) {
                jn_mutex_lock(&jn_hold_list_lock);
                jn_reaper_round++;
                pthread_cond_broadcast(&jn_reaper_assist);
                jn_mutex_unlock(&jn_hold_list_lock);
            }
            while (jn_recon_open()) kept += jn_recon_drain(1);
            if (JN_LAZY_CYCLES) jn_cc_round();
            jn_round_tune();
        }
        if (__atomic_load_n(&jn_defer_count, __ATOMIC_ACQUIRE)) jn_defer_drain();
        // A sleeping worker cannot rely on a future Java call to flush TLS.
        jn_arb_forget_flush();
        jn_arb_free_retired();
        jn_arb_slow_flush();
        jn_zct_handoff(1);
        if (jn_hold_self) jn_enter_native(jn_hold_self);
        if (sweep) jn_recon_leave(kept);
    }
    __jnative_rc_thread_exit();
    return NULL;
}

static void jn_reaper_shutdown(void) {
    if (pthread_equal(pthread_self(), jn_reaper)) return;
    jn_mutex_lock(&jn_hold_list_lock);
    if (__atomic_exchange_n(&jn_defer_enabled, 0, __ATOMIC_SEQ_CST)) {
        jn_defer_close();
        __atomic_store_n(&jn_defer_pending, 1, __ATOMIC_RELEASE);
    }
    jn_reaper_stop = 1;
    pthread_cond_signal(&jn_reaper_ready);
    pthread_cond_broadcast(&jn_reaper_assist);
    jn_mutex_unlock(&jn_hold_list_lock);
    // The system takes the memory back faster than a round that still runs. Only who counts objects has to wait for it.
    if (!jn_diag && !JN_ASAN) return;
    pthread_join(jn_reaper, NULL);
    for (int i = 0; i < jn_reaper_helper_n; i++) {
        if (!pthread_equal(pthread_self(), jn_reaper_helpers[i])) pthread_join(jn_reaper_helpers[i], NULL);
    }
}

// Called with the snapshot lock held. There is only one outstanding epoch.
static int jn_reaper_start_locked(void) {
    if (jn_reaper_stop) return 0;
    if (!jn_reaper_started) {
        if (pthread_create(&jn_reaper, NULL, jn_reaper_main, NULL) != 0) {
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
        if (!jn_birth && !JN_LAZY_CYCLES) __atomic_store_n(&jn_defer_enabled, 1, __ATOMIC_SEQ_CST);
    }
    return 1;
}

static int jn_reaper_submit_locked(void) {
    if (!jn_reaper_start_locked()) return 0;
    // Reserve several slices per worker to amortize wakeups and gate contention.
    size_t total = __atomic_load_n(&jn_sealed_n, __ATOMIC_RELAXED);
    size_t extra = total ? (total - 1) / (8 * JN_RECON_SLICE) : 0;
    int want = (jn_cpu_count() - 1) / 4;
    if (want == 0 && jn_cpu_count() > 1 && total > 2 * JN_ZCT_BATCH) want = 1;
    if (want > JN_REAPER_HELPERS_MAX) want = JN_REAPER_HELPERS_MAX;
    if (extra < (size_t)want) want = (int)extra;
    if (want > jn_reaper_helper_n) jn_reaper_start_helpers(want);
    jn_reaper_budget = want < jn_reaper_helper_n ? want : jn_reaper_helper_n;
    jn_reaper_pending = 1;
    pthread_cond_signal(&jn_reaper_ready);
    return 1;
}
#else
static int jn_reaper_submit_locked(void) { return 0; }
#endif

static inline int jn_round_due(void) {
    return jn_zct_n + __atomic_load_n(&jn_orphans_n, __ATOMIC_RELAXED) >= jn_zct_start()
        || __atomic_load_n(&jn_young_fresh, __ATOMIC_RELAXED) >= __atomic_load_n(&jn_round_bytes, __ATOMIC_RELAXED);
}

// The caller holds the lock of the thread list.
static uint64_t jn_recon_ask(void) {
    uint64_t epoch = __atomic_add_fetch(&jn_epoch, 1, __ATOMIC_SEQ_CST);
    __atomic_store_n(&jn_recon_target, epoch, __ATOMIC_RELAXED);
    for (JnHoldThread* t = jn_hold_threads; t != NULL; t = t->next)
        if (t->live) __atomic_store_n(t->quiet_p, 0, __ATOMIC_SEQ_CST);
    return epoch;
}

// Whether all threads have done what was asked for.
static int jn_recon_answered(uint64_t target) {
    for (JnHoldThread* t = jn_hold_threads; t != NULL; t = t->next) {
        if (!t->live || __atomic_load_n(&t->acked, __ATOMIC_SEQ_CST) == target) continue;
        int state = JN_TS_NATIVE;
        if (__atomic_compare_exchange_n(&t->state, &state, JN_TS_SCANNING, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)) {
            jn_ack(t);
            jn_enter_native(t);
        } else if (__atomic_load_n(&t->acked, __ATOMIC_SEQ_CST) != target) {
            __atomic_store_n(&jn_recon_waiting_for, t, __ATOMIC_RELEASE);
            if (jn_stats_on) __atomic_add_fetch(&jn_stat_recon_waits, 1, __ATOMIC_RELAXED);
            return 0;
        }
    }
    return 1;
}

// The candidates are sealed before anybody is asked for a snapshot.
static void jn_recon_seal(void) {
    jn_zct_handoff(1);
    jn_mutex_lock(&jn_orphan_lock);
    jn_sealed = jn_orphans;
    jn_sealed_cap = jn_orphans_cap;
    jn_seal_epoch = __atomic_load_n(&jn_epoch, __ATOMIC_RELAXED) + 1;
    __atomic_store_n(&jn_sealed_n, __atomic_load_n(&jn_orphans_n, __ATOMIC_RELAXED), __ATOMIC_RELAXED);
    jn_orphans = NULL;
    jn_orphans_cap = 0;
    __atomic_store_n(&jn_orphans_n, 0, __ATOMIC_RELAXED);
    jn_mutex_unlock(&jn_orphan_lock);
    if (JN_LAZY_CYCLES) __atomic_store_n(&jn_cc_scan, 1, __ATOMIC_SEQ_CST);
    __atomic_store_n(&jn_zct_feeders, 0, __ATOMIC_RELAXED);
}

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
    uint64_t target = __atomic_load_n(&jn_recon_target, __ATOMIC_RELAXED);
    if (target == 0) {
        size_t objects = jn_zct_n + __atomic_load_n(&jn_orphans_n, __ATOMIC_RELAXED)
                       + __atomic_load_n(&jn_young_fresh, __ATOMIC_RELAXED) + __atomic_load_n(&jn_young_pending, __ATOMIC_ACQUIRE)
                       + (size_t)__atomic_load_n(&jn_log_any, __ATOMIC_RELAXED);
        if (self ? !jn_round_due() : objects + __atomic_load_n(&jn_cc_pending, __ATOMIC_ACQUIRE) == 0) {
            jn_mutex_unlock(&jn_hold_list_lock);
            return 0;
        }
        if (objects == 0) jn_cc_full = 2;
        jn_round_opened = __atomic_exchange_n(&jn_young_fresh, 0, __ATOMIC_RELAXED);
        __atomic_store_n(&jn_log_any, 0, __ATOMIC_RELAXED);
        jn_shade_taken = 0;
        __atomic_store_n(&jn_shade_n, 0, __ATOMIC_SEQ_CST);
        __atomic_store_n(&jn_young_marking, 1, __ATOMIC_SEQ_CST);
        __atomic_store_n(&jn_plain_mask, JN_PLAIN_MARKING, __ATOMIC_SEQ_CST);
        target = jn_recon_ask();
        if (jn_stats_on) jn_marking_since = jn_clock_monotonic_ns();
    }
    for (;;) {
        if (self) jn_safepoint_ack(self);
        if (!jn_recon_answered(target)) {
            jn_mutex_unlock(&jn_hold_list_lock);
            return 0;
        }
        if (jn_stats_on) jn_stat_marking_ns[!(target & 1)] += (uint64_t)(jn_clock_monotonic_ns() - jn_marking_since);
        if (!(target & 1)) break;
        jn_recon_seal();
        target = jn_recon_ask();
    }
    size_t roots = 0;
    for (JnHoldThread* t = jn_hold_threads; t != NULL; t = t->next) if (t->live) roots += t->snap_n;

    /* Each acknowledged snapshot is stable until the epoch advances again. */
    if (roots > jn_round_roots_cap) {
        size_t cap = jn_round_roots_cap == 0 ? 4096 : jn_round_roots_cap;
        while (cap < roots) cap *= 2;
        void** grown = (void**)realloc(jn_round_roots, cap * sizeof(void*));
        if (grown == NULL) {
            fprintf(stderr, "jnative: out of memory collecting root snapshots\n");
            abort();
        }
        jn_round_roots = grown;
        jn_round_roots_cap = cap;
    }
    jn_round_roots_n = 0;
    for (JnHoldThread* t = jn_hold_threads; t != NULL; t = t->next) {
        if (!t->live || t->snap_n == 0) continue;
        memcpy(jn_round_roots + jn_round_roots_n, t->snap, t->snap_n * sizeof(void*));
        jn_round_roots_n += t->snap_n;
    }
    jn_mutex_lock(&jn_orphan_lock);
    jn_seal_epoch = 0;
    jn_mutex_unlock(&jn_orphan_lock);
    // Nobody joins before the young objects are done.
    __atomic_store_n(&jn_recon_next, SIZE_MAX / 2, __ATOMIC_RELAXED);
    jn_recon_workers = 1;
    int async = jn_reaper_submit_locked();
    __atomic_store_n(&jn_recon_async, async, __ATOMIC_RELAXED);
    __atomic_store_n(&jn_recon_target, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&jn_recon_sweeping, 1, __ATOMIC_RELEASE);
    jn_mutex_unlock(&jn_hold_list_lock);
    return !async;
}

// Not inlined: its large frame would become part of the waiting and polling functions, and
// the scan of the stack would take what lies unused in there for references.
JN_SLOW __attribute__((noinline)) void jn_recon_step(JnHoldThread* self) {
    // Avoid contending on the gate and rescanning the list on every call
    // while the same mutator has yet to acknowledge, block or exit.
    JnHoldThread* pending = __atomic_load_n(&jn_recon_waiting_for, __ATOMIC_ACQUIRE);
    if (pending != NULL && __atomic_load_n(&pending->live, __ATOMIC_ACQUIRE)
        && __atomic_load_n(&pending->state, __ATOMIC_ACQUIRE) == JN_TS_RUNNING) {
        uint64_t target = __atomic_load_n(&jn_recon_target, __ATOMIC_ACQUIRE);
        if (target && __atomic_load_n(&pending->acked, __ATOMIC_ACQUIRE) != target) return;
    }
    if (__atomic_load_n(&jn_recon_gate, __ATOMIC_RELAXED)
        || __atomic_exchange_n(&jn_recon_gate, 1, __ATOMIC_ACQUIRE)) {
        __atomic_store_n(&jn_quiet, 0, __ATOMIC_RELAXED);
        return;
    }
    __atomic_store_n(&jn_recon_waiting_for, NULL, __ATOMIC_RELEASE);
    int started = jn_recon_try(self);
    __atomic_store_n(&jn_recon_gate, 0, __ATOMIC_RELEASE);
    if (started) {
        jn_young_round();
        jn_recon_leave(jn_recon_drain(0));
    }
}

// The sweeper owns no Java roots. Seal a partial batch only after a quiet
// interval, using the same snapshot handshake as a mutator.
static void jn_idle_reconcile(void) {
#if defined(__linux__) || defined(_WIN32)
    jn_defer_wake(1);
    static uint64_t previous;
    static size_t last_batch;
    static unsigned delay, remaining;
    uint64_t epoch = __atomic_load_n(&jn_epoch, __ATOMIC_ACQUIRE);
    size_t queued = __atomic_load_n(&jn_orphans_n, __ATOMIC_ACQUIRE);
    size_t pending = queued + __atomic_load_n(&jn_cc_pending, __ATOMIC_ACQUIRE)
                   + __atomic_load_n(&jn_young_pending, __ATOMIC_ACQUIRE) + __atomic_load_n(&jn_young_fresh, __ATOMIC_RELAXED)
                   + (size_t)__atomic_load_n(&jn_log_any, __ATOMIC_RELAXED);
    if (__atomic_load_n(&jn_recon_target, __ATOMIC_ACQUIRE)) {
        // Never delay an in-flight snapshot.
        jn_recon_step(NULL);
    } else if (!__atomic_load_n(&jn_recon_sweeping, __ATOMIC_ACQUIRE)) {
        if (!pending || pending != last_batch || jn_round_due()) {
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

JN_SLOW __attribute__((noinline)) void jn_safepoint_slow(JnHoldThread* t);

static inline void jn_safepoint(JnHoldThread* t) {
    jn_safepoint_ack(t);
    jn_safepoint_slow(t);
}

// Pace producers in proportion to the garbage the collector still has to process.
JN_SLOW __attribute__((cold,noinline)) void jn_backlog_pause(double excess) {
    void* token = __jnative_block_begin();
    if (token == NULL) return;
    double ms = excess * excess;
    if (ms > 50.0) ms = 50.0;
#ifdef _WIN32
    Sleep((DWORD)(ms + 0.5));
#else
    struct timespec pause = {0, (long)(ms * 1000000.0)};
    nanosleep(&pause, NULL);
#endif
    __jnative_block_end(token);
}

/* How many times the smallest backlog fits in this machine: a sixteenth of its memory, at most 1 GB. */
static double jn_backlog_room(void) {
    static double room;
    double known;
    __atomic_load(&room, &known, __ATOMIC_RELAXED);
    if (known == 0) {
        known = sizeof(void*) < 8 ? 1.0 : (double)jn_memory_size() / 16 / JN_FRESH_LIMIT;
        known = known < 1.0 ? 1.0 : known > 8.0 ? 8.0 : known;
        __atomic_store(&room, &known, __ATOMIC_RELAXED);
    }
    return known;
}

JN_SLOW __attribute__((noinline)) void jn_safepoint_slow(JnHoldThread* t) {
    if (jn_recon_active) return;
#if defined(__linux__) || defined(_WIN32)
    if (!JN_LAZY_CYCLES) jn_defer_wake(512);
#endif
    if (__atomic_load_n(&jn_recon_sweeping, __ATOMIC_ACQUIRE)) {
        // Producers help only under pressure. No second snapshot can be
        // published until all participants have left this one.
        if (!__atomic_load_n(&jn_recon_async, __ATOMIC_RELAXED)
            || jn_zct_n >= JN_ZCT_BATCH
            || __atomic_load_n(&jn_orphans_n, __ATOMIC_RELAXED) >= 2 * JN_ZCT_BATCH) {
            if (jn_recon_open()) jn_recon_help();
        }
        double backlog = (double)(__atomic_load_n(&jn_orphans_n, __ATOMIC_RELAXED) + __atomic_load_n(&jn_sealed_n, __ATOMIC_RELAXED))
                       / JN_ZCT_LIMIT + (double)__atomic_load_n(&jn_young_fresh, __ATOMIC_RELAXED) / JN_FRESH_LIMIT;
        if (__builtin_expect(backlog >= 1.0, 0) && (backlog /= jn_backlog_room()) >= 1.0) jn_backlog_pause(backlog);
        return;
    }
    if (__atomic_load_n(&jn_recon_target, __ATOMIC_RELAXED) != 0 || jn_round_due()) jn_recon_step(t);
}

#if defined(__linux__)
#define JN_KEPT_SOCKETS 16
static __thread struct {
    int     fd[JN_KEPT_SOCKETS], n;
    uint8_t kept[JN_KEPT_SOCKETS];
    int     direct;     /* turns left without keeping anything */
    int64_t since;      /* when the turn began, 0 outside of event loops */
} jn_turn;
static void jn_turn_send(int64_t now);
#endif

JN_SLOW __attribute__((noinline)) JnHoldThread* jn_block_prepare(void) {
    JnHoldThread* t = jn_hold_self;
    if (t == NULL || __atomic_load_n(&t->state, __ATOMIC_RELAXED) != JN_TS_RUNNING || jn_recon_active) return NULL;
#if defined(__linux__)
    if (jn_turn.n != 0) jn_turn_send(jn_clock_monotonic_ns());
#endif
    jn_zct_handoff(1);
    jn_arb_slow_flush();
    jn_arb_forget_flush();
    return t;
}

// Copies its own frame, so nothing large may be inlined here.
__attribute__((noinline)) void* __jnative_block_begin(void) {
    JnHoldThread* t = jn_block_prepare();
    if (t == NULL) return NULL;
    jn_save_regs(t->regs);
    uintptr_t from = jn_stack_pointer();
    uintptr_t frame = (uintptr_t)__builtin_frame_address(0);
#if defined(__x86_64__) || defined(__i386__)
    size_t words = (frame - from) / sizeof(uintptr_t);
    if (words > JN_SAVED_REGS - JN_CALLEE_REGS) abort();
#else
    // The registers of the callers are saved above the frame address, up to the start of this frame.
    size_t words = JN_SAVED_REGS - JN_CALLEE_REGS;
#endif
    for (size_t i = 0; i < words; i++) t->regs[JN_CALLEE_REGS + i] = ((volatile uintptr_t*)from)[i];
    t->stack_from = frame;
    jn_enter_native(t);
    return t;
}

void __jnative_block_end(void* token) {
    if (token != NULL) jn_leave_native((JnHoldThread*)token);
}

static int jn_jit_compiling;   /* threads that build code now: they need a CPU as well */
#if defined(__linux__)
static int jn_epoll_pollers;

// Threads that use a CPU now, counted up to the limit.
static int jn_busy_threads(int limit) {
    int busy = __atomic_load_n(&jn_epoll_pollers, __ATOMIC_RELAXED) + __atomic_load_n(&jn_jit_compiling, __ATOMIC_RELAXED);
    if (__atomic_load_n(&jn_recon_sweeping, __ATOMIC_ACQUIRE)) busy++;
    for (JnHoldThread* t = __atomic_load_n(&jn_hold_threads, __ATOMIC_ACQUIRE); t && busy < limit; t = t->next)
        busy += __atomic_load_n(&t->live, __ATOMIC_RELAXED) && __atomic_load_n(&t->state, __ATOMIC_RELAXED) == JN_TS_RUNNING;
    return busy;
}

static int jn_epoll_spare_cpu(int polling) {
    int cpus = jn_cpu_count();
    // On recheck this thread already occupies one of the counted CPUs.
    int limit = cpus + polling;
    return cpus > 1 && jn_busy_threads(limit) < limit;
}

/* What an event loop writes to a TCP socket between two waits.
 *
 * Frameworks hand over an answer in pieces: the head, the body, the end. Sent one by one, each of them goes through
 * the network stack and wakes the other side. So the kernel keeps them (MSG_MORE) until the loop waits again.
 * That is only good while the turns of the loop are short: a long one sends directly, and after one the loop
 * does so for a while.
 */
#define JN_TURN_NS 1000000
static void jn_turn_send(int64_t now) {
    int off = 0, kept = 0, error = errno;
    for (int i = 0; i < jn_turn.n; i++) {
        if (!jn_turn.kept[i]) continue;
        kept = 1;
        setsockopt(jn_turn.fd[i], IPPROTO_TCP, TCP_CORK, &off, sizeof(off));
    }
    jn_turn.n = 0;
    // A scheduling delay can make one turn slow. Retry batching after a few turns.
    if (kept && now - jn_turn.since > JN_TURN_NS) jn_turn.direct = 5;
    else if (jn_turn.direct > 0) jn_turn.direct--;
    errno = error;
}

// MSG_MORE if the kernel is to keep what is written now.
int jn_turn_keeps(int fd) {
    if (jn_turn.since == 0 || jn_turn.direct > 0) return 0;
    int i = 0, protocol = 0, error = errno;
    socklen_t size = sizeof(protocol);
    while (i < jn_turn.n && jn_turn.fd[i] != fd) i++;
    if (i == jn_turn.n) {
        int tcp = i < JN_KEPT_SOCKETS && getsockopt(fd, SOL_SOCKET, SO_PROTOCOL, &protocol, &size) == 0 && protocol == IPPROTO_TCP;
        errno = error;
        if (!tcp) return 0;
        jn_turn.fd[i] = fd;
        jn_turn.kept[i] = 0;
        jn_turn.n++;
        // With CPUs to spare the first piece leaves at once: the other side starts on it meanwhile.
        int cpus = jn_cpu_count();
        if (2 * jn_busy_threads(cpus) <= cpus) return 0;
    }
    jn_turn.kept[i] = jn_clock_monotonic_ns() - jn_turn.since <= JN_TURN_NS;
    return jn_turn.kept[i] ? MSG_MORE : 0;
}

// Native libraries call these symbols too.
ssize_t send(int fd, const void* data, size_t size, int flags) {
    return sendto(fd, data, size, flags | jn_turn_keeps(fd), NULL, 0);
}

ssize_t writev(int fd, const struct iovec* parts, int n) {
    int keep = jn_turn_keeps(fd);
    if (!keep) return (ssize_t)syscall(SYS_writev, fd, parts, n);
    struct msghdr message = {.msg_iov = (struct iovec*)parts, .msg_iovlen = (size_t)n};
    return sendmsg(fd, &message, keep);
}

// JNI event loops also call this symbol. Only poll inside an existing managed blocking region.
int epoll_wait(int ep, struct epoll_event* events, int n, int ms) {
    static __thread int short_wait;
    // About as long as a client next door takes to send its next request.
    const int64_t budget = 400000;
    int64_t start = jn_clock_monotonic_ns();
    jn_turn_send(start);
    if (ms == 0 || !jn_hold_self || __atomic_load_n(&jn_hold_self->state, __ATOMIC_ACQUIRE) != JN_TS_NATIVE) {
        int r = epoll_pwait(ep, events, n, ms, NULL);
        jn_turn.since = ms == 0 ? start : jn_clock_monotonic_ns();
        return r;
    }

    int r = epoll_pwait(ep, events, n, 0, NULL);
    if (r == 0 && (__atomic_load_n(&jn_orphans_n, __ATOMIC_RELAXED) >= jn_zct_start() * 7 / 8
                   || __atomic_load_n(&jn_young_fresh, __ATOMIC_RELAXED) >= __atomic_load_n(&jn_round_bytes, __ATOMIC_RELAXED) * 3 / 4)
        && !__atomic_load_n(&jn_recon_sweeping, __ATOMIC_ACQUIRE)
        && !__atomic_load_n(&jn_recon_target, __ATOMIC_ACQUIRE)) jn_recon_step(NULL);
    if (r == 0 && short_wait && jn_epoll_spare_cpu(0)) {
        __atomic_add_fetch(&jn_epoll_pollers, 1, __ATOMIC_RELAXED);
        for (unsigned i = 1; jn_clock_monotonic_ns() - start < budget; i++) {
            // Keep the blocking cancellation point outside the poller reservation.
            r = (int)syscall(SYS_epoll_pwait, ep, events, n, 0, NULL, (size_t)8);
            if (r != 0 || ((i & 15) == 0 && !jn_epoll_spare_cpu(1))) break;
            // Whoever has something to do here goes first.
            if ((i & 3) == 0) sched_yield();
            // Mostly pauses: the other hardware thread of the core has it nearly for itself, and each look at the
            // sockets takes locks that the threads at work need as well.
            for (int k = 0; k < 900; k++) jn_spin_pause(0);
        }
        __atomic_sub_fetch(&jn_epoll_pollers, 1, __ATOMIC_RELAXED);
    }
    if (r == 0) {
        int64_t elapsed = (jn_clock_monotonic_ns() - start) / 1000000;
        if (ms > 0) ms = elapsed >= ms ? 0 : ms - (int)elapsed;
        r = epoll_pwait(ep, events, n, ms, NULL);
    }
    int error = errno;
    jn_turn.since = jn_clock_monotonic_ns();
    short_wait = r > 0 && jn_turn.since - start <= budget;
    errno = error;
    return r;
}
#endif

static void jnative_rc_release_elements(void* arr);

typedef struct { void* object; JnRcInfo* info; } JnDying;
static __thread JnDying* jn_rc_dying;
static __thread size_t jn_rc_dying_n;
static __thread size_t jn_rc_dying_cap;
static __thread int    jn_rc_destroying;

static void jn_stats_destroyed(void* p);
static void jnative_rc_release_known_fields(void* obj, JnRcInfo* info);

static void jn_rc_drop_refs(void* p, JnRcInfo* info);

// Dying takes nothing but releasing the references: there are no weak ones to or from the object.
static inline int jn_rc_simple(void* p, JnRcInfo* info) {
    if (info == NULL || jn_birth != NULL) return 0;
    int32_t flags = __atomic_load_n(&info->flags, __ATOMIC_ACQUIRE);
    return (flags & (JN_RC_IS_ARRAY | JN_RC_LIGHT)) && !(flags & JN_RC_HAS_WEAK)
        && !gv_jnative_in_shutdown && jn_obj_in_heap(p);
}

static inline void jn_rc_free_simple(void* p, JnRcInfo* info) {
    if (__builtin_expect(jn_diag, 0)) {
        if (jn_classes) jn_class_event(p, JN_DESTROY);
        if (jn_stats_on) {
            jn_stats_destroyed(p);
            if (jn_recon_active) __atomic_add_fetch(&jn_stat_recon_freed, 1, __ATOMIC_RELAXED);
        }
    }
    if (info->flags & JN_RC_IS_ARRAY) {
        *(int32_t*)((char*)p + JAVA_ARR_ELEM_SIZE_OFFSET) &= (int32_t)~JAVA_ARR_FLAG_MANAGED;
        *(uint32_t*)((char*)p + JAVA_ARR_RC_OFFSET) = 0;
        p = jn_array_base(p);
    }
    jn_obj_free(p);
}

static void jn_rc_destroy(void* p, JnRcInfo* info) {
    if (jn_rc_simple(p, info)) {
        jn_rc_drop_refs(p, info);
        jn_rc_free_simple(p, info);
        return;
    }
    if (jn_classes) jn_class_event(p, JN_DESTROY);
    if (jn_stats_on) {
        jn_stats_destroyed(p);
        if (jn_recon_active) __atomic_add_fetch(&jn_stat_recon_freed, 1, __ATOMIC_RELAXED);
    }
    if (jn_birth) {
        JnRcRef r;
        JnLife* life = jn_rc_get_known(p, info, &r) && jn_rc_ref_cyclic(&r) ? jn_life_for(p, info) : NULL;
        if (life) __atomic_add_fetch(&life->cyclic, 1, __ATOMIC_RELAXED);
    }
    jn_weak_clear(p);
    int array = info != NULL && (info->flags & JN_RC_IS_ARRAY) != 0;
    if (array) jnative_rc_release_elements(p);
    else jnative_rc_release_known_fields(p, info);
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
        jn_rc_destroy(p, info ? info : jn_rc_of(p));
        while (jn_rc_dying_n > 0) {
            JnDying child = jn_rc_dying[--jn_rc_dying_n];
            jn_rc_destroy(child.object, child.info ? child.info : jn_rc_of(child.object));
        }
        jn_rc_destroying = 0;
        return;
    }
    if (jn_rc_dying_n == jn_rc_dying_cap) {
        size_t cap = jn_rc_dying_cap == 0 ? 256 : jn_rc_dying_cap * 2;
        JnDying* grown = cap > jn_rc_dying_cap && cap <= SIZE_MAX / sizeof(*grown)
            ? (JnDying*)realloc(jn_rc_dying, cap * sizeof(*grown)) : NULL;
        if (grown == NULL) {
            jn_rc_destroy(p, info ? info : jn_rc_of(p));
            return;
        }
        jn_rc_dying = grown;
        jn_rc_dying_cap = cap;
    }
    jn_rc_dying[jn_rc_dying_n++] = (JnDying){p, info};
}

static void jn_rc_unwind(void) {
    if (!jn_rc_destroying) return;
    jn_rc_destroying = 0;
    if (jn_rc_dying_n == 0) return;
    JnDying child = jn_rc_dying[--jn_rc_dying_n];
    jn_rc_release_known(child.object, child.info);
}

static void jn_hold_assign(void** hold, void* value) {
    *hold = value;
}

#define JN_FRAME_CLEAR 4

static JnHoldChunk* jn_hold_new_chunk(size_t cap) {
    JnHoldChunk* c = (JnHoldChunk*)calloc(1, sizeof(JnHoldChunk));
    void** slots = (void**)calloc(cap + JN_FRAME_CLEAR, sizeof(void*));
    if (c == NULL || slots == NULL) {
        free(c);
        free(slots);
        __jnative_throw_out_of_memory_error_ctx("__jnative_rc_frame_enter");
    }
    c->slots = slots;
    c->cap = cap;
    c->top = slots;
    return c;
}

static void jn_hold_use_chunk(JnHoldChunk* c) {
    jn_hold_cur = c;
    jn_hold_top = c->top;
    jn_hold_end = c->slots + c->cap;
}

#if defined(__linux__)
static int jn_below_tls(struct dl_phdr_info* info, size_t size, void* top) {
    (void)size;
    uintptr_t block = (uintptr_t)info->dlpi_tls_data;
    if (block > (uintptr_t)__builtin_frame_address(0) && block < *(uintptr_t*)top) *(uintptr_t*)top = block;
    return 0;
}
#endif

JN_SLOW __attribute__((cold,noinline)) JnHoldThread* jn_hold_register(void) {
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
    t->top_pp = &jn_hold_top;
    t->cur_pp = &jn_hold_cur;
    t->exc_pp = jn_exc_slot();
    t->quiet_p = &jn_quiet;
    t->cursors = jn_cursor;
    t->log_pp = jn_log_slot_of_thread();
    t->arena_pp = &jn_arena_first;
    t->arena_cur_pp = &jn_arena_cur;
    t->lists_pp = &jn_frame_lists;
    t->frames_pp = &jn_hold_frames;
    t->frames_n_p = &jn_hold_frame_n;
#ifdef JN_HOTCODE
    t->reload_p = &jn_reload_thread;
#endif
    t->snap_n = 0;
    memset(t->regs, 0, sizeof(t->regs));
    jn_on_own_stack(t);
    if (jn_stack_hi == UINTPTR_MAX) {
        fprintf(stderr, "jnative: cannot determine the bounds of a thread stack\n");
        abort();
    }
    uintptr_t top = jn_stack_hi;
#if defined(__linux__)
    dl_iterate_phdr(jn_below_tls, &top);
#endif
    t->stack_to = top & ~(uintptr_t)7;
    t->stack_from = (uintptr_t)__builtin_frame_address(0) & ~(uintptr_t)7;
    __atomic_store_n(&t->state, JN_TS_RUNNING, __ATOMIC_SEQ_CST);
    __atomic_store_n(&t->acked, __atomic_load_n(&jn_epoch, __ATOMIC_SEQ_CST), __ATOMIC_SEQ_CST);
    __atomic_store_n(&t->live, 1, __ATOMIC_SEQ_CST);
    jn_mutex_unlock(&jn_hold_list_lock);
    if (t->first == NULL) t->first = jn_hold_new_chunk(jn_fiber_self != NULL ? JN_HOLD_CHUNK / 32 : JN_HOLD_CHUNK);
    jn_hold_use_chunk(t->first);
    jn_hold_self = t;
    return t;
}

static inline JnHoldThread* jn_hold_thread(void) {
    return jn_hold_self != NULL ? jn_hold_self : jn_hold_register();
}

static inline void jn_hold_clear(void** holds, int32_t n) {
    memset(holds, 0, JN_FRAME_CLEAR * sizeof(void*));
    if (__builtin_expect(n > JN_FRAME_CLEAR, 0))
        memset(holds + JN_FRAME_CLEAR, 0, (size_t)(n - JN_FRAME_CLEAR) * sizeof(void*));
}

static void jn_hold_cut(void** to) {
    memset(to, 0, (size_t)(jn_hold_top - to) * sizeof(void*));
    jn_hold_top = to;
}

static int jn_native_top(void) {
    return jn_hold_frame_n > 0 && jn_hold_frames[jn_hold_frame_n - 1].top == jn_hold_top
        && (jn_hold_frames[jn_hold_frame_n - 1].flags & JN_FRAME_NATIVE);
}

static inline void jn_poll_rearm(int quiet) {
    (void)__atomic_exchange_n(&jn_quiet, quiet, __ATOMIC_SEQ_CST);
}

static void jn_frame_array_release(void* array) {
    jnative_rc_release_elements(array);
    jn_weak_clear(array);
    jn_rc_array_drop(array);
    if (*(int32_t*)((char*)array + JAVA_ARR_ELEM_SIZE_OFFSET) & JAVA_ARR_FLAG_PREFIXED)
        jn_obj_free(jn_array_base(array));
}

/* Releases the youngest stack object of a record. */
static void jn_hold_drop(int record) {
    JnHoldFrame* f = &jn_hold_frames[record];
    JnStackDrop* drop = f->drops;
    void* object = drop->object;
    f->drops = drop->next;
    JnRcInfo* info = jn_rc_of(object);
    if (info != NULL && (info->flags & JN_RC_IS_ARRAY) && jn_rc_array_word(object) != NULL) {
        jn_frame_array_release(object);
    } else {
        JnFrameList* list = jn_frame_lists;
        if (list && drop == &list->drop) jn_frame_lists = list->previous;
        else list = NULL;
        jnative_rc_release_known_fields(object, info);
        jn_weak_clear(object);
        if (!JN_LAZY_CYCLES && jn_arb_tracked(object)) jn_arb_forget(object);
        if (list && list->buffer) jn_frame_array_release(list->buffer);
    }
}

static inline JnStackDrop* jn_hold_drops(int record) {
    return jn_hold_frames[record].flags & JN_FRAME_DROPS ? jn_hold_frames[record].drops : NULL;
}

static void jn_hold_pop_record(void) {
    int record = jn_hold_frame_n - 1;
    while (jn_hold_drops(record) != NULL) jn_hold_drop(record);
    JnHoldFrame* f = &jn_hold_frames[record];
    JnHoldFrame popped;
    popped.flags = f->flags;
    if (popped.flags & (JN_FRAME_ARENA | JN_FRAME_CHUNK | JN_FRAME_PINS)) popped = *f;
    jn_hold_frame_n--;
    f = jn_hold_frame_n > 0 ? &jn_hold_frames[jn_hold_frame_n - 1] : NULL;
    jn_hold_special = f ? (uintptr_t)f->top - !(f->flags & JN_FRAME_NATIVE) : 0;
    if (popped.flags & JN_FRAME_ARENA) jn_arena_reset(popped.arena, popped.arena_top);
    if (popped.flags & JN_FRAME_CHUNK) {
        jn_hold_cut(jn_hold_cur->slots);
        jn_hold_use_chunk(popped.chunk);
    }
    if (popped.flags & JN_FRAME_PINS) {
        for (int32_t i = 0; i < popped.pinned_n; i++) __jnative_rc_dec(popped.pinned[i]);
        free(popped.pinned);
    }
}

static void jn_hold_pop_to(int keep) {
    while (jn_hold_frame_n > keep) jn_hold_pop_record();
}

JN_SLOW __attribute__((cold,noinline)) void jn_grow_frames(void) {
    int cap = jn_hold_frame_cap == 0 ? 64 : jn_hold_frame_cap * 2;
    JnHoldFrame* grown = (JnHoldFrame*)realloc(jn_hold_frames, (size_t)cap * sizeof(JnHoldFrame));
    if (grown == NULL) __jnative_throw_out_of_memory_error_ctx("__jnative_rc_frame_enter");
    jn_hold_frames = grown;
    jn_hold_frame_cap = cap;
}

JN_SLOW __attribute__((cold,noinline)) JnHoldChunk* jn_next_chunk(JnHoldChunk* c, size_t n) {
    JnHoldChunk* next = c->next;
    if (next == NULL || next->cap < n) {
        JnHoldChunk* fresh = jn_hold_new_chunk(n > JN_HOLD_CHUNK ? n : JN_HOLD_CHUNK);
        fresh->next = next;
        __atomic_store_n(&c->next, fresh, __ATOMIC_RELEASE);
        next = fresh;
    }
    next->top = next->slots;
    return next;
}

#ifdef JN_PGO
#define JN_FRAME_CALL
#else
#define JN_FRAME_CALL __attribute__((noinline))
#endif

static JnHoldFrame* jn_push_record(uint32_t flags) {
    if (jn_hold_frame_n == jn_hold_frame_cap) jn_grow_frames();
    JnHoldFrame* f = &jn_hold_frames[jn_hold_frame_n++];
    f->top = jn_hold_top;
    f->flags = flags;
    jn_hold_special = (uintptr_t)jn_hold_top - !(flags & JN_FRAME_NATIVE);
    return f;
}

static JnHoldFrame* jn_current_frame(void) {
    if (jn_hold_frame_n > 0 && jn_hold_frames[jn_hold_frame_n - 1].top == jn_hold_top)
        return &jn_hold_frames[jn_hold_frame_n - 1];
    return jn_push_record(0);
}

JN_SLOW JN_SLOW_CALL void** jn_frame_enter_slow(int32_t n) {
    JnHoldThread* self = jn_hold_thread();
    if (__atomic_load_n(&self->state, __ATOMIC_RELAXED) != JN_TS_RUNNING) jn_leave_native(self);
    jn_poll_rearm(1);
    jn_safepoint(self);
    void** holds = jn_hold_top;
    if (jn_hold_end - holds < n) {
        JnHoldChunk* previous = jn_hold_cur;
        previous->top = holds;
        jn_hold_use_chunk(jn_next_chunk(previous, (size_t)n));
        holds = jn_hold_top;
        jn_hold_top = holds + n;
        jn_push_record(JN_FRAME_CHUNK)->chunk = previous;
    } else jn_hold_top = holds + n;
    return holds;
}

JN_FRAME_CALL void** __jnative_rc_frame_enter(int32_t n) {
    void** holds = jn_hold_top;
    void** top = holds + n;
    if (__builtin_expect(!__atomic_load_n(&jn_quiet, __ATOMIC_RELAXED), 0) || __builtin_expect((uintptr_t)top > (uintptr_t)jn_hold_end, 0))
        return jn_frame_enter_slow(n);
    jn_hold_top = top;
    return holds;
}

void __jnative_rc_stack_push(void* object, JnStackDrop* drop) {
    JnHoldFrame* frame = jn_current_frame();
    drop->object = object;
    drop->next = frame->flags & JN_FRAME_DROPS ? frame->drops : NULL;
    frame->drops = drop;
    frame->flags |= JN_FRAME_DROPS;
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

// What does not live in a block, and every birth while they are recorded.
JN_SLOW JN_SLOW_CALL void jn_born_apart(void* object) {
    uint32_t* word = jn_obj_rc_word(object);
    if (jn_classes) jn_class_event(object, JN_BIRTH);
    if (jn_birth || !jn_obj_in_heap(object)) {
        // Nobody can trace it, or its counts are recorded: then it is counted from the start.
        *word = (*word & JN_RC_CYCLIC) | JN_RC_ZCT | JN_RC_INCD;
    } else if (jn_in_block(object)) {
        jn_newborn[(uintptr_t)object >> 10] |= jn_cell_bit((uintptr_t)object);
        return;
    } else {
        *word |= JN_RC_LISTED;
    }
    jn_zct_append(object);
}

#define JN_BORN(cyclic) (JN_RC_YOUNG | JN_RC_ZCT | ((cyclic) ? JN_RC_CYCLIC : 0))

static inline __attribute__((always_inline)) void jn_born(void* object, uint32_t header) {
    *jn_obj_rc_word(object) = header;
    uintptr_t a = (uintptr_t)object;
    if (__builtin_expect(a >= jn_plain_end, 0)) jn_born_apart(object);
    else jn_newborn[a >> 10] |= jn_cell_bit(a);
}

// An object whose death takes more than freeing the cell.
JN_SLOW JN_SLOW_CALL void jn_born_special(void* object) {
    if (!(jn_rc_info(jn_obj_class(object))->flags & JN_RC_LIGHT)) jn_special_note(object);
}

JN_SLOW JN_SLOW_CALL static void jn_register_slow(void* object, uint32_t header) {
    jn_born(object, header);
    JnRcInfo* info = (JnRcInfo*)__atomic_load_n(&((JNativeVTable*)jn_obj_class(object))->rc_cache, __ATOMIC_ACQUIRE);
    if (__builtin_expect(info == NULL || !(__atomic_load_n(&info->flags, __ATOMIC_RELAXED) & JN_RC_LIGHT), 0)) jn_born_special(object);
}

static int jn_cursor_next(JnCursor* k, uint32_t from);
JN_SLOW __attribute__((noinline)) int jn_block_open(unsigned c, JnHoldThread* t);

// The cell after those at hand: from the rest of the block or from another one. NULL if the object
// has to take the long way.
static inline __attribute__((always_inline)) void* jn_cell_more(unsigned c) {
    JnCursor* k = &jn_cursor[c];
    if (__builtin_expect(jn_diag || jn_hold_self == NULL || !jn_obj_ready(), 0)) return NULL;
    if (k->word == 0 && !(k->block != 0 && jn_cursor_next(k, k->at + 1)) && !jn_block_open(c, jn_hold_self)) return NULL;
    return jn_cell_take(c, 1);
}

static inline __attribute__((always_inline)) int jn_light(size_t size, JNativeVTable* vtable) {
    JnRcInfo* info = (JnRcInfo*)__atomic_load_n(&vtable->rc_cache, __ATOMIC_ACQUIRE);
    return __builtin_expect(size <= JN_OBJ_MAX && info != NULL && (__atomic_load_n(&info->flags, __ATOMIC_RELAXED) & JN_RC_LIGHT), 1);
}

static inline __attribute__((always_inline)) void* jn_make_in(void* p, unsigned c, void* vtable, uint32_t header) {
    jn_cell_zero(p, jn_obj_class_size(c));
    jn_obj_set_class(p, vtable);
    *jn_obj_rc_word(p) = header;
    return p;
}

JN_SLOW JN_REF_SLOW static void* jn_make_slow(void* vtable, size_t size, uint32_t header) {
    if (jn_light(size, (JNativeVTable*)vtable)) {
        unsigned c = jn_obj_class_of(size);
        void* cell = jn_cell_more(c);
        if (__builtin_expect(cell != NULL, 1)) return jn_make_in(cell, c, vtable, header);
    }
    void* p = jn_obj_alloc_slow(size);
    if (p == NULL) {
        fprintf(stderr, "jnative: out of memory allocating an object of %zu bytes\n", size);
        abort();
    }
    jn_obj_set_class(p, vtable);
    jn_register_slow(p, header);
    return p;
}

static inline __attribute__((always_inline)) void* jn_make(JNativeVTable* vtable, size_t size, uint32_t header) {
    if (jn_light(size, vtable)) {
        unsigned c = jn_obj_class_of(size);
        void* cell = jn_cell_take(c, 1);
        if (__builtin_expect(cell != NULL, 1)) return jn_make_in(cell, c, vtable, header);
    }
    return jn_make_slow(vtable, size, header);
}

JN_SHORT void* jn_make_any(void* vtable, size_t size, uint32_t header) {
    return jn_make(vtable, size, header);
}

// The vtable comes in rdi, the object goes back in rax.
#if JN_BY_HAND
_Static_assert(OBJECT_CLASS_OFFSET == 0 && OBJECT_RC_OFFSET == 4, "jn_make_* write the header");
#define JN_MAKE(name, size, header, zero)                                      \
JN_SLOW JN_REF_SLOW __attribute__((used)) static void* jn_make_slow_##name(void* vtable) { return jn_make_slow(vtable, size, header); } \
JN_SLOW JN_REF_SLOW __attribute__((used)) static void* jn_make_more_##name(void* vtable) { \
    void* cell = jn_cell_more((size) / 16 - 1);                                \
    return __builtin_expect(cell != NULL, 1) ? jn_make_in(cell, (size) / 16 - 1, vtable, header) : jn_make_slow(vtable, size, header); \
}                                                                              \
JN_MAKE_BY(jn_make_##name, JN_LOOK_AT_CLASS, slow_##name, size, header, zero)  \
JN_MAKE_BY(jn_make_light_##name, "", more_##name, size, header, zero)
#define JN_LOOK_AT_CLASS                                                       \
            "movq %c[info](%%rdi), %%r11\n\ttestq %%r11, %%r11\n\tje 1f\n\t"      \
            "testl %[light], %c[flags](%%r11)\n\tje 1f\n\t"
#define JN_MAKE_BY(function, look, slow, size, header, zero)                   \
JN_HAND void* function(void* vtable) {                                         \
    __asm__ volatile(look "movq %%fs:jn_cursor@tpoff+%c[word], %%rax\n\ttestq %%rax, %%rax\n\tje 1f\n\t" \
            "leaq -1(%%rax), %%r11\n\tandq %%rax, %%r11\n\t"                    \
            "movq %%r11, %%fs:jn_cursor@tpoff+%c[word]\n\t"                       \
            "rep bsfq %%rax, %%rax\n\tshlq $4, %%rax\n\t"                       \
            "addq %%fs:jn_cursor@tpoff+%c[base], %%rax\n\t"                       \
            "movq %%rdi, %%r11\n\tshrq $" JN_TEXT(JN_REF_SHIFT) ", %%r11\n\t"                           \
            "xorps %%xmm0, %%xmm0\n\t"                                          \
            "movl %%r11d, (%%rax)\n\tmovl %[head], 4(%%rax)\n\tmovlps %%xmm0, 8(%%rax)\n\t" \
            zero "retq\n1:\tjmp %P[out]"                                       \
            :: [info] "i"(offsetof(JNativeVTable, rc_cache)), [flags] "i"(offsetof(JnRcInfo, flags)), [light] "i"(JN_RC_LIGHT), \
               [word] "i"(((size) / 16 - 1) * sizeof(JnCursor) + offsetof(JnCursor, word)), \
               [base] "i"(((size) / 16 - 1) * sizeof(JnCursor) + offsetof(JnCursor, base)), \
               [head] "i"(header), [out] "i"(jn_make_##slow) : "memory");                 \
}
#else
#define JN_MAKE(name, size, header, zero) JN_SHORT void* jn_make_##name(void* vtable) { return jn_make(vtable, size, header); }
#endif
#define JN_ZERO(at) "movaps %%xmm0, " #at "(%%rax)\n\t"
#define JN_ZERO_32 JN_ZERO(16)
#define JN_ZERO_48 JN_ZERO_32 JN_ZERO(32)
#define JN_ZERO_64 JN_ZERO_48 JN_ZERO(48)
#define JN_ZERO_80 JN_ZERO_64 JN_ZERO(64)
#define JN_ZERO_96 JN_ZERO_80 JN_ZERO(80)
#define JN_ZERO_112 JN_ZERO_96 JN_ZERO(96)
#define JN_ZERO_128 JN_ZERO_112 JN_ZERO(112)
#define JN_MAKES(size, zero) JN_MAKE(size, size, JN_BORN(0), zero) JN_MAKE(cyclic_##size, size, JN_BORN(1), zero)
JN_MAKES(16, "") JN_MAKES(32, JN_ZERO_32) JN_MAKES(48, JN_ZERO_48) JN_MAKES(64, JN_ZERO_64)
JN_MAKES(80, JN_ZERO_80) JN_MAKES(96, JN_ZERO_96) JN_MAKES(112, JN_ZERO_112) JN_MAKES(128, JN_ZERO_128)

#if JN_BY_HAND && defined(JN_JIT)
/* Looking at the class of each new object mostly means waiting for memory. New code is built when its classes are known,
 * and what is looked at never changes: so it does without. 0 if the class needs the long way or is not known yet. */
static uint64_t jn_make_for_class(uint64_t function, uint64_t vtable) {
#define JN_PAIR(size) { (void*)jn_make_##size, (void*)jn_make_light_##size }, { (void*)jn_make_cyclic_##size, (void*)jn_make_light_cyclic_##size }
    static void* const makers[][2] = { JN_PAIR(16), JN_PAIR(32), JN_PAIR(48), JN_PAIR(64), JN_PAIR(80), JN_PAIR(96), JN_PAIR(112), JN_PAIR(128) };
#undef JN_PAIR
    for (size_t i = 0; i < sizeof(makers) / sizeof(makers[0]); i++) {
        if ((uint64_t)(uintptr_t)makers[i][0] == function)
            return jn_light(0, (JNativeVTable*)(uintptr_t)vtable) ? (uint64_t)(uintptr_t)makers[i][1] : 0;
    }
    return 0;
}
#endif

// A zeroed object with its class and header, noted for the rounds.
void* __jnative_new(uint64_t size, void* vtable, int32_t cyclic) {
    if (__builtin_constant_p(size) && __builtin_constant_p(cyclic)) {
        switch ((size + 15) >> 4) {
#define JN_CASE(n, size) case n: return cyclic ? jn_make_cyclic_##size(vtable) : jn_make_##size(vtable);
        JN_CASE(1, 16) JN_CASE(2, 32) JN_CASE(3, 48) JN_CASE(4, 64)
        JN_CASE(5, 80) JN_CASE(6, 96) JN_CASE(7, 112) JN_CASE(8, 128)
#undef JN_CASE
        default: break;
        }
    }
    return jn_make_any(vtable, size, JN_BORN(cyclic));
}

// For C code. Until the object is stored where others can see it, __jnative_rc_store_fresh fills it.
void* __jnative_native_new(size_t size, void* vtable) {
    JnRcInfo* info = jn_rc_info(vtable);
    if (info->offset < 0) {
        // Nobody knows what such an object refers to, so all of it is counted.
        void* p = __jnative_obj_alloc(size);
        if (p != NULL) jn_obj_set_class(p, vtable);
        return p;
    }
    return jn_make_any(vtable, size, JN_BORN(info->flags & JN_RC_ARB));
}

static void jn_hold_pin(JnHoldFrame* f, void* value) {
    if (value == NULL || jn_rc_try_inc(value) != 2) return;
    if (!(f->flags & JN_FRAME_PINS)) {
        f->pinned = NULL;
        f->pinned_n = f->pinned_cap = 0;
        f->flags |= JN_FRAME_PINS;
    }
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
    return __builtin_expect(!__atomic_load_n(&jn_quiet, __ATOMIC_RELAXED), 0) ? jn_frame_enter_slow(1) : NULL;
}

JN_SLOW JN_SLOW_CALL void jn_frame_return_slow(void** holds, void* ret) {
    JnHoldThread* t = jn_hold_self;
    if (t == NULL) return;
    jn_hold_assign(&t->ret, ret);
    int chunk = 0;
    while (!chunk && jn_hold_frame_n > 0) {
        JnHoldFrame* f = &jn_hold_frames[jn_hold_frame_n - 1];
        if (f->top != jn_hold_top || (f->flags & JN_FRAME_NATIVE)) break;
        chunk = (f->flags & JN_FRAME_CHUNK) != 0;
        jn_hold_pop_record();
    }
    if (!chunk) jn_hold_cut(holds);
    if (jn_native_top()) jn_hold_pin(&jn_hold_frames[jn_hold_frame_n - 1], ret);
    if (jn_native_top()) __atomic_store_n(&jn_quiet, 0, __ATOMIC_RELAXED);
    jn_safepoint_ack(t);
}

static inline void jn_frame_return(void** holds, int32_t n, void* ret) {
    if (__builtin_expect(jn_hold_special >= (uintptr_t)holds, 0)) {
        jn_frame_return_slow(holds, ret);
        return;
    }
    jn_hold_top = holds;
    jn_hold_clear(holds, n);
}

void __jnative_rc_forward(void** frame, void* ret) {
    if (frame) jn_frame_return(frame, 1, ret);
}

JN_SLOW JN_SLOW_CALL void jn_poll_slow(void) {
    JnHoldThread* t = jn_hold_thread();
    if (__atomic_load_n(&t->state, __ATOMIC_RELAXED) != JN_TS_RUNNING) jn_leave_native(t);
    jn_poll_rearm(!jn_native_top());
    jn_safepoint(t);
}

void __jnative_rc_poll(void) {
    if (__builtin_expect(!*(volatile int*)&jn_quiet, 0)) jn_poll_slow();
}

// A frameless method has no safepoint after loading its result. Publish the
// result before acknowledging, with the pin a native caller expects.
JN_SLOW JN_SLOW_CALL void jn_leaf_return_slow(void* ret) {
    JnHoldThread* t = jn_hold_thread();
    if (__atomic_load_n(&t->state, __ATOMIC_RELAXED) != JN_TS_RUNNING) jn_leave_native(t);
    jn_hold_assign(&t->ret, ret);
    if (jn_native_top()) jn_hold_pin(&jn_hold_frames[jn_hold_frame_n - 1], ret);
    jn_poll_rearm(!jn_native_top());
    jn_safepoint(t);
}

JN_FRAME_CALL void __jnative_rc_leaf_return(void* ret) {
    if (__builtin_expect(!__atomic_load_n(&jn_quiet, __ATOMIC_RELAXED), 0)) jn_leaf_return_slow(ret);
}

JN_FRAME_CALL void __jnative_rc_frame_exit(void** holds, int32_t n, void* ret) {
    jn_frame_return(holds, n, ret);
}

JN_FRAME_CALL void __jnative_rc_return_born(void** holds, int32_t n, void* ret) {
    jn_frame_return(holds, n, ret);
}

int32_t __jnative_rc_native_enter(void) {
    JnHoldThread* t = jn_hold_thread();
    if (__atomic_load_n(&t->state, __ATOMIC_RELAXED) != JN_TS_RUNNING) jn_leave_native(t);
    jn_safepoint_ack(t);
    return 0;
}

void __jnative_rc_native_exit(int32_t depth, void* ret) {
    (void)depth;
    (void)ret;
    JnHoldThread* t = jn_hold_self;
    if (t != NULL && __atomic_load_n(&t->state, __ATOMIC_RELAXED) != JN_TS_RUNNING) jn_leave_native(t);
}

void __jnative_rc_thread_attach(void) {
    jn_hold_thread();
}

void __jnative_rc_thread_exit(void);

#if defined(__linux__)
static void jn_drop_file_pages(uintptr_t lo, uintptr_t hi, int pagemap) {
    uintptr_t page = (uintptr_t)sysconf(_SC_PAGESIZE);
    lo = (lo + page - 1) & ~(page - 1);
    hi &= ~(page - 1);
    uint64_t entries[512];
    uintptr_t start = 0;
    while (lo < hi) {
        size_t n = (hi - lo) / page < 512 ? (hi - lo) / page : 512;
        ssize_t got = pread(pagemap, entries, n * 8, (off_t)(lo / page * 8));
        if (got != (ssize_t)(n * 8)) break;
        for (size_t i = 0; i < n; i++, lo += page) {
            int file = (entries[i] >> 63 & 1) && (entries[i] >> 61 & 1);
            if (file && start == 0) start = lo;
            if (!file && start != 0) {
                madvise((void*)start, lo - start, MADV_DONTNEED);
                start = 0;
            }
        }
    }
    if (start != 0) madvise((void*)start, lo - start, MADV_DONTNEED);
}

/* An emulator hands out the pagemap of the host: its byte order and addresses need not be ours. Pages written here must look written. */
static int jn_pagemap_usable(int pagemap) {
    enum { PROBES = 4 };
    size_t page = (size_t)sysconf(_SC_PAGESIZE);
    char* probe = mmap(NULL, PROBES * page, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (probe == MAP_FAILED) return 0;
    for (int i = 0; i < PROBES; i++) *(volatile char*)(probe + i * page) = 1;
    uint64_t entries[PROBES];
    int usable = pread(pagemap, entries, sizeof(entries), (off_t)((uintptr_t)probe / page * 8)) == (ssize_t)sizeof(entries);
    for (int i = 0; usable && i < PROBES; i++) usable = entries[i] >> 57 == 64;    /* present, not swapped, no file, four bits that are always 0 */
    munmap(probe, PROBES * page);
    return usable;
}

static int jn_drop_startup_segment(struct dl_phdr_info* info, size_t size, void* data) {
    (void)size;
    if (info->dlpi_name != NULL && info->dlpi_name[0] != '\0') return 0;
    int pagemap = *(int*)data;
    for (int i = 0; i < info->dlpi_phnum; i++) {
        const ElfW(Phdr)* ph = &info->dlpi_phdr[i];
        uintptr_t lo = (uintptr_t)info->dlpi_addr + (uintptr_t)ph->p_vaddr;
        uintptr_t hi = lo + (uintptr_t)ph->p_memsz;
        if (ph->p_type == PT_GNU_RELRO || (ph->p_type == PT_LOAD && !(ph->p_flags & PF_W)))
            jn_drop_file_pages(lo, hi, pagemap);
    }
    return 1;
}

void __jnative_release_startup_memory(void) {
    int pagemap = open("/proc/self/pagemap", O_RDONLY | O_CLOEXEC);
    if (pagemap >= 0) {
        if (jn_pagemap_usable(pagemap)) dl_iterate_phdr(jn_drop_startup_segment, &pagemap);
        close(pagemap);
    }
#if defined(__GLIBC__)
    malloc_trim(0);
#endif
}
#elif defined(_WIN32)
extern IMAGE_DOS_HEADER __ImageBase;

void __jnative_release_startup_memory(void) {
    char* base = (char*)&__ImageBase;
    const IMAGE_NT_HEADERS* nt = (const IMAGE_NT_HEADERS*)(base + __ImageBase.e_lfanew);
    const IMAGE_SECTION_HEADER* section = IMAGE_FIRST_SECTION(nt);
    for (WORD i = 0; i < nt->FileHeader.NumberOfSections; i++, section++) {
        /* Unlocking pages that are not locked takes them out of the working set. */
        if (!(section->Characteristics & IMAGE_SCN_MEM_WRITE)) VirtualUnlock(base + section->VirtualAddress, section->Misc.VirtualSize);
    }
    HEAP_OPTIMIZE_RESOURCES_INFORMATION free_memory = {HEAP_OPTIMIZE_RESOURCES_CURRENT_VERSION, 0};
    HeapSetInformation(NULL, HeapOptimizeResources, &free_memory, sizeof(free_memory));
}
#else
void __jnative_release_startup_memory(void) {}
#endif

void __jnative_main_exit(void) {
    __atomic_store_n(&jn_main_exiting, 1, __ATOMIC_RELEASE);
    __jnative_rc_thread_exit();
    __jnative_process_ends();
}

void __jnative_rc_thread_exit(void) {
    JnHoldThread* t = jn_hold_self;
    if (t != NULL) {
        jn_leave_native(t);
        jn_hold_pop_to(0);
        t->ret = NULL;
        jn_zct_handoff(1);
        for (JnHoldChunk* chunk = t->first; chunk != NULL;) {
            JnHoldChunk* next = chunk->next;
            free(chunk->slots);
            free(chunk);
            chunk = next;
        }
        t->first = NULL;
        free(jn_hold_frames);
        jn_cursors_close();
        jn_hold_self = NULL;
        jn_hold_cur = NULL;
        jn_hold_top = jn_hold_end = NULL;
        jn_hold_frames = NULL;
        jn_hold_frame_n = 0;
        jn_hold_frame_cap = 0;
        jn_hold_special = 0;
        __atomic_store_n(&jn_quiet, 0, __ATOMIC_RELAXED);
        __atomic_store_n(&t->loading, NULL, __ATOMIC_RELEASE);
        jn_mutex_lock(&jn_hold_list_lock);
        jn_log_give(t);
        __atomic_store_n(&t->live, 0, __ATOMIC_SEQ_CST);
        jn_mutex_unlock(&jn_hold_list_lock);
    }
#ifdef JN_HOTCODE
    jn_husks_free();
#endif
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
    if (hold != NULL) *hold = v;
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
    (void)self;
    jn_ref_acquire(desired);
    int swapped;
    void* witness = jn_rc_exchange_held(addr, expected, desired, hold, &swapped);
    jn_ref_release(swapped ? expected : desired);
    return witness;
}

int32_t __jnative_rc_cas_in(void** addr, void* expected, void* desired, void* self) {
    if (expected == desired)
        return __atomic_compare_exchange_n(addr, &expected, desired, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
    if (desired && __atomic_load_n(addr, __ATOMIC_SEQ_CST) != expected) return 0;
    (void)self;
    jn_ref_acquire(desired);
    void* witness = expected;
    int swapped = __atomic_compare_exchange_n(addr, &witness, desired, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
    jn_ref_release(swapped ? expected : desired);
    return swapped;
}

void* __jnative_rc_swap_in(void** addr, void* value, void** hold, void* self) {
    (void)self;
    jn_ref_acquire(value);
    void* old = __atomic_exchange_n(addr, value, __ATOMIC_SEQ_CST);
    if (hold != NULL) *hold = old;
    jn_ref_release(old);
    return old;
}

void __jnative_rc_dec(void* p) {
    if (p != NULL) jn_rc_dec_now(p);
}

void* __jnative_rc_load_ref(void* slot, void** hold) {
    void* v = jn_decode(__atomic_load_n((jn_ref_t*)slot, __ATOMIC_SEQ_CST));
    if (hold != NULL) *hold = v;
    return v;
}

void* __jnative_rc_load_ret_ref(void* slot) {
    JnHoldThread* t = jn_hold_thread();
    void* v = jn_decode(__atomic_load_n((jn_ref_t*)slot, __ATOMIC_SEQ_CST));
    t->ret = v;
    return v;
}

JN_SLOW JN_REF_SLOW void jn_store_acquire_slow(void* value) {
    jn_ref_acquire(value);
}

JN_SLOW JN_REF_SLOW void jn_store_release_slow(void* old) {
    jn_ref_release(old);
}

JN_SLOW JN_REF_SLOW void jn_store_acquire_rare(void* value) {
    if (__builtin_expect(jn_obj_in_heap(value) && jn_birth == NULL, 1)) {
        uint32_t* word = jn_obj_rc_word(value);
        uint32_t w = __atomic_load_n(word, __ATOMIC_RELAXED);
        if (w & JN_RC_IMMORTAL) return;
        while (__builtin_expect((w & (JN_RC_COUNT | JN_RC_ZCT)) && !(w & (JN_RC_STACK | JN_RC_IMMORTAL | JN_RC_RETIRED))
                && (w & JN_RC_COUNT) != JN_RC_COUNT, 1)) {
            if (__atomic_compare_exchange_n(word, &w, (w + 1) | JN_RC_INCD, 1, __ATOMIC_SEQ_CST, __ATOMIC_RELAXED)) {
                jn_counted(value, w);
                return;
            }
        }
    } else if (jn_rc_in_static(value)) return;
    jn_store_acquire_slow(value);
}

// For a reference that is counted right when it is stored.
static inline __attribute__((always_inline)) void jn_store_acquire(void* self, void* value) {
    if (value == self) return;
    uint32_t* word = jn_obj_rc_word(value);
    uint32_t w = __atomic_load_n(word, __ATOMIC_RELAXED);
    if (__builtin_expect((uintptr_t)value >= jn_count_lo, 1)) {
        while (__builtin_expect(!(w & (JN_RC_RETIRED | JN_RC_STACK)) && (w & (JN_RC_COUNT | JN_RC_ZCT)) && ((w + 1) & JN_RC_COUNT), 1)) {
            if (__atomic_compare_exchange_n(word, &w, (w + 1) | JN_RC_INCD, 1, __ATOMIC_SEQ_CST, __ATOMIC_RELAXED)) {
                jn_counted(value, w);
                return;
            }
        }
    }
    if (!(w & JN_RC_IMMORTAL)) jn_store_acquire_rare(value);
}

JN_SLOW JN_REF_SLOW void jn_edge_inc(void* v) {
    jn_store_acquire(NULL, v);
}

#include "jnative_runtime/arb/log.c"

static struct JnLogChunk** jn_log_slot_of_thread(void) {
    return &jn_log;
}

JN_SLOW JN_REF_SLOW void* jn_young_replace_marking(void* slot, void* value) {
    for (;;) {
        void* old = jn_ref_get_acq(slot);
        jn_young_shade(old);
        if (jn_ref_cas(slot, old, value)) return old;
    }
}

// While the living are being looked for, a reference is shaded before it goes. That does not start
// before this thread has passed a safepoint.
static inline __attribute__((always_inline)) void* jn_young_replace(void* slot, void* value) {
    if (__builtin_expect(__atomic_load_n(&jn_young_marking, __ATOMIC_SEQ_CST), 0)) return jn_young_replace_marking(slot, value);
    return jn_ref_xchg(slot, value);
}

static inline __attribute__((always_inline)) void jn_young_put(void* slot, void* value) {
    if (__builtin_expect(__atomic_load_n(&jn_young_marking, __ATOMIC_SEQ_CST), 0)) jn_young_replace_marking(slot, value);
    else jn_ref_put_rel(slot, value);
}

// Whether a store into the object needs nothing else.
static inline __attribute__((always_inline)) int jn_stores_plain(uint32_t w) {
    return __builtin_expect((w & __atomic_load_n(&jn_plain_mask, __ATOMIC_RELAXED)) != 0, 1);
}

// Whether the object lets each store count. Otherwise the references that come and go are only shaded.
static inline __attribute__((always_inline)) int jn_stores_count(void* self) {
    if (self == NULL) return 1;
    uint32_t w = __atomic_load_n(jn_obj_rc_word(self), __ATOMIC_ACQUIRE);
    return !jn_stores_plain(w) && !jn_is_young(w) && !jn_log_ready(self, w);
}

/* A reference that is stored has to be shaded only until the thread has taken its snapshot. After that it comes
 * from there or from an object that the round looks at, or it is newer than the round. */
static inline __attribute__((always_inline)) void jn_shade_stored(void* v) {
    if (__builtin_expect(__atomic_load_n(&jn_young_marking, __ATOMIC_SEQ_CST), 0) && v != NULL
        && (jn_hold_self == NULL || (__atomic_load_n(&jn_hold_self->acked, __ATOMIC_RELAXED) & 1))) jn_young_shade_slow(v);
}

JN_SLOW JN_REF_SLOW int jn_release_rare(void* old) {
    if (__builtin_expect(jn_obj_in_heap(old) && jn_birth == NULL && !jn_recon_active, 1)) {
        uint32_t* word = jn_obj_rc_word(old);
        uint32_t w = __atomic_load_n(word, __ATOMIC_RELAXED);
        if (w & JN_RC_IMMORTAL) return 1;
        while ((w & JN_RC_ZCT) && (w & JN_RC_COUNT) && !(w & (JN_RC_STACK | JN_RC_IMMORTAL | JN_RC_RETIRED))) {
            if (__atomic_compare_exchange_n(word, &w, (w - 1) | JN_RC_TOUCHED, 1, __ATOMIC_SEQ_CST, __ATOMIC_RELAXED)) return 1;
        }
    } else if (jn_rc_in_static(old)) return 1;
    return 0;
}

static inline __attribute__((always_inline)) int jn_release_fast(void* self, void* old) {
    if (old == NULL || old == self) return 1;
    uint32_t* word = jn_obj_rc_word(old);
    uint32_t w = __atomic_load_n(word, __ATOMIC_RELAXED);
    if (w & JN_RC_IMMORTAL) return 1;
    jn_young_shade(old);
    if (__builtin_expect((uintptr_t)old >= jn_count_lo && !jn_recon_active, 1)) {
        while (__builtin_expect((w & (JN_RC_RETIRED | JN_RC_STACK | JN_RC_ZCT)) == JN_RC_ZCT && (w & JN_RC_COUNT), 1)) {
            if (__atomic_compare_exchange_n(word, &w, (w - 1) | JN_RC_TOUCHED, 1, __ATOMIC_SEQ_CST, __ATOMIC_RELAXED)) return 1;
        }
    }
    return (w & JN_RC_IMMORTAL) || jn_release_rare(old);
}

static inline __attribute__((always_inline)) void jn_store_release(void* self, void* old) {
    if (!jn_release_fast(self, old)) jn_store_release_slow(old);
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
    int swapped;
    if (!jn_stores_count(self)) {
        jn_shade_stored(desired);
        jn_young_shade(expected);
        return jn_rc_exchange_held_ref(slot, expected, desired, hold, &swapped);
    }
    if (desired != NULL) jn_store_acquire(self, desired);
    void* witness = jn_rc_exchange_held_ref(slot, expected, desired, hold, &swapped);
    jn_store_release(self, swapped ? expected : desired);
    return witness;
}

int32_t __jnative_rc_cas_in_ref(void* slot, void* expected, void* desired, void* self) {
    if (expected == desired) return jn_ref_cas(slot, expected, desired);
    if (__atomic_load_n((jn_ref_t*)slot, __ATOMIC_SEQ_CST) != jn_encode(expected)) return 0;
    if (!jn_stores_count(self)) {
        jn_shade_stored(desired);
        jn_young_shade(expected);
        return jn_ref_cas(slot, expected, desired);
    }
    if (desired != NULL) jn_store_acquire(self, desired);
    int swapped = jn_ref_cas(slot, expected, desired);
    jn_store_release(self, swapped ? expected : desired);
    return swapped;
}

void* __jnative_rc_swap_in_ref(void* slot, void* value, void** hold, void* self) {
    void* old;
    if (!jn_stores_count(self)) {
        jn_shade_stored(value);
        old = jn_young_replace(slot, value);
        if (hold != NULL) *hold = old;
        return old;
    }
    if (value != NULL) jn_store_acquire(self, value);
    old = jn_ref_xchg(slot, value);
    if (hold != NULL) *hold = old;
    jn_store_release(self, old);
    return old;
}

JN_SLOW JN_REF_SLOW void jn_capture_slow(void* closure, void* value) {
    if (jn_on_own_stack(value)) __jnative_rc_pin(closure);
    else if (jn_stores_count(closure)) jn_store_acquire(closure, value);
    else jn_shade_stored(value);
}

JN_SHORT void jn_capture(void* closure, void* value) {
    if (value == NULL) return;
    if (closure != NULL && jn_stores_plain(__atomic_load_n(jn_obj_rc_word(closure), __ATOMIC_RELAXED))
        && (*jn_obj_rc_word(value) & JN_RC_STACK) != JN_RC_STACK) return;
    jn_capture_slow(closure, value);
}

void __jnative_rc_capture(void* closure, void* value) {
    jn_capture(closure, value);
}

JN_SLOW JN_REF_SLOW void jn_store_shared(void* slot, void* value, void* self) {
    if (!jn_stores_count(self)) {
        jn_shade_stored(value);
        jn_young_put(slot, value);
        return;
    }
    if (value != NULL) {
        jn_ref_t enc = jn_encode(value);
        if (__atomic_load_n((jn_ref_t*)slot, __ATOMIC_RELAXED) == enc) {
            jn_ref_t expected = enc;
            if (__atomic_compare_exchange_n((jn_ref_t*)slot, &expected, enc, 0, __ATOMIC_SEQ_CST, __ATOMIC_RELAXED)) return;
        }
        jn_store_acquire(self, value);
    }
    jn_store_release(self, jn_ref_xchg(slot, value));
}

JN_SLOW JN_REF_SLOW void jn_store_fresh_shared(void* slot, void* value, void* self) {
    if (jn_stores_count(self)) jn_store_acquire(self, value);
    else jn_shade_stored(value);
    jn_ref_put_rel(slot, value);
}

/* Whether the compiler sees that the object belongs to the frame of the function itself. Each round lets stores into it
 * pass and no other thread reads it, so a plain store does. An ordered one would keep the object out of registers. */
static inline __attribute__((always_inline)) int jn_in_own_frame(void* self) {
    uint32_t w = *jn_obj_rc_word(self) & JN_RC_PRIVATE;
    return __builtin_constant_p(w) && w != 0;
}

// In the code itself: so many places store that the processor would not know where their calls go.
void __jnative_rc_store_ref(void* slot, void* value, void* self) {
    if (self != NULL && jn_in_own_frame(self)) {
        *(jn_ref_t*)slot = jn_encode(value);
        return;
    }
    if (__builtin_expect(self != NULL && jn_stores_plain(__atomic_load_n(jn_obj_rc_word(self), __ATOMIC_RELAXED)), 1))
        jn_ref_put_rel(slot, value);
    else jn_store_shared(slot, value, self);
}

void __jnative_rc_store_fresh(void* slot, void* value, void* self) {
    if (self != NULL && jn_in_own_frame(self)) {
        *(jn_ref_t*)slot = jn_encode(value);
        return;
    }
    if (__builtin_expect(self != NULL && jn_stores_plain(__atomic_load_n(jn_obj_rc_word(self), __ATOMIC_RELAXED)), 1))
        jn_ref_put_rel(slot, value);
    else if (value != NULL) jn_store_fresh_shared(slot, value, self);
}

void __jnative_require_box_flag(int32_t flag) {
    if (flag == 0) __jnative_throw_null_pointer_exception_ctx("unboxing", NULL);
}

int32_t __jnative_nonnull_flag(void* p) {
    return p != NULL;
}

void __jnative_rc_store(void** addr, void* value, void* self) {
    (void)self;
    if (!value) {
        void* old = __atomic_exchange_n(addr, (void*)NULL, __ATOMIC_SEQ_CST);
        if (old) jn_ref_release(old);
        return;
    }
    if (__atomic_load_n(addr, __ATOMIC_RELAXED) == value) {
        void* expected = value;
        if (__atomic_compare_exchange_n(addr, &expected, value, 0, __ATOMIC_SEQ_CST, __ATOMIC_RELAXED)) return;
    }
    jn_ref_acquire(value);
    void* old = __atomic_exchange_n(addr, value, __ATOMIC_SEQ_CST);
    jn_ref_release(old);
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
    if (!jn_stores_count(obj)) {
        for (int32_t i = 1; i <= n; i++) jn_young_put((char*)obj + info->fields[i], NULL);
        return;
    }
    for (int32_t i = 1; i <= n; i++) jn_store_release(obj, jn_ref_xchg((char*)obj + info->fields[i], NULL));
}

void __jnative_rc_local_begin(void* object) {
    *jn_obj_rc_word(object) = JN_RC_STACK;
}

void __jnative_rc_local_uncount(void* object) {
    (void)object;
}

static void jnative_rc_release_elements(void* arr) {
    if (jn_owned(arr)) return;
    void* mirror = jn_obj_class(arr);
    if (mirror == NULL) return;
    JnRcInfo* info = jn_rc_info(mirror);
    if (!(info->flags & JN_RC_REF_ARRAY)) return;
    int32_t len = *(int32_t*)((char*)arr + JAVA_ARR_LENGTH_OFFSET);
    jn_ref_t* slots = jn_arr_slots(arr);
    if (!jn_stores_count(arr)) {
        for (int32_t i = 0; i < len; i++) jn_young_put(&slots[i], NULL);
        return;
    }
    for (int32_t i = 0; i < len; i++) jn_store_release(arr, jn_ref_xchg(&slots[i], NULL));
}

static inline __attribute__((always_inline)) void jn_rc_drop_ref(void* p, void* v) {
    if (v == NULL || v == p) return;
    uint32_t* word = jn_obj_rc_word(v);
    uint32_t w = __atomic_load_n(word, __ATOMIC_RELAXED);
    while (!(w & (JN_RC_STACK | JN_RC_RETIRED)) && (w & JN_RC_ZCT) && (w & JN_RC_COUNT) > 1) {
        if (__atomic_compare_exchange_n(word, &w, jn_recon_active ? w - 1 : (w - 1) | JN_RC_TOUCHED, 1,
                                        __ATOMIC_SEQ_CST, __ATOMIC_RELAXED)) return;
    }
    // A retired target dies in the same round.
    if (!(w & (JN_RC_RETIRED | JN_RC_IMMORTAL))) jn_ref_release(v);
}

// Nobody else can reach a dead object, so its slots need neither atomics nor clearing.
static void jn_rc_drop_refs(void* p, JnRcInfo* info) {
    if (info->flags & JN_RC_IS_ARRAY) {
        if (!(info->flags & JN_RC_REF_ARRAY)) return;
        int32_t len = *(int32_t*)((char*)p + JAVA_ARR_LENGTH_OFFSET);
        jn_ref_t* slots = jn_arr_slots(p);
        for (int32_t i = 0; i < len; i++) jn_rc_drop_ref(p, jn_decode(slots[i]));
    } else if (info->fields != NULL) {
        for (int32_t i = 1; i <= info->fields[0]; i++) jn_rc_drop_ref(p, jn_ref_get((char*)p + info->fields[i]));
    }
}

#include "jnative_runtime/arb/arb.c"
#include "jnative_runtime/arb/blocks.c"
#include "jnative_runtime/arb/cycles.c"
#include "jnative_runtime/arb/young.c"
#include "jnative_runtime/fiber/fiber.c"

void __jnative_rc_cyclic(void* p) {
    uint32_t* word = p == NULL ? NULL : jn_rc_word_locked(p);
    if (word != NULL) __atomic_or_fetch(word, JN_RC_CYCLIC, __ATOMIC_SEQ_CST);
}

void* __jnative_stateless_lambda(void* vt, uint64_t size) {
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

static int jn_rc_is_immortal(void* v) {
    uint32_t* word = jn_rc_word_locked(v);
    return word != NULL && (__atomic_load_n(word, __ATOMIC_ACQUIRE) & JN_RC_IMMORTAL) != 0;
}

static inline JnRcInfo* jn_ref_edge(void* self, void* slot, JnRcRef* rv, JnRcInfo* info) {
    if (self == NULL || !jn_rc_ref_tracked(rv)) return NULL;
    if (info && jn_rc_in_static(self)) return NULL;
    JnRcRef rs;
    if (!jn_rc_get_known(self, info ? info : jn_rc_of(self), &rs) || !jn_rc_ref_tracked(&rs)) return NULL;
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

// One pending ownership per pair. Collisions and duplicate edges use the
// synchronous path. A null source transfers an existing counted slot to us.
enum { JN_DEFER_CAP = 4096 };
typedef struct {
    int lock, cancelled;
    void *src, *dst;
    JnRcRef owner, value;
} JnDeferred;
static JnDeferred jn_deferred[JN_DEFER_CAP];
static uint64_t jn_defer_bits[JN_DEFER_CAP / 64];

static void jn_defer_close(void) {
    // Wait for producers that passed the enable check before the final scan.
    for (size_t i = 0; i < JN_DEFER_CAP; ++i) {
        jn_spin_lock(&jn_deferred[i].lock);
        jn_spin_unlock(&jn_deferred[i].lock);
    }
}

static size_t jn_defer_index(void* src, void* dst) {
    return jnative_mix((uintptr_t)src ^ ((uintptr_t)dst << 1)) & (JN_DEFER_CAP - 1);
}

static void jn_defer_mark(size_t i) {
    __atomic_fetch_or(&jn_defer_bits[i / 64], UINT64_C(1) << (i % 64), __ATOMIC_RELEASE);
}

static int jn_defer_offer(void* src, void* dst, JnRcInfo* owner, JnRcRef* value) {
    if (!__atomic_load_n(&jn_defer_enabled, __ATOMIC_RELAXED) || jn_recon_active ||
        jn_obj_collector || jn_arb_writing || jn_arb_read_depth ||
        !jn_obj_in_heap(dst) || (src && !jn_obj_in_heap(src))) return 0;
    JnRcRef from = {0};
    if (src && !jn_rc_get_known(src, owner, &from)) return 0;
    // Raw container storage and compiler-owned objects can bypass RC on free.
    // Restrict transfer to objects already under zero-count reconciliation.
    if (!(__atomic_load_n(value->word, __ATOMIC_ACQUIRE) & JN_RC_ZCT) ||
        (src && !(__atomic_load_n(from.word, __ATOMIC_ACQUIRE) & JN_RC_ZCT))) return 0;
    size_t i = jn_defer_index(src, dst);
    JnDeferred* e = &jn_deferred[i];
    if (__atomic_exchange_n(&e->lock, 1, __ATOMIC_ACQUIRE)) return 0;
    if (e->dst || !__atomic_load_n(&jn_defer_enabled, __ATOMIC_SEQ_CST)) goto fallback;
    if (src) {
        if (jn_rc_word_inc(src, from.word) != 2) goto fallback;
        if (jn_rc_word_inc(dst, value->word) != 2) {
            jn_spin_unlock(&e->lock);
            jn_rc_dec_ref(src, &from);
            return 0;
        }
    } else {
        uint32_t w = __atomic_load_n(value->word, __ATOMIC_ACQUIRE);
        if (!(w & JN_RC_COUNT) || (w & (JN_RC_STACK | JN_RC_IMMORTAL | JN_RC_RETIRED))) goto fallback;
    }
    e->src = src;
    e->dst = dst;
    e->owner = from;
    e->value = *value;
    e->cancelled = 0;
    if (src) JN_STAT_INC(jn_stat_defer_edges);
    else JN_STAT_INC(jn_stat_defer_drops);
    jn_defer_mark(i);
    __atomic_add_fetch(&jn_defer_count, 1, __ATOMIC_RELEASE);
    jn_spin_unlock(&e->lock);
    return 1;
fallback:
    jn_spin_unlock(&e->lock);
    return 0;
}

static int jn_defer_cancel(void* src, void* dst) {
    if (!__atomic_load_n(&jn_defer_count, __ATOMIC_ACQUIRE)) return 0;
    JnDeferred* e = &jn_deferred[jn_defer_index(src, dst)];
    jn_spin_lock(&e->lock);
    int found = e->src == src && e->dst == dst && !e->cancelled;
    if (found) {
        e->cancelled = 1;
        JN_STAT_INC(jn_stat_defer_cancelled);
    }
    jn_spin_unlock(&e->lock);
    return found;
}

static void jn_defer_drain(void) {
    for (size_t k = 0; k < JN_DEFER_CAP / 64; ++k) {
        uint64_t bits = __atomic_exchange_n(&jn_defer_bits[k], 0, __ATOMIC_ACQUIRE);
        for (; bits; bits &= bits - 1) {
            size_t i = k * 64 + __builtin_ctzll(bits);
            JnDeferred* e = &jn_deferred[i];
            jn_spin_lock(&e->lock);
            void *src = e->src, *dst = e->dst;
            JnRcRef from = e->owner, to = e->value;
            int link = src && !e->cancelled;
            jn_spin_unlock(&e->lock);

            // Never hold a bucket while entering the graph. A concurrent
            // overwrite can cancel even while the worker is linking.
            const char* error = link ? jn_arb_try_edge_add(src, dst, from.info, to.info) : NULL;
            jn_spin_lock(&e->lock);
            if (error && !e->cancelled) {
                // Keep both pins and retry on the next pass under memory pressure.
                JN_STAT_INC(jn_stat_defer_retries);
                jn_defer_mark(i);
                jn_spin_unlock(&e->lock);
                continue;
            }
            int undo = link && !error && e->cancelled;
            e->dst = e->src = NULL;
            __atomic_sub_fetch(&jn_defer_count, 1, __ATOMIC_RELEASE);
            jn_spin_unlock(&e->lock);
            if (undo) jn_arb_edge_remove(src, dst, from.info, to.info);
            jn_rc_dec_ref(dst, &to);
            if (src) jn_rc_dec_ref(src, &from);
            JN_STAT_INC(jn_stat_defer_completed);
        }
    }
}

static void jn_arb_edge_add(void* src, void* dst, JnRcInfo* owner, JnRcRef* value) {
    if (jn_defer_offer(src, dst, owner, value)) return;
    const char* error = jn_arb_try_edge_add(src, dst, owner, value->info);
    if (error) __jnative_throw_out_of_memory_error_ctx(error);
}

static void jn_ref_acquire(void* v) {
    JnRcRef r;
    if (v != NULL && jn_rc_get(v, &r) && !(__atomic_load_n(r.word, __ATOMIC_ACQUIRE) & JN_RC_IMMORTAL)) jn_rc_word_inc(v, r.word);
}

static void jn_ref_release(void* v) {
    if (v != NULL) jn_rc_dec_now(v);
}

static void jn_rc_static_drop(void* p) {
    JnRcRef r;
    if (!jn_rc_get(p, &r)) return;
    if (jn_rc_ref_tracked(&r)) {
        jn_arb_static_release(p, &r);
        return;
    }
    if (jn_arb_info_tracked(r.info)) {
        if (jn_rc_claim_zero(p, r.word)) jn_rc_release_known(p, r.info);
        else if (JN_LAZY_CYCLES) jn_cc_note(p, &r);
        return;
    }
    jn_rc_dec_ref(p, &r);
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

/* Finishes a copy of original's memory that nobody else knows yet. It already holds what the original refers
 * to, and a young object owes nothing for that. Weak slots are different: each has to be registered, and
 * what it leads to may be dying. */
void __jnative_rc_cloned(void* copy, void* original) {
    JnRcInfo* info = jn_rc_info(jn_obj_class(copy));
    for (int32_t i = 1; info->weak != NULL && i <= info->weak[0]; i++) {
        void* slot = (char*)copy + info->weak[i];
        jn_ref_put(slot, NULL);
        __jnative_weak_store_ref(slot, __jnative_weak_load_ref((char*)original + info->weak[i], __jnative_rc_ret_slot()));
    }
    if (info->flags & JN_RC_REFERENCE) {
        jn_ref_put(__jnative_referent_slot(copy), NULL);
        __jnative_referent_store(copy, __jnative_weak_load_ref(__jnative_referent_slot(original), __jnative_rc_ret_slot()));
    }
    if (jn_is_young(__atomic_load_n(jn_obj_rc_word(copy), __ATOMIC_RELAXED))) return;
    if (info->flags & JN_RC_REF_ARRAY) {
        int32_t len = *(int32_t*)((char*)copy + JAVA_ARR_LENGTH_OFFSET);
        jn_ref_t* slots = jn_arr_slots(copy);
        for (int32_t i = 0; i < len; i++) if (jn_ref_get(&slots[i]) != copy) jn_ref_acquire(jn_ref_get(&slots[i]));
    } else if (info->fields != NULL) {
        for (int32_t i = 1; i <= info->fields[0]; i++) {
            void* slot = (char*)copy + info->fields[i];
            if ((info->flags & JN_RC_REFERENCE) && info->fields[i] == JN_OFF(Reference_referent)) continue;
            if (jn_ref_get(slot) != copy) jn_ref_acquire(jn_ref_get(slot));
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
    if (jn_stores_plain(__atomic_load_n(jn_obj_rc_word(dest), __ATOMIC_RELAXED))) {
        memmove(d, s, (size_t)length * sizeof(*d));
        return 1;
    }
    int backward = src == dest && destPos > srcPos;
    if (jn_stores_count(dest)) {
        for (int32_t k = 0; k < length; k++) {
            int32_t i = backward ? length - 1 - k : k;
            __jnative_rc_store_ref(&d[i], jn_decode(__atomic_load_n(&s[i], __ATOMIC_SEQ_CST)), dest);
        }
        return 1;
    }
    for (int32_t k = 0; k < length; k++) {
        int32_t i = backward ? length - 1 - k : k;
        void* v = jn_ref_get_acq(&s[i]);
        jn_shade_stored(v);
        jn_young_put(&d[i], v);
    }
    return 1;
}

// Arrays whose death the compiler knows and objects of classes without a count. For all others a round
// finds out when they die.
JN_SLOW JN_SLOW_CALL void jn_free_dead(void* p) {
    if (jn_rc_in_static(p)) return;
    JnRcInfo* info = jn_rc_of(p);
    if (info != NULL && info->offset >= 0) return;
    void* first = jn_obj_class(p);
    if (first != NULL && __jnative_is_class_mirror(first)) {
        if (jn_rc_array_word(p) == NULL) jnative_free_array_rc(p);
        return;
    }
    jnative_rc_release_fields(p);
    jn_free_raw(p);
}

void __jnative_free_container(void* p) {
    if (p != NULL && *jn_obj_rc_word(p) == 0) jn_free_dead(p);
}

void __jnative_free_container_storage(void* p) {
    if (p != NULL) jnative_rc_release_fields(p);
}

/* ========================================================================
 *  Monitor table
 * ====================================================================== */

#define HASH_SIZE 65536

/* On the stack of a thread that waits. */
typedef struct MonitorWaiter {
    void*                 thread;      /* a virtual one that has left its carrier, or NULL */
    jn_cond_t             cond;        /* for all others */
    int                   queued;
    int                   notified;
    struct MonitorWaiter* next;
} MonitorWaiter;

typedef struct {
    MonitorWaiter* first;
    MonitorWaiter* last;
} MonitorList;

static void monitor_append(MonitorList* list, MonitorWaiter* w) {
    w->next = NULL;
    w->queued = 1;
    if (list->last != NULL) list->last->next = w;
    else list->first = w;
    list->last = w;
}

static void monitor_remove(MonitorList* list, MonitorWaiter* w) {
    MonitorWaiter* before = NULL;
    for (MonitorWaiter* k = list->first; k != w; k = k->next) before = k;
    if (before != NULL) before->next = w->next;
    else list->first = w->next;
    if (list->last == w) list->last = before;
    w->queued = 0;
}

typedef struct MonitorEntry {
    void* obj;
    jn_mutex_t mutex;
    jn_cond_t entry_cond;
    jn_thread_t owner;
    int count;
    int contenders;
    int waiters;
    int refs;
    MonitorList blocked;    /* virtual threads that want to enter; under the spin lock */
    MonitorList waiting;    /* all threads in Object.wait; under the mutex */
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

static MonitorEntry* monitor_pin_locked(void* obj, int* lock) {
    uint32_t h = hash_ptr(obj);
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
        }
        entry->obj = obj;
        entry->next = monitor_table[h];
        monitor_table[h] = entry;
    }
    entry->refs++;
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

/* The carrier does something else meanwhile. */
static void monitor_take_virtual(MonitorEntry* entry, int* lock, jn_thread_t self, int count, void* thread) {
    MonitorWaiter w = {.thread = thread};
    for (;;) {
        jn_spin_lock(lock);
        if (entry->count == 0) break;
        if (!w.queued) monitor_append(&entry->blocked, &w);
        jn_spin_unlock(lock);
        jn_virtual_wait(thread, JN_VT_BLOCKING);
    }
    if (w.queued) monitor_remove(&entry->blocked, &w);
    entry->owner = self;
    entry->count = count;
    jn_spin_unlock(lock);
}

/* The next virtual thread that may try again, once the monitor is free. */
static void* monitor_next_virtual(MonitorEntry* entry) {
    MonitorWaiter* w = entry->blocked.first;
    if (w == NULL) return NULL;
    void* thread = w->thread;
    monitor_remove(&entry->blocked, w);
    return thread;
}

static void monitor_take_slow(MonitorEntry* entry, int* lock, jn_thread_t self, int count) {
    jn_spin_lock(lock);
    entry->contenders++;
    while (entry->count > 0) {
        jn_spin_unlock(lock);
        jn_cond_wait(&entry->entry_cond, &entry->mutex);
        jn_spin_lock(lock);
    }
    entry->contenders--;
    entry->owner = self;
    entry->count = count;
    jn_spin_unlock(lock);
}

void __jnative_monitor_enter(void* obj) {
    if (obj == NULL) {
        __jnative_throw_null_pointer_exception();
        return;
    }
    jn_thread_t self = jn_thread_self();
    int* lock = monitor_lock_for(obj);
    jn_spin_lock(lock);
    MonitorEntry* entry = monitor_pin_locked(obj, lock);
    if (entry == NULL) return;
    if (entry->count == 0 || jn_thread_equal(entry->owner, self)) {
        entry->owner = self;
        entry->count++;
        jn_spin_unlock(lock);
        return;
    }
    jn_spin_unlock(lock);
    void* virtual = jn_virtual_self();
    if (virtual != NULL) {
        monitor_take_virtual(entry, lock, self, 1, virtual);
        return;
    }
    jn_mutex_lock(&entry->mutex);
    monitor_take_slow(entry, lock, self, 1);
    jn_mutex_unlock(&entry->mutex);
}

void __jnative_monitor_exit(void* obj) {
    if (obj == NULL) {
        __jnative_throw_null_pointer_exception();
        return;
    }
    int* lock = monitor_lock_for(obj);
    jn_spin_lock(lock);
    MonitorEntry* entry = *find_entry(obj);
    void* virtual = NULL;
    if (entry != NULL && monitor_owned_by(entry, jn_thread_self())) {
        if (--entry->count == 0) virtual = monitor_next_virtual(entry);
        if (entry->count == 0 && entry->contenders > 0) {
            jn_spin_unlock(lock);
            jn_mutex_lock(&entry->mutex);
            jn_cond_signal(&entry->entry_cond);
            jn_mutex_unlock(&entry->mutex);
            jn_spin_lock(lock);
        }
        monitor_release_locked(entry);
    }
    jn_spin_unlock(lock);
    if (virtual != NULL) jn_virtual_wake(virtual);
}

/* An interrupt reaches a thread in Object.wait through this: its condition and the mutex of it. */
extern int  __jnative_thread_interrupted(int clear);
extern void __jnative_thread_waits_at(jn_cond_t* cond, jn_mutex_t* mutex);

static void monitor_throw_interrupted(void) {
    __jnative_throw_exception(__jnative_construct_exception("vtable_java_lang_InterruptedException", NULL));
}

void __jnative_monitor_wait(void* obj, int64_t timeout_ms) {
    if (obj == NULL) {
        __jnative_throw_null_pointer_exception();
        return;
    }
    if (__jnative_thread_interrupted(1)) {
        monitor_throw_interrupted();
        return;
    }
    jn_thread_t self = jn_thread_self();
    int* lock = monitor_lock_for(obj);
    jn_spin_lock(lock);
    MonitorEntry* entry = monitor_pin_locked(obj, lock);
    if (entry == NULL) return;
    jn_spin_unlock(lock);
    MonitorWaiter w = {.thread = jn_virtual_self(), .cond = JN_COND_INITIALIZER};
    if (w.thread != NULL) __atomic_store_n((uint8_t*)w.thread + VTHREAD_NOTIFIED_OFFSET, 0, __ATOMIC_SEQ_CST);
    jn_mutex_lock(&entry->mutex);
    monitor_append(&entry->waiting, &w);
    int saved = 0;
    void* virtual = NULL;
    jn_spin_lock(lock);
    entry->waiters++;
    if (monitor_owned_by(entry, self)) {
        saved = entry->count;
        entry->count = 0;
        virtual = monitor_next_virtual(entry);
    }
    int wake = saved > 0 && entry->contenders > 0;
    jn_spin_unlock(lock);
    if (wake) jn_cond_signal(&entry->entry_cond);
    if (virtual != NULL) jn_virtual_wake(virtual);
    if (w.thread != NULL) {
        jn_mutex_unlock(&entry->mutex);
        if (timeout_ms > 0) *(int64_t*)((char*)w.thread + VTHREAD_TIMEOUT_OFFSET) = timeout_ms;
        jn_virtual_wait(w.thread, timeout_ms > 0 ? JN_VT_TIMED_WAITING : JN_VT_WAITING);
        jn_mutex_lock(&entry->mutex);
    } else {
        struct timespec ts;
        if (timeout_ms > 0) {
            jn_now_realtime(&ts);
            ts.tv_sec += (time_t)(timeout_ms / 1000);
            ts.tv_nsec += (long)((timeout_ms % 1000) * 1000000L);
            if (ts.tv_nsec >= 1000000000L) {
                ts.tv_sec++;
                ts.tv_nsec -= 1000000000L;
            }
        }
        __jnative_thread_waits_at(&w.cond, &entry->mutex);
        while (!w.notified && !__jnative_thread_interrupted(0)) {
            if (timeout_ms <= 0) jn_cond_wait(&w.cond, &entry->mutex);
            else if (jn_cond_timedwait(&w.cond, &entry->mutex, &ts) == ETIMEDOUT) break;
        }
    }
    if (w.queued) monitor_remove(&entry->waiting, &w);
    jn_spin_lock(lock);
    entry->waiters--;
    jn_spin_unlock(lock);
    if (w.thread != NULL) {
        jn_mutex_unlock(&entry->mutex);
        if (saved > 0) monitor_take_virtual(entry, lock, self, saved, w.thread);
    } else {
        if (saved > 0) monitor_take_slow(entry, lock, self, saved);
        jn_mutex_unlock(&entry->mutex);
        __jnative_thread_waits_at(NULL, NULL);
    }
    monitor_unpin(entry);
    if (!w.notified && __jnative_thread_interrupted(1)) monitor_throw_interrupted();
}

int __jnative_monitor_held(void* obj) {
    if (obj == NULL) {
        __jnative_throw_null_pointer_exception();
        return 0;
    }
    int* lock = monitor_lock_for(obj);
    jn_spin_lock(lock);
    MonitorEntry* entry = *find_entry(obj);
    int held = entry != NULL && monitor_owned_by(entry, jn_thread_self());
    jn_spin_unlock(lock);
    return held;
}

void __jnative_monitor_notify(void* obj, int all) {
    if (obj == NULL) {
        __jnative_throw_null_pointer_exception();
        return;
    }
    int* lock = monitor_lock_for(obj);
    jn_spin_lock(lock);
    MonitorEntry* entry = *find_entry(obj);
    if (entry == NULL || entry->waiters == 0) {
        jn_spin_unlock(lock);
        return;
    }
    entry->refs++;
    jn_spin_unlock(lock);
    jn_mutex_lock(&entry->mutex);
    for (MonitorWaiter* w; (w = entry->waiting.first) != NULL;) {
        monitor_remove(&entry->waiting, w);
        w->notified = 1;
        if (w->thread != NULL) jn_virtual_notified(w->thread);
        else jn_cond_signal(&w->cond);
        if (!all) break;
    }
    jn_mutex_unlock(&entry->mutex);
    monitor_unpin(entry);
}

/* ========================================================================
 *  Catch context stack
 * ====================================================================== */

static void* clinit_stack_top(void);

typedef struct CatchContext {
    void*    type_info;
    void*    jmp_buf_ptr;
    int      rc_depth;
    void**   rc_top;
    void*    clinit;
} CatchContext;

typedef struct {
    void** top;
    void*  clinit;
    int64_t depth;
} JnTryMark;

#define CATCH_STACK_INITIAL 64

static JN_TLS CatchContext* catch_stack = NULL;
static JN_TLS int          catch_capacity = 0;
static JN_TLS int          catch_depth = 0;
static JN_TLS void*        current_exception = NULL;

static void** jn_exc_slot(void) {
    return &current_exception;
}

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
    ctx->rc_depth    = jn_hold_frame_n;
    ctx->rc_top      = jn_hold_top;
    ctx->clinit      = clinit_stack_top();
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

static void mark_abandoned_clinits(void* keep);

static void jn_catch_restore(void** top, int depth) {
    jn_rc_unwind();
    if (jn_hold_self == NULL) return;
    jn_leave_native(jn_hold_self);
    jn_hold_self->ret = current_exception;
    while (jn_hold_frame_n > depth) {
        if (jn_hold_frames[jn_hold_frame_n - 1].top == top) break;
        jn_hold_pop_record();
    }
    jn_hold_cut(top ? top : jn_hold_self->first->slots);
    __atomic_store_n(&jn_quiet, 0, __ATOMIC_RELAXED);
}

#ifdef JN_OWN_SETJMP
#if defined(__aarch64__)
__attribute__((naked)) int __jnative_setjmp(void* buf) {
    __asm__("stp x19, x20, [x0]\n\tstp x21, x22, [x0, #16]\n\tstp x23, x24, [x0, #32]\n\t"
            "stp x25, x26, [x0, #48]\n\tstp x27, x28, [x0, #64]\n\tstp x29, x30, [x0, #80]\n\t"
            "stp d8, d9, [x0, #96]\n\tstp d10, d11, [x0, #112]\n\tstp d12, d13, [x0, #128]\n\t"
            "stp d14, d15, [x0, #144]\n\tmov x1, sp\n\tstr x1, [x0, #160]\n\tmov w0, #0\n\tret");
}
__attribute__((naked)) void __jnative_longjmp(void* buf, int value) {
    __asm__("ldp x19, x20, [x0]\n\tldp x21, x22, [x0, #16]\n\tldp x23, x24, [x0, #32]\n\t"
            "ldp x25, x26, [x0, #48]\n\tldp x27, x28, [x0, #64]\n\tldp x29, x30, [x0, #80]\n\t"
            "ldp d8, d9, [x0, #96]\n\tldp d10, d11, [x0, #112]\n\tldp d12, d13, [x0, #128]\n\t"
            "ldp d14, d15, [x0, #144]\n\tldr x2, [x0, #160]\n\tmov sp, x2\n\tmov w0, w1\n\tret");
}
#elif defined(__i386__)
__attribute__((naked)) int __jnative_setjmp(void* buf) {
    __asm__("movl 4(%esp), %eax\n\tmovl %ebx, (%eax)\n\tmovl %esi, 4(%eax)\n\tmovl %edi, 8(%eax)\n\t"
            "movl %ebp, 12(%eax)\n\tleal 4(%esp), %ecx\n\tmovl %ecx, 16(%eax)\n\tmovl (%esp), %ecx\n\t"
            "movl %ecx, 20(%eax)\n\txorl %eax, %eax\n\tretl");
}
__attribute__((naked)) void __jnative_longjmp(void* buf, int value) {
    __asm__("movl 4(%esp), %edx\n\tmovl 8(%esp), %eax\n\tmovl (%edx), %ebx\n\tmovl 4(%edx), %esi\n\t"
            "movl 8(%edx), %edi\n\tmovl 12(%edx), %ebp\n\tmovl 16(%edx), %esp\n\tjmpl *20(%edx)");
}
#else
__attribute__((naked)) int __jnative_setjmp(void* buf) {
    __asm__("stmia r0!, {r4-r11}\n\tmov r1, sp\n\tstmia r0!, {r1, lr}\n\tvstmia r0, {d8-d15}\n\t"
            "mov r0, #0\n\tbx lr");
}
__attribute__((naked)) void __jnative_longjmp(void* buf, int value) {
    __asm__("mov r2, r0\n\tmov r0, r1\n\tldmia r2!, {r4-r11}\n\tldmia r2!, {r1, lr}\n\t"
            "vldmia r2, {d8-d15}\n\tmov sp, r1\n\tbx lr");
}
#endif
#endif

static JN_NORETURN void jn_catch_longjmp(void* buf) {
    CatchContext* ctx = current_catch_ctx();
    mark_abandoned_clinits(ctx->clinit);
    jn_husks_cut(buf);
    jn_catch_restore(ctx->rc_top, ctx->rc_depth);
#if defined(_WIN64) && !defined(JN_OWN_SETJMP)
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
} ClinitFrame;

static JN_TLS ClinitFrame* tls_clinit_stack = NULL;

static void* clinit_stack_top(void) {
    return tls_clinit_stack;
}

void __jnative_try_mark(JnTryMark* m) {
    m->top = jn_hold_top;
    m->clinit = tls_clinit_stack;
    m->depth = jn_hold_frame_n;
}

void* __jnative_try_landed(JnTryMark* m) {
    mark_abandoned_clinits(m->clinit);
    jn_husks_cut((char*)__builtin_frame_address(0) + 2 * sizeof(void*));
    jn_catch_restore(m->top, (int)m->depth);
    return current_exception;
}

static int         jn_process_over;
static JN_TLS int  jn_ends_process;

#if defined(JN_JIT) && defined(_WIN32)
static void jn_prof_end(void);
#endif

void __jnative_process_ends(void) {
    if (jn_ends_process) return;
    jn_ends_process = 1;
    __atomic_store_n(&jn_process_over, 1, __ATOMIC_RELEASE);
#if defined(JN_JIT) && defined(_WIN32)
    jn_prof_end();
#endif
}

#if defined(_WIN32) || defined(__arm__)
static void jn_raise(void) {
    CatchContext* ctx = current_catch_ctx();
    if (ctx) jn_catch_longjmp(ctx->jmp_buf_ptr);
}
#else
static JN_TLS struct _Unwind_Exception jn_unwinding;

/* The code that catches an exception overwrites the stack frames below its own. What lies on them is released
 * before, and so is everything younger: that belongs to the same frames. */
static void jn_frames_left(uintptr_t left) {
    uintptr_t here = (uintptr_t)__builtin_frame_address(0);
    JnStackDrop* last = NULL;
    for (int record = jn_hold_frame_n - 1; record >= 0; record--) {
        for (JnStackDrop* drop = jn_hold_drops(record); drop != NULL; drop = drop->next) {
            // The entry or its object can be in the arena, which stays intact.
            uintptr_t entry = (uintptr_t)drop - here, object = (uintptr_t)drop->object - here;
            uintptr_t at = entry < object ? entry : object;
            if (at < left - here) last = drop;
            else if (at < jn_stack_hi - here) goto found;
        }
    }
found:
    if (last == NULL) return;
    jn_rc_unwind();
    jn_leave_native(jn_hold_self);
    jn_hold_self->ret = current_exception;
    for (int record = jn_hold_frame_n - 1;; record--) {
        for (JnStackDrop* drop; (drop = jn_hold_drops(record)) != NULL;) {
            jn_hold_drop(record);
            if (drop == last) return;
        }
    }
}

static _Unwind_Reason_Code jn_unwind_step(int version, _Unwind_Action actions, _Unwind_Exception_Class cls,
                                          struct _Unwind_Exception* object, struct _Unwind_Context* context,
                                          void* thrower) {
    (void)version; (void)cls; (void)object; (void)thrower;
    if (actions & _UA_END_OF_STACK) return _URC_FATAL_PHASE2_ERROR;
    CatchContext* ctx = current_catch_ctx();
    if (ctx && (uintptr_t)_Unwind_GetCFA(context) > (uintptr_t)ctx->jmp_buf_ptr) jn_catch_longjmp(ctx->jmp_buf_ptr);
    if (_Unwind_GetLanguageSpecificData(context)) jn_frames_left((uintptr_t)_Unwind_GetCFA(context));
    return _URC_NO_REASON;
}

/* While the process ends, the system takes the unwind tables of new code away. Java stops all other threads then. */
static void jn_stop_at_end(void) {
    while (__atomic_load_n(&jn_process_over, __ATOMIC_ACQUIRE) && !jn_ends_process) pause();
}

JN_SLOW __attribute__((noinline)) void jn_raise(void) {
    jn_stop_at_end();
    memset(&jn_unwinding, 0, sizeof(jn_unwinding));
    _Unwind_ForcedUnwind(&jn_unwinding, jn_unwind_step, NULL);
    jn_stop_at_end();
}
#endif

static void clinit_stack_push(const char* name) {
    if (name == NULL) return;
    ClinitFrame* f = (ClinitFrame*)malloc(sizeof(ClinitFrame));
    if (f == NULL) return;
    f->name = strdup(name);
    if (f->name == NULL) { free(f); return; }
    f->prev = tls_clinit_stack;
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

static void mark_abandoned_clinits(void* keep) {
    if (tls_clinit_stack == keep) return;
    const char* exc_msg = NULL;
    if (current_exception != NULL) {
        void* msg_obj = JN_FIELD_REF(current_exception, JN_OFF(Throwable_detailMessage));
        if (msg_obj != NULL) {
            exc_msg = __jnative_read_string_bytes(msg_obj, NULL);
        }
    }
    jn_mutex_lock(&clinit_lock);
    while (tls_clinit_stack != NULL && tls_clinit_stack != keep) {
        ClinitFrame* f = tls_clinit_stack;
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

static uint64_t hash_page_number(uint64_t p) {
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

/* A program has tens of thousands of functions and needs this table early: three passes over the digits. */
static int jn_sort_offsets(FunctionIndexSortedEntry* rows, int64_t n) {
    FunctionIndexSortedEntry *other = malloc((size_t)n * sizeof(*other)), *from = rows, *to = other;
    if (other == NULL) return 0;
    for (unsigned shift = 0; shift < 33; shift += 11) {
        uint32_t at[2048] = { 0 }, sum = 0;
        for (int64_t i = 0; i < n; i++) at[(from[i].offset >> shift) & 2047]++;
        for (unsigned d = 0; d < 2048; d++) { uint32_t here = at[d]; at[d] = sum; sum += here; }
        for (int64_t i = 0; i < n; i++) to[at[(from[i].offset >> shift) & 2047]++] = from[i];
        FunctionIndexSortedEntry* swap = from; from = to; to = swap;
    }
    memcpy(rows, other, (size_t)n * sizeof(*rows));
    free(other);
    return 1;
}

static void build_function_index(void) {
    if ((uintptr_t)&jnative_function_index_size == 0) return;
    if ((uintptr_t)&jnative_function_index      == 0) return;
    int64_t n = jnative_function_index_size;
#if defined(__powerpc64__) && _CALL_ELF != 2
    /* This ABI points to a descriptor of each function; its first word is the code. */
    for (int64_t i = 0; i < n; i++) {
        if (jnative_function_index[i].address != NULL) jnative_function_index[i].address = *(void**)jnative_function_index[i].address;
    }
#endif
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
    if (function_index_wide || !jn_sort_offsets(arr, n)) qsort(arr, (size_t)n, sizeof(*arr), compare_function_entries);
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

#ifdef JN_HOTCODE
#include "jnative_runtime/jit/env.c"
#include "jnative_runtime/jit/code.c"
#endif

#if defined(__ARM_EABI__) && !defined(_WIN32)
/* The unwind table of the program: a function per entry (--no-merge-exidx-entries), sorted, and one after the last. */
typedef struct {
    uint32_t start; /* 31 bits, relative to the entry */
    uint32_t unwind;
} JnExidx;
extern const JnExidx __exidx_start[], __exidx_end[];

static uintptr_t jn_exidx_function(const JnExidx* e) {
    return (uintptr_t)e + (uintptr_t)((int32_t)(e->start << 1) >> 1);
}
#endif

static uintptr_t function_start(uintptr_t pc) {
#if defined(_M_IX86)
    (void)pc; /* no function tables there */
    return 0;
#elif defined(_WIN32)
    DWORD64 base = 0;
    PRUNTIME_FUNCTION f = RtlLookupFunctionEntry((DWORD64)pc - 1, &base, NULL);
    return f ? (uintptr_t)(base + f->BeginAddress) : 0;
#elif defined(__ARM_EABI__)
    size_t low = 0, high = (size_t)(__exidx_end - __exidx_start);
    size_t last = high - 1;
    while (low < high) {
        size_t middle = low + (high - low) / 2;
        if (jn_exidx_function(&__exidx_start[middle]) < pc) low = middle + 1;
        else high = middle;
    }
    return low == 0 || low > last ? 0 : jn_exidx_function(&__exidx_start[low - 1]);
#else
    return (uintptr_t)_Unwind_FindEnclosingFunction((void*)pc);
#endif
}

#ifdef JN_HOTCODE
/* Methods that hot reload added: rows after those of the image. */
typedef struct {
    JNativeFunctionEntry entry;
    const char*          method;
    const char*          descriptor;
    int32_t              access;
} JnReloadRow;

static JnReloadRow jn_reload_rows[4096];
static int64_t     jn_reload_row_count;

static void jn_reload_row(uint64_t code, const char* symbol, void* cls, const char* method, const char* descriptor, int32_t access) {
    int64_t n = jn_reload_row_count;
    for (int64_t i = 0; i < n; i++) if (strcmp(jn_reload_rows[i].entry.symbol, symbol) == 0) return;
    if (n == 4096) return;
    jn_reload_rows[n] = (JnReloadRow){{(void*)(uintptr_t)code, symbol, (ReflectionClass*)cls}, method, descriptor, access};
    __atomic_store_n(&jn_reload_row_count, n + 1, __ATOMIC_RELEASE);
}

int __jnative_function_added(int64_t row, const char** method, const char** descriptor, int32_t* access) {
    if (row < jnative_function_index_size) return 0;
    const JnReloadRow* r = &jn_reload_rows[row - jnative_function_index_size];
    *method = r->method;
    *descriptor = r->descriptor;
    *access = r->access;
    return 1;
}
#else
int __jnative_function_added(int64_t row, const char** method, const char** descriptor, int32_t* access) {
    (void)row, (void)method, (void)descriptor, (void)access;
    return 0;
}
#endif

const JNativeFunctionEntry* __jnative_function_entry(int64_t row) {
#ifdef JN_HOTCODE
    if (row >= jnative_function_index_size) return &jn_reload_rows[row - jnative_function_index_size].entry;
#endif
    return &jnative_function_index[row];
}

/* Row of the function that starts here, or -1. */
static int64_t function_row_at(uintptr_t start) {
    const FunctionIndexSortedEntry* e = function_index_lookup(start);
    if (e != NULL && function_pc(e) == start) return (int64_t)e->row;
#ifdef JN_HOTCODE
    uintptr_t method = jn_loop_method(start);
    if (method != 0) return function_row_at(method);
#endif
    return -1;
}

static int64_t function_row_lookup(uintptr_t pc) {
    jn_once(&function_index_once, build_function_index);
#ifdef JN_HOTCODE
    if (jn_is_husk(pc)) return -1;
    if (jn_in_arena(pc)) {
        const JnCodeRange* r = jn_code_range(pc - 1);
        if (r == NULL) return -1;
        if (r->origin == 0) {
            int64_t added = __atomic_load_n(&jn_reload_row_count, __ATOMIC_ACQUIRE);
            while (added > 0 && strcmp(jn_reload_rows[added - 1].entry.symbol, r->name) != 0) added--;
            return added > 0 ? jnative_function_index_size + added - 1 : -1;
        }
        return function_row_at(r->origin);
    }
#endif
    uintptr_t start = function_start(pc);
    if (start != 0) return function_row_at(start);
    const FunctionIndexSortedEntry* e = function_index_lookup(pc);
    return e ? (int64_t)e->row : -1;
}

uint64_t __jnative_image_offset(uintptr_t p) {
    return jnative_static_low != 0 && p >= jnative_static_low && p < jnative_static_high
        ? p - jnative_static_low + 1 : 0;
}

/* Set by jit/application.c: the start of the method in the image whose newer code contains pc,
 * 1 for a helper in that code, 0 for any other address. */
uintptr_t (*__jnative_moved_code)(uintptr_t pc);

static uintptr_t jn_moved_code(uintptr_t pc) {
    uintptr_t (*moved)(uintptr_t) = __atomic_load_n(&__jnative_moved_code, __ATOMIC_ACQUIRE);
    return moved != NULL ? moved(pc) : 0;
}

/* The code of the program: it keeps frame pointers. */
int __jnative_is_generated(uintptr_t pc) {
    return __jnative_image_offset(pc) != 0 || jn_moved_code(pc) != 0;
}

int64_t __jnative_function_row(uintptr_t pc) {
    static uint64_t cache[4096];
    if (jnative_static_low == 0) return function_row_lookup(pc);
    if (pc < jnative_static_low || pc >= jnative_static_high) {
        pc = jn_moved_code(pc);
        if (pc <= 1) return -1;
        pc++; /* The lookup takes return addresses: at its very start it would find the function before. */
    }
    uint64_t offset = pc - jnative_static_low;
    if (offset >> 32) return function_row_lookup(pc);
    uint64_t* slot = &cache[(offset * 0x9E3779B97F4A7C15ull) >> 52];
    uint64_t hit = __atomic_load_n(slot, __ATOMIC_RELAXED);
    if (hit != 0 && hit >> 32 == offset) return (int64_t)(uint32_t)hit - 1;
    int64_t row = function_row_lookup(pc);
    __atomic_store_n(slot, offset << 32 | (uint32_t)(row + 1), __ATOMIC_RELAXED);
    return row;
}

int __jnative_function_at_address(uintptr_t pc,
                                  const char** out_symbol,
                                  ReflectionClass** out_cls) {
    int64_t row = __jnative_function_row(pc);
    if (row < 0) return 0;
    const JNativeFunctionEntry* e = __jnative_function_entry(row);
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
#ifdef JN_HOTCODE
    const JnCodeRange* patched = jn_in_arena(rip) ? jn_code_range(rip) : NULL;
    if (patched != NULL) {
        n = snprintf(line, sizeof(line), "\t#%-2d  %s (replaced code+0x%lx)  [0x%lx]\n", index, patched->name,
            (unsigned long)(rip - patched->start), (unsigned long)rip);
        if (n > (int)sizeof(line) - 1) n = sizeof(line) - 1;
        if (n > 0) (void)!write(2, line, (size_t)n);
        return;
    }
#endif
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
    __jnative_print_frame_win(rip, 0);

#ifdef _M_IX86
    /* Frame pointers instead of function tables. */
    NT_TIB* stack = (NT_TIB*)NtCurrentTeb();
    uintptr_t* frame = (uintptr_t*)(uintptr_t)rbp;
    for (int depth = 1; depth < 128 && (void*)frame >= stack->StackLimit && (void*)(frame + 1) < stack->StackBase; depth++) {
        __jnative_print_frame_win(frame[1], depth);
        if (frame[0] <= (uintptr_t)frame) break;
        frame = (uintptr_t*)frame[0];
    }
#else
    CONTEXT local = *ctx;
    for (int depth = 1; depth < 128; depth++) {
        if (jnative_dbghelp.SymGetModuleBase64 == NULL) break;
        DWORD64 image_base =
            jnative_dbghelp.SymGetModuleBase64(GetCurrentProcess(), rip);
        if (image_base == 0) break;

        PRUNTIME_FUNCTION rf = RtlLookupFunctionEntry(rip,
                                                      &image_base, NULL);
        if (rf == NULL) break;

        PVOID handler_data = NULL;
        ULONG64 establisher_frame = 0;
        RtlVirtualUnwind(UNW_FLAG_NHANDLER,
                         image_base, rip, rf,
                         &local, &handler_data, &establisher_frame, NULL);
        jn_get_context_regs(&local, &rip, &rsp, &rbp);
        if (rip == 0) break;
        __jnative_print_frame_win(rip, depth);
    }
#endif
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

#if defined(JN_HOTCODE) || (defined(__linux__) && (defined(__x86_64__) || defined(__aarch64__)))
/* A null found by a fault instead of a comparison: LLVM's table tells where the code goes on. */
static uint64_t jn_faultmap_search(uint64_t pc, const char* p, const char* end) {
    while (p != NULL && end - p >= 8 && p[0] == 1) {
        uint32_t functions;
        memcpy(&functions, p + 4, 4);
        p += 8;
        for (; functions > 0 && end - p >= 16; functions--) {
            uint64_t start;
            uint32_t faults;
            memcpy(&start, p, 8);
            memcpy(&faults, p + 8, 4);
            p += 16;
            if (pc >= start && pc - start <= UINT32_MAX) {
                for (uint32_t i = 0; i < faults; i++) {
                    uint32_t entry[3];
                    memcpy(entry, p + (size_t)i * 12, 12);
                    if (entry[1] == (uint32_t)(pc - start)) return start + entry[2];
                }
            }
            p += (size_t)faults * 12;
        }
    }
    return 0;
}
#endif

#ifdef JN_JIT
static int  jn_classes_ready;
static void jn_jit_start(void);
#endif
#ifdef JN_HOTCODE
static void jn_reload_start(void);
/* Nulls found by a fault in the code of the JIT, and where the last ones were. Each costs thousands of cycles, see
 * jn_region_nulls. */

#define JN_NULL_PLACES 256
static uint32_t jn_code_nulls, jn_code_null_at[JN_NULL_PLACES];

static void jn_code_null_note(uint64_t pc) {
    uint32_t n = __atomic_fetch_add(&jn_code_nulls, 1, __ATOMIC_RELAXED);
    __atomic_store_n(&jn_code_null_at[n % JN_NULL_PLACES], (uint32_t)pc, __ATOMIC_RELAXED);
}

/* Where code of the JIT goes on after a fault at "pc", or 0. */
static uint64_t jn_code_null_handler(uint64_t pc) {
    for (uint32_t i = __atomic_load_n(&jn_code_faultmap_count, __ATOMIC_ACQUIRE); i > 0; i--) {
        const char* map = (const char*)(uintptr_t)jn_code_faultmaps[i - 1].address;
        uint64_t handler = jn_faultmap_search(pc, map, map + jn_code_faultmaps[i - 1].size);
        if (handler != 0) return handler;
    }
    return 0;
}
#endif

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
        uint64_t pc, sp, fp;
        jn_get_context_regs(ep->ContextRecord, &pc, &sp, &fp);
        n = snprintf(line, sizeof(line),
            "PC : 0x%016llx\nSP : 0x%016llx\nFP : 0x%016llx\n",
            (unsigned long long)pc, (unsigned long long)sp, (unsigned long long)fp);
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

#ifdef JN_HOTCODE
static LONG WINAPI jn_resume_null_check_win(EXCEPTION_POINTERS* e) {
    const EXCEPTION_RECORD* r = e->ExceptionRecord;
    if (r->ExceptionCode != EXCEPTION_ACCESS_VIOLATION || r->NumberParameters < 2 || r->ExceptionInformation[1] >= 4096
        || !jn_in_arena(JN_CONTEXT_PC(e->ContextRecord))) return EXCEPTION_CONTINUE_SEARCH;
    uint64_t handler = jn_code_null_handler(JN_CONTEXT_PC(e->ContextRecord));
    if (handler == 0) return EXCEPTION_CONTINUE_SEARCH;
    jn_code_null_note(JN_CONTEXT_PC(e->ContextRecord));
    JN_CONTEXT_PC(e->ContextRecord) = handler;
    return EXCEPTION_CONTINUE_EXECUTION;
}
#endif

static void __jnative_auto_init_win(void) {
    jnative_build_static_range();
    jnative_apply_ref_fixups();
#ifdef SIGPIPE
    signal(SIGPIPE, SIG_IGN);
#endif
    __jnative_install_fatal_handlers();
#ifdef JN_HOTCODE
    AddVectoredExceptionHandler(1, jn_resume_null_check_win);
#endif
#ifdef JN_JIT
    jn_jit_start();
#endif
#ifdef JN_HOTCODE
    jn_reload_start();
#endif
    __jnative_run_all_initializers();
#ifdef JN_JIT
    __atomic_store_n(&jn_classes_ready, 1, __ATOMIC_RELEASE);
#endif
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

#if defined(__linux__) && (defined(__x86_64__) || defined(__aarch64__))
#include <elf.h>
#include <fcntl.h>

static uintptr_t jn_faultmap_start, jn_faultmap_end;
static uint64_t  jn_fault_recent[256];

static void jn_faultmap_locate(void) {
    int fd = open("/proc/self/exe", O_RDONLY | O_CLOEXEC);
    if (fd < 0) return;
    Elf64_Ehdr eh;
    Elf64_Shdr names, sh;
    if (pread(fd, &eh, sizeof(eh), 0) == (ssize_t)sizeof(eh) && eh.e_shentsize == sizeof(sh)
        && pread(fd, &names, sizeof(names), (off_t)(eh.e_shoff + (uint64_t)eh.e_shstrndx * sizeof(sh))) == (ssize_t)sizeof(names)) {
        static const char WANTED[] = ".llvm_faultmaps";
        for (unsigned i = 0; i < eh.e_shnum; i++) {
            char name[sizeof(WANTED)];
            if (pread(fd, &sh, sizeof(sh), (off_t)(eh.e_shoff + (uint64_t)i * sizeof(sh))) != (ssize_t)sizeof(sh)) break;
            if (pread(fd, name, sizeof(name), (off_t)(names.sh_offset + sh.sh_name)) != (ssize_t)sizeof(name)) continue;
            if (memcmp(name, WANTED, sizeof(WANTED)) != 0) continue;
            __atomic_store_n(&jn_faultmap_end, (uintptr_t)(sh.sh_addr + sh.sh_size), __ATOMIC_RELAXED);
            __atomic_store_n(&jn_faultmap_start, (uintptr_t)sh.sh_addr, __ATOMIC_RELEASE);
            break;
        }
    }
    close(fd);
}

static uint64_t jn_faultmap_find(uint64_t pc) {
#ifdef JN_HOTCODE
    if (jn_in_arena(pc)) return jn_code_null_handler(pc);
#endif
    const char* start = (const char*)__atomic_load_n(&jn_faultmap_start, __ATOMIC_ACQUIRE);
    return jn_faultmap_search(pc, start, (const char*)__atomic_load_n(&jn_faultmap_end, __ATOMIC_RELAXED));
}

static int jn_resume_null_check(siginfo_t* info, void* ucontext) {
    if (info == NULL || ucontext == NULL || info->si_code <= 0 || (uintptr_t)info->si_addr >= 4096) return 0;
    ucontext_t* uc = (ucontext_t*)ucontext;
#if defined(__x86_64__)
    uint64_t pc = (uint64_t)uc->uc_mcontext.gregs[REG_RIP];
#else
    uint64_t pc = (uint64_t)uc->uc_mcontext.pc;
#endif
#ifdef JN_HOTCODE
    if (jn_in_arena(pc)) jn_code_null_note(pc);
#endif
    uint64_t* recent = &jn_fault_recent[(pc ^ (pc >> 8)) & 255];
    uint64_t hit = __atomic_load_n(recent, __ATOMIC_RELAXED);
    uint64_t handler = (hit >> 32) == pc ? (uint32_t)hit : 0;
    if (handler == 0) {
        int saved = errno;
        if (__atomic_load_n(&jn_faultmap_start, __ATOMIC_ACQUIRE) == 0) jn_faultmap_locate();
        errno = saved;
        handler = jn_faultmap_find(pc);
        if (handler == 0) return 0;
        if (pc <= UINT32_MAX && handler <= UINT32_MAX) __atomic_store_n(recent, pc << 32 | handler, __ATOMIC_RELAXED);
    }
#if defined(__x86_64__)
    uc->uc_mcontext.gregs[REG_RIP] = (greg_t)handler;
#else
    uc->uc_mcontext.pc = handler;
#endif
    return 1;
}
#else
static int jn_resume_null_check(siginfo_t* info, void* ucontext) {
    (void)info;
    (void)ucontext;
    return 0;
}
#endif

static void __jnative_fatal_signal_handler(int sig, siginfo_t* info, void* ucontext) {
    if (sig == SIGSEGV && jn_resume_null_check(info, ucontext)) return;
    if (jn_fatal_self) {
        const char* msg = "\n[jnative] fatal: crashed while reporting a crash\n";
        (void)!write(2, msg, strlen(msg));
        jn_fatal_hex("nested address: ", info ? (uintptr_t)info->si_addr : 0);
        uint64_t pc = 0, sp = 0, fp = 0;
        jn_get_context_regs(ucontext, &pc, &sp, &fp);
        if (pc) jn_fatal_hex("nested PC     : ", (uintptr_t)pc);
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
    uint64_t pc = 0, sp = 0, fp = 0;
    jn_get_context_regs(ucontext, &pc, &sp, &fp);
    if (pc) {
        n = snprintf(line, sizeof(line), "PC      : 0x%016llx\nSP      : 0x%016llx\nFP      : 0x%016llx\n",
            (unsigned long long)pc, (unsigned long long)sp, (unsigned long long)fp);
        if (n > 0) (void)!write(2, line, (size_t)n);
    }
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

#ifdef __LLVM_INSTR_PROFILE_GENERATE
#include "jnative_runtime/receivers.c"
#endif

#if !defined(JN_JIT) && defined(__linux__)
/* The JIT of the other targets, if the program has it. */
extern void** jn_app_targets __attribute__((weak));
static void jn_jit_start(void) {
    const char* mode = getenv("JN_JIT");
    if (mode != NULL && mode[0] != '\0' && strcasecmp(mode, "off") != 0 && &jn_app_targets == NULL)
        fprintf(stderr, "[jnative] JN_JIT has no effect: this program was built without the JIT\n");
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
#if defined(__linux__)
    jn_jit_start();
#endif
#ifdef JN_HOTCODE
    jn_reload_start();
#endif
    __jnative_run_all_initializers();
#ifdef JN_JIT
    __atomic_store_n(&jn_classes_ready, 1, __ATOMIC_RELEASE);
#endif
}

#endif /* _WIN32 */

#ifdef JN_JIT
#include "jnative_runtime/jit/profile.c"
#include "jnative_runtime/jit/jit.c"
#endif
#ifdef JN_HOTCODE
#include "jnative_runtime/jit/reload.c"
#endif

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
    void* exc = __jnative_native_new(size, vt);
    if (exc != NULL && message != NULL)
        __jnative_rc_store_fresh((char*)exc + JN_OFF(Throwable_detailMessage),
                                 __jnative_make_string_obj(message, (int32_t)strlen(message)), exc);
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

static void* __jnative_make_arithmetic_exception(void) {
    return __jnative_make_exception_object("vtable_java_lang_ArithmeticException", "/ by zero");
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

uint64_t jn_type_pairs[(size_t)1 << JN_PAIR_BITS] __attribute__((aligned(64)));

JN_SLOW __attribute__((noinline)) int jn_instanceof_slow(void* first_word, void** type_info) {
    if (type_info == NULL) return 0;
    uint64_t key = jn_type_key(type_info, jn_encode(first_word));
    void** ti = type_info;
    while (*ti) { if (*ti == first_word) return jn_type_keep(key, 1); ti++; }
    if (!__jnative_is_class_mirror(first_word)) return jn_type_keep(key, 0);
    jn_once(&jnative_universal_vtables_once, jnative_init_universal_vtables);
    for (int i = 0; i < 3; i++) {
        void* v = jnative_universal_vtables[i];
        if (v == NULL) continue;
        ti = type_info;
        while (*ti) { if (*ti == v) return jn_type_keep(key, 1); ti++; }
    }
    return jn_type_keep(key, 0);
}

_Bool __jnative_instanceof(void* obj, void** type_info) {
    if (obj == NULL) return 0;
    uint64_t other = jn_type_look(jn_type_key(type_info, *(jn_ref_t*)obj));
    if (__builtin_expect(other > 1, 0)) return jn_instanceof_slow(jn_obj_class(obj), type_info);
    return (_Bool)(other ^ 1);
}

/* ========================================================================
 *  The class of an object
 * ====================================================================== */

JN_SLOW __attribute__((noinline)) void* jn_class_of_slow(void* first) {
    if (first == NULL) return NULL;
    JnRcInfo* info = jn_rc_info(first);
    if (__jnative_is_class_mirror(first)) return first;
    void* mirror = __jnative_class_of_vtable(first);
    if (mirror != NULL && info != &jn_rc_plain) __atomic_store_n(&info->mirror, mirror, __ATOMIC_RELEASE);
    return mirror;
}

void* __jnative_class_of(void* obj) {
    void* first = jn_obj_class(obj);
    if (__builtin_expect(!jnative_maybe_mirror(first), 1)) {
        JnRcInfo* info = (JnRcInfo*)__atomic_load_n(&((JNativeVTable*)first)->rc_cache, __ATOMIC_ACQUIRE);
        void* mirror = info == NULL ? NULL : __atomic_load_n(&info->mirror, __ATOMIC_ACQUIRE);
        if (__builtin_expect(mirror != NULL, 1)) return mirror;
    } else if (first != NULL && jn_obj_class(first) == __atomic_load_n(&jn_rc_class_vt, __ATOMIC_ACQUIRE)) {
        return first;
    }
    return jn_class_of_slow(first);
}

/* ========================================================================
 *  Throw helpers
 * ====================================================================== */

__attribute__((noreturn))
void __jnative_throw_exception_ctx(void* exc, const char* caller) {
    if (exc == NULL && !jnative_last_missing_vtable[0]) __jnative_throw_null_pointer_exception_ctx(caller, NULL);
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
    jn_raise();
    __jnative_log_unhandled_exception(exc, NULL, caller, NULL);
}

__attribute__((noreturn))
void __jnative_throw_null_pointer_exception_ctx(const char* caller,
                                                const char* var_desc) {
    void* npe = __jnative_make_null_pointer_exception(caller, var_desc);
    current_exception = npe;
    jn_raise();
    __jnative_log_unhandled_exception(npe, "java.lang.NullPointerException",
                                      caller, var_desc);
}

__attribute__((noreturn))
void __jnative_throw_array_index_out_of_bounds_ctx(const char* caller) {
    void* exc = __jnative_make_array_index_out_of_bounds_exception(caller);
    current_exception = exc;
    jn_raise();
    __jnative_log_unhandled_exception(exc,
        "java.lang.ArrayIndexOutOfBoundsException", caller, NULL);
}

__attribute__((noreturn))
void __jnative_throw_class_cast_exception_ctx(const char* caller) {
    void* exc = __jnative_make_class_cast_exception(caller);
    current_exception = exc;
    jn_raise();
    __jnative_log_unhandled_exception(exc,
        "java.lang.ClassCastException", caller, NULL);
}

__attribute__((noreturn))
void __jnative_throw_arithmetic_exception_ctx(const char* caller) {
    void* exc = __jnative_make_arithmetic_exception();
    current_exception = exc;
    jn_raise();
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
    jn_raise();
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
    jn_raise();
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
    jn_raise();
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
    uint64_t h = (uintptr_t)p;
    h ^= h >> 33; h *= 0xff51afd7ed558ccdULL;
    h ^= h >> 33; h *= 0xc4ceb9fe1a85ec53ULL;
    h ^= h >> 33;
    return h;
}

static void jnative_build_mirror_set(void) {
    uintptr_t lo = UINTPTR_MAX, hi = 0;
    ReflectionClass** pp = reflect_all_classes;
    while (*pp != NULL) {
        const void* ptr = (const void*)*pp;
        if ((uintptr_t)ptr < lo) lo = (uintptr_t)ptr;
        if ((uintptr_t)ptr > hi) hi = (uintptr_t)ptr;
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
    if (hi == 0) return;
    // A reader that sees the span must see the start too.
    __atomic_store_n(&jnative_mirror_range.lo, lo, __ATOMIC_RELAXED);
    __atomic_store_n(&jnative_mirror_range.span, hi - lo, __ATOMIC_RELEASE);
}

static int jnative_mirror_lookup(const void* ptr);

int __jnative_is_class_mirror(const void* ptr) {
    if (__builtin_expect(!jnative_maybe_mirror(ptr), 1)) return 0;
    return jnative_mirror_lookup(ptr);
}

JN_SLOW __attribute__((noinline)) int jnative_mirror_lookup(const void* ptr) {
    if (ptr == NULL) return 0;
    // The generated mirror registry is immutable. Cache both outcomes
    // without dereferencing arbitrary pointers supplied by native callers.
    static __thread const void* keys[1024];
    static __thread uint8_t values[1024];
    size_t i = (((uintptr_t)ptr >> 4) ^ ((uintptr_t)ptr >> 14)) & 1023;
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

static inline __attribute__((always_inline)) size_t jn_array_bytes(int32_t length, int32_t elem_size) {
    return (JN_ARR_PREFIXED ? (size_t)JAVA_ARR_PREFIX : 0) + JAVA_ARR_HDR + (size_t)(uint32_t)length * (uint32_t)elem_size;
}

static inline __attribute__((always_inline)) void* jn_array_init(void* base, void* mirror, int32_t length, int32_t elem_size, uint32_t header) {
    void* array = (char*)base + (JN_ARR_PREFIXED ? (size_t)JAVA_ARR_PREFIX : 0);
    jn_obj_set_class(array, mirror);
    *jn_obj_rc_word(array) = header;
    *(int32_t*)((char*)array + JAVA_ARR_LENGTH_OFFSET) = length;
    *(int32_t*)((char*)array + JAVA_ARR_ELEM_SIZE_OFFSET) =
        elem_size | JAVA_ARR_FLAG_MANAGED | (JN_ARR_PREFIXED ? JAVA_ARR_FLAG_PREFIXED : 0);
    return array;
}

JN_SLOW JN_REF_SLOW static void* jn_new_array_slow(void* mirror, int32_t length, int32_t elem_size, uint32_t header) {
    size_t bytes = jn_array_bytes(length, elem_size);
    if (__builtin_expect(bytes <= JN_OBJ_MAX, 1)) {
        unsigned c = jn_obj_class_of(bytes);
        void* cell = jn_cell_more(c);
        if (__builtin_expect(cell != NULL, 1))
            return jn_array_init(jn_cell_zero(cell, jn_obj_class_size(c)), mirror, length, elem_size, header);
    }
    void* base = length < 0 ? NULL : jn_obj_alloc_slow(bytes);
    if (base == NULL) return NULL;
    void* array = jn_array_init(base, mirror, length, elem_size, header);
    jn_born(array, header);
    return array;
}

JN_SHORT void* jn_new_array_any(void* mirror, int32_t length, int32_t elem_size, uint32_t header) {
    size_t bytes = jn_array_bytes(length, elem_size);
    // A negative length is out of range as well.
    if (__builtin_expect(bytes <= JN_OBJ_MAX, 1)) {
        unsigned c = jn_obj_class_of(bytes);
        void* base = jn_cell_take(c, 1);
        if (__builtin_expect(base != NULL, 1)) {
            jn_cell_zero(base, jn_obj_class_size(c));
            return jn_array_init(base, mirror, length, elem_size, header);
        }
    }
    return jn_new_array_slow(mirror, length, elem_size, header);
}

#if JN_BY_HAND
_Static_assert(!JN_ARR_PREFIXED && JAVA_ARR_HDR == 16 && JAVA_ARR_LENGTH_OFFSET == 8 && JAVA_ARR_ELEM_SIZE_OFFSET == 12
    && sizeof(JnCursor) == 40, "jn_new_array writes the header and finds the cursor");
/* Up to 256 bytes. The registers that the caller wants back wait in xmm1 and xmm2. */
JN_HAND void* jn_new_array(void* mirror, int32_t length, int32_t elem_size, uint32_t header) {
    __asm__ volatile("movl %%esi, %%eax\n\tmovl %%edx, %%r11d\n\timulq %%rax, %%r11\n\t"
        "addq $31, %%r11\n\tandq $-16, %%r11\n\tcmpq $256, %%r11\n\tja 1f\n\t"
        "leaq (%%r11,%%r11,4), %%rax\n\tshrq $1, %%rax\n\tmovq %%rcx, %%xmm2\n\t"
        "movq %%fs:jn_cursor@tpoff%c[word](%%rax), %%rcx\n\ttestq %%rcx, %%rcx\n\tje 2f\n\t"
        "movq %%rdx, %%xmm1\n\tleaq -1(%%rcx), %%rdx\n\tandq %%rcx, %%rdx\n\t"
        "movq %%rdx, %%fs:jn_cursor@tpoff%c[word](%%rax)\n\t"
        "rep bsfq %%rcx, %%rcx\n\tshlq $4, %%rcx\n\taddq %%fs:jn_cursor@tpoff%c[base](%%rax), %%rcx\n\t"
        "xorps %%xmm0, %%xmm0\n\tleaq (%%rcx,%%r11), %%rdx\n\t"
        "cmpl $32, %%r11d\n\tjbe 3f\n\tcmpl $64, %%r11d\n\tjbe 4f\n\tcmpl $128, %%r11d\n\tjbe 5f\n\t"
        "movaps %%xmm0, 64(%%rcx)\n\tmovaps %%xmm0, 80(%%rcx)\n\tmovaps %%xmm0, 96(%%rcx)\n\tmovaps %%xmm0, 112(%%rcx)\n\t"
        "movaps %%xmm0, -128(%%rdx)\n\tmovaps %%xmm0, -112(%%rdx)\n\tmovaps %%xmm0, -96(%%rdx)\n\tmovaps %%xmm0, -80(%%rdx)\n"
        "5:\tmovaps %%xmm0, 32(%%rcx)\n\tmovaps %%xmm0, 48(%%rcx)\n\tmovaps %%xmm0, -64(%%rdx)\n\tmovaps %%xmm0, -48(%%rdx)\n"
        "4:\tmovaps %%xmm0, 16(%%rcx)\n\tmovaps %%xmm0, -32(%%rdx)\n"
        "3:\tmovaps %%xmm0, -16(%%rdx)\n\tmovq %%rcx, %%rax\n\tmovq %%xmm1, %%rdx\n\tmovq %%xmm2, %%rcx\n\t"
        "movq %%rdi, %%r11\n\tshrq $" JN_TEXT(JN_REF_SHIFT) ", %%r11\n\tmovl %%r11d, (%%rax)\n\tmovl %%ecx, 4(%%rax)\n\t"
        "movl %%edx, %%r11d\n\torl %[flags], %%r11d\n\tmovl %%esi, 8(%%rax)\n\tmovl %%r11d, 12(%%rax)\n\tretq\n"
        "2:\tmovq %%xmm2, %%rcx\n1:\tjmp %P[any]"
        :: [word] "i"((int)offsetof(JnCursor, word) - 40), [base] "i"((int)offsetof(JnCursor, base) - 40), [flags] "i"(JAVA_ARR_FLAG_MANAGED),
           [any] "i"(jn_new_array_any) : "memory");
}
#else
JN_SHORT void* jn_new_array(void* mirror, int32_t length, int32_t elem_size, uint32_t header) {
    return jn_new_array_any(mirror, length, elem_size, header);
}
#endif

JN_SLOW __attribute__((cold,noinline,noreturn)) void jn_new_array_failed(int32_t length) {
    if (length < 0) {
        __jnative_throw_exception(__jnative_make_exception_object(
            "vtable_java_lang_NegativeArraySizeException", "negative array size"));
    }
    __jnative_throw_out_of_memory_error_ctx("ARC array");
    abort();
}

void* __jnative_rc_new_array(void* mirror, int32_t length, int32_t elem_size, void** hold, int32_t cyclic) {
    void* array = jn_new_array(mirror, length, elem_size, JN_BORN(cyclic));
    if (__builtin_expect(array == NULL, 0)) jn_new_array_failed(length);
    if (hold != NULL) *hold = array;
    return array;
}

// For C code, like __jnative_native_new. NULL if the length is negative or there is no memory.
void* __jnative_native_array(void* mirror, int32_t length, int32_t elem_size) {
    // Without a class nobody can look for what is in it.
    if (mirror == NULL) return jnative_array_alloc_raw(NULL, length, elem_size, 0);
    return jn_new_array(mirror, length, elem_size, JN_BORN(jn_rc_info(mirror)->flags & JN_RC_ARB));
}

/* The lanes of a vector: numbers only. */
void* __jnative_vector_array(void* mirror, int32_t length, int32_t elem_size) {
    return jn_new_array(mirror, length, elem_size, JN_BORN(0));
}

/* A new vector of the same class. */
void* __jnative_vector_like(void* vector, void* lanes) {
    JNativeVTable* vtable = (JNativeVTable*)jn_obj_class(vector);
    JnRcInfo* info = jn_rc_info(vtable);
    _Static_assert(OBJECT_HEADER_SIZE <= 12, "the header and one reference");
    void* made = info->flags & JN_RC_ARB ? jn_make_cyclic_16(vtable) : jn_make_16(vtable);
    __jnative_rc_store_fresh((char*)made + VECTOR_PAYLOAD_OFFSET, lanes, made);
    return made;
}

JN_SLOW __attribute__((noinline)) static void* jn_lanes_slow(void* vtable, void* mirror, int32_t length, int32_t elem_size) {
    size_t bytes = jn_array_bytes(length, elem_size), size = OBJECT_HEADER_SIZE + sizeof(jn_ref_t);
    uint32_t header = JN_BORN(jn_rc_info(vtable)->flags & JN_RC_ARB);
    void *lanes = jn_cell_take(jn_obj_class_of(bytes), 1), *made = NULL;
    if (__builtin_expect(lanes != NULL, 1)) lanes = jn_array_init(lanes, mirror, length, elem_size, JN_BORN(0));
    else lanes = jn_new_array_any(mirror, length, elem_size, JN_BORN(0));
    if (jn_light(size, (JNativeVTable*)vtable)) made = jn_cell_take(jn_obj_class_of(size), 1);
    if (__builtin_expect(made != NULL, 1)) jn_make_in(made, jn_obj_class_of(size), vtable, header);
    else made = jn_make_slow(vtable, size, header);
    __jnative_rc_store_fresh((char*)made + VECTOR_PAYLOAD_OFFSET, lanes, made);
    return made;
}

/* A vector of 32 bytes whose lanes the caller writes at once, so nothing is cleared here. */
void* __jnative_lanes_new(void* vtable, void* mirror, int32_t length, int32_t elem_size) {
    const unsigned outer = jn_obj_class_of(OBJECT_HEADER_SIZE + sizeof(jn_ref_t)), inner = jn_obj_class_of(jn_array_bytes(32, 1));
    JnRcInfo* info = (JnRcInfo*)__atomic_load_n(&((JNativeVTable*)vtable)->rc_cache, __ATOMIC_ACQUIRE);
    uint32_t flags = info != NULL ? __atomic_load_n(&info->flags, __ATOMIC_RELAXED) : 0;
    if (__builtin_expect(!(flags & JN_RC_LIGHT) || jn_cursor[outer].word == 0 || jn_cursor[inner].word == 0, 0))
        return jn_lanes_slow(vtable, mirror, length, elem_size);
    uint32_t header = JN_BORN(flags & JN_RC_ARB);
    void* lanes = jn_array_init(jn_cell_take(inner, 1), mirror, length, elem_size, JN_BORN(0));
    void* made = jn_make_in(jn_cell_take(outer, 1), outer, vtable, header);
    void* slot = (char*)made + VECTOR_PAYLOAD_OFFSET;
    if (__builtin_expect(jn_stores_plain(header), 1)) jn_ref_put_rel(slot, lanes);
    else jn_store_fresh_shared(slot, lanes, made);
    return made;
}

static void jn_init_frame_array(void* array, void* mirror, int32_t length, int32_t size) {
    memset(array, 0, JAVA_ARR_HDR + (size_t)length * size);
    jn_obj_set_class(array, mirror);
    *(int32_t*)((char*)array + JAVA_ARR_LENGTH_OFFSET) = length;
    *(int32_t*)((char*)array + JAVA_ARR_ELEM_SIZE_OFFSET) = size;
    jn_rc_array_add(array, JN_RC_STACK);
}

static void* jn_frame_large_array(void* mirror, int32_t length, int32_t size) {
    // The prefix marks an array that the frame has to free.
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
            if (hold != NULL) *hold = list->buffer;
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
        __jnative_rc_store_fresh(jn_arr_slots(array) + i, __jnative_make_string_obj(argv[i], len), array);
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
            __jnative_rc_store_fresh(jn_arr_slots(array) + i, sub, array);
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
    void* s = __jnative_native_new(ssize, &vtable_java_lang_String);
    if (s == NULL)
        __jnative_throw_out_of_memory_error_ctx("__jnative_make_string_obj");
    __jnative_rc_store_fresh((char*)s + JN_OFF(String_value), value, s);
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
            return jn_make_string(NULL, 0, units, nunits);
        }
    }
    return jn_make_string(bytes, len, NULL, 0);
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
    void* value = __jnative_native_array(ba_cls, blen + 1, JNATIVE_ELEM_SIZE_BYTE);
    if (value == NULL) {
        free(units);
        __jnative_throw_out_of_memory_error_ctx("jn_make_string");
    }
    *(int32_t*)((char*)value + JAVA_ARR_LENGTH_OFFSET) = blen;
    uint8_t* payload = (uint8_t*)value + JAVA_ARR_HDR;
    if (units == NULL) {
        if (len > 0) memcpy(payload, bytes, (size_t)len);
    } else if (coder == 0) {
        for (int32_t j = 0; j < nunits; j++) payload[j] = (uint8_t)units[j];
    } else {
        memcpy(payload, units, (size_t)nunits * 2);
    }
    free(units);
    payload[blen] = 0;

    return __jnative_make_string_from_value(value, coder);
}

#define JN_UTF8_RING 8

typedef struct { char* buf[JN_UTF8_RING]; size_t cap[JN_UTF8_RING]; int next; } JnUtf8Ring;

static jn_tls_key_t jn_utf8_ring_key;
static jn_once_t jn_utf8_ring_once = JN_ONCE_INIT;

static void JN_TLS_DESTRUCTOR jn_utf8_ring_destroy(void* p) {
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
    const uint16_t* units = (const uint16_t*)src;
    for (int32_t i = 0; i < n; i++) {
        uint32_t c = units[i];
        if (c >= 0xD800 && c <= 0xDBFF && i + 1 < n) {
            uint32_t d = units[i + 1];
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

static void JN_TLS_DESTRUCTOR tls_cstr_destroy(void* p) {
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

static const uint8_t* jn_string_payload(void* s, int32_t* blen, uint8_t* coder) {
    if (s == NULL) {
        *blen = 4;
        *coder = 0;
        return (const uint8_t*)"null";
    }
    void* value = JN_FIELD_REF(s, JN_OFF(String_value));
    *blen = value != NULL ? *(int32_t*)((char*)value + JAVA_ARR_LENGTH_OFFSET) : 0;
    *coder = *blen > 0 ? *(uint8_t*)((char*)s + JN_OFF(String_coder)) : 0;
    return (const uint8_t*)value + JAVA_ARR_HDR;
}

void* __jnative_concat_strings(int count, ...) {
    va_list args;
    int64_t total = 0;
    int32_t blen;
    uint8_t coder, wide = 0;
    va_start(args, count);
    for (int i = 0; i < count; i++) {
        jn_string_payload(va_arg(args, void*), &blen, &coder);
        total += blen >> coder;
        wide |= coder;
    }
    va_end(args);
    total <<= wide;
    void* value = total < INT32_MAX
        ? __jnative_native_array(jnative_get_byte_array_class(), (int32_t)total + 1, JNATIVE_ELEM_SIZE_BYTE) : NULL;
    if (value == NULL) __jnative_throw_out_of_memory_error_ctx("__jnative_concat_strings");
    *(int32_t*)((char*)value + JAVA_ARR_LENGTH_OFFSET) = (int32_t)total;
    uint8_t* out = (uint8_t*)value + JAVA_ARR_HDR;
    va_start(args, count);
    for (int i = 0; i < count; i++) {
        const uint8_t* src = jn_string_payload(va_arg(args, void*), &blen, &coder);
        if (coder == wide) {
            if (blen > 0) memcpy(out, src, (size_t)blen);
            out += blen;
        } else {
            for (int32_t j = 0; j < blen; j++, out += 2) *(uint16_t*)out = src[j];
        }
    }
    va_end(args);
    *out = 0;
    return __jnative_make_string_from_value(value, wide);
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
void* __jnative_value_to_string_boolean(int32_t v) {
    return v ? __jnative_make_string_obj("true", 4)
             : __jnative_make_string_obj("false", 5);
}
void* __jnative_value_to_string_char(int32_t v) {
    uint16_t* unit = (uint16_t*)malloc(sizeof(uint16_t));
    if (unit == NULL) __jnative_throw_out_of_memory_error_ctx("__jnative_value_to_string_char");
    *unit = (uint16_t)v;
    return jn_make_string(NULL, 0, unit, 1);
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
        int x = ac ? ((const uint16_t*)ap)[i] : ap[i];
        int y = bc ? ((const uint16_t*)bp)[i] : bp[i];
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
    __jnative_rc_store_fresh((char*)bais + JN_OFF(ByteArrayInputStream_buf), bytes, bais);
    *(int32_t*)((char*)bais + JN_OFF(ByteArrayInputStream_count)) = len;
    return bais;
}

/* ========================================================================
 *  Parallel <clinit> scheduling
 * ====================================================================== */

typedef struct {
    void**  fns;
    int32_t count;
    int32_t next;
} JnParallel;

/* One function that nobody has taken yet; 0 when there is none left. */
static int jn_parallel_step(JnParallel* work) {
    int32_t i = __atomic_fetch_add(&work->next, 1, __ATOMIC_ACQ_REL);
    if (i >= work->count) return 0;
    ((void (*)(void))work->fns[i])();
    return 1;
}

static void* jn_parallel_worker(void* arg) {
    __jnative_rc_thread_attach();
    while (jn_parallel_step((JnParallel*)arg)) { }
    __jnative_rc_thread_exit();
    return NULL;
}

/* Most levels are done before a thread has even started, so helpers only come when this one takes longer than that. */
#define JN_PARALLEL_AFTER_NS 1000000
#define JN_PARALLEL_MOST 64

void __jnative_run_parallel(void** fns, int32_t count) {
    if (fns == NULL || count <= 0) return;
    JnParallel work = { fns, count, 0 };
    jn_thread_t helpers[JN_PARALLEL_MOST];
    int32_t n = 0;
    int64_t begin = jn_clock_monotonic_ns();
    while (jn_parallel_step(&work)) {
        if (n > 0 || jn_clock_monotonic_ns() - begin < JN_PARALLEL_AFTER_NS) continue;
        int32_t most = (int32_t)jn_cpu_count() - 1, left = count - __atomic_load_n(&work.next, __ATOMIC_RELAXED);
        if (most > left) most = left;
        if (most > JN_PARALLEL_MOST) most = JN_PARALLEL_MOST;
        while (n < most && jn_thread_create(&helpers[n], NULL, jn_parallel_worker, &work) == 0) n++;
        if (n == 0) begin = INT64_MAX;
    }
    for (int32_t i = 0; i < n; i++) jn_thread_join(helpers[i], NULL);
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
    uint64_t h = (uintptr_t)p;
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
    JN_EACH_BLOCK(b) {
        size_t sz = jn_obj_class_size(jn_block_info[b].cls - 1u);
        for (unsigned i = 0; i < JN_WORDS; i++) {
            uint64_t known = __atomic_load_n(&jn_blocks[b].young[i], __ATOMIC_RELAXED) | __atomic_load_n(&jn_newborn_of(b)[i], __ATOMIC_RELAXED);
            uint64_t empty = __atomic_load_n(&jn_blocks[b].free[i], __ATOMIC_RELAXED);
            if (jn_block_info[b].open) empty |= __atomic_load_n(&jn_blocks[b].taken[i], __ATOMIC_RELAXED) & ~known;
            uint64_t used = jn_cell_masks[jn_block_info[b].cls - 1u][i] & ~empty;
            while (used) {
                uintptr_t cell = (uintptr_t)jn_block_cell(b, i, &used);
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
    }
    uintptr_t bump = __atomic_load_n(&jn_heap_bump, __ATOMIC_ACQUIRE);
    for (uintptr_t chunk = jn_obj_lo; chunk + JN_HEAP_CHUNK <= bump; chunk += JN_HEAP_CHUNK) {
        uint8_t cls = __atomic_load_n(&jn_chunk_cls[(chunk - jn_obj_lo) / JN_HEAP_CHUNK], __ATOMIC_ACQUIRE);
        if (cls == 0 || cls >= JN_CHUNK_BLOCKS) continue;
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
    fprintf(stderr, "RCSTATS   cells: fresh=%lluMB reused=%lluMB | freed_by_mutator=%lluMB freed_by_collector=%lluMB | published=%lluMB taken=%lluMB\n",
            (unsigned long long)(__atomic_load_n(&jn_stat_cells_fresh, __ATOMIC_RELAXED) >> 20),
            (unsigned long long)(__atomic_load_n(&jn_stat_cells_reused, __ATOMIC_RELAXED) >> 20),
            (unsigned long long)(__atomic_load_n(&jn_stat_frees_mutator, __ATOMIC_RELAXED) >> 20),
            (unsigned long long)(__atomic_load_n(&jn_stat_frees_collector, __ATOMIC_RELAXED) >> 20),
            (unsigned long long)(__atomic_load_n(&jn_stat_cells_published, __ATOMIC_RELAXED) >> 20),
            (unsigned long long)(__atomic_load_n(&jn_stat_cells_taken, __ATOMIC_RELAXED) >> 20));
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
        fprintf(stderr, "RCLIFE t=%llu site=%zu born=%llu freed=%llu live=%llu peak=%llu inc=%llu dec=%llu arb=%llu p50_ns_le=%llu p90_ns_le=%llu p99_ns_le=%llu pc=%p,%p,%p,%p,%p,%p p95_ns_le=%llu edge_add=%llu edge_remove=%llu foreign_inc=%llu cyclic_freed=%llu\n",
                (unsigned long long)elapsed, i + 1, born, (unsigned long long)done,
                JN_LIFE_READ(live), JN_LIFE_READ(peak), inc, dec, arb,
                jn_life_percentile(bins, done, 50), jn_life_percentile(bins, done, 90),
                jn_life_percentile(bins, done, 99), (void*)pc[0], (void*)pc[1], (void*)pc[2],
                (void*)pc[3], (void*)pc[4], (void*)pc[5], jn_life_percentile(bins, done, 95), adds, removes,
                JN_LIFE_READ(foreign), JN_LIFE_READ(cyclic));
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
        if (jn_classes) {
            for (size_t i = 0; i < JN_CLASS_CAP; i++) {
                JnClassStats* c = &jn_classes[i];
                const char* name = __atomic_load_n(&c->name, __ATOMIC_ACQUIRE);
                if (!name) continue;
                unsigned long long born = JN_READ_STAT(c->count[JN_BIRTH]);
                unsigned long long edges = JN_READ_STAT(c->count[JN_EDGE]), freed = JN_READ_STAT(c->count[JN_DESTROY]);
                if (c->reported == born + edges + freed) continue;
                c->reported = born + edges + freed;
                fprintf(stderr, "RCCLASS id=%zu born=%llu edges=%llu destroyed=%llu class=%s\n",
                        i, born, edges, freed, name);
            }
            fprintf(stderr, "RCCLASS_END t=%llu dropped=%llu\n", (unsigned long long)elapsed, JN_READ_STAT(jn_class_dropped));
        }
        fprintf(stderr, "RCSTATS deferred_edges=%llu deferred_drops=%llu cancelled_edges=%llu"
                " deferred_retries=%llu deferred_completed=%llu deferred_pending=%llu\n",
                JN_READ_STAT(jn_stat_defer_edges), JN_READ_STAT(jn_stat_defer_drops),
                JN_READ_STAT(jn_stat_defer_cancelled), JN_READ_STAT(jn_stat_defer_retries),
                JN_READ_STAT(jn_stat_defer_completed), JN_READ_STAT(jn_defer_count));
        if (JN_LAZY_CYCLES)
            fprintf(stderr, "RCSTATS cycle_rounds=%llu cycle_full=%llu cycle_visited=%llu cycle_freed=%llu cycle_pending=%llu\n",
                    JN_READ_STAT(jn_stat_cc_rounds), JN_READ_STAT(jn_stat_cc_full), JN_READ_STAT(jn_stat_cc_visited),
                    JN_READ_STAT(jn_stat_cc_freed), JN_READ_STAT(jn_cc_pending));
        fprintf(stderr, "RCSTATS young_rounds=%llu young_freed=%llu young_seen=%llu young_moved=%llu young_old=%llu"
                " young_roots=%llu log_notes=%llu log_helped=%llu known_us=%llu snapped_us=%llu marking_us=%llu young_pending=%llu\n",
                JN_READ_STAT(jn_stat_young_rounds), JN_READ_STAT(jn_stat_young_freed), JN_READ_STAT(jn_stat_young_seen),
                JN_READ_STAT(jn_stat_young_moved), JN_READ_STAT(jn_stat_young_old), JN_READ_STAT(jn_stat_young_roots),
                JN_READ_STAT(jn_stat_log_notes), JN_READ_STAT(jn_stat_log_helped), JN_READ_STAT(jn_stat_marking_ns[0]) / 1000,
                JN_READ_STAT(jn_stat_marking_ns[1]) / 1000, JN_READ_STAT(jn_stat_marking_ns[2]) / 1000,
                JN_READ_STAT(jn_young_pending));
        fprintf(stderr, "RCSTATS young_fresh=%llu round_kb=%zu young_limit=%u blocks=%llu blocks_unused=%llu\n",
                JN_READ_STAT(jn_young_fresh), jn_round_bytes >> 10, jn_young_limit, JN_READ_STAT(jn_block_total), JN_READ_STAT(jn_block_pool_n));
        fprintf(stderr, "RCSTATS layout_queries=%llu layout_misses=%llu trylocks=%llu failed=%llu reattach_retries=%llu"
                " components=%llu component_nodes=%llu source_targets=%llu\n",
                JN_READ_STAT(jn_stat_layout_queries), JN_READ_STAT(jn_stat_layout_misses),
                JN_READ_STAT(jn_stat_arb_trylocks), JN_READ_STAT(jn_stat_arb_failed),
                JN_READ_STAT(jn_stat_arb_retries), JN_READ_STAT(jn_stat_arb_components),
                JN_READ_STAT(jn_stat_arb_component_nodes), JN_READ_STAT(jn_stat_arb_source_targets));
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
    if (getenv("JN_RC_CLASSES")) {
        jn_class_table = calloc(JN_CLASS_CAP, sizeof(*jn_class_table));
        if (!jn_class_table) fprintf(stderr, "jnative: cannot allocate class counters\n");
    }
    jn_stats_set = 1;
    jn_diag = 1;
    jn_thread_t th;
    if (jn_thread_create(&th, NULL, jn_stats_thread, (void*)(uintptr_t)seconds) != 0) {
        fprintf(stderr, "jnative: cannot start RC diagnostics\n");
    }
#ifndef _WIN32
    else pthread_detach(th);
#endif
}

