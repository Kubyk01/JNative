/* Leaves one stack and its thread area for another one; the registers that a call keeps wait on the stack. */

#define JN_AREA_DTV 0    /* in tcbhead_t of the C library */

static inline uintptr_t jn_fiber_area(void) {
    uintptr_t area;
    __asm__("mrs %0, tpidr_el0" : "=r"(area));
    return area;
}

static int jn_fiber_direct(void) {
    return 1;
}

__attribute__((naked, noinline)) static void jn_fiber_switch(uintptr_t* save, uintptr_t sp, uintptr_t area, int direct) {
    __asm__ volatile(
        "stp x29, x30, [sp, #-160]!\n\t"
        "stp x19, x20, [sp, #16]\n\tstp x21, x22, [sp, #32]\n\tstp x23, x24, [sp, #48]\n\t"
        "stp x25, x26, [sp, #64]\n\tstp x27, x28, [sp, #80]\n\t"
        "stp d8, d9, [sp, #96]\n\tstp d10, d11, [sp, #112]\n\tstp d12, d13, [sp, #128]\n\tstp d14, d15, [sp, #144]\n\t"
        "mov x9, sp\n\tstr x9, [x0]\n\t"
        "mov sp, x1\n\t"
        "msr tpidr_el0, x2\n\t"
        "ldp x19, x20, [sp, #16]\n\tldp x21, x22, [sp, #32]\n\tldp x23, x24, [sp, #48]\n\t"
        "ldp x25, x26, [sp, #64]\n\tldp x27, x28, [sp, #80]\n\t"
        "ldp d8, d9, [sp, #96]\n\tldp d10, d11, [sp, #112]\n\tldp d12, d13, [sp, #128]\n\tldp d14, d15, [sp, #144]\n\t"
        "ldp x29, x30, [sp], #160\n\tret");
}

__attribute__((naked, noinline)) static void jn_fiber_start(void) {
    __asm__ volatile(".cfi_undefined x30\n\tmov x29, #0\n\tmov x30, #0\n\tmov x0, x19\n\tblr x20\n\tbrk #0");
}

/* What jn_fiber_switch finds on a stack that nothing has run on. */
static uintptr_t jn_fiber_first(uintptr_t top, void (*main)(void*), void* argument) {
    uintptr_t* sp = (uintptr_t*)(top & ~(uintptr_t)15) - 20;
    memset(sp, 0, 20 * sizeof(*sp));
    sp[1] = (uintptr_t)jn_fiber_start;
    sp[2] = (uintptr_t)argument;
    sp[3] = (uintptr_t)main;
    return (uintptr_t)sp;
}
