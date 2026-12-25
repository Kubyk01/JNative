/* Stores into long-lived objects.
 *
 * What a long-lived object refers to is counted, but not by the stores. The first store into an object in a
 * round notes the references it held until then, and those are the counted ones. It also sets the bit of the
 * round in the header. From then on a store into the object is only a store. The next round compares the
 * object with the note, so whatever came and went in between costs nothing.
 *
 * There are two such bits, used in turns, because the threads do not take their snapshots at the same time.
 * With its snapshot a thread hands over its notes and changes to the other bit. An object that still has the
 * old bit then has not been compared yet. What it refers to has to be counted before anybody changes it, by
 * the round or by the thread that wants to store, whoever comes first. A thread that has not taken its
 * snapshot is content with either bit: what it stores is shaded, and counted in the next round if somebody
 * has already noted the object for that one.
 *
 * An object that becomes long-lived has the bit at once and no note: nothing it refers to is counted yet.
 *
 * Large arrays would be too much to copy. They count with each store (jn_store_acquire, jn_store_release)
 * unless they have a bit since they became long-lived. So do static fields and what has no count itself.
 */
#define JN_LOG_ROOM    4092     /* words for notes in a chunk */
#define JN_LOG_LARGEST 256      /* references of an object that gets a note */
#define JN_LOG_SPARE   64       /* chunks kept for the next round */

typedef struct JnLogChunk {
    struct JnLogChunk* next;
    uint32_t           used, room;
    uint32_t           notes[];     /* for each object: itself, how many references, the references */
} JnLogChunk;

static __thread JnLogChunk* jn_log;
static JnLogChunk*          jn_log_given[2];    /* by jn_log_turn */
static JnLogChunk*          jn_log_spare;
static size_t               jn_log_spare_n;
static jn_mutex_t           jn_log_lock = JN_MUTEX_INITIALIZER;

static inline int jn_log_turn(uint64_t epoch) {
    return jn_log_bit(epoch) == JN_RC_LOG_B;
}

// Before its owner changes to the other bit, or when it ends.
static void jn_log_give(JnHoldThread* t) {
    JnLogChunk* mine = *t->log_pp;
    if (mine == NULL) return;
    *t->log_pp = NULL;
    JnLogChunk* last = mine;
    while (last->next != NULL) last = last->next;
    JnLogChunk** given = &jn_log_given[jn_log_turn(__atomic_load_n(&t->acked, __ATOMIC_RELAXED))];
    jn_mutex_lock(&jn_log_lock);
    last->next = *given;
    *given = mine;
    jn_mutex_unlock(&jn_log_lock);
}

JN_SLOW __attribute__((cold,noinline)) JnLogChunk* jn_log_grow(size_t words) {
    size_t room = words > JN_LOG_ROOM ? words : JN_LOG_ROOM;
    JnLogChunk* c = NULL;
    if (room == JN_LOG_ROOM) {
        jn_mutex_lock(&jn_log_lock);
        c = jn_log_spare;
        if (c != NULL) {
            jn_log_spare = c->next;
            jn_log_spare_n--;
        }
        jn_mutex_unlock(&jn_log_lock);
    }
    if (c == NULL) {
        c = (JnLogChunk*)malloc(sizeof(JnLogChunk) + room * sizeof(uint32_t));
        if (c == NULL) {
            fprintf(stderr, "jnative: out of memory noting a long-lived object\n");
            abort();
        }
        c->room = (uint32_t)room;
    }
    c->used = 0;
    c->next = jn_log;
    jn_log = c;
    __atomic_store_n(&jn_log_any, 1, __ATOMIC_RELAXED);
    return c;
}

static inline int32_t jn_log_slots(void* o, const JnRcInfo* info) {
    if (info->flags & JN_RC_HOLDS_REFS) return *(int32_t*)((char*)o + JAVA_ARR_LENGTH_OFFSET);
    return (info->flags & JN_RC_IS_ARRAY) || info->fields == NULL ? 0 : info->fields[0];
}

static inline jn_ref_t jn_log_slot(void* o, const JnRcInfo* info, int32_t i) {
    void* slot = info->flags & JN_RC_HOLDS_REFS ? (void*)&jn_arr_slots(o)[i] : (void*)((char*)o + info->fields[i + 1]);
    return __atomic_load_n((jn_ref_t*)slot, __ATOMIC_ACQUIRE);
}

// The reference if it is one that counts, or 0.
static inline jn_ref_t jn_log_counts(void* self, jn_ref_t r) {
    void* v = jn_decode(r);
    return r != 0 && v != self && (__atomic_load_n(jn_obj_rc_word(v), __ATOMIC_RELAXED) & (JN_RC_COUNT | JN_RC_ZCT)) ? r : 0;
}

// Nobody needs to shade the object: this only takes back an earlier count.
static void jn_log_dec(jn_ref_t r) {
    void* v = jn_decode(r);
    if (__builtin_expect(jn_birth != NULL, 0)) {
        JnRcRef ref;
        if (jn_rc_get(v, &ref)) jn_rc_dec_unshaded(v, &ref);
        return;
    }
    uint32_t* word = jn_obj_rc_word(v);
    uint32_t w = __atomic_load_n(word, __ATOMIC_RELAXED);
    for (;;) {
        if (!(w & JN_RC_COUNT) || (w & (JN_RC_IMMORTAL | JN_RC_PRIVATE | JN_RC_RETIRED))) return;
        uint32_t next = w - 1;
        // Counted and used again since the last round: the cycle search can wait.
        if (next & JN_RC_COUNT) next |= JN_RC_TOUCHED;
        int candidate = !(w & JN_RC_ZCT) && (!(next & JN_RC_COUNT)
            || ((w & JN_RC_CYCLIC) && (jn_rc_info(jn_obj_class(v))->flags & JN_RC_ARB)));
        if (candidate) next |= JN_RC_ZCT;
        if (__atomic_compare_exchange_n(word, &w, next, 1, __ATOMIC_SEQ_CST, __ATOMIC_RELAXED)) {
            if (candidate) jn_zct_append(v);
            return;
        }
    }
}

/* Whether a store into the object, which is not young, takes no count. Notes it if that is still to be done.
 * w is its header. */
JN_SLOW JN_REF_SLOW int jn_log_ready(void* self, uint32_t w) {
    // Objects without a count and dying ones never have a bit. The round itself comes here with those.
    if (!(w & (JN_RC_COUNT | JN_RC_ZCT | JN_RC_IMMORTAL)) || (w & (JN_RC_PRIVATE | JN_RC_RETIRED))
        || !jn_obj_in_heap(self)) return 0;
    uint64_t acked = __atomic_load_n(&jn_hold_thread()->acked, __ATOMIC_RELAXED);
    uint32_t own = jn_log_bit(acked);
    uint32_t* word = jn_obj_rc_word(self);
    for (;;) {
        uint32_t pending = w & JN_RC_LOGS & ~own;
        if ((w & own) || (pending && (acked & 1))) return 1;
        const JnRcInfo* info = jn_rc_info(jn_obj_class(self));
        int32_t n = jn_log_slots(self, info);
        if (n > JN_LOG_LARGEST && !pending) return 0;
        JnLogChunk* c = jn_log;
        if (c == NULL || c->room - c->used < (uint32_t)n + 2) c = jn_log_grow((size_t)n + 2);
        uint32_t* note = c->notes + c->used;
        for (int32_t i = 0; i < n; i++) note[2 + i] = jn_log_counts(self, jn_log_slot(self, info, i));
        if (pending) for (int32_t i = 0; i < n; i++) if (note[2 + i]) jn_edge_inc(jn_decode(note[2 + i]));
        do {
            if (__atomic_compare_exchange_n(word, &w, (w & ~JN_RC_LOGS) | own, 1, __ATOMIC_SEQ_CST, __ATOMIC_ACQUIRE)) {
                note[0] = jn_encode(self);
                note[1] = (uint32_t)n;
                c->used += (uint32_t)n + 2;
                JN_STAT_INC(jn_stat_log_notes);
                if (pending) JN_STAT_INC(jn_stat_log_helped);
                return 1;
            }
        } while ((w & JN_RC_LOGS) == pending);
        // Somebody else was faster.
        if (pending) for (int32_t i = 0; i < n; i++) if (note[2 + i]) jn_log_dec(note[2 + i]);
    }
}

// Counts what the object refers to as of the snapshots, and takes back what is in its note, if there is one.
static void jn_log_settle(void* p, const uint32_t* was, uint32_t old) {
    static jn_ref_t* now;
    static size_t room;
    uint32_t* word = jn_obj_rc_word(p);
    uint32_t w = __atomic_load_n(word, __ATOMIC_ACQUIRE);
    const JnRcInfo* info = jn_rc_info(jn_obj_class(p));
    int32_t n = jn_log_slots(p, info);
    if (w & old) {
        if ((size_t)n > room) {
            free(now);
            room = (size_t)n < 1024 ? 1024 : (size_t)n;
            now = (jn_ref_t*)malloc(room * sizeof(jn_ref_t));
            if (now == NULL) {
                fprintf(stderr, "jnative: out of memory counting the references of an object\n");
                abort();
            }
        }
        for (int32_t i = 0; i < n; i++) {
            jn_ref_t r = jn_log_slot(p, info, i);
            if (r != (was ? was[i] : 0)) {
                r = jn_log_counts(p, r);
                if (r != 0) jn_edge_inc(jn_decode(r));
            }
            now[i] = r;
        }
        // Nobody has changed the object since the snapshots if the old bit is still there now.
        while (w & old) {
            if (!__atomic_compare_exchange_n(word, &w, w & ~old, 1, __ATOMIC_SEQ_CST, __ATOMIC_ACQUIRE)) continue;
            for (int32_t i = 0; was != NULL && i < n; i++) if (was[i] != 0 && was[i] != now[i]) jn_log_dec(was[i]);
            return;
        }
        for (int32_t i = 0; i < n; i++) if (now[i] != 0 && now[i] != (was ? was[i] : 0)) jn_log_dec(now[i]);
    }
    // A thread was faster and has counted all references.
    for (int32_t i = 0; was != NULL && i < n; i++) if (was[i] != 0) jn_log_dec(was[i]);
}

// Once all snapshots of a round are there. The fresh objects have become long-lived in the last round.
static void jn_log_round(void** fresh, size_t fresh_n) {
    uint64_t epoch = __atomic_load_n(&jn_epoch, __ATOMIC_RELAXED);
    uint32_t old = JN_RC_LOGS & ~jn_log_bit(epoch);
    size_t from = jn_zct_n;
    for (size_t i = 0; i < fresh_n; i++) {
        if (i + 8 < fresh_n) JN_PREFETCHW(fresh[i + 8]);
        jn_log_settle(fresh[i], NULL, old);
    }
    jn_mutex_lock(&jn_log_lock);
    JnLogChunk* c = jn_log_given[!jn_log_turn(epoch)];
    jn_log_given[!jn_log_turn(epoch)] = NULL;
    jn_mutex_unlock(&jn_log_lock);
    while (c != NULL) {
        for (uint32_t at = 0; at < c->used;) {
            const uint32_t* note = c->notes + at;
            at += note[1] + 2;
            if (at < c->used) JN_PREFETCHW(jn_decode(c->notes[at]));
            jn_log_settle(jn_decode(note[0]), note + 2, old);
        }
        JnLogChunk* next = c->next;
        jn_mutex_lock(&jn_log_lock);
        int keep = c->room == JN_LOG_ROOM && jn_log_spare_n < JN_LOG_SPARE;
        if (keep) {
            c->next = jn_log_spare;
            jn_log_spare = c;
            jn_log_spare_n++;
        }
        jn_mutex_unlock(&jn_log_lock);
        if (!keep) free(c);
        c = next;
    }
    // Everything is counted as of the snapshots, so this round can decide about these.
    jn_mutex_lock(&jn_orphan_lock);
    jn_sealed_add(fresh, fresh_n);
    jn_sealed_add(jn_zct + from, jn_zct_n - from);
    jn_mutex_unlock(&jn_orphan_lock);
    jn_zct_n = from;
}
