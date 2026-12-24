package io.github.kubyk01.application.service.optimizer;

import io.github.kubyk01.application.service.analyzer.dependencyresolver.DependencyResolver;
import io.github.kubyk01.application.service.codegen.llvm.LlvmRuntime;
import io.github.kubyk01.domain.analyzer.dependencyresolver.ClassNode;
import io.github.kubyk01.domain.analyzer.dependencyresolver.FieldNode;
import io.github.kubyk01.domain.analyzer.dependencyresolver.MethodNode;
import io.github.kubyk01.domain.ir.BasicBlock;
import io.github.kubyk01.domain.ir.Constant;
import io.github.kubyk01.domain.ir.Function;
import io.github.kubyk01.domain.ir.Instruction;
import io.github.kubyk01.domain.ir.Module;
import io.github.kubyk01.domain.ir.Opcode;
import io.github.kubyk01.domain.ir.Parameter;
import io.github.kubyk01.domain.ir.Temporary;
import io.github.kubyk01.domain.ir.Value;
import org.objectweb.asm.Opcodes;

import java.util.ArrayDeque;
import java.util.ArrayList;
import java.util.BitSet;
import java.util.Comparator;
import java.util.HashMap;
import java.util.HashSet;
import java.util.IdentityHashMap;
import java.util.LinkedHashSet;
import java.util.List;
import java.util.Map;
import java.util.Set;
import java.util.TreeSet;

public final class FieldLoadHoister {

    private static final int MAX_BLOCKS = 4000;

    private final DependencyResolver resolver;

    private FieldLoadHoister(DependencyResolver resolver) {
        this.resolver = resolver;
    }

    public static int apply(Module module, DependencyResolver resolver) {
        FieldLoadHoister h = new FieldLoadHoister(resolver);
        int hoisted = 0;
        for (Function f : module.getFunctions()) {
            if (f.getEntryBlock() == null) continue;
            hoisted += h.hoist(f);
        }
        System.out.println("FieldLoadHoister: " + hoisted + " loop-invariant field load(s) hoisted");
        return hoisted;
    }

    private record Loop(BasicBlock header, BasicBlock preheader, Set<BasicBlock> blocks) {}

    private int hoist(Function f) {
        List<BasicBlock> blocks = f.getBlocks();
        int n = blocks.size();
        if (n < 2 || n > MAX_BLOCKS) return 0;
        if (f.getTryCatchRanges() != null && !f.getTryCatchRanges().isEmpty()) return 0;
        for (BasicBlock b : blocks) if (!b.getExceptionalSuccessors().isEmpty()) return 0;
        Value self = receiver(f);
        int total = 0;
        for (boolean changed = true; changed; ) {
            changed = false;
            List<Loop> loops = loops(f);
            loops.sort(Comparator.comparingInt(l -> l.blocks().size()));
            for (Loop loop : loops) {
                int moved = hoistLoop(loop, self);
                if (moved > 0) {
                    total += moved;
                    changed = true;
                    break;
                }
            }
        }
        return total;
    }

    private Value receiver(Function f) {
        String cls = f.getOwnerClass();
        if (cls == null || f.getParameters().isEmpty()) return null;
        ClassNode node = resolver.getClassNode(cls);
        if (node == null || node.getMethods() == null) return null;
        for (MethodNode m : node.getMethods()) {
            if (f.getName().equals(LlvmRuntime.mangleMethod(cls, m.getName(), m.getDescriptor()))) {
                return m.isStatic() ? null : f.getParameters().getFirst();
            }
        }
        return null;
    }

    private List<Loop> loops(Function f) {
        List<BasicBlock> blocks = f.getBlocks();
        int n = blocks.size();
        Map<BasicBlock, Integer> index = new IdentityHashMap<>();
        for (int i = 0; i < n; i++) index.put(blocks.get(i), i);
        List<List<Integer>> preds = new ArrayList<>(n);
        for (int i = 0; i < n; i++) preds.add(new ArrayList<>());
        for (int i = 0; i < n; i++) {
            for (BasicBlock s : blocks.get(i).getSuccessors()) {
                Integer j = index.get(s);
                if (j != null) preds.get(j).add(i);
            }
        }
        int entry = index.getOrDefault(f.getEntryBlock(), -1);
        if (entry < 0) return List.of();
        BitSet[] dom = new BitSet[n];
        for (int i = 0; i < n; i++) {
            dom[i] = new BitSet(n);
            if (i == entry) dom[i].set(i);
            else dom[i].set(0, n);
        }
        for (boolean changed = true; changed; ) {
            changed = false;
            for (int i = 0; i < n; i++) {
                if (i == entry) continue;
                BitSet next = null;
                for (int p : preds.get(i)) {
                    if (next == null) next = (BitSet) dom[p].clone();
                    else next.and(dom[p]);
                }
                if (next == null) next = new BitSet(n);
                next.set(i);
                if (!next.equals(dom[i])) {
                    dom[i] = next;
                    changed = true;
                }
            }
        }
        Map<Integer, Set<Integer>> bodies = new HashMap<>();
        for (int b = 0; b < n; b++) {
            for (BasicBlock s : blocks.get(b).getSuccessors()) {
                Integer h = index.get(s);
                if (h == null || !dom[b].get(h)) continue;
                Set<Integer> body = bodies.computeIfAbsent(h, k -> new TreeSet<>(Set.of(k)));
                ArrayDeque<Integer> work = new ArrayDeque<>();
                if (body.add(b)) work.add(b);
                while (!work.isEmpty()) {
                    int x = work.poll();
                    for (int p : preds.get(x)) if (body.add(p)) work.add(p);
                }
            }
        }
        List<Loop> out = new ArrayList<>();
        for (Map.Entry<Integer, Set<Integer>> e : bodies.entrySet()) {
            int h = e.getKey();
            Set<Integer> body = e.getValue();
            int pre = -1;
            boolean single = true;
            for (int p : preds.get(h)) {
                if (body.contains(p)) continue;
                if (pre >= 0) single = false;
                pre = p;
            }
            if (!single || pre < 0) continue;
            BasicBlock preheader = blocks.get(pre);
            if (preheader.getSuccessors().size() != 1 || preheader.getSuccessors().getFirst() != blocks.get(h)) continue;
            Set<BasicBlock> loopBlocks = new LinkedHashSet<>();
            for (int x : body) loopBlocks.add(blocks.get(x));
            out.add(new Loop(blocks.get(h), preheader, loopBlocks));
        }
        return out;
    }

    private int hoistLoop(Loop loop, Value self) {
        Set<String> written = new HashSet<>();
        for (BasicBlock b : loop.blocks()) {
            for (Instruction x : b.getInstructions()) {
                switch (x.getOpcode()) {
                    case CALL, VIRTUAL_CALL, INTERFACE_CALL, STATIC_CALL, SPECIAL_CALL, INVOKEDYNAMIC,
                         MONITOR_ENTER, MONITOR_EXIT, FREE -> {
                        return 0;
                    }
                    case PUT_FIELD -> {
                        String key = key(x);
                        if (key == null) return 0;
                        written.add(key);
                    }
                    default -> { }
                }
            }
        }
        List<Instruction> moved = new ArrayList<>();
        for (BasicBlock b : loop.blocks()) {
            List<Instruction> insts = b.getInstructions();
            for (int i = 0; i < insts.size(); i++) {
                Instruction x = insts.get(i);
                if (x.getOpcode() != Opcode.GET_FIELD || x.getResult() == null) continue;
                String key = key(x);
                if (key == null || written.contains(key) || volatileField(key)) continue;
                Value base = x.getOperands().getFirst();
                if (!nonNullOutside(base, self, loop)) continue;
                insts.remove(i);
                i--;
                moved.add(x);
            }
        }
        if (moved.isEmpty()) return 0;
        List<Instruction> pre = loop.preheader().getInstructions();
        for (Instruction x : moved) {
            x.setParent(loop.preheader());
            pre.add(x);
        }
        return moved.size();
    }

    private static boolean nonNullOutside(Value base, Value self, Loop loop) {
        switch (base) {
            case null -> {
                return false;
            }
            case Parameter ignored when base == self -> {
                return true;
            }
            case Temporary t when t.getDefiningInstruction() != null -> {
                Instruction def = t.getDefiningInstruction();
                if (def.getOpcode() != Opcode.NEW) return false;
                for (BasicBlock b : loop.blocks()) if (b.getInstructions().contains(def)) return false;
                return true;
            }
            default -> {
            }
        }
        return false;
    }

    private static String key(Instruction x) {
        List<Value> ops = x.getOperands();
        if (ops.size() < 2 || !(ops.get(1) instanceof Constant c) || !c.getType().isReference() || c.getValue() == null) {
            return null;
        }
        return c.getValue().toString();
    }

    private boolean volatileField(String key) {
        int dot = key.lastIndexOf('.');
        if (dot <= 0) return true;
        FieldNode field = resolver.getField(key.substring(0, dot), key.substring(dot + 1));
        return field == null || (field.getAccess() & Opcodes.ACC_VOLATILE) != 0;
    }
}
