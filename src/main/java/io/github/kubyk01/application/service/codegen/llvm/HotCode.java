package io.github.kubyk01.application.service.codegen.llvm;

import io.github.kubyk01.domain.ir.TargetPlatform;

import java.util.Locale;

/** Which targets can replace the code of a running method (JIT and hot reload), and how methods prepare for it. */
public final class HotCode {

    /** One 5-byte nop at the entry; the runtime turns it into a jump to the new code. */
    static final String PATCHABLE = " \"patchable-function-entry\"=\"" + JNativeLayout.get("JN_PATCH_ENTRY_SIZE") + "\"";

    private HotCode() {}

    /** The other targets: the LLVM library of the machine builds the methods of the application again. */
    public static boolean application(TargetPlatform target) {
        String triple = target.triple().toLowerCase(Locale.ROOT);
        return !"off".equalsIgnoreCase(System.getProperty("jnative.jit")) && !linux(target)
            && (triple.contains("-windows-msvc") || triple.contains("-darwin")
                || (triple.contains("-linux") && !triple.contains("musl") && !triple.contains("android")));
    }

    public static boolean supports(TargetPlatform target) {
        return application(target) || linux(target);
    }

    public static boolean linux(TargetPlatform target) {
        String jit = System.getProperty("jnative.jit");
        if ("off".equalsIgnoreCase(jit) || "application".equalsIgnoreCase(jit)) return false;
        String triple = target.triple().toLowerCase(Locale.ROOT);
        return (triple.startsWith("x86_64-") || triple.startsWith("amd64-"))
            && triple.contains("-linux") && !triple.contains("musl") && !triple.contains("android");
    }
}
