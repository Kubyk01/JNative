/* The way into a function whose new code waits until a thread has left the old one. */

/* Generation in r12; the answer is in r12, too. */
__asm__(
    ".text\n.arm\n.p2align 4\n.type jn_reload_enter,%function\njn_reload_enter:\n"
    "  .fnstart\n"
    "  push {r0, r1, r2, r3, r11, lr}\n  .save {r0, r1, r2, r3, r11, lr}\n"
    "  add r11, sp, #16\n"
    "  vpush {d0, d1, d2, d3, d4, d5, d6, d7}\n  .vsave {d0, d1, d2, d3, d4, d5, d6, d7}\n"
    "  mov r0, r12\n  mov r1, sp\n"
    "  bl jn_reload_decide\n"
    "  mov r12, r0\n"
    "  vpop {d0, d1, d2, d3, d4, d5, d6, d7}\n"
    "  pop {r0, r1, r2, r3, r11, pc}\n"
    "  .fnend\n.size jn_reload_enter, .-jn_reload_enter\n");
extern void jn_reload_enter(void) __attribute__((visibility("hidden")));

#define JN_SWITCH_SIZE 112
#define JN_SWITCH_SITE 48

/* A thread of this generation continues at the site, where the version is selected like at a function's
 * entry; any other one asks, and goes to the previous code when the answer is no. */
static void jn_switch_build(char* at, uint64_t address, uint32_t generation, uint64_t next, uint64_t previous) {
    uint32_t slot = (uint32_t)jn_thread_offset(&jn_reload_thread.generation);
    uint32_t code[JN_SWITCH_SIZE / 4] = {
        [0]  = 0xee1dcf70,                              /* mrc p15, 0, r12, c13, c0, 3 */
        [1]  = 0xe28cca00 | (slot >> 12 & 0xff),        /* add r12, r12, #slot & 0xff000 */
        [2]  = 0xe59cc000 | (slot & 0xfff),             /* ldr r12, [r12, #slot & 0xfff] */
        [3]  = 0xe52d0004,                              /* push {r0} */
        [4]  = 0xe59f0048,                              /* ldr r0, generation */
        [5]  = 0xe15c0000,                              /* cmp r12, r0 */
        [6]  = 0xe49d0004,                              /* pop {r0} */
        [7]  = 0x2a000003,                              /* bhs site */
        [8]  = 0xea000004,                              /* b ask */
        [9]  = JN_ENTRY_NOP,
        [10] = JN_JUMP_FAR, [11] = (uint32_t)next,      /* the front of the site */
        [12] = JN_ENTRY_JUMP,                           /* site */
        [13] = JN_ENTRY_NOP,
        [14] = 0xe92d4001,                              /* ask: push {r0, lr} */
        [15] = 0xe59fc01c,                              /* ldr r12, generation */
        [16] = 0xe59fe01c,                              /* ldr lr, enter */
        [17] = 0xe12fff3e,                              /* blx lr */
        [18] = 0xe8bd4001,                              /* pop {r0, lr} */
        [19] = 0xe35c0000,                              /* cmp r12, #0 */
        [20] = 0x1afffff6,                              /* bne site */
        [21] = 0xe59ff00c,                              /* ldr pc, previous */
        [24] = generation,
        [25] = (uint32_t)(uintptr_t)jn_reload_enter,
        [26] = (uint32_t)previous,
    };
    (void)address;
    memcpy(at, code, sizeof(code));
}
