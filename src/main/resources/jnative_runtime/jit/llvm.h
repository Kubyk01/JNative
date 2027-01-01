/* Between the runtime and the LLVM JIT (llvm.c). */
#ifndef JNATIVE_JIT_LLVM_H
#define JNATIVE_JIT_LLVM_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Counting code calls out of the middle of a function: where a processor has such a call, no registers are saved for it. */
#if defined(__x86_64__) || defined(__aarch64__)
#define JN_COUNTING_CALL __attribute__((preserve_most))
#define JN_COUNTING_CONVENTION LLVMPreserveMostCallConv
#else
#define JN_COUNTING_CALL
#define JN_COUNTING_CONVENTION LLVMCCallConv
#endif

/* Names the runtime's loader resolves without a lookup: "jn$<hex address>", "jn$tls$<hex offset>". */
#define JN_SYMBOL_ADDRESS  "jn$"
#define JN_SYMBOL_TLS      "jn$tls$"
#define JN_SYMBOL_GUARDS   "jn$tls$guards"  /* thread-local {hits, misses}; cached code gets another place in every run */
#define JN_SYMBOL_COUNTERS "jn$counters"
#define JN_SYMBOL_LOOP     "jn_osr$"     /* each version has its own records of loops */
#define JN_SYMBOL_TARGET   "jn$to$"      /* + a function: where class tables lead for it, to compare with what they held */

/* On a global: a final static field. The value names the variable that tells when its class is initialized;
 * it is empty for a class initialized before main. */
#define JN_FINAL_FIELD     "jn-final"
#define JN_CLASS_READY     "___clinit_done"

/* Where a class keeps the number that type checks compare. */
#define JN_CLASS_NUMBER    (4 * (int)sizeof(void*))

/* Finds the table of an interface in a class that has no fixed place for it. */
#define JN_ITABLE_SEARCH   "__jnative_lookup_itable"

/* What a recorded run decided: lookups and type checks that try its classes first, and places without a poll. */
#define JN_RECORDED        "__jnative_recorded_"

/* One indirect call site in the counters: {class or function, function, calls} for the first classes of the
 * receiver, then for the functions that further classes led to, and the number of all other calls. A type check
 * is a site without functions. */
#define JN_SITE_CLASSES 5
#define JN_SITE_TARGETS (JN_SITE_CLASSES + 4)
#define JN_SITE_WORDS   (3 * JN_SITE_TARGETS + 1)

typedef struct {
    const char* caller;
    const char* callee;
    uint32_t    weight; /* samples per 10000 */
} JnEdge;

typedef struct {
    /* Unit that defines the function and its size, or 0. */
    int (*find_function)(const char* name, uint32_t* unit, uint32_t* size);
    /* Deflated (raw_size != 0) or plain bitcode of a unit. */
    const void* (*unit)(uint32_t unit, size_t* size, size_t* raw_size);
    /* file is NULL for a name that is unique in the program. */
    int (*data_address)(const char* name, const char* file, uint64_t* address);
    int (*tls_offset)(const char* name, const char* file, int64_t* offset);
    int (*has_function)(const char* name);
    /* A static (file != NULL) or hidden function that kept the calling convention of the source. */
    int (*internal_function)(const char* name, const char* file, uint64_t* address);
    /* Does a virtual call that follows these offsets from a class reach the function? */
    int (*dispatches_to)(const char* name, const int64_t* offsets, int count);
    const char* (*function_name)(uint64_t address);
    /* What size bytes at this offset of an object hold if that never changes. */
    int (*object_word)(uint64_t object, uint64_t offset, uint64_t size, uint64_t* value);
    /* The version of a function that makes objects which does not look at this class any more, or 0. */
    uint64_t (*make_for_class)(uint64_t function, uint64_t vtable);
} JnLlvmHost;

typedef struct {
    const char*        root;
    const char* const* roots;       /* a region: all these functions in one module, in this order */
    size_t             root_count;
    const void*        profile;     /* what the counting versions of the region collected */
    const JnEdge*   edges;
    size_t          edge_count;
    uint32_t        hot_weight;   /* an edge at least this heavy is worth inlining */
    uint32_t        inline_size;  /* largest hot callee, in instructions */
    int             opt_level;
    int             instrument;   /* build the counting version */
    const uint64_t* counts;       /* what the counting version collected, or NULL */
    size_t          count_words;
    int             guards;       /* count how often the guesses hit and miss */
    int             null_tests;   /* keep the tests that never found null */
    const uint8_t*  root_nulls;   /* the same for single roots, or NULL */
    int             settled;      /* initialized classes and final fields are constants: only for this run */
} JnCompile;

typedef struct {
    char*    object;
    size_t   object_size;
    char*    bodies;       /* names of all functions whose code is inside, each NUL-terminated */
    size_t   bodies_size;
    uint32_t functions;
    uint32_t instructions;
    uint32_t guards;
    size_t   count_words;  /* counters the counting version needs */
    char*    layout;       /* a counting region: which counters belong to which function */
    size_t   layout_size;
    char*    bitcode;      /* a counting region: its functions as they were read, for the final code */
    size_t   bitcode_size;
    uint32_t ms[3];        /* reading, optimizing, writing */
    char     error[240];
} JnCompiled;

/* 0 with the reason in "problem". */
int  jn_llvm_start(const JnLlvmHost* host, size_t cache_limit, char* problem, size_t problem_size);
const char* jn_llvm_cpu(void);
void jn_llvm_list_functions(uint32_t unit, void (*found)(const char* name, uint32_t unit, int is_static));
/* 1, or 0 with result->error; -1 when LLVM failed and will not work any more. */
int  jn_llvm_compile(const JnCompile* request, JnCompiled* result);
void jn_llvm_free(JnCompiled* result);

void*    jn_llvm_profile_new(void);
/* Takes the bitcode over. */
void     jn_llvm_profile_add(void* profile, const char* layout, size_t size, const uint64_t* counts,
                             size_t count_words, char* bitcode, size_t bitcode_size);
void     jn_llvm_profile_finish(void* profile);
/* Takes over what was counted before (or NULL). seconds: how long the new counters ran. */
void     jn_llvm_profile_join(void* profile, void* older, double seconds);
uint64_t jn_llvm_profile_calls(const void* profile, const char* name);
void     jn_llvm_profile_edges(const void* profile, void (*found)(void* to, const char* caller, const char* callee, uint64_t calls), void* to);
void     jn_llvm_profile_free(void* profile);
void     jn_llvm_drop_cache(void);

#ifdef __cplusplus
}
#endif
#endif
