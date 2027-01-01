/* Where the threads spend their time: a CPU-time timer per thread (or the branch records of the CPU)
 * and a bounded walk over the frame pointers. The handler only writes to the ring of its thread. */

#define JN_SAMPLE_DEPTH 12
#define JN_RING_SIZE    512
#define JN_GUARD_SLOTS  512

typedef struct {
    uint32_t n;
    int32_t  patch;   /* installed version the thread was in, or -1 */
    uint32_t hits;    /* its guard counters in this thread */
    uint32_t misses;
    uint32_t pc[JN_SAMPLE_DEPTH];
} JnSample;

#ifdef _WIN32
typedef DWORD JnThreadId;
#else
typedef pid_t JnThreadId;
#endif

typedef struct JnRing {
    struct JnRing* next;
    JnThreadId     tid;
    int            seen;
#ifdef _WIN32
    HANDLE         thread;
    const NT_TIB*  tib;
    uint64_t       cycles;     /* work of the thread at the last look, */
    uint64_t       looked;     /* the time then, */
    uint64_t       owed;       /* and its work since the last sample */
    uint32_t       idle, rest;
#else
    timer_t        timer;
    char*          perf;
#endif
    int            fd;         /* perf event, or -1 */
    uint32_t       head;
    uint32_t       tail;
    int32_t        last_patch;
    uint32_t       last_hits;
    uint32_t       last_misses;
    JnSample       samples[JN_RING_SIZE];
} JnRing;

enum { JN_PROF_SAMPLE, JN_PROF_OFF, JN_PROF_LBR, JN_PROF_COUNTERS };

static __thread uint32_t jn_jit_guards[JN_GUARD_SLOTS][2];
static uintptr_t         jn_prof_text_low, jn_prof_text_high;
static JnRing*           jn_rings;
static uint64_t          jn_prof_interval;

static int jn_is_code(uintptr_t pc) {
    return (pc >= jn_prof_text_low && pc < jn_prof_text_high)
        || pc - (uintptr_t)jn_code_arena < __atomic_load_n(&jn_code_text, __ATOMIC_RELAXED);
}

/* Follows the frame pointers of a stopped or interrupted thread into the sample; lo to hi is its stack. link: the
 * register with the return address, where there is one. Returns the number of functions. */
static __attribute__((no_sanitize("address"))) uint32_t jn_sample_walk(JnSample* s, uintptr_t pc, uintptr_t sp, uintptr_t fp, uintptr_t link, uintptr_t lo, uintptr_t hi) {
    const uintptr_t word = sizeof(uintptr_t);
    uint32_t n = 0;
    s->pc[n++] = jn_is_code(pc) ? (uint32_t)pc : 0;
    if (sp < lo || sp >= hi) return n;
    if (s->pc[0] == 0) {
        /* In a library without frame pointers: the first return address belongs to the caller. */
        for (uintptr_t at = (sp + word - 1) & ~(word - 1); at + word <= hi && at < sp + 64 * word && at < fp; at += word) {
            uintptr_t value = *(uintptr_t*)at;
            if (jn_is_code(value)) {
                s->pc[n++] = (uint32_t)value;
                break;
            }
        }
    }
    if (s->pc[0] != 0) {
        /* Before the function has set up its frame, or after it left it, fp still belongs to the caller. */
        uintptr_t caller = sp + 16 <= hi ? jn_cpu_caller(pc, sp, fp >= sp && fp <= hi - 2 * word ? fp : 0, link) : 0;
        if (caller != 0 && jn_is_code(caller)) s->pc[n++] = (uint32_t)caller;
    }
    /* Libraries keep any value in fp: 0 minus the two words of a frame is no address of the stack either. */
    while (n < JN_SAMPLE_DEPTH && fp % word == 0) {
        const uintptr_t* up = jn_frame_up((const uintptr_t*)fp);
        if ((uintptr_t)up < sp || (uintptr_t)up > hi - 2 * word) break;
        const uintptr_t* back = jn_frame_back((const uintptr_t*)fp);
        if ((uintptr_t)back < sp || (uintptr_t)back > hi - word || !jn_is_code(*back)) break;
        s->pc[n++] = (uint32_t)*back;
        if (*up <= fp) break;
        fp = *up;
    }
    return n;
}

/* guards: those of the thread that the sample is from. */
static void jn_sample_end(JnRing* ring, JnSample* s, uint32_t n, const uint32_t (*guards)[2]) {
    s->n = n;
    s->patch = -1;
    for (uint32_t i = 0; i < n && i < 3; i++) {
        const JnCodeRange* r = s->pc[i] != 0 && jn_in_arena(s->pc[i]) ? jn_code_range(s->pc[i]) : NULL;
        if (r == NULL || r->patch < 0) continue;
        s->patch = r->patch;
        s->hits = guards[r->patch % JN_GUARD_SLOTS][0];
        s->misses = guards[r->patch % JN_GUARD_SLOTS][1];
        break;
    }
    __atomic_store_n(&ring->head, ring->head + 1, __ATOMIC_RELEASE);
}

/* Threads of the JIT itself: their work is not that of the program. */
static JnThreadId jn_prof_own[80];
static uint32_t   jn_prof_own_count;

static void jn_prof_skip_me(void) {
    uint32_t i = __atomic_fetch_add(&jn_prof_own_count, 1, __ATOMIC_ACQ_REL);
    if (i < sizeof(jn_prof_own) / sizeof(jn_prof_own[0])) __atomic_store_n(&jn_prof_own[i], jn_own_tid(), __ATOMIC_RELEASE);
}

static int jn_prof_skipped(JnThreadId tid) {
    for (uint32_t i = 0; i < sizeof(jn_prof_own) / sizeof(jn_prof_own[0]); i++) if (__atomic_load_n(&jn_prof_own[i], __ATOMIC_ACQUIRE) == tid) return 1;
    return 0;
}

static JnRing* jn_ring_free_list;

#ifdef _WIN32
#include "jnative_runtime/jit/windows/profile.c"
#else
#include "jnative_runtime/jit/linux/profile.c"
#endif

static void jn_prof_drain(void (*take)(JnRing*, const JnSample*)) {
    for (JnRing* ring = jn_rings; ring != NULL; ring = ring->next) {
#ifndef _WIN32
        if (ring->fd >= 0) {
            jn_perf_drain(ring, take);
            continue;
        }
#endif
        uint32_t head = __atomic_load_n(&ring->head, __ATOMIC_ACQUIRE);
        for (; ring->tail != head; __atomic_store_n(&ring->tail, ring->tail + 1, __ATOMIC_RELEASE)) {
            take(ring, &ring->samples[ring->tail % JN_RING_SIZE]);
        }
    }
}
