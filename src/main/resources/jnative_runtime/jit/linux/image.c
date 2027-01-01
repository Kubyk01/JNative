/* ELF: the names in the file of the program, and the objects that LLVM and "jnative reload" write. */

#include <elf.h>

#if UINTPTR_MAX > UINT32_MAX
typedef Elf64_Ehdr JnElfHeader;
typedef Elf64_Phdr JnElfSegment;
typedef Elf64_Shdr JnElfSection;
typedef Elf64_Sym  JnElfSymbol;
typedef Elf64_Nhdr JnElfNote;
typedef Elf64_Rela JnElfRelocation;
#define JN_ELF_R_SYM(info)  ((uint32_t)ELF64_R_SYM(info))
#define JN_ELF_R_TYPE(info) ((uint32_t)ELF64_R_TYPE(info))
#else
typedef Elf32_Ehdr JnElfHeader;
typedef Elf32_Phdr JnElfSegment;
typedef Elf32_Shdr JnElfSection;
typedef Elf32_Sym  JnElfSymbol;
typedef Elf32_Nhdr JnElfNote;
typedef Elf32_Rela JnElfRelocation;    /* of a patch; the compiler writes Elf32_Rel, which is its beginning */
#define JN_ELF_R_SYM(info)  ((uint32_t)ELF32_R_SYM(info))
#define JN_ELF_R_TYPE(info) ((uint32_t)ELF32_R_TYPE(info))
#endif

static const JnElfSymbol*  jn_syms;
static const JnElfSection* jn_sections;

static int jn_elf_type(const JnElfSymbol* s) {
    if (s->st_shndx == SHN_UNDEF) return JN_SYM_NONE;
    switch (s->st_info & 15) {
        case STT_FUNC:   return JN_SYM_FUNCTION;
        case STT_OBJECT: return JN_SYM_DATA;
        case STT_NOTYPE: return JN_SYM_LABEL;
        case STT_TLS:    return JN_SYM_THREAD;
        case STT_FILE:   return JN_SYM_FILE;
        default:         return JN_SYM_NONE;
    }
}

static int jn_sym_type(uint32_t i) { return jn_elf_type(&jn_syms[i]); }
static uint64_t jn_sym_value(uint32_t i) { return jn_syms[i].st_value; }
static uint64_t jn_sym_size(uint32_t i) { return jn_syms[i].st_size; }
static const char* jn_sym_name(uint32_t i) { return jn_sym_names + jn_syms[i].st_name; }
static int jn_sym_rank(uint32_t i) { return jn_syms[i].st_info >> 4; }
static int jn_sym_local(uint32_t i) { return jn_sym_rank(i) == STB_LOCAL; }
static int jn_sym_hidden(uint32_t i) { return ELF64_ST_VISIBILITY(jn_syms[i].st_other) == STV_HIDDEN; }
/* The visibility tells what was static in the source. */
static int jn_static_is_twice(const char* name) { (void)name; return 0; }    /* the format tells the source */
static void jn_static_found(const char* name) { (void)name; }
static void jn_statics_end(void) {}
static int jn_sym_writable(uint32_t i) { return (jn_sections[jn_syms[i].st_shndx].sh_flags & SHF_WRITE) != 0; }

static int jn_symbols_map(void) {
    int fd = open("/proc/self/exe", O_RDONLY | O_CLOEXEC);
    struct stat st;
    if (fd < 0) return 0;
    if (fstat(fd, &st) == 0 && st.st_size > (off_t)sizeof(JnElfHeader)) {
        void* map = mmap(NULL, (size_t)st.st_size, PROT_READ, MAP_PRIVATE, fd, 0);
        if (map != MAP_FAILED) {
            jn_exe = map;
            jn_exe_size = (size_t)st.st_size;
        }
    }
    close(fd);
    if (jn_exe == NULL) return 0;
    const JnElfHeader* eh = (const JnElfHeader*)jn_exe;
    if (eh->e_type != ET_EXEC || eh->e_shoff + (uint64_t)eh->e_shnum * sizeof(JnElfSection) > jn_exe_size) return 0;
    const JnElfSegment* ph = (const JnElfSegment*)(jn_exe + eh->e_phoff);
    for (int i = 0; i < eh->e_phnum; i++) {
        if (ph[i].p_type == PT_GNU_RELRO) {
            jn_relro_from = ph[i].p_vaddr;
            jn_relro_to = ph[i].p_vaddr + ph[i].p_memsz;
        }
        if (ph[i].p_type != PT_TLS) continue;
        uint64_t align = ph[i].p_align ? ph[i].p_align : 1;
        (void)align;
#if defined(__aarch64__)
        jn_tls_end = -(int64_t)((16 + align - 1) / align * align);    /* behind the 16 bytes at the thread pointer */
#elif defined(__arm__)
        jn_tls_end = -(int64_t)((8 + align - 1) / align * align);     /* behind the 8 bytes there */
#elif defined(__powerpc64__)
        jn_tls_end = 0x7000;                                         /* the thread pointer is that far behind the start */
#elif defined(__riscv)
        jn_tls_end = 0;                                              /* right at the thread pointer */
#else
        jn_tls_end = (int64_t)((ph[i].p_memsz + align - 1) / align * align);
#endif
    }
    jn_sections = (const JnElfSection*)(jn_exe + eh->e_shoff);
    for (int i = 0; i < eh->e_shnum; i++) {
        const JnElfSection* sh = &jn_sections[i];
        if (sh->sh_type == SHT_SYMTAB) {
            jn_syms = (const JnElfSymbol*)(jn_exe + sh->sh_offset);
            jn_sym_count = (uint32_t)(sh->sh_size / sizeof(JnElfSymbol));
            jn_sym_names = jn_exe + jn_sections[sh->sh_link].sh_offset;
        } else if (sh->sh_type == SHT_NOTE) {
            const JnElfNote* note = (const JnElfNote*)(jn_exe + sh->sh_offset);
            if (note->n_type != NT_GNU_BUILD_ID || note->n_descsz > 20 || note->n_namesz != 4) continue;
            const unsigned char* id = (const unsigned char*)(note + 1) + 4;
            for (uint32_t k = 0; k < note->n_descsz; k++) snprintf(jn_build_id + 2 * k, 3, "%02x", id[k]);
        }
    }
    return jn_syms != NULL;
}

/* Where a thread-local variable of the program lies, seen from the thread pointer. */
static int64_t jn_sym_thread_offset(uint32_t i) { return (int64_t)jn_syms[i].st_value - jn_tls_end; }

static int jn_object_read(JnObject* o, const char* object, size_t size) {
    const JnElfHeader* eh = (const JnElfHeader*)object;
    if (size < sizeof(*eh) || memcmp(eh->e_ident, ELFMAG, SELFMAG) != 0 || eh->e_type != ET_REL || eh->e_machine != JN_CPU_ELF
        || eh->e_shoff + (uint64_t)eh->e_shnum * sizeof(JnElfSection) > size) return 0;
    const JnElfSection* sections = (const JnElfSection*)(object + eh->e_shoff);
    const char* section_names = object + sections[eh->e_shstrndx].sh_offset;
    size_t relocations = 0;
    for (int i = 1; i < eh->e_shnum; i++) {
        if (sections[i].sh_type == SHT_SYMTAB) o->symbol_count = sections[i].sh_size / sizeof(JnElfSymbol);
        if (sections[i].sh_type == SHT_RELA) relocations += sections[i].sh_size / sizeof(JnElfRelocation);
        if (sections[i].sh_type == SHT_REL) relocations += sections[i].sh_size / offsetof(JnElfRelocation, r_addend);
    }
    o->section_count = eh->e_shnum;
    o->sections = calloc(o->section_count, sizeof(*o->sections));
    o->symbols = calloc(o->symbol_count + 1, sizeof(*o->symbols));
    o->relocations = malloc((relocations + 1) * sizeof(*o->relocations));
    if (o->sections == NULL || o->symbols == NULL || o->relocations == NULL) return 0;
    o->symbols[0].name = "";
    for (int i = 1; i < eh->e_shnum; i++) {
        const JnElfSection* sh = &sections[i];
        JnObjectSection* s = &o->sections[i];
        s->name = section_names + sh->sh_name;
        if (sh->sh_type == SHT_SYMTAB) {
            const JnElfSymbol* symbols = (const JnElfSymbol*)(object + sh->sh_offset);
            const char* names = object + sections[sh->sh_link].sh_offset;
            for (size_t k = 1; k < o->symbol_count; k++) {
                const JnElfSymbol* from = &symbols[k];
                int defined = from->st_shndx != SHN_UNDEF && from->st_shndx < SHN_LORESERVE;
                o->symbols[k] = (JnObjectSymbol){
                    .name = names + from->st_name, .value = from->st_value, .size = from->st_size,
                    .section = defined ? from->st_shndx : 0, .absolute = from->st_shndx == SHN_ABS,
                    .function = (from->st_info & 15) == STT_FUNC, .data = (from->st_info & 15) == STT_OBJECT,
                    .label = (from->st_info & 15) == STT_NOTYPE,
                    .local = from->st_info >> 4 == STB_LOCAL, .weak = from->st_info >> 4 == STB_WEAK,
                };
            }
        } else if (sh->sh_type == SHT_RELA || sh->sh_type == SHT_REL) {
            if (sh->sh_info >= eh->e_shnum || !(sections[sh->sh_info].sh_flags & SHF_ALLOC)) continue;
            size_t step = sh->sh_type == SHT_RELA ? sizeof(JnElfRelocation) : offsetof(JnElfRelocation, r_addend);
            for (size_t from = 0; from + step <= sh->sh_size; from += step) {
                const JnElfRelocation* r = (const JnElfRelocation*)(object + sh->sh_offset + from);
#if UINTPTR_MAX > UINT32_MAX
                int64_t addend = r->r_addend;
#else
                int64_t addend = sh->sh_type == SHT_RELA ? r->r_addend
                    : jn_cpu_addend(object + sections[sh->sh_info].sh_offset + r->r_offset, JN_ELF_R_TYPE(r->r_info));
#endif
                int fix = jn_cpu_relocation(JN_ELF_R_TYPE(r->r_info));
#ifdef __i386__
                /* Here only calls and jumps count from the instruction. */
                if (fix == JN_FIX_NEAR && (sections[sh->sh_info].sh_flags & SHF_EXECINSTR)) fix = JN_FIX_CALL;
#endif
                o->relocations[o->relocation_count++] = (JnRelocation){
                    sh->sh_info, JN_ELF_R_SYM(r->r_info), r->r_offset, addend, fix, JN_ELF_R_TYPE(r->r_info)};
            }
        }
        if (!(sh->sh_flags & SHF_ALLOC) || (sh->sh_flags & SHF_TLS)) continue;
        s->used = 1;
        s->code = (sh->sh_flags & SHF_EXECINSTR) != 0;
        s->bytes = sh->sh_type != SHT_NOBITS ? object + sh->sh_offset : NULL;
        s->size = sh->sh_size;
        s->align = sh->sh_addralign ? sh->sh_addralign : 1;
#ifdef __arm__
        s->unwind = strncmp(s->name, ".ARM.exidx", 10) == 0;
#else
        s->unwind = strcmp(s->name, ".eh_frame") == 0;
#endif
        s->faultmap = strcmp(s->name, ".llvm_faultmaps") == 0;
    }
    return o->symbol_count > 0;
}

#ifdef __arm__
/* This system knows one sorted table for each file that the program loaded. New code has a table for each object,
 * and the program answers the question for it before the system does. */
typedef struct {
    uint32_t start;     /* function, 31 bits, relative to this word */
    uint32_t unwind;    /* what to do, or where it is written, relative to this word */
} JnUnwindEntry;

typedef struct {
    uintptr_t            from, to;
    const JnUnwindEntry* entries;
    int                  count;
} JnUnwindTable;

#define JN_UNWIND_TABLES 8192
static JnUnwindTable jn_unwind_tables[JN_UNWIND_TABLES];
static uint32_t      jn_unwind_table_count;

static void* jn_arena_data(size_t size, size_t align);
static int jn_in_arena(uintptr_t pc);

static uintptr_t jn_unwind_target(const uint32_t* word) { return (uintptr_t)word + (uintptr_t)((int32_t)(*word << 1) >> 1); }

static int jn_compare_unwind(const void* a, const void* b) {
    uintptr_t x = jn_unwind_target(*(const uint32_t* const*)a), y = jn_unwind_target(*(const uint32_t* const*)b);
    return x < y ? -1 : x > y;
}

const void* __gnu_Unwind_Find_exidx(uintptr_t pc, int* count) {
    static const void* (*next)(uintptr_t, int*);
    if (jn_in_arena(pc)) {
        uint32_t lo = 0, hi = __atomic_load_n(&jn_unwind_table_count, __ATOMIC_ACQUIRE);
        while (lo < hi) {
            uint32_t mid = (lo + hi) / 2;
            if (jn_unwind_tables[mid].from <= pc) lo = mid + 1; else hi = mid;
        }
        const JnUnwindTable* t = lo > 0 ? &jn_unwind_tables[lo - 1] : NULL;
        *count = t != NULL && pc < t->to ? t->count : 0;
        return *count > 0 ? t->entries : NULL;
    }
    if (next == NULL) next = (const void* (*)(uintptr_t, int*))dlsym(RTLD_NEXT, "__gnu_Unwind_Find_exidx");
    *count = 0;
    return next != NULL ? next(pc, count) : NULL;
}

static int jn_object_unwind(const JnObject* o) {
    size_t n = 0, k = 0;
    for (size_t i = 1; i < o->section_count; i++) if (o->sections[i].unwind && o->sections[i].address != 0) n += o->sections[i].size / 8;
    if (n == 0) return 1;
    const uint32_t** from = malloc(n * sizeof(*from));
    JnUnwindEntry* entries = jn_unwind_table_count < JN_UNWIND_TABLES ? jn_arena_data(n * sizeof(*entries), 16) : NULL;
    if (from == NULL || entries == NULL) {
        free(from);
        return 0;
    }
    for (size_t i = 1; i < o->section_count; i++) {
        if (!o->sections[i].unwind || o->sections[i].address == 0) continue;
        for (size_t at = 0; at + 8 <= o->sections[i].size; at += 8) from[k++] = (const uint32_t*)(uintptr_t)(o->sections[i].address + at);
    }
    qsort(from, n, sizeof(*from), jn_compare_unwind);
    for (size_t i = 0; i < n; i++) {
        uint32_t rule = from[i][1];
        entries[i].start = (uint32_t)(jn_unwind_target(from[i]) - (uintptr_t)&entries[i].start) & 0x7fffffff;
        /* 1: nobody goes on from here; highest bit: the rule itself */
        entries[i].unwind = rule == 1 || rule >> 31 ? rule : (uint32_t)(jn_unwind_target(&from[i][1]) - (uintptr_t)&entries[i].unwind) & 0x7fffffff;
    }
    free(from);
    jn_unwind_tables[jn_unwind_table_count] = (JnUnwindTable){(uintptr_t)o->text_at, (uintptr_t)o->stubs_at, entries, (int)n};
    __atomic_store_n(&jn_unwind_table_count, jn_unwind_table_count + 1, __ATOMIC_RELEASE);
    return 1;
}
#else
extern void __register_frame(void*);

/* The table of the unwinder ends with a zero word: jn_code_load leaves room for it. */
static int jn_object_unwind(const JnObject* o) {
    for (size_t i = 1; i < o->section_count; i++)
        if (o->sections[i].unwind && o->sections[i].address != 0) __register_frame((void*)(uintptr_t)o->sections[i].address);
    return 1;
}
#endif
