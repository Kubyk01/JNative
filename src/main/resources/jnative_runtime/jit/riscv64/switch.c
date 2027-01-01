/* The way into a function whose new code waits until a thread has left the old one. */

/* Generation in t2; the answer is in t2, too. */
__asm__(
    ".text\n.p2align 4\n.type jn_reload_enter,@function\njn_reload_enter:\n"
    "  .cfi_startproc\n"
    "  addi sp, sp, -144\n  .cfi_def_cfa_offset 144\n"
    "  sd ra, 136(sp)\n  sd s0, 128(sp)\n  .cfi_offset ra, -8\n  .cfi_offset s0, -16\n"
    "  addi s0, sp, 144\n"
    "  sd a0, 0(sp)\n  sd a1, 8(sp)\n  sd a2, 16(sp)\n  sd a3, 24(sp)\n  sd a4, 32(sp)\n  sd a5, 40(sp)\n  sd a6, 48(sp)\n  sd a7, 56(sp)\n"
    "  fsd fa0, 64(sp)\n  fsd fa1, 72(sp)\n  fsd fa2, 80(sp)\n  fsd fa3, 88(sp)\n  fsd fa4, 96(sp)\n  fsd fa5, 104(sp)\n  fsd fa6, 112(sp)\n  fsd fa7, 120(sp)\n"
    "  mv a0, t2\n  mv a1, sp\n"
    "  call jn_reload_decide\n"
    "  mv t2, a0\n"
    "  fld fa0, 64(sp)\n  fld fa1, 72(sp)\n  fld fa2, 80(sp)\n  fld fa3, 88(sp)\n  fld fa4, 96(sp)\n  fld fa5, 104(sp)\n  fld fa6, 112(sp)\n  fld fa7, 120(sp)\n"
    "  ld a0, 0(sp)\n  ld a1, 8(sp)\n  ld a2, 16(sp)\n  ld a3, 24(sp)\n  ld a4, 32(sp)\n  ld a5, 40(sp)\n  ld a6, 48(sp)\n  ld a7, 56(sp)\n"
    "  ld ra, 136(sp)\n  ld s0, 128(sp)\n  .cfi_restore ra\n  .cfi_restore s0\n"
    "  addi sp, sp, 144\n  .cfi_def_cfa_offset 0\n"
    "  ret\n  .cfi_endproc\n.size jn_reload_enter, .-jn_reload_enter\n");
extern void jn_reload_enter(void) __attribute__((visibility("hidden")));

#define JN_SWITCH_SIZE 144
#define JN_SWITCH_SITE 64

/* A thread of this generation continues at the site, where the version is selected like at a function's
 * entry; any other one asks, and goes to the previous code when the answer is no. */
static void jn_switch_build(char* at, uint64_t address, uint32_t generation, uint64_t next, uint64_t previous) {
    uint32_t slot = (uint32_t)jn_thread_offset(&jn_reload_thread.generation);
    uint32_t code[JN_SWITCH_SIZE / 4] = {
        [0]  = 0x00000337 | ((slot + 0x800) & 0xfffff000u), /* lui t1, slot */
        [1]  = 0x00430333,                              /* add t1, t1, tp */
        [2]  = 0x00036303 | slot << 20,                 /* lwu t1, slot(t1) */
        [3]  = 0x00000397,                              /* auipc t2, 0 */
        [4]  = 0x0683e383,                              /* lwu t2, generation */
        [5]  = 0x02737663,                              /* bgeu t1, t2, site */
        [6]  = 0x0300006f,                              /* j ask */
        [7]  = JN_ENTRY_NOP,
        [8]  = JN_HERE_T1, [9] = JN_LOAD_T1, [10] = JN_JUMP_T1, [11] = JN_ENTRY_NOP,    /* the front of the site, its address follows */
        [14] = JN_ENTRY_NOP, [15] = JN_ENTRY_NOP,
        [16] = JN_ENTRY_JUMP,                           /* site */
        [17] = JN_ENTRY_NOP,
        [18] = 0xff010113,                              /* ask: addi sp, sp, -16 */
        [19] = 0x00113423,                              /* sd ra, 8(sp) */
        [20] = 0x00000317,                              /* auipc t1, 0 */
        [21] = 0x02833303,                              /* ld t1, enter */
        [22] = 0x000300e7,                              /* jalr t1 */
        [23] = 0x00813083,                              /* ld ra, 8(sp) */
        [24] = 0x01010113,                              /* addi sp, sp, 16 */
        [25] = 0xfc039ee3,                              /* bnez t2, site */
        [26] = 0x00000317,                              /* auipc t1, 0 */
        [27] = 0x01833303,                              /* ld t1, previous */
        [28] = JN_JUMP_T1,
        [29] = generation,
    };
    (void)address;
    uint64_t enter = (uint64_t)(uintptr_t)jn_reload_enter;
    memcpy(&code[12], &next, 8);
    memcpy(&code[30], &enter, 8);
    memcpy(&code[32], &previous, 8);
    memcpy(at, code, sizeof(code));
}
