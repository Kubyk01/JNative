/* The way into a function whose new code waits until a thread has left the old one. */

/* Generation in eax, which no calling convention of the program uses for arguments; the answer is in the zero flag. */
#ifdef _WIN32    /* names have one character more there */
#define JN_ENTER_START ".def _jn_reload_enter; .scl 2; .type 32; .endef\n.globl _jn_reload_enter\n_jn_reload_enter:\n"
#define JN_ENTER_ASKS  "_jn_reload_decide"
#define JN_ENTER_END   ""
#define JN_ENTER_CFI(x)
#else
#define JN_ENTER_START ".type jn_reload_enter,@function\njn_reload_enter:\n"
#define JN_ENTER_ASKS  "jn_reload_decide"
#define JN_ENTER_END   ".size jn_reload_enter, .-jn_reload_enter\n"
#define JN_ENTER_CFI(x) x
#endif
__asm__(
    ".text\n.p2align 4\n" JN_ENTER_START
    JN_ENTER_CFI("  .cfi_startproc\n")
    "  pushl %ebp\n" JN_ENTER_CFI("  .cfi_def_cfa_offset 8\n  .cfi_offset %ebp, -8\n")
    "  movl %esp, %ebp\n" JN_ENTER_CFI("  .cfi_def_cfa_register %ebp\n")
    "  pushl %ecx\n  pushl %edx\n"
    "  movl %esp, %edx\n"
    "  subl $8, %esp\n  andl $-16, %esp\n"
    "  movl %eax, (%esp)\n  movl %edx, 4(%esp)\n"
    "  call " JN_ENTER_ASKS "\n"
    "  testl %eax, %eax\n"
    "  movl -4(%ebp), %ecx\n  movl -8(%ebp), %edx\n"
    "  leave\n" JN_ENTER_CFI("  .cfi_def_cfa %esp, 4\n")
    "  ret\n" JN_ENTER_CFI("  .cfi_endproc\n") JN_ENTER_END);
extern void jn_reload_enter(void)
#ifndef _WIN32
    __attribute__((visibility("hidden")))
#endif
    ;

#define JN_SWITCH_SIZE 64
#define JN_SWITCH_SITE 32

static void jn_put_jump(char* at, uint64_t to_address, const char* code, size_t n, uint64_t address) {
    memcpy(at, code, n);
    uint32_t delta = (uint32_t)(to_address - (address + n + 4));
    memcpy(at + n, &delta, 4);
}

/* A thread of this generation continues at +32, where the version is selected like at a function's
 * entry; any other one asks, and goes to the previous code when the answer is no. */
static void jn_switch_build(char* at, uint64_t address, uint32_t generation, uint64_t next, uint64_t previous) {
    int32_t slot = (int32_t)jn_thread_offset(&jn_reload_thread.generation);
    memset(at, 0xcc, JN_SWITCH_SIZE);
#ifdef _WIN32
    int32_t block = (int32_t)(_tls_index * 4);
    memcpy(at, "\x64\xa1\x2c\0\0\0\x8b\x80", 8);             /* mov %fs:44, %eax; mov block(%eax), %eax */
    memcpy(at + 8, &block, 4);
    memcpy(at + 12, "\x81\xb8", 2);                            /* cmpl $generation, slot(%eax) */
    memcpy(at + 14, &slot, 4);
    memcpy(at + 18, &generation, 4);
    memcpy(at + 22, "\x73\x08\xeb\x0e", 4);                    /* jae +32; jmp +40 */
#else
    memcpy(at, "\x65\xa1", 2);                                 /* mov %gs:slot, %eax */
    memcpy(at + 2, &slot, 4);
    at[6] = 0x3d;                                              /* cmp $generation, %eax */
    memcpy(at + 7, &generation, 4);
    memcpy(at + 11, "\x73\x13", 2);                            /* jae +32 */
    memcpy(at + 13, "\xeb\x19", 2);                            /* jmp +40 */
#endif
    jn_put_jump(at + 32, next, "\xe9", 1, address + 32);
    memcpy(at + 37, "\x0f\x1f\x00", 3);
    at[40] = (char)0xb8;                                       /* mov $generation, %eax */
    memcpy(at + 41, &generation, 4);
    jn_put_jump(at + 45, (uint64_t)(uintptr_t)jn_reload_enter, "\xe8", 1, address + 45);
    memcpy(at + 50, "\x75\xec", 2);                            /* jne +32 */
    jn_put_jump(at + 52, previous, "\xe9", 1, address + 52);
}
