/* Patches come over a socket in the file system. */

#include <poll.h>
#include <sys/socket.h>
#include <sys/un.h>

static struct sockaddr_un jn_channel_address = {.sun_family = AF_UNIX};
static int jn_channel_listener = -1, jn_channel_client = -1;

static void jn_channel_remove(void) { unlink(jn_channel_address.sun_path); }

/* path: what the user asked for, or empty; then the name that was chosen. */
static int jn_channel_open(char* path, size_t size) {
    struct sockaddr_un* a = &jn_channel_address;
    struct stat st;
    if (path[0] == '\0') snprintf(path, size, "/tmp/jnative-%d.sock", (int)getpid());
    if (snprintf(a->sun_path, sizeof(a->sun_path), "%s", path) >= (int)sizeof(a->sun_path)) {
        fprintf(stderr, "[jnative] JN_RELOAD_SOCKET is too long\n");
        return 0;
    }
    if (lstat(a->sun_path, &st) == 0 && S_ISSOCK(st.st_mode) && st.st_uid == geteuid()) unlink(a->sun_path);
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd >= 0) fchmod(fd, 0600);
    if (fd < 0 || bind(fd, (struct sockaddr*)a, sizeof(*a)) != 0 || chmod(a->sun_path, 0600) != 0 || listen(fd, 4) != 0) {
        fprintf(stderr, "[jnative] hot reload: cannot listen on %s: %s\n", a->sun_path, strerror(errno));
        if (fd >= 0) close(fd);
        return 0;
    }
    atexit(jn_channel_remove);
    jn_channel_listener = fd;
    return 1;
}

static void jn_channel_end(void) {
    close(jn_channel_client);
    jn_channel_client = -1;
}

/* 1: somebody who may send code is there. ms < 0: waits until then. */
static int jn_channel_wait(int ms) {
    struct pollfd p = {jn_channel_listener, POLLIN, 0};
    struct ucred peer;
    socklen_t n = sizeof(peer);
    struct timeval wait = {30, 0};
    if (poll(&p, 1, ms) <= 0 || (jn_channel_client = accept4(jn_channel_listener, NULL, NULL, SOCK_CLOEXEC)) < 0) return 0;
    /* A patch is code: only the user of the program and root may send one. */
    if (getsockopt(jn_channel_client, SOL_SOCKET, SO_PEERCRED, &peer, &n) == 0 && (peer.uid == geteuid() || peer.uid == 0)) {
        setsockopt(jn_channel_client, SOL_SOCKET, SO_RCVTIMEO, &wait, sizeof(wait));
        return 1;
    }
    jn_channel_end();
    return 0;
}

static int jn_channel_read(void* to, size_t size) {
    while (size > 0) {
        ssize_t n = read(jn_channel_client, to, size);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return 0;
        to = (char*)to + n;
        size -= (size_t)n;
    }
    return 1;
}

static void jn_channel_write(const char* text) { (void)!write(jn_channel_client, text, strlen(text)); }
