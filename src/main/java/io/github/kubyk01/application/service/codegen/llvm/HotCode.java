package io.github.kubyk01.application.service.codegen.llvm;

import io.github.kubyk01.domain.ir.TargetPlatform;

import java.util.Locale;

/** Which targets can replace the code of a running method (JIT and hot reload), and how methods prepare for it. */
public final class HotCode {

    /** One 5-byte nop at the entry; the runtime turns it into a jump to the new code. */
    static final String PATCHABLE = " \"patchable-function-entry\"=\"" + JNativeLayout.get("JN_PATCH_ENTRY_SIZE") + "\"";

    private HotCode() {}

    public static boolean windows(TargetPlatform target) {
        return "x86_64-pc-windows-msvc".equalsIgnoreCase(target.triple())
            && !"off".equalsIgnoreCase(System.getProperty("jnative.jit"));
    }

    public static boolean supports(TargetPlatform target) {
        return windows(target) || linux(target);
    }

    public static boolean linux(TargetPlatform target) {
        if ("off".equalsIgnoreCase(System.getProperty("jnative.jit"))) return false;
        String triple = target.triple().toLowerCase(Locale.ROOT);
        return (triple.startsWith("x86_64-") || triple.startsWith("amd64-"))
            && triple.contains("-linux") && !triple.contains("musl") && !triple.contains("android");
    }
}
