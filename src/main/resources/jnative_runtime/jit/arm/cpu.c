/* What the JIT has to know about 32-bit ARM (ARM instructions): relocations, calls, and the switch at the entry of a function. */

#include <sys/auxv.h>

#define JN_CPU_ELF EM_ARM

#define JN_GENERAL_REGISTERS    /* jn_reload_enter saves the others, too */

/* An instruction holds only a part of an address. */
enum { JN_FIX_MOVE_LOW = JN_FIX_CPU, JN_FIX_MOVE_HIGH, JN_FIX_NEAR_LOW, JN_FIX_NEAR_HIGH, JN_FIX_NEAR31 };

static int jn_cpu_relocation(uint32_t type) {
    switch (type) {
        case R_ARM_NONE: case R_ARM_V4BX: return JN_FIX_NONE;
        case R_ARM_ABS32: case R_ARM_TARGET1: return JN_FIX_UNSIGNED;
        case R_ARM_TLS_LE32: return JN_FIX_SIGNED;
        case R_ARM_REL32: return JN_FIX_NEAR;
        case R_ARM_CALL: case R_ARM_JUMP24: case R_ARM_PLT32: return JN_FIX_CALL;
        case R_ARM_PREL31: return JN_FIX_NEAR31;
        case R_ARM_MOVW_ABS_NC: return JN_FIX_MOVE_LOW;
        case R_ARM_MOVT_ABS: return JN_FIX_MOVE_HIGH;
        case R_ARM_MOVW_PREL_NC: return JN_FIX_NEAR_LOW;
        case R_ARM_MOVT_PREL: return JN_FIX_NEAR_HIGH;
        case R_ARM_TARGET2: case R_ARM_GOT_PREL: case R_ARM_TLS_IE32: return JN_FIX_TABLE;
        default: return JN_FIX_UNKNOWN;
    }
}

/* This format keeps the addend where the address will be, in the bits that the instruction has for it. */
static int64_t jn_cpu_addend(const char* place, uint32_t type) {
    uint32_t word = 0;
    int fix = jn_cpu_relocation(type);
    if (fix == JN_FIX_NONE || fix == JN_FIX_UNKNOWN) return 0;
    memcpy(&word, place, 4);
    switch (fix) {
        case JN_FIX_CALL: return (int32_t)(word << 8) >> 6;
        case JN_FIX_NEAR31: return (int32_t)(word << 1) >> 1;
        case JN_FIX_MOVE_LOW: case JN_FIX_MOVE_HIGH: case JN_FIX_NEAR_LOW: case JN_FIX_NEAR_HIGH:
            return (int16_t)((word >> 4 & 0xf000) | (word & 0xfff));
        default: return (int32_t)word;
    }
}

/* Whether the symbol of such a relocation is the instruction that has the other half of the address. */
static int jn_cpu_paired(int fix) { (void)fix; return 0; }

/* How the address of a table entry itself is written when the relocation asks for one, or 0. */
static int jn_cpu_table(int fix) { return fix == JN_FIX_TABLE ? JN_FIX_NEAR : 0; }

static int jn_cpu_field(char* where, uint32_t mask, uint32_t bits) {
    uint32_t code;
    memcpy(&code, where, 4);
    code = (code & ~mask) | (bits & mask);
    memcpy(where, &code, 4);
    return 1;
}

/* Writes the value into the code or data at "where", which will run at "at". 0: out of reach. */
static int jn_cpu_fix(char* where, uint64_t at, int fix, int64_t value) {
    uint32_t whole = (uint32_t)value, delta = whole - (uint32_t)at;
    int32_t distance = (int32_t)delta;
    switch (fix) {
        case JN_FIX_NEAR:
            whole = delta;
            /* fall through */
        case JN_FIX_UNSIGNED:
        case JN_FIX_SIGNED:
            memcpy(where, &whole, 4);
            return 1;
        case JN_FIX_NEAR31:
            return distance < 1 << 30 && distance >= -(1 << 30) && jn_cpu_field(where, 0x7fffffff, delta);
        case JN_FIX_CALL:
            return (distance & 3) == 0 && distance < 1 << 25 && distance >= -(1 << 25) && jn_cpu_field(where, 0xffffff, delta >> 2);
        case JN_FIX_NEAR_HIGH:
            whole = delta;
            /* fall through */
        case JN_FIX_MOVE_HIGH:
            return jn_cpu_field(where, 0xf0fff, whole >> 16 & 0xfff) && jn_cpu_field(where, 0xf0000, whole >> 12);
        case JN_FIX_NEAR_LOW:
            whole = delta;
            /* fall through */
        case JN_FIX_MOVE_LOW:
            return jn_cpu_field(where, 0xfff, whole) && jn_cpu_field(where, 0xf0000, whole << 4);
        default: return 0;
    }
}

/* A direct call covers 32 MB in both directions, and it does not change to Thumb instructions (odd addresses). */
static int jn_cpu_reaches(uint64_t at, uint64_t target) {
    int32_t delta = (int32_t)((uint32_t)target - (uint32_t)at);
    return (target & 1) == 0 && delta < 1 << 25 && delta >= 8 - (1 << 25);
}

#define JN_JUMP_FAR  0xe51ff004u    /* ldr pc, .+4 */
#define JN_STUB_SIZE 8
static void jn_cpu_stub(char* stub, uint64_t at, uint64_t target) {
    (void)at;
    uint32_t code[2] = {JN_JUMP_FAR, (uint32_t)target};
    memcpy(stub, code, 8);
}
static uint64_t jn_cpu_stub_target(const char* stub) {
    uint32_t target;
    memcpy(&target, stub + 4, 4);
    return target;
}

/* The entry is a nop, and in front of the function is room for the jump of any length above. One aligned store turns
 * the nop into a branch to it. When another version follows, only the address in that jump changes, again at once. */
#define JN_ENTRY_SIZE  4
#define JN_ENTRY_FRONT 8
#define JN_ENTRY_NOP   0xe320f000u
#define JN_ENTRY_JUMP  0xeafffffcu    /* b .-8 */

/* The same room for code that the program did not contain. */
static void jn_code_front(char* entry) {
    for (uint32_t* at = (uint32_t*)(entry - JN_ENTRY_FRONT); at < (uint32_t*)entry; at++) *at = JN_ENTRY_NOP;
}

static int jn_code_replaceable(uint64_t entry) {
    if (entry == 0 || (entry & 7) != 0) return 0;
    const uint32_t* at = (const uint32_t*)(uintptr_t)entry;
    return (at[0] == JN_ENTRY_NOP && ((at[-2] == JN_ENTRY_NOP && at[-1] == JN_ENTRY_NOP) || at[-2] == JN_JUMP_FAR))
        || (at[0] == JN_ENTRY_JUMP && at[-2] == JN_JUMP_FAR);
}

/* target == 0: the nop. */
static int jn_code_redirect(uint64_t entry, uint64_t target) {
    if (!jn_code_replaceable(entry)) return 0;
    uint32_t* front = (uint32_t*)(uintptr_t)(entry - JN_ENTRY_FRONT);
    if (!jn_code_protect(front, JN_ENTRY_FRONT + JN_ENTRY_SIZE, PROT_READ | PROT_WRITE | PROT_EXEC)) return 0;
    if (target != 0) {
        __atomic_store_n(front + 1, (uint32_t)target, __ATOMIC_RELEASE);
        if (*front != JN_JUMP_FAR) {
            __atomic_store_n(front, JN_JUMP_FAR, __ATOMIC_RELAXED);
            __builtin___clear_cache((char*)front, (char*)(front + 2));
            jn_code_sync();
        }
    }
    __atomic_store_n((uint32_t*)(uintptr_t)entry, target != 0 ? JN_ENTRY_JUMP : JN_ENTRY_NOP, __ATOMIC_SEQ_CST);
    jn_code_protect(front, JN_ENTRY_FRONT + JN_ENTRY_SIZE, PROT_READ | PROT_EXEC);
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
    const uint32_t* at = (const uint32_t*)(uintptr_t)entry;
    return at[0] == JN_ENTRY_NOP ? jn_code_behind(entry) : at[-1];
}

/* Where a frame keeps the frame pointer of its caller, and where its return address. */
static const uintptr_t* jn_frame_up(const uintptr_t* fp) { return fp; }
static const uintptr_t* jn_frame_back(const uintptr_t* fp) { return fp + 1; }

/* The frame pointer of the function that called this one. */
#define JN_FRAME_OF_CALLER() ((const uintptr_t*)*jn_frame_up((const uintptr_t*)__builtin_frame_address(0)))

/* The link register: the caller, unless this function has called something since or has its frame already. */
static uintptr_t jn_cpu_caller(uintptr_t pc, uintptr_t sp, uintptr_t fp, uintptr_t link) {
    if (fp >= sp && (fp & 3) == 0 && fp - sp < 1 << 20 && ((uintptr_t*)fp)[1] == link) return 0;
    return jn_same_function(pc, link - 4) ? 0 : link;
}

/* The code uses every instruction set of the processor that it was compiled on. */
static uint64_t jn_cpu_features(void) {
    unsigned long f[2] = {getauxval(AT_HWCAP), getauxval(AT_HWCAP2)};
    return jn_name_hash((const char*)f, sizeof(f));
}
