/* Patches come over a named pipe. */

static HANDLE jn_channel_pipe = INVALID_HANDLE_VALUE;

/* path: what the user asked for, or empty; then the name that was chosen. */
static int jn_channel_open(char* path, size_t size) {
    PSECURITY_DESCRIPTOR sd = NULL;
    if (path[0] == '\0') snprintf(path, size, "\\\\.\\pipe\\jnative-%s", jn_build_id);
    /* A patch is code: only the user of the program may send one. */
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(L"D:P(A;;GA;;;OW)", SDDL_REVISION_1, &sd, NULL)) return 0;
    SECURITY_ATTRIBUTES security = {sizeof(security), sd, FALSE};
    jn_channel_pipe = CreateNamedPipeA(path, PIPE_ACCESS_DUPLEX | FILE_FLAG_FIRST_PIPE_INSTANCE | FILE_FLAG_OVERLAPPED,
                                       PIPE_REJECT_REMOTE_CLIENTS | PIPE_WAIT, 1, 4096, 65536, 0, &security);
    DWORD error = GetLastError();
    LocalFree(sd);
    if (jn_channel_pipe == INVALID_HANDLE_VALUE) fprintf(stderr, "[jnative] hot reload: cannot open the pipe %s: error %lu\n", path, error);
    return jn_channel_pipe != INVALID_HANDLE_VALUE;
}

static void jn_channel_end(void) {
    FlushFileBuffers(jn_channel_pipe);
    DisconnectNamedPipe(jn_channel_pipe);
}

static HANDLE jn_channel_event(void) {
    static HANDLE event;
    if (event == NULL) event = CreateEventW(NULL, TRUE, FALSE, NULL);
    return event;
}

/* Waits for what was started, or takes it back. */
static int jn_channel_finish(OVERLAPPED* o, int started, DWORD ms, DWORD* n) {
    if (!started && GetLastError() != ERROR_IO_PENDING) return 0;
    if (WaitForSingleObject(o->hEvent, ms) != WAIT_OBJECT_0) CancelIoEx(jn_channel_pipe, o);
    return GetOverlappedResult(jn_channel_pipe, o, n, TRUE);
}

/* 1: a client is there. ms < 0: waits until then. */
static int jn_channel_wait(int ms) {
    OVERLAPPED o = {.hEvent = jn_channel_event()};
    DWORD n;
    int started = ConnectNamedPipe(jn_channel_pipe, &o);
    if (!started && GetLastError() == ERROR_PIPE_CONNECTED) return 1;
    if (!started && GetLastError() == ERROR_NO_DATA) {
        DisconnectNamedPipe(jn_channel_pipe);
        return 0;
    }
    return jn_channel_finish(&o, started, ms < 0 ? INFINITE : (DWORD)ms, &n);
}

static int jn_channel_move(void* data, size_t size, int out) {
    while (size > 0) {
        OVERLAPPED o = {.hEvent = jn_channel_event()};
        DWORD n = 0, part = size > 1u << 20 ? 1u << 20 : (DWORD)size;
        int started = out ? WriteFile(jn_channel_pipe, data, part, NULL, &o) : ReadFile(jn_channel_pipe, data, part, NULL, &o);
        if (!jn_channel_finish(&o, started, 30000, &n) || n == 0) return 0;
        data = (char*)data + n;
        size -= n;
    }
    return 1;
}

static int jn_channel_read(void* to, size_t size) { return jn_channel_move(to, size, 0); }
static void jn_channel_write(const char* text) { jn_channel_move((void*)text, strlen(text), 1); }
