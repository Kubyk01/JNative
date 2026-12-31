/* sun.nio.fs.MacOSXNativeDispatcher: file names in the Unicode form of the file system. */
#include "jnative_platform.h"
#include <stdint.h>

#include "jnative_runtime.h"

#if defined(__APPLE__)
#include <dlfcn.h>
#include <pthread.h>

typedef struct { long at, count; } Range;

/* Loaded when it is needed: most programs never use the framework. */
static struct {
    void* (*create)(void*, long);
    void (*append)(void*, const uint16_t*, long);
    void (*normalize)(void*, long);
    long (*length)(void*);
    void (*characters)(void*, Range, uint16_t*);
    void (*release)(void*);
} text;

static pthread_once_t once = PTHREAD_ONCE_INIT;

static void load(void) {
    void* lib = dlopen("/System/Library/Frameworks/CoreFoundation.framework/CoreFoundation", RTLD_LAZY);
    if (lib == NULL) return;
    *(void**)&text.create = dlsym(lib, "CFStringCreateMutable");
    *(void**)&text.append = dlsym(lib, "CFStringAppendCharacters");
    *(void**)&text.normalize = dlsym(lib, "CFStringNormalize");
    *(void**)&text.length = dlsym(lib, "CFStringGetLength");
    *(void**)&text.characters = dlsym(lib, "CFStringGetCharacters");
    *(void**)&text.release = dlsym(lib, "CFRelease");
}

void* __jnative_fn_sun_nio_fs_MacOSXNativeDispatcher_normalizepath___CI__C(void* path, int32_t form) {
    pthread_once(&once, load);
    void* string = text.release != NULL && text.create != NULL ? text.create(NULL, 0) : NULL;
    if (string == NULL) return path;
    text.append(string, (const uint16_t*)jnative_array_data(path), jnative_array_length(path));
    text.normalize(string, form);
    long length = text.length(string);
    void* out = jnative_array_alloc("[C", (int32_t)length, 2);
    if (out != NULL) text.characters(string, (Range){0, length}, (uint16_t*)jnative_array_data(out));
    text.release(string);
    return out;
}
#endif
