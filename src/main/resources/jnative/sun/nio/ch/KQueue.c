/* sun.nio.ch.KQueue: the readiness queue of macOS. */
#include "jnative_platform.h"
#include <stdint.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>

#include "jnative_runtime.h"

#if defined(__APPLE__)
#include <errno.h>
#include <sys/types.h>
#include <sys/event.h>
#include <sys/time.h>

#define IOS_INTERRUPTED (-3)

static void kqueue_failed(const char* what) {
    char text[256];
    snprintf(text, sizeof(text), "%s: %s", what, strerror(errno));
    __jnative_throw_exception(__jnative_construct_exception("vtable_java_io_IOException", text));
}

int32_t __jnative_fn_sun_nio_ch_KQueue_keventSize___I(void) { return (int32_t)sizeof(struct kevent); }
int32_t __jnative_fn_sun_nio_ch_KQueue_identOffset___I(void) { return (int32_t)offsetof(struct kevent, ident); }
int32_t __jnative_fn_sun_nio_ch_KQueue_filterOffset___I(void) { return (int32_t)offsetof(struct kevent, filter); }
int32_t __jnative_fn_sun_nio_ch_KQueue_flagsOffset___I(void) { return (int32_t)offsetof(struct kevent, flags); }

int32_t __jnative_fn_sun_nio_ch_KQueue_create___I(void) {
    int fd = kqueue();
    if (fd < 0) kqueue_failed("kqueue failed");
    return fd;
}

int32_t __jnative_fn_sun_nio_ch_KQueue_register__IIII_I(int32_t kqfd, int32_t fd, int32_t filter, int32_t flags) {
    struct kevent change;
    int result;
    EV_SET(&change, fd, filter, flags, 0, 0, 0);
    do result = kevent(kqfd, &change, 1, NULL, 0, NULL); while (result < 0 && errno == EINTR);
    return result < 0 ? errno : 0;
}

int32_t __jnative_fn_sun_nio_ch_KQueue_poll__IJIJ_I(int32_t kqfd, int64_t address, int32_t count, int64_t timeout) {
    struct timespec wait = {(time_t)(timeout / 1000), (long)(timeout % 1000) * 1000000};
    int n = JN_BLOCKING(kevent(kqfd, NULL, 0, (struct kevent*)(intptr_t)address, count, timeout >= 0 ? &wait : NULL));
    if (n >= 0) return n;
    if (errno == EINTR) return IOS_INTERRUPTED;
    kqueue_failed("kqueue failed");
    return -1;
}
#endif
