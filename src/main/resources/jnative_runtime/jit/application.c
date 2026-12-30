/* JIT and hot reload for the targets without the region JIT: the LLVM library of the machine builds the methods of
 * the application again, all of them together, from the IR they were built from or from the IR of a patch.
 * The image keeps every object and every runtime function; only method bodies move.
 * Included by hot_application.c, which supplies the names of the methods and of what they need. */
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <sddl.h>
#else
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <strings.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>
#endif
#ifdef __linux__
#include <sys/resource.h>
#include <sys/syscall.h>
#endif
#ifdef __APPLE__
#include <pthread/qos.h>
#endif
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef _WIN32
#define _stricmp strcasecmp
#endif
#define METHOD_COUNT (sizeof(methods) / sizeof(*methods))
#define JN_CALLS_UNTIL_JIT 10000
static const unsigned char application[] = {
#embed "../../application.ir"
};
/* Of everything that the methods can refer to, by the hash of its name. */
extern const uint32_t jn_app_name_count;
extern const uint64_t jn_app_names[];
extern void *const jn_app_addresses[];
extern void *const jn_app_methods[];
void **jn_app_targets;
uint32_t jn_app_counts[METHOD_COUNT];
extern uintptr_t (*__jnative_moved_code)(uintptr_t pc);

/* ---------------------------------------------------------------- LLVM */

#if defined(__x86_64__) || defined(_M_X64) || defined(__i386__) || defined(_M_IX86)
#define BACKEND(X, what) X(void, InitializeX86##what, void)
#elif defined(__aarch64__) || defined(_M_ARM64)
#define BACKEND(X, what) X(void, InitializeAArch64##what, void)
#elif defined(__arm__)
#define BACKEND(X, what) X(void, InitializeARM##what, void)
#elif defined(__riscv)
#define BACKEND(X, what) X(void, InitializeRISCV##what, void)
#elif defined(__powerpc64__)
#define BACKEND(X, what) X(void, InitializePowerPC##what, void)
#elif defined(__s390x__)
#define BACKEND(X, what) X(void, InitializeSystemZ##what, void)
#endif

/* All sections of one build lie together, so PC-relative code reaches them. */
enum { CODE_DEFAULT, CODE_JIT_DEFAULT, CODE_TINY, CODE_SMALL, CODE_KERNEL, CODE_MEDIUM, CODE_LARGE };
#if defined(__riscv)
#define CODE_MODEL CODE_MEDIUM
#elif defined(__powerpc64__) || defined(_M_X64)
/* RuntimeDyld only knows addresses that come from the TOC on POWER, and takes short ones for relative on Windows. */
#define CODE_MODEL CODE_LARGE
#else
#define CODE_MODEL CODE_SMALL
#endif

/* LLVM packages can contain the library without its headers. */
typedef void *Ref;
typedef struct {
    unsigned level;
    int code_model, no_frame_pointer_elimination, fast_isel;
    Ref memory;
} Options;
typedef unsigned char *(*AllocateCode)(void *, uintptr_t, unsigned, unsigned, const char *);
typedef unsigned char *(*AllocateData)(void *, uintptr_t, unsigned, unsigned, const char *, int);
#define API(X) \
    BACKEND(X, TargetInfo) \
    BACKEND(X, Target) \
    BACKEND(X, TargetMC) \
    BACKEND(X, AsmPrinter) \
    BACKEND(X, AsmParser) \
    X(void, LinkInMCJIT, void) \
    X(void, AddSymbol, const char *, void *) \
    X(Ref, ContextCreate, void) \
    X(void, ContextDispose, Ref) \
    X(Ref, CreateMemoryBufferWithMemoryRangeCopy, const char *, size_t, const char *) \
    X(int, ParseIRInContext, Ref, Ref, Ref *, char **) \
    X(int, VerifyModule, Ref, int, char **) \
    X(const char *, GetTarget, Ref) \
    X(Ref, CreateTargetDataLayout, Ref) \
    X(void, SetModuleDataLayout, Ref, Ref) \
    X(void, SetTarget, Ref, const char *) \
    X(void, DisposeTargetData, Ref) \
    X(void, DisposeMessage, char *) \
    X(void, DisposeModule, Ref) \
    X(Ref, GetFirstGlobal, Ref) \
    X(Ref, GetNextGlobal, Ref) \
    X(Ref, GetFirstFunction, Ref) \
    X(Ref, GetNextFunction, Ref) \
    X(Ref, GetFirstBasicBlock, Ref) \
    X(Ref, GetNextBasicBlock, Ref) \
    X(Ref, GetBasicBlockTerminator, Ref) \
    X(int, GetInstructionOpcode, Ref) \
    X(void, RemoveEnumAttributeAtIndex, Ref, unsigned, unsigned) \
    X(unsigned, GetIntrinsicID, Ref) \
    X(int, IsDeclaration, Ref) \
    X(Ref, GetFirstUse, Ref) \
    X(const char *, GetValueName2, Ref, size_t *) \
    X(void, AddTargetDependentFunctionAttr, Ref, const char *, const char *) \
    X(unsigned, GetEnumAttributeKindForName, const char *, size_t) \
    X(Ref, CreateEnumAttribute, Ref, unsigned, uint64_t) \
    X(void, AddAttributeAtIndex, Ref, unsigned, Ref) \
    X(Ref, Int64TypeInContext, Ref) \
    X(Ref, TypeOf, Ref) \
    X(Ref, ConstInt, Ref, uint64_t, int) \
    X(Ref, ConstIntToPtr, Ref, Ref) \
    X(void, ReplaceAllUsesWith, Ref, Ref) \
    X(char *, GetHostCPUName, void) \
    X(char *, GetHostCPUFeatures, void) \
    X(int, GetTargetFromTriple, const char *, Ref *, char **) \
    X(Ref, CreateTargetMachine, Ref, const char *, const char *, const char *, int, int, int) \
    X(void, DisposeTargetMachine, Ref) \
    X(Ref, CreatePassBuilderOptions, void) \
    X(void, DisposePassBuilderOptions, Ref) \
    X(Ref, RunPasses, Ref, const char *, Ref, Ref) \
    X(char *, GetErrorMessage, Ref) \
    X(void, DisposeErrorMessage, char *) \
    X(Ref, CreateSimpleMCJITMemoryManager, void *, AllocateCode, AllocateData, int (*)(void *, char **), void (*)(void *)) \
    X(void, InitializeMCJITCompilerOptions, Options *, size_t) \
    X(int, CreateMCJITCompilerForModule, Ref *, Ref, Options *, size_t, char **) \
    X(void, DisposeExecutionEngine, Ref) \
    X(uint64_t, GetFunctionAddress, Ref, const char *)
#define DECLARE(ret, name, ...) static ret (*name)(__VA_ARGS__);
API(DECLARE)

static void *open_llvm(void) {
#ifdef _WIN32
    wchar_t path[MAX_PATH];
    DWORD n = GetEnvironmentVariableW(L"JN_LLVM_LIBRARY", path, MAX_PATH);
    if (n > 0 && n < MAX_PATH) return LoadLibraryExW(path, NULL, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
    n = GetEnvironmentVariableW(L"ProgramFiles", path, MAX_PATH);
    if (n < 3 || n >= MAX_PATH || path[1] != ':' || path[2] != '\\'
        || wcscat_s(path, MAX_PATH, L"\\LLVM\\bin\\LLVM-C.dll")) return NULL;
    return LoadLibraryExW(path, NULL, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
#else
    const char *chosen = getenv("JN_LLVM_LIBRARY");
    if (chosen && *chosen) return dlopen(chosen, RTLD_NOW | RTLD_LOCAL);
    static const char *const names[] = {
#ifdef __APPLE__
        "/opt/homebrew/opt/llvm/lib/libLLVM.dylib", "/usr/local/opt/llvm/lib/libLLVM.dylib",
#else
        "libLLVM.so.%d.1", "libLLVM-%d.so.1", "libLLVM-%d.so", "libLLVM.so.%d",
#endif
    };
    for (int version = 40; version >= 19; version--) {
        for (size_t i = 0; i < sizeof(names) / sizeof(*names); i++) {
            char name[64];
            snprintf(name, sizeof(name), names[i], version);
            void *library = dlopen(name, RTLD_NOW | RTLD_LOCAL);
            if (library) return library;
        }
    }
    return NULL;
#endif
}

/* What the backend calls by name although the IR does not mention it. */
#if !defined(_WIN32) && UINTPTR_MAX <= 0xffffffff
#define RUNTIME(X) X(__divdi3) X(__moddi3) X(__udivdi3) X(__umoddi3) RUNTIME_ARM(X)
#ifdef __arm__
#define RUNTIME_ARM(X) X(__aeabi_ldivmod) X(__aeabi_uldivmod) X(__aeabi_idiv) X(__aeabi_uidiv) X(__aeabi_idivmod) \
    X(__aeabi_uidivmod) X(__aeabi_l2d) X(__aeabi_ul2d) X(__aeabi_l2f) X(__aeabi_ul2f) X(__aeabi_d2lz) X(__aeabi_f2lz)
#else
#define RUNTIME_ARM(X)
#endif
#elif defined(_M_IX86)
#define RUNTIME(X) X(_alldiv) X(_aulldiv) X(_allrem) X(_aullrem) X(_allmul) X(_allshl) X(_allshr) X(_aullshr) X(_chkstk)
#elif defined(_WIN32)
#define RUNTIME(X) X(__chkstk)
#endif
#ifdef RUNTIME
#define DECLARE_RUNTIME(name) extern void name(void);
RUNTIME(DECLARE_RUNTIME)
#endif
#define LIBRARY(X) X(memcpy) X(memmove) X(memset) X(memcmp) X(fmod) X(fmodf)
#ifdef _M_IX86
#define SYMBOL(name) "_" #name
#else
#define SYMBOL(name) #name
#endif

#if !defined(_WIN32) && !defined(__arm__)
#include <unwind.h>
#define PERSONALITY "__gcc_personality_v0"
extern _Unwind_Reason_Code __gcc_personality_v0(int, _Unwind_Action, uint64_t, struct _Unwind_Exception *, struct _Unwind_Context *);
/* The unwind tables have room for an address in the image only. */
static _Unwind_Reason_Code personality(int version, _Unwind_Action actions, uint64_t cls, struct _Unwind_Exception *e,
                                       struct _Unwind_Context *context) {
    return __gcc_personality_v0(version, actions, cls, e, context);
}
#endif

static int load_llvm(void) {
    void *library = open_llvm();
    if (!library) return 0;
#ifdef _WIN32
#define FIND(name) (void *)GetProcAddress(library, name)
#else
#define FIND(name) dlsym(library, name)
#endif
#define LOAD(ret, name, ...) if (!(name = (ret (*)(__VA_ARGS__))FIND("LLVM" #name))) { \
        fprintf(stderr, "[jnative] LLVM library without LLVM" #name "\n"); return 0; }
    API(LOAD)
#define START(ret, name, ...) name();
    BACKEND(START, TargetInfo)
    BACKEND(START, Target)
    BACKEND(START, TargetMC)
    BACKEND(START, AsmPrinter)
    BACKEND(START, AsmParser)
    LinkInMCJIT();
#define ADD_SYMBOL(name) AddSymbol(SYMBOL(name), (void *)name);
    LIBRARY(ADD_SYMBOL)
#ifdef RUNTIME
    RUNTIME(ADD_SYMBOL)
#endif
#ifdef PERSONALITY
    AddSymbol(PERSONALITY, (void *)personality);
#endif
    return 1;
}

/* ---------------------------------------------------------------- memory */

static uintptr_t code_of(const void *function) {
#if defined(__powerpc64__) && _CALL_ELF != 2
    /* This ABI points to a descriptor of the function; its first word is the code. */
    return function ? *(const uintptr_t *)function : 0;
#else
    return (uintptr_t)function;
#endif
}

typedef struct {
    uintptr_t code;
    uintptr_t origin;   /* the method in the image, 0 for a helper */
    int handles;        /* catches exceptions */
} Function;

/* One build. A thread may still run in it when a newer one exists, so it stays. */
typedef struct Generation {
    struct Generation *older;
    char *base, *code_end, *data, *end;     /* code grows from base, data from the middle */
    uintptr_t lowest;
    int code_model;
    unsigned char *unwind, *handlers;       /* .eh_frame or .pdata, .gcc_except_table */
    size_t unwind_size, handlers_size, function_count;
    Function *functions;
    void *targets[METHOD_COUNT];
} Generation;
static Generation *newest;

static size_t page_size(void) {
#ifdef _WIN32
    SYSTEM_INFO info;
    GetSystemInfo(&info);
    return info.dwPageSize;
#else
    return (size_t)sysconf(_SC_PAGESIZE);
#endif
}

static char *map(uintptr_t at, size_t size) {
#ifdef _WIN32
    return VirtualAlloc((void *)at, size, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
#else
    char *p = mmap((void *)at, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (p == MAP_FAILED) return NULL;
    if (at == 0 || p == (char *)at) return p;
    munmap(p, size);
    return NULL;
#endif
}

static int reserve(Generation *g, size_t half) {
    half = (half + 65535) & ~(size_t)65535;
    g->code_model = CODE_MODEL;
#if defined(__x86_64__) && !defined(_WIN32)
    /* The engine writes absolute addresses, short ones if they fit. */
    for (uintptr_t at = 0x10000000; !g->base && at + 2 * half < 0x7fff0000; at += 0x1000000) g->base = map(at, 2 * half);
    if (!g->base) g->code_model = CODE_LARGE;
#endif
    if (!g->base && !(g->base = map(0, 2 * half))) return 0;
    g->code_end = g->base;
    g->data = g->base + half;
    g->end = g->base + 2 * half;
    g->lowest = UINTPTR_MAX;
    return 1;
}

static void discard(Generation *g) {
    if (g->base) {
#ifdef _WIN32
        VirtualFree(g->base, 0, MEM_RELEASE);
#else
        munmap(g->base, (size_t)(g->end - g->base));
#endif
    }
    free(g->functions);
    free(g);
}

static unsigned char *take(Generation *g, char **top, char *end, uintptr_t size, unsigned alignment) {
    if (alignment < 16) alignment = 16;
    uintptr_t at = ((uintptr_t)*top + alignment - 1) & ~(uintptr_t)(alignment - 1);
    if (at > (uintptr_t)end || size > (uintptr_t)end - at) return NULL;
    *top = (char *)at + size;
    if (at < g->lowest) g->lowest = at;
    return (unsigned char *)at;
}

static unsigned char *allocate_code(void *generation, uintptr_t size, unsigned alignment, unsigned id, const char *name) {
    (void)id, (void)name;
    Generation *g = generation;
    return take(g, &g->code_end, g->base + (g->end - g->base) / 2, size, alignment);
}

static unsigned char *allocate_data(void *generation, uintptr_t size, unsigned alignment, unsigned id, const char *name, int read_only) {
    (void)id, (void)read_only;
    Generation *g = generation;
    unsigned char *at = take(g, &g->data, g->end, size, alignment);
    if (!strcmp(name, ".eh_frame") || !strcmp(name, "__eh_frame") || !strcmp(name, ".pdata")) {
        g->unwind = at;
        g->unwind_size = size;
    } else if (!strcmp(name, ".gcc_except_table")) {
        g->handlers = at;
        g->handlers_size = size;
    }
    return at;
}

static int make_executable(void *generation, char **message) {
    (void)message;
    Generation *g = generation;
    size_t page = page_size(), size = ((size_t)(g->code_end - g->base) + page - 1) & ~(page - 1);
    if (size == 0) return 0;
#ifdef _WIN32
    DWORD before;
    if (!VirtualProtect(g->base, size, PAGE_EXECUTE_READ, &before)) return 1;
    FlushInstructionCache(GetCurrentProcess(), g->base, size);
#else
    if (mprotect(g->base, size, PROT_READ | PROT_EXEC) != 0) return 1;
    __builtin___clear_cache(g->base, g->base + size);
#endif
    return 0;
}

/* The engine goes as soon as the code is complete, the memory stays. */
static void keep_memory(void *generation) { (void)generation; }

#if !defined(_WIN32) && !defined(__APPLE__)
extern void __register_frame(void *);
#endif

#ifdef __riscv
static size_t uleb(const unsigned char **at) {
    size_t value = 0;
    int shift = 0;
    do value |= (size_t)(**at & 127) << shift, shift += 7;
    while (*(*at)++ & 128);
    return value;
}

/* The end of a handler table, and with that the start of the next one. */
static unsigned char *handler_end(const unsigned char *at) {
    const unsigned char *end = NULL;
    if (*at++ != 0xff) return NULL;
    if (*at++ != 0xff) {
        size_t types = uleb(&at);
        end = at + types;
    }
    at++;
    size_t calls = uleb(&at);
    if (!end) end = at + calls;
    return (unsigned char *)(((uintptr_t)end + 3) & ~(uintptr_t)3);
}

/* Every entry names its function and its handlers by a label ".L0 ", and RuntimeDyld takes them all for the same one.
 * The entries have the order of the functions, first those without handlers, then those with. */
static int repair_unwind(Generation *g) {
    size_t i = 0, found = 0;
    int handles = 0;
    unsigned char *handler = g->handlers;
    for (unsigned char *at = g->unwind, *end = at + g->unwind_size; at + 16 <= end;) {
        uint32_t length, cie, range;
        memcpy(&length, at, 4);
        memcpy(&cie, at + 4, 4);
        memcpy(&range, at + 12, 4);
        if (length == 0) break;
        if (cie == 0) {
            handles = strchr((const char *)at + 9, 'P') != NULL;
            i = 0;
        } else {
            while (i < g->function_count && g->functions[i].handles != handles) i++;
            if (i == g->function_count) return 0;
            uintptr_t code = g->functions[i++].code, next = i < g->function_count ? g->functions[i].code : (uintptr_t)g->code_end;
            if (range > next - code) return 0;
            found++;
            int32_t distance = (int32_t)(code - (uintptr_t)(at + 8));
            memcpy(at + 8, &distance, 4);
            if (handles) {
                if (at[16] != 4 || !handler || handler >= g->handlers + g->handlers_size) return 0;
                distance = (int32_t)(handler - (at + 17));
                memcpy(at + 17, &distance, 4);
                handler = handler_end(handler);
            }
        }
        at += 4 + length;
    }
    return found == g->function_count;
}
#endif

static int register_unwind(Generation *g) {
    if (!g->unwind) return 1;
#ifdef _WIN32
#if defined(_M_X64) || defined(_M_ARM64)
    /* RuntimeDyld counts the addresses in the tables from its lowest section. */
    DWORD count = 0, limit = (DWORD)(g->unwind_size / sizeof(RUNTIME_FUNCTION));
    RUNTIME_FUNCTION *table = (RUNTIME_FUNCTION *)g->unwind;
    while (count < limit && table[count].BeginAddress + table[count].UnwindData != 0) count++;
    return RtlAddFunctionTable(table, count, g->lowest);
#else
    return 1;
#endif
#elif defined(__arm__)
    return 1;
#elif defined(__riscv)
    if (!repair_unwind(g)) {
        fprintf(stderr, "[jnative] the unwind table does not match the new code\n");
        return 0;
    }
    __register_frame(g->unwind);
    return 1;
#elif defined(__APPLE__)
    /* This one takes a single entry. */
    for (unsigned char *at = g->unwind, *end = at + g->unwind_size; at + 8 <= end;) {
        uint32_t length, cie;
        memcpy(&length, at, 4);
        memcpy(&cie, at + 4, 4);
        if (length == 0 || length == UINT32_MAX) break;
        if (cie != 0) __register_frame(at);
        at += 4 + length;
    }
    return 1;
#else
    __register_frame(g->unwind);
    return 1;
#endif
}

/* ---------------------------------------------------------------- build */

extern void *__jnative_make_string_obj(const char *bytes, int32_t length);
extern void *__jnative_make_string_mutf8(const uint8_t *bytes, int32_t length);
extern void *__jnative_string_intern(void *string);
extern void __jnative_rc_pin(void *object);

static int hex_digit(char c) { return c <= '9' ? c - '0' : c - 'a' + 10; }

/* The name of a text contains its bytes. */
static char *text_of(const char *hex, size_t *length) {
    size_t n = strlen(hex) / 2;
    char *bytes = malloc(n + 1);
    if (!bytes) return NULL;
    for (size_t i = 0; i < n; i++) bytes[i] = (char)(hex_digit(hex[2 * i]) << 4 | hex_digit(hex[2 * i + 1]));
    bytes[n] = 0;
    *length = n;
    return bytes;
}

typedef struct {
    const char *name;
    void *object;
} Literal;

/* Equal texts are one object, and like those of the image it stays for ever. */
static void make_literal(Literal *literal) {
    size_t length, units = literal->name[0] == 'u';
    char *bytes = text_of(literal->name + units, &length);
    if (!bytes) return;
    void *string = NULL;
    if (units) {
        /* UTF-16 that is no valid text: three bytes for every unit. */
        uint8_t *wide = malloc(length / 2 * 3 + 1), *to = wide;
        for (size_t i = 0; wide && i + 1 < length; i += 2) {
            unsigned unit = (unsigned char)bytes[i] << 8 | (unsigned char)bytes[i + 1];
            *to++ = (uint8_t)(0xE0 | unit >> 12);
            *to++ = (uint8_t)(0x80 | (unit >> 6 & 0x3F));
            *to++ = (uint8_t)(0x80 | (unit & 0x3F));
        }
        if (wide) string = __jnative_make_string_mutf8(wide, (int32_t)(to - wide));
        free(wide);
    } else {
        string = __jnative_make_string_obj(bytes, (int32_t)length);
    }
    free(bytes);
    string = __jnative_string_intern(string);
    __jnative_rc_pin(string);
    literal->object = string;
}

/* In a thread of its own: Java threads would wait for the worker if it had objects. */
#ifdef _WIN32
static DWORD WINAPI literal_thread(void *literal) {
    make_literal(literal);
    return 0;
}

static void *new_literal(const char *name) {
    Literal literal = {name, NULL};
    HANDLE thread = CreateThread(NULL, 0, literal_thread, &literal, 0, NULL);
    if (thread) {
        WaitForSingleObject(thread, INFINITE);
        CloseHandle(thread);
    }
    return literal.object;
}
#else
static void *literal_thread(void *literal) {
    sigset_t none;
    sigemptyset(&none);
    pthread_sigmask(SIG_SETMASK, &none, NULL);
    make_literal(literal);
    return NULL;
}

static void *new_literal(const char *name) {
    Literal literal = {name, NULL};
    pthread_t thread;
    if (pthread_create(&thread, NULL, literal_thread, &literal) == 0) pthread_join(thread, NULL);
    return literal.object;
}
#endif

static void *find(const char *name) {
    uint64_t hash = 0xcbf29ce484222325u;
    for (const char *c = name; *c; c++) hash = (hash ^ (unsigned char)*c) * 0x100000001b3u;
    size_t i = 0, end = jn_app_name_count, length;
    while (i < end) {
        size_t mid = (i + end) / 2;
        if (jn_app_names[mid] < hash) i = mid + 1;
        else end = mid;
    }
    if (i < jn_app_name_count && jn_app_names[i] == hash) return jn_app_addresses[i];
    if (!strncmp(name, "jstr_", 5)) return new_literal(name + 5);
    if (!strncmp(name, ".str.", 5) && name[5] != 'u') return text_of(name + 5, &length);
    return NULL;
}

/* Names that the last build did not find, each with a space before it. */
static char missing[60000];

static void add_missing(const char *name) {
    size_t used = strlen(missing), length = strlen(name);
    if (used + length + 2 > sizeof(missing)) return;
    missing[used] = ' ';
    memcpy(missing + used + 1, name, length + 1);
}

static int bind_imports(Ref module, Ref context, int functions) {
    for (Ref v = functions ? GetFirstFunction(module) : GetFirstGlobal(module); v;
         v = functions ? GetNextFunction(v) : GetNextGlobal(v)) {
        if (!IsDeclaration(v) || !GetFirstUse(v) || (functions && GetIntrinsicID(v))) continue;
        size_t length;
        const char *name = GetValueName2(v, &length);
#ifdef PERSONALITY
        /* LLVM drops the handlers of a function whose personality has no name. */
        if (!strcmp(name, PERSONALITY)) continue;
#endif
        void *address = find(name);
        if (!address) {
            add_missing(name);
            continue;
        }
        Ref addr = ConstInt(Int64TypeInContext(context), (uintptr_t)address, 0);
        ReplaceAllUsesWith(v, ConstIntToPtr(addr, TypeOf(v)));
    }
    return missing[0] == 0;
}

#if defined(__APPLE__) && defined(__aarch64__)
/* Mach-O objects leave out unwind entries that the linker of macOS would build from another table. */
#define JIT_TRIPLE "arm64-apple-macosx11.0.0-elf"
#endif

static int optimize(Ref module, Ref context) {
#ifdef JIT_TRIPLE
    SetTarget(module, JIT_TRIPLE);
#endif
    char *cpu = GetHostCPUName(), *features = GetHostCPUFeatures(), *message = NULL;
#ifdef __riscv
    /* The list also denies extensions that LLVM does not know by that name. */
    char *kept = features;
    for (char *at = features; *at;) {
        size_t length = strcspn(at, ","), more = at[length] == ',';
        if (*at == '+') {
            memmove(kept, at, length + more);
            kept += length + more;
        }
        at += length + more;
    }
    *kept = 0;
#endif
    Ref target = NULL, machine = NULL;
    if (!GetTargetFromTriple(GetTarget(module), &target, &message)) {
        machine = CreateTargetMachine(target, GetTarget(module), cpu, features, 3, 0, CODE_MODEL);
    }
    if (machine) {
        /* Both the passes and the engine require the exact layout of this LLVM, even for unused types like i128. */
        Ref layout = CreateTargetDataLayout(machine);
        SetModuleDataLayout(module, layout);
        DisposeTargetData(layout);
    } else {
        fprintf(stderr, "[jnative] %s\n", message ? message : "this LLVM library cannot build for the processor");
    }
    if (message) DisposeMessage(message);
    /* The engine only knows the processor in general, and every frame has to be walkable. */
    Ref unwind = CreateEnumAttribute(context, GetEnumAttributeKindForName("uwtable", 7), 2);
    for (Ref f = GetFirstFunction(module); f; f = GetNextFunction(f)) {
        if (IsDeclaration(f)) continue;
        AddAttributeAtIndex(f, (unsigned)-1, unwind);
        AddTargetDependentFunctionAttr(f, "target-cpu", cpu);
        if (*features) AddTargetDependentFunctionAttr(f, "target-features", features);
    }
    DisposeMessage(cpu);
    DisposeMessage(features);
    Ref options = CreatePassBuilderOptions();
    Ref error = RunPasses(module, "default<O3>", machine, options);
    DisposePassBuilderOptions(options);
    if (machine) DisposeTargetMachine(machine);
    if (!error) return machine != NULL;
    char *why = GetErrorMessage(error);
    fprintf(stderr, "[jnative] %s\n", why);
    DisposeErrorMessage(why);
    return 0;
}

static int by_code(const void *a, const void *b) {
    uintptr_t x = ((const Function *)a)->code, y = ((const Function *)b)->code;
    return x < y ? -1 : x > y;
}

/* 0: not code of the JIT, 1: a helper there. */
static uintptr_t moved_code(uintptr_t pc) {
    for (Generation *g = __atomic_load_n(&newest, __ATOMIC_ACQUIRE); g; g = g->older) {
        if (pc < (uintptr_t)g->base || pc >= (uintptr_t)g->code_end) continue;
        size_t from = 0, to = g->function_count;
        while (from < to) {
            size_t mid = (from + to) / 2;
            if (g->functions[mid].code <= pc) from = mid + 1;
            else to = mid;
        }
        return from != 0 && g->functions[from - 1].origin ? g->functions[from - 1].origin : 1;
    }
    return 0;
}

static int catches(Ref function) {
    enum { INVOKE = 5 };
    for (Ref block = GetFirstBasicBlock(function); block; block = GetNextBasicBlock(block)) {
        if (GetInstructionOpcode(GetBasicBlockTerminator(block)) == INVOKE) return 1;
    }
    return 0;
}

/* Lines ";owner METHOD OTHER" before the IR: a new method and one of the same class that the image has. */
static uintptr_t origin_of(const char *name, const char *line, const char *end) {
    size_t length = strlen(name);
    while (end - line > 7 && !memcmp(line, ";owner ", 7)) {
        const char *stop = memchr(line, '\n', (size_t)(end - line));
        if (!stop) break;
        line += 7;
        if ((size_t)(stop - line) > length && !memcmp(line, name, length) && line[length] == ' ') {
            line += length + 1;
            for (size_t m = 0; m < METHOD_COUNT; m++) {
                if (strlen(methods[m]) == (size_t)(stop - line) && !memcmp(methods[m], line, (size_t)(stop - line))) return code_of(jn_app_methods[m]);
            }
        }
        line = stop + 1;
    }
    return 0;
}

static int install(const unsigned char *ir, size_t size) {
    missing[0] = 0;
    Generation *g = calloc(1, sizeof(*g));
    char **names = NULL;
    size_t count = 0;
    int ok = 0;
    if (!g) return 0;
    Ref context = ContextCreate(), module = NULL, engine = NULL;
    Ref buffer = CreateMemoryBufferWithMemoryRangeCopy((const char *)ir, size, "application");
    char *message = NULL;
    if (ParseIRInContext(context, buffer, &module, &message)) goto done;
    if (VerifyModule(module, 2, &message)) goto done;
    DisposeMessage(message);
    message = NULL;
    if (!bind_imports(module, context, 0) || !bind_imports(module, context, 1) || !optimize(module, context)) goto done;

    for (Ref f = GetFirstFunction(module); f; f = GetNextFunction(f)) count += !IsDeclaration(f);
    names = calloc(count + 1, sizeof(*names));
    g->functions = calloc(count + 1, sizeof(*g->functions));
    if (!names || !g->functions || !reserve(g, 2 * size + (1 << 20))) goto done;
    count = 0;
    for (Ref f = GetFirstFunction(module); f; f = GetNextFunction(f)) {
        size_t length;
        if (IsDeclaration(f)) continue;
        if (!(names[count] = strdup(GetValueName2(f, &length)))) goto done;
        g->functions[count++].handles = catches(f);
        /* One section for all: a second one would have its own unwind table. */
        RemoveEnumAttributeAtIndex(f, (unsigned)-1, GetEnumAttributeKindForName("cold", 4));
        RemoveEnumAttributeAtIndex(f, (unsigned)-1, GetEnumAttributeKindForName("hot", 3));
    }

    Options options;
    InitializeMCJITCompilerOptions(&options, sizeof(options));
    options.level = 3;
    options.code_model = g->code_model;
    options.no_frame_pointer_elimination = 1; /* Otherwise it takes the frame pointers from all methods, and stack walks skip callers. */
    options.memory = CreateSimpleMCJITMemoryManager(g, allocate_code, allocate_data, make_executable, keep_memory);
    int failed = CreateMCJITCompilerForModule(&engine, module, &options, sizeof(options), &message);
    module = NULL; /* The engine builder takes ownership even on failure. */
    if (failed) goto done;
    for (size_t i = 0; i < METHOD_COUNT; i++) {
        g->targets[i] = (void *)(uintptr_t)GetFunctionAddress(engine, methods[i]);
        if (!g->targets[i]) goto done;
    }
    for (size_t i = 0; i < count; i++) {
        g->functions[i].code = code_of((void *)(uintptr_t)GetFunctionAddress(engine, names[i]));
        for (size_t m = 0; m < METHOD_COUNT; m++) {
            if (code_of(g->targets[m]) == g->functions[i].code) g->functions[i].origin = code_of(jn_app_methods[m]);
        }
        if (!g->functions[i].origin) g->functions[i].origin = origin_of(names[i], (const char *)ir, (const char *)ir + size);
    }
    g->function_count = count;
    qsort(g->functions, count, sizeof(*g->functions), by_code);
    /* It takes its unwind tables with it, so they are registered again; nobody runs the code yet. */
    DisposeExecutionEngine(engine);
    engine = NULL;
    if (!register_unwind(g)) goto done;
    g->older = newest;
    __atomic_store_n(&newest, g, __ATOMIC_RELEASE);
    __atomic_store_n(&__jnative_moved_code, moved_code, __ATOMIC_RELEASE);
    __atomic_store_n(&jn_app_targets, g->targets, __ATOMIC_RELEASE);
    ok = 1;
done:
    if (message) {
        fprintf(stderr, "[jnative] %s\n", message);
        DisposeMessage(message);
    }
    if (engine) DisposeExecutionEngine(engine);
    if (module) DisposeModule(module);
    ContextDispose(context);
    for (size_t i = 0; i < count; i++) free(names[i]);
    free(names);
    if (!ok) discard(g);
    return ok;
}

/* A patch is the id of the build and the new IR; the id alone goes back to the built program. */
static int install_patch(const unsigned char *patch, size_t size) {
    size_t header = sizeof(JN_BUILD) - 1;
    if (size < header || memcmp(patch, JN_BUILD, header)) return 0;
    return size == header ? install(application, sizeof(application)) : install(patch + header, size - header);
}

#define PATCH_LIMIT (128u << 20)

static char *answer(int ok) {
    static char text[sizeof(missing) + 64];
    if (ok) return "OK application methods installed\n";
    if (!missing[0]) return "ERROR the patch is for another build or its code is not valid; see the log of the program\n";
    snprintf(text, sizeof(text), "ERROR the program does not contain%s\n", missing);
    missing[0] = 0;
    return text;
}

/* ---------------------------------------------------------------- delivery */

#ifdef _WIN32
typedef HANDLE Channel;
#define NO_CHANNEL INVALID_HANDLE_VALUE

static HANDLE open_channel(void) {
    PSECURITY_DESCRIPTOR sd = NULL;
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(
            L"D:P(A;;GA;;;OW)", SDDL_REVISION_1, &sd, NULL)) return INVALID_HANDLE_VALUE;
    SECURITY_ATTRIBUTES security = {sizeof(security), sd, FALSE};
    HANDLE pipe = CreateNamedPipeA("\\\\.\\pipe\\jnative-" JN_BUILD,
        PIPE_ACCESS_DUPLEX | FILE_FLAG_FIRST_PIPE_INSTANCE, PIPE_REJECT_REMOTE_CLIENTS | PIPE_NOWAIT,
        1, 4096, 65536, 0, &security);
    LocalFree(sd);
    if (pipe == INVALID_HANDLE_VALUE) fprintf(stderr, "[jnative] cannot open the reload pipe: %lu\n", GetLastError());
    return pipe;
}

static int client_waits(HANDLE pipe) {
    return ConnectNamedPipe(pipe, NULL) || GetLastError() == ERROR_PIPE_CONNECTED;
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

static int serve(HANDLE pipe) {
    DWORD mode = PIPE_WAIT, size, written;
    unsigned char *patch = NULL;
    int ok = SetNamedPipeHandleState(pipe, &mode, NULL, NULL) && receive(pipe, &size, sizeof(size))
        && size <= PATCH_LIMIT && (patch = malloc(size)) && receive(pipe, patch, size) && install_patch(patch, size);
    free(patch);
    char *text = answer(ok);
    WriteFile(pipe, text, (DWORD)strlen(text), &written, NULL);
    FlushFileBuffers(pipe);
    DisconnectNamedPipe(pipe);
    mode = PIPE_NOWAIT;
    SetNamedPipeHandleState(pipe, &mode, NULL, NULL);
    return ok;
}

static void pause_worker(void) { Sleep(100); }
#else
typedef int Channel;
#define NO_CHANNEL (-1)
static struct sockaddr_un address = {.sun_family = AF_UNIX};

static void remove_socket(void) { unlink(address.sun_path); }

static int open_channel(void) {
    const char *path = getenv("JN_RELOAD_SOCKET");
    struct stat st;
    if (path && !strncmp(path, "unix:", 5)) path += 5;
    int n = path && *path ? snprintf(address.sun_path, sizeof(address.sun_path), "%s", path)
        : snprintf(address.sun_path, sizeof(address.sun_path), "/tmp/jnative-%d.sock", (int)getpid());
    if (n >= (int)sizeof(address.sun_path)) {
        fprintf(stderr, "[jnative] JN_RELOAD_SOCKET is too long\n");
        return -1;
    }
    if (lstat(address.sun_path, &st) == 0 && S_ISSOCK(st.st_mode) && st.st_uid == geteuid()) unlink(address.sun_path);
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd >= 0) {
        fcntl(fd, F_SETFD, FD_CLOEXEC);
        fchmod(fd, 0600);
    }
    if (fd < 0 || bind(fd, (struct sockaddr *)&address, sizeof(address)) != 0 || chmod(address.sun_path, 0600) != 0
        || listen(fd, 4) != 0) {
        fprintf(stderr, "[jnative] hot reload: cannot listen on %s: %s\n", address.sun_path, strerror(errno));
        if (fd >= 0) close(fd);
        return -1;
    }
    atexit(remove_socket);
    return fd;
}

static int client_waits(int listener) {
    struct pollfd p = {listener, POLLIN, 0};
    return poll(&p, 1, 0) > 0;
}

static int receive(int fd, void *data, size_t size) {
    while (size) {
        ssize_t n = read(fd, data, size);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return 0;
        data = (char *)data + n;
        size -= (size_t)n;
    }
    return 1;
}

/* A patch is code: only the user of the program and root may send one. */
static int trusted(int fd) {
#ifdef __linux__
    struct ucred peer;
    socklen_t n = sizeof(peer);
    return getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &peer, &n) == 0 && (peer.uid == geteuid() || peer.uid == 0);
#else
    uid_t user;
    gid_t group;
    return getpeereid(fd, &user, &group) == 0 && (user == geteuid() || user == 0);
#endif
}

static int serve(int listener) {
    int fd = accept(listener, NULL, NULL), ok = 0;
    if (fd < 0) return 0;
    struct timeval wait = {30, 0};
    fcntl(fd, F_SETFD, FD_CLOEXEC);
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &wait, sizeof(wait));
    unsigned char head[8], *patch = NULL;
    if (trusted(fd) && receive(fd, head, sizeof(head))) {
        uint64_t size = 0;
        for (int i = 7; i >= 0; i--) size = size << 8 | head[i];
        ok = size <= PATCH_LIMIT && (patch = malloc((size_t)size + 1)) && receive(fd, patch, (size_t)size)
            && install_patch(patch, (size_t)size);
        free(patch);
        char *text = answer(ok);
        for (size_t left = strlen(text); left > 0;) {
            ssize_t n = write(fd, text, left);
            if (n <= 0) break;
            text += n;
            left -= (size_t)n;
        }
    }
    close(fd);
    return ok;
}

static void pause_worker(void) {
    struct timespec pause = {0, 100000000};
    nanosleep(&pause, NULL);
}
#endif

/* ---------------------------------------------------------------- worker */

static int wants_reload(void) {
    const char *mode = getenv("JN_RELOAD");
    return sizeof(JN_BUILD) > 1 && mode && !_stricmp(mode, "on");
}

static int is_busy(void) {
    for (size_t i = 0; i < METHOD_COUNT; i++) {
        if (__atomic_load_n(&jn_app_counts[i], __ATOMIC_RELAXED) >= JN_CALLS_UNTIL_JIT) return 1;
    }
    return 0;
}

/* At exit, the cleanup of LLVM would destroy what the worker still uses. Windows ends the worker first. */
#ifdef __linux__
static __thread int in_llvm;

int __cxa_atexit(void (*function)(void *), void *argument, void *library) {
    static int (*next)(void (*)(void *), void *, void *);
    if (in_llvm) return 0;
    if (!next) next = (int (*)(void (*)(void *), void *, void *))dlsym(RTLD_NEXT, "__cxa_atexit");
    return next(function, argument, library);
}

static void enter_llvm(void) { in_llvm = 1; }
static void leave_llvm(void) { in_llvm = 0; }
#elif defined(__APPLE__)
/* Libraries always get the __cxa_atexit of the system there, so the exit waits. LLVM can exit from the worker itself. */
static pthread_mutex_t compiling = PTHREAD_RECURSIVE_MUTEX_INITIALIZER;

static void wait_for_llvm(void) { pthread_mutex_lock(&compiling); }
static void enter_llvm(void) { pthread_mutex_lock(&compiling); }
static void leave_llvm(void) {
    atexit(wait_for_llvm); /* the newest handler runs first */
    pthread_mutex_unlock(&compiling);
}
#else
static void enter_llvm(void) {}
static void leave_llvm(void) {}
#endif

static void work(int jit) {
    const char *log = getenv("JN_JIT_LOG");
    Channel channel = wants_reload() ? open_channel() : NO_CHANNEL;
    if (channel != NO_CHANNEL) fprintf(stderr, "[jnative] hot reload ready\n");
    int ready = 0;
    while (jit || channel != NO_CHANNEL) {
        pause_worker();
        int connected = channel != NO_CHANNEL && client_waits(channel);
        if (!connected && (!jit || !is_busy())) continue;
        if (!ready) {
            enter_llvm();
            ready = load_llvm();
            leave_llvm();
        }
        if (!ready) {
            /* Many machines have none, and nobody asked for it. */
            if (connected || getenv("JN_JIT")) fprintf(stderr, "[jnative] no LLVM library found; the program keeps its built code\n");
            break;
        }
        enter_llvm();
        if (connected) {
            if (serve(channel)) jit = 0;
        } else {
            int ok = install(application, sizeof(application));
            if (!ok || (log && atoi(log) > 0)) {
                fprintf(stderr, "[jnative] JIT %s (%zu methods)%s%s\n", ok ? "installed" : "failed", METHOD_COUNT,
                    missing[0] ? "; the program does not contain" : "", missing);
            }
            jit = 0;
        }
        leave_llvm();
    }
#ifdef _WIN32
    if (channel != NO_CHANNEL) CloseHandle(channel);
#else
    if (channel != NO_CHANNEL) close(channel);
#endif
}

#ifdef _WIN32
static DWORD WINAPI worker(void *jit) {
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
    work((int)(uintptr_t)jit);
    return 0;
}

static int start_worker(int jit) {
    HANDLE thread = CreateThread(NULL, 8 << 20, worker, (void *)(uintptr_t)jit, STACK_SIZE_PARAM_IS_A_RESERVATION, NULL);
    if (thread) CloseHandle(thread);
    return thread != NULL;
}
#else
static void *worker(void *jit) {
#ifdef __linux__
    setpriority(PRIO_PROCESS, (id_t)syscall(SYS_gettid), 5);
#elif defined(__APPLE__)
    pthread_set_qos_class_self_np(QOS_CLASS_UTILITY, 0);
#endif
    work((int)(uintptr_t)jit);
    return NULL;
}

static int start_worker(int jit) {
    sigset_t all, before;
    pthread_attr_t attributes;
    pthread_t thread;
    pthread_attr_init(&attributes);
    pthread_attr_setdetachstate(&attributes, PTHREAD_CREATE_DETACHED);
    pthread_attr_setstacksize(&attributes, 8 << 20);
    /* Signals belong to the program. */
    sigfillset(&all);
    pthread_sigmask(SIG_SETMASK, &all, &before);
    int error = pthread_create(&thread, &attributes, worker, (void *)(uintptr_t)jit);
    pthread_sigmask(SIG_SETMASK, &before, NULL);
    pthread_attr_destroy(&attributes);
    return error == 0;
}
#endif

__attribute__((constructor)) static void start_hot_code(void) {
    const char *mode = getenv("JN_JIT");
    int jit = !mode || !*mode || !_stricmp(mode, "on");
    if ((jit || wants_reload()) && !start_worker(jit)) fprintf(stderr, "[jnative] cannot start the JIT worker\n");
}
