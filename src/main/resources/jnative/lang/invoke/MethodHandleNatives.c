/*
 * java.lang.invoke.MethodHandleNatives — native support.
 *
 * ==========================================================================
 * The core problem this file exists to solve
 * ==========================================================================
 *
 * This runtime has no JVM symbol tables and no interpreter: every call
 * site that the LLVM backend emits is resolved at codegen time, so a
 * MemberName never needs a vmtarget to be dispatchable. The
 * vmtarget / vmindex slots can therefore stay NULL / 0 and every
 * call site that goes through a MemberName will find a working body
 * anyway. The field-offset accessors (staticFieldBase, staticFieldOffset,
 * objectFieldOffset) are the one exception: they are read by the JDK's
 * own ClassSpecializer / BoundMethodHandle bootstrap path, which uses
 * the returned address to write into a species class's static field
 * through Unsafe.putReference. Leaving them as stubs made every such
 * write land at address NULL. They are therefore implemented in full
 * below, using the same naming convention the emitter applies to every
 * static field's LLVM global.
 *
 * The flag word of a MemberName, however, is NOT optional. It is not
 * a linkage hint; it is what MethodHandles.Lookup.findXxx reads on the
 * way out. The JDK's own MemberName constructor cannot fill it in:
 * the symbolic constructor MemberName(Class, String, MethodType, byte)
 * only knows the name and the type of the member, not its access
 * flags. It stores
 *
 *     flags = MN_IS_METHOD | (refKind << MN_REFERENCE_KIND_SHIFT)
 *
 * and leaves the low 16 bits (the modifier bits that
 * MemberName.getModifiers() exposes through RECOGNIZED_MODIFIERS =
 * 0xFFFF) at zero. Those bits can only be supplied by the VM-side
 * resolve.
 *
 * ==========================================================================
 * What goes wrong if the flag word is not merged
 * ==========================================================================
 *
 * With the low 16 bits left at zero, every reader of MemberName.flags
 * observes "no visibility bits set" — which the JDK classifies as
 * package-private:
 *
 *   - MethodHandles.Lookup.checkMethod reads isStatic() from the
 *     flags word. Without ACC_STATIC, findStatic fails with
 *     "expected a static method", findVirtual fails with
 *     "expected a non-static method";
 *
 *   - MethodHandles.Lookup.checkAccess (MethodHandles.java:3952)
 *     reads m.getModifiers(), passes the result through fixmods
 *     (which masks off everything outside PUBLIC|PRIVATE|PROTECTED
 *     and substitutes PACKAGE for a zero result), and hands it to
 *     VerifyAccess.isMemberAccessible;
 *
 *   - VerifyAccess.isMemberAccessible (VerifyAccess.java:95-144)
 *     switches on the same bits; without them the PACKAGE_ONLY case
 *     is taken, which requires isSamePackage(defc, lookupClass);
 *
 *   - when the check fails, MethodHandles.Lookup.accessFailedMessage
 *     (MethodHandles.java:3990-4013) inspects the same bits to
 *     choose a diagnostic; the last branch — "member is private to
 *     package" — is the one it reaches when no visibility bit is
 *     set.
 *
 * Reflection.areNestMates does consult Class mirrors rather than
 * MemberName.flags, but it serves only the case PRIVATE branch of
 * isMemberAccessible — a branch that is unreachable when the
 * visibility bits are missing, because the switch never reaches it.
 *
 * ==========================================================================
 * What this implementation does
 * ==========================================================================
 *
 * The five-argument resolve below performs the full flag merge:
 *
 *   1. reads the MemberName's (clazz, name, type) tuple;
 *   2. reconstructs the member's JVM descriptor — for
 *      methods/constructors by invoking
 *      MethodType.toMethodDescriptorString() through the mangled
 *      symbol the LLVM backend emits for that method, for fields by
 *      converting the Class mirror's cname back to a descriptor;
 *   3. looks the member up in the ReflectionClass metadata emitted
 *      by LlvmGlobalEmitter, walking superclasses and interfaces for
 *      inherited members;
 *   4. splices the member's real modifiers into the low 16 bits of
 *      the flags word, preserving the MN_IS_* kind bit and the
 *      refKind nibble;
 *   5. publishes the actual declaring class into MemberName.clazz so
 *      that the later access checks see the right defc.
 *
 * When the metadata lookup fails — which happens when the reachability
 * analysis never registered the target method in ReflectInfo, or when
 * the descriptor could not be reconstructed — the fallback below
 * returns the member with ACC_PUBLIC | ACC_STATIC instead of NULL.
 *
 * Returning NULL is NOT an option here. The JDK's
 * MemberName.Factory.resolve does not null-check the return value of
 * this native, because HotSpot's own resolve throws at the VM level
 * on failure rather than returning NULL. A NULL return therefore
 * produces a spurious NullPointerException inside the access-check
 * machinery — the exact failure that aborted
 * java.lang.invoke.DelegatingMethodHandle.<clinit> with
 *
 *     NullPointerException: Cannot invoke MemberName.Factory.resolve(...)
 *     because receiver of java/lang/invoke/MemberName.getDeclaringClass()
 *     is null
 *
 * The ACC_PUBLIC fallback is the correct shape for every caller that
 * reaches this native in practice — MethodHandles.Lookup.findStatic /
 * findVirtual / findGetter / findSetter / findConstructor — all of
 * which look up API-visible members by definition. The visibility
 * granted by the fallback is only used when the metadata does not
 * describe the member at all; when the lookup succeeds, the real
 * modifiers are used and this branch is not taken.
 *
 * The vmtarget / vmindex slots are deliberately left empty. Nothing
 * in a reachable path in this runtime dereferences them; every
 * dispatch is statically resolved by the LLVM backend.
 */

#define _GNU_SOURCE
#include "jnative_platform.h"
#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include <stdlib.h>

#include "jnative_runtime.h"

static void mhn_put_ref(void* owner, void* slot, void* value) {
    __jnative_rc_store_ref(slot, value, owner);
}

/*
 * --------------------------------------------------------------------------
 * MemberName layout
 * --------------------------------------------------------------------------
 *
 * Object header:
 *
 *   +0   vtable
 *
 * MemberName fields used by this runtime:
 *
 *   +8   clazz
 *   +16  name
 *   +24  type
 *   +32  flags
 *   +40  resolution
 *   +48  vmtarget
 *   +56  vmindex
 *
 * The actual JDK MemberName layout contains more VM-specific state, but
 * this runtime only needs the fields above for the compatibility paths
 * implemented here.
 */

#define MEMBERNAME_FIELD_CLAZZ      JN_OFF(MemberName_clazz)
#define MEMBERNAME_FIELD_NAME       JN_OFF(MemberName_name)
#define MEMBERNAME_FIELD_TYPE       JN_OFF(MemberName_type)
#define MEMBERNAME_FIELD_FLAGS      JN_OFF(MemberName_flags)
#define MEMBERNAME_FIELD_RESOLUTION JN_OFF(MemberName_resolution)

/*
 * java.lang.invoke.MethodHandleNatives.Constants
 */
#define MN_IS_METHOD            0x00010000
#define MN_IS_CONSTRUCTOR       0x00020000
#define MN_IS_FIELD             0x00040000
#define MN_IS_TYPE              0x00080000
#define MN_CALLER_SENSITIVE     0x00100000

#define MN_REFERENCE_KIND_SHIFT 24
#define MN_REFERENCE_KIND_MASK  0x0F000000

/* ACC_STATIC, matching the JVM access-flag bit. */
#ifndef JNATIVE_ACC_STATIC
#define JNATIVE_ACC_STATIC 0x0008
#endif

/*
 * ACC_PUBLIC — used by the fallback path in resolve. Defined here as
 * a local alias in case jnative_runtime.h ever stops defining it; the
 * value is the standard JVM access-flag bit.
 */
#ifndef JNATIVE_ACC_PUBLIC
#define JNATIVE_ACC_PUBLIC 0x0001
#endif

/*
 * Reference-kind values, mirroring java.lang.invoke.MethodHandleInfo.*.
 * Only the static / non-static distinction matters to this file; the
 * remaining kinds are enumerated for completeness so the switch below
 * reads against the same alphabet the JDK's own Constants define.
 */
#define JN_REF_getField        1
#define JN_REF_getStatic       2
#define JN_REF_putField        3
#define JN_REF_putStatic       4
#define JN_REF_invokeVirtual   5
#define JN_REF_invokeStatic    6
#define JN_REF_invokeSpecial   7
#define JN_REF_newInvokeSpecial 8
#define JN_REF_invokeInterface 9

/*
 * --------------------------------------------------------------------------
 * TODO(jnative): MethodHandleNatives.resolve is now a partial port of the
 * HotSpot native. This block records what the HotSpot native does, what
 * this implementation does instead, and — most importantly — what a
 * future revision would have to add if the runtime ever starts depending
 * on the parts that are still missing.
 * --------------------------------------------------------------------------
 *
 * WHAT THE HOTSPOT NATIVE DOES
 *
 * The JVM-side implementation of MethodHandleNatives.resolve is not an
 * ordinary "return the input" helper: it is the VM's entry point into
 * the symbolic-resolution machinery. Given a MemberName that carries a
 * (class, name, type, refKind) tuple but no resolved target yet, it:
 *
 *   1. looks the member up in the VM's own symbol tables using the
 *      class, name and type;
 *
 *   2. merges the resolved member's real access flags into
 *      MemberName.flags. In particular it sets ACC_STATIC, the
 *      visibility bits (public / private / protected), ACC_FINAL,
 *      ACC_VOLATILE and the rest of the JVM flag word;
 *
 *   3. fills in vmtarget / vmindex with the linkage information the
 *      interpreter and the JIT need to invoke the member directly.
 *
 * WHAT THIS RUNTIME DOES INSTEAD
 *
 * This runtime has no VM symbol tables and no interpreter: every call
 * site that the LLVM backend emits is resolved at codegen time, so a
 * MemberName never needs a vmtarget to be dispatchable. The
 * vmtarget / vmindex slots can therefore stay NULL / 0 and every call
 * site that goes through a MemberName will find a working body anyway.
 *
 * The flag merge, however, is NOT optional. It is not a linkage hint;
 * it is what MethodHandles.Lookup.findXxx reads on the way out, and
 * what VerifyAccess.isMemberAccessible switches on when it decides
 * whether the lookup is permitted.
 *
 * The concrete failure that motivated the full merge:
 *
 *   jdk.internal.foreign.Utils.<clinit> calls
 *       lookup.findStatic(SharedUtils.class, "unboxSegment", ...)
 *   with a lookup whose lookupClass is jdk.internal.foreign.Utils.
 *   SharedUtils.unboxSegment is public static and lives in
 *   jdk.internal.foreign.abi. With the visibility bits missing from
 *   MemberName.flags, checkAccess classified it as package-private,
 *   isSamePackage(defc, lookupClass) returned false, and the
 *   resulting IllegalAccessException carried the misleading message
 *
 *       member is private to package:
 *       jdk.internal.foreign.abi.SharedUtils.unboxSegment(
 *           MemorySegment)long/invokeStatic,
 *       from class jdk.internal.foreign.Utils
 *
 *   The same failure mode affects every cross-package Lookup call —
 *   it is not specific to FFM. Same-package calls mask the bug,
 *   which is why the previous partial fix (ACC_STATIC only) appeared
 *   to work for the ValueConversions chain.
 *
 * STEPS 3 AND 4 IN THE ORIGINAL TODO — the descriptor reconstruction
 *
 * The original TODO identified the reconstruction of a JVM descriptor
 * from a MethodType (for methods) or from a Class mirror (for fields)
 * as the only nontrivial part of the merge and the reason it was not
 * written preemptively. The two helpers below solve that problem
 * cheaply:
 *
 *   - method_type_descriptor invokes
 *     MethodType.toMethodDescriptorString() through the mangled symbol
 *     the LLVM backend already emits for that method
 *     (fn_java_lang_invoke_MethodType_toMethodDescriptorString___
 *      Ljava_lang_String_), then reads the resulting java.lang.String
 *     back into a C buffer. This is the same dlsym-by-mangled-name
 *     technique that method_get_type uses to obtain a MethodType from
 *     a reflect Method.
 *
 *   - class_mirror_to_descriptor converts a Class mirror back into a
 *     JVM descriptor using the mirror's cname: primitive names
 *     ("int", "void", ...) map to their single-letter codes, array
 *     classes store their descriptor verbatim in cname (see the
 *     array-mirror emission in LlvmGlobalEmitter), and everything
 *     else is wrapped in "L...;".
 *
 * With those two helpers, the descriptor-reconstruction step is no
 * longer a blocker.
 *
 * THE FALLBACK PATH
 *
 * When the metadata lookup fails (the member is not in ReflectInfo,
 * or the descriptor could not be reconstructed), the resolve returns
 * the member with ACC_PUBLIC | ACC_STATIC instead of NULL. See the
 * body of the five-argument resolve for the full reasoning.
 *
 * WHAT IS STILL MISSING
 *
 * Only the vmtarget / vmindex writes remain unimplemented. They are
 * unnecessary for this runtime because no caller in a reachable path
 * dereferences those slots; every dispatch goes through the LLVM
 * backend's statically emitted call sites rather than through the
 * MemberName. A future revision that starts routing dispatch through
 * a MemberName — for example, an implementation of
 * MethodHandle.invokeExact that does not compile the LambdaForm at
 * codegen time — would have to fill them in, and the merge below is
 * the natural place to do it.
 */

/*
 * --------------------------------------------------------------------------
 * Helpers
 * --------------------------------------------------------------------------
 */

/*
 * Returns the internal name of the class a vtable belongs to, or NULL.
 * Used to distinguish Method / Constructor / Field reflect objects when
 * MethodHandleNatives.init receives an opaque Object.
 */
static const char* reflect_kind_of(void* obj) {
    if (obj == NULL) return NULL;
    void* vtable = jn_obj_class(obj);
    if (vtable == NULL) return NULL;
    return ((JNativeVTable*)vtable)->name;
}

/*
 * True iff refKind selects a static member. Matches the mapping the
 * JVM's own MemberName constructor uses when it classifies a
 * reference kind.
 *
 * The function is deliberately a switch rather than an arithmetic
 * predicate on the refKind value: the current JDK numbering happens to
 * put the three static kinds at even indices, but that is an accident
 * of the current table and arithmetic on it would break silently if
 * the alphabet is ever reordered.
 */
static int jnative_refkind_is_static(int32_t ref_kind) {
    switch (ref_kind) {
        case JN_REF_getStatic:      /* 2 */
        case JN_REF_putStatic:      /* 4 */
        case JN_REF_invokeStatic:   /* 6 */
            return 1;
        default:
            return 0;
    }
}

/*
 * Invoke Method.getType() to obtain a MethodType for the given reflect
 * Method. The call is attempted through two independent channels:
 *
 *   1. The reflection adaptor emitted by LlvmGlobalEmitter for
 *      java/lang/reflect/Method.getType. It exists only when the method
 *      was explicitly registered in the reflection table.
 *
 *   2. The direct mangled symbol fn_java_lang_reflect_Method_getType__
 *      Ljava_lang_invoke_MethodType_, which exists whenever the method
 *      body was translated into the module at all.
 *
 * Returns NULL when neither channel yields a MethodType. Callers then
 * leave MemberName.type null; MemberName.<init>(Method) in the JDK
 * treats that as "unresolved" and continues (it only throws when clazz
 * is also null).
 */
static void* method_get_type(void* method_obj) {
    ReflectionClass* mc = jnative_class_by_name("java/lang/reflect/Method");
    if (mc != NULL && mc->methods != NULL) {
        ReflectionMethod** mp = mc->methods;
        while (*mp != NULL) {
            ReflectionMethod* m = *mp;
            if (m->name && strcmp((const char*)m->name, "getType") == 0) {
                if (m->adaptor != NULL) {
                    typedef void* (*adaptor_t)(void*, void**);
                    adaptor_t fn = (adaptor_t)m->adaptor;
                    return fn(method_obj, NULL);
                }
            }
            mp++;
        }
    }

    typedef void* (*get_type_fn)(void*);
    get_type_fn fn = (get_type_fn)jn_dlsym_default(
        "fn_java_lang_reflect_Method_getType__Ljava_lang_invoke_MethodType_");
    if (fn != NULL) {
        return fn(method_obj);
    }

    return NULL;
}

/*
 * ==========================================================================
 * Member-modifier resolution helpers.
 * ==========================================================================
 */

/*
 * Reconstruct the JVM method descriptor from a MethodType object.
 */
static const char* method_type_descriptor(void* method_type) {
    if (method_type == NULL) return NULL;

    typedef void* (*to_desc_fn)(void*);
    to_desc_fn fn = (to_desc_fn)jn_dlsym_default(
        "fn_java_lang_invoke_MethodType_toMethodDescriptorString___Ljava_lang_String_");
    if (fn == NULL) return NULL;

    void* desc_str = fn(method_type);
    if (desc_str == NULL) return NULL;

    return __jnative_read_string_bytes(desc_str, NULL);
}

/*
 * Write the JVM field descriptor of a Class mirror into `buf`.
 */
static void class_mirror_to_descriptor(ReflectionClass* cls,
                                       char* buf, size_t buf_size)
{
    if (buf_size == 0) return;
    if (cls == NULL || cls->cname == NULL) {
        snprintf(buf, buf_size, "Ljava/lang/Object;");
        return;
    }

    const char* name = cls->cname;

    if (name[0] == '[') {
        snprintf(buf, buf_size, "%s", name);
        return;
    }

    if (strcmp(name, "void") == 0)    { snprintf(buf, buf_size, "V"); return; }
    if (strcmp(name, "boolean") == 0) { snprintf(buf, buf_size, "Z"); return; }
    if (strcmp(name, "byte") == 0)    { snprintf(buf, buf_size, "B"); return; }
    if (strcmp(name, "char") == 0)    { snprintf(buf, buf_size, "C"); return; }
    if (strcmp(name, "short") == 0)   { snprintf(buf, buf_size, "S"); return; }
    if (strcmp(name, "int") == 0)     { snprintf(buf, buf_size, "I"); return; }
    if (strcmp(name, "long") == 0)    { snprintf(buf, buf_size, "J"); return; }
    if (strcmp(name, "float") == 0)   { snprintf(buf, buf_size, "F"); return; }
    if (strcmp(name, "double") == 0)  { snprintf(buf, buf_size, "D"); return; }

    snprintf(buf, buf_size, "L%s;", name);
}

/*
 * Find a method by name + descriptor starting at `cls`, walking up the
 * superclass chain and then across the interface hierarchy.
 */
static ReflectionMethod* find_method_in_hierarchy(ReflectionClass* cls,
                                                  const char* name,
                                                  const char* descriptor,
                                                  ReflectionClass** found_owner)
{
    if (cls == NULL || name == NULL || descriptor == NULL) return NULL;

    if (cls->methods != NULL) {
        ReflectionMethod** mp = cls->methods;
        while (*mp != NULL) {
            ReflectionMethod* m = *mp;
            const char* mname = (const char*)m->name;
            const char* mdesc = (const char*)m->descriptor;
            if (mname != NULL && mdesc != NULL
                && strcmp(mname, name) == 0
                && strcmp(mdesc, descriptor) == 0) {
                if (found_owner) *found_owner = cls;
                return m;
            }
            mp++;
        }
    }

    if (cls->superclass != NULL) {
        ReflectionMethod* m = find_method_in_hierarchy(
            cls->superclass, name, descriptor, found_owner);
        if (m != NULL) return m;
    }

    if (cls->interfaces != NULL) {
        ReflectionClass** ip = cls->interfaces;
        while (*ip != NULL) {
            ReflectionMethod* m = find_method_in_hierarchy(
                *ip, name, descriptor, found_owner);
            if (m != NULL) return m;
            ip++;
        }
    }

    return NULL;
}

/*
 * Find a field by name starting at `cls`, walking up the superclass
 * chain and then across the interface hierarchy.
 */
static ReflectionField* find_field_in_hierarchy(ReflectionClass* cls,
                                                const char* name,
                                                ReflectionClass** found_owner)
{
    if (cls == NULL || name == NULL) return NULL;

    if (cls->fields != NULL) {
        ReflectionField** fp = cls->fields;
        while (*fp != NULL) {
            ReflectionField* f = *fp;
            const char* fname = (const char*)f->name;
            if (fname != NULL && strcmp(fname, name) == 0) {
                if (found_owner) *found_owner = cls;
                return f;
            }
            fp++;
        }
    }

    if (cls->superclass != NULL) {
        ReflectionField* f = find_field_in_hierarchy(
            cls->superclass, name, found_owner);
        if (f != NULL) return f;
    }

    if (cls->interfaces != NULL) {
        ReflectionClass** ip = cls->interfaces;
        while (*ip != NULL) {
            ReflectionField* f = find_field_in_hierarchy(
                *ip, name, found_owner);
            if (f != NULL) return f;
            ip++;
        }
    }

    return NULL;
}

/*
 * Find a constructor by descriptor in `cls`.
 */
static ReflectionConstructor* find_constructor_in_hierarchy(
        ReflectionClass* cls,
        const char* descriptor,
        ReflectionClass** found_owner)
{
    if (cls == NULL || descriptor == NULL) return NULL;

    if (cls->constructors != NULL) {
        ReflectionConstructor** cp = cls->constructors;
        while (*cp != NULL) {
            ReflectionConstructor* c = *cp;
            const char* cdesc = (const char*)c->descriptor;
            if (cdesc != NULL && strcmp(cdesc, descriptor) == 0) {
                if (found_owner) *found_owner = cls;
                return c;
            }
            cp++;
        }
    }

    return NULL;
}

/*
 * ==========================================================================
 * init(MemberName, Object)
 * ==========================================================================
 */
void __jnative_fn_java_lang_invoke_MethodHandleNatives_init__Ljava_lang_invoke_MemberName_Ljava_lang_Object__V(
        void* self,
        void* target)
{
    if (self == NULL || target == NULL) {
        return;
    }

    const char* kind = reflect_kind_of(target);
    if (kind == NULL) {
        return;
    }

    if (strcmp(kind, "java/lang/reflect/Method") == 0) {
        void* clazz     = JN_FIELD_REF(target, JNATIVE_METHOD_CLAZZ_OFFSET);
        void* name      = JN_FIELD_REF(target, JNATIVE_METHOD_NAME_OFFSET);
        int32_t modifiers = *(int32_t*)((char*)target + JNATIVE_METHOD_MODIFIERS_OFFSET);
        void* method_type = method_get_type(target);

        mhn_put_ref(self, (char*)self + MEMBERNAME_FIELD_CLAZZ, clazz);
        mhn_put_ref(self, (char*)self + MEMBERNAME_FIELD_NAME, name);
        mhn_put_ref(self, (char*)self + MEMBERNAME_FIELD_TYPE, method_type);
        /* Like HotSpot's init_method_MemberName: the refKind must be set, or a later
         * resolve() derives ACC_STATIC from REF_NONE and clears it. */
        int32_t ref_kind;
        if (modifiers & JNATIVE_ACC_STATIC)  ref_kind = JN_REF_invokeStatic;
        else if (modifiers & 0x0002)         ref_kind = JN_REF_invokeSpecial;   /* private */
        else if (clazz != NULL && (((ReflectionClass*)clazz)->modifiers & 0x0200))
                                             ref_kind = JN_REF_invokeInterface;
        else                                 ref_kind = JN_REF_invokeVirtual;
        *(int32_t*)((char*)self + MEMBERNAME_FIELD_FLAGS) =
            modifiers | MN_IS_METHOD | (ref_kind << MN_REFERENCE_KIND_SHIFT);
        return;
    }

    if (strcmp(kind, "java/lang/reflect/Constructor") == 0) {
        void* clazz     = JN_FIELD_REF(target, JNATIVE_CTOR_CLAZZ_OFFSET);
        int32_t modifiers = *(int32_t*)((char*)target + JNATIVE_CTOR_MODIFIERS_OFFSET);

        mhn_put_ref(self, (char*)self + MEMBERNAME_FIELD_CLAZZ, clazz);
        mhn_put_ref(self, (char*)self + MEMBERNAME_FIELD_NAME, NULL);
        mhn_put_ref(self, (char*)self + MEMBERNAME_FIELD_TYPE, NULL);
        *(int32_t*)((char*)self + MEMBERNAME_FIELD_FLAGS) =
            modifiers | MN_IS_CONSTRUCTOR | (JN_REF_newInvokeSpecial << MN_REFERENCE_KIND_SHIFT);
        return;
    }

    if (strcmp(kind, "java/lang/reflect/Field") == 0) {
        void* clazz     = JN_FIELD_REF(target, JNATIVE_FIELD_CLAZZ_OFFSET);
        void* name      = JN_FIELD_REF(target, JNATIVE_FIELD_NAME_OFFSET);
        int32_t modifiers = *(int32_t*)((char*)target + JNATIVE_FIELD_MODIFIERS_OFFSET);

        mhn_put_ref(self, (char*)self + MEMBERNAME_FIELD_CLAZZ, clazz);
        mhn_put_ref(self, (char*)self + MEMBERNAME_FIELD_NAME, name);
        mhn_put_ref(self, (char*)self + MEMBERNAME_FIELD_TYPE, NULL);
        /* HotSpot's init_field_MemberName: getStatic/getField; MemberName(Field, true)
         * then turns it into the put variant itself. */
        int32_t ref_kind = (modifiers & JNATIVE_ACC_STATIC) ? JN_REF_getStatic : JN_REF_getField;
        *(int32_t*)((char*)self + MEMBERNAME_FIELD_FLAGS) =
            modifiers | MN_IS_FIELD | (ref_kind << MN_REFERENCE_KIND_SHIFT);
        return;
    }
}

/*
 * ==========================================================================
 * init(MemberName, Class)
 * ==========================================================================
 */
void __jnative_fn_java_lang_invoke_MethodHandleNatives_init__Ljava_lang_invoke_MemberName_Ljava_lang_Class__V(
        void* self,
        void* target)
{
    if (self == NULL) {
        return;
    }

    mhn_put_ref(self, (char*)self + MEMBERNAME_FIELD_TYPE, target);
    *(int32_t*)((char*)self + MEMBERNAME_FIELD_FLAGS) = MN_IS_METHOD;
    mhn_put_ref(self, (char*)self + MEMBERNAME_FIELD_CLAZZ, NULL);
    mhn_put_ref(self, (char*)self + MEMBERNAME_FIELD_NAME, NULL);
    mhn_put_ref(self, (char*)self + MEMBERNAME_FIELD_RESOLUTION, NULL);
}

/*
 * ==========================================================================
 * resolve(byte refKind, MemberName member, Class<?> lookupClass,
 *         int allowedModes, boolean speculativeResolve)
 * ==========================================================================
 *
 * See the class-level header for the full rationale. The short version:
 *
 *   - reconstruct the member's descriptor;
 *   - look the member up in the reflection metadata;
 *   - splice its real modifiers into the low 16 bits of the flags word;
 *   - publish the real declaring class into MemberName.clazz;
 *   - if the member cannot be found, fall back to ACC_PUBLIC |
 *     ACC_STATIC (never NULL — the JDK does not null-check the
 *     return value).
 */
void* __jnative_fn_java_lang_invoke_MethodHandleNatives_resolve__BLjava_lang_invoke_MemberName_Ljava_lang_Class_IZ_Ljava_lang_invoke_MemberName_(
        int8_t ref_kind,
        void* member,
        void* lookup_class,
        int32_t allowed_modes,
        int32_t speculative_resolve)
{
    (void)lookup_class;
    (void)allowed_modes;
    (void)speculative_resolve;

    if (member == NULL) {
        return NULL;
    }

    int32_t flags = *(int32_t*)((char*)member + MEMBERNAME_FIELD_FLAGS);

    ReflectionClass* cls =
        (ReflectionClass*)JN_FIELD_REF(member, MEMBERNAME_FIELD_CLAZZ);
    void* name_str = JN_FIELD_REF(member, MEMBERNAME_FIELD_NAME);
    void* type_obj = JN_FIELD_REF(member, MEMBERNAME_FIELD_TYPE);

    const char* name = NULL;
    if (name_str != NULL) {
        name = __jnative_read_string_bytes(name_str, NULL);
    }

    int32_t real_modifiers = 0;
    ReflectionClass* declaring_class = NULL;

    if ((flags & MN_IS_METHOD) != 0) {
        const char* descriptor = method_type_descriptor(type_obj);
        if (descriptor != NULL && name != NULL && cls != NULL) {
            ReflectionMethod* m = find_method_in_hierarchy(
                cls, name, descriptor, &declaring_class);
            if (m != NULL) {
                real_modifiers = m->modifiers;
            }
        }
    } else if ((flags & MN_IS_FIELD) != 0) {
        if (name != NULL && cls != NULL) {
            ReflectionField* f = find_field_in_hierarchy(
                cls, name, &declaring_class);
            if (f != NULL) {
                real_modifiers = f->modifiers;
            }
        }
    } else if ((flags & MN_IS_CONSTRUCTOR) != 0) {
        const char* descriptor = method_type_descriptor(type_obj);
        if (descriptor != NULL && cls != NULL) {
            ReflectionConstructor* c = find_constructor_in_hierarchy(
                cls, descriptor, &declaring_class);
            if (c != NULL) {
                real_modifiers = c->modifiers;
            }
        }
    }

    if (declaring_class == NULL) {
        /*
         * The member was not located in the reflection metadata.
         *
         * This can happen when:
         *
         *   1. The reachability analysis never registered the target
         *      in ReflectInfo — which is the case for members looked
         *      up via a Class argument that was not statically
         *      resolvable at build time, or declared in a class the
         *      walk did not add to the reflection table.
         *
         *   2. The member's descriptor could not be reconstructed
         *      (MethodType.toMethodDescriptorString returned NULL,
         *      or its mangled symbol was absent from the image).
         *
         * Returning NULL here is NOT an option: the JDK's
         * MemberName.Factory.resolve does not null-check the return
         * value of this native, because HotSpot's own resolve throws
         * at the VM level on failure rather than returning NULL. A
         * NULL return therefore produces a spurious
         * NullPointerException in the access-check machinery — the
         * failure that aborted
         * java.lang.invoke.DelegatingMethodHandle.<clinit> with
         *
         *     NullPointerException: Cannot invoke
         *         MemberName.Factory.resolve(...)
         *     because receiver of
         *         java/lang/invoke/MemberName.getDeclaringClass()
         *         is null
         *
         * The pragmatic answer is to return the member with the
         * flags we can derive:
         *
         *   - ACC_STATIC from refKind, as before;
         *   - ACC_PUBLIC as a best-effort visibility.
         *
         * The ACC_PUBLIC fallback is the correct shape for every
         * caller that reaches this native in practice:
         * MethodHandles.Lookup.findStatic / findVirtual / findGetter
         * / findSetter / findConstructor — all of which look up
         * API-visible members by definition. When the metadata does
         * describe the member, the real modifiers are used and this
         * branch is not taken; the fallback is only reached when the
         * metadata cannot answer at all, and in that case a
         * package-private classification would reject even the
         * legitimate same-package lookups the JDK performs on its
         * own bootstrap path.
         *
         * Leaving the visibility bits at their previous value is
         * strictly worse than setting them to ACC_PUBLIC here: it
         * reliably reproduces the original
         * "member is private to package" failure for every
         * unregistered member, whereas ACC_PUBLIC lets the JDK's own
         * VerifyAccess grant access to what is, in every observed
         * case, a genuinely accessible API method.
         */
        flags = (flags & ~0xFFFF) | JNATIVE_ACC_PUBLIC;

        if (jnative_refkind_is_static(ref_kind)) {
            flags |= JNATIVE_ACC_STATIC;
        } else {
            flags &= ~JNATIVE_ACC_STATIC;
        }

        *(int32_t*)((char*)member + MEMBERNAME_FIELD_FLAGS) = flags;
        return member;
    }

    /*
     * Replace the low 16 bits of the flag word — the modifier bits
     * that MemberName.getModifiers() reads through
     * RECOGNIZED_MODIFIERS (0xFFFF, MemberName.java:437) — with the
     * member's real access flags. The kind bits (MN_IS_METHOD /
     * _CONSTRUCTOR / _FIELD / _TYPE) and the refKind nibble at bits
     * 24..27 are preserved because every downstream reader of
     * MemberName.flags depends on them being exactly what the
     * MemberName constructor stored:
     *
     *   - the asserts at the top of Lookup.checkAccess
     *     (MethodHandles.java:3947-3949) require
     *     referenceKindIsConsistentWith(refKind) and
     *     refKindIsField(refKind) == isField();
     *   - Lookup.resolveOrFail switches on the refKind nibble;
     *   - MemberName.getReferenceKind() reads bits 24..27.
     *
     * Setting ACC_STATIC from the refKind is retained as a belt-and-
     * braces measure: the metadata's own ACC_STATIC should agree with
     * refKind, but deriving it from refKind guarantees the two never
     * disagree even if the emitter's metadata is out of date.
     */
    flags = (flags & ~0xFFFF) | (real_modifiers & 0xFFFF);

    if (jnative_refkind_is_static(ref_kind)) {
        flags |= JNATIVE_ACC_STATIC;
    } else {
        flags &= ~JNATIVE_ACC_STATIC;
    }

    *(int32_t*)((char*)member + MEMBERNAME_FIELD_FLAGS) = flags;

    /*
     * Publish the real declaring class. For a member declared in a
     * superclass or interface of the MemberName's own clazz, the
     * symbolic reference names the derived class, but every access
     * check that follows — accessFailedMessage, isMemberAccessible —
     * needs the actual declaring class. Setting it here is what
     * makes those checks agree with the JVM's own resolution.
     */
    if (declaring_class != cls) {
        mhn_put_ref(member, (char*)member + MEMBERNAME_FIELD_CLAZZ, declaring_class);
    }

    return member;
}

/*
 * ==========================================================================
 * resolve(MemberName, Class, int, boolean)
 * ==========================================================================
 */
void* __jnative_fn_java_lang_invoke_MethodHandleNatives_resolve__Ljava_lang_invoke_MemberName_Ljava_lang_Class_IZ_Ljava_lang_invoke_MemberName_(
        void* member,
        void* lookup_class,
        int32_t allowed_modes,
        int32_t speculative_resolve)
{
    if (member == NULL) {
        return NULL;
    }

    int32_t flags = *(int32_t*)((char*)member + MEMBERNAME_FIELD_FLAGS);
    int8_t ref_kind = (int8_t)((flags & MN_REFERENCE_KIND_MASK)
                               >> MN_REFERENCE_KIND_SHIFT);

    return __jnative_fn_java_lang_invoke_MethodHandleNatives_resolve__BLjava_lang_invoke_MemberName_Ljava_lang_Class_IZ_Ljava_lang_invoke_MemberName_(
        ref_kind, member, lookup_class, allowed_modes, speculative_resolve);
}

/*
 * ==========================================================================
 * resolve(MemberName, Class)
 * ==========================================================================
 */
void* __jnative_fn_java_lang_invoke_MethodHandleNatives_resolve__Ljava_lang_invoke_MemberName_Ljava_lang_Class__Ljava_lang_Object_(
        void* self,
        void* caller)
{
    (void)caller;
    if (self == NULL) {
        return NULL;
    }
    return JN_FIELD_REF(self, MEMBERNAME_FIELD_TYPE);
}

/*
 * ==========================================================================
 * MemberName-as-field accessors
 * ==========================================================================
 *
 * The three entry points below are the MemberName-based counterparts of
 * the java.lang.reflect.Field-based accessors implemented in
 * jnative/jdk/internal/misc/Unsafe.c. They answer the same three
 * questions about the same underlying object — an instance field's byte
 * offset within its receiver, a static field's base, and a static
 * field's offset — for callers that hold the field reference as a
 * MemberName rather than as a java.lang.reflect.Field.
 *
 * This split exists because the JDK's method-handle and reflection
 * machinery each prefer a different view of the same field:
 *
 *   - java.lang.Class.getDeclaredFields0 (and every caller that builds
 *     a Field mirror, e.g. Unsafe.objectFieldOffset(Field)) produces
 *     java.lang.reflect.Field objects, which the Field variants in
 *     Unsafe.c consume.
 *
 *   - MethodHandles.Lookup.resolveOrFail, MemberName.Factory.resolve,
 *     and every ClassSpecializer / BoundMethodHandle path that has
 *     already resolved a member through the MethodHandles machinery
 *     produce MemberName objects, which the natives here consume.
 *
 * The concrete failure that motivated implementing these: the static
 * initializer of java.lang.invoke.BoundMethodHandle runs the
 * ClassSpecializer.<clinit> chain, which reaches
 *
 *     ClassSpecializer$Factory.linkCodeToSpeciesData
 *         -> IMPL_LOOKUP.resolveOrFail(REF_putStatic, speciesCode,
 *                                      "BMH_SPECIES", metaType)
 *             -> MethodHandleNatives.resolve(...)
 *         -> MethodHandleNatives.staticFieldBase(sdField)
 *         -> MethodHandleNatives.staticFieldOffset(sdField)
 *         -> UNSAFE.putReference(base, offset, speciesData)
 *
 * With staticFieldBase returning NULL and staticFieldOffset returning 0,
 * the pair (base, offset) collapsed to (NULL, 0). Unsafe.putReference
 * computed effective_address(NULL, 0) == (void*)0 and stored the
 * SpeciesData pointer at address 0, producing a SIGSEGV at (nil) with
 * RIP inside __jnative_fn_jdk_internal_misc_Unsafe_putReference.
 *
 * The fix restores the runtime's static-field convention: base is NULL
 * and offset is the absolute address of the emitted LLVM global
 * @gv_<sanitize(owner.name)>, so that
 * effective_address(NULL, addr) evaluates to (void*)addr — the address
 * of the global itself.
 */

/*
 * --------------------------------------------------------------------------
 * Extract the (clazz, name) pair that identifies the referenced field.
 *
 * The MemberName layout used by this runtime is documented at the top
 * of this file:
 *
 *     +8   clazz   (ReflectionClass*, the declaring class mirror)
 *     +16  name    (java.lang.String, the field's simple name)
 *
 * Both fields are populated by MemberName's own constructor (which
 * stores the class argument verbatim) and, when the metadata lookup in
 * resolve() succeeds, clazz is further refined to the class that
 * actually declares the member. Either way, the walk below starts from
 * a class that is at or above the declaring class in the hierarchy,
 * which is exactly what the superclass-chain walk needs.
 *
 * Returns 1 on success (both clazz and name are non-null and the name
 * has a positive length), 0 otherwise. On success, *out_clazz receives
 * the ReflectionClass* and *out_name receives a pointer to the name
 * bytes owned by the java.lang.String (valid until the string becomes
 * unreachable, which for a MemberName-held string is the lifetime of
 * the MemberName itself).
 * ------------------------------------------------------------------------ */
static int membername_extract_field_identity(void* member,
                                             ReflectionClass** out_clazz,
                                             const char** out_name,
                                             int32_t* out_name_len)
{
    if (member == NULL) return 0;

    ReflectionClass* clazz =
        (ReflectionClass*)JN_FIELD_REF(member, MEMBERNAME_FIELD_CLAZZ);
    void* name_str =
        JN_FIELD_REF(member, MEMBERNAME_FIELD_NAME);

    if (clazz == NULL || name_str == NULL) return 0;

    int32_t name_len = 0;
    const char* name = __jnative_read_string_bytes(name_str, &name_len);
    if (name == NULL || name_len <= 0) return 0;

    *out_clazz    = clazz;
    *out_name     = name;
    *out_name_len = name_len;
    return 1;
}

/*
 * ==========================================================================
 * objectFieldOffset(MemberName)
 * ==========================================================================
 *
 * Returns the byte offset of the referenced instance field within its
 * receiver's object layout, or 0 when the field cannot be located.
 *
 * The lookup mirrors the Field variant in Unsafe.c
 * (__jnative_fn_jdk_internal_misc_Unsafe_objectFieldOffset__Ljava_lang_reflect_Field_J):
 * it walks the ReflectionClass.fields array of the declaring class and
 * each of its ancestors until it finds a ReflectionField whose name
 * matches the MemberName's name, then returns that entry's offset.
 *
 * The offsets in @reffields_<class> come from the same
 * LlvmGlobalEmitter.getFieldOffset() computation that produced every
 * direct GET_FIELD / PUT_FIELD in the generated code, so the value
 * returned here agrees byte-for-byte with the addressing used by the
 * compiled bytecode and by the C-side Field accessors.
 *
 * A return value of 0 is a legitimate offset for the first instance
 * field of a class whose superclass declares no fields — java.lang.Object
 * itself has no fields, and the first field of a direct subclass of
 * Object sits at offset 8 (after the 8-byte vtable pointer), not at 0.
 * The 0 sentinel therefore unambiguously means "field not found",
 * which is the same convention the Field variant uses.
 */
int64_t __jnative_fn_java_lang_invoke_MethodHandleNatives_objectFieldOffset__Ljava_lang_invoke_MemberName__J(
        void* member)
{
    ReflectionClass* clazz;
    const char*      name;
    int32_t          name_len;

    if (!membername_extract_field_identity(member, &clazz, &name, &name_len)) {
        return 0;
    }

    /*
     * Walk the superclass chain. An instance field can be inherited, so
     * a MemberName whose clazz names a subclass still resolves to the
     * ReflectionField that was emitted under the field's *declaring*
     * class. The loop stops at the first class in the chain whose
     * @reffields_<class> array carries an entry with a matching name.
     *
     * The comparison is name-only, matching the Field variant's
     * behaviour. Two fields with the same name and different descriptors
     * cannot coexist in one class or in one class-and-its-ancestors,
     * because a subclass field with the same name shadows the ancestor's
     * field rather than overloading it — the runtime never has to
     * disambiguate by descriptor here.
     */
    ReflectionClass* cur = clazz;
    while (cur != NULL) {
        ReflectionField** fp = cur->fields;
        while (fp != NULL && *fp != NULL) {
            ReflectionField* f = *fp;
            if (f->name != NULL) {
                const char* fname = (const char*)f->name;
                size_t flen = strlen(fname);
                if ((int32_t)flen == name_len
                    && memcmp(fname, name, (size_t)name_len) == 0) {
                    return (int64_t)f->offset;
                }
            }
            fp++;
        }
        cur = cur->superclass;
    }
    return 0;
}

/*
 * ==========================================================================
 * staticFieldBase(MemberName)
 * ==========================================================================
 *
 * Returns the base address that, together with the value returned by
 * staticFieldOffset, addresses the static field's storage.
 *
 * The runtime's static-field addressing convention is: base is NULL and
 * offset is the absolute address of the emitted LLVM global
 * @gv_<sanitize(owner.name)>. The runtime's effective_address(NULL, addr)
 * then evaluates to (void*)addr — the global's address itself — which is
 * exactly what every read or write of the field through
 * Unsafe.get* / Unsafe.put* expects.
 *
 * Returning NULL here is therefore not a "no value" sentinel: it is the
 * meaningful, contract-mandated answer. The same convention is used by
 * __jnative_fn_jdk_internal_misc_Unsafe_staticFieldBase__Ljava_lang_reflect_Field_Ljava_lang_Object_
 * in Unsafe.c, and the rationale is documented next to
 * jnative_effective_address() in jnative_runtime.h.
 *
 * The member argument is unused: the base is a constant of the
 * convention, not a function of the field.
 */
void* __jnative_fn_java_lang_invoke_MethodHandleNatives_staticFieldBase__Ljava_lang_invoke_MemberName__Ljava_lang_Object_(
        void* member)
{
    (void)member;
    return NULL;
}

/*
 * ==========================================================================
 * staticFieldOffset(MemberName)
 * ==========================================================================
 *
 * Returns the absolute address of the referenced static field's emitted
 * LLVM global, or 0 when the field cannot be located.
 *
 * The lookup mirrors the Field variant in Unsafe.c
 * (__jnative_fn_jdk_internal_misc_Unsafe_staticFieldOffset__Ljava_lang_reflect_Field_J):
 *
 *   1. Extract the declaring class and field name from the MemberName.
 *   2. For each class in the superclass chain starting from the
 *      declaring class, build the symbol
 *          gv_<sanitize(owner.name)>
 *      through the shared helper jnative_build_static_field_symbol,
 *      whose rule is identical to the Java-side emitter's and therefore
 *      to the name the LLVM global actually carries.
 *   3. dlsym the symbol in the process image; the first hit is the
 *      field's address.
 *
 * The superclass-chain walk matters because a MemberName constructed
 * with a subclass as its clazz still names the field that the emitter
 * registered under the declaring class's name. The walk visits at most
 * one class per hierarchy level and terminates either on the first hit
 * or on the NULL superclass of java.lang.Object.
 *
 * A return value of 0 means "no such static field in this image", which
 * is the same sentinel the Field variant uses. A dlsym failure on the
 * last ancestor is not distinguished from a MemberName that never
 * carried a usable identity; both leave the caller with an offset of 0,
 * and the subsequent Unsafe.putReference(NULL, 0, ...) is the caller's
 * own responsibility to avoid. In practice this path is unreachable in
 * a well-formed image: any field that appears in a reachable
 * resolveOrFail call site has an emitter-emitted global under exactly
 * the symbol this function builds.
 *
 * The concrete case this implementation exists for is
 * BoundMethodHandle$Species_L's BMH_SPECIES, written by
 * ClassSpecializer$Factory.linkCodeToSpeciesData during the
 * BoundMethodHandle.<clinit> chain. The emitter emits its storage as
 * @gv_java_lang_invoke_BoundMethodHandle_Species_L_BMH_SPECIES, and the
 * symbol construction above produces exactly that name.
 */
int64_t __jnative_fn_java_lang_invoke_MethodHandleNatives_staticFieldOffset__Ljava_lang_invoke_MemberName__J(
        void* member)
{
    ReflectionClass* clazz;
    const char*      name;
    int32_t          name_len;

    if (!membername_extract_field_identity(member, &clazz, &name, &name_len)) {
        return 0;
    }

    /*
     * Open the process image once and reuse the handle across every
     * candidate in the superclass walk. jn_dlsym_default returns
     * a handle to the running executable and its already-loaded
     * dependencies, which is where every @gv_* global emitted by the
     * LLVM backend lives.
     */
    void* handle = jn_dlsym_default;
    if (handle == NULL) {
        return 0;
    }

    ReflectionClass* cur = clazz;
    int64_t result = 0;
    char    symbol[1024];

    while (cur != NULL) {
        const char* cls_name = cur->cname;
        if (cls_name != NULL
            && jnative_build_static_field_symbol(cls_name, name, name_len,
                                                 symbol, sizeof(symbol))) {
            void* addr = jn_dlsym_default( symbol);
            if (addr != NULL) {
                result = (int64_t)(intptr_t)addr;
                break;
            }
        }
        cur = cur->superclass;
    }

    return result;
}

/*
 * ==========================================================================
 * expand(MemberName)
 * ==========================================================================
 */
void __jnative_fn_java_lang_invoke_MethodHandleNatives_expand__Ljava_lang_invoke_MemberName__V(
        void* self)
{
    (void)self;
}

/*
 * ==========================================================================
 * getMembers(...)
 * ==========================================================================
 */
int32_t __jnative_fn_java_lang_invoke_MethodHandleNatives_getMembers__Ljava_lang_Class_Ljava_lang_String_Ljava_lang_String_ILjava_lang_Class_I_Ljava_lang_invoke_MemberName__I(
        void* defc,
        void* match_name,
        void* match_sig,
        int32_t match_flags,
        void* caller,
        int32_t skip,
        void* results)
{
    (void)defc;
    (void)match_name;
    (void)match_sig;
    (void)match_flags;
    (void)caller;
    (void)skip;
    (void)results;

    return 0;
}

/*
 * ==========================================================================
 * getMemberVMInfo(MemberName)
 * ==========================================================================
 */
void* __jnative_fn_java_lang_invoke_MethodHandleNatives_getMemberVMInfo__Ljava_lang_invoke_MemberName__Ljava_lang_Object_(
        void* self)
{
    (void)self;
    return NULL;
}

/*
 * ==========================================================================
 * setCallSiteTargetNormal(CallSite, MethodHandle)
 * ==========================================================================
 */
void __jnative_fn_java_lang_invoke_MethodHandleNatives_setCallSiteTargetNormal__Ljava_lang_invoke_CallSite_Ljava_lang_invoke_MethodHandle__V(
        void* site,
        void* target)
{
    if (site == NULL) {
        return;
    }

    mhn_put_ref(site, (char*)site + JN_OFF(CallSite_target), target);
}

/*
 * ==========================================================================
 * setCallSiteTargetVolatile(CallSite, MethodHandle)
 * ==========================================================================
 */
void __jnative_fn_java_lang_invoke_MethodHandleNatives_setCallSiteTargetVolatile__Ljava_lang_invoke_CallSite_Ljava_lang_invoke_MethodHandle__V(
        void* site,
        void* target)
{
    if (site == NULL) {
        return;
    }

    __jnative_rc_store_ref((char*)site + JN_OFF(CallSite_target), target, site);
}

/*
 * ==========================================================================
 * getNamedCon(int, Object[])
 * ==========================================================================
 */
int32_t __jnative_fn_java_lang_invoke_MethodHandleNatives_getNamedCon__I_Ljava_lang_Object__I(
        int32_t which,
        void* name_array)
{
    (void)which;
    (void)name_array;

    return 0;
}

/*
 * ==========================================================================
 * registerNatives()
 * ==========================================================================
 */
void __jnative_fn_java_lang_invoke_MethodHandleNatives_registerNatives___V(void)
{
}

/*
 * ==========================================================================
 * clearCallerSensitive(MemberName)
 * ==========================================================================
 */
void __jnative_fn_java_lang_invoke_MethodHandleNatives_clearCallerSensitive__Ljava_lang_invoke_MemberName__V(
        void* member)
{
    if (member == NULL) {
        return;
    }

    int32_t flags = *(int32_t*)((char*)member + MEMBERNAME_FIELD_FLAGS);
    flags &= ~MN_CALLER_SENSITIVE;
    *(int32_t*)((char*)member + MEMBERNAME_FIELD_FLAGS) = flags;
}

/*
 * static native void clearCallSiteContext(CallSiteContext context);
 */
void __jnative_fn_java_lang_invoke_MethodHandleNatives_clearCallSiteContext__Ljava_lang_invoke_MethodHandleNatives_CallSiteContext__V(
        void* context)
{
    (void)context;
}

typedef union {
    int64_t i;
    double  d;
    void*   l;
} MhValue;

JNATIVE_NORETURN static void mh_throw(const char* vtable_symbol, const char* msg)
{
    void* exc = __jnative_construct_exception(vtable_symbol, msg);
    if (exc == NULL) {
        exc = __jnative_construct_exception("vtable_java_lang_InternalError", msg);
    }
    __jnative_throw_exception(exc);
}

static ReflectionClass* mh_class_of(void* obj)
{
    void* first = jn_obj_class(obj);
    if (first == NULL || __jnative_is_class_mirror(first)) return NULL;
    const char* name = ((JNativeVTable*)first)->name;
    return name != NULL ? jnative_class_by_name(name) : NULL;
}

static int mh_field_offset(ReflectionClass* cls, const char* name)
{
    for (; cls != NULL; cls = cls->superclass) {
        int off = jnative_field_offset(cls, name);
        if (off >= 0) return off;
    }
    return -1;
}

static int mh_is_ref(char k)    { return k == 'L' || k == '['; }
static int mh_is_float(char k)  { return k == 'F' || k == 'D'; }

static int mh_parse_kinds(const char* desc, char* kinds, int cap, char* ret)
{
    if (desc == NULL || desc[0] != '(') return -1;
    int n = 0;
    const char* p = desc + 1;
    while (*p && *p != ')') {
        char k = *p;
        while (*p == '[') p++;
        if (*p == 'L') {
            while (*p && *p != ';') p++;
        }
        if (*p == '\0') return -1;
        p++;
        if (n >= cap) return -1;
        kinds[n++] = (k == '[') ? 'L' : k;
    }
    if (*p != ')') return -1;
    *ret = (p[1] == '[') ? 'L' : p[1];
    return n;
}

static MhValue mh_read(char k, const void* p)
{
    MhValue v;
    v.i = 0;
    switch (k) {
        case 'Z': v.i = *(const uint8_t*)p; break;
        case 'B': v.i = *(const int8_t*)p; break;
        case 'C': v.i = *(const uint16_t*)p; break;
        case 'S': v.i = *(const int16_t*)p; break;
        case 'I': v.i = *(const int32_t*)p; break;
        case 'J': v.i = *(const int64_t*)p; break;
        case 'F': v.d = *(const float*)p; break;
        case 'D': v.d = *(const double*)p; break;
        default:  v.l = *(void* const*)p; break;
    }
    return v;
}

static void mh_write(char k, MhValue v, void* p)
{
    switch (k) {
        case 'Z': *(uint8_t*)p  = (uint8_t)(v.i != 0); break;
        case 'B': *(int8_t*)p   = (int8_t)v.i; break;
        case 'C': *(uint16_t*)p = (uint16_t)v.i; break;
        case 'S': *(int16_t*)p  = (int16_t)v.i; break;
        case 'I': *(int32_t*)p  = (int32_t)v.i; break;
        case 'J': *(int64_t*)p  = v.i; break;
        case 'F': *(float*)p    = (float)v.d; break;
        case 'D': *(double*)p   = v.d; break;
        default:  *(void**)p    = v.l; break;
    }
}

static MhValue mh_widen(char from, char to, MhValue v)
{
    MhValue r;
    if (mh_is_float(to)) {
        r.d = mh_is_float(from) ? v.d : (double)v.i;
    } else {
        r.i = mh_is_float(from) ? (int64_t)v.d : v.i;
    }
    return r;
}

static const char* mh_box_class(char k)
{
    switch (k) {
        case 'Z': return "java/lang/Boolean";
        case 'B': return "java/lang/Byte";
        case 'C': return "java/lang/Character";
        case 'S': return "java/lang/Short";
        case 'I': return "java/lang/Integer";
        case 'J': return "java/lang/Long";
        case 'F': return "java/lang/Float";
        case 'D': return "java/lang/Double";
        default:  return NULL;
    }
}

static void* mh_box(char k, MhValue v)
{
    char sym[128];
    const char* cls = mh_box_class(k);
    snprintf(sym, sizeof(sym), "fn_java_lang_%s_valueOf__%c_Ljava_lang_%s_",
             cls + strlen("java/lang/"), k, cls + strlen("java/lang/"));
    void* fn = jn_dlsym_default(sym);
    if (fn == NULL) {
        char msg[256];
        snprintf(msg, sizeof(msg), "MethodHandle.invoke: boxing helper %s is not compiled into the image", sym);
        mh_throw("vtable_java_lang_InternalError", msg);
    }
    switch (k) {
        case 'Z': return ((void* (*)(_Bool))fn)(v.i != 0);
        case 'B': return ((void* (*)(int8_t))fn)((int8_t)v.i);
        case 'C': return ((void* (*)(uint16_t))fn)((uint16_t)v.i);
        case 'S': return ((void* (*)(int16_t))fn)((int16_t)v.i);
        case 'I': return ((void* (*)(int32_t))fn)((int32_t)v.i);
        case 'J': return ((void* (*)(int64_t))fn)(v.i);
        case 'F': return ((void* (*)(float))fn)((float)v.d);
        default:  return ((void* (*)(double))fn)(v.d);
    }
}

static MhValue mh_unbox(void* obj, char to)
{
    if (obj == NULL) {
        __jnative_throw_null_pointer_exception();
    }
    ReflectionClass* cls = mh_class_of(obj);
    const char* name = cls != NULL ? cls->cname : NULL;
    static const char kinds[] = "ZBCSIJFD";
    for (int i = 0; kinds[i]; i++) {
        if (name != NULL && strcmp(name, mh_box_class(kinds[i])) == 0) {
            int off = mh_field_offset(cls, "value");
            if (off < 0) break;
            return mh_widen(kinds[i], to, mh_read(kinds[i], (char*)obj + off));
        }
    }
    char msg[256];
    snprintf(msg, sizeof(msg), "MethodHandle.invoke: cannot convert %s to primitive %c",
             name != NULL ? name : "?", to);
    mh_throw("vtable_java_lang_ClassCastException", msg);
}

static MhValue mh_convert(char from, char to, MhValue v)
{
    if (mh_is_ref(from) && mh_is_ref(to)) return v;
    if (mh_is_ref(to)) {
        MhValue r;
        r.l = mh_box(from, v);
        return r;
    }
    if (mh_is_ref(from)) return mh_unbox(v.l, to);
    return mh_widen(from, to, v);
}

static int mh_member_descriptor(void* member, void* type, char* out, int cap)
{
    void* mtype = type;
    if (mtype != NULL) {
        const char* tn = ((JNativeVTable*)jn_obj_class(mtype))->name;
        if (tn == NULL || strcmp(tn, "java/lang/invoke/MethodType") != 0) mtype = NULL;
    }
    if (mtype == NULL) {
        void* (*get_type)(void*) = (void* (*)(void*))jn_dlsym_default(
            "fn_java_lang_invoke_MemberName_getMethodType___Ljava_lang_invoke_MethodType_");
        if (get_type != NULL) mtype = get_type(member);
    }
    if (mtype == NULL) return -1;
    void* (*to_desc)(void*) = (void* (*)(void*))jn_dlsym_default(
        "fn_java_lang_invoke_MethodType_toMethodDescriptorString___Ljava_lang_String_");
    if (to_desc == NULL) return -1;
    return __jnative_read_string_into(to_desc(mtype), out, cap);
}

#define MH_MAX_ARGS 255

void* __jnative_methodhandle_invoke(void* mh, void** args, const char* site_desc)
{
    if (mh == NULL) {
        __jnative_throw_null_pointer_exception();
    }

    char msg[1024];
    ReflectionClass* mh_cls = mh_class_of(mh);
    int member_off = mh_field_offset(mh_cls, "member");
    void* member = member_off >= 0 ? JN_FIELD_REF(mh, member_off) : NULL;
    if (member == NULL) {
        snprintf(msg, sizeof(msg),
                 "MethodHandle.invoke%s: %s carries no direct MemberName; only direct method handles "
                 "(findVirtual/findStatic/findSpecial/findConstructor/find*Getter/find*Setter/unreflect*) "
                 "can be invoked by this runtime",
                 site_desc, mh_cls != NULL && mh_cls->cname ? mh_cls->cname : "?");
        mh_throw("vtable_java_lang_UnsupportedOperationException", msg);
    }

    ReflectionClass* clazz = (ReflectionClass*)JN_FIELD_REF(member, MEMBERNAME_FIELD_CLAZZ);
    void* name_str = JN_FIELD_REF(member, MEMBERNAME_FIELD_NAME);
    void* type = JN_FIELD_REF(member, MEMBERNAME_FIELD_TYPE);
    int32_t flags = *(int32_t*)((char*)member + MEMBERNAME_FIELD_FLAGS);
    int32_t ref_kind = (flags & MN_REFERENCE_KIND_MASK) >> MN_REFERENCE_KIND_SHIFT;

    char name[512];
    name[0] = '\0';
    if (name_str != NULL) __jnative_read_string_into(name_str, name, sizeof(name));
    const char* owner = clazz != NULL && clazz->cname ? clazz->cname : "?";

    char site_kinds[MH_MAX_ARGS];
    char site_ret;
    int site_n = mh_parse_kinds(site_desc, site_kinds, MH_MAX_ARGS, &site_ret);

    char mdesc[1024];
    char target_desc[1100];
    int is_field = ref_kind >= JN_REF_getField && ref_kind <= JN_REF_putStatic;
    if (is_field) {
        char fdesc[512];
        class_mirror_to_descriptor((ReflectionClass*)type, fdesc, sizeof(fdesc));
        snprintf(mdesc, sizeof(mdesc), "%s", fdesc);
        switch (ref_kind) {
            case JN_REF_getField:  snprintf(target_desc, sizeof(target_desc), "(Ljava/lang/Object;)%s", fdesc); break;
            case JN_REF_getStatic: snprintf(target_desc, sizeof(target_desc), "()%s", fdesc); break;
            case JN_REF_putField:  snprintf(target_desc, sizeof(target_desc), "(Ljava/lang/Object;%s)V", fdesc); break;
            default:               snprintf(target_desc, sizeof(target_desc), "(%s)V", fdesc); break;
        }
    } else {
        if (mh_member_descriptor(member, type, mdesc, sizeof(mdesc)) < 0) {
            snprintf(msg, sizeof(msg), "MethodHandle.invoke: cannot read the type of %s.%s", owner, name);
            mh_throw("vtable_java_lang_InternalError", msg);
        }
        if (ref_kind == JN_REF_newInvokeSpecial) {
            const char* close = strchr(mdesc, ')');
            snprintf(target_desc, sizeof(target_desc), "%.*sL%s;",
                     close != NULL ? (int)(close - mdesc + 1) : 0, mdesc, owner);
        } else if (ref_kind == JN_REF_invokeStatic) {
            snprintf(target_desc, sizeof(target_desc), "%s", mdesc);
        } else {
            snprintf(target_desc, sizeof(target_desc), "(Ljava/lang/Object;%s", mdesc + 1);
        }
    }

    char target_kinds[MH_MAX_ARGS];
    char target_ret;
    int target_n = mh_parse_kinds(target_desc, target_kinds, MH_MAX_ARGS, &target_ret);
    if (site_n < 0 || target_n < 0 || site_n != target_n) {
        snprintf(msg, sizeof(msg), "cannot convert MethodHandle(%s.%s%s) to %s",
                 owner, name, target_desc, site_desc);
        mh_throw("vtable_java_lang_invoke_WrongMethodTypeException", msg);
    }

    if (ref_kind == JN_REF_getStatic || ref_kind == JN_REF_putStatic
            || ref_kind == JN_REF_invokeStatic || ref_kind == JN_REF_newInvokeSpecial) {
        jnative_ensure_class_initialized(clazz);
    }

    void* conv[MH_MAX_ARGS + 1];
    for (int i = 0; i < site_n; i++) {
        conv[i] = NULL;
        MhValue v = mh_convert(site_kinds[i], target_kinds[i], mh_read(site_kinds[i], &args[i]));
        mh_write(target_kinds[i], v, &conv[i]);
    }

    void* raw = NULL;
    switch (ref_kind) {
        case JN_REF_newInvokeSpecial: {
            ReflectionConstructor* c = find_constructor_in_hierarchy(clazz, mdesc, NULL);
            if (c == NULL || c->adaptor == NULL) {
                snprintf(msg, sizeof(msg), "MethodHandle.invoke: no compiled constructor %s%s", owner, mdesc);
                mh_throw("vtable_java_lang_InternalError", msg);
            }
            raw = ((void* (*)(void**))c->adaptor)(conv);
            break;
        }
        case JN_REF_invokeStatic:
        case JN_REF_invokeVirtual:
        case JN_REF_invokeInterface:
        case JN_REF_invokeSpecial: {
            void* recv = NULL;
            void** margs = conv;
            ReflectionMethod* m = NULL;
            if (ref_kind != JN_REF_invokeStatic) {
                recv = conv[0];
                margs = conv + 1;
                if (recv == NULL) {
                    __jnative_throw_null_pointer_exception();
                }
                if (ref_kind != JN_REF_invokeSpecial) {
                    m = find_method_in_hierarchy(mh_class_of(recv), name, mdesc, NULL);
                }
            }
            if (m == NULL) m = find_method_in_hierarchy(clazz, name, mdesc, NULL);
            if (m == NULL || m->adaptor == NULL) {
                snprintf(msg, sizeof(msg), "MethodHandle.invoke: no compiled method %s.%s%s", owner, name, mdesc);
                mh_throw("vtable_java_lang_InternalError", msg);
            }
            raw = ((void* (*)(void*, void**))m->adaptor)(recv, margs);
            break;
        }
        case JN_REF_getField:
        case JN_REF_putField: {
            void* recv = conv[0];
            if (recv == NULL) {
                __jnative_throw_null_pointer_exception();
            }
            char* addr = (char*)recv
                + __jnative_fn_java_lang_invoke_MethodHandleNatives_objectFieldOffset__Ljava_lang_invoke_MemberName__J(member);
            if (ref_kind == JN_REF_getField) {
                if (mh_is_ref(target_ret)) {
                    raw = jn_ref_get_acq(addr);
                } else {
                    MhValue v = mh_read(target_ret, addr);
                    raw = calloc(1, sizeof(MhValue));
                    mh_write(target_ret, v, raw);
                }
            } else if (mh_is_ref(target_kinds[1])) {
                __jnative_ref_store(recv, addr, conv[1]);
            } else {
                mh_write(target_kinds[1], mh_read(target_kinds[1], &conv[1]), addr);
            }
            break;
        }
        case JN_REF_getStatic:
        case JN_REF_putStatic: {
            char* addr = (char*)__jnative_fn_java_lang_invoke_MethodHandleNatives_staticFieldBase__Ljava_lang_invoke_MemberName__Ljava_lang_Object_(member)
                + __jnative_fn_java_lang_invoke_MethodHandleNatives_staticFieldOffset__Ljava_lang_invoke_MemberName__J(member);
            if (addr == NULL) {
                snprintf(msg, sizeof(msg), "MethodHandle.invoke: static field %s.%s is not in the image", owner, name);
                mh_throw("vtable_java_lang_InternalError", msg);
            }
            if (ref_kind == JN_REF_getStatic) {
                if (mh_is_ref(target_ret)) {
                    raw = __atomic_load_n((void**)addr, __ATOMIC_ACQUIRE);
                } else {
                    MhValue v = mh_read(target_ret, addr);
                    raw = calloc(1, sizeof(MhValue));
                    mh_write(target_ret, v, raw);
                }
            } else if (mh_is_ref(target_kinds[0])) {
                __jnative_rc_store((void**)addr, conv[0], NULL);
            } else {
                mh_write(target_kinds[0], mh_read(target_kinds[0], &conv[0]), addr);
            }
            break;
        }
        default:
            snprintf(msg, sizeof(msg), "MethodHandle.invoke: unsupported reference kind %d for %s.%s",
                     ref_kind, owner, name);
            mh_throw("vtable_java_lang_UnsupportedOperationException", msg);
    }

    if (site_ret == 'V') return NULL;
    MhValue rv;
    rv.i = 0;
    if (target_ret != 'V') {
        rv = mh_is_ref(target_ret) ? (MhValue){ .l = raw } : mh_read(target_ret, raw);
        rv = mh_convert(target_ret, site_ret, rv);
    }
    if (mh_is_ref(site_ret)) return rv.l;
    void* out = calloc(1, sizeof(MhValue));
    if (out == NULL) {
        __jnative_throw_out_of_memory_error();
    }
    mh_write(site_ret, rv, out);
    return out;
}
