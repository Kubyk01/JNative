#ifndef JNATIVE_PLATFORM_H
#define JNATIVE_PLATFORM_H

#include <stdint.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <time.h>

void* __jnative_block_begin(void);
#if defined(__linux__)
int jn_turn_keeps(int fd);
#else
#define jn_turn_keeps(fd) 0
#endif
void  __jnative_block_end(void* token);
#define JN_BLOCKING(expr) __extension__ ({ void* jn_bt__ = __jnative_block_begin(); __typeof__(expr) jn_br__ = (expr); __jnative_block_end(jn_bt__); jn_br__; })

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef _CRT_SECURE_NO_WARNINGS
#define _CRT_SECURE_NO_WARNINGS
#endif
#ifndef WIN32_EXTRA_LEAN
#define WIN32_EXTRA_LEAN
#endif

#include <winsock2.h>
#include <windows.h>
#include <ws2tcpip.h>
#include <psapi.h>
#include <process.h>
#include <io.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <direct.h>
#include <signal.h>
#include <errno.h>
#include <basetsd.h>

#ifndef PATH_MAX
#define PATH_MAX MAX_PATH
#endif

#if !defined(__MINGW32__) && !defined(__MINGW64__)
typedef SSIZE_T ssize_t;
#endif

#if !defined(__MINGW32__) && !defined(__MINGW64__)
#  ifndef strdup
#    define strdup      _strdup
#  endif
#  define strcasecmp    _stricmp
#  define strncasecmp   _strnicmp
#  define close         _close
#  define read          _read
#  define write         _write
#  define lseek         _lseek
#  define open          _open
#  define unlink        _unlink
#  define getcwd        _getcwd
#  define access        _access
#  define dup           _dup
#  define dup2          _dup2
#  define fileno        _fileno
#endif

#ifndef F_OK
#define F_OK 0
#endif
#ifndef R_OK
#define R_OK 4
#endif
#ifndef W_OK
#define W_OK 2
#endif
#ifndef X_OK
#define X_OK 1
#endif

#ifndef STDIN_FILENO
#define STDIN_FILENO  0
#endif
#ifndef STDOUT_FILENO
#define STDOUT_FILENO 1
#endif
#ifndef STDERR_FILENO
#define STDERR_FILENO 2
#endif

#if defined(__GNUC__) || defined(__clang__)
#  define JN_NORETURN __attribute__((noreturn))
#  define JN_WEAK     __attribute__((weak))
#  define JN_UNUSED   __attribute__((unused))
#else
#  define JN_NORETURN __declspec(noreturn)
#  define JN_WEAK
#  define JN_UNUSED
#endif

typedef SOCKET jn_socket_t;
#define JN_INVALID_SOCKET INVALID_SOCKET

static inline int jn_close_socket(jn_socket_t socket) {
    return closesocket(socket);
}

typedef int jn_socklen_t;

static inline long jn_readlink(const char* path, char* buf, size_t len) {
    (void)path; (void)buf; (void)len;
    return -1;
}

static inline int jn_open_utf8(const char* path, int flags, int mode) {
    int n = MultiByteToWideChar(CP_UTF8, 0, path, -1, NULL, 0);
    if (n <= 0) { errno = ENOENT; return -1; }
    wchar_t* w = (wchar_t*)malloc((size_t)n * sizeof(wchar_t));
    if (w == NULL) { errno = ENOMEM; return -1; }
    MultiByteToWideChar(CP_UTF8, 0, path, -1, w, n);
    int fd = _wopen(w, flags, mode);
    int saved = errno;
    free(w);
    errno = saved;
    return fd;
}

static inline char* jn_getcwd_utf8(char* buf, size_t size) {
    wchar_t* w = _wgetcwd(NULL, 0);
    if (w == NULL) return NULL;
    int n = WideCharToMultiByte(CP_UTF8, 0, w, -1, buf, (int)size, NULL, NULL);
    free(w);
    return n > 0 ? buf : NULL;
}

int jn_cpu_count(void);
/* Memory of the machine, or of the container if that is less. 0 if unknown. */
uint64_t jn_memory_size(void);

#if defined(__MINGW32__) || defined(__MINGW64__)
#  include <pthread.h>
#  include <sched.h>

typedef pthread_t       jn_thread_t;
typedef pthread_mutex_t jn_mutex_t;
typedef pthread_cond_t  jn_cond_t;

#  define JN_MUTEX_INITIALIZER PTHREAD_MUTEX_INITIALIZER
#  define JN_COND_INITIALIZER  PTHREAD_COND_INITIALIZER
#  define JN_TLS               __thread __attribute__((tls_model("initial-exec")))

#  define jn_mutex_init(m, a)   pthread_mutex_init((m), (const pthread_mutexattr_t*)(a))
#  define jn_mutex_lock(m)      pthread_mutex_lock(m)
#  define jn_mutex_unlock(m)    pthread_mutex_unlock(m)
#  define jn_mutex_destroy(m)   pthread_mutex_destroy(m)

#  define jn_cond_init(c, a)    pthread_cond_init((c), (const pthread_condattr_t*)(a))
#  define jn_cond_wait(c, m)    JN_BLOCKING(pthread_cond_wait((c), (m)))
#  define jn_cond_timedwait(c, m, ts) JN_BLOCKING(pthread_cond_timedwait((c), (m), (ts)))
#  define jn_cond_signal(c)     pthread_cond_signal(c)
#  define jn_cond_broadcast(c)  pthread_cond_broadcast(c)

#  define jn_thread_create(t, a, f, x) pthread_create((t), (const pthread_attr_t*)(a), (f), (x))
#  define jn_thread_join(t, r)         pthread_join((t), (r))
#  define jn_yield()                   sched_yield()

static inline void jn_recmutex_init(jn_mutex_t* m) {
    pthread_mutexattr_t attr;
    pthread_mutexattr_init(&attr);
    pthread_mutexattr_settype(&attr, PTHREAD_MUTEX_RECURSIVE);
    pthread_mutex_init(m, &attr);
    pthread_mutexattr_destroy(&attr);
}
#else
typedef struct { CRITICAL_SECTION cs; INIT_ONCE once; } pthread_mutex_t;
#  define PTHREAD_MUTEX_INITIALIZER { {0}, INIT_ONCE_STATIC_INIT }
#  define PTHREAD_MUTEX_RECURSIVE   1

typedef struct { CONDITION_VARIABLE cv; } pthread_cond_t;
#  define PTHREAD_COND_INITIALIZER { CONDITION_VARIABLE_INIT }

typedef struct { HANDLE handle; DWORD id; } pthread_t;

typedef struct { size_t stack_size; } pthread_attr_t;
typedef int pthread_mutexattr_t;

typedef INIT_ONCE pthread_once_t;
#  define PTHREAD_ONCE_INIT INIT_ONCE_STATIC_INIT

int jn_pthread_mutex_init_impl(pthread_mutex_t* m);
int jn_pthread_mutex_lock_impl(pthread_mutex_t* m);
int jn_pthread_mutex_unlock_impl(pthread_mutex_t* m);
int jn_pthread_mutex_destroy_impl(pthread_mutex_t* m);

#  define pthread_mutex_init(m, a)     ((void)(a), jn_pthread_mutex_init_impl(m))
#  define pthread_mutex_lock(m)        jn_pthread_mutex_lock_impl(m)
#  define pthread_mutex_unlock(m)      jn_pthread_mutex_unlock_impl(m)
#  define pthread_mutex_destroy(m)     jn_pthread_mutex_destroy_impl(m)
#  define pthread_mutexattr_init(a)    ((void)(a), 0)
#  define pthread_mutexattr_settype(a,t) ((void)(a), (void)(t), 0)
#  define pthread_mutexattr_destroy(a) ((void)(a), 0)

int       jn_pthread_cond_init_win(pthread_cond_t* c, const void* attr);
int       jn_pthread_cond_timedwait_win(pthread_cond_t* c, pthread_mutex_t* m, const struct timespec* ts);
int       jn_pthread_create_win(pthread_t* t, const pthread_attr_t* attr, void* (*fn)(void*), void* arg);
int       jn_pthread_join_win(pthread_t t, void** retval);
pthread_t jn_pthread_self_win(void);
int       jn_pthread_equal_win(pthread_t a, pthread_t b);
int       jn_pthread_once_win(pthread_once_t* once, void (*init)(void));

static inline int pthread_attr_init(pthread_attr_t* a) { a->stack_size = 0; return 0; }
static inline int pthread_attr_destroy(pthread_attr_t* a) { (void)a; return 0; }
static inline int pthread_attr_setstacksize(pthread_attr_t* a, size_t sz) { a->stack_size = sz; return 0; }

#  define pthread_cond_init(c, a)         jn_pthread_cond_init_win((c), (a))
#  define pthread_cond_destroy(c)         ((void)(c), 0)
#  define pthread_cond_signal(c)          ((void)WakeConditionVariable(&(c)->cv), 0)
#  define pthread_cond_broadcast(c)       ((void)WakeAllConditionVariable(&(c)->cv), 0)
#  define pthread_cond_wait(c, m)         ((void)SleepConditionVariableCS(&(c)->cv, &(m)->cs, INFINITE), 0)
#  define pthread_cond_timedwait(c, m, ts) jn_pthread_cond_timedwait_win((c), (m), (ts))
#  define pthread_create(t, a, f, x)      jn_pthread_create_win((t), (a), (f), (x))
#  define pthread_join(t, r)              jn_pthread_join_win((t), (r))
#  define pthread_self()                  jn_pthread_self_win()
#  define pthread_equal(a, b)             jn_pthread_equal_win((a), (b))
#  define pthread_once(o, f)              jn_pthread_once_win((o), (f))

typedef pthread_t       jn_thread_t;
typedef pthread_mutex_t jn_mutex_t;
typedef pthread_cond_t  jn_cond_t;

#  define JN_MUTEX_INITIALIZER PTHREAD_MUTEX_INITIALIZER
#  define JN_COND_INITIALIZER  PTHREAD_COND_INITIALIZER
#  define JN_TLS               __declspec(thread)

#  define jn_mutex_init(m, a)   pthread_mutex_init((m), (a))
#  define jn_mutex_lock(m)      pthread_mutex_lock(m)
#  define jn_mutex_unlock(m)    pthread_mutex_unlock(m)
#  define jn_mutex_destroy(m)   pthread_mutex_destroy(m)
#  define jn_recmutex_init(m)   pthread_mutex_init((m), NULL)

#  define jn_cond_init(c, a)    pthread_cond_init((c), (a))
#  define jn_cond_wait(c, m)    JN_BLOCKING(pthread_cond_wait((c), (m)))
#  define jn_cond_timedwait(c, m, ts) JN_BLOCKING(pthread_cond_timedwait((c), (m), (ts)))
#  define jn_cond_signal(c)     pthread_cond_signal(c)
#  define jn_cond_broadcast(c)  pthread_cond_broadcast(c)

#  define jn_thread_create(t, a, f, x) pthread_create((t), (a), (f), (x))
#  define jn_thread_join(t, r)         pthread_join((t), (r))
#  define jn_yield()                   SwitchToThread()
#endif

#include "jnative_dlfcn_win32.h"

int jn_now_realtime_win(struct timespec* ts);
int jn_now_monotonic_win(struct timespec* ts);
int jn_sleep_ns_ns_win(const struct timespec* req, struct timespec* rem);

#define jn_now_realtime(ts)      jn_now_realtime_win(ts)
#define jn_now_monotonic(ts)     jn_now_monotonic_win(ts)
#define jn_sleep_ns_ns(req, rem) JN_BLOCKING(jn_sleep_ns_ns_win((req), (rem)))

extern void* jn_dlsym_default;
#define jn_dlsym_default(name) dlsym(jn_dlsym_default, name)

#else
#include <unistd.h>
#include <pthread.h>
#include <sched.h>
#include <dlfcn.h>
#include <sys/time.h>
#include <sys/types.h>
#include <sys/stat.h>
#include <sys/socket.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/uio.h>
#include <netinet/in.h>
#include <net/if.h>
#include <net/if_arp.h>
#include <arpa/inet.h>
#include <netdb.h>
#include <dirent.h>
#include <termios.h>
#include <signal.h>
#include <fcntl.h>

#define jn_open_utf8(path, flags, mode) open((path), (flags), (mode))
#define jn_getcwd_utf8(buf, size)       getcwd((buf), (size))

typedef int jn_socket_t;
#define JN_INVALID_SOCKET (-1)

static inline int jn_close_socket(jn_socket_t socket) {
    return close(socket);
}

typedef socklen_t jn_socklen_t;

typedef pthread_t       jn_thread_t;
typedef pthread_mutex_t jn_mutex_t;
typedef pthread_cond_t  jn_cond_t;

#define JN_MUTEX_INITIALIZER PTHREAD_MUTEX_INITIALIZER
#define JN_COND_INITIALIZER  PTHREAD_COND_INITIALIZER
#define JN_TLS               __thread __attribute__((tls_model("initial-exec")))

#if defined(__GNUC__) || defined(__clang__)
#  define JN_NORETURN __attribute__((noreturn))
#  define JN_WEAK     __attribute__((weak))
#  define JN_UNUSED   __attribute__((unused))
#else
#  define JN_NORETURN
#  define JN_WEAK
#  define JN_UNUSED
#endif

#ifndef RTLD_DEFAULT
#define RTLD_DEFAULT ((void*)0)
#endif

#define jn_mutex_init(m, a)   ((a) == NULL ? pthread_mutex_init((m), NULL) \
                                           : pthread_mutex_init((m), (const pthread_mutexattr_t*)(a)))
#define jn_mutex_lock(m)      pthread_mutex_lock(m)
#define jn_mutex_unlock(m)    pthread_mutex_unlock(m)
#define jn_mutex_destroy(m)   pthread_mutex_destroy(m)

#define jn_cond_init(c, a)    pthread_cond_init((c), (const pthread_condattr_t*)(a))
#define jn_cond_wait(c, m)    JN_BLOCKING(pthread_cond_wait((c), (m)))
#define jn_cond_timedwait(c, m, ts) JN_BLOCKING(pthread_cond_timedwait((c), (m), (ts)))
#define jn_cond_signal(c)     pthread_cond_signal(c)
#define jn_cond_broadcast(c)  pthread_cond_broadcast(c)

#define jn_thread_create(t, a, f, x) pthread_create((t), (const pthread_attr_t*)(a), (f), (x))
#define jn_thread_join(t, r)         pthread_join((t), (r))

static inline long jn_readlink(const char* path, char* buf, size_t len) {
    return (long)readlink(path, buf, len);
}

int jn_cpu_count(void);
/* Memory of the machine, or of the container if that is less. 0 if unknown. */
uint64_t jn_memory_size(void);

static inline void jn_recmutex_init(jn_mutex_t* m) {
    pthread_mutexattr_t attr;
    pthread_mutexattr_init(&attr);
    pthread_mutexattr_settype(&attr, PTHREAD_MUTEX_RECURSIVE);
    pthread_mutex_init(m, &attr);
    pthread_mutexattr_destroy(&attr);
}

static inline int jn_now_realtime(struct timespec* ts) {
    return clock_gettime(CLOCK_REALTIME, ts);
}
static inline int jn_now_monotonic(struct timespec* ts) {
    return clock_gettime(CLOCK_MONOTONIC, ts);
}
static inline int jn_sleep_ns_ns(const struct timespec* req, struct timespec* rem) {
    return JN_BLOCKING(nanosleep(req, rem));
}
static inline void jn_yield(void) { sched_yield(); }

extern void* jn_dlsym_default;
#define jn_dlsym_default(name) dlsym(jn_dlsym_default, name)

#endif

#ifdef _WIN32
static inline void* jn_vm_reserve(size_t size) {
    return VirtualAlloc(NULL, size, MEM_RESERVE, PAGE_NOACCESS);
}
static inline int jn_vm_commit(void* p, size_t size) {
    return VirtualAlloc(p, size, MEM_COMMIT, PAGE_READWRITE) != NULL;
}
static inline void* jn_vm_reserve_at(void* addr, size_t size) {
    return VirtualAlloc(addr, size, MEM_RESERVE, PAGE_NOACCESS);
}
static inline void jn_vm_discard(void* p, size_t size) {
    VirtualAlloc(p, size, MEM_RESET, PAGE_READWRITE);
}
#else
#include <sys/mman.h>
static inline void* jn_vm_reserve(size_t size) {
    void* p = mmap(NULL, size, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    return p == MAP_FAILED ? NULL : p;
}
static inline int jn_vm_commit(void* p, size_t size) {
    return mprotect(p, size, PROT_READ | PROT_WRITE) == 0;
}
#ifndef MAP_FIXED_NOREPLACE
#define MAP_FIXED_NOREPLACE 0x100000
#endif
static inline void* jn_vm_reserve_at(void* addr, size_t size) {
    void* p = mmap(addr, size, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED_NOREPLACE, -1, 0);
    if (p == MAP_FAILED) return NULL;
    if (p != addr) {
        munmap(p, size);
        return NULL;
    }
    return p;
}
static inline void jn_vm_discard(void* p, size_t size) {
    // The heap counts in pages of 4 KB; the kernel's may be larger, and only whole ones may go.
    static uintptr_t known;
    uintptr_t page = __atomic_load_n(&known, __ATOMIC_RELAXED);
    if (page == 0) __atomic_store_n(&known, page = (uintptr_t)sysconf(_SC_PAGESIZE), __ATOMIC_RELAXED);
    uintptr_t from = ((uintptr_t)p + page - 1) & ~(page - 1), to = ((uintptr_t)p + size) & ~(page - 1);
    if (from < to) madvise((void*)from, to - from, MADV_DONTNEED);
}
#endif

#if defined(_WIN32) && !defined(__MINGW32__) && !defined(__MINGW64__)
static inline jn_thread_t jn_thread_none(void) {
    jn_thread_t t;
    memset(&t, 0, sizeof(t));
    return t;
}
static inline int jn_thread_is_valid(jn_thread_t t) {
    return t.handle != NULL;
}
static inline int64_t jn_thread_id(jn_thread_t t) {
    return (int64_t)t.id;
}
#else
static inline jn_thread_t jn_thread_none(void) {
    return (jn_thread_t)0;
}
static inline int jn_thread_is_valid(jn_thread_t t) {
    return t != (jn_thread_t)0;
}
static inline int64_t jn_thread_id(jn_thread_t t) {
    return (int64_t)(uintptr_t)t;
}
#endif

#ifndef JN_DEFAULT_STACK_SIZE
#define JN_DEFAULT_STACK_SIZE (1024 * 1024)
#endif

/* The generated code calls setjmp itself. Not every C library has one that it can call like a function. */
#include <setjmp.h>
#if (defined(_WIN32) && !defined(__x86_64__)) || defined(__arm__)
#  define JN_OWN_SETJMP 1
int __jnative_setjmp(void* buf) __attribute__((returns_twice));
void __jnative_longjmp(void* buf, int value) __attribute__((noreturn));
#  undef setjmp
#  undef longjmp
#  define setjmp(buf) __jnative_setjmp(buf)
#  define longjmp(buf, value) __jnative_longjmp(buf, value)
#endif

#endif
