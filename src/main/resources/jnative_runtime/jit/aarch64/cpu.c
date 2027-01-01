/* What the JIT has to know about ARM64: relocations, calls, and the switch at the entry of a function. */

#ifndef _WIN32
#include <sys/auxv.h>
#endif

#define JN_CPU_ELF  EM_AARCH64
#define JN_CPU_COFF IMAGE_FILE_MACHINE_ARM64

#define JN_GENERAL_REGISTERS    /* jn_reload_enter saves the others, too */

/* An instruction holds only a part of an address: the page or what follows it, counted in units of the access. */
enum {
    JN_FIX_PAGE = JN_FIX_CPU, JN_FIX_LOW, JN_FIX_LOW2, JN_FIX_LOW4, JN_FIX_LOW8, JN_FIX_LOW16, JN_FIX_HIGH,
    JN_FIX_ADR, JN_FIX_BRANCH19, JN_FIX_BRANCH14, JN_FIX_MOVE0, JN_FIX_MOVE1, JN_FIX_MOVE2, JN_FIX_MOVE3,
    JN_FIX_TABLE_PAGE, JN_FIX_TABLE_LOW
};

#ifdef _WIN32
#define JN_CONTEXT_PC(context) ((context)->Pc)

/* The signed number in "bits" bits of an instruction. */
static int64_t jn_cpu_number(uint32_t code, int at, int bits) { return (int64_t)((uint64_t)code << (64 - at - bits)) >> (64 - bits); }

/* place: where the object file has the instruction or number that the address is added to. */
static void jn_cpu_relocation(JnRelocation* r, const char* place) {
    uint32_t code;
    memcpy(&code, place, 4);
    int unit = (int)(code >> 30) + ((code & 0x4800000) == 0x4800000 ? 4 : 0);    /* size of an access as a power of 2 */
    r->addend = (int32_t)code;
    switch (r->type) {
        case IMAGE_REL_ARM64_ABSOLUTE: r->fix = JN_FIX_NONE; return;
        case IMAGE_REL_ARM64_ADDR64:   r->fix = JN_FIX_WORD; memcpy(&r->addend, place, 8); return;
        case IMAGE_REL_ARM64_ADDR32:   r->fix = JN_FIX_UNSIGNED; return;
        case IMAGE_REL_ARM64_ADDR32NB: r->fix = JN_FIX_IMAGE; return;
        case IMAGE_REL_ARM64_SECREL:   r->fix = JN_FIX_SIGNED; return;    /* only for names that stand for an offset */
        case 0x11: r->fix = JN_FIX_NEAR; r->addend -= 4; return;    /* IMAGE_REL_ARM64_REL32; older headers lack these two names */
        case IMAGE_REL_ARM64_BRANCH26: r->fix = JN_FIX_CALL; r->addend = jn_cpu_number(code, 0, 26) * 4; return;
        case IMAGE_REL_ARM64_BRANCH19: r->fix = JN_FIX_BRANCH19; r->addend = jn_cpu_number(code, 5, 19) * 4; return;
        case 0x10:                     r->fix = JN_FIX_BRANCH14; r->addend = jn_cpu_number(code, 5, 14) * 4; return;
        case IMAGE_REL_ARM64_PAGEBASE_REL21:
        case IMAGE_REL_ARM64_REL21:
            r->fix = r->type == IMAGE_REL_ARM64_REL21 ? JN_FIX_ADR : JN_FIX_PAGE;
            r->addend = jn_cpu_number(code, 5, 19) * 4 + (code >> 29 & 3);
            return;
        case IMAGE_REL_ARM64_PAGEOFFSET_12A: case IMAGE_REL_ARM64_SECREL_LOW12A:
            r->fix = JN_FIX_LOW;
            r->addend = code >> 10 & 0xfff;
            return;
        case IMAGE_REL_ARM64_SECREL_HIGH12A:
            r->fix = JN_FIX_HIGH;
            r->addend = (int64_t)(code >> 10 & 0xfff) << 12;
            return;
        case IMAGE_REL_ARM64_PAGEOFFSET_12L: case IMAGE_REL_ARM64_SECREL_LOW12L:
            r->fix = unit <= 4 ? JN_FIX_LOW + unit : JN_FIX_UNKNOWN;
            r->addend = (int64_t)(code >> 10 & 0xfff) << unit;
            return;
        default: r->fix = JN_FIX_UNKNOWN;
    }
}
#else
static int jn_cpu_relocation(uint32_t type) {
    switch (type) {
        case R_AARCH64_NONE: return JN_FIX_NONE;
        case R_AARCH64_ABS64: case R_AARCH64_TLS_TPREL: return JN_FIX_WORD;
        case R_AARCH64_ABS32: return JN_FIX_UNSIGNED;
        case R_AARCH64_PREL64: return JN_FIX_DISTANCE;
        case R_AARCH64_PREL32: return JN_FIX_NEAR;
        case R_AARCH64_CALL26: case R_AARCH64_JUMP26: return JN_FIX_CALL;
        case R_AARCH64_ADR_PREL_PG_HI21: case R_AARCH64_ADR_PREL_PG_HI21_NC: return JN_FIX_PAGE;
        case R_AARCH64_ADD_ABS_LO12_NC: case R_AARCH64_LDST8_ABS_LO12_NC:
        case R_AARCH64_TLSLE_ADD_TPREL_LO12: case R_AARCH64_TLSLE_ADD_TPREL_LO12_NC:
        case R_AARCH64_TLSLE_LDST8_TPREL_LO12: case R_AARCH64_TLSLE_LDST8_TPREL_LO12_NC: return JN_FIX_LOW;
        case R_AARCH64_LDST16_ABS_LO12_NC:
        case R_AARCH64_TLSLE_LDST16_TPREL_LO12: case R_AARCH64_TLSLE_LDST16_TPREL_LO12_NC: return JN_FIX_LOW2;
        case R_AARCH64_LDST32_ABS_LO12_NC:
        case R_AARCH64_TLSLE_LDST32_TPREL_LO12: case R_AARCH64_TLSLE_LDST32_TPREL_LO12_NC: return JN_FIX_LOW4;
        case R_AARCH64_LDST64_ABS_LO12_NC:
        case R_AARCH64_TLSLE_LDST64_TPREL_LO12: case R_AARCH64_TLSLE_LDST64_TPREL_LO12_NC: return JN_FIX_LOW8;
        case R_AARCH64_LDST128_ABS_LO12_NC:
        case 0x23a: case 0x23b: return JN_FIX_LOW16;    /* TLSLE_LDST128_TPREL_LO12, .._NC: glibc has no name for them */
        case R_AARCH64_TLSLE_ADD_TPREL_HI12: return JN_FIX_HIGH;
        case R_AARCH64_ADR_PREL_LO21: return JN_FIX_ADR;
        case R_AARCH64_LD_PREL_LO19: case R_AARCH64_CONDBR19: return JN_FIX_BRANCH19;
        case R_AARCH64_TSTBR14: return JN_FIX_BRANCH14;
        case R_AARCH64_MOVW_UABS_G0: case R_AARCH64_MOVW_UABS_G0_NC: return JN_FIX_MOVE0;
        case R_AARCH64_MOVW_UABS_G1: case R_AARCH64_MOVW_UABS_G1_NC: return JN_FIX_MOVE1;
        case R_AARCH64_MOVW_UABS_G2: case R_AARCH64_MOVW_UABS_G2_NC: return JN_FIX_MOVE2;
        case R_AARCH64_MOVW_UABS_G3: return JN_FIX_MOVE3;
        case R_AARCH64_ADR_GOT_PAGE: return JN_FIX_TABLE_PAGE;
        case R_AARCH64_LD64_GOT_LO12_NC: return JN_FIX_TABLE_LOW;
        default: return JN_FIX_UNKNOWN;
    }
}
#endif

/* Whether the symbol of such a relocation is the instruction that has the other half of the address. */
static int jn_cpu_paired(int fix) { (void)fix; return 0; }

/* How the address of a table entry itself is written when the relocation asks for one, or 0. */
static int jn_cpu_table(int fix) { return fix == JN_FIX_TABLE_PAGE ? JN_FIX_PAGE : fix == JN_FIX_TABLE_LOW ? JN_FIX_LOW8 : 0; }

static int jn_cpu_field(char* where, uint32_t mask, uint64_t bits) {
    uint32_t code;
    memcpy(&code, where, 4);
    code = (code & ~mask) | ((uint32_t)bits & mask);
    memcpy(where, &code, 4);
    return 1;
}

/* The same distance in instructions, "bits" wide, at bit "at" of the instruction. */
static int jn_cpu_branch(char* where, int64_t delta, int bits, int at) {
    if ((delta & 3) != 0 || delta >= (int64_t)1 << (bits + 1) || delta < -((int64_t)1 << (bits + 1))) return 0;
    return jn_cpu_field(where, ((1u << bits) - 1) << at, (uint64_t)(delta >> 2) << at);
}

/* Writes the value into the code or data at "where", which will run at "at". 0: out of reach. */
static int jn_cpu_fix(char* where, uint64_t at, int fix, int64_t value) {
    int64_t delta = value - (int64_t)at;
    switch (fix) {
        case JN_FIX_DISTANCE:
            value = delta;
            /* fall through */
        case JN_FIX_WORD:
            memcpy(where, &value, 8);
            return 1;
#ifdef _WIN32
        case JN_FIX_IMAGE:
            value -= (int64_t)(uintptr_t)&__ImageBase;
            fix = JN_FIX_UNSIGNED;
            /* fall through */
        case JN_FIX_SIGNED:
#endif
        case JN_FIX_NEAR:
        case JN_FIX_UNSIGNED: {
            if (fix == JN_FIX_NEAR ? delta != (int32_t)delta : (uint64_t)value > UINT32_MAX) return 0;
            uint32_t narrow = (uint32_t)(fix == JN_FIX_NEAR ? delta : value);
            memcpy(where, &narrow, 4);
            return 1;
        }
        case JN_FIX_CALL:     return jn_cpu_branch(where, delta, 26, 0);
        case JN_FIX_BRANCH19: return jn_cpu_branch(where, delta, 19, 5);
        case JN_FIX_BRANCH14: return jn_cpu_branch(where, delta, 14, 5);
        case JN_FIX_PAGE:
        case JN_FIX_ADR:
            if (fix == JN_FIX_PAGE) delta = (value >> 12) - (int64_t)(at >> 12);
            if (delta >= 1 << 20 || delta < -(1 << 20)) return 0;
            return jn_cpu_field(where, 0x60ffffe0, ((uint64_t)delta & 3) << 29 | ((uint64_t)(delta >> 2) & 0x7ffff) << 5);
        case JN_FIX_LOW: case JN_FIX_LOW2: case JN_FIX_LOW4: case JN_FIX_LOW8: case JN_FIX_LOW16: {
            int unit = fix - JN_FIX_LOW;
            if ((value & ((1 << unit) - 1)) != 0) return 0;
            return jn_cpu_field(where, 0xfffu << 10, (uint64_t)(value & 0xfff) >> unit << 10);
        }
        case JN_FIX_HIGH:
            if (value < 0 || value >= 1 << 24) return 0;
            return jn_cpu_field(where, 0xfffu << 10, (uint64_t)value >> 12 << 10);
        case JN_FIX_MOVE0: case JN_FIX_MOVE1: case JN_FIX_MOVE2: case JN_FIX_MOVE3:
            return jn_cpu_field(where, 0xffffu << 5, ((uint64_t)value >> 16 * (fix - JN_FIX_MOVE0) & 0xffff) << 5);
        default: return 0;
    }
}

/* A direct call covers 128 MB in both directions. */
static int jn_cpu_reaches(uint64_t at, uint64_t target) {
    int64_t delta = (int64_t)(target - at);
    return delta < 1 << 27 && delta >= -(1 << 27);
}

/* x16 and x17 belong to nobody between a call and the function called. */
#define JN_LOAD_X16  0x58000050u    /* ldr x16, .+8 */
#define JN_JUMP_X16  0xd61f0200u    /* br x16 */
#define JN_STUB_SIZE 16
static void jn_cpu_stub(char* stub, uint64_t at, uint64_t target) {
    (void)at;
    uint32_t code[2] = {JN_LOAD_X16, JN_JUMP_X16};
    memcpy(stub, code, 8);
    memcpy(stub + 8, &target, 8);
}
static uint64_t jn_cpu_stub_target(const char* stub) {
    uint64_t target;
    memcpy(&target, stub + 8, 8);
    return target;
}

#define JN_ENTRY_SIZE  4
#define JN_ENTRY_NOP   0xd503201fu
#define JN_ENTRY_JUMP  0x17fffffcu    /* b .-16 */

#ifdef _WIN32
/* Windows compares the beginning of a function with its unwind table, so it cannot have a nop there. The linker leaves
 * 32 bytes of zeros in front of each function (/functionpadmin). They get: the first instruction, to run from its new
 * place, a branch to the second one, the first instruction as it was, and the jump of any length above. One aligned
 * store turns the first instruction into a branch to that jump. */
#define JN_ENTRY_FRONT 32

static void jn_code_front(char* entry) { memset(entry - JN_ENTRY_FRONT, 0, JN_ENTRY_FRONT); }

static int jn_code_replaceable(uint64_t entry) {
    if (entry == 0 || (entry & 15) != 0) return 0;
    const uint32_t* at = (const uint32_t*)(uintptr_t)entry;
    if (at[-4] == JN_LOAD_X16 && at[-3] == JN_JUMP_X16) return 1;
    for (int i = 1; i <= JN_ENTRY_FRONT / 4; i++) if (at[-i] != 0) return 0;
    return 1;
}

/* The same instruction for another place: some count from where they are. 0: it does not reach that far. */
static int jn_code_moved(uint32_t* code, uint64_t from, uint64_t to) {
    uint32_t c = *code;
    int64_t by = (int64_t)(from - to);
    char* at = (char*)code;
    if ((c & 0x7c000000) == 0x14000000) return jn_cpu_branch(at, jn_cpu_number(c, 0, 26) * 4 + by, 26, 0);       /* b, bl */
    if ((c & 0x7e000000) == 0x36000000) return jn_cpu_branch(at, jn_cpu_number(c, 5, 14) * 4 + by, 14, 5);       /* tbz, tbnz */
    if ((c & 0x7e000000) == 0x34000000 || (c & 0xff000000) == 0x54000000 || (c & 0x3b000000) == 0x18000000)
        return jn_cpu_branch(at, jn_cpu_number(c, 5, 19) * 4 + by, 19, 5);                                       /* cbz, b.cond, ldr */
    int64_t field = jn_cpu_number(c, 5, 19) * 4 + (c >> 29 & 3);
    if ((c & 0x9f000000) == 0x90000000) return jn_cpu_fix(at, to, JN_FIX_PAGE, (int64_t)(from & ~4095ull) + field * 4096);
    if ((c & 0x9f000000) == 0x10000000) return jn_cpu_fix(at, to, JN_FIX_ADR, (int64_t)from + field);
    return 1;
}

static int jn_code_prepare(uint64_t entry) {
    uint32_t* front = (uint32_t*)(uintptr_t)(entry - JN_ENTRY_FRONT);
    if (!jn_code_replaceable(entry)) return 0;
    if (front[4] == JN_LOAD_X16) return 1;
    uint32_t first = front[8];
    uint32_t code[JN_ENTRY_FRONT / 4] = {first, JN_ENTRY_NOP, first, 0, JN_LOAD_X16, JN_JUMP_X16};
    if (!jn_code_moved(&code[0], entry, entry - JN_ENTRY_FRONT)) return 0;
    code[1] = 0x14000008;    /* b .+32 */
    if (!jn_code_protect(front, JN_ENTRY_FRONT, PROT_READ | PROT_WRITE | PROT_EXEC)) return 0;
    memcpy(front, code, sizeof(code));
    jn_code_protect(front, JN_ENTRY_FRONT, PROT_READ | PROT_EXEC);
    jn_code_sync();
    return 1;
}

/* Where the built code of a function goes on behind the switch, and where its entry leads now. */
static uint64_t jn_code_behind(uint64_t entry) { return jn_code_prepare(entry) ? entry - JN_ENTRY_FRONT : 0; }
static uint64_t jn_code_leads(uint64_t entry) {
    return *(const uint32_t*)(uintptr_t)entry == JN_ENTRY_JUMP ? *(const uint64_t*)(uintptr_t)(entry - 8) : jn_code_behind(entry);
}

/* target == 0: the first instruction. */
static int jn_code_redirect(uint64_t entry, uint64_t target) {
    if (!jn_code_prepare(entry)) return 0;
    char* front = (char*)(uintptr_t)entry - JN_ENTRY_FRONT;
    if (!jn_code_protect(front, JN_ENTRY_FRONT + JN_ENTRY_SIZE, PROT_READ | PROT_WRITE | PROT_EXEC)) return 0;
    if (target != 0) __atomic_store_n((uint64_t*)(front + JN_ENTRY_FRONT - 8), target, __ATOMIC_RELEASE);
    __atomic_store_n((uint32_t*)(uintptr_t)entry, target != 0 ? JN_ENTRY_JUMP : ((uint32_t*)front)[2], __ATOMIC_SEQ_CST);
    jn_code_protect(front, JN_ENTRY_FRONT + JN_ENTRY_SIZE, PROT_READ | PROT_EXEC);
    jn_code_sync();
    return 1;
}
#else
/* The entry is a nop, and in front of the function is room for the jump of any length above. One aligned store turns
 * the nop into a branch to it. When another version follows, only the address in that jump changes, again at once. */
#define JN_ENTRY_FRONT 16

/* The same room for code that the program did not contain. */
static void jn_code_front(char* entry) {
    for (uint32_t* at = (uint32_t*)(entry - JN_ENTRY_FRONT); at < (uint32_t*)entry; at++) *at = JN_ENTRY_NOP;
}

static int jn_code_replaceable(uint64_t entry) {
    if (entry == 0 || (entry & 7) != 0) return 0;
    const uint32_t* at = (const uint32_t*)(uintptr_t)entry;
    return (at[0] == JN_ENTRY_NOP && ((at[-4] == JN_ENTRY_NOP && at[-3] == JN_ENTRY_NOP) || (at[-4] == JN_LOAD_X16 && at[-3] == JN_JUMP_X16)))
        || (at[0] == JN_ENTRY_JUMP && at[-4] == JN_LOAD_X16);
}

/* target == 0: the nop. */
static int jn_code_redirect(uint64_t entry, uint64_t target) {
    if (!jn_code_replaceable(entry)) return 0;
    char* front = (char*)(uintptr_t)entry - JN_ENTRY_FRONT;
    if (!jn_code_protect(front, JN_ENTRY_FRONT + JN_ENTRY_SIZE, PROT_READ | PROT_WRITE | PROT_EXEC)) return 0;
    if (target != 0) {
        __atomic_store_n((uint64_t*)(front + 8), target, __ATOMIC_RELEASE);
        if (*(uint32_t*)front != JN_LOAD_X16) {
            __atomic_store_n((uint32_t*)front, JN_LOAD_X16, __ATOMIC_RELAXED);
            __atomic_store_n((uint32_t*)(front + 4), JN_JUMP_X16, __ATOMIC_RELAXED);
            __builtin___clear_cache(front, front + 8);
            jn_code_sync();
        }
    }
    __atomic_store_n((uint32_t*)(uintptr_t)entry, target != 0 ? JN_ENTRY_JUMP : JN_ENTRY_NOP, __ATOMIC_SEQ_CST);
    jn_code_protect(front, JN_ENTRY_FRONT + JN_ENTRY_SIZE, PROT_READ | PROT_EXEC);
    jn_code_sync();
    return 1;
}

/* Where the built code of a function goes on behind the switch, and where its entry leads now. */
static uint64_t jn_code_behind(uint64_t entry) { return entry + JN_ENTRY_SIZE; }
static uint64_t jn_code_leads(uint64_t entry) {
    return *(const uint32_t*)(uintptr_t)entry == JN_ENTRY_NOP ? jn_code_behind(entry) : *(const uint64_t*)(uintptr_t)(entry - 8);
}
#endif

/* A call needs no more than the address. */
static uint64_t jn_cpu_call_entry(const char* code, uint64_t target) { (void)code; return target; }
static int jn_cpu_call_away(char* where) { (void)where; return 1; }
static uint64_t jn_cpu_symbol(const char* name) { (void)name; return 0; }

/* Where a frame keeps the frame pointer of its caller, and where its return address. */
static const uintptr_t* jn_frame_up(const uintptr_t* fp) { return fp; }
static const uintptr_t* jn_frame_back(const uintptr_t* fp) { return fp + 1; }

/* The frame pointer of the function that called this one. */
#define JN_FRAME_OF_CALLER() ((const uintptr_t*)*jn_frame_up((const uintptr_t*)__builtin_frame_address(0)))

/* The link register: the caller, unless this function has called something since or has its frame already. */
static uintptr_t jn_cpu_caller(uintptr_t pc, uintptr_t sp, uintptr_t fp, uintptr_t link) {
    if (fp >= sp && (fp & 7) == 0 && fp - sp < 1 << 20 && ((uintptr_t*)fp)[1] == link) return 0;
    return jn_same_function(pc, link - 4) ? 0 : link;
}

/* The code uses every instruction set of the processor that it was compiled on. */
static uint64_t jn_cpu_features(void) {
#ifdef _WIN32
    char f[96];
    for (DWORD i = 0; i < sizeof(f); i++) f[i] = (char)IsProcessorFeaturePresent(i);
#else
    unsigned long f[2] = {getauxval(AT_HWCAP), getauxval(AT_HWCAP2)};
#endif
    return jn_name_hash((const char*)f, sizeof(f));
}
