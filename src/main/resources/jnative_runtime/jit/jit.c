/* Recompiles the hot functions of the running program with its real call profile. One thread samples
 * and decides, JN_JIT_THREADS threads compile, and the program keeps running on the old code until
 * the entry of a function is switched to the new one. */

#include "jnative_runtime/jit/llvm.h"

#include <malloc.h>
#include <math.h>

enum { JN_JIT_ON, JN_JIT_OFF, JN_JIT_CACHE_ONLY };
enum { JN_V_QUEUED, JN_V_COUNTING, JN_V_ACTIVE, JN_V_DROPPED, JN_V_BUILT };

typedef struct {
    int32_t   root;          /* position in jn_sym_functions */
    int       state;
    int       counting;      /* the counting version that prepares an optimized one */
    uint64_t  target;
    char*     bodies;        /* names of the functions inside, NUL-separated */
    size_t    bodies_size;
    int32_t*  inside;        /* the same as sorted positions */
    uint32_t  inside_count;
    JnEdge*   edges;
    size_t    edge_count;
    uint64_t* counters;      /* live counters, then a private copy for the final compile */
    size_t    count_words;
    uint64_t  ready_ns;      /* when the counters are read */
    uint64_t  installed_ns;
    uint64_t  from_trace;    /* first trace after the installation */
    double    share_before;
    int       checked;
    uint64_t  hits, misses;
    /* A part of a region holds many functions. */
    int32_t*    roots;       /* sorted; order has them as they lie in the code */
    int32_t*    order;
    uint32_t    root_count;
    const void* profile;     /* for the final code */
    char*       layout;
    size_t      layout_size;
    char*       bitcode;
    size_t      bitcode_size;
    uint64_t    text_end;
    char*       object;      /* built, not loaded yet */
    size_t      object_size;
    int         early;       /* a copy of it runs already */
} JnVersion;

#define JN_VERSIONS 4096
static JnVersion jn_versions[JN_VERSIONS];
static int32_t   jn_version_count;
static int32_t*  jn_version_of;     /* active version of a function + 1 */
static uint8_t*  jn_attempts;       /* 255 = never again */

static struct {
    int      mode, prof, opt, threads, log;
    uint64_t delay, window, profile_time, memory;
    double   threshold, edge, miss_ratio;
    uint32_t inline_size, max_patches;
    int      regions;
    uint32_t region_size;
    uint64_t region_time;
    char     cache[1024];
} jn_jit_config;

static uint64_t        jn_jit_epoch_ns;
static int             jn_classes_ready;   /* all initializers that run before main are done */
static __thread int    jn_jit_thread;
static int             jn_jit_stopping;
static pthread_mutex_t jn_jit_queue_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  jn_jit_queue_ready = PTHREAD_COND_INITIALIZER;
static int32_t         jn_jit_queue[256];
static uint32_t        jn_jit_queue_head, jn_jit_queue_tail;
static int             jn_jit_active;

static __attribute__((format(printf, 2, 3))) void jn_jit_log(int level, const char* format, ...) {
    if (jn_jit_config.log < level) return;
    char line[1024];
    int n = snprintf(line, sizeof(line), "[jit] %8.0f ms  ", (double)(jn_jit_now() - jn_jit_epoch_ns) / 1e6);
    va_list args;
    va_start(args, format);
    n += vsnprintf(line + n, sizeof(line) - (size_t)n - 1, format, args);
    va_end(args);
    if (n > (int)sizeof(line) - 2) n = sizeof(line) - 2;
    line[n++] = '\n';
    (void)!write(2, line, (size_t)n);
}

/* ---------------------------------------------------------------- embedded bitcode */

typedef struct {
    int32_t  magic, version;
    uint32_t units, functions;
    uint64_t unit_table, function_table;
} JnBitcode;

typedef struct {
    uint64_t offset;
    uint32_t size, raw_size;
    uint32_t indexed, reserved;
} JnBitcodeUnit;

typedef struct {
    uint64_t hash;
    uint32_t unit, size;
} JnBitcodeFunction;

extern const char jnative_bitcode[] __attribute__((visibility("hidden")));

/* Functions of C units, which the build does not index. */
static JnBitcodeFunction* jn_c_functions;
static uint32_t           jn_c_function_count, jn_c_function_cap;

/* New bodies that arrived with hot reload; they replace the embedded ones. */
typedef struct JnOverlay {
    struct JnOverlay* next;
    uint64_t          hash;
    uint32_t          unit;
    uint32_t          size;
    const char*       bitcode;    /* NULL: the body changed, but its bitcode is not known */
    size_t            bitcode_size;
} JnOverlay;

#define JN_OVERLAY_UNIT 0x40000000u
static JnOverlay* jn_overlays;

static const JnBitcodeUnit* jn_bitcode_units(void) {
    return (const JnBitcodeUnit*)(jnative_bitcode + ((const JnBitcode*)jnative_bitcode)->unit_table);
}

/* The pages that were read belong to the file of the program and can be read again. */
static void jn_bitcode_drop(void) {
    const JnBitcode* b = (const JnBitcode*)jnative_bitcode;
    if (b->units == 0) return;
    const JnBitcodeUnit* last = &jn_bitcode_units()[b->units - 1];
    uintptr_t from = ((uintptr_t)jnative_bitcode + 4095) & ~(uintptr_t)4095;
    uintptr_t to = ((uintptr_t)jnative_bitcode + last->offset + last->size) & ~(uintptr_t)4095;
    if (from < to) jn_pages_drop((void*)from, to - from);
}

static const JnBitcodeFunction* jn_bitcode_search(const JnBitcodeFunction* table, uint32_t n, uint64_t hash) {
    uint32_t lo = 0, hi = n;
    while (lo < hi) {
        uint32_t mid = (lo + hi) / 2;
        if (table[mid].hash < hash) lo = mid + 1; else hi = mid;
    }
    return lo < n && table[lo].hash == hash ? &table[lo] : NULL;
}

/* Generation of the function that this thread compiles. */
static __thread uint32_t jn_compile_generation = UINT32_MAX;

static int jn_host_find_function(const char* name, uint32_t* unit, uint32_t* size) {
    uint64_t hash = jn_name_hash(name, strlen(name));
    if (jn_compile_generation != UINT32_MAX) {
        /* A thread may still run the code from before a reload; it must not find a newer body inside. */
        uint32_t symbol = jn_sym_find(name, NULL, JN_SYM_FUNCTION);
        int32_t at = symbol ? jn_sym_at(jn_sym_value(symbol)) : -1;
        if (at >= 0 && jn_entries[at].generation > jn_compile_generation) return 0;
    }
    for (JnOverlay* o = __atomic_load_n(&jn_overlays, __ATOMIC_ACQUIRE); o != NULL; o = o->next) {
        if (o->hash != hash) continue;
        *unit = o->unit;
        *size = o->size;
        return o->bitcode != NULL;
    }
    const JnBitcode* b = (const JnBitcode*)jnative_bitcode;
    const JnBitcodeFunction* f = jn_bitcode_search((const JnBitcodeFunction*)(jnative_bitcode + b->function_table), b->functions, hash);
    if (f == NULL) f = jn_bitcode_search(jn_c_functions, jn_c_function_count, hash);
    if (f == NULL) return 0;
    *unit = f->unit;
    *size = f->size;
    return 1;
}

static const void* jn_host_unit(uint32_t unit, size_t* size, size_t* raw_size) {
    if (unit >= JN_OVERLAY_UNIT) {
        for (JnOverlay* o = __atomic_load_n(&jn_overlays, __ATOMIC_ACQUIRE); o != NULL; o = o->next) {
            if (o->unit != unit) continue;
            *size = o->bitcode_size;
            *raw_size = 0;
            return o->bitcode;
        }
        return NULL;
    }
    if (unit >= ((const JnBitcode*)jnative_bitcode)->units) return NULL;
    const JnBitcodeUnit* u = &jn_bitcode_units()[unit];
    *size = u->size;
    *raw_size = u->raw_size;
    return jnative_bitcode + u->offset;
}

static int jn_host_data_address(const char* name, const char* file, uint64_t* address) {
    uint32_t i = jn_sym_find(name, file, JN_SYM_DATA);
    if (i != 0) *address = jn_sym_value(i);
    else if (file == NULL && jn_added_address(name, 0) != 0) *address = jn_added_address(name, 0);
    else *address = file == NULL ? (uint64_t)(uintptr_t)dlsym(RTLD_DEFAULT, name) : 0;
    return *address != 0 && *address <= INT32_MAX;
}

static int jn_host_tls_offset(const char* name, const char* file, int64_t* offset) {
    uint32_t i = jn_sym_find(name, file, JN_SYM_THREAD);
    if (i == 0) return 0;
    *offset = jn_sym_thread_offset(i);
    return 1;
}

static int jn_host_has_function(const char* name) { return jn_function_address(name) != 0; }

/* Other units could still refer to it when it was compiled, so nothing changed how it is called. */
static int jn_host_internal_function(const char* name, const char* file, uint64_t* address) {
    uint32_t i = jn_sym_find(name, file, JN_SYM_FUNCTION);
    if (i == 0 || !jn_sym_shared(i)) return 0;
    *address = jn_sym_value(i);
    return *address <= INT32_MAX;
}

/* The functions that one kind of virtual call can reach in any class. Programs have tens of thousands
 * of classes, so a walk through them has to serve all questions about that kind of call. */
typedef struct {
    int64_t   offsets[4];
    int       count;          /* 0: free */
    uint32_t  target_count;
    uint32_t* targets;        /* sorted addresses */
    uint64_t  used;
} JnDispatch;

#define JN_DISPATCHES 64
static JnDispatch      jn_dispatches[JN_DISPATCHES];
static uint64_t        jn_dispatch_clock;
static pthread_mutex_t jn_dispatch_lock = PTHREAD_MUTEX_INITIALIZER;

static int jn_dispatch_collect(JnDispatch* d) {
    uint32_t cap = 1024, n = 0;
    while (cap < 2 * jn_sym_class_count) cap *= 2;
    uint32_t* set = calloc(cap, sizeof(uint32_t));
    if (set == NULL) return 0;
    for (uint32_t i = 0; i < jn_sym_class_count; i++) {
        uint64_t at = jn_sym_classes[i];
        for (int k = 0; k < d->count && at != 0; k++) {
            at += (uint64_t)d->offsets[k];
            at = at < jnative_static_low || at + sizeof(uintptr_t) > jnative_static_high || at % sizeof(uintptr_t) != 0 ? 0 : *(const uintptr_t*)(uintptr_t)at;
        }
        at = jn_image_code(at);
        if (at == 0 || at > UINT32_MAX) continue;
        uint32_t slot = (uint32_t)(at * 0x9E3779B97F4A7C15ull >> 32) & (cap - 1);
        while (set[slot] != 0 && set[slot] != at) slot = (slot + 1) & (cap - 1);
        set[slot] = (uint32_t)at;
    }
    for (uint32_t i = 0; i < cap; i++) if (set[i] != 0) set[n++] = set[i];
    qsort(set, n, sizeof(uint32_t), jn_compare_addresses);
    uint32_t* fitting = realloc(set, (n + 1) * sizeof(uint32_t));
    d->targets = fitting ? fitting : set;
    d->target_count = n;
    return 1;
}

static int jn_host_dispatches_to(const char* name, const int64_t* offsets, int count) {
    uint64_t wanted = jn_function_address(name);
    if (wanted == 0 || wanted > UINT32_MAX || count < 1 || count > 4) return 0;
    pthread_mutex_lock(&jn_dispatch_lock);
    JnDispatch *d = NULL, *oldest = &jn_dispatches[0];
    for (int i = 0; i < JN_DISPATCHES && d == NULL; i++) {
        JnDispatch* x = &jn_dispatches[i];
        if (x->count == count && memcmp(x->offsets, offsets, (size_t)count * sizeof(*offsets)) == 0) d = x;
        else if (x->used < oldest->used) oldest = x;
    }
    if (d == NULL) {
        free(oldest->targets);
        memset(oldest, 0, sizeof(*oldest));
        memcpy(oldest->offsets, offsets, (size_t)count * sizeof(*offsets));
        oldest->count = count;
        if (jn_dispatch_collect(oldest)) d = oldest;
        else oldest->count = 0;
    }
    int found = 0;
    if (d != NULL) {
        uint32_t key = (uint32_t)wanted;
        d->used = ++jn_dispatch_clock;
        found = bsearch(&key, d->targets, d->target_count, sizeof(uint32_t), jn_compare_addresses) != NULL;
    }
    pthread_mutex_unlock(&jn_dispatch_lock);
    return found;
}

static const char* jn_host_function_name(uint64_t address) {
    address = jn_image_code(address);
    int32_t at = jn_sym_at(address);
    if (at < 0 || jn_sym_address(at) != address) return NULL;
    return jn_sym_local(jn_sym_functions[at]) ? NULL : jn_sym_function_name(at);
}

static int jn_host_object_word(uint64_t object, uint64_t offset, uint64_t size, uint64_t* value) {
    if (size != 4) return 0;
    JnRcInfo* info = offset == JAVA_ARR_LENGTH_OFFSET ? jn_rc_of((void*)(uintptr_t)object) : NULL;
    if (offset != OBJECT_CLASS_OFFSET && !(info != NULL && (info->flags & JN_RC_IS_ARRAY))) return 0;
    *value = *(const uint32_t*)(uintptr_t)(object + offset);
    return 1;
}

static uint64_t jn_host_make_for_class(uint64_t function, uint64_t vtable) {
#if JN_BY_HAND
    return jn_make_for_class(function, vtable);
#else
    return 0;
#endif
}

static const JnLlvmHost jn_llvm_host = {
    jn_host_find_function, jn_host_unit, jn_host_data_address, jn_host_tls_offset,
    jn_host_has_function, jn_host_internal_function, jn_host_dispatches_to, jn_host_function_name, jn_host_object_word,
    jn_host_make_for_class,
};

static void jn_c_function_found(const char* name, uint32_t unit, int is_variable) {
    if (is_variable) {
        jn_static_found(name);
        return;
    }
    if (jn_c_function_count == jn_c_function_cap) {
        uint32_t cap = jn_c_function_cap ? jn_c_function_cap * 2 : 4096;
        JnBitcodeFunction* grown = realloc(jn_c_functions, cap * sizeof(*grown));
        if (grown == NULL) return;
        jn_c_functions = grown;
        jn_c_function_cap = cap;
    }
    /* The size becomes known when the body is read. */
    jn_c_functions[jn_c_function_count++] = (JnBitcodeFunction){jn_name_hash(name, strlen(name)), unit, 1};
}

static int jn_compare_bitcode_functions(const void* a, const void* b) {
    uint64_t x = ((const JnBitcodeFunction*)a)->hash, y = ((const JnBitcodeFunction*)b)->hash;
    return x < y ? -1 : x > y;
}

static int jn_llvm_ready;

static int jn_jit_llvm_start(void) {
    if (jn_llvm_ready) return jn_llvm_ready > 0;
    jn_llvm_ready = -1;
    const JnBitcode* b = (const JnBitcode*)jnative_bitcode;
    if (b->magic != JN_BITCODE_MAGIC || b->version != JN_BITCODE_VERSION) return 0;
    uint64_t started = jn_jit_now();
    char problem[256] = "";
    if (!jn_llvm_start(&jn_llvm_host, jn_jit_config.memory / 4, problem, sizeof(problem))) {
        /* A program that has to find LLVM on the machine runs without it as well. */
        const char* asked = getenv("JN_JIT");
        if ((asked != NULL && asked[0] != '\0') || jn_jit_config.log > 0) fprintf(stderr, "[jnative] JIT: %s\n", problem);
        return 0;
    }
    for (uint32_t i = 0; i < b->units; i++) {
        if (!jn_bitcode_units()[i].indexed) jn_llvm_list_functions(i, jn_c_function_found);
    }
    qsort(jn_c_functions, jn_c_function_count, sizeof(*jn_c_functions), jn_compare_bitcode_functions);
    jn_statics_end();
    jn_llvm_ready = 1;
    jn_jit_log(2, "ready in %.0f ms: %u functions with bitcode, cpu %.60s",
               (double)(jn_jit_now() - started) / 1e6, b->functions + jn_c_function_count, jn_llvm_cpu());
    return 1;
}

#ifndef _WIN32
/* LLVM registers destructors for its globals. The compile threads may still use them at exit. The function of the
 * program goes before the one of the system, for LLVM inside the program and for LLVM as a library. */
int __cxa_atexit(void (*function)(void*), void* argument, void* dso) {
    static int (*next)(void (*)(void*), void*, void*);
    if (jn_jit_thread) return 0;
    if (next == NULL) next = (int (*)(void (*)(void*), void*, void*))dlsym(RTLD_NEXT, "__cxa_atexit");
    return next(function, argument, dso);
}
#endif

static int jn_site_count(uint64_t* slot, uint64_t key, uint64_t function) {
    uint64_t have = __atomic_load_n(slot, __ATOMIC_RELAXED);
    /* Only the thread that claims the slot names its function: a class must never get the function of another. */
    if (have == 0 && __atomic_compare_exchange_n(slot, &have, key, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
        slot[1] = function;
        have = key;
    }
    if (have != key) return 0;
    slot[2]++;
    return 1;
}

_Static_assert(offsetof(JNativeVTable, type_id) == JN_CLASS_NUMBER, "type checks of the JIT");

/* Called by counting versions before each virtual call and type check. "class" is where the lookup of the function began, or
 * NULL; classes that the program made while it ran do not count as one, their memory may get another meaning. */
__attribute__((used, visibility("default"), noinline)) JN_COUNTING_CALL
void jn_jit_count_target(uint64_t* site, void* function, void* class) {
    uint64_t target = (uint64_t)(uintptr_t)function, from = (uint64_t)(uintptr_t)class;
    if (from >= jnative_static_low && from < jnative_static_high && from <= UINT32_MAX) {
        for (int i = 0; i < JN_SITE_CLASSES; i++) {
            uint32_t key = (uint32_t)from;
            if (site[3 * i] == 0 && !bsearch(&key, jn_sym_classes, jn_sym_class_count, sizeof(uint32_t), jn_compare_addresses)) break;
            if (jn_site_count(&site[3 * i], from, target)) return;
        }
    }
    for (int i = JN_SITE_CLASSES; target != 0 && i < JN_SITE_TARGETS; i++) if (jn_site_count(&site[3 * i], target, target)) return;
    site[3 * JN_SITE_TARGETS]++;
}

/* ---------------------------------------------------------------- profile */

#define JN_TRACES      16384
#define JN_TRACE_DEPTH 6
#define JN_EDGE_CAP    65536

typedef struct {
    int32_t at[JN_TRACE_DEPTH];
    int32_t n;
    int32_t patch;     /* version that was running, or -1 */
} JnTrace;

typedef struct {
    int32_t caller, callee;
    float   weight;
} JnEdgeCount;

static JnTrace*     jn_traces;
static uint64_t     jn_trace_count;
static float*       jn_self;
static double       jn_total;
static JnEdgeCount* jn_edges;     /* callee < 0: free */
static uint32_t     jn_edge_used;

/* Regions: all functions that the program uses under load are built together, first with counters,
 * then with what they counted. One function alone gains little: most of its calls lead out of it. */
enum { JN_REGION_LOOK, JN_REGION_BUILD_COUNTING, JN_REGION_COUNT, JN_REGION_BUILD_FINAL };

#define JN_NULLS_PER_WINDOW 2000    /* some 5 us each: more of them cost more than the tests did */
#define JN_NULL_ROUNDS      2       /* first tests where the nulls are, then everywhere */

static struct {
    int       stage;
    uint32_t* seen;           /* samples with the function on the stack, by position */
    uint64_t  samples, before;
    uint32_t  busy;           /* windows under load */
    uint32_t  rest;           /* windows to wait before the next region */
    int32_t   first, last;    /* the versions of this step */
    int32_t   counting_first, counting_last;
    int32_t   early_first, early_last;    /* finished parts that run before the others are there */
    void*     profile;
    void*     known;          /* the profile of the rounds before, and how many reloads it has seen */
    uint32_t  known_reloads;
    uint64_t  ready_ns;
    uint64_t  work_before;    /* processor time of the program when counting began */
    int       rounds;
    size_t    space;          /* what the last round took from the code arena */
    size_t    space_before;
    uint32_t  nulls;          /* as many faults there were at the last look */
    int       null_rounds, null_windows;
    int32_t   replaced_last;  /* the versions before it go when their successors are there */
    int       widened;        /* how often the counters showed functions that the samples missed */
    int       hurry;          /* short windows, see jn_region_hurry, */
    uint32_t  looked;         /* how many of them found nothing new, */
    int       restarts;       /* and how often all was built again */
} jn_region;
static uint8_t*  jn_meets_null;   /* by position: functions whose code keeps its tests for null */
static uint32_t* jn_newest;   /* by position: the newest code in the arena, for calls from regions */

static void jn_edge_add(int32_t caller, int32_t callee, float weight) {
    uint32_t slot = ((uint32_t)caller * 0x9E3779B1u ^ (uint32_t)callee * 0x85EBCA77u) >> 16;
    while (jn_edges[slot].callee >= 0) {
        if (jn_edges[slot].caller == caller && jn_edges[slot].callee == callee) {
            jn_edges[slot].weight += weight;
            return;
        }
        slot = (slot + 1) % JN_EDGE_CAP;
    }
    if (jn_edge_used > JN_EDGE_CAP * 3 / 4) return;
    jn_edges[slot] = (JnEdgeCount){caller, callee, weight};
    jn_edge_used++;
}

static int32_t jn_frame_function(uint32_t pc, int leaf) {
    if (pc == 0) return -1;
    uintptr_t at = leaf ? pc : pc - 1;
    if (!jn_in_arena(at)) return jn_sym_at(at);
    const JnCodeRange* r = jn_code_range(at);
    if (r == NULL) return -1;
    if (r->origin != 0) return jn_sym_at(r->origin);
    return r->patch >= 0 ? jn_versions[r->patch].root : -1;
}

static void jn_profile_take(JnRing* ring, const JnSample* s) {
    int32_t at[JN_SAMPLE_DEPTH];
    for (uint32_t i = 0; i < s->n; i++) at[i] = jn_frame_function(s->pc[i], i == 0);
    int branch = ring->fd >= 0 && s->n == 2;
    if (branch) {
        if (at[0] >= 0 && at[1] >= 0) jn_edge_add(at[1], at[0], 0.1f);
        return;
    }
    jn_total++;
    if (at[0] >= 0) jn_self[at[0]]++;
    if (jn_region.seen != NULL) {
        jn_region.samples++;
        for (uint32_t i = 0; i < s->n; i++) if (at[i] >= 0) jn_region.seen[at[i]]++;
    }
    for (uint32_t i = 0; i < 3 && i + 1 < s->n; i++) {
        if (at[i] >= 0 && at[i + 1] >= 0 && at[i] != at[i + 1]) jn_edge_add(at[i + 1], at[i], i == 0 ? 1.0f : 0.5f);
    }
    JnTrace* t = &jn_traces[jn_trace_count++ % JN_TRACES];
    t->n = 0;
    t->patch = s->patch;
    for (uint32_t i = 0; i < s->n && t->n < JN_TRACE_DEPTH; i++) t->at[t->n++] = at[i];

    if (s->patch >= 0) {
        JnVersion* v = &jn_versions[s->patch];
        if (ring->last_patch == s->patch) {
            v->hits += s->hits - ring->last_hits;
            v->misses += s->misses - ring->last_misses;
        }
        ring->last_patch = s->patch;
        ring->last_hits = s->hits;
        ring->last_misses = s->misses;
    }
}

/* Older samples fade, so that a new phase of the program is noticed. */
static void jn_profile_decay(void) {
    jn_total *= 0.8;
    for (uint32_t i = 0; i < jn_sym_function_count; i++) jn_self[i] *= 0.8f;
    JnEdgeCount* old = malloc(JN_EDGE_CAP * sizeof(*old));
    if (old == NULL) return;
    memcpy(old, jn_edges, JN_EDGE_CAP * sizeof(*old));
    for (uint32_t i = 0; i < JN_EDGE_CAP; i++) jn_edges[i].callee = -1;
    jn_edge_used = 0;
    for (uint32_t i = 0; i < JN_EDGE_CAP; i++) {
        if (old[i].callee >= 0 && old[i].weight > 0.3f) jn_edge_add(old[i].caller, old[i].callee, old[i].weight * 0.8f);
    }
    free(old);
}

static int jn_compare_positions(const void* a, const void* b) {
    int32_t x = *(const int32_t*)a, y = *(const int32_t*)b;
    return x < y ? -1 : x > y;
}

static int jn_version_has(const JnVersion* v, int32_t function) {
    if (function == v->root && v->roots == NULL) return 1;
    return function >= 0 && v->inside != NULL
        && bsearch(&function, v->inside, v->inside_count, sizeof(int32_t), jn_compare_positions) != NULL;
}

/* Position of the method when the function is one of its loop entries, or -1. */
static int32_t jn_loop_owner(int32_t function) {
    uintptr_t method = jn_loop_method(jn_sym_address(function));
    return method != 0 ? jn_sym_at(method) : -1;
}

/* Share of the samples spent in the root itself or in calls that are part of the version. */
static double jn_version_share(const JnVersion* v, uint64_t from, uint64_t* seen, uint64_t* entered) {
    uint64_t first = jn_trace_count > JN_TRACES ? jn_trace_count - JN_TRACES : 0;
    if (from > first) first = from;
    uint64_t hits = 0;
    /* Before a loop got code of its own, its time was that of the method. */
    int32_t owner = jn_loop_owner(v->root);
    if (owner < 0) owner = v->root;
    *entered = 0;
    for (uint64_t k = first; k < jn_trace_count; k++) {
        const JnTrace* t = &jn_traces[k % JN_TRACES];
        *entered += t->patch == (int32_t)(v - jn_versions);
        for (int i = 0; i < t->n && (t->at[i] == owner || jn_version_has(v, t->at[i])); i++) {
            if (t->at[i] != v->root && t->at[i] != owner) continue;
            hits++;
            break;
        }
    }
    *seen = jn_trace_count - first;
    return *seen ? (double)hits / (double)*seen : 0;
}

/* ---------------------------------------------------------------- cache of compiled objects */

typedef struct {
    char     magic[8];
    uint32_t version, root_size, bodies_size, object_size;
    uint64_t cpu, checksum;
} JnCacheHeader;

static void jn_cache_path(char* path, size_t size, const char* root) {
    snprintf(path, size, "%s/%s/%016llx.jnc", jn_jit_config.cache, jn_build_id,
             (unsigned long long)(jn_name_hash(root, strlen(root)) ^ jn_cpu_features()));
}

static void jn_cache_store(const char* root, const JnCompiled* c) {
    if (jn_jit_config.cache[0] == '\0' || jn_build_id[0] == '\0') return;
    char path[1200];
    jn_directory_make(jn_jit_config.cache);
    snprintf(path, sizeof(path), "%s/%s", jn_jit_config.cache, jn_build_id);
    jn_directory_make(path);
    jn_cache_path(path, sizeof(path), root);
    JnCacheHeader h = {"JNCACHE", JN_BITCODE_VERSION, (uint32_t)strlen(root) + 1, (uint32_t)c->bodies_size, (uint32_t)c->object_size,
                       jn_cpu_features(), jn_name_hash(c->bodies, c->bodies_size) ^ jn_name_hash(c->object, c->object_size) * 31};
    const char* const parts[] = {(const char*)&h, root, c->bodies, c->object};
    const size_t sizes[] = {sizeof(h), h.root_size, h.bodies_size, h.object_size};
    if (!jn_file_write(path, parts, sizes, 4)) jn_jit_log(1, "cannot write the cache %s: %s", path, strerror(errno));
}

/* ---------------------------------------------------------------- installing */

static int jn_version_install(int32_t index, const char* object, size_t size, uint64_t counters, const char** error) {
    static JnLoad load;
    JnVersion* v = &jn_versions[index];
    memset(&load, 0, sizeof(load));
    load.patch = index;
    load.counters = counters;
    load.guards = jn_thread_offset(jn_jit_guards[index % JN_GUARD_SLOTS]);
    *error = load.error;
    if (!jn_code_load(object, size, &load)) return 0;
    v->target = jn_code_newest(&load, jn_sym_function_name(v->root));
    if (v->target == 0 || !jn_code_switch(v->root, v->target)) {
        snprintf(load.error, sizeof(load.error), "the entry cannot be switched");
        return 0;
    }
    int32_t before = jn_version_of[v->root] - 1;
    if (before >= 0 && before != index) jn_versions[before].state = JN_V_DROPPED;
    else jn_jit_active++;
    jn_version_of[v->root] = index + 1;
    v->installed_ns = jn_jit_now();
    return 1;
}

static int jn_version_has_root(const JnVersion* v, int32_t position) {
    return bsearch(&position, v->roots, v->root_count, sizeof(int32_t), jn_compare_positions) != NULL;
}

/* The caller holds jn_code_lock and calls jn_loops_update afterwards. */
static void jn_version_drop(JnVersion* v, const char* why) {
    for (uint32_t i = 0; jn_direct != NULL && v->target != 0 && i < v->root_count; i++) {
        uint32_t direct = jn_direct[v->roots[i]];
        if (direct < v->target || direct >= v->text_end) continue;
        jn_tables_restore();
        break;
    }
    for (uint32_t i = 0; i < v->root_count; i++) {
        int32_t root = v->roots[i];
        if (jn_newest[root] >= v->target && jn_newest[root] < v->text_end) jn_newest[root] = 0;
        if (jn_version_of[root] - 1 != (int32_t)(v - jn_versions)) continue;
        jn_code_switch(root, 0);
        jn_version_of[root] = 0;
        jn_jit_active--;
    }
    if (v->roots != NULL) {
        v->state = JN_V_DROPPED;
        jn_jit_log(1, "roll back  a region of %u functions: %s", v->root_count, why);
        return;
    }
    if (jn_version_of[v->root] - 1 == (int32_t)(v - jn_versions)) {
        jn_code_switch(v->root, 0);
        jn_version_of[v->root] = 0;
        jn_jit_active--;
    }
    v->state = JN_V_DROPPED;
    jn_jit_log(1, "roll back  %s: %s", jn_sym_function_name(v->root), why);
}

static void jn_version_roll_back(JnVersion* v, const char* why) {
    jn_version_drop(v, why);
    jn_loops_update();
}

static void jn_version_bodies(JnVersion* v, char* bodies, size_t size) {
    uint32_t n = 0;
    for (size_t i = 0; i < size; i++) n += bodies[i] == '\0';
    free(v->bodies);
    free(v->inside);
    v->inside_count = 0;
    v->bodies = bodies;
    v->bodies_size = size;
    v->inside = malloc((n + 1) * sizeof(int32_t));
    if (v->inside == NULL) return;
    for (const char* name = bodies; name < bodies + size; name += strlen(name) + 1) {
        uint32_t symbol = jn_sym_find(name, NULL, JN_SYM_FUNCTION);
        int32_t at = symbol ? jn_sym_at(jn_sym_value(symbol)) : -1;
        if (at >= 0) v->inside[v->inside_count++] = at;
    }
    qsort(v->inside, v->inside_count, sizeof(int32_t), jn_compare_positions);
}

static int32_t jn_version_new(int32_t root) {
    if (jn_version_count == JN_VERSIONS) return -1;
    JnVersion* v = &jn_versions[jn_version_count];
    memset(v, 0, sizeof(*v));
    v->root = root;
    return jn_version_count++;
}

static int jn_cache_loaded;

static void jn_cache_load_file(const char* path) {
    size_t n = strlen(path), size;
    if (strcmp(path + n - (n < 4 ? n : 4), ".jnc") != 0) return;
    char* data = jn_private_file(path, 1u << 30, &size, NULL);
    if (data == NULL || size < sizeof(JnCacheHeader)) {
        jn_jit_log(1, "ignoring the cache file %s", path);
        free(data);
        return;
    }
    JnCacheHeader h;
    memcpy(&h, data, sizeof(h));
    const char* root = data + sizeof(h);
    uint32_t symbol = 0;
    if (memcmp(h.magic, "JNCACHE", 8) == 0 && h.version == JN_BITCODE_VERSION
        && sizeof(h) + (uint64_t)h.root_size + h.bodies_size + h.object_size == (uint64_t)size
        && h.root_size > 0 && root[h.root_size - 1] == '\0' && h.cpu == jn_cpu_features()
        && h.checksum == (jn_name_hash(root + h.root_size, h.bodies_size)
                          ^ jn_name_hash(root + h.root_size + h.bodies_size, h.object_size) * 31)) {
        symbol = jn_sym_find(root, NULL, JN_SYM_FUNCTION);
    } else {
        jn_jit_log(1, "ignoring the cache file %s: damaged or made for another processor", path);
    }
    int32_t at = symbol ? jn_sym_at(jn_sym_value(symbol)) : -1;
    pthread_mutex_lock(&jn_code_lock);
    int32_t index = at >= 0 && jn_code_replaceable(jn_sym_address(at)) && jn_version_of[at] == 0 ? jn_version_new(at) : -1;
    if (index >= 0) {
        char* bodies = malloc(h.bodies_size + 1);
        if (bodies != NULL) {
            memcpy(bodies, root + h.root_size, h.bodies_size);
            jn_version_bodies(&jn_versions[index], bodies, h.bodies_size);
        }
        const char* error;
        if (jn_version_install(index, root + h.root_size + h.bodies_size, h.object_size, 0, &error)) {
            jn_versions[index].state = JN_V_ACTIVE;
            jn_versions[index].checked = 1;
            jn_cache_loaded++;
        } else {
            jn_versions[index].state = JN_V_DROPPED;
        }
    }
    pthread_mutex_unlock(&jn_code_lock);
    free(data);
}

static void jn_cache_load(void) {
    char path[1200];
    snprintf(path, sizeof(path), "%s/%s", jn_jit_config.cache, jn_build_id);
    if (jn_build_id[0] != '\0') jn_directory_each(path, jn_cache_load_file);
    pthread_mutex_lock(&jn_code_lock);
    jn_loops_update();
    pthread_mutex_unlock(&jn_code_lock);
    jn_symbols_drop();
    jn_jit_log(1, "%d compiled function(s) from the cache", jn_cache_loaded);
}

/* ---------------------------------------------------------------- compiling */

static uint32_t jn_reload_count;   /* a compile that started before a reload may contain old code */

/* Part of a region: it is loaded when all other parts are there. */
static void jn_region_built(JnVersion* v, JnCompiled* result, int ok, int compiled, uint32_t reloads, double ms) {
    pthread_mutex_lock(&jn_code_lock);
    if (ok && reloads == jn_reload_count) {
        jn_version_bodies(v, result->bodies, result->bodies_size);
        v->object = result->object;
        v->object_size = result->object_size;
        v->layout = result->layout;
        v->layout_size = result->layout_size;
        v->bitcode = result->bitcode;
        v->bitcode_size = result->bitcode_size;
        v->count_words = result->count_words;
        result->bodies = result->object = result->layout = result->bitcode = NULL;
    } else {
        ok = 0;
    }
    /* Reload must see the result before it can invalidate compiled regions. */
    __atomic_store_n(&v->state, ok ? JN_V_BUILT : JN_V_DROPPED, __ATOMIC_RELEASE);
    pthread_mutex_unlock(&jn_code_lock);
    if (ok) {
        jn_jit_log(1, "%s  %u roots  (%u functions, %u instructions, %u guards, %zu KB, %.0f ms: %u read, %u optimize, %u write)",
                   v->counting ? "R1 count" : "R2      ", v->root_count, result->functions, result->instructions, result->guards,
                   v->object_size >> 10, ms, result->ms[0], result->ms[1], result->ms[2]);
    } else {
        if (compiled < 0 && !__atomic_exchange_n(&jn_jit_stopping, 1, __ATOMIC_ACQ_REL)) {
            fprintf(stderr, "[jnative] JIT stopped at a region: %s\n", result->error);
        }
        jn_jit_log(1, "no code    for a region of %u functions: %s", v->root_count, result->error[0] ? result->error : "the program was reloaded meanwhile");
    }
}

static void jn_jit_compile(int32_t index) {
    JnVersion* v = &jn_versions[index];
    const char* name = jn_sym_function_name(v->root);
    uint32_t reloads = __atomic_load_n(&jn_reload_count, __ATOMIC_ACQUIRE);
    const char** roots = v->root_count ? malloc(v->root_count * sizeof(char*)) : NULL;
    uint8_t* nulls = jn_meets_null != NULL && v->root_count ? malloc(v->root_count) : NULL;
    for (uint32_t i = 0; roots != NULL && i < v->root_count; i++) roots[i] = jn_sym_function_name(v->order[i]);
    for (uint32_t i = 0; nulls != NULL && i < v->root_count; i++) nulls[i] = jn_meets_null[v->order[i]];
    JnCompile request = {
        .roots = roots, .root_count = roots ? v->root_count : 0, .profile = v->profile,
        .root = name, .edges = v->edges, .edge_count = v->edge_count,
        .hot_weight = (uint32_t)(jn_jit_config.edge * 10000), .inline_size = jn_jit_config.inline_size,
        .opt_level = jn_jit_config.opt, .instrument = v->counting,
        .counts = v->counting ? NULL : v->counters, .count_words = v->count_words,
        .guards = !v->counting && v->roots == NULL,
        .null_tests = jn_region.null_rounds >= JN_NULL_ROUNDS, .root_nulls = nulls,
        .settled = jn_jit_config.cache[0] == '\0' && __atomic_load_n(&jn_classes_ready, __ATOMIC_ACQUIRE),
    };
    JnCompiled result;
    uint64_t started = jn_jit_now();
    /* Region roots were selected from the original image, even if a reload overtook the queue. */
    jn_compile_generation = v->roots ? 0 : jn_entries[v->root].generation;
    int compiled = jn_llvm_compile(&request, &result), ok = compiled > 0;
    jn_compile_generation = UINT32_MAX;
    double ms = (double)(jn_jit_now() - started) / 1e6;
    const char* error = result.error;
    free(roots);
    free(nulls);
    if (v->roots != NULL) {
        jn_region_built(v, &result, ok, compiled, reloads, ms);
        jn_llvm_free(&result);
        jn_symbols_drop();
        return;
    }

    pthread_mutex_lock(&jn_code_lock);
    if (ok && reloads != jn_reload_count) {
        ok = 0;
        error = "the program was reloaded meanwhile";
        if (jn_attempts[v->root] > 0) jn_attempts[v->root]--;
    }
    if (ok) {
        uint64_t* counters = NULL;
        if (v->counting) {
            counters = jn_arena_data(result.count_words * 8, 64);
            if (counters != NULL) memset(counters, 0, result.count_words * 8);
            v->counters = counters;
            v->count_words = result.count_words;
        }
        jn_version_bodies(v, result.bodies, result.bodies_size);
        result.bodies = NULL;
        ok = jn_version_install(index, result.object, result.object_size, (uint64_t)(uintptr_t)counters, &error);
    }
    if (ok) {
        v->ready_ns = v->installed_ns + jn_jit_config.profile_time;
        __atomic_store_n(&v->state, v->counting ? JN_V_COUNTING : JN_V_ACTIVE, __ATOMIC_RELEASE);
        jn_loops_update();
    } else {
        __atomic_store_n(&v->state, JN_V_DROPPED, __ATOMIC_RELEASE);
        /* The same input would fail again. */
        if (reloads == jn_reload_count) jn_attempts[v->root] = 255;
        int32_t active = jn_version_of[v->root] - 1;
        if (active >= 0 && jn_versions[active].counting) jn_version_roll_back(&jn_versions[active], "no optimized version follows");
    }
    pthread_mutex_unlock(&jn_code_lock);

    if (ok) {
        jn_jit_log(1, "%s  %s  (%u functions, %u instructions, %u guards, %.0f ms)", v->counting ? "T1 count" : "T2      ",
                   name, result.functions, result.instructions, result.guards, ms);
        if (!v->counting) {
            result.bodies = v->bodies;
            jn_cache_store(name, &result);
            result.bodies = NULL;
        }
    } else {
        if (compiled < 0 && !__atomic_exchange_n(&jn_jit_stopping, 1, __ATOMIC_ACQ_REL)) {
            fprintf(stderr, "[jnative] JIT stopped at %s: %s\n", name, error);
        }
        jn_jit_log(1, "no code    %s: %s", name, error);
    }
    jn_llvm_free(&result);
    jn_symbols_drop();
}

static void* jn_jit_worker(void* unused) {
    (void)unused;
    jn_jit_thread = 1;
    jn_thread_name("jn-jit-compile");
    jn_prof_skip_me();
    jn_thread_nice((int)jn_env_count("JN_JIT_NICE", 0));
    for (;;) {
        pthread_mutex_lock(&jn_jit_queue_lock);
        while (jn_jit_queue_head == jn_jit_queue_tail) pthread_cond_wait(&jn_jit_queue_ready, &jn_jit_queue_lock);
        int32_t index = jn_jit_queue[jn_jit_queue_head++ % 256];
        pthread_mutex_unlock(&jn_jit_queue_lock);
        __atomic_add_fetch(&jn_jit_compiling, 1, __ATOMIC_RELAXED);
        jn_jit_compile(index);
        __atomic_sub_fetch(&jn_jit_compiling, 1, __ATOMIC_RELAXED);
    }
    return NULL;
}

static int jn_jit_enqueue(int32_t index) {
    pthread_mutex_lock(&jn_jit_queue_lock);
    int ok = jn_jit_queue_tail - jn_jit_queue_head < 256;
    if (ok) {
        jn_jit_queue[jn_jit_queue_tail++ % 256] = index;
        pthread_cond_signal(&jn_jit_queue_ready);
    }
    pthread_mutex_unlock(&jn_jit_queue_lock);
    return ok;
}

/* ---------------------------------------------------------------- decisions */

static int jn_can_compile(int32_t function, uint32_t* size) {
    uint32_t unit;
    return function >= 0 && jn_attempts[function] < 3 && jn_code_replaceable(jn_sym_address(function))
        && jn_host_find_function(jn_sym_function_name(function), &unit, size);
}

/* Such a function keeps its own frame, which its loops can hand over: no caller contains it. */
static int jn_has_loops(int32_t function) {
    uint64_t address = jn_sym_address(function);
    int found = 0;
    pthread_mutex_lock(&jn_code_lock);
    for (size_t i = 0; i < jn_loop_count && !found; i++) found = jn_loops[i].method == address || jn_loops[i].entry == address;
    pthread_mutex_unlock(&jn_code_lock);
    return found;
}

static int jn_worth_again(int32_t root);

/* A small hot function gains most inside its hottest caller, where the call itself disappears. A static
 * function of the runtime has no entry of its own and is only reached through a caller. */
static int32_t jn_choose_root(int32_t function) {
    int32_t root = function;
    for (int depth = 0; depth < 4; depth++) {
        uint32_t size;
        int own = jn_can_compile(root, &size);
        if (own ? size > jn_jit_config.inline_size || jn_has_loops(root) : jn_attempts[root] != 0) break;
        double all = 0, best = 0;
        int32_t caller = -1;
        for (uint32_t i = 0; i < JN_EDGE_CAP; i++) {
            const JnEdgeCount* e = &jn_edges[i];
            if (e->callee != root) continue;
            all += e->weight;
            if (e->weight > best) {
                best = e->weight;
                caller = e->caller;
            }
        }
        if (caller < 0 || best < all * 0.4 || best < jn_total * jn_jit_config.edge) break;
        if (own && (!jn_can_compile(caller, &size) || size > 5000)) break;
        int32_t version = jn_version_of[caller] - 1;
        if (version >= 0 && (jn_version_has(&jn_versions[version], root) || (own && !jn_worth_again(caller)))) break;
        root = caller;
    }
    return root;
}

/* Recompiling pays only when a hot call appeared that the current version does not contain. */
static int jn_worth_again(int32_t root) {
    const JnVersion* v = &jn_versions[jn_version_of[root] - 1];
    if (v->state != JN_V_ACTIVE || jn_jit_now() - v->installed_ns < 5 * jn_jit_config.window) return 0;
    for (uint32_t i = 0; i < JN_EDGE_CAP; i++) {
        const JnEdgeCount* e = &jn_edges[i];
        uint32_t size;
        if (e->callee < 0 || e->caller != root || e->weight < 2 * jn_total * jn_jit_config.edge) continue;
        if (jn_version_has(v, e->callee) || !jn_can_compile(e->callee, &size) || size > jn_jit_config.inline_size) continue;
        const char *caller = jn_sym_function_name(root), *callee = jn_sym_function_name(e->callee);
        size_t k = 0;
        while (k < v->edge_count && (v->edges[k].caller != caller || v->edges[k].callee != callee)) k++;
        /* The compiler knew this call last time and decided against it. */
        if (k == v->edge_count) return 1;
    }
    return 0;
}

static void jn_version_edges(JnVersion* v) {
    /* The calls that the profile knows of the method are those of its loops. */
    int32_t owner = jn_loop_owner(v->root);
    double least = jn_total * jn_jit_config.edge / 4;
    size_t n = 0;
    for (uint32_t i = 0; i < JN_EDGE_CAP; i++) n += jn_edges[i].callee >= 0 && jn_edges[i].weight >= least;
    v->edges = malloc((n + 1) * sizeof(JnEdge));
    if (v->edges == NULL) return;
    for (uint32_t i = 0; i < JN_EDGE_CAP; i++) {
        const JnEdgeCount* e = &jn_edges[i];
        if (e->callee < 0 || e->weight < least) continue;
        int32_t caller = e->caller == owner ? v->root : e->caller;
        v->edges[v->edge_count++] = (JnEdge){jn_sym_function_name(caller), jn_sym_function_name(e->callee),
                                             (uint32_t)(e->weight / jn_total * 10000)};
    }
}

static int jn_jit_request(int32_t root) {
    pthread_mutex_lock(&jn_code_lock);
    int32_t index = jn_version_new(root);
    pthread_mutex_unlock(&jn_code_lock);
    if (index < 0) return 0;
    JnVersion* v = &jn_versions[index];
    v->counting = jn_jit_config.prof == JN_PROF_COUNTERS;
    jn_version_edges(v);
    jn_attempts[root]++;
    return jn_jit_enqueue(index);
}

/* The method is hot, but nothing calls it: the time goes into a loop that runs all along. */
static void jn_jit_request_loops(int32_t method) {
    int32_t entries[16];
    int n = 0;
    jn_attempts[method] = 255;
    pthread_mutex_lock(&jn_code_lock);
    for (size_t i = 0; i < jn_loop_count && n < 16; i++) {
        const JnLoop* l = &jn_loops[i];
        uint32_t size;
        if (l->patch < 0 && l->current && l->position >= 0 && l->method == jn_sym_address(method)
            && jn_version_of[l->position] == 0 && jn_can_compile(l->position, &size)) entries[n++] = l->position;
    }
    pthread_mutex_unlock(&jn_code_lock);
    for (int i = 0; i < n; i++) jn_jit_request(entries[i]);
}

static void jn_jit_check_versions(void) {
    uint64_t now = jn_jit_now();
    for (int32_t i = 0; i < jn_version_count; i++) {
        JnVersion* v = &jn_versions[i];
        if (v->roots != NULL) continue;
        int state = __atomic_load_n(&v->state, __ATOMIC_ACQUIRE);
        if (state == JN_V_COUNTING && now >= v->ready_ns) {
            uint64_t calls = v->counters[0];
            for (size_t k = 1; k < v->count_words && calls < 1000; k++) calls += v->counters[k];
            if (calls < 1000 && now < v->installed_ns + 10 * jn_jit_config.profile_time) continue;
            uint64_t* counts = malloc(v->count_words * 8);
            pthread_mutex_lock(&jn_code_lock);
            int32_t next = counts != NULL && calls >= 1000 ? jn_version_new(v->root) : -1;
            if (next >= 0) {
                memcpy(counts, v->counters, v->count_words * 8);
                JnVersion* t2 = &jn_versions[next];
                t2->edges = v->edges;
                t2->edge_count = v->edge_count;
                t2->counters = counts;
                t2->count_words = v->count_words;
                v->ready_ns = UINT64_MAX;
            } else {
                jn_version_roll_back(v, "it is not called any more");
                free(counts);
            }
            pthread_mutex_unlock(&jn_code_lock);
            if (next >= 0) jn_jit_enqueue(next);
            else jn_jit_request_loops(v->root);
            continue;
        }
        if (state != JN_V_ACTIVE || jn_version_of[v->root] - 1 != i) continue;
        uint64_t guards = v->hits + v->misses;
        if (guards > 10000 && (double)v->misses > (double)guards * jn_jit_config.miss_ratio) {
            char why[80];
            snprintf(why, sizeof(why), "%.0f%% of its guesses miss", 100.0 * (double)v->misses / (double)guards);
            pthread_mutex_lock(&jn_code_lock);
            jn_version_roll_back(v, why);
            pthread_mutex_unlock(&jn_code_lock);
            continue;
        }
        v->hits /= 2;
        v->misses /= 2;
        if (v->checked) continue;
        uint64_t seen, entered;
        if (v->from_trace == 0) {
            /* The traces up to now are the old code; a few may belong to the first new calls. */
            v->share_before = jn_version_share(v, 0, &seen, &entered);
            v->from_trace = jn_trace_count + 1;
            continue;
        }
        double share = jn_version_share(v, v->from_trace, &seen, &entered);
        if (seen < 1000) continue;
        double noise = 2 * sqrt((share + 0.001) / (double)seen);
        v->checked = 1;
        if (entered == 0 && share > jn_jit_config.threshold) {
            /* Only a loop that started before is hot: its frame stays on the old code. */
            pthread_mutex_lock(&jn_code_lock);
            jn_version_roll_back(v, "it is hot, but not called again");
            pthread_mutex_unlock(&jn_code_lock);
            jn_jit_request_loops(v->root);
            continue;
        }
        jn_jit_log(2, "share      %s: %.1f%% -> %.1f%%", jn_sym_function_name(v->root), 100 * v->share_before, 100 * share);
        if (share > v->share_before * 1.15 + noise) {
            pthread_mutex_lock(&jn_code_lock);
            jn_version_roll_back(v, "it became slower");
            pthread_mutex_unlock(&jn_code_lock);
            jn_attempts[v->root] = 255;
        }
    }
}

static int jn_compare_self(const void* a, const void* b) {
    float x = jn_self[*(const int32_t*)a], y = jn_self[*(const int32_t*)b];
    return x < y ? 1 : x > y ? -1 : 0;
}

/* Returns the number of new requests. */
static int jn_jit_decide(void) {
    if (jn_total < 100) return 0;
    int32_t hot[256];
    int n = 0, requests = 0;
    for (uint32_t i = 0; i < jn_sym_function_count && n < 256; i++) {
        if (jn_self[i] >= jn_total * jn_jit_config.threshold) hot[n++] = (int32_t)i;
    }
    qsort(hot, (size_t)n, sizeof(int32_t), jn_compare_self);
    for (int i = 0; i < n; i++) {
        jn_jit_log(3, "hot        %5.1f%%  %s", 100.0 * jn_self[hot[i]] / jn_total, jn_sym_function_name(hot[i]));
        if ((uint32_t)jn_jit_active + (uint32_t)requests >= jn_jit_config.max_patches) break;
        int32_t root = jn_choose_root(hot[i]);
        uint32_t size;
        if (!jn_can_compile(root, &size)) continue;
        int busy = 0;
        for (int32_t k = 0; k < jn_version_count; k++) {
            int state = __atomic_load_n(&jn_versions[k].state, __ATOMIC_ACQUIRE);
            busy |= jn_versions[k].root == root && (state == JN_V_QUEUED || state == JN_V_COUNTING);
        }
        if (busy || (jn_version_of[root] != 0 && !jn_worth_again(root))) continue;
        requests += jn_jit_request(root);
    }
    return requests;
}

/* ---------------------------------------------------------------- regions */

/* Loads the finished parts, connects the calls between them and only then lets the program in: until
 * then nobody runs this code, so it can still be changed. */
static int jn_region_install(int32_t first, int32_t last, int early) {
    static JnLoad load;
    JnCalls calls = {0};
    int loaded = 0;
    uint64_t from = 0, to = 0;
    size_t need = 0;
    pthread_mutex_lock(&jn_code_lock);
    for (int32_t k = first; k < last; k++) if (jn_versions[k].state == JN_V_BUILT) need += jn_versions[k].object_size;
    if (need == 0) goto done;
    /* On huge pages one entry of the instruction TLB covers it all. They need whole pages of equal rights.
     * Only the final code runs long enough for that. */
    const int final = !early && !jn_versions[first].counting;
    const uintptr_t page = final ? 2u << 20 : JN_PAGE;
    uintptr_t area = ((uintptr_t)jn_code_arena + jn_code_text + page - 1) & ~(page - 1);
    size_t area_size = (need + page - 1) & ~(page - 1);
    if (area - (uintptr_t)jn_code_arena + area_size + page > jn_code_free() + jn_code_text
        || !jn_arena_commit((char*)area - JN_CODE_FRONT, area_size + JN_CODE_FRONT) || !jn_code_protect((void*)area, area_size, PROT_READ | PROT_WRITE | PROT_EXEC)) {
        jn_jit_log(1, "no code    for the region: the code arena is full (JN_JIT_ARENA)");
        __atomic_store_n(&jn_jit_stopping, 1, __ATOMIC_RELEASE);
        loaded = -1;
        for (int32_t k = first; k < last; k++) {
            JnVersion* v = &jn_versions[k];
            if (v->state != JN_V_BUILT) continue;
            free(v->object);
            v->object = NULL;
            v->state = JN_V_DROPPED;
        }
        goto done;
    }
    if (final && jn_huge_pages()) jn_pages_huge((void*)area, area_size);
    const int tables = final ? jn_tables_open() : -1;
    jn_code_text = area - (uintptr_t)jn_code_arena;
    for (int32_t k = first; k < last; k++) {
        JnVersion* v = &jn_versions[k];
        if (v->state != JN_V_BUILT) continue;
        if (v->counting) {
            v->counters = jn_arena_data(v->count_words * 8 + 8, 64);
            if (v->counters != NULL) memset(v->counters, 0, v->count_words * 8 + 8);
        }
        memset(&load, 0, sizeof(load));
        load.patch = k;
        load.calls = &calls;
        load.counters = v->counting ? (uint64_t)(uintptr_t)v->counters : 0;
        uint32_t ranges = jn_code_range_count;
        int ok = (!v->counting || v->counters != NULL) && jn_code_load(v->object, v->object_size, &load);
        free(v->object);
        v->object = NULL;
        if (!ok) {
            jn_jit_log(1, "no code    for a region of %u functions: %s", v->root_count, load.error);
            v->state = JN_V_DROPPED;
            continue;
        }
        if (from == 0) from = load.text;
        to = load.text + load.text_size;
        v->target = load.text;
        v->text_end = to;
        for (uint32_t i = ranges; i < jn_code_range_count; i++) {
            const JnCodeRange* r = &jn_code_ranges[i];
            int32_t at = r->origin ? jn_sym_at(r->origin) : -1;
            if (at >= 0 && !jn_range_is_rest(r->name) && jn_version_has_root(v, at)) jn_newest[at] = r->start;
        }
        for (uint32_t i = 0; v->counting && i < v->root_count; i++) {
            if (jn_newest[v->roots[i]] == 0) jn_attempts[v->roots[i]] = 255;    /* its bitcode cannot be used here */
        }
        loaded++;
    }
    if (from != 0) {
        for (size_t i = 0; i < calls.count; i++) {
            const JnCall* call = &calls.list[i];
            uint32_t target = jn_newest[call->callee];
            /* The parts of the counting step before this one go away, final ones stay. */
            if (target == 0 || (jn_versions[first].counting && (target < from || target >= to)) || call->at < from || call->at >= to) continue;
            if (call->compared && tables < 0) continue;
            /* This code has never run. A call that cannot reach the place keeps its way through the entry. */
            if (!call->compared) target = jn_cpu_call_entry((const char*)(uintptr_t)target, target);
            jn_cpu_fix((char*)(uintptr_t)call->at, call->at, call->fix, (int64_t)target + call->addend);
        }
        jn_code_sync();
    }
    if (final && jn_huge_pages()) jn_huge_now(area, (to + page - 1) & ~(page - 1));
    jn_code_protect((void*)area, area_size, PROT_READ | PROT_EXEC);
    free(calls.list);
    for (int32_t k = first; k < last; k++) {
        JnVersion* v = &jn_versions[k];
        if (v->state != JN_V_BUILT) continue;
        uint32_t switched = 0;
        for (uint32_t i = 0; i < v->root_count; i++) {
            int32_t root = v->roots[i];
            uint32_t target = jn_newest[root];
            if (target < v->target || target < from) continue;
            if (tables >= 0) jn_direct[root] = target;
            if (!jn_code_replaceable(jn_sym_address(root)) || !jn_code_switch(root, target)) {
                jn_jit_log(2, "no entry   %s", jn_sym_function_name(root));
                continue;
            }
            jn_jit_active += jn_version_of[root] == 0;
            jn_version_of[root] = k + 1;
            switched++;
        }
        v->installed_ns = jn_jit_now();
        v->state = v->counting ? JN_V_COUNTING : JN_V_ACTIVE;
        jn_jit_log(1, "installed  %u of %u functions", switched, v->root_count);
    }
    if (tables >= 0) {
        jn_tables_update(tables);
        jn_pages_close(tables);
        jn_jit_log(1, "tables     %zu places lead straight to new code", jn_table_slot_count);
    }
    jn_loops_update();
done:
    pthread_mutex_unlock(&jn_code_lock);
    return loaded;
}

/* The functions of the C runtime have no entry that can be switched, but the region calls its own copy. */
static int jn_region_can(int32_t i, uint32_t* size) {
    uint32_t unit;
    uint64_t address = jn_sym_address(i);
    if (jn_attempts[i] >= 2 || jn_newest[i] != 0 || jn_entries[i].generation != 0 || jn_loop_method(address) != 0
        || jn_sym_local(jn_sym_functions[i])
        || !jn_host_find_function(jn_sym_function_name(i), &unit, size)) return 0;
    if (*size <= 1) *size = 150;    /* C code: not known */
    if (*size > 20000) return 0;    /* a table of all methods or the like: building it takes longer than all others */
    return 1;
}

/* Cuts the list into parts and queues a compile for each. */
static int jn_region_request(const int32_t* list, const uint32_t* sizes, size_t n, int counting, const void* profile) {
    jn_region.first = jn_version_count;
    for (size_t from = 0; from < n;) {
        size_t to = from, size = 0;
        while (to < n && (to == from || size + sizes[to] <= jn_jit_config.region_size)) size += sizes[to++];
        pthread_mutex_lock(&jn_code_lock);
        int32_t index = jn_version_new(list[from]);
        pthread_mutex_unlock(&jn_code_lock);
        int32_t* roots = index >= 0 ? malloc(2 * (to - from) * sizeof(int32_t)) : NULL;
        if (roots == NULL) break;
        memcpy(roots, list + from, (to - from) * sizeof(int32_t));
        memcpy(roots + (to - from), list + from, (to - from) * sizeof(int32_t));
        qsort(roots, to - from, sizeof(int32_t), jn_compare_positions);
        JnVersion* v = &jn_versions[index];
        v->counting = counting;
        v->profile = profile;
        v->roots = roots;
        v->order = roots + (to - from);
        v->root_count = (uint32_t)(to - from);
        if (!jn_jit_enqueue(index)) v->state = JN_V_DROPPED;
        from = to;
    }
    jn_region.last = jn_version_count;
    return jn_region.last - jn_region.first;
}

typedef struct {
    int32_t  function;
    uint32_t size;
    uint64_t weight;
} JnRegionItem;

static int jn_compare_weight(const void* a, const void* b) {
    uint64_t x = ((const JnRegionItem*)a)->weight, y = ((const JnRegionItem*)b)->weight;
    return x < y ? 1 : x > y ? -1 : 0;
}

typedef struct {
    int32_t   n;
    int32_t*  at;       /* place in items + 1, by position */
    int32_t*  caller;   /* place of the one that calls it most */
    uint64_t* best;
} JnRegionCallers;

static int32_t jn_region_position(const char* name) {
    uint32_t symbol = strchr(name, '@') == NULL ? jn_sym_find(name, NULL, JN_SYM_FUNCTION) : 0;
    return symbol ? jn_sym_at(jn_sym_value(symbol)) : -1;
}

static void jn_region_caller(void* to, const char* caller, const char* callee, uint64_t calls) {
    JnRegionCallers* c = to;
    int32_t b = jn_region_position(callee);
    if (b < 0 || c->at[b] == 0 || calls <= c->best[c->at[b] - 1]) return;
    int32_t a = jn_region_position(caller);
    if (a < 0 || c->at[a] == 0 || a == b) return;
    c->best[c->at[b] - 1] = calls;
    c->caller[c->at[b] - 1] = c->at[a] - 1;
}

/* Functions that call each other most come next to each other, the hottest groups first. */
static void jn_region_order(JnRegionItem* items, size_t n) {
    qsort(items, n, sizeof(*items), jn_compare_weight);
    int32_t* at = malloc((jn_sym_function_count + 1) * sizeof(int32_t));   /* place in items + 1 */
    int32_t* next = malloc((n + 1) * sizeof(int32_t));
    int32_t* group = malloc((n + 1) * sizeof(int32_t));                    /* first of the group */
    int32_t* tail = malloc((n + 1) * sizeof(int32_t));
    uint64_t* total = malloc((n + 1) * sizeof(uint64_t));
    uint64_t* best = calloc(n + 1, sizeof(uint64_t));
    int32_t* caller = malloc((n + 1) * sizeof(int32_t));
    JnRegionItem* sorted = malloc((n + 1) * sizeof(*sorted));
    if (at && next && group && tail && total && best && caller && sorted) {
        memset(at, 0, (jn_sym_function_count + 1) * sizeof(int32_t));
        for (size_t i = 0; i < n; i++) {
            at[items[i].function] = (int32_t)i + 1;
            next[i] = -1;
            group[i] = tail[i] = (int32_t)i;
            total[i] = items[i].size;
            caller[i] = -1;
        }
        JnRegionCallers callers = {(int32_t)n, at, caller, best};
        jn_llvm_profile_edges(jn_region.profile, jn_region_caller, &callers);
        for (size_t i = 0; i < n; i++) {
            if (caller[i] < 0) continue;
            int32_t to = group[caller[i]], mine = group[i];
            if (to == mine || total[to] + total[mine] > 4000) continue;    /* about the 2 to 4 pages that one TLB miss brings */
            next[tail[to]] = mine;
            tail[to] = tail[mine];
            total[to] += total[mine];
            for (int32_t k = mine; k >= 0; k = next[k]) group[k] = to;
        }
        size_t used = 0;
        for (size_t i = 0; i < n; i++) {
            if (group[i] != (int32_t)i) continue;
            for (int32_t k = (int32_t)i; k >= 0; k = next[k]) sorted[used++] = items[k];
        }
        if (used == n) memcpy(items, sorted, n * sizeof(*items));
    }
    free(at); free(next); free(group); free(tail); free(total); free(best); free(caller); free(sorted);
}

static int jn_region_start(JnRegionItem* items, size_t n, int counting) {
    int32_t* list = malloc((n + 1) * sizeof(int32_t));
    uint32_t* sizes = malloc((n + 1) * sizeof(uint32_t));
    int parts = 0;
    if (list != NULL && sizes != NULL) {
        for (size_t i = 0; i < n; i++) {
            list[i] = items[i].function;
            sizes[i] = items[i].size;
        }
        parts = jn_region_request(list, sizes, n, counting, jn_region.profile);
    }
    free(list);
    free(sizes);
    return parts;
}

static void jn_region_reset(uint32_t rest) {
    memset(jn_region.seen, 0, (jn_sym_function_count + 1) * sizeof(uint32_t));
    jn_region.samples = jn_region.before = 0;
    jn_region.busy = 0;
    jn_region.rest = rest;
    jn_region.stage = JN_REGION_LOOK;
    jn_region.widened = 0;
}

/* After a round that brought nothing. A program that is at its first hot places soon comes to others. */
static void jn_region_rest(void) { jn_region_reset(jn_region.hurry ? 15 : 30); }

/* Whether nearly all of the last samples are in a few places. Then few of them are enough to know what to build. */
#define JN_FEW_SAMPLES 80

static int jn_few_places(const uint32_t* at, uint32_t n) {
    uint32_t often = 0;
    for (uint32_t i = 0; i < n; i++) {
        uint32_t same = 0;
        for (uint32_t k = 0; k < n && same < 4; k++) same += at[i] == at[k];
        often += at[i] != 0 && same == 4;
    }
    return often * 10 >= n * 9;
}

static int jn_region_few(void) {
    uint32_t at[JN_FEW_SAMPLES];
    if (jn_region.samples < JN_FEW_SAMPLES || jn_trace_count < JN_FEW_SAMPLES) return 0;
    for (uint32_t i = 0; i < JN_FEW_SAMPLES; i++) {
        const JnTrace* t = &jn_traces[(jn_trace_count - 1 - i) % JN_TRACES];
        at[i] = (uint32_t)((t->n > 0 && t->at[0] >= 0 ? t->at[0] : t->n > 1 ? t->at[1] : -1) + 1);
    }
    return jn_few_places(at, JN_FEW_SAMPLES);
}

/* Short windows while such a program is at its first hot places, later and for all others the normal ones. */
static void jn_region_hurry(int on) {
    static uint64_t window, region_time;
    if (window == 0) {
        window = jn_jit_config.window;
        region_time = jn_jit_config.region_time;
    }
    jn_region.hurry = on;
    jn_jit_config.window = on && window > 20000000u ? 20000000u : window;
    jn_jit_config.region_time = on && region_time > 60000000u ? 60000000u : region_time;
}

/* New code calls other new code directly and has it inside, so what is built later stays apart from it: a part of
 * two lines that no caller takes in. While the whole set is small, it is built again together instead. */
#define JN_RESTARTS 4

static void jn_region_restart(void) {
    pthread_mutex_lock(&jn_code_lock);
    for (int32_t k = 0; k < jn_version_count; k++) {
        JnVersion* v = &jn_versions[k];
        if (v->roots != NULL && v->state == JN_V_ACTIVE) jn_version_drop(v, "the program went on to other places");
    }
    jn_loops_update();
    pthread_mutex_unlock(&jn_code_lock);
    jn_region.restarts++;
}

/* Whether much of the time goes into code that the new code knows nothing about. */
static int jn_region_moved(void) {
    uint64_t have = 0, wanted = 0;
    for (uint32_t i = 0; i < jn_sym_function_count; i++) {
        uint32_t size;
        if (jn_newest[i] != 0) have += jn_region.seen[i];
        else if (jn_region.seen[i] >= 2 && jn_region_can((int32_t)i, &size)) wanted += jn_region.seen[i];
    }
    return have > 0 && wanted * 3 > have;
}

static void jn_region_look(void) {
    uint64_t window = jn_region.samples - jn_region.before;
    jn_region.before = jn_region.samples;
    if (jn_region.rest > 0) {
        if (--jn_region.rest == 0) jn_region_reset(0);
        return;
    }
    /* A quarter of a processor: timers of the kernel tick at least every 10 ms. */
    if (jn_region.hurry && ++jn_region.looked > 150) {
        jn_region_hurry(0);
        return jn_region_reset(0);
    }
    if (window < (jn_jit_config.window / 1000000u) / 40 + (jn_region.hurry ? 1 : 10)) return jn_region_reset(0);
    if ((++jn_region.busy < 4 || jn_region.samples < 3000) && !jn_region_few()) return;
    size_t n = 0, cap = 8192;
    JnRegionItem* items = malloc(cap * sizeof(*items));
    uint64_t have = 0, wanted = 0;
    if (jn_region.hurry && jn_region_moved()) {
        if (jn_region.restarts < JN_RESTARTS) jn_region_restart();
        else jn_region_hurry(0);
    }
    for (uint32_t i = 0; items != NULL && i < jn_sym_function_count && n < cap; i++) {
        uint32_t size;
        if (jn_newest[i] != 0) have += jn_region.seen[i];
        if (jn_region.seen[i] < 2 || !jn_region_can((int32_t)i, &size)) continue;
        items[n++] = (JnRegionItem){(int32_t)i, size, jn_region.seen[i]};
        wanted += jn_region.seen[i];
    }
    jn_jit_log(1, "region     %zu functions from %llu samples, new share %.0f%%", n, (unsigned long long)jn_region.samples,
               100.0 * (double)wanted / (double)(wanted + have + 1));
    /* In the order of the program, so that neighbours come from the same unit. */
    /* What the first round missed is old code in many places of the program: rarely run, but slow to fetch. */
    int worth = n > 0 && wanted * (jn_region.hurry ? 3 : 30) > have;
    if (worth && jn_code_free() < jn_region.space + jn_region.space / 4) {
        /* Nothing in the arena is ever freed, and every reload can start a new round. */
        jn_jit_log(1, "the code arena is nearly full (JN_JIT_ARENA): no new code before a restart");
        __atomic_store_n(&jn_jit_stopping, 1, __ATOMIC_RELEASE);
        free(items);
        return;
    }
    jn_region.space_before = jn_code_text + jn_code_data;
    if (worth && jn_region_start(items, n, 1) > 0) {
        jn_region.stage = JN_REGION_BUILD_COUNTING;
        jn_region.counting_first = jn_region.first;
        jn_region.counting_last = jn_region.last;
    } else {
        jn_region_rest();
    }
    free(items);
}

static int jn_region_done(void) {
    for (int32_t k = jn_region.first; k < jn_region.last; k++) {
        if (__atomic_load_n(&jn_versions[k].state, __ATOMIC_ACQUIRE) == JN_V_QUEUED) return 0;
    }
    return 1;
}

static void jn_region_end_counting(const char* why) {
    pthread_mutex_lock(&jn_code_lock);
    for (int32_t k = jn_region.counting_first; k < jn_region.counting_last; k++) {
        JnVersion* v = &jn_versions[k];
        if (v->state == JN_V_COUNTING) jn_version_drop(v, why);
        free(v->layout);
        free(v->bitcode);
        v->layout = v->bitcode = NULL;
    }
    jn_loops_update();
    pthread_mutex_unlock(&jn_code_lock);
}

typedef struct {
    uint64_t* calls;     /* by position */
    uint64_t  total;
} JnRegionMissed;

static void jn_region_missed(void* to, const char* caller, const char* callee, uint64_t calls) {
    (void)caller;
    JnRegionMissed* m = to;
    m->total += calls;
    int32_t at = jn_region_position(callee);
    if (at >= 0 && jn_newest[at] == 0) m->calls[at] += calls;
}

/* The counters know every call that leaves the region, the samples only those that take long. */
static int jn_region_widen(void) {
    JnRegionMissed missed = {calloc(jn_sym_function_count + 1, sizeof(uint64_t)), 0};
    size_t n = 0, cap = 4096;
    JnRegionItem* items = malloc(cap * sizeof(*items));
    void* profile = jn_llvm_profile_new();
    int parts = 0;
    if (missed.calls != NULL && items != NULL) {
        for (int32_t k = jn_region.counting_first; k < jn_region.counting_last; k++) {
            JnVersion* v = &jn_versions[k];
            if (v->state == JN_V_COUNTING)
                jn_llvm_profile_add(profile, v->layout, v->layout_size, v->counters, v->count_words, NULL, 0);
        }
        jn_llvm_profile_edges(profile, jn_region_missed, &missed);
        for (uint32_t i = 0; i < jn_sym_function_count && n < cap; i++) {
            uint32_t size;
            if (missed.calls[i] * 400000 < missed.total || missed.calls[i] < 8 || !jn_region_can((int32_t)i, &size)) continue;
            items[n++] = (JnRegionItem){(int32_t)i, size, missed.calls[i]};
        }
        jn_jit_log(1, "region     %zu more functions that the counters saw", n);
        if (n >= 20) parts = jn_region_start(items, n, 1);
    }
    jn_llvm_profile_free(profile);
    jn_symbols_drop();
    free(missed.calls);
    free(items);
    return parts;
}

static void jn_region_finish_counting(void) {
    uint64_t calls = 0;
    if (jn_region.widened < 3 && jn_region_widen() > 0) {
        jn_region.widened++;
        jn_region.counting_last = jn_region.last;
        jn_region.stage = JN_REGION_BUILD_COUNTING;
        return;
    }
    jn_region.profile = jn_llvm_profile_new();
    size_t n = 0, cap = 0;
    for (int32_t k = jn_region.counting_first; k < jn_region.counting_last; k++) {
        JnVersion* v = &jn_versions[k];
        if (v->state != JN_V_COUNTING) continue;
        jn_llvm_profile_add(jn_region.profile, v->layout, v->layout_size, v->counters, v->count_words,
                            v->bitcode, v->bitcode_size);
        v->bitcode = NULL;
        cap += v->root_count;
    }
    jn_llvm_profile_finish(jn_region.profile);
    uint32_t reloads = __atomic_load_n(&jn_reload_count, __ATOMIC_ACQUIRE);
    if (jn_region.known != NULL && jn_region.known_reloads != reloads) {
        jn_llvm_profile_free(jn_region.known);
        jn_region.known = NULL;
    }
    jn_llvm_profile_join(jn_region.profile, jn_region.known,
                         (double)(jn_jit_now() + jn_jit_config.region_time - jn_region.ready_ns) / 1e9);
    jn_region.known_reloads = reloads;
    JnRegionItem* items = malloc((cap + 1) * sizeof(*items));
    for (int32_t k = jn_region.counting_first; items != NULL && k < jn_region.counting_last; k++) {
        JnVersion* v = &jn_versions[k];
        for (uint32_t i = 0; v->state == JN_V_COUNTING && i < v->root_count; i++) {
            uint32_t unit, size = 0;
            const char* name = jn_sym_function_name(v->roots[i]);
            uint64_t count = jn_llvm_profile_calls(jn_region.profile, name);
            /* It was on the stacks but nobody calls it, like the loop of a thread: new code would never be entered. */
            if (count == 0 && jn_attempts[v->roots[i]] < 2) jn_attempts[v->roots[i]]++;
            if (count == 0 || !jn_host_find_function(name, &unit, &size)) continue;
            calls += count;
            items[n++] = (JnRegionItem){v->roots[i], size <= 1 ? 150 : size, count};
        }
    }
    jn_jit_log(1, "counted    %llu calls of %zu functions", (unsigned long long)calls, n);
    /* Counting is slow, so the program runs its old code until the final one is there. */
    jn_region_end_counting("it has counted enough");
    if (items != NULL) jn_region_order(items, n);
    if (n > 0 && jn_region_start(items, n, 0) > 0) jn_region.stage = JN_REGION_BUILD_FINAL;
    else {
        jn_region.known = jn_region.profile;
        jn_region.profile = NULL;
        jn_region_rest();
    }
    free(items);
}

/* The hottest parts are built first and need not wait for the others. Later all of them are loaded once more,
 * next to each other and with direct calls in both directions; then these copies are not entered any more. */
static void jn_region_install_early(void) {
    int32_t first = jn_version_count;
    pthread_mutex_lock(&jn_code_lock);
    for (int32_t k = jn_region.first; k < jn_region.last; k++) {
        JnVersion* from = &jn_versions[k];
        if (__atomic_load_n(&from->state, __ATOMIC_ACQUIRE) != JN_V_BUILT || from->early) continue;
        int32_t index = jn_version_new(from->root);
        if (index < 0) break;
        from->early = 1;
        JnVersion* v = &jn_versions[index];
        v->state = JN_V_DROPPED;
        v->roots = malloc(from->root_count * sizeof(int32_t));
        v->inside = malloc((from->inside_count + 1) * sizeof(int32_t));
        v->object = malloc(from->object_size);
        if (v->roots == NULL || v->inside == NULL || v->object == NULL) {
            free(v->object);
            v->object = NULL;
            continue;
        }
        memcpy(v->roots, from->roots, from->root_count * sizeof(int32_t));
        memcpy(v->inside, from->inside, from->inside_count * sizeof(int32_t));
        memcpy(v->object, from->object, from->object_size);
        v->root_count = from->root_count;
        v->inside_count = from->inside_count;
        v->object_size = from->object_size;
        v->state = JN_V_BUILT;
    }
    pthread_mutex_unlock(&jn_code_lock);
    if (jn_version_count == first) return;
    if (jn_region.early_last == 0) jn_region.early_first = first;
    jn_region_install(first, jn_version_count, 1);
    jn_region.early_last = jn_version_count;
}

static void jn_region_end_early(void) {
    pthread_mutex_lock(&jn_code_lock);
    for (int32_t k = jn_region.early_first; k < jn_region.early_last; k++) {
        if (jn_versions[k].state == JN_V_ACTIVE) jn_version_drop(&jn_versions[k], "all parts are there now");
    }
    jn_region.early_first = jn_region.early_last = 0;
    jn_loops_update();
    pthread_mutex_unlock(&jn_code_lock);
}

/* A program with little work needs longer until rare paths can be told from cold ones. */
static int jn_region_counted_enough(void) {
    uint64_t now = jn_jit_now(), sum = 0;
    if (now < jn_region.ready_ns) return 0;
    if (now >= jn_region.ready_ns + 20 * jn_jit_config.region_time) return 1;
    for (int32_t k = jn_region.counting_first; k < jn_region.counting_last; k++) {
        const JnVersion* v = &jn_versions[k];
        for (size_t i = 0; v->state == JN_V_COUNTING && i < v->count_words && sum < 20000000; i++) sum += v->counters[i] >> 48 ? 0 : v->counters[i];
    }
    /* Or it works, but never comes here: the loop of a thread, which it entered long ago. */
    return sum >= 20000000 || (sum == 0 && jn_process_work() - jn_region.work_before > (jn_region.hurry ? 1 : 3) * jn_jit_config.region_time);
}

/* Where the counters never saw null, the code reads without a test, and a null there is found by a fault. When nulls are
 * common there by now, all parts are built once more from the same counts, with the tests. They call each other directly,
 * so they can only be replaced together. */
static void jn_region_nulls(void) {
    uint32_t seen = __atomic_load_n(&jn_code_nulls, __ATOMIC_RELAXED), now = seen - jn_region.nulls;
    jn_region.nulls = seen;
    jn_region.null_windows = now > JN_NULLS_PER_WINDOW ? jn_region.null_windows + 1 : 0;
    if (jn_region.null_windows < 3 || jn_region.stage != JN_REGION_LOOK || jn_region.null_rounds >= JN_NULL_ROUNDS
        || jn_region.known == NULL || jn_region.known_reloads != __atomic_load_n(&jn_reload_count, __ATOMIC_ACQUIRE)) return;
    size_t n = 0, cap = 0, text = 0;
    int found = 0;    /* not in code of a hot reload: that is no part here */
    if (jn_meets_null == NULL) jn_meets_null = calloc(jn_sym_function_count + 1, 1);
    for (int32_t k = 0; k < jn_version_count; k++) {
        const JnVersion* v = &jn_versions[k];
        if (v->roots == NULL || v->state != JN_V_ACTIVE) continue;
        cap += v->root_count;
        text += v->text_end - v->target;
        for (uint32_t i = 0; jn_meets_null != NULL && i < JN_NULL_PLACES; i++) {
            uint32_t pc = __atomic_load_n(&jn_code_null_at[i], __ATOMIC_RELAXED);
            if (pc < v->target || pc >= v->text_end) continue;
            found = 1;
            const JnCodeRange* r = jn_code_range(pc);
            int32_t at = r != NULL && r->origin ? jn_sym_at(r->origin) : -1;
            if (at >= 0 && jn_version_has_root(v, at)) jn_meets_null[at] = 1;
            else for (uint32_t j = 0; j < v->root_count; j++) jn_meets_null[v->roots[j]] = 1;
        }
    }
    JnRegionItem* items = found && 3 * text < jn_code_free() ? malloc((cap + 1) * sizeof(*items)) : NULL;
    for (int32_t k = 0; items != NULL && k < jn_version_count; k++) {
        const JnVersion* v = &jn_versions[k];
        for (uint32_t i = 0; v->roots != NULL && v->state == JN_V_ACTIVE && i < v->root_count; i++) {
            uint32_t unit, size = 0;
            const char* name = jn_sym_function_name(v->roots[i]);
            uint64_t count = jn_llvm_profile_calls(jn_region.known, name);
            /* Two rounds can have the same function: only one of them leads. */
            if (jn_version_of[v->roots[i]] != k + 1 && (jn_newest[v->roots[i]] < v->target || jn_newest[v->roots[i]] >= v->text_end)) continue;
            if (!jn_host_find_function(name, &unit, &size)) continue;
            items[n++] = (JnRegionItem){v->roots[i], size <= 1 ? 150 : size, count};
        }
    }
    jn_region.null_windows = 0;
    if (!found) return;
    jn_region.null_rounds++;
    jn_region.profile = jn_region.known;
    jn_region.known = NULL;
    jn_region.space_before = jn_code_text + jn_code_data;
    if (items != NULL) jn_region_order(items, n);
    if (n > 0 && jn_region_start(items, n, 0) > 0) {
        jn_jit_log(1, "nulls      %u in a second: %zu functions are built again with tests for them", now, n);
        jn_region.replaced_last = jn_region.first;
        jn_region.stage = JN_REGION_BUILD_FINAL;
    } else {
        jn_region.known = jn_region.profile;
        jn_region.profile = NULL;
    }
    free(items);
}

/* The code from before jn_region_nulls. A part that did not get new code stays. */
static void jn_region_end_replaced(void) {
    pthread_mutex_lock(&jn_code_lock);
    for (int32_t k = 0; k < jn_region.replaced_last; k++) {
        JnVersion* v = &jn_versions[k];
        int used = v->roots == NULL || v->state != JN_V_ACTIVE;
        for (uint32_t i = 0; i < v->root_count && !used; i++) used = jn_newest[v->roots[i]] >= v->target && jn_newest[v->roots[i]] < v->text_end;
        if (!used) jn_version_drop(v, "its nulls are tested now");
    }
    jn_region.replaced_last = 0;
    jn_loops_update();
    pthread_mutex_unlock(&jn_code_lock);
}

static void jn_region_step(void) {
    switch (jn_region.stage) {
        case JN_REGION_LOOK:
            jn_region_look();
            break;
        case JN_REGION_BUILD_COUNTING:
            if (!jn_region_done()) break;
            if (jn_region_install(jn_region.first, jn_region.last, 0) <= 0 && jn_region.widened == 0) {
                jn_region_rest();
                break;
            }
            /* All of them count the same time. */
            for (int32_t k = jn_region.counting_first; k < jn_region.counting_last; k++) {
                if (jn_versions[k].state == JN_V_COUNTING) memset(jn_versions[k].counters, 0, jn_versions[k].count_words * 8);
            }
            jn_region.ready_ns = jn_jit_now() + jn_jit_config.region_time;
            jn_region.work_before = jn_process_work();
            jn_region.stage = JN_REGION_COUNT;
            break;
        case JN_REGION_COUNT:
            if (jn_region_counted_enough()) jn_region_finish_counting();
            break;
        case JN_REGION_BUILD_FINAL:
            if (!jn_region_done()) {
                jn_region_install_early();
                break;
            }
            /* Without space for them side by side, the parts stay where they are. */
            if (jn_region_install(jn_region.first, jn_region.last, 0) >= 0) {
                jn_region_end_early();
                if (jn_region.replaced_last > 0) jn_region_end_replaced();
                jn_jit_log(1, "the final code replaces the old one");
            }
            jn_region.space = jn_code_text + jn_code_data - jn_region.space_before;
            jn_region.known = jn_region.profile;
            jn_region.profile = NULL;
            jn_llvm_drop_cache();
            jn_symbols_drop();
            jn_bitcode_drop();
            // Learning read far more of the program than its new code needs.
            __jnative_release_startup_memory();
            jn_region.rounds++;
            jn_region.looked = 0;
            jn_region_reset(jn_region.hurry ? 15 : 10);
            break;
    }
}

/* Hot reload replaced functions: versions with an old body inside go back to the program text. Calls
 * "old" for the code of each of them, because a frame may still run it. The caller holds jn_code_lock. */
static void jn_jit_forget(const int32_t* replaced, size_t count, void (*old)(const JnVersion*)) {
    __atomic_add_fetch(&jn_reload_count, 1, __ATOMIC_ACQ_REL);
    if (jn_attempts == NULL) return;
    /* The parts of a region call each other directly, so they can only go together. */
    int region = 0;
    for (int32_t i = 0; i < jn_version_count && !region; i++) {
        for (size_t k = 0; jn_versions[i].roots != NULL && jn_versions[i].target != 0 && k < count && !region; k++) {
            region = jn_version_has(&jn_versions[i], replaced[k]);
        }
    }
    for (int32_t i = 0; i < jn_version_count; i++) {
        JnVersion* v = &jn_versions[i];
        if (v->state == JN_V_BUILT) {
            /* Built from the old source and not loaded yet. */
            free(v->object);
            v->object = NULL;
            v->state = JN_V_DROPPED;
        }
        if (v->target == 0) continue;
        int stale = region && v->roots != NULL;
        for (size_t k = 0; k < count && !stale; k++) stale = jn_version_has(v, replaced[k]);
        if (!stale) continue;
        if (v->state == JN_V_ACTIVE || v->state == JN_V_COUNTING) jn_version_drop(v, "its source was reloaded");
        old(v);
    }
    for (size_t k = 0; k < count; k++) jn_attempts[replaced[k]] = 0;
}

static void jn_jit_overlay(const char* name, const char* bitcode, size_t size, uint32_t unit) {
    JnOverlay* o = calloc(1, sizeof(*o));
    if (o == NULL) return;
    *o = (JnOverlay){jn_overlays, jn_name_hash(name, strlen(name)), JN_OVERLAY_UNIT + unit, 1, bitcode, size};
    __atomic_store_n(&jn_overlays, o, __ATOMIC_RELEASE);
}

/* A program that hardly works needs no better code, and should not pay for the tables of the JIT. */
static void jn_jit_wait_for_work(void) {
    uint64_t before;
    do {
        before = jn_process_work();
        jn_jit_sleep(jn_jit_config.window);
    } while (jn_process_work() - before < jn_jit_config.window / 8);
}

static int jn_prof_begin(void) {
    static int begun;
    if (begun) return 1;
    begun = 1;
    if (jn_jit_config.prof == JN_PROF_LBR) {
        if (jn_prof_has_branches()) return jn_get_text_range(&jn_prof_text_low, &jn_prof_text_high);
        jn_jit_log(0, "JN_PROF=lbr: no branch records here (%s), using sample", strerror(errno));
        jn_jit_config.prof = JN_PROF_SAMPLE;
    }
    return jn_prof_start(jn_env_duration("JN_PROF_INTERVAL", 1));
}

static struct {
    JnSample* kept;
    uint32_t  n;
} jn_early;

static void jn_early_take(JnRing* ring, const JnSample* s) {
    (void)ring;
    jn_early.kept[jn_early.n++ % JN_TRACES] = *s;
}

static void jn_early_drop(JnRing* ring, const JnSample* s) {
    (void)ring;
    (void)s;
}

/* A program that has worked for some time in a few places will go on, and needs no further windows: 1 when the last
 * samples are in a few pages of the code. Earlier is no use: the tables and the version that counts cost a program
 * that soon ends more than it gains. */
static int jn_jit_look_early(void) {
    uint64_t step = 50000000u, until = jn_jit_epoch_ns + jn_jit_config.delay;
    if (!jn_jit_config.regions || jn_jit_config.prof != JN_PROF_SAMPLE || jn_jit_config.delay < 4 * step) return 0;
    jn_early.kept = malloc(JN_TRACES * sizeof(JnSample));
    jn_jit_sleep(jn_jit_config.delay / 4 * 3);
    if (jn_early.kept == NULL || !jn_prof_begin()) return 0;
    while (jn_jit_now() < until) {
        uint64_t before = jn_process_work();
        uint32_t had = jn_early.n, at[JN_FEW_SAMPLES];
        jn_prof_threads(0);
        jn_jit_sleep(step);
        jn_prof_drain(jn_early_take);
        if (jn_process_work() - before < step / 2) jn_early.n = 0;
        if (jn_early.n < JN_FEW_SAMPLES || jn_early.n == had) continue;
        for (uint32_t i = 0; i < JN_FEW_SAMPLES; i++) {
            const JnSample* s = &jn_early.kept[(jn_early.n - 1 - i) % JN_TRACES];
            at[i] = (s->pc[0] == 0 && s->n > 1 ? s->pc[1] : s->pc[0]) >> 12;
        }
        if (jn_few_places(at, JN_FEW_SAMPLES)) return 1;
    }
    return 0;
}

static void* jn_jit_main(void* unused) {
    (void)unused;
    jn_jit_thread = 1;
    jn_thread_name("jn-jit");
    jn_jit_epoch_ns = jn_jit_now();
    int cached = jn_jit_config.cache[0] != '\0';
    int early = !cached && jn_jit_look_early();
    if (!cached && !early) {
        uint64_t passed = jn_jit_now() - jn_jit_epoch_ns;
        if (passed < jn_jit_config.delay) jn_jit_sleep(jn_jit_config.delay - passed);
        jn_jit_wait_for_work();
    }
    const char* asked = getenv("JN_JIT");
    pthread_mutex_lock(&jn_code_lock);
    int ready = jn_code_start((asked != NULL && asked[0] != '\0') || jn_jit_config.log > 0);
    pthread_mutex_unlock(&jn_code_lock);
    if (!ready) {
        jn_prof_stop();
        return NULL;
    }
    size_t functions = jn_sym_function_count + 1;
    jn_version_of = calloc(functions, sizeof(int32_t));
    jn_attempts = calloc(functions, 1);
    jn_self = calloc(functions, sizeof(float));
    jn_traces = malloc(JN_TRACES * sizeof(JnTrace));
    jn_edges = malloc(JN_EDGE_CAP * sizeof(JnEdgeCount));
    jn_newest = calloc(functions, sizeof(uint32_t));
    if (jn_jit_config.regions) jn_region.seen = calloc(functions, sizeof(uint32_t));
    if (!jn_newest || !jn_version_of || !jn_attempts || !jn_self || !jn_traces || !jn_edges) return NULL;
    for (uint32_t i = 0; i < JN_EDGE_CAP; i++) jn_edges[i].callee = -1;
    if (cached) jn_cache_load();
    if (jn_jit_config.mode == JN_JIT_CACHE_ONLY || jn_jit_config.prof == JN_PROF_OFF) return NULL;

    if (cached) {
        jn_jit_sleep(jn_jit_config.delay);
        jn_jit_wait_for_work();
    }
    if (!jn_jit_llvm_start() || !jn_prof_begin()) return NULL;
    for (int i = 0; i < jn_jit_config.threads; i++) if (!jn_service_thread(jn_jit_worker)) break;

    int lbr = jn_jit_config.prof == JN_PROF_LBR, quiet = 0;
    if (early) {
        JnRing none = {.fd = -1, .last_patch = -1};
        uint32_t n = jn_early.n < JN_TRACES ? jn_early.n : JN_TRACES;
        for (uint32_t i = jn_early.n - n; i != jn_early.n; i++) jn_profile_take(&none, &jn_early.kept[i % JN_TRACES]);
        jn_jit_log(1, "early      %u samples are in a few places", n);
        jn_region_hurry(1);
        jn_region_look();
    } else {
        /* What ran while the program started says nothing about its work. */
        jn_prof_drain(jn_early_drop);
    }
    free(jn_early.kept);
    for (;;) {
        uint64_t step = jn_jit_config.window < 200000000u ? jn_jit_config.window : 200000000u;
        for (uint64_t slept = 0; slept < jn_jit_config.window; slept += step) {
            jn_prof_threads(lbr);
            jn_jit_sleep(step);
            jn_prof_drain(jn_profile_take);
        }
        jn_jit_check_versions();
        if (jn_region.seen != NULL && !jn_jit_stopping) {
            jn_region_nulls();
            jn_region_step();
            jn_profile_decay();
            continue;
        }
        if (__atomic_load_n(&jn_jit_stopping, __ATOMIC_ACQUIRE)) {
            pthread_mutex_lock(&jn_code_lock);
            for (int32_t i = 0; i < jn_version_count; i++) {
                if (jn_versions[i].state == JN_V_COUNTING) jn_version_roll_back(&jn_versions[i], "no optimized version follows");
            }
            pthread_mutex_unlock(&jn_code_lock);
            jn_prof_stop();
            return NULL;
        }
        quiet = jn_jit_decide() > 0 ? 0 : quiet + 1;
        jn_profile_decay();
        if (quiet >= 20) {
            /* Nothing left to improve: look again from time to time, without a cost in between. */
            jn_prof_stop();
            jn_jit_sleep(9 * jn_jit_config.window);
            quiet = 15;
        }
    }
    return NULL;
}

static void jn_jit_configure(void) {
    static const char* const modes[] = {"on", "off", "cache-only", NULL};
    static const char* const profiles[] = {"sample", "off", "lbr", "counters", NULL};
    static const char* const levels[] = {"O3", "O2", "3", "2", NULL};
    jn_jit_config.mode = jn_env_choice("JN_JIT", modes);
    if (jn_jit_config.mode == JN_JIT_OFF) return;
    jn_jit_config.prof = jn_env_choice("JN_PROF", profiles);
    jn_jit_config.opt = jn_env_choice("JN_JIT_OPT", levels) % 2 ? 2 : 3;
    int processors = jn_processors();
    jn_jit_config.threads = (int)jn_env_count("JN_JIT_THREADS", (uint64_t)(processors > 4 ? 4 : processors));
    if (jn_jit_config.threads < 1) jn_jit_config.threads = 1;
    if (jn_jit_config.threads > 64) jn_jit_config.threads = 64;
    jn_jit_config.log = (int)jn_env_count("JN_JIT_LOG", 0);
    jn_jit_config.delay = jn_env_duration("JN_JIT_DELAY", 2000);
    jn_jit_config.window = jn_env_duration("JN_JIT_WINDOW", 1000);
    if (jn_jit_config.window < 10000000u) jn_jit_config.window = 10000000u;
    jn_jit_config.profile_time = jn_env_duration("JN_JIT_PROFILE_TIME", 500);
    jn_jit_config.memory = jn_env_size("JN_JIT_MEM", 256u << 20);
    jn_jit_config.threshold = jn_env_percent("JN_JIT_THRESHOLD", 0.02);
    jn_jit_config.edge = jn_env_percent("JN_JIT_EDGE_THRESHOLD", 0.01);
    jn_jit_config.miss_ratio = jn_env_percent("JN_JIT_MISS_RATIO", 0.10);
    jn_jit_config.inline_size = (uint32_t)jn_env_count("JN_JIT_INLINE_SIZE", 600);
    static const char* const switches[] = {"on", "off", NULL};
    jn_jit_config.regions = jn_env_choice("JN_JIT_REGIONS", switches) == 0;
    jn_jit_config.region_size = (uint32_t)jn_env_count("JN_JIT_REGION_SIZE", 40000);
    jn_jit_config.region_time = jn_env_duration("JN_JIT_REGION_TIME", 1000);
    jn_jit_config.max_patches = (uint32_t)jn_env_count("JN_JIT_MAX_PATCHES", 256);
    const char* cache = getenv("JN_JIT_CACHE");
    snprintf(jn_jit_config.cache, sizeof(jn_jit_config.cache), "%s", cache ? cache : "");
}

static void jn_jit_start(void) {
    jn_jit_configure();
    if (jn_jit_config.mode != JN_JIT_OFF) jn_arena_open();    /* before the program takes the memory next to its code */
    if (jn_jit_config.mode != JN_JIT_OFF && !jn_service_thread(jn_jit_main)) {
        fprintf(stderr, "[jnative] JIT: cannot start its thread\n");
    }
}
