package io.github.kubyk01.application.service.codegen.llvm;

import java.util.ArrayDeque;
import java.util.ArrayList;
import java.util.BitSet;
import java.util.Deque;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Map;
import java.util.Set;

/**
 * Moves code that only builds an exception and throws it into functions of its own. Most methods check their arguments,
 * and the text for the message is longer than the rest: without it LLVM can compile the method into its callers.
 *
 * <p>Works on the finished LLVM text, like {@link LoopEntries}.
 */
final class ColdPaths {

    /** Name of such a function: method + MARK + number. */
    static final String MARK = "$throw$";

    private static final int MIN_CALLS = 2;
    private static final List<String> BOUND_TO_FRAME = List.of("invoke ", "landingpad", " alloca ", "returnaddress", "frameaddress", "jmp_buf", "musttail ");

    private record Argument(String type, String name, String value) {}

    private ColdPaths() {}

    /** Returns the function without these paths and appends their functions to {@code cold}. */
    static String split(String name, String text, StringBuilder cold) {
        if (!text.contains("@__jnative_throw_exception")) return text;
        LoopEntries f = LoopEntries.parse(name, text, null);
        if (f == null) return text;
        LoopEntries.Graph g = f.graph;
        BitSet returning = new BitSet();
        for (int b = 0; b < g.blocks.size(); b++) {
            for (String line : g.blocks.get(b).lines) {
                if (line.startsWith("  ret ") || line.startsWith("  resume ")) returning.or(g.reaching(b));
            }
        }
        BitSet gone = new BitSet();
        Map<Integer, List<String>> stubs = new LinkedHashMap<>();
        for (int b = 1; b < g.blocks.size(); b++) {
            if (returning.get(b) || g.blocks.get(b).previous.stream().noneMatch(returning::get)) continue;
            BitSet path = g.reachable(b, -1);
            if (!separate(g, b, path)) continue;
            List<String> stub = move(f, b, path, name + MARK + stubs.size(), cold);
            if (stub == null) continue;
            stubs.put(b, stub);
            gone.or(path);
        }
        if (stubs.isEmpty()) return text;
        StringBuilder out = new StringBuilder(text.length()).append(f.header).append(" {\n");
        for (int b = 0; b < g.blocks.size(); b++) {
            if (gone.get(b) && !stubs.containsKey(b)) continue;
            out.append(g.blocks.get(b).label).append(":\n");
            for (String line : stubs.getOrDefault(b, g.blocks.get(b).lines)) out.append(line).append('\n');
        }
        return out.append("}\n\n").toString();
    }

    /** One way in, no way out, no loop, and worth a call. */
    private static boolean separate(LoopEntries.Graph g, int head, BitSet path) {
        int calls = 0, done = 0;
        int[] open = new int[g.blocks.size()];
        Deque<Integer> ready = new ArrayDeque<>(List.of(head));
        for (int b = path.nextSetBit(0); b >= 0; b = path.nextSetBit(b + 1)) {
            for (int from : g.blocks.get(b).previous) {
                if (path.get(from) == (b == head)) return false;
                if (b != head) open[b]++;
            }
            for (String line : g.blocks.get(b).lines) {
                if (BOUND_TO_FRAME.stream().anyMatch(line::contains)) return false;
                if (LoopEntries.REAL_CALL.matcher(line).matches()) calls++;
            }
        }
        while (!ready.isEmpty()) {
            done++;
            for (int to : g.blocks.get(ready.pop()).next) if (--open[to] == 0) ready.push(to);
        }
        return calls >= MIN_CALLS && done == path.cardinality();
    }

    /** Writes the function of a path and returns what stays at its head, or null when a value has no known type. */
    private static List<String> move(LoopEntries f, int head, BitSet path, String name, StringBuilder cold) {
        LoopEntries.Graph g = f.graph;
        Map<String, Argument> arguments = new LinkedHashMap<>();
        List<String> start = new ArrayList<>(), stay = new ArrayList<>(), moved = new ArrayList<>();
        for (int b = path.nextSetBit(0); b >= 0; b = path.nextSetBit(b + 1)) {
            moved.add(g.blocks.get(b).label + ":");
            for (String line : g.blocks.get(b).lines) {
                if (b == head && line.contains(" = phi ")) {
                    stay.add(line);
                    continue;
                }
                moved.add(line);
                for (String value : LoopEntries.operands(line)) {
                    if (arguments.containsKey(value)) continue;
                    String slot = f.slot(value);
                    if (slot != null) {
                        if (!slot(f, slot, value, path, arguments, start)) return null;
                        continue;
                    }
                    String type = f.parameters.get(value);
                    if (type == null) {
                        LoopEntries.Definition d = f.definitions.get(value);
                        if (d == null) continue;    // a label or a type
                        boolean merged = d.block() == head && g.blocks.get(head).lines.get(d.line()).contains(" = phi ");
                        if (path.get(d.block()) && !merged) continue;
                        type = d.type();
                        if (type == null) return null;
                    }
                    arguments.put(value, new Argument(type, value, value));
                }
            }
        }
        StringBuilder passed = new StringBuilder(), taken = new StringBuilder();
        int number = 0;
        for (Argument a : arguments.values()) {
            if (a.value() == null) continue;
            String separator = passed.isEmpty() ? "" : ", ", value = a.value();
            if (!a.name().equals(value)) {
                String loaded = value + name.substring(name.lastIndexOf('$')) + "." + number++;
                stay.add("  " + loaded + " = load " + a.type() + ", " + a.type() + "* " + value);
                value = loaded;
            }
            passed.append(separator).append(a.type()).append(' ').append(value);
            taken.append(separator).append(a.type()).append(' ').append(a.name());
        }
        stay.add("  call void @" + name + "(" + passed + ")");
        stay.add("  unreachable");
        String attributes = f.header.substring(f.header.indexOf(')', f.header.indexOf("@" + f.name)) + 1)
            .replace(" noinline", "").replaceFirst(" personality .*$", "");
        cold.append("define void @").append(name).append("(").append(taken).append(") noinline cold noreturn").append(attributes).append(" {\nentry:\n");
        start.forEach(l -> cold.append(l).append('\n'));
        cold.append("  br label %").append(g.blocks.get(head).label).append('\n');
        // The head comes first in the text, as it is the only block that the entry leads to.
        moved.forEach(l -> cold.append(l).append('\n'));
        cold.append("}\n\n");
        return stay;
    }

    /** A local variable goes along as its value: with its address outside, it could not live in a register any more. */
    private static boolean slot(LoopEntries f, String slot, String value, BitSet path, Map<String, Argument> arguments, List<String> start) {
        if (!arguments.containsKey(slot)) {
            Set<String> types = f.slotTypes.get(slot);
            if (types == null || types.size() != 1) return false;
            String type = types.iterator().next().equals("ref") ? "i8*" : types.iterator().next();
            arguments.put(slot, new Argument(type, slot + ".in", slot));
            start.add("  " + slot + " = alloca " + f.slots.get(slot) + ", align 8");
            start.add("  store " + type + " " + slot + ".in, " + type + "* " + slot);
        }
        if (value.equals(slot)) return true;
        LoopEntries.Definition alias = f.definitions.get(value);
        if (!path.get(alias.block())) start.add(f.graph.blocks.get(alias.block()).lines.get(alias.line()));
        arguments.put(value, new Argument(null, value, null));
        return true;
    }
}
