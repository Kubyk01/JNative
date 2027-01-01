/* Replacing the code of running functions: symbols of the image, the code arena, a loader for
 * relocatable objects and the jump at a function's entry. Used by the JIT and by hot reload.
 * What depends on the file format is in image_*.c, what depends on the processor in cpu_*.c. */

#include "jnative_runtime/jit/llvm.h"


/* ---------------------------------------------------------------- symbols of the running image */

enum { JN_SYM_NONE, JN_SYM_FUNCTION, JN_SYM_DATA, JN_SYM_LABEL, JN_SYM_THREAD, JN_SYM_FILE };

static const char*      jn_exe;
static size_t           jn_exe_size;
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

/* ---------------------------------------------------------------- objects to load */

/* An object file in a form that is the same for all formats. */
typedef struct {
    const char* name;
    const char* bytes;      /* NULL: zeros */
    size_t      size, align;
    uint64_t    address;    /* where it will run; 0: it is not loaded */
    uint8_t     used, code, unwind, faultmap;
    uint32_t    first;      /* for the reader of a format */
} JnObjectSection;

typedef struct {
    const char* name;
    uint64_t    value, size;
    uint32_t    section;    /* 0: not in this object */
    uint8_t     absolute, function, data, label, local, weak;
    uint32_t    next;
} JnObjectSymbol;

enum {
    JN_FIX_NONE, JN_FIX_UNKNOWN,
    JN_FIX_WORD,            /* the address, 8 bytes */
    JN_FIX_UNSIGNED,        /* the address in 4 bytes */
    JN_FIX_SIGNED,
    JN_FIX_DISTANCE,        /* from this place to the address, 8 bytes */
    JN_FIX_NEAR,            /* the same in the bits that the instruction has for it */
    JN_FIX_CALL,
    JN_FIX_TABLE,           /* distance to a word with the address */
    JN_FIX_IMAGE,           /* distance from the start of the image, 4 bytes */
    JN_FIX_CPU              /* first of those that only one processor has */
};

typedef struct {
    uint32_t section, symbol;
    uint64_t offset;
    int64_t  addend;
    int      fix;
    uint32_t type;          /* the number that the format has for it */
} JnRelocation;

typedef struct {
    JnObjectSection* sections;
    JnObjectSymbol*  symbols;
    JnRelocation*    relocations;
    size_t           section_count, symbol_count, relocation_count;
    char*            names;      /* those that the file has in another form */
    char*            text;       /* text is built here and copied into the arena at the end */
    uint64_t         text_at;
    uint64_t         stubs_at;
    size_t           stub_count;
    uintptr_t*       table;      /* words of the processor */
    size_t           table_count;
} JnObject;

#ifdef _WIN32
#include "jnative_runtime/jit/windows/os.c"
#else
#include "jnative_runtime/jit/linux/os.c"
#endif
static int32_t jn_sym_at(uint64_t address);
static int     jn_same_function(uintptr_t a, uintptr_t b);
#if defined(__aarch64__)
#include "jnative_runtime/jit/aarch64/cpu.c"
#elif defined(__riscv)
#include "jnative_runtime/jit/riscv64/cpu.c"
#elif defined(__powerpc64__)
#include "jnative_runtime/jit/ppc64/cpu.c"
#elif defined(__s390x__)
#include "jnative_runtime/jit/s390x/cpu.c"
#elif defined(__arm__)
#include "jnative_runtime/jit/arm/cpu.c"
#elif defined(__i386__)
#include "jnative_runtime/jit/i386/cpu.c"
#else
#include "jnative_runtime/jit/x86_64/cpu.c"
#endif
#ifdef _WIN32
#include "jnative_runtime/jit/windows/image.c"
#else
#include "jnative_runtime/jit/linux/image.c"
#endif

static void jn_object_free(JnObject* o) {
    free(o->sections);
    free(o->symbols);
    free(o->relocations);
    free(o->text);
    free(o->names);
}

static int jn_compare_functions(const void* a, const void* b) {
    uint32_t i = *(const uint32_t*)a, j = *(const uint32_t*)b;
    uint64_t x = jn_sym_value(i), y = jn_sym_value(j);
    if (x != y) return x < y ? -1 : 1;
    /* An exported name wins over a local alias of the same address. */
    return jn_sym_rank(j) - jn_sym_rank(i);
}

/* The names alone can take more memory than the program: read pages go back to the file cache. */
static void jn_symbols_drop(void) { jn_pages_drop(jn_exe, jn_exe_size); }

#define JN_SYMBOL_STEP 65536
#define JN_SYMBOL_LOOKUPS 256    /* each one can bring in several blocks of 64 KB */

/* A variable or function that other units could use, although the linker made it local. */
static int jn_sym_shared(uint32_t i) { return !jn_sym_local(i) || jn_sym_hidden(i); }

/* Thousands of units have a static ".str.1": two of them already show that the name alone finds none. */
static void jn_sym_insert(uint32_t symbol, uint64_t hash, uint32_t* tags) {
    uint32_t slot = (uint32_t)hash & jn_sym_mask, same = 0;
    uint32_t tag = (uint32_t)(hash >> 32) + (uint32_t)jn_sym_type(symbol) * 0x9E3779B9u;
    for (; jn_sym_index[slot] != 0; slot = (slot + 1) & jn_sym_mask) same += tags[slot] == tag;
    if (same > 1 && !jn_sym_shared(symbol)) return;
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
    uint32_t functions = 0, files = 0, classes = 0, tables = 0, cap = 1024;
    for (uint32_t i = 1; i < jn_sym_count; i++) {
        if (i % JN_SYMBOL_STEP == 0) jn_symbols_drop();
        int type = jn_sym_type(i);
        functions += type == JN_SYM_FUNCTION;
        files += type == JN_SYM_FILE;
        classes += type == JN_SYM_DATA && strncmp(jn_sym_name(i), "vtable_", 7) == 0;
        tables += type == JN_SYM_DATA && jn_sym_is_table(jn_sym_name(i));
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
        int type = jn_sym_type(i);
        if (type == JN_SYM_FILE) {
            jn_sym_file_names[jn_sym_file_count] = (uint32_t)jn_name_hash(name, strlen(name));
            jn_sym_files[jn_sym_file_count++] = i;
            continue;
        }
        if (type == JN_SYM_NONE || name[0] == '\0') continue;
        if (type == JN_SYM_FUNCTION) jn_sym_functions[jn_sym_function_count++] = i;
        if (type == JN_SYM_DATA && strncmp(name, "vtable_", 7) == 0 && strncmp(name, "vtable_methods_", 15) != 0) {
            jn_sym_classes[jn_sym_class_count++] = (uint32_t)jn_sym_value(i);
        }
        if (type == JN_SYM_DATA && jn_sym_is_table(name)) {
            jn_sym_tables[jn_sym_table_count++] = i;
            uintptr_t from = jn_sym_value(i), to = from + jn_sym_size(i);
            if (!jn_sym_writable(i)) {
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
        if (n > 0 && jn_sym_value(jn_sym_functions[n - 1]) == jn_sym_value(jn_sym_functions[i])) continue;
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
    int type = jn_sym_type(i);
    if (type != want_type && !(want_type == JN_SYM_DATA && type == JN_SYM_LABEL)) return 0;
    const char* other = jn_sym_name(i);
    return strncmp(other, name, n) == 0 && jn_name_length(other) == n;
}

/* The name must stand for one symbol of the program; one that stayed visible to other units wins over static ones.
 * local: only static ones count. 0 when missing or ambiguous. */
static uint32_t jn_sym_find_any(const char* name, int want_type, int local) {
    size_t n = strlen(name);
    uint32_t found = 0;
    int shared = 0, ambiguous = 0;
    for (uint32_t slot = (uint32_t)jn_name_hash(name, n) & jn_sym_mask; jn_sym_index[slot] != 0;
         slot = (slot + 1) & jn_sym_mask) {
        uint32_t i = jn_sym_index[slot] - 1;
        if (!jn_sym_matches(i, name, n, want_type)) continue;
        int visible = jn_sym_shared(i);
        if (visible < shared || (visible && local && strstr(jn_sym_name(i), ".llvm.") == NULL)) continue;
        ambiguous = visible == shared && (ambiguous || (found != 0 && jn_sym_value(found) != jn_sym_value(i)));
        shared = visible;
        found = i;
    }
    return ambiguous ? 0 : found;
}

/* The symbol table has the names of sources without their folders: two of the same name tell nothing apart. */
static uint32_t jn_sym_find_static(const char* name, const char* path, int want_type) {
    if (jn_sym_file_count == 0) return want_type != JN_SYM_FUNCTION && jn_static_is_twice(name) ? 0 : jn_sym_find_any(name, want_type, 1);
    const char* file = path;
    for (const char* p = path; *p != '\0'; p++) if (*p == '/' || *p == '\\') file = p + 1;
    size_t n = strlen(name), files = 0;
    uint32_t key = (uint32_t)jn_name_hash(file, strlen(file)), found = 0;
    for (uint32_t f = 0; f < jn_sym_file_count; f++) {
        if (jn_sym_file_names[f] != key || strcmp(jn_sym_name(jn_sym_files[f]), file) != 0) continue;
        if (file != path && ++files > 1) return 0;
        uint32_t end = f + 1 < jn_sym_file_count ? jn_sym_files[f + 1] : jn_sym_count;
        for (uint32_t i = jn_sym_files[f] + 1; i < end && jn_sym_local(i); i++) {
            if (!jn_sym_matches(i, name, n, want_type)) continue;
            if (found != 0 && jn_sym_value(found) != jn_sym_value(i)) return 0;
            found = i;
        }
    }
    return found;
}

/* file != NULL finds the static symbol of that unit; otherwise see jn_sym_find_any.
 * 0 when missing or ambiguous: the linker may have split, shrunk or removed the variable. */
static uint32_t jn_sym_find(const char* name, const char* file, int want_type) {
    static uint32_t lookups;
    if (__atomic_add_fetch(&lookups, 1, __ATOMIC_RELAXED) % JN_SYMBOL_LOOKUPS == 0) jn_symbols_drop();
    return file != NULL ? jn_sym_find_static(name, file, want_type) : jn_sym_find_any(name, want_type, 0);
}

/* Only exported functions keep the calling convention of the source; the linker rewrites others. */
static uint64_t jn_function_address(const char* name) {
    uint32_t i = jn_sym_find(name, NULL, JN_SYM_FUNCTION);
    if (i != 0) {
        if (!jn_sym_local(i)) return jn_sym_value(i);
#ifdef _WIN32
        /* A loop entry is static there, but only the record of the loop leads to it, so it is called as the source says. */
        if (strstr(name, "$osr$") != NULL) return jn_sym_value(i);
#endif
        /* libgcc's helpers are hidden, but never pass through the optimizer. */
        if (name[0] == '_' && name[1] == '_' && strncmp(name, "__jn", 4) != 0
            && jn_sym_hidden(i)) return jn_sym_value(i);
    }
    uint64_t added = jn_added_address(name, 1);
    return added != 0 ? added : (uint64_t)(uintptr_t)dlsym(RTLD_DEFAULT, name);
}

/* Position in jn_sym_functions, or -1. */
static int32_t jn_sym_at(uint64_t pc) {
    uint32_t lo = 0, hi = jn_sym_function_count;
    while (lo < hi) {
        uint32_t mid = (lo + hi) / 2;
        if (jn_sym_value(jn_sym_functions[mid]) <= pc) lo = mid + 1; else hi = mid;
    }
    if (lo == 0) return -1;
    uint64_t start = jn_sym_value(jn_sym_functions[lo - 1]), size = jn_sym_size(jn_sym_functions[lo - 1]);
    return pc < start + (size ? size : 1) ? (int32_t)lo - 1 : -1;
}

static uint64_t jn_sym_address(int32_t position) { return jn_sym_value(jn_sym_functions[position]); }
static const char* jn_sym_function_name(int32_t position) { return jn_sym_name(jn_sym_functions[position]); }

/* ---------------------------------------------------------------- code arena */

/* Code grows from the start, its data from the end. Nothing is ever freed: a frame may still use it. */
static size_t          jn_code_limit = JN_CODE_ARENA_SIZE;
#define JN_CODE_FRONT 64    /* who looks at an instruction also looks in front of it, so memory has to be there */
#ifdef _WIN32
static size_t          jn_code_text = JN_CODE_FRONT;
#else
static size_t          jn_code_text;
#endif
static size_t          jn_code_data;
static pthread_mutex_t jn_code_lock = PTHREAD_MUTEX_INITIALIZER;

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

static int jn_same_function(uintptr_t a, uintptr_t b) {
    if (jn_in_arena(a) != jn_in_arena(b)) return 0;
    return jn_in_arena(a) ? jn_code_range(a) == jn_code_range(b) : jn_sym_at(a) == jn_sym_at(b);
}

static void* jn_arena_data(size_t size, size_t align) {
    if (align < 16) align = 16;
    size_t used = (jn_code_data + size + align - 1) / align * align;
    if (used + jn_code_text + JN_PAGE > jn_code_limit) return NULL;
    char* at = jn_code_arena + jn_code_limit - used;
    if (!jn_arena_commit(at, used - jn_code_data)) return NULL;
    jn_code_data = used;
    return at;
}

static void* jn_arena_text(size_t size) {
    size_t at = (jn_code_text + 63) & ~(size_t)63;
    if (at + size + jn_code_data + JN_PAGE > jn_code_limit || !jn_arena_commit(jn_code_arena + at, size)) return NULL;
    jn_code_text = at + size;
    return jn_code_arena + at;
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
    uint64_t limit = jn_env_size("JN_JIT_ARENA", JN_CODE_ARENA_SIZE) & ~(uint64_t)65535;
    jn_code_limit = limit < 1 << 20 ? 1 << 20 : limit > JN_CODE_ARENA_SIZE ? JN_CODE_ARENA_SIZE : (size_t)limit;
    if (!jn_symbols_load()) {
        snprintf(problem, sizeof(problem), "the program has no symbol table (was it stripped?)");
        return jn_code_start(asked);
    }
    jn_entries = calloc(jn_sym_function_count + 1, sizeof(JnEntry));
    if (jn_entries == NULL) {
        snprintf(problem, sizeof(problem), "out of memory");
        return jn_code_start(asked);
    }
    if (!jn_arena_open() || !jn_arena_commit(jn_code_arena, 4096)) {
        snprintf(problem, sizeof(problem), "no memory is free behind the program");
        return jn_code_start(asked);
    }
    if (!jn_code_protect(jn_code_arena, 4096, PROT_READ | PROT_WRITE | PROT_EXEC)) {
        snprintf(problem, sizeof(problem), "the system does not allow writable code (%s)", strerror(errno));
        return jn_code_start(asked);
    }
    jn_code_protect(jn_code_arena, 4096, PROT_READ | PROT_EXEC);
    jn_code_sync_start();
    jn_loops_start();
    jn_code_ready = 1;
    return 1;
}

/* ---------------------------------------------------------------- function entry */

/* target == 0 goes back to the version of the program text. */
static int jn_code_switch(int32_t position, uint64_t target) {
    const JnEntry* e = &jn_entries[position];
    return jn_code_redirect(e->site ? e->site : jn_sym_address(position), target ? target : e->base);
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
    return jn_direct != NULL ? jn_pages_open() : -1;
}

static int jn_tables_writable(int on) {
    int prot = on ? PROT_READ | PROT_WRITE : PROT_READ;
    uintptr_t to = jn_relro_to & ~(JN_PAGE - 1);    /* the system protects only whole pages of it */
    return (to <= jn_relro_from || jn_code_protect((void*)jn_relro_from, to - jn_relro_from, prot))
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
static void jn_tables_update(int source) {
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
        __atomic_store_n((uintptr_t*)(uintptr_t)jn_table_slots[i].at, (uintptr_t)jn_table_target(jn_table_slots[i].entry), __ATOMIC_RELEASE);
    const uint64_t size = JN_PAGE;
    uint64_t first = UINT64_MAX, last = 0;
    for (uint32_t i = 0; i < jn_sym_table_count; i++) {
        uint64_t from = jn_sym_value(jn_sym_tables[i]), to = from + jn_sym_size(jn_sym_tables[i]);
        if (from / size < first) first = from / size;
        if (to / size > last) last = to / size;
    }
    size_t count = last >= first ? last - first + 1 : 0;
    uint8_t* present = malloc(count + 1);
    int known = present != NULL && jn_pages_present(source, first, count, present);
    for (uint32_t i = 0; known && i < jn_sym_table_count; i++) {
        uint64_t from = jn_sym_value(jn_sym_tables[i]), to = from + jn_sym_size(jn_sym_tables[i]);
        if (i % JN_SYMBOL_STEP == 0) jn_symbols_drop();
        const uint64_t word = sizeof(uintptr_t);
        for (uint64_t at = (from + word - 1) & ~(word - 1); at + word <= to;) {
            uint64_t page = at / size;
            if (!present[page - first]) {
                at = (page + 1) * size;
                continue;
            }
            uint64_t entry = *(const uintptr_t*)(uintptr_t)at;
            if (entry != 0 && entry <= UINT32_MAX) {
                uint32_t slot = JN_TABLE_HASH((uint32_t)entry);
                while (map[slot][0] != 0 && map[slot][0] != entry) slot = (slot + 1) & (cap - 1);
                if (map[slot][0] != 0 && jn_table_slot_add(at, entry))
                    __atomic_store_n((uintptr_t*)(uintptr_t)at, (uintptr_t)map[slot][1], __ATOMIC_RELEASE);
            }
            at += word;
        }
    }
    #undef JN_TABLE_HASH
    free(present);
    jn_tables_writable(0);
    free(map);
}

static void jn_tables_restore(void) {
    if (jn_table_slot_count > 0 && jn_tables_writable(1)) {
        for (size_t i = 0; i < jn_table_slot_count; i++)
            __atomic_store_n((uintptr_t*)(uintptr_t)jn_table_slots[i].at, (uintptr_t)jn_table_slots[i].entry, __ATOMIC_RELEASE);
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
    int      fix;
    int      compared;    /* a guess about a function compares with this number */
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

/* References to the image are absolute already. Other global names mean what the first patch with that
 * name added, so that data keeps its state and function pointers stay equal. */
static int jn_reload_symbols(JnObject* o, JnLoad* load) {
    load->own = calloc(o->symbol_count + 1, sizeof(uint64_t));
    load->known = calloc(o->symbol_count + 1, sizeof(uint64_t));
    if (load->own == NULL || load->known == NULL) {
        snprintf(load->error, sizeof(load->error), "out of memory");
        return 0;
    }
    for (size_t i = 0; i < o->symbol_count; i++) {
        const JnObjectSymbol* s = &o->symbols[i];
        if (s->section == 0 && s->name[0] == '\0') continue;
        if (s->absolute) {
            load->known[i] = s->value;
        } else if (s->section != 0) {
            load->own[i] = o->sections[s->section].address + s->value;
            const JnAdded* a = s->local ? NULL : jn_added_find(s->name, s->function);
            load->known[i] = a != NULL ? a->address : load->own[i];
        } else {
            load->known[i] = (uint64_t)(uintptr_t)dlsym(RTLD_DEFAULT, s->name);
            if (load->known[i] == 0 && !s->local && !s->weak) {
                snprintf(load->error, sizeof(load->error), "the program has no %.150s", s->name);
                return 0;
            }
        }
    }
    return 1;
}

static int jn_object_symbol(JnObject* o, const JnObjectSymbol* s, JnLoad* load, uint64_t* value, int* away) {
    const char* name = s->name;
    *away = 0;
    if (load->reload) {
        *value = load->known[s - o->symbols];
        *away = *value > INT32_MAX && s->section == 0 && !s->absolute;
        return 1;
    }
    if (s->section != 0) {
        *value = o->sections[s->section].address + s->value;
        /* Calls between replaced functions go through the image, so a later version takes effect. */
        if (s->function && !s->local && !s->weak) {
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
    *value = jn_cpu_symbol(name);
    if (*value == 0) *value = jn_function_address(name);
    if (*value == 0) {
        uint32_t i = jn_sym_find(name, NULL, JN_SYM_DATA);
        if (i != 0) {
            *value = jn_sym_value(i);
            if (*value == 0) return 1;    /* the first thread-local variable can be right at the thread pointer */
        }
    }
    if (*value == 0 && !s->weak) {
        snprintf(load->error, sizeof(load->error), "no address for %.150s", name);
        return 0;
    }
    *away = *value > INT32_MAX;
    return 1;
}

static uint64_t jn_object_stub(JnObject* o, uint64_t target) {
    char* first = o->text + (o->stubs_at - o->text_at);
    for (size_t i = 0; i < o->stub_count; i++)
        if (jn_cpu_stub_target(first + JN_STUB_SIZE * i) == target) return o->stubs_at + JN_STUB_SIZE * i;
    jn_cpu_stub(first + JN_STUB_SIZE * o->stub_count, o->stubs_at + JN_STUB_SIZE * o->stub_count, target);
    return o->stubs_at + JN_STUB_SIZE * o->stub_count++;
}

static void jn_calls_note(JnCalls* calls, uint64_t at, int64_t addend, uint64_t entry, int fix, int compared) {
    int32_t callee = jn_sym_at(entry);
    if (callee < 0 || jn_sym_address(callee) != entry) return;
    if (calls->count == calls->cap) {
        size_t cap = calls->cap ? calls->cap * 2 : 4096;
        JnCall* grown = realloc(calls->list, cap * sizeof(*grown));
        if (grown == NULL) return;    /* the call goes through the entry in the program */
        calls->list = grown;
        calls->cap = cap;
    }
    calls->list[calls->count++] = (JnCall){at, addend, callee, fix, compared};
}

/* The relocation of the instruction that this one names; it is close in nearly all cases. */
static const JnRelocation* jn_object_pair(const JnObject* o, const JnRelocation* r) {
    uint64_t offset = o->symbols[r->symbol].value + (uint64_t)r->addend;    /* a patch names the function, not the label */
    size_t from = (size_t)(r - o->relocations);
    for (size_t i = from; i-- > 0 && o->relocations[i].section == r->section;)
        if (o->relocations[i].offset == offset && jn_cpu_paired(-o->relocations[i].fix)) return &o->relocations[i];
    for (size_t i = from + 1; i < o->relocation_count && o->relocations[i].section == r->section; i++)
        if (o->relocations[i].offset == offset && jn_cpu_paired(-o->relocations[i].fix)) return &o->relocations[i];
    return NULL;
}

static int jn_object_relocate(JnObject* o, const JnRelocation* r, JnLoad* load) {
    const JnObjectSection* section = &o->sections[r->section];
    if (section->address == 0 || r->fix == JN_FIX_NONE) return 1;
    const JnRelocation* first = jn_cpu_paired(r->fix) ? jn_object_pair(o, r) : r;
    if (first == NULL) {
        snprintf(load->error, sizeof(load->error), "half an address without the other half");
        return 0;
    }
    const JnObjectSymbol* s = &o->symbols[first->symbol];
    uint64_t at = section->address + r->offset, value;
    char* where = section->code ? o->text + (at - o->text_at) : (char*)(uintptr_t)at;
    int away;
    if (!jn_object_symbol(o, s, load, &value, &away)) return 0;
    /* A function's name means its entry in the program, but the tables describe this very copy. */
    if ((section->faultmap || section->unwind) && s->section != 0) value = o->sections[s->section].address + s->value;
    if (load->calls != NULL && section->code) {
        if (r->fix == JN_FIX_CALL && !away) jn_calls_note(load->calls, at, r->addend, value, r->fix, 0);
        if (strncmp(s->name, JN_SYMBOL_TARGET, sizeof(JN_SYMBOL_TARGET) - 1) == 0)
            jn_calls_note(load->calls, at, r->addend, jn_image_code(value), r->fix, 1);
    }
    if (r->fix == JN_FIX_UNKNOWN) {
        snprintf(load->error, sizeof(load->error), "relocation type %u", (unsigned)r->type);
        return 0;
    }
    if ((away && !s->data && (r->fix == JN_FIX_NEAR || r->fix == JN_FIX_CALL))
        || (r->fix == JN_FIX_CALL && !jn_cpu_reaches(at, value))) value = jn_object_stub(o, value);
    else if (r->fix == JN_FIX_CALL && value != 0)
        value = jn_cpu_call_entry(value >= o->text_at && value < o->stubs_at ? o->text + (value - o->text_at) : (const char*)(uintptr_t)value, value);
    if (r->fix == JN_FIX_CALL && away && !jn_cpu_call_away(where)) {
        snprintf(load->error, sizeof(load->error), "the call of %.150s cannot leave the program", s->name);
        return 0;
    }
    int fix = jn_cpu_table(first->fix);
    if (fix != 0) {
        /* Two instructions can share the work of reading one entry, so there is only one for a value. */
        size_t entry = 0;
        while (entry < o->table_count && o->table[entry] != value) entry++;
        if (entry == o->table_count) o->table[o->table_count++] = (uintptr_t)value;
        value = (uint64_t)(uintptr_t)&o->table[entry];
    }
    if (first != r) {
        fix = r->fix;
        at = section->address + first->offset;
    }
    if (jn_cpu_fix(where, at, fix != 0 ? fix : r->fix, (int64_t)value + first->addend)) return 1;
    snprintf(load->error, sizeof(load->error), "%.150s is out of reach", s->name);
    return 0;
}

static int jn_compare_ranges(const void* a, const void* b) {
    uint32_t x = ((const JnCodeRange*)a)->start, y = ((const JnCodeRange*)b)->start;
    return x < y ? -1 : x > y;
}

/* Every function of the object becomes a range, named after the function of the image it stands for. */
static int jn_object_ranges(JnObject* o, JnLoad* load) {
    uint32_t n = jn_code_range_count, first = n;
    for (size_t i = 0; i < o->symbol_count; i++) {
        const JnObjectSymbol* s = &o->symbols[i];
        if (s->section == 0) continue;
        const char* symbol = s->name;
        int rest = s->label && o->sections[s->section].code && jn_range_is_rest(symbol);
        if (!s->function && !rest) continue;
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
            known = whole != NULL ? jn_sym_find(whole, NULL, JN_SYM_FUNCTION) : 0;
            free(whole);
        } else {
            known = jn_sym_find(symbol, NULL, JN_SYM_FUNCTION);
        }
        JnCodeRange* r = &jn_code_ranges[n++];
        r->start = (uint32_t)(o->sections[s->section].address + s->value);
        r->end = r->start + (uint32_t)(s->size ? s->size : 1);
        r->origin = known ? (uint32_t)jn_sym_value(known) : 0;
        r->patch = load->patch;
        r->name = known && !rest ? jn_sym_name(known) : strdup(symbol);
    }
    qsort(&jn_code_ranges[first], n - first, sizeof(JnCodeRange), jn_compare_ranges);
    __atomic_store_n(&jn_code_range_count, n, __ATOMIC_RELEASE);
    return 1;
}

/* 0 = hot code, 1 = other code, 2 = code that hardly ever runs */
static int jn_section_heat(const char* name) {
    if (strncmp(name, ".text", 5) != 0 || (name[5] != '.' && name[5] != '$')) return 1;
    if (strncmp(name + 6, "hot", 3) == 0) return 0;
    return strncmp(name + 6, "split.", 6) == 0 || strncmp(name + 6, "unlikely", 8) == 0 ? 2 : 1;
}

/* Places an object into the arena. The caller holds jn_code_lock. */
static int jn_code_place(JnObject* o, JnLoad* load) {
    size_t text = 0, data = 0, calls = 0, tables = 0, align = 16;
    const JnObjectSection* faultmap = NULL;
    load->error[0] = '\0';
    for (size_t i = 0; i < o->relocation_count; i++) {
        calls += o->relocations[i].fix == JN_FIX_NEAR || o->relocations[i].fix == JN_FIX_CALL;
        tables += jn_cpu_table(o->relocations[i].fix) != 0;
    }
    for (size_t i = 1; i < o->section_count; i++) {
        JnObjectSection* s = &o->sections[i];
        if (!s->used) continue;
        if (s->faultmap) faultmap = s;
        if (s->align > align) align = s->align;
        if (s->code) continue;
        data = (data + s->align - 1) / s->align * s->align;
        s->address = data + 1;  /* offset + 1 until the arena space is known */
        data += s->size + (s->unwind ? 4 : 0);
    }
    /* The compiler puts what a function rarely runs right behind it. Packed together, the rest needs less cache. */
    for (int heat = 0; heat < 3; heat++) {
        for (size_t i = 1; i < o->section_count; i++) {
            JnObjectSection* s = &o->sections[i];
            if (!s->used || !s->code || jn_section_heat(s->name) != heat) continue;
            if (load->reload) text += JN_ENTRY_FRONT;
            text = (text + s->align - 1) / s->align * s->align;
            s->address = text + 1;
            text += s->size;
        }
    }
    if (align > 64) {
        snprintf(load->error, sizeof(load->error), "unexpected object layout");
        return 0;
    }
    data = (data + 7) & ~(size_t)7;
    text = (text + 15) & ~(size_t)15;
    /* Only calls into shared libraries need a stub; the unused rest is given back below. */
    char* data_at = jn_arena_data(data + tables * 8 + 8, 64);
    char* text_at = data_at ? jn_arena_text(text + calls * JN_STUB_SIZE) : NULL;
    if (text_at == NULL) {
        snprintf(load->error, sizeof(load->error), "the code arena is full (JN_JIT_ARENA)");
        return 0;
    }
    o->text = malloc(text + calls * JN_STUB_SIZE + 1);
    if (o->text == NULL) {
        snprintf(load->error, sizeof(load->error), "out of memory");
        return 0;
    }
    memset(o->text, 0xcc, text + calls * JN_STUB_SIZE);
    memset(data_at, 0, data + tables * 8 + 8);
    o->text_at = (uint64_t)(uintptr_t)text_at;
    o->stubs_at = o->text_at + text;
    o->table = (uintptr_t*)(data_at + data);
    for (size_t i = 1; i < o->section_count; i++) {
        JnObjectSection* s = &o->sections[i];
        if (s->address == 0) continue;
        size_t offset = s->address - 1;
        s->address = (uint64_t)(uintptr_t)(s->code ? text_at : data_at) + offset;
        if (s->bytes != NULL) memcpy((s->code ? o->text : data_at) + offset, s->bytes, s->size);
        if (s->code && load->reload) jn_code_front(o->text + offset);
    }
    if (load->reload && !jn_reload_symbols(o, load)) return 0;
    for (size_t i = 0; i < o->relocation_count; i++) if (!jn_object_relocate(o, &o->relocations[i], load)) return 0;
    size_t used = text + o->stub_count * JN_STUB_SIZE;
    jn_code_text = (size_t)(text_at - jn_code_arena) + used;
    if (load->calls == NULL && !jn_code_protect(text_at, used, PROT_READ | PROT_WRITE | PROT_EXEC)) {
        snprintf(load->error, sizeof(load->error), "cannot write code: %s", strerror(errno));
        return 0;
    }
    memcpy(text_at, o->text, used);
    if (load->calls == NULL) jn_code_protect(text_at, used, PROT_READ | PROT_EXEC);
    if (!jn_object_ranges(o, load)) return 0;
    if (faultmap != NULL && jn_code_faultmap_count == JN_CODE_FAULTMAPS) {
        snprintf(load->error, sizeof(load->error), "too many objects in the arena");
        return 0;
    }
    if (!jn_object_unwind(o)) {
        snprintf(load->error, sizeof(load->error), "the system refused the unwind table");
        return 0;
    }
    if (faultmap != NULL) {
        JnFaultMap* m = &jn_code_faultmaps[jn_code_faultmap_count];
        m->address = faultmap->address;
        m->size = faultmap->size;
        __atomic_store_n(&jn_code_faultmap_count, jn_code_faultmap_count + 1, __ATOMIC_RELEASE);
    }
    load->text = o->text_at;
    load->text_size = used;
    load->data_size = data + tables * 8;
    return 1;
}

static int jn_code_load(const char* object, size_t size, JnLoad* load) {
    JnObject o = {0};
    int ok = jn_object_read(&o, object, size);
    if (ok) ok = jn_code_place(&o, load);
    else snprintf(load->error, sizeof(load->error), "not an object file for this processor");
    jn_object_free(&o);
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
