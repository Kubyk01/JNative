/* Young objects.
 *
 * Every object starts out young. Only references from long-lived objects and static fields to it are
 * counted. Every round traces the living young objects from the root snapshots and the counted ones,
 * and frees all others. What lives through many rounds becomes long-lived and is counted (log.c). Too early
 * would be expensive: a dead long-lived object keeps everything it refers to until it is found, and
 * that would then grow old as well.
 *
 * Nobody is stopped. A round first tells all threads that it looks for the living, and asks for the
 * snapshots only once each of them knows. From then until everything alive is found, whoever takes a
 * reference out of an object or stores one shades it (jn_young_shade): the removed one because a thread
 * that already took its snapshot may have read it, the stored one because the object it goes into may
 * belong to the next round, which nobody looks at now.
 *
 * Which objects a round looks at: see blocks.c. Those that do not fit into a block are kept in lists
 * and marked in their header (JN_RC_LISTED).
 */
#define JN_YOUNG_AGES 16
#define JN_YOUNG_KEEP 16384         /* with more survivors than that, they move earlier */
static JnCcList jn_young_list[JN_YOUNG_AGES];   /* by the number of rounds they have lived through */
static JnCcList jn_young_moving;    /* long-lived since the last round */
static JnCcList jn_young_work;
static JnCcList jn_young_marked;    /* listed ones */
static JnCcList jn_young_held;      /* long-lived objects that young ones refer to */
static JnCcList jn_young_dead;      /* those that need more than a free cell, and listed ones */
static JnCcList jn_young_weak;
static unsigned jn_young_limit = JN_YOUNG_AGES - 1;

static size_t jn_block_from(size_t b) {
    size_t end = (__atomic_load_n(&jn_heap_bump, __ATOMIC_ACQUIRE) - jn_obj_lo) >> JN_OBJ_BLOCK_SHIFT;
    while (b < end) {
        if (b % JN_CHUNK_BLOCK_N == 0
            && __atomic_load_n(&jn_chunk_cls[b / JN_CHUNK_BLOCK_N], __ATOMIC_ACQUIRE) != JN_CHUNK_BLOCKS) {
            b += JN_CHUNK_BLOCK_N;
            continue;
        }
        if (__atomic_load_n(&jn_block_info[b].cls, __ATOMIC_ACQUIRE) != 0) return b;
        b++;
    }
    return SIZE_MAX;
}
#define JN_EACH_BLOCK(b) for (size_t b = jn_block_from(0); b != SIZE_MAX; b = jn_block_from(b + 1))

// Removes the lowest cell from the word and returns its address.
static inline void* jn_block_cell(size_t b, unsigned i, uint64_t* cells) {
    uintptr_t at = (uintptr_t)__builtin_ctzll(*cells) << 4;
    *cells &= *cells - 1;
    return (void*)(jn_obj_lo + ((uintptr_t)b << JN_OBJ_BLOCK_SHIFT) + (uintptr_t)i * 1024 + at);
}

static void jn_young_mark(void* ctx, void* v) {
    (void)ctx;
    if (!jn_obj_in_heap(v)) return;
    // Windows commits bitmap pages only for blocks. Listed objects carry their mark in the header.
    int block = jn_in_block(v);
    if (block && jn_marked(v)) return;
    uint32_t w = __atomic_load_n(jn_obj_rc_word(v), __ATOMIC_ACQUIRE);
    if (jn_is_young(w)) {
        if (!jn_young_claim(v, w)) return;
        __builtin_prefetch((char*)v + 64);
        jn_cc_list_push(&jn_young_work, v);
    } else if (!(w & (JN_RC_PRIVATE | JN_RC_IMMORTAL))) {
        if (block) jn_mark(v);
        jn_cc_list_push(&jn_young_held, v);
    }
}

// A word on a stack can lead to any cell, also to a free one that still looks like an object.
static void jn_young_root(void* p) {
    if (!jn_obj_in_heap(p)) return;
    uintptr_t a = (uintptr_t)p;
    uint8_t cls = __atomic_load_n(&jn_chunk_cls[(a - jn_obj_lo) / JN_HEAP_CHUNK], __ATOMIC_ACQUIRE);
    if (cls == JN_CHUNK_BLOCKS) {
        if (jn_blocks[jn_obj_block_of(a)].young[jn_cell_word(a)] & jn_cell_bit(a)) jn_young_mark(NULL, p);
    } else if (cls == JN_CHUNK_LARGE) {
        p = (char*)p + JN_LARGE_HDR;
        if (jn_is_young(__atomic_load_n(jn_obj_rc_word(p), __ATOMIC_ACQUIRE))) jn_young_mark(NULL, p);
    }
}

static void jn_young_trace(void) {
    while (jn_young_work.n != 0) {
        void* p = jn_young_work.items[--jn_young_work.n];
        if (__atomic_load_n(jn_obj_rc_word(p), __ATOMIC_RELAXED) & JN_RC_LISTED) jn_cc_list_push(&jn_young_marked, p);
        jn_each_ref(p, jn_young_mark, NULL);
    }
}

static void jn_young_take(void* v) {
    // Whoever shaded a young object has marked it. It may have become long-lived since then.
    int young = jn_is_young(__atomic_load_n(jn_obj_rc_word(v), __ATOMIC_ACQUIRE));
    jn_cc_list_push(young ? &jn_young_work : &jn_young_held, v);
}

// Takes everything up to the given place.
static void jn_young_take_shaded(size_t end) {
    for (; jn_shade_taken < end && jn_shade_taken < JN_SHADE_PLACES; jn_shade_taken++) {
        jn_ref_t* place = &jn_shade_places[jn_shade_taken];
        jn_ref_t r;
        for (unsigned i = 0; (r = __atomic_load_n(place, __ATOMIC_ACQUIRE)) == 0; i++) jn_spin_pause(i);
        __atomic_store_n(place, 0, __ATOMIC_RELAXED);
        if (r != JN_SHADE_NOTHING) jn_young_take(jn_decode(r));
    }
    for (unsigned i = 0; jn_shade_taken < end; i++) {
        jn_mutex_lock(&jn_shade_more_lock);
        size_t n = jn_shade_more_n;
        for (size_t k = 0; k < n; k++) if (jn_shade_more[k] != NULL) jn_young_take(jn_shade_more[k]);
        jn_shade_more_n = 0;
        jn_mutex_unlock(&jn_shade_more_lock);
        jn_shade_taken += n;
        if (n == 0) jn_spin_pause(i);
    }
}

// The program goes on shading, so a few turns are enough: closing takes the rest.
static void jn_young_catch_up(void) {
    for (int turn = 0; turn < 4; turn++) {
        size_t end = __atomic_load_n(&jn_shade_n, __ATOMIC_SEQ_CST);
        if (end == jn_shade_taken) return;
        jn_young_take_shaded(end);
        jn_young_trace();
    }
}

// From here on it is long-lived. The next round counts what it refers to: see log.c.
static void jn_young_promote(void* p) {
    uint32_t* word = jn_obj_rc_word(p);
    uint32_t bit = jn_log_bit(__atomic_load_n(&jn_epoch, __ATOMIC_RELAXED));
    uint32_t w = __atomic_load_n(word, __ATOMIC_RELAXED);
    while (!__atomic_compare_exchange_n(word, &w,
            (w & (JN_RC_CYCLIC | JN_RC_IMMORTAL | JN_RC_COUNT)) | JN_RC_ZCT | JN_RC_INCD | bit, 1,
            __ATOMIC_SEQ_CST, __ATOMIC_RELAXED)) {}
    jn_cc_list_push(&jn_young_moving, p);
}

// Blocks that a thread has left before its snapshot, or that belonged to one that has ended.
static void jn_young_gather(uint64_t round) {
    JN_EACH_BLOCK(b) {
        JnBlockInfo* info = &jn_block_info[b];
        if (!__atomic_load_n(&info->stirred, __ATOMIC_RELAXED)
            || __atomic_load_n(&info->round, __ATOMIC_RELAXED) >= round) continue;
        jn_mutex_t* lock = &jn_block_lists[info->cls - 1].lock;
        jn_mutex_lock(lock);
        if (info->round < round) {
            jn_block_gather(b);
            __atomic_store_n(&info->round, round, __ATOMIC_RELAXED);
        }
        jn_mutex_unlock(lock);
    }
}

static inline int jn_young_is_counted(void* p) {
    return (__atomic_load_n(jn_obj_rc_word(p), __ATOMIC_SEQ_CST) & (JN_RC_COUNT | JN_RC_IMMORTAL)) != 0;
}

static void jn_young_mark_counted(void) {
    JN_EACH_BLOCK(b) {
        if (!jn_block_info[b].young) continue;
        JnBlock* block = &jn_blocks[b];
        for (unsigned i = 0; i < JN_WORDS; i++) {
            uint64_t cells = __atomic_load_n(&block->counted[i], __ATOMIC_ACQUIRE) & block->young[i];
            while (cells) {
                uint64_t bit = cells & -cells;
                void* p = jn_block_cell(b, i, &cells);
                if (!jn_young_is_counted(p)) {
                    // Whoever counts it now either sees that it is no longer noted or is seen here.
                    __atomic_fetch_and(&block->counted[i], ~bit, __ATOMIC_SEQ_CST);
                    if (!jn_young_is_counted(p)) continue;
                    __atomic_fetch_or(&block->counted[i], bit, __ATOMIC_SEQ_CST);
                }
                jn_young_mark(NULL, p);
            }
        }
    }
    for (int age = 0; age < JN_YOUNG_AGES; age++)
        for (size_t i = 0; i < jn_young_list[age].n; i++)
            if (jn_young_is_counted(jn_young_list[age].items[i])) jn_young_mark(NULL, jn_young_list[age].items[i]);
}

static inline uint64_t jn_block_special_dead(size_t b, unsigned i) {
    uint64_t cells = __atomic_load_n(&jn_blocks[b].special[i], __ATOMIC_ACQUIRE) & jn_blocks[b].young[i];
    return cells ? cells & ~__atomic_load_n(&jn_marks_of(b)[i], __ATOMIC_ACQUIRE) : 0;
}

static void jn_young_find_weak_one(void* p) {
    JnRcInfo* info = jn_rc_info(jn_obj_class(p));
    if ((__atomic_load_n(&info->flags, __ATOMIC_ACQUIRE) & JN_RC_HAS_WEAK) && jn_weak_known(p))
        jn_cc_list_push(&jn_young_weak, p);
}

static void jn_young_find_weak(void) {
    jn_young_weak.n = 0;
    JN_EACH_BLOCK(b) {
        if (!jn_block_info[b].young) continue;
        for (unsigned i = 0; i < JN_WORDS; i++) {
            uint64_t cells = jn_block_special_dead(b, i);
            while (cells) jn_young_find_weak_one(jn_block_cell(b, i, &cells));
        }
    }
    for (int age = 0; age < JN_YOUNG_AGES; age++)
        for (size_t i = 0; i < jn_young_list[age].n; i++)
            if (!jn_young_alive(jn_young_list[age].items[i])) jn_young_find_weak_one(jn_young_list[age].items[i]);
}

// Ends the marking. The weak references to what is dead go in the same step, or one of them could
// bring an object back.
static void jn_young_close(void) {
    uint8_t need[JN_WEAK_STRIPES] = {0};
    for (size_t i = 0; i < jn_young_weak.n; i++)
        need[jn_weak_bucket(jn_young_weak.items[i]) & (JN_WEAK_STRIPES - 1)] = 1;
    for (int s = 0; s < JN_WEAK_STRIPES; s++) if (need[s]) jn_mutex_lock(&jn_weak_locks[s]);
    jn_mutex_lock(&jn_young_lock);
    // From here on, whoever wants to shade waits for the lock.
    jn_young_take_shaded(__atomic_exchange_n(&jn_shade_n, JN_SHADE_CLOSED, __ATOMIC_SEQ_CST));
    jn_young_trace();
    __atomic_store_n(&jn_plain_mask, JN_RC_PRIVATE | JN_RC_YOUNG
        | jn_log_bit(__atomic_load_n(&jn_epoch, __ATOMIC_RELAXED)), __ATOMIC_RELAXED);
    __atomic_store_n(&jn_young_marking, 0, __ATOMIC_SEQ_CST);
    jn_mutex_unlock(&jn_young_lock);
    if (jn_stats_on) jn_stat_marking_ns[2] += (uint64_t)(jn_clock_monotonic_ns() - jn_marking_since);
    for (size_t i = 0; i < jn_young_weak.n; i++)
        if (!jn_young_alive(jn_young_weak.items[i])) jn_weak_clear_locked(jn_young_weak.items[i]);
    for (int s = JN_WEAK_STRIPES - 1; s >= 0; s--) if (need[s]) jn_mutex_unlock(&jn_weak_locks[s]);
}

static void jn_young_find_dead(void) {
    jn_young_dead.n = 0;
    JN_EACH_BLOCK(b) {
        if (!jn_block_info[b].young) continue;
        for (unsigned i = 0; i < JN_WORDS; i++) {
            uint64_t cells = jn_block_special_dead(b, i);
            while (cells) jn_cc_list_push(&jn_young_dead, jn_block_cell(b, i, &cells));
        }
    }
    for (int age = 0; age < JN_YOUNG_AGES; age++) {
        JnCcList* list = &jn_young_list[age];
        size_t kept = 0;
        for (size_t i = 0; i < list->n; i++) {
            void* p = list->items[i];
            if (jn_young_alive(p)) list->items[kept++] = p;
            else jn_cc_list_push(&jn_young_dead, p);
        }
        list->n = kept;
    }
}

static void jn_young_destroyed(void* p) {
    if (jn_classes) jn_class_event(p, JN_DESTROY);
    if (jn_stats_on) jn_stats_destroyed(p);
}

// Objects of at least that age.
static inline uint64_t jn_block_aged(const JnBlock* block, unsigned i, unsigned limit) {
    uint64_t equal = ~(uint64_t)0, more = 0;
    for (int k = JN_AGE_BITS - 1; k >= 0; k--) {
        uint64_t bit = block->age[k][i];
        if (limit >> k & 1) equal &= bit;
        else more |= equal & bit, equal &= ~bit;
    }
    return equal | more;
}

// Frees the dead of one block and lets the others grow older.
static size_t jn_block_sweep(size_t b, size_t* freed) {
    JnBlock* block = &jn_blocks[b];
    JnBlockInfo* info = &jn_block_info[b];
    uint64_t* marks = jn_marks_of(b);
    const uint64_t* born = jn_newborn_of(b);
    JnBlockList* l = &jn_block_lists[info->cls - 1];
    size_t live = 0, spare = 0, dead_n = 0;
    uint64_t later = 0;
    jn_mutex_lock(&l->lock);
    // Whoever frees a cell from here on sets it again.
    __atomic_store_n(&info->stirred, 0, __ATOMIC_SEQ_CST);
    for (unsigned i = 0; i < JN_WORDS; i++) {
        uint64_t marked = marks[i], young = block->young[i];
        if (marked) marks[i] = 0;
        later |= __atomic_load_n(&born[i], __ATOMIC_RELAXED);
        if (young) {
            uint64_t left = young & marked, dead = young & ~marked;
            if (dead) {
                block->young[i] = left;
                dead_n += (size_t)__builtin_popcountll(dead);
                if (__atomic_load_n(&block->special[i], __ATOMIC_RELAXED) & dead)
                    __atomic_fetch_and(&block->special[i], ~dead, __ATOMIC_RELAXED);
                if (__atomic_load_n(&block->counted[i], __ATOMIC_RELAXED) & dead)
                    __atomic_fetch_and(&block->counted[i], ~dead, __ATOMIC_RELAXED);
                if (JN_ASAN || __builtin_expect(jn_diag, 0)) {
                    while (dead) {
                        void* p = jn_block_cell(b, i, &dead);
                        jn_young_destroyed(p);
                        jn_obj_free_slow(p);
                    }
                } else {
                    __atomic_fetch_or(&block->free[i], dead, __ATOMIC_RELEASE);
                }
            }
            uint64_t moved = left & jn_block_aged(block, i, jn_young_limit);
            if (moved) {
                left &= ~moved;
                block->young[i] = left;
                __atomic_fetch_and(&block->special[i], ~moved, __ATOMIC_RELAXED);
                __atomic_fetch_and(&block->counted[i], ~moved, __ATOMIC_RELAXED);
                while (moved) jn_young_promote(jn_block_cell(b, i, &moved));
            }
            uint64_t carry = left;
            for (int k = 0; k < JN_AGE_BITS; k++) {
                uint64_t bit = block->age[k][i] & left;
                block->age[k][i] = bit ^ carry;
                carry &= bit;
            }
            for (int k = 0; carry && k < JN_AGE_BITS; k++) block->age[k][i] |= carry;
            live += (size_t)__builtin_popcountll(left);
        }
        spare += (size_t)__builtin_popcountll(__atomic_load_n(&block->free[i], __ATOMIC_RELAXED));
    }
    info->young = live != 0;
    if (info->open || later != 0) __atomic_store_n(&info->stirred, 1, __ATOMIC_RELAXED);
    if (!info->open) {
        if (spare == info->cells) {
            jn_block_unlist(l, b);
            jn_block_unused(b);
        } else if (spare * JN_BLOCK_OFFER >= info->cells) {
            jn_block_list(l, b);
        }
    }
    jn_mutex_unlock(&l->lock);
    *freed += dead_n;
    return live;
}

static size_t jn_young_sweep(size_t* freed) {
    size_t live = 0;
    JN_EACH_BLOCK(b) if (jn_block_info[b].young || __atomic_load_n(&jn_block_info[b].stirred, __ATOMIC_RELAXED)) live += jn_block_sweep(b, freed);
    for (int age = JN_YOUNG_AGES - 1; age >= (int)jn_young_limit; age--) {
        JnCcList* list = &jn_young_list[age];
        for (size_t i = 0; i < list->n; i++) jn_young_promote(list->items[i]);
        list->n = 0;
    }
    // Everybody else is a round older. The empty list of the oldest takes the new ones.
    JnCcList empty = jn_young_list[JN_YOUNG_AGES - 1];
    memmove(&jn_young_list[1], &jn_young_list[0], (JN_YOUNG_AGES - 1) * sizeof(JnCcList));
    jn_young_list[0] = empty;
    for (int age = 0; age < JN_YOUNG_AGES; age++) live += jn_young_list[age].n;
    // Tracing also came through objects that belong to the next round.
    for (size_t i = 0; i < jn_young_marked.n; i++) {
        uint32_t* word = jn_obj_rc_word(jn_young_marked.items[i]);
        if (jn_is_young(__atomic_load_n(word, __ATOMIC_RELAXED))) __atomic_fetch_and(word, ~JN_RC_SEEN, __ATOMIC_RELAXED);
    }
    jn_young_marked.n = 0;
    if (live > JN_YOUNG_KEEP) jn_young_limit = jn_young_limit > 1 ? jn_young_limit / 2 : 1;
    else if (live < JN_YOUNG_KEEP / 2 && jn_young_limit < JN_YOUNG_AGES - 1) jn_young_limit++;
    return live;
}

// Weak slots of a dead object.
JN_SLOW __attribute__((noinline)) void jn_young_finish(void* p, JnRcInfo* info) {
    if (info->flags & JN_RC_REFERENCE) __jnative_weak_forget(p);
    for (int32_t i = 1; info->weak != NULL && i <= info->weak[0]; i++)
        __jnative_weak_store_ref((char*)p + info->weak[i], NULL);
}

static void jn_young_free_listed(void) {
    for (size_t i = 0; i < jn_young_dead.n; i++) {
        void* p = jn_young_dead.items[i];
        if (!(__atomic_load_n(jn_obj_rc_word(p), __ATOMIC_RELAXED) & JN_RC_LISTED)) continue;
        if (__builtin_expect(jn_diag, 0)) jn_young_destroyed(p);
        // A word on a stack can still lead here, and must not find a young object.
        __atomic_store_n(jn_obj_rc_word(p), 0, __ATOMIC_RELAXED);
        jn_obj_free(p);
    }
}

// Everything that a snapshot or a living young object holds.
static void jn_held_build(void) {
    static void** set;
    static size_t room;
    size_t n = jn_round_roots_n + jn_young_held.n, cap = 1024;
    while (cap / 2 < n) cap *= 2;
    if (cap > room) {
        free(set);
        set = (void**)malloc(cap * sizeof(void*));
        if (set == NULL) {
            fprintf(stderr, "jnative: out of memory collecting root snapshots\n");
            abort();
        }
        room = cap;
    }
    memset(set, 0, cap * sizeof(void*));
    size_t mask = cap - 1;
    for (size_t k = 0; k < n; k++) {
        void* p;
        if (k < jn_round_roots_n) {
            p = jn_round_roots[k];
        } else {
            p = jn_root_key(jn_young_held.items[k - jn_round_roots_n]);
            if (jn_in_block(p)) jn_unmark(p);
        }
        size_t i = (size_t)jnative_mix((uintptr_t)p) & mask;
        while (set[i] != NULL && set[i] != p) i = (i + 1) & mask;
        set[i] = p;
    }
    jn_recon_mask = mask;
    jn_recon_set = set;
}

// Runs once all snapshots of a round are there and before anybody looks at its long-lived objects.
static void jn_young_round(void) {
    int active = jn_recon_active;
    jn_recon_active = 1;
    jn_young_gather(JN_ROUND_OF(__atomic_load_n(&jn_epoch, __ATOMIC_RELAXED)));
    jn_log_round(jn_young_moving.items, jn_young_moving.n);
    jn_young_moving.n = 0;
    size_t total = jn_sealed_n, old = 0, freed = 0;
    for (size_t i = 0; i < total; i++) {
        if (i + 8 < total) JN_PREFETCHW(jn_sealed[i + 8]);
        void* p = jn_sealed[i];
        uint32_t w = __atomic_load_n(jn_obj_rc_word(p), __ATOMIC_ACQUIRE);
        if (!jn_is_young(w)) jn_sealed[old++] = p;
        else if (w & JN_RC_LISTED) jn_cc_list_push(&jn_young_list[0], p);
    }
    jn_young_held.n = 0;
    for (size_t i = 0; i < jn_round_roots_n; i++) jn_young_root(jn_round_roots[i]);
    jn_young_mark_counted();
    jn_young_trace();
    jn_young_catch_up();
    jn_young_find_weak();
    jn_young_catch_up();
    jn_young_close();
    jn_young_find_dead();
    // No dead cell is reused before the cleanup of all of them is done.
    for (size_t i = 0; i < jn_young_dead.n; i++)
        jn_young_finish(jn_young_dead.items[i], jn_rc_info(jn_obj_class(jn_young_dead.items[i])));
    jn_young_free_listed();
    size_t live = jn_young_sweep(&freed);
    if (jn_stats_on) {
        __atomic_add_fetch(&jn_stat_zct_consumed, total - old, __ATOMIC_RELAXED);
        __atomic_add_fetch(&jn_stat_young_rounds, 1, __ATOMIC_RELAXED);
        __atomic_add_fetch(&jn_stat_young_freed, freed, __ATOMIC_RELAXED);
        __atomic_add_fetch(&jn_stat_young_seen, live, __ATOMIC_RELAXED);
        __atomic_add_fetch(&jn_stat_young_moved, jn_young_moving.n, __ATOMIC_RELAXED);
        __atomic_add_fetch(&jn_stat_young_old, old, __ATOMIC_RELAXED);
        __atomic_add_fetch(&jn_stat_young_roots, jn_round_roots_n, __ATOMIC_RELAXED);
    }
    __atomic_store_n(&jn_young_pending, live + jn_young_moving.n, __ATOMIC_RELEASE);
    jn_held_build();
    __atomic_store_n(&jn_sealed_n, old, __ATOMIC_RELEASE);
    __atomic_store_n(&jn_recon_next, 0, __ATOMIC_RELEASE);
    jn_recon_active = active;
}
