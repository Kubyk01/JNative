/* Stacks for virtual threads.
 *
 * A virtual thread has a stack of its own and a thread area of its own. Everything that the runtime, the C library and
 * the compiled code keep for each thread moves along when it goes on in another thread of the system (its carrier), and
 * addresses into that area stay valid. So for all others it is a thread like any other, one that waits in a system call
 * while it is not mounted.
 *
 * The C library offers no way to get such an area. So a thread copies its own one before anything has used it, and each
 * stack starts with that copy. Where this does not work, each virtual thread gets a thread of the system. */

#define JN_FIBER_CRITICAL 2    /* reasons of jdk.internal.vm.Continuation */
#define JN_FIBER_NATIVE   3

#if defined(__linux__) && defined(__GLIBC__) && (defined(__x86_64__) || defined(__aarch64__)) && !JN_ASAN

#include <sys/auxv.h>
#if defined(__x86_64__)
#include "jnative_runtime/fiber/x86_64/switch.c"
#else
#include "jnative_runtime/fiber/aarch64/switch.c"
#endif

extern const ptrdiff_t __rseq_offset __attribute__((weak));
extern const unsigned int __rseq_size __attribute__((weak));

#define JN_FIBER_SIZE ((size_t)2 << 20)
#define JN_FIBER_HOT  64      /* so many idle stacks keep their place in the runtime */
#define JN_FIBER_MANY 256     /* with more than that, a waiting one keeps no memory to allocate from */
#define JN_FIBER_PART 256

typedef struct JnFiber {
    uintptr_t       sp;              /* while it is not mounted */
    uintptr_t       area;
    uintptr_t       carrier_sp, carrier_area;
    char*           base;
    uintptr_t       top;
    void          (*body)(void*);
    void*           argument;
    void*           local;           /* of whoever uses it, as long as the stack exists */
    JnHoldThread*   lender;          /* the carrier, whose blocks it allocates from */
    int             pins, done, attached;
    struct JnFiber* next;
} JnFiber;

/* The copy: the end of a region of JN_FIBER_SIZE bytes. */
static struct {
    char*     region;
    char*     bytes;
    size_t    from, size, area;
    uint32_t* moves;                 /* words that hold an address in the region */
    size_t    moves_n;
    uint64_t* dtv;
    size_t    dtv_words;
    size_t    tid_at;                /* from the thread pointer, or 0 */
    pid_t     tid;
    int       direct;
} jn_fiber_model;

static jn_mutex_t jn_fiber_lock = JN_MUTEX_INITIALIZER;
static JnFiber*   jn_fiber_idle;
static size_t     jn_fiber_idle_n, jn_fiber_n;

/* Nothing that allocates or belongs to the runtime may run here before the copy is made. */
static __attribute__((noinline)) void* jn_fiber_model_main(void* unused) {
    (void)unused;
    uintptr_t from = ((uintptr_t)__builtin_frame_address(0) + 127) & ~(uintptr_t)63, region = (uintptr_t)jn_fiber_model.region;
    jn_fiber_model.from = from - region;
    jn_fiber_model.size = region + JN_FIBER_SIZE - from;
    jn_fiber_model.area = jn_fiber_area() - region;
    memcpy(jn_fiber_model.bytes, (void*)from, jn_fiber_model.size);
    const uint64_t* dtv = *(const uint64_t**)(jn_fiber_area() + JN_AREA_DTV);
    size_t slots = dtv[-2];
    if (slots > 0 && slots < 4096) {
        jn_fiber_model.dtv_words = 2 * (slots + 2);
        memcpy(jn_fiber_model.bytes + jn_fiber_model.size, dtv - 2, jn_fiber_model.dtv_words * sizeof(uint64_t));
    }
    jn_fiber_model.tid = (pid_t)syscall(SYS_gettid);
    return NULL;
}

static int jn_fiber_model_make(void) {
    size_t room = 2 * JN_FIBER_SIZE;
    char* region = mmap(NULL, JN_FIBER_SIZE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    char* bytes = mmap(NULL, room, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (region == MAP_FAILED || bytes == MAP_FAILED) return 0;
    jn_fiber_model.region = region;
    jn_fiber_model.bytes = bytes;
    jn_fiber_model.direct = jn_fiber_direct();
    pthread_t thread;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    int made = pthread_attr_setstack(&attr, region, JN_FIBER_SIZE) == 0 && pthread_create(&thread, &attr, jn_fiber_model_main, NULL) == 0;
    pthread_attr_destroy(&attr);
    if (!made) return 0;
    pthread_join(thread, NULL);

    uintptr_t lo = (uintptr_t)region, hi = lo + JN_FIBER_SIZE;
    size_t words = jn_fiber_model.size / sizeof(uintptr_t), at = jn_fiber_model.area - jn_fiber_model.from;
    uintptr_t* copy = (uintptr_t*)bytes;
    jn_fiber_model.moves = malloc(words * sizeof(uint32_t));
    if (jn_fiber_model.moves == NULL || jn_fiber_model.dtv_words == 0 || jn_fiber_model.area < jn_fiber_model.from) return 0;
    for (size_t i = 0; i < words; i++) {
        if (copy[i] < lo || copy[i] >= hi) continue;
        copy[i] -= lo;
        jn_fiber_model.moves[jn_fiber_model.moves_n++] = (uint32_t)i;
    }
    /* The kernel tells the CPU only to the thread itself. */
    if (&__rseq_offset != NULL && &__rseq_size != NULL && __rseq_size >= 8) {
        int32_t* cpu = (int32_t*)(bytes + at + __rseq_offset);
        if ((char*)cpu >= bytes && (char*)(cpu + 2) <= bytes + jn_fiber_model.size) {
            cpu[0] = 0;
            cpu[1] = -1;
        }
    }
    int found = 0;
    for (size_t i = 0; i + 4 <= jn_fiber_model.size; i += 4) {
        if (*(int32_t*)(bytes + i) != jn_fiber_model.tid) continue;
        found++;
        jn_fiber_model.tid_at = i - at;
    }
    if (found != 1) jn_fiber_model.tid_at = 0;

    uint64_t* dtv = (uint64_t*)(bytes + jn_fiber_model.size);
    jn_fiber_model.dtv = malloc(jn_fiber_model.dtv_words * sizeof(uint64_t));
    if (jn_fiber_model.dtv == NULL) return 0;
    memcpy(jn_fiber_model.dtv, dtv, jn_fiber_model.dtv_words * sizeof(uint64_t));
    munmap(region, JN_FIBER_SIZE);
    return 1;
}

static void jn_fiber_main(void* self);

static JnFiber* jn_fiber_create(void) {
    JnFiber* f = calloc(1, sizeof(JnFiber));
    uint64_t* dtv = malloc(jn_fiber_model.dtv_words * sizeof(uint64_t));
    char* base = mmap(NULL, JN_FIBER_SIZE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_STACK, -1, 0);
    size_t guard = (size_t)sysconf(_SC_PAGESIZE);
    if (f == NULL || dtv == NULL || base == MAP_FAILED || mprotect(base, guard, PROT_NONE) != 0) {
        if (base != MAP_FAILED) munmap(base, JN_FIBER_SIZE);
        free(f);
        free(dtv);
        return NULL;
    }
    madvise(base, JN_FIBER_SIZE, MADV_NOHUGEPAGE);
    uintptr_t lo = (uintptr_t)jn_fiber_model.region, hi = lo + JN_FIBER_SIZE;
    char* top = base + jn_fiber_model.from;
    static const char zeros[JN_FIBER_PART];
    for (size_t at = 0; at < jn_fiber_model.size; at += JN_FIBER_PART) {
        size_t n = jn_fiber_model.size - at < JN_FIBER_PART ? jn_fiber_model.size - at : JN_FIBER_PART;
        if (memcmp(jn_fiber_model.bytes + at, zeros, n) != 0) memcpy(top + at, jn_fiber_model.bytes + at, n);
    }
    for (size_t i = 0; i < jn_fiber_model.moves_n; i++) ((uintptr_t*)top)[jn_fiber_model.moves[i]] += (uintptr_t)base;
    memcpy(dtv, jn_fiber_model.dtv, jn_fiber_model.dtv_words * sizeof(uint64_t));
    for (size_t i = 4; i < jn_fiber_model.dtv_words; i += 2) {
        if (dtv[i] >= lo && dtv[i] < hi) {
            dtv[i] += (uintptr_t)base - lo;
        } else {
            /* Of a library that came later: the C library makes it when somebody asks. */
            dtv[i] = UINTPTR_MAX;
            dtv[i + 1] = 0;
        }
    }
    f->base = base + guard;
    f->top = (uintptr_t)top & ~(uintptr_t)15;
    f->area = (uintptr_t)base + jn_fiber_model.area;
    *(uint64_t**)(f->area + JN_AREA_DTV) = dtv + 2;
    f->sp = jn_fiber_first(f->top, jn_fiber_main, f);
    __atomic_add_fetch(&jn_fiber_n, 1, __ATOMIC_RELAXED);
    return f;
}

/* The open blocks stay with the carrier: each of hundreds of virtual threads would keep 64 KB per size, or open and close
 * them at every switch. This runs in the virtual thread while its carrier waits.
 *
 * In a round, each open block belongs to a thread that answers for it, and nobody may allocate from a block that is part
 * of a round before it has answered too. So the one that gets the blocks is never behind the one that had them: here the
 * virtual thread answers first, and a carrier does when it goes on (__jnative_fiber_run). */
static void jn_fiber_blocks(JnFiber* f, int back) {
    JnHoldThread *self = jn_hold_self, *carrier = f->lender;
    if (self == NULL || carrier == NULL) return;
    for (;;) {
        jn_safepoint_ack(self);
        int state = JN_TS_NATIVE;
        if (!__atomic_compare_exchange_n(&carrier->state, &state, JN_TS_SCANNING, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)) {
            jn_yield();
            continue;
        }
        if (__atomic_load_n(&carrier->acked, __ATOMIC_SEQ_CST) <= self->acked) break;
        jn_enter_native(carrier);
    }
    JnCursor* from = back ? self->cursors : carrier->cursors;
    JnCursor* to = back ? carrier->cursors : self->cursors;
    for (unsigned c = 0; c < JN_OBJ_CLASSES; c++) {
        if (from[c].block == 0 || to[c].block != 0) continue;
        to[c] = from[c];
        memset(&from[c], 0, sizeof(from[c]));
    }
    if (!back && !(self->acked & 1)) jn_cursors_ack(to, self->acked);
    jn_enter_native(carrier);
}

static void jn_fiber_main(void* self) {
    JnFiber* f = self;
    jn_fiber_self = f;
    jn_stack_lo = (uintptr_t)f->base;
    jn_stack_hi = f->top;
    for (;;) {
        if (!f->attached) __jnative_rc_thread_attach();
        f->attached = 1;
        jn_fiber_blocks(f, 0);
        f->body(f->argument);
        f->body = NULL;
        f->argument = NULL;
        f->done = 1;
        jn_fiber_blocks(f, 1);
        if (__atomic_load_n(&jn_fiber_idle_n, __ATOMIC_RELAXED) >= JN_FIBER_HOT) {
            __jnative_rc_thread_exit();
            f->attached = 0;
        }
        void* token = __jnative_block_begin();
        jn_fiber_switch(&f->sp, f->carrier_sp, f->carrier_area, jn_fiber_model.direct);
        __jnative_block_end(token);
    }
}

void* __jnative_fiber_take(void) {
    jn_mutex_lock(&jn_fiber_lock);
    JnFiber* f = jn_fiber_idle;
    if (f != NULL) {
        jn_fiber_idle = f->next;
        __atomic_store_n(&jn_fiber_idle_n, jn_fiber_idle_n - 1, __ATOMIC_RELAXED);
    }
    jn_mutex_unlock(&jn_fiber_lock);
    return f != NULL ? f : jn_fiber_create();
}

static void jn_fiber_give(JnFiber* f) {
    /* One that went deep gives the memory back. */
    size_t keep = 64 << 10;
    unsigned char there = 1;
    uintptr_t page = (f->top - keep) & ~(uintptr_t)65535;
    if (!f->attached || (mincore((void*)page, 1, &there) == 0 && (there & 1))) {
        uintptr_t to = f->attached ? page : f->sp & ~(uintptr_t)65535;
        if (to > (uintptr_t)f->base) madvise(f->base, to - (uintptr_t)f->base, MADV_DONTNEED);
        if (f->attached) madvise((void*)page, 4096, MADV_DONTNEED);
    }
    jn_mutex_lock(&jn_fiber_lock);
    f->next = jn_fiber_idle;
    jn_fiber_idle = f;
    __atomic_store_n(&jn_fiber_idle_n, jn_fiber_idle_n + 1, __ATOMIC_RELAXED);
    jn_mutex_unlock(&jn_fiber_lock);
}

void** __jnative_fiber_local(void* fiber) {
    return &((JnFiber*)fiber)->local;
}

/* Runs the stack until it yields (0) or the body has returned (1). Then it belongs to nobody any more. */
int __jnative_fiber_run(void* fiber, void (*body)(void*), void* argument) {
    JnFiber* f = fiber;
    if (body != NULL) {
        f->body = body;
        f->argument = argument;
        f->done = 0;
        f->pins = 0;
    }
    f->carrier_area = jn_fiber_area();
    /* Locks of the C library that a thread can take twice ask for it. */
    if (jn_fiber_model.tid_at) *(int32_t*)(f->area + jn_fiber_model.tid_at) = *(int32_t*)(f->carrier_area + jn_fiber_model.tid_at);
    void* token = __jnative_block_begin();
    f->lender = token;
    jn_fiber_switch(&f->carrier_sp, f->sp, f->area, jn_fiber_model.direct);
    __jnative_block_end(token);
    if (token != NULL) jn_safepoint_ack(token);
    if (!f->done) return 0;
    jn_fiber_give(f);
    return 1;
}

/* 0 when it goes on again, otherwise the reason why it cannot leave its carrier. */
int __jnative_fiber_yield(void) {
    JnFiber* f = jn_fiber_self;
    if (f == NULL) return JN_FIBER_NATIVE;
    if (f->pins > 0) return JN_FIBER_CRITICAL;
    jn_fiber_blocks(f, 1);
    if (f->lender == NULL && __atomic_load_n(&jn_fiber_n, __ATOMIC_RELAXED) > JN_FIBER_MANY) jn_cursors_close();
    void* token = __jnative_block_begin();
    jn_fiber_switch(&f->sp, f->carrier_sp, f->carrier_area, jn_fiber_model.direct);
    __jnative_block_end(token);
    jn_fiber_blocks(f, 0);
    return 0;
}

void __jnative_fiber_pin(int n) {
    if (jn_fiber_self != NULL) jn_fiber_self->pins += n;
}

static int jn_fiber_pinned(void) {
    return jn_fiber_self == NULL || jn_fiber_self->pins > 0;
}

typedef struct {
    void*     cell;
    pthread_t self;
} JnFiberProbe;

static void jn_fiber_probe(void* to) {
    JnFiberProbe* p = to;
    p->cell = malloc(40);
    free(p->cell);
    p->self = pthread_self();
    errno = ERANGE;
}

/* Two stacks must not see the same memory of malloc or the same errno, and must come back. */
static int jn_fiber_try(void) {
    const char* asked = getenv("JN_FIBERS");
    if ((asked != NULL && atoi(asked) == 0) || !jn_fiber_model_make()) return 0;
    JnFiber* a = jn_fiber_create();
    JnFiber* b = jn_fiber_create();
    if (a == NULL || b == NULL) return 0;
    JnFiberProbe first = {NULL, pthread_self()}, second = first;
    errno = 0;
    int done = __jnative_fiber_run(a, jn_fiber_probe, &first) && __jnative_fiber_run(b, jn_fiber_probe, &second);
    return done && errno == 0 && first.cell != NULL && first.cell != second.cell && !pthread_equal(first.self, second.self)
        && !pthread_equal(first.self, pthread_self());
}

int __jnative_fiber_usable(void) {
    static int usable;
    jn_mutex_lock(&jn_fiber_lock);
    int known = usable;
    jn_mutex_unlock(&jn_fiber_lock);
    if (known == 0) {
        known = jn_fiber_try() ? 1 : -1;
        jn_mutex_lock(&jn_fiber_lock);
        usable = known;
        jn_mutex_unlock(&jn_fiber_lock);
    }
    return known > 0;
}

#else

int    __jnative_fiber_usable(void) { return 0; }
void*  __jnative_fiber_take(void) { return NULL; }
void** __jnative_fiber_local(void* fiber) { (void)fiber; return NULL; }
int    __jnative_fiber_run(void* fiber, void (*body)(void*), void* argument) { (void)fiber; (void)body; (void)argument; return 1; }
int    __jnative_fiber_yield(void) { return JN_FIBER_NATIVE; }
void   __jnative_fiber_pin(int n) { (void)n; }
static int jn_fiber_pinned(void) { return 1; }

#endif

/* ---------------------------------------------------------------- waiting for a lock */

/* States of java.lang.VirtualThread. */
#define JN_VT_RUNNING       2
#define JN_VT_BLOCKING      12
#define JN_VT_BLOCKED       13
#define JN_VT_WAITING       15
#define JN_VT_WAIT          16
#define JN_VT_TIMED_WAITING 17
#define JN_VT_TIMED_WAIT    18

extern void* __jnative_virtual_current(void);

typedef struct JnWoken {
    void*           thread;
    struct JnWoken* next;
} JnWoken;

static jn_mutex_t jn_woken_lock = JN_MUTEX_INITIALIZER;
static jn_cond_t  jn_woken_cond = JN_COND_INITIALIZER;
static JnWoken*   jn_woken_first;
static JnWoken**  jn_woken_last = &jn_woken_first;

/* The current virtual thread, if it can leave its carrier to wait; otherwise NULL. */
static void* jn_virtual_self(void) {
    if (jn_fiber_pinned() || VTHREAD_STATE_OFFSET < 0) return NULL;
    void* thread = __jnative_virtual_current();
    return thread != NULL && __atomic_load_n((int32_t*)((char*)thread + VTHREAD_STATE_OFFSET), __ATOMIC_ACQUIRE) == JN_VT_RUNNING ? thread : NULL;
}

/* VirtualThread.afterYield goes on from that state. */
static void jn_virtual_wait(void* thread, int state) {
    __atomic_store_n((int32_t*)((char*)thread + VTHREAD_STATE_OFFSET), state, __ATOMIC_SEQ_CST);
    __jnative_fiber_yield();
}

static void jn_virtual_wake(void* thread) {
    JnWoken* w = malloc(sizeof(JnWoken));
    if (w == NULL) {
        fprintf(stderr, "jnative: out of memory waking a virtual thread\n");
        abort();
    }
    __jnative_rc_inc(thread);
    *w = (JnWoken){thread, NULL};
    jn_mutex_lock(&jn_woken_lock);
    *jn_woken_last = w;
    jn_woken_last = &w->next;
    jn_cond_signal(&jn_woken_cond);
    jn_mutex_unlock(&jn_woken_lock);
}

static void jn_virtual_notified(void* thread) {
    __atomic_store_n((uint8_t*)thread + VTHREAD_NOTIFIED_OFFSET, 1, __ATOMIC_SEQ_CST);
    int32_t* state = (int32_t*)((char*)thread + VTHREAD_STATE_OFFSET);
    int32_t waits = JN_VT_WAIT;
    if (!__atomic_compare_exchange_n(state, &waits, JN_VT_BLOCKED, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)) {
        waits = JN_VT_TIMED_WAIT;
        __atomic_compare_exchange_n(state, &waits, JN_VT_BLOCKED, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
    }
    jn_virtual_wake(thread);
}

/* For the thread that puts them back to work: one at a time, and that one is not in any list of Java. */
void* __jnative_virtual_woken(void) {
    jn_mutex_lock(&jn_woken_lock);
    while (jn_woken_first == NULL) jn_cond_wait(&jn_woken_cond, &jn_woken_lock);
    JnWoken* w = jn_woken_first;
    jn_woken_first = w->next;
    if (jn_woken_first == NULL) jn_woken_last = &jn_woken_first;
    jn_mutex_unlock(&jn_woken_lock);
    void* thread = w->thread;
    free(w);
    return thread;
}
