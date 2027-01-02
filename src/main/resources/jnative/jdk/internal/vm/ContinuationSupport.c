#include "jnative_platform.h"
#include <stdint.h>
#include <stddef.h>

#include "jnative_runtime.h"

/* jdk.internal.vm.Continuation as virtual threads use it. HotSpot copies the frames of a continuation into the heap
 * when it yields; here it has a stack of its own (jnative_runtime/fiber/fiber.c). Thread.eetop, which is free in a
 * virtual thread, leads to it. */

extern void* __jnative_fn_java_lang_Thread_currentThread___Ljava_lang_Thread_(void);
extern void  __jnative_virtual_mount(void** local, void* thread);
extern void  __jnative_virtual_unmount(void* local);
extern void  __jnative_virtual_enter(void* local);
extern void  __jnative_invoke_runnable(void* runnable);

int32_t __jnative_fn_jdk_internal_vm_ContinuationSupport_isSupported0___Z(void) {
    return __jnative_fiber_usable();
}

void __jnative_fn_jdk_internal_vm_Continuation_registerNatives___V(void) {
}

typedef struct {
    void*  continuation;
    void** local;
} Entry;

/* Continuation.enter */
static void run_continuation(void* argument) {
    Entry entry = *(Entry*)argument;
    __jnative_virtual_enter(*entry.local);
    __jnative_invoke_runnable(JN_FIELD_REF(entry.continuation, CONTINUATION_TARGET_OFFSET));
    *(uint8_t*)((char*)entry.continuation + CONTINUATION_DONE_OFFSET) = 1;
}

void __jnative_fn_jdk_internal_vm_Continuation_enterSpecial__Ljdk_internal_vm_Continuation_ZZ_V(void* continuation, int32_t isContinue, int32_t isVirtualThread) {
    (void)isContinue;
    if (!isVirtualThread || THREAD_EETOP_OFFSET < 0 || CONTINUATION_TARGET_OFFSET < 0) {
        __jnative_throw_exception(__jnative_construct_exception("vtable_java_lang_UnsupportedOperationException",
            "only virtual threads can use continuations"));
        return;
    }
    void* thread = __jnative_fn_java_lang_Thread_currentThread___Ljava_lang_Thread_();
    int64_t* place = (int64_t*)((char*)thread + THREAD_EETOP_OFFSET);
    void* fiber = (void*)(uintptr_t)*place;
    int first = fiber == NULL;
    if (first) {
        fiber = __jnative_fiber_take();
        if (fiber == NULL) {
            __jnative_throw_out_of_memory_error_ctx("unable to create the stack of a virtual thread");
            return;
        }
        *place = (int64_t)(uintptr_t)fiber;
    }
    void** local = __jnative_fiber_local(fiber);
    Entry entry = {continuation, local};
    __jnative_virtual_mount(local, thread);
    /* When it is done, somebody else may have the stack. */
    if (__jnative_fiber_run(fiber, first ? run_continuation : NULL, &entry)) *place = 0;
}

int32_t __jnative_fn_jdk_internal_vm_Continuation_doYield___I(void) {
    return __jnative_fiber_yield();
}

int32_t __jnative_fn_jdk_internal_vm_Continuation_isPinned0__Ljdk_internal_vm_ContinuationScope__I(void* scope) {
    (void)scope;
    return 0;
}

void __jnative_fn_jdk_internal_vm_Continuation_pin___V(void) {
    __jnative_fiber_pin(1);
}

void __jnative_fn_jdk_internal_vm_Continuation_unpin___V(void) {
    __jnative_fiber_pin(-1);
}
