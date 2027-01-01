/* Hot reload: installs the patches that "jnative reload" builds, while the program runs.
 *
 * When the replaced functions keep their contract with their callers, their entries simply jump to the
 * new code and frames on the stack finish the old one. Otherwise old and new code must not mix in one
 * thread: each thread moves to the new generation by itself, at the first call of a replaced function
 * that finds none of the old code on its stack. */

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
    char path[1024];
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

#ifdef _WIN32
#include "jnative_runtime/jit/windows/channel.c"
#else
#include "jnative_runtime/jit/linux/channel.c"
#endif

/* ---------------------------------------------------------------- switching thread by thread */

/* Return address inside code that a generation up to "to" replaced, or 0. General registers only. */
static __attribute__((always_inline JN_GENERAL_REGISTERS)) inline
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
__attribute__((used, noinline JN_GENERAL_REGISTERS))
int jn_reload_decide(uint32_t generation, const uintptr_t* sp) {
    JnReloadThread* t = &jn_reload_thread;
    if (t->generation >= generation) return 1;
    uintptr_t top = jn_stack_hi;
    if (top == 0) top = jn_thread_top();
    if (top == UINTPTR_MAX || top <= (uintptr_t)sp) return 0;
    const uintptr_t* hi = (const uintptr_t*)(top & ~(uintptr_t)(sizeof(uintptr_t) - 1));
    if (t->blocked_at >= sp && t->blocked_at < hi && *t->blocked_at == t->blocked_by) return 0;
    uint32_t husk = t->husk_count;
    while (husk > 0 && t->husks[husk - 1].at < sp) husk--;
    for (const volatile uintptr_t* at = sp; at < hi; at++) {
        if (husk > 0 && at == t->husks[husk - 1].at) {
            /* Nothing of that frame runs again but its end; what called it comes next. */
            at = t->husks[--husk].back - 1;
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
    const uintptr_t* loop = JN_FRAME_OF_CALLER();
    if (target == 0 || loop == NULL || !jn_reload_decide(__atomic_load_n(&jn_generation, __ATOMIC_ACQUIRE), jn_frame_back(loop))) return NULL;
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

#if defined(__aarch64__)
#include "jnative_runtime/jit/aarch64/switch.c"
#elif defined(__riscv)
#include "jnative_runtime/jit/riscv64/switch.c"
#elif defined(__powerpc64__)
#include "jnative_runtime/jit/ppc64/switch.c"
#elif defined(__s390x__)
#include "jnative_runtime/jit/s390x/switch.c"
#elif defined(__arm__)
#include "jnative_runtime/jit/arm/switch.c"
#elif defined(__i386__)
#include "jnative_runtime/jit/i386/switch.c"
#else
#include "jnative_runtime/jit/x86_64/switch.c"
#endif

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
    uint32_t s = jn_sym_functions[position];
    return (JnTouched){jn_sym_value(s), jn_sym_size(s), target, &jn_entries[position], jn_sym_name(s)};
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

/* Windows may load the program somewhere else than the file says. Offsets of thread-local variables are far below. */
static uint64_t jn_patch_moved(const char* p, uint64_t address) {
#ifdef _WIN32
    uint64_t base = jn_patch_u64(p, JN_PATCH_IMAGE_BASE);
    const IMAGE_NT_HEADERS* nt = (const IMAGE_NT_HEADERS*)((const char*)&__ImageBase + __ImageBase.e_lfanew);
    if (address >= base && address - base < nt->OptionalHeader.SizeOfImage) return address - base + (uint64_t)(uintptr_t)&__ImageBase;
#else
    (void)p;
#endif
    return address;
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
    JnObject parsed = {0};
    const JnObjectSymbol* symbol = NULL;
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
        if (!jn_object_read(&parsed, object, jn_patch_u64(p, JN_PATCH_OBJECT_SIZE))) {
            snprintf(answer, answer_size, "the patch has no object file for this processor");
            goto done;
        }
        symbols = parsed.symbol_count;
        symbol = parsed.symbols;
        load.origins = calloc(symbols + 1, sizeof(uint32_t));
        if (load.origins == NULL) {
            snprintf(answer, answer_size, "out of memory");
            goto done;
        }
        for (size_t i = 0; i < symbols; i++) if (parsed.symbols[i].absolute) parsed.symbols[i].value = jn_patch_moved(p, parsed.symbols[i].value);
        for (uint32_t i = 0; i < count; i++) {
            uint64_t entry = jn_patch_moved(p, replaced[i].entry);
            now[i] = jn_sym_at(entry);
            if (now[i] < 0 || jn_sym_address(now[i]) != entry || !jn_code_replaceable(entry)
                || replaced[i].symbol >= symbols) {
                snprintf(answer, answer_size, "%s cannot be replaced", now[i] < 0 ? "a function" : jn_sym_function_name(now[i]));
                goto done;
            }
            load.origins[replaced[i].symbol] = (uint32_t)entry;
        }
        if (!jn_code_place(&parsed, &load)) {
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
        const char* name = symbol[added[i].symbol].name;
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
        if (symbol[i].local || load.own[i] == 0 || load.own[i] != load.known[i]) continue;
        jn_patch_add(symbol[i].name, load.own[i], symbol[i].function);
    }
    const uint32_t* literals = (const uint32_t*)(p + jn_patch_u64(p, JN_PATCH_LITERALS));
    for (uint32_t i = 0; i < jn_patch_u32(p, JN_PATCH_LITERAL_COUNT); i++) {
        if (literals[i] < symbols && load.own[literals[i]] != 0) __jnative_string_intern((void*)(uintptr_t)load.known[literals[i]]);
    }
    for (uint32_t i = 0; i < added_count; i++) {
        if (added[i].symbol >= symbols || added[i].mirror >= symbols) continue;
        jn_reload_row(load.own[added[i].symbol], symbol[added[i].symbol].name,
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
        jn_jit_overlay(symbol[from].name, p + units[unit - 1].offset, units[unit - 1].size, unit_base + unit - 1);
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
            uint64_t stub = (uint64_t)(uintptr_t)(switches + k * JN_SWITCH_SIZE), built = jn_code_behind(t->address);
            jn_switch_build(switches + k * JN_SWITCH_SIZE, stub, generation, t->target ? t->target : built, jn_code_leads(t->address));
        }
        jn_code_protect(switches, switches_size, PROT_READ | PROT_EXEC);
        for (size_t k = 0; k < touched_count; k++) {
            uint64_t stub = (uint64_t)(uintptr_t)(switches + k * JN_SWITCH_SIZE), built = jn_code_behind(touched[k].address);
            *touched[k].entry = (JnEntry){stub + JN_SWITCH_SITE, touched[k].target ? touched[k].target : built, generation};
        }
        __atomic_store_n(&jn_generation, generation, __ATOMIC_RELEASE);
        for (size_t k = 0; k < touched_count; k++) {
            jn_code_redirect(touched[k].address, (uint64_t)(uintptr_t)(switches + k * JN_SWITCH_SIZE));
        }
    } else {
        for (size_t k = 0; k < touched_count; k++) {
            JnEntry* e = touched[k].entry;
            e->base = touched[k].target ? touched[k].target : e->site ? jn_code_behind(touched[k].address) : 0;
            jn_code_redirect(e->site ? e->site : touched[k].address, e->base);
        }
    }
    jn_reload_body++;
    for (size_t i = 1; i < symbols; i++) {
        if (load.own[i] == 0 || strncmp(symbol[i].name, "jn_osr$", 7) != 0) continue;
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
    jn_object_free(&parsed);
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

#define JN_PATCH_LIMIT (1ull << 30)

static void jn_reload_client(void) {
    char answer[1024];
    uint64_t size = 0;
    char* patch = NULL;
    if (!jn_channel_read(&size, sizeof(size))) return;
#if __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
    size = __builtin_bswap64(size);    /* the sender does not know the processor */
#endif
    if (size >= JN_PATCH_HEADER_SIZE && size <= JN_PATCH_LIMIT) patch = malloc((size_t)size);
    if (patch == NULL || !jn_channel_read(patch, (size_t)size)) {
        free(patch);
        snprintf(answer, sizeof(answer), "ERROR the patch is incomplete\n");
    } else {
        jn_patch_receive(patch, (size_t)size, answer, sizeof(answer));
    }
    jn_channel_write(answer);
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

/* The same without a socket, for programs behind a container or another system: a file that appears or changes. */
static void jn_reload_watch(void) {
    JnFileTime last = {0}, now;
    for (;;) {
        jn_jit_sleep(250000000);
        jn_reload_waiting();
        size_t size;
        now = last;
        char* patch = jn_private_file(jn_reload_config.path, JN_PATCH_LIMIT, &size, &now);
        if (patch == NULL && size == 1) {
            last = now;
            fprintf(stderr, "[jnative] hot reload: %s must be writable only by the user of the program\n", jn_reload_config.path);
        } else if (patch != NULL && size >= JN_PATCH_HEADER_SIZE && jn_patch_u64(patch, JN_PATCH_SIZE) == size) {
            char answer[1024];
            last = now;
            jn_patch_receive(patch, size, answer, sizeof(answer));
            fprintf(stderr, "[jnative] hot reload: %s", answer);
        } else {
            free(patch);   /* still being written */
        }
    }
}

static void* jn_reload_main(void* unused) {
    (void)unused;
    jn_thread_name("jn-reload");
    pthread_mutex_lock(&jn_code_lock);
    int ready = jn_code_start(1);
    pthread_mutex_unlock(&jn_code_lock);
    if (!ready) return NULL;
    if (jn_reload_config.file) jn_reload_watch();
    if (!jn_channel_open(jn_reload_config.path, sizeof(jn_reload_config.path))) return NULL;
    jn_reload_log("listening on %s", jn_reload_config.path);
    for (;;) {
        if (jn_channel_wait(jn_generation ? 1000 : -1)) {
            jn_reload_client();
            jn_channel_end();
        }
        jn_reload_waiting();
    }
    return NULL;
}

static void jn_reload_start(void) {
    static const char* const modes[] = {"off", "on", NULL};
    if (jn_env_choice("JN_RELOAD", modes) == 0) return;
    jn_arena_open();
    jn_reload_config.log = (int)jn_env_count("JN_RELOAD_LOG", 0);
    jn_reload_config.verify = jn_env_count("JN_RELOAD_VERIFY", 0) != 0;
    const char* path = getenv("JN_RELOAD_SOCKET");
    if (path == NULL) path = "";
    jn_reload_config.file = strncmp(path, "file:", 5) == 0;
    if (strncmp(path, "file:", 5) == 0 || strncmp(path, "unix:", 5) == 0) path += 5;
    if (snprintf(jn_reload_config.path, sizeof(jn_reload_config.path), "%s", path) >= (int)sizeof(jn_reload_config.path)) {
        fprintf(stderr, "[jnative] JN_RELOAD_SOCKET is too long\n");
        return;
    }
    if (!jn_service_thread(jn_reload_main)) fprintf(stderr, "[jnative] hot reload: cannot start its thread\n");
}
