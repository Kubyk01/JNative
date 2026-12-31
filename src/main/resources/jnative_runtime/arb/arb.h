#ifndef JNATIVE_ARB_H
#define JNATIVE_ARB_H

#define JN_ARB_LOOSE   1u
#define JN_ARB_DEAD    2u
#define JN_ARB_QUEUED  4u
#define JN_ARB_TODO    8u
#define JN_ARB_SLOW    32u
#define JN_ARB_GONE    64u

typedef struct JnArbNode JnArbNode;

typedef struct JnArbRef {
    jn_ref_t from;
    jn_ref_t to;
    jn_ref_t next_in;
    jn_ref_t prev_in;
    jn_ref_t next_out;
    jn_ref_t prev_out;
    uint32_t n;
} JnArbRef;

typedef struct {
    size_t mask;
    JnArbRef* slots[];
} JnArbRefIndex;

struct JnArbNode {
    int64_t    rank;
    jn_ref_t   obj;
    jn_ref_t   parent;
    jn_ref_t   incoming;
    jn_ref_t   outgoing;
    jn_ref_t   incoming_index;
    uint32_t   children;
    uint32_t   nrefs;
    uint8_t    state;
    uint8_t    lock;
    uint16_t   rc_offset_plus_one;
};

_Static_assert(sizeof(JnArbNode) == 40, "JnArbNode layout");
_Static_assert(sizeof(JnArbRef) == 28, "JnArbRef layout");

#define JN_ARB_NODE(r) ((JnArbNode*)jn_pool_at(jn_arb_node_pool.base, (r), sizeof(JnArbNode)))
#define JN_ARB_REF(r)  ((JnArbRef*)jn_pool_at(jn_arb_ref_pool.base, (r), sizeof(JnArbRef)))
#define JN_ARB_IDX(r)  ((JnArbRefIndex*)jn_decode(r))
#define JN_ARB_OBJ(r)  (jn_decode(r))

#define JN_ARB_SHARD_BITS 10
#define JN_ARB_TOMB ((void*)1)

typedef struct __attribute__((aligned(64))) {
    int         lock;
    size_t      cap;
    size_t      used;
    void**      keys;
    JnArbNode** nodes;
} JnArbShard;

#define JN_ARB_READER_SLOTS 64

typedef struct __attribute__((aligned(64))) {
    int64_t n;
} JnArbReaders;

#define JN_ARB_SLOW_BATCH 4096
#define JN_ARB_SLOW_LOCAL 256

#define JN_POOL_FREE_BATCH 1024
#define JN_POOL_REFILL     4096
#define JN_POOL_MAX        ((uint64_t)1 << 32)

typedef struct JnPoolBatch {
    jn_ref_t            head;
    size_t              n;
    struct JnPoolBatch* next;
} JnPoolBatch;

typedef struct {
    uint32_t n;
    jn_ref_t next[];
} JnPoolSaved;

typedef struct {
    char*         base;
    size_t        size;
    uint64_t      bump;
    size_t        committed;
    JnPoolBatch*  batches;
    jn_mutex_t    lock;
    int           pages_on;
    uint16_t*     live;
    uint8_t*      state;
    uint8_t*      idle;
    JnPoolSaved** saved;
    jn_mutex_t*   locks;
} __attribute__((aligned(64))) JnPool;

typedef struct {
    jn_ref_t head;
    jn_ref_t split;
    size_t   n;
} JnPoolLocal;

#define JN_POOL_NEXT(p, i) (*(jn_ref_t*)((p)->base + (size_t)(i) * (p)->size))

static JnArbNode* jn_arb_find(void* obj);
static JnArbNode* jn_arb_find_known(void* obj, JnRcInfo* info);
static int jn_arb_tracked(void* p);
static void jn_arb_root_zero_locked(void* p, uint32_t* word, JnRcInfo* info);
static void jn_arb_forget(void* obj);
static int jn_arb_forget_deferred(void* obj);
static void jn_arb_forget_flush(void);
static void jn_arb_thread_exit(void);
static void jn_arb_read_enter(void);
static void jn_arb_read_exit(void);
static void jn_arb_slow_all(void);
static void jn_arb_slow_flush(void);
static void jn_arb_finish_sources(void);
static void jn_arb_progress(void);
static void jn_arb_free_retired(void);
static void jn_arb_drain(void);
static void jn_arb_slow_batches(int limited);
static void jn_arb_process(int limited);

#endif
