#define _GNU_SOURCE
#include "jnative_platform.h"
#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include <errno.h>

#if defined(_WIN32)
#  include <windows.h>
#elif defined(__linux__)
#  include <unistd.h>
#  include <fcntl.h>
#  include <mntent.h>
#  include <sys/sendfile.h>
#  include <sys/syscall.h>
#endif

#include "jnative_runtime.h"

#define LINUX_ENOTSUP 95

#if defined(_WIN32)

extern HANDLE jn_win_fd_to_handle(int fd);

int32_t __jnative_fn_sun_nio_fs_LinuxNativeDispatcher_posix_fadvise__IJJI_I(
        int32_t fd, int64_t offset, int64_t len, int32_t advice)
{
    (void)fd; (void)offset; (void)len; (void)advice;
    /* POSIX_FADV_* are pure read-ahead hints and have no Windows
     * analogue. Returning 0 (success) matches the contract "the caller
     * may proceed whether or not the hint was applied". */
    return 0;
}

int32_t __jnative_fn_sun_nio_fs_LinuxNativeDispatcher_directCopy0__IIJ_I(
        int32_t src_fd, int32_t dst_fd, int64_t address)
{
    HANDLE hs = jn_win_fd_to_handle(src_fd);
    HANDLE hd = jn_win_fd_to_handle(dst_fd);
    if (hs == INVALID_HANDLE_VALUE || hd == INVALID_HANDLE_VALUE)
        return -9; /* -EBADF */

    char   stackbuf[65536];
    char*  buf     = (address != 0) ? (char*)(intptr_t)address : stackbuf;
    size_t bufsize = sizeof(stackbuf);
    int64_t total  = 0;

    for (;;) {
        DWORD got = 0;
        if (!ReadFile(hs, buf, (DWORD)bufsize, &got, NULL)) {
            DWORD err = GetLastError();
            if (err == ERROR_HANDLE_EOF) break;
            return -5;
        }
        if (got == 0) break;
        DWORD written = 0;
        if (!WriteFile(hd, buf, got, &written, NULL)) return -5;
        total += written;
    }
    return (int32_t)total;
}

#elif defined(__linux__)

int32_t __jnative_fn_sun_nio_fs_LinuxNativeDispatcher_posix_fadvise__IJJI_I(
        int32_t fd, int64_t offset, int64_t len, int32_t advice)
{
    int r = posix_fadvise(fd, (off_t)offset, (off_t)len, advice);
    return r; /* posix_fadvise returns the errno value directly */
}

extern void jn_throw_unix_exception(int error);
extern void jn_set_mount_field(void* entry, const char* field, const char* text);

#define IOS_UNAVAILABLE      (-2)
#define IOS_UNSUPPORTED_CASE (-6)

/* Copies within the kernel. Returns 0 when all is copied; after another number the caller copies by itself. */
int32_t __jnative_fn_sun_nio_fs_LinuxNativeDispatcher_directCopy0__IIJ_I(
        int32_t dst, int32_t src, int64_t cancel_address)
{
    volatile int32_t* cancel = (volatile int32_t*)(intptr_t)cancel_address;
    /* Small steps when somebody can cancel, else the most that sendfile takes. */
    size_t step = cancel != NULL ? 1048576 : 0x7ffff000;
    int in_file_system = 1;
    for (;;) {
        ssize_t n;
#ifdef SYS_copy_file_range
        if (in_file_system) {
            n = syscall(SYS_copy_file_range, src, NULL, dst, NULL, step, 0);
            if (n < 0 && (errno == EINVAL || errno == ENOSYS || errno == EXDEV)) {
                in_file_system = 0;
                continue;
            }
        } else
#endif
        {
            n = sendfile(dst, src, NULL, step);
            if (n < 0 && errno == EAGAIN) return IOS_UNAVAILABLE;
            if (n < 0 && (errno == EINVAL || errno == ENOSYS)) return IOS_UNSUPPORTED_CASE;
        }
        if (n < 0 && errno != EINTR) jn_throw_unix_exception(errno);
        if (cancel != NULL && *cancel != 0) jn_throw_unix_exception(ECANCELED);
        if (n == 0) return 0;
    }
}

void __jnative_fn_sun_nio_fs_LinuxNativeDispatcher_init___V(void) {}

int64_t __jnative_fn_sun_nio_fs_LinuxNativeDispatcher_setmntent0__JJ_J(int64_t path, int64_t mode)
{
    FILE* table;
    do table = setmntent((const char*)(intptr_t)path, (const char*)(intptr_t)mode); while (table == NULL && errno == EINTR);
    if (table == NULL) jn_throw_unix_exception(errno);
    return (int64_t)(intptr_t)table;
}

int32_t __jnative_fn_sun_nio_fs_LinuxNativeDispatcher_getmntent0__JLsun_nio_fs_UnixMountEntry_JI_I(
        int64_t table, void* entry, int64_t buffer, int32_t size)
{
    struct mntent mount;
    if (getmntent_r((FILE*)(intptr_t)table, &mount, (char*)(intptr_t)buffer, size) == NULL) return -1;
    jn_set_mount_field(entry, "name", mount.mnt_fsname);
    jn_set_mount_field(entry, "dir", mount.mnt_dir);
    jn_set_mount_field(entry, "fstype", mount.mnt_type);
    jn_set_mount_field(entry, "opts", mount.mnt_opts);
    return 0;
}

void __jnative_fn_sun_nio_fs_LinuxNativeDispatcher_endmntent__J_V(int64_t table)
{
    endmntent((FILE*)(intptr_t)table);
}

#endif /* _WIN32 */
