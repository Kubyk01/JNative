#define _GNU_SOURCE
#include "jnative_platform.h"
#include "jnative_portability.h"
#include "jnative_runtime.h"
#include <errno.h>
#include <limits.h>
#include <wchar.h>
#if defined(__linux__)
#include <sys/mman.h>
#include <unistd.h>
#endif

static jn_once_t runtime_once = JN_ONCE_INIT;
static char* runtime_home;
static uint64_t runtime_files_written;

#define RUNTIME_DEFERRED "lib/modules"
static int runtime_deferred_pending;
static uint64_t runtime_deferred_index;
#if !defined(_WIN32)
static dev_t runtime_deferred_dev;
static ino_t runtime_deferred_ino;
static jn_mutex_t runtime_deferred_lock = JN_MUTEX_INITIALIZER;
#endif

#if defined(_WIN32)
static wchar_t* runtime_wide_path(const char* path) {
    int count = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path, -1, NULL, 0);
    if (count <= 0) { errno = EINVAL; return NULL; }
    wchar_t* result = malloc((size_t)count * sizeof(wchar_t));
    if (result == NULL) return NULL;
    if (MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path, -1, result, count) <= 0) {
        free(result);
        errno = EINVAL;
        return NULL;
    }
    return result;
}

static char* create_runtime_directory(void) {
    DWORD count = GetTempPathW(0, NULL);
    if (count == 0) { errno = EIO; return NULL; }
    const wchar_t prefix[] = L"jnative-runtime-";
    unsigned char random[16];
    size_t capacity = count + sizeof(prefix) / sizeof(wchar_t) + sizeof(random) * 2;
    wchar_t* path = malloc(capacity * sizeof(wchar_t));
    if (path == NULL) return NULL;
    DWORD length = GetTempPathW(count, path);
    if (length == 0 || length >= count) { free(path); errno = EIO; return NULL; }
    memcpy(path + length, prefix, sizeof(prefix));
    size_t start = length + sizeof(prefix) / sizeof(wchar_t) - 1;
    HMODULE library = LoadLibraryW(L"advapi32.dll");
    typedef BOOLEAN (WINAPI *RandomFunction)(void*, ULONG);
    RandomFunction generate = library == NULL ? NULL
        : (RandomFunction)(void*)GetProcAddress(library, "SystemFunction036");
    int created = 0;
    while (generate != NULL && generate(random, sizeof(random))) {
        const wchar_t digits[] = L"0123456789abcdef";
        for (size_t i = 0; i < sizeof(random); i++) {
            path[start + i * 2] = digits[random[i] >> 4];
            path[start + i * 2 + 1] = digits[random[i] & 15];
        }
        path[start + sizeof(random) * 2] = L'\0';
        if (CreateDirectoryW(path, NULL)) { created = 1; break; }
        if (GetLastError() != ERROR_ALREADY_EXISTS) break;
    }
    if (library != NULL) FreeLibrary(library);
    if (!created) { free(path); errno = EIO; return NULL; }
    int bytes = WideCharToMultiByte(CP_UTF8, 0, path, -1, NULL, 0, NULL, NULL);
    char* result = bytes > 0 ? malloc((size_t)bytes) : NULL;
    if (result != NULL && WideCharToMultiByte(CP_UTF8, 0, path, -1, result, bytes, NULL, NULL) == 0) {
        free(result);
        result = NULL;
    }
    if (result == NULL) RemoveDirectoryW(path);
    free(path);
    return result;
}

static int runtime_mkdir(const char* path) {
    wchar_t* wide = runtime_wide_path(path);
    if (wide == NULL) return -1;
    int result = CreateDirectoryW(wide, NULL) ? 0 : -1;
    if (result != 0 && GetLastError() == ERROR_ALREADY_EXISTS) {
        DWORD attributes = GetFileAttributesW(wide);
        if (attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_DIRECTORY)
                && !(attributes & FILE_ATTRIBUTE_REPARSE_POINT)) result = 0;
    }
    free(wide);
    if (result != 0) errno = EIO;
    return result;
}

static void runtime_remove(const char* path, int directory) {
    wchar_t* wide = runtime_wide_path(path);
    if (wide == NULL) return;
    if (directory) RemoveDirectoryW(wide);
    else DeleteFileW(wide);
    free(wide);
}
#else
#include <dirent.h>
#include <ftw.h>
#include <sys/file.h>
#include <time.h>

static int runtime_lock_fd = -1;

static int remove_tree_entry(const char* path, const struct stat* sb, int type, struct FTW* ftw) {
    (void)sb; (void)ftw;
    if (type == FTW_DP) rmdir(path);
    else unlink(path);
    return 0;
}

static void reap_stale_runtime_directories(const char* base) {
    DIR* dir = opendir(base);
    if (dir == NULL) return;
    const char prefix[] = "jnative-runtime-";
    struct dirent* entry;
    while ((entry = readdir(dir)) != NULL) {
        if (strncmp(entry->d_name, prefix, sizeof(prefix) - 1) != 0) continue;
        size_t size = strlen(base) + strlen(entry->d_name) + sizeof("/" "/.lock");
        char* path = malloc(size);
        if (path == NULL) break;
        snprintf(path, size, "%s/%s/.lock", base, entry->d_name);
        int fd = open(path, O_RDONLY | O_CLOEXEC);
        int stale = fd >= 0 ? flock(fd, LOCK_EX | LOCK_NB) == 0 : errno == ENOENT;
        path[strlen(base) + 1 + strlen(entry->d_name)] = '\0';
        struct stat attributes;
        if (stale && lstat(path, &attributes) == 0 && S_ISDIR(attributes.st_mode)
                && attributes.st_uid == getuid() && time(NULL) - attributes.st_mtime > 60) {
            nftw(path, remove_tree_entry, 16, FTW_DEPTH | FTW_PHYS);
        }
        if (fd >= 0) close(fd);
        free(path);
    }
    closedir(dir);
}

static char* create_runtime_directory(void) {
    const char* temporary = getenv("TMPDIR");
    if (temporary == NULL || temporary[0] == '\0') temporary = P_tmpdir;
    char* base = realpath(temporary, NULL);
    if (base == NULL) return NULL;
    reap_stale_runtime_directories(base);
    const char suffix[] = "/jnative-runtime-XXXXXX";
    size_t size = strlen(base) + sizeof(suffix);
    char* path = malloc(size);
    if (path != NULL) snprintf(path, size, "%s%s", base, suffix);
    free(base);
    if (path == NULL) return NULL;
    if (mkdtemp(path) == NULL) { free(path); return NULL; }
    size_t lock_size = strlen(path) + sizeof("/.lock");
    char* lock = malloc(lock_size);
    if (lock != NULL) {
        snprintf(lock, lock_size, "%s/.lock", path);
        runtime_lock_fd = open(lock, O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
        if (runtime_lock_fd >= 0) flock(runtime_lock_fd, LOCK_EX);
        free(lock);
    }
    return path;
}

static void remove_runtime_lock(void) {
    if (runtime_lock_fd < 0) return;
    size_t size = strlen(runtime_home) + sizeof("/.lock");
    char* lock = malloc(size);
    if (lock != NULL) {
        snprintf(lock, size, "%s/.lock", runtime_home);
        unlink(lock);
        free(lock);
    }
    close(runtime_lock_fd);
    runtime_lock_fd = -1;
}

static int runtime_mkdir(const char* path) {
    if (mkdir(path, 0700) == 0) return 0;
    if (errno != EEXIST) return -1;
    struct stat attributes;
    return lstat(path, &attributes) == 0 && S_ISDIR(attributes.st_mode) ? 0 : -1;
}

static void runtime_remove(const char* path, int directory) {
    if (directory) rmdir(path);
    else unlink(path);
}
#endif

static int valid_runtime_path(const char* path) {
    if (path == NULL || path[0] == '\0') return 0;
    const char* component = path;
    for (const char* p = path; ; p++) {
        if (*p == '\\' || *p == ':') return 0;
        if (*p != '/' && *p != '\0') continue;
        size_t length = (size_t)(p - component);
        if (length == 0 || (length == 1 && component[0] == '.')
                || (length == 2 && component[0] == '.' && component[1] == '.')) return 0;
        if (*p == '\0') return 1;
        component = p + 1;
    }
}

static char* runtime_file_path(const char* name) {
    size_t base = strlen(runtime_home);
    size_t length = strlen(name);
    if (length > SIZE_MAX - base - 2) { errno = ENAMETOOLONG; return NULL; }
    char* path = malloc(base + length + 2);
    if (path != NULL) {
        memcpy(path, runtime_home, base);
        path[base] = '/';
        memcpy(path + base + 1, name, length + 1);
    }
    return path;
}

static void cleanup_runtime_directory(void) {
    if (runtime_home == NULL) return;
    size_t base = strlen(runtime_home);
    for (uint64_t i = runtime_files_written; i > 0; i--) {
        const char* name = jnative_runtime_files[i - 1].path;
        if (!valid_runtime_path(name)) continue;
        char* path = runtime_file_path(name);
        if (path == NULL) continue;
        runtime_remove(path, 0);
        char* slash;
        while ((slash = strrchr(path, '/')) != NULL && (size_t)(slash - path) > base) {
            *slash = '\0';
            runtime_remove(path, 1);
        }
        free(path);
    }
#if !defined(_WIN32)
    remove_runtime_lock();
#endif
    runtime_remove(runtime_home, 1);
    free(runtime_home);
    runtime_home = NULL;
}

static JN_NORETURN void runtime_failure(const char* path) {
    int error = errno;
    fprintf(stderr, "jnative: cannot materialize embedded runtime %s: %s\n", path, strerror(error));
    cleanup_runtime_directory();
    exit(EXIT_FAILURE);
}

static int write_runtime_data(int fd, const unsigned char* data, uint64_t remaining) {
    while (remaining > 0) {
        unsigned int chunk = remaining > INT_MAX ? INT_MAX : (unsigned int)remaining;
        ssize_t written = write(fd, data, chunk);
        if (written < 0 && errno == EINTR) continue;
        if (written <= 0) {
            if (written == 0) errno = EIO;
            return -1;
        }
        data += written;
        remaining -= (uint64_t)written;
    }
    return 0;
}

#if !defined(_WIN32)
static int defer_runtime_file(int fd, uint64_t index, uint64_t size) {
    struct stat info;
    if (ftruncate(fd, (off_t)size) != 0 || fstat(fd, &info) != 0) return -1;
    runtime_deferred_dev = info.st_dev;
    runtime_deferred_ino = info.st_ino;
    runtime_deferred_index = index;
    __atomic_store_n(&runtime_deferred_pending, 1, __ATOMIC_RELEASE);
    return 0;
}

static void materialize_deferred(void) {
    jn_mutex_lock(&runtime_deferred_lock);
    if (__atomic_load_n(&runtime_deferred_pending, __ATOMIC_ACQUIRE)) {
        const JNativeRuntimeFile* file = &jnative_runtime_files[runtime_deferred_index];
        char* path = runtime_file_path(file->path);
        if (path == NULL) runtime_failure(file->path);
        int fd = jn_open_utf8(path, O_WRONLY, 0600);
        if (fd < 0 || write_runtime_data(fd, jnative_runtime_data + (size_t)file->offset, file->size) != 0) {
            int error = errno;
            if (fd >= 0) close(fd);
            errno = error;
            runtime_failure(path);
        }
        if (close(fd) != 0) runtime_failure(path);
        free(path);
        __atomic_store_n(&runtime_deferred_pending, 0, __ATOMIC_RELEASE);
    }
    jn_mutex_unlock(&runtime_deferred_lock);
}
#endif

void __jnative_runtime_materialize_at(int dir_fd, const char* path) {
#if defined(_WIN32)
    (void)dir_fd;
    (void)path;
#else
    if (path == NULL || !__atomic_load_n(&runtime_deferred_pending, __ATOMIC_ACQUIRE)) return;
    struct stat info;
    if (fstatat(dir_fd, path, &info, 0) != 0) return;
    if (info.st_dev == runtime_deferred_dev && info.st_ino == runtime_deferred_ino) materialize_deferred();
#endif
}

void __jnative_runtime_materialize(const char* path) {
#if defined(_WIN32)
    (void)path;
#else
    __jnative_runtime_materialize_at(AT_FDCWD, path);
#endif
}

static void initialize_runtime_directory(void) {
    runtime_home = create_runtime_directory();
    if (runtime_home == NULL) runtime_failure("directory");
    if (atexit(cleanup_runtime_directory) != 0) { errno = ENOMEM; runtime_failure(runtime_home); }
    if (jnative_runtime_data_size > SIZE_MAX) { errno = EFBIG; runtime_failure(runtime_home); }
    for (uint64_t i = 0; i < jnative_runtime_files_count; i++) {
        const JNativeRuntimeFile* file = &jnative_runtime_files[i];
        if (!valid_runtime_path(file->path) || file->offset > jnative_runtime_data_size
                || file->size > jnative_runtime_data_size - file->offset) {
            errno = EINVAL;
            runtime_failure("file table");
        }
        runtime_files_written = i + 1;
        char* path = runtime_file_path(file->path);
        if (path == NULL) runtime_failure(file->path);
        for (char* p = path + strlen(runtime_home) + 1; *p != '\0'; p++) {
            if (*p != '/') continue;
            *p = '\0';
            if (runtime_mkdir(path) != 0) runtime_failure(path);
            *p = '/';
        }
        int flags = O_WRONLY | O_CREAT | O_EXCL;
#if defined(_WIN32)
        flags |= O_BINARY;
#endif
        int fd = jn_open_utf8(path, flags, 0600);
        if (fd < 0) runtime_failure(path);
        int failed;
#if !defined(_WIN32)
        if (strcmp(file->path, RUNTIME_DEFERRED) == 0) failed = defer_runtime_file(fd, i, file->size);
        else
#endif
        failed = write_runtime_data(fd, jnative_runtime_data + (size_t)file->offset, file->size);
        if (failed != 0) {
            int error = errno;
            close(fd);
            errno = error;
            runtime_failure(path);
        }
        if (close(fd) != 0) runtime_failure(path);
        free(path);
    }
#if defined(__linux__)
    // Drop only whole pages of the read-only, file-backed payload. Later
    // resource lookups can still fault them in from the executable.
    long page = sysconf(_SC_PAGESIZE);
    if (page > 0) {
        uintptr_t base = (uintptr_t)jnative_runtime_data;
        size_t skip = ((size_t)page - base % page) % page;
        if (jnative_runtime_data_size > skip) {
            size_t bytes = (size_t)jnative_runtime_data_size - skip;
            bytes -= bytes % page;
            if (bytes) (void)madvise((void*)(base + skip), bytes, MADV_DONTNEED);
        }
    }
#endif
}

const char* __jnative_runtime_java_home(void) {
    if (jn_once(&runtime_once, initialize_runtime_directory) != 0 || runtime_home == NULL) {
        errno = EIO;
        runtime_failure("directory initialization");
    }
    return runtime_home;
}

char* __jnative_runtime_path(const char* name) {
    __jnative_runtime_java_home();
    if (!valid_runtime_path(name)) { errno = EINVAL; runtime_failure("file path"); }
    char* path = runtime_file_path(name);
    if (path == NULL) runtime_failure(name);
    return path;
}

char* __jnative_runtime_class_path(void) {
    const char* home = __jnative_runtime_java_home();
    size_t base = strlen(home);
    size_t capacity = 1;
    for (size_t i = 0; jnative_runtime_classpath[i] != NULL; i++) {
        const char* name = jnative_runtime_classpath[i];
        if (!valid_runtime_path(name)) { errno = EINVAL; runtime_failure("classpath"); }
        size_t length = strlen(name);
        if (base > SIZE_MAX - length - 2 || capacity > SIZE_MAX - base - length - 2) {
            errno = ENAMETOOLONG;
            runtime_failure("classpath");
        }
        capacity += base + length + 2;
    }
    char* result = malloc(capacity);
    if (result == NULL) runtime_failure("classpath");
    char* next = result;
    for (size_t i = 0; jnative_runtime_classpath[i] != NULL; i++) {
        if (i > 0) {
#if defined(_WIN32)
            *next++ = ';';
#else
            *next++ = ':';
#endif
        }
        memcpy(next, home, base);
        next += base;
        *next++ = '/';
        size_t length = strlen(jnative_runtime_classpath[i]);
        memcpy(next, jnative_runtime_classpath[i], length);
        next += length;
    }
    *next = '\0';
    return result;
}

const unsigned char* __jnative_runtime_file_data(const char* path, uint64_t* size) {
    if (path == NULL || size == NULL) return NULL;
    const char* home = __jnative_runtime_java_home();
    size_t prefix = strlen(home);
    if (strncmp(path, home, prefix) != 0) return NULL;
    if (path[prefix] != '/' && path[prefix] != '\\') return NULL;
    const char* relative = path + prefix + 1;
    for (uint64_t i = 0; i < jnative_runtime_files_count; i++) {
        const JNativeRuntimeFile* file = &jnative_runtime_files[i];
        const char* a = relative;
        const char* b = file->path;
        while (*a != '\0' && *b != '\0' && (*a == *b || (*a == '\\' && *b == '/'))) { a++; b++; }
        if (*a == '\0' && *b == '\0') {
            *size = file->size;
            return jnative_runtime_data + (size_t)file->offset;
        }
    }
    return NULL;
}
