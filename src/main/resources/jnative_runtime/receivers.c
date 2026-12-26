/* Records which classes the calls through method tables meet, for a build with -Djnative.pgoUse. The file
 * lies next to the raw LLVM profile and is one itself, so "llvm-profdata merge" combines both.
 * Part of jnative_runtime.c in builds with -Djnative.pgoGenerate. */

const char* __llvm_profile_get_filename(void);

#define JN_RECEIVER_SLOTS  (1u << 20)
#define JN_RECEIVER_PROBES 256
/* The counters of the file are shares, too small to change what LLVM considers hot. */
#define JN_RECEIVER_SHARES 1e7

typedef struct {
    uint64_t             site;
    const JNativeVTable* receiver;
    uint64_t             count;
} JnReceiver;

static JnReceiver jn_receivers[JN_RECEIVER_SLOTS];

/* Claims a free word for the value, or tells whether it already holds it. */
#define JN_RECEIVER_CLAIM(word, value) ({ \
    __typeof__(*(word)) jn_found = __atomic_load_n(word, __ATOMIC_RELAXED); \
    jn_found == (value) || (jn_found == 0 \
        && (__atomic_compare_exchange_n(word, &jn_found, value, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED) || jn_found == (value))); })

__attribute__((no_profile_instrument_function))
void __jnative_saw_receiver(const JNativeVTable* receiver, uint64_t site) {
    size_t slot = (site ^ (uintptr_t)receiver) * UINT64_C(0x9e3779b97f4a7c15) >> 44;
    for (int i = 0; i < JN_RECEIVER_PROBES; i++, slot = (slot + 1) % JN_RECEIVER_SLOTS) {
        JnReceiver* r = &jn_receivers[slot];
        if (!JN_RECEIVER_CLAIM(&r->site, site) || !JN_RECEIVER_CLAIM(&r->receiver, receiver)) continue;
        __atomic_fetch_add(&r->count, 1, __ATOMIC_RELAXED);
        return;
    }
}

__attribute__((destructor)) static void jn_receivers_write(void) {
    double total = 0;
    for (size_t i = 0; i < JN_RECEIVER_SLOTS; i++) total += (double)jn_receivers[i].count;
    const char* profile = __llvm_profile_get_filename();
    if (total == 0 || profile == NULL || profile[0] == '\0') return;
    char path[4096];
    snprintf(path, sizeof(path), "%s.receivers", profile);
    /* Several runs may share the file, like the profile. */
    FILE* f = fopen(path, "a");
    if (f == NULL) {
        fprintf(stderr, "[jnative] cannot write %s: %s\n", path, strerror(errno));
        return;
    }
    fseek(f, 0, SEEK_END);
    if (ftell(f) == 0) fputs(":ir\n", f);
    for (size_t i = 0; i < JN_RECEIVER_SLOTS; i++) {
        const JnReceiver* r = &jn_receivers[i];
        unsigned long long share = (unsigned long long)((double)r->count / total * JN_RECEIVER_SHARES + 0.5);
        if (share != 0) fprintf(f, "jnative.receiver.%016llx %s\n0\n1\n%llu\n\n", (unsigned long long)r->site, r->receiver->name, share);
    }
    fclose(f);
}
