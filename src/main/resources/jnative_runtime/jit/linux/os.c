/* What the JIT and hot reload need from Linux. */

#include <dirent.h>
#include <fcntl.h>
#include <linux/membarrier.h>
#include <sched.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <time.h>

/* Inside the image, so that calls and compressed references reach it like any other static data. */
#if defined(__x86_64__) || defined(__i386__)
#define JN_PAGE ((uintptr_t)4096)
static char jn_code_arena[JN_CODE_ARENA_SIZE] __attribute__((aligned(4096)));
#else
/* The system decides. Nothing else may be on the pages at both ends of the arena. */
#define JN_PAGE ((uintptr_t)getpagesize())
static char jn_code_arena[JN_CODE_ARENA_SIZE] __attribute__((aligned(65536)));
#endif

static int jn_arena_open(void) { return 1; }
static int jn_arena_commit(void* at, size_t size) { (void)at; (void)size; return 1; }

static int jn_code_protect(void* at, size_t size, int prot) {
    uintptr_t page = JN_PAGE, from = (uintptr_t)at & ~(page - 1), to = ((uintptr_t)at + size + page - 1) & ~(page - 1);
    if (mprotect((void*)from, to - from, prot) != 0) return 0;
    if (prot == (PROT_READ | PROT_EXEC)) __builtin___clear_cache((char*)at, (char*)at + size);
    return 1;
}

static int jn_code_barrier;

static void jn_code_sync_start(void) {
    jn_code_barrier = syscall(SYS_membarrier, MEMBARRIER_CMD_REGISTER_PRIVATE_EXPEDITED_SYNC_CORE, 0, 0) == 0;
}

/* No thread goes on with instructions that it read before. */
static void jn_code_sync(void) {
    if (jn_code_barrier) syscall(SYS_membarrier, MEMBARRIER_CMD_PRIVATE_EXPEDITED_SYNC_CORE, 0, 0);
}

/* Pages of a file that was only read: they can be read again. */
static void jn_pages_drop(const void* at, size_t size) { madvise((void*)at, size, MADV_DONTNEED); }

static void jn_pages_huge(void* at, size_t size) { madvise(at, size, MADV_HUGEPAGE); }

/* Which pages have ever been touched. -1: not known. */
static int jn_pages_open(void) {
    int pagemap = open("/proc/self/pagemap", O_RDONLY | O_CLOEXEC);
    if (pagemap >= 0 && !jn_pagemap_usable(pagemap)) {
        close(pagemap);
        pagemap = -1;
    }
    return pagemap;
}

static int jn_pages_present(int pagemap, uint64_t first, size_t count, uint8_t* present) {
    uint64_t* pages = malloc(count * 8 + 1);
    int ok = pages != NULL && pread(pagemap, pages, count * 8, (off_t)(first * 8)) == (ssize_t)(count * 8);
    for (size_t i = 0; ok && i < count; i++) present[i] = pages[i] >> 63 & 1;
    free(pages);
    return ok;
}

static void jn_pages_close(int pagemap) { close(pagemap); }

/* The program's signals are for the program's threads. */
static int jn_service_thread(void* (*body)(void*)) {
    sigset_t all, before;
    pthread_t thread;
    pthread_attr_t attributes;
    pthread_attr_init(&attributes);
    pthread_attr_setstacksize(&attributes, 16u << 20);
    pthread_attr_setdetachstate(&attributes, PTHREAD_CREATE_DETACHED);
    sigfillset(&all);
    pthread_sigmask(SIG_SETMASK, &all, &before);
    int ok = pthread_create(&thread, &attributes, body, NULL) == 0;
    pthread_sigmask(SIG_SETMASK, &before, NULL);
    pthread_attr_destroy(&attributes);
    return ok;
}

static pid_t jn_own_tid(void) { return (pid_t)syscall(SYS_gettid); }
static void jn_thread_name(const char* name) { prctl(PR_SET_NAME, name); }
static void jn_thread_nice(int nice) { setpriority(PRIO_PROCESS, (id_t)syscall(SYS_gettid), nice); }

/* Where a thread-local variable lies, seen from the thread pointer. */
static int64_t jn_thread_offset(const void* at) { return (const char*)at - (const char*)__builtin_thread_pointer(); }

/* The end of the stack of a new thread: glibc keeps its control block there. */
static uintptr_t jn_thread_top(void) { return (uintptr_t)__builtin_thread_pointer(); }

static uint64_t jn_clock(clockid_t clock) {
    struct timespec t;
    clock_gettime(clock, &t);
    return (uint64_t)t.tv_sec * 1000000000u + (uint64_t)t.tv_nsec;
}
static uint64_t jn_jit_now(void) { return jn_clock(CLOCK_MONOTONIC); }
static uint64_t jn_process_work(void) { return jn_clock(CLOCK_PROCESS_CPUTIME_ID); }

static void jn_jit_sleep(uint64_t ns) {
    struct timespec t = {(time_t)(ns / 1000000000u), (long)(ns % 1000000000u)};
    while (nanosleep(&t, &t) != 0 && errno == EINTR) {}
}

static int jn_processors(void) {
    cpu_set_t mine;
    return sched_getaffinity(0, sizeof(mine), &mine) == 0 ? CPU_COUNT(&mine) : (int)sysconf(_SC_NPROCESSORS_ONLN);
}

/* ---------------------------------------------------------------- files that hold code */

typedef struct { int64_t seconds, rest; } JnFileTime;

/* The content of a file, or NULL. It becomes code of the process, so nobody else may be able to write it:
 * then *size is 1. changed: only if the file is not the one of that time, which it updates. */
static char* jn_private_file(const char* path, size_t limit, size_t* size, JnFileTime* changed) {
    struct stat st;
    int fd = open(path, O_RDONLY | O_CLOEXEC | (changed == NULL ? O_NOFOLLOW : 0));
    *size = 0;
    if (fd < 0) return NULL;
    char* data = NULL;
    if (fstat(fd, &st) == 0 && S_ISREG(st.st_mode) && st.st_size > 0 && (uint64_t)st.st_size <= limit
        && (changed == NULL || changed->seconds != st.st_mtim.tv_sec || changed->rest != st.st_mtim.tv_nsec)) {
        if (changed != NULL) *changed = (JnFileTime){st.st_mtim.tv_sec, st.st_mtim.tv_nsec};
        if ((st.st_uid != geteuid() && st.st_uid != 0) || (st.st_mode & (S_IWGRP | S_IWOTH)) != 0) {
            *size = 1;
        } else {
            size_t want = (size_t)st.st_size, got = 0;
            data = malloc(want);
            while (data != NULL && got < want) {
                ssize_t n = read(fd, data + got, want - got);
                if (n < 0 && errno == EINTR) continue;
                if (n <= 0) {
                    free(data);
                    data = NULL;
                    break;
                }
                got += (size_t)n;
            }
            if (data != NULL) *size = want;
        }
    }
    close(fd);
    return data;
}

static void jn_directory_make(const char* path) { mkdir(path, 0700); }

static void jn_directory_each(const char* path, void (*found)(const char* file)) {
    DIR* dir = opendir(path);
    if (dir == NULL) return;
    struct dirent* e;
    while ((e = readdir(dir)) != NULL) {
        char file[2048];
        if (snprintf(file, sizeof(file), "%s/%s", path, e->d_name) < (int)sizeof(file)) found(file);
    }
    closedir(dir);
}

/* All parts, or no file at all. */
static int jn_file_write(const char* path, const char* const* parts, const size_t* sizes, int count) {
    char temporary[2048];
    snprintf(temporary, sizeof(temporary), "%s.%d", path, (int)getpid());
    int fd = open(temporary, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC | O_NOFOLLOW, 0600), ok = fd >= 0;
    for (int i = 0; ok && i < count; i++) ok = write(fd, parts[i], sizes[i]) == (ssize_t)sizes[i];
    if (fd >= 0) close(fd);
    if (ok && rename(temporary, path) == 0) return 1;
    int saved = errno;
    if (fd >= 0) unlink(temporary);
    errno = saved;
    return 0;
}
