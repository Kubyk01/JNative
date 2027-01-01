package io.github.kubyk01.application.service.codegen.llvm;

import io.github.kubyk01.domain.ir.TargetPlatform;

import java.util.List;
import java.util.Locale;

/** Which targets can replace the code of a running method (JIT and hot reload), and how methods prepare for it. */
public final class HotCode {

    /**
     * x86-64: one 5-byte nop at the entry; the runtime turns it into a jump to the new code. The branch of the other
     * processors does not reach everything, so it only leads to the room in front of the function, for a jump that does.
     */
    static String patchable(TargetPlatform target) {
        // Windows compares the start of a function with its unwind table: no nop there. The linker leaves the room.
        if (target.isWindows() && target.arch().equals("aarch64")) return " align 16";
        return switch (target.arch()) {
            case "aarch64" -> " \"patchable-function-entry\"=\"1\" \"patchable-function-prefix\"=\"4\" align 16";
            // LLVM would write two short nops at the entry, and a thread can stop between them.
            case "riscv64" -> " \"patchable-function-prefix\"=\"16\" align 16 prologue i32 19";
            case "powerpc64le" -> " \"patchable-function-entry\"=\"1\" \"patchable-function-prefix\"=\"6\" align 16";
            // One nop as long as a jump to anywhere. The frames are chained for the samples.
            case "s390x" -> " \"fentry-call\"=\"true\" \"mnop-mcount\" \"backchain\" align 16";
            // LLVM has no nop of 5 bytes for 32-bit x86 and no such attribute for 32-bit ARM.
            case "i686" -> " align 16 prologue [5 x i8] c\"\\0F\\1F\\44\\00\\08\"";
            case "armv7" -> " align 16 prefix [2 x i32] [i32 -484380672, i32 -484380672] prologue i32 -484380672";
            default -> " \"patchable-function-entry\"=\"" + JNativeLayout.get("JN_PATCH_ENTRY_SIZE") + "\"";
        };
    }

    private HotCode() {}

    /** The other targets: the LLVM library of the machine builds the methods of the application again. */
    public static boolean application(TargetPlatform target) {
        String triple = target.triple().toLowerCase(Locale.ROOT);
        return !"off".equalsIgnoreCase(System.getProperty("jnative.jit")) && !regions(target)
            && (triple.contains("-windows-msvc") || triple.contains("-darwin")
                || (triple.contains("-linux") && !triple.contains("musl") && !triple.contains("android")));
    }

    public static boolean supports(TargetPlatform target) {
        return application(target) || regions(target);
    }

    /** The linker of Windows sorts by what follows the "$": the runtime has the first and the last record. */
    static String loopSection(TargetPlatform target) { return target.isWindows() ? "jn_loops$m" : "jn_loops"; }

    /** The program carries its bitcode, measures itself and builds whatever is hot again, libraries included. */
    public static boolean regions(TargetPlatform target) {
        String jit = System.getProperty("jnative.jit");
        if ("off".equalsIgnoreCase(jit) || "application".equalsIgnoreCase(jit)) return false;
        String triple = target.triple().toLowerCase(Locale.ROOT);
        // Nobody publishes a 32-bit LLVM for Windows that is new enough to read the bitcode.
        if (triple.contains("-windows-msvc")) {
            return List.of("x86_64", "aarch64").contains(target.arch()) || target.arch().equals("i686") && "region".equalsIgnoreCase(jit);
        }
        return List.of("x86_64", "aarch64", "riscv64", "powerpc64le", "s390x", "i686", "armv7").contains(target.arch())
            && triple.contains("-linux") && !triple.contains("musl") && !triple.contains("android");
    }
}
