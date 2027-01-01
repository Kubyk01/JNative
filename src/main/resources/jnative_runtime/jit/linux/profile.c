/* Samples from a CPU-time timer of each thread, or from the branch records of the CPU. */

#include <linux/perf_event.h>
#include <sys/ioctl.h>

static struct sigaction jn_prof_previous;

static void jn_prof_take(JnRing* ring, uintptr_t pc, uintptr_t sp, uintptr_t fp, uintptr_t link) {
    if (ring->head - __atomic_load_n(&ring->tail, __ATOMIC_ACQUIRE) >= JN_RING_SIZE) return;
    JnSample* s = &ring->samples[ring->head % JN_RING_SIZE];
    uintptr_t hi = jn_stack_hi;
    jn_sample_end(ring, s, jn_sample_walk(s, pc, sp, fp, link, hi != UINTPTR_MAX ? jn_stack_lo : UINTPTR_MAX, hi), jn_jit_guards);
}

static void jn_prof_signal(int sig, siginfo_t* info, void* context) {
    if (info->si_code != SI_TIMER || info->si_value.sival_ptr == NULL) {
        if (jn_prof_previous.sa_flags & SA_SIGINFO) jn_prof_previous.sa_sigaction(sig, info, context);
        else if (jn_prof_previous.sa_handler != SIG_DFL && jn_prof_previous.sa_handler != SIG_IGN) jn_prof_previous.sa_handler(sig);
        return;
    }
    int saved = errno;
    const mcontext_t* m = &((ucontext_t*)context)->uc_mcontext;
#if defined(__aarch64__)
    jn_prof_take(info->si_value.sival_ptr, (uintptr_t)m->pc, (uintptr_t)m->sp, (uintptr_t)m->regs[29], (uintptr_t)m->regs[30]);
#elif defined(__riscv)
    jn_prof_take(info->si_value.sival_ptr, (uintptr_t)m->__gregs[REG_PC], (uintptr_t)m->__gregs[REG_SP], (uintptr_t)m->__gregs[REG_S0], (uintptr_t)m->__gregs[REG_RA]);
#elif defined(__powerpc64__)
    jn_prof_take(info->si_value.sival_ptr, m->gp_regs[PT_NIP], m->gp_regs[PT_R1], m->gp_regs[PT_R1], m->gp_regs[PT_LNK]);
#elif defined(__arm__)
    jn_prof_take(info->si_value.sival_ptr, m->arm_pc, m->arm_sp, m->arm_fp, m->arm_lr);
#elif defined(__i386__)
    jn_prof_take(info->si_value.sival_ptr, (uintptr_t)m->gregs[REG_EIP], (uintptr_t)m->gregs[REG_ESP], (uintptr_t)m->gregs[REG_EBP], 0);
#elif defined(__s390x__)
    jn_prof_take(info->si_value.sival_ptr, m->psw.addr, m->gregs[15], m->gregs[15], m->gregs[14]);
#else
    jn_prof_take(info->si_value.sival_ptr, (uintptr_t)m->gregs[REG_RIP], (uintptr_t)m->gregs[REG_RSP], (uintptr_t)m->gregs[REG_RBP], 0);
#endif
    errno = saved;
}

static int jn_prof_start(uint64_t interval_ns) {
    jn_prof_interval = interval_ns < 100000 ? 100000 : interval_ns;
    if (!jn_get_text_range(&jn_prof_text_low, &jn_prof_text_high)) return 0;
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_sigaction = jn_prof_signal;
    sa.sa_flags = SA_SIGINFO | SA_RESTART | SA_ONSTACK;
    sigemptyset(&sa.sa_mask);
    return sigaction(SIGPROF, &sa, &jn_prof_previous) == 0;
}

/* CPU-time clock of a thread, as pthread_getcpuclockid computes it. */
static clockid_t jn_thread_clock(pid_t tid) {
    return (clockid_t)((~(unsigned)tid << 3) | 6);
}

static int jn_timer_open(JnRing* ring) {
    struct sigevent event;
    memset(&event, 0, sizeof(event));
    event.sigev_notify = SIGEV_THREAD_ID;
    event.sigev_signo = SIGPROF;
    event.sigev_value.sival_ptr = ring;
#ifdef sigev_notify_thread_id
    event.sigev_notify_thread_id = ring->tid;
#else
    event._sigev_un._tid = ring->tid;
#endif
    if (timer_create(jn_thread_clock(ring->tid), &event, &ring->timer) != 0) return 0;
    struct itimerspec every;
    every.it_interval.tv_sec = (time_t)(jn_prof_interval / 1000000000u);
    every.it_interval.tv_nsec = (long)(jn_prof_interval % 1000000000u);
    every.it_value = every.it_interval;
    if (timer_settime(ring->timer, 0, &every, NULL) == 0) return 1;
    timer_delete(ring->timer);
    return 0;
}

#define JN_PERF_PAGES 16

static int jn_perf_open(pid_t tid) {
    struct perf_event_attr a;
    memset(&a, 0, sizeof(a));
    a.size = sizeof(a);
    a.type = PERF_TYPE_HARDWARE;
    a.config = PERF_COUNT_HW_BRANCH_INSTRUCTIONS;
    a.sample_period = jn_prof_interval / 2;
    a.sample_type = PERF_SAMPLE_IP | PERF_SAMPLE_BRANCH_STACK;
    a.branch_sample_type = PERF_SAMPLE_BRANCH_USER | PERF_SAMPLE_BRANCH_ANY_CALL;
    a.exclude_kernel = 1;
    a.exclude_hv = 1;
    return (int)syscall(SYS_perf_event_open, &a, tid, -1, -1, PERF_FLAG_FD_CLOEXEC);
}

static int jn_prof_has_branches(void) {
    int fd = jn_perf_open(jn_own_tid());
    if (fd >= 0) close(fd);
    return fd >= 0;
}

static int jn_perf_attach(JnRing* ring) {
    ring->fd = jn_perf_open(ring->tid);
    if (ring->fd < 0) return 0;
    ring->perf = mmap(NULL, (1 + JN_PERF_PAGES) * JN_PAGE, PROT_READ | PROT_WRITE, MAP_SHARED, ring->fd, 0);
    if (ring->perf != MAP_FAILED) return 1;
    close(ring->fd);
    ring->fd = -1;
    return 0;
}

static void jn_ring_close(JnRing* ring) {
    if (ring->fd >= 0) {
        munmap(ring->perf, (1 + JN_PERF_PAGES) * JN_PAGE);
        close(ring->fd);
    } else {
        timer_delete(ring->timer);
    }
    /* A signal of the deleted timer may still be on its way, so the ring itself stays. */
}

/* Threads come and go without telling the profiler; the kernel's list is the truth. */
static void jn_prof_threads(int lbr) {
    DIR* dir = opendir("/proc/self/task");
    if (dir == NULL) return;
    pid_t self = (pid_t)syscall(SYS_gettid);
    for (JnRing* r = jn_rings; r != NULL; r = r->next) r->seen = 0;
    struct dirent* e;
    while ((e = readdir(dir)) != NULL) {
        pid_t tid = (pid_t)atoi(e->d_name);
        if (tid <= 0 || tid == self || jn_prof_skipped(tid)) continue;
        JnRing* ring = jn_rings;
        while (ring != NULL && ring->tid != tid) ring = ring->next;
        if (ring != NULL && ring->fd < 0) {
            /* The timer stops with its thread; a new thread may have the same number. */
            struct itimerspec left;
            if (timer_gettime(ring->timer, &left) != 0 || (left.it_value.tv_sec == 0 && left.it_value.tv_nsec == 0)) {
                timer_delete(ring->timer);
                if (!jn_timer_open(ring)) continue;
            }
        }
        if (ring == NULL) {
            ring = jn_ring_free_list;
            if (ring != NULL) jn_ring_free_list = ring->next;
            else ring = calloc(1, sizeof(JnRing));
            if (ring == NULL) break;
            ring->tid = tid;
            ring->fd = -1;
            ring->last_patch = -1;
            ring->tail = ring->head;
            if (!(lbr ? jn_perf_attach(ring) : jn_timer_open(ring))) {
                ring->next = jn_ring_free_list;
                jn_ring_free_list = ring;
                continue;
            }
            ring->next = jn_rings;
            jn_rings = ring;
        }
        ring->seen = 1;
    }
    closedir(dir);
    for (JnRing** at = &jn_rings; *at != NULL;) {
        JnRing* ring = *at;
        if (ring->seen) {
            at = &ring->next;
            continue;
        }
        *at = ring->next;
        jn_ring_close(ring);
        ring->next = jn_ring_free_list;
        jn_ring_free_list = ring;
    }
}

static void jn_prof_stop(void) {
    while (jn_rings != NULL) {
        JnRing* ring = jn_rings;
        jn_rings = ring->next;
        jn_ring_close(ring);
        ring->next = jn_ring_free_list;
        jn_ring_free_list = ring;
    }
}

/* Branch records carry exact caller and callee addresses; each call becomes a two-frame sample. */
static void jn_perf_drain(JnRing* ring, void (*take)(JnRing*, const JnSample*)) {
    struct perf_event_mmap_page* page = (struct perf_event_mmap_page*)ring->perf;
    const char* data = ring->perf + JN_PAGE;
    const uint64_t size = JN_PERF_PAGES * JN_PAGE;
    uint64_t head = __atomic_load_n(&page->data_head, __ATOMIC_ACQUIRE), tail = page->data_tail;
    uint64_t record[2 + 1 + 3 * 64];
    while (tail < head) {
        struct perf_event_header h;
        for (size_t i = 0; i < sizeof(h); i++) ((char*)&h)[i] = data[(tail + i) % size];
        if (h.size < sizeof(h)) break;
        if (h.type == PERF_RECORD_SAMPLE && h.size <= sizeof(record)) {
            for (size_t i = 0; i < h.size; i++) ((char*)record)[i] = data[(tail + i) % size];
            uint64_t ip = record[1], n = record[2];
            JnSample s = {.n = 1, .patch = -1};
            s.pc[0] = jn_is_code(ip) ? (uint32_t)ip : 0;
            take(ring, &s);
            for (uint64_t i = 0; i < n && 3 + 3 * i + 1 < h.size / 8; i++) {
                uint64_t from = record[3 + 3 * i], to = record[3 + 3 * i + 1];
                if (!jn_is_code(from) || !jn_is_code(to)) continue;
                s.n = 2;
                s.pc[0] = (uint32_t)to;
                s.pc[1] = (uint32_t)from + 1;
                take(ring, &s);
            }
        }
        tail += h.size;
    }
    __atomic_store_n(&page->data_tail, tail, __ATOMIC_RELEASE);
}
