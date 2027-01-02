#define _GNU_SOURCE
#include "jnative_platform.h"
#include <stdint.h>

#include "jnative_runtime.h"

#if !defined(_WIN32)
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#if defined(__linux__)
#include <sys/syscall.h>
#endif
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

extern char** environ;

static pthread_once_t pi_path_once = PTHREAD_ONCE_INIT;
static char** pi_path_dirs = NULL;
static int pi_path_count = 0;

static void pi_load_path(void)
{
    const char* path = getenv("PATH");
    if (path == NULL) path = "/bin:/usr/bin";
    int count = 1;
    for (const char* p = path; *p; p++) {
        if (*p == ':') count++;
    }
    char** dirs = (char**)calloc((size_t)count, sizeof(char*));
    if (dirs == NULL) return;
    int n = 0;
    const char* start = path;
    for (;;) {
        const char* end = strchr(start, ':');
        size_t len = end != NULL ? (size_t)(end - start) : strlen(start);
        char* dir = (char*)malloc(len == 0 ? 2 : len + 1);
        if (dir == NULL) break;
        if (len == 0) {
            strcpy(dir, ".");
        } else {
            memcpy(dir, start, len);
            dir[len] = '\0';
        }
        dirs[n++] = dir;
        if (end == NULL) break;
        start = end + 1;
    }
    pi_path_dirs = dirs;
    pi_path_count = n;
}

void __jnative_fn_java_lang_ProcessImpl_init___V(void)
{
    pthread_once(&pi_path_once, pi_load_path);
}

typedef struct PiChild {
    char** paths;
    int path_count;
    char** argv;
    char** shell_argv;
    char** envp;
    const char* dir;
    int src[3];
    int redirect_err;
    int fail_fd;
    long max_fd;
    sigset_t mask;
} PiChild;

static int pi_pipe(int fds[2])
{
#if defined(__linux__)
    return pipe2(fds, O_CLOEXEC);
#else
    if (pipe(fds) < 0) return -1;
    fcntl(fds[0], F_SETFD, FD_CLOEXEC);
    fcntl(fds[1], F_SETFD, FD_CLOEXEC);
    return 0;
#endif
}

static void pi_close(int fd)
{
    if (fd >= 0) close(fd);
}

static int pi_move_above_std(int fd)
{
    if (fd < 0) return -1;
    return fcntl(fd, F_DUPFD, 3);
}

static int pi_install(int moved, int target)
{
    if (moved < 0) {
        close(target);
        return 0;
    }
    return dup2(moved, target) < 0 ? -1 : 0;
}

JNATIVE_NORETURN static void pi_child_fail(int fail_fd)
{
    int err = errno;
    ssize_t ignored = write(fail_fd, &err, sizeof(err));
    (void)ignored;
    _exit(127);
}

JNATIVE_NORETURN static void pi_child(PiChild* c)
{
    int m0 = pi_move_above_std(c->src[0]);
    int m1 = pi_move_above_std(c->src[1]);
    int m2 = c->redirect_err ? -1 : pi_move_above_std(c->src[2]);
    int mf = fcntl(c->fail_fd, F_DUPFD, 3);
    if (mf < 0) _exit(127);

    if (pi_install(m0, 0) < 0 || pi_install(m1, 1) < 0) pi_child_fail(mf);
    if (c->redirect_err) {
        if (dup2(1, 2) < 0) pi_child_fail(mf);
    } else if (pi_install(m2, 2) < 0) {
        pi_child_fail(mf);
    }

    if (mf != 3) {
        if (dup2(mf, 3) < 0) pi_child_fail(mf);
        mf = 3;
    }
    fcntl(3, F_SETFD, FD_CLOEXEC);

#if defined(SYS_close_range)
    if (syscall(SYS_close_range, 4U, ~0U, 0U) != 0)
#endif
    {
        for (long fd = 4; fd < c->max_fd; fd++) close((int)fd);
    }

    sigprocmask(SIG_SETMASK, &c->mask, NULL);

    if (c->dir != NULL && chdir(c->dir) < 0) pi_child_fail(3);

    int last = ENOENT;
    int eacces = 0;
    for (int i = 0; i < c->path_count; i++) {
        execve(c->paths[i], c->argv, c->envp);
        if (errno == ENOEXEC) {
            c->shell_argv[1] = c->paths[i];
            execve("/bin/sh", c->shell_argv, c->envp);
        }
        int e = errno;
        if (e == EACCES) {
            eacces = 1;
        } else if (e != ENOENT && e != ENOTDIR) {
            errno = e;
            pi_child_fail(3);
        }
        last = e;
    }
    errno = eacces ? EACCES : last;
    pi_child_fail(3);
}

static char** pi_split_block(void* block, int32_t count, char* first)
{
    int32_t offset = first != NULL ? 1 : 0;
    char** out = (char**)calloc((size_t)count + (size_t)offset + 1, sizeof(char*));
    if (out == NULL) return NULL;
    if (first != NULL) out[0] = first;
    if (block == NULL || count <= 0) return out;
    char* p = (char*)jnative_array_data(block);
    char* end = p + jnative_array_length(block);
    for (int32_t i = 0; i < count && p < end; i++) {
        out[offset + i] = p;
        p += strnlen(p, (size_t)(end - p)) + 1;
    }
    return out;
}

static void pi_free_paths(char** paths, int count, int owned)
{
    if (paths == NULL) return;
    if (owned) {
        for (int i = 0; i < count; i++) free(paths[i]);
    }
    free(paths);
}

JNATIVE_NORETURN static void pi_throw_errno(int err)
{
    char msg[256];
    snprintf(msg, sizeof(msg), "error=%d, %s", err, strerror(err));
    __jnative_throw_exception(
        __jnative_construct_exception("vtable_java_io_IOException", msg));
}

int32_t __jnative_fn_java_lang_ProcessImpl_forkAndExec__I_B_B_BI_BI_B_IZ_I(
        void* self, int32_t mode, void* helperpath, void* prog, void* arg_block,
        int32_t argc, void* env_block, int32_t envc, void* dir, void* fds,
        int32_t redirect_error_stream)
{
    (void)self;
    (void)mode;
    (void)helperpath;
    if (prog == NULL || fds == NULL) __jnative_throw_null_pointer_exception();
    pthread_once(&pi_path_once, pi_load_path);
    __jnative_runtime_use_all();

    int32_t* f = (int32_t*)jnative_array_data(fds);
    char* prog_path = (char*)jnative_array_data(prog);

    PiChild c;
    memset(&c, 0, sizeof(c));
    c.redirect_err = redirect_error_stream != 0;
    c.dir = dir != NULL ? (const char*)jnative_array_data(dir) : NULL;
    c.max_fd = sysconf(_SC_OPEN_MAX);
    if (c.max_fd <= 0) c.max_fd = 1024;
    sigemptyset(&c.mask);

    int owned_paths = 0;
    if (strchr(prog_path, '/') != NULL) {
        c.paths = (char**)calloc(1, sizeof(char*));
        if (c.paths != NULL) {
            c.paths[0] = prog_path;
            c.path_count = 1;
        }
    } else {
        owned_paths = 1;
        c.paths = (char**)calloc((size_t)(pi_path_count > 0 ? pi_path_count : 1), sizeof(char*));
        size_t prog_len = strlen(prog_path);
        for (int i = 0; c.paths != NULL && i < pi_path_count; i++) {
            size_t dir_len = strlen(pi_path_dirs[i]);
            char* full = (char*)malloc(dir_len + prog_len + 2);
            if (full == NULL) break;
            memcpy(full, pi_path_dirs[i], dir_len);
            full[dir_len] = '/';
            memcpy(full + dir_len + 1, prog_path, prog_len + 1);
            c.paths[c.path_count++] = full;
        }
    }

    c.argv = pi_split_block(arg_block, argc, prog_path);
    c.shell_argv = (char**)calloc((size_t)argc + 3, sizeof(char*));
    char** env = env_block != NULL ? pi_split_block(env_block, envc, NULL) : NULL;
    c.envp = env != NULL ? env : environ;

    if (c.paths == NULL || c.argv == NULL || c.shell_argv == NULL
        || (env_block != NULL && env == NULL)) {
        pi_free_paths(c.paths, c.path_count, owned_paths);
        free(c.argv);
        free(c.shell_argv);
        free(env);
        __jnative_throw_out_of_memory_error_ctx("ProcessImpl.forkAndExec");
    }
    c.shell_argv[0] = "/bin/sh";
    for (int32_t i = 1; i <= argc && c.argv[i] != NULL; i++) c.shell_argv[i + 1] = c.argv[i];

    int in[2] = {-1, -1};
    int out[2] = {-1, -1};
    int err[2] = {-1, -1};
    int fail[2] = {-1, -1};
    int failure = 0;

    if (f[0] == -1 && pi_pipe(in) < 0) failure = errno;
    if (!failure && f[1] == -1 && pi_pipe(out) < 0) failure = errno;
    if (!failure && f[2] == -1 && !c.redirect_err && pi_pipe(err) < 0) failure = errno;
    if (!failure && pi_pipe(fail) < 0) failure = errno;

    pid_t pid = -1;
    if (!failure) {
        c.src[0] = in[0] >= 0 ? in[0] : f[0];
        c.src[1] = out[1] >= 0 ? out[1] : f[1];
        c.src[2] = err[1] >= 0 ? err[1] : f[2];
        c.fail_fd = fail[1];
#if defined(__linux__)
        pid = vfork();
#else
        pid = fork();
#endif
        if (pid == 0) pi_child(&c);
        if (pid < 0) failure = errno;
    }

    pi_close(in[0]);
    pi_close(out[1]);
    pi_close(err[1]);
    pi_close(fail[1]);

    if (!failure) {
        int child_errno = 0;
        ssize_t n;
        do {
            n = read(fail[0], &child_errno, sizeof(child_errno));
        } while (n < 0 && errno == EINTR);
        if (n == (ssize_t)sizeof(child_errno)) {
            failure = child_errno != 0 ? child_errno : ENOENT;
            int status;
            while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {
            }
        } else if (n < 0) {
            failure = errno;
        }
    }
    pi_close(fail[0]);

    pi_free_paths(c.paths, c.path_count, owned_paths);
    free(c.argv);
    free(c.shell_argv);
    free(env);

    if (failure) {
        pi_close(in[1]);
        pi_close(out[0]);
        pi_close(err[0]);
        pi_throw_errno(failure);
    }

    f[0] = in[1];
    f[1] = out[0];
    f[2] = err[0];
    return (int32_t)pid;
}

#endif
