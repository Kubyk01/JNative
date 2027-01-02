/* Leaves one stack and its thread area for another one; the registers that a call keeps wait on the stack. */

#define JN_AREA_DTV 8    /* in tcbhead_t of the C library */

static inline uintptr_t jn_fiber_area(void) {
    uintptr_t area;
    __asm__("movq %%fs:0, %0" : "=r"(area));
    return area;
}

/* Without the instruction for it, the kernel sets the thread area. */
static int jn_fiber_direct(void) {
    return (getauxval(AT_HWCAP2) & 2) != 0;
}

__attribute__((naked, noinline)) static void jn_fiber_switch(uintptr_t* save, uintptr_t sp, uintptr_t area, int direct) {
    __asm__ volatile(
        "pushq %rbp\n\tpushq %rbx\n\tpushq %r12\n\tpushq %r13\n\tpushq %r14\n\tpushq %r15\n\t"
        "movq %rsp, (%rdi)\n\t"
        "movq %rsi, %rsp\n\t"
        "testl %ecx, %ecx\n\t"
        "je 2f\n\t"
        ".byte 0xf3, 0x48, 0x0f, 0xae, 0xd2\n"    /* wrfsbase %rdx */
        "1:\tpopq %r15\n\tpopq %r14\n\tpopq %r13\n\tpopq %r12\n\tpopq %rbx\n\tpopq %rbp\n\tretq\n"
        "2:\tmovq %rdx, %rsi\n\tmovl $0x1002, %edi\n\tmovl $158, %eax\n\tsyscall\n\tjmp 1b");
}

__attribute__((naked, noinline)) static void jn_fiber_start(void) {
    __asm__ volatile(".cfi_undefined rip\n\txorl %ebp, %ebp\n\tmovq %r12, %rdi\n\tcallq *%r13\n\tud2");
}

/* What jn_fiber_switch finds on a stack that nothing has run on. */
static uintptr_t jn_fiber_first(uintptr_t top, void (*main)(void*), void* argument) {
    uintptr_t* sp = (uintptr_t*)(top & ~(uintptr_t)15) - 7;
    sp[0] = sp[1] = sp[4] = sp[5] = 0;
    sp[2] = (uintptr_t)main;
    sp[3] = (uintptr_t)argument;
    sp[6] = (uintptr_t)jn_fiber_start;
    return (uintptr_t)sp;
}
