/* sun.nio.fs.BsdNativeDispatcher: file system calls that only macOS has. */
#include "jnative_platform.h"
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "jnative_runtime.h"

#if defined(__APPLE__)
#include <errno.h>
#include <sys/param.h>
#include <sys/mount.h>
#include <sys/attr.h>
#include <sys/clonefile.h>
#include <time.h>
#include <unistd.h>

extern void jn_throw_unix_exception(int error);

typedef struct {
    struct statfs* mounts;
    int next;
    int count;
} Mounts;

void __jnative_fn_sun_nio_fs_BsdNativeDispatcher_initIDs___V(void) {}

int64_t __jnative_fn_sun_nio_fs_BsdNativeDispatcher_getfsstat___J(void) {
    int count = getfsstat(NULL, 0, MNT_NOWAIT);
    if (count < 0) jn_throw_unix_exception(errno);
    /* One more than there are, in case a volume arrives meanwhile. */
    int size = (count + 1) * (int)sizeof(struct statfs);
    Mounts* all = calloc(1, sizeof(*all));
    if (all == NULL || (all->mounts = malloc((size_t)size)) == NULL) {
        free(all);
        jn_throw_unix_exception(ENOMEM);
    }
    all->count = getfsstat(all->mounts, size, MNT_WAIT);
    if (all->count < 0) {
        int error = errno;
        free(all->mounts);
        free(all);
        jn_throw_unix_exception(error);
    }
    return (int64_t)(intptr_t)all;
}

static void set_bytes(void* entry, const char* field, const char* text) {
    int offset = jnative_field_offset(jnative_class_by_name("sun/nio/fs/UnixMountEntry"), field);
    if (offset >= 0) __jnative_rc_store_ref((char*)entry + offset, jnative_byte_array(text, (int32_t)strlen(text)), entry);
}

int32_t __jnative_fn_sun_nio_fs_BsdNativeDispatcher_fsstatEntry__JLsun_nio_fs_UnixMountEntry__I(int64_t value, void* entry) {
    Mounts* all = (Mounts*)(intptr_t)value;
    if (all == NULL || all->next >= all->count) return -1;
    struct statfs* mount = &all->mounts[all->next++];
    set_bytes(entry, "name", mount->f_mntfromname);
    set_bytes(entry, "dir", mount->f_mntonname);
    set_bytes(entry, "fstype", mount->f_fstypename);
    set_bytes(entry, "opts", mount->f_flags & MNT_RDONLY ? "ro" : "");
    return 0;
}

void __jnative_fn_sun_nio_fs_BsdNativeDispatcher_endfsstat__J_V(int64_t value) {
    Mounts* all = (Mounts*)(intptr_t)value;
    if (all == NULL) return;
    free(all->mounts);
    free(all);
}

void* __jnative_fn_sun_nio_fs_BsdNativeDispatcher_getmntonname0__J__B(int64_t path) {
    struct statfs mount;
    int result;
    do result = statfs((const char*)(intptr_t)path, &mount); while (result < 0 && errno == EINTR);
    if (result < 0) jn_throw_unix_exception(errno);
    return jnative_byte_array(mount.f_mntonname, (int32_t)strlen(mount.f_mntonname));
}

int32_t __jnative_fn_sun_nio_fs_BsdNativeDispatcher_clonefile0__JJI_I(int64_t from, int64_t to, int32_t flags) {
    int result;
    do result = clonefile((const char*)(intptr_t)from, (const char*)(intptr_t)to, (uint32_t)flags);
    while (result < 0 && errno == EINTR);
    if (result < 0) jn_throw_unix_exception(errno);
    return result;
}

/* The system wants the times one after the other in the order of their bits. */
static size_t times(struct timespec* out, int32_t attributes, int64_t modified, int64_t accessed, int64_t created) {
    const struct { uint32_t bit; int64_t ns; } all[] = {
        {ATTR_CMN_CRTIME, created}, {ATTR_CMN_MODTIME, modified}, {ATTR_CMN_ACCTIME, accessed}
    };
    size_t n = 0;
    for (int i = 0; i < 3; i++) {
        if (!((uint32_t)attributes & all[i].bit)) continue;
        int64_t second = all[i].ns / 1000000000, rest = all[i].ns % 1000000000;
        out[n].tv_sec = (time_t)(rest < 0 ? second - 1 : second);
        out[n++].tv_nsec = (long)(rest < 0 ? rest + 1000000000 : rest);
    }
    return n * sizeof(*out);
}

void __jnative_fn_sun_nio_fs_BsdNativeDispatcher_setattrlist0__JIJJJJ_V(
        int64_t path, int32_t attributes, int64_t modified, int64_t accessed, int64_t created, int64_t options) {
    struct attrlist list = {.bitmapcount = ATTR_BIT_MAP_COUNT, .commonattr = (attrgroup_t)attributes};
    struct timespec values[3];
    size_t size = times(values, attributes, modified, accessed, created);
    int result;
    do result = setattrlist((const char*)(intptr_t)path, &list, values, size, (unsigned)options);
    while (result < 0 && errno == EINTR);
    if (result < 0) jn_throw_unix_exception(errno);
}

void __jnative_fn_sun_nio_fs_BsdNativeDispatcher_fsetattrlist0__IIJJJJ_V(
        int32_t fd, int32_t attributes, int64_t modified, int64_t accessed, int64_t created, int64_t options) {
    struct attrlist list = {.bitmapcount = ATTR_BIT_MAP_COUNT, .commonattr = (attrgroup_t)attributes};
    struct timespec values[3];
    size_t size = times(values, attributes, modified, accessed, created);
    int result;
    do result = fsetattrlist(fd, &list, values, size, (unsigned)options); while (result < 0 && errno == EINTR);
    if (result < 0) jn_throw_unix_exception(errno);
}
#endif
