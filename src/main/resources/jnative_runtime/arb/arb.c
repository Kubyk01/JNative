static JnArbShard jn_arb_shards[1u << JN_ARB_SHARD_BITS];
JN_LINE(int64_t, jn_arb_birth_rank, 0);
#define jn_arb_birth_rank (jn_arb_birth_rank_line.v)
// Nonnegative gates select a reader bank. Only topology writers close both banks.
static JnArbReaders     jn_arb_readers[2 * JN_ARB_READER_SLOTS];
JN_LINE(int, jn_arb_gate, 0);
#define jn_arb_gate (jn_arb_gate_line.v)
JN_LINE(jn_mutex_t, jn_arb_write_lock, JN_MUTEX_INITIALIZER);
#define jn_arb_write_lock (jn_arb_write_lock_line.v)
JN_LINE(jn_mutex_t, jn_arb_gate_lock, JN_MUTEX_INITIALIZER);
#define jn_arb_gate_lock (jn_arb_gate_lock_line.v)
static jn_cond_t        jn_arb_gate_cond = JN_COND_INITIALIZER;
static jn_cond_t        jn_arb_reader_done = JN_COND_INITIALIZER;
static int              jn_arb_wait_slot = -1;
JN_LINE(int, jn_arb_gate_waiters, 0);
#define jn_arb_gate_waiters (jn_arb_gate_waiters_line.v)
JN_LINE(int, jn_arb_slow_busy, 0);
#define jn_arb_slow_busy (jn_arb_slow_busy_line.v)
static int              jn_arb_slot_counter;
static __thread int     jn_arb_slot = -1;
static __thread int     jn_arb_read_depth;
static __thread int     jn_arb_writing;
static __thread int     jn_arb_local_repair;
static uint64_t jn_stat_arb_local, jn_stat_arb_global, jn_stat_arb_waits;
static uint64_t jn_stat_arb_trylocks, jn_stat_arb_failed, jn_stat_arb_retries;
static uint64_t jn_stat_arb_components, jn_stat_arb_component_nodes, jn_stat_arb_source_targets;
// Local repair fallbacks: 0 trylock contention, 1 node limit, 2 dead not gone, 3 state/rank, 4 source.
static uint64_t jn_stat_arb_fail[5];
static jn_mutex_t       jn_arb_slow_lock = JN_MUTEX_INITIALIZER;
static __thread JnArbNode* jn_arb_slow_local[JN_ARB_SLOW_LOCAL];
static __thread size_t  jn_arb_slow_local_n;
static JnArbNode**      jn_arb_slow;
static size_t           jn_arb_slow_n;
static size_t           jn_arb_slow_cap;
static size_t           jn_arb_slow_head;
static __thread JnDying* jn_arb_dead;
static __thread size_t  jn_arb_dead_n;
static __thread size_t  jn_arb_dead_cap;
static __thread int     jn_arb_draining;

static int jn_arb_info_tracked(JnRcInfo* info) {
    return info != NULL && (info->flags & JN_RC_ARB) != 0;
}

static int jn_arb_tracked(void* p) {
    JnRcRef r;
    return jn_rc_get(p, &r) && jn_rc_ref_tracked(&r);
}

static inline void jn_arb_drop_reader(JnArbReaders* r) {
    if (__atomic_sub_fetch(&r->n, 1, __ATOMIC_SEQ_CST) == 0
            && __atomic_load_n(&jn_arb_wait_slot, __ATOMIC_SEQ_CST) == jn_arb_slot) {
        jn_mutex_lock(&jn_arb_gate_lock);
        pthread_cond_signal(&jn_arb_reader_done);
        jn_mutex_unlock(&jn_arb_gate_lock);
    }
}

static void jn_arb_read_enter(void) {
    if (jn_arb_writing) return;
    if (jn_arb_read_depth++ > 0) return;
    if (jn_arb_slot < 0) jn_arb_slot = __atomic_fetch_add(&jn_arb_slot_counter, 1, __ATOMIC_RELAXED) & (JN_ARB_READER_SLOTS - 1);
    int slot = jn_arb_slot & (JN_ARB_READER_SLOTS - 1);
    for (;;) {
        int bank = __atomic_load_n(&jn_arb_gate, __ATOMIC_SEQ_CST);
        if (bank >= 0) {
            jn_arb_slot = bank + slot;
            JnArbReaders* r = &jn_arb_readers[jn_arb_slot];
            __atomic_add_fetch(&r->n, 1, __ATOMIC_SEQ_CST);
            // Do not dereference a mapping until admission is validated.
            if (__atomic_load_n(&jn_arb_gate, __ATOMIC_SEQ_CST) == bank) return;
            jn_arb_drop_reader(r);
            continue;
        }
        jn_mutex_lock(&jn_arb_gate_lock);
        if (jn_stats_on) __atomic_add_fetch(&jn_stat_arb_waits, 1, __ATOMIC_RELAXED);
        __atomic_add_fetch(&jn_arb_gate_waiters, 1, __ATOMIC_SEQ_CST);
        while (__atomic_load_n(&jn_arb_gate, __ATOMIC_SEQ_CST) < 0) pthread_cond_wait(&jn_arb_gate_cond, &jn_arb_gate_lock);
        __atomic_sub_fetch(&jn_arb_gate_waiters, 1, __ATOMIC_SEQ_CST);
        jn_mutex_unlock(&jn_arb_gate_lock);
    }
}

static int jn_arb_read_leave(void) {
    if (jn_arb_writing || --jn_arb_read_depth > 0) return 0;
    jn_arb_drop_reader(&jn_arb_readers[jn_arb_slot]);
    return 1;
}

static void jn_arb_progress(void) {
    if (__atomic_load_n(&jn_arb_slow_n, __ATOMIC_RELAXED) >= JN_ARB_SLOW_BATCH) jn_arb_process(1);
}

static void jn_arb_read_exit(void) {
    if (jn_arb_read_leave() && jn_arb_dead_n) jn_arb_drain();
}

// The write lock serializes bank reuse and the single condition-variable waiter.
static void jn_arb_wait_readers(int bank) {
    for (int i = bank; i < bank + JN_ARB_READER_SLOTS; i++) {
        for (unsigned spin = 0; __atomic_load_n(&jn_arb_readers[i].n, __ATOMIC_SEQ_CST); spin++) {
            if (spin < 32) {
                jn_spin_pause(spin);
                continue;
            }
            // Only one writer can wait. Publish the slot before rechecking the reader count.
            jn_mutex_lock(&jn_arb_gate_lock);
            __atomic_store_n(&jn_arb_wait_slot, i, __ATOMIC_SEQ_CST);
            while (__atomic_load_n(&jn_arb_readers[i].n, __ATOMIC_SEQ_CST))
                pthread_cond_wait(&jn_arb_reader_done, &jn_arb_gate_lock);
            __atomic_store_n(&jn_arb_wait_slot, -1, __ATOMIC_SEQ_CST);
            jn_mutex_unlock(&jn_arb_gate_lock);
            break;
        }
    }
}

static void jn_arb_write_enter(void) {
    jn_mutex_lock(&jn_arb_write_lock);
    int bank = __atomic_exchange_n(&jn_arb_gate, -1, __ATOMIC_SEQ_CST);
    jn_arb_wait_readers(bank);
    jn_arb_writing = 1;
}

static void jn_arb_write_exit(void) {
    jn_arb_writing = 0;
    __atomic_store_n(&jn_arb_gate, 0, __ATOMIC_SEQ_CST);
    if (__atomic_load_n(&jn_arb_gate_waiters, __ATOMIC_SEQ_CST) != 0) {
        jn_mutex_lock(&jn_arb_gate_lock);
        pthread_cond_broadcast(&jn_arb_gate_cond);
        jn_mutex_unlock(&jn_arb_gate_lock);
    }
    jn_mutex_unlock(&jn_arb_write_lock);
}

static void jn_arb_node_lock(JnArbNode* n) {
    while (__atomic_exchange_n(&n->lock, (uint8_t)1, __ATOMIC_ACQUIRE)) {
        for (unsigned i = 0; __atomic_load_n(&n->lock, __ATOMIC_RELAXED); i++) jn_spin_pause(i);
    }
}

static void jn_arb_node_unlock(JnArbNode* n) {
    __atomic_store_n(&n->lock, (uint8_t)0, __ATOMIC_RELEASE);
}

static int jn_arb_node_trylock(JnArbNode* n) {
    JN_STAT_INC(jn_stat_arb_trylocks);
    int acquired = !__atomic_load_n(&n->lock, __ATOMIC_RELAXED)
        && !__atomic_exchange_n(&n->lock, (uint8_t)1, __ATOMIC_ACQUIRE);
    if (!acquired) JN_STAT_INC(jn_stat_arb_failed);
    return acquired;
}

static JnArbShard* jn_arb_shard(uintptr_t h) {
    return &jn_arb_shards[h >> (sizeof(uintptr_t) * 8 - JN_ARB_SHARD_BITS)];
}

static size_t jn_arb_shard_find(JnArbShard* s, void* obj, uintptr_t h) {
    if (s->cap == 0) return SIZE_MAX;
    size_t mask = s->cap - 1;
    size_t i = (size_t)h & mask;
    for (size_t probe = 0; probe < s->cap; probe++, i = (i + 1) & mask) {
        void* k = s->keys[i];
        if (k == obj) return i;
        if (k == NULL) return SIZE_MAX;
    }
    return SIZE_MAX;
}

static int jn_arb_shard_grow(JnArbShard* s) {
    size_t cap = s->cap == 0 ? 64 : s->cap * 2;
    void** keys = (void**)calloc(cap, sizeof(void*));
    JnArbNode** nodes = (JnArbNode**)calloc(cap, sizeof(JnArbNode*));
    if (keys == NULL || nodes == NULL) {
        free(keys);
        free(nodes);
        return 0;
    }
    size_t used = 0;
    for (size_t i = 0; i < s->cap; i++) {
        void* k = s->keys[i];
        if (k == NULL || k == JN_ARB_TOMB) continue;
        size_t j = (size_t)jnative_mix((uintptr_t)k) & (cap - 1);
        while (keys[j] != NULL) j = (j + 1) & (cap - 1);
        keys[j] = k;
        nodes[j] = s->nodes[i];
        used++;
    }
    free(s->keys);
    free(s->nodes);
    s->keys = keys;
    s->nodes = nodes;
    s->cap = cap;
    s->used = used;
    return 1;
}

JN_LINE(uint64_t, jn_arb_live_nodes, 0);
#define jn_arb_live_nodes (jn_arb_live_nodes_line.v)

static inline jn_ref_t* jn_arb_objslot(void* obj, JnRcInfo* info) {
    if (info == NULL) return NULL;
    if (info->arbslot >= 0) return (jn_ref_t*)((char*)obj + info->arbslot);
    if (!(info->flags & JN_RC_IS_ARRAY)) return NULL;
    int32_t f = __atomic_load_n((int32_t*)((char*)obj + JAVA_ARR_ELEM_SIZE_OFFSET), __ATOMIC_ACQUIRE);
    return (f & JAVA_ARR_FLAG_PREFIXED) ? (jn_ref_t*)((char*)obj - JAVA_ARR_PREFIX_ARB_OFFSET) : NULL;
}

static JnPool jn_arb_node_pool = { .size = sizeof(JnArbNode), .lock = JN_MUTEX_INITIALIZER };
static JnPool jn_arb_ref_pool = { .size = sizeof(JnArbRef), .lock = JN_MUTEX_INITIALIZER };
static __thread JnPoolLocal jn_arb_node_local;
static __thread JnPoolLocal jn_arb_ref_local;
static inline __attribute__((always_inline)) void* jn_pool_at(char* base, jn_ref_t i, size_t size) {
    return i == 0 ? NULL : base + (size_t)i * size;
}

static inline __attribute__((always_inline)) jn_ref_t jn_pool_id(char* base, const void* p, size_t size) {
    return p == NULL ? 0 : (jn_ref_t)((size_t)((const char*)p - base) / size);
}

#define JN_ARB_NODE_ID(n) jn_pool_id(jn_arb_node_pool.base, (n), sizeof(JnArbNode))
#define JN_ARB_REF_ID(r)  jn_pool_id(jn_arb_ref_pool.base, (r), sizeof(JnArbRef))

static void jn_pool_pages_init(JnPool* p) {
    size_t pages = (size_t)((JN_POOL_MAX * p->size) / JN_HEAP_PAGE) + 1;
    uint16_t* live = (uint16_t*)jn_page_table(pages * sizeof(uint16_t));
    uint8_t* state = (uint8_t*)jn_page_table(pages);
    uint8_t* idle = (uint8_t*)jn_page_table(pages);
    JnPoolSaved** saved = (JnPoolSaved**)jn_page_table(pages * sizeof(JnPoolSaved*));
    jn_mutex_t* locks = (jn_mutex_t*)malloc(JN_PAGE_LOCKS * sizeof(jn_mutex_t));
    if (live == NULL || state == NULL || idle == NULL || saved == NULL || locks == NULL) {
        free(locks);
        return;
    }
    for (int i = 0; i < JN_PAGE_LOCKS; i++) {
        jn_mutex_t init = JN_MUTEX_INITIALIZER;
        locks[i] = init;
    }
    p->live = live;
    p->state = state;
    p->idle = idle;
    p->saved = saved;
    p->locks = locks;
    __atomic_store_n(&p->pages_on, 1, __ATOMIC_RELEASE);
}

static size_t jn_pool_page_elems(JnPool* p, size_t pg, uint64_t* first) {
    uint64_t lo = (uint64_t)pg * JN_HEAP_PAGE;
    uint64_t hi = lo + JN_HEAP_PAGE;
    uint64_t f = (lo + p->size - 1) / p->size;
    uint64_t e = (hi + p->size - 1) / p->size;
    if (f == 0) f = 1;
    *first = f;
    return e > f ? (size_t)(e - f) : 0;
}

static void jn_pool_page_restore(JnPool* p, size_t pg) {
    for (;;) {
        uint8_t st = __atomic_load_n(&p->state[pg], __ATOMIC_SEQ_CST);
        if (st == JN_PAGE_NORMAL) return;
        if (st == JN_PAGE_BUSY) {
            jn_yield();
            continue;
        }
        jn_mutex_t* m = &p->locks[pg & (JN_PAGE_LOCKS - 1)];
        jn_mutex_lock(m);
        if (__atomic_load_n(&p->state[pg], __ATOMIC_ACQUIRE) == JN_PAGE_GONE) {
            jn_restore_idle_page(p->base + pg * JN_HEAP_PAGE);
            JnPoolSaved* saved = p->saved[pg];
            if (saved != NULL) {
                uint64_t first;
                jn_pool_page_elems(p, pg, &first);
                for (uint32_t i = 0; i < saved->n; i++) JN_POOL_NEXT(p, first + i) = saved->next[i];
                p->saved[pg] = NULL;
                free(saved);
            }
            __atomic_store_n(&p->state[pg], JN_PAGE_NORMAL, __ATOMIC_SEQ_CST);
        }
        jn_mutex_unlock(m);
        return;
    }
}

static inline void jn_pool_claim(JnPool* p, uint64_t first, uint64_t count) {
    if (!__atomic_load_n(&p->pages_on, __ATOMIC_ACQUIRE) || count == 0) return;
    size_t a = (size_t)((first * p->size) / JN_HEAP_PAGE);
    size_t b = (size_t)(((first + count) * p->size - 1) / JN_HEAP_PAGE);
    for (size_t pg = a; pg <= b; pg++) {
        __atomic_add_fetch(&p->live[pg], 1, __ATOMIC_SEQ_CST);
        if (__atomic_load_n(&p->state[pg], __ATOMIC_SEQ_CST) != JN_PAGE_NORMAL) jn_pool_page_restore(p, pg);
        if (__atomic_load_n(&p->idle[pg], __ATOMIC_RELAXED)) __atomic_store_n(&p->idle[pg], 0, __ATOMIC_RELAXED);
    }
}

static inline void jn_pool_unclaim(JnPool* p, uint64_t first, uint64_t count) {
    if (!__atomic_load_n(&p->pages_on, __ATOMIC_ACQUIRE) || count == 0) return;
    size_t a = (size_t)((first * p->size) / JN_HEAP_PAGE);
    size_t b = (size_t)(((first + count) * p->size - 1) / JN_HEAP_PAGE);
    for (size_t pg = a; pg <= b; pg++) __atomic_sub_fetch(&p->live[pg], 1, __ATOMIC_SEQ_CST);
}

static int jn_pool_page_take(JnPool* p, size_t pg) {
    uint64_t first;
    size_t n = jn_pool_page_elems(p, pg, &first);
    JnPoolSaved* saved = NULL;
    if (n > 0) {
        saved = (JnPoolSaved*)malloc(sizeof(JnPoolSaved) + n * sizeof(jn_ref_t));
        if (saved == NULL) return 0;
        saved->n = (uint32_t)n;
    }
    jn_mutex_t* m = &p->locks[pg & (JN_PAGE_LOCKS - 1)];
    jn_mutex_lock(m);
    if (__atomic_load_n(&p->state[pg], __ATOMIC_SEQ_CST) != JN_PAGE_NORMAL) {
        jn_mutex_unlock(m);
        free(saved);
        return 0;
    }
    __atomic_store_n(&p->state[pg], JN_PAGE_BUSY, __ATOMIC_SEQ_CST);
    if (__atomic_load_n(&p->live[pg], __ATOMIC_SEQ_CST) != 0) {
        __atomic_store_n(&p->state[pg], JN_PAGE_NORMAL, __ATOMIC_SEQ_CST);
        jn_mutex_unlock(m);
        free(saved);
        return 0;
    }
    for (uint32_t i = 0; i < (uint32_t)n; i++) saved->next[i] = JN_POOL_NEXT(p, first + i);
    p->saved[pg] = saved;
    jn_mutex_unlock(m);
    return 1;
}

static void jn_pool_sweep(JnPool* p) {
    if (!__atomic_load_n(&p->pages_on, __ATOMIC_ACQUIRE)) return;
    uint64_t bump = __atomic_load_n(&p->bump, __ATOMIC_ACQUIRE);
    size_t pages = (size_t)((bump * p->size) / JN_HEAP_PAGE);
    size_t run = 0;
    for (size_t pg = 0; pg <= pages; pg++) {
        int taken = 0;
        if (pg < pages
            && __atomic_load_n(&p->live[pg], __ATOMIC_RELAXED) == 0
            && __atomic_load_n(&p->state[pg], __ATOMIC_RELAXED) == JN_PAGE_NORMAL) {
            if (!__atomic_load_n(&p->idle[pg], __ATOMIC_RELAXED)) {
                __atomic_store_n(&p->idle[pg], 1, __ATOMIC_RELAXED);
            } else {
                taken = jn_pool_page_take(p, pg);
            }
        }
        if (taken) {
            run++;
            continue;
        }
        if (run == 0) continue;
        size_t start = pg - run;
        jn_release_idle_pages(p->base + start * JN_HEAP_PAGE, run * JN_HEAP_PAGE);
        for (size_t q = start; q < pg; q++) __atomic_store_n(&p->state[q], JN_PAGE_GONE, __ATOMIC_SEQ_CST);
        run = 0;
    }
}

static int jn_pool_refill(JnPool* p, JnPoolLocal* l) {
    l->split = 0;
    jn_mutex_lock(&p->lock);
    JnPoolBatch* b = p->batches;
    if (b != NULL) {
        p->batches = b->next;
        jn_mutex_unlock(&p->lock);
        l->head = b->head;
        l->n = b->n;
        free(b);
        return 1;
    }
    if (p->base == NULL) {
        char* base = (char*)jn_vm_reserve((size_t)(JN_POOL_MAX * p->size));
        if (base == NULL) {
            jn_mutex_unlock(&p->lock);
            return 0;
        }
        p->base = base;
        p->bump = 1;
        jn_pool_pages_init(p);
    }
    uint64_t first = p->bump;
    uint64_t end = first + JN_POOL_REFILL;
    if (end > JN_POOL_MAX) {
        jn_mutex_unlock(&p->lock);
        return 0;
    }
    size_t need = (size_t)(end * p->size);
    while (p->committed < need) {
        if ((p->pages_on && !jn_extend_tables(p->live, p->state, p->idle, p->saved,
                                              p->committed, JN_HEAP_COMMIT))
            || !jn_vm_commit(p->base + p->committed, (size_t)JN_HEAP_COMMIT)) {
            jn_mutex_unlock(&p->lock);
            return 0;
        }
        p->committed += (size_t)JN_HEAP_COMMIT;
    }
    jn_pool_claim(p, first, end - first);
    for (uint64_t i = first; i + 1 < end; i++) JN_POOL_NEXT(p, i) = (jn_ref_t)(i + 1);
    JN_POOL_NEXT(p, end - 1) = l->head;
    jn_pool_unclaim(p, first, end - first);
    l->head = (jn_ref_t)first;
    l->n += JN_POOL_REFILL;
    __atomic_store_n(&p->bump, end, __ATOMIC_RELEASE);
    jn_mutex_unlock(&p->lock);
    return 1;
}

static void* jn_pool_alloc(JnPool* p, JnPoolLocal* l) {
    if (l->head == 0 && !jn_pool_refill(p, l)) return NULL;
    jn_ref_t i = l->head;
    char* e = p->base + (size_t)i * p->size;
    jn_pool_claim(p, i, 1);
    l->head = *(jn_ref_t*)e;
    l->n--;
    memset(e, 0, p->size);
    return e;
}

static void jn_pool_publish(JnPool* p, jn_ref_t head, size_t n) {
    JnPoolBatch* b = (JnPoolBatch*)malloc(sizeof(JnPoolBatch));
    if (b == NULL) return;
    b->head = head;
    b->n = n;
    jn_mutex_lock(&p->lock);
    b->next = p->batches;
    p->batches = b;
    jn_mutex_unlock(&p->lock);
}

static void jn_pool_free(JnPool* p, JnPoolLocal* l, jn_ref_t i) {
    JN_POOL_NEXT(p, i) = l->head;
    jn_pool_unclaim(p, i, 1);
    l->head = i;
    l->n++;
    // LIFO pushes preserve this boundary. Crossing it again replaces the saved ID.
    if (l->n == JN_POOL_FREE_BATCH + 1) l->split = i;
    if (l->n < 2 * JN_POOL_FREE_BATCH) return;
    jn_ref_t tail = l->split;
    l->split = 0;
    if (!tail) {
        // A refill can start above the boundary without a local push there.
        tail = l->head;
        for (size_t k = 1; k < JN_POOL_FREE_BATCH; k++) {
            jn_pool_claim(p, tail, 1);
            jn_ref_t next = JN_POOL_NEXT(p, tail);
            jn_pool_unclaim(p, tail, 1);
            tail = next;
        }
    }
    jn_ref_t head = l->head;
    jn_pool_claim(p, tail, 1);
    l->head = JN_POOL_NEXT(p, tail);
    l->n -= JN_POOL_FREE_BATCH;
    JN_POOL_NEXT(p, tail) = 0;
    jn_pool_unclaim(p, tail, 1);
    jn_pool_publish(p, head, JN_POOL_FREE_BATCH);
}

static void jn_pool_thread_exit(JnPool* p, JnPoolLocal* l) {
    if (l->head == 0) return;
    jn_pool_publish(p, l->head, l->n);
    l->head = 0;
    l->split = 0;
    l->n = 0;
}

static void jn_arb_slab_free(JnArbNode* n) {
    __atomic_store_n(&n->obj, (jn_ref_t)0, __ATOMIC_RELAXED);
    jn_pool_free(&jn_arb_node_pool, &jn_arb_node_local, JN_ARB_NODE_ID(n));
}

static void jn_pools_sweep(void) {
    jn_pool_sweep(&jn_arb_node_pool);
    jn_pool_sweep(&jn_arb_ref_pool);
}

static void jn_arb_slab_thread_exit(void) {
    jn_pool_thread_exit(&jn_arb_node_pool, &jn_arb_node_local);
    jn_pool_thread_exit(&jn_arb_ref_pool, &jn_arb_ref_local);
}

static JnArbNode* jn_arb_new_node(void* obj, JnRcInfo* info) {
    JnArbNode* n = (JnArbNode*)jn_pool_alloc(&jn_arb_node_pool, &jn_arb_node_local);
    if (n == NULL) return NULL;
    n->obj = jn_encode(obj);
    // Cache immutable field offsets in node padding. Arrays still check their managed flag.
    n->rc_offset_plus_one = info->offset >= 0 && info->offset < UINT16_MAX ? info->offset + 1 : 0;
    n->rank = __atomic_sub_fetch(&jn_arb_birth_rank, 1, __ATOMIC_RELAXED);
    if (jn_stats_on) __atomic_add_fetch(&jn_arb_live_nodes, 1, __ATOMIC_RELAXED);
    return n;
}

static JnArbNode* jn_arb_find_known(void* obj, JnRcInfo* info) {
    jn_ref_t* slot = jn_arb_objslot(obj, info);
    if (slot != NULL) return JN_ARB_NODE(__atomic_load_n(slot, __ATOMIC_ACQUIRE));
    uintptr_t h = jnative_mix((uintptr_t)obj);
    JnArbShard* s = jn_arb_shard(h);
    jn_spin_lock(&s->lock);
    size_t i = jn_arb_shard_find(s, obj, h);
    JnArbNode* n = i == SIZE_MAX ? NULL : s->nodes[i];
    jn_spin_unlock(&s->lock);
    return n;
}

static JnArbNode* jn_arb_find(void* obj) {
    return jn_arb_find_known(obj, jn_rc_of(obj));
}

static void jn_arb_node_free(JnArbNode* n);

static void jn_life_registered(void* obj, JnRcInfo* info) {
    JnLife* life = jn_life_for(obj, info);
    if (life) __atomic_add_fetch(&life->arb, 1, __ATOMIC_RELAXED);
}

static JnArbNode* jn_arb_node(void* obj, JnRcInfo* info) {
    jn_ref_t* slot = jn_arb_objslot(obj, info);
    if (slot != NULL) {
        JnArbNode* found = JN_ARB_NODE(__atomic_load_n(slot, __ATOMIC_ACQUIRE));
        if (found != NULL) return found;
        JnArbNode* fresh = jn_arb_new_node(obj, info);
        if (fresh == NULL) return NULL;
        jn_ref_t expected = 0;
        if (__atomic_compare_exchange_n(slot, &expected, JN_ARB_NODE_ID(fresh), 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            if (jn_birth) jn_life_registered(obj, info);
            return fresh;
        }
        jn_arb_node_free(fresh);
        return JN_ARB_NODE(expected);
    }
    uintptr_t h = jnative_mix((uintptr_t)obj);
    JnArbShard* s = jn_arb_shard(h);
    jn_spin_lock(&s->lock);
    size_t i = jn_arb_shard_find(s, obj, h);
    if (i != SIZE_MAX) {
        JnArbNode* found = s->nodes[i];
        jn_spin_unlock(&s->lock);
        return found;
    }
    if ((s->used + 1) * 2 > s->cap && !jn_arb_shard_grow(s)) {
        jn_spin_unlock(&s->lock);
        return NULL;
    }
    JnArbNode* n = jn_arb_new_node(obj, info);
    if (n == NULL) {
        jn_spin_unlock(&s->lock);
        return NULL;
    }
    size_t mask = s->cap - 1;
    size_t j = (size_t)h & mask;
    while (s->keys[j] != NULL && s->keys[j] != JN_ARB_TOMB) j = (j + 1) & mask;
    if (s->keys[j] == NULL) s->used++;
    s->keys[j] = obj;
    s->nodes[j] = n;
    jn_spin_unlock(&s->lock);
    if (jn_birth) jn_life_registered(obj, info);
    return n;
}

static void jn_arb_unmap_known(JnArbNode* n, JnRcInfo* info) {
    void* obj = JN_ARB_OBJ(n->obj);
    jn_ref_t* slot = jn_arb_objslot(obj, info);
    if (slot != NULL) {
        jn_ref_t expected = JN_ARB_NODE_ID(n);
        __atomic_compare_exchange_n(slot, &expected, 0, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
        return;
    }
    uintptr_t h = jnative_mix((uintptr_t)obj);
    JnArbShard* s = jn_arb_shard(h);
    jn_spin_lock(&s->lock);
    size_t i = jn_arb_shard_find(s, obj, h);
    if (i != SIZE_MAX && s->nodes[i] == n) {
        s->keys[i] = JN_ARB_TOMB;
        s->nodes[i] = NULL;
    }
    jn_spin_unlock(&s->lock);
}

static void jn_arb_unmap(JnArbNode* n) {
    jn_arb_unmap_known(n, jn_rc_of(JN_ARB_OBJ(n->obj)));
}

static void jn_arb_node_free(JnArbNode* n) {
    if (jn_stats_on) __atomic_sub_fetch(&jn_arb_live_nodes, 1, __ATOMIC_RELAXED);
    jn_arb_slab_free(n);
}

static void jn_arb_trace(const char* what, JnArbNode* n, JnArbNode* root);

static inline uint32_t* jn_arb_word(JnArbNode* n) {
    void* obj = JN_ARB_OBJ(n->obj);
    if (!n->rc_offset_plus_one) return jn_rc_word_locked(obj);
    return (uint32_t*)((char*)obj + (n->rc_offset_plus_one - 1));
}

static uint32_t jn_arb_rc(JnArbNode* n) {
    uint32_t* word = jn_arb_word(n);
    if (word == NULL) return 1;
    uint32_t w = __atomic_load_n(word, __ATOMIC_SEQ_CST);
    if (w & (JN_RC_STACK | JN_RC_IMMORTAL)) return 1;
    return w & JN_RC_COUNT;
}

static int jn_arb_claim(JnArbNode* n) {
    uint32_t* word = jn_arb_word(n);
    if (word == NULL) return 0;
    return jn_rc_claim_zero(JN_ARB_OBJ(n->obj), word);
}

#define JN_ARB_REF_INDEX_THRESHOLD 8

static JnArbRef** jn_arb_ref_index_slot(JnArbRefIndex* index, JnArbNode* from) {
    jn_ref_t key = JN_ARB_NODE_ID(from);
    size_t i = (size_t)jnative_mix((uintptr_t)from) & index->mask;
    while (index->slots[i] != NULL && index->slots[i]->from != key) {
        i = (i + 1) & index->mask;
    }
    return &index->slots[i];
}

/* The incoming list owns the edges. The optional index only accelerates lookup. */
static int jn_arb_ref_reindex(JnArbNode* to) {
    size_t cap = 2 * JN_ARB_REF_INDEX_THRESHOLD;
    size_t max_cap = (SIZE_MAX - sizeof(JnArbRefIndex)) / sizeof(JnArbRef*);
    while (cap / 2 < to->nrefs) {
        if (cap > max_cap / 2) return 0;
        cap *= 2;
    }
    JnArbRefIndex* index = (JnArbRefIndex*)__jnative_obj_alloc(sizeof(*index) + cap * sizeof(JnArbRef*));
    if (index == NULL) return 0;
    memset(index, 0, sizeof(*index) + cap * sizeof(JnArbRef*));
    index->mask = cap - 1;
    for (JnArbRef* ref = JN_ARB_REF(to->incoming); ref != NULL; ref = JN_ARB_REF(ref->next_in)) {
        *jn_arb_ref_index_slot(index, JN_ARB_NODE(ref->from)) = ref;
    }
    jn_obj_free(JN_ARB_IDX(to->incoming_index));
    to->incoming_index = jn_encode(index);
    return 1;
}

static JnArbRef* jn_arb_ref_find(JnArbNode* from, JnArbNode* to) {
    if (JN_ARB_IDX(to->incoming_index) != NULL) return *jn_arb_ref_index_slot(JN_ARB_IDX(to->incoming_index), from);
    for (JnArbRef* ref = JN_ARB_REF(to->incoming); ref != NULL; ref = JN_ARB_REF(ref->next_in)) {
        if (JN_ARB_NODE(ref->from) == from) return ref;
    }
    return NULL;
}

/* Both endpoints are locked during a mutation, or the graph writer owns them. */
static void jn_arb_ref_link(JnArbRef* ref, JnArbNode* from, JnArbNode* to) {
    jn_ref_t self = JN_ARB_REF_ID(ref);
    *ref = (JnArbRef){
        .from = JN_ARB_NODE_ID(from), .to = JN_ARB_NODE_ID(to), .n = 1,
        .next_in = to->incoming, .prev_in = 0,
        .next_out = from->outgoing, .prev_out = 0
    };
    if (ref->next_in != 0) JN_ARB_REF(ref->next_in)->prev_in = self;
    if (ref->next_out != 0) JN_ARB_REF(ref->next_out)->prev_out = self;
    to->incoming = self;
    from->outgoing = self;
    to->nrefs++;

    JnArbRefIndex* index = JN_ARB_IDX(to->incoming_index);
    if (index != NULL && to->nrefs <= (index->mask + 1) / 2) {
        *jn_arb_ref_index_slot(index, from) = ref;
    } else if (to->nrefs >= JN_ARB_REF_INDEX_THRESHOLD && !jn_arb_ref_reindex(to)) {
        jn_obj_free(index);
        to->incoming_index = 0;
    }
}

static void jn_arb_ref_unlink(JnArbRef* ref) {
    JnArbNode* from = JN_ARB_NODE(ref->from);
    JnArbNode* to = JN_ARB_NODE(ref->to);
    if (ref->prev_in != 0) JN_ARB_REF(ref->prev_in)->next_in = ref->next_in;
    else to->incoming = ref->next_in;
    if (ref->next_in != 0) JN_ARB_REF(ref->next_in)->prev_in = ref->prev_in;
    if (ref->prev_out != 0) JN_ARB_REF(ref->prev_out)->next_out = ref->next_out;
    else from->outgoing = ref->next_out;
    if (ref->next_out != 0) JN_ARB_REF(ref->next_out)->prev_out = ref->prev_out;
    to->nrefs--;
    JnArbRefIndex* index = JN_ARB_IDX(to->incoming_index);
    if (index != NULL) {
        JnArbRef** removed = jn_arb_ref_index_slot(index, from);
        *removed = NULL;
        size_t i = ((size_t)(removed - index->slots) + 1) & index->mask;
        while (index->slots[i] != NULL) {
            JnArbRef* displaced = index->slots[i];
            index->slots[i] = NULL;
            *jn_arb_ref_index_slot(index, JN_ARB_NODE(displaced->from)) = displaced;
            i = (i + 1) & index->mask;
        }
        if (to->nrefs < JN_ARB_REF_INDEX_THRESHOLD / 2) {
            jn_obj_free(index);
            to->incoming_index = 0;
        } else if (to->nrefs <= (index->mask + 1) / 8) {
            jn_arb_ref_reindex(to);
        }
    }
    if (JN_ARB_NODE(to->parent) == from) {
        to->parent = 0;
        from->children--;
    }
    jn_pool_free(&jn_arb_ref_pool, &jn_arb_ref_local, JN_ARB_REF_ID(ref));
}

static void jn_arb_defer_dead(void* obj, JnRcInfo* info) {
    if (jn_arb_dead_n == jn_arb_dead_cap) {
        size_t cap = jn_arb_dead_cap == 0 ? 64 : jn_arb_dead_cap * 2;
        JnDying* grown = cap > jn_arb_dead_cap && cap <= SIZE_MAX / sizeof(*grown)
            ? (JnDying*)realloc(jn_arb_dead, cap * sizeof(*grown)) : NULL;
        if (grown == NULL) __jnative_throw_out_of_memory_error_ctx("arborescent reclamation");
        jn_arb_dead = grown;
        jn_arb_dead_cap = cap;
    }
    jn_arb_dead[jn_arb_dead_n++] = (JnDying){obj, info};
}

// The caller holds the node lock or exclusive graph access.
static void jn_arb_defer_slow_locked(JnArbNode* n) {
    if (n->state & (JN_ARB_SLOW | JN_ARB_DEAD)) return;
    n->state |= JN_ARB_SLOW;
    jn_arb_slow_local[jn_arb_slow_local_n++] = n;
    if (jn_arb_slow_local_n == JN_ARB_SLOW_LOCAL) jn_arb_slow_flush();
}

static void jn_arb_slow_flush(void) {
    size_t k = jn_arb_slow_local_n;
    if (k == 0) return;
    jn_mutex_lock(&jn_arb_slow_lock);
    size_t count = __atomic_load_n(&jn_arb_slow_n, __ATOMIC_RELAXED);
    if (count + k > jn_arb_slow_cap) {
        size_t cap = jn_arb_slow_cap == 0 ? 1024 : jn_arb_slow_cap;
        while (cap < count + k) cap *= 2;
        JnArbNode** grown = (JnArbNode**)realloc(jn_arb_slow, cap * sizeof(JnArbNode*));
        if (grown == NULL) {
            jn_mutex_unlock(&jn_arb_slow_lock);
            __jnative_throw_out_of_memory_error_ctx("arborescent repair");
        }
        // Unwrap the prefix into the new half before changing the ring modulus.
        if (jn_arb_slow_head + count > jn_arb_slow_cap)
            memcpy(grown + jn_arb_slow_cap, grown, (jn_arb_slow_head + count - jn_arb_slow_cap) * sizeof(*grown));
        jn_arb_slow = grown;
        jn_arb_slow_cap = cap;
    }
    size_t tail = (jn_arb_slow_head + count) % jn_arb_slow_cap;
    size_t first = jn_arb_slow_cap - tail;
    if (first > k) first = k;
    memcpy(jn_arb_slow + tail, jn_arb_slow_local, first * sizeof(*jn_arb_slow));
    if (first < k) memcpy(jn_arb_slow, jn_arb_slow_local + first, (k - first) * sizeof(*jn_arb_slow));
    __atomic_store_n(&jn_arb_slow_n, count + k, __ATOMIC_RELEASE);
    jn_arb_slow_local_n = 0;
    jn_mutex_unlock(&jn_arb_slow_lock);
}

static void jn_arb_drain(void) {
    if (jn_arb_draining || jn_arb_read_depth != 0 || jn_arb_writing) return;
    jn_arb_draining = 1;
    while (jn_arb_dead_n != 0) {
        JnDying dead = jn_arb_dead[--jn_arb_dead_n];
        jn_rc_release_known(dead.object, dead.info);
    }
    jn_arb_draining = 0;
}

static void jn_arb_clear_slot(JnArbNode* from, jn_ref_t* slot) {
    void* value = jn_ref_get_acq(slot);
    if (value == NULL || value == JN_ARB_OBJ(from->obj)) return;
    JnArbRef* only = JN_ARB_REF(from->outgoing);
    if (only && !only->next_out) {
        if (JN_ARB_OBJ(JN_ARB_NODE(only->to)->obj) == value) jn_ref_put_rel(slot, NULL);
        return;
    }
    if (jn_arb_local_repair) {
        // A non-ARB field can reference an unrelated, unlocked component.
        // Search the locked source instead of probing that target's index.
        for (JnArbRef* r = JN_ARB_REF(from->outgoing); r; r = JN_ARB_REF(r->next_out)) {
            if (JN_ARB_OBJ(JN_ARB_NODE(r->to)->obj) == value) {
                jn_ref_put_rel(slot, NULL);
                break;
            }
        }
        return;
    }
    if (!jn_arb_tracked(value)) return;
    JnArbNode* to = jn_arb_find(value);
    if (to != NULL && jn_arb_ref_find(from, to) != NULL) {
        jn_ref_put_rel(slot, NULL);
    }
}

static void jn_arb_clear_slots(JnArbNode* node, JnRcInfo* info) {
    if (node->outgoing == 0) return;
    void* obj = JN_ARB_OBJ(node->obj);
    if (info == NULL) return;
    if (info->flags & JN_RC_IS_ARRAY) {
        if (!(info->flags & JN_RC_REF_ARRAY)) return;
        int32_t len = *(int32_t*)((char*)obj + JAVA_ARR_LENGTH_OFFSET);
        jn_ref_t* slots = jn_arr_slots(obj);
        for (int32_t i = 0; i < len; i++) jn_arb_clear_slot(node, &slots[i]);
        return;
    }
    if (info->fields == NULL) return;
    for (int32_t i = 1; i <= info->fields[0]; i++) {
        // The same target may also be owned by an ordinary counted
        // field. Leave that slot for the regular decrement at destruction.
        int counted = 0;
        if (info->acyclic) {
            for (int32_t j = 1; j <= info->acyclic[0]; j++) {
                if (info->acyclic[j] == info->fields[i]) { counted = 1; break; }
            }
        }
        if (counted) continue;
        jn_arb_clear_slot(node, (jn_ref_t*)((char*)obj + info->fields[i]));
    }
}

static int jn_arb_pending(JnArbNode* n) {
    return JN_ARB_NODE(n->parent) == NULL && jn_arb_rc(n) == 0;
}

#define JN_ARB_RANK_LIMIT (INT64_MAX / 4)

static int jn_arb_try_parent_locked(JnArbNode* child, JnArbNode* cand) {
    if (cand->rank < child->rank) {
        child->parent = JN_ARB_NODE_ID(cand);
        cand->children++;
        return 1;
    }
    if (child->children == 0 && cand->rank < JN_ARB_RANK_LIMIT) {
        child->rank = cand->rank + 1;
        child->parent = JN_ARB_NODE_ID(cand);
        cand->children++;
        return 1;
    }
    return 0;
}

static int jn_arb_try_source_locked(JnArbNode* root, int queued);

// Consumes the node lock. Retries must drop it before changing lock order.
static void jn_arb_reattach_locked(JnArbNode* n) {
    for (;;) {
        if ((n->state & JN_ARB_DEAD) || JN_ARB_NODE(n->parent) != NULL) {
            jn_arb_node_unlock(n);
            return;
        }
        // The sealed zero-count entry will revisit this root when its holds expire.
        uint32_t* word = jn_arb_word(n);
        if (!word || (__atomic_load_n(word, __ATOMIC_SEQ_CST)
                & (JN_RC_COUNT | JN_RC_STACK | JN_RC_IMMORTAL | JN_RC_ZCT))) {
            jn_arb_node_unlock(n);
            return;
        }
        if (n->nrefs == 0) {
            if (!jn_recon_active || !n->outgoing) {
                if (!jn_arb_claim(n)) {
                    jn_arb_node_unlock(n);
                    return;
                }
                jn_arb_trace("reattach-dead", n, NULL);
                n->state |= JN_ARB_DEAD;
                jn_arb_node_unlock(n);
                jn_arb_defer_dead(JN_ARB_OBJ(n->obj), NULL);
                return;
            }
            if (!(n->state & JN_ARB_SLOW) &&
                (!jn_recon_collect_sources || !jn_arb_try_source_locked(n, 0)))
                jn_arb_defer_slow_locked(n);
            jn_arb_node_unlock(n);
            return;
        }
        int restart = 0;
        for (JnArbRef* ref = JN_ARB_REF(n->incoming); ref != NULL; ref = JN_ARB_REF(ref->next_in)) {
            JnArbNode* cand = JN_ARB_NODE(ref->from);
            if (cand == n) continue;
            if ((uintptr_t)cand < (uintptr_t)n) {
                if (!jn_arb_node_trylock(cand)) {
                    JN_STAT_INC(jn_stat_arb_retries);
                    restart = 1;
                    break;
                }
            } else {
                jn_arb_node_lock(cand);
            }
            int ok = !(cand->state & JN_ARB_DEAD) && !jn_arb_pending(cand)
                && jn_arb_try_parent_locked(n, cand);
            jn_arb_node_unlock(cand);
            if (ok) {
                jn_arb_node_unlock(n);
                return;
            }
        }
        // A mutator cannot collect this component without a sealed snapshot.
        // Schedule its root once instead of traversing the graph twice.
        if (!restart && !jn_recon_active) {
            jn_arb_claim(n);
            jn_arb_node_unlock(n);
            return;
        }
        if (!restart) jn_arb_defer_slow_locked(n);
        jn_arb_node_unlock(n);
        if (restart) {
            jn_yield();
            jn_arb_node_lock(n);
            continue;
        }
        return;
    }
}

static void jn_arb_lock_pair(JnArbNode* a, JnArbNode* b) {
    if ((uintptr_t)a < (uintptr_t)b) {
        jn_arb_node_lock(a);
        jn_arb_node_lock(b);
    } else {
        jn_arb_node_lock(b);
        jn_arb_node_lock(a);
    }
}

static void jn_arb_edge_add(void* src, void* dst, JnRcInfo* owner, JnRcInfo* value) {
    if (jn_classes) jn_class_event(src, JN_EDGE);
    if (jn_birth) {
        JnLife* life = jn_life_for(src, owner);
        if (life) __atomic_add_fetch(&life->edge_add, 1, __ATOMIC_RELAXED);
    }
    jn_arb_read_enter();
    JnArbNode* s = jn_arb_node(src, owner);
    JnArbNode* d = s == NULL ? NULL : jn_arb_node(dst, value);
    if (d == NULL) {
        jn_arb_read_exit();
        __jnative_throw_out_of_memory_error_ctx("arborescent node");
    }
    jn_arb_lock_pair(s, d);
    JnArbRef* ref = jn_arb_ref_find(s, d);
    if (ref != NULL) {
        ref->n++;
    } else {
        ref = (JnArbRef*)jn_pool_alloc(&jn_arb_ref_pool, &jn_arb_ref_local);
        if (ref == NULL) {
            jn_arb_node_unlock(d);
            jn_arb_node_unlock(s);
            jn_arb_read_exit();
            __jnative_throw_out_of_memory_error_ctx("arborescent referrers");
        }
        jn_arb_ref_link(ref, s, d);
        // Link a new child while both endpoints are already locked.
        if (!d->parent && d->nrefs == 1 && !(s->state & JN_ARB_DEAD)
                && !(d->state & JN_ARB_DEAD) && !jn_arb_pending(s) && !jn_arb_rc(d))
            jn_arb_try_parent_locked(d, s);
    }
    jn_arb_node_unlock(d);
    jn_arb_node_unlock(s);
    jn_arb_read_exit();
}

static int jn_arb_edge_remove(void* src, void* dst, JnRcInfo* owner, JnRcInfo* value) {
    if (jn_birth) {
        JnLife* life = jn_life_for(src, owner);
        if (life) __atomic_add_fetch(&life->edge_remove, 1, __ATOMIC_RELAXED);
    }
    jn_arb_read_enter();
    JnArbNode* s = jn_arb_find_known(src, owner);
    JnArbNode* d = s == NULL ? NULL : jn_arb_find_known(dst, value);
    int found = 0;
    if (d != NULL) {
        jn_arb_lock_pair(s, d);
        JnArbRef* ref = jn_arb_ref_find(s, d);
        found = ref != NULL;
        int orphan = 0;
        if (ref != NULL && --ref->n == 0) {
            jn_arb_ref_unlink(ref);
            orphan = JN_ARB_NODE(d->parent) == NULL;
        }
        jn_arb_node_unlock(s);
        if (orphan) jn_arb_reattach_locked(d);
        else jn_arb_node_unlock(d);
    }
    jn_arb_read_exit();
    return found;
}

// The decrement and reconciliation paths already hold the graph read lock
// across the zero transition. Keep it until the node has been reattached.
static void jn_arb_root_zero_locked(void* p, uint32_t* word, JnRcInfo* info) {
    JnArbNode* n = jn_arb_find_known(p, info);
    if (!n && word && jn_rc_claim_zero(p, word)) {
        n = jn_arb_find_known(p, info);
        if (!n) jn_arb_defer_dead(p, info);
        else jn_rc_unretire(word);
    }
    if (n != NULL) {
        jn_arb_node_lock(n);
        jn_arb_reattach_locked(n);
    }
}

static void jn_arb_detach(JnArbNode* n) {
    while (JN_ARB_REF(n->incoming) != NULL) jn_arb_ref_unlink(JN_ARB_REF(n->incoming));
    while (JN_ARB_REF(n->outgoing) != NULL) {
        JnArbNode* target = JN_ARB_NODE(JN_ARB_REF(n->outgoing)->to);
        jn_arb_ref_unlink(JN_ARB_REF(n->outgoing));
        if (!(target->state & JN_ARB_DEAD) && JN_ARB_NODE(target->parent) == NULL && jn_arb_rc(target) == 0) {
            jn_arb_defer_slow_locked(target);
        }
    }
}

#define JN_ARB_RETIRE_BATCH 4096

static __thread JnArbNode** jn_arb_retired;
static __thread size_t      jn_arb_retired_n;
static __thread size_t      jn_arb_retired_cap;

static void jn_arb_retire_node(JnArbNode* n) {
    if (jn_arb_retired_n == jn_arb_retired_cap) {
        size_t cap = jn_arb_retired_cap == 0 ? 256 : jn_arb_retired_cap * 2;
        JnArbNode** grown = (JnArbNode**)realloc(jn_arb_retired, cap * sizeof(JnArbNode*));
        if (grown == NULL) __jnative_throw_out_of_memory_error_ctx("arborescent reclamation");
        jn_arb_retired = grown;
        jn_arb_retired_cap = cap;
    }
    jn_arb_retired[jn_arb_retired_n++] = n;
}

static void jn_arb_free_retired_locked(void) {
    while (jn_arb_retired_n != 0) jn_arb_node_free(jn_arb_retired[--jn_arb_retired_n]);
}

// New readers cannot acquire unmapped nodes. Drain only the pre-unmap epoch.
static void jn_arb_reclaim_unmapped(void) {
    jn_mutex_lock(&jn_arb_write_lock);
    int bank = __atomic_fetch_xor(&jn_arb_gate, JN_ARB_READER_SLOTS, __ATOMIC_SEQ_CST);
    jn_arb_wait_readers(bank);
    jn_arb_free_retired_locked();
    jn_mutex_unlock(&jn_arb_write_lock);
}

static void jn_arb_free_retired(void) {
    if (jn_arb_retired_n == 0 || jn_arb_read_depth != 0 || jn_arb_writing) return;
    jn_arb_reclaim_unmapped();
}

// Inspect the node and, for deferred destruction, mark connected nodes dead
// in the same read section. A second lookup would race with graph repair.
static int jn_arb_forget_isolated(void* obj, int defer_connected) {
    jn_arb_read_enter();
    JnArbNode* n = jn_arb_find(obj);
    int done = 1;
    if (n != NULL) {
        jn_arb_node_lock(n);
        if (JN_ARB_REF(n->incoming) != NULL || JN_ARB_REF(n->outgoing) != NULL || (n->state & JN_ARB_DEAD)) {
            if (defer_connected) n->state |= JN_ARB_DEAD;
            jn_arb_node_unlock(n);
            done = 0;
        } else {
            n->state |= JN_ARB_DEAD | JN_ARB_GONE;
            int slow = (n->state & JN_ARB_SLOW) != 0;
            jn_arb_node_unlock(n);
            jn_arb_unmap(n);
            if (!slow) jn_arb_retire_node(n);
        }
    }
    jn_arb_read_exit();
    return done;
}

#define JN_ARB_FORGET_BATCH 256
static __thread void*  jn_arb_forgets[JN_ARB_FORGET_BATCH];
static __thread size_t jn_arb_forgets_n;

static int jn_arb_forget_deferred(void* obj) {
    if (jn_arb_find(obj) == NULL) return 0;
    if (jn_arb_writing || jn_arb_read_depth != 0) {
        jn_arb_forget(obj);
        return 0;
    }
    if (jn_arb_forget_isolated(obj, 1)) {
        if (jn_arb_retired_n >= JN_ARB_RETIRE_BATCH) jn_arb_free_retired();
        return 0;
    }
    jn_arb_forgets[jn_arb_forgets_n++] = obj;
    if (jn_arb_forgets_n == JN_ARB_FORGET_BATCH) jn_arb_forget_flush();
    return 1;
}

static void jn_arb_forget_flush(void) {
    size_t k = jn_arb_forgets_n;
    if (k == 0 || jn_arb_writing || jn_arb_read_depth != 0) return;
    void* objs[JN_ARB_FORGET_BATCH];
    memcpy(objs, jn_arb_forgets, k * sizeof(void*));
    jn_arb_forgets_n = 0;
    // Destruction has already released ordinary field references. Most
    // dead nodes are now isolated and need only a reader grace period.
    size_t pending = 0;
    jn_arb_read_enter();
    for (size_t i = 0; i < k; i++) {
        JnArbNode* n = jn_arb_find(objs[i]);
        if (n == NULL) continue;
        jn_arb_node_lock(n);
        if (n->incoming || n->outgoing) {
            void* tmp = objs[pending];
            objs[pending++] = objs[i];
            objs[i] = tmp;
        } else {
            n->state |= JN_ARB_DEAD | JN_ARB_GONE;
            jn_arb_unmap(n);
            if (!(n->state & JN_ARB_SLOW)) jn_arb_retire_node(n);
        }
        jn_arb_node_unlock(n);
    }
    jn_arb_read_leave();
    if (pending) {
        jn_arb_write_enter();
        for (size_t i = 0; i < pending; i++) {
            JnArbNode* n = jn_arb_find(objs[i]);
            if (!n) continue;
            n->state |= JN_ARB_DEAD | JN_ARB_GONE;
            jn_arb_detach(n);
            jn_arb_unmap(n);
            if (!(n->state & JN_ARB_SLOW)) jn_arb_node_free(n);
        }
        jn_arb_free_retired_locked();
        jn_arb_write_exit();
    } else {
        jn_arb_reclaim_unmapped();
    }
    for (size_t i = 0; i < k; i++) jn_free_raw(objs[i]);
}

static void jn_arb_forget(void* obj) {
    if (jn_arb_find(obj) == NULL) return;
    if (!jn_arb_writing && jn_arb_forget_isolated(obj, 0)) {
        if (jn_arb_retired_n >= JN_ARB_RETIRE_BATCH) jn_arb_free_retired();
        return;
    }
    jn_arb_write_enter();
    JnArbNode* n = jn_arb_find(obj);
    if (n != NULL) {
        n->state |= JN_ARB_DEAD | JN_ARB_GONE;
        jn_arb_detach(n);
        jn_arb_unmap(n);
        if (!(n->state & JN_ARB_SLOW)) jn_arb_node_free(n);
    }
    jn_arb_free_retired_locked();
    jn_arb_write_exit();
}

typedef struct {
    JnArbNode** items;
    size_t      head;
    size_t      n;
    size_t      cap;
    JnArbNode*  small[16];
} JnArbQueue;

static void jn_arb_q_push(JnArbQueue* q, JnArbNode* node) {
    if (q->n == q->cap) {
        if (q->head > 0) {
            memmove(q->items, q->items + q->head, (q->n - q->head) * sizeof(JnArbNode*));
            q->n -= q->head;
            q->head = 0;
        }
        if (q->n == q->cap) {
            size_t cap = q->cap == 0 ? 64 : q->cap * 2;
            JnArbNode** grown = (JnArbNode**)realloc(q->items == q->small ? NULL : q->items, cap * sizeof(JnArbNode*));
            if (grown == NULL) __jnative_throw_out_of_memory_error_ctx("arborescent repair");
            if (q->items == q->small) memcpy(grown, q->small, q->n * sizeof(*grown));
            q->items = grown;
            q->cap = cap;
        }
    }
    q->items[q->n++] = node;
}

static JnArbNode* jn_arb_q_pop(JnArbQueue* q) {
    if (q->head == q->n) {
        q->head = 0;
        q->n = 0;
        return NULL;
    }
    return q->items[q->head++];
}

static void jn_arb_q_enqueue(JnArbQueue* q, JnArbNode* node) {
    if (node->state & JN_ARB_QUEUED) return;
    node->state |= JN_ARB_QUEUED;
    jn_arb_q_push(q, node);
}

typedef struct {
    JnArbNode** items;
    size_t      n;
    size_t      cap;
    JnArbNode*  small[16];
} JnArbList;

static void jn_arb_list_add(JnArbList* l, JnArbNode* n) {
    if (l->n == l->cap) {
        size_t cap = l->cap == 0 ? 64 : l->cap * 2;
        JnArbNode** grown = (JnArbNode**)realloc(l->items == l->small ? NULL : l->items, cap * sizeof(JnArbNode*));
        if (grown == NULL) __jnative_throw_out_of_memory_error_ctx("arborescent repair");
        if (l->items == l->small) memcpy(grown, l->small, l->n * sizeof(*grown));
        l->items = grown;
        l->cap = cap;
    }
    l->items[l->n++] = n;
}

#define JN_ARB_RERANK_DEPTH 256
#define JN_ARB_RERANK_BUDGET 4096

static int jn_arb_rerank(JnArbNode* n, JnArbNode* origin, int64_t to, int depth) {
    if ((n->state & (JN_ARB_LOOSE | JN_ARB_DEAD)) || n == origin || depth > JN_ARB_RERANK_DEPTH) return 0;
    if (n->rank <= to) return 1;
    if (JN_ARB_NODE(n->parent) == NULL || JN_ARB_NODE(n->parent)->rank < to
        || jn_arb_rerank(JN_ARB_NODE(n->parent), origin, to - 1, depth + 1)) {
        n->rank = to;
        return 1;
    }
    return 0;
}

static int jn_arb_adopt_exclusive(JnArbNode* n, int rerank) {
    for (JnArbRef* ref = JN_ARB_REF(n->incoming); ref != NULL; ref = JN_ARB_REF(ref->next_in)) {
        JnArbNode* c = JN_ARB_NODE(ref->from);
        if (c == n || (c->state & (JN_ARB_LOOSE | JN_ARB_DEAD))) continue;
        if (c->rank < n->rank && !jn_arb_pending(c)) {
            n->parent = JN_ARB_NODE_ID(c);
            c->children++;
            return 1;
        }
    }
    if (!rerank) return 0;
    for (JnArbRef* ref = JN_ARB_REF(n->incoming); ref != NULL; ref = JN_ARB_REF(ref->next_in)) {
        JnArbNode* c = JN_ARB_NODE(ref->from);
        if (c == n || (c->state & (JN_ARB_LOOSE | JN_ARB_DEAD)) || jn_arb_pending(c)) continue;
        if (jn_arb_rerank(c, n, n->rank - 1, 0)) {
            n->parent = JN_ARB_NODE_ID(c);
            c->children++;
            return 1;
        }
    }
    return 0;
}

static void jn_arb_mark_loose(JnArbNode* c, JnArbList* loose) {
    c->state |= JN_ARB_LOOSE;
    jn_arb_list_add(loose, c);
}

static void jn_arb_drop_child(JnArbNode* parent, JnArbNode* c, JnArbList* loose, int* reranks) {
    if (JN_ARB_NODE(c->parent) != parent || (c->state & (JN_ARB_LOOSE | JN_ARB_DEAD))) return;
    c->parent = 0;
    parent->children--;
    if (jn_arb_rc(c) != 0) return;
    int rerank = *reranks < JN_ARB_RERANK_BUDGET;
    if (rerank) (*reranks)++;
    if (jn_arb_adopt_exclusive(c, rerank)) return;
    jn_arb_mark_loose(c, loose);
}

static void jn_arb_rebalance(void);

static void jn_arb_catch(JnArbQueue* anchors) {
    JnArbNode* a;
    while ((a = jn_arb_q_pop(anchors)) != NULL) {
        a->state &= ~JN_ARB_QUEUED;
        if (a->state & (JN_ARB_LOOSE | JN_ARB_DEAD)) continue;
        if (a->rank >= JN_ARB_RANK_LIMIT) jn_arb_rebalance();
        for (JnArbRef* ref = JN_ARB_REF(a->outgoing); ref != NULL; ref = JN_ARB_REF(ref->next_out)) {
            JnArbNode* t = JN_ARB_NODE(ref->to);
            if (!(t->state & JN_ARB_LOOSE)) continue;
            t->state &= ~JN_ARB_LOOSE;
            t->parent = JN_ARB_NODE_ID(a);
            t->rank = a->rank + 1;
            a->children++;
            jn_arb_q_enqueue(anchors, t);
        }
    }
}

static const char* jn_arb_cls(void* obj) {
    if (obj == NULL) return "null";
    void* first = jn_obj_class(obj);
    if (first == NULL) return "?";
    if (__jnative_is_class_mirror(first)) {
        ReflectionClass* m = (ReflectionClass*)first;
        return m->cname != NULL ? m->cname : "[?";
    }
    JNativeVTable* vt = (JNativeVTable*)first;
    return vt->name != NULL ? vt->name : "?";
}

static const char* jn_arb_trace_filter(void) {
    static int init;
    static const char* filter;
    if (!__atomic_load_n(&init, __ATOMIC_ACQUIRE)) {
        filter = getenv("JN_ARB_TRACE");
        __atomic_store_n(&init, 1, __ATOMIC_RELEASE);
    }
    return filter;
}

static void jn_arb_trace(const char* what, JnArbNode* n, JnArbNode* root) {
    const char* filter = jn_arb_trace_filter();
    if (filter == NULL) return;
    const char* cls = jn_arb_cls(JN_ARB_OBJ(n->obj));
    if (*filter != '*' && strstr(cls, filter) == NULL) return;
    fprintf(stderr, "ARB %s obj=%p cls=%s rank=%lld parent=%p children=%u state=%u rc=%u nrefs=%u root=%p(%s)\n",
            what, JN_ARB_OBJ(n->obj), cls, (long long)n->rank, JN_ARB_NODE(n->parent) != NULL ? JN_ARB_OBJ(JN_ARB_NODE(n->parent)->obj) : NULL, n->children,
            n->state, jn_arb_rc(n), n->nrefs, root != NULL ? JN_ARB_OBJ(root->obj) : NULL,
            root != NULL ? jn_arb_cls(JN_ARB_OBJ(root->obj)) : "-");
    for (JnArbRef* ref = JN_ARB_REF(n->incoming); ref != NULL; ref = JN_ARB_REF(ref->next_in)) {
        JnArbNode* f = JN_ARB_NODE(ref->from);
        fprintf(stderr, "    from obj=%p cls=%s n=%u state=%u rank=%lld parent=%p rc=%u\n",
                JN_ARB_OBJ(f->obj), jn_arb_cls(JN_ARB_OBJ(f->obj)), ref->n, f->state, (long long)f->rank,
                JN_ARB_NODE(f->parent) != NULL ? JN_ARB_OBJ(JN_ARB_NODE(f->parent)->obj) : NULL, jn_arb_rc(f));
    }
}

static uint64_t jn_stat_arb_repairs;
static uint64_t jn_stat_arb_repair_nodes;
static uint64_t jn_stat_arb_repair_freed;
static uint64_t jn_stat_arb_repair_max;
static const char* jn_stat_arb_repair_max_cls;

static void jn_arb_repair(JnArbNode* root) {
    if ((root->state & JN_ARB_DEAD) || JN_ARB_NODE(root->parent) != NULL || jn_arb_rc(root) != 0) return;
    if (jn_arb_adopt_exclusive(root, 1)) return;
    JnArbQueue anchors = {.items = anchors.small, .cap = sizeof(anchors.small) / sizeof(*anchors.small)};
    JnArbList loose = {.items = loose.small, .cap = sizeof(loose.small) / sizeof(*loose.small)};
    int reranks = 0;
    jn_arb_mark_loose(root, &loose);
    for (size_t cursor = 0; cursor < loose.n; cursor++) {
        JnArbNode* n = loose.items[cursor];
        if (!(n->state & JN_ARB_LOOSE)) continue;
        for (JnArbRef* ref = JN_ARB_REF(n->outgoing); ref != NULL; ref = JN_ARB_REF(ref->next_out)) {
            jn_arb_drop_child(n, JN_ARB_NODE(ref->to), &loose, &reranks);
        }
    }
    for (size_t i = 0; i < loose.n; i++) {
        JnArbNode* l = loose.items[i];
        if (!(l->state & JN_ARB_LOOSE)) continue;
        for (JnArbRef* ref = JN_ARB_REF(l->incoming); ref != NULL; ref = JN_ARB_REF(ref->next_in)) {
            JnArbNode* r = JN_ARB_NODE(ref->from);
            if (r == l || (r->state & (JN_ARB_LOOSE | JN_ARB_DEAD))) continue;
            l->state &= ~JN_ARB_LOOSE;
            l->parent = JN_ARB_NODE_ID(r);
            l->rank = r->rank + 1;
            r->children++;
            jn_arb_q_enqueue(&anchors, l);
            break;
        }
    }
    for (;;) {
        jn_arb_catch(&anchors);
        int revived = 0;
        for (size_t i = 0; i < loose.n; i++) {
            JnArbNode* l = loose.items[i];
            if (!(l->state & JN_ARB_LOOSE) || jn_arb_rc(l) == 0) continue;
            l->state &= ~JN_ARB_LOOSE;
            l->parent = 0;
            jn_arb_q_enqueue(&anchors, l);
            revived = 1;
        }
        if (!revived) break;
    }
    for (size_t i = 0; i < loose.n; i++) {
        JnArbNode* l = loose.items[i];
        if (!(l->state & JN_ARB_LOOSE)) continue;
        if (jn_arb_claim(l)) {
            l->state |= JN_ARB_TODO;
            continue;
        }
        l->state &= ~JN_ARB_LOOSE;
        l->parent = 0;
        jn_arb_q_enqueue(&anchors, l);
        jn_arb_catch(&anchors);
    }
    if (jn_stats_on) {
        __atomic_add_fetch(&jn_stat_arb_repairs, 1, __ATOMIC_RELAXED);
        __atomic_add_fetch(&jn_stat_arb_repair_nodes, loose.n, __ATOMIC_RELAXED);
        if (loose.n > __atomic_load_n(&jn_stat_arb_repair_max, __ATOMIC_RELAXED)) {
            __atomic_store_n(&jn_stat_arb_repair_max_cls, jn_arb_cls(JN_ARB_OBJ(root->obj)), __ATOMIC_RELAXED);
            __atomic_store_n(&jn_stat_arb_repair_max, loose.n, __ATOMIC_RELAXED);
        }
    }
    size_t w = 0;
    for (size_t i = 0; i < loose.n; i++) {
        JnArbNode* l = loose.items[i];
        if (l->state & JN_ARB_LOOSE) {
            loose.items[w++] = l;
            continue;
        }
        if (l->state & JN_ARB_TODO) {
            l->state &= ~JN_ARB_TODO;
            uint32_t* word = jn_arb_word(l);
            if (word != NULL) jn_rc_unretire(word);
        }
    }
    loose.n = w;
    if (jn_stats_on) __atomic_add_fetch(&jn_stat_arb_repair_freed, loose.n, __ATOMIC_RELAXED);
    for (size_t i = 0; i < loose.n; i++) jn_arb_trace("repair-dead", loose.items[i], root);
    /* Keep all endpoints mapped while clearing the dying objects' slots. */
    for (size_t i = 0; i < loose.n; i++) {
        JnArbNode* l = loose.items[i];
        jn_arb_clear_slots(l, jn_rc_of(JN_ARB_OBJ(l->obj)));
        l->state = JN_ARB_DEAD | JN_ARB_GONE | (l->state & JN_ARB_SLOW);
    }
    for (size_t i = 0; i < loose.n; i++) {
        JnArbNode* l = loose.items[i];
        jn_arb_detach(l);
        void* obj = JN_ARB_OBJ(l->obj);
        JnRcInfo* info = jn_rc_of(obj);
        jn_arb_unmap_known(l, info);
        jn_arb_defer_dead(obj, info);
        if (!(l->state & JN_ARB_SLOW)) {
            if (jn_arb_local_repair) jn_arb_retire_node(l);
            else jn_arb_node_free(l);
        }
    }
    if (loose.items != loose.small) free(loose.items);
    if (anchors.items != anchors.small) free(anchors.items);
}

static void jn_arb_slow_all(void) {
    jn_arb_process(0);
}

static void jn_arb_process(int limited) {
    // Only workers with a sealed root snapshot can reclaim a component.
    if (limited && (!jn_recon_active || __atomic_load_n(&jn_arb_slow_busy, __ATOMIC_RELAXED))) return;
    jn_arb_slow_flush();
    if (jn_arb_read_depth != 0 || jn_arb_writing) return;
    jn_arb_forget_flush();
    while (__atomic_load_n(&jn_arb_slow_n, __ATOMIC_ACQUIRE) != 0
           && !__atomic_load_n(&jn_arb_slow_busy, __ATOMIC_RELAXED)
           && !__atomic_exchange_n(&jn_arb_slow_busy, 1, __ATOMIC_ACQUIRE)) {
        jn_arb_slow_batches(limited);
        __atomic_store_n(&jn_arb_slow_busy, 0, __ATOMIC_SEQ_CST);
        if (limited) return;
    }
}

// Never block while growing a repair's lock set. Fall back before editing the graph.
#define JN_ARB_LOCAL_MAX 512
// shortcut: JN_ARB_LOCAL_LIMIT env knob (default 16, max 512) is for tuning; fix the default once measured.
static size_t jn_arb_local_limit = 16;
__attribute__((constructor)) static void jn_arb_local_limit_init(void) {
    const char* env = getenv("JN_ARB_LOCAL_LIMIT");
    int v = env ? atoi(env) : 0;
    if (v > 0) jn_arb_local_limit = v < JN_ARB_LOCAL_MAX ? (size_t)v : JN_ARB_LOCAL_MAX;
}
static int jn_arb_local_lock(JnArbNode** nodes, size_t* count, JnArbNode* node) {
    // One-based lock index stays valid until the entire reservation is released.
    for (size_t i = 0; i < *count; i++) if (nodes[i] == node) return (int)i + 1;
    if (*count == jn_arb_local_limit || !jn_arb_node_trylock(node)) return 0;
    nodes[(*count)++] = node;
    return (int)*count;
}

// Keep detached sources private until all readers of the old mappings
// have quiesced. Destructors may reenter the graph, so drain afterwards.
static __thread struct { JnArbNode* node; JnRcInfo* info; } jn_arb_sources[JN_RECON_CHUNK];
static __thread size_t jn_arb_sources_n;

static void jn_arb_finish_sources(void) {
    if (!jn_arb_sources_n) return;
    if (jn_stats_on) __atomic_add_fetch(&jn_stat_arb_local, jn_arb_sources_n, __ATOMIC_RELAXED);
    while (jn_arb_sources_n) {
        JnArbNode* root = jn_arb_sources[--jn_arb_sources_n].node;
        jn_arb_defer_dead(JN_ARB_OBJ(root->obj), jn_arb_sources[jn_arb_sources_n].info);
        jn_arb_retire_node(root);
    }
    jn_arb_reclaim_unmapped();
    jn_arb_drain();
}

// No incoming edges means no cycle through this source. Lock only its
// direct targets. Never block on another endpoint while holding the root.
static int jn_arb_try_source_locked(JnArbNode* root, int queued) {
    if (!queued && jn_arb_sources_n == JN_RECON_CHUNK) return 0;
    JnArbNode* nodes[JN_ARB_LOCAL_MAX];
    nodes[0] = root;
    size_t count = 1;
    int handled = 0;
    for (JnArbRef* r = JN_ARB_REF(root->outgoing); r; r = JN_ARB_REF(r->next_out)) {
        JnArbNode* target = JN_ARB_NODE(r->to);
        if (!jn_arb_local_lock(nodes, &count, target) || (target->state & JN_ARB_DEAD)) goto done;
    }
    root->state &= ~JN_ARB_SLOW;
    if (jn_arb_claim(root)) {
        void* obj = JN_ARB_OBJ(root->obj);
        JnRcInfo* info = jn_rc_of(obj);
        jn_arb_local_repair = 1;
        jn_arb_clear_slots(root, info);
        root->state |= JN_ARB_DEAD | JN_ARB_GONE;
        jn_arb_detach(root);
        jn_arb_unmap_known(root, info);
        jn_arb_local_repair = 0;
        if (queued) {
            jn_arb_defer_dead(obj, info);
            jn_arb_retire_node(root);
        } else {
            jn_arb_sources[jn_arb_sources_n].node = root;
            jn_arb_sources[jn_arb_sources_n++].info = info;
        }
    }
    handled = 1;
done:
    if (jn_stats_on) __atomic_add_fetch(&jn_stat_arb_source_targets, count - 1, __ATOMIC_RELAXED);
    while (count > 1) jn_arb_node_unlock(nodes[--count]);
    return handled;
}

static int jn_arb_try_component(JnArbNode* root) {
    JnArbNode* nodes[JN_ARB_LOCAL_MAX];
    size_t count = 0;
    int handled = 0, why = 0;
    if (!jn_arb_local_lock(nodes, &count, root)) goto done;
    if (root->state & JN_ARB_DEAD) {
        // The slow pin kept this unmapped node alive. Retire after the reader grace period.
        if (root->state & JN_ARB_GONE) {
            root->state &= ~JN_ARB_SLOW;
            jn_arb_retire_node(root);
            handled = 1;
        }
        why = 2;
        goto done;
    }
    if (root->parent || jn_arb_rc(root)) {
        root->state &= ~JN_ARB_SLOW;
        handled = 1;
        goto done;
    }
    // A source with no incoming edge cannot belong to a cycle. Claim
    // just that source and queue any newly orphaned children. This also
    // handles short-lived owners pointing into a huge shared component.
    if (!root->incoming) {
        // Outside a sealed snapshot claim_zero can only enqueue, never reclaim.
        if (!jn_recon_active) {
            root->state &= ~JN_ARB_SLOW;
            jn_arb_claim(root);
            handled = 1;
            goto done;
        }
        handled = jn_arb_try_source_locked(root, 1);
        why = 4;
        goto done;
    }
    // Only the parent tree can become loose. Lock its incident edges and
    // the ancestor chains that adoption may rerank, including external parents.
    JnArbNode* tree[JN_ARB_LOCAL_MAX];
    tree[0] = root;
    size_t tree_n = 1;
    uint64_t verified = 0;
    why = 1;
    for (size_t i = 0; i < tree_n; i++) {
        JnArbNode* v = tree[i];
        if (v->nrefs > jn_arb_local_limit) goto done;
        for (JnArbRef* r = JN_ARB_REF(v->incoming); r; r = JN_ARB_REF(r->next_in)) {
            // Tree insertion already locked this parent and its entire path to root.
            if (r->from == v->parent) continue;
            JnArbNode* from = JN_ARB_NODE(r->from);
            uint64_t path = 0;
            for (size_t depth = 0; from && from != root; depth++) {
                if (depth == jn_arb_local_limit) goto done;
                int slot = jn_arb_local_lock(nodes, &count, from);
                if (!slot) { why = count == jn_arb_local_limit; goto done; }
                // Only complete paths are reusable. All their parent links remain locked.
                uint64_t bit = slot <= 64 ? UINT64_C(1) << (slot - 1) : 0;
                if (verified & bit) break;
                path |= bit;
                from = JN_ARB_NODE(from->parent);
            }
            verified |= path;
        }
        for (JnArbRef* r = JN_ARB_REF(v->outgoing); r; r = JN_ARB_REF(r->next_out)) {
            JnArbNode* to = JN_ARB_NODE(r->to);
            if (!jn_arb_local_lock(nodes, &count, to)) { why = count == jn_arb_local_limit; goto done; }
            if (JN_ARB_NODE(to->parent) == v) {
                if (tree_n == jn_arb_local_limit) goto done;
                tree[tree_n++] = to;
            }
        }
    }
    why = 3;
    for (size_t i = 0; i < count; i++) {
        if ((nodes[i]->state & (JN_ARB_DEAD | JN_ARB_LOOSE | JN_ARB_QUEUED))
                || nodes[i]->rank >= JN_ARB_RANK_LIMIT - JN_ARB_LOCAL_MAX) goto done;
    }
    root->state &= ~JN_ARB_SLOW;
    jn_arb_local_repair = 1;
    jn_arb_repair(root);
    jn_arb_local_repair = 0;
    handled = 1;
done:
    if (jn_stats_on) {
        __atomic_add_fetch(&jn_stat_arb_components, 1, __ATOMIC_RELAXED);
        __atomic_add_fetch(&jn_stat_arb_component_nodes, count, __ATOMIC_RELAXED);
        if (!handled) __atomic_add_fetch(&jn_stat_arb_fail[why], 1, __ATOMIC_RELAXED);
    }
    while (count) jn_arb_node_unlock(nodes[--count]);
    return handled;
}

static void jn_arb_slow_batches(int limited) {
    JnArbNode* slice[JN_ARB_SLOW_LOCAL];
    for (;;) {
        jn_mutex_lock(&jn_arb_slow_lock);
        JnArbNode** batch = jn_arb_slow;
        size_t n = __atomic_load_n(&jn_arb_slow_n, __ATOMIC_RELAXED);
        if (n == 0) {
            jn_mutex_unlock(&jn_arb_slow_lock);
            return;
        }
        // Oldest first so newly orphaned children cannot starve earlier roots.
        size_t take = n < JN_ARB_SLOW_LOCAL ? n : JN_ARB_SLOW_LOCAL;
        size_t first = jn_arb_slow_cap - jn_arb_slow_head;
        if (first > take) first = take;
        memcpy(slice, batch + jn_arb_slow_head, first * sizeof(*slice));
        if (first < take) memcpy(slice + first, batch, (take - first) * sizeof(*slice));
        jn_arb_slow_head = (jn_arb_slow_head + take) % jn_arb_slow_cap;
        __atomic_store_n(&jn_arb_slow_n, n - take, __ATOMIC_RELEASE);
        batch = slice;
        n = take;
        jn_mutex_unlock(&jn_arb_slow_lock);
        // Keep a read reservation until all local locks are released.
        // The slow queue is single-consumer. Compact unresolved entries
        // in place and keep their SLOW pins until the writer takes over.
        size_t pending = 0;
        size_t dead_before = jn_arb_dead_n;
        jn_arb_read_enter();
        for (size_t i = 0; i < n; i++) {
            if (!jn_arb_try_component(batch[i])) batch[pending++] = batch[i];
        }
        if (jn_stats_on) {
            __atomic_add_fetch(&jn_stat_arb_local, n - pending, __ATOMIC_RELAXED);
            __atomic_add_fetch(&jn_stat_arb_global, pending, __ATOMIC_RELAXED);
        }
        n = pending;
        // Delay callbacks and object reuse until pre-existing readers
        // have left. A fallback writer below supplies the same barrier.
        jn_arb_read_leave();
        if (!n && (jn_arb_dead_n != dead_before || jn_arb_retired_n >= JN_ARB_RETIRE_BATCH)) {
            jn_arb_reclaim_unmapped();
        }
        while (n != 0) {
            // JN_ARB_SLOW pins the remaining entries. Let blocked readers
            // proceed between groups, never in the middle of one repair.
            jn_arb_write_enter();
            do {
                JnArbNode* node = batch[--n];
                node->state &= ~JN_ARB_SLOW;
                if (node->state & JN_ARB_DEAD) {
                    if (node->state & JN_ARB_GONE) jn_arb_node_free(node);
                } else {
                    jn_arb_repair(node);
                }
            } while (n != 0 && !__atomic_load_n(&jn_arb_gate_waiters, __ATOMIC_RELAXED));
            jn_arb_free_retired_locked();
            jn_arb_write_exit();
            if (n != 0) jn_yield();
        }
        jn_arb_drain();
        // A repair may have orphaned less than a full thread-local batch.
        // Publish it before testing the queue again, including on exit.
        jn_arb_slow_flush();
        if (limited) return;
    }
}

#define JN_ARB_SEEN 16u

static void jn_arb_rebalance(void) {
    JnArbList list = {0};
    __atomic_store_n(&jn_arb_birth_rank, 0, __ATOMIC_RELAXED);
    uint64_t nodes_end = __atomic_load_n(&jn_arb_node_pool.bump, __ATOMIC_ACQUIRE);
    for (uint64_t i = 1; i < nodes_end; i++) {
        // Free cells can reside on decommitted pages even with the graph
        // writer held. Live nodes retain their own claim after this probe.
        jn_pool_claim(&jn_arb_node_pool, i, 1);
        JnArbNode* n = JN_ARB_NODE((jn_ref_t)i);
        int root = n->obj != 0 && !(n->state & JN_ARB_DEAD) && !n->parent;
        jn_pool_unclaim(&jn_arb_node_pool, i, 1);
        if (!root) continue;
        n->rank = 0;
        n->state |= JN_ARB_SEEN;
        jn_arb_list_add(&list, n);
    }
    for (size_t cursor = 0; cursor < list.n; cursor++) {
        JnArbNode* parent = list.items[cursor];
        for (JnArbRef* ref = JN_ARB_REF(parent->outgoing); ref != NULL; ref = JN_ARB_REF(ref->next_out)) {
            JnArbNode* child = JN_ARB_NODE(ref->to);
            if (JN_ARB_NODE(child->parent) != parent || (child->state & (JN_ARB_SEEN | JN_ARB_DEAD))) continue;
            child->rank = parent->rank + 1;
            child->state |= JN_ARB_SEEN;
            jn_arb_list_add(&list, child);
        }
    }
    for (size_t i = 0; i < list.n; i++) list.items[i]->state &= ~JN_ARB_SEEN;
    free(list.items);
}

static void jn_arb_static_release(void* p, JnRcRef* ref) {
    jn_arb_read_enter();
    int release = 0;
    if (jn_arb_find_known(p, ref->info) == NULL) {
        release = jn_rc_claim_zero(p, ref->word);
        if (release && jn_arb_find_known(p, ref->info) != NULL) {
            jn_rc_unretire(ref->word);
            release = 0;
        }
    }
    if (release) jn_arb_defer_dead(p, ref->info);
    jn_arb_read_exit();
}

static void jn_arb_thread_exit(void) {
    // Destruction may populate both TLS queues after the initial flush.
    // Publish remaining work even if another thread owns the slow queue.
    do {
        jn_arb_slow_all();
        jn_arb_drain();
        jn_arb_forget_flush();
        jn_arb_slow_flush();
    } while (jn_arb_dead_n || jn_arb_forgets_n);
    jn_arb_free_retired();
    free(jn_arb_retired);
    jn_arb_retired = NULL;
    jn_arb_retired_n = 0;
    jn_arb_retired_cap = 0;
    jn_arb_slab_thread_exit();
    free(jn_arb_dead);
    jn_arb_dead = NULL;
    jn_arb_dead_n = 0;
    jn_arb_dead_cap = 0;
}
