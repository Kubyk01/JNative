/* Between the C runtime and the C++ side of the JIT (llvm.cpp). */
#ifndef JNATIVE_JIT_LLVM_H
#define JNATIVE_JIT_LLVM_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Names the runtime's loader resolves without a lookup: "jn$<hex address>", "jn$tls$<hex offset>". */
#define JN_SYMBOL_ADDRESS  "jn$"
#define JN_SYMBOL_TLS      "jn$tls$"
#define JN_SYMBOL_GUARDS   "jn$tls$guards"  /* thread-local {hits, misses}; cached code gets another place in every run */
#define JN_SYMBOL_COUNTERS "jn$counters"
#define JN_SYMBOL_LOOP     "jn_osr$"     /* each version has its own records of loops */

/* On a global: a final static field. The value names the variable that tells when its class is initialized;
 * it is empty for a class initialized before main. */
#define JN_FINAL_FIELD     "jn-final"
#define JN_CLASS_READY     "___clinit_done"

/* What a recorded run decided: lookups and type checks that try its classes first, and places without a poll. */
#define JN_RECORDED        "__jnative_recorded_"

/* One indirect call site in the counters: the hottest targets and a total. */
#define JN_SITE_TARGETS 4
#define JN_SITE_WORDS   (2 * JN_SITE_TARGETS + 1)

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
    /* Does a virtual call that follows these offsets from a class reach the function? */
    int (*dispatches_to)(const char* name, const int64_t* offsets, int count);
    const char* (*function_name)(uint64_t address);
    /* What size bytes at this offset of an object hold if that never changes. */
    int (*object_word)(uint64_t object, uint64_t offset, uint64_t size, uint64_t* value);
} JnLlvmHost;

typedef struct {
    const char*     root;
    const JnEdge*   edges;
    size_t          edge_count;
    uint32_t        hot_weight;   /* an edge at least this heavy is worth inlining */
    uint32_t        inline_size;  /* largest hot callee, in instructions */
    int             opt_level;
    int             instrument;   /* build the counting version */
    const uint64_t* counts;       /* what the counting version collected, or NULL */
    size_t          count_words;
    int             guards;       /* count how often the guesses hit and miss */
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
    char     error[240];
} JnCompiled;

int  jn_llvm_start(const JnLlvmHost* host, size_t cache_limit);
const char* jn_llvm_cpu(void);
void jn_llvm_list_functions(uint32_t unit, void (*found)(const char* name, uint32_t unit));
/* 1, or 0 with result->error; -1 when LLVM failed and will not work any more. */
int  jn_llvm_compile(const JnCompile* request, JnCompiled* result);
void jn_llvm_free(JnCompiled* result);

#ifdef __cplusplus
}
#endif
#endif
