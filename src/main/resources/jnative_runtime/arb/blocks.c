/* Blocks: where all objects up to JN_OBJ_MAX live.
 *
 * A block is 64 KB of cells of one size. Bitmaps say which cells are free, hold a young object, are
 * marked and so on: one bit per 16 bytes, and that of its first 16 bytes stands for a cell. So a round
 * frees the dead 64 at a time and never touches them.
 *
 * A thread opens one block per size, gets all its free cells at once and then uses one after the other
 * without telling anybody. The objects among them are noted in jn_newborn when it goes on to the next 64
 * (jn_cursor_note), those that got their header later than their cell right then (jn_born). The objects
 * of a thread move from there to the young ones when it takes its snapshot. Those born later are not looked
 * at in this round: they refer only to what their thread could reach at that time or later. Everything
 * noted in a block whose number is the one of the current round was born after such a snapshot.
 *
 * The lock of a size protects the list of blocks with free cells and the bitmaps of all its blocks. Only
 * freeing a single cell, noting a count and noting a special object do without it.
 */

#define JN_ROUND_OF(epoch) ((epoch) & ~(uint64_t)1)

static inline void jn_block_gather(size_t b) {
    uint64_t* born = jn_newborn_of(b);
    uint64_t any = 0;
    for (unsigned i = 0; i < JN_WORDS; i++) {
        uint64_t w = born[i];
        if (w == 0) continue;
        any |= w;
        // The round reads this without the lock.
        __atomic_store_n(&jn_blocks[b].young[i], jn_blocks[b].young[i] | w, __ATOMIC_RELEASE);
        born[i] = 0;
    }
    if (any) jn_block_info[b].young = 1;
}

static void jn_block_unlist(JnBlockList* l, size_t b) {
    JnBlockInfo* info = &jn_block_info[b];
    if (!info->listed) return;
    if (info->prev != 0) jn_block_info[info->prev - 1].next = info->next;
    else l->first = info->next;
    if (info->next != 0) jn_block_info[info->next - 1].prev = info->prev;
    info->next = info->prev = 0;
    info->listed = 0;
}

static void jn_block_list(JnBlockList* l, size_t b) {
    JnBlockInfo* info = &jn_block_info[b];
    if (info->listed) return;
    info->prev = 0;
    info->next = l->first;
    if (l->first != 0) jn_block_info[l->first - 1].prev = (uint32_t)b + 1;
    l->first = (uint32_t)b + 1;
    info->listed = 1;
}

// Blocks without a size. The one that was used last comes first: it may still be in the cache.
static jn_mutex_t jn_block_pool_lock = JN_MUTEX_INITIALIZER;
static uint32_t*  jn_block_pool;
static size_t     jn_block_pool_n, jn_block_pool_cap, jn_block_pool_low, jn_block_total;

static int jn_block_pool_grow(void) {
    if (jn_block_total + JN_CHUNK_BLOCK_N > jn_block_pool_cap) {
        size_t cap = jn_block_pool_cap == 0 ? 1024 : jn_block_pool_cap * 2;
        uint32_t* grown = (uint32_t*)realloc(jn_block_pool, cap * sizeof(uint32_t));
        if (grown == NULL) return 0;
        jn_block_pool = grown;
        jn_block_pool_cap = cap;
    }
    jn_mutex_lock(&jn_heap_lock);
    uintptr_t chunk = jn_heap_chunk_locked();
    jn_mutex_unlock(&jn_heap_lock);
    if (chunk == 0) return 0;
    size_t first = (chunk - jn_obj_lo) >> JN_OBJ_BLOCK_SHIFT;
    for (size_t i = JN_CHUNK_BLOCK_N; i-- > 0;) jn_block_pool[jn_block_pool_n++] = (uint32_t)(first + i);
    jn_block_total += JN_CHUNK_BLOCK_N;
    __atomic_store_n(&jn_chunk_cls[(chunk - jn_obj_lo) / JN_HEAP_CHUNK], (uint8_t)JN_CHUNK_BLOCKS, __ATOMIC_RELEASE);
    return 1;
}

// The caller holds the lock of the size.
static uint32_t jn_block_fresh(unsigned c) {
    jn_mutex_lock(&jn_block_pool_lock);
    uint32_t b = 0;
    if (jn_block_pool_n > 0 || jn_block_pool_grow()) {
        b = jn_block_pool[--jn_block_pool_n] + 1;
        if (jn_block_pool_n < jn_block_pool_low) jn_block_pool_low = jn_block_pool_n;
        memcpy(jn_blocks[b - 1].free, jn_cell_masks[c], sizeof(jn_cell_masks[c]));
        JnBlockInfo* info = &jn_block_info[b - 1];
        info->round = 0;
        info->gone = 0;
        info->cells = (uint32_t)(JN_OBJ_BLOCK / jn_obj_class_size(c));
        __atomic_store_n(&info->cls, (uint8_t)(c + 1), __ATOMIC_RELEASE);
    }
    jn_mutex_unlock(&jn_block_pool_lock);
    return b;
}

static void jn_block_unused(size_t b) {
    __atomic_store_n(&jn_block_info[b].cls, (uint8_t)0, __ATOMIC_RELEASE);
    jn_block_info[b].young = jn_block_info[b].stirred = 0;
    // Notes about objects that became long-lived can still be there.
    memset(jn_blocks[b].special, 0, sizeof(jn_blocks[b].special));
    memset(jn_blocks[b].counted, 0, sizeof(jn_blocks[b].counted));
    jn_mutex_lock(&jn_block_pool_lock);
    jn_block_pool[jn_block_pool_n++] = (uint32_t)b;
    jn_mutex_unlock(&jn_block_pool_lock);
}

static inline uint64_t* jn_cursor_word(JnCursor* k) {
    // The short path sees nothing while every allocation is being recorded.
    return __builtin_expect(jn_diag, 0) ? &k->hidden : &k->word;
}

static inline void jn_cursor_note(JnCursor* k) {
    uint64_t born = k->given & ~k->word;
    if (born == 0) return;
    jn_newborn[k->base >> 10] |= born;
    k->given = k->word;
}

/* The lines of the free cells that come after those now at hand: what was freed a round ago has left the nearer caches,
 * and the first write to a cell would wait for it. */
static inline void jn_cells_fetch(uintptr_t base, uint64_t cells) {
    cells |= cells >> 1;
    cells |= cells >> 2;
    cells &= 0x1111111111111111u;
    if (cells == 0x1111111111111111u) {
#pragma clang loop unroll(full)
        for (unsigned i = 0; i < 16; i++) JN_PREFETCHW(base + i * 64);
        return;
    }
    for (; cells != 0; cells &= cells - 1) JN_PREFETCHW(base + ((uintptr_t)__builtin_ctzll(cells) << 4));
}

static int jn_cursor_next(JnCursor* k, uint32_t from) {
    jn_cursor_note(k);
    const uint64_t* taken = jn_blocks[k->block - 1].taken;
    for (uint32_t i = from; i < JN_WORDS; i++) {
        if (taken[i] == 0) continue;
        k->at = i;
        k->base = jn_obj_lo + ((uintptr_t)(k->block - 1) << JN_OBJ_BLOCK_SHIFT) + (uintptr_t)i * 1024;
        *jn_cursor_word(k) = taken[i];
        k->given = k->word;
        if (from == 0) jn_cells_fetch(k->base, taken[i]);
        if (i + 1 < JN_WORDS) jn_cells_fetch(k->base + 1024, taken[i + 1]);
        return 1;
    }
    k->at = JN_WORDS;
    return 0;
}

JN_SLOW __attribute__((noinline)) int jn_block_open(unsigned c, JnHoldThread* t) {
    JnCursor* k = &jn_cursor[c];
    JnBlockList* l = &jn_block_lists[c];
    uint64_t round = JN_ROUND_OF(__atomic_load_n(&t->acked, __ATOMIC_RELAXED));
    jn_mutex_lock(&l->lock);
    if (k->block != 0) jn_block_info[k->block - 1].open = 0;
    k->block = l->first;
    if (k->block != 0) jn_block_unlist(l, k->block - 1);
    else k->block = jn_block_fresh(c);
    if (k->block == 0) {
        jn_mutex_unlock(&l->lock);
        return 0;
    }
    size_t b = k->block - 1;
    JnBlockInfo* info = &jn_block_info[b];
    info->open = 1;
    info->stirred = 1;
    if (info->round < round) {
        jn_block_gather(b);
        info->round = round;
    }
    size_t n = 0;
    for (unsigned i = 0; i < JN_WORDS; i++) {
        uint64_t* w = &jn_blocks[b].free[i];
        uint64_t got = __atomic_load_n(w, __ATOMIC_RELAXED) ? __atomic_exchange_n(w, 0, __ATOMIC_ACQUIRE) : 0;
        jn_blocks[b].taken[i] = got;
        n += (size_t)__builtin_popcountll(got);
    }
    jn_mutex_unlock(&l->lock);
    if (__atomic_add_fetch(&jn_young_fresh, n * jn_obj_class_size(c), __ATOMIC_RELAXED) >= __atomic_load_n(&jn_round_bytes, __ATOMIC_RELAXED))
        __atomic_store_n(&jn_quiet, 0, __ATOMIC_RELAXED);
    return jn_cursor_next(k, 0);
}

JN_SLOW void* jn_obj_alloc_slow(size_t size) {
    if (size == 0) size = 1;
    if (!jn_obj_ready()) return calloc(1, size);
    JnHoldThread* t = jn_hold_self;
    void* p;
    // A thread that takes no part in rounds cannot have a block.
    if (__builtin_expect(size > JN_OBJ_MAX || t == NULL, 0)) {
        p = jn_large_alloc(size);
        if (p == NULL) return NULL;
    } else {
        unsigned c = jn_obj_class_of(size);
        JnCursor* k = &jn_cursor[c];
        uint64_t* word = jn_cursor_word(k);
        if (*word == 0 && !(k->block != 0 && jn_cursor_next(k, k->at + 1)) && !jn_block_open(c, t)) return NULL;
        p = (void*)(k->base + ((uintptr_t)__builtin_ctzll(*word) << 4));
        k->given &= ~(*word & -*word);
        *word &= *word - 1;
        JN_UNPOISON(p, jn_obj_class_size(c));
        memset(p, 0, jn_obj_class_size(c));
    }
    if (__builtin_expect(jn_diag, 0)) {
        if (jn_stats_on) {
            __atomic_add_fetch(&jn_stat_obj_allocs, 1, __ATOMIC_RELAXED);
            __atomic_add_fetch(&jn_live_bytes, jn_obj_usable_size(p), __ATOMIC_RELAXED);
        }
        if (jn_sites_on) jn_site_note(p);
    }
    return p;
}

// Part of taking the snapshot of the thread the cursors belong to.
static void jn_cursors_ack(JnCursor* cursors, uint64_t round) {
    for (unsigned c = 0; c < JN_OBJ_CLASSES; c++) {
        if (cursors[c].block == 0) continue;
        jn_cursor_note(&cursors[c]);
        size_t b = cursors[c].block - 1;
        if (jn_block_info[b].round >= round) continue;
        jn_block_gather(b);
        jn_block_info[b].round = round;
    }
}

static void jn_cursors_close(void) {
    for (unsigned c = 0; c < JN_OBJ_CLASSES; c++) {
        JnCursor* k = &jn_cursor[c];
        if (k->block == 0) continue;
        JnBlock* block = &jn_blocks[k->block - 1];
        jn_cursor_note(k);
        jn_mutex_lock(&jn_block_lists[c].lock);
        if (k->at < JN_WORDS) __atomic_fetch_or(&block->free[k->at], k->word | k->hidden, __ATOMIC_RELEASE);
        for (uint32_t i = k->at + 1; i < JN_WORDS; i++)
            if (block->taken[i]) __atomic_fetch_or(&block->free[i], block->taken[i], __ATOMIC_RELEASE);
        jn_block_info[k->block - 1].open = 0;
        jn_mutex_unlock(&jn_block_lists[c].lock);
        memset(k, 0, sizeof(*k));
    }
}

// Gives back what no thread needed for a while, in whole huge pages.
static void jn_blocks_trim(void) {
    if (__atomic_load_n(&jn_obj_state, __ATOMIC_ACQUIRE) != 1) return;
    const size_t per = JN_HUGE_PAGE / JN_OBJ_BLOCK;
    jn_mutex_lock(&jn_block_pool_lock);
    size_t spare = jn_block_pool_low / per;
    jn_block_pool_low = jn_block_pool_n;
    if (spare > 0) {
        uintptr_t bump = __atomic_load_n(&jn_heap_bump, __ATOMIC_ACQUIRE);
        for (uintptr_t huge = jn_obj_lo; spare > 0 && huge + JN_HUGE_PAGE <= bump; huge += JN_HUGE_PAGE) {
            size_t first = (huge - jn_obj_lo) >> JN_OBJ_BLOCK_SHIFT, idle = 0, here = 0;
            for (uintptr_t chunk = huge; chunk < huge + JN_HUGE_PAGE; chunk += JN_HEAP_CHUNK)
                if (jn_chunk_cls[(chunk - jn_obj_lo) / JN_HEAP_CHUNK] != JN_CHUNK_BLOCKS) idle = per + 1;
            // Under this lock no block without a size can get one.
            for (size_t b = first; idle < per && b < first + per; b++) {
                if (__atomic_load_n(&jn_block_info[b].cls, __ATOMIC_ACQUIRE) != 0) break;
                here += !jn_block_info[b].gone;
                idle++;
            }
            if (idle != per || here == 0) continue;
            jn_vm_discard((void*)huge, JN_HUGE_PAGE);
            for (size_t b = first; b < first + per; b++) jn_block_info[b].gone = 1;
            spare--;
        }
    }
    jn_mutex_unlock(&jn_block_pool_lock);
}
