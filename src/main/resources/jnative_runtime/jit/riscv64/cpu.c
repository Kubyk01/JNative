/* What the JIT has to know about 64-bit RISC-V: relocations, calls, and the switch at the entry of a function. */

#include <sys/auxv.h>

#define JN_CPU_ELF EM_RISCV

#define JN_GENERAL_REGISTERS    /* jn_reload_enter saves the others, too */

/* An address takes two instructions: 20 bits, then 12 with a sign. */
enum {
    JN_FIX_HIGH = JN_FIX_CPU, JN_FIX_LOAD, JN_FIX_STORE, JN_FIX_FAR, JN_FIX_FAR_LOAD, JN_FIX_FAR_STORE, JN_FIX_FAR_TABLE,
    JN_FIX_BRANCH, JN_FIX_JUMP, JN_FIX_SHORT_BRANCH, JN_FIX_SHORT_JUMP
};

static int jn_cpu_relocation(uint32_t type) {
    switch (type) {
        case R_RISCV_NONE: case R_RISCV_RELAX: case R_RISCV_TPREL_ADD: return JN_FIX_NONE;
        case R_RISCV_64: return JN_FIX_WORD;
        case R_RISCV_32: return JN_FIX_UNSIGNED;
        case R_RISCV_32_PCREL: return JN_FIX_NEAR;
        case R_RISCV_CALL: case R_RISCV_CALL_PLT: return JN_FIX_CALL;
        case R_RISCV_HI20: case R_RISCV_TPREL_HI20: return JN_FIX_HIGH;
        case R_RISCV_LO12_I: case R_RISCV_TPREL_LO12_I: return JN_FIX_LOAD;
        case R_RISCV_LO12_S: case R_RISCV_TPREL_LO12_S: return JN_FIX_STORE;
        case R_RISCV_PCREL_HI20: return JN_FIX_FAR;
        case R_RISCV_GOT_HI20: return JN_FIX_FAR_TABLE;
        case R_RISCV_PCREL_LO12_I: return JN_FIX_FAR_LOAD;
        case R_RISCV_PCREL_LO12_S: return JN_FIX_FAR_STORE;
        case R_RISCV_BRANCH: return JN_FIX_BRANCH;
        case R_RISCV_JAL: return JN_FIX_JUMP;
        case R_RISCV_RVC_BRANCH: return JN_FIX_SHORT_BRANCH;
        case R_RISCV_RVC_JUMP: return JN_FIX_SHORT_JUMP;
        default: return JN_FIX_UNKNOWN;
    }
}

/* Whether the symbol of such a relocation is the instruction that has the other half of the address. -fix: whether it has that half. */
static int jn_cpu_paired(int fix) {
    return fix == JN_FIX_FAR_LOAD || fix == JN_FIX_FAR_STORE || fix == -JN_FIX_FAR || fix == -JN_FIX_FAR_TABLE;
}

/* How the address of a table entry itself is written when the relocation asks for one, or 0. */
static int jn_cpu_table(int fix) { return fix == JN_FIX_FAR_TABLE ? JN_FIX_FAR : 0; }

static int jn_cpu_field(char* where, uint32_t mask, uint32_t bits) {
    uint32_t code;
    memcpy(&code, where, 4);
    code = (code & ~mask) | (bits & mask);
    memcpy(where, &code, 4);
    return 1;
}

static int jn_cpu_high(char* where, int64_t value) {
    if (value + 0x800 != (int32_t)(value + 0x800)) return 0;
    return jn_cpu_field(where, 0xfffff000u, (uint32_t)(value + 0x800));
}
static int jn_cpu_load(char* where, int64_t value) { return jn_cpu_field(where, 0xfff00000u, (uint32_t)value << 20); }
static int jn_cpu_store(char* where, int64_t value) {
    return jn_cpu_field(where, 0xfe000f80u, ((uint32_t)value & 0xfe0) << 20 | ((uint32_t)value & 0x1f) << 7);
}

/* Bits "from" and up of the value, "count" of them, at bit "to" of the instruction. */
#define JN_BITS(value, from, count, to) (((uint32_t)((value) >> (from)) & ((1u << (count)) - 1)) << (to))

/* Writes the value into the code or data at "where", which will run at "at". 0: out of reach. */
static int jn_cpu_fix(char* where, uint64_t at, int fix, int64_t value) {
    int64_t delta = value - (int64_t)at;
    switch (fix) {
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
        case JN_FIX_CALL:      return jn_cpu_high(where, delta) && jn_cpu_load(where + 4, delta);
        case JN_FIX_HIGH:      return jn_cpu_high(where, value);
        case JN_FIX_LOAD:      return jn_cpu_load(where, value);
        case JN_FIX_STORE:     return jn_cpu_store(where, value);
        case JN_FIX_FAR:       return jn_cpu_high(where, delta);
        case JN_FIX_FAR_LOAD:  return jn_cpu_load(where, delta);
        case JN_FIX_FAR_STORE: return jn_cpu_store(where, delta);
        case JN_FIX_BRANCH:
            if (delta >= 1 << 12 || delta < -(1 << 12)) return 0;
            return jn_cpu_field(where, 0xfe000f80u, JN_BITS(delta, 12, 1, 31) | JN_BITS(delta, 5, 6, 25) | JN_BITS(delta, 1, 4, 8) | JN_BITS(delta, 11, 1, 7));
        case JN_FIX_JUMP:
            if (delta >= 1 << 20 || delta < -(1 << 20)) return 0;
            return jn_cpu_field(where, 0xfffff000u, JN_BITS(delta, 20, 1, 31) | JN_BITS(delta, 1, 10, 21) | JN_BITS(delta, 11, 1, 20) | JN_BITS(delta, 12, 8, 12));
        case JN_FIX_SHORT_BRANCH:
        case JN_FIX_SHORT_JUMP: {
            int64_t reach = fix == JN_FIX_SHORT_BRANCH ? 1 << 8 : 1 << 11;
            if (delta >= reach || delta < -reach) return 0;
            uint16_t code, mask = fix == JN_FIX_SHORT_BRANCH ? 0x1c7c : 0x1ffc;
            uint32_t bits = fix == JN_FIX_SHORT_BRANCH
                ? JN_BITS(delta, 8, 1, 12) | JN_BITS(delta, 3, 2, 10) | JN_BITS(delta, 6, 2, 5) | JN_BITS(delta, 1, 2, 3) | JN_BITS(delta, 5, 1, 2)
                : JN_BITS(delta, 11, 1, 12) | JN_BITS(delta, 4, 1, 11) | JN_BITS(delta, 8, 2, 9) | JN_BITS(delta, 10, 1, 8)
                  | JN_BITS(delta, 6, 1, 7) | JN_BITS(delta, 7, 1, 6) | JN_BITS(delta, 1, 3, 3) | JN_BITS(delta, 5, 1, 2);
            memcpy(&code, where, 2);
            code = (uint16_t)((code & ~mask) | bits);
            memcpy(where, &code, 2);
            return 1;
        }
        default: return 0;
    }
}

/* Everything the program contains lies within 2 GB. */
static int jn_cpu_reaches(uint64_t at, uint64_t target) { (void)at, (void)target; return 1; }

/* t1 belongs to nobody between a call and the function called. */
#define JN_HERE_T1   0x00000317u    /* auipc t1, 0 */
#define JN_LOAD_T1   0x01033303u    /* ld t1, 16(t1) */
#define JN_JUMP_T1   0x00030067u    /* jr t1 */
#define JN_STUB_SIZE 24
static void jn_cpu_stub(char* stub, uint64_t at, uint64_t target) {
    (void)at;
    uint32_t code[4] = {JN_HERE_T1, JN_LOAD_T1, JN_JUMP_T1, 0x00000013};
    memcpy(stub, code, 16);
    memcpy(stub + 16, &target, 8);
}
static uint64_t jn_cpu_stub_target(const char* stub) {
    uint64_t target;
    memcpy(&target, stub + 16, 8);
    return target;
}

/* The entry is a nop, and in front of the function is room for the jump of any length above. One aligned store turns
 * the nop into a jump to it. When another version follows, only the address in that jump changes, again at once. */
#define JN_ENTRY_SIZE  4
#define JN_ENTRY_FRONT 32
#define JN_ENTRY_NOP   0x00000013u
#define JN_ROOM_NOP    0x00010001u    /* two short ones */
#define JN_ENTRY_JUMP  0xfe1ff06fu    /* j .-32 */

/* The same room for code that the program did not contain. */
static void jn_code_front(char* entry) {
    for (uint32_t* at = (uint32_t*)(entry - JN_ENTRY_FRONT); at < (uint32_t*)entry; at++) *at = JN_ROOM_NOP;
}

static int jn_code_replaceable(uint64_t entry) {
    if (entry == 0 || (entry & 7) != 0) return 0;
    const uint32_t* at = (const uint32_t*)(uintptr_t)entry;
    return (at[0] == JN_ENTRY_NOP && ((at[-8] == JN_ROOM_NOP && at[-7] == JN_ROOM_NOP && at[-6] == JN_ROOM_NOP) || (at[-8] == JN_HERE_T1 && at[-7] == JN_LOAD_T1)))
        || (at[0] == JN_ENTRY_JUMP && at[-8] == JN_HERE_T1);
}

/* target == 0: the nop. */
static int jn_code_redirect(uint64_t entry, uint64_t target) {
    if (!jn_code_replaceable(entry)) return 0;
    char* front = (char*)(uintptr_t)entry - JN_ENTRY_FRONT;
    if (!jn_code_protect(front, JN_ENTRY_FRONT + JN_ENTRY_SIZE, PROT_READ | PROT_WRITE | PROT_EXEC)) return 0;
    if (target != 0) {
        __atomic_store_n((uint64_t*)(front + 16), target, __ATOMIC_RELEASE);
        if (*(uint32_t*)front != JN_HERE_T1) {
            uint32_t code[3] = {JN_HERE_T1, JN_LOAD_T1, JN_JUMP_T1};
            memcpy(front, code, sizeof(code));
            __builtin___clear_cache(front, front + sizeof(code));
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
    return *(const uint32_t*)(uintptr_t)entry == JN_ENTRY_NOP ? jn_code_behind(entry) : *(const uint64_t*)(uintptr_t)(entry - 16);
}

/* Where a frame keeps the frame pointer of its caller, and where its return address. */
static const uintptr_t* jn_frame_up(const uintptr_t* fp) { return fp - 2; }
static const uintptr_t* jn_frame_back(const uintptr_t* fp) { return fp - 1; }

/* The frame pointer of the function that called this one. */
#define JN_FRAME_OF_CALLER() ((const uintptr_t*)*jn_frame_up((const uintptr_t*)__builtin_frame_address(0)))

/* The link register: the caller, unless this function has called something since or has its frame already. */
static uintptr_t jn_cpu_caller(uintptr_t pc, uintptr_t sp, uintptr_t fp, uintptr_t link) {
    if (fp >= sp + 16 && (fp & 7) == 0 && fp - sp < 1 << 20 && ((uintptr_t*)fp)[-1] == link) return 0;
    return jn_same_function(pc, link - 2) ? 0 : link;
}

/* The code uses every instruction set of the processor that it was compiled on. */
static uint64_t jn_cpu_features(void) {
    unsigned long f = getauxval(AT_HWCAP);
    return jn_name_hash((const char*)&f, sizeof(f));
}
