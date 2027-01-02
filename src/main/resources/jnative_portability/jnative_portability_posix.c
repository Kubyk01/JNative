/* jnative_portability_posix.c — POSIX implementation of the
 * portability layer. Only compiled on Linux / macOS / BSD. */
#if !defined(_WIN32) && !defined(_WIN64)

#define _GNU_SOURCE
#include "jnative_portability.h"

#include <dlfcn.h>
#include <time.h>
#include <signal.h>
#include <execinfo.h>
#include <unistd.h>
#if defined(__linux__)
#  include <link.h>
#endif
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ucontext.h>

#if defined(__APPLE__)
#  include <mach-o/dyld.h>
#endif

/* ==================================================================
 *  Dynamic symbol resolution
 * ================================================================== */

void* jn_lib_sym_self(const char* name) {
    return dlsym(RTLD_DEFAULT, name);
}
jn_lib_t jn_lib_open_self(void) {
    return (jn_lib_t)dlopen(NULL, RTLD_LAZY);
}
void jn_lib_close(jn_lib_t h) {
    if (h) dlclose(h);
}

#if defined(__linux__)
static int jn_affinity_cpus(int online) {
    for (int cap = online > 1024 ? online : 1024; cap <= 1 << 20; cap *= 2) {
        cpu_set_t* set = CPU_ALLOC(cap);
        if (set == NULL) return online;
        size_t size = CPU_ALLOC_SIZE(cap);
        CPU_ZERO_S(size, set);
        int rc = sched_getaffinity(0, size, set);
        int n = rc == 0 ? CPU_COUNT_S(size, set) : 0;
        CPU_FREE(set);
        if (rc == 0) return n > 0 ? n : online;
    }
    return online;
}

static int jn_read_quota(const char* dir, int v2, long long* quota, long long* period) {
    char path[4400];
    char text[64];
    if (v2) {
        snprintf(path, sizeof(path), "%s/cpu.max", dir);
        FILE* f = fopen(path, "r");
        if (f == NULL) return 0;
        int n = fscanf(f, "%63s %lld", text, period);
        fclose(f);
        if (n != 2 || strcmp(text, "max") == 0) return 0;
        *quota = atoll(text);
    } else {
        snprintf(path, sizeof(path), "%s/cpu.cfs_quota_us", dir);
        FILE* f = fopen(path, "r");
        if (f == NULL) return 0;
        int n = fscanf(f, "%lld", quota);
        fclose(f);
        if (n != 1) return 0;
        snprintf(path, sizeof(path), "%s/cpu.cfs_period_us", dir);
        f = fopen(path, "r");
        if (f == NULL) return 0;
        n = fscanf(f, "%lld", period);
        fclose(f);
        if (n != 1) return 0;
    }
    return *quota > 0 && *period > 0;
}

/* Shows look() every directory of a control group that the process is in, from its own up to the root. */
static void jn_cgroup_dirs(const char* controller, void (*look)(const char* dir, int v2, void* to), void* to) {
    FILE* f = fopen("/proc/self/cgroup", "r");
    if (f == NULL) return;
    char line[4200];
    while (fgets(line, sizeof(line), f) != NULL) {
        char* controllers = strchr(line, ':');
        char* group = controllers == NULL ? NULL : strchr(controllers + 1, ':');
        if (group == NULL) continue;
        *group++ = '\0';
        controllers++;
        group[strcspn(group, "\n")] = '\0';
        int v2 = *controllers == '\0';
        int wanted = v2;
        for (char* save = NULL, *c = strtok_r(controllers, ",", &save); c != NULL; c = strtok_r(NULL, ",", &save))
            if (strcmp(c, controller) == 0) wanted = 1;
        if (!wanted) continue;
        char dir[4300], root[64];
        snprintf(root, sizeof(root), v2 ? "/sys/fs/cgroup" : "/sys/fs/cgroup/%s", controller);
        size_t base = strlen(root);
        snprintf(dir, sizeof(dir), "%s%s", root, group);
        for (;;) {
            look(dir, v2, to);
            char* slash = strrchr(dir, '/');
            if (strlen(dir) <= base || slash == NULL) break;
            *slash = '\0';
            if (strlen(dir) < base) break;
        }
    }
    fclose(f);
}

static void jn_look_cpus(const char* dir, int v2, void* to) {
    long long quota = 0, period = 0;
    if (!jn_read_quota(dir, v2, &quota, &period)) return;
    long long limit = (quota + period - 1) / period;
    if (limit < *(int*)to) *(int*)to = (int)limit;
}

static int jn_quota_cpus(int cpus) {
    jn_cgroup_dirs("cpu", jn_look_cpus, &cpus);
    return cpus > 0 ? cpus : 1;
}

static void jn_look_memory(const char* dir, int v2, void* to) {
    char path[4400];
    snprintf(path, sizeof(path), "%s/%s", dir, v2 ? "memory.max" : "memory.limit_in_bytes");
    FILE* f = fopen(path, "r");
    if (f == NULL) return;
    unsigned long long limit;
    // "max" is no number.
    if (fscanf(f, "%llu", &limit) == 1 && limit > 0 && limit < *(uint64_t*)to) *(uint64_t*)to = limit;
    fclose(f);
}
#endif

int jn_cpu_count(void) {
    static int64_t checked;
    static int cached;
    int64_t now = jn_clock_monotonic_ns();
    int n = __atomic_load_n(&cached, __ATOMIC_ACQUIRE);
    if (n > 0 && now - __atomic_load_n(&checked, __ATOMIC_RELAXED) < 1000000000) return n;
    long online = sysconf(_SC_NPROCESSORS_ONLN);
    n = online > 0 ? (int)online : 1;
#if defined(__linux__)
    n = jn_quota_cpus(jn_affinity_cpus(n));
#endif
    __atomic_store_n(&checked, now, __ATOMIC_RELAXED);
    __atomic_store_n(&cached, n, __ATOMIC_RELEASE);
    return n;
}

uint64_t jn_memory_size(void) {
    long pages = sysconf(_SC_PHYS_PAGES), page = sysconf(_SC_PAGESIZE);
    uint64_t size = pages > 0 && page > 0 ? (uint64_t)pages * (uint64_t)page : 0;
#if defined(__linux__)
    if (size != 0) jn_cgroup_dirs("memory", jn_look_memory, &size);
#endif
    return size;
}

/* ==================================================================
 *  Time
 * ================================================================== */

int64_t jn_clock_monotonic_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000000LL + (int64_t)ts.tv_nsec;
}
int64_t jn_clock_realtime_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    return (int64_t)ts.tv_sec * 1000000000LL + (int64_t)ts.tv_nsec;
}
int64_t jn_clock_resolution_ns(void) {
    struct timespec ts;
    if (clock_getres(CLOCK_MONOTONIC, &ts) != 0) return 1;
    return (int64_t)ts.tv_sec * 1000000000LL + (int64_t)ts.tv_nsec;
}
void jn_sleep_ms(uint64_t ms) {
    struct timespec req = { (time_t)(ms / 1000),
                            (long)((ms % 1000) * 1000000ULL) };
    while (nanosleep(&req, &req) == -1 && errno == EINTR) {}
}

/* ==================================================================
 *  Stack traces
 * ================================================================== */

int jn_dladdr(void* addr, jn_dl_info* info) {
    if (!info) return 0;
    memset(info, 0, sizeof(*info));

    Dl_info di;
    if (!dladdr(addr, &di)) return 0;

    /* Normalise the lifetime: dladdr's strings point into loader-owned
     * memory; the portability contract is that the caller owns them. */
    if (di.dli_fname) info->dli_fname = strdup(di.dli_fname);
    info->dli_fbase = di.dli_fbase;
    if (di.dli_sname) info->dli_sname = strdup(di.dli_sname);
    info->dli_saddr = di.dli_saddr;
    return 1;
}

void jn_dl_info_free(jn_dl_info* info) {
    if (!info) return;
    free((void*)info->dli_fname);
    free((void*)info->dli_sname);
    memset(info, 0, sizeof(*info));
}

#ifdef __arm__
int __jnative_is_generated(uintptr_t pc);

/* Code of the JIT has no unwind tables here, but like all generated code it keeps frame pointers. */
int jn_backtrace(void** buffer, int size) {
    uintptr_t* frame = __builtin_frame_address(0);
    int n = 0;
    while (n < size && __jnative_is_generated(frame[JN_FRAME_PC])) {
        buffer[n++] = (void*)frame[JN_FRAME_PC];
        uintptr_t* next = (uintptr_t*)frame[JN_FRAME_UP];
        if (next <= frame || (uintptr_t)next % sizeof(void*) != 0) break;
        frame = next;
    }
    return n;
}
#else
int jn_backtrace(void** buffer, int size) {
    return backtrace(buffer, size);
}
#endif

/* ==================================================================
 *  Segment ranges
 * ================================================================== */

#if defined(__linux__)
typedef struct {
    uintptr_t lo;
    uintptr_t hi;
    int       text;
} _seg_scan_t;

static int _scan_main_phdrs(struct dl_phdr_info* info, size_t sz, void* data) {
    (void)sz;
    _seg_scan_t* r = (_seg_scan_t*)data;
    /* main executable has empty name */
    if (info->dlpi_name != NULL && info->dlpi_name[0] != '\0') return 0;

    for (int i = 0; i < info->dlpi_phnum; i++) {
        const ElfW(Phdr)* ph = &info->dlpi_phdr[i];
        if (ph->p_type != PT_LOAD) continue;
        if (r->text) {
            if (!(ph->p_flags & PF_X)) continue;
        } else {
            if (!(ph->p_flags & PF_W)) continue;
        }
        uintptr_t lo = (uintptr_t)info->dlpi_addr + (uintptr_t)ph->p_vaddr;
        uintptr_t hi = lo + (uintptr_t)ph->p_memsz;
        if (r->lo == 0 || lo < r->lo) r->lo = lo;
        if (r->hi == 0 || hi > r->hi) r->hi = hi;
    }
    return 1;   /* stop after the main exe */
}
#endif

int jn_get_static_range(uintptr_t* low, uintptr_t* high) {
    if (!low || !high) return 0;

#if defined(__linux__)
    _seg_scan_t s = { 0, 0, 0 };
    dl_iterate_phdr(_scan_main_phdrs, &s);

    /* Belt-and-braces: data_start/_end cover any unusual linker layouts. */
    extern char __data_start[] __attribute__((weak));
    extern char _end[]        __attribute__((weak));
    if (__data_start != NULL && _end != NULL) {
        uintptr_t lo = (uintptr_t)__data_start;
        uintptr_t hi = (uintptr_t)_end;
        if (lo && hi > lo) {
            if (s.lo == 0 || lo < s.lo) s.lo = lo;
            if (s.hi == 0 || hi > s.hi) s.hi = hi;
        }
    }
    if (s.lo == 0 || s.hi == 0) return 0;
    *low = s.lo; *high = s.hi;
    return 1;

#elif defined(__APPLE__)
    /* Mach-O uses a different loader API; returning 0 means the caller
     * will not attempt static-range filtering, which only costs a
     * couple of free() calls on string literals. */
    return 0;
#else
    return 0;
#endif
}

int jn_get_text_range(uintptr_t* low, uintptr_t* high) {
    if (!low || !high) return 0;
#if defined(__linux__)
    _seg_scan_t s = { 0, 0, 1 };
    dl_iterate_phdr(_scan_main_phdrs, &s);
    if (s.lo == 0 || s.hi == 0) return 0;
    *low = s.lo; *high = s.hi;
    return 1;
#else
    return 0;
#endif
}

/* ==================================================================
 *  Fatal signal handler
 * ================================================================== */

static jn_fatal_handler_t _jn_fatal_cb;
static volatile sig_atomic_t _jn_in_handler = 0;

static void _jn_signal_trampoline(int sig, siginfo_t* si, void* uc) {
    if (_jn_in_handler) {
        _exit(128 + sig);
    }
    _jn_in_handler = 1;
    if (_jn_fatal_cb) {
        void* fault = si ? (void*)si->si_addr : NULL;
        _jn_fatal_cb(sig, fault, uc);
    }
    _exit(128 + sig);
}

int jn_install_fatal_handler(jn_fatal_handler_t handler) {
    _jn_fatal_cb = handler;
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_sigaction = _jn_signal_trampoline;
    sa.sa_flags = SA_SIGINFO | SA_NODEFER | SA_RESTART;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGSEGV, &sa, NULL);
    sigaction(SIGBUS,  &sa, NULL);
    sigaction(SIGFPE,  &sa, NULL);
    sigaction(SIGILL,  &sa, NULL);
    return 0;
}

void jn_get_context_regs(void* ucontext, uint64_t* rip, uint64_t* rsp, uint64_t* rbp) {
    *rip = 0; *rsp = 0; *rbp = 0;
    if (!ucontext) return;
    ucontext_t* uc = (ucontext_t*)ucontext;
#if defined(__APPLE__) && defined(__x86_64__)
    *rip = (uint64_t)uc->uc_mcontext->__ss.__rip;
    *rsp = (uint64_t)uc->uc_mcontext->__ss.__rsp;
    *rbp = (uint64_t)uc->uc_mcontext->__ss.__rbp;
#elif defined(__APPLE__) && defined(__aarch64__)
    *rip = (uint64_t)__darwin_arm_thread_state64_get_pc(uc->uc_mcontext->__ss);
    *rsp = (uint64_t)__darwin_arm_thread_state64_get_sp(uc->uc_mcontext->__ss);
    *rbp = (uint64_t)__darwin_arm_thread_state64_get_fp(uc->uc_mcontext->__ss);
#elif defined(__x86_64__)
    *rip = (uint64_t)uc->uc_mcontext.gregs[REG_RIP];
    *rsp = (uint64_t)uc->uc_mcontext.gregs[REG_RSP];
    *rbp = (uint64_t)uc->uc_mcontext.gregs[REG_RBP];
#elif defined(__i386__)
    *rip = (uint32_t)uc->uc_mcontext.gregs[REG_EIP];
    *rsp = (uint32_t)uc->uc_mcontext.gregs[REG_ESP];
    *rbp = (uint32_t)uc->uc_mcontext.gregs[REG_EBP];
#elif defined(__aarch64__)
    *rip = (uint64_t)uc->uc_mcontext.pc;
    *rsp = (uint64_t)uc->uc_mcontext.sp;
    *rbp = (uint64_t)uc->uc_mcontext.regs[29];
#elif defined(__arm__)
    *rip = (uint64_t)uc->uc_mcontext.arm_pc;
    *rsp = (uint64_t)uc->uc_mcontext.arm_sp;
    *rbp = (uint64_t)uc->uc_mcontext.arm_fp;
#elif defined(__riscv)
    *rip = (uint64_t)uc->uc_mcontext.__gregs[REG_PC];
    *rsp = (uint64_t)uc->uc_mcontext.__gregs[REG_SP];
    *rbp = (uint64_t)uc->uc_mcontext.__gregs[REG_S0];
#elif defined(__powerpc64__)
    *rip = (uint64_t)uc->uc_mcontext.gp_regs[32];
    *rsp = (uint64_t)uc->uc_mcontext.gp_regs[1];
    *rbp = (uint64_t)uc->uc_mcontext.gp_regs[31];
#elif defined(__s390x__)
    *rip = (uint64_t)uc->uc_mcontext.psw.addr;
    *rsp = (uint64_t)uc->uc_mcontext.gregs[15];
    *rbp = (uint64_t)uc->uc_mcontext.gregs[11];
#else
    (void)ucontext;
#endif
}

JNATIVE_NORETURN void jn_exit_process(int code) {
    _exit(code);
}

#endif /* POSIX */