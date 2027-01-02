package io.github.kubyk01.application.service.codegen.llvm;

import java.nio.charset.StandardCharsets;
import java.security.MessageDigest;
import java.security.NoSuchAlgorithmException;
import java.util.ArrayDeque;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.BitSet;
import java.util.Collection;
import java.util.Deque;
import java.util.HashMap;
import java.util.HashSet;
import java.util.LinkedHashMap;
import java.util.LinkedHashSet;
import java.util.List;
import java.util.Map;
import java.util.Set;
import java.util.TreeSet;
import java.util.regex.Matcher;
import java.util.regex.Pattern;

/**
 * Lets a thread that never leaves a loop continue it in newer code. The head of each loop polls a flag; when it is
 * set, the function calls its "loop entry": a copy that starts at this loop head, gets the live state as arguments
 * and takes over the frame, whose owner only returns the result afterwards. Hot reload and the JIT replace the loop
 * entry like any other function.
 *
 * <p>Works on the finished LLVM text, so that both parts always agree on the state.
 */
public final class LoopEntries {

    /** Name of a loop entry: function + MARK + number of the loop. */
    public static final String MARK = "$osr$";
    /** Name of a loop's record: RECORD + function + "$" + number of the loop. */
    public static final String RECORD = "jn_osr$";

    /** JnLoopRecord: ask, target, state, function, loop entry. Code of another build with an equal state may continue the loop. */
    private static final String RECORD_TYPE = "{ i32, i32, i64, i8*, i8* }";

    static final String DECLARATIONS = """
            declare i8* @__jnative_osr(i8*)
            declare void @__jnative_osr_entered(i8*)
            declare void @__jnative_osr_left()
            declare i8* @llvm.returnaddress(i32)
            """;

    private static final int MAX_LOOPS = 8, MAX_LINES = 20_000;

    private static final Pattern LABEL = Pattern.compile("^([\\w.$-]+):.*$");
    private static final Pattern DEFINITION = Pattern.compile("^  (%[\\w.$-]+) = (.*)$");
    private static final Pattern TOKEN = Pattern.compile("%[\\w.$-]+");
    private static final Pattern TARGET = Pattern.compile("label %([\\w.$-]+)");
    private static final Pattern INCOMING = Pattern.compile("\\[ ([^\\[\\]]*?), %([\\w.$-]+) \\](, )?");
    static final Pattern REAL_CALL = Pattern.compile("^  (?:%\\S+ = )?(?:tail )?(?:call|invoke) (?!.*@(?:llvm\\.|__jnative_throw_)).*$");
    private static final Pattern RUNTIME_CALL = Pattern.compile("@(__jnative_\\w+|fn_\\w*(?:destroy|destructor)\\w*)\\((.*)");
    private static final Pattern LITERAL = Pattern.compile("@(?:jstr_|\\.str\\.)[0-9a-f]+");
    private static final Pattern NUMBERED = Pattern.compile("%local_\\d+");

    static final class Block {
        final String label;
        final List<String> lines = new ArrayList<>();
        final List<Integer> next = new ArrayList<>(), previous = new ArrayList<>();

        Block(String label) {
            this.label = label;
        }

        /** Index of the first line of the terminator. */
        int end() {
            for (int i = 0; i < lines.size(); i++) {
                String l = lines.get(i);
                if (l.startsWith("  br ") || l.startsWith("  switch ") || l.startsWith("  ret ") || l.startsWith("  unreachable")
                    || l.startsWith("  resume ") || l.startsWith("  invoke ") || l.contains(" = invoke ")) return i;
            }
            return lines.size();
        }
    }

    static final class Graph {
        final List<Block> blocks = new ArrayList<>();
        final Map<String, Integer> index = new HashMap<>();
        int[] order, position, dominator;

        static Graph parse(List<String> lines) {
            Graph g = new Graph();
            for (String line : lines) {
                Matcher label = LABEL.matcher(line);
                if (label.matches()) {
                    g.index.put(label.group(1), g.blocks.size());
                    g.blocks.add(new Block(label.group(1)));
                } else if (!line.isBlank()) {
                    if (g.blocks.isEmpty()) return null;
                    g.blocks.get(g.blocks.size() - 1).lines.add(line);
                }
            }
            for (int b = 0; b < g.blocks.size(); b++) {
                Block block = g.blocks.get(b);
                Set<Integer> targets = new LinkedHashSet<>();
                for (String line : block.lines) {
                    if (!line.contains("label %")) continue;
                    Matcher m = TARGET.matcher(line);
                    while (m.find()) {
                        Integer to = g.index.get(m.group(1));
                        if (to == null) return null;
                        targets.add(to);
                    }
                }
                block.next.addAll(targets);
                for (int to : targets) g.blocks.get(to).previous.add(b);
            }
            return g;
        }

        BitSet reachable(int from, int without) {
            BitSet seen = new BitSet();
            Deque<Integer> work = new ArrayDeque<>();
            seen.set(from);
            work.push(from);
            while (!work.isEmpty()) {
                for (int to : blocks.get(work.pop()).next) {
                    if (to == without || seen.get(to)) continue;
                    seen.set(to);
                    work.push(to);
                }
            }
            return seen;
        }

        BitSet reaching(int to) {
            BitSet seen = new BitSet();
            Deque<Integer> work = new ArrayDeque<>();
            seen.set(to);
            work.push(to);
            while (!work.isEmpty()) {
                for (int from : blocks.get(work.pop()).previous) {
                    if (seen.get(from)) continue;
                    seen.set(from);
                    work.push(from);
                }
            }
            return seen;
        }

        void dominators() {
            int n = blocks.size(), count = 0;
            int[] post = new int[n], cursor = new int[n];
            boolean[] seen = new boolean[n];
            Deque<Integer> stack = new ArrayDeque<>();
            stack.push(0);
            seen[0] = true;
            while (!stack.isEmpty()) {
                int b = stack.peek();
                if (cursor[b] == blocks.get(b).next.size()) {
                    post[count++] = stack.pop();
                    continue;
                }
                int to = blocks.get(b).next.get(cursor[b]++);
                if (!seen[to]) {
                    seen[to] = true;
                    stack.push(to);
                }
            }
            order = new int[count];
            position = new int[n];
            Arrays.fill(position, -1);
            for (int i = 0; i < count; i++) {
                order[i] = post[count - 1 - i];
                position[order[i]] = i;
            }
            dominator = new int[n];
            Arrays.fill(dominator, -1);
            dominator[0] = 0;
            for (boolean changed = true; changed;) {
                changed = false;
                for (int i = 1; i < count; i++) {
                    int b = order[i], best = -1;
                    for (int p : blocks.get(b).previous) {
                        if (dominator[p] < 0) continue;
                        if (best < 0) {
                            best = p;
                            continue;
                        }
                        int a = p, c = best;
                        while (a != c) {
                            while (position[a] > position[c]) a = dominator[a];
                            while (position[c] > position[a]) c = dominator[c];
                        }
                        best = a;
                    }
                    if (best != dominator[b]) {
                        dominator[b] = best;
                        changed = true;
                    }
                }
            }
        }

        boolean dominates(int a, int b) {
            while (position[b] > position[a]) b = dominator[b];
            return a == b;
        }
    }

    /** A value that the loop entry receives. A slot is a local variable of the frame that only loads and stores use. */
    private record Live(String name, String type, boolean slot) {
        String argument() {
            return slot ? name + ".in" : name;
        }
    }

    private record Loop(int head, int number, List<Live> live, long state) {}

    record Definition(int block, int line, String type) {}

    final String name, header, result;
    final Map<String, String> parameters = new LinkedHashMap<>();
    private final String section;    // where the records of the program lie together
    final Graph graph;
    final Map<String, Definition> definitions = new HashMap<>();
    /** Promotable stack slots with the type of the allocation, and the pointers derived from them. */
    final Map<String, String> slots = new LinkedHashMap<>();
    private final Map<String, String> aliases = new HashMap<>();
    final Map<String, Set<String>> slotTypes = new HashMap<>();
    private final Set<String> allocations = new HashSet<>();

    private LoopEntries(String name, String header, String result, Graph graph, String section) {
        this.section = section;
        this.name = name;
        this.header = header;
        this.result = result;
        this.graph = graph;
    }

    /** Returns the function with polls and its loop entries, or the text itself when it has no suitable loop. */
    static String add(String name, String text, String section) {
        LoopEntries entries = parse(name, text, section);
        if (entries == null) return text;
        entries.graph.dominators();
        List<Loop> loops = entries.loops();
        return loops.isEmpty() ? text : entries.emit(loops) + text.substring(text.lastIndexOf("\n}") + 2);
    }

    /** The parts of a function, or null when its text has something that cannot be moved. */
    static LoopEntries parse(String name, String text, String section) {
        int open = text.indexOf(" {\n"), close = text.lastIndexOf("\n}");
        if (!text.startsWith("define ") || open < 0 || close < 0 || text.contains("blockaddress(") || text.contains("  indirectbr ")) return null;
        String header = text.substring(0, open);
        List<String> lines = Arrays.asList(text.substring(open + 3, close).split("\n"));
        if (lines.size() > MAX_LINES) return null;
        Graph graph = Graph.parse(lines);
        if (graph == null) return null;
        String result = header.substring("define ".length(), header.indexOf(" @" + name + "("));
        LoopEntries entries = new LoopEntries(name, header, result, graph, section);
        return entries.collect() ? entries : null;
    }

    private boolean collect() {
        int from = header.indexOf('(', header.indexOf("@" + name)) + 1, to = header.indexOf(')', from);
        for (String p : header.substring(from, to).split(", ")) {
            if (p.isBlank()) continue;
            int at = p.lastIndexOf(" %");
            if (at < 0) return false;
            parameters.put(p.substring(at + 1), p.substring(0, at));
        }
        for (int b = 0; b < graph.blocks.size(); b++) {
            List<String> lines = graph.blocks.get(b).lines;
            for (int i = 0; i < lines.size(); i++) {
                Matcher m = DEFINITION.matcher(lines.get(i));
                if (m.matches()) definitions.put(m.group(1), new Definition(b, i, typeOf(m.group(2))));
            }
        }
        for (String line : graph.blocks.get(0).lines) {
            Matcher m = DEFINITION.matcher(line);
            if (!m.matches() || !m.group(2).startsWith("alloca ")) continue;
            allocations.add(m.group(1));
            String type = m.group(2).substring(7).replaceFirst(", align.*", "");
            if (!type.startsWith("[") && !type.startsWith("%") && !type.startsWith("{") && !type.contains(",")) slots.put(m.group(1), type);
        }
        for (Block block : graph.blocks) {
            for (String line : block.lines) {
                Matcher m = DEFINITION.matcher(line);
                if (!m.matches() || !m.group(2).startsWith("bitcast ")) continue;
                Matcher t = TOKEN.matcher(m.group(2));
                while (t.find()) if (slots.containsKey(t.group())) aliases.put(m.group(1), t.group());
            }
        }
        Set<String> escaping = new HashSet<>();
        for (Block block : graph.blocks) {
            for (String line : block.lines) {
                if (cleared(line)) continue;
                Matcher definition = DEFINITION.matcher(line);
                String body = definition.matches() ? definition.group(2) : line.substring(2);
                Access access = access(body);
                Matcher t = TOKEN.matcher(body);
                while (t.find()) {
                    String slot = slot(t.group());
                    if (slot == null || body.startsWith("alloca ") || (body.startsWith("bitcast ") && t.group().equals(slot))) continue;
                    if (access == null || !access.pointer().equals(t.group()) || (access.store() && access.value().equals(t.group()))) {
                        escaping.add(slot);
                    } else {
                        slotTypes.computeIfAbsent(slot, k -> new TreeSet<>()).add(kind(access.type()));
                    }
                }
            }
        }
        slots.keySet().removeAll(escaping);
        aliases.values().removeAll(escaping);
        return true;
    }

    /** The zero that every local variable starts with. */
    private static boolean cleared(String line) {
        return line.startsWith("  store i64 0, i64* %local_") && line.indexOf(',', 15) < 0;
    }

    String slot(String token) {
        return slots.containsKey(token) ? token : aliases.get(token);
    }

    private record Access(boolean store, String type, String value, String pointer) {}

    private static final Pattern LOAD = Pattern.compile("^load ([^,%@]+|%\\S+), (?:<[^>]+>\\*|\\S+) (%[\\w.$-]+)(?:,.*)?$");
    private static final Pattern STORE = Pattern.compile("^store ([^%@,]+?|%\\S+) (\\S+|bitcast \\(.*\\)), (?:<[^>]+>\\*|\\S+) (%[\\w.$-]+)(?:,.*)?$");

    private static Access access(String body) {
        Matcher m = LOAD.matcher(body);
        if (m.matches()) return m.group(1).startsWith("volatile") || m.group(1).startsWith("atomic") ? null
            : new Access(false, m.group(1), "", m.group(2));
        m = STORE.matcher(body);
        if (!m.matches() || m.group(1).startsWith("volatile") || m.group(1).startsWith("atomic")) return null;
        return new Access(true, m.group(1), m.group(2), m.group(3));
    }

    private static String kind(String type) {
        return type.endsWith("*") ? "ref" : type;
    }

    /** Type of an instruction's result, or null. All pointers are the same to LLVM. */
    private static String typeOf(String body) {
        String[] w = body.split(" ");
        int at = 0;
        while (at < w.length && Set.of("tail", "notail").contains(w[at])) at++;
        String op = w[at];
        String rest = String.join(" ", Arrays.asList(w).subList(at + 1, w.length));
        switch (op) {
            case "alloca", "getelementptr", "inttoptr" -> {
                return "i8*";
            }
            case "icmp", "fcmp" -> {
                return "i1";
            }
            case "bitcast", "zext", "sext", "trunc", "ptrtoint", "fpext", "fptrunc", "sitofp", "uitofp", "fptosi", "fptoui" -> {
                String to = rest.substring(rest.lastIndexOf(" to ") + 4).replaceFirst(",.*", "");
                return to.endsWith("*") ? "i8*" : scalar(to);
            }
            case "select" -> {
                int comma = rest.indexOf(", ");
                return comma < 0 ? null : first(rest.substring(comma + 2));
            }
            case "load", "phi", "call", "invoke", "add", "sub", "mul", "sdiv", "udiv", "srem", "urem", "and", "or", "xor", "shl",
                 "lshr", "ashr", "insertelement", "shufflevector", "fadd", "fsub", "fmul", "fdiv", "frem", "fneg", "freeze", "atomicrmw" -> {
                String t = rest;
                for (String word : List.of("volatile ", "atomic ", "nsw ", "nuw ", "exact ", "disjoint ")) if (t.startsWith(word)) t = t.substring(word.length());
                return op.equals("atomicrmw") ? null : first(t);
            }
            case "extractelement" -> {
                String t = first(rest);
                return t == null ? null : t.substring(t.indexOf(" x ") + 3, t.length() - 1);
            }
            default -> {
                return null;
            }
        }
    }

    /** A vector lies at a multiple of its size. */
    private static String place(String type) {
        return "alloca " + type + (type.startsWith("<") ? ", align 32" : ", align 8");
    }

    private static String first(String text) {
        Matcher m = Pattern.compile("^(i\\d+|double|float|<\\d+ x \\w+>|%[\\w.$-]+)(\\*+)?(?:[ ,].*)?$").matcher(text);
        if (!m.matches()) return null;
        return m.group(2) != null ? "i8*" : scalar(m.group(1));
    }

    private static String scalar(String type) {
        return type.matches("i\\d+|double|float|<\\d+ x \\w+>") ? type : null;
    }

    // ------------------------------------------------------------------ choosing loops

    private List<Loop> loops() {
        Map<Integer, BitSet> bodies = new LinkedHashMap<>();
        for (int head : graph.order) {
            BitSet body = new BitSet();
            for (int from : graph.blocks.get(head).previous) {
                if (graph.position[from] < 0 || !graph.dominates(head, from)) continue;
                body.set(head);
                Deque<Integer> work = new ArrayDeque<>(List.of(from));
                while (!work.isEmpty()) {
                    int b = work.pop();
                    if (body.get(b)) continue;
                    body.set(b);
                    work.addAll(graph.blocks.get(b).previous);
                }
            }
            if (!body.isEmpty()) bodies.put(head, body);
        }
        List<Loop> out = new ArrayList<>();
        bodies.forEach((head, body) -> {
            Block block = graph.blocks.get(head);
            // Without a call a loop ends by itself soon, and the poll would keep it from being vectorized.
            if (out.size() == MAX_LOOPS || (!block.lines.isEmpty() && (block.lines.get(0).contains(" = phi ") || block.lines.get(0).contains(" landingpad ")))
                || body.stream().noneMatch(b -> graph.blocks.get(b).lines.stream().anyMatch(l -> REAL_CALL.matcher(l).matches()))) return;
            BitSet after = graph.reachable(head, -1), before = graph.reachable(0, head);
            BitSet back = graph.reaching(head);
            before.and(back);
            List<Live> live = live(head, after, before);
            if (live != null) out.add(new Loop(head, out.size(), live, state(live, before, after, back)));
        });
        return out;
    }

    private List<Live> live(int head, BitSet after, BitSet before) {
        Set<String> used = new HashSet<>();
        after.stream().forEach(b -> graph.blocks.get(b).lines.forEach(l -> used.addAll(operands(l))));
        List<Live> out = new ArrayList<>();
        // Parameters and local variables always travel: a changed loop may need one that this version does not read.
        parameters.forEach((p, type) -> out.add(new Live(p, type.endsWith("*") ? "i8*" : type, false)));
        Set<String> assigned = new HashSet<>();
        before.stream().forEach(b -> {
            for (String line : graph.blocks.get(b).lines) {
                Access a = line.startsWith("  store ") && !cleared(line) ? access(line.substring(2)) : null;
                if (a != null && slot(a.pointer()) != null) assigned.add(slot(a.pointer()));
            }
        });
        Set<String> needed = liveSlots(head, after);
        for (Map.Entry<String, String> s : slots.entrySet()) {
            boolean local = NUMBERED.matcher(s.getKey()).matches();
            if (needed.contains(s.getKey()) || (local && assigned.contains(s.getKey()))) out.add(new Live(s.getKey(), s.getValue(), true));
        }
        List<String> values = new ArrayList<>();
        for (String v : used) {
            Definition d = definitions.get(v);
            if (d == null || slots.containsKey(v) || aliases.containsKey(v) && d.block() == 0) {
                if (aliases.containsKey(v)) return null;
                continue;
            }
            if (d.block() == head || !graph.dominates(d.block(), head)) continue;
            if (aliases.containsKey(v)) return null;
            if (d.type() == null) return null;
            values.add(v);
        }
        values.sort((a, b) -> {
            Definition x = definitions.get(a), y = definitions.get(b);
            return x.block() != y.block() ? Integer.compare(graph.position[x.block()], graph.position[y.block()]) : Integer.compare(x.line(), y.line());
        });
        for (String v : values) out.add(new Live(v, definitions.get(v).type(), false));
        return out;
    }

    private Set<String> liveSlots(int head, BitSet after) {
        int n = graph.blocks.size();
        List<Set<String>> reads = new ArrayList<>(), writes = new ArrayList<>(), in = new ArrayList<>();
        for (int b = 0; b < n; b++) {
            Set<String> r = new HashSet<>(), w = new HashSet<>();
            for (String line : after.get(b) ? graph.blocks.get(b).lines : List.<String>of()) {
                Matcher m = DEFINITION.matcher(line);
                Access a = access(m.matches() ? m.group(2) : line.substring(2));
                String slot = a == null ? null : slot(a.pointer());
                if (slot == null) continue;
                if (!a.store()) {
                    if (!w.contains(slot)) r.add(slot);
                } else if (slotTypes.get(slot).size() == 1) {
                    w.add(slot);
                }
            }
            reads.add(r);
            writes.add(w);
            in.add(new HashSet<>(r));
        }
        for (boolean changed = true; changed;) {
            changed = false;
            for (int i = graph.order.length - 1; i >= 0; i--) {
                int b = graph.order[i];
                if (!after.get(b)) continue;
                for (int to : graph.blocks.get(b).next) {
                    for (String slot : in.get(to)) if (!writes.get(b).contains(slot)) changed |= in.get(b).add(slot);
                }
            }
        }
        return in.get(head);
    }

    static List<String> operands(String line) {
        Matcher m = DEFINITION.matcher(line);
        Matcher t = TOKEN.matcher(m.matches() ? m.group(2) : line);
        List<String> out = new ArrayList<>();
        while (t.find()) out.add(t.group());
        return out;
    }

    // ------------------------------------------------------------------ may another build continue here?

    /**
     * Hash of everything that decides what the live state means: the code that ran before the loop, without names and
     * texts, and what the rest of the function does to the ownership of each reference in it.
     */
    private long state(List<Live> live, BitSet before, BitSet after, BitSet back) {
        Map<String, String> names = new HashMap<>();
        StringBuilder text = new StringBuilder();
        Set<String> wanted = new HashSet<>();
        for (Live l : live) wanted.add(l.name());
        for (int b : graph.order) {
            if (b != 0 && before.get(b)) graph.blocks.get(b).lines.forEach(l -> wanted.addAll(operands(l)));
        }
        List<String> entry = new ArrayList<>();
        List<String> first = graph.blocks.get(0).lines;
        for (int i = first.size() - 1; i >= 0; i--) {
            String line = first.get(i);
            Matcher m = DEFINITION.matcher(line);
            // Storage for the rest of the function is no state.
            if (m.matches() && (m.group(2).startsWith("alloca ") || (!wanted.contains(m.group(1))
                && (!m.group(2).contains("call ") || m.group(2).contains("@__jnative_stack_alloc("))))) continue;
            if (cleared(line)) continue;
            wanted.addAll(operands(line));
            entry.add(0, line);
        }
        for (int b : graph.order) {
            if (!before.get(b)) continue;
            Block block = graph.blocks.get(b);
            text.append(rename("%" + block.label, names)).append(":\n");
            for (String line : b == 0 ? entry : block.lines) text.append(rename(line, names)).append('\n');
        }
        for (Live l : live) {
            text.append(l.slot()).append(' ').append(l.type()).append(' ').append(rename(l.name(), names));
            if (l.slot()) text.append(' ').append(slotTypes.get(l.name()));
            if (l.type().endsWith("*") || (l.slot() && slotTypes.getOrDefault(l.name(), Set.of()).contains("ref"))) {
                text.append(' ').append(ownership(l, after, back));
            }
            text.append('\n');
        }
        try {
            byte[] hash = MessageDigest.getInstance("SHA-256").digest(text.toString().getBytes(StandardCharsets.UTF_8));
            long out = 0;
            for (int i = 0; i < 8; i++) out = out << 8 | hash[i] & 0xff;
            return out;
        } catch (NoSuchAlgorithmException e) {
            throw new IllegalStateException(e);
        }
    }

    private static String rename(String line, Map<String, String> names) {
        String plain = LITERAL.matcher(line).replaceAll("@text");
        return TOKEN.matcher(plain).replaceAll(m -> {
            String token = m.group();
            if (NUMBERED.matcher(token).matches() || token.startsWith("%struct.") || token.startsWith("%JNative")) return Matcher.quoteReplacement(token);
            return names.computeIfAbsent(token, k -> "%" + names.size());
        });
    }

    /** Runtime calls that get the reference, and where the loop takes new values of a variable from. */
    private Collection<String> ownership(Live l, BitSet after, BitSet back) {
        Set<String> out = new TreeSet<>();
        Set<String> same = new HashSet<>(Set.of(l.name()));
        for (int b : graph.order) {
            if (!after.get(b)) continue;
            for (String line : graph.blocks.get(b).lines) {
                Matcher m = DEFINITION.matcher(line);
                String body = m.matches() ? m.group(2) : line.substring(2);
                Access a = access(body);
                if (l.slot() && a != null && l.name().equals(slot(a.pointer()))) {
                    if (!a.store()) same.add(m.group(1));
                    else if (back.get(b)) out.add("= " + origin(a.value(), 0));
                } else if (m.matches() && body.startsWith("bitcast ") && operands(line).stream().anyMatch(same::contains) && !l.slot()) {
                    same.add(m.group(1));
                }
            }
        }
        if (l.slot()) same.remove(l.name());
        for (int b : graph.order) {
            if (!after.get(b)) continue;
            for (String line : graph.blocks.get(b).lines) {
                Matcher call = RUNTIME_CALL.matcher(line);
                if (!call.find()) continue;
                String[] arguments = call.group(2).split(", ");
                for (int i = 0; i < arguments.length; i++) {
                    Matcher t = TOKEN.matcher(arguments[i]);
                    while (t.find()) if (same.contains(t.group())) out.add(call.group(1) + " " + i);
                }
            }
        }
        return out;
    }

    private String origin(String value, int depth) {
        Definition d = definitions.get(value);
        if (d == null) return parameters.containsKey(value) ? value : "constant";
        Matcher m = DEFINITION.matcher(graph.blocks.get(d.block()).lines.get(d.line()));
        if (!m.matches()) return "?";
        String body = m.group(2);
        if (body.startsWith("bitcast ") && depth < 8) {
            Matcher t = TOKEN.matcher(body);
            while (t.find()) if (definitions.containsKey(t.group()) || parameters.containsKey(t.group())) return origin(t.group(), depth + 1);
        }
        Matcher callee = Pattern.compile("@([\\w.$-]+)\\(").matcher(body);
        return body.split(" ")[0] + (callee.find() ? " " + callee.group(1) : "");
    }

    // ------------------------------------------------------------------ writing

    private String emit(List<Loop> loops) {
        List<String> polled = new ArrayList<>();
        Map<Integer, Loop> byHead = new HashMap<>();
        for (Loop l : loops) byHead.put(l.head(), l);
        for (int b = 0; b < graph.blocks.size(); b++) {
            Block block = graph.blocks.get(b);
            polled.add(block.label + ":");
            Loop loop = byHead.get(b);
            if (loop != null) polled.addAll(poll(loop, block.label));
            for (String line : block.lines) {
                polled.add(!line.contains(" = phi ") ? line : INCOMING.matcher(line).replaceAll(m -> {
                    Integer from = graph.index.get(m.group(2));
                    return Matcher.quoteReplacement("[ " + m.group(1) + ", %" + m.group(2) + (byHead.containsKey(from) ? ".on" : "") + " ]"
                        + (m.group(3) == null ? "" : m.group(3)));
                }));
            }
        }
        StringBuilder out = new StringBuilder();
        // The frame that called a loop entry has nothing left to do, so it must be a frame of its own.
        String attributes = header.contains(" noinline") ? header : header.replaceFirst(Pattern.quote(") "), Matcher.quoteReplacement(") noinline "));
        out.append(attributes).append(" {\n");
        polled.forEach(l -> out.append(l).append('\n'));
        out.append("}\n\n");
        Graph g = Graph.parse(polled);
        g.dominators();
        String tail = attributes.substring(attributes.indexOf(')', attributes.indexOf("@" + name)) + 1);
        for (Loop loop : loops) {
            entry(out, loop, g, tail);
            out.append('@').append(record(loop)).append(" = hidden global ").append(RECORD_TYPE).append(" { i32 0, i32 0, i64 ")
                .append(loop.state()).append(", i8* bitcast (").append(functionType()).append(" @").append(name).append(" to i8*), i8* bitcast (")
                .append(type(loop)).append("* @").append(name).append(MARK).append(loop.number()).append(" to i8*) }, section \"").append(section).append("\", align 8\n\n");
        }
        return out.toString();
    }

    private String record(Loop loop) {
        return RECORD + name + "$" + loop.number();
    }

    private String functionType() {
        return result + " (" + String.join(", ", parameters.values()) + ")*";
    }

    private String type(Loop loop) {
        StringBuilder out = new StringBuilder(result).append(" (");
        for (Live l : loop.live()) out.append(out.charAt(out.length() - 1) == '(' ? "" : ", ").append(l.type());
        return out.append(")").toString();
    }

    private List<String> poll(Loop loop, String head) {
        String n = ".osr" + loop.number(), record = RECORD_TYPE + "* @" + record(loop), type = type(loop);
        List<String> out = new ArrayList<>(List.of(
            "  %flag" + n + " = load volatile i32, i32* getelementptr (" + RECORD_TYPE + ", " + record + ", i32 0, i32 0)",
            "  %wanted" + n + " = icmp ne i32 %flag" + n + ", 0",
            "  br i1 %wanted" + n + ", label %" + head + ".ask, label %" + head + ".on, !prof !{!\"branch_weights\", i32 1, i32 1000000}",
            head + ".ask:",
            "  %to" + n + " = call i8* @__jnative_osr(i8* bitcast (" + record + " to i8*)) cold nounwind willreturn memory(inaccessiblemem: readwrite)",
            "  %go" + n + " = icmp ne i8* %to" + n + ", null",
            "  br i1 %go" + n + ", label %" + head + ".leave, label %" + head + ".on",
            head + ".leave:",
            "  %entry" + n + " = bitcast i8* %to" + n + " to " + type + "*"));
        StringBuilder arguments = new StringBuilder();
        for (Live l : loop.live()) {
            String value = l.name();
            if (l.slot()) {
                value += n;
                out.add("  " + value + " = load " + l.type() + ", " + l.type() + "* " + l.name());
            }
            arguments.append(arguments.isEmpty() ? "" : ", ").append(l.type()).append(' ').append(value);
        }
        boolean none = result.equals("void");
        out.add("  " + (none ? "" : "%result" + n + " = ") + "notail call " + result + " %entry" + n + "(" + arguments + ")");
        out.add("  call void @__jnative_osr_left()");
        out.add(none ? "  ret void" : "  ret " + result + " %result" + n);
        out.add(head + ".on:");
        return out;
    }

    /** The function from this loop head on; {@code g} is the function with its polls. */
    private void entry(StringBuilder out, Loop loop, Graph g, String attributes) {
        int head = g.index.get(graph.blocks.get(loop.head()).label);
        BitSet after = g.reachable(head, -1);
        Map<String, Live> known = new HashMap<>();
        for (Live l : loop.live()) known.put(l.name(), l);
        // Set again on the way back to this loop: such a value needs a place instead of a name.
        Map<String, String> changing = new LinkedHashMap<>();
        Map<String, Integer> setIn = new HashMap<>();
        Set<String> storage = new LinkedHashSet<>();
        for (int b = 0; b < g.blocks.size(); b++) {
            if (!after.get(b)) continue;
            for (String line : g.blocks.get(b).lines) {
                Matcher m = DEFINITION.matcher(line);
                if (m.matches() && known.containsKey(m.group(1))) {
                    changing.put(m.group(1), known.get(m.group(1)).type());
                    setIn.put(m.group(1), b);
                }
                for (String token : operands(line)) if (slots.containsKey(token)) storage.add(token);
            }
        }
        for (Live l : loop.live()) if (l.slot()) storage.add(l.name());

        out.append("define ").append(result).append(" @").append(name).append(MARK).append(loop.number()).append("(");
        String separator = "";
        for (Live l : loop.live()) {
            out.append(separator).append(l.type()).append(' ').append(changing.containsKey(l.name()) ? l.name() + ".in" : l.argument());
            separator = ", ";
        }
        out.append(")").append(attributes).append(" {\nentry:\n");
        for (String slot : storage) out.append("  ").append(slot).append(" = ").append(place(slots.get(slot))).append('\n');
        for (Live l : loop.live()) {
            if (l.slot()) out.append("  store ").append(l.type()).append(' ').append(l.argument()).append(", ").append(l.type()).append("* ").append(l.name()).append('\n');
        }
        changing.forEach((v, type) -> out.append("  ").append(v).append(".at = ").append(place(type)).append("\n  store ")
            .append(type).append(' ').append(v).append(".in, ").append(type).append("* ").append(v).append(".at\n"));
        out.append("  %caller.osr = call i8* @llvm.returnaddress(i32 0)\n  call void @__jnative_osr_entered(i8* %caller.osr)\n  br label %")
            .append(g.blocks.get(head).label).append('\n');

        // Loads for the merges of a successor belong to the end of the block before it.
        Map<Integer, List<String>> atEnd = new HashMap<>();
        Map<Integer, List<String>> bodies = new LinkedHashMap<>();
        Map<Integer, List<String>> atStart = new HashMap<>();
        int[] fresh = {0};
        for (int b = 0; b < g.blocks.size(); b++) {
            if (!after.get(b)) continue;
            List<String> lines = new ArrayList<>();
            List<String> afterMerges = new ArrayList<>();
            for (String original : g.blocks.get(b).lines) {
                String line = original;
                boolean merge = line.contains(" = phi ");
                if (merge) {
                    StringBuilder kept = new StringBuilder(line.substring(0, line.indexOf('[')));
                    boolean any = false;
                    Matcher in = INCOMING.matcher(line);
                    while (in.find()) {
                        int from = g.index.get(in.group(2));
                        if (!after.get(from)) continue;
                        String value = in.group(1);
                        if (changing.containsKey(value) && setIn.get(value) != from) {
                            String loaded = value + ".u" + fresh[0]++;
                            atEnd.computeIfAbsent(from, k -> new ArrayList<>()).add(load(loaded, value, changing.get(value)));
                            value = loaded;
                        }
                        kept.append(any ? ", " : "").append("[ ").append(value).append(", %").append(in.group(2)).append(" ]");
                        any = true;
                    }
                    line = kept.toString();
                } else {
                    if (!afterMerges.isEmpty() && !line.contains(" = landingpad ")) {
                        lines.addAll(afterMerges);
                        afterMerges.clear();
                    }
                    for (String token : new LinkedHashSet<>(operands(line))) {
                        if (!changing.containsKey(token)) continue;
                        String loaded = token + ".u" + fresh[0]++;
                        lines.add(load(loaded, token, changing.get(token)));
                        Matcher m = DEFINITION.matcher(line);
                        int from = m.matches() ? m.start(2) : 0;
                        line = line.substring(0, from) + line.substring(from).replaceAll(Pattern.quote(token) + "(?![\\w.$-])", Matcher.quoteReplacement(loaded));
                    }
                }
                lines.add(line);
                Matcher m = DEFINITION.matcher(line);
                if (!m.matches() || !changing.containsKey(m.group(1))) continue;
                String type = changing.get(m.group(1)), store = "  store " + type + " " + m.group(1) + ", " + type + "* " + m.group(1) + ".at";
                if (m.group(2).startsWith("invoke ")) {
                    Matcher to = TARGET.matcher(m.group(2));
                    if (to.find()) atStart.computeIfAbsent(g.index.get(to.group(1)), k -> new ArrayList<>()).add(store);
                } else if (merge) {
                    afterMerges.add(store);
                } else {
                    lines.add(store);
                }
            }
            bodies.put(b, lines);
        }
        bodies.forEach((b, lines) -> {
            Block block = new Block(g.blocks.get(b).label);
            block.lines.addAll(lines);
            int first = 0, end = block.end();
            while (first < lines.size() && lines.get(first).contains(" = phi ")) first++;
            block.lines.addAll(end, atEnd.getOrDefault(b, List.of()));
            block.lines.addAll(first, atStart.getOrDefault(b, List.of()));
            out.append(block.label).append(":\n");
            block.lines.forEach(l -> out.append(l).append('\n'));
        });
        out.append("}\n\n");
    }

    private static String load(String to, String value, String type) {
        return "  " + to + " = load " + type + ", " + type + "* " + value + ".at";
    }
}
