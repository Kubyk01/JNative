/* Loops that move to other code while they run. The build gives every loop of the application a "loop
 * entry", a function that goes on from the head of the loop, and a record that the loop reads in each
 * round (LoopEntries.java). A frame whose loop moved on is a "husk": it waits for the result. */

typedef struct {
    int32_t  ask;       /* the loop has to ask __jnative_osr where to go on */
    uint32_t target;    /* the loop entry to call, or 0 */
    uint64_t state;     /* equal when that code can go on with the variables of this loop */
    void*    method;
    void*    entry;
} JnLoopRecord;

#ifdef _WIN32
/* The linker sorts by what follows the "$"; the build uses "jn_loops$m". */
__attribute__((section("jn_loops$a"))) JnLoopRecord jn_loops_before[1] = {{0}};
#define __start_jn_loops (jn_loops_before + 1)
__attribute__((section("jn_loops$z"))) JnLoopRecord __stop_jn_loops[1] = {{0}};
#else
extern JnLoopRecord __start_jn_loops[] __attribute__((weak, visibility("hidden")));
extern JnLoopRecord __stop_jn_loops[] __attribute__((weak, visibility("hidden")));
#endif

typedef struct {
    JnLoopRecord* record;
    uint64_t      method, entry;
    int32_t       position;    /* of the loop entry in jn_sym_functions, or -1 */
    int32_t       patch;       /* version of the JIT, or -1 */
    uint32_t      body;        /* the reload that brought the code; 0: the image */
    uint8_t       current;     /* calls of the method get to this code */
    uint8_t       reported;
} JnLoop;

static JnLoop* jn_loops;       /* under jn_code_lock */
static size_t  jn_loop_count, jn_loop_cap;

/* Sets the target of every record. Follows every change of what a function entry leads to. */
static void jn_loops_update(void);

static int jn_loop_add(JnLoopRecord* record, int32_t patch, uint32_t body) {
    if (jn_loop_count == jn_loop_cap) {
        size_t cap = jn_loop_cap ? jn_loop_cap * 2 : 256;
        JnLoop* grown = realloc(jn_loops, cap * sizeof(*grown));
        if (grown == NULL) return 0;
        jn_loops = grown;
        jn_loop_cap = cap;
    }
    uint64_t entry = (uint64_t)(uintptr_t)record->entry;
    int32_t at = jn_in_arena(entry) ? -1 : jn_sym_at(entry);
    if (at >= 0 && jn_sym_address(at) != entry) at = -1;
    jn_loops[jn_loop_count++] = (JnLoop){record, (uint64_t)(uintptr_t)record->method, entry, at, patch, body, patch < 0, 0};
    return 1;
}

static void jn_loops_start(void) {
    for (JnLoopRecord* r = __start_jn_loops; r < __stop_jn_loops; r++) {
        if (r->entry != NULL && !jn_loop_add(r, -1, 0)) return;
    }
}

/* The record that a version of the JIT uses in place of "method$number", or 0. */
static uint64_t jn_loop_copy(const char* loop, int32_t patch) {
    char name[4096];
    const char* number = strrchr(loop, '$');
    if (number == NULL || snprintf(name, sizeof(name), "%.*s$osr%s", (int)(number - loop), loop, number) >= (int)sizeof(name)) return 0;
    uint64_t entry = jn_function_address(name);
    const JnLoopRecord* now = NULL;
    for (size_t i = 0; i < jn_loop_count; i++) {
        if (jn_loops[i].entry != entry) continue;
        if (jn_loops[i].patch == patch) return (uint64_t)(uintptr_t)jn_loops[i].record;
        if (jn_loops[i].patch < 0 && jn_loops[i].current) now = jn_loops[i].record;
    }
    JnLoopRecord* copy = now != NULL ? jn_arena_data(sizeof(*copy), 16) : NULL;
    if (copy == NULL) return 0;
    *copy = (JnLoopRecord){0, 0, now->state, now->method, now->entry};
    return jn_loop_add(copy, patch, 0) ? (uint64_t)(uintptr_t)copy : 0;
}

/* From now on calls of the method get to the code that this reload brought. */
static void jn_loops_replace(uint64_t method, uint32_t body) {
    for (size_t i = 0; i < jn_loop_count; i++) {
        JnLoop* l = &jn_loops[i];
        if (l->method == method && l->patch < 0) l->current = l->body == body;
    }
}

/* ---------------------------------------------------------------- stack traces */

typedef struct {
    uint32_t entry, method;
} JnLoopOwner;

static JnLoopOwner*   jn_loop_owners;    /* loop entries of the image, by address */
static size_t         jn_loop_owner_count;
static pthread_once_t jn_loop_owners_once = PTHREAD_ONCE_INIT;

static int jn_compare_owners(const void* a, const void* b) {
    uint32_t x = ((const JnLoopOwner*)a)->entry, y = ((const JnLoopOwner*)b)->entry;
    return x < y ? -1 : x > y;
}

static void jn_loop_owners_build(void) {
    size_t n = (size_t)(__stop_jn_loops - __start_jn_loops);
    if (n == 0 || (jn_loop_owners = malloc(n * sizeof(*jn_loop_owners))) == NULL) return;
    for (size_t i = 0; i < n; i++) {
        jn_loop_owners[i] = (JnLoopOwner){(uint32_t)(uintptr_t)__start_jn_loops[i].entry, (uint32_t)(uintptr_t)__start_jn_loops[i].method};
    }
    qsort(jn_loop_owners, n, sizeof(*jn_loop_owners), jn_compare_owners);
    jn_loop_owner_count = n;
}

/* The method that a loop entry of the image belongs to, or 0. */
static uintptr_t jn_loop_method(uintptr_t entry) {
    if (entry > UINT32_MAX) return 0;
    pthread_once(&jn_loop_owners_once, jn_loop_owners_build);
    JnLoopOwner key = {(uint32_t)entry, 0};
    const JnLoopOwner* o = jn_loop_owner_count == 0 ? NULL
        : bsearch(&key, jn_loop_owners, jn_loop_owner_count, sizeof(key), jn_compare_owners);
    return o != NULL ? o->method : 0;
}

/* Return addresses into husks: a trace shows only the frame that runs the loop. */
#define JN_HUSK_PCS 16384
static uint32_t jn_husk_pcs[JN_HUSK_PCS];

static int jn_is_husk(uintptr_t pc) {
    if (pc > UINT32_MAX) return 0;
    for (uint32_t slot = (uint32_t)pc * 0x9E3779B1u >> 18, n = 0; n < 64; slot = (slot + 1) % JN_HUSK_PCS, n++) {
        uint32_t have = __atomic_load_n(&jn_husk_pcs[slot], __ATOMIC_ACQUIRE);
        if (have == pc) return 1;
        if (have == 0) return 0;
    }
    return 0;
}

static void jn_husk_note(uintptr_t pc) {
    if (pc > UINT32_MAX) return;
    for (uint32_t slot = (uint32_t)pc * 0x9E3779B1u >> 18, n = 0; n < 64; slot = (slot + 1) % JN_HUSK_PCS, n++) {
        uint32_t have = 0;
        if (__atomic_compare_exchange_n(&jn_husk_pcs[slot], &have, (uint32_t)pc, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE) || have == pc) return;
    }
}

/* ---------------------------------------------------------------- called by generated code */

#ifndef JN_FRAME_ABOVE
#define JN_FRAME_ABOVE(frame) ((const uintptr_t*)*jn_frame_up(frame))
#endif

/* First thing in a loop entry, with the address it returns to. */
__attribute__((noinline)) void __jnative_osr_entered(void* back) {
    const uintptr_t* entry = JN_FRAME_OF_CALLER();
    JnReloadThread* t = &jn_reload_thread;
    if (entry == NULL || *jn_frame_back(entry) != (uintptr_t)back) return;
    const uintptr_t* husk = JN_FRAME_ABOVE(entry);
    if (husk <= entry) return;
    jn_husk_note((uintptr_t)back);
    if (t->husk_count == t->husk_cap) {
        uint32_t cap = t->husk_cap ? t->husk_cap * 2 : 8;
        JnHusk* grown = realloc(t->husks, cap * sizeof(*grown));
        if (grown == NULL) return;    /* the frame counts as old code that still runs */
        t->husks = grown;
        t->husk_cap = cap;
    }
    t->husks[t->husk_count++] = (JnHusk){jn_frame_back(entry), jn_frame_back(husk)};
    t->blocked_at = NULL;
}

/* The loop entry has returned to the husk. */
__attribute__((noinline)) void __jnative_osr_left(void) {
    const uintptr_t* husk = JN_FRAME_OF_CALLER();
    if (husk != NULL) jn_husks_cut(jn_frame_back(husk));
}
