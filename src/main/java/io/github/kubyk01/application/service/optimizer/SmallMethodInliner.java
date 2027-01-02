package io.github.kubyk01.application.service.optimizer;

import io.github.kubyk01.application.service.analyzer.dependencyresolver.DependencyResolver;
import io.github.kubyk01.application.service.codegen.llvm.LlvmRuntime;
import io.github.kubyk01.domain.analyzer.dependencyresolver.ClassNode;
import io.github.kubyk01.domain.analyzer.dependencyresolver.MethodNode;
import io.github.kubyk01.domain.ir.BasicBlock;
import io.github.kubyk01.domain.ir.BranchTerminator;
import io.github.kubyk01.domain.ir.Function;
import io.github.kubyk01.domain.ir.Instruction;
import io.github.kubyk01.domain.ir.Module;
import io.github.kubyk01.domain.ir.Opcode;
import io.github.kubyk01.domain.ir.Parameter;
import io.github.kubyk01.domain.ir.ReturnTerminator;
import io.github.kubyk01.domain.ir.Temporary;
import io.github.kubyk01.domain.ir.Terminator;
import io.github.kubyk01.domain.ir.Type;
import io.github.kubyk01.domain.ir.Value;
import io.github.kubyk01.util.LlvmUtil;
import org.objectweb.asm.Opcodes;

import java.util.ArrayList;
import java.util.HashMap;
import java.util.HashSet;
import java.util.IdentityHashMap;
import java.util.List;
import java.util.Map;
import java.util.Set;
import java.util.function.Predicate;

/**
 * Puts small methods into the methods that call them, before the analyses run. LLVM does that too, but it is too late
 * for objects that only one method uses.
 */
final class SmallMethodInliner {

    private static final int SMALL = 80, MOST = 3000, TIMES = 40;

    private final Module module;
    private final DependencyResolver resolver;
    private final Predicate<String> wanted;
    private final Set<String> extended = new HashSet<>();
    private final Map<Function, Boolean> suitable = new IdentityHashMap<>();

    /** @param wanted tells from the full name of a method whether it is worth it */
    SmallMethodInliner(Module module, DependencyResolver resolver, Predicate<String> wanted) {
        this.module = module;
        this.resolver = resolver;
        this.wanted = wanted;
        for (Function f : module.getFunctions()) {
            ClassNode c = f.getOwnerClass() == null ? null : resolver.getClassNode(f.getOwnerClass());
            if (c != null && c.getSuperName() != null) extended.add(c.getSuperName());
        }
    }

    boolean inline(Function f) {
        boolean changed = false;
        int size = size(f);
        Map<Function, Integer> times = new IdentityHashMap<>();
        for (int b = 0; b < f.getBlocks().size(); b++) {
            BasicBlock block = f.getBlocks().get(b);
            for (int i = 0; i < block.getInstructions().size() && size < MOST; i++) {
                Instruction call = block.getInstructions().get(i);
                Function callee = callee(f, call);
                if (callee == null || times.merge(callee, 1, Integer::sum) > TIMES) continue;
                size += size(callee);
                replace(f, block, i, call, callee);
                changed = true;
                break;  // what follows the call is in a block of its own now
            }
        }
        return changed;
    }

    private static int size(Function f) {
        int n = 0;
        for (BasicBlock b : f.getBlocks()) n += b.getInstructions().size();
        return n;
    }

    private Function callee(Function caller, Instruction call) {
        int at = switch (call.getOpcode()) {
            case VIRTUAL_CALL, SPECIAL_CALL -> 1;
            case STATIC_CALL -> 0;
            default -> -1;
        };
        String name = at < 0 ? null : LlvmUtil.extractCalleeName(call);
        if (name == null || !wanted.test(name)) return null;
        int open = name.indexOf('('), dot = name.lastIndexOf('.', open);
        if (dot < 0) return null;
        String owner = name.substring(0, dot);
        ClassNode cls = resolver.getClassNode(owner);
        if (cls == null || cls.isExternal()) return null;
        MethodNode method = null;
        for (MethodNode m : cls.getMethods()) {
            if (m.getName().equals(name.substring(dot + 1, open)) && m.getDescriptor().equals(name.substring(open))) method = m;
        }
        if (method == null || method.isStatic() != (at == 0) || (method.getAccess() & (Opcodes.ACC_SYNCHRONIZED | Opcodes.ACC_NATIVE)) != 0) return null;
        if (call.getOpcode() == Opcode.VIRTUAL_CALL && extended.contains(owner) && ((cls.getAccess() | method.getAccess()) & Opcodes.ACC_FINAL) == 0) return null;
        // The class starts at the first call of one of its static methods.
        if (at == 0 && !owner.equals(caller.getOwnerClass()) && cls.getMethods().stream().anyMatch(m -> m.getName().equals("<clinit>"))) return null;
        Function f = module.getFunction(LlvmRuntime.mangleCallable(name));
        if (f == null || f == caller || !suitable.computeIfAbsent(f, this::suitable)) return null;
        List<Value> given = LlvmUtil.getCallArguments(call);
        if (given.size() != f.getParameters().size()) return null;
        for (int i = 0; i < given.size(); i++) if (!same(given.get(i).getType(), f.getParameters().get(i).getType())) return null;
        if (call.getResult() == null) return f;
        for (BasicBlock b : f.getBlocks()) {
            if (b.getTerminator() instanceof ReturnTerminator r && (r.getValue() == null || !same(r.getValue().getType(), call.getResult().getType()))) return null;
        }
        return f;
    }

    private static boolean same(Type a, Type b) {
        return a == b || !a.isPrimitive() && !b.isPrimitive() && !a.isUnknown() && !b.isUnknown();
    }

    private boolean suitable(Function f) {
        if (f.getEntryBlock() == null || !IrEdits.simple(f) || size(f) > SMALL || !f.getEntryBlock().getPredecessors().isEmpty()) return false;
        boolean returns = false;
        for (BasicBlock b : IrEdits.reachable(f)) {
            returns |= b.getTerminator() instanceof ReturnTerminator;
            if (b.getTerminator() instanceof io.github.kubyk01.domain.ir.IndirectBranchTerminator) return false;
            for (Instruction x : b.getInstructions()) {
                switch (x.getOpcode()) {
                    case INVOKEDYNAMIC, MONITOR_ENTER, MONITOR_EXIT, JSR, INDIRECT_BRANCH -> {
                        return false;
                    }
                    case STATIC_CALL, SPECIAL_CALL, VIRTUAL_CALL, INTERFACE_CALL, CALL -> {
                        String name = LlvmUtil.extractCalleeName(x);
                        if (name == null || LlvmRuntime.mangleCallable(name).equals(f.getName()) || x.isPolymorphicSignature()) return false;
                    }
                    default -> { }
                }
            }
        }
        return returns;
    }

    private void replace(Function f, BasicBlock block, int at, Instruction call, Function callee) {
        BasicBlock tail = IrEdits.split(f, block, at + 1);
        block.getInstructions().remove(at);
        List<Value> given = LlvmUtil.getCallArguments(call);
        if (call.getOpcode() != Opcode.STATIC_CALL && !(given.getFirst() instanceof Temporary t
                && t.getDefiningInstruction() != null && t.getDefiningInstruction().getOpcode() == Opcode.NEW)) {
            Temporary there = IrEdits.add(block, IrEdits.call(BoxedFieldUnboxer.NONNULL_FLAG, given.getFirst()), Type.INT);
            IrEdits.add(block, IrEdits.call(BoxedFieldUnboxer.REQUIRE_FLAG, there), null);
        }
        Map<Value, Value> values = new IdentityHashMap<>();
        for (int i = 0; i < given.size(); i++) {
            Parameter p = callee.getParameters().get(i);
            values.put(p, given.get(i));
        }
        List<BasicBlock> from = IrEdits.reachable(callee);
        Map<BasicBlock, BasicBlock> blocks = new IdentityHashMap<>();
        BasicBlock last = block;
        for (BasicBlock b : from) {
            blocks.put(b, last = IrEdits.block(f, last));
            for (Instruction x : b.getInstructions()) {
                if (x.getResult() == null) continue;
                Temporary t = new Temporary(x.getResult().getType());
                values.put(x.getResult(), t);
            }
        }
        List<BasicBlock> returning = new ArrayList<>();
        List<Value> results = new ArrayList<>();
        for (BasicBlock b : from) {
            BasicBlock to = blocks.get(b);
            List<BasicBlock> before = b.getPredecessors();
            for (Instruction x : b.getInstructions()) {
                Instruction y = copy(x);
                for (int i = 0; i < x.getOperands().size(); i++) {
                    if (x.getOpcode() == Opcode.PHI && !blocks.containsKey(before.get(i))) continue;
                    Value v = x.getOperands().get(i);
                    y.addOperand(values.getOrDefault(v, v));
                }
                to.addInstruction(y);
                if (x.getResult() != null) IrEdits.define(y, (Temporary) values.get(x.getResult()));
            }
            Terminator end = b.getTerminator();
            if (end instanceof ReturnTerminator r) {
                returning.add(to);
                results.add(r.getValue() == null ? null : values.getOrDefault(r.getValue(), r.getValue()));
                to.setTerminator(new BranchTerminator(tail));
            } else {
                to.setTerminator(IrEdits.copy(end, v -> values.getOrDefault(v, v), blocks::get));
            }
        }
        block.setTerminator(new BranchTerminator(blocks.get(callee.getEntryBlock())));
        // The order in which the ends were set is not the one that the PHIs follow.
        for (BasicBlock b : from) {
            if (b == callee.getEntryBlock()) continue;
            List<BasicBlock> order = new ArrayList<>();
            for (BasicBlock p : b.getPredecessors()) if (blocks.containsKey(p)) order.add(blocks.get(p));
            blocks.get(b).getPredecessors().clear();
            blocks.get(b).getPredecessors().addAll(order);
        }
        tail.getPredecessors().clear();
        tail.getPredecessors().addAll(returning);
        if (call.getResult() == null) return;
        if (results.size() > 1) {
            Instruction phi = IrEdits.make(Opcode.PHI, results.toArray(Value[]::new));
            phi.setParent(tail);
            tail.getInstructions().addFirst(phi);
            IrEdits.define(phi, call.getResult());
        } else {
            IrEdits.replaceUses(f, new HashMap<>(Map.of(call.getResult(), results.getFirst())));
        }
    }

    private static Instruction copy(Instruction x) {
        Instruction y = new Instruction(x.getOpcode());
        y.setLocalIndex(x.getLocalIndex());
        y.setInvokedynamicData(x.getInvokedynamicData());
        y.setPolymorphicSignature(x.isPolymorphicSignature());
        y.setReceiverHint(x.getReceiverHint());
        y.setReceiverHints(x.getReceiverHints());
        y.setExactCallee(x.getExactCallee());
        return y;
    }
}
