/* What the JIT has to know about 64-bit PowerPC (ELF v2): relocations, calls, and the switch at the entry of a function. */

#include <asm/ptrace.h>
#include <sys/auxv.h>

#define JN_CPU_ELF EM_PPC64
#define JN_GENERAL_REGISTERS    /* jn_reload_enter saves the others, too */

/* All code of the program shares one value of r2, and finds data relative to it. */
static uint64_t jn_cpu_toc(void) {
    uint64_t toc;
    __asm__("mr %0, 2" : "=r"(toc));
    return toc;
}

/* An address takes two instructions: 16 bits with a carry from the other 16. Those of 8 bytes need a multiple of 4. */
enum {
    JN_FIX_HIGH = JN_FIX_CPU, JN_FIX_LOW, JN_FIX_LOW4, JN_FIX_WHOLE, JN_FIX_WHOLE4,
    JN_FIX_TOC_HIGH, JN_FIX_TOC_LOW, JN_FIX_TOC_LOW4, JN_FIX_FAR_HIGH, JN_FIX_FAR_LOW, JN_FIX_BRANCH14
};

static int jn_cpu_relocation(uint32_t type) {
    switch (type) {
        case R_PPC64_NONE: case R_PPC64_TOCSAVE: return JN_FIX_NONE;
        case R_PPC64_ADDR64: case R_PPC64_TOC: case R_PPC64_TPREL64: return JN_FIX_WORD;
        case R_PPC64_ADDR32: return JN_FIX_UNSIGNED;
        case R_PPC64_REL64: return JN_FIX_DISTANCE;
        case R_PPC64_REL32: return JN_FIX_NEAR;
        case R_PPC64_REL24: return JN_FIX_CALL;
        case R_PPC64_REL14: return JN_FIX_BRANCH14;
        case R_PPC64_ADDR16_HA: case R_PPC64_TPREL16_HA: return JN_FIX_HIGH;
        case R_PPC64_ADDR16_LO: case R_PPC64_TPREL16_LO: return JN_FIX_LOW;
        case R_PPC64_ADDR16_LO_DS: case R_PPC64_TPREL16_LO_DS: return JN_FIX_LOW4;
        case R_PPC64_TPREL16: return JN_FIX_WHOLE;
        case R_PPC64_TPREL16_DS: return JN_FIX_WHOLE4;
        case R_PPC64_TOC16_HA: return JN_FIX_TOC_HIGH;
        case R_PPC64_TOC16_LO: return JN_FIX_TOC_LOW;
        case R_PPC64_TOC16_LO_DS: return JN_FIX_TOC_LOW4;
        case R_PPC64_REL16_HA: return JN_FIX_FAR_HIGH;
        case R_PPC64_REL16_LO: return JN_FIX_FAR_LOW;
        default: return JN_FIX_UNKNOWN;
    }
}

/* Whether the symbol of such a relocation is the instruction that has the other half of the address. */
static int jn_cpu_paired(int fix) { (void)fix; return 0; }

/* How the address of a table entry itself is written when the relocation asks for one, or 0. */
static int jn_cpu_table(int fix) { (void)fix; return 0; }

static int jn_cpu_half(char* where, int64_t value, int kept) {
    uint16_t code;
    if ((value & kept) != 0) return 0;
    memcpy(&code, where, 2);
    code = (uint16_t)((code & kept) | (uint16_t)value);
    memcpy(where, &code, 2);
    return 1;
}

/* The low bits that belong to a load or store instruction and not to its address: two, or four for whole vectors. */
static int jn_cpu_kept(const char* instruction) {
    uint32_t code;
    memcpy(&code, instruction, 4);
    return code >> 26 == 6 || (code >> 26 == 61 && (code & 3) == 1) ? 15 : 3;
}

static int jn_cpu_branch(char* where, int64_t delta, int bits) {
    uint32_t code, mask = (1u << bits) - 4;
    if ((delta & 3) != 0 || delta >= (int64_t)1 << (bits - 1) || delta < -((int64_t)1 << (bits - 1))) return 0;
    memcpy(&code, where, 4);
    code = (code & ~mask) | ((uint32_t)delta & mask);
    memcpy(where, &code, 4);
    return 1;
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
        case JN_FIX_NEAR:
        case JN_FIX_UNSIGNED: {
            if (fix == JN_FIX_NEAR ? delta != (int32_t)delta : (uint64_t)value > UINT32_MAX) return 0;
            uint32_t narrow = (uint32_t)(fix == JN_FIX_NEAR ? delta : value);
            memcpy(where, &narrow, 4);
            return 1;
        }
        case JN_FIX_CALL:     return jn_cpu_branch(where, delta, 26);
        case JN_FIX_BRANCH14: return jn_cpu_branch(where, delta, 16);
        case JN_FIX_WHOLE: case JN_FIX_WHOLE4:
            return value == (int16_t)value && jn_cpu_half(where, value, fix == JN_FIX_WHOLE4 ? jn_cpu_kept(where - (at & 3)) : 0);
        case JN_FIX_TOC_HIGH: case JN_FIX_TOC_LOW: case JN_FIX_TOC_LOW4:
            value -= (int64_t)jn_cpu_toc();
            break;
        case JN_FIX_FAR_HIGH: case JN_FIX_FAR_LOW:
            value = delta;
            break;
        default: break;
    }
    switch (fix) {
        case JN_FIX_HIGH: case JN_FIX_TOC_HIGH: case JN_FIX_FAR_HIGH:
            return value + 0x8000 == (int32_t)(value + 0x8000) && jn_cpu_half(where, (value + 0x8000) >> 16, 0);
        case JN_FIX_LOW: case JN_FIX_TOC_LOW: case JN_FIX_FAR_LOW:
            return jn_cpu_half(where, value & 0xffff, 0);
        case JN_FIX_LOW4: case JN_FIX_TOC_LOW4:
            return jn_cpu_half(where, value & 0xffff, jn_cpu_kept(where - (at & 3)));
        default: return 0;
    }
}

/* A direct call covers 32 MB in both directions. */
static int jn_cpu_reaches(uint64_t at, uint64_t target) {
    int64_t delta = (int64_t)(target - at);
    return delta < (1 << 25) - 8 && delta >= -(1 << 25);
}

#define JN_IS_SETUP(code) ((code)[0] >> 16 == 0x3c4c && (code)[1] >> 16 == 0x3842)    /* addis r2, r12, ..; addi r2, r2, .. */

/* Calls within the program skip the two instructions that set r2. */
static uint64_t jn_cpu_call_entry(const char* code, uint64_t target) {
    uint32_t head[2];
    memcpy(head, code, 8);
    return JN_IS_SETUP(head) ? target + 8 : target;
}

/* The function called may belong to a library with another r2: the nop behind the call gets ours back from where the stub put it. */
#define JN_PPC_NOP 0x60000000u
static int jn_cpu_call_away(char* where) {
    uint32_t next, back = 0xe8410018u;    /* ld r2, 24(r1) */
    memcpy(&next, where + 4, 4);
    if (next != JN_PPC_NOP && next != back) return 0;
    memcpy(where + 4, &back, 4);
    return 1;
}

static uint64_t jn_cpu_symbol(const char* name) { return strcmp(name, ".TOC.") == 0 ? jn_cpu_toc() : 0; }

/* Jumps to the address at "slot". r12 has to name the function for it to find its r2. */
static void jn_cpu_far_jump(uint32_t* code, uint64_t slot) {
    code[0] = 0x3d800000u | (uint32_t)((slot + 0x8000) >> 16 & 0xffff);     /* lis r12, slot */
    code[1] = 0xe98c0000u | (uint32_t)(slot & 0xffff);                      /* ld r12, slot(r12) */
    code[2] = 0x7d8903a6u;                                                  /* mtctr r12 */
    code[3] = 0x4e800420u;                                                  /* bctr */
}

#define JN_STUB_SIZE 32
static void jn_cpu_stub(char* stub, uint64_t at, uint64_t target) {
    uint32_t code[6] = {0xf8410018u};    /* std r2, 24(r1) */
    jn_cpu_far_jump(code + 1, at + 24);
    code[5] = JN_PPC_NOP;
    memcpy(stub, code, 24);
    memcpy(stub + 24, &target, 8);
}
static uint64_t jn_cpu_stub_target(const char* stub) {
    uint64_t target;
    memcpy(&target, stub + 24, 8);
    return target;
}

/* The entry is a nop behind the setup of r2, and in front of the function is room for the jump of any length above. One
 * aligned store turns the nop into a branch to it. When another version follows, only the address in that jump changes. */
#define JN_ENTRY_SIZE  4
#define JN_ENTRY_FRONT 24
#define JN_ENTRY_NOP   JN_PPC_NOP

static uint32_t* jn_code_nop(uint64_t entry) {
    uint32_t* at = (uint32_t*)(uintptr_t)entry;
    return JN_IS_SETUP(at) ? at + 2 : at;
}
static uint32_t jn_code_jump(uint64_t entry) {
    return 0x48000000u | (uint32_t)((entry - JN_ENTRY_FRONT - (uint64_t)(uintptr_t)jn_code_nop(entry)) & 0x3fffffc);
}

/* The same room for code that the program did not contain. */
static void jn_code_front(char* entry) {
    for (uint32_t* at = (uint32_t*)(entry - JN_ENTRY_FRONT); at < (uint32_t*)entry; at++) *at = JN_ENTRY_NOP;
}

static int jn_code_replaceable(uint64_t entry) {
    if (entry == 0 || (entry & 7) != 0) return 0;
    const uint32_t* front = (const uint32_t*)(uintptr_t)(entry - JN_ENTRY_FRONT);
    uint32_t now = *jn_code_nop(entry);
    int filled = front[2] == 0x7d8903a6u && front[3] == 0x4e800420u;
    return now == JN_ENTRY_NOP ? filled || (front[0] == JN_ENTRY_NOP && front[1] == JN_ENTRY_NOP && front[2] == JN_ENTRY_NOP && front[3] == JN_ENTRY_NOP)
                               : filled && now == jn_code_jump(entry);
}

/* target == 0: the nop. */
static int jn_code_redirect(uint64_t entry, uint64_t target) {
    if (!jn_code_replaceable(entry)) return 0;
    char* front = (char*)(uintptr_t)entry - JN_ENTRY_FRONT;
    if (!jn_code_protect(front, JN_ENTRY_FRONT + 16, PROT_READ | PROT_WRITE | PROT_EXEC)) return 0;
    if (target != 0) {
        __atomic_store_n((uint64_t*)(front + 16), target, __ATOMIC_RELEASE);
        if (((uint32_t*)front)[3] == JN_ENTRY_NOP) {
            jn_cpu_far_jump((uint32_t*)front, (uint64_t)(uintptr_t)front + 16);
            __builtin___clear_cache(front, front + 16);
            jn_code_sync();
        }
    }
    __atomic_store_n(jn_code_nop(entry), target != 0 ? jn_code_jump(entry) : JN_ENTRY_NOP, __ATOMIC_SEQ_CST);
    jn_code_protect(front, JN_ENTRY_FRONT + 16, PROT_READ | PROT_EXEC);
    jn_code_sync();
    return 1;
}

/* Where the built code of a function goes on behind the switch, and where its entry leads now. */
static uint64_t jn_code_behind(uint64_t entry) { return (uint64_t)(uintptr_t)(jn_code_nop(entry) + 1); }
static uint64_t jn_code_leads(uint64_t entry) {
    return *jn_code_nop(entry) == JN_ENTRY_NOP ? jn_code_behind(entry) : *(const uint64_t*)(uintptr_t)(entry - 8);
}

/* Where a frame keeps the address of its caller's frame, and where its return address: the caller has the room for it. */
static const uintptr_t* jn_frame_up(const uintptr_t* fp) { return fp; }
static const uintptr_t* jn_frame_back(const uintptr_t* fp) { return (const uintptr_t*)fp[0] + 2; }

/* The frame pointer of the function that called this one. */
#define JN_FRAME_OF_CALLER() ((const uintptr_t*)*jn_frame_up((const uintptr_t*)__builtin_frame_address(0)))

/* The link register: the caller, unless this function has called something since or has its frame already. */
static uintptr_t jn_cpu_caller(uintptr_t pc, uintptr_t sp, uintptr_t fp, uintptr_t link) {
    (void)sp;
    uintptr_t up = (fp & 7) == 0 ? *(uintptr_t*)fp : 0;
    if (up > fp && (up & 7) == 0 && up - fp < 1 << 20 && ((uintptr_t*)up)[2] == link) return 0;
    return jn_same_function(pc, link - 4) ? 0 : link;
}

/* The code uses every instruction set of the processor that it was compiled on. */
static uint64_t jn_cpu_features(void) {
    unsigned long f[2] = {getauxval(AT_HWCAP), getauxval(AT_HWCAP2)};
    return jn_name_hash((const char*)f, sizeof(f));
}
