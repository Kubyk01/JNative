#define _GNU_SOURCE
#include "jnative_platform.h"
#include <stdint.h>

#include "jnative_runtime.h"

#if defined(_WIN32)
#include <windows.h>
#else
#include <dirent.h>
#include <errno.h>
#include <pwd.h>
#include <signal.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

void __jnative_fn_java_lang_ProcessHandleImpl_initNative___V(void) {
}

int64_t __jnative_fn_java_lang_ProcessHandleImpl_getCurrentPid0___J(void) {
#if defined(_WIN32)
    return (int64_t)GetCurrentProcessId();
#else
    return (int64_t)getpid();
#endif
}

#if !defined(_WIN32)

typedef struct PhStat {
    int64_t ppid;
    int64_t start_ms;
    int64_t cpu_ns;
} PhStat;

#if defined(__linux__)
static int64_t ph_boot_ms(void)
{
    static int64_t cached = -1;
    int64_t boot = __atomic_load_n(&cached, __ATOMIC_RELAXED);
    if (boot >= 0) return boot;
    boot = 0;
    FILE* fp = fopen("/proc/stat", "r");
    if (fp != NULL) {
        char line[256];
        while (fgets(line, sizeof(line), fp) != NULL) {
            long long btime;
            if (sscanf(line, "btime %lld", &btime) == 1) {
                boot = (int64_t)btime * 1000;
                break;
            }
        }
        fclose(fp);
    }
    __atomic_store_n(&cached, boot, __ATOMIC_RELAXED);
    return boot;
}

static int ph_read_stat(int64_t pid, PhStat* out)
{
    char path[64];
    snprintf(path, sizeof(path), "/proc/%lld/stat", (long long)pid);
    FILE* fp = fopen(path, "r");
    if (fp == NULL) return -1;
    char buf[2048];
    size_t n = fread(buf, 1, sizeof(buf) - 1, fp);
    fclose(fp);
    buf[n] = '\0';
    char* p = strrchr(buf, ')');
    if (p == NULL) return -1;
    p++;

    unsigned long long utime = 0, stime = 0, start = 0;
    long long ppid = 0;
    char* save = NULL;
    int field = 3;
    for (char* tok = strtok_r(p, " ", &save); tok != NULL;
         tok = strtok_r(NULL, " ", &save), field++) {
        if (field == 4) ppid = strtoll(tok, NULL, 10);
        else if (field == 14) utime = strtoull(tok, NULL, 10);
        else if (field == 15) stime = strtoull(tok, NULL, 10);
        else if (field == 22) {
            start = strtoull(tok, NULL, 10);
            break;
        }
    }
    if (field != 22) return -1;

    long ticks = sysconf(_SC_CLK_TCK);
    if (ticks <= 0) ticks = 100;
    out->ppid = (int64_t)ppid;
    out->start_ms = ph_boot_ms() + (int64_t)(start * 1000ULL / (unsigned long long)ticks);
    out->cpu_ns = (int64_t)((utime + stime) * (1000000000ULL / (unsigned long long)ticks));
    return 0;
}
#else
static int ph_read_stat(int64_t pid, PhStat* out)
{
    (void)pid;
    (void)out;
    return -1;
}
#endif

int64_t __jnative_fn_java_lang_ProcessHandleImpl_isAlive0__J_J(int64_t pid) {
    if (pid <= 0) return -1;
    PhStat st;
    if (ph_read_stat(pid, &st) == 0) return st.start_ms;
    if (kill((pid_t)pid, 0) == 0 || errno == EPERM) return 0;
    return -1;
}

int32_t __jnative_fn_java_lang_ProcessHandleImpl_waitForProcessExit0__JZ_I(
        int64_t pid, int32_t reap_status) {
    pid_t p = (pid_t)pid;
    if (reap_status) {
        int status;
        while (waitpid(p, &status, 0) < 0) {
            if (errno == ECHILD) return 0;
            if (errno != EINTR) return -1;
        }
        if (WIFEXITED(status)) return WEXITSTATUS(status);
        if (WIFSIGNALED(status)) return 0x80 + WTERMSIG(status);
        return status;
    }
    siginfo_t info;
    for (;;) {
        memset(&info, 0, sizeof(info));
        if (waitid(P_PID, (id_t)p, &info, WEXITED | WNOWAIT) == 0) break;
        if (errno == ECHILD) return 0;
        if (errno != EINTR) return -1;
    }
    if (info.si_code == CLD_EXITED) return info.si_status;
    if (info.si_code == CLD_KILLED || info.si_code == CLD_DUMPED) return 0x80 + info.si_status;
    return info.si_status;
}

int64_t __jnative_fn_java_lang_ProcessHandleImpl_parent0__JJ_J(int64_t pid, int64_t start_time) {
    if (pid == (int64_t)getpid()) return (int64_t)getppid();
    PhStat st;
    if (ph_read_stat(pid, &st) != 0) return -1;
    if (start_time != 0 && st.start_ms != 0 && st.start_ms != start_time) return -1;
    return st.ppid;
}

int32_t __jnative_fn_java_lang_ProcessHandleImpl_getProcessPids0__J_J_J_J_I(
        int64_t pid, void* pids, void* ppids, void* stimes) {
    if (pids == NULL) __jnative_throw_null_pointer_exception();
    int32_t cap = jnative_array_length(pids);
    if ((ppids != NULL && jnative_array_length(ppids) != cap)
        || (stimes != NULL && jnative_array_length(stimes) != cap)) {
        __jnative_throw_exception(__jnative_construct_exception(
            "vtable_java_lang_IllegalArgumentException", "array sizes not equal"));
    }
    int64_t* out_pids = (int64_t*)jnative_array_data(pids);
    int64_t* out_ppids = ppids != NULL ? (int64_t*)jnative_array_data(ppids) : NULL;
    int64_t* out_stimes = stimes != NULL ? (int64_t*)jnative_array_data(stimes) : NULL;

    DIR* dir = opendir("/proc");
    if (dir == NULL) {
        __jnative_throw_exception(__jnative_construct_exception(
            "vtable_java_lang_RuntimeException", "Unable to open /proc"));
    }
    int32_t count = 0;
    struct dirent* entry;
    while ((entry = readdir(dir)) != NULL) {
        char* end = NULL;
        long long child = strtoll(entry->d_name, &end, 10);
        if (end == entry->d_name || *end != '\0' || child <= 0) continue;
        PhStat st;
        if (ph_read_stat(child, &st) != 0) continue;
        if (pid != 0 && st.ppid != pid) continue;
        if (count < cap) {
            out_pids[count] = child;
            if (out_ppids != NULL) out_ppids[count] = st.ppid;
            if (out_stimes != NULL) out_stimes[count] = st.start_ms;
        }
        count++;
    }
    closedir(dir);
    return count;
}

int32_t __jnative_fn_java_lang_ProcessHandleImpl_destroy0__JJZ_Z(
        int64_t pid, int64_t start_time, int32_t force) {
    if (pid <= 0) return 0;
    PhStat st;
    if (start_time != 0 && ph_read_stat(pid, &st) == 0
        && st.start_ms != 0 && st.start_ms != start_time) {
        return 0;
    }
    return kill((pid_t)pid, force ? SIGKILL : SIGTERM) == 0 ? 1 : 0;
}

void __jnative_fn_java_lang_ProcessHandleImpl_Info_initIDs___V(void) {
}

static void ph_set_ref(void* obj, int off, void* value)
{
    if (off <= 0 || value == NULL) return;
    __jnative_rc_inc(value);
    *(void**)((char*)obj + off) = value;
}

static void ph_set_long(void* obj, int off, int64_t value)
{
    if (off <= 0) return;
    *(int64_t*)((char*)obj + off) = value;
}

#if defined(__linux__)
static char* ph_read_file(const char* path, size_t* out_len)
{
    FILE* fp = fopen(path, "r");
    if (fp == NULL) return NULL;
    size_t cap = 4096, len = 0;
    char* buf = (char*)malloc(cap + 1);
    while (buf != NULL) {
        size_t n = fread(buf + len, 1, cap - len, fp);
        len += n;
        if (len < cap) break;
        char* grown = (char*)realloc(buf, cap * 2 + 1);
        if (grown == NULL) {
            free(buf);
            buf = NULL;
            break;
        }
        buf = grown;
        cap *= 2;
    }
    fclose(fp);
    if (buf == NULL) return NULL;
    buf[len] = '\0';
    *out_len = len;
    return buf;
}
#endif

void __jnative_fn_java_lang_ProcessHandleImpl_Info_info0__J_V(void* self, int64_t pid) {
    if (self == NULL) __jnative_throw_null_pointer_exception();
    ReflectionClass* cls = jnative_class_by_name("java/lang/ProcessHandleImpl$Info");
    int o_command = jnative_field_offset_in(cls, "command");
    int o_command_line = jnative_field_offset_in(cls, "commandLine");
    int o_arguments = jnative_field_offset_in(cls, "arguments");
    int o_start = jnative_field_offset_in(cls, "startTime");
    int o_total = jnative_field_offset_in(cls, "totalTime");
    int o_user = jnative_field_offset_in(cls, "user");

    PhStat st;
    if (ph_read_stat(pid, &st) == 0) {
        ph_set_long(self, o_start, st.start_ms);
        ph_set_long(self, o_total, st.cpu_ns);
    }

#if defined(__linux__)
    char path[64];
    snprintf(path, sizeof(path), "/proc/%lld", (long long)pid);
    struct stat sb;
    if (stat(path, &sb) == 0) {
        struct passwd pw;
        struct passwd* res = NULL;
        char pwbuf[1024];
        if (getpwuid_r(sb.st_uid, &pw, pwbuf, sizeof(pwbuf), &res) == 0 && res != NULL) {
            ph_set_ref(self, o_user, jnative_string(res->pw_name));
        }
    }

    char exe[4096];
    snprintf(path, sizeof(path), "/proc/%lld/exe", (long long)pid);
    ssize_t exe_len = readlink(path, exe, sizeof(exe) - 1);
    if (exe_len > 0) {
        exe[exe_len] = '\0';
        ph_set_ref(self, o_command, jnative_string(exe));
    }

    snprintf(path, sizeof(path), "/proc/%lld/cmdline", (long long)pid);
    size_t len = 0;
    char* cmdline = ph_read_file(path, &len);
    if (cmdline != NULL && len > 0) {
        int32_t nargs = 0;
        for (size_t i = 0; i < len; i++) {
            if (cmdline[i] == '\0') nargs++;
        }
        if (cmdline[len - 1] != '\0') nargs++;
        void** items = (void**)calloc((size_t)nargs, sizeof(void*));
        char* line = (char*)malloc(len + (exe_len > 0 ? (size_t)exe_len : 0) + 2);
        if (items != NULL && line != NULL) {
            char* p = cmdline;
            char* end = cmdline + len;
            int32_t i = 0;
            size_t line_len = 0;
            while (p < end && i < nargs) {
                size_t n = strnlen(p, (size_t)(end - p));
                const char* part = p;
                size_t part_len = n;
                if (i == 0 && exe_len > 0) {
                    part = exe;
                    part_len = (size_t)exe_len;
                }
                if (i > 0) {
                    items[i - 1] = __jnative_make_string_obj(p, (int32_t)n);
                    line[line_len++] = ' ';
                }
                memcpy(line + line_len, part, part_len);
                line_len += part_len;
                p += n + 1;
                i++;
            }
            ph_set_ref(self, o_arguments,
                       jnative_ref_array_of_class(items, i > 0 ? i - 1 : 0, "[Ljava/lang/String;"));
            ph_set_ref(self, o_command_line, __jnative_make_string_obj(line, (int32_t)line_len));
        }
        free(items);
        free(line);
    }
    free(cmdline);
#endif
}

#else

int64_t __jnative_fn_java_lang_ProcessHandleImpl_isAlive0__J_J(int64_t pid) {
    HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, (DWORD)pid);
    if (h == NULL) return -1;
    DWORD code = 0;
    BOOL ok = GetExitCodeProcess(h, &code);
    CloseHandle(h);
    return (ok && code == STILL_ACTIVE) ? 0 : -1;
}

#endif
