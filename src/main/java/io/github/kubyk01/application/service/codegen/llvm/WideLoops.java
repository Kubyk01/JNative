package io.github.kubyk01.application.service.codegen.llvm;

import java.util.List;
import java.util.Map;
import java.util.TreeMap;
import java.util.regex.Pattern;

/**
 * A program has to start on every x86-64 processor, so its code uses SSE2. Loops that compute with floating-point
 * numbers run up to twice as fast with AVX2, which the processor is asked for when the method is called.
 */
final class WideLoops {

    /** Set by the runtime (jn_cpu_wide_start). */
    static final String FLAG = "jn_cpu_wide";

    static final String PLAIN = "$plain", WIDE = "$wide";

    /** A small one belongs into the loop that calls it: LLVM counts its loops with and without checks, and only one runs. */
    private static final String PROCESSOR = " \"target-cpu\"=\"x86-64-v3\" \"function-inline-threshold\"=\"700\"";
    /** In a wide version the answer is known, also for the functions it calls: LLVM can put their wide versions into it. */
    private static final String KNOWN = "  %wide.has = load i32, i32* @" + FLAG + ", !invariant.load !{}\n"
        + "  %wide.is = icmp ne i32 %wide.has, 0\n  call void @llvm.assume(i1 %wide.is)\n";
    private static final Pattern WORK = Pattern.compile("(?m)^  (?:%\\S+ = f(?:add|sub|mul|div|neg) .*"
        + "|(?:%\\S+ = )?(?:tail )?(?:call|invoke) (?:(?:double|float) @|.*[(,] ?(?:double|float) ).*"
        + "|.*<\\d+ x \\w+>.*"
        // A method whose first parameters are numbers or arrays of them.
        + "|(?:%\\S+ = )?(?:tail )?(?:call|invoke) .*@fn_[\\w$]*?__(?:[BCIJSZ]|_)*[DF][\\w$]*\\(.*)$");

    private WideLoops() {}

    /** The bodies by name, after the function that chooses between them, which is appended to {@code out}. */
    static Map<String, String> versions(String name, String text, StringBuilder out) {
        if (!WORK.matcher(text).find()) return Map.of(name, text);
        LoopEntries f = LoopEntries.parse(name, text, null);
        if (f == null || f.header.contains("alwaysinline") || !loops(f.graph)) return Map.of(name, text);
        String type = f.result, arguments = String.join(", ", f.parameters.entrySet().stream().map(p -> p.getValue() + " " + p.getKey()).toList());
        boolean nothing = type.equals("void");
        String header = f.header.replaceFirst(" personality .*$", "");
        out.append(header).append(" {\nentry:\n  %has = load i32, i32* @").append(FLAG)
            .append(", !invariant.load !{}\n  %is = icmp ne i32 %has, 0\n  br i1 %is, label %wide, label %plain\n");
        for (String version : List.of(WIDE, PLAIN)) {
            out.append(version.substring(1)).append(":\n  ").append(nothing ? "" : "%r" + version + " = ").append("tail call ").append(type)
                .append(" @").append(name).append(version).append("(").append(arguments).append(")\n  ret ")
                .append(nothing ? "void" : type + " %r" + version).append('\n');
        }
        out.append("}\n\n");
        String from = "@" + name + "(";
        int open = f.header.indexOf(')', f.header.indexOf(from)) + 1;
        String body = text.substring(f.header.length()), start = " {\n" + f.graph.blocks.get(0).label + ":\n";
        if (!body.startsWith(start)) throw new IllegalStateException("no entry block in " + name);
        // The choice is small enough for every caller as long as the plain version stays out of it.
        String plain = f.header.contains(" noinline") ? "" : " noinline";
        // In the same order in every build.
        return new TreeMap<>(Map.of(name + PLAIN, f.header.substring(0, open).replace(from, "@" + name + PLAIN + "(") + plain + f.header.substring(open) + body,
            name + WIDE, f.header.substring(0, open).replace(from, "@" + name + WIDE + "(") + PROCESSOR + f.header.substring(open)
                + start + KNOWN + body.substring(start.length())));
    }

    private static boolean loops(LoopEntries.Graph g) {
        for (int b = 0; b < g.blocks.size(); b++) {
            LoopEntries.Block block = g.blocks.get(b);
            if (block.lines.stream().noneMatch(line -> WORK.matcher(line).matches())) continue;
            for (int to : block.next) if (g.reachable(to, -1).get(b)) return true;
        }
        return false;
    }
}
