/* Replacing the code of running functions: symbols of the image, the code arena, a loader for
 * relocatable objects and the jump at a function's entry. Used by the JIT and by hot reload. */

#include "jnative_runtime/jit/llvm.h"

#include <elf.h>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>

/* ---------------------------------------------------------------- symbols of the running image */

static const char*      jn_exe;
static size_t           jn_exe_size;
static const Elf64_Sym* jn_syms;
static const char*      jn_sym_names;
static uint32_t         jn_sym_count;
static uint32_t*        jn_sym_index;      /* open addressing by name, symbol number + 1 */
static uint32_t         jn_sym_mask;
static uint32_t*        jn_sym_files;      /* FILE symbols: each starts the local symbols of one unit */
static uint32_t*        jn_sym_file_names; /* hash of the name of each */
static uint32_t         jn_sym_file_count;
static uint32_t*        jn_sym_functions;  /* by address */
static uint32_t         jn_sym_function_count;
static uint32_t*        jn_sym_classes;    /* addresses of vtable_* */
static uint32_t         jn_sym_class_count;
static uint32_t*        jn_sym_tables;     /* vtable_* and itable_*: where calls find their functions */
static uint32_t         jn_sym_table_count;
static uintptr_t        jn_relro_from, jn_relro_to;
static uintptr_t        jn_rodata_from = UINTPTR_MAX, jn_rodata_to;    /* tables that nobody may write */
static int64_t          jn_tls_end;
static char             jn_build_id[41];

static uint64_t jn_name_hash(const char* name, size_t n) {
    uint64_t h = 0xcbf29ce484222325ull;
    for (size_t i = 0; i < n; i++) h = (h ^ (unsigned char)name[i]) * 0x100000001b3ull;
    return h;
}

/* ThinLTO appends ".llvm.<hash>" to a static name that other units refer to, the linker "@<version>"
 * to a variable of a shared library that it copied into the program. */
static size_t jn_name_length(const char* name) {
    const char* suffix = strstr(name, ".llvm.");
    if (suffix == NULL) suffix = strchr(name, '@');
    return suffix != NULL && suffix != name ? (size_t)(suffix - name) : strlen(name);
}

static const char* jn_sym_name(uint32_t i) { return jn_sym_names + jn_syms[i].st_name; }

static int jn_compare_functions(const void* a, const void* b) {
    const Elf64_Sym* x = &jn_syms[*(const uint32_t*)a];
    const Elf64_Sym* y = &jn_syms[*(const uint32_t*)b];
    if (x->st_value != y->st_value) return x->st_value < y->st_value ? -1 : 1;
    /* An exported name wins over a local alias of the same address. */
    return (int)ELF64_ST_BIND(y->st_info) - (int)ELF64_ST_BIND(x->st_info);
}

static int jn_symbols_map(void) {
    int fd = open("/proc/self/exe", O_RDONLY | O_CLOEXEC);
    struct stat st;
    if (fd < 0) return 0;
    if (fstat(fd, &st) == 0 && st.st_size > (off_t)sizeof(Elf64_Ehdr)) {
        void* map = mmap(NULL, (size_t)st.st_size, PROT_READ, MAP_PRIVATE, fd, 0);
        if (map != MAP_FAILED) {
            jn_exe = map;
            jn_exe_size = (size_t)st.st_size;
        }
    }
    close(fd);
    if (jn_exe == NULL) return 0;
    const Elf64_Ehdr* eh = (const Elf64_Ehdr*)jn_exe;
    if (eh->e_type != ET_EXEC || eh->e_shoff + (uint64_t)eh->e_shnum * sizeof(Elf64_Shdr) > jn_exe_size) return 0;
    const Elf64_Phdr* ph = (const Elf64_Phdr*)(jn_exe + eh->e_phoff);
    for (int i = 0; i < eh->e_phnum; i++) {
        if (ph[i].p_type == PT_GNU_RELRO) {
            jn_relro_from = ph[i].p_vaddr;
            jn_relro_to = ph[i].p_vaddr + ph[i].p_memsz;
        }
        if (ph[i].p_type != PT_TLS) continue;
        uint64_t align = ph[i].p_align ? ph[i].p_align : 1;
        jn_tls_end = (int64_t)((ph[i].p_memsz + align - 1) / align * align);
    }
    const Elf64_Shdr* sh = (const Elf64_Shdr*)(jn_exe + eh->e_shoff);
    for (int i = 0; i < eh->e_shnum; i++) {
        if (sh[i].sh_type == SHT_SYMTAB) {
            jn_syms = (const Elf64_Sym*)(jn_exe + sh[i].sh_offset);
            jn_sym_count = (uint32_t)(sh[i].sh_size / sizeof(Elf64_Sym));
            jn_sym_names = jn_exe + sh[sh[i].sh_link].sh_offset;
        } else if (sh[i].sh_type == SHT_NOTE) {
            const Elf64_Nhdr* note = (const Elf64_Nhdr*)(jn_exe + sh[i].sh_offset);
            if (note->n_type != NT_GNU_BUILD_ID || note->n_descsz > 20 || note->n_namesz != 4) continue;
            const unsigned char* id = (const unsigned char*)(note + 1) + 4;
            for (uint32_t k = 0; k < note->n_descsz; k++) snprintf(jn_build_id + 2 * k, 3, "%02x", id[k]);
        }
    }
    return jn_syms != NULL;
}

/* The names alone can take more memory than the program: read pages go back to the file cache. */
static void jn_symbols_drop(void) { madvise((void*)jn_exe, jn_exe_size, MADV_DONTNEED); }

#define JN_SYMBOL_STEP 65536
#define JN_SYMBOL_LOOKUPS 256    /* each one can bring in several blocks of 64 KB */

/* A variable or function that other units could use, although the linker made it local. */
static int jn_sym_shared(const Elf64_Sym* s) {
    return ELF64_ST_BIND(s->st_info) != STB_LOCAL || ELF64_ST_VISIBILITY(s->st_other) == STV_HIDDEN;
}

/* Thousands of units have a static ".str.1": two of them already show that the name alone finds none. */
static void jn_sym_insert(uint32_t symbol, uint64_t hash, uint32_t* tags) {
    uint32_t slot = (uint32_t)hash & jn_sym_mask, same = 0;
    uint32_t tag = (uint32_t)(hash >> 32) + ELF64_ST_TYPE(jn_syms[symbol].st_info) * 0x9E3779B9u;
    for (; jn_sym_index[slot] != 0; slot = (slot + 1) & jn_sym_mask) same += tags[slot] == tag;
    if (same > 1 && !jn_sym_shared(&jn_syms[symbol])) return;
    jn_sym_index[slot] = symbol + 1;
    tags[slot] = tag;
}

static int jn_compare_addresses(const void* a, const void* b) {
    uint32_t x = *(const uint32_t*)a, y = *(const uint32_t*)b;
    return x < y ? -1 : x > y;
}

static int jn_sym_is_table(const char* name) {
    return strncmp(name, "vtable_", 7) == 0 || strncmp(name, "itable_", 7) == 0;
}

static int jn_symbols_load(void) {
    if (!jn_symbols_map()) return 0;
    const Elf64_Shdr* sections = (const Elf64_Shdr*)(jn_exe + ((const Elf64_Ehdr*)jn_exe)->e_shoff);
    uint32_t functions = 0, files = 0, classes = 0, tables = 0, cap = 1024;
    for (uint32_t i = 1; i < jn_sym_count; i++) {
        if (i % JN_SYMBOL_STEP == 0) jn_symbols_drop();
        int type = ELF64_ST_TYPE(jn_syms[i].st_info);
        functions += type == STT_FUNC && jn_syms[i].st_shndx != SHN_UNDEF;
        files += type == STT_FILE;
        classes += type == STT_OBJECT && strncmp(jn_sym_name(i), "vtable_", 7) == 0;
        tables += type == STT_OBJECT && jn_sym_is_table(jn_sym_name(i));
    }
    while (cap < jn_sym_count + jn_sym_count / 4) cap *= 2;
    jn_sym_index = calloc(cap, sizeof(uint32_t));
    jn_sym_functions = malloc((functions + 1) * sizeof(uint32_t));
    jn_sym_files = malloc((files + 1) * sizeof(uint32_t));
    jn_sym_file_names = malloc((files + 1) * sizeof(uint32_t));
    uint32_t* tags = calloc(cap, sizeof(uint32_t));
    jn_sym_classes = malloc((classes + 1) * sizeof(uint32_t));
    jn_sym_tables = malloc((tables + 1) * sizeof(uint32_t));
    if (!jn_sym_index || !jn_sym_functions || !jn_sym_files || !jn_sym_file_names || !jn_sym_classes || !jn_sym_tables || !tags) {
        free(tags);
        return 0;
    }
    jn_sym_mask = cap - 1;
    for (uint32_t i = 1; i < jn_sym_count; i++) {
        if (i % JN_SYMBOL_STEP == 0) jn_symbols_drop();
        const char* name = jn_sym_name(i);
        int type = ELF64_ST_TYPE(jn_syms[i].st_info);
        if (type == STT_FILE) {
            jn_sym_file_names[jn_sym_file_count] = (uint32_t)jn_name_hash(name, strlen(name));
            jn_sym_files[jn_sym_file_count++] = i;
            continue;
        }
        if (jn_syms[i].st_shndx == SHN_UNDEF || name[0] == '\0') continue;
        if (type == STT_FUNC) jn_sym_functions[jn_sym_function_count++] = i;
        if (type == STT_OBJECT && strncmp(name, "vtable_", 7) == 0 && strncmp(name, "vtable_methods_", 15) != 0) {
            jn_sym_classes[jn_sym_class_count++] = (uint32_t)jn_syms[i].st_value;
        }
        if (type == STT_OBJECT && jn_sym_is_table(name)) {
            jn_sym_tables[jn_sym_table_count++] = i;
            uintptr_t from = jn_syms[i].st_value, to = from + jn_syms[i].st_size;
            if (!(sections[jn_syms[i].st_shndx].sh_flags & SHF_WRITE)) {
                if (from < jn_rodata_from) jn_rodata_from = from;
                if (to > jn_rodata_to) jn_rodata_to = to;
            }
        }
        jn_sym_insert(i, jn_name_hash(name, jn_name_length(name)), tags);
    }
    free(tags);
    qsort(jn_sym_classes, jn_sym_class_count, sizeof(uint32_t), jn_compare_addresses);
    qsort(jn_sym_functions, jn_sym_function_count, sizeof(uint32_t), jn_compare_functions);
    uint32_t n = 0;
    for (uint32_t i = 0; i < jn_sym_function_count; i++) {
        if (n > 0 && jn_syms[jn_sym_functions[n - 1]].st_value == jn_syms[jn_sym_functions[i]].st_value) continue;
        jn_sym_functions[n++] = jn_sym_functions[i];
    }
    jn_sym_function_count = n;
    jn_symbols_drop();
    return 1;
}

/* Where the current code of a function is chosen. Hot reload may put a check in front of it. */
typedef struct {
    uint64_t site;         /* the jump that selects the version; 0: the entry itself */
    uint64_t base;         /* version of the program text; 0: the code behind the entry */
    uint32_t generation;   /* only threads of this generation or later get here */
} JnEntry;

static JnEntry* jn_entries;    /* by position in jn_sym_functions */

/* Functions and variables that hot reload added to the program. The first version stands for the name. */
typedef struct JnAdded {
    struct JnAdded* next;
    uint64_t        address;
    int             function;
    JnEntry         entry;
    char            name[];
} JnAdded;

static JnAdded* jn_added;

static JnAdded* jn_added_find(const char* name, int function) {
    for (JnAdded* a = __atomic_load_n(&jn_added, __ATOMIC_ACQUIRE); a != NULL; a = a->next) {
        if (a->function == function && strcmp(a->name, name) == 0) return a;
    }
    return NULL;
}

static uint64_t jn_added_address(const char* name, int function) {
    const JnAdded* a = jn_added_find(name, function);
    return a != NULL ? a->address : 0;
}

static int jn_sym_matches(uint32_t i, const char* name, size_t n, int want_type) {
    int type = ELF64_ST_TYPE(jn_syms[i].st_info);
    if (type != want_type && !(want_type == STT_OBJECT && type == STT_NOTYPE)) return 0;
    const char* other = jn_sym_name(i);
    return jn_syms[i].st_shndx != SHN_UNDEF && strncmp(other, name, n) == 0 && jn_name_length(other) == n;
}

/* The symbol table has the names of sources without their folders: two of the same name tell nothing apart. */
static uint32_t jn_sym_find_static(const char* name, const char* path, int want_type) {
    const char* file = path;
    for (const char* p = path; *p != '\0'; p++) if (*p == '/' || *p == '\\') file = p + 1;
    size_t n = strlen(name), files = 0;
    uint32_t key = (uint32_t)jn_name_hash(file, strlen(file)), found = 0;
    for (uint32_t f = 0; f < jn_sym_file_count; f++) {
        if (jn_sym_file_names[f] != key || strcmp(jn_sym_name(jn_sym_files[f]), file) != 0) continue;
        if (file != path && ++files > 1) return 0;
        uint32_t end = f + 1 < jn_sym_file_count ? jn_sym_files[f + 1] : jn_sym_count;
        for (uint32_t i = jn_sym_files[f] + 1; i < end && ELF64_ST_BIND(jn_syms[i].st_info) == STB_LOCAL; i++) {
            if (!jn_sym_matches(i, name, n, want_type)) continue;
            if (found != 0 && jn_syms[found].st_value != jn_syms[i].st_value) return 0;
            found = i;
        }
    }
    return found;
}

/* file != NULL finds the static symbol of that unit. Otherwise the name must stand for one symbol of the
 * program; one that stayed visible to other units wins over static ones.
 * 0 when missing or ambiguous: the linker may have split, shrunk or removed the variable. */
static uint32_t jn_sym_find(const char* name, const char* file, int want_type) {
    static uint32_t lookups;
    if (__atomic_add_fetch(&lookups, 1, __ATOMIC_RELAXED) % JN_SYMBOL_LOOKUPS == 0) jn_symbols_drop();
    if (file != NULL) return jn_sym_find_static(name, file, want_type);
    size_t n = strlen(name);
    uint32_t found = 0;
    int shared = 0, ambiguous = 0;
    for (uint32_t slot = (uint32_t)jn_name_hash(name, n) & jn_sym_mask; jn_sym_index[slot] != 0;
         slot = (slot + 1) & jn_sym_mask) {
        uint32_t i = jn_sym_index[slot] - 1;
        if (!jn_sym_matches(i, name, n, want_type)) continue;
        int visible = jn_sym_shared(&jn_syms[i]);
        if (visible < shared) continue;
        ambiguous = visible == shared && (ambiguous || (found != 0 && jn_syms[found].st_value != jn_syms[i].st_value));
        shared = visible;
        found = i;
    }
    return ambiguous ? 0 : found;
}

/* Only exported functions keep the calling convention of the source; the linker rewrites others. */
static uint64_t jn_function_address(const char* name) {
    uint32_t i = jn_sym_find(name, NULL, STT_FUNC);
    if (i != 0) {
        if (ELF64_ST_BIND(jn_syms[i].st_info) != STB_LOCAL) return jn_syms[i].st_value;
        /* libgcc's helpers are hidden, but never pass through the optimizer. */
        if (name[0] == '_' && name[1] == '_' && strncmp(name, "__jn", 4) != 0
            && ELF64_ST_VISIBILITY(jn_syms[i].st_other) == STV_HIDDEN) return jn_syms[i].st_value;
    }
    uint64_t added = jn_added_address(name, 1);
    return added != 0 ? added : (uint64_t)(uintptr_t)dlsym(RTLD_DEFAULT, name);
}

/* Position in jn_sym_functions, or -1. */
static int32_t jn_sym_at(uint64_t pc) {
    uint32_t lo = 0, hi = jn_sym_function_count;
    while (lo < hi) {
        uint32_t mid = (lo + hi) / 2;
        if (jn_syms[jn_sym_functions[mid]].st_value <= pc) lo = mid + 1; else hi = mid;
    }
    if (lo == 0) return -1;
    const Elf64_Sym* s = &jn_syms[jn_sym_functions[lo - 1]];
    return pc < s->st_value + (s->st_size ? s->st_size : 1) ? (int32_t)lo - 1 : -1;
}

static uint64_t jn_sym_address(int32_t position) { return jn_syms[jn_sym_functions[position]].st_value; }
static const char* jn_sym_function_name(int32_t position) { return jn_sym_name(jn_sym_functions[position]); }

/* ---------------------------------------------------------------- code arena */

/* Inside the image, so that calls and compressed references reach it like any other static data.
 * Code grows from the start, its data from the end. Nothing is ever freed: a frame may still use it. */
static char            jn_code_arena[JN_CODE_ARENA_SIZE] __attribute__((aligned(4096)));
static size_t          jn_code_limit = JN_CODE_ARENA_SIZE;
static size_t          jn_code_text;
static size_t          jn_code_data;
static pthread_mutex_t jn_code_lock = PTHREAD_MUTEX_INITIALIZER;
static int             jn_code_barrier;

/* What a range of the arena stands for: "origin" is the function of the image it replaces, or 0. The rarely
 * run blocks of a function lie apart from it, in a range named "<function>.cold". */
typedef struct {
    uint32_t    start;
    uint32_t    end;
    uint32_t    origin;
    int32_t     patch;
    const char* name;
} JnCodeRange;

#define JN_CODE_RANGES (1 << 20)
static JnCodeRange jn_code_ranges[JN_CODE_RANGES];
static uint32_t    jn_code_range_count;

typedef struct {
    uint64_t address;
    uint64_t size;
} JnFaultMap;

#define JN_CODE_FAULTMAPS 4096
static JnFaultMap jn_code_faultmaps[JN_CODE_FAULTMAPS];
static uint32_t   jn_code_faultmap_count;

static int jn_range_is_rest(const char* name) {
    size_t n = strlen(name);
    return n > 5 && memcmp(name + n - 5, ".cold", 5) == 0;
}

static int jn_in_arena(uintptr_t pc) {
    return pc - (uintptr_t)jn_code_arena < JN_CODE_ARENA_SIZE;
}

/* Safe in signal handlers: ranges are only appended, in ascending order. */
static const JnCodeRange* jn_code_range(uintptr_t pc) {
    uint32_t lo = 0, hi = __atomic_load_n(&jn_code_range_count, __ATOMIC_ACQUIRE);
    uint32_t n = hi;
    while (lo < hi) {
        uint32_t mid = (lo + hi) / 2;
        if (jn_code_ranges[mid].start <= pc) lo = mid + 1; else hi = mid;
    }
    return lo == 0 || lo > n || pc >= jn_code_ranges[lo - 1].end ? NULL : &jn_code_ranges[lo - 1];
}

static void* jn_arena_data(size_t size, size_t align) {
    if (align < 16) align = 16;
    size_t used = (jn_code_data + size + align - 1) / align * align;
    if (used + jn_code_text + 4096 > jn_code_limit) return NULL;
    jn_code_data = used;
    return jn_code_arena + jn_code_limit - used;
}

static void* jn_arena_text(size_t size) {
    size_t at = (jn_code_text + 63) & ~(size_t)63;
    if (at + size + jn_code_data + 4096 > jn_code_limit) return NULL;
    jn_code_text = at + size;
    return jn_code_arena + at;
}

static int jn_code_protect(void* at, size_t size, int prot) {
    uintptr_t from = (uintptr_t)at & ~(uintptr_t)4095;
    uintptr_t to = ((uintptr_t)at + size + 4095) & ~(uintptr_t)4095;
    return mprotect((void*)from, to - from, prot) == 0;
}

static void jn_code_sync(void) {
    if (jn_code_barrier) syscall(SYS_membarrier, MEMBARRIER_CMD_PRIVATE_EXPEDITED_SYNC_CORE, 0, 0);
}

#include "jnative_runtime/jit/loops.c"

/* What patches need must stay free however often the JIT learns. */
static size_t jn_code_free(void) {
    size_t used = jn_code_text + jn_code_data + jn_code_limit / 8;
    return used < jn_code_limit ? jn_code_limit - used : 0;
}

static int jn_code_ready;

/* asked: somebody wants this feature by name, so its absence is worth a message. */
static int jn_code_start(int asked) {
    static char problem[200];
    if (jn_code_ready != 0) {
        if (jn_code_ready < 0 && asked) fprintf(stderr, "[jnative] cannot replace code: %s\n", problem);
        return jn_code_ready > 0;
    }
    jn_code_ready = -1;
    uint64_t limit = jn_env_size("JN_JIT_ARENA", JN_CODE_ARENA_SIZE) & ~(uint64_t)4095;
    jn_code_limit = limit < 65536 ? 65536 : limit > JN_CODE_ARENA_SIZE ? JN_CODE_ARENA_SIZE : (size_t)limit;
    if (!jn_symbols_load()) {
        snprintf(problem, sizeof(problem), "the program has no symbol table (was it stripped?)");
        return jn_code_start(asked);
    }
    jn_entries = calloc(jn_sym_function_count + 1, sizeof(JnEntry));
    if (jn_entries == NULL) {
        snprintf(problem, sizeof(problem), "out of memory");
        return jn_code_start(asked);
    }
    if (!jn_code_protect(jn_code_arena, 4096, PROT_READ | PROT_WRITE | PROT_EXEC)) {
        snprintf(problem, sizeof(problem), "the system does not allow writable code (%s)", strerror(errno));
        return jn_code_start(asked);
    }
    jn_code_protect(jn_code_arena, 4096, PROT_READ | PROT_EXEC);
    jn_code_barrier = syscall(SYS_membarrier, MEMBARRIER_CMD_REGISTER_PRIVATE_EXPEDITED_SYNC_CORE, 0, 0) == 0;
    jn_loops_start();
    jn_code_ready = 1;
    return 1;
}

/* The program's signals are for the program's threads. */
static int jn_service_thread(void* (*body)(void*)) {
    sigset_t all, before;
    pthread_t thread;
    sigfillset(&all);
    pthread_sigmask(SIG_SETMASK, &all, &before);
    int ok = pthread_create(&thread, NULL, body, NULL) == 0;
    if (ok) pthread_detach(thread);
    pthread_sigmask(SIG_SETMASK, &before, NULL);
    return ok;
}

/* ---------------------------------------------------------------- function entry */

/* The entry is one 5-byte nop in the first 8 bytes of an aligned function, so a single aligned
 * store switches it: a thread sees the old or the new instruction, never a mix. */
#define JN_ENTRY_NOP 0x0800441f0full   /* nopl 8(%rax,%rax), as LLVM writes it */

static int jn_code_redirect(uint64_t entry, uint64_t target) {
    uint64_t word;
    if (entry & 7) return 0;
    memcpy(&word, (void*)(uintptr_t)entry, 8);
    uint64_t head = word & 0xffffffffffull;
    if (head != JN_ENTRY_NOP && (head & 0xff) != 0xe9) return 0;
    if (target == 0) {
        head = JN_ENTRY_NOP;
    } else {
        int64_t delta = (int64_t)(target - (entry + JN_PATCH_ENTRY_SIZE));
        if (delta != (int32_t)delta) return 0;
        head = 0xe9 | (uint64_t)(uint32_t)(int32_t)delta << 8;
    }
    word = (word & ~0xffffffffffull) | head;
    void* at = (void*)(uintptr_t)entry;
    if (!jn_code_protect(at, 8, PROT_READ | PROT_WRITE | PROT_EXEC)) return 0;
    __atomic_store_n((uint64_t*)at, word, __ATOMIC_SEQ_CST);
    jn_code_protect(at, 8, PROT_READ | PROT_EXEC);
    jn_code_sync();
    return 1;
}

/* target == 0 goes back to the version of the program text. */
static int jn_code_switch(int32_t position, uint64_t target) {
    const JnEntry* e = &jn_entries[position];
    return jn_code_redirect(e->site ? e->site : jn_sym_address(position), target ? target : e->base);
}

static int jn_code_replaceable(uint64_t entry) {
    if (entry == 0 || (entry & 7) != 0) return 0;
    uint64_t head = *(const uint64_t*)(uintptr_t)entry & 0xffffffffffull;
    return head == JN_ENTRY_NOP || (head & 0xff) == 0xe9;
}

/* ---------------------------------------------------------------- class tables */

/* A virtual call finds the entry of a function in the tables of the class and jumps on from there to the new code: one
 * more jump, on a line and a page that nothing else needs. Once the final code is there, the tables lead straight to it.
 * The caller of everything here holds jn_code_lock. */
typedef struct {
    uint32_t at;
    uint32_t entry;
} JnTableSlot;

static uint32_t*    jn_direct;    /* by position: where the tables lead instead of the entry, or 0 */
static JnTableSlot* jn_table_slots;
static size_t       jn_table_slot_count, jn_table_slot_cap;

/* The function of the program that an address from a class table stands for. */
static uint64_t jn_image_code(uint64_t address) {
    if (!jn_in_arena(address)) return address;
    const JnCodeRange* r = jn_code_range(address);
    return r != NULL && r->start == address && r->origin != 0 ? r->origin : address;
}

static uint64_t jn_table_target(uint64_t entry) {
    int32_t at = jn_direct != NULL ? jn_sym_at(entry) : -1;
    return at >= 0 && jn_direct[at] != 0 && jn_sym_address(at) == entry ? jn_direct[at] : entry;
}

static int jn_tables_open(void) {
    static int off = -1;
    if (off < 0) off = getenv("JN_JIT_TABLES") != NULL && atoi(getenv("JN_JIT_TABLES")) == 0;
    if (off) return -1;
    if (jn_direct == NULL) jn_direct = calloc(jn_sym_function_count + 1, sizeof(uint32_t));
    int pagemap = jn_direct != NULL ? open("/proc/self/pagemap", O_RDONLY | O_CLOEXEC) : -1;
    if (pagemap >= 0 && !jn_pagemap_usable(pagemap)) {
        close(pagemap);
        pagemap = -1;
    }
    return pagemap;
}

static int jn_tables_writable(int on) {
    int prot = on ? PROT_READ | PROT_WRITE : PROT_READ;
    return (jn_relro_to <= jn_relro_from || jn_code_protect((void*)jn_relro_from, jn_relro_to - jn_relro_from, prot))
        && (jn_rodata_to <= jn_rodata_from || jn_code_protect((void*)jn_rodata_from, jn_rodata_to - jn_rodata_from, prot));
}

static int jn_table_slot_add(uint64_t at, uint64_t entry) {
    if (jn_table_slot_count == jn_table_slot_cap) {
        size_t cap = jn_table_slot_cap ? jn_table_slot_cap * 2 : 16384;
        JnTableSlot* grown = realloc(jn_table_slots, cap * sizeof(*grown));
        if (grown == NULL) return 0;
        jn_table_slots = grown;
        jn_table_slot_cap = cap;
    }
    jn_table_slots[jn_table_slot_count++] = (JnTableSlot){(uint32_t)at, (uint32_t)entry};
    return 1;
}

/* Most classes of a program are never used. Their tables are not in memory and stay as they are. */
static void jn_tables_update(int pagemap) {
    uint32_t roots = 0, cap = 1024;
    for (uint32_t i = 0; i < jn_sym_function_count; i++) roots += jn_direct[i] != 0;
    while (cap < 4 * roots) cap *= 2;
    uint32_t (*map)[2] = calloc(cap, sizeof(*map));
    if (map == NULL || !jn_tables_writable(1)) {
        free(map);
        return;
    }
    #define JN_TABLE_HASH(entry) ((uint32_t)((entry) * 0x9E3779B1u) >> 8 & (cap - 1))
    for (uint32_t i = 0; i < jn_sym_function_count; i++) {
        if (jn_direct[i] == 0) continue;
        uint32_t entry = (uint32_t)jn_sym_address((int32_t)i), slot = JN_TABLE_HASH(entry);
        while (map[slot][0] != 0) slot = (slot + 1) & (cap - 1);
        map[slot][0] = entry;
        map[slot][1] = jn_direct[i];
    }
    /* These hold the code of the build before, and the search below only finds entries. */
    for (size_t i = 0; i < jn_table_slot_count; i++)
        __atomic_store_n((uint64_t*)(uintptr_t)jn_table_slots[i].at, jn_table_target(jn_table_slots[i].entry), __ATOMIC_RELEASE);
    uint64_t first = UINT64_MAX, last = 0;
    for (uint32_t i = 0; i < jn_sym_table_count; i++) {
        const Elf64_Sym* s = &jn_syms[jn_sym_tables[i]];
        if (s->st_value >> 12 < first) first = s->st_value >> 12;
        if ((s->st_value + s->st_size) >> 12 > last) last = (s->st_value + s->st_size) >> 12;
    }
    size_t bytes = last >= first ? (last - first + 1) * 8 : 0;
    uint64_t* pages = malloc(bytes + 1);
    ssize_t got = pages != NULL ? pread(pagemap, pages, bytes, (off_t)(first * 8)) : 0;
    for (uint32_t i = 0; got == (ssize_t)bytes && i < jn_sym_table_count; i++) {
        const Elf64_Sym* s = &jn_syms[jn_sym_tables[i]];
        if (i % JN_SYMBOL_STEP == 0) jn_symbols_drop();
        for (uint64_t at = (s->st_value + 7) & ~(uint64_t)7; at + 8 <= s->st_value + s->st_size;) {
            uint64_t page = at >> 12;
            if (!(pages[page - first] >> 63 & 1)) {
                at = (page + 1) << 12;
                continue;
            }
            uint64_t entry = *(const uint64_t*)(uintptr_t)at;
            if (entry != 0 && entry <= UINT32_MAX) {
                uint32_t slot = JN_TABLE_HASH((uint32_t)entry);
                while (map[slot][0] != 0 && map[slot][0] != entry) slot = (slot + 1) & (cap - 1);
                if (map[slot][0] != 0 && jn_table_slot_add(at, entry))
                    __atomic_store_n((uint64_t*)(uintptr_t)at, (uint64_t)map[slot][1], __ATOMIC_RELEASE);
            }
            at += 8;
        }
    }
    #undef JN_TABLE_HASH
    free(pages);
    jn_tables_writable(0);
    free(map);
}

static void jn_tables_restore(void) {
    if (jn_table_slot_count > 0 && jn_tables_writable(1)) {
        for (size_t i = 0; i < jn_table_slot_count; i++)
            __atomic_store_n((uint64_t*)(uintptr_t)jn_table_slots[i].at, (uint64_t)jn_table_slots[i].entry, __ATOMIC_RELEASE);
        jn_tables_writable(0);
    }
    jn_table_slot_count = 0;
    memset(jn_direct, 0, jn_sym_function_count * sizeof(uint32_t));
}

/* ---------------------------------------------------------------- loader */

/* A call in new code that may go straight to the new code of the called function, or a comparison with what the class
 * tables hold for it. */
typedef struct {
    uint64_t at;
    int64_t  addend;
    int32_t  callee;      /* position in jn_sym_functions */
    int      compared;
} JnCall;

typedef struct {
    JnCall* list;
    size_t  count, cap;
} JnCalls;

typedef struct {
    int         patch;
    JnCalls*    calls;        /* collects the calls of a region, whose memory is writable; or NULL */
    int         reload;       /* an object of hot reload */
    uint32_t*   origins;      /* hot reload: function of the image that each symbol replaces, or 0 */
    uint64_t*   own;          /* hot reload: address of each symbol inside this object */
    uint64_t*   known;        /* hot reload: address that stands for the name of each symbol */
    uint64_t    counters;     /* address of jn$counters */
    int64_t     guards;       /* offset of jn$tls$guards */
    char        error[200];
    uint64_t    text;
    size_t      text_size;
    size_t      data_size;
} JnLoad;

typedef struct {
    const char*       base;
    const Elf64_Shdr* sections;
    const Elf64_Sym*  symbols;
    const char*       names;
    uint64_t*         address;    /* final address of each section */
    char*             text;       /* text is built here and copied into the arena at the end */
    uint64_t          text_at;
    uint64_t          stubs_at;
    size_t            stub_count;
    uint64_t*         got;
    size_t            got_count;
} JnObject;

extern void __register_frame(void*);

/* References to the image are absolute already. Other global names mean what the first patch with that
 * name added, so that data keeps its state and function pointers stay equal. */
static int jn_reload_symbols(JnObject* o, size_t symbols, JnLoad* load) {
    load->own = calloc(symbols + 1, sizeof(uint64_t));
    load->known = calloc(symbols + 1, sizeof(uint64_t));
    if (load->own == NULL || load->known == NULL) {
        snprintf(load->error, sizeof(load->error), "out of memory");
        return 0;
    }
    for (size_t i = 1; i < symbols; i++) {
        const Elf64_Sym* s = &o->symbols[i];
        const char* name = o->names + s->st_name;
        int function = ELF64_ST_TYPE(s->st_info) == STT_FUNC, global = ELF64_ST_BIND(s->st_info) != STB_LOCAL;
        if (s->st_shndx == SHN_ABS) {
            load->known[i] = s->st_value;
        } else if (s->st_shndx != SHN_UNDEF && s->st_shndx < SHN_LORESERVE) {
            load->own[i] = o->address[s->st_shndx] + s->st_value;
            const JnAdded* a = global ? jn_added_find(name, function) : NULL;
            load->known[i] = a != NULL ? a->address : load->own[i];
        } else {
            load->known[i] = (uint64_t)(uintptr_t)dlsym(RTLD_DEFAULT, name);
            if (load->known[i] == 0 && global && ELF64_ST_BIND(s->st_info) != STB_WEAK) {
                snprintf(load->error, sizeof(load->error), "the program has no %.150s", name);
                return 0;
            }
        }
    }
    return 1;
}

static int jn_object_symbol(JnObject* o, const Elf64_Sym* s, JnLoad* load, uint64_t* value, int* far) {
    const char* name = o->names + s->st_name;
    *far = 0;
    if (load->reload) {
        *value = load->known[s - o->symbols];
        *far = *value > INT32_MAX && s->st_shndx == SHN_UNDEF;
        return 1;
    }
    if (s->st_shndx != SHN_UNDEF && s->st_shndx < SHN_LORESERVE) {
        *value = o->address[s->st_shndx] + s->st_value;
        /* Calls between replaced functions go through the image, so a later version takes effect. */
        if (ELF64_ST_TYPE(s->st_info) == STT_FUNC && ELF64_ST_BIND(s->st_info) == STB_GLOBAL) {
            uint64_t entry = jn_function_address(name);
            if (entry != 0) *value = entry;
        }
        return 1;
    }
    if (strncmp(name, "jn_osr$", 7) == 0) {
        *value = jn_loop_copy(name + 7, load->patch);
        if (*value == 0) snprintf(load->error, sizeof(load->error), "no record for %.150s", name);
        return *value != 0;
    }
    if (strcmp(name, "jn$counters") == 0) {
        *value = load->counters;
        return *value != 0;
    }
    if (strcmp(name, "jn$tls$guards") == 0) {
        *value = (uint64_t)load->guards;
        return *value != 0;
    }
    if (strncmp(name, "jn$tls$", 7) == 0) {
        *value = strtoull(name + 7, NULL, 16);
        return 1;
    }
    if (strncmp(name, JN_SYMBOL_TARGET, sizeof(JN_SYMBOL_TARGET) - 1) == 0) {
        uint64_t entry = jn_function_address(name + sizeof(JN_SYMBOL_TARGET) - 1);
        *value = jn_table_target(entry);
        if (entry == 0) snprintf(load->error, sizeof(load->error), "no address for %.150s", name);
        return entry != 0;
    }
    if (strncmp(name, "jn$", 3) == 0) {
        *value = strtoull(name + 3, NULL, 16);
        return 1;
    }
    *value = jn_function_address(name);
    if (*value == 0) {
        uint32_t i = jn_sym_find(name, NULL, STT_OBJECT);
        if (i != 0) *value = jn_syms[i].st_value;
    }
    if (*value == 0 && ELF64_ST_BIND(s->st_info) != STB_WEAK) {
        snprintf(load->error, sizeof(load->error), "no address for %.150s", name);
        return 0;
    }
    *far = *value > INT32_MAX;
    return 1;
}

static uint64_t jn_object_stub(JnObject* o, uint64_t target) {
    char* first = o->text + (o->stubs_at - o->text_at);
    for (size_t i = 0; i <= o->stub_count; i++) {
        char* stub = first + 16 * i;
        if (i == o->stub_count) {
            memcpy(stub, "\xff\x25\x02\x00\x00\x00\xcc\xcc", 8);  /* jmp *2(%rip) */
            memcpy(stub + 8, &target, 8);
            o->stub_count++;
        }
        uint64_t have;
        memcpy(&have, stub + 8, 8);
        if (have == target) return o->stubs_at + 16 * i;
    }
    return 0;
}

static void jn_calls_note(JnCalls* calls, uint64_t at, int64_t addend, uint64_t entry, int compared) {
    int32_t callee = jn_sym_at(entry);
    if (callee < 0 || jn_sym_address(callee) != entry) return;
    if (calls->count == calls->cap) {
        size_t cap = calls->cap ? calls->cap * 2 : 4096;
        JnCall* grown = realloc(calls->list, cap * sizeof(*grown));
        if (grown == NULL) return;    /* the call goes through the entry in the program */
        calls->list = grown;
        calls->cap = cap;
    }
    calls->list[calls->count++] = (JnCall){at, addend, callee, compared};
}

static int jn_object_relocate(JnObject* o, const Elf64_Shdr* rel, JnLoad* load) {
    uint32_t section = rel->sh_info;
    if (o->address[section] == 0) return 1;
    int in_text = (o->sections[section].sh_flags & SHF_EXECINSTR) != 0;
    int faultmap = strcmp(o->base + o->sections[((const Elf64_Ehdr*)o->base)->e_shstrndx].sh_offset
                          + o->sections[section].sh_name, ".llvm_faultmaps") == 0;
    const Elf64_Rela* r = (const Elf64_Rela*)(o->base + rel->sh_offset);
    for (size_t n = rel->sh_size / sizeof(*r); n > 0; n--, r++) {
        const Elf64_Sym* s = &o->symbols[ELF64_R_SYM(r->r_info)];
        uint64_t at = o->address[section] + r->r_offset, value;
        char* where = in_text ? o->text + (at - o->text_at) : (char*)(uintptr_t)at;
        int far;
        if (!jn_object_symbol(o, s, load, &value, &far)) return 0;
        /* A function's name means its entry in the program, but the null checks are those of this very copy. */
        if (faultmap && s->st_shndx != SHN_UNDEF && s->st_shndx < SHN_LORESERVE)
            value = o->address[s->st_shndx] + s->st_value;
        int64_t v = (int64_t)value + r->r_addend;
        int32_t narrow;
        if (load->calls != NULL && in_text && (ELF64_R_TYPE(r->r_info) == R_X86_64_32 || ELF64_R_TYPE(r->r_info) == R_X86_64_32S)
            && strncmp(o->names + s->st_name, JN_SYMBOL_TARGET, sizeof(JN_SYMBOL_TARGET) - 1) == 0)
            jn_calls_note(load->calls, at, r->r_addend, jn_image_code(value), 1);
        switch (ELF64_R_TYPE(r->r_info)) {
            case R_X86_64_NONE:
                continue;
            case R_X86_64_64:
                memcpy(where, &v, 8);
                continue;
            case R_X86_64_PC64:
                v -= (int64_t)at;
                memcpy(where, &v, 8);
                continue;
            case R_X86_64_TPOFF64:
                memcpy(where, &v, 8);
                continue;
            case R_X86_64_PLT32:
                if (load->calls != NULL && !far) jn_calls_note(load->calls, at, r->r_addend, value, 0);
                /* fall through */
            case R_X86_64_PC32:
                if (far && ELF64_ST_TYPE(s->st_info) != STT_OBJECT) v = (int64_t)jn_object_stub(o, value) + r->r_addend;
                v -= (int64_t)at;
                break;
            case R_X86_64_GOTPCREL:
            case R_X86_64_GOTPCRELX:
            case R_X86_64_REX_GOTPCRELX:
                o->got[o->got_count] = value;
                v = (int64_t)(uintptr_t)&o->got[o->got_count++] + r->r_addend - (int64_t)at;
                break;
            case R_X86_64_32:
                if ((uint64_t)v > UINT32_MAX) goto range;
                memcpy(where, &v, 4);
                continue;
            case R_X86_64_32S:
            case R_X86_64_TPOFF32:
                break;
            default:
                snprintf(load->error, sizeof(load->error), "relocation type %u", (unsigned)ELF64_R_TYPE(r->r_info));
                return 0;
        }
        narrow = (int32_t)v;
        if (narrow != v) {
        range:
            snprintf(load->error, sizeof(load->error), "%.150s is out of reach", o->names + s->st_name);
            return 0;
        }
        memcpy(where, &narrow, 4);
    }
    return 1;
}

static int jn_compare_ranges(const void* a, const void* b) {
    uint32_t x = ((const JnCodeRange*)a)->start, y = ((const JnCodeRange*)b)->start;
    return x < y ? -1 : x > y;
}

/* Every function of the object becomes a range, named after the function of the image it stands for. */
static int jn_object_ranges(JnObject* o, size_t symbols, JnLoad* load) {
    uint32_t n = jn_code_range_count, first = n;
    for (size_t i = 1; i < symbols; i++) {
        const Elf64_Sym* s = &o->symbols[i];
        if (s->st_shndx == SHN_UNDEF || s->st_shndx >= SHN_LORESERVE) continue;
        const char* symbol = o->names + s->st_name;
        int rest = ELF64_ST_TYPE(s->st_info) == STT_NOTYPE && (o->sections[s->st_shndx].sh_flags & SHF_EXECINSTR) != 0
            && jn_range_is_rest(symbol);
        if (ELF64_ST_TYPE(s->st_info) != STT_FUNC && !rest) continue;
        if (n == JN_CODE_RANGES) {
            snprintf(load->error, sizeof(load->error), "too many functions in the arena");
            return 0;
        }
        uint32_t known;
        if (load->reload) {
            int32_t at = load->origins[i] ? jn_sym_at(load->origins[i]) : -1;
            known = at < 0 ? 0 : jn_sym_functions[at];
        } else if (rest) {
            char* whole = strdup(symbol);
            if (whole != NULL) whole[strlen(whole) - 5] = '\0';
            known = whole != NULL ? jn_sym_find(whole, NULL, STT_FUNC) : 0;
            free(whole);
        } else {
            known = jn_sym_find(symbol, NULL, STT_FUNC);
        }
        JnCodeRange* r = &jn_code_ranges[n++];
        r->start = (uint32_t)(o->address[s->st_shndx] + s->st_value);
        r->end = r->start + (uint32_t)(s->st_size ? s->st_size : 1);
        r->origin = known ? (uint32_t)jn_syms[known].st_value : 0;
        r->patch = load->patch;
        r->name = known && !rest ? jn_sym_name(known) : strdup(symbol);
    }
    qsort(&jn_code_ranges[first], n - first, sizeof(JnCodeRange), jn_compare_ranges);
    __atomic_store_n(&jn_code_range_count, n, __ATOMIC_RELEASE);
    return 1;
}

/* 0 = hot code, 1 = other code, 2 = code that hardly ever runs */
static int jn_section_heat(const char* name) {
    if (strncmp(name, ".text.hot", 9) == 0) return 0;
    return strncmp(name, ".text.split.", 12) == 0 || strncmp(name, ".text.unlikely.", 15) == 0 ? 2 : 1;
}

/* Places an object file into the arena. The caller holds jn_code_lock. */
static int jn_code_load(const char* object, size_t size, JnLoad* load) {
    const Elf64_Ehdr* eh = (const Elf64_Ehdr*)object;
    load->error[0] = '\0';
    if (size < sizeof(*eh) || memcmp(eh->e_ident, ELFMAG, SELFMAG) != 0 || eh->e_type != ET_REL
        || eh->e_machine != EM_X86_64 || eh->e_shoff + (uint64_t)eh->e_shnum * sizeof(Elf64_Shdr) > size) {
        snprintf(load->error, sizeof(load->error), "not an x86-64 object file");
        return 0;
    }
    JnObject o = {.base = object, .sections = (const Elf64_Shdr*)(object + eh->e_shoff)};
    const char* section_names = object + o.sections[eh->e_shstrndx].sh_offset;
    size_t text = 0, data = 0, calls = 0, got = 0, symbols = 0, align = 16;
    int eh_frame = 0, faultmap = 0, ok = 0;
    o.address = calloc(eh->e_shnum, sizeof(uint64_t));
    if (o.address == NULL) return 0;

    for (int i = 1; i < eh->e_shnum; i++) {
        const Elf64_Shdr* sh = &o.sections[i];
        if (sh->sh_type == SHT_SYMTAB) {
            o.symbols = (const Elf64_Sym*)(object + sh->sh_offset);
            o.names = object + o.sections[sh->sh_link].sh_offset;
            symbols = sh->sh_size / sizeof(Elf64_Sym);
        } else if (sh->sh_type == SHT_RELA) {
            const Elf64_Rela* r = (const Elf64_Rela*)(object + sh->sh_offset);
            for (size_t k = 0; k < sh->sh_size / sizeof(*r); k++) {
                unsigned type = ELF64_R_TYPE(r[k].r_info);
                calls += type == R_X86_64_PLT32 || type == R_X86_64_PC32;
                got += type == R_X86_64_GOTPCREL || type == R_X86_64_GOTPCRELX || type == R_X86_64_REX_GOTPCRELX;
            }
        }
        if (!(sh->sh_flags & SHF_ALLOC) || (sh->sh_flags & SHF_TLS)) continue;
        const char* name = section_names + sh->sh_name;
        if (strcmp(name, ".eh_frame") == 0) eh_frame = i;
        if (strcmp(name, ".llvm_faultmaps") == 0) faultmap = i;
        size_t a = sh->sh_addralign ? sh->sh_addralign : 1;
        if (a > align) align = a;
        if (sh->sh_flags & SHF_EXECINSTR) continue;
        data = (data + a - 1) / a * a;
        o.address[i] = data + 1;  /* offset + 1 until the arena space is known */
        data += sh->sh_size + (i == eh_frame ? 4 : 0);
    }
    /* The compiler puts what a function rarely runs right behind it. Packed together, the rest needs less cache. */
    for (int heat = 0; heat < 3; heat++) {
        for (int i = 1; i < eh->e_shnum; i++) {
            const Elf64_Shdr* sh = &o.sections[i];
            if (!(sh->sh_flags & SHF_ALLOC) || !(sh->sh_flags & SHF_EXECINSTR)) continue;
            if (jn_section_heat(section_names + sh->sh_name) != heat) continue;
            size_t a = sh->sh_addralign ? sh->sh_addralign : 1;
            text = (text + a - 1) / a * a;
            o.address[i] = text + 1;
            text += sh->sh_size;
        }
    }
    if (align > 64 || o.symbols == NULL) {
        snprintf(load->error, sizeof(load->error), "unexpected object layout");
        goto done;
    }
    data = (data + 7) & ~(size_t)7;
    text = (text + 15) & ~(size_t)15;
    /* Only calls into shared libraries need a stub; the unused rest is given back below. */
    char* data_at = jn_arena_data(data + got * 8 + 8, 64);
    char* text_at = data_at ? jn_arena_text(text + calls * 16) : NULL;
    if (text_at == NULL) {
        snprintf(load->error, sizeof(load->error), "the code arena is full (JN_JIT_ARENA)");
        goto done;
    }
    o.text = malloc(text + calls * 16 + 1);
    if (o.text == NULL) goto done;
    memset(o.text, 0xcc, text + calls * 16);
    memset(data_at, 0, data + got * 8 + 8);
    o.text_at = (uint64_t)(uintptr_t)text_at;
    o.stubs_at = o.text_at + text;
    o.got = (uint64_t*)(data_at + data);
    for (int i = 1; i < eh->e_shnum; i++) {
        if (o.address[i] == 0) continue;
        const Elf64_Shdr* sh = &o.sections[i];
        int code = (sh->sh_flags & SHF_EXECINSTR) != 0;
        size_t offset = o.address[i] - 1;
        o.address[i] = (uint64_t)(uintptr_t)(code ? text_at : data_at) + offset;
        if (sh->sh_type != SHT_NOBITS) memcpy((code ? o.text : data_at) + offset, object + sh->sh_offset, sh->sh_size);
    }
    if (load->reload && !jn_reload_symbols(&o, symbols, load)) goto done;
    for (int i = 1; i < eh->e_shnum; i++) {
        if (o.sections[i].sh_type == SHT_RELA && !jn_object_relocate(&o, &o.sections[i], load)) goto done;
    }
    size_t used = text + o.stub_count * 16;
    jn_code_text = (size_t)(text_at - jn_code_arena) + used;
    if (load->calls == NULL && !jn_code_protect(text_at, used, PROT_READ | PROT_WRITE | PROT_EXEC)) {
        snprintf(load->error, sizeof(load->error), "cannot write code: %s", strerror(errno));
        goto done;
    }
    memcpy(text_at, o.text, used);
    if (load->calls == NULL) jn_code_protect(text_at, used, PROT_READ | PROT_EXEC);
    if (!jn_object_ranges(&o, symbols, load)) goto done;
    if (eh_frame != 0) __register_frame((void*)(uintptr_t)o.address[eh_frame]);
    if (faultmap != 0) {
        if (jn_code_faultmap_count == JN_CODE_FAULTMAPS) {
            snprintf(load->error, sizeof(load->error), "too many objects in the arena");
            goto done;
        }
        JnFaultMap* m = &jn_code_faultmaps[jn_code_faultmap_count];
        m->address = o.address[faultmap];
        m->size = o.sections[faultmap].sh_size;
        __atomic_store_n(&jn_code_faultmap_count, jn_code_faultmap_count + 1, __ATOMIC_RELEASE);
    }
    load->text = o.text_at;
    load->text_size = used;
    load->data_size = data + got * 8;
    ok = 1;
done:
    free(o.text);
    free(o.address);
    return ok;
}

/* Start of the version of a function that was loaded last. */
static uint64_t jn_code_newest(const JnLoad* load, const char* name) {
    for (uint32_t i = jn_code_range_count; i > 0; i--) {
        const JnCodeRange* r = &jn_code_ranges[i - 1];
        if (r->start < load->text) break;
        if (r->start < load->text + load->text_size && strcmp(r->name, name) == 0) return r->start;
    }
    return 0;
}
