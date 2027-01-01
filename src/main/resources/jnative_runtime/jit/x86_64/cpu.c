/* x86-64: jumps between versions of a function, address fixes in new code, and what a sample shows. */

#include <cpuid.h>

#define JN_CPU_ELF  62      /* EM_X86_64 */

/* For functions that are called where the caller has saved nothing but what it uses itself. */
#define JN_GENERAL_REGISTERS , target("general-regs-only")
#define JN_CPU_COFF 0x8664

#ifdef _WIN32
#define JN_CONTEXT_PC(context) ((context)->Rip)

/* place: where the object file has the number that the address is added to. */
static void jn_cpu_relocation(JnRelocation* r, const char* place) {
    int32_t narrow;
    memcpy(&narrow, place, 4);
    r->addend = narrow;
    switch (r->type) {
        case IMAGE_REL_AMD64_ABSOLUTE: r->fix = JN_FIX_NONE; return;
        case IMAGE_REL_AMD64_ADDR64:   r->fix = JN_FIX_WORD; memcpy(&r->addend, place, 8); return;
        case IMAGE_REL_AMD64_ADDR32:   r->fix = JN_FIX_UNSIGNED; return;
        case IMAGE_REL_AMD64_ADDR32NB: r->fix = JN_FIX_IMAGE; return;
        case IMAGE_REL_AMD64_SECREL:   r->fix = JN_FIX_SIGNED; return;    /* only for names that stand for an offset */
        case IMAGE_REL_AMD64_REL32: case IMAGE_REL_AMD64_REL32_1: case IMAGE_REL_AMD64_REL32_2:
        case IMAGE_REL_AMD64_REL32_3: case IMAGE_REL_AMD64_REL32_4: case IMAGE_REL_AMD64_REL32_5: {
            /* The format does not tell calls from other uses; the byte before does: it is never the same for data. */
            unsigned char before = r->offset > 0 ? (unsigned char)place[-1] : 0;
            int jumps = before == 0xe8 || before == 0xe9 || (before >> 4 == 8 && r->offset > 1 && (unsigned char)place[-2] == 0x0f);
            r->fix = jumps ? JN_FIX_CALL : JN_FIX_NEAR;
            r->addend -= 4 + (r->type - IMAGE_REL_AMD64_REL32);
            return;
        }
        default: r->fix = JN_FIX_UNKNOWN;
    }
}
#else
static int jn_cpu_relocation(uint32_t type) {
    switch (type) {
        case 0:  return JN_FIX_NONE;
        case 1:  return JN_FIX_WORD;        /* R_X86_64_64 */
        case 2:  return JN_FIX_NEAR;        /* R_X86_64_PC32 */
        case 4:  return JN_FIX_CALL;        /* R_X86_64_PLT32 */
        case 9: case 41: case 42: return JN_FIX_TABLE; /* R_X86_64_GOTPCREL, GOTPCRELX, REX_GOTPCRELX */
        case 10: return JN_FIX_UNSIGNED;    /* R_X86_64_32 */
        case 11: return JN_FIX_SIGNED;      /* R_X86_64_32S */
        case 18: return JN_FIX_WORD;        /* R_X86_64_TPOFF64 */
        case 23: return JN_FIX_SIGNED;      /* R_X86_64_TPOFF32 */
        case 24: return JN_FIX_DISTANCE;    /* R_X86_64_PC64 */
        default: return JN_FIX_UNKNOWN;
    }
}
#endif

#ifdef _WIN32
#define JN_FIX_IMAGE_BASE (uintptr_t)&__ImageBase
#else
#define JN_FIX_IMAGE_BASE 0
#endif

/* Writes the value into the code or data at "where", which will run at "at". 0: out of reach. */
static int jn_cpu_fix(char* where, uint64_t at, int fix, int64_t value) {
    switch (fix) {
        case JN_FIX_DISTANCE:
            value -= (int64_t)at;
            /* fall through */
        case JN_FIX_WORD:
            memcpy(where, &value, 8);
            return 1;
        case JN_FIX_IMAGE:
            value -= (int64_t)JN_FIX_IMAGE_BASE;
            /* fall through */
        case JN_FIX_UNSIGNED:
            if ((uint64_t)value > UINT32_MAX) return 0;
            break;
        case JN_FIX_NEAR:
        case JN_FIX_CALL:
        case JN_FIX_TABLE:
            value -= (int64_t)at;
            /* fall through */
        default:
            if (value != (int32_t)value) return 0;
    }
    int32_t narrow = (int32_t)value;
    memcpy(where, &narrow, 4);
    return 1;
}

/* Whether the symbol of such a relocation is the instruction that has the other half of the address. */
static int jn_cpu_paired(int fix) { (void)fix; return 0; }

/* How the address of a table entry itself is written when the relocation asks for one, or 0. */
static int jn_cpu_table(int fix) { return fix == JN_FIX_TABLE ? JN_FIX_NEAR : 0; }

/* Everything the program contains lies within 2 GB. */
static int jn_cpu_reaches(uint64_t at, uint64_t target) { (void)at, (void)target; return 1; }

/* A call to a shared library is out of reach: it takes a step in between. */
#define JN_STUB_SIZE 16
static void jn_cpu_stub(char* stub, uint64_t at, uint64_t target) {
    (void)at;
    memcpy(stub, "\xff\x25\x02\x00\x00\x00\xcc\xcc", 8);  /* jmp *2(%rip) */
    memcpy(stub + 8, &target, 8);
}
static uint64_t jn_cpu_stub_target(const char* stub) {
    uint64_t target;
    memcpy(&target, stub + 8, 8);
    return target;
}

/* The entry is one 5-byte nop in the first 8 bytes of an aligned function, so a single aligned
 * store switches it: a thread sees the old or the new instruction, never a mix. */
#define JN_ENTRY_SIZE JN_PATCH_ENTRY_SIZE
#define JN_ENTRY_FRONT 0
static void jn_code_front(char* entry) { (void)entry; }
#define JN_ENTRY_NOP  0x0800441f0full   /* nopl 8(%rax,%rax), as LLVM writes it */

static int jn_code_replaceable(uint64_t entry) {
    if (entry == 0 || (entry & 7) != 0) return 0;
    uint64_t head = *(const uint64_t*)(uintptr_t)entry & 0xffffffffffull;
    return head == JN_ENTRY_NOP || (head & 0xff) == 0xe9;
}

/* target == 0: the nop. */
static int jn_code_redirect(uint64_t entry, uint64_t target) {
    uint64_t word, head = JN_ENTRY_NOP;
    if (!jn_code_replaceable(entry)) return 0;
    memcpy(&word, (void*)(uintptr_t)entry, 8);
    if (target != 0) {
        int64_t delta = (int64_t)(target - (entry + JN_ENTRY_SIZE));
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

/* A call needs no more than the address. */
static uint64_t jn_cpu_call_entry(const char* code, uint64_t target) { (void)code; return target; }
static int jn_cpu_call_away(char* where) { (void)where; return 1; }
static uint64_t jn_cpu_symbol(const char* name) { (void)name; return 0; }

/* Where the built code of a function goes on behind the switch, and where its entry leads now. */
static uint64_t jn_code_behind(uint64_t entry) { return entry + JN_ENTRY_SIZE; }
static uint64_t jn_code_leads(uint64_t entry) {
    uint64_t head = *(const uint64_t*)(uintptr_t)entry & 0xffffffffffull, built = jn_code_behind(entry);
    return head == JN_ENTRY_NOP ? built : built + (uint64_t)(int64_t)(int32_t)(head >> 8);
}

/* Where a frame keeps the frame pointer of its caller, and where its return address. */
static const uintptr_t* jn_frame_up(const uintptr_t* fp) { return fp; }
static const uintptr_t* jn_frame_back(const uintptr_t* fp) { return fp + 1; }

/* The frame pointer of the function that called this one. */
#ifdef _WIN32
static const uintptr_t* jn_frame_above(const uintptr_t* frame);
#define JN_FRAME_ABOVE(frame) jn_frame_above(frame)
#define JN_FRAME_OF_CALLER() jn_frame_above((const uintptr_t*)_AddressOfReturnAddress() - 1)
#else
#define JN_FRAME_OF_CALLER() ((const uintptr_t*)*jn_frame_up((const uintptr_t*)__builtin_frame_address(0)))
#endif

/* Before a function has set up its frame, or after it left it, the frame pointer still belongs to the caller.
 * Returns the return address then, or 0. */
static uintptr_t jn_cpu_caller(uintptr_t pc, uintptr_t sp, uintptr_t fp, uintptr_t link) {
    (void)fp, (void)link;
    const unsigned char* at = (const unsigned char*)pc;
    if (at[0] == 0x48 && at[1] == 0x89 && at[2] == 0xe5) return ((uintptr_t*)sp)[1];                  /* mov %rsp,%rbp */
    if (at[0] == 0x55 || at[0] == 0xc3) return *(uintptr_t*)sp;                                       /* push %rbp; ret */
    return at[0] == 0x0f && at[1] == 0x1f && at[2] == 0x44 && at[3] == 0 && at[4] == 8 ? *(uintptr_t*)sp : 0;      /* the entry */
}

/* The code uses every instruction set of the processor that it was compiled on. */
static uint64_t jn_cpu_features(void) {
    unsigned f[12] = {0}, a, b, c;
    if (__get_cpuid(1, &a, &b, &f[0], &f[1])) {
        if (f[0] & bit_OSXSAVE) __asm__("xgetbv" : "=a"(f[2]), "=d"(f[3]) : "c"(0));
    }
    if (__get_cpuid_count(7, 0, &a, &f[4], &f[5], &f[6])) __get_cpuid_count(7, 1, &f[7], &f[8], &c, &f[9]);
    __get_cpuid(0x80000001, &a, &b, &f[10], &f[11]);
    return jn_name_hash((const char*)f, sizeof(f));
}
