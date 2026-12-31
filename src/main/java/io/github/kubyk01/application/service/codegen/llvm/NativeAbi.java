package io.github.kubyk01.application.service.codegen.llvm;

import io.github.kubyk01.domain.ir.TargetPlatform;

/** Where C passes arguments in another way than the types of the generated code say. */
final class NativeAbi {

    /** An int travels in a 64-bit register, and C relies on the upper half of it. */
    private final boolean extends32;
    private final boolean narrow;
    private final boolean ownJump;

    NativeAbi(TargetPlatform target) {
        extends32 = switch (target.arch()) {
            case "riscv64", "powerpc64", "powerpc64le", "s390x" -> true;
            default -> false;
        };
        narrow = target.is32Bit();
        ownJump = jumpsToHandlers(target) && !target.arch().equals("x86_64");
    }

    /** Exceptions jump to their handler. Elsewhere they unwind, but the JIT cannot register the tables of ARM. */
    static boolean jumpsToHandlers(TargetPlatform target) {
        return target.isWindows() || target.arch().equals("armv7");
    }

    String adapt(String text) {
        // size_t has 32 bits there.
        if (narrow) text = text.replace("@calloc(", "@__jnative_calloc(");
        if (ownJump) text = text.replace("@_setjmp(", "@__jnative_setjmp(");
        if (!extends32) return text;
        StringBuilder out = new StringBuilder(text.length() + text.length() / 32);
        for (int start = 0; start < text.length(); ) {
            int end = text.indexOf('\n', start);
            end = end < 0 ? text.length() : end + 1;
            if (text.startsWith("define ", start) || text.startsWith("declare ", start)) header(text, start, end, out);
            else body(text, start, end, out);
            start = end;
        }
        return out.toString();
    }

    private static void header(String text, int start, int end, StringBuilder out) {
        int at = text.indexOf(" @", start, end);
        if (at < 0 || text.startsWith(" @llvm.", at)) {
            out.append(text, start, end);
            return;
        }
        int type = text.lastIndexOf(' ', at - 1) + 1;
        String extension = switch (text.substring(type, at)) {
            case "i32", "i8" -> "signext ";
            case "i16", "i1" -> "zeroext ";
            default -> "";
        };
        out.append(text, start, type).append(extension);
        // Generated functions do not rely on it, so nobody has to do it for them.
        if (text.startsWith("define ", start) || text.startsWith(" @fn_", at)) out.append(text, type, end);
        else arguments(text, type, text.indexOf('(', at), end, out);
    }

    /** Calls through a pointer: it can lead to C. */
    private static void body(String text, int start, int end, StringBuilder out) {
        int call = text.indexOf("call ", start, end), invoke = call < 0 ? text.indexOf("invoke ", start, end) : call;
        int open = invoke < 0 ? -1 : text.indexOf('(', invoke, end);
        // The first parenthesis can also belong to the type of the function.
        while (open >= 0 && !throughPointer(text, open)) open = text.indexOf('(', open + 1, end);
        if (open < 0) out.append(text, start, end);
        else arguments(text, start, open, end, out);
    }

    private static boolean throughPointer(String text, int open) {
        int at = open - 1;
        while (at >= 0 && (Character.isLetterOrDigit(text.charAt(at)) || "._-$".indexOf(text.charAt(at)) >= 0)) at--;
        return at >= 0 && at < open - 1 && text.charAt(at) == '%';
    }

    private static void arguments(String text, int from, int open, int end, StringBuilder out) {
        int depth = 0, copied = from;
        for (int i = open; i >= 0 && i < end; i++) {
            char c = text.charAt(i);
            if (c == '(' || c == '[' || c == '{') depth++;
            else if (c == ')' || c == ']' || c == '}') {
                if (--depth == 0) break;
            }
            if (depth != 1 || (i != open && c != ',')) continue;
            int type = i == open ? i + 1 : i + 2;
            if (!text.startsWith("i32", type) || " ,)".indexOf(text.charAt(type + 3)) < 0) continue;
            out.append(text, copied, type + 3).append(" signext");
            copied = type + 3;
        }
        out.append(text, copied, end);
    }
}
