/* Build optimized functions from embedded bitcode. All globals stay in the running program. */
#include "llvm.h"
#include <stdbool.h>
#include <llvm-c/BitReader.h>
#include <llvm-c/Core.h>
#include <llvm-c/DebugInfo.h>
#include <llvm-c/ErrorHandling.h>
#include <llvm-c/Support.h>
#include <llvm-c/TargetMachine.h>
#include <llvm-c/Transforms/PassBuilder.h>

#include <llvm-c/Analysis.h>
#include <llvm-c/BitWriter.h>
#include <llvm-c/Comdat.h>
#include <inttypes.h>
#include <setjmp.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN    /* the rest has a macro named "small" */
#include <windows.h>
#define pthread_mutex_t SRWLOCK
#define PTHREAD_MUTEX_INITIALIZER SRWLOCK_INIT
#define pthread_mutex_lock(lock) AcquireSRWLockExclusive(lock)
#define pthread_mutex_unlock(lock) ReleaseSRWLockExclusive(lock)
#else
#include <pthread.h>
#include <sys/mman.h>
#endif
#include "llvm_api.h"    /* the build writes it: names of the target and, for a library of the machine, its functions */
#ifdef JN_LLVM_LIBRARY
#include "inflate.c"
#ifndef _WIN32
#include <dlfcn.h>
#endif
#else
#include <zlib.h>

static bool unpack(unsigned char *out, size_t size, const unsigned char *in, size_t in_size) {
    uLongf got = size;
    return uncompress(out, &got, in, in_size) == Z_OK && got == size;
}
#endif

/* On ARM64 LLVM crashes when it has to write a table of null checks for Windows, and the table has only room for addresses
 * of 8 bytes: the code keeps its comparisons. */
#if defined(_WIN32) && !defined(__x86_64__)
#define WINDOWS_COMPARES 1
#else
#define WINDOWS_COMPARES 0
#endif

static const JnLlvmHost *host;
static char *cpu, *features, *cpu_text;
static atomic_bool broken;
static _Thread_local jmp_buf *abandon;
static _Thread_local char fatal[200];

/* LLVM may be inconsistent after a fatal error. Abandon this compile and stop the JIT. */
static void failed(const char *reason) {
    if (!abandon) return;
    snprintf(fatal, sizeof fatal, "LLVM failed: %s", reason);
    broken = true;
#if defined(_WIN32) && !defined(__i386__)
    ((_JUMP_BUFFER *)*abandon)->Frame = 0;    /* without it the system would unwind LLVM's own frames */
#endif
    longjmp(*abandon, 1);
}

/* Scratch storage has the lifetime of a compile or a profile. */
typedef struct Chunk {
    struct Chunk *prev;
    size_t left;
    unsigned char data[];
} Chunk;

typedef struct {
    Chunk *head;
    jmp_buf *oom;
} Arena;

static void clear(Arena *a) {
    while (a->head) {
        Chunk *prev = a->head->prev;
        free(a->head);
        a->head = prev;
    }
}

static void *alloc_bytes(Arena *a, size_t n) {
    if (n > SIZE_MAX - sizeof(Chunk) - 7) longjmp(*a->oom, 1);
    n = (n + 7) & ~(size_t)7;
    Chunk *c = a->head;
    if (!c || c->left < n) {
        size_t size = n < 16384 ? 16384 : n;
        c = calloc(1, sizeof(*c) + size);
        if (!c) longjmp(*a->oom, 1);
        c->prev = a->head;
        c->left = size;
        a->head = c;
    }
    c->left -= n;
    return c->data + c->left;
}

static char *copy_text(Arena *a, const char *s) {
    size_t n = strlen(s) + 1;
    return memcpy(alloc_bytes(a, n), s, n);
}

static void *grow(Arena *a, const void *old, size_t *cap, size_t width) {
    size_t n = *cap ? *cap * 2 : 8;
    if (n < *cap || n > SIZE_MAX / width) longjmp(*a->oom, 1);
    void *p = alloc_bytes(a, n * width);
    if (*cap) memcpy(p, old, *cap * width);
    *cap = n;
    return p;
}

#define VECTOR(T) struct { T *data; size_t len, cap; }
#define PUSH(a, v, ...) do { \
    if ((v).len == (v).cap) (v).data = grow(a, (v).data, &(v).cap, sizeof *(v).data); \
    (v).data[(v).len++] = __VA_ARGS__; \
} while (0)

typedef struct Entry {
    struct Entry *next;
    const void *key;
    size_t hash;
    union { uint64_t count; double reach; void *ptr; };
} Entry;

typedef struct {
    Entry **buckets;
    size_t cap, len;
} Map;

/* Pointer keys belong to LLVM. Copy names because linking can rename or destroy their originals. */
static Entry *lookup(const Map *map, const void *key, bool text, Arena *insert) {
    size_t hash = (uintptr_t)key >> 3;
    if (text) {
        hash = 5381;
        for (const unsigned char *p = key; *p; ++p) hash = hash * 33 + *p;
    }
    if (map->cap) {
        for (Entry *e = map->buckets[hash % map->cap]; e; e = e->next)
            if (e->hash == hash && (text ? !strcmp(e->key, key) : e->key == key)) return e;
    }
    if (!insert) return NULL;
    Map *m = (Map *)map;
    if (m->len == m->cap) {
        size_t cap = m->cap ? m->cap * 2 : 16;
        Entry **buckets = alloc_bytes(insert, cap * sizeof *buckets);
        for (size_t i = 0; i < m->cap; ++i) {
            for (Entry *e = m->buckets[i], *next; e; e = next) {
                next = e->next;
                e->next = buckets[e->hash % cap];
                buckets[e->hash % cap] = e;
            }
        }
        m->buckets = buckets;
        m->cap = cap;
    }
    Entry **slot = &m->buckets[hash % m->cap];
    Entry *e = alloc_bytes(insert, sizeof *e);
    e->key = text ? copy_text(insert, key) : key;
    e->hash = hash;
    e->next = *slot;
    m->len++;
    return *slot = e;
}

#define EACH_ENTRY(e, m) for (size_t bucket = 0; bucket < (m).cap; ++bucket) \
    for (Entry *e = (m).buckets[bucket]; e; e = e->next)

static Entry *find(const Map *m, const char *name) { return lookup(m, name, true, NULL); }
static Entry *put(Arena *a, Map *m, const char *name) { return lookup(m, name, true, a); }
static Entry *index_ptr(Arena *a, Map *m, const void *p) { return lookup(m, p, false, a); }

/* Compressed units are shared between compiler threads. Evicting a unit only drops the cache's reference. */
typedef struct Raw {
    struct Raw *prev, *next;
    uint32_t unit;
    unsigned refs;
    const char *data;
    size_t size;
    char bytes[];
} Raw;

static pthread_mutex_t cache_lock = PTHREAD_MUTEX_INITIALIZER;
static Raw cache = {.next = &cache, .prev = &cache};
static size_t cache_size, cache_limit;

static void unlink_raw(Raw *r) {
    r->prev->next = r->next;
    r->next->prev = r->prev;
}

static void cache_first(Raw *r) {
    r->next = cache.next;
    r->prev = &cache;
    cache.next->prev = r;
    cache.next = r;
}

static void evict(void) {
    Raw *r = cache.prev;
    unlink_raw(r);
    cache_size -= r->size;
    if (!--r->refs) free(r);
}

static void release(Raw *r) {
    if (!r) return;
    pthread_mutex_lock(&cache_lock);
    if (!--r->refs) free(r);
    pthread_mutex_unlock(&cache_lock);
}

static Raw *unit_data(uint32_t unit) {
    pthread_mutex_lock(&cache_lock);
    for (Raw *r = cache.next; r != &cache; r = r->next) {
        if (r->unit != unit) continue;
        unlink_raw(r);
        cache_first(r);
        r->refs++;
        pthread_mutex_unlock(&cache_lock);
        return r;
    }
    pthread_mutex_unlock(&cache_lock);
    size_t size = 0, raw_size = 0;
    const void *data = host->unit(unit, &size, &raw_size);
    if (!data || raw_size > SIZE_MAX - sizeof(Raw)) return NULL;
    Raw *r = malloc(sizeof *r + raw_size);
    if (!r) return NULL;
    *r = (Raw){.unit = unit, .refs = 1, .data = data, .size = size};
    if (!raw_size) return r;
    if (!unpack((unsigned char *)r->bytes, raw_size, data, size)) {
        free(r);
        return NULL;
    }
    uintptr_t first = ((uintptr_t)data + 4095) & ~(uintptr_t)4095;
    uintptr_t last = ((uintptr_t)data + size) & ~(uintptr_t)4095;
#ifdef _WIN32
    if (first < last) VirtualUnlock((void *)first, last - first);    /* takes them out of the working set */
#else
    if (first < last) madvise((void *)first, last - first, MADV_DONTNEED);
#endif
    r->data = r->bytes;
    r->size = raw_size;
    pthread_mutex_lock(&cache_lock);
    r->refs++;
    cache_first(r);
    cache_size += raw_size;
    while (cache_size > cache_limit && cache.next != cache.prev) evict();
    pthread_mutex_unlock(&cache_lock);
    return r;
}

typedef LLVMValueRef Value;
typedef LLVMBasicBlockRef Block;
typedef VECTOR(Value) Values;
typedef VECTOR(const char *) Names;
typedef struct { uint64_t address, count; } Class;
typedef struct {
    const char *name;
    uint64_t count;
    Class classes[JN_SITE_TARGETS];
    size_t n;
} Target;

static void add_class(Class *list, size_t *n, Class item) {
    size_t i = (*n)++;
    while (i && list[i - 1].count < item.count) {
        list[i] = list[i - 1];
        i--;
    }
    list[i] = item;
}

static size_t read_site(const uint64_t *seen, Target *targets, uint64_t *total) {
    size_t n = 0;
    *total = seen[3 * JN_SITE_TARGETS];
    for (int i = 0; i < JN_SITE_TARGETS; ++i, seen += 3) {
        *total += seen[2];
        const char *name = seen[1] ? host->function_name(seen[1]) : NULL;
        if (!name) continue;
        size_t j = 0;
        while (j < n && strcmp(targets[j].name, name)) j++;
        if (j == n) targets[n++] = (Target){.name = name};
        Target *t = &targets[j];
        t->count += seen[2];
        if (seen[0] != seen[1]) add_class(t->classes, &t->n, (Class){seen[0], seen[2]});
    }
    for (size_t i = 1; i < n; ++i) {
        Target item = targets[i];
        size_t j = i;
        while (j && targets[j - 1].count < item.count) {
            targets[j] = targets[j - 1];
            j--;
        }
        targets[j] = item;
    }
    return n;
}

/* LLVM profile metadata is built once from block counters, then shared by all optimized regions. */
/* A fault costs as much as some ten thousand tests. */
#define NULL_SAMPLES 2000

static const uint32_t cutoffs[] = {
    10000, 100000, 200000, 300000, 400000, 500000, 600000, 700000,
    800000, 900000, 950000, 990000, 999000, 999900, 999990, 999999
};

/* What LLVM's own passes call hot and cold: places in the table above. */
enum { HOT_CUTOFF = 11, COLD_CUTOFF = 15 };

typedef struct {
    VECTOR(uint64_t) counts;
    uint64_t total, maximum, internal, entry, functions;
    uint64_t minimum[16];
    uint32_t num[16];
} Summary;

static void record(Arena *a, Summary *summary, const uint64_t *counts, size_t n) {
    if (!n) return;
    summary->functions++;
    if (counts[0] > summary->entry) summary->entry = counts[0];
    for (size_t i = 0; i < n; ++i) {
        uint64_t count = counts[i];
        summary->total += count;
        if (count > summary->maximum) summary->maximum = count;
        if (i && count > summary->internal) summary->internal = count;
        PUSH(a, summary->counts, count);
    }
}

static int descending(const void *x, const void *y) {
    uint64_t a = *(const uint64_t *)x, b = *(const uint64_t *)y;
    return (a < b) - (a > b);
}

static void finish_summary(Summary *s) {
    if (!s->counts.len) return;
    qsort(s->counts.data, s->counts.len, sizeof(uint64_t), descending);
    uint64_t cumulative = 0, minimum = 0;
    size_t i = 0;
    for (size_t j = 0; j < 16; ++j) {
        uint64_t goal = (s->total / 1000000) * cutoffs[j] + s->total % 1000000 * cutoffs[j] / 1000000;
        while (i < s->counts.len && cumulative < goal) {
            minimum = s->counts.data[i];
            do { cumulative += minimum; i++; } while (i < s->counts.len && s->counts.data[i] == minimum);
        }
        s->minimum[j] = minimum;
        s->num[j] = i;
    }
}

static LLVMMetadataRef md_text(LLVMContextRef ctx, const char *text) {
    return LLVMMDStringInContext2(ctx, text, strlen(text));
}

static LLVMMetadataRef md_int(LLVMContextRef ctx, unsigned bits, uint64_t value) {
    return LLVMValueAsMetadata(LLVMConstInt(LLVMIntTypeInContext(ctx, bits), value, false));
}

static LLVMMetadataRef md_pair(LLVMContextRef ctx, const char *name, LLVMMetadataRef value) {
    LLVMMetadataRef pair[] = {md_text(ctx, name), value};
    return LLVMMDNodeInContext2(ctx, pair, 2);
}

static void set_summary(LLVMModuleRef m, const Summary *s) {
    LLVMContextRef ctx = LLVMGetModuleContext(m);
    LLVMMetadataRef detail[16];
    for (size_t i = 0; i < 16; ++i) {
        LLVMMetadataRef row[] = {md_int(ctx, 32, cutoffs[i]), md_int(ctx, 64, s->minimum[i]), md_int(ctx, 32, s->num[i])};
        detail[i] = LLVMMDNodeInContext2(ctx, row, 3);
    }
    LLVMMetadataRef fields[] = {
        md_pair(ctx, "ProfileFormat", md_text(ctx, "InstrProf")),
        md_pair(ctx, "TotalCount", md_int(ctx, 64, s->total)),
        md_pair(ctx, "MaxCount", md_int(ctx, 64, s->maximum)),
        md_pair(ctx, "MaxInternalCount", md_int(ctx, 64, s->internal)),
        md_pair(ctx, "MaxFunctionCount", md_int(ctx, 64, s->entry)),
        md_pair(ctx, "NumCounts", md_int(ctx, 64, s->counts.len)),
        md_pair(ctx, "NumFunctions", md_int(ctx, 64, s->functions)),
        md_pair(ctx, "IsPartialProfile", md_int(ctx, 64, 0)),
        md_pair(ctx, "PartialProfileRatio", LLVMValueAsMetadata(LLVMConstReal(LLVMDoubleTypeInContext(ctx), 0))),
        md_pair(ctx, "DetailedSummary", LLVMMDNodeInContext2(ctx, detail, 16))
    };
    LLVMAddModuleFlag(m, LLVMModuleFlagBehaviorError, "ProfileSummary", 14, LLVMMDNodeInContext2(ctx, fields, 10));
}

typedef struct { uint32_t block; const char *name; } Edge;
typedef struct { char *data; size_t size; } Unit;
typedef struct {
    uint32_t blocks, sites, calls;
    uint64_t *words;
    Edge *edges;
    Unit *unit;
} Counted;
typedef struct {
    Arena arena;
    Map functions;
    VECTOR(Unit *) units;
    Summary summary;
    void *older;    /* what was counted before, at the rate of these counters */
    double seconds;
    bool invalid;
} Profile;

void *jn_llvm_profile_new(void) { return calloc(1, sizeof(Profile)); }

static const Counted *profile_find(const Profile *p, const char *name) {
    for (; p && !p->invalid; p = p->older) {
        Entry *e = find(&p->functions, name);
        if (e) return e->ptr;
    }
    return NULL;
}

static bool read_u32(const char **at, const char *end, uint32_t *value) {
    if ((size_t)(end - *at) < sizeof *value) return false;
    memcpy(value, *at, sizeof *value);
    *at += sizeof *value;
    return true;
}

static const char *read_text(const char **at, const char *end) {
    const char *start = *at;
    const char *zero = memchr(start, 0, end - start);
    if (!zero) return NULL;
    *at = zero + 1;
    return start;
}

void jn_llvm_profile_add(void *to, const char *layout, size_t size, const uint64_t *counts,
                         size_t count_words, char *bitcode, size_t bitcode_size) {
    Profile *p = to;
    if (!p || p->invalid || !layout || !counts) {
        free(bitcode);
        return;
    }
    jmp_buf oom;
    p->arena.oom = &oom;
    size_t before = p->units.len;
    if (setjmp(oom)) {
        if (p->units.len == before) free(bitcode);
        p->invalid = true;
        return;
    }
    Unit *unit = alloc_bytes(&p->arena, sizeof *unit);
    *unit = (Unit){bitcode, bitcode_size};
    PUSH(&p->arena, p->units, unit);
    for (const char *at = layout, *end = layout + size; at < end;) {
        uint32_t blocks, sites, calls;
        if (!read_u32(&at, end, &blocks) || !blocks || !read_u32(&at, end, &sites)) goto invalid;
        const char *key = read_text(&at, end);
        if (!key || !read_u32(&at, end, &calls) || calls > (end - at) / 5) goto invalid;
        size_t words = blocks + (size_t)sites * JN_SITE_WORDS;
        if (words > count_words) goto invalid;
        Entry *e = put(&p->arena, &p->functions, key);
        bool first = !e->ptr;
        if (first) e->ptr = alloc_bytes(&p->arena, sizeof(Counted));
        Counted *c = e->ptr;
        if (first) {
            c->blocks = blocks;
            c->sites = sites;
            c->calls = calls;
            c->edges = alloc_bytes(&p->arena, calls * sizeof(Edge));
            c->words = memcpy(alloc_bytes(&p->arena, words * sizeof(uint64_t)), counts, words * sizeof(uint64_t));
        } else if (c->blocks == blocks && c->sites == sites) {
            /* For duplicate static functions sum block counts and retain the first copy's targets. */
            for (uint32_t i = 0; i < blocks; ++i) c->words[i] += counts[i];
        }
        if (!c->unit && bitcode && !strchr(key, '@')) c->unit = unit;
        for (uint32_t i = 0; i < calls; ++i) {
            uint32_t block;
            if (!read_u32(&at, end, &block) || block >= blocks) goto invalid;
            const char *name = read_text(&at, end);
            if (!name) goto invalid;
            if (first) c->edges[i] = (Edge){block, copy_text(&p->arena, name)};
        }
        counts += words;
        count_words -= words;
    }
    if (!count_words) return;
invalid:
    p->invalid = true;
}

void jn_llvm_profile_finish(void *of) {
    Profile *p = of;
    if (!p || p->invalid) return;
    jmp_buf oom;
    p->arena.oom = &oom;
    if (setjmp(oom)) {
        p->invalid = true;
        return;
    }
    EACH_ENTRY(e, p->functions) {
        Counted *c = e->ptr;
        record(&p->arena, &p->summary, c->words, c->blocks);
    }
    finish_summary(&p->summary);
}

/* Functions that got their final code earlier are not counted again, but callers built later want them inside. */
void jn_llvm_profile_join(void *of, void *older, double seconds) {
    Profile *p = of, *before = older;
    p->seconds = seconds;
    p->older = older;
    if (!before) return;
    double scale = seconds / before->seconds;
    for (; before; before = before->older) {
        before->seconds = seconds;
        EACH_ENTRY(e, before->functions) {
            Counted *c = e->ptr;
            uint64_t *site = c->words + c->blocks;
            for (uint32_t i = 0; i < c->blocks; ++i) c->words[i] = c->words[i] * scale;
            for (uint32_t i = 0; i < c->sites; ++i, site += JN_SITE_WORDS) {
                for (int j = 0; j < JN_SITE_TARGETS; ++j) site[3 * j + 2] = site[3 * j + 2] * scale;
                site[3 * JN_SITE_TARGETS] = site[3 * JN_SITE_TARGETS] * scale;
            }
        }
    }
}

uint64_t jn_llvm_profile_calls(const void *of, const char *name) {
    const Counted *c = profile_find(of, name);
    return c ? c->words[0] : 0;
}

void jn_llvm_profile_edges(const void *of, void (*found)(void *, const char *, const char *, uint64_t), void *to) {
    const Profile *p = of;
    if (!p || p->invalid) return;
    EACH_ENTRY(e, p->functions) {
        Counted *c = e->ptr;
        for (uint32_t i = 0; i < c->calls; ++i) {
            Edge edge = c->edges[i];
            if (c->words[edge.block]) found(to, e->key, edge.name, c->words[edge.block]);
        }
        for (uint32_t i = 0; i < c->sites; ++i) {
            Target targets[JN_SITE_TARGETS];
            uint64_t total;
            size_t n = read_site(c->words + c->blocks + (size_t)i * JN_SITE_WORDS, targets, &total);
            for (size_t j = 0; j < n; ++j) found(to, e->key, targets[j].name, targets[j].count);
        }
    }
}

void jn_llvm_drop_cache(void) {
    pthread_mutex_lock(&cache_lock);
    while (cache.next != &cache) evict();
    pthread_mutex_unlock(&cache_lock);
}

void jn_llvm_profile_free(void *of) {
    for (Profile *p = of, *older; p; p = older) {
        older = p->older;
        for (size_t i = 0; i < p->units.len; ++i) free(p->units.data[i]->data);
        clear(&p->arena);
        free(p);
    }
    jn_llvm_drop_cache();
}

/* Module construction. */
typedef struct Source {
    struct Source *next;
    uint32_t unit;
    const Unit *compact;
    Raw *raw;
    LLVMModuleRef module;
    LLVMPassManagerRef loader;
    Values link, order;
    Map admitted, globals, refs, flags;
    bool flagged;
} Source;

typedef struct { const char *name; double base; int heat; } Candidate;
typedef VECTOR(Candidate) Queue;
typedef struct { uint64_t address, ready; } Field;
typedef struct { Value call; Target *targets; size_t n; uint64_t total; } Site;
typedef VECTOR(Site) Sites;
typedef struct { Value load; Class classes[JN_SITE_CLASSES]; size_t n; uint64_t total; } Check;
typedef struct { const char *name; uint64_t count; double limit, reach; size_t order; } Wanted;
typedef VECTOR(Wanted) Calls;

typedef struct {
    const JnCompile *r;
    JnCompiled *result;
    LLVMContextRef ctx;
    LLVMTargetMachineRef machine;
    LLVMTargetDataRef layout;
    LLVMModuleRef out;
    LLVMBuilderRef ir;
    LLVMPassBuilderOptionsRef options;
    Source *sources, *last;
    Arena mem, round;
    Map tree, refused, decided, promoted, finals, weighed, reach;
    VECTOR(uint64_t) objects;
    Queue queue;
    size_t budget, hot_calls, settled;
    Sites sites;
    VECTOR(Check) checks;
    Calls calls;
    char diagnostic[240], reason[240];
    unsigned key, prof, tbaa, invariant, range, tls_id;
} Builder;

#define FUNCTIONS(f, m) for (Value f = LLVMGetFirstFunction(m); f; f = LLVMGetNextFunction(f))
#define GLOBALS(g, m) for (Value g = LLVMGetFirstGlobal(m); g; g = LLVMGetNextGlobal(g))
#define BLOCKS(b, f) for (Block b = LLVMGetFirstBasicBlock(f); b; b = LLVMGetNextBasicBlock(b))
#define INSTRUCTIONS(i, b) for (Value i = LLVMGetFirstInstruction(b); i; i = LLVMGetNextInstruction(i))
#define USES(u, v) for (LLVMUseRef u = LLVMGetFirstUse(v); u; u = LLVMGetNextUse(u))
#define KIND(ctx, name) LLVMGetMDKindIDInContext(ctx, name, sizeof(name) - 1)
#define READY "jn-ready"

static const char *name_of(Value v) {
    size_t len;
    const char *name = LLVMGetValueName2(v, &len);
    return len ? name : "";
}

static bool starts(const char *s, const char *prefix) { return !strncmp(s, prefix, strlen(prefix)); }
static bool ends(const char *s, const char *suffix) {
    size_t n = strlen(s), m = strlen(suffix);
    return n >= m && !strcmp(s + n - m, suffix);
}

static bool local(Value v) {
    return LLVMGetLinkage(v) == LLVMInternalLinkage || LLVMGetLinkage(v) == LLVMPrivateLinkage;
}

static bool attr(Value fn, const char *name) {
    unsigned id = LLVMGetEnumAttributeKindForName(name, strlen(name));
    return LLVMGetEnumAttributeAtIndex(fn, LLVMAttributeFunctionIndex, id) != NULL;
}

static bool is_call(Value i) { return LLVMIsACallInst(i) || LLVMIsAInvokeInst(i) || LLVMIsACallBrInst(i); }
static bool must_tail(Value i) { return LLVMIsACallInst(i) && LLVMGetTailCallKind(i) == LLVMTailCallKindMustTail; }

static Value callee(Value i) {
    if (!is_call(i)) return NULL;
    Value f = LLVMGetCalledValue(i);
    return LLVMIsAFunction(f) && LLVMGlobalGetValueType(f) == LLVMGetCalledFunctionType(i) ? f : NULL;
}

static bool one_use(Value v) {
    LLVMUseRef first = LLVMGetFirstUse(v);
    return first && !LLVMGetNextUse(first);
}

static Value md_node(LLVMContextRef ctx, LLVMMetadataRef *items, size_t n) {
    return LLVMMetadataAsValue(ctx, LLVMMDNodeInContext2(ctx, items, n));
}

static Value md_item(Value node, unsigned i) {
    if (!node || !LLVMIsAMDNode(node)) return NULL;
    unsigned n = LLVMGetMDNodeNumOperands(node);
    if (i >= n) return NULL;
    Value small[8], *items = n <= 8 ? small : malloc(n * sizeof(Value));
    if (!items) return NULL;
    LLVMGetMDNodeOperands(node, items);
    Value value = items[i];
    if (items != small) free(items);
    return value;
}

static Value global_metadata(Builder *b, Value g, unsigned kind) {
    size_t n;
    LLVMValueMetadataEntry *entries = LLVMGlobalCopyAllMetadata(g, &n);
    Value value = NULL;
    for (size_t i = 0; i < n; ++i) {
        if (LLVMValueMetadataEntriesGetKind(entries, i) == kind) {
            value = LLVMMetadataAsValue(b->ctx, LLVMValueMetadataEntriesGetMetadata(entries, i));
            break;
        }
    }
    LLVMDisposeValueMetadataEntries(entries);
    return value;
}

static const char *key_of(Builder *b, Value f) {
    Value str = md_item(global_metadata(b, f, b->key), 0);
    if (!str || !LLVMIsAMDString(str)) return NULL;
    unsigned len;
    const char *raw = LLVMGetMDString(str, &len);
    char *text = alloc_bytes(&b->mem, (size_t)len + 1);
    return memcpy(text, raw, len);
}

/* llvm-c shows the attributes of variables only in the text of a module, as numbered groups. */
static void read_flags(Builder *b, Source *s) {
    s->flagged = true;
    char *text = LLVMPrintModuleToString(s->module), *next;
    Map groups = {0};
    const char *key = "\"" JN_FINAL_FIELD "\"";
    for (char *line = strstr(text, "\nattributes #"); line; line = strstr(next, "\nattributes #")) {
        char *number = line + strlen("\nattributes #"), *end = strchr(number, '\n');
        next = end ? end : number + strlen(number);
        char *at = strstr(number, key);
        if (!at || at > next) continue;
        at += strlen(key);
        const char *flag = "";
        if (*at == '=' && at[1] == '"') {
            size_t len = strcspn(at += 2, "\"\n");
            flag = memcpy(alloc_bytes(&b->round, len + 1), at, len);
        }
        number[strspn(number, "0123456789")] = 0;
        put(&b->round, &groups, number)->ptr = (void *)flag;
        *next = '\n';
        if (!end) break;
    }
    if (groups.len) for (char *line = text; line; line = next) {
        next = strchr(line, '\n');
        if (next) *next++ = 0;
        if (!starts(line, "@gv_")) continue;
        char *group = strrchr(line, '#'), *name = line + 1;
        if (!group) continue;
        name[strcspn(name, " ")] = 0;
        Entry *e = find(&groups, group + 1);
        if (e) put(&b->round, &s->flags, name)->ptr = e->ptr;
    }
    LLVMDisposeMessage(text);
}

static const char *final_flag(Builder *b, Source *s, Value g) {
    if (!starts(name_of(g), "gv_")) return NULL;
    if (!s->flagged) read_flags(b, s);
    Entry *e = find(&s->flags, name_of(g));
    return e ? e->ptr : NULL;
}

static bool fail(Builder *b, const char *why) {
    snprintf(b->result->error, sizeof b->result->error, "%s%s%s", why, *b->diagnostic ? ": " : "", b->diagnostic);
    return false;
}

static bool reject(Builder *b, const char *why, const char *name) {
    snprintf(b->reason, sizeof b->reason, "%s%s", why, name);
    return false;
}

#include "llvm_bridge.c"

static void close_sources(Builder *b) {
    for (Source *s = b->sources; s; s = s->next) {
        if (s->loader) LLVMDisposePassManager(s->loader);
        if (s->module) LLVMDisposeModule(s->module);
        release(s->raw);
    }
    clear(&b->round);
    b->sources = b->last = NULL;
}

static Source *open_unit(Builder *b, uint32_t unit, const Unit *compact) {
    for (Source *s = b->sources; s; s = s->next)
        if (s->unit == unit && s->compact == compact) return s->module ? s : NULL;
    Source *s = alloc_bytes(&b->round, sizeof *s);
    if (b->last) b->last->next = s;
    else b->sources = s;
    b->last = s;
    s->unit = unit;
    s->compact = compact;
    if (!compact && !(s->raw = unit_data(unit))) return NULL;
    return read_unit(b, s) ? s : NULL;
}

static uint64_t parse_address(const char *text) {
    if (!*text || strspn(text, "0123456789abcdefABCDEF") != strlen(text)) return 0;
    return strtoull(text, NULL, 16);
}

static uint64_t address_of(Value value) {
    Value v = strip_casts(value);
    const char *name = LLVMIsAGlobalValue(v) ? name_of(v) : "";
    return starts(name, JN_SYMBOL_ADDRESS) ? parse_address(name + strlen(JN_SYMBOL_ADDRESS)) : 0;
}

static void remember_field(Builder *b, const char *name, uint64_t address, uint64_t ready) {
    Entry *e = put(&b->mem, &b->finals, name);
    if (!e->ptr) e->ptr = alloc_bytes(&b->mem, sizeof(Field));
    *(Field *)e->ptr = (Field){address, ready};
}

static const char *source_file(Source *s) {
    size_t len;
    return LLVMGetSourceFileName(s->module, &len);
}

static void external(Value global) {
    LLVMSetComdat(global, NULL);
    if (LLVMIsAGlobalVariable(global) && LLVMGetInitializer(global)) LLVMSetInitializer(global, NULL);
    LLVMSetLinkage(global, LLVMExternalLinkage);
    LLVMSetVisibility(global, LLVMDefaultVisibility);
    LLVMSetVisibility(global, LLVMHiddenVisibility);
}

static bool externalize(Builder *b, Source *s, Value g) {
    Entry *known = index_ptr(&b->round, &s->globals, g);
    if (known->count) return known->count == 1;
    known->count = 1;
    const char *original = name_of(g);
    if (b->r->settled && starts(original, JN_SYMBOL_ADDRESS)) {
        Value ready = md_item(global_metadata(b, g, KIND(b->ctx, READY)), 0);
        if (ready && LLVMIsAConstantInt(ready)) remember_field(b, original, address_of(g), LLVMConstIntGetZExtValue(ready));
    }
    if (starts(original, JN_SYMBOL_ADDRESS) || starts(original, "llvm.") || literal(g)) return true;
    if (starts(original, JN_SYMBOL_LOOP)) {
        external(g);
        LLVMSetSection(g, "");
        return true;
    }
    const char *name = original;
    bool private = LLVMGetLinkage(g) == LLVMPrivateLinkage;
    if (private) {
        char *label = alloc_bytes(&b->round, strlen(original) + 3);
        name = strcat(strcpy(label, ".L"), original);
    }
    const char *scope = local(g) ? source_file(s) : NULL;
    char symbol[32];
    if (LLVMIsThreadLocal(g)) {
        int64_t offset;
        if (!host->tls_offset(name, scope, &offset) && !host->tls_offset(original, scope, &offset)) {
            known->count = 2;
            return reject(b, "no thread-local ", name);
        }
        snprintf(symbol, sizeof symbol, JN_SYMBOL_TLS "%" PRIX64, (uint64_t)offset);
        LLVMSetThreadLocalMode(g, LLVMLocalExecTLSModel);
    } else {
        uint64_t address = 0;
        if (!host->data_address(name, scope, &address) && !(private && host->data_address(original, scope, &address))) {
            if (!scope && host->has_function(name)) {
                LLVMSetVisibility(g, LLVMDefaultVisibility);
                return true;
            }
            if (LLVMGetLinkage(g) != LLVMExternalWeakLinkage) {
                known->count = 2;
                return reject(b, "no address for ", name);
            }
        }
        snprintf(symbol, sizeof symbol, JN_SYMBOL_ADDRESS "%" PRIX64, address);
        if (b->r->settled && address) {
            uint64_t ready = 0;
            const char *final = final_flag(b, s, g);
            if (ends(original, JN_CLASS_READY)) remember_field(b, symbol, address, address);
            else if (final && (!*final || host->data_address(final, NULL, &ready))) remember_field(b, symbol, address, ready);
        }
    }
    Value same = LLVMGetNamedGlobal(s->module, symbol);
    if (same) {
        index_ptr(&b->round, &s->globals, same)->count = 1;
        LLVMReplaceAllUsesWith(g, same);
    }
    else {
        external(g);
        LLVMGlobalClearMetadata(g);
        LLVMSetValueName2(g, symbol, strlen(symbol));
    }
    return true;
}

static bool admit(Builder *, Source *, Value, Names *);

static bool reference(Builder *b, Source *s, Value f, Names *calls) {
    index_ptr(&b->round, &s->refs, f);
    const char *name = name_of(f);
    if (LLVMGetIntrinsicID(f) || starts(name, JN_SYMBOL_ADDRESS)) return true;
    bool hidden = LLVMGetVisibility(f) == LLVMHiddenVisibility;
    bool naked = attr(f, "naked");
    if (b->r->root_count && local(f) && !naked && admit(b, s, f, calls)) return true;
    Entry *known = lookup(&s->admitted, f, false, NULL);
    uint64_t address;
    if ((local(f) || hidden) && (!known || !known->count || (b->r->root_count && known->count == 2))
        && (naked || attr(f, "noinline")) && host->internal_function(name, local(f) ? source_file(s) : NULL, &address)) {
        delete_body(f);
        external(f);
        LLVMRemoveEnumAttributeAtIndex(f, LLVMAttributeFunctionIndex, LLVMGetEnumAttributeKindForName("naked", 5));
        char symbol[32];
        snprintf(symbol, sizeof symbol, JN_SYMBOL_ADDRESS "%" PRIX64, address);
        LLVMSetValueName2(f, symbol, strlen(symbol));
        return true;
    }
    if (local(f)) return admit(b, s, f, calls);
    if (hidden || LLVMGetLinkage(f) == LLVMLinkOnceODRLinkage) {
        if (!LLVMIsDeclaration(f)) return admit(b, s, f, calls);
        if (!host->has_function(name)) return reject(b, "no body for ", name);
        LLVMSetVisibility(f, LLVMDefaultVisibility);
        return true;
    }
    if (LLVMGetLinkage(f) == LLVMExternalWeakLinkage) return true;
    if (!starts(name, JN_RECORDED) && !host->has_function(name)) return reject(b, "no address for ", name);
    PUSH(&b->round, *calls, copy_text(&b->round, name));
    return true;
}

static void dismiss(Source *s, size_t admitted, size_t linked) {
    while (s->order.len > admitted) lookup(&s->admitted, s->order.data[--s->order.len], false, NULL)->count = 0;
    s->link.len = linked;
}

/* Disable the speculative TLS result cache. The linker may have renamed its variables. */
static void forget_results(Builder *b, Value f) {
    BLOCKS(block, f) {
        for (Value i = LLVMGetFirstInstruction(block), next; i; i = next) {
            next = LLVMGetNextInstruction(i);
            if (!LLVMIsALoadInst(i) && !LLVMIsAStoreInst(i)) continue;
            Value ptr = strip_casts(LLVMGetOperand(i, LLVMIsALoadInst(i) ? 0 : 1));
            Value fn = callee(ptr);
            if (fn && LLVMGetIntrinsicID(fn) == b->tls_id) ptr = strip_casts(LLVMGetOperand(ptr, 0));
            if (!LLVMIsAGlobalVariable(ptr) || !LLVMIsThreadLocal(ptr) || !starts(name_of(ptr), "__jn_spec.")) continue;
            if (LLVMIsALoadInst(i)) LLVMReplaceAllUsesWith(i, strstr(name_of(ptr), ".state")
                                                          ? LLVMConstAllOnes(LLVMTypeOf(i)) : LLVMConstNull(LLVMTypeOf(i)));
            LLVMInstructionEraseFromParent(i);
        }
    }
}

static bool admit(Builder *b, Source *s, Value f, Names *calls) {
    Entry *known = index_ptr(&b->round, &s->admitted, f);
    if (known->count) return known->count == 1;
    size_t admitted = s->order.len, linked = s->link.len;
    known->count = 1; /* recursion */
    PUSH(&b->round, s->order, f);
    const char *name = name_of(f);
    if (LLVMIsDeclaration(f)) {
        reject(b, "no body for ", name);
        goto refuse;
    }
    if (interposable(f) && LLVMGetLinkage(f) != LLVMLinkOnceODRLinkage) {
        reject(b, "replaceable function ", name);
        goto refuse;
    }
    LLVMRunFunctionPassManager(s->loader, f); /* without passes it only reads the body */
    forget_results(b, f);
    if (b->r->root_count && !key_of(b, f)) {
        size_t n = strlen(name) + 12;
        char *key = alloc_bytes(&b->round, n);
        if (local(f)) snprintf(key, n, "%s@%u", name, s->unit);
        else strcpy(key, name);
        LLVMMetadataRef text = LLVMMDStringInContext2(b->ctx, key, strlen(key));
        LLVMGlobalSetMetadata(f, b->key, LLVMMDNodeInContext2(b->ctx, &text, 1));
    }
    if (attr(f, "naked") || returns_twice(f)) {
        reject(b, "cannot copy ", name);
        goto refuse;
    }
    Values work = {0};
    Map seen = {0};
    if (LLVMHasPersonalityFn(f)) PUSH(&b->round, work, LLVMGetPersonalityFn(f));
    BLOCKS(block, f) INSTRUCTIONS(i, block) {
        int n = LLVMGetNumOperands(i);
        for (int j = 0; j < n; ++j) {
            Value v = LLVMGetOperand(i, j);
            if (LLVMIsAConstant(v)) PUSH(&b->round, work, v);
        }
    }
    while (work.len) {
        Value v = work.data[--work.len];
        if (index_ptr(&b->round, &seen, v)->count++) continue;
        if (LLVMIsABlockAddress(v) || LLVMIsAGlobalAlias(v) || LLVMIsAGlobalIFunc(v)) {
            reject(b, "cannot copy address in ", name);
            goto refuse;
        }
        if (LLVMIsAGlobalVariable(v)) {
            if (!externalize(b, s, v)) goto refuse;
        } else if (LLVMIsAFunction(v)) {
            if (v != f && !reference(b, s, v, calls)) goto refuse;
        } else if (LLVMIsAConstant(v)) {
            for (int j = 0; j < LLVMGetNumOperands(v); ++j) PUSH(&b->round, work, LLVMGetOperand(v, j));
        }
    }
    if (!local(f)) {
        LLVMSetComdat(f, NULL);
        LLVMSetVisibility(f, LLVMDefaultVisibility);
        if (LLVMGetLinkage(f) == LLVMLinkOnceODRLinkage) PUSH(&b->round, s->link, f);
    }
    return true;
refuse:
    dismiss(s, admitted, linked);
    known->count = 2;
    return false;
}

static uint32_t weight(Builder *b, const char *name) {
    uint32_t total = 0;
    for (size_t i = 0; i < b->r->edge_count; ++i) {
        const JnEdge *e = &b->r->edges[i];
        if (!strcmp(e->callee, name) && find(&b->tree, e->caller)) total += e->weight;
    }
    return total;
}

/* A recorded entry count is a fallback when a call has no local counters. */
static int recorded_heat(Builder *b, Value f) {
    Value count = md_item(global_metadata(b, f, b->prof), 1);
    if (!count || !LLVMIsAConstantInt(count)) return 0;
    LLVMMetadataRef summary = LLVMGetModuleFlag(b->out, "ProfileSummary", 14);
    if (!summary) return 0;
    Value detail = md_item(md_item(LLVMMetadataAsValue(b->ctx, summary), 9), 1);
    Value hot = md_item(md_item(detail, HOT_CUTOFF), 1), cold = md_item(md_item(detail, COLD_CUTOFF), 1);
    if (!hot || !cold || !LLVMIsAConstantInt(hot) || !LLVMIsAConstantInt(cold)) return 0;
    uint64_t n = LLVMConstIntGetZExtValue(count);
    return n >= LLVMConstIntGetZExtValue(hot) ? 1 : n <= LLVMConstIntGetZExtValue(cold) ? -1 : 0;
}

static bool import(Builder *b, const char *name, bool root, double limit, double base) {
    Value have = LLVMGetNamedFunction(b->out, name);
    if (have && !LLVMIsDeclaration(have)) return true;
    if (find(&b->refused, name)) return false;
    const Counted *profile = profile_find(b->r->profile, name);
    const Unit *compact = profile ? profile->unit : NULL;
    uint32_t unit = 0, size = 1;
    if (!compact && !host->find_function(name, &unit, &size)) {
        put(&b->mem, &b->refused, name);
        return reject(b, "no bitcode for ", name);
    }
    if (!root && size > limit * 4) return reject(b, "too large", "");
    Source *s = open_unit(b, unit, compact);
    Value f = s ? LLVMGetNamedFunction(s->module, name) : NULL;
    if (f) for (size_t i = 0; i < s->link.len; ++i) if (s->link.data[i] == f) return true;
    Names calls = {0};
    size_t admitted = s ? s->order.len : 0, linked = s ? s->link.len : 0;
    if (!f || (!root && (attr(f, "noinline") || attr(f, "cold") || attr(f, "noreturn"))) || !admit(b, s, f, &calls)) {
        put(&b->mem, &b->refused, name);
        return f ? false : reject(b, "no bitcode for ", name);
    }
    size_t count = admitted == s->order.len ? instruction_count(f) : 0;
    for (size_t i = admitted; i < s->order.len; ++i) count += instruction_count(s->order.data[i]);
    if (!root && (instruction_count(f) > limit || count > limit * 2 || count > b->budget)) {
        dismiss(s, admitted, linked);
        return reject(b, "too large", "");
    }
    b->budget = count < b->budget ? b->budget - count : 0;
    LLVMSetLinkage(f, root ? LLVMExternalLinkage : LLVMAvailableExternallyLinkage);
    PUSH(&b->round, s->link, f);
    put(&b->mem, &b->tree, name);
    int heat = b->r->root_count ? 0 : recorded_heat(b, f);
    for (size_t i = 0; i < calls.len; ++i) {
        const char *target = calls.data[i];
        if (b->r->root_count && !starts(target, JN_RECORDED)) continue;
        PUSH(&b->mem, b->queue, (Candidate){copy_text(&b->mem, target), root || heat > 0 ? base : base * 0.7, heat});
    }
    return true;
}

static void set_string_attr(Builder *b, Value v, const char *key, const char *value, bool call) {
    LLVMAttributeRef a = LLVMCreateStringAttribute(b->ctx, key, strlen(key), value, strlen(value));
    if (call) LLVMAddCallSiteAttribute(v, LLVMAttributeFunctionIndex, a);
    else LLVMAddAttributeAtIndex(v, LLVMAttributeFunctionIndex, a);
}

/* Copy just the admitted bodies. The two modules share their context, so their types and constants are identical. */
static bool move_unit(Builder *b, Source *s) {
    Map functions = {0};
    for (size_t i = 0; i < s->order.len; ++i) index_ptr(&b->round, &s->refs, s->order.data[i]);
    /* Counter numbering must not depend on allocation addresses. */
    FUNCTIONS(f, s->module) {
        if (!lookup(&s->refs, f, false, NULL)) continue;
        if (!LLVMGetFirstUse(f) && !lookup(&s->admitted, f, false, NULL)) continue;
        Value dst = local(f) ? NULL : LLVMGetNamedFunction(b->out, name_of(f));
        if (!dst) {
            dst = LLVMAddFunction(b->out, name_of(f), LLVMGlobalGetValueType(f));
            copy_attributes(b, f, dst);
            if (LLVMGetLinkage(f) == LLVMExternalWeakLinkage) LLVMSetLinkage(dst, LLVMExternalWeakLinkage);
        }
        index_ptr(&b->round, &functions, f)->ptr = dst;
        LLVMReplaceAllUsesWith(f, dst);
    }
    GLOBALS(g, s->module) {
        Entry *e = lookup(&s->globals, g, false, NULL);
        if (!e || e->count != 1 || !LLVMGetFirstUse(g)) continue;
        Value dst = local(g) ? NULL : LLVMGetNamedGlobal(b->out, name_of(g));
        if (!dst) {
            dst = LLVMAddGlobalInAddressSpace(b->out, LLVMGlobalGetValueType(g), name_of(g),
                                            LLVMGetPointerAddressSpace(LLVMTypeOf(g)));
            LLVMSetGlobalConstant(dst, LLVMIsGlobalConstant(g));
            LLVMSetThreadLocalMode(dst, LLVMGetThreadLocalMode(g));
            LLVMSetAlignment(dst, LLVMGetAlignment(g));
            LLVMSetUnnamedAddress(dst, LLVMGetUnnamedAddress(g));
            if (literal(g)) {
                LLVMSetInitializer(dst, LLVMGetInitializer(g));
                LLVMSetLinkage(dst, LLVMGetLinkage(g));
            } else if (starts(name_of(g), JN_SYMBOL_ADDRESS) || starts(name_of(g), JN_SYMBOL_LOOP)) {
                LLVMSetVisibility(dst, LLVMHiddenVisibility);
            }
            Entry *field = find(&b->finals, name_of(g));
            if (field) {
                LLVMMetadataRef ready = md_int(b->ctx, 64, ((Field *)field->ptr)->ready);
                LLVMGlobalSetMetadata(dst, KIND(b->ctx, READY), LLVMMDNodeInContext2(b->ctx, &ready, 1));
            }
        }
        LLVMReplaceAllUsesWith(g, dst);
    }
    for (size_t i = 0; i < s->order.len; ++i) {
        Value f = s->order.data[i];
        Value dst = lookup(&functions, f, false, NULL)->ptr;
        if (!LLVMIsDeclaration(dst) || LLVMIsDeclaration(f)) continue;
        /* Cross-unit calls may use an opaque, variadic declaration. Keep the definition's actual signature. */
        if (LLVMGlobalGetValueType(dst) != LLVMGlobalGetValueType(f)) {
            LLVMSetValueName2(dst, "", 0);
            Value definition = LLVMAddFunction(b->out, name_of(f), LLVMGlobalGetValueType(f));
            LLVMReplaceAllUsesWith(dst, definition);
            LLVMDeleteFunction(dst);
            dst = definition;
        }
        move_body(b, f, dst);
    }
    return true;
}

static bool link_units(Builder *b) {
    for (Source *s = b->sources; s; s = s->next)
        if (s->link.len && !move_unit(b, s)) return false;
    close_sources(b);
    bool recorded = false;
    FUNCTIONS(f, b->out) {
        if (LLVMGetIntrinsicID(f)) continue;
        if (!local(f) && LLVMGetLinkage(f) != LLVMExternalWeakLinkage) LLVMSetVisibility(f, LLVMHiddenVisibility);
        if (LLVMIsDeclaration(f)) continue;
        LLVMSetComdat(f, NULL);
        const char *keys[] = {"target-cpu", "tune-cpu", "target-features", "patchable-function-entry", "patchable-function-prefix",
                              "fentry-call", "mnop-mcount"};
        for (int i = 0; i < 7; ++i) LLVMRemoveStringAttributeAtIndex(f, LLVMAttributeFunctionIndex, keys[i], strlen(keys[i]));
        if (LLVMHasPrefixData(f)) LLVMSetPrefixData(f, NULL);
        if (LLVMHasPrologueData(f)) LLVMSetPrologueData(f, NULL);
        set_string_attr(b, f, "target-cpu", cpu, false);
        set_string_attr(b, f, "target-features", features, false);
        if (starts(name_of(f), JN_RECORDED)) {
            LLVMAddAttributeAtIndex(f, LLVMAttributeFunctionIndex,
                LLVMCreateEnumAttribute(b->ctx, LLVMGetEnumAttributeKindForName("alwaysinline", 12), 0));
            recorded = true;
        }
    }
    return !recorded || run_passes(b, NULL, "always-inline");
}

/* A newly imported caller can raise an edge's weight. Retry deferred candidates in stable heat order. */
static bool import_queue(Builder *b) {
    for (bool progress = true; progress;) {
        progress = false;
        Queue now = b->queue, later = {0};
        b->queue = (Queue){0};
        for (int heat = 1; heat >= -1; --heat) {
            for (size_t i = 0; i < now.len; ++i) {
                Candidate c = now.data[i];
                if (c.heat != heat || find(&b->tree, c.name) || find(&b->refused, c.name)) continue;
                double limit = heat > 0 ? c.base * 10 : heat < 0 ? 0 : c.base;
                if ((starts(c.name, JN_RECORDED) || weight(b, c.name) >= b->r->hot_weight) && limit < b->r->inline_size)
                    limit = b->r->inline_size;
                if (import(b, c.name, false, limit, c.base)) progress = true;
                else if (!find(&b->refused, c.name)) PUSH(&b->mem, later, c);
            }
        }
        for (size_t i = 0; i < later.len; ++i) PUSH(&b->mem, b->queue, later.data[i]);
    }
    return link_units(b);
}

/* Virtual dispatch. */
static bool pointer(Value v) { return LLVMGetTypeKind(LLVMTypeOf(v)) == LLVMPointerTypeKind; }
static bool integer(Value v, unsigned bits) {
    return LLVMGetTypeKind(LLVMTypeOf(v)) == LLVMIntegerTypeKind && LLVMGetIntTypeWidth(LLVMTypeOf(v)) == bits;
}

static bool simple_load(Value i, unsigned bits) {
    return LLVMIsALoadInst(i) && integer(i, bits) && !LLVMGetVolatile(i) && LLVMGetOrdering(i) == LLVMAtomicOrderingNotAtomic;
}

static Value checked_class(Builder *b, Value i) {
    if (!simple_load(i, 64)) return NULL;
    int64_t offset;
    Value base = base_of(LLVMGetOperand(i, 0), b->layout, &offset);
    return offset == JN_CLASS_NUMBER && LLVMIsAInstruction(base) ? base : NULL;
}

static Value class_of(Value call) {
    Value v = LLVMGetCalledValue(call);
    bool looked = false;
    for (int step = 0; step < 16; ++step) {
        if (LLVMIsAGetElementPtrInst(v) || (LLVMIsAConstantExpr(v) && LLVMGetConstOpcode(v) == LLVMGetElementPtr)) {
            for (int i = 1; i < LLVMGetNumOperands(v); ++i) if (!LLVMIsAConstantInt(LLVMGetOperand(v, i))) return NULL;
        } else if (LLVMIsALoadInst(v)) {
            if (!pointer(v)) return NULL;
            looked = true;
        } else {
            Value f = callee(v);
            if (!f || strcmp(name_of(f), JN_ITABLE_SEARCH)) break;
        }
        v = LLVMGetOperand(v, 0);
    }
    return looked && LLVMIsAInstruction(v) && pointer(v) ? v : NULL;
}

static void sink_lookup(Builder *b, Value call, Value receiver) {
    Value before = call, i = LLVMGetCalledValue(call);
    while (i != receiver && one_use(i) && (LLVMIsALoadInst(i) || LLVMIsAGetElementPtrInst(i) || LLVMIsACallInst(i))) {
        insert_before(b, i, before);
        before = i;
        i = LLVMGetOperand(i, 0);
    }
}

static void inline_threshold(Builder *b, Value call) {
    char text[16];
    snprintf(text, sizeof text, "%u", b->r->inline_size * 6);
    set_string_attr(b, call, "function-inline-threshold", text, true);
}

static void increment(Builder *b, LLVMTypeRef type, Value slot) {
    Value old = LLVMBuildLoad2(b->ir, type, slot, "");
    LLVMBuildStore(b->ir, LLVMBuildAdd(b->ir, old, LLVMConstInt(type, 1, false), ""), slot);
}

static void count_guard(Builder *b, Value call, unsigned which) {
    LLVMTypeRef i32 = LLVMInt32TypeInContext(b->ctx), pair = LLVMArrayType2(i32, 2);
    Value g = LLVMGetNamedGlobal(b->out, JN_SYMBOL_GUARDS);
    if (!g) {
        g = LLVMAddGlobal(b->out, pair, JN_SYMBOL_GUARDS);
        LLVMSetThreadLocalMode(g, LLVMLocalExecTLSModel);
        LLVMSetVisibility(g, LLVMHiddenVisibility);
    }
    LLVMPositionBuilderBefore(b->ir, call);
    LLVMTypeRef ptr = LLVMTypeOf(g);
    Value fn = LLVMGetIntrinsicDeclaration(b->out, b->tls_id, &ptr, 1);
    Value addr = LLVMBuildCall2(b->ir, LLVMGlobalGetValueType(fn), fn, &g, 1, "");
    Value indices[] = {LLVMConstNull(i32), LLVMConstInt(i32, which, false)};
    increment(b, i32, LLVMBuildInBoundsGEP2(b->ir, pair, addr, indices, 2, ""));
}

/* A receiver keeps its class even across calls that can change its fields. */
static void mark_receiver(Builder *b, Value call, Value receiver) {
    if (!b->r->profile || b->r->instrument || !LLVMGetNumArgOperands(call) || !LLVMIsAIntToPtrInst(receiver)) return;
    if (!starts(name_of(LLVMGetBasicBlockParent(LLVMGetInstructionParent(call))), "fn_")) return;
    Value shift = LLVMGetOperand(receiver, 0);
    if (!LLVMIsAInstruction(shift) || LLVMGetInstructionOpcode(shift) != LLVMShl) return;
    Value amount = LLVMGetOperand(shift, 1), ext = LLVMGetOperand(shift, 0);
    if (!LLVMIsAConstantInt(amount) || LLVMConstIntGetZExtValue(amount) != 3 || !LLVMIsAZExtInst(ext)) return;
    Value load = LLVMGetOperand(ext, 0);
    if (simple_load(load, 32) && LLVMGetOperand(load, 0) == LLVMGetOperand(call, 0))
        LLVMSetMetadata(load, b->invariant, md_node(b->ctx, NULL, 0));
}

static int promote(Builder *b, Site site) {
    Value call = site.call, receiver = class_of(call), guessed[3];
    if (must_tail(call)) return 0;
    int n = 0;
    uint64_t total = site.total, scale = total / UINT32_MAX + 1;
    for (size_t i = 0; i < site.n; ++i) {
        Target *t = &site.targets[i];
        Value f = LLVMGetNamedFunction(b->out, t->name);
        if (!f || LLVMIsDeclaration(f)) continue;
        uint64_t classes[3], known = 0;
        size_t k = 0;
        while (receiver && k < t->n && k < 3 && t->classes[k].count * 20 >= t->count) {
            known += t->classes[k].count;
            classes[k] = t->classes[k].address;
            k++;
        }
        bool compare = known && known * 10 >= t->count * 9;
        uint64_t hits = compare ? known : t->count, rest = total > hits ? total - hits : 0;
        Value direct = promote_call(b, call, f, receiver, classes, compare ? k : 0, hits / scale, rest / scale + 1);
        if (!direct) continue;
        if (compare) {
            receiver = class_of(call);
            if (receiver) mark_receiver(b, call, receiver);
            sink_lookup(b, call, receiver);
        }
        LLVMSetMetadata(direct, b->prof, NULL);
        if (!b->r->root_count) inline_threshold(b, direct);
        index_ptr(&b->mem, &b->promoted, direct);
        guessed[n++] = direct;
        total = rest;
    }
    if (n && b->r->guards) {
        for (int i = 0; i < n; ++i) count_guard(b, guessed[i], 0);
        count_guard(b, call, 1);
    }
    b->result->guards += n;
    return n;
}

static void save_site(Builder *b, Sites *sites, Value call, Target *targets, size_t n, uint64_t total) {
    if (!n) return;
    Target *copy = alloc_bytes(&b->mem, n * sizeof *copy);
    memcpy(copy, targets, n * sizeof *copy);
    PUSH(&b->mem, *sites, (Site){call, copy, n, total});
}

static void sampled_targets(Builder *b, Sites *sites, Value f, Value call, Map *direct) {
    int64_t offsets[4];
    int n = 0;
    Value v = strip_casts(LLVMGetCalledValue(call));
    if (LLVMIsAPHINode(v)) {
        Value phi = v;
        for (unsigned i = 0; i < LLVMCountIncoming(phi); ++i)
            if (LLVMIsALoadInst(LLVMGetIncomingValue(phi, i))) v = LLVMGetIncomingValue(phi, i);
    }
    while (n < 4 && LLVMIsALoadInst(v) && pointer(v)) v = base_of(LLVMGetOperand(v, 0), b->layout, &offsets[n++]);
    if (n < 2) return;
    for (int i = 0; i < n / 2; ++i) {
        int64_t tmp = offsets[i];
        offsets[i] = offsets[n - i - 1];
        offsets[n - i - 1] = tmp;
    }
    for (int own = 1; own >= 0; --own) {
        uint64_t total = 0;
        Map counts = {0};
        Names names = {0};
        for (size_t i = 0; i < b->r->edge_count; ++i) {
            const JnEdge *e = &b->r->edges[i];
            if (own ? strcmp(name_of(f), e->caller) != 0 : !find(&b->tree, e->caller)) continue;
            if (find(direct, e->callee) || !host->dispatches_to(e->callee, offsets, n)) continue;
            if (!find(&counts, e->callee)) PUSH(&b->mem, names, e->callee);
            put(&b->mem, &counts, e->callee)->count += e->weight;
            total += e->weight;
        }
        if (!total || total < b->r->hot_weight) continue;
        Target top[2] = {0};
        for (size_t i = 0; i < names.len; ++i) {
            Target item = {.name = names.data[i], .count = find(&counts, names.data[i])->count};
            if (item.count > top[0].count) {
                top[1] = top[0];
                top[0] = item;
            } else if (item.count > top[1].count) top[1] = item;
        }
        if ((top[0].count + top[1].count) * 10 >= total * 9)
            save_site(b, sites, call, top, top[0].count * 10 >= total * 9 ? 1 : 2, total);
        return;
    }
}

static int promote_sampled(Builder *b) {
    Sites sites = {0};
    FUNCTIONS(f, b->out) {
        if (LLVMIsDeclaration(f)) continue;
        Map direct = {0};
        Values virtual_calls = {0};
        BLOCKS(block, f) INSTRUCTIONS(i, block) {
            if (!is_call(i)) continue;
            Value target = callee(i);
            if (target && !lookup(&b->promoted, i, false, NULL)) put(&b->mem, &direct, name_of(target));
            if (indirect(i) && !index_ptr(&b->mem, &b->decided, i)->count++) PUSH(&b->mem, virtual_calls, i);
        }
        for (size_t i = 0; i < virtual_calls.len; ++i) sampled_targets(b, &sites, f, virtual_calls.data[i], &direct);
    }
    bool any = false;
    for (size_t i = 0; i < sites.len; ++i)
        for (size_t j = 0; j < sites.data[i].n; ++j)
            any |= import(b, sites.data[i].targets[j].name, false, b->r->inline_size, 100);
    if (!any) return 0;
    if (!import_queue(b)) return -1;
    int count = 0;
    for (size_t i = 0; i < sites.len; ++i) count += promote(b, sites.data[i]);
    return count;
}

/* Counters. Number blocks and sites identically when collecting and applying the profile. */
typedef struct { VECTOR(Block) blocks; Values sites; } Measurements;
typedef struct { Value counters, note; LLVMTypeRef i64; } Instrumentation;

static void measure(Builder *b, Value f, Measurements *m, bool region) {
    if (!run_passes(b, f, "break-crit-edges")) return;
    BLOCKS(block, f) {
        PUSH(&b->mem, m->blocks, block);
        INSTRUCTIONS(i, block) {
            if (is_call(i) ? indirect(i) && !must_tail(i) : region && checked_class(b, i))
                PUSH(&b->mem, m->sites, i);
        }
    }
}

static size_t words(const Measurements *m) { return m->blocks.len + m->sites.len * JN_SITE_WORDS; }

static Instrumentation instrumentation(Builder *b) {
    LLVMTypeRef i64 = LLVMInt64TypeInContext(b->ctx), ptr = LLVMPointerTypeInContext(b->ctx, 0);
    Value counters = LLVMAddGlobal(b->out, LLVMArrayType2(i64, 0), JN_SYMBOL_COUNTERS);
    LLVMSetVisibility(counters, LLVMHiddenVisibility);
    LLVMTypeRef args[] = {ptr, ptr, ptr};
    LLVMTypeRef type = LLVMFunctionType(LLVMVoidTypeInContext(b->ctx), args, 3, false);
    Value note = LLVMGetNamedFunction(b->out, "jn_jit_count_target");
    if (!note) note = LLVMAddFunction(b->out, "jn_jit_count_target", type);
    LLVMSetFunctionCallConv(note, JN_COUNTING_CONVENTION);
    LLVMAddAttributeAtIndex(note, LLVMAttributeFunctionIndex,
        LLVMCreateEnumAttribute(b->ctx, LLVMGetEnumAttributeKindForName("nounwind", 8), 0));
    return (Instrumentation){counters, note, i64};
}

static Value slot(Instrumentation inst, size_t index) {
    Value offset = LLVMConstInt(inst.i64, index, false);
    return LLVMConstInBoundsGEP2(inst.i64, inst.counters, &offset, 1);
}

static void instrument(Builder *b, Instrumentation inst, const Measurements *m) {
    size_t next = b->result->count_words;
    for (size_t i = 0; i < m->blocks.len; ++i, ++next) {
        Value at = insertion_point(m->blocks.data[i]);
        while (at && LLVMIsAAllocaInst(at)) at = LLVMGetNextInstruction(at);
        if (!at) continue;
        LLVMPositionBuilderBefore(b->ir, at);
        increment(b, inst.i64, slot(inst, next));
    }
    Value none = LLVMConstNull(LLVMPointerTypeInContext(b->ctx, 0));
    for (size_t i = 0; i < m->sites.len; ++i, next += JN_SITE_WORDS) {
        Value site = m->sites.data[i];
        Value type = is_call(site) ? class_of(site) : checked_class(b, site);
        Value args[] = {slot(inst, next), is_call(site) ? LLVMGetCalledValue(site) : none, type ? type : none};
        LLVMPositionBuilderBefore(b->ir, site);
        Value note = LLVMBuildCall2(b->ir, LLVMGlobalGetValueType(inst.note), inst.note, args, 3, "");
        LLVMSetInstructionCallConv(note, JN_COUNTING_CONVENTION);
    }
    b->result->count_words = next;
}

static void weigh(Builder *b, Value f, const uint64_t *counts) {
    Map blocks = {0};
    size_t i = 0;
    BLOCKS(block, f) index_ptr(&b->mem, &blocks, block)->count = counts[i++];
    BLOCKS(block, f) {
        Value term = LLVMGetBasicBlockTerminator(block);
        LLVMSetMetadata(term, b->prof, NULL);
        unsigned n = LLVMGetNumSuccessors(term);
        if (n < 2 || is_call(term) || LLVMIsAIndirectBrInst(term) || !index_ptr(&b->mem, &blocks, block)->count) continue;
        uint64_t top = 1;
        uint32_t small[8], *weights = n <= 8 ? small : alloc_bytes(&b->mem, n * sizeof *weights);
        for (unsigned j = 0; j < n; ++j) {
            uint64_t count = index_ptr(&b->mem, &blocks, LLVMGetSuccessor(term, j))->count;
            if (count > top) top = count;
        }
        uint64_t scale = top / UINT32_MAX + 1;
        for (unsigned j = 0; j < n; ++j)
            weights[j] = index_ptr(&b->mem, &blocks, LLVMGetSuccessor(term, j))->count / scale;
        branch_weights(b, term, weights, n);
    }
    LLVMGlobalSetMetadata(f, b->prof, md_pair(b->ctx, "function_entry_count", md_int(b->ctx, 64, i ? counts[0] : 0)));
}

static bool apply_counts(Builder *b, const Measurements *m) {
    if (words(m) != b->r->count_words) return fail(b, "the counters belong to other code");
    Summary summary = {0};
    const uint64_t *at = b->r->counts;
    FUNCTIONS(f, b->out) {
        if (LLVMIsDeclaration(f)) continue;
        size_t n = LLVMCountBasicBlocks(f);
        weigh(b, f, at);
        record(&b->mem, &summary, at, n);
        at += n;
    }
    finish_summary(&summary);
    set_summary(b->out, &summary);
    for (size_t i = 0; i < m->sites.len; ++i, at += JN_SITE_WORDS) {
        Target targets[JN_SITE_TARGETS];
        uint64_t total;
        size_t n = read_site(at, targets, &total), keep = 0;
        while (keep < 2 && keep < n && total >= 64 && targets[keep].count * 100 >= total * 30
               && import(b, targets[keep].name, false, b->r->inline_size, 100)) keep++;
        save_site(b, &b->sites, m->sites.data[i], targets, keep, total);
    }
    if (!b->sites.len) return true;
    if (!import_queue(b)) return false;
    for (size_t i = 0; i < b->sites.len; ++i) promote(b, b->sites.data[i]);
    return true;
}

static bool copy_buffer(Builder *b, LLVMMemoryBufferRef buffer, char **data, size_t *size) {
    size_t n = LLVMGetBufferSize(buffer);
    *data = malloc(n + 1);
    if (*data) {
        memcpy(*data, LLVMGetBufferStart(buffer), n);
        (*data)[n] = 0;
        *size = n;
    }
    LLVMDisposeMemoryBuffer(buffer);
    return *data || fail(b, "out of memory");
}

/* Bytes for the caller, who frees them. */
typedef struct {
    char **data;
    size_t *size, room;
    bool failed;
} Output;

static void write_out(Output *o, const void *bytes, size_t n) {
    if (!o->failed && *o->size + n > o->room) {
        size_t room = 2 * (*o->size + n) + 256;
        char *data = realloc(*o->data, room);
        if (data) *o->data = data, o->room = room;
        else o->failed = true;
    }
    if (o->failed) return;
    memcpy(*o->data + *o->size, bytes, n);
    *o->size += n;
}

/* Region layouts consist of block/site counts, a key and the directly called functions by block. */
static bool count_region(Builder *b) {
    JnCompiled *result = b->result;
    if (!copy_buffer(b, LLVMWriteBitcodeToMemoryBuffer(b->out), &result->bitcode, &result->bitcode_size)) return false;
    Instrumentation inst = instrumentation(b);
    Output layout = {&result->layout, &result->layout_size, 0, false};
    FUNCTIONS(f, b->out) {
        if (LLVMIsDeclaration(f)) continue;
        const char *key = key_of(b, f);
        if (!key || !*key) continue;
        Measurements m = {0};
        measure(b, f, &m, true);
        uint32_t sizes[] = {m.blocks.len, m.sites.len};
        write_out(&layout, sizes, sizeof sizes);
        write_out(&layout, key, strlen(key) + 1);
        VECTOR(Edge) calls = {0};
        for (uint32_t j = 0; j < m.blocks.len; ++j) {
            INSTRUCTIONS(i, m.blocks.data[j]) {
                Value fn = callee(i);
                if (fn && !LLVMGetIntrinsicID(fn) && !local(fn) && !starts(name_of(fn), JN_SYMBOL_ADDRESS))
                    PUSH(&b->mem, calls, (Edge){j, name_of(fn)});
            }
        }
        uint32_t count = calls.len;
        write_out(&layout, &count, sizeof count);
        for (size_t i = 0; i < calls.len; ++i) {
            Edge edge = calls.data[i];
            write_out(&layout, &edge.block, sizeof edge.block);
            write_out(&layout, edge.name, strlen(edge.name) + 1);
        }
        instrument(b, inst, &m);
    }
    return !layout.failed || fail(b, "out of memory");
}

typedef struct { uint64_t hot, cold; double reach; } Limits;

static void want(Builder *b, Limits limits, const char *name, uint64_t count) {
    if (count <= limits.cold) return;
    bool hot = count >= limits.hot;
    Wanted item = {copy_text(&b->mem, name), count, hot ? 1000 : 100 * limits.reach,
                   hot ? limits.reach : limits.reach * 0.7, b->calls.len};
    PUSH(&b->mem, b->calls, item);
}

static void want_calls(Builder *b, Value f, Limits limits) {
    Measurements m = {0};
    measure(b, f, &m, true);
    const char *key = key_of(b, f);
    const Counted *c = key ? profile_find(b->r->profile, key) : NULL;
    if (!c || c->blocks != m.blocks.len || c->sites != m.sites.len) return;
    weigh(b, f, c->words);
    Entry *left = find(&b->reach, name_of(f));
    limits.reach = left ? left->reach : 1;
    for (size_t j = 0; j < m.blocks.len; ++j) {
        INSTRUCTIONS(i, m.blocks.data[j]) {
            Value fn = callee(i);
            if (fn && LLVMIsDeclaration(fn) && !LLVMGetIntrinsicID(fn)) want(b, limits, name_of(fn), c->words[j]);
        }
    }
    for (size_t i = 0; i < m.sites.len; ++i) {
        Value site = m.sites.data[i];
        const uint64_t *seen = c->words + c->blocks + i * JN_SITE_WORDS;
        if (LLVMIsALoadInst(site)) {
            Check check = {.load = site, .total = seen[3 * JN_SITE_TARGETS]};
            for (int j = 0; j < JN_SITE_CLASSES; ++j) {
                check.total += seen[3 * j + 2];
                if (seen[3 * j]) add_class(check.classes, &check.n, (Class){seen[3 * j], seen[3 * j + 2]});
            }
            if (check.n > 2) check.n = 2;
            uint64_t known = 0;
            for (size_t j = 0; j < check.n; ++j) known += check.classes[j].count;
            if (check.total > limits.cold && known * 10 >= check.total * 8) PUSH(&b->mem, b->checks, check);
            continue;
        }
        Target targets[JN_SITE_TARGETS];
        uint64_t total;
        size_t n = read_site(seen, targets, &total), keep = 0;
        if (total <= limits.cold) continue;
        uint64_t rest = total;
        while (keep < n && keep < 3 && targets[keep].count * 10 >= rest * 3 && targets[keep].count * 20 >= total) {
            rest -= targets[keep].count;
            want(b, limits, targets[keep].name, targets[keep].count);
            ++keep;
        }
        save_site(b, &b->sites, site, targets, keep, total);
    }
}

static int hottest_first(const void *a, const void *b) {
    const Wanted *x = a, *y = b;
    if (x->count != y->count) return x->count > y->count ? -1 : 1;
    return (x->order > y->order) - (x->order < y->order);
}

static void guess_number(Builder *b, Check check) {
    Value type = checked_class(b, check.load);
    if (!type) return;
    uint64_t total = check.total, scale = total / UINT32_MAX + 1;
    for (size_t i = 0; i < check.n; ++i) {
        Class c = check.classes[i];
        uint64_t rest = total > c.count ? total - c.count : 0, number;
        memcpy(&number, (const char *)(uintptr_t)c.address + JN_CLASS_NUMBER, sizeof number);
        LLVMPositionBuilderBefore(b->ir, check.load);
        Value same = equal_address(b, type, c.address);
        Value known = LLVMConstInt(LLVMTypeOf(check.load), number, false);
        split_guard(b, check.load, known, same, c.count / scale, rest / scale + 1);
        total = rest;
    }
}

static bool shape_region(Builder *b) {
    const Profile *p = b->r->profile;
    if (!p || p->invalid || !p->summary.functions) return fail(b, "missing region profile");
    set_summary(b->out, &p->summary);
    Limits limits = {.hot = p->summary.minimum[HOT_CUTOFF], .cold = p->summary.minimum[COLD_CUTOFF]};
    for (int round = 0; round < 8; ++round) {
        FUNCTIONS(f, b->out) {
            if (!LLVMIsDeclaration(f) && !index_ptr(&b->mem, &b->weighed, f)->count++) want_calls(b, f, limits);
        }
        if (!b->calls.len) break;
        qsort(b->calls.data, b->calls.len, sizeof(Wanted), hottest_first);
        bool any = false;
        for (size_t i = 0; i < b->calls.len; ++i) {
            Wanted w = b->calls.data[i];
            if (find(&b->tree, w.name) || find(&b->refused, w.name) || !import(b, w.name, false, w.limit, 100)) continue;
            Entry *left = put(&b->mem, &b->reach, w.name);
            if (left->reach < w.reach) left->reach = w.reach;
            any = true;
        }
        b->calls.len = 0;
        if (!any) break;
        if (!import_queue(b)) return false;
    }
    for (size_t i = 0; i < b->sites.len; ++i) promote(b, b->sites.data[i]);
    for (size_t i = 0; i < b->checks.len; ++i) guess_number(b, b->checks.data[i]);
    return true;
}

/* A missing symbol must only disqualify the functions which need it. */
static void prune(Builder *b) {
    for (bool again = true; again;) {
        again = false;
        FUNCTIONS(f, b->out) {
            if (!LLVMIsDeclaration(f) || LLVMGetIntrinsicID(f) || !LLVMGetFirstUse(f)
                || starts(name_of(f), JN_SYMBOL_ADDRESS) || LLVMGetLinkage(f) == LLVMExternalWeakLinkage
                || host->has_function(name_of(f))) continue;
            Map users = {0}, seen = {0};
            Values work = {0};
            USES(u, f) PUSH(&b->mem, work, LLVMGetUser(u));
            while (work.len) {
                Value v = work.data[--work.len];
                if (index_ptr(&b->mem, &seen, v)->count++) continue;
                if (LLVMIsAInstruction(v)) index_ptr(&b->mem, &users, LLVMGetBasicBlockParent(LLVMGetInstructionParent(v)));
                else if (LLVMIsAFunction(v)) index_ptr(&b->mem, &users, v);
                else USES(u, v) PUSH(&b->mem, work, LLVMGetUser(u));
            }
            EACH_ENTRY(e, users) {
                if (LLVMIsDeclaration((Value)e->key)) continue;
                delete_body((Value)e->key);
                again = true;
            }
        }
    }
}

/* Initialized classes and final fields can be folded for this run. */
static Value constant_word(Builder *b, LLVMTypeRef type, uint64_t word) {
    switch (LLVMGetTypeKind(type)) {
        case LLVMPointerTypeKind:
            return word ? LLVMConstIntToPtr(LLVMConstInt(LLVMInt64TypeInContext(b->ctx), word, false), type) : LLVMConstNull(type);
        case LLVMFloatTypeKind:
            return LLVMConstBitCast(LLVMConstInt(LLVMInt32TypeInContext(b->ctx), word, false), type);
        case LLVMDoubleTypeKind:
            return LLVMConstBitCast(LLVMConstInt(LLVMInt64TypeInContext(b->ctx), word, false), type);
        case LLVMIntegerTypeKind:
            return LLVMGetIntTypeWidth(type) <= 64 ? LLVMConstInt(type, word, false) : NULL;
        default: return NULL;
    }
}

static size_t upper_bound(Builder *b, uint64_t address) {
    size_t lo = 0, hi = b->objects.len;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        if (b->objects.data[mid] <= address) lo = mid + 1;
        else hi = mid;
    }
    return lo;
}

/* Let LLVM's constant builder evaluate the address arithmetic exposed by a final load. */
static Value fold(Builder *b, Value i) {
    int count = LLVMGetNumOperands(i);
    if (!count || count > 16) return NULL;
    Value args[16];
    for (int j = 0; j < count; ++j) {
        args[j] = LLVMGetOperand(i, j);
        if (!LLVMIsAConstant(args[j])) return NULL;
    }
    LLVMOpcode op = opcode(i);
    LLVMTypeRef type = LLVMTypeOf(i);
    LLVMClearInsertionPosition(b->ir);
    Value v;
    switch (op) {
        case LLVMIntToPtr: case LLVMPtrToInt: case LLVMBitCast: case LLVMZExt: case LLVMSExt: case LLVMTrunc:
            v = LLVMBuildCast(b->ir, op, args[0], type, ""); break;
        case LLVMAdd: case LLVMSub: case LLVMMul: case LLVMAnd: case LLVMOr: case LLVMXor:
        case LLVMShl: case LLVMLShr: case LLVMAShr:
            v = LLVMBuildBinOp(b->ir, op, args[0], args[1], ""); break;
        case LLVMICmp:
            v = LLVMBuildICmp(b->ir, LLVMGetICmpPredicate(i), args[0], args[1], ""); break;
        case LLVMSelect:
            v = LLVMBuildSelect(b->ir, args[0], args[1], args[2], ""); break;
        case LLVMGetElementPtr:
            v = LLVMBuildGEP2(b->ir, LLVMGetGEPSourceElementType(i), args[0], args + 1, count - 1, ""); break;
        default: return NULL;
    }
    if (LLVMIsAConstant(v)) return v;
    LLVMDeleteInstruction(v);
    return NULL;
}

static Value constant_of(Builder *b, Value i) {
    LLVMTypeRef type = LLVMTypeOf(i);
    if (!LLVMIsALoadInst(i)) return LLVMGetTypeKind(type) == LLVMVoidTypeKind ? NULL : fold(b, i);
    if (LLVMGetVolatile(i)) return NULL;
    uint64_t size = LLVMStoreSizeOfType(b->layout, type), word = 0;
    Value ptr = LLVMGetOperand(i, 0);
    if (LLVMIsAGlobalVariable(ptr)) {
        Entry *e = find(&b->finals, name_of(ptr));
        if (!e || size > 8) return NULL;
        Field *field = e->ptr;
        if (!field->address || (field->ready && !__atomic_load_n((const int32_t *)(uintptr_t)field->ready, __ATOMIC_ACQUIRE)))
            return NULL;
        memcpy(&word, (const void *)(uintptr_t)field->address, size);
#if __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
        word >>= 64 - 8 * size;
#endif
        if (pointer(i) && word) {
            size_t pos = upper_bound(b, word);
            if (!pos || b->objects.data[pos - 1] != word) {
                PUSH(&b->mem, b->objects, word);
                uint64_t *at = b->objects.data + pos;
                memmove(at + 1, at, (b->objects.len - pos - 1) * sizeof *at);
                *at = word;
            }
        }
        return constant_word(b, type, word);
    }
    int64_t offset;
    Value base = base_of(ptr, b->layout, &offset);
    if (!LLVMIsAConstantExpr(base) || LLVMGetConstOpcode(base) != LLVMIntToPtr) return NULL;
    Value number = LLVMGetOperand(base, 0);
    if (!LLVMIsAConstantInt(number)) return NULL;
    uint64_t address = LLVMConstIntGetZExtValue(number) + offset;
    size_t pos = upper_bound(b, address);
    if (!pos) return NULL;
    uint64_t object = b->objects.data[pos - 1];
    return host->object_word(object, address - object, size, &word) ? constant_word(b, type, word) : NULL;
}

static void settle_makers(Builder *b) {
    if (!host->make_for_class) return;
    for (Value f = LLVMGetFirstFunction(b->out), next; f; f = next) {
        next = LLVMGetNextFunction(f);
        if (!LLVMIsDeclaration(f) || LLVMCountParams(f) != 1 || !address_of(f)) continue;
        for (LLVMUseRef u = LLVMGetFirstUse(f), after; u; u = after) {
            after = LLVMGetNextUse(u);
            Value call = LLVMGetUser(u);
            if (callee(call) != f) continue;
            uint64_t type = address_of(LLVMGetOperand(call, 0));
            uint64_t maker = type ? host->make_for_class(address_of(f), type) : 0;
            if (!maker) continue;
            char name[32];
            snprintf(name, sizeof name, JN_SYMBOL_ADDRESS "%" PRIX64, maker);
            Value target = LLVMGetNamedFunction(b->out, name);
            if (!target) {
                target = LLVMAddFunction(b->out, name, LLVMGlobalGetValueType(f));
                copy_attributes(b, f, target);
                LLVMSetVisibility(target, LLVMHiddenVisibility);
            }
            set_callee(call, target);
        }
    }
}

static void enqueue_users(Builder *b, Values *work, Map *waiting, Value value) {
    USES(u, value) {
        Value i = LLVMGetUser(u);
        if (i == value || !LLVMIsAInstruction(i)) continue;
        Entry *e = index_ptr(&b->mem, waiting, i);
        if (!e->count) PUSH(&b->mem, *work, i);
        e->count = 1;
    }
}

static void settle(Builder *b) {
    Values work = {0};
    Map waiting = {0};
    EACH_ENTRY(e, b->finals) {
        Value g = LLVMGetNamedGlobal(b->out, e->key);
        if (g) enqueue_users(b, &work, &waiting, g);
    }
    while (work.len) {
        Value i = work.data[--work.len];
        index_ptr(&b->mem, &waiting, i)->count = 0;
        Value c = constant_of(b, i);
        if (!c) continue;
        enqueue_users(b, &work, &waiting, i);
        LLVMReplaceAllUsesWith(i, c);
        if (LLVMIsALoadInst(i)) b->settled++;
        LLVMInstructionEraseFromParent(i);
    }
}

static bool merge_polls(Builder *b, Value f, bool *has_loop);

static bool worthwhile(Builder *b) {
    FUNCTIONS(f, b->out) {
        if (!find(&b->tree, name_of(f))) continue;
        BLOCKS(block, f) INSTRUCTIONS(i, block) {
            Value fn = callee(i);
            if (!fn || LLVMIsDeclaration(fn) || weight(b, name_of(fn)) < b->r->hot_weight) continue;
            inline_threshold(b, i);
            b->hot_calls++;
        }
    }
    if (b->result->guards || b->hot_calls || b->r->counts || b->settled) return true;
    Value root = LLVMGetNamedFunction(b->out, b->r->root);
    bool loop;
    merge_polls(b, root, &loop);
    if (loop) return true;
    if (b->r->instrument) {
        BLOCKS(block, root) INSTRUCTIONS(i, block) if (is_call(i) && indirect(i)) return true;
    }
    return fail(b, "nothing to gain");
}

static bool check(Builder *b) {
    GLOBALS(g, b->out) {
        if (!LLVMIsDeclaration(g) && !starts(name_of(g), "llvm.") && (!LLVMIsGlobalConstant(g) || !local(g))) {
            reject(b, "the module would copy the variable ", name_of(g));
            return fail(b, b->reason);
        }
    }
    char *error = NULL;
    bool invalid = LLVMVerifyModule(b->out, LLVMReturnStatusAction, &error);
    if (invalid) reject(b, "invalid module: ", error);
    LLVMDisposeMessage(error);
    return !invalid || fail(b, b->reason);
}

/* LlvmFunctionEmitter distinguishes the immutable length from the mutable elements. */
static void mark_array_lengths(Builder *b, Value f) {
    BLOCKS(block, f) INSTRUCTIONS(i, block) {
        if (!simple_load(i, 32)) continue;
        Value str = md_item(md_item(LLVMGetMetadata(i, b->tbaa), 1), 0);
        if (!str || !LLVMIsAMDString(str)) continue;
        unsigned n;
        const char *name = LLVMGetMDString(str, &n);
        if (n != sizeof("jnative array length") - 1 || memcmp(name, "jnative array length", n)) continue;
        LLVMSetMetadata(i, b->invariant, md_node(b->ctx, NULL, 0));
        if (!LLVMGetMetadata(i, b->range)) {
            LLVMMetadataRef bounds[] = {LLVMValueAsMetadata(LLVMConstNull(LLVMTypeOf(i))),
                                        LLVMValueAsMetadata(LLVMConstInt(LLVMTypeOf(i), 1u << 31, false))};
            LLVMSetMetadata(i, b->range, md_node(b->ctx, bounds, 2));
        }
    }
}

/* LLVM 23 gave this branch a class and a number of its own, before it was opcode 2 like the one without a condition. */
static bool two_ways(Value v) {
    int opcode = (int)LLVMGetInstructionOpcode(v);
    return (opcode == 2 || opcode == LLVMCondBr) && LLVMGetNumSuccessors(v) == 2;
}

static Value poll_flag(Block block) {
    Value branch = LLVMGetBasicBlockTerminator(block);
    if (!two_ways(branch)) return NULL;
    Value cmp = LLVMGetCondition(branch);
    if (!LLVMIsAICmpInst(cmp) || !one_use(cmp) || !LLVMIsNull(LLVMGetOperand(cmp, 1))) return NULL;
    LLVMIntPredicate pred = LLVMGetICmpPredicate(cmp);
    if (pred != LLVMIntEQ && pred != LLVMIntNE) return NULL;
    Value load = LLVMGetOperand(cmp, 0);
    if (!LLVMIsALoadInst(load) || LLVMGetInstructionParent(load) != block || !one_use(load) || !LLVMGetVolatile(load)
        || LLVMGetOrdering(load) != LLVMAtomicOrderingNotAtomic || !integer(load, 32)) return NULL;
    Value tls = callee(LLVMGetOperand(load, 0));
    if (!tls || !starts(name_of(tls), "llvm.threadlocal.address.")) return NULL;
    Value first = LLVMGetFirstInstruction(LLVMGetSuccessor(branch, pred == LLVMIntEQ ? 0 : 1));
    while (first && LLVMIsAPHINode(first)) first = LLVMGetNextInstruction(first);
    Value slow = first && LLVMIsACallInst(first) ? callee(first) : NULL;
    return slow && !strcmp(name_of(slow), "jn_poll_slow") ? load : NULL;
}

/* Where the counters never saw null, the read that follows can find it: the code generator then leaves the test out. */
static void expect_no_null(Builder *b, Value f) {
    unsigned implicit = KIND(b->ctx, "make.implicit");
    BLOCKS(block, f) {
        Value branch = LLVMGetBasicBlockTerminator(block);
        if (!two_ways(branch)) continue;
        Value cmp = LLVMGetCondition(branch);
        if (!LLVMIsAICmpInst(cmp) || !LLVMIsNull(LLVMGetOperand(cmp, 1))) continue;
        Value v = LLVMGetOperand(cmp, 0);
        LLVMIntPredicate pred = LLVMGetICmpPredicate(cmp);
        if ((!pointer(v) && !integer(v, 64)) || (pred != LLVMIntEQ && pred != LLVMIntNE)) continue;
        Value weights = LLVMGetMetadata(branch, b->prof), item[4];
        unsigned n = weights ? LLVMGetMDNodeNumOperands(weights) : 0;
        if (n < 3 || n > 4) continue;
        LLVMGetMDNodeOperands(weights, item);
        Value null = item[n - (pred == LLVMIntEQ ? 2 : 1)], other = item[n - (pred == LLVMIntEQ ? 1 : 2)];
        if (LLVMIsAConstantInt(null) && LLVMIsAConstantInt(other) && !LLVMConstIntGetZExtValue(null)
            && LLVMConstIntGetZExtValue(other) >= NULL_SAMPLES) LLVMSetMetadata(branch, implicit, md_node(b->ctx, NULL, 0));
    }
}

static bool meets_null(Builder *b, Value f) {
    for (size_t i = 0; b->r->root_nulls && i < b->r->root_count; i++)
        if (b->r->root_nulls[i] && !strcmp(b->r->roots[i], name_of(f))) return true;
    return false;
}

/* Reverse postorder keeps the immediate-dominator walk short on large inlined methods. */
typedef struct Node {
    Block block;
    Value flag;
    struct Node *idom;
    struct Node **pred;
    unsigned order, edges, n, size, depth, visited;
    bool header;
} Node;

static Node *intersect(Node *a, Node *b) {
    while (a != b) {
        while (a->order > b->order) a = a->idom;
        while (b->order > a->order) b = b->idom;
    }
    return a;
}

static Node **dominators(Arena *a, Value f, unsigned *length) {
    Map map = {0};
    unsigned n = LLVMCountBasicBlocks(f);
    Node *nodes = alloc_bytes(a, n * sizeof(Node));
    Node **stack = alloc_bytes(a, n * sizeof(Node *)), **order = alloc_bytes(a, n * sizeof(Node *));
    size_t i = 0;
    BLOCKS(block, f) {
        Node *node = &nodes[i++];
        index_ptr(a, &map, block)->ptr = node;
        node->block = block;
        node->flag = poll_flag(block);
        INSTRUCTIONS(inst, block) node->size++;
    }
    unsigned top = 0, pos = n;
    stack[top++] = nodes;
    nodes->visited = 1;
    while (top) {
        Node *v = stack[top - 1];
        Value term = LLVMGetBasicBlockTerminator(v->block);
        if (v->edges == LLVMGetNumSuccessors(term)) {
            order[--pos] = v;
            v->order = pos;
            top--;
            continue;
        }
        Node *succ = index_ptr(a, &map, LLVMGetSuccessor(term, v->edges++))->ptr;
        succ->n++;
        if (!succ->visited) {
            succ->visited = 1;
            stack[top++] = succ;
        }
    }
    for (i = pos; i < n; ++i) {
        Node *v = order[i];
        v->pred = alloc_bytes(a, v->n * sizeof *v->pred);
        v->n = 0;
    }
    for (i = pos; i < n; ++i) {
        Node *v = order[i];
        Value term = LLVMGetBasicBlockTerminator(v->block);
        for (unsigned j = 0; j < v->edges; ++j) {
            Node *succ = index_ptr(a, &map, LLVMGetSuccessor(term, j))->ptr;
            succ->pred[succ->n++] = v;
        }
    }
    nodes->idom = nodes;
    for (bool changed = true; changed;) {
        changed = false;
        for (i = pos + 1; i < n; ++i) {
            Node *v = order[i], *parent = NULL;
            for (unsigned j = 0; j < v->n; ++j) {
                Node *p = v->pred[j];
                if (p->idom) parent = parent ? intersect(parent, p) : p;
            }
            if (v->idom != parent) {
                v->idom = parent;
                changed = true;
            }
        }
    }
    /* Every retreating edge must lead to a dominator. Otherwise the CFG is irreducible. */
    for (i = pos; i < n; ++i) {
        Node *h = order[i];
        unsigned mark = (unsigned)i + 2;
        for (unsigned j = 0; j < h->n; ++j) {
            Node *p = h->pred[j];
            if (p->order < i) continue;
            if (intersect(p, h) != h) return NULL;
            h->header = true;
            if (p != h && p->visited != mark) {
                p->visited = mark;
                stack[top++] = p;
            }
        }
        if (!h->header) continue;
        h->depth++;
        while (top) {
            Node *v = stack[--top];
            v->depth++;
            for (unsigned j = 0; j < v->n; ++j) {
                Node *p = v->pred[j];
                if (p == h || p->visited == mark) continue;
                p->visited = mark;
                stack[top++] = p;
            }
        }
    }
    *length = n - pos;
    return order + pos;
}

static bool merge_polls(Builder *b, Value f, bool *has_loop) {
    if (!has_loop) {
        int polls = 0;
        BLOCKS(block, f) if (poll_flag(block) && ++polls >= 2) break;
        if (polls < 2) return false;
    }
    Arena scratch = {.oom = b->mem.oom};
    unsigned n = 0;
    Node **nodes = dominators(&scratch, f, &n);
    bool changed = false;
    if (has_loop) *has_loop = !nodes;
    for (unsigned i = 1; i < n; ++i) {
        Node *v = nodes[i];
        if (has_loop) {
            if (v->header) *has_loop = true;
            continue;
        }
        if (!v->flag || v->header) continue;
        unsigned distance = v->size;
        for (Node *p = v->idom; p->depth == v->depth && distance <= 2000; p = p->idom) {
            distance += p->size;
            if (p->flag && LLVMGetOperand(p->flag, 0) == LLVMGetOperand(v->flag, 0)) {
                LLVMReplaceAllUsesWith(v->flag, LLVMConstInt(LLVMTypeOf(v->flag), 1, false));
                LLVMInstructionEraseFromParent(v->flag);
                v->flag = NULL;
                changed = true;
                break;
            }
            if (p->idom == p) break;
        }
    }
    clear(&scratch);
    return changed;
}

static bool optimize(Builder *b, int level) {
    bool final = b->r->profile && !b->r->instrument;
    if (final) {
        GLOBALS(g, b->out) {
            uint64_t address = address_of(g);
            if (!address || LLVMIsThreadLocal(g)) continue;
            for (LLVMUseRef u = LLVMGetFirstUse(g), next; u; u = next) {
                next = LLVMGetNextUse(u);
                Value v = LLVMGetUser(u);
                if (integer(v, 64) && opcode(v) == LLVMPtrToInt)
                    LLVMReplaceAllUsesWith(v, LLVMConstInt(LLVMTypeOf(v), address, false));
            }
        }
        FUNCTIONS(f, b->out) if (!LLVMIsDeclaration(f) && starts(name_of(f), "fn_")) mark_array_lengths(b, f);
    }
    if (!run_passes(b, NULL, level == 1 ? "thinlto<O1>" : level == 3 ? "thinlto<O3>" : "thinlto<O2>")) return false;
    if (b->r->settled) settle_makers(b);
    if (!final) return true;
    FUNCTIONS(f, b->out) {
        if (LLVMIsDeclaration(f) || !starts(name_of(f), "fn_") || !merge_polls(b, f, NULL)) continue;
        if (!run_passes(b, f, "simplifycfg,early-cse<memssa>,jump-threading,gvn,instcombine,simplifycfg")) return false;
    }
    if (!b->r->null_tests) FUNCTIONS(f, b->out) if (!LLVMIsDeclaration(f) && !meets_null(b, f)) expect_no_null(b, f);
    /* Outline cold paths before code generation, while fault maps still belong to whole functions. */
    return run_passes(b, NULL, "hotcoldsplit");
}

static bool build(Builder *b) {
    const JnCompile *r = b->r;
    if (r->root_count) {
        b->budget = 200000;
        for (size_t i = 0; i < r->root_count; ++i) import(b, r->roots[i], true, 0, 100);
        if (!import_queue(b)) return false;
        if (r->instrument ? !count_region(b) : !shape_region(b)) return false;
        prune(b);
        if (r->settled) settle(b);
        for (size_t i = 0; i < r->root_count; ++i) {
            Value f = LLVMGetNamedFunction(b->out, r->roots[i]);
            if (f && !LLVMIsDeclaration(f)) move_last(b, f);
        }
    } else {
        b->budget = 40000;
        put(&b->mem, &b->tree, r->root);
        if (!import(b, r->root, true, 0, 100)) return fail(b, b->reason);
        if (!import_queue(b)) return false;
        if (r->instrument || r->counts) {
            if (r->instrument && !worthwhile(b)) return false;
            Measurements m = {0};
            FUNCTIONS(f, b->out) if (!LLVMIsDeclaration(f)) measure(b, f, &m, false);
            if (r->instrument) {
                FUNCTIONS(f, b->out) if (LLVMGetLinkage(f) == LLVMAvailableExternallyLinkage) LLVMSetLinkage(f, LLVMInternalLinkage);
                instrument(b, instrumentation(b), &m);
            } else if (!apply_counts(b, &m)) return false;
        } else {
            for (int round = 0; round < 3; ++round) {
                int count = promote_sampled(b);
                if (count < 0) return false;
                if (!count) break;
            }
        }
        if (r->settled) settle(b);
        if (!r->instrument && !worthwhile(b)) return false;
    }
    if (!check(b)) return false;
    JnCompiled *result = b->result;
    Output names = {&result->bodies, &result->bodies_size, 0, false};
    FUNCTIONS(f, b->out) {
        if (LLVMIsDeclaration(f)) continue;
        result->functions++;
        result->instructions += instruction_count(f);
        write_out(&names, name_of(f), strlen(name_of(f)) + 1);
    }
    return !names.failed || fail(b, "out of memory");
}

static void diagnostic(LLVMDiagnosticInfoRef info, void *ctx) {
    Builder *b = ctx;
    if (!b || LLVMGetDiagInfoSeverity(info) != LLVMDSError) return;
    char *text = LLVMGetDiagInfoDescription(info);
    snprintf(b->diagnostic, sizeof b->diagnostic, "%s", text);
    LLVMDisposeMessage(text);
}

#ifdef _WIN32
/* LLVM writes no table of null checks for this format, but in the text it says at each instruction where a fault goes on.
 * The addresses are absolute, see below. NULL: out of memory. */
static char *with_null_checks(const char *text, size_t *size) {
    static const char mark[] = "# on-fault: ", line[] = "\t.long\t1\n\t.long\t%.*s\n\t.long\t%.*s\n";
    size_t count = 0, more = 256, at = *size;
    for (const char *p = text; (p = strstr(p, mark)); p += sizeof mark) more += sizeof line + 2 * strcspn(p + sizeof mark - 1, " \n") + 40, count++;
    char *all = malloc(at + more);
    if (!all) return NULL;
    memcpy(all, text, at);
    /* This name comes with every module, so the one around the text brings it again. */
    char *own = strstr(all, "\t.def\t@feat.00;"), *end = own ? strstr(own, "\n@feat.00 = ") : NULL;
    if (end) for (end += strcspn(end + 1, "\n") + 1; own < end; ++own) if (*own != '\n') *own = ' ';
    if (count) at += sprintf(all + at, "\t.section\t.llvm_faultmaps,\"dr\"\n\t.p2align\t3\n\t.long\t1\n\t.long\t1\n\t.quad\t0\n\t.long\t%zu\n\t.long\t0\n", count);
    for (const char *p = text; (p = strstr(p, mark)); p += sizeof mark) {
        /* The label of the instruction is on the line before. */
        const char *start = p, *to = p + sizeof mark - 1;
        while (start > text && start[-1] != '\n') --start;
        const char *label = start > text ? start - 1 : start;
        while (label > text && label[-1] != '\n') --label;
        at += sprintf(all + at, line, (int)strcspn(label, ":"), label, (int)strcspn(to, " \t\r\n"), to);
    }
    *size = at;
    all[at] = 0;
    return all;
}
#else
/* LLVM's table of null checks holds distances from the start of a function. Where rare blocks have a section of their own,
 * no object file can express them. In the text of the program they become addresses, which is what the loader adds up to. */
static void absolute_null_checks(char *text) {
    char *at = strstr(text, "\t.section\t.llvm_faultmaps");
    for (at = at ? strchr(at, '\n') : NULL; at && strncmp(++at, "\t.section", 9); at = strchr(at, '\n')) {
        size_t name = strncmp(at, "\t.", 2) ? 0 : strcspn(at + 2, "\t\n");
        bool function = name && (!strncmp(at + 2, "quad", name) || !strncmp(at + 2, "xword", name)), quoted = false;
        if (!function && (name != 4 || (strncmp(at + 2, "long", 4) && strncmp(at + 2, "word", 4)))) continue;
        for (at += name + 3; !function && *at != '\n' && (quoted || *at != '-'); ++at) quoted ^= *at == '"';
        for (; *at != '\n'; ++at, function = false) *at = function ? '0' : ' ';
    }
}
#endif

static bool emit(Builder *b, LLVMModuleRef m, LLVMCodeGenFileType type, LLVMMemoryBufferRef *buffer) {
    char *error = NULL;
    if (LLVMTargetMachineEmitToMemoryBuffer(b->machine, m, type, &error, buffer)) {
        fail(b, error ? error : "no object writer");
        LLVMDisposeMessage(error);
        return false;
    }
    if (!*b->diagnostic) return true;
    LLVMDisposeMemoryBuffer(*buffer);
    return fail(b, "code generation");
}

static bool emit_split(Builder *b, LLVMMemoryBufferRef *buffer) {
    LLVMMemoryBufferRef text;
#ifdef _WIN32
    LLVMSetTargetMachineAsmVerbosity(b->machine, true);
    if (!emit(b, b->out, LLVMAssemblyFile, &text)) return false;
    size_t size = LLVMGetBufferSize(text);
    char *all = with_null_checks(LLVMGetBufferStart(text), &size);
    if (!all) {
        LLVMDisposeMemoryBuffer(text);
        return fail(b, "out of memory");
    }
#else
    LLVMSetTargetMachineAsmVerbosity(b->machine, false);
    if (!emit(b, b->out, LLVMAssemblyFile, &text)) return false;
    absolute_null_checks((char *)LLVMGetBufferStart(text));
#endif
    LLVMModuleRef m = LLVMModuleCreateWithNameInContext(b->r->root, b->ctx);
    LLVMSetTarget(m, TRIPLE);
    LLVMSetModuleDataLayout(m, b->layout);
#ifdef _WIN32
    LLVMSetModuleInlineAsm2(m, all, size);
    free(all);
#else
    LLVMSetModuleInlineAsm2(m, LLVMGetBufferStart(text), LLVMGetBufferSize(text));
#endif
    LLVMDisposeMemoryBuffer(text);
    bool ok = emit(b, m, LLVMObjectFile, buffer);
    LLVMDisposeModule(m);
    return ok;
}

static uint64_t now_ns(void) {
    struct timespec t;
    timespec_get(&t, TIME_UTC);
    return (uint64_t)t.tv_sec * 1000000000 + t.tv_nsec;
}

/* The loader knows no code that the linker would have to shorten, and no data relative to the instruction on PowerPC. */
#if defined(__riscv)
#define EXTRA_FEATURES "+m,+a,+f,+d,+c,-relax"
#elif defined(__powerpc64__)
#define EXTRA_FEATURES "-pcrelative-memops,-prefix-instrs"
#elif defined(__arm__)
#define EXTRA_FEATURES "+neon,+vfp3,+d32"
#else
#define EXTRA_FEATURES ""
#endif
/* PowerPC counts from one place in the program, which is further away than its small model reaches. */
#if defined(__powerpc64__)
#define CODE_MODEL LLVMCodeModelMedium
#else
#define CODE_MODEL LLVMCodeModelSmall
#endif

static bool compile(Builder *b) {
    const char *triple = TRIPLE;
    LLVMTargetRef target;
    char *error = NULL;
    if (LLVMGetTargetFromTriple(triple, &target, &error)) {
        fail(b, error);
        LLVMDisposeMessage(error);
        return false;
    }
    int level = b->r->root_count && b->r->instrument ? 1 : b->r->opt_level >= 3 ? 3 : 2;
    b->machine = LLVMCreateTargetMachine(target, triple, cpu, features,
        level == 1 ? LLVMCodeGenLevelLess : level == 3 ? LLVMCodeGenLevelAggressive : LLVMCodeGenLevelDefault,
        LLVMRelocStatic, CODE_MODEL);
    if (!b->machine) return fail(b, "cannot create target machine");
    b->ctx = LLVMContextCreate();
    LLVMContextSetDiscardValueNames(b->ctx, true);
    LLVMContextSetDiagnosticHandler(b->ctx, diagnostic, b);
    b->out = LLVMModuleCreateWithNameInContext(b->r->root, b->ctx);
    LLVMSetTarget(b->out, triple);
    b->layout = LLVMCreateTargetDataLayout(b->machine);
    LLVMSetModuleDataLayout(b->out, b->layout);
    b->ir = LLVMCreateBuilderInContext(b->ctx);
    b->options = LLVMCreatePassBuilderOptions();
    b->key = KIND(b->ctx, "jn.key");
    b->prof = KIND(b->ctx, "prof");
    b->invariant = KIND(b->ctx, "invariant.load");
    b->tbaa = KIND(b->ctx, "tbaa");
    b->range = KIND(b->ctx, "range");
    b->tls_id = LLVMLookupIntrinsicID("llvm.threadlocal.address", sizeof("llvm.threadlocal.address") - 1);
    uint64_t start = now_ns();
    if (!build(b)) return false;
    uint64_t read = now_ns();
    b->result->ms[0] = (read - start) / 1000000;
    if (!optimize(b, level)) return false;
    uint64_t optimized = now_ns();
    b->result->ms[1] = (optimized - read) / 1000000;
    LLVMMemoryBufferRef buffer;
    if (b->r->instrument) FUNCTIONS(f, b->out) {
        LLVMGlobalEraseMetadata(f, b->prof);
#ifdef _WIN32
        /* Only the way over text below brings a table of null checks: this code keeps its comparisons. */
        BLOCKS(block, f) {
            Value branch = LLVMGetBasicBlockTerminator(block);
            if (branch) LLVMSetMetadata(branch, KIND(b->ctx, "make.implicit"), NULL);
        }
#endif
    }
    if (!(b->r->instrument || WINDOWS_COMPARES ? emit(b, b->out, LLVMObjectFile, &buffer) : emit_split(b, &buffer))) return false;
    bool ok = copy_buffer(b, buffer, &b->result->object, &b->result->object_size);
    b->result->ms[2] = (now_ns() - optimized) / 1000000;
    return ok;
}

#ifdef JN_LLVM_LIBRARY
#ifdef _WIN32
/* At exit Windows stops all threads wherever they are, and then tells each library. LLVM would destroy what a compile
 * has left half done: its entry only says yes from now on. An exit before this line waits until the library is loaded. */
static void *without_cleanup(HMODULE library) {
#if defined(__aarch64__)
    static const unsigned char yes[] = {0x20, 0, 0x80, 0x52, 0xc0, 0x03, 0x5f, 0xd6};    /* mov w0, #1; ret */
#elif defined(__i386__)
    static const unsigned char yes[] = {0xb8, 1, 0, 0, 0, 0xc2, 12, 0};                  /* mov $1, %eax; ret $12 */
#else
    static const unsigned char yes[] = {0xb8, 1, 0, 0, 0, 0xc3};                         /* mov $1, %eax; ret */
#endif
    if (!library) return NULL;
    const IMAGE_NT_HEADERS *nt = (const IMAGE_NT_HEADERS *)((const char *)library + ((const IMAGE_DOS_HEADER *)library)->e_lfanew);
    void *entry = (char *)library + nt->OptionalHeader.AddressOfEntryPoint;
    DWORD before;
    if (nt->OptionalHeader.AddressOfEntryPoint && VirtualProtect(entry, sizeof yes, PAGE_EXECUTE_READWRITE, &before)) {
        memcpy(entry, yes, sizeof yes);
        VirtualProtect(entry, sizeof yes, before, &before);
        FlushInstructionCache(GetCurrentProcess(), entry, sizeof yes);
    }
    return library;
}

static void *open_library(void) {
    wchar_t path[MAX_PATH];
    DWORD n = GetEnvironmentVariableW(L"JN_LLVM_LIBRARY", path, MAX_PATH);
    if (n == 0) {
        n = GetEnvironmentVariableW(L"ProgramFiles", path, MAX_PATH);
        if (n > 0 && n < MAX_PATH && wcscat_s(path, MAX_PATH, L"\\LLVM\\bin\\LLVM-C.dll")) n = 0;
    }
    for (DWORD i = 0; i < n && n < MAX_PATH; i++) if (path[i] == '/') path[i] = '\\';    /* the loader takes only this form */
    /* A full path only: the folder of the program and the current one could hold somebody else's file. */
    bool full = n > 3 && n < MAX_PATH && ((path[1] == ':' && path[2] == '\\') || (path[0] == '\\' && path[1] == '\\'));
    return full ? without_cleanup(LoadLibraryExW(path, NULL, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32)) : NULL;
}
#define find_symbol(library, name) (void *)GetProcAddress((HMODULE)(library), name)
#define LIBRARY_NAME "LLVM-C.dll"
#else
static void *open_library(void) {
    const char *own = getenv("JN_LLVM_LIBRARY");
    if (own && *own) return *own == '/' ? dlopen(own, RTLD_NOW | RTLD_LOCAL) : NULL;
    void *library = NULL;
    for (int k = 0; !library && k < 8; ++k) {
        int major = LLVM_VERSION_MAJOR + k;
#ifdef __APPLE__
        static const char *const forms[] = {"/opt/homebrew/opt/llvm@%d/lib/libLLVM.dylib", "/usr/local/opt/llvm@%d/lib/libLLVM.dylib"};
#else
        static const char *const forms[] = {"libLLVM.so.%d.1", "libLLVM-%d.so.1", "libLLVM-%d.so"};
#endif
        for (size_t i = 0; !library && i < sizeof forms / sizeof *forms; ++i) {
            char name[64];
            snprintf(name, sizeof name, forms[i], major);
            library = dlopen(name, RTLD_NOW | RTLD_LOCAL);
        }
    }
#ifdef __APPLE__
    if (!library) library = dlopen("/opt/homebrew/opt/llvm/lib/libLLVM.dylib", RTLD_NOW | RTLD_LOCAL);
    if (!library) library = dlopen("/usr/local/opt/llvm/lib/libLLVM.dylib", RTLD_NOW | RTLD_LOCAL);
#endif
    return library;
}
#define find_symbol(library, name) dlsym(library, name)
#define LIBRARY_NAME "libLLVM"
#endif

static bool load_llvm(char *problem, size_t size) {
    void *library = open_library();
    if (!library) {
        snprintf(problem, size, "no LLVM library was found (LLVM %d or later, or JN_LLVM_LIBRARY with the full path of " LIBRARY_NAME ")", LLVM_VERSION_MAJOR);
        return false;
    }
    for (size_t i = 0; i < sizeof llvm_functions / sizeof *llvm_functions; ++i) {
        *llvm_functions[i].to = find_symbol(library, llvm_functions[i].name);
        if (*llvm_functions[i].to) continue;
        snprintf(problem, size, "the LLVM library has no %s", llvm_functions[i].name);
        return false;
    }
    unsigned major = 0;
    LLVMGetVersion(&major, NULL, NULL);
    if (major >= LLVM_VERSION_MAJOR) return true;    /* an older one cannot read the bitcode */
    snprintf(problem, size, "the program was built with LLVM %d, the library is %u", LLVM_VERSION_MAJOR, major);
    return false;
}
#else
extern void (*jnative_llvm_init_start[])(int, char **, char **) __attribute__((visibility("hidden")));
extern void (*jnative_llvm_init_end[])(int, char **, char **) __attribute__((visibility("hidden")));

static bool load_llvm(char *problem, size_t size) {
    (void)problem, (void)size;
    static char name[] = "jnative";
    char *args[] = {name, NULL};
    for (void (**init)(int, char **, char **) = jnative_llvm_init_start; init < jnative_llvm_init_end; ++init)
        (*init)(1, args, NULL);
    return true;
}
#endif

int jn_llvm_start(const JnLlvmHost *callbacks, size_t limit, char *problem, size_t problem_size) {
    if (!load_llvm(problem, problem_size)) return 0;
    host = callbacks;
    cache_limit = limit;
    INITIALIZE(TargetInfo);
    INITIALIZE(Target);
    INITIALIZE(TargetMC);
    INITIALIZE(AsmPrinter);
    INITIALIZE(AsmParser);
    const char *flags[] = {"jnative", "-disable-lsr", "-disable-basic-aa",
#if !defined(__i386__) && !WINDOWS_COMPARES
                           "-enable-implicit-null-checks",    /* its table has only room for addresses of 8 bytes */
#endif
#if !defined(_WIN32) && (defined(__x86_64__) || defined(__aarch64__))
                           /* Only what ran less than once in a while goes away from the rest: a jump there and back costs more than it saves. */
                           "-enable-split-machine-functions", "-mfs-psi-cutoff=0", "-mfs-count-threshold=50",
#endif
#ifdef __x86_64__
                           "-regalloc-csr-first-time-cost=32768",    /* as in Compiler.STACK_BEFORE_REGISTERS */
#endif
    };
    LLVMInstallFatalErrorHandler(failed);
    LLVMParseCommandLineOptions(sizeof flags / sizeof *flags, flags, NULL);
    cpu = LLVMGetHostCPUName();
    char *own = LLVMGetHostCPUFeatures();
#ifdef __riscv
    /* The list has this one without the "experimental-" that LLVM itself knows it by, and LLVM complains. */
    char *odd = strstr(own, ",-zicfiss");
    if (odd) memmove(odd, odd + 9, strlen(odd + 9) + 1);
#endif
    features = own;
    if (EXTRA_FEATURES[0]) {
        size_t length = strlen(own) + sizeof EXTRA_FEATURES + 1;
        char *all = malloc(length);
        if (all) {
            snprintf(all, length, "%s%s%s", EXTRA_FEATURES, own[0] ? "," : "", own);
            features = all;
        }
        LLVMDisposeMessage(own);
    }
    size_t size = strlen(cpu) + strlen(features) + 2;
    if (!(cpu_text = malloc(size))) {
        snprintf(problem, problem_size, "out of memory");
        return 0;
    }
    snprintf(cpu_text, size, "%s %s", cpu, features);
    return 1;
}

const char *jn_llvm_cpu(void) { return cpu_text; }

void jn_llvm_list_functions(uint32_t unit, void (*found)(const char *, uint32_t, int)) {
    Raw *data = unit_data(unit);
    if (!data) return;
    LLVMContextRef ctx = LLVMContextCreate();
    LLVMContextSetDiagnosticHandler(ctx, diagnostic, NULL);    /* without one LLVM ends the program */
    LLVMModuleRef module = lazy_module(ctx, data->data, data->size);
    if (module) {
        FUNCTIONS(f, module) if (!LLVMIsDeclaration(f) && !interposable(f) && !local(f)) found(name_of(f), unit, 0);
#ifdef _WIN32
        GLOBALS(g, module) if (!LLVMIsDeclaration(g) && LLVMGetLinkage(g) == LLVMInternalLinkage) found(name_of(g), unit, 1);
#endif
        LLVMDisposeModule(module);
    }
    LLVMContextDispose(ctx);
    release(data);
}

int jn_llvm_compile(const JnCompile *request, JnCompiled *result) {
    memset(result, 0, sizeof *result);
    if (broken) {
        snprintf(result->error, sizeof result->error, "LLVM failed earlier");
        return -1;
    }
    jmp_buf here;
    if (setjmp(here)) {
        abandon = NULL;
        snprintf(result->error, sizeof result->error, "%s", *fatal ? fatal : "out of memory");
        broken = true;
        return -1;
    }
    abandon = &here;
    Builder b = {.r = request, .result = result, .mem.oom = &here, .round.oom = &here};
    bool ok = compile(&b);
    close_sources(&b);
    if (b.options) LLVMDisposePassBuilderOptions(b.options);
    if (b.ir) LLVMDisposeBuilder(b.ir);
    if (b.out) LLVMDisposeModule(b.out);
    if (b.layout) LLVMDisposeTargetData(b.layout);
    if (b.ctx) LLVMContextDispose(b.ctx);
    if (b.machine) LLVMDisposeTargetMachine(b.machine);
    clear(&b.mem);
    abandon = NULL;
    if (!ok) jn_llvm_free(result);
    return ok;
}

void jn_llvm_free(JnCompiled *result) {
    free(result->object);
    free(result->bodies);
    free(result->layout);
    free(result->bitcode);
    result->object = result->bodies = result->layout = result->bitcode = NULL;
}
