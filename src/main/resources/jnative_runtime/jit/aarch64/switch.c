/* The way into a function whose new code waits until a thread has left the old one. */

/* Generation in w17; the answer is in w17, too. */
#ifdef _WIN32
#define JN_ENTER_START \
    ".def jn_reload_enter\n.scl 2\n.type 32\n.endef\n.globl jn_reload_enter\njn_reload_enter:\n.seh_proc jn_reload_enter\n" \
    "  stp x29, x30, [sp, #-224]!\n  .seh_save_fplr_x 224\n  mov x29, sp\n  .seh_set_fp\n  .seh_endprologue\n"
#define JN_ENTER_END \
    "  .seh_startepilogue\n  ldp x29, x30, [sp], #224\n  .seh_save_fplr_x 224\n  .seh_endepilogue\n  ret\n  .seh_endproc\n"
#else
#define JN_ENTER_START \
    ".type jn_reload_enter,%function\n.hidden jn_reload_enter\njn_reload_enter:\n  .cfi_startproc\n" \
    "  stp x29, x30, [sp, #-224]!\n  .cfi_def_cfa_offset 224\n  .cfi_offset x29, -224\n  .cfi_offset x30, -216\n  mov x29, sp\n"
#define JN_ENTER_END \
    "  ldp x29, x30, [sp], #224\n  .cfi_def_cfa_offset 0\n  .cfi_restore x29\n  .cfi_restore x30\n" \
    "  ret\n  .cfi_endproc\n.size jn_reload_enter, .-jn_reload_enter\n"
#endif
__asm__(
    ".text\n.p2align 4\n" JN_ENTER_START
    "  stp x0, x1, [sp, #16]\n  stp x2, x3, [sp, #32]\n  stp x4, x5, [sp, #48]\n  stp x6, x7, [sp, #64]\n  str x8, [sp, #80]\n"
    "  stp q0, q1, [sp, #96]\n  stp q2, q3, [sp, #128]\n  stp q4, q5, [sp, #160]\n  stp q6, q7, [sp, #192]\n"
    "  mov w0, w17\n  mov x1, sp\n"
    "  bl jn_reload_decide\n"
    "  mov w17, w0\n"
    "  ldp q0, q1, [sp, #96]\n  ldp q2, q3, [sp, #128]\n  ldp q4, q5, [sp, #160]\n  ldp q6, q7, [sp, #192]\n"
    "  ldp x0, x1, [sp, #16]\n  ldp x2, x3, [sp, #32]\n  ldp x4, x5, [sp, #48]\n  ldp x6, x7, [sp, #64]\n  ldr x8, [sp, #80]\n"
    JN_ENTER_END);
extern void jn_reload_enter(void);

#define JN_SWITCH_SIZE 128
#define JN_SWITCH_SITE 48

/* A thread of this generation continues at the site, where the version is selected like at a function's
 * entry; any other one asks, and goes to the previous code when the answer is no. */
static void jn_switch_build(char* at, uint64_t address, uint32_t generation, uint64_t next, uint64_t previous) {
    uint32_t slot = (uint32_t)jn_thread_offset(&jn_reload_thread.generation);
    uint32_t code[JN_SWITCH_SIZE / 4] = {
#ifdef _WIN32
        [0]  = 0xf9402e50,                              /* ldr x16, [x18, #0x58] */
        [1]  = 0xf9400210,                              /* ldr x16, [x16] */
        [2]  = 0x91400210 | (slot >> 12 & 0xfff) << 10, /* add x16, x16, #slot, lsl #12 */
        [3]  = 0xb9400210 | (slot >> 2 & 0x3ff) << 10,  /* ldr w16, [x16, #slot] */
        [4]  = 0x18000291,                              /* ldr w17, generation */
        [5]  = 0x6b11021f,                              /* cmp w16, w17 */
        [6]  = 0x540000c2,                              /* b.hs site */
        [7]  = 0x14000009,                              /* b ask */
#else
        [0]  = 0xd53bd050,                              /* mrs x16, tpidr_el0 */
        [1]  = 0x91400210 | (slot >> 12 & 0xfff) << 10, /* add x16, x16, #slot, lsl #12 */
        [2]  = 0xb9400210 | (slot >> 2 & 0x3ff) << 10,  /* ldr w16, [x16, #slot] */
        [3]  = 0x180002b1,                              /* ldr w17, generation */
        [4]  = 0x6b11021f,                              /* cmp w16, w17 */
        [5]  = 0x540000e2,                              /* b.hs site */
        [6]  = 0x1400000a,                              /* b ask */
        [7]  = JN_ENTRY_NOP,
#endif
        [8]  = JN_LOAD_X16, [9] = JN_JUMP_X16,          /* the front of the site, its address follows */
        [12] = JN_ENTRY_JUMP,                           /* site */
        [13] = JN_ENTRY_NOP, [14] = JN_ENTRY_NOP, [15] = JN_ENTRY_NOP,
        [16] = 0xa9bf7bfd,                              /* ask: stp x29, x30, [sp, #-16]! */
        [17] = 0x910003fd,                              /* mov x29, sp */
        [18] = 0x58000150,                              /* ldr x16, enter */
        [19] = 0xd63f0200,                              /* blr x16 */
        [20] = 0xa8c17bfd,                              /* ldp x29, x30, [sp], #16 */
        [21] = 0x35fffef1,                              /* cbnz w17, site */
        [22] = 0x58000110,                              /* ldr x16, previous */
        [23] = JN_JUMP_X16,
        [24] = generation,                              /* generation */
    };
    (void)address;
    uint64_t enter = (uint64_t)(uintptr_t)jn_reload_enter;
    memcpy(&code[28], &enter, 8);
    memcpy(&code[30], &previous, 8);
    memcpy(&code[10], &next, 8);
    memcpy(at, code, sizeof(code));
}
