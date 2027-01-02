package io.github.kubyk01.application.service.codegen.llvm;

import io.github.kubyk01.application.service.analyzer.dependencyresolver.DependencyResolver;
import io.github.kubyk01.application.service.optimizer.VectorLanes;
import io.github.kubyk01.domain.ir.BasicBlock;
import io.github.kubyk01.domain.ir.CondBranchTerminator;
import io.github.kubyk01.domain.ir.Constant;
import io.github.kubyk01.domain.ir.Function;
import io.github.kubyk01.domain.ir.Instruction;
import io.github.kubyk01.domain.ir.Module;
import io.github.kubyk01.domain.ir.Opcode;
import io.github.kubyk01.domain.ir.Temporary;
import io.github.kubyk01.domain.ir.Terminator;
import io.github.kubyk01.domain.ir.ThrowTerminator;
import io.github.kubyk01.domain.ir.Value;
import io.github.kubyk01.util.LlvmUtil;
import reactor.core.scheduler.Scheduler;

import java.util.ArrayDeque;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.Collections;
import java.util.Comparator;
import java.util.Deque;
import java.util.HashMap;
import java.util.HashSet;
import java.util.IdentityHashMap;
import java.util.LinkedHashSet;
import java.util.List;
import java.util.Map;
import java.util.Objects;
import java.util.Set;
import java.util.concurrent.ConcurrentHashMap;

/**
 * Decides where a method looks whether somebody waits for its thread to reach a safepoint.
 *
 * <p>A thread must not run on forever without looking, and that takes a loop or a recursion. So there is a
 * poll in every loop that calls something, except for innermost loops that count up to a limit and call
 * nothing but short straight-line methods, and one at the start of so many methods that every cycle in the call graph
 * that can fan out has one. For those the methods of a cycle are taken that ran least in the recording, then the
 * biggest: there it matters least, while the short methods, which are called most often and inlined
 * everywhere, stay free of it. A build that records has a poll in all of them.</p>
 *
 * <p>Methods with a frame and native calls are safepoints anyway.</p>
 */
final class SafepointPolls {
    private static final int SHARE = 16;
    private static final int[] NONE = new int[0];
    private static final Set<String> QUIET_RUNTIME = Set.of("__jnative_clinit_enter", "__jnative_clinit_exit",
            "__jnative_get_exception_object", "__jnative_free_container", "__jnative_free_container_storage");
    private static final String VAR_HANDLE = "java/lang/invoke/VarHandle.";

    private final Module module;
    private final DependencyResolver resolver;
    private final Scheduler scheduler;
    private final ReceiverProfile profile;
    private final List<Function> functions = new ArrayList<>();
    private final Map<String, Integer> index = new HashMap<>();
    private final Map<String, Integer> dispatchIds = new ConcurrentHashMap<>();
    private final Map<String, Set<String>> lambdas = new HashMap<>();

    private record Facts(int[] direct, Set<String> dispatched, boolean opaque, boolean framed, boolean loops, int size) {}

    private SafepointPolls(Module module, DependencyResolver resolver, Scheduler scheduler, ReceiverProfile profile) {
        this.module = module;
        this.resolver = resolver;
        this.scheduler = scheduler;
        this.profile = profile;
    }

    /**
     * With {@code running}, the methods replace those of a program that runs already. Its polls stay where they are;
     * more are added only to the cycles that the changed methods close.
     */
    static void plan(Module module, DependencyResolver resolver, Scheduler scheduler, ReceiverProfile profile,
                     LlvmGlobalEmitter.Plan running) {
        new SafepointPolls(module, resolver, scheduler, profile).run(running);
    }

    static LlvmGlobalEmitter.Plan planOf(Module module, List<String> initializedFirst) {
        Set<String> polling = new HashSet<>(), recorded = new HashSet<>();
        for (Function f : module.getFunctions()) {
            if (f.getEntryBlock() == null) continue;
            if (f.isPolling()) polling.add(f.getName());
            if (f.isPollingRecorded()) recorded.add(f.getName());
        }
        return new LlvmGlobalEmitter.Plan(initializedFirst, polling, recorded);
    }

    private void run(LlvmGlobalEmitter.Plan running) {
        for (Function f : module.getFunctions()) {
            if (f.getEntryBlock() == null) continue;
            index.put(f.getName(), functions.size());
            functions.add(f);
        }
        collectLambdas();
        List<Facts> facts = LlvmUtil.parallelMapOrdered(functions, scheduler, this::factsOf);
        boolean[] brief = briefMethods(facts);
        int n = functions.size();
        boolean[] polls = new boolean[n];
        for (int i = 0; i < n; i++) {
            String name = functions.get(i).getName();
            polls[i] = !facts.get(i).framed() && (facts.get(i).opaque() || running != null && running.polling().contains(name));
            if (running != null) functions.get(i).setPollingRecorded(running.pollingRecorded().contains(name));
        }
        breakCycles(facts, polls, running != null);
        int atEntry = 0;
        for (int i = 0; i < n; i++) {
            functions.get(i).setPolling(polls[i]);
            if (polls[i]) atEntry++;
        }
        int inLoops = LlvmUtil.parallelMapOrdered(functions, scheduler, f -> planLoops(f, brief))
                .stream().mapToInt(Integer::intValue).sum();
        System.out.println("Safepoint polls: " + atEntry + " at the start of " + n + " method(s), " + inLoops + " in loops.");
    }

    // ------------------------------------------------------------------ calls

    static boolean isCall(Opcode op) {
        return switch (op) {
            case CALL, VIRTUAL_CALL, INTERFACE_CALL, STATIC_CALL, SPECIAL_CALL, INVOKEDYNAMIC -> true;
            default -> false;
        };
    }

    private static String calleeOf(Instruction call) {
        Opcode op = call.getOpcode();
        int at = op == Opcode.STATIC_CALL || op == Opcode.CALL ? 0 : 1;
        return op != Opcode.INVOKEDYNAMIC && call.getOperands().size() > at
                && call.getOperands().get(at) instanceof Constant c && c.getValue() instanceof String s ? s : null;
    }

    private Function target(String callee) {
        Function f = module.getFunction(callee);
        return f != null ? f : module.getFunction(LlvmRuntime.mangleCallable(callee));
    }

    private static String methodName(String callee) {
        int paren = callee.indexOf('(');
        return paren < 0 ? callee : callee.substring(callee.lastIndexOf('.', paren) + 1, paren);
    }

    // The object behind an interface can be a lambda, which no class of the resolver stands for.
    private void collectLambdas() {
        for (Function f : functions) {
            for (BasicBlock b : f.getBlocks()) {
                for (Instruction i : b.getInstructions()) {
                    if (!LlvmUtil.isLambdaCreation(i)) continue;
                    var info = (io.github.kubyk01.domain.ir.InvokeDynamicInfo) i.getInvokedynamicData();
                    lambdas.computeIfAbsent(info.name(), k -> new HashSet<>())
                            .add("adaptor_" + info.resolvedCall().getLambdaStructName());
                }
            }
        }
    }

    private Facts factsOf(Function f) {
        Set<Integer> direct = new HashSet<>();
        Set<String> dispatched = new HashSet<>();
        boolean opaque = false, framed = false;
        int size = 0;
        Set<BasicBlock> throwing = throwingBlocks(f);
        for (BasicBlock b : f.getBlocks()) {
            for (Instruction i : b.getInstructions()) {
                Opcode op = i.getOpcode();
                if (op != Opcode.NOP) size++;
                framed |= LlvmFunctionEmitter.ownsFrameStorage(i);
                if (!isCall(op) || LlvmUtil.isLambdaCreation(i) || throwing.contains(b)) continue;
                String callee = calleeOf(i);
                if (callee == null || i.isPolymorphicSignature()) {
                    // An access to a variable never comes back here, a method handle can.
                    opaque |= callee == null || !callee.startsWith(VAR_HANDLE);
                } else if (op == Opcode.VIRTUAL_CALL || op == Opcode.INTERFACE_CALL) {
                    String key = dispatchKey(op, callee);
                    dispatchIds.putIfAbsent(key, 0);
                    dispatched.add(key);
                } else if (!LlvmUtil.isLazyClinitWrapper(callee)) {
                    // An initializer runs once, so a cycle through one ends.
                    Function g = target(callee);
                    if (g == null) opaque |= !QUIET_RUNTIME.contains(callee) && !callee.startsWith(VectorLanes.PREFIX);
                    else if (g.getEntryBlock() != null) direct.add(index.get(g.getName()));
                }
            }
        }
        return new Facts(direct.isEmpty() ? NONE : direct.stream().mapToInt(Integer::intValue).toArray(),
                dispatched, opaque, framed, !backEdges(f).isEmpty(), size);
    }

    private static String dispatchKey(Opcode op, String callee) {
        return (op == Opcode.INTERFACE_CALL ? "I" : "V") + callee;
    }

    /** The blocks after which the method can only end with an exception. What they call to create it is no recursion. */
    private static Set<BasicBlock> throwingBlocks(Function f) {
        Set<BasicBlock> out = Collections.newSetFromMap(new IdentityHashMap<>());
        if (f.getTryCatchRanges() != null && !f.getTryCatchRanges().isEmpty()) return out;
        for (boolean more = true; more; ) {
            more = false;
            for (BasicBlock b : f.getBlocks()) {
                if (out.contains(b)) continue;
                List<BasicBlock> next = successors(b);
                if (b.getTerminator() instanceof ThrowTerminator || !next.isEmpty() && out.containsAll(next)) more |= out.add(b);
            }
        }
        return out;
    }

    private int[] targetsOf(String key) {
        String callee = key.substring(1);
        Set<Integer> out = new HashSet<>();
        for (String method : resolver.dispatchTargets(callee)) {
            Integer i = index.get(LlvmRuntime.mangleCallable(method));
            if (i != null) out.add(i);
        }
        if (key.charAt(0) == 'I') {
            for (String adaptor : lambdas.getOrDefault(methodName(callee), Set.of())) {
                Integer i = index.get(adaptor);
                if (i != null) out.add(i);
            }
        }
        return out.stream().mapToInt(Integer::intValue).toArray();
    }

    // ------------------------------------------------------------------ methods without loops that call only such methods

    private boolean[] briefMethods(List<Facts> facts) {
        int n = facts.size();
        byte[] state = new byte[n];     // 1: being looked at, 2: brief, 3: not
        int[] at = new int[n];
        for (int root = 0; root < n; root++) {
            if (state[root] != 0) continue;
            Deque<Integer> stack = new ArrayDeque<>();
            stack.push(root);
            while (!stack.isEmpty()) {
                int f = stack.peek();
                Facts x = facts.get(f);
                if (state[f] == 0) state[f] = (byte) (x.loops() || x.opaque() || !x.dispatched().isEmpty() ? 3 : 1);
                if (state[f] == 1) {
                    if (at[f] < x.direct().length) {
                        int callee = x.direct()[at[f]];
                        if (state[callee] == 0) {
                            stack.push(callee);
                        } else if (state[callee] == 2) {
                            at[f]++;
                        } else {
                            state[f] = 3;
                        }
                        continue;
                    }
                    state[f] = 2;
                }
                stack.pop();
            }
        }
        boolean[] brief = new boolean[n];
        for (int i = 0; i < n; i++) brief[i] = state[i] == 2;
        return brief;
    }

    // ------------------------------------------------------------------ recursion

    private void breakCycles(List<Facts> facts, boolean[] polls, boolean reload) {
        int n = facts.size();
        // One node per dispatched method keeps the graph small: thousands of places share its targets.
        List<String> keys = new ArrayList<>(dispatchIds.keySet());
        Collections.sort(keys);
        for (int i = 0; i < keys.size(); i++) dispatchIds.put(keys.get(i), n + i);
        List<int[]> targets = LlvmUtil.parallelMapOrdered(keys, scheduler, this::targetsOf);
        int[][] edges = new int[n + keys.size()][];
        for (int i = 0; i < n; i++) {
            Facts f = facts.get(i);
            int[] out = Arrays.copyOf(f.direct(), f.direct().length + f.dispatched().size());
            int k = f.direct().length;
            for (String key : f.dispatched()) out[k++] = dispatchIds.get(key);
            edges[i] = out;
        }
        for (int i = 0; i < keys.size(); i++) edges[n + i] = targets.get(i);

        boolean[] done = new boolean[edges.length];
        for (int i = 0; i < n; i++) done[i] = polls[i] || facts.get(i).framed();
        long[] runs = functions.stream().mapToLong(f -> profile.runs(f.getName())).toArray();
        for (boolean all = profile.active() && !reload; ; all = false) {
            List<int[]> cycles = cycles(edges, done);
            for (int[] cycle : all ? cycles : List.<int[]>of()) {
                for (int i : cycle) {
                    if (i >= n) continue;
                    functions.get(i).setPollingRecorded(true);
                    polls[i] = profile.isRecording();
                }
            }
            if (cycles.isEmpty() || all && profile.isRecording()) return;
            boolean[] left = new boolean[edges.length];
            boolean[] on = new boolean[edges.length];
            for (int[] cycle : cycles) {
                int[] methods = Arrays.stream(cycle).filter(i -> i < n).toArray();
                for (int i : cycle) on[i] = true;
                boolean fansOut = Arrays.stream(methods).anyMatch(i -> fansOut(functions.get(i), on));
                for (int i : cycle) on[i] = false;
                if (!fansOut) continue;
                Integer[] first = Arrays.stream(methods).boxed().toArray(Integer[]::new);
                Arrays.sort(first, Comparator.comparingLong((Integer i) -> runs[i])
                        .thenComparingInt(i -> -facts.get(i).size()).thenComparing(i -> functions.get(i).getName()));
                int take = Math.max(1, first.length / SHARE);
                // One that ran is taken only when no cycle has another left.
                while (runs[first[0]] == 0 && runs[first[take - 1]] > 0) take--;
                for (int i : cycle) left[i] = true;
                for (int i = 0; i < take; i++) {
                    polls[first[i]] = true;
                    left[first[i]] = false;
                }
            }
            // Whatever is on no cycle now never will be.
            for (int i = 0; i < done.length; i++) done[i] = !left[i];
        }
    }

    /**
     * Whether a method calls back into its cycle twice on one way through it. If none does, the calls between two polls
     * are one chain, which is over when the stack is: the loops that call something have a poll of their own.
     */
    private boolean fansOut(Function f, boolean[] on) {
        List<BackEdge> polled = backEdges(f);
        Set<BasicBlock> throwing = throwingBlocks(f);
        Map<BasicBlock, Integer> calls = new IdentityHashMap<>();   // from a block to the end, -1 for those on the path to it
        Deque<BasicBlock> path = new ArrayDeque<>();
        path.push(f.getEntryBlock());
        while (!path.isEmpty()) {
            BasicBlock b = path.peek();
            Set<BasicBlock> next = Collections.newSetFromMap(new IdentityHashMap<>());
            next.addAll(successors(b));
            next.addAll(b.getExceptionalSuccessors());
            Integer known = calls.putIfAbsent(b, -1);
            if (known == null) {
                for (BasicBlock s : next) if (!calls.containsKey(s)) path.push(s);
                continue;
            }
            path.pop();
            if (known >= 0) continue;
            int most = 0;
            for (BasicBlock s : next) {
                most = Math.max(most, calls.get(s));
                // A loop through a handler has no poll.
                if (calls.get(s) < 0 && polled.stream().noneMatch(e -> e.latch() == b && e.head() == s)) return true;
            }
            if (!throwing.contains(b)) for (Instruction i : b.getInstructions()) if (leadsInto(i, on)) most++;
            if (most > 1) return true;
            calls.put(b, most);
        }
        return false;
    }

    private boolean leadsInto(Instruction i, boolean[] on) {
        Opcode op = i.getOpcode();
        if (!isCall(op) || LlvmUtil.isLambdaCreation(i)) return false;
        String callee = calleeOf(i);
        if (callee == null || i.isPolymorphicSignature() || LlvmUtil.isLazyClinitWrapper(callee)) return false;
        if (op == Opcode.VIRTUAL_CALL || op == Opcode.INTERFACE_CALL) return on[dispatchIds.get(dispatchKey(op, callee))];
        Function g = target(callee);
        return g != null && g.getEntryBlock() != null && on[index.get(g.getName())];
    }

    /** The strongly connected components with a cycle, without the nodes that are done. */
    private static List<int[]> cycles(int[][] edges, boolean[] done) {
        int n = edges.length;
        int[] number = new int[n], low = new int[n], stack = new int[n], call = new int[n], at = new int[n];
        boolean[] open = new boolean[n];
        int counter = 0, sp = 0;
        List<int[]> out = new ArrayList<>();
        for (int root = 0; root < n; root++) {
            if (done[root] || number[root] != 0) continue;
            int cp = 0;
            number[root] = low[root] = ++counter;
            stack[sp++] = root;
            open[root] = true;
            call[cp] = root;
            at[cp++] = 0;
            while (cp > 0) {
                int u = call[cp - 1];
                if (at[cp - 1] < edges[u].length) {
                    int v = edges[u][at[cp - 1]++];
                    if (done[v]) continue;
                    if (number[v] == 0) {
                        number[v] = low[v] = ++counter;
                        stack[sp++] = v;
                        open[v] = true;
                        call[cp] = v;
                        at[cp++] = 0;
                    } else if (open[v]) {
                        low[u] = Math.min(low[u], number[v]);
                    }
                    continue;
                }
                cp--;
                if (cp > 0) low[call[cp - 1]] = Math.min(low[call[cp - 1]], low[u]);
                if (low[u] != number[u]) continue;
                int from = sp - 1;
                while (stack[from] != u) from--;
                int[] component = Arrays.copyOfRange(stack, from, sp);
                for (int v : component) open[v] = false;
                sp = from;
                if (component.length > 1 || Arrays.stream(edges[u]).anyMatch(v -> v == u)) out.add(component);
            }
        }
        return out;
    }

    // ------------------------------------------------------------------ loops

    private record BackEdge(BasicBlock latch, BasicBlock head) {}

    private static List<BasicBlock> successors(BasicBlock b) {
        Set<BasicBlock> out = new LinkedHashSet<>();
        Terminator t = b.getTerminator();
        if (t != null) for (BasicBlock s : t.getTargets()) if (s != null) out.add(s);
        for (BasicBlock s : b.getSuccessors()) if (s != null) out.add(s);
        return new ArrayList<>(out);
    }

    private static List<BackEdge> backEdges(Function f) {
        List<BasicBlock> blocks = f.getBlocks();
        if (blocks.size() == 1 && successors(blocks.getFirst()).isEmpty()) return List.of();
        List<BackEdge> out = new ArrayList<>();
        Map<BasicBlock, Boolean> active = new IdentityHashMap<>();
        List<BasicBlock> roots = new ArrayList<>(blocks.size() + 1);
        roots.add(f.getEntryBlock());
        roots.addAll(blocks);
        for (BasicBlock root : roots) {
            if (active.containsKey(root)) continue;
            Deque<BasicBlock> path = new ArrayDeque<>();
            Deque<java.util.Iterator<BasicBlock>> next = new ArrayDeque<>();
            active.put(root, true);
            path.push(root);
            next.push(successors(root).iterator());
            while (!path.isEmpty()) {
                BasicBlock b = path.peek();
                if (!next.peek().hasNext()) {
                    active.put(b, false);
                    path.pop();
                    next.pop();
                    continue;
                }
                BasicBlock s = next.peek().next();
                Boolean seen = active.get(s);
                if (seen == null) {
                    active.put(s, true);
                    path.push(s);
                    next.push(successors(s).iterator());
                } else if (seen) {
                    out.add(new BackEdge(b, s));
                }
            }
        }
        return out;
    }

    private int planLoops(Function f, boolean[] brief) {
        List<BackEdge> edges = backEdges(f);
        if (edges.isEmpty()) return 0;
        Map<BasicBlock, List<BasicBlock>> before = new IdentityHashMap<>();
        for (BasicBlock b : f.getBlocks()) for (BasicBlock s : successors(b)) before.computeIfAbsent(s, k -> new ArrayList<>()).add(b);
        Set<BasicBlock> polls = Collections.newSetFromMap(new IdentityHashMap<>());
        for (BackEdge edge : edges) {
            Set<BasicBlock> body = Collections.newSetFromMap(new IdentityHashMap<>());
            Deque<BasicBlock> work = new ArrayDeque<>();
            body.add(edge.head());
            if (body.add(edge.latch())) work.add(edge.latch());
            while (!work.isEmpty()) {
                for (BasicBlock p : before.getOrDefault(work.poll(), List.of())) if (body.add(p)) work.add(p);
            }
            boolean calls = false;
            boolean brisk = edges.stream().allMatch(e -> e.head() == edge.head() || !body.contains(e.latch()));
            for (BasicBlock b : body) {
                for (Instruction i : b.getInstructions()) {
                    if (!isCall(i.getOpcode()) || LlvmUtil.isLambdaCreation(i)) continue;
                    calls = true;
                    brisk &= isBrief(i, brief);
                }
            }
            if (calls && !(brisk && counts(edge, body))) polls.add(edge.latch());
        }
        f.setPollingBlocks(polls);
        return polls.size();
    }

    private boolean isBrief(Instruction call, boolean[] brief) {
        String callee = calleeOf(call);
        if (callee == null) return false;
        if (call.isPolymorphicSignature()) return callee.startsWith(VAR_HANDLE);
        List<Function> targets = new ArrayList<>();
        switch (call.getOpcode()) {
            case STATIC_CALL, SPECIAL_CALL, CALL -> {
                if (LlvmUtil.isLazyClinitWrapper(callee)) return true;
                targets.add(target(callee));
            }
            case VIRTUAL_CALL -> {
                Set<String> methods = resolver.dispatchTargets(callee);
                if (methods.isEmpty() || methods.size() > 4) return false;
                for (String m : methods) targets.add(module.getFunction(LlvmRuntime.mangleCallable(m)));
            }
            default -> {
                return false;
            }
        }
        return targets.stream().allMatch(g -> g != null && g.getEntryBlock() != null && brief[index.get(g.getName())]);
    }

    /** Whether each turn moves an int by a constant and compares it: that ends, if only by an overflow. */
    private static boolean counts(BackEdge edge, Set<BasicBlock> body) {
        for (BasicBlock b : List.of(edge.head(), edge.latch())) {
            if (!(b.getTerminator() instanceof CondBranchTerminator branch)
                    || body.contains(branch.getTrueTarget()) && body.contains(branch.getFalseTarget())
                    || !(definition(branch.getCondition()) instanceof Instruction test)) continue;
            switch (test.getOpcode()) {
                case LT, LE, GT, GE -> { }
                default -> {
                    continue;
                }
            }
            for (Value v : test.getOperands()) {
                Instruction read = stepped(v);
                if (read != null && read.getOpcode() == Opcode.LOAD && read.getLocalIndex() >= 0
                        && onlyStepped(read.getLocalIndex(), edge.latch(), body)) return true;
            }
        }
        return false;
    }

    private static Instruction definition(Value v) {
        return v instanceof Temporary t ? t.getDefiningInstruction() : null;
    }

    /** What reads the variable {@code v} was computed from by adding constants, or whatever else defines {@code v}. */
    private static Instruction stepped(Value v) {
        Instruction d = definition(v);
        for (int k = 0; k < 4 && d != null; k++) {
            if (d.getOpcode() != Opcode.ADD && d.getOpcode() != Opcode.SUB || !isStep(d.getOperands().get(1))) return d;
            d = definition(d.getOperands().getFirst());
        }
        return d;
    }

    private static boolean isStep(Value v) {
        return v instanceof Constant c && c.getValue() instanceof Integer step && step != 0;
    }

    private static boolean onlyStepped(int local, BasicBlock latch, Set<BasicBlock> body) {
        boolean always = false;
        int direction = 0;
        for (BasicBlock b : body) {
            for (Instruction i : b.getInstructions()) {
                if (i.getOpcode() != Opcode.STORE || i.getLocalIndex() != local) continue;
                Instruction add = definition(i.getOperands().getFirst());
                if (add == null || add.getOpcode() != Opcode.ADD && add.getOpcode() != Opcode.SUB || !isStep(add.getOperands().get(1))) return false;
                Instruction read = definition(add.getOperands().getFirst());
                if (read == null || read.getOpcode() != Opcode.LOAD || read.getLocalIndex() != local) return false;
                int step = (Integer) ((Constant) add.getOperands().get(1)).getValue();
                int way = Integer.signum(step) * (add.getOpcode() == Opcode.ADD ? 1 : -1);
                if (direction != 0 && way != direction) return false;
                direction = way;
                always |= b == latch;
            }
        }
        return always;
    }
}
