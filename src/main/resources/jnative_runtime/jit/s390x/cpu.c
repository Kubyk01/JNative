/* What the JIT has to know about s390x: relocations, calls, and the switch at the entry of a function. */

#include <sys/auxv.h>

#define JN_CPU_ELF EM_S390
#define JN_GENERAL_REGISTERS    /* jn_reload_enter saves the others, too */

/* Distances count in units of two bytes, from the start of the instruction: the compiler puts that into the addend. */
enum { JN_FIX_HALVES = JN_FIX_CPU, JN_FIX_SHORT_HALVES };

static int jn_cpu_relocation(uint32_t type) {
    switch (type) {
        case R_390_NONE: return JN_FIX_NONE;
        case R_390_64: case R_390_TLS_LE64: return JN_FIX_WORD;
        case R_390_32: return JN_FIX_UNSIGNED;
        case R_390_PC64: return JN_FIX_DISTANCE;
        case R_390_PC32: return JN_FIX_NEAR;
        case R_390_PLT32DBL: return JN_FIX_CALL;
        case R_390_PC32DBL: return JN_FIX_HALVES;
        case R_390_PC16DBL: case R_390_PLT16DBL: return JN_FIX_SHORT_HALVES;
        case R_390_GOTENT: return JN_FIX_TABLE;
        default: return JN_FIX_UNKNOWN;
    }
}

/* Whether the symbol of such a relocation is the instruction that has the other half of the address. */
static int jn_cpu_paired(int fix) { (void)fix; return 0; }

/* How the address of a table entry itself is written when the relocation asks for one, or 0. */
static int jn_cpu_table(int fix) { return fix == JN_FIX_TABLE ? JN_FIX_HALVES : 0; }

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
        case JN_FIX_CALL:
        case JN_FIX_HALVES:
            if ((delta & 1) != 0) return 0;
            delta /= 2;
            /* fall through */
        case JN_FIX_NEAR:
        case JN_FIX_UNSIGNED: {
            if (fix != JN_FIX_UNSIGNED ? delta != (int32_t)delta : (uint64_t)value > UINT32_MAX) return 0;
            uint32_t narrow = (uint32_t)(fix != JN_FIX_UNSIGNED ? delta : value);
            memcpy(where, &narrow, 4);
            return 1;
        }
        case JN_FIX_SHORT_HALVES: {
            if ((delta & 1) != 0 || delta / 2 != (int16_t)(delta / 2)) return 0;
            int16_t narrow = (int16_t)(delta / 2);
            memcpy(where, &narrow, 2);
            return 1;
        }
        default: return 0;
    }
}

/* Everything the program contains lies within 4 GB. */
static int jn_cpu_reaches(uint64_t at, uint64_t target) { (void)at, (void)target; return 1; }

/* %r1 belongs to nobody between a call and the function called: lgrl %r1, .+8; br %r1 */
#define JN_STUB_SIZE 16
static void jn_cpu_stub(char* stub, uint64_t at, uint64_t target) {
    (void)at;
    memcpy(stub, "\xc4\x18\x00\x00\x00\x04\x07\xf1", 8);
    memcpy(stub + 8, &target, 8);
}
static uint64_t jn_cpu_stub_target(const char* stub) {
    uint64_t target;
    memcpy(&target, stub + 8, 8);
    return target;
}

/* The entry is a branch that is never taken (brcl 0). One aligned store of eight bytes, of which the last two stay,
 * makes it a jump, and it reaches the whole program. */
#define JN_ENTRY_SIZE  6
#define JN_ENTRY_FRONT 0
#define JN_ENTRY_NOP   0xc004u
#define JN_ENTRY_JUMP  0xc0f4u
static void jn_code_front(char* entry) { (void)entry; }

static int jn_code_replaceable(uint64_t entry) {
    if (entry == 0 || (entry & 7) != 0) return 0;
    uint64_t head = *(const uint64_t*)(uintptr_t)entry >> 48;
    return head == JN_ENTRY_NOP || head == JN_ENTRY_JUMP;
}

static uint64_t jn_cpu_jump(uint64_t at, uint64_t target) {
    return (uint64_t)JN_ENTRY_JUMP << 48 | (uint64_t)(uint32_t)((int64_t)(target - at) / 2) << 16;
}

/* target == 0: the nop. */
static int jn_code_redirect(uint64_t entry, uint64_t target) {
    if (!jn_code_replaceable(entry)) return 0;
    uint64_t* at = (uint64_t*)(uintptr_t)entry;
    uint64_t head = (target != 0 ? jn_cpu_jump(entry, target) : (uint64_t)JN_ENTRY_NOP << 48) | (*at & 0xffff);
    if (!jn_code_protect(at, 8, PROT_READ | PROT_WRITE | PROT_EXEC)) return 0;
    __atomic_store_n(at, head, __ATOMIC_SEQ_CST);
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
    uint64_t head = *(const uint64_t*)(uintptr_t)entry;
    return head >> 48 == JN_ENTRY_NOP ? jn_code_behind(entry) : entry + (uint64_t)((int64_t)(int32_t)(head >> 16) * 2);
}

/* Where a frame keeps the address of its caller's frame, and where its return address: the caller has the room for it. */
static const uintptr_t* jn_frame_up(const uintptr_t* fp) { return fp; }
static const uintptr_t* jn_frame_back(const uintptr_t* fp) { return (const uintptr_t*)fp[0] + 14; }

/* The frame of the function that called this one. The builtin has it already: it names the place of the chain. */
#define JN_FRAME_OF_CALLER() ((const uintptr_t*)__builtin_frame_address(0))

/* The link register: the caller, unless this function has called something since or has its frame already. */
static uintptr_t jn_cpu_caller(uintptr_t pc, uintptr_t sp, uintptr_t fp, uintptr_t link) {
    (void)sp;
    uintptr_t up = (fp & 7) == 0 ? *(uintptr_t*)fp : 0;
    if (up > fp && (up & 7) == 0 && up - fp < 1 << 20 && ((uintptr_t*)up)[14] == link) return 0;
    return jn_same_function(pc, link - 2) ? 0 : link;
}

/* The code uses every instruction set of the processor that it was compiled on. */
static uint64_t jn_cpu_features(void) {
    unsigned long f[2] = {getauxval(AT_HWCAP), getauxval(AT_HWCAP2)};
    return jn_name_hash((const char*)f, sizeof(f));
}
