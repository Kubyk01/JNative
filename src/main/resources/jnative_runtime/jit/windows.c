/* Included by windows_hot.c, which supplies the method and import names. */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <sddl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define METHOD_COUNT (sizeof(methods) / sizeof(*methods))
static const unsigned char application[] = {
#embed "../../application.ir"
};
extern void *const jn_win_addresses[];
void **jn_win_targets;
uint32_t jn_win_counts[METHOD_COUNT];

/* The Windows LLVM distribution ships LLVM-C.dll without the ExecutionEngine headers. */
typedef void *Ref;
#define API(X) \
    X(void, InitializeX86TargetInfo, void) \
    X(void, InitializeX86Target, void) \
    X(void, InitializeX86TargetMC, void) \
    X(void, InitializeX86AsmPrinter, void) \
    X(void, InitializeX86AsmParser, void) \
    X(void, LinkInMCJIT, void) \
    X(Ref, ContextCreate, void) \
    X(void, ContextDispose, Ref) \
    X(Ref, CreateMemoryBufferWithMemoryRangeCopy, const char *, size_t, const char *) \
    X(int, ParseIRInContext, Ref, Ref, Ref *, char **) \
    X(int, VerifyModule, Ref, int, char **) \
    X(void, SetDataLayout, Ref, const char *) \
    X(void, DisposeMessage, char *) \
    X(void, DisposeModule, Ref) \
    X(Ref, GetFirstGlobal, Ref) \
    X(Ref, GetNextGlobal, Ref) \
    X(Ref, GetFirstFunction, Ref) \
    X(Ref, GetNextFunction, Ref) \
    X(unsigned, GetIntrinsicID, Ref) \
    X(int, IsDeclaration, Ref) \
    X(Ref, GetFirstUse, Ref) \
    X(const char *, GetValueName2, Ref, size_t *) \
    X(Ref, Int64TypeInContext, Ref) \
    X(Ref, TypeOf, Ref) \
    X(Ref, ConstInt, Ref, uint64_t, int) \
    X(Ref, ConstIntToPtr, Ref, Ref) \
    X(void, ReplaceAllUsesWith, Ref, Ref) \
    X(Ref, CreatePassBuilderOptions, void) \
    X(void, DisposePassBuilderOptions, Ref) \
    X(Ref, RunPasses, Ref, const char *, Ref, Ref) \
    X(char *, GetErrorMessage, Ref) \
    X(void, DisposeErrorMessage, char *) \
    X(int, CreateExecutionEngineForModule, Ref *, Ref, char **) \
    X(void, DisposeExecutionEngine, Ref) \
    X(uint64_t, GetFunctionAddress, Ref, const char *)
#define DECLARE(ret, name, ...) static ret (*name)(__VA_ARGS__);
API(DECLARE)

static int load_llvm(void) {
    wchar_t path[MAX_PATH];
    DWORD n = GetEnvironmentVariableW(L"ProgramFiles", path, MAX_PATH);
    if (n < 3 || n >= MAX_PATH || path[1] != ':' || path[2] != '\\'
        || wcscat_s(path, MAX_PATH, L"\\LLVM\\bin\\LLVM-C.dll")) return 0;
    HMODULE dll = LoadLibraryExW(path, NULL, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!dll) return 0;
#define LOAD(ret, name, ...) if (!(name = (void *)GetProcAddress(dll, "LLVM" #name))) return 0;
    API(LOAD)
    InitializeX86TargetInfo();
    InitializeX86Target();
    InitializeX86TargetMC();
    InitializeX86AsmPrinter();
    InitializeX86AsmParser();
    LinkInMCJIT();
    return 1;
}

static int bind_imports(Ref module, Ref context, int functions) {
    for (Ref v = functions ? GetFirstFunction(module) : GetFirstGlobal(module); v;
         v = functions ? GetNextFunction(v) : GetNextGlobal(v)) {
        if (!IsDeclaration(v) || !GetFirstUse(v) || (functions && GetIntrinsicID(v))) continue;
        size_t length;
        const char *name = GetValueName2(v, &length);
        size_t i = 0, end = sizeof(imports) / sizeof(*imports) - 1;
        while (i < end) {
            size_t mid = (i + end) / 2;
            if (strcmp(imports[mid], name) < 0) i = mid + 1;
            else end = mid;
        }
        if (!imports[i] || strcmp(imports[i], name) || !jn_win_addresses[i]) {
            fprintf(stderr, "[jnative] unresolved Windows import: %s\n", name);
            return 0;
        }
        Ref addr = ConstInt(Int64TypeInContext(context), (uintptr_t)jn_win_addresses[i], 0);
        ReplaceAllUsesWith(v, ConstIntToPtr(addr, TypeOf(v)));
    }
    return 1;
}

/* A caller may still be executing any older generation. Retain its engine and cap growth. */
static void *generations[32][METHOD_COUNT];
static unsigned installed;
static int install(const unsigned char *ir, size_t size) {
    if (installed == sizeof(generations) / sizeof(*generations)) {
        fprintf(stderr, "[jnative] Windows code generation limit reached, restart the application\n");
        return 0;
    }
    Ref context = ContextCreate(), module = NULL, engine = NULL;
    Ref buffer = CreateMemoryBufferWithMemoryRangeCopy((const char *)ir, size, "application");
    char *message = NULL;
    if (ParseIRInContext(context, buffer, &module, &message)) goto fail;
    if (VerifyModule(module, 2, &message)) goto fail;
    DisposeMessage(message);
    message = NULL;
    if (!bind_imports(module, context, 0) || !bind_imports(module, context, 1)) goto fail;
    Ref options = CreatePassBuilderOptions();
    Ref error = RunPasses(module, "default<O3>", NULL, options);
    DisposePassBuilderOptions(options);
    if (error) {
        char *why = GetErrorMessage(error);
        fprintf(stderr, "[jnative] %s\n", why);
        DisposeErrorMessage(why);
        goto fail;
    }
    /* MCJIT requires its own LLVM version's exact layout, even for unused types like i128. */
    SetDataLayout(module, "");
    int failed = CreateExecutionEngineForModule(&engine, module, &message);
    module = NULL; /* The engine builder takes ownership even on failure. */
    if (failed) goto fail;
    void **table = generations[installed];
    for (size_t i = 0; i < METHOD_COUNT; i++) {
        table[i] = (void *)(uintptr_t)GetFunctionAddress(engine, methods[i]);
        if (!table[i]) goto fail;
    }
    __atomic_store_n(&jn_win_targets, table, __ATOMIC_RELEASE);
    installed++;
    return 1;
fail:
    if (message) {
        fprintf(stderr, "[jnative] %s\n", message);
        DisposeMessage(message);
    }
    if (engine) DisposeExecutionEngine(engine);
    if (module) DisposeModule(module);
    ContextDispose(context);
    return 0;
}

static HANDLE open_pipe(void) {
    PSECURITY_DESCRIPTOR sd = NULL;
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(
            L"D:P(A;;GA;;;OW)", SDDL_REVISION_1, &sd, NULL)) return INVALID_HANDLE_VALUE;
    SECURITY_ATTRIBUTES security = {sizeof(security), sd, FALSE};
    HANDLE pipe = CreateNamedPipeA("\\\\.\\pipe\\jnative-" JN_BUILD,
        PIPE_ACCESS_DUPLEX | FILE_FLAG_FIRST_PIPE_INSTANCE, PIPE_REJECT_REMOTE_CLIENTS | PIPE_NOWAIT,
        1, 4096, 65536, 0, &security);
    LocalFree(sd);
    return pipe;
}

static int receive(HANDLE pipe, void *data, DWORD size) {
    while (size) {
        DWORD n;
        if (!ReadFile(pipe, data, size, &n, NULL) || !n) return 0;
        data = (char *)data + n;
        size -= n;
    }
    return 1;
}

static int reload(HANDLE pipe) {
    DWORD mode = PIPE_WAIT, size, written;
    int ok = 0;
    unsigned char *patch = NULL;
    size_t header = sizeof(JN_BUILD) - 1;
    if (SetNamedPipeHandleState(pipe, &mode, NULL, NULL) && receive(pipe, &size, sizeof(size))
        && size >= header && size <= 128 * 1024 * 1024 && (patch = malloc(size))
        && receive(pipe, patch, size) && !memcmp(patch, JN_BUILD, header)) {
        ok = size == header ? install(application, sizeof(application)) : install(patch + header, size - header);
    }
    free(patch);
    const char *answer = ok ? "OK application methods installed\n" :
        "ERROR invalid patch, unresolved symbol or generation limit reached; check program log\n";
    WriteFile(pipe, answer, (DWORD)strlen(answer), &written, NULL);
    FlushFileBuffers(pipe);
    DisconnectNamedPipe(pipe);
    mode = PIPE_NOWAIT;
    SetNamedPipeHandleState(pipe, &mode, NULL, NULL);
    return ok;
}

static DWORD WINAPI worker(void *arg) {
    int jit = (int)(uintptr_t)arg;
    const char *log = getenv("JN_JIT_LOG");
    HANDLE pipe = INVALID_HANDLE_VALUE;
    if (sizeof(JN_BUILD) > 1 && getenv("JN_RELOAD") && !_stricmp(getenv("JN_RELOAD"), "on")) {
        pipe = open_pipe();
        if (pipe == INVALID_HANDLE_VALUE) fprintf(stderr, "[jnative] cannot open reload pipe: %lu\n", GetLastError());
        else fprintf(stderr, "[jnative] Windows reload ready\n");
    }
    int ready = 0;
    while (jit || pipe != INVALID_HANDLE_VALUE) {
        Sleep(100);
        int connected = pipe != INVALID_HANDLE_VALUE && (ConnectNamedPipe(pipe, NULL) || GetLastError() == ERROR_PIPE_CONNECTED);
        if (!connected) {
            if (!jit) continue;
            size_t i = 0;
            while (i < METHOD_COUNT && __atomic_load_n(&jn_win_counts[i], __ATOMIC_RELAXED) < 10000) i++;
            if (i == METHOD_COUNT) continue;
        }
        if (!ready && !(ready = load_llvm())) {
            fprintf(stderr, "[jnative] LLVM-C.dll unavailable; keeping AOT code\n");
            break;
        }
        if (connected) {
            if (reload(pipe)) jit = 0;
        } else {
            int ok = install(application, sizeof(application));
            if ((log && atoi(log) > 0) || !ok) fprintf(stderr, "[jnative] Windows JIT %s (%zu methods)\n",
                                    ok ? "installed" : "failed", METHOD_COUNT);
            jit = 0;
        }
    }
    if (pipe != INVALID_HANDLE_VALUE) CloseHandle(pipe);
    return 0;
}

__attribute__((constructor)) static void start_windows_hot_code(void) {
    const char *mode = getenv("JN_JIT");
    int jit = !mode || !*mode || !_stricmp(mode, "on");
    if (!jit && !(sizeof(JN_BUILD) > 1 && getenv("JN_RELOAD") && !_stricmp(getenv("JN_RELOAD"), "on"))) return;
    HANDLE thread = CreateThread(NULL, 0, worker, (void *)(uintptr_t)jit, 0, NULL);
    if (thread) CloseHandle(thread);
    else fprintf(stderr, "[jnative] cannot start Windows JIT worker\n");
}
