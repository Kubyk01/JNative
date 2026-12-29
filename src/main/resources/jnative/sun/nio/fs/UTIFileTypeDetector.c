/* sun.nio.fs.UTIFileTypeDetector: the content type that macOS knows for a file name extension. */
#include "jnative_platform.h"
#include <stdint.h>

#include "jnative_runtime.h"

#if defined(__APPLE__)
#include <dlfcn.h>

#define UTF8 0x08000100u

void* __jnative_fn_sun_nio_fs_UTIFileTypeDetector_probe0__Ljava_lang_String__Ljava_lang_String_(void* self, void* extension) {
    (void)self;
    void* lib = dlopen("/System/Library/Frameworks/CoreServices.framework/CoreServices", RTLD_LAZY);
    if (lib == NULL || extension == NULL) return NULL;
    void* (*make)(void*, const uint8_t*, long, uint32_t, unsigned char) = dlsym(lib, "CFStringCreateWithBytes");
    unsigned char (*read)(void*, char*, long, uint32_t) = dlsym(lib, "CFStringGetCString");
    void (*release)(void*) = dlsym(lib, "CFRelease");
    void* (*identifier)(void*, void*, void*) = dlsym(lib, "UTTypeCreatePreferredIdentifierForTag");
    void* (*tag)(void*, void*) = dlsym(lib, "UTTypeCopyPreferredTagWithClass");
    void** by_extension = dlsym(lib, "kUTTagClassFilenameExtension");
    void** by_mime = dlsym(lib, "kUTTagClassMIMEType");
    if (make == NULL || read == NULL || release == NULL || identifier == NULL || tag == NULL || by_extension == NULL || by_mime == NULL) return NULL;

    int32_t length = 0;
    const char* bytes = __jnative_read_string_bytes(extension, &length);
    void* result = NULL;
    void* name = bytes != NULL ? make(NULL, (const uint8_t*)bytes, length, UTF8, 0) : NULL;
    void* type = name != NULL ? identifier(*by_extension, name, NULL) : NULL;
    void* mime = type != NULL ? tag(type, *by_mime) : NULL;
    char text[256];
    if (mime != NULL && read(mime, text, sizeof(text), UTF8)) result = jnative_string(text);
    if (mime != NULL) release(mime);
    if (type != NULL) release(type);
    if (name != NULL) release(name);
    return result;
}
#endif
