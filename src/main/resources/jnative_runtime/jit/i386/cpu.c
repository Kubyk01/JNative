/* What the JIT has to know about 32-bit x86: relocations, calls, and the switch at the entry of a function. */

#include <cpuid.h>

#define JN_CPU_ELF EM_386
#define JN_CPU_COFF 0x14c

/* For functions that are called where the caller has saved nothing but what it uses itself. */
#define JN_GENERAL_REGISTERS , target("general-regs-only")

enum { JN_FIX_HERE = JN_FIX_CPU,    /* the address of a word with the address */
       JN_FIX_BEFORE };             /* how far the variable lies before the thread pointer */

#ifdef _WIN32
#define JN_CONTEXT_PC(context) ((context)->Eip)

/* place: where the object file has the number that the address is added to. */
static void jn_cpu_relocation(JnRelocation* r, const char* place) {
    int32_t narrow;
    memcpy(&narrow, place, 4);
    r->addend = narrow;
    switch (r->type) {
        case IMAGE_REL_I386_ABSOLUTE: r->fix = JN_FIX_NONE; return;
        case IMAGE_REL_I386_DIR32:    r->fix = JN_FIX_UNSIGNED; return;
        case IMAGE_REL_I386_DIR32NB:  r->fix = JN_FIX_IMAGE; return;
        case IMAGE_REL_I386_SECREL:   r->fix = JN_FIX_SIGNED; return;    /* only for names that stand for an offset */
        case IMAGE_REL_I386_REL32:    r->fix = JN_FIX_CALL; r->addend -= 4; return;    /* nothing else is relative here */
        default: r->fix = JN_FIX_UNKNOWN;
    }
}
#else
static int jn_cpu_relocation(uint32_t type) {
    switch (type) {
        case R_386_NONE: return JN_FIX_NONE;
        case R_386_32: return JN_FIX_UNSIGNED;
        case R_386_PC32: return JN_FIX_NEAR;
        case R_386_PLT32: return JN_FIX_CALL;
        case R_386_TLS_LE: return JN_FIX_SIGNED;
        case R_386_TLS_LE_32: return JN_FIX_BEFORE;
        case R_386_GOT32: case R_386_GOT32X: case R_386_TLS_IE: return JN_FIX_HERE;
        default: return JN_FIX_UNKNOWN;
    }
}

/* This format keeps the addend where the address will be. */
static int64_t jn_cpu_addend(const char* place, uint32_t type) {
    int32_t addend = 0;
    if (type != R_386_NONE) memcpy(&addend, place, 4);
    return addend;
}
#endif

/* Whether the symbol of such a relocation is the instruction that has the other half of the address. */
static int jn_cpu_paired(int fix) { (void)fix; return 0; }

/* How the address of a table entry itself is written when the relocation asks for one, or 0. */
static int jn_cpu_table(int fix) { return fix == JN_FIX_HERE ? JN_FIX_UNSIGNED : 0; }

/* Writes the value into the code or data at "where", which will run at "at". Every distance fits. */
static int jn_cpu_fix(char* where, uint64_t at, int fix, int64_t value) {
    uint32_t narrow = (uint32_t)value;
    if (fix == JN_FIX_NEAR || fix == JN_FIX_CALL) narrow -= (uint32_t)at;
    if (fix == JN_FIX_BEFORE) narrow = 0 - narrow;
#ifdef _WIN32
    if (fix == JN_FIX_IMAGE) narrow -= (uint32_t)(uintptr_t)&__ImageBase;
#endif
    memcpy(where, &narrow, 4);
    return 1;
}

static int jn_cpu_reaches(uint64_t at, uint64_t target) { (void)at, (void)target; return 1; }

#define JN_STUB_SIZE 16
static void jn_cpu_stub(char* stub, uint64_t at, uint64_t target) {
    uint32_t delta = (uint32_t)(target - at) - 5;
    stub[0] = (char)0xe9;                               /* jmp target */
    memcpy(stub + 1, &delta, 4);
    memcpy(stub + 8, &target, 8);
}
static uint64_t jn_cpu_stub_target(const char* stub) {
    uint64_t target;
    memcpy(&target, stub + 8, 8);
    return target;
}

/* The entry is one 5-byte nop in the first 8 bytes of an aligned function, so a single aligned
 * store switches it: a thread sees the old or the new instruction, never a mix. */
#define JN_ENTRY_SIZE 5
#define JN_ENTRY_FRONT 0
static void jn_code_front(char* entry) { (void)entry; }
#define JN_ENTRY_NOP  0x0800441f0full   /* nopl 8(%eax,%eax), see HotCode */

/* This processor aligns 8 bytes only where it is told to, and only then they change at once. */
typedef uint64_t JnEntryWord __attribute__((aligned(8)));

static uint64_t jn_entry_word(uint64_t entry) { return __atomic_load_n((const JnEntryWord*)(uintptr_t)entry, __ATOMIC_RELAXED); }

static int jn_code_replaceable(uint64_t entry) {
    if (entry == 0 || (entry & 7) != 0) return 0;
    uint64_t head = jn_entry_word(entry) & 0xffffffffffull;
    return head == JN_ENTRY_NOP || (head & 0xff) == 0xe9;
}

/* target == 0: the nop. */
static int jn_code_redirect(uint64_t entry, uint64_t target) {
    if (!jn_code_replaceable(entry)) return 0;
    uint64_t head = target == 0 ? JN_ENTRY_NOP : 0xe9 | (uint64_t)(uint32_t)(target - (entry + JN_ENTRY_SIZE)) << 8;
    void* at = (void*)(uintptr_t)entry;
    uint64_t word = (jn_entry_word(entry) & ~0xffffffffffull) | head;
    if (!jn_code_protect(at, 8, PROT_READ | PROT_WRITE | PROT_EXEC)) return 0;
    __atomic_store_n((JnEntryWord*)at, word, __ATOMIC_SEQ_CST);
    jn_code_protect(at, 8, PROT_READ | PROT_EXEC);
    jn_code_sync();
    return 1;
}

/* A call needs no more than the address. */
static uint64_t jn_cpu_call_entry(const char* code, uint64_t target) { (void)code; return target; }
static int jn_cpu_call_away(char* where) { (void)where; return 1; }
#ifdef _WIN32
/* Where the block of a thread keeps its variables: a number that only the linker knows by a name. */
static uint64_t jn_cpu_symbol(const char* name) { return strcmp(name, "_tls_array") == 0 ? 0x2c : 0; }
#else
static uint64_t jn_cpu_symbol(const char* name) { (void)name; return 0; }
#endif

/* Where the built code of a function goes on behind the switch, and where its entry leads now. */
static uint64_t jn_code_behind(uint64_t entry) { return entry + JN_ENTRY_SIZE; }
static uint64_t jn_code_leads(uint64_t entry) {
    uint64_t head = jn_entry_word(entry) & 0xffffffffffull, built = jn_code_behind(entry);
    return head == JN_ENTRY_NOP ? built : (uint32_t)(built + (head >> 8));
}

/* Where a frame keeps the frame pointer of its caller, and where its return address. */
static const uintptr_t* jn_frame_up(const uintptr_t* fp) { return fp; }
static const uintptr_t* jn_frame_back(const uintptr_t* fp) { return fp + 1; }

/* The frame pointer of the function that called this one. */
#define JN_FRAME_OF_CALLER() ((const uintptr_t*)*jn_frame_up((const uintptr_t*)__builtin_frame_address(0)))

/* Before a function has set up its frame, or after it left it, the frame pointer still belongs to the caller.
 * Returns the return address then, or 0. */
static uintptr_t jn_cpu_caller(uintptr_t pc, uintptr_t sp, uintptr_t fp, uintptr_t link) {
    (void)fp, (void)link;
    const unsigned char* at = (const unsigned char*)pc;
    if (at[0] == 0x89 && at[1] == 0xe5) return ((uintptr_t*)sp)[1];                                   /* mov %esp,%ebp */
    if (at[0] == 0x55 || at[0] == 0xc3) return *(uintptr_t*)sp;                                       /* push %ebp; ret */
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
