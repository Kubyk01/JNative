/* What the JIT and hot reload need from Windows. */

#include <aclapi.h>
#include <psapi.h>
#include <sddl.h>
#include <winternl.h>

#define PROT_READ  1
#define PROT_WRITE 2
#define PROT_EXEC  4

extern IMAGE_DOS_HEADER __ImageBase;
extern ULONG _tls_index;

/* Behind the image, where calls and compressed references reach it. Not inside: there Windows
 * only finds the unwind table of the image. */
static char* jn_code_arena;

#define JN_PAGE ((uintptr_t)4096)

static int jn_arena_open(void) {
    if (jn_code_arena != NULL) return 1;
    const IMAGE_NT_HEADERS* nt = (const IMAGE_NT_HEADERS*)((const char*)&__ImageBase + __ImageBase.e_lfanew);
    uintptr_t base = (uintptr_t)&__ImageBase, at = base + nt->OptionalHeader.SizeOfImage;
    for (at = (at + 0xfffff) & ~(uintptr_t)0xfffff; at + JN_CODE_ARENA_SIZE - base < 0x7fff0000u && at + JN_CODE_ARENA_SIZE <= INT32_MAX; at += 0x100000) {
        jn_code_arena = VirtualAlloc((void*)at, JN_CODE_ARENA_SIZE, MEM_RESERVE, PAGE_READWRITE);
        if (jn_code_arena != NULL) return 1;
    }
    return 0;
}

/* Memory that is committed counts at once, so it comes in small steps from both ends of the arena. */
static int jn_arena_commit(void* at, size_t size) {
    static uint8_t have[JN_CODE_ARENA_SIZE >> 20];
    if (size == 0) return 1;
    size_t from = (size_t)((char*)at - jn_code_arena) >> 20, to = ((size_t)((char*)at - jn_code_arena) + size - 1) >> 20;
    for (; from <= to; from++) {
        if (have[from]) continue;
        if (VirtualAlloc(jn_code_arena + (from << 20), 1 << 20, MEM_COMMIT, PAGE_READWRITE) == NULL) return 0;
        have[from] = 1;
    }
    return 1;
}

static int jn_code_protect(void* at, size_t size, int prot) {
    DWORD before, now = prot & PROT_EXEC ? (prot & PROT_WRITE ? PAGE_EXECUTE_READWRITE : PAGE_EXECUTE_READ)
                                         : prot & PROT_WRITE ? PAGE_READWRITE : PAGE_READONLY;
    if (size == 0 || !VirtualProtect(at, size, now, &before)) {
        errno = size == 0 ? 0 : EACCES;
        return size == 0;
    }
    if (prot == (PROT_READ | PROT_EXEC)) FlushInstructionCache(GetCurrentProcess(), at, size);
    return 1;
}

static void jn_code_sync_start(void) {}
static void jn_code_sync(void) { FlushProcessWriteBuffers(); }

/* Unlocking pages that are not locked takes them out of the working set. */
static void jn_pages_drop(const void* at, size_t size) { VirtualUnlock((void*)at, size); }

static void jn_pages_huge(void* at, size_t size) { (void)at; (void)size; }    /* need a right that users do not have */

static int  jn_pages_open(void) { return 0; }
static void jn_pages_close(int pages) { (void)pages; }

static int jn_pages_present(int pages, uint64_t first, size_t count, uint8_t* present) {
    (void)pages;
    PSAPI_WORKING_SET_EX_INFORMATION* info = calloc(count + 1, sizeof(*info));
    if (info == NULL) return 0;
    for (size_t i = 0; i < count; i++) info[i].VirtualAddress = (void*)(uintptr_t)((first + i) << 12);
    int ok = K32QueryWorkingSetEx(GetCurrentProcess(), info, (DWORD)(count * sizeof(*info)));
    /* Others were not used lately. Their calls keep going through the entries. */
    for (size_t i = 0; ok && i < count; i++) present[i] = info[i].VirtualAttributes.Valid;
    free(info);
    return ok;
}

static DWORD WINAPI jn_service_enter(void* body) {
    ((void* (*)(void*))body)(NULL);
    return 0;
}

static int jn_service_thread(void* (*body)(void*)) {
    HANDLE thread = CreateThread(NULL, 16u << 20, jn_service_enter, (void*)body, STACK_SIZE_PARAM_IS_A_RESERVATION, NULL);
    if (thread != NULL) CloseHandle(thread);
    return thread != NULL;
}

static DWORD jn_own_tid(void) { return GetCurrentThreadId(); }

static void jn_thread_name(const char* name) {
    wchar_t wide[32];
    HRESULT (WINAPI *set)(HANDLE, PCWSTR) = (HRESULT (WINAPI*)(HANDLE, PCWSTR))GetProcAddress(GetModuleHandleW(L"kernel32"), "SetThreadDescription");
    if (set != NULL && MultiByteToWideChar(CP_UTF8, 0, name, -1, wide, 32) > 0) set(GetCurrentThread(), wide);
}

static void jn_thread_nice(int nice) {
    SetThreadPriority(GetCurrentThread(), nice >= 15 ? THREAD_PRIORITY_LOWEST : nice > 0 ? THREAD_PRIORITY_BELOW_NORMAL
                                          : nice < 0 ? THREAD_PRIORITY_ABOVE_NORMAL : THREAD_PRIORITY_NORMAL);
}

static char* jn_thread_block(const NT_TIB* tib) {
    char** blocks = *(char***)((char*)tib + (sizeof(void*) == 8 ? 0x58 : 0x2c));
    return blocks != NULL ? blocks[_tls_index] : NULL;
}

/* Where a thread-local variable lies in the block of its thread. */
static int64_t jn_thread_offset(const void* at) { return (const char*)at - jn_thread_block((const NT_TIB*)NtCurrentTeb()); }

static uintptr_t jn_thread_top(void) { return (uintptr_t)((const NT_TIB*)NtCurrentTeb())->StackBase; }

static uint64_t jn_jit_now(void) {
    static LARGE_INTEGER frequency;
    LARGE_INTEGER now;
    if (frequency.QuadPart == 0) QueryPerformanceFrequency(&frequency);
    QueryPerformanceCounter(&now);
    uint64_t f = (uint64_t)frequency.QuadPart, n = (uint64_t)now.QuadPart;
    return n / f * 1000000000u + n % f * 1000000000u / f;
}

static uint64_t jn_process_work(void) {
    FILETIME created, ended, kernel, user;
    if (!GetProcessTimes(GetCurrentProcess(), &created, &ended, &kernel, &user)) return 0;
    return 100 * (((uint64_t)kernel.dwHighDateTime << 32 | kernel.dwLowDateTime) + ((uint64_t)user.dwHighDateTime << 32 | user.dwLowDateTime));
}

static void jn_jit_sleep(uint64_t ns) { Sleep((DWORD)((ns + 999999) / 1000000)); }

static int jn_processors(void) {
    DWORD_PTR mine, all;
    SYSTEM_INFO info;
    if (GetProcessAffinityMask(GetCurrentProcess(), &mine, &all) && mine != 0) return __builtin_popcountll(mine);
    GetSystemInfo(&info);
    return (int)info.dwNumberOfProcessors;
}

/* ---------------------------------------------------------------- files that hold code */

typedef struct { int64_t seconds, rest; } JnFileTime;

static wchar_t* jn_wide_path(const char* path) {
    int n = MultiByteToWideChar(CP_UTF8, 0, path, -1, NULL, 0);
    wchar_t* wide = n > 0 ? malloc((size_t)n * sizeof(wchar_t)) : NULL;
    if (wide != NULL) MultiByteToWideChar(CP_UTF8, 0, path, -1, wide, n);
    return wide;
}

/* Only the user of the program, administrators and the system can change the file. */
static int jn_file_is_private(HANDLE file) {
    PSID owner = NULL;
    PACL list = NULL;
    PSECURITY_DESCRIPTOR all = NULL;
    HANDLE token = NULL;
    BYTE user[256], system[SECURITY_MAX_SID_SIZE], administrators[SECURITY_MAX_SID_SIZE], holder[SECURITY_MAX_SID_SIZE];
    DWORD n = sizeof(user), a = sizeof(system), b = sizeof(administrators), c = sizeof(holder);
    int ok = GetSecurityInfo(file, SE_FILE_OBJECT, OWNER_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION, &owner, NULL, &list, NULL, &all) == ERROR_SUCCESS
        && list != NULL && OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)
        && GetTokenInformation(token, TokenUser, user, n, &n)
        && CreateWellKnownSid(WinLocalSystemSid, NULL, system, &a)
        && CreateWellKnownSid(WinBuiltinAdministratorsSid, NULL, administrators, &b)
        && CreateWellKnownSid(WinCreatorOwnerRightsSid, NULL, holder, &c);    /* whoever owns the file, and the owner is checked */
    PSID me = ok ? ((TOKEN_USER*)user)->User.Sid : NULL;
    ok = ok && (EqualSid(owner, me) || EqualSid(owner, system) || EqualSid(owner, administrators));
    const ACCESS_MASK change = FILE_WRITE_DATA | FILE_APPEND_DATA | DELETE | WRITE_DAC | WRITE_OWNER | GENERIC_WRITE | GENERIC_ALL;
    for (DWORD i = 0; ok && i < list->AceCount; i++) {
        ACCESS_ALLOWED_ACE* entry;
        if (!GetAce(list, i, (void**)&entry)) ok = 0;
        else if (entry->Header.AceType == ACCESS_DENIED_ACE_TYPE || (entry->Header.AceFlags & INHERIT_ONLY_ACE)) continue;
        else if (entry->Header.AceType != ACCESS_ALLOWED_ACE_TYPE) ok = 0;
        else if (entry->Mask & change) ok = EqualSid(&entry->SidStart, me) || EqualSid(&entry->SidStart, system)
            || EqualSid(&entry->SidStart, administrators) || EqualSid(&entry->SidStart, holder);
    }
    if (token != NULL) CloseHandle(token);
    if (all != NULL) LocalFree(all);
    return ok;
}

/* The content of a file, or NULL. It becomes code of the process, so nobody else may be able to write it:
 * then *size is 1. changed: only if the file is not the one of that time, which it updates. */
static char* jn_private_file(const char* path, size_t limit, size_t* size, JnFileTime* changed) {
    *size = 0;
    wchar_t* wide = jn_wide_path(path);
    HANDLE file = wide == NULL ? INVALID_HANDLE_VALUE
        : CreateFileW(wide, GENERIC_READ | READ_CONTROL, FILE_SHARE_READ, NULL, OPEN_EXISTING, changed == NULL ? FILE_FLAG_OPEN_REPARSE_POINT : 0, NULL);
    free(wide);
    if (file == INVALID_HANDLE_VALUE) return NULL;
    BY_HANDLE_FILE_INFORMATION info;
    char* data = NULL;
    if (GetFileInformationByHandle(file, &info) && !(info.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT))) {
        uint64_t want = (uint64_t)info.nFileSizeHigh << 32 | info.nFileSizeLow;
        JnFileTime time = {info.ftLastWriteTime.dwHighDateTime, info.ftLastWriteTime.dwLowDateTime};
        if (want > 0 && want <= limit && want <= INT32_MAX && (changed == NULL || changed->seconds != time.seconds || changed->rest != time.rest)) {
            if (changed != NULL) *changed = time;
            DWORD got = 0;
            if (!jn_file_is_private(file)) *size = 1;
            else if ((data = malloc((size_t)want)) != NULL && ReadFile(file, data, (DWORD)want, &got, NULL) && got == want) *size = (size_t)want;
            else {
                free(data);
                data = NULL;
            }
        }
    }
    CloseHandle(file);
    return data;
}

static void jn_directory_make(const char* path) {
    wchar_t* wide = jn_wide_path(path);
    if (wide != NULL) CreateDirectoryW(wide, NULL);
    free(wide);
}

static void jn_directory_each(const char* path, void (*found)(const char* file)) {
    char file[2048];
    snprintf(file, sizeof(file), "%s/*", path);
    wchar_t* wide = jn_wide_path(file);
    WIN32_FIND_DATAW entry;
    HANDLE dir = wide != NULL ? FindFirstFileW(wide, &entry) : INVALID_HANDLE_VALUE;
    free(wide);
    if (dir == INVALID_HANDLE_VALUE) return;
    do {
        char name[1024];
        if (WideCharToMultiByte(CP_UTF8, 0, entry.cFileName, -1, name, sizeof(name), NULL, NULL) > 0
            && snprintf(file, sizeof(file), "%s/%s", path, name) < (int)sizeof(file)) found(file);
    } while (FindNextFileW(dir, &entry));
    FindClose(dir);
}

/* All parts, or no file at all. */
static int jn_file_write(const char* path, const char* const* parts, const size_t* sizes, int count) {
    char temporary[2048];
    snprintf(temporary, sizeof(temporary), "%s.%lu", path, GetCurrentProcessId());
    wchar_t *from = jn_wide_path(temporary), *to = jn_wide_path(path);
    /* Whoever may write the folder must not get rights on the file with it. */
    PSECURITY_DESCRIPTOR sd = NULL;
    ConvertStringSecurityDescriptorToSecurityDescriptorW(L"D:P(A;;FA;;;OW)(A;;FA;;;SY)(A;;FA;;;BA)", SDDL_REVISION_1, &sd, NULL);
    SECURITY_ATTRIBUTES security = {sizeof(security), sd, FALSE};
    HANDLE file = from != NULL && to != NULL && sd != NULL ? CreateFileW(from, GENERIC_WRITE, 0, &security, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL)
                                                          : INVALID_HANDLE_VALUE;
    int ok = file != INVALID_HANDLE_VALUE;
    for (int i = 0; ok && i < count; i++) {
        DWORD n = 0;
        ok = sizes[i] <= INT32_MAX && WriteFile(file, parts[i], (DWORD)sizes[i], &n, NULL) && n == sizes[i];
    }
    if (file != INVALID_HANDLE_VALUE) CloseHandle(file);
    ok = ok && MoveFileExW(from, to, MOVEFILE_REPLACE_EXISTING);
    if (!ok && file != INVALID_HANDLE_VALUE) DeleteFileW(from);
    if (!ok) errno = EACCES;
    if (sd != NULL) LocalFree(sd);
    free(from);
    free(to);
    return ok;
}
