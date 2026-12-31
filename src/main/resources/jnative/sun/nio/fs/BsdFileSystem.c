/* sun.nio.fs.BsdFileSystem: copies inside the kernel of macOS. */
#include "jnative_platform.h"
#include <stdint.h>

#include "jnative_runtime.h"

#if defined(__APPLE__)
#include <copyfile.h>
#include <errno.h>

extern void jn_throw_unix_exception(int error);

static int copy_status(int what, int stage, copyfile_state_t state, const char* from, const char* to, void* cancel) {
    (void)what; (void)stage; (void)state; (void)from; (void)to;
    return *(volatile int32_t*)cancel ? COPYFILE_QUIT : COPYFILE_CONTINUE;
}

int32_t __jnative_fn_sun_nio_fs_BsdFileSystem_directCopy0__IIJ_I(int32_t to, int32_t from, int64_t cancel) {
    copyfile_state_t state = NULL;
    if (cancel != 0 && (state = copyfile_state_alloc()) != NULL) {
        copyfile_state_set(state, COPYFILE_STATE_STATUS_CB, (const void*)copy_status);
        copyfile_state_set(state, COPYFILE_STATE_STATUS_CTX, (const void*)(intptr_t)cancel);
    }
    int error = JN_BLOCKING(fcopyfile(from, to, state, COPYFILE_DATA)) < 0 ? errno : 0;
    if (state != NULL) copyfile_state_free(state);
    if (error != 0) jn_throw_unix_exception(error);
    return 0;
}
#endif
