/* The JN_JIT, JN_PROF and JN_RELOAD variables: one parser for durations, sizes and percentages. */

static double jn_env_number(const char* name, const char* const* units, const double* scales, double fallback) {
    const char* text = getenv(name);
    if (text == NULL || text[0] == '\0') return fallback;
    char* end = NULL;
    double value = strtod(text, &end);
    if (end != text && value >= 0) {
        for (int i = 0; units[i] != NULL; i++) {
            if (strcasecmp(end, units[i]) == 0) return value * scales[i];
        }
    }
    fprintf(stderr, "[jnative] %s: cannot read '%s', using the default\n", name, text);
    return fallback;
}

/* Nanoseconds; a plain number means milliseconds. */
static uint64_t jn_env_duration(const char* name, double fallback_ms) {
    static const char* const units[] = {"", "ms", "us", "s", NULL};
    static const double scales[] = {1, 1, 0.001, 1000};
    return (uint64_t)(jn_env_number(name, units, scales, fallback_ms) * 1e6);
}

static uint64_t jn_env_size(const char* name, uint64_t fallback) {
    static const char* const units[] = {"", "K", "M", "G", NULL};
    static const double scales[] = {1, 1024, 1048576, 1073741824};
    return (uint64_t)jn_env_number(name, units, scales, (double)fallback);
}

/* A share from 0 to 1. */
static double jn_env_percent(const char* name, double fallback) {
    static const char* const units[] = {"%", "", NULL};
    static const double scales[] = {0.01, 0.01};
    return jn_env_number(name, units, scales, fallback);
}

static uint64_t jn_env_count(const char* name, uint64_t fallback) {
    static const char* const units[] = {"", NULL};
    static const double scales[] = {1};
    return (uint64_t)jn_env_number(name, units, scales, (double)fallback);
}

/* Index of the value in names, 0 when unset. */
static int jn_env_choice(const char* name, const char* const* names) {
    const char* text = getenv(name);
    if (text == NULL || text[0] == '\0') return 0;
    for (int i = 0; names[i] != NULL; i++) {
        if (strcasecmp(text, names[i]) == 0) return i;
    }
    fprintf(stderr, "[jnative] %s: unknown value '%s', using '%s'\n", name, text, names[0]);
    return 0;
}
