/* Windows has no timer that interrupts a busy thread, so one thread looks at the others: it stops each that has
 * worked for a while and reads its stack. A stopped thread can hold any lock, so nothing here takes one meanwhile. */

typedef NTSTATUS (NTAPI* JnNextThread)(HANDLE process, HANDLE before, ACCESS_MASK access, ULONG attributes, ULONG flags, PHANDLE next);
typedef NTSTATUS (NTAPI* JnThreadInfo)(HANDLE thread, ULONG kind, PVOID to, ULONG size, PULONG used);

static JnNextThread     jn_next_thread;
static JnThreadInfo     jn_thread_info;
static HANDLE           jn_prof_wake;
static pthread_mutex_t  jn_rings_lock = PTHREAD_MUTEX_INITIALIZER;
static int64_t          jn_guards_offset;
static const uint32_t   jn_no_guards[JN_GUARD_SLOTS][2];

/* A thread can be anywhere, also in code of others. Nothing has to be in front of a page. */
static int jn_page_starts(const void* at) { return ((uintptr_t)at & 4095) < 4; }

/* ---------------------------------------------------------------- walking the stack */

#ifndef __x86_64__
/* Every function here has a frame pointer. */
#ifdef __i386__
#define JN_STACK_OF(c) (c)->Esp, (c)->Ebp, 0
#else
#define JN_STACK_OF(c) (c)->Sp, (c)->Fp, (c)->Lr
#endif
static void jn_prof_take(JnRing* ring, const CONTEXT* c) {
    if (ring->head - __atomic_load_n(&ring->tail, __ATOMIC_ACQUIRE) >= JN_RING_SIZE) return;
    JnSample* s = &ring->samples[ring->head % JN_RING_SIZE];
    uint32_t n = jn_sample_walk(s, JN_CONTEXT_PC(c), JN_STACK_OF(c), (uintptr_t)ring->tib->StackLimit, (uintptr_t)ring->tib->StackBase);
    const char* block = jn_thread_block(ring->tib);
    jn_sample_end(ring, s, n, block != NULL ? (const uint32_t (*)[2])(block + jn_guards_offset) : jn_no_guards);
}

#ifdef __i386__
static uint64_t jn_ticks(void) { return __builtin_ia32_rdtsc(); }
static uint64_t jn_cycles_to_ticks(uint64_t cycles, uint64_t passed) { (void)passed; return cycles; }

static int jn_in_system(const CONTEXT* c) {
    const uint8_t* at = (const uint8_t*)c->Eip;
    return !jn_page_starts(at) && at[-2] == 0xff && at[-1] == 0xd2;    /* call *%edx: to the 64-bit system */
}
#else
static int jn_in_system(const CONTEXT* c) {
    const uint32_t* at = (const uint32_t*)c->Pc;
    return !jn_page_starts(at) && (at[-1] & 0xffe0001f) == 0xd4000001;    /* svc */
}

/* The cycles of a thread are those of the processor, and the clock that all can read is another one. A thread that
 * works all the time shows how many fit into one of its ticks. */
static uint64_t jn_ticks(void) { return (uint64_t)_ReadStatusReg(ARM64_CNTVCT); }
static uint64_t jn_cycles_to_ticks(uint64_t cycles, uint64_t passed) {
    static double most = 1e-9;
    double now = (double)cycles / (double)(passed + 1);
    most = now > most ? now : most * 0.99999;
    return (uint64_t)((double)cycles / most);
}
#endif
#else
static uint64_t jn_ticks(void) { return __builtin_ia32_rdtsc(); }
static uint64_t jn_cycles_to_ticks(uint64_t cycles, uint64_t passed) { (void)passed; return cycles; }

static int jn_in_system(const CONTEXT* c) {
    const uint8_t* at = (const uint8_t*)(uintptr_t)c->Rip;
    return !jn_page_starts(at) && at[-2] == 0x0f && at[-1] == 0x05;    /* syscall */
}

/* Bytes between the stack pointer and the return address, or -1. inner: the function that runs right now. */
static int32_t jn_frame_size(uintptr_t pc, int inner) {
    static struct { uintptr_t pc; int32_t size; } known[4096];
    if (inner) {
        const uint8_t* at = (const uint8_t*)pc;
        int32_t left = 0;
        for (;; left += 8) {
            if ((at[0] & 0xf8) == 0x58) at += 1;                                    /* pop */
            else if (at[0] == 0x41 && (at[1] & 0xf8) == 0x58) at += 2;
            else break;
        }
        if (at[0] == 0xc3) return left;
        const RUNTIME_FUNCTION* f = jn_unwind_find(pc);
        return f == NULL ? 0 : jn_frame_put(f, (uint32_t)(pc - JN_IMAGE_BASE) - f->BeginAddress);
    }
    uint32_t slot = (uint32_t)(pc ^ pc >> 12) % 4096;
    if (known[slot].pc != pc) {
        const RUNTIME_FUNCTION* f = jn_unwind_find(pc - 1);
        known[slot].size = f == NULL ? -1 : jn_frame_put(f, UINT32_MAX);
        known[slot].pc = pc;
    }
    return known[slot].size;
}

static int jn_follows_call(uintptr_t pc) {
    const uint8_t* at = (const uint8_t*)pc;
    if (pc - (uintptr_t)jn_code_arena < 8) return 0;    /* no memory is in front of it */
    if (at[-5] == 0xe8) return 1;
    for (int n = 2; n <= 7; n++) if (at[-n] == 0xff && (at[1 - n] & 0x38) == 0x10) return 1;
    return 0;
}

static void jn_prof_take(JnRing* ring, const CONTEXT* c) {
    uintptr_t pc = c->Rip, sp = c->Rsp;
    if (ring->head - __atomic_load_n(&ring->tail, __ATOMIC_ACQUIRE) >= JN_RING_SIZE) return;
    JnSample* s = &ring->samples[ring->head % JN_RING_SIZE];
    uintptr_t lo = (uintptr_t)ring->tib->StackLimit, hi = (uintptr_t)ring->tib->StackBase;
    uint32_t n = 0;
    int inner = jn_is_code(pc);
    s->pc[n++] = inner ? (uint32_t)pc : 0;
    if (sp < lo || sp >= hi || (sp & 7) != 0) pc = 0;
    if (!inner && pc != 0) {
        /* In a library: the first return address into the program belongs to the caller. */
        uintptr_t end = sp + 1024 < hi - 8 ? sp + 1024 : hi - 8;
        for (pc = 0; sp <= end && pc == 0; sp += 8) {
            uintptr_t value = *(const uintptr_t*)sp;
            if (jn_is_code(value) && jn_follows_call(value)) pc = value;
        }
        if (pc != 0) s->pc[n++] = (uint32_t)pc;
    }
    while (pc != 0 && n < JN_SAMPLE_DEPTH) {
        int32_t size = jn_frame_size(pc, inner);
        inner = 0;
        if (size < 0 || (size & 7) != 0 || sp + (uint32_t)size + 8 > hi) break;
        sp += (uint32_t)size + 8;
        pc = *(const uintptr_t*)(sp - 8);
        if (!jn_is_code(pc) || !jn_follows_call(pc)) break;
        s->pc[n++] = (uint32_t)pc;
    }
    const char* block = jn_thread_block(ring->tib);
    jn_sample_end(ring, s, n, block != NULL ? (const uint32_t (*)[2])(block + jn_guards_offset) : jn_no_guards);
}

#endif

/* ---------------------------------------------------------------- looking at the threads */

static int jn_thread_cycles(HANDLE thread, ULONG64* cycles) {
    if (QueryThreadCycleTime(thread, cycles)) return 1;
    FILETIME created, ended, kernel, user;
    if (!GetThreadTimes(thread, &created, &ended, &kernel, &user)) return 0;
    *cycles = ((uint64_t)kernel.dwHighDateTime << 32 | kernel.dwLowDateTime) + ((uint64_t)user.dwHighDateTime << 32 | user.dwLowDateTime);
    return 1;
}

/* busy: it has worked most of the time lately. Otherwise a thread inside a system call probably waits there. */
static int jn_prof_look(JnRing* ring, int busy) {
    CONTEXT context;
    int taken = 0;
    context.ContextFlags = CONTEXT_CONTROL;
    if (SuspendThread(ring->thread) == (DWORD)-1) return 0;
    if (GetThreadContext(ring->thread, &context)) {
        if (busy || !jn_in_system(&context)) {
            jn_prof_take(ring, &context);
            taken = 1;
        }
    }
    ResumeThread(ring->thread);
    return taken;
}

static void* jn_prof_main(void* unused) {
    (void)unused;
    jn_thread_name("jn-jit-profile");
    jn_prof_skip_me();
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
    HANDLE timer = CreateWaitableTimerExW(NULL, NULL, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    if (timer == NULL) timer = CreateWaitableTimerExW(NULL, NULL, 0, TIMER_ALL_ACCESS);
    LARGE_INTEGER due = {.QuadPart = -(LONGLONG)(jn_prof_interval / 100)};
    uint64_t from_ns = jn_jit_now(), from = jn_ticks();
    DWORD self = GetCurrentThreadId();
    for (;;) {
        WaitForSingleObject(jn_prof_wake, INFINITE);
        if (timer == NULL || !SetWaitableTimer(timer, &due, 0, NULL, NULL, FALSE)) Sleep(1);
        else WaitForSingleObject(timer, INFINITE);
        uint64_t now = jn_ticks();
        uint64_t interval = (uint64_t)((double)(now - from) / (double)(jn_jit_now() - from_ns + 1) * (double)jn_prof_interval);
        pthread_mutex_lock(&jn_rings_lock);
        for (JnRing* ring = jn_rings; ring != NULL; ring = ring->next) {
            if (ring->tid == self) continue;    /* listed before it said who it is */
            if (ring->rest > 0) {
                ring->rest--;
                continue;
            }
            ULONG64 cycles;
            if (!jn_thread_cycles(ring->thread, &cycles)) continue;
            uint64_t passed = now - ring->looked, worked = jn_cycles_to_ticks(cycles - ring->cycles, passed);
            ring->cycles = cycles;
            ring->looked = now;
            if (worked < interval / 64) {
                /* It sleeps: asking costs more than it does. */
                if (ring->idle < 8) ring->idle++;
                ring->rest = ring->idle;
                continue;
            }
            ring->idle = 0;
            ring->owed += worked;
            if (ring->owed < interval) continue;
            if (jn_prof_look(ring, worked >= passed / 2)) ring->owed = 0;
            else ring->owed = interval;
        }
        pthread_mutex_unlock(&jn_rings_lock);
    }
    return NULL;
}

static int jn_prof_start(uint64_t interval_ns) {
    HMODULE system = GetModuleHandleW(L"ntdll");
    jn_prof_interval = interval_ns < 100000 ? 100000 : interval_ns;
    jn_next_thread = (JnNextThread)GetProcAddress(system, "NtGetNextThread");
    jn_thread_info = (JnThreadInfo)GetProcAddress(system, "NtQueryInformationThread");
    jn_guards_offset = jn_thread_offset(jn_jit_guards);
    jn_prof_wake = CreateEventW(NULL, TRUE, FALSE, NULL);
    return jn_next_thread != NULL && jn_thread_info != NULL && jn_prof_wake != NULL
        && jn_get_text_range(&jn_prof_text_low, &jn_prof_text_high) && jn_service_thread(jn_prof_main);
}

static int jn_prof_has_branches(void) {
    errno = ENOSYS;
    return 0;
}

static void jn_ring_close(JnRing* ring) {
    CloseHandle(ring->thread);
    ring->next = jn_ring_free_list;
    jn_ring_free_list = ring;
}

static void jn_ring_open(HANDLE thread, DWORD tid) {
    struct { NTSTATUS status; const NT_TIB* tib; void* rest[8]; } info = {0};
    JnRing* ring = NULL;
    if (jn_thread_info(thread, 0, &info, sizeof(void*) == 8 ? 48 : 28, NULL) >= 0 && info.tib != NULL) {
        ring = jn_ring_free_list;
        if (ring != NULL) jn_ring_free_list = ring->next;
        else ring = calloc(1, sizeof(JnRing));
    }
    if (ring == NULL) {
        CloseHandle(thread);
        return;
    }
    ULONG64 cycles = 0;
    jn_thread_cycles(thread, &cycles);
    ring->tid = tid;
    ring->fd = -1;
    ring->thread = thread;
    ring->tib = info.tib;
    ring->cycles = cycles;
    ring->looked = jn_ticks();
    ring->owed = 0;
    ring->idle = ring->rest = 0;
    ring->last_patch = -1;
    ring->tail = ring->head;
    ring->seen = 1;
    pthread_mutex_lock(&jn_rings_lock);
    ring->next = jn_rings;
    jn_rings = ring;
    pthread_mutex_unlock(&jn_rings_lock);
}

/* Threads come and go without telling the profiler; the system's list is the truth. */
static void jn_prof_threads(int lbr) {
    (void)lbr;
    for (JnRing* r = jn_rings; r != NULL; r = r->next) r->seen = 0;
    HANDLE before = NULL, thread;
    DWORD self = GetCurrentThreadId();
    int keep = 1;    /* "before" belongs to a ring */
    const ACCESS_MASK access = THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION | SYNCHRONIZE;
    while (jn_next_thread(GetCurrentProcess(), before, access, 0, 0, &thread) >= 0) {
        if (!keep) CloseHandle(before);
        before = thread;
        keep = 0;
        DWORD tid = GetThreadId(thread);
        JnRing* ring = jn_rings;
        while (ring != NULL && ring->tid != tid) ring = ring->next;
        if (ring != NULL) ring->seen = 1;
        HANDLE own;
        if (ring != NULL || tid == self || jn_prof_skipped(tid)
            || !DuplicateHandle(GetCurrentProcess(), thread, GetCurrentProcess(), &own, 0, FALSE, DUPLICATE_SAME_ACCESS)) continue;
        jn_ring_open(own, tid);
    }
    if (!keep) CloseHandle(before);
    pthread_mutex_lock(&jn_rings_lock);
    for (JnRing** at = &jn_rings; *at != NULL;) {
        JnRing* ring = *at;
        if (ring->seen) {
            at = &ring->next;
            continue;
        }
        *at = ring->next;
        jn_ring_close(ring);
    }
    pthread_mutex_unlock(&jn_rings_lock);
    if (jn_rings != NULL) SetEvent(jn_prof_wake);
}

/* The process ends: nobody gets stopped any more, because the system ends this thread without letting the other go on. */
static void jn_prof_end(void) { pthread_mutex_lock(&jn_rings_lock); }

static void jn_prof_stop(void) {
    ResetEvent(jn_prof_wake);
    pthread_mutex_lock(&jn_rings_lock);
    while (jn_rings != NULL) {
        JnRing* ring = jn_rings;
        jn_rings = ring->next;
        jn_ring_close(ring);
    }
    pthread_mutex_unlock(&jn_rings_lock);
}
