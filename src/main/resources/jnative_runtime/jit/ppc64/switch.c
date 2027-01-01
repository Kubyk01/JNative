/* The way into a function whose new code waits until a thread has left the old one. */

/* Generation in r12, the way back in r11; the answer is in cr0. */
__asm__(
    ".text\n.p2align 4\n.type jn_reload_enter,@function\njn_reload_enter:\n"
    "  .cfi_startproc\n"
    "  mflr 0\n  std 0, 16(1)\n"
    "  stdu 1, -224(1)\n  .cfi_def_cfa_offset 224\n  .cfi_offset lr, 16\n"
    "  std 11, 96(1)\n"
    "  std 3, 104(1)\n  std 4, 112(1)\n  std 5, 120(1)\n  std 6, 128(1)\n  std 7, 136(1)\n  std 8, 144(1)\n  std 9, 152(1)\n  std 10, 160(1)\n"
    "  stfd 1, 168(1)\n  stfd 2, 176(1)\n  stfd 3, 184(1)\n  stfd 4, 192(1)\n  stfd 5, 200(1)\n  stfd 6, 208(1)\n  stfd 7, 216(1)\n  stfd 8, 88(1)\n"
    "  stfd 9, 32(1)\n  stfd 10, 40(1)\n  stfd 11, 48(1)\n  stfd 12, 56(1)\n  stfd 13, 64(1)\n"
    "  mr 3, 12\n  mr 4, 1\n"
    "  bl jn_reload_decide\n  nop\n"
    "  cmpwi 3, 0\n"
    "  lfd 9, 32(1)\n  lfd 10, 40(1)\n  lfd 11, 48(1)\n  lfd 12, 56(1)\n  lfd 13, 64(1)\n"
    "  lfd 1, 168(1)\n  lfd 2, 176(1)\n  lfd 3, 184(1)\n  lfd 4, 192(1)\n  lfd 5, 200(1)\n  lfd 6, 208(1)\n  lfd 7, 216(1)\n  lfd 8, 88(1)\n"
    "  ld 3, 104(1)\n  ld 4, 112(1)\n  ld 5, 120(1)\n  ld 6, 128(1)\n  ld 7, 136(1)\n  ld 8, 144(1)\n  ld 9, 152(1)\n  ld 10, 160(1)\n"
    "  ld 11, 96(1)\n"
    "  addi 1, 1, 224\n  .cfi_def_cfa_offset 0\n"
    "  ld 0, 16(1)\n  mtlr 0\n"
    "  mtctr 11\n  bctr\n  .cfi_endproc\n.size jn_reload_enter, .-jn_reload_enter\n");
extern void jn_reload_enter(void) __attribute__((visibility("hidden")));

#define JN_SWITCH_SIZE 144
#define JN_SWITCH_SITE 64

/* A thread of this generation continues at the site, where the version is selected like at a function's
 * entry; any other one asks, and goes to the previous code when the answer is no. r2 has its value already. */
static void jn_switch_build(char* at, uint64_t address, uint32_t generation, uint64_t next, uint64_t previous) {
    uint32_t slot = (uint32_t)jn_thread_offset(&jn_reload_thread.generation), back = (uint32_t)address + 108;
    uint32_t enter = (uint32_t)(uintptr_t)jn_reload_enter;
    uint32_t code[JN_SWITCH_SIZE / 4];
    for (size_t i = 0; i < JN_SWITCH_SIZE / 4; i++) code[i] = JN_PPC_NOP;
    code[0] = 0x3d8d0000u | ((slot + 0x8000) >> 16 & 0xffff);   /* addis r12, r13, slot */
    code[1] = 0x818c0000u | (slot & 0xffff);                    /* lwz r12, slot(r12) */
    code[2] = 0x3d600000u | generation >> 16;                   /* lis r11, generation */
    code[3] = 0x616b0000u | (generation & 0xffff);              /* ori r11, r11, generation */
    code[4] = 0x7c0c5840u;                                      /* cmplw r12, r11 */
    code[5] = 0x4080002cu;                                      /* bge site */
    code[6] = 0x48000038u;                                      /* b ask */
    jn_cpu_far_jump(&code[10], address + 56);                   /* the front of the site */
    memcpy(&code[14], &next, 8);
    code[16] = 0x4bffffe8u;                                     /* site: b .-24 */
    code[20] = 0x7d6c5b78u;                                     /* ask: mr r12, r11 */
    code[21] = 0x3d600000u | back >> 16;                        /* lis r11, back */
    code[22] = 0x616b0000u | (back & 0xffff);                   /* ori r11, r11, back */
    code[23] = 0x3c000000u | enter >> 16;                       /* lis r0, jn_reload_enter */
    code[24] = 0x60000000u | (enter & 0xffff);                  /* ori r0, r0, jn_reload_enter */
    code[25] = 0x7c0903a6u;                                     /* mtctr r0 */
    code[26] = 0x4e800420u;                                     /* bctr */
    code[27] = 0x4082ffd4u;                                     /* back: bne site */
    jn_cpu_far_jump(&code[28], address + 128);
    memcpy(&code[32], &previous, 8);
    memcpy(at, code, sizeof(code));
}
