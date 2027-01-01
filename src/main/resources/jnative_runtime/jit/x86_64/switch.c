/* Which version of a function a thread runs after a reload that changed the contract between functions. */

/* Generation in r11d; the result is in the zero flag. */
#ifdef _WIN32
__asm__(
    ".text\n.p2align 4\n.def jn_reload_enter\n.scl 2\n.type 32\n.endef\n.globl jn_reload_enter\njn_reload_enter:\n"
    ".seh_proc jn_reload_enter\n"
    "  pushq %rax\n  .seh_stackalloc 8\n  pushq %rcx\n  .seh_stackalloc 8\n  pushq %rdx\n  .seh_stackalloc 8\n"
    "  pushq %r8\n  .seh_stackalloc 8\n  pushq %r9\n  .seh_stackalloc 8\n  pushq %r10\n  .seh_stackalloc 8\n"
    "  subq $32, %rsp\n  .seh_stackalloc 32\n  .seh_endprologue\n"
    "  movl %r11d, %ecx\n  leaq 32(%rsp), %rdx\n"
    "  call jn_reload_decide\n"
    "  testl %eax, %eax\n"
    "  leaq 32(%rsp), %rsp\n"
    "  popq %r10\n  popq %r9\n  popq %r8\n  popq %rdx\n  popq %rcx\n  popq %rax\n"
    "  ret\n  .seh_endproc\n");
extern void jn_reload_enter(void);
#else
__asm__(
    ".text\n.p2align 4\n.type jn_reload_enter,@function\njn_reload_enter:\n"
    "  .cfi_startproc\n"
    "  pushq %rax\n  pushq %rdi\n  pushq %rsi\n  pushq %rdx\n  pushq %rcx\n  pushq %r8\n  pushq %r9\n  pushq %r10\n"
    "  .cfi_adjust_cfa_offset 64\n"
    "  movl %r11d, %edi\n  movq %rsp, %rsi\n"
    "  call jn_reload_decide\n"
    "  testl %eax, %eax\n"
    "  popq %r10\n  popq %r9\n  popq %r8\n  popq %rcx\n  popq %rdx\n  popq %rsi\n  popq %rdi\n  popq %rax\n"
    "  .cfi_adjust_cfa_offset -64\n"
    "  ret\n  .cfi_endproc\n.size jn_reload_enter, .-jn_reload_enter\n");
extern void jn_reload_enter(void) __attribute__((visibility("hidden")));
#endif

#define JN_SWITCH_SIZE 64
#define JN_SWITCH_SITE 32

static void jn_put_jump(char* at, uint64_t to_address, const char* code, size_t n, uint64_t address) {
    memcpy(at, code, n);
    int32_t delta = (int32_t)((int64_t)to_address - (int64_t)(address + n + 4));
    memcpy(at + n, &delta, 4);
}

/* A thread of this generation continues at +32, where the version is selected like at a function's
 * entry; any other one asks, and goes to the previous code when the answer is no. */
static void jn_switch_build(char* at, uint64_t address, uint32_t generation, uint64_t next, uint64_t previous) {
    int32_t slot = (int32_t)jn_thread_offset(&jn_reload_thread.generation);
    memset(at, 0xcc, JN_SWITCH_SIZE);
#ifdef _WIN32
    memcpy(at, "\x65\x4c\x8b\x1c\x25\x58\x00\x00\x00", 9);     /* mov %gs:0x58, %r11 */
    memcpy(at + 9, "\x4d\x8b\x1b", 3);                         /* mov (%r11), %r11 */
    memcpy(at + 12, "\x45\x8b\x9b", 3);                        /* mov slot(%r11), %r11d */
    memcpy(at + 15, &slot, 4);
    memcpy(at + 19, "\x41\x81\xfb", 3);                        /* cmp $generation, %r11d */
    memcpy(at + 22, &generation, 4);
    memcpy(at + 26, "\x73\x04", 2);                            /* jae +32 */
    memcpy(at + 28, "\xeb\x0a", 2);                            /* jmp +40 */
#else
    memcpy(at, "\x64\x44\x8b\x1c\x25", 5);                     /* mov %fs:slot, %r11d */
    memcpy(at + 5, &slot, 4);
    memcpy(at + 9, "\x41\x81\xfb", 3);                         /* cmp $generation, %r11d */
    memcpy(at + 12, &generation, 4);
    memcpy(at + 16, "\x73\x0e", 2);                            /* jae +32 */
    memcpy(at + 18, "\xeb\x14", 2);                            /* jmp +40 */
    memcpy(at + 20, "\x0f\x1f\x44\x00\x00\x0f\x1f\x44\x00\x00\x66\x90", 12);
#endif
    jn_put_jump(at + 32, next, "\xe9", 1, address + 32);
    memcpy(at + 37, "\x0f\x1f\x00", 3);
    memcpy(at + 40, "\x41\xbb", 2);                            /* mov $generation, %r11d */
    memcpy(at + 42, &generation, 4);
    jn_put_jump(at + 46, (uint64_t)(uintptr_t)jn_reload_enter, "\xe8", 1, address + 46);
    memcpy(at + 51, "\x75\xeb", 2);                            /* jne +32 */
    jn_put_jump(at + 53, previous, "\xe9", 1, address + 53);
}
