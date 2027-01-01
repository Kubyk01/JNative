/* The way into a function whose new code waits until a thread has left the old one. */

/* Generation in %r0, the way back in %r1; the answer is the condition code. */
__asm__(
    ".text\n.p2align 4\n.type jn_reload_enter,@function\njn_reload_enter:\n"
    "  .cfi_startproc\n"
    "  stmg %r2, %r15, 16(%r15)\n  .cfi_offset %r14, -48\n  .cfi_offset %r15, -40\n"
    "  std %f0, 128(%r15)\n  std %f2, 136(%r15)\n  std %f4, 144(%r15)\n  std %f6, 152(%r15)\n"
    "  lgr %r2, %r0\n  lgr %r0, %r15\n"
    "  aghi %r15, -168\n  .cfi_def_cfa_offset 328\n"
    "  stg %r0, 0(%r15)\n  stg %r1, 160(%r15)\n"
    "  lgr %r3, %r15\n"
    "  brasl %r14, jn_reload_decide\n"
    "  ltr %r2, %r2\n"
    "  lg %r1, 160(%r15)\n"
    "  ld %f0, 296(%r15)\n  ld %f2, 304(%r15)\n  ld %f4, 312(%r15)\n  ld %f6, 320(%r15)\n"
    "  lmg %r2, %r15, 184(%r15)\n"
    "  br %r1\n  .cfi_endproc\n.size jn_reload_enter, .-jn_reload_enter\n");
extern void jn_reload_enter(void) __attribute__((visibility("hidden")));

#define JN_SWITCH_SIZE 80
#define JN_SWITCH_SITE 40

static void jn_put_relative(char* at, uint64_t address, uint64_t target) {
    int32_t halves = (int32_t)((int64_t)(target - address) / 2);
    memcpy(at + 2, &halves, 4);
}

/* A thread of this generation continues at the site, where the version is selected like at a function's
 * entry; any other one asks, and goes to the previous code when the answer is no. */
static void jn_switch_build(char* at, uint64_t address, uint32_t generation, uint64_t next, uint64_t previous) {
    int32_t slot = (int32_t)jn_thread_offset(&jn_reload_thread.generation);
    for (int i = 0; i < JN_SWITCH_SIZE; i += 2) memcpy(at + i, "\x07\x07", 2);     /* nops */
    memcpy(at, "\xb2\x4f\x00\x10", 4);                       /* ear %r1, %a0 */
    memcpy(at + 4, "\xeb\x11\x00\x20\x00\x0d", 6);           /* sllg %r1, %r1, 32 */
    memcpy(at + 10, "\xb2\x4f\x00\x11", 4);                  /* ear %r1, %a1 */
    memcpy(at + 14, "\xe3\x00\x10\x00\x00\x58", 6);          /* ly %r0, slot(%r1) */
    at[16] = (char)(0x10 | (slot >> 8 & 15));
    at[17] = (char)slot;
    at[18] = (char)(slot >> 12);
    memcpy(at + 20, "\xc2\x0f", 2);                          /* clfi %r0, generation */
    memcpy(at + 22, &generation, 4);
    memcpy(at + 26, "\xa7\xa4\x00\x07", 4);                  /* jhe site */
    memcpy(at + 30, "\xa7\xf4\x00\x09", 4);                  /* j ask */
    memcpy(at + 40, "\xc0\xf4", 2);                          /* site: jg next */
    jn_put_relative(at + 40, address + 40, next);
    memcpy(at + 48, "\xc0\x0f", 2);                          /* ask: llilf %r0, generation */
    memcpy(at + 50, &generation, 4);
    memcpy(at + 54, "\xc0\x15", 2);                          /* brasl %r1, jn_reload_enter */
    jn_put_relative(at + 54, address + 54, (uint64_t)(uintptr_t)jn_reload_enter);
    memcpy(at + 60, "\xa7\x74\xff\xf6", 4);                  /* jne site */
    memcpy(at + 64, "\xc0\xf4", 2);                          /* jg previous */
    jn_put_relative(at + 64, address + 64, previous);
}
