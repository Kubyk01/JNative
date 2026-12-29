package io.github.kubyk01.application.service.reload;

import io.github.kubyk01.application.service.codegen.llvm.speculative_optimisation.SpeculativeOptimization;

import java.io.IOException;
import java.io.UncheckedIOException;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.Path;
import java.util.Collection;
import java.util.HashMap;
import java.util.HashSet;
import java.util.Map;
import java.util.Set;
import java.util.regex.Pattern;

/** Everything that generated units define: where it is, and a hash of its text. */
final class IrDefinitions {

    enum Kind { FUNCTION, CONSTANT, DATA }

    /** {@code visible}: other units can refer to it. {@code fallback}: the runtime may have a better one. */
    record Definition(Path unit, int start, int end, long hash, Kind kind, boolean visible, boolean fallback) {}

    static final Pattern NAME = Pattern.compile("@([\\w.$]+)");
    private static final Pattern LOCAL = Pattern.compile("\\b(hidden|internal|private)\\b");
    private static final Pattern ADAPTOR = Pattern.compile("bitcast \\(i8\\* \\([i8*, ]+\\)\\* @[\\w.$]+ to i8\\*\\)");
    private static final byte[] FUNCTION_END = "\n}\n".getBytes(StandardCharsets.US_ASCII);

    final Map<String, Definition> byName = new HashMap<>();
    /** Functions that units call and no unit defines: the ones of the C runtime. */
    final Set<String> runtime = new HashSet<>();

    static IrDefinitions of(Collection<Path> units) throws IOException {
        IrDefinitions all = new IrDefinitions();
        try {
            units.parallelStream().filter(u -> !u.toString().endsWith(".s")).map(IrDefinitions::scan).forEach(part -> {
                synchronized (all) {
                    // Units may repeat a definition, but only with the same text.
                    all.byName.putAll(part.byName);
                    all.runtime.addAll(part.runtime);
                }
            });
        } catch (UncheckedIOException e) {
            throw e.getCause();
        }
        all.runtime.removeAll(all.byName.keySet());
        return all;
    }

    /** A text constant: its name says what it contains. */
    static boolean text(String name) {
        return name.startsWith("jstr_") || name.startsWith(".str.") || name.startsWith("strbytes_");
    }

    /** The text that the positions of the definitions refer to. */
    static String source(Path unit) throws IOException {
        return SpeculativeOptimization.remove(Files.readString(unit, StandardCharsets.ISO_8859_1));
    }

    static String read(Definition d) throws IOException {
        return source(d.unit()).substring(d.start(), d.end());
    }

    private static IrDefinitions scan(Path unit) {
        IrDefinitions out = new IrDefinitions();
        byte[] b;
        try {
            b = source(unit).getBytes(StandardCharsets.ISO_8859_1);
        } catch (IOException e) {
            throw new UncheckedIOException(e);
        }
        Set<String> declared = new HashSet<>();
        for (int line = 0, next; line < b.length; line = next) {
            next = lineEnd(b, line);
            boolean function = starts(b, line, "define ");
            if (starts(b, line, "declare ")) {
                String name = name(b, line, next);
                if (!name.startsWith("llvm.")) declared.add(name);
            }
            if (!function && b[line] != '@') continue;
            String name = name(b, line, next);
            String head = new String(b, line, Math.min(next - line, name.length() + 80), StandardCharsets.ISO_8859_1);
            if (function) {
                head = head.substring(0, head.indexOf('@'));
                next = find(b, FUNCTION_END, next - 1) + FUNCTION_END.length;
            } else {
                head = head.substring(name.length() + 1);
                if (head.startsWith(" = external ") || head.startsWith(" = extern_weak ")) continue;
                next = dataEnd(b, line);
            }
            if (text(name)) continue;
            Kind kind = function ? Kind.FUNCTION : head.matches("(?s) = [\\w ]*?\\bconstant .*") ? Kind.CONSTANT : Kind.DATA;
            String linkage = function ? head : head.replaceFirst("(?s)\\b(constant|global) .*", "");
            byte[] content = b;
            int from = line, to = next;
            if (name.startsWith("refmethod_") || name.startsWith("refctor_")) {
                // It has a function for calls only if something uses the method. The running program keeps its own record.
                content = ADAPTOR.matcher(new String(b, line, next - line, StandardCharsets.ISO_8859_1)).replaceAll("null")
                    .getBytes(StandardCharsets.ISO_8859_1);
                from = 0;
                to = content.length;
            }
            out.byName.put(name, new Definition(unit, line, next, hash(content, from, to), kind, !LOCAL.matcher(linkage).find(),
                linkage.contains("weak ")));
        }
        // A declaration alone does not mean that the function exists.
        for (Definition d : out.byName.values()) {
            if (d.kind != Kind.FUNCTION) continue;
            for (int i = d.start; i < d.end; i++) {
                if (b[i] != '@') continue;
                int end = i + 1;
                while (part(b[end])) end++;
                String name = new String(b, i + 1, end - i - 1, StandardCharsets.ISO_8859_1);
                if (declared.contains(name)) out.runtime.add(name);
                i = end;
            }
        }
        return out;
    }

    private static boolean part(byte c) {
        return c >= 'a' && c <= 'z' || c >= 'A' && c <= 'Z' || c >= '0' && c <= '9' || c == '_' || c == '.' || c == '$';
    }

    private static String name(byte[] b, int from, int to) {
        while (from < to && b[from] != '@') from++;
        int end = ++from;
        while (end < to && part(b[end])) end++;
        return new String(b, from, end - from, StandardCharsets.ISO_8859_1);
    }

    private static boolean starts(byte[] b, int at, String text) {
        if (at + text.length() > b.length) return false;
        for (int i = 0; i < text.length(); i++) if (b[at + i] != text.charAt(i)) return false;
        return true;
    }

    private static int lineEnd(byte[] b, int at) {
        while (at < b.length && b[at] != '\n') at++;
        return Math.min(at + 1, b.length);
    }

    private static int find(byte[] b, byte[] what, int from) {
        outer:
        for (int i = from; i + what.length <= b.length; i++) {
            for (int j = 0; j < what.length; j++) if (b[i + j] != what[j]) continue outer;
            return i;
        }
        return b.length - what.length;
    }

    /** The first end of a line outside of all brackets and texts. */
    private static int dataEnd(byte[] b, int at) {
        int depth = 0;
        for (; at < b.length; at++) {
            switch (b[at]) {
                case '(', '[', '{' -> depth++;
                case ')', ']', '}' -> depth--;
                case '"' -> {
                    do at++; while (at < b.length && b[at] != '"');
                }
                case '\n' -> {
                    if (depth == 0) return at + 1;
                }
                default -> {}
            }
        }
        return b.length;
    }

    private static long hash(byte[] b, int from, int to) {
        long h = 0xcbf29ce484222325L;
        for (int i = from; i < to; i++) h = (h ^ b[i]) * 0x100000001b3L;
        return h;
    }
}
