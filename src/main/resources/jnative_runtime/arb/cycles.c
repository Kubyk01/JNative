#define JN_CC_OLD_MIN    524288
#define JN_CC_FULL_EVERY 512
#define JN_CC_FULL_FRESH ((size_t)1 << 21)

enum { JN_CC_DEAD, JN_CC_BUSY, JN_CC_LIVE, JN_CC_EMPTY };

typedef struct {
    void**  items;
    size_t  n;
    size_t  cap;
} JnCcList;

typedef struct {
    void*     obj;
    JnRcInfo* info;
    uint32_t* word;
    uint32_t  seen;
    uint32_t  inner;
    uint32_t  first;
    uint32_t  edges;
    uint8_t   root;
    uint8_t   mark;
} JnCcNode;

typedef struct {
    jn_ref_t ref;
    uint32_t k;
} JnCcSlot;

struct JnCcGraph {
    JnCcNode* nodes;
    size_t    n;
    size_t    cap;
    JnCcSlot* index;
    size_t    mask;
    uint32_t* edges;
    size_t    edges_n;
    size_t    edges_cap;
    int       full;
};

static jn_mutex_t        jn_cc_lock = JN_MUTEX_INITIALIZER;
static JnCcList          jn_cc_young;
static JnCcList          jn_cc_next;
static JnCcList          jn_cc_old;
static __thread JnCcList jn_cc_local[2];
static size_t            jn_cc_old_limit = JN_CC_OLD_MIN;
static unsigned          jn_cc_round_no;

static void jn_cc_list_push(JnCcList* l, void* p) {
    if (l->n == l->cap) {
        size_t cap = l->cap == 0 ? 1024 : l->cap * 2;
        void** grown = (void**)realloc(l->items, cap * sizeof(void*));
        if (grown == NULL) {
            fprintf(stderr, "jnative: out of memory growing the cycle candidate list\n");
            abort();
        }
        l->items = grown;
        l->cap = cap;
    }
    l->items[l->n++] = p;
}

static void jn_cc_push(void* p, int later) {
    jn_cc_list_push(&jn_cc_local[later], p);
}

static void jn_cc_list_append(JnCcList* to, JnCcList* from) {
    if (to->n == 0) {
        JnCcList empty = *to;
        *to = *from;
        *from = empty;
    } else {
        for (size_t i = 0; i < from->n; i++) jn_cc_list_push(to, from->items[i]);
    }
    free(from->items);
    memset(from, 0, sizeof(*from));
}

static void jn_cc_flush(void) {
    size_t n = jn_cc_local[0].n + jn_cc_local[1].n;
    if (n == 0) return;
    jn_mutex_lock(&jn_cc_lock);
    jn_cc_list_append(&jn_cc_young, &jn_cc_local[0]);
    jn_cc_list_append(&jn_cc_next, &jn_cc_local[1]);
    __atomic_add_fetch(&jn_cc_pending, n, __ATOMIC_RELEASE);
    jn_mutex_unlock(&jn_cc_lock);
}

static void jn_cc_note(void* p, JnRcRef* r) {
    if (!jn_rc_ref_cyclic(r)) return;
    uint32_t w = __atomic_load_n(r->word, __ATOMIC_SEQ_CST);
    for (;;) {
        if (!(w & JN_RC_COUNT) || (w & (JN_RC_ZCT | JN_RC_STACK | JN_RC_IMMORTAL | JN_RC_RETIRED))) return;
        if (__atomic_compare_exchange_n(r->word, &w, w | JN_RC_ZCT, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)) {
            jn_zct_append(p);
            return;
        }
    }
}

static inline size_t jn_cc_slot_of(JnCcGraph* g, jn_ref_t ref) {
    return (size_t)(((uint64_t)ref * 0x9e3779b97f4a7c15ULL) >> 32) & g->mask;
}

static inline uint32_t jn_cc_lookup(JnCcGraph* g, void* p) {
    if (g->index == NULL) return 0;
    jn_ref_t ref = jn_encode(p);
    for (size_t i = jn_cc_slot_of(g, ref);; i = (i + 1) & g->mask) {
        uint32_t k = g->index[i].k;
        if (k == 0 || g->index[i].ref == ref) return k;
    }
}

static void jn_cc_index_put(JnCcGraph* g, uint32_t k) {
    jn_ref_t ref = jn_encode(g->nodes[k - 1].obj);
    size_t i = jn_cc_slot_of(g, ref);
    while (g->index[i].k != 0) i = (i + 1) & g->mask;
    g->index[i] = (JnCcSlot){ref, k};
}

// A small round uses a small part of a table that a large one has grown.
static void jn_cc_index_use(JnCcGraph* g, size_t slots) {
    size_t size = 8192;
    while (size < slots && size < g->cap * 2) size *= 2;
    g->mask = size - 1;
    memset(g->index, 0, size * sizeof(JnCcSlot));
    for (size_t i = 0; i < g->n; i++) jn_cc_index_put(g, (uint32_t)i + 1);
}

static uint32_t jn_cc_add(JnCcGraph* g, void* p, JnRcRef* r) {
    if (g->n < g->cap && g->n * 2 > g->mask) jn_cc_index_use(g, (g->mask + 1) * 4);
    if (g->n == g->cap) {
        size_t cap = g->cap == 0 ? 4096 : g->cap * 2;
        if (cap > UINT32_MAX / 2) return 0;
        JnCcNode* nodes = (JnCcNode*)realloc(g->nodes, cap * sizeof(JnCcNode));
        if (nodes == NULL) return 0;
        g->nodes = nodes;
        JnCcSlot* index = (JnCcSlot*)calloc(cap * 2, sizeof(JnCcSlot));
        if (index == NULL) return 0;
        free(g->index);
        g->index = index;
        g->mask = cap * 2 - 1;
        g->cap = cap;
        for (size_t i = 0; i < g->n; i++) jn_cc_index_put(g, (uint32_t)i + 1);
    }
    JnCcNode* node = &g->nodes[g->n++];
    memset(node, 0, sizeof(*node));
    node->obj = p;
    node->info = r->info;
    node->word = r->word;
    jn_cc_index_put(g, (uint32_t)g->n);
    return (uint32_t)g->n;
}

static int jn_cc_in_cells(void* p) {
    if (!jn_obj_in_heap(p)) return 0;
    uint8_t cls = __atomic_load_n(&jn_chunk_cls[((uintptr_t)p - jn_obj_lo) / JN_HEAP_CHUNK], __ATOMIC_ACQUIRE);
    return cls != 0 && cls != JN_CHUNK_ARENA;
}

static int jn_cc_visit(JnCcGraph* g, void* v) {
    uint32_t k = jn_cc_lookup(g, v);
    if (k == 0) {
        JnRcRef r;
        if (!jn_cc_in_cells(v) || !jn_rc_get(v, &r) || !jn_rc_ref_cyclic(&r)) return 1;
        uint32_t w = __atomic_load_n(r.word, __ATOMIC_ACQUIRE);
        if (w & (JN_RC_STACK | JN_RC_IMMORTAL | JN_RC_RETIRED)) return 1;
        if (!g->full && (w & JN_RC_OLD)) return 1;
        k = jn_cc_add(g, v, &r);
        if (k == 0) return 0;
    }
    if (g->edges_n == g->edges_cap) {
        size_t cap = g->edges_cap == 0 ? 8192 : g->edges_cap * 2;
        if (cap > UINT32_MAX) return 0;
        uint32_t* grown = (uint32_t*)realloc(g->edges, cap * sizeof(uint32_t));
        if (grown == NULL) return 0;
        g->edges = grown;
        g->edges_cap = cap;
    }
    g->edges[g->edges_n++] = k - 1;
    g->nodes[k - 1].inner++;
    return 1;
}

static int jn_cc_slot_counted(void* obj, JnRcInfo* info, int32_t off) {
    if ((info->flags & JN_RC_REFERENCE) && (char*)obj + off == (char*)__jnative_referent_slot(obj)) return 0;
    if (jn_rc_offset_weak(info, off)) return 0;
    const int32_t* acyclic = info->acyclic;
    if (acyclic != NULL) {
        for (int32_t i = 1; i <= acyclic[0]; i++) if (acyclic[i] == off) return 0;
    }
    return 1;
}

static int jn_cc_scan_node(JnCcGraph* g, size_t at) {
    void* obj = g->nodes[at].obj;
    JnRcInfo* info = g->nodes[at].info;
    g->nodes[at].first = (uint32_t)g->edges_n;
    if (info->flags & JN_RC_IS_ARRAY) {
        if (info->flags & JN_RC_REF_ARRAY) {
            int32_t len = *(int32_t*)((char*)obj + JAVA_ARR_LENGTH_OFFSET);
            jn_ref_t* slots = jn_arr_slots(obj);
            for (int32_t i = 0; i < len; i++) {
                void* v = jn_ref_get_acq(&slots[i]);
                if (v != NULL && v != obj && !jn_cc_visit(g, v)) return 0;
            }
        }
    } else if (info->fields != NULL) {
        for (int32_t i = 1; i <= info->fields[0]; i++) {
            int32_t off = info->fields[i];
            void* v = jn_ref_get_acq((char*)obj + off);
            if (v == NULL || v == obj || !jn_cc_slot_counted(obj, info, off)) continue;
            if (!jn_cc_visit(g, v)) return 0;
        }
    }
    g->nodes[at].edges = (uint32_t)g->edges_n - g->nodes[at].first;
    return 1;
}

static size_t jn_cc_mark(JnCcGraph* g, uint32_t* work, size_t top, uint32_t at, uint8_t mark) {
    if (g->nodes[at].mark != JN_CC_DEAD) return top;
    g->nodes[at].mark = mark;
    work[top++] = at;
    return top;
}

static void jn_cc_spread(JnCcGraph* g, uint32_t* work, uint8_t mark) {
    size_t top = 0;
    for (size_t i = 0; i < g->n; i++) {
        JnCcNode* n = &g->nodes[i];
        uint32_t count = n->seen & JN_RC_COUNT;
        int hit;
        if (mark == JN_CC_LIVE) {
            hit = (n->seen & (JN_RC_IMMORTAL | JN_RC_STACK)) != 0
                || (count > n->inner && !(n->seen & (JN_RC_INCD | JN_RC_TOUCHED)));
        } else {
            hit = count != n->inner
                || (n->seen & (JN_RC_INCD | JN_RC_TOUCHED | JN_RC_SEEN | JN_RC_RETIRED)) != 0
                || ((n->seen & JN_RC_ZCT) && !n->root) || jn_recon_held(n->obj);
        }
        if (hit) top = jn_cc_mark(g, work, top, (uint32_t)i, mark);
        while (top > 0) {
            JnCcNode* from = &g->nodes[work[--top]];
            for (uint32_t e = 0; e < from->edges; e++)
                top = jn_cc_mark(g, work, top, g->edges[from->first + e], mark);
        }
    }
}

static int jn_weak_known(void* obj) {
    size_t b = jn_weak_bucket(obj);
    if (__atomic_load_n(&jn_weak[b], __ATOMIC_ACQUIRE) == NULL) return 0;
    jn_mutex_t* lock = jn_weak_lock_of(obj);
    jn_mutex_lock(lock);
    JnWeakNode* node = jn_weak[b];
    while (node != NULL && node->referent != obj) node = node->next;
    int found = node != NULL;
    jn_mutex_unlock(lock);
    return found;
}

static size_t jn_cc_claim(JnCcGraph* g, uint32_t* weak) {
    uint8_t need[JN_WEAK_STRIPES] = {0};
    size_t dead = 0, count = 0;
    int stable = 1;
    for (size_t i = 0; i < g->n && stable; i++) {
        JnCcNode* n = &g->nodes[i];
        if (n->mark != JN_CC_DEAD) continue;
        dead++;
        if ((__atomic_load_n(&n->info->flags, __ATOMIC_ACQUIRE) & JN_RC_HAS_WEAK) && jn_weak_known(n->obj)) {
            weak[count++] = (uint32_t)i;
            need[jn_weak_bucket(n->obj) & (JN_WEAK_STRIPES - 1)] = 1;
        }
        // A weak promotion that raced removal has already set SEEN under the stripe lock.
        if (__atomic_load_n(n->word, __ATOMIC_SEQ_CST) != n->seen) stable = 0;
    }
    if (dead == 0) return 0;
    if (stable && count != 0) {
        // Recheck every possible weak entry into the graph before clearing any slot.
        for (int s = 0; s < JN_WEAK_STRIPES; s++) if (need[s]) jn_mutex_lock(&jn_weak_locks[s]);
        for (size_t i = 0; i < count && stable; i++) {
            JnCcNode* n = &g->nodes[weak[i]];
            if (__atomic_load_n(n->word, __ATOMIC_SEQ_CST) != n->seen) stable = 0;
        }
        for (size_t i = 0; i < count && stable; i++) {
            JnCcNode* n = &g->nodes[weak[i]];
            jn_weak_clear_locked(n->obj);
            __atomic_store_n(n->word, (n->seen & JN_RC_CYCLIC) | JN_RC_RETIRED, __ATOMIC_SEQ_CST);
        }
        for (int s = JN_WEAK_STRIPES - 1; s >= 0; s--) if (need[s]) jn_mutex_unlock(&jn_weak_locks[s]);
    }
    for (size_t i = 0; i < g->n; i++) {
        JnCcNode* n = &g->nodes[i];
        if (n->mark != JN_CC_DEAD) continue;
        if (!stable) {
            n->mark = JN_CC_BUSY;
            continue;
        }
        __atomic_store_n(n->word, (n->seen & JN_RC_CYCLIC) | JN_RC_RETIRED, __ATOMIC_RELEASE);
    }
    return stable ? dead : 0;
}

static void jn_cc_settle(JnCcNode* n, int full) {
    const uint32_t flags = JN_RC_INCD | JN_RC_TOUCHED | JN_RC_SEEN;
    if (n->root && full && n->mark == JN_CC_LIVE && !(n->seen & JN_RC_TOUCHED)) {
        uint32_t w = n->seen;
        if (__atomic_compare_exchange_n(n->word, &w, (w | JN_RC_OLD) & ~(flags | JN_RC_ZCT), 0,
                                        __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)) return;
    }
    uint32_t w = __atomic_load_n(n->word, __ATOMIC_SEQ_CST);
    if (n->mark == JN_CC_LIVE && !(w & JN_RC_OLD)) w = __atomic_or_fetch(n->word, JN_RC_OLD, __ATOMIC_SEQ_CST);
    if (w & flags) __atomic_and_fetch(n->word, ~flags, __ATOMIC_SEQ_CST);
    if (n->root) jn_cc_list_push(w & JN_RC_OLD ? &jn_cc_old : &jn_cc_young, n->obj);
}

static inline void jn_cc_unlink(void* obj, jn_ref_t* slot) {
    void* v = jn_ref_get(slot);
    if (v != NULL && v != obj && (__atomic_load_n(jn_obj_rc_word(v), __ATOMIC_RELAXED) & JN_RC_RETIRED)) jn_ref_put(slot, NULL);
}

// First every dead object lets go of its references, then the memory is freed: until then
// the header of a dead target still says that it is dead.
static void jn_cc_empty_node(JnCcNode* n) {
    if (jn_rc_simple(n->obj, n->info)) {
        n->mark = JN_CC_EMPTY;
        jn_rc_drop_refs(n->obj, n->info);
    } else if (n->info->flags & JN_RC_REF_ARRAY) {
        int32_t len = *(int32_t*)((char*)n->obj + JAVA_ARR_LENGTH_OFFSET);
        jn_ref_t* slots = jn_arr_slots(n->obj);
        for (int32_t k = 0; k < len; k++) jn_cc_unlink(n->obj, &slots[k]);
    } else if (!(n->info->flags & JN_RC_IS_ARRAY) && n->info->fields != NULL) {
        for (int32_t k = 1; k <= n->info->fields[0]; k++) {
            int32_t off = n->info->fields[k];
            if (jn_cc_slot_counted(n->obj, n->info, off)) jn_cc_unlink(n->obj, (jn_ref_t*)((char*)n->obj + off));
        }
    }
}

static int        jn_cc_shared_empty;
static size_t     jn_cc_shared_next;

static int jn_cc_share_open(void) {
    return jn_cc_shared != NULL && __atomic_load_n(&jn_cc_shared_next, __ATOMIC_RELAXED) < jn_cc_shared->n;
}

static void jn_cc_free_share(JnCcGraph* g) {
    int empty = jn_cc_shared_empty;
    // The root snapshot of this round is still valid, so what only dead objects referred to
    // is freed at once instead of waiting for the next round.
    jn_recon_active = 1;
    for (;;) {
        size_t i = __atomic_fetch_add(&jn_cc_shared_next, JN_RECON_CHUNK, __ATOMIC_RELAXED);
        if (i >= g->n) break;
        size_t end = g->n - i > JN_RECON_CHUNK ? i + JN_RECON_CHUNK : g->n;
        for (; i < end; i++) {
            if (i + 8 < end) JN_PREFETCHW(g->nodes[i + 8].obj);
            JnCcNode* n = &g->nodes[i];
            if (empty) {
                if (n->mark == JN_CC_DEAD) jn_cc_empty_node(n);
            } else if (n->mark == JN_CC_EMPTY) {
                jn_rc_free_simple(n->obj, n->info);
            } else if (n->mark == JN_CC_DEAD) {
                jn_rc_release_known(n->obj, n->info);
            }
        }
    }
    jn_recon_active = 0;
}

static void jn_cc_share_pass(JnCcGraph* g, size_t dead, int empty) {
    jn_mutex_lock(&jn_hold_list_lock);
    jn_cc_shared_empty = empty;
    __atomic_store_n(&jn_cc_shared_next, 0, __ATOMIC_RELAXED);
    jn_cc_shared = g;
#if defined(__linux__) || defined(_WIN32)
    if (jn_reaper_helper_n != 0 && dead >= 8 * JN_RECON_CHUNK) {
        jn_reaper_round++;
        pthread_cond_broadcast(&jn_reaper_assist);
    }
#endif
    jn_mutex_unlock(&jn_hold_list_lock);
    jn_cc_free_share(g);
    jn_mutex_lock(&jn_hold_list_lock);
    jn_cc_shared = NULL;
    while (jn_cc_share_workers != 0) {
        jn_mutex_unlock(&jn_hold_list_lock);
        jn_yield();
        jn_mutex_lock(&jn_hold_list_lock);
    }
    jn_mutex_unlock(&jn_hold_list_lock);
}

static void jn_cc_free_dead(JnCcGraph* g, size_t dead) {
    jn_cc_share_pass(g, dead, 1);
    jn_cc_share_pass(g, dead, 0);
}

static void jn_cc_admit(void* p, JnCcList* roots, int full) {
    const uint32_t flags = JN_RC_INCD | JN_RC_TOUCHED | JN_RC_SEEN;
    uint32_t* word = jn_obj_rc_word(p);
    uint32_t w = __atomic_load_n(word, __ATOMIC_SEQ_CST);
    if (w & (JN_RC_STACK | JN_RC_IMMORTAL | JN_RC_RETIRED)) {
        __atomic_and_fetch(word, ~JN_RC_ZCT, __ATOMIC_SEQ_CST);
    } else if (!full && (w & JN_RC_OLD) && (w & JN_RC_COUNT)) {
        jn_cc_list_push(&jn_cc_old, p);
    } else if (w & flags) {
        __atomic_and_fetch(word, ~flags, __ATOMIC_SEQ_CST);
        jn_cc_list_push(w & JN_RC_OLD ? &jn_cc_old : &jn_cc_young, p);
    } else if (!(w & JN_RC_COUNT) && !jn_recon_held(p)
               && __atomic_compare_exchange_n(word, &w, (w & JN_RC_CYCLIC) | JN_RC_RETIRED, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)) {
        jn_rc_release_known(p, NULL);
    } else {
        jn_cc_list_push(roots, p);
    }
}

static void jn_cc_prefetch(JnCcGraph* g, size_t i) {
    if (i + 12 < g->n) __builtin_prefetch(g->nodes[i + 12].obj);
    if (i + 6 >= g->n) return;
    JnCcNode* n = &g->nodes[i + 6];
    if ((n->info->flags & JN_RC_IS_ARRAY) || n->info->fields == NULL) return;
    for (int32_t k = 1; k <= n->info->fields[0]; k++) {
        void* v = jn_ref_get_acq((char*)n->obj + n->info->fields[k]);
        if (v == NULL) continue;
        __builtin_prefetch(v);
        __builtin_prefetch(&g->index[jn_cc_slot_of(g, jn_encode(v))]);
    }
}

static int jn_cc_build(JnCcGraph* g, JnCcList* roots) {
    for (size_t i = 0; i < roots->n; i++) {
        if (i + 8 < roots->n) {
            JN_PREFETCHW(roots->items[i + 8]);
            if (g->index != NULL) JN_PREFETCHW(&g->index[jn_cc_slot_of(g, jn_encode(roots->items[i + 8]))]);
        }
        JnRcRef r;
        if (!jn_rc_get(roots->items[i], &r)) continue;
        uint32_t k = jn_cc_add(g, roots->items[i], &r);
        if (k == 0) return 0;
        g->nodes[k - 1].root = 1;
    }
    for (size_t i = 0; i < g->n; i++) {
        jn_cc_prefetch(g, i);
        if (!jn_cc_scan_node(g, i)) return 0;
    }
    for (size_t i = 0; i < g->n; i++) {
        if (i + 8 < g->n) JN_PREFETCHW(g->nodes[i + 8].word);
        g->nodes[i].seen = __atomic_load_n(g->nodes[i].word, __ATOMIC_SEQ_CST);
    }
    return 1;
}

static void jn_cc_round(void) {
    for (;;) {
        jn_mutex_lock(&jn_hold_list_lock);
        int workers = jn_recon_workers;
        jn_mutex_unlock(&jn_hold_list_lock);
        if (workers <= 1) break;
        jn_yield();
    }

    jn_mutex_lock(&jn_cc_lock);
    JnCcList fresh = jn_cc_young;
    jn_cc_young = jn_cc_next;
    memset(&jn_cc_next, 0, sizeof(jn_cc_next));
    jn_mutex_unlock(&jn_cc_lock);

    // A full round follows the amount of work, not the number of rounds: those can be small.
    static size_t since_full;
    since_full += fresh.n + jn_cc_young.n;
    if (++jn_cc_round_no % JN_CC_FULL_EVERY == 0 || since_full >= JN_CC_FULL_FRESH || jn_cc_old.n >= jn_cc_old_limit) {
        since_full = 0;
        if (jn_cc_full < 2) jn_cc_full = 2;
    }
    // Kept between rounds: fresh buffers cost a page fault per page.
    static JnCcGraph g;
    g.n = g.edges_n = 0;
    g.full = jn_cc_full > 0;

    JnCcList rest = {0}, roots = {0}, old = {0};
    // Between full rounds an old candidate matters only once its count is zero.
    // Reading every header costs a cache miss, so wait for enough new work.
    static size_t since;
    since += fresh.n + jn_cc_young.n;
    if (g.full || since >= 4 * jn_cc_old.n) {
        old = jn_cc_old;
        memset(&jn_cc_old, 0, sizeof(jn_cc_old));
        since = 0;
    }
    // Owners are mostly younger than what they own. Newest first frees whole
    // trees here, and the second pass takes those linked the other way round.
    jn_recon_active = 1;
    for (size_t i = fresh.n; i-- > 0;) {
        if (i >= 8) JN_PREFETCHW(fresh.items[i - 8]);
        jn_cc_admit(fresh.items[i], &rest, g.full);
    }
    for (size_t i = old.n; i-- > 0;) {
        if (i >= 8) JN_PREFETCHW(old.items[i - 8]);
        jn_cc_admit(old.items[i], &rest, g.full);
    }
    for (size_t i = rest.n; i-- > 0;) {
        if (i >= 8) JN_PREFETCHW(rest.items[i - 8]);
        jn_cc_admit(rest.items[i], &roots, g.full);
    }
    jn_recon_active = 0;
    free(old.items);
    free(fresh.items);
    free(rest.items);
    if (g.full && (roots.n != 0 || jn_cc_young.n + jn_cc_old.n == 0)) jn_cc_full--;

    uint32_t* work = NULL;
    size_t dead = 0;
    if (roots.n != 0) {
        if (g.index != NULL) jn_cc_index_use(&g, roots.n * 2);
        if (jn_cc_build(&g, &roots)) work = (uint32_t*)malloc(g.n * sizeof(uint32_t));
        if (work != NULL) {
            jn_cc_spread(&g, work, JN_CC_LIVE);
            jn_cc_spread(&g, work, JN_CC_BUSY);
            dead = jn_cc_claim(&g, work);
            for (size_t i = 0; i < g.n; i++)
                if (g.nodes[i].mark != JN_CC_DEAD) jn_cc_settle(&g.nodes[i], g.full);
            if (dead != 0) jn_cc_free_dead(&g, dead);
        } else {
            for (size_t i = 0; i < roots.n; i++) {
                uint32_t w = __atomic_load_n(jn_obj_rc_word(roots.items[i]), __ATOMIC_ACQUIRE);
                jn_cc_list_push(w & JN_RC_OLD ? &jn_cc_old : &jn_cc_young, roots.items[i]);
            }
        }
    }
    if (g.full && jn_cc_full == 0)
        jn_cc_old_limit = jn_cc_old.n + (jn_cc_old.n > JN_CC_OLD_MIN ? jn_cc_old.n : JN_CC_OLD_MIN);
    __atomic_store_n(&jn_cc_pending, jn_cc_young.n + jn_cc_old.n, __ATOMIC_RELEASE);
    if (jn_stats_on) {
        __atomic_add_fetch(&jn_stat_cc_rounds, 1, __ATOMIC_RELAXED);
        __atomic_add_fetch(&jn_stat_cc_full, g.full, __ATOMIC_RELAXED);
        __atomic_add_fetch(&jn_stat_cc_visited, g.n, __ATOMIC_RELAXED);
        __atomic_add_fetch(&jn_stat_cc_freed, dead, __ATOMIC_RELAXED);
    }
    free(work);
    free(roots.items);
}

static uint64_t jn_stat_own_passes, jn_stat_own_freed, jn_stat_own_aged, jn_stat_own_held;
static __thread JnRefStack jn_own_roots;
static __thread JnRefStack jn_own_dying;
static __thread jn_ref_t*  jn_own_held_set;
static __thread size_t     jn_own_held_cap;
static __thread unsigned   jn_own_held_shift;
static __thread JnRefStack jn_own_work;

static void jn_own_root(uintptr_t a) {
    uintptr_t cell = jn_cell_of(a);
    if (cell == 0) return;
    if (jn_chunk_cls[(cell - jn_obj_lo) / JN_HEAP_CHUNK] == JN_CHUNK_LARGE) cell += JN_LARGE_HDR;
    jn_ref_stack_push(&jn_own_roots, (void*)cell);
}

static void jn_own_word(void* ctx, uintptr_t word) {
    (void)ctx;
    if (word == 0) return;
    jn_own_root(word);
    jn_own_root((word & 0xffffffffu) << 4);
    jn_own_root((word >> 32) << 4);
}

static void jn_own_root_slot(void* ctx, void* p) {
    (void)ctx;
    jn_own_root((uintptr_t)p);
}

// The same roots a snapshot would hold, but for this thread alone and only for this pass.
static JN_SCAN_FN size_t jn_own_scan(JnHoldThread* t) {
    uintptr_t regs[16];
    jn_save_regs(regs);
    uintptr_t from = jn_stack_pointer();
    jn_own_roots.n = 0;
    for (uintptr_t a = from; a < t->stack_to; a += sizeof(uintptr_t)) {
        jn_own_word(NULL, *(volatile uintptr_t*)a);
    }
    jn_frame_words(t, jn_own_word, NULL);
    jn_roots_each(t, jn_own_root_slot, NULL);
    unsigned bits = 8;
    while (((size_t)1 << bits) < 4 * jn_own_roots.n) bits++;
    size_t size = (size_t)1 << bits;
    jn_ref_list_fit(&jn_own_held_set, &jn_own_held_cap, size);
    memset(jn_own_held_set, 0, size * sizeof(jn_ref_t));
    jn_own_held_shift = 32 - bits;
    for (size_t i = 0; i < jn_own_roots.n; i++) {
        jn_ref_t r = jn_own_roots.items[i];
        size_t at = (r * 0x9E3779B1u) >> jn_own_held_shift;
        while (jn_own_held_set[at] != 0 && jn_own_held_set[at] != r) at = (at + 1) & (size - 1);
        jn_own_held_set[at] = r;
    }
    return (t->stack_to - from) / sizeof(uintptr_t);
}

static inline int jn_own_held(void* p) {
    jn_ref_t r = jn_encode(p);
    size_t mask = ((size_t)1 << (32 - jn_own_held_shift)) - 1;
    for (size_t at = (r * 0x9E3779B1u) >> jn_own_held_shift;; at = (at + 1) & mask) {
        if (jn_own_held_set[at] == r) return 1;
        if (jn_own_held_set[at] == 0) return 0;
    }
}

// Bits of a private object during and between passes: reachable, reachable straight from
// this thread's roots, and survived a pass.
#define JN_OWN_MARKED JN_RC_SEEN
#define JN_OWN_ROOTED JN_RC_TOUCHED
#define JN_OWN_AGED   JN_RC_INCD

static inline void jn_own_mark(void* ctx, void* v) {
    (void)ctx;
    if (!jn_obj_in_heap(v)) return;
    uint32_t* word = jn_obj_rc_word(v);
    uint32_t w = *word;
    if ((w & (JN_RC_STACK | JN_OWN_MARKED)) != JN_RC_PRIVATE) return;
    if (jn_chunk_cls[((uintptr_t)v - jn_obj_lo) / JN_HEAP_CHUNK] == JN_CHUNK_ARENA) return;
    *word = w | JN_OWN_MARKED;
    jn_ref_stack_push(&jn_own_work, v);
}

// Storage and weak slots of a dead object. No dead cell is reused before all of them are done.
JN_SLOW __attribute__((noinline)) void jn_own_finish(void* p, JnRcInfo* info) {
    if (info->flags & JN_RC_IS_ARRAY) {
        jnative_release_retired(p);
        return;
    }
    jnative_release_storage(p);
    if (info->flags & JN_RC_REFERENCE) __jnative_weak_forget(p);
    for (int32_t i = 1; info->weak != NULL && i <= info->weak[0]; i++)
        __jnative_weak_store_ref((char*)p + info->weak[i], NULL);
}

// Returning the pages of a large object is a system call, so the cleanup thread does it.
JN_SLOW __attribute__((noinline)) void jn_own_free_large(void* p) {
    JnRcInfo* info = jn_rc_info(jn_obj_class(p));
    if (info->flags & JN_RC_HOLDS_REFS)
        memset(jn_arr_slots(p), 0, (size_t)*(int32_t*)((char*)p + JAVA_ARR_LENGTH_OFFSET) * sizeof(jn_ref_t));
    else for (int32_t i = 1; info->fields != NULL && i <= info->fields[0]; i++) jn_ref_put((char*)p + info->fields[i], NULL);
    jn_publish(p);
    jn_zct_append(p);
}

// Private objects have no weak references: registering one publishes the referent.
static size_t jn_own_sweep(size_t n) {
    size_t live = 0, dead = 0;
    int retired = __atomic_load_n(&jnative_death_live, __ATOMIC_ACQUIRE) != 0;
    jn_ref_list_fit(&jn_own_dying.items, &jn_own_dying.cap, n);
    for (size_t i = 0; i < n; i++) {
        jn_ref_t r = jn_own_list[i];
        void* p = jn_decode(r);
        uint32_t w = *jn_obj_rc_word(p);
        if (!jn_is_private(w)) {
            jn_zct_append(p);
            continue;
        }
        if (w & JN_OWN_MARKED) {
            jn_own_list[live++] = r;
            continue;
        }
        JnRcInfo* info = jn_rc_info(jn_obj_class(p));
        int32_t flags = __atomic_load_n(&info->flags, __ATOMIC_RELAXED);
        if (__builtin_expect(retired || !(flags & (JN_RC_IS_ARRAY | JN_RC_NO_STORAGE)) || (flags & JN_RC_REFERENCE)
                || info->weak != NULL, 0)) jn_own_finish(p, info);
        jn_own_dying.items[dead++] = r;
    }
    for (size_t i = 0; i < dead; i++) {
        void* p = jn_decode(jn_own_dying.items[i]);
        unsigned cls = jn_chunk_cls[((uintptr_t)p - jn_obj_lo) / JN_HEAP_CHUNK];
        if (__builtin_expect(cls == JN_CHUNK_LARGE, 0)) {
            jn_own_free_large(p);
            continue;
        }
        if (__builtin_expect(jn_diag || jn_stats_on, 0)) {
            if (jn_classes) jn_class_event(p, JN_DESTROY);
            if (jn_stats_on) jn_stats_destroyed(p);
        }
        if (JN_ASAN || __builtin_expect(jn_diag, 0)) jn_obj_free_slow(p);
        else jn_obj_push_local(p, cls - 1);
    }
    if (jn_stats_on) __atomic_add_fetch(&jn_stat_own_freed, dead, __ATOMIC_RELAXED);
    return live;
}

// What outlives two passes without being in use right now is counted from then on, or
// every pass would trace it again.
static size_t jn_own_promote(size_t live) {
    size_t kept = 0, aged = 0;
    for (size_t i = 0; i < live; i++) {
        jn_ref_t r = jn_own_list[i];
        void* p = jn_decode(r);
        uint32_t* word = jn_obj_rc_word(p);
        uint32_t w = *word;
        if (jn_is_private(w) && (w & (JN_OWN_AGED | JN_OWN_ROOTED)) != JN_OWN_AGED) {
            *word = (w & ~(JN_OWN_MARKED | JN_OWN_ROOTED)) | JN_OWN_AGED;
            jn_own_list[kept++] = r;
            continue;
        }
        jn_publish(p);
        jn_zct_append(p);
        aged++;
    }
    if (jn_stats_on) __atomic_add_fetch(&jn_stat_own_aged, aged, __ATOMIC_RELAXED);
    return kept;
}

// Frees the private objects this thread cannot reach any more. Runs only where the thread
// could also acknowledge a snapshot: every reference it still needs is in a register, on
// its stack or in a hold.
JN_SLOW __attribute__((noinline)) void jn_own_collect(JnHoldThread* t) {
    size_t n = (size_t)(jn_own_top - jn_own_list);
    if (n == 0 || jn_own_busy) return;
    if (jn_obj_lo == 0) {
        jn_own_share();
        return;
    }
    jn_own_busy = 1;
    size_t words = jn_own_scan(t);
    for (size_t i = 0; i < n; i++) {
        if (i + 12 < n) __builtin_prefetch(jn_decode(jn_own_list[i + 12]), 1);
        void* p = jn_decode(jn_own_list[i]);
        if (!jn_own_held(p) || !jn_is_private(*jn_obj_rc_word(p))) continue;
        jn_own_mark(NULL, p);
        *jn_obj_rc_word(p) |= JN_OWN_ROOTED;
        while (jn_own_work.n != 0) jn_each_ref(jn_decode(jn_own_work.items[--jn_own_work.n]), jn_own_mark, NULL);
    }
    size_t kept = jn_own_promote(jn_own_sweep(n));
    // Cleanup code can create objects.
    size_t rest = (size_t)(jn_own_top - jn_own_list) - n;
    memmove(jn_own_list + kept, jn_own_list + n, rest * sizeof(jn_ref_t));
    kept += rest;
    jn_own_limit = JN_OWN_LIMIT + 2 * kept + words / 4;
    jn_own_aim(kept);
    jn_own_busy = 0;
    if (jn_stats_on) {
        __atomic_add_fetch(&jn_stat_own_passes, 1, __ATOMIC_RELAXED);
        __atomic_add_fetch(&jn_stat_own_held, kept, __ATOMIC_RELAXED);
    }
}

// Leaves all private objects of this thread to the cleanup thread.
JN_SLOW __attribute__((noinline)) void jn_own_share(void) {
    size_t n = (size_t)(jn_own_top - jn_own_list);
    if (n == 0) return;
    for (size_t i = 0; i < n; i++) {
        void* p = jn_decode(jn_own_list[i]);
        if (jn_is_private(*jn_obj_rc_word(p))) jn_publish(p);
        jn_zct_append(p);
    }
    jn_own_aim(0);
}

static void jn_own_thread_exit(void) {
    free(jn_own_list);
    free(jn_own_roots.items);
    free(jn_own_dying.items);
    free(jn_own_work.items);
    free(jn_own_held_set);
    free(jn_publish_work.items);
    jn_own_list = jn_own_top = jn_own_end = jn_own_held_set = NULL;
    jn_own_cap = jn_own_held_cap = 0;
    memset(&jn_own_roots, 0, sizeof(jn_own_roots));
    memset(&jn_own_dying, 0, sizeof(jn_own_dying));
    memset(&jn_own_work, 0, sizeof(jn_own_work));
    memset(&jn_publish_work, 0, sizeof(jn_publish_work));
}
