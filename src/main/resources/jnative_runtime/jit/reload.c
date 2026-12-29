/* Hot reload: installs the patches that "jnative reload" builds, while the program runs.
 *
 * When the replaced functions keep their contract with their callers, their entries simply jump to the
 * new code and frames on the stack finish the old one. Otherwise old and new code must not mix in one
 * thread: each thread moves to the new generation by itself, at the first call of a replaced function
 * that finds none of the old code on its stack. */

#include <limits.h>
#include <poll.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/un.h>

typedef struct {
    uint32_t entry, symbol, unit, unused;
} JnPatchReplaced;

typedef struct {
    uint32_t symbol, mirror, method, descriptor, access, unit;
} JnPatchAdded;

typedef struct {
    uint32_t slot, slot_offset, target, target_offset;
} JnPatchFixup;

typedef struct {
    uint64_t offset, size;
} JnPatchUnit;

typedef struct {
    uint32_t start, end;
} JnOldCode;

typedef struct {
    JnOldCode* old;       /* code that must have left a thread's stack, by address */
    uint32_t   old_count;
} JnGeneration;

#define JN_GENERATIONS 1024
static JnGeneration jn_generations[JN_GENERATIONS];
static uint32_t     jn_generation;

static struct {
    int  log;
    int  verify;
    char path[sizeof(((struct sockaddr_un*)0)->sun_path)];
    int  file;
} jn_reload_config;

static int32_t* jn_replaced;    /* positions of the functions that the last patch replaced */
static size_t   jn_replaced_count;
static uint32_t jn_reload_body;  /* number of the last patch */

static __attribute__((format(printf, 1, 2))) void jn_reload_log(const char* format, ...) {
    if (jn_reload_config.log < 1) return;
    char line[1024];
    int n = snprintf(line, sizeof(line), "[reload] ");
    va_list args;
    va_start(args, format);
    n += vsnprintf(line + n, sizeof(line) - (size_t)n - 1, format, args);
    va_end(args);
    if (n > (int)sizeof(line) - 2) n = sizeof(line) - 2;
    line[n++] = '\n';
    (void)!write(2, line, (size_t)n);
}

/* ---------------------------------------------------------------- switching thread by thread */

/* Return address inside code that a generation up to "to" replaced, or 0. General registers only. */
static __attribute__((target("general-regs-only"), always_inline)) inline
int jn_is_old_code(uintptr_t word, uint32_t from, uint32_t to) {
    for (uint32_t g = from + 1; g <= to; g++) {
        const JnGeneration* generation = &jn_generations[g];
        uint32_t lo = 0, hi = generation->old_count;
        while (lo < hi) {
            uint32_t mid = (lo + hi) / 2;
            if (generation->old[mid].start < word) lo = mid + 1; else hi = mid;
        }
        if (lo > 0 && word <= generation->old[lo - 1].end) return 1;
    }
    return 0;
}

/* Runs on the entry of a replaced function with the caller's argument registers saved in the stack. */
__attribute__((used, noinline, target("general-regs-only")))
int jn_reload_decide(uint32_t generation, const uintptr_t* sp) {
    JnReloadThread* t = &jn_reload_thread;
    if (t->generation >= generation) return 1;
    uintptr_t top = jn_stack_hi;
    /* A new thread: glibc keeps its control block at the top of the stack. */
    if (top == 0) top = (uintptr_t)__builtin_thread_pointer();
    if (top == UINTPTR_MAX || top <= (uintptr_t)sp) return 0;
    const uintptr_t* hi = (const uintptr_t*)(top & ~(uintptr_t)7);
    if (t->blocked_at >= sp && t->blocked_at < hi && *t->blocked_at == t->blocked_by) return 0;
    uint32_t husk = t->husk_count;
    while (husk > 0 && t->husks[husk - 1].at < sp) husk--;
    for (const volatile uintptr_t* at = sp; at < hi; at++) {
        if (husk > 0 && at == t->husks[husk - 1].at) {
            /* Nothing of that frame runs again but its end; what called it comes next. */
            at = t->husks[--husk].frame;
            continue;
        }
        uintptr_t word = *at;
        if (word > UINT32_MAX || !jn_is_old_code(word, t->generation, generation)) continue;
        t->blocked_at = (const uintptr_t*)at;
        t->blocked_by = word;
        return 0;
    }
    t->blocked_at = NULL;
    t->generation = generation;
    return 1;
}

/* A loop asks where to go on: the loop entry that takes over its frame, or NULL to stay. */
__attribute__((noinline)) void* __jnative_osr(JnLoopRecord* record) {
    uint32_t target = __atomic_load_n(&record->target, __ATOMIC_ACQUIRE);
    /* The frame of the loop may be old code: it stops being used. The frames that called it may not. */
    const uintptr_t* loop = *(const uintptr_t* const*)__builtin_frame_address(0);
    if (target == 0 || !jn_reload_decide(__atomic_load_n(&jn_generation, __ATOMIC_ACQUIRE), loop + 1)) return NULL;
    return (void*)(uintptr_t)target;
}

/* The loop that newer code has in place of this one, or NULL. */
static const JnLoop* jn_loop_successor(const JnLoop* old) {
    const JnLoop* found = NULL;
    for (size_t i = 0; i < jn_loop_count; i++) {
        const JnLoop* l = &jn_loops[i];
        if (l->method != old->method || l->patch >= 0 || !l->current || l->record->state != old->record->state) continue;
        if (l->entry == old->entry) return l;
        if (found == NULL) found = l;
    }
    return found;
}

static void jn_loops_update(void) {
    for (size_t i = 0; i < jn_loop_count; i++) {
        JnLoop* l = &jn_loops[i];
        uint64_t target = 0;
        int runs = l->current;
#ifdef JN_JIT
        if (l->patch >= 0) runs = jn_versions[l->patch].state == JN_V_ACTIVE || jn_versions[l->patch].state == JN_V_COUNTING;
        else if (runs && l->position >= 0 && jn_version_of != NULL && jn_version_of[l->position] != 0) target = l->entry;
#endif
        if (!runs) {
            const JnLoop* next = jn_loop_successor(l);
            if (next != NULL) target = next->entry;
            else if (!l->reported) {
                l->reported = 1;
                int32_t at = jn_sym_at(l->method);
                jn_reload_log("a loop that already runs in %s stays on its old code: what comes before the loop changed",
                              at >= 0 && !jn_in_arena(l->method) ? jn_sym_function_name(at) : "an added function");
            }
        }
        if (l->record->target == (uint32_t)target) continue;
        __atomic_store_n(&l->record->target, (uint32_t)target, __ATOMIC_RELEASE);
        __atomic_store_n(&l->record->ask, target != 0, __ATOMIC_RELEASE);
    }
}

/* Generation in r11d; the result is in the zero flag. */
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
    int32_t slot = (int32_t)((char*)&jn_reload_thread.generation - (char*)__builtin_thread_pointer());
    memset(at, 0xcc, JN_SWITCH_SIZE);
    memcpy(at, "\x64\x44\x8b\x1c\x25", 5);                     /* mov %fs:slot, %r11d */
    memcpy(at + 5, &slot, 4);
    memcpy(at + 9, "\x41\x81\xfb", 3);                         /* cmp $generation, %r11d */
    memcpy(at + 12, &generation, 4);
    memcpy(at + 16, "\x73\x0e", 2);                            /* jae +32 */
    memcpy(at + 18, "\xeb\x14", 2);                            /* jmp +40 */
    memcpy(at + 20, "\x0f\x1f\x44\x00\x00\x0f\x1f\x44\x00\x00\x66\x90", 12);
    jn_put_jump(at + 32, next, "\xe9", 1, address + 32);
    memcpy(at + 37, "\x0f\x1f\x00", 3);
    memcpy(at + 40, "\x41\xbb", 2);                            /* mov $generation, %r11d */
    memcpy(at + 42, &generation, 4);
    jn_put_jump(at + 46, (uint64_t)(uintptr_t)jn_reload_enter, "\xe8", 1, address + 46);
    memcpy(at + 51, "\x75\xeb", 2);                            /* jne +32 */
    jn_put_jump(at + 53, previous, "\xe9", 1, address + 53);
}

static JnOldCode* jn_old_code;
static size_t     jn_old_count, jn_old_cap;

static void jn_old_add(uint32_t start, uint32_t end) {
    if (jn_old_count == jn_old_cap) {
        size_t cap = jn_old_cap ? jn_old_cap * 2 : 256;
        JnOldCode* grown = realloc(jn_old_code, cap * sizeof(*grown));
        if (grown == NULL) {
            fprintf(stderr, "[jnative] hot reload: out of memory\n");
            abort();
        }
        jn_old_code = grown;
        jn_old_cap = cap;
    }
    jn_old_code[jn_old_count++] = (JnOldCode){start, end};
}

static int jn_compare_old(const void* a, const void* b) {
    uint32_t x = ((const JnOldCode*)a)->start, y = ((const JnOldCode*)b)->start;
    return x < y ? -1 : x > y;
}

#ifdef JN_JIT
static void jn_old_version(const JnVersion* v) {
    int32_t patch = (int32_t)(v - jn_versions);
    for (uint32_t i = 0; i < jn_code_range_count; i++) {
        if (jn_code_ranges[i].patch == patch) jn_old_add(jn_code_ranges[i].start, jn_code_ranges[i].end);
    }
}
#endif

/* ---------------------------------------------------------------- applying a patch */

static uint32_t jn_patch_u32(const char* p, size_t at) {
    uint32_t v;
    memcpy(&v, p + at, 4);
    return v;
}

static uint64_t jn_patch_u64(const char* p, size_t at) {
    uint64_t v;
    memcpy(&v, p + at, 8);
    return v;
}

static const char* jn_patch_check(const char* p, size_t size) {
    if (size < JN_PATCH_HEADER_SIZE || jn_patch_u32(p, 0) != JN_PATCH_MAGIC) return "not a hot-reload patch";
    if (jn_patch_u32(p, 4) != JN_PATCH_VERSION) return "the patch has another format version";
    if (jn_patch_u64(p, JN_PATCH_SIZE) != size) return "the patch is incomplete";
    if (jn_build_id[0] == '\0' || strncmp(p + JN_PATCH_BUILD_ID, jn_build_id, sizeof(jn_build_id)) != 0) {
        return "the patch was made for another build of the program";
    }
    if (jn_reload_config.verify && jn_patch_u32(p, JN_PATCH_VERIFIED) == 0) {
        return "JN_RELOAD_VERIFY=1 accepts only patches made with \"jnative reload --verify\"";
    }
    static const struct { int count, offset, entry; } tables[] = {
        {JN_PATCH_REPLACED_COUNT, JN_PATCH_REPLACED, sizeof(JnPatchReplaced)}, {JN_PATCH_ADDED_COUNT, JN_PATCH_ADDED, sizeof(JnPatchAdded)},
        {JN_PATCH_FIXUP_COUNT, JN_PATCH_FIXUPS, sizeof(JnPatchFixup)}, {JN_PATCH_UNIT_COUNT, JN_PATCH_UNITS, sizeof(JnPatchUnit)},
        {JN_PATCH_LITERAL_COUNT, JN_PATCH_LITERALS, sizeof(uint32_t)},
    };
    for (size_t i = 0; i < sizeof(tables) / sizeof(tables[0]); i++) {
        uint64_t offset = jn_patch_u64(p, (size_t)tables[i].offset), n = jn_patch_u32(p, (size_t)tables[i].count);
        if (offset > size || n * (uint64_t)tables[i].entry > size - offset) return "the patch is damaged";
    }
    uint64_t object = jn_patch_u64(p, JN_PATCH_OBJECT), object_size = jn_patch_u64(p, JN_PATCH_OBJECT_SIZE);
    uint64_t names = jn_patch_u64(p, JN_PATCH_NAMES), names_size = jn_patch_u64(p, JN_PATCH_NAMES_SIZE);
    if (object > size || object_size > size - object || names > size || names_size == 0 || names_size > size - names
        || p[names + names_size - 1] != '\0') {
        return "the patch is damaged";
    }
    return NULL;
}

/* A function that changes its version: one of the image or one that an earlier patch added. */
typedef struct {
    uint64_t    address;
    uint64_t    size;      /* of the code of the image */
    uint64_t    target;    /* 0: back to the code behind the entry */
    JnEntry*    entry;
    const char* name;
} JnTouched;

static JnTouched jn_touch_image(int32_t position, uint64_t target) {
    const Elf64_Sym* s = &jn_syms[jn_sym_functions[position]];
    return (JnTouched){s->st_value, s->st_size, target, &jn_entries[position], jn_sym_name(jn_sym_functions[position])};
}

/* The code that stops being called: it may still be on the stack of a thread. */
static void jn_touched_old(const JnTouched* t, const JnLoad* load) {
    if (t->size != 0) jn_old_add((uint32_t)t->address, (uint32_t)(t->address + t->size));
    for (uint32_t i = 0; i < jn_code_range_count; i++) {
        const JnCodeRange* r = &jn_code_ranges[i];
        if (r->patch >= 0 || (r->start >= load->text && r->start < load->text + load->text_size)) continue;
        if (t->size != 0 ? r->origin == t->address : r->origin == 0 && strcmp(r->name, t->name) == 0) jn_old_add(r->start, r->end);
    }
}

static int jn_patch_add(const char* name, uint64_t address, int function) {
    size_t n = strlen(name) + 1;
    JnAdded* a = calloc(1, sizeof(*a) + n);
    if (a == NULL) return 0;
    a->address = address;
    a->function = function;
    memcpy(a->name, name, n);
    a->next = jn_added;
    __atomic_store_n(&jn_added, a, __ATOMIC_RELEASE);
    return 1;
}

/* The caller holds jn_code_lock and keeps the patch in memory for good. */
static int jn_patch_apply(const char* p, char* answer, size_t answer_size) {
    const char* names = p + jn_patch_u64(p, JN_PATCH_NAMES);
    const char* object = p + jn_patch_u64(p, JN_PATCH_OBJECT);
    const JnPatchReplaced* replaced = (const JnPatchReplaced*)(p + jn_patch_u64(p, JN_PATCH_REPLACED));
    const JnPatchAdded* added = (const JnPatchAdded*)(p + jn_patch_u64(p, JN_PATCH_ADDED));
    uint32_t count = jn_patch_u32(p, JN_PATCH_REPLACED_COUNT), added_count = jn_patch_u32(p, JN_PATCH_ADDED_COUNT);
    int contract = jn_patch_u32(p, JN_PATCH_CONTRACT) != 0, ok = 0;
    size_t symbols = 0, touched_count = 0;
    const Elf64_Sym* symbol = NULL;
    const char* symbol_names = NULL;
    static JnLoad load;
    memset(&load, 0, sizeof(load));
    load.patch = -1;
    load.reload = 1;
    int32_t* now = calloc(count + 1, sizeof(*now));
    JnTouched* touched = calloc(count + jn_replaced_count + added_count + 1, sizeof(*touched));
    if (contract && jn_generation + 1 == JN_GENERATIONS) {
        snprintf(answer, answer_size, "too many reloads, restart the program");
        goto done;
    }
    if (now == NULL || touched == NULL) {
        snprintf(answer, answer_size, "out of memory");
        goto done;
    }
    if (count > 0) {
        const Elf64_Ehdr* eh = (const Elf64_Ehdr*)object;
        const Elf64_Shdr* sh = (const Elf64_Shdr*)(object + eh->e_shoff);
        for (int i = 0; i < eh->e_shnum; i++) {
            if (sh[i].sh_type != SHT_SYMTAB) continue;
            symbols = sh[i].sh_size / sizeof(Elf64_Sym);
            symbol = (const Elf64_Sym*)(object + sh[i].sh_offset);
            symbol_names = object + sh[sh[i].sh_link].sh_offset;
        }
        load.origins = calloc(symbols + 1, sizeof(uint32_t));
        if (load.origins == NULL) {
            snprintf(answer, answer_size, "out of memory");
            goto done;
        }
        for (uint32_t i = 0; i < count; i++) {
            now[i] = jn_sym_at(replaced[i].entry);
            if (now[i] < 0 || jn_sym_address(now[i]) != replaced[i].entry || !jn_code_replaceable(replaced[i].entry)
                || replaced[i].symbol >= symbols) {
                snprintf(answer, answer_size, "%s cannot be replaced", now[i] < 0 ? "a function" : jn_sym_function_name(now[i]));
                goto done;
            }
            load.origins[replaced[i].symbol] = replaced[i].entry;
        }
        if (!jn_code_load(object, jn_patch_u64(p, JN_PATCH_OBJECT_SIZE), &load)) {
            snprintf(answer, answer_size, "%s", load.error);
            goto done;
        }
    }
    for (uint32_t i = 0; i < count; i++) touched[touched_count++] = jn_touch_image(now[i], load.own[replaced[i].symbol]);
    for (size_t k = 0; k < jn_replaced_count; k++) {
        uint32_t i = 0;
        while (i < count && now[i] != jn_replaced[k]) i++;
        if (i == count) touched[touched_count++] = jn_touch_image(jn_replaced[k], 0);
    }
    for (uint32_t i = 0; i < added_count; i++) {
        if (added[i].symbol >= symbols) continue;
        const char* name = symbol_names + symbol[added[i].symbol].st_name;
        JnAdded* a = jn_added_find(name, 1);
        if (a != NULL && jn_code_replaceable(a->address)) {
            touched[touched_count++] = (JnTouched){a->address, 0, load.own[added[i].symbol], &a->entry, a->name};
        }
    }

    char* switches = NULL;
    JnOldCode* old = NULL;
    size_t switches_size = touched_count * JN_SWITCH_SIZE;
    if (contract) {
        switches = jn_arena_text(switches_size);
        if (switches == NULL || !jn_code_protect(switches, switches_size, PROT_READ | PROT_WRITE | PROT_EXEC)) {
            snprintf(answer, answer_size, "the code arena is full (JN_JIT_ARENA)");
            goto done;
        }
    }
    /* Nothing below can fail: every function switches, or none did. */
    const JnPatchFixup* fixups = (const JnPatchFixup*)(p + jn_patch_u64(p, JN_PATCH_FIXUPS));
    for (uint32_t i = 0; i < jn_patch_u32(p, JN_PATCH_FIXUP_COUNT); i++) {
        if (fixups[i].slot >= symbols || fixups[i].target >= symbols) continue;
        uint64_t slot = load.own[fixups[i].slot];
        if (slot == 0 || slot != load.known[fixups[i].slot]) continue;    /* an earlier patch brought this data */
        jn_ref_put((void*)(uintptr_t)(slot + fixups[i].slot_offset),
                   (void*)(uintptr_t)(load.known[fixups[i].target] + fixups[i].target_offset));
    }
    for (size_t i = 1; i < symbols; i++) {
        int type = ELF64_ST_TYPE(symbol[i].st_info);
        if (ELF64_ST_BIND(symbol[i].st_info) == STB_LOCAL || load.own[i] == 0 || load.own[i] != load.known[i]) continue;
        jn_patch_add(symbol_names + symbol[i].st_name, load.own[i], type == STT_FUNC);
    }
    const uint32_t* literals = (const uint32_t*)(p + jn_patch_u64(p, JN_PATCH_LITERALS));
    for (uint32_t i = 0; i < jn_patch_u32(p, JN_PATCH_LITERAL_COUNT); i++) {
        if (literals[i] < symbols && load.own[literals[i]] != 0) __jnative_string_intern((void*)(uintptr_t)load.known[literals[i]]);
    }
    for (uint32_t i = 0; i < added_count; i++) {
        if (added[i].symbol >= symbols || added[i].mirror >= symbols) continue;
        jn_reload_row(load.own[added[i].symbol], symbol_names + symbol[added[i].symbol].st_name,
                      (void*)(uintptr_t)load.known[added[i].mirror], names + added[i].method, names + added[i].descriptor,
                      (int32_t)added[i].access);
    }
    jn_old_count = 0;
#ifdef JN_JIT
    int32_t* positions = calloc(count + jn_replaced_count + 1, sizeof(int32_t));
    size_t position_count = 0;
    for (uint32_t i = 0; positions != NULL && i < count; i++) positions[position_count++] = now[i];
    for (size_t k = 0; positions != NULL && k < jn_replaced_count; k++) positions[position_count++] = jn_replaced[k];
    jn_jit_forget(positions, position_count, jn_old_version);
    free(positions);
    __atomic_store_n(&jn_overlays, NULL, __ATOMIC_RELEASE);
    static uint32_t unit_base;
    const JnPatchUnit* units = (const JnPatchUnit*)(p + jn_patch_u64(p, JN_PATCH_UNITS));
    uint32_t unit_count = jn_patch_u32(p, JN_PATCH_UNIT_COUNT);
    for (uint32_t i = 0; i < count + added_count; i++) {
        uint32_t unit = i < count ? replaced[i].unit : added[i - count].unit;
        uint32_t from = i < count ? replaced[i].symbol : added[i - count].symbol;
        if (unit == 0 || unit > unit_count || from >= symbols) continue;
        jn_jit_overlay(symbol_names + symbol[from].st_name, p + units[unit - 1].offset, units[unit - 1].size, unit_base + unit - 1);
    }
    unit_base += unit_count;
#endif
    if (contract) {
        uint32_t generation = jn_generation + 1;
        for (size_t k = 0; k < touched_count; k++) jn_touched_old(&touched[k], &load);
        if (jn_old_count > 1) qsort(jn_old_code, jn_old_count, sizeof(*jn_old_code), jn_compare_old);
        old = malloc((jn_old_count + 1) * sizeof(*old));
        if (old == NULL) {
            fprintf(stderr, "[jnative] hot reload: out of memory\n");
            abort();
        }
        memcpy(old, jn_old_code, jn_old_count * sizeof(*old));
        jn_generations[generation] = (JnGeneration){old, (uint32_t)jn_old_count};
        for (size_t k = 0; k < touched_count; k++) {
            const JnTouched* t = &touched[k];
            uint64_t stub = (uint64_t)(uintptr_t)(switches + k * JN_SWITCH_SIZE), built = t->address + JN_PATCH_ENTRY_SIZE;
            uint64_t head = *(const uint64_t*)(uintptr_t)t->address & 0xffffffffffull;
            uint64_t previous = head == JN_ENTRY_NOP ? built : built + (uint64_t)(int64_t)(int32_t)(head >> 8);
            jn_switch_build(switches + k * JN_SWITCH_SIZE, stub, generation, t->target ? t->target : built, previous);
        }
        jn_code_protect(switches, switches_size, PROT_READ | PROT_EXEC);
        for (size_t k = 0; k < touched_count; k++) {
            uint64_t stub = (uint64_t)(uintptr_t)(switches + k * JN_SWITCH_SIZE), built = touched[k].address + JN_PATCH_ENTRY_SIZE;
            *touched[k].entry = (JnEntry){stub + JN_SWITCH_SITE, touched[k].target ? touched[k].target : built, generation};
        }
        __atomic_store_n(&jn_generation, generation, __ATOMIC_RELEASE);
        for (size_t k = 0; k < touched_count; k++) {
            jn_code_redirect(touched[k].address, (uint64_t)(uintptr_t)(switches + k * JN_SWITCH_SIZE));
        }
    } else {
        for (size_t k = 0; k < touched_count; k++) {
            JnEntry* e = touched[k].entry;
            e->base = touched[k].target ? touched[k].target : e->site ? touched[k].address + JN_PATCH_ENTRY_SIZE : 0;
            jn_code_redirect(e->site ? e->site : touched[k].address, e->base);
        }
    }
    jn_reload_body++;
    for (size_t i = 1; i < symbols; i++) {
        if (load.own[i] == 0 || strncmp(symbol_names + symbol[i].st_name, "jn_osr$", 7) != 0) continue;
        jn_loop_add((JnLoopRecord*)(uintptr_t)load.own[i], -1, jn_reload_body);
    }
    for (size_t k = 0; k < touched_count; k++) jn_loops_replace(touched[k].address, touched[k].target ? jn_reload_body : 0);
    jn_loops_update();
    size_t back = touched_count;
    for (size_t k = 0; k < touched_count; k++) back -= touched[k].target != 0;
    if (jn_reload_config.log >= 2) {
        for (size_t k = 0; k < touched_count; k++) jn_reload_log("  %s %s", touched[k].target ? "new  " : "built", touched[k].name);
    }
    free(jn_replaced);
    jn_replaced = now;
    jn_replaced_count = count;
    now = NULL;
    snprintf(answer, answer_size, "%u function(s) replaced, %u added, %zu back to the built version%s", count, added_count, back,
             contract ? "; each thread switches when it has left the old code" : "");
    ok = 1;
done:
    free(now);
    free(touched);
    free(load.origins);
    free(load.own);
    free(load.known);
    return ok;
}

static void jn_patch_receive(char* patch, size_t size, char* answer, size_t answer_size) {
    char text[768];
    const char* problem = jn_patch_check(patch, size);
    int ok = 0;
    if (problem != NULL) {
        snprintf(text, sizeof(text), "%s", problem);
    } else {
        pthread_mutex_lock(&jn_code_lock);
        ok = jn_patch_apply(patch, text, sizeof(text));
        pthread_mutex_unlock(&jn_code_lock);
    }
    if (!ok) free(patch);
    snprintf(answer, answer_size, "%s %s\n", ok ? "OK" : "ERROR", text);
    jn_reload_log("%s%s", ok ? "" : "refused: ", text);
}

/* ---------------------------------------------------------------- delivery */

static char* jn_read_all(int fd, size_t size) {
    char* data = malloc(size);
    size_t got = 0;
    while (data != NULL && got < size) {
        ssize_t n = read(fd, data + got, size - got);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) {
            free(data);
            return NULL;
        }
        got += (size_t)n;
    }
    return data;
}

#define JN_PATCH_LIMIT (1ull << 30)

static void jn_reload_client(int fd) {
    struct ucred peer;
    socklen_t n = sizeof(peer);
    char answer[1024];
    /* A patch is code: only the user of the program and root may send one. */
    if (getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &peer, &n) != 0 || (peer.uid != geteuid() && peer.uid != 0)) return;
    struct timeval wait = {30, 0};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &wait, sizeof(wait));
    uint64_t size = 0;
    char* patch = jn_read_all(fd, sizeof(size));
    if (patch == NULL) return;
    memcpy(&size, patch, sizeof(size));
    free(patch);
    patch = size >= JN_PATCH_HEADER_SIZE && size <= JN_PATCH_LIMIT ? jn_read_all(fd, (size_t)size) : NULL;
    if (patch == NULL) snprintf(answer, sizeof(answer), "ERROR the patch is incomplete\n");
    else jn_patch_receive(patch, (size_t)size, answer, sizeof(answer));
    (void)!write(fd, answer, strlen(answer));
}

/* Threads that are kept on the old code by one of their frames. */
static void jn_reload_waiting(void) {
    static uintptr_t reported[64];
    static int count;
    static uint32_t generation;
    if (jn_reload_config.log < 1 || jn_generation == 0) return;
    if (generation != jn_generation) count = 0;
    generation = jn_generation;
    jn_mutex_lock(&jn_hold_list_lock);
    for (JnHoldThread* t = jn_hold_threads; t != NULL; t = t->next) {
        if (!__atomic_load_n(&t->live, __ATOMIC_ACQUIRE) || t->reload_p == NULL) continue;
        uintptr_t by = __atomic_load_n(&t->reload_p->blocked_by, __ATOMIC_RELAXED);
        if (t->reload_p->generation >= generation || t->reload_p->blocked_at == NULL || by == 0) continue;
        int32_t at = -1;
        const JnCodeRange* r = jn_in_arena(by) ? jn_code_range(by - 1) : NULL;
        if (r == NULL) at = jn_sym_at(by - 1);
        const char* name = r != NULL ? r->name : at >= 0 ? jn_sym_function_name(at) : "?";
        int known = 0;
        for (int i = 0; i < count; i++) known |= reported[i] == by;
        if (known || count == 64) continue;
        reported[count++] = by;
        jn_reload_log("a thread is still inside the old %s; it switches when that returns", name);
    }
    jn_mutex_unlock(&jn_hold_list_lock);
}

static void jn_reload_remove_socket(void) { unlink(jn_reload_config.path); }

static int jn_reload_listen(void) {
    struct sockaddr_un address = {.sun_family = AF_UNIX};
    struct stat st;
    snprintf(address.sun_path, sizeof(address.sun_path), "%s", jn_reload_config.path);
    if (lstat(address.sun_path, &st) == 0 && S_ISSOCK(st.st_mode) && st.st_uid == geteuid()) unlink(address.sun_path);
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd >= 0) fchmod(fd, 0600);
    if (fd < 0 || bind(fd, (struct sockaddr*)&address, sizeof(address)) != 0 || chmod(address.sun_path, 0600) != 0
        || listen(fd, 4) != 0) {
        fprintf(stderr, "[jnative] hot reload: cannot listen on %s: %s\n", address.sun_path, strerror(errno));
        if (fd >= 0) close(fd);
        return -1;
    }
    atexit(jn_reload_remove_socket);
    return fd;
}

/* The same without a socket, for programs behind a container or another system: a file that appears or changes. */
static void jn_reload_watch(void) {
    struct timespec last = {0, 0}, pause = {0, 250000000};
    for (;;) {
        nanosleep(&pause, NULL);
        jn_reload_waiting();
        struct stat st;
        int fd = open(jn_reload_config.path, O_RDONLY | O_CLOEXEC);
        if (fd < 0) continue;
        if (fstat(fd, &st) == 0 && S_ISREG(st.st_mode) && st.st_size >= JN_PATCH_HEADER_SIZE && (uint64_t)st.st_size <= JN_PATCH_LIMIT
            && (st.st_mtim.tv_sec != last.tv_sec || st.st_mtim.tv_nsec != last.tv_nsec)) {
            char answer[1024];
            if ((st.st_uid != geteuid() && st.st_uid != 0) || (st.st_mode & (S_IWGRP | S_IWOTH)) != 0) {
                last = st.st_mtim;
                fprintf(stderr, "[jnative] hot reload: %s must be writable only by the user of the program\n", jn_reload_config.path);
            } else {
                char* patch = jn_read_all(fd, (size_t)st.st_size);
                if (patch != NULL && jn_patch_u64(patch, JN_PATCH_SIZE) == (uint64_t)st.st_size) {
                    last = st.st_mtim;
                    jn_patch_receive(patch, (size_t)st.st_size, answer, sizeof(answer));
                    fprintf(stderr, "[jnative] hot reload: %s", answer);
                } else {
                    free(patch);   /* still being written */
                }
            }
        }
        close(fd);
    }
}

static void* jn_reload_main(void* unused) {
    (void)unused;
    prctl(PR_SET_NAME, "jn-reload");
    pthread_mutex_lock(&jn_code_lock);
    int ready = jn_code_start(1);
    pthread_mutex_unlock(&jn_code_lock);
    if (!ready) return NULL;
    if (jn_reload_config.file) jn_reload_watch();
    int listener = jn_reload_listen();
    if (listener < 0) return NULL;
    jn_reload_log("listening on %s", jn_reload_config.path);
    for (;;) {
        struct pollfd p = {listener, POLLIN, 0};
        if (poll(&p, 1, jn_generation ? 1000 : -1) > 0) {
            int fd = accept4(listener, NULL, NULL, SOCK_CLOEXEC);
            if (fd < 0) continue;
            jn_reload_client(fd);
            close(fd);
        }
        jn_reload_waiting();
    }
    return NULL;
}

static void jn_reload_start(void) {
    static const char* const modes[] = {"off", "on", NULL};
    if (jn_env_choice("JN_RELOAD", modes) == 0) return;
    jn_reload_config.log = (int)jn_env_count("JN_RELOAD_LOG", 0);
    jn_reload_config.verify = jn_env_count("JN_RELOAD_VERIFY", 0) != 0;
    const char* path = getenv("JN_RELOAD_SOCKET");
    char standard[64];
    snprintf(standard, sizeof(standard), "unix:/tmp/jnative-%d.sock", (int)getpid());
    if (path == NULL || path[0] == '\0') path = standard;
    jn_reload_config.file = strncmp(path, "file:", 5) == 0;
    if (strncmp(path, "file:", 5) == 0 || strncmp(path, "unix:", 5) == 0) path += 5;
    if (snprintf(jn_reload_config.path, sizeof(jn_reload_config.path), "%s", path) >= (int)sizeof(jn_reload_config.path)) {
        fprintf(stderr, "[jnative] JN_RELOAD_SOCKET is too long\n");
        return;
    }
    if (!jn_service_thread(jn_reload_main)) fprintf(stderr, "[jnative] hot reload: cannot start its thread\n");
}
