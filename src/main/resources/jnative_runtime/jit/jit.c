/* Recompiles the hot functions of the running program with its real call profile. One thread samples
 * and decides, JN_JIT_THREADS threads compile, and the program keeps running on the old code until
 * the entry of a function is switched to the new one. */

#include "jnative_runtime/jit/llvm.h"

#include <math.h>
#include <sys/resource.h>

enum { JN_JIT_OFF, JN_JIT_ON, JN_JIT_CACHE_ONLY };
enum { JN_V_QUEUED, JN_V_COUNTING, JN_V_ACTIVE, JN_V_DROPPED };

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
    char     cache[1024];
} jn_jit_config;

static uint64_t        jn_jit_epoch_ns;
static __thread int    jn_jit_thread;
static int             jn_jit_stopping;
static pthread_mutex_t jn_jit_queue_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  jn_jit_queue_ready = PTHREAD_COND_INITIALIZER;
static int32_t         jn_jit_queue[256];
static uint32_t        jn_jit_queue_head, jn_jit_queue_tail;
static int             jn_jit_active;

static uint64_t jn_jit_now(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000000u + (uint64_t)t.tv_nsec;
}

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
        uint32_t symbol = jn_sym_find(name, NULL, STT_FUNC);
        int32_t at = symbol ? jn_sym_at(jn_syms[symbol].st_value) : -1;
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
    uint32_t i = jn_sym_find(name, file, STT_OBJECT);
    if (i != 0) *address = jn_syms[i].st_value;
    else if (file == NULL && jn_added_address(name, 0) != 0) *address = jn_added_address(name, 0);
    else *address = file == NULL ? (uint64_t)(uintptr_t)dlsym(RTLD_DEFAULT, name) : 0;
    return *address != 0 && *address <= INT32_MAX;
}

static int jn_host_tls_offset(const char* name, const char* file, int64_t* offset) {
    uint32_t i = jn_sym_find(name, file, STT_TLS);
    if (i == 0) return 0;
    *offset = (int64_t)jn_syms[i].st_value - jn_tls_end;
    return 1;
}

static int jn_host_has_function(const char* name) { return jn_function_address(name) != 0; }

static int jn_host_dispatches_to(const char* name, const int64_t* offsets, int count) {
    uint64_t wanted = jn_function_address(name);
    if (wanted == 0) return 0;
    for (uint32_t i = 0; i < jn_sym_class_count; i++) {
        uint64_t at = jn_syms[jn_sym_classes[i]].st_value;
        for (int k = 0; k < count; k++) {
            at += (uint64_t)offsets[k];
            if (at < jnative_static_low || at + 8 > jnative_static_high || (at & 7) != 0) {
                at = 0;
                break;
            }
            at = *(const uint64_t*)(uintptr_t)at;
        }
        if (at == wanted) return 1;
    }
    return 0;
}

static const char* jn_host_function_name(uint64_t address) {
    int32_t at = jn_sym_at(address);
    if (at < 0 || jn_sym_address(at) != address) return NULL;
    return ELF64_ST_BIND(jn_syms[jn_sym_functions[at]].st_info) == STB_LOCAL ? NULL : jn_sym_function_name(at);
}

static const JnLlvmHost jn_llvm_host = {
    jn_host_find_function, jn_host_unit, jn_host_data_address, jn_host_tls_offset,
    jn_host_has_function, jn_host_dispatches_to, jn_host_function_name,
};

static void jn_c_function_found(const char* name, uint32_t unit) {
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
    if (!jn_llvm_start(&jn_llvm_host, jn_jit_config.memory / 4)) {
        fprintf(stderr, "[jnative] JIT: LLVM rejected its settings\n");
        return 0;
    }
    for (uint32_t i = 0; i < b->units; i++) {
        if (!jn_bitcode_units()[i].indexed) jn_llvm_list_functions(i, jn_c_function_found);
    }
    qsort(jn_c_functions, jn_c_function_count, sizeof(*jn_c_functions), jn_compare_bitcode_functions);
    jn_llvm_ready = 1;
    jn_jit_log(2, "ready in %.0f ms: %u functions with bitcode, cpu %.60s",
               (double)(jn_jit_now() - started) / 1e6, b->functions + jn_c_function_count, jn_llvm_cpu());
    return 1;
}

/* LLVM registers destructors for its globals. The compile threads may still use them at exit. */
extern int __real___cxa_atexit(void (*)(void*), void*, void*);
int __wrap___cxa_atexit(void (*function)(void*), void* argument, void* dso) {
    return jn_jit_thread ? 0 : __real___cxa_atexit(function, argument, dso);
}

/* Called by counting versions before each virtual call: the hottest targets of the site. */
__attribute__((used, visibility("default"), preserve_most, noinline))
void jn_jit_count_target(uint64_t* site, void* function) {
    for (int i = 0; i < JN_SITE_TARGETS; i++) {
        if (site[2 * i] == (uint64_t)(uintptr_t)function) {
            site[2 * i + 1]++;
            return;
        }
        if (site[2 * i] == 0) {
            site[2 * i] = (uint64_t)(uintptr_t)function;
            site[2 * i + 1] = 1;
            return;
        }
    }
    site[2 * JN_SITE_TARGETS]++;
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
    if (function == v->root) return 1;
    return function >= 0 && v->inside != NULL
        && bsearch(&function, v->inside, v->inside_count, sizeof(int32_t), jn_compare_positions) != NULL;
}

/* Share of the samples spent in the root itself or in calls that are part of the version. */
static double jn_version_share(const JnVersion* v, uint64_t from, uint64_t* seen, uint64_t* entered) {
    uint64_t first = jn_trace_count > JN_TRACES ? jn_trace_count - JN_TRACES : 0;
    if (from > first) first = from;
    uint64_t hits = 0;
    *entered = 0;
    for (uint64_t k = first; k < jn_trace_count; k++) {
        const JnTrace* t = &jn_traces[k % JN_TRACES];
        *entered += t->patch == (int32_t)(v - jn_versions);
        for (int i = 0; i < t->n && jn_version_has(v, t->at[i]); i++) {
            if (t->at[i] != v->root) continue;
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
} JnCacheHeader;

static void jn_cache_path(char* path, size_t size, const char* root) {
    const char* cpu = jn_llvm_ready > 0 ? jn_llvm_cpu() : "";
    snprintf(path, size, "%s/%s/%016llx.jnc", jn_jit_config.cache, jn_build_id,
             (unsigned long long)(jn_name_hash(root, strlen(root)) ^ jn_name_hash(cpu, strlen(cpu))));
}

static void jn_cache_store(const char* root, const JnCompiled* c) {
    if (jn_jit_config.cache[0] == '\0' || jn_build_id[0] == '\0') return;
    char path[1200], temporary[1240];
    snprintf(path, sizeof(path), "%s", jn_jit_config.cache);
    mkdir(path, 0700);
    snprintf(path, sizeof(path), "%s/%s", jn_jit_config.cache, jn_build_id);
    mkdir(path, 0700);
    jn_cache_path(path, sizeof(path), root);
    snprintf(temporary, sizeof(temporary), "%s.%d", path, (int)getpid());
    int fd = open(temporary, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (fd < 0) {
        jn_jit_log(1, "cannot write the cache %s: %s", path, strerror(errno));
        return;
    }
    JnCacheHeader h = {"JNCACHE", JN_BITCODE_VERSION, (uint32_t)strlen(root) + 1, (uint32_t)c->bodies_size, (uint32_t)c->object_size};
    int ok = write(fd, &h, sizeof(h)) == (ssize_t)sizeof(h)
        && write(fd, root, h.root_size) == (ssize_t)h.root_size
        && write(fd, c->bodies, h.bodies_size) == (ssize_t)h.bodies_size
        && write(fd, c->object, h.object_size) == (ssize_t)h.object_size;
    close(fd);
    if (!ok || rename(temporary, path) != 0) unlink(temporary);
}

/* ---------------------------------------------------------------- installing */

static int jn_version_install(int32_t index, const char* object, size_t size, uint64_t counters, const char** error) {
    static JnLoad load;
    JnVersion* v = &jn_versions[index];
    memset(&load, 0, sizeof(load));
    load.patch = index;
    load.counters = counters;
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

static void jn_version_roll_back(JnVersion* v, const char* why) {
    if (jn_version_of[v->root] - 1 == (int32_t)(v - jn_versions)) {
        jn_code_switch(v->root, 0);
        jn_version_of[v->root] = 0;
        jn_jit_active--;
    }
    v->state = JN_V_DROPPED;
    jn_jit_log(1, "roll back  %s: %s", jn_sym_function_name(v->root), why);
}

static void jn_version_bodies(JnVersion* v, char* bodies, size_t size) {
    uint32_t n = 0;
    for (size_t i = 0; i < size; i++) n += bodies[i] == '\0';
    v->bodies = bodies;
    v->bodies_size = size;
    v->inside = malloc((n + 1) * sizeof(int32_t));
    if (v->inside == NULL) return;
    for (const char* name = bodies; name < bodies + size; name += strlen(name) + 1) {
        uint32_t symbol = jn_sym_find(name, NULL, STT_FUNC);
        int32_t at = symbol ? jn_sym_at(jn_syms[symbol].st_value) : -1;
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

static void jn_cache_load(void) {
    char path[1200];
    snprintf(path, sizeof(path), "%s/%s", jn_jit_config.cache, jn_build_id);
    DIR* dir = jn_build_id[0] ? opendir(path) : NULL;
    if (dir == NULL) return;
    int loaded = 0;
    struct dirent* e;
    while ((e = readdir(dir)) != NULL) {
        size_t n = strlen(e->d_name);
        if (n < 5 || strcmp(e->d_name + n - 4, ".jnc") != 0) continue;
        int fd = openat(dirfd(dir), e->d_name, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
        struct stat st;
        if (fd < 0) continue;
        /* This becomes code of the process, so nobody else may be able to write it. */
        if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || (st.st_uid != geteuid() && st.st_uid != 0)
            || (st.st_mode & (S_IWGRP | S_IWOTH)) != 0 || st.st_size < (off_t)sizeof(JnCacheHeader)) {
            jn_jit_log(1, "ignoring the cache file %s", e->d_name);
            close(fd);
            continue;
        }
        char* data = malloc((size_t)st.st_size);
        ssize_t got = data ? read(fd, data, (size_t)st.st_size) : -1;
        close(fd);
        JnCacheHeader h;
        if (got == st.st_size) {
            memcpy(&h, data, sizeof(h));
            const char* root = data + sizeof(h);
            uint32_t symbol = 0;
            if (memcmp(h.magic, "JNCACHE", 8) == 0 && h.version == JN_BITCODE_VERSION
                && sizeof(h) + (uint64_t)h.root_size + h.bodies_size + h.object_size == (uint64_t)st.st_size
                && h.root_size > 0 && root[h.root_size - 1] == '\0') {
                symbol = jn_sym_find(root, NULL, STT_FUNC);
            }
            int32_t at = symbol ? jn_sym_at(jn_syms[symbol].st_value) : -1;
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
                    loaded++;
                } else {
                    jn_versions[index].state = JN_V_DROPPED;
                }
            }
            pthread_mutex_unlock(&jn_code_lock);
        }
        free(data);
    }
    closedir(dir);
    jn_jit_log(1, "%d compiled function(s) from the cache", loaded);
}

/* ---------------------------------------------------------------- compiling */

static uint32_t jn_reload_count;   /* a compile that started before a reload may contain old code */

static void jn_jit_compile(int32_t index) {
    JnVersion* v = &jn_versions[index];
    const char* name = jn_sym_function_name(v->root);
    uint32_t reloads = __atomic_load_n(&jn_reload_count, __ATOMIC_ACQUIRE);
    JnCompile request = {
        .root = name, .edges = v->edges, .edge_count = v->edge_count,
        .hot_weight = (uint32_t)(jn_jit_config.edge * 10000), .inline_size = jn_jit_config.inline_size,
        .opt_level = jn_jit_config.opt, .instrument = v->counting,
        .counts = v->counting ? NULL : v->counters, .count_words = v->count_words,
        .guard_offset = v->counting ? 0
            : (int64_t)((char*)jn_jit_guards[index % JN_GUARD_SLOTS] - (char*)__builtin_thread_pointer()),
    };
    JnCompiled result;
    uint64_t started = jn_jit_now();
    jn_compile_generation = jn_entries[v->root].generation;
    int compiled = jn_llvm_compile(&request, &result), ok = compiled > 0;
    jn_compile_generation = UINT32_MAX;
    double ms = (double)(jn_jit_now() - started) / 1e6;
    const char* error = result.error;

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
}

static void* jn_jit_worker(void* unused) {
    (void)unused;
    jn_jit_thread = 1;
    setpriority(PRIO_PROCESS, (id_t)syscall(SYS_gettid), (int)jn_env_count("JN_JIT_NICE", 10));
    for (;;) {
        pthread_mutex_lock(&jn_jit_queue_lock);
        while (jn_jit_queue_head == jn_jit_queue_tail) pthread_cond_wait(&jn_jit_queue_ready, &jn_jit_queue_lock);
        int32_t index = jn_jit_queue[jn_jit_queue_head++ % 256];
        pthread_mutex_unlock(&jn_jit_queue_lock);
        jn_jit_compile(index);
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

/* A small hot function gains most inside its hottest caller, where the call itself disappears. A static
 * function of the runtime has no entry of its own and is only reached through a caller. */
static int32_t jn_choose_root(int32_t function) {
    int32_t root = function;
    for (int depth = 0; depth < 4; depth++) {
        uint32_t size;
        int own = jn_can_compile(root, &size);
        if (own ? size > jn_jit_config.inline_size : jn_attempts[root] != 0) break;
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
        if (version >= 0 && jn_version_has(&jn_versions[version], root)) break;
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
    double least = jn_total * jn_jit_config.edge / 4;
    size_t n = 0;
    for (uint32_t i = 0; i < JN_EDGE_CAP; i++) n += jn_edges[i].callee >= 0 && jn_edges[i].weight >= least;
    v->edges = malloc((n + 1) * sizeof(JnEdge));
    if (v->edges == NULL) return;
    for (uint32_t i = 0; i < JN_EDGE_CAP; i++) {
        const JnEdgeCount* e = &jn_edges[i];
        if (e->callee < 0 || e->weight < least) continue;
        v->edges[v->edge_count++] = (JnEdge){jn_sym_function_name(e->caller), jn_sym_function_name(e->callee),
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

static void jn_jit_check_versions(void) {
    uint64_t now = jn_jit_now();
    for (int32_t i = 0; i < jn_version_count; i++) {
        JnVersion* v = &jn_versions[i];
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
            jn_attempts[v->root] = 255;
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

/* Hot reload replaced functions: versions with an old body inside go back to the program text. Calls
 * "old" for the code of each of them, because a frame may still run it. The caller holds jn_code_lock. */
static void jn_jit_forget(const int32_t* replaced, size_t count, void (*old)(const JnVersion*)) {
    __atomic_add_fetch(&jn_reload_count, 1, __ATOMIC_ACQ_REL);
    if (jn_attempts == NULL) return;
    for (int32_t i = 0; i < jn_version_count; i++) {
        JnVersion* v = &jn_versions[i];
        if (v->target == 0) continue;
        int stale = 0;
        for (size_t k = 0; k < count && !stale; k++) stale = jn_version_has(v, replaced[k]);
        if (!stale) continue;
        if (v->state == JN_V_ACTIVE || v->state == JN_V_COUNTING) jn_version_roll_back(v, "its source was reloaded");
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

static void jn_jit_sleep(uint64_t ns) {
    struct timespec t = {(time_t)(ns / 1000000000u), (long)(ns % 1000000000u)};
    while (nanosleep(&t, &t) != 0 && errno == EINTR) {}
}

static int jn_prof_begin(void) {
    if (jn_jit_config.prof == JN_PROF_LBR) {
        int fd = jn_perf_open((pid_t)syscall(SYS_gettid));
        if (fd >= 0) {
            close(fd);
            return jn_get_text_range(&jn_prof_text_low, &jn_prof_text_high);
        }
        jn_jit_log(0, "JN_PROF=lbr: no branch records here (%s), using sample", strerror(errno));
        jn_jit_config.prof = JN_PROF_SAMPLE;
    }
    return jn_prof_start(jn_env_duration("JN_PROF_INTERVAL", 1));
}

static void* jn_jit_main(void* unused) {
    (void)unused;
    jn_jit_thread = 1;
    jn_jit_epoch_ns = jn_jit_now();
    if (!jn_code_start()) return NULL;
    size_t functions = jn_sym_function_count + 1;
    jn_version_of = calloc(functions, sizeof(int32_t));
    jn_attempts = calloc(functions, 1);
    jn_self = calloc(functions, sizeof(float));
    jn_traces = malloc(JN_TRACES * sizeof(JnTrace));
    jn_edges = malloc(JN_EDGE_CAP * sizeof(JnEdgeCount));
    if (!jn_version_of || !jn_attempts || !jn_self || !jn_traces || !jn_edges) return NULL;
    for (uint32_t i = 0; i < JN_EDGE_CAP; i++) jn_edges[i].callee = -1;
    if (jn_jit_config.cache[0] != '\0') jn_cache_load();
    if (jn_jit_config.mode == JN_JIT_CACHE_ONLY || jn_jit_config.prof == JN_PROF_OFF) return NULL;

    jn_jit_sleep(jn_jit_config.delay);
    if (!jn_jit_llvm_start() || !jn_prof_begin()) return NULL;
    pthread_attr_t attributes;
    pthread_attr_init(&attributes);
    pthread_attr_setstacksize(&attributes, 16u << 20);
    pthread_attr_setdetachstate(&attributes, PTHREAD_CREATE_DETACHED);
    for (int i = 0; i < jn_jit_config.threads; i++) {
        pthread_t worker;
        if (pthread_create(&worker, &attributes, jn_jit_worker, NULL) != 0) break;
    }
    pthread_attr_destroy(&attributes);

    int lbr = jn_jit_config.prof == JN_PROF_LBR, quiet = 0;
    uint64_t step = jn_jit_config.window < 200000000u ? jn_jit_config.window : 200000000u;
    for (;;) {
        for (uint64_t slept = 0; slept < jn_jit_config.window; slept += step) {
            jn_prof_threads(lbr);
            jn_jit_sleep(step);
            jn_prof_drain(jn_profile_take);
        }
        jn_jit_check_versions();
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
    static const char* const modes[] = {"off", "on", "cache-only", NULL};
    static const char* const profiles[] = {"sample", "off", "lbr", "counters", NULL};
    static const char* const levels[] = {"O3", "O2", "3", "2", NULL};
    jn_jit_config.mode = jn_env_choice("JN_JIT", modes);
    if (jn_jit_config.mode == JN_JIT_OFF) return;
    jn_jit_config.prof = jn_env_choice("JN_PROF", profiles);
    jn_jit_config.opt = jn_env_choice("JN_JIT_OPT", levels) % 2 ? 2 : 3;
    jn_jit_config.threads = (int)jn_env_count("JN_JIT_THREADS", 1);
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
    jn_jit_config.max_patches = (uint32_t)jn_env_count("JN_JIT_MAX_PATCHES", 256);
    const char* cache = getenv("JN_JIT_CACHE");
    snprintf(jn_jit_config.cache, sizeof(jn_jit_config.cache), "%s", cache ? cache : "");
}

static void jn_jit_start(void) {
    jn_jit_configure();
    if (jn_jit_config.mode != JN_JIT_OFF && !jn_service_thread(jn_jit_main)) {
        fprintf(stderr, "[jnative] JIT: cannot start its thread\n");
    }
}
