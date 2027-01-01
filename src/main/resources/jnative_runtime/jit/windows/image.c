/* COFF: the names that lld leaves in the file of the program (/debug:symtab), and the objects that LLVM and
 * "jnative reload" write. */

/* The format has neither sizes nor zero-terminated short names, so the names get a table of their own. */
typedef struct {
    uint32_t rva;
    uint32_t size;
    uint32_t name;       /* offset in the names of the file, or with the highest bit in jn_short_names */
    uint8_t  type, local, writable;
} JnCoffSymbol;

static JnCoffSymbol* jn_syms;
static char*         jn_short_names;
static uint32_t      jn_tls_start;     /* where the thread-local variables lie in the image */

#define JN_SHORT_NAME 0x80000000u
#define JN_COFF_RELOCATION 10
#define JN_IMAGE_BASE ((uint64_t)(uintptr_t)&__ImageBase)

/* 32-bit Windows writes "_" in front of the names of C. */
#ifdef __i386__
#define JN_COFF_MORE(name) ((name)[0] == '_')
#else
#define JN_COFF_MORE(name) 0
#endif

static int jn_sym_type(uint32_t i) { return jn_syms[i].type; }
static uint64_t jn_sym_value(uint32_t i) { return JN_IMAGE_BASE + jn_syms[i].rva; }
static uint64_t jn_sym_size(uint32_t i) { return jn_syms[i].size; }
static const char* jn_sym_name(uint32_t i) {
    uint32_t at = jn_syms[i].name;
    return at & JN_SHORT_NAME ? jn_short_names + (at & ~JN_SHORT_NAME) : jn_sym_names + at;
}
static int jn_sym_rank(uint32_t i) { return !jn_syms[i].local; }
static int jn_sym_local(uint32_t i) { return jn_syms[i].local; }
static int jn_sym_hidden(uint32_t i) { (void)i; return 0; }

/* The format does not tell which source a static variable belongs to. If two have one of the same name and the linker has
 * removed one, the other would pass for it. */
static uint64_t* jn_static_names;
static size_t    jn_static_name_count, jn_static_name_cap;

static void jn_static_found(const char* name) {
    if (jn_static_name_count == jn_static_name_cap) {
        size_t cap = jn_static_name_cap ? jn_static_name_cap * 2 : 4096;
        uint64_t* grown = realloc(jn_static_names, cap * sizeof(*grown));
        if (grown == NULL) return;
        jn_static_names = grown;
        jn_static_name_cap = cap;
    }
    jn_static_names[jn_static_name_count++] = jn_name_hash(name, strlen(name));
}

static int jn_compare_hashes(const void* a, const void* b) {
    uint64_t x = *(const uint64_t*)a, y = *(const uint64_t*)b;
    return x < y ? -1 : x > y;
}

/* Only the names that occur twice stay. */
static void jn_statics_end(void) {
    size_t kept = 0;
    qsort(jn_static_names, jn_static_name_count, sizeof(*jn_static_names), jn_compare_hashes);
    for (size_t i = 1; i < jn_static_name_count; i++) if (jn_static_names[i] == jn_static_names[i - 1]) jn_static_names[kept++] = jn_static_names[i];
    jn_static_name_count = kept;
}

static int jn_static_is_twice(const char* name) {
    uint64_t hash = jn_name_hash(name, strlen(name));
    return jn_static_name_count > 0 && bsearch(&hash, jn_static_names, jn_static_name_count, sizeof(hash), jn_compare_hashes) != NULL;
}
static int jn_sym_writable(uint32_t i) { return jn_syms[i].writable; }
static int64_t jn_sym_thread_offset(uint32_t i) { return (int64_t)jn_syms[i].rva - jn_tls_start; }

static int jn_compare_rva(const void* a, const void* b) {
    uint32_t x = jn_syms[*(const uint32_t*)a].rva, y = jn_syms[*(const uint32_t*)b].rva;
    return x < y ? -1 : x > y;
}

static void jn_build_id_find(const IMAGE_NT_HEADERS* nt) {
    IMAGE_DATA_DIRECTORY debug = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_DEBUG];
    const IMAGE_DEBUG_DIRECTORY* d = (const IMAGE_DEBUG_DIRECTORY*)(uintptr_t)(JN_IMAGE_BASE + debug.VirtualAddress);
    for (DWORD i = 0; debug.VirtualAddress != 0 && i < debug.Size / sizeof(*d); i++) {
        const unsigned char* data = (const unsigned char*)(uintptr_t)(JN_IMAGE_BASE + d[i].AddressOfRawData);
        if (d[i].Type != IMAGE_DEBUG_TYPE_CODEVIEW || d[i].SizeOfData < 20 || memcmp(data, "RSDS", 4) != 0) continue;
        for (int k = 0; k < 16; k++) snprintf(jn_build_id + 2 * k, 3, "%02x", data[4 + k]);
        return;
    }
}

static int jn_symbols_map(void) {
    static wchar_t path[32768];
    DWORD n = GetModuleFileNameW(NULL, path, 32768);
    HANDLE file = n > 0 && n < 32768 ? CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, NULL, OPEN_EXISTING, 0, NULL)
                                     : INVALID_HANDLE_VALUE;
    LARGE_INTEGER size = {0};
    if (file == INVALID_HANDLE_VALUE) return 0;
    HANDLE map = GetFileSizeEx(file, &size) ? CreateFileMappingW(file, NULL, PAGE_READONLY, 0, 0, NULL) : NULL;
    if (map != NULL) jn_exe = MapViewOfFile(map, FILE_MAP_READ, 0, 0, 0);
    if (map != NULL) CloseHandle(map);
    CloseHandle(file);
    if (jn_exe == NULL) return 0;
    jn_exe_size = (size_t)size.QuadPart;
    const IMAGE_NT_HEADERS* nt = (const IMAGE_NT_HEADERS*)(jn_exe + ((const IMAGE_DOS_HEADER*)jn_exe)->e_lfanew);
    const IMAGE_SECTION_HEADER* sections = IMAGE_FIRST_SECTION(nt);
    uint32_t section_count = nt->FileHeader.NumberOfSections, count = nt->FileHeader.NumberOfSymbols;
    uint64_t at = nt->FileHeader.PointerToSymbolTable;
    if (at == 0 || count == 0 || at + (uint64_t)count * IMAGE_SIZEOF_SYMBOL + 4 > jn_exe_size) return 0;
    jn_build_id_find(nt);
    IMAGE_DATA_DIRECTORY tls = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_TLS];
    if (tls.VirtualAddress != 0)
        jn_tls_start = (uint32_t)(((const IMAGE_TLS_DIRECTORY*)(uintptr_t)(JN_IMAGE_BASE + tls.VirtualAddress))->StartAddressOfRawData - JN_IMAGE_BASE);
    const char* symbols = jn_exe + at;
    jn_sym_names = symbols + (uint64_t)count * IMAGE_SIZEOF_SYMBOL;
    uint32_t shorts = 0, used = 1;
    for (uint32_t i = 0; i < count; i++) shorts += *(const uint32_t*)(symbols + (size_t)i * IMAGE_SIZEOF_SYMBOL) != 0;
    jn_syms = calloc((size_t)count + 1, sizeof(*jn_syms));
    jn_short_names = malloc((size_t)shorts * 9 + 1);
    uint32_t* order = malloc(((size_t)count + 1) * sizeof(uint32_t));
    if (jn_syms == NULL || jn_short_names == NULL || order == NULL) {
        free(order);
        return 0;
    }
    shorts = 0;
    for (uint32_t i = 0; i < count; i++) {
        const IMAGE_SYMBOL* from = (const IMAGE_SYMBOL*)(symbols + (size_t)i * IMAGE_SIZEOF_SYMBOL);
        uint32_t skip = from->NumberOfAuxSymbols;
        if (from->SectionNumber > 0 && (uint32_t)from->SectionNumber <= section_count) {
            const IMAGE_SECTION_HEADER* section = &sections[from->SectionNumber - 1];
            JnCoffSymbol* s = &jn_syms[used];
            s->rva = section->VirtualAddress + from->Value;
            s->local = from->StorageClass == IMAGE_SYM_CLASS_STATIC;
            s->writable = (section->Characteristics & IMAGE_SCN_MEM_WRITE) != 0;
            s->type = section->VirtualAddress <= jn_tls_start && jn_tls_start - section->VirtualAddress < section->Misc.VirtualSize && jn_tls_start != 0 ? JN_SYM_THREAD
                : from->Type == 0x20 ? JN_SYM_FUNCTION : section->Characteristics & IMAGE_SCN_MEM_EXECUTE ? JN_SYM_LABEL : JN_SYM_DATA;
            if (from->N.Name.Short == 0) {
                s->name = from->N.Name.Long + JN_COFF_MORE(jn_sym_names + from->N.Name.Long);
            } else {
                memcpy(jn_short_names + shorts, from->N.ShortName, 8);
                jn_short_names[shorts + 8] = '\0';
                s->name = JN_SHORT_NAME | (shorts + JN_COFF_MORE(jn_short_names + shorts));
                shorts += 9;
            }
            /* Up to the next name, or the end of the section. */
            s->size = section->VirtualAddress + section->Misc.VirtualSize - s->rva;
            order[used - 1] = used;
            used++;
        }
        i += skip;
    }
    jn_sym_count = used;
    qsort(order, used - 1, sizeof(uint32_t), jn_compare_rva);
    for (uint32_t i = used - 1, next = UINT32_MAX, last = UINT32_MAX; i > 0; i--) {
        JnCoffSymbol* s = &jn_syms[order[i - 1]];
        if (s->rva != last) next = last;
        last = s->rva;
        if (next != UINT32_MAX && next - s->rva < s->size) s->size = next - s->rva;
    }
    free(order);
    return 1;
}

static uint32_t jn_coff_u32(const char* p) {
    uint32_t v;
    memcpy(&v, p, 4);
    return v;
}

static int jn_object_read(JnObject* o, const char* object, size_t size) {
    const IMAGE_FILE_HEADER* h = (const IMAGE_FILE_HEADER*)object;
    if (size < sizeof(*h) || h->Machine != JN_CPU_COFF || h->SizeOfOptionalHeader != 0
        || h->PointerToSymbolTable + (uint64_t)h->NumberOfSymbols * IMAGE_SIZEOF_SYMBOL + 4 > size
        || sizeof(*h) + (uint64_t)h->NumberOfSections * sizeof(IMAGE_SECTION_HEADER) > size) return 0;
    const IMAGE_SECTION_HEADER* sections = (const IMAGE_SECTION_HEADER*)(h + 1);
    const char* symbols = object + h->PointerToSymbolTable;
    const char* names = symbols + (size_t)h->NumberOfSymbols * IMAGE_SIZEOF_SYMBOL;
    size_t relocations = 0, shorts = 0;
    for (uint32_t i = 0; i < h->NumberOfSections; i++) {
        uint32_t n = sections[i].NumberOfRelocations;
        if (sections[i].Characteristics & IMAGE_SCN_LNK_NRELOC_OVFL) n = jn_coff_u32(object + sections[i].PointerToRelocations);
        relocations += n;
    }
    o->section_count = (size_t)h->NumberOfSections + 1;
    o->symbol_count = h->NumberOfSymbols;
    o->sections = calloc(o->section_count, sizeof(*o->sections));
    o->symbols = calloc(o->symbol_count + 1, sizeof(*o->symbols));
    o->relocations = malloc((relocations + 1) * sizeof(*o->relocations));
    o->names = malloc((o->section_count + o->symbol_count) * 9);
    if (o->sections == NULL || o->symbols == NULL || o->relocations == NULL || o->names == NULL) return 0;
    for (size_t i = 0; i < o->symbol_count; i++) {
        const IMAGE_SYMBOL* from = (const IMAGE_SYMBOL*)(symbols + i * IMAGE_SIZEOF_SYMBOL);
        JnObjectSymbol* s = &o->symbols[i];
        if (from->N.Name.Short == 0) {
            s->name = names + from->N.Name.Long;
        } else {
            char* copy = o->names + 9 * shorts++;
            memcpy(copy, from->N.ShortName, 8);
            copy[8] = '\0';
            s->name = copy;
        }
        s->name += JN_COFF_MORE(s->name);
        s->value = from->Value;
        s->section = from->SectionNumber > 0 ? (uint32_t)from->SectionNumber : 0;
        s->absolute = from->SectionNumber == IMAGE_SYM_ABSOLUTE;
        s->function = from->Type == 0x20;
        s->local = from->StorageClass != IMAGE_SYM_CLASS_EXTERNAL && from->StorageClass != IMAGE_SYM_CLASS_WEAK_EXTERNAL;
        s->weak = from->StorageClass == IMAGE_SYM_CLASS_WEAK_EXTERNAL;
        /* The name of a section is no function, and these stand at its start. */
        int part = from->StorageClass == IMAGE_SYM_CLASS_STATIC && from->NumberOfAuxSymbols > 0;
        s->label = !part && !s->function;
        for (int k = from->NumberOfAuxSymbols; k > 0; k--) if (++i < o->symbol_count) o->symbols[i].name = "";
    }
    for (size_t i = 1; i < o->section_count; i++) {
        const IMAGE_SECTION_HEADER* sh = &sections[i - 1];
        JnObjectSection* s = &o->sections[i];
        if (sh->Name[0] == '/') {
            s->name = names + strtoul((const char*)sh->Name + 1, NULL, 10);
        } else {
            char* copy = o->names + 9 * shorts++;
            memcpy(copy, sh->Name, 8);
            copy[8] = '\0';
            s->name = copy;
        }
        if ((sh->Characteristics & (IMAGE_SCN_LNK_REMOVE | IMAGE_SCN_LNK_INFO | IMAGE_SCN_MEM_DISCARDABLE)) || sh->SizeOfRawData == 0
            || strncmp(s->name, ".tls", 4) == 0) continue;
        s->used = 1;
        s->code = (sh->Characteristics & IMAGE_SCN_MEM_EXECUTE) != 0;
        s->bytes = sh->PointerToRawData != 0 ? object + sh->PointerToRawData : NULL;
        s->size = sh->SizeOfRawData;
        s->align = (sh->Characteristics & IMAGE_SCN_ALIGN_MASK) ? (size_t)1 << ((sh->Characteristics >> 20 & 15) - 1) : 16;
        s->unwind = strncmp(s->name, ".pdata", 6) == 0;
        s->faultmap = strcmp(s->name, ".llvm_faultmaps") == 0;
        const char* r = object + sh->PointerToRelocations;
        uint32_t n = sh->NumberOfRelocations;
        if (sh->Characteristics & IMAGE_SCN_LNK_NRELOC_OVFL) {
            n = jn_coff_u32(r) - 1;
            r += JN_COFF_RELOCATION;
        }
        for (; n > 0; n--, r += JN_COFF_RELOCATION) {
            JnRelocation* to = &o->relocations[o->relocation_count++];
            uint16_t type;
            memcpy(&type, r + 8, 2);
            *to = (JnRelocation){(uint32_t)i, jn_coff_u32(r + 4), jn_coff_u32(r), 0, JN_FIX_UNKNOWN, type};
            jn_cpu_relocation(to, s->bytes + to->offset);
        }
    }
    /* No sizes here either: up to the next name of the section. */
    for (size_t i = 0; i < o->symbol_count; i++) {
        JnObjectSymbol* s = &o->symbols[i];
        if (s->section == 0 || !s->function) continue;
        s->size = o->sections[s->section].size - s->value;
        JnObjectSection* section = &o->sections[s->section];
        if (section->first == 0) {
            section->first = (uint32_t)i + 1;
            continue;
        }
        for (uint32_t k = section->first; k != 0; k = (uint32_t)o->symbols[k - 1].next) {
            JnObjectSymbol* other = &o->symbols[k - 1];
            if (other->value < s->value && s->value - other->value < other->size) other->size = s->value - other->value;
            if (other->value > s->value && other->value - s->value < s->size) s->size = other->value - s->value;
        }
        s->next = section->first;
        section->first = (uint32_t)i + 1;
    }
    return 1;
}

#ifdef __i386__
static int jn_object_unwind(const JnObject* o) { (void)o; return 1; }    /* frame pointers are enough */
#else
/* What the system and the sampler look up for a function of the arena. Never freed, like the code. */
typedef struct JnUnwind {
    struct JnUnwind*  next;
    DWORD             count;
    RUNTIME_FUNCTION  functions[];
} JnUnwind;

static JnUnwind* jn_unwinds;

static int jn_compare_unwind(const void* a, const void* b) {
    DWORD x = ((const RUNTIME_FUNCTION*)a)->BeginAddress, y = ((const RUNTIME_FUNCTION*)b)->BeginAddress;
    return x < y ? -1 : x > y;
}

/* Every function has a table of its own; one for the whole object is quicker to search. */
static int jn_object_unwind(const JnObject* o) {
    size_t size = 0;
    for (size_t i = 1; i < o->section_count; i++) if (o->sections[i].unwind && o->sections[i].address != 0) size += o->sections[i].size;
    if (size == 0) return 1;
    JnUnwind* u = malloc(sizeof(*u) + size);
    if (u == NULL) return 0;
    size = 0;
    for (size_t i = 1; i < o->section_count; i++) {
        const JnObjectSection* s = &o->sections[i];
        if (!s->unwind || s->address == 0) continue;
        memcpy((char*)u->functions + size, (void*)(uintptr_t)s->address, s->size);
        size += s->size;
    }
    u->count = (DWORD)(size / sizeof(RUNTIME_FUNCTION));
    qsort(u->functions, u->count, sizeof(RUNTIME_FUNCTION), jn_compare_unwind);
    u->next = jn_unwinds;
    if (!RtlAddFunctionTable(u->functions, u->count, JN_IMAGE_BASE)) return 0;
    __atomic_store_n(&jn_unwinds, u, __ATOMIC_RELEASE);
    return 1;
}
#endif

#ifdef __x86_64__
/* ---------------------------------------------------------------- frames */

static int jn_in_arena(uintptr_t pc);

static const RUNTIME_FUNCTION* jn_unwind_search(const RUNTIME_FUNCTION* table, uint32_t count, uint32_t rva) {
    uint32_t lo = 0, hi = count;
    while (lo < hi) {
        uint32_t mid = (lo + hi) / 2;
        if (table[mid].BeginAddress <= rva) lo = mid + 1; else hi = mid;
    }
    return lo > 0 && rva < table[lo - 1].EndAddress ? &table[lo - 1] : NULL;
}

static const RUNTIME_FUNCTION* jn_unwind_find(uintptr_t pc) {
    static const RUNTIME_FUNCTION* image;
    static uint32_t count;
    uint32_t rva = (uint32_t)(pc - JN_IMAGE_BASE);
    if (jn_in_arena(pc)) {
        for (const JnUnwind* u = __atomic_load_n(&jn_unwinds, __ATOMIC_ACQUIRE); u != NULL; u = u->next) {
            if (rva < u->functions[0].BeginAddress || rva >= u->functions[u->count - 1].EndAddress) continue;
            const RUNTIME_FUNCTION* f = jn_unwind_search(u->functions, u->count, rva);
            if (f != NULL) return f;
        }
        return NULL;
    }
    if (image == NULL) {
        const IMAGE_NT_HEADERS* nt = (const IMAGE_NT_HEADERS*)((const char*)&__ImageBase + __ImageBase.e_lfanew);
        IMAGE_DATA_DIRECTORY table = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXCEPTION];
        count = table.Size / sizeof(RUNTIME_FUNCTION);
        image = (const RUNTIME_FUNCTION*)(uintptr_t)(JN_IMAGE_BASE + table.VirtualAddress);
    }
    return jn_unwind_search(image, count, rva);
}

/* What the function has put on the stack when it has run its first "at" bytes, or -1. A frame pointer changes
 * nothing: only a function that makes room while it runs needs it, and the check of the address found ends the walk there. */
static int32_t jn_frame_put(const RUNTIME_FUNCTION* f, uint32_t at) {
    int32_t size = 0;
    for (int chain = 0; chain < 32; chain++) {
        const uint8_t* info = (const uint8_t*)(uintptr_t)(JN_IMAGE_BASE + (f->UnwindData & ~3u));
        const uint16_t* code = (const uint16_t*)(info + 4);
        uint32_t count = info[2];
        for (uint32_t i = 0; i < count;) {
            int done = (code[i] & 0xff) <= at;
            uint32_t extra = code[i] >> 12;
            switch (code[i] >> 8 & 15) {
                case 0:  size += done ? 8 : 0; i += 1; break;                                       /* push */
                case 1:                                                                             /* a large area */
                    size += !done ? 0 : extra == 0 ? code[i + 1] * 8 : (int32_t)(code[i + 1] | (uint32_t)code[i + 2] << 16);
                    i += extra == 0 ? 2 : 3;
                    break;
                case 2:  size += done ? (int32_t)extra * 8 + 8 : 0; i += 1; break;                  /* a small one */
                case 3: case 6: case 7: i += 1; break;
                case 4: case 8: i += 2; break;
                case 5: case 9: i += 3; break;
                default: return -1;                                                                 /* an interrupt */
            }
        }
        if (!(info[0] >> 3 & UNW_FLAG_CHAININFO)) return size;
        f = (const RUNTIME_FUNCTION*)&code[(count + 1) & ~1u];
        at = UINT32_MAX;
    }
    return -1;
}

/* Functions keep no chain of frame pointers here. A frame is known by the word below its return address, and the table
 * tells how far the one of its caller is away. NULL: not known. */
static const uintptr_t* jn_frame_above(const uintptr_t* frame) {
    const RUNTIME_FUNCTION* f = jn_unwind_find(frame[1] - 1);
    int32_t size = f != NULL ? jn_frame_put(f, UINT32_MAX) : -1;
    if (size < 0 || (size & 7) != 0) return NULL;
    frame += 1 + size / 8;
    return jn_unwind_find(frame[1] - 1) != NULL ? frame : NULL;
}
#endif
