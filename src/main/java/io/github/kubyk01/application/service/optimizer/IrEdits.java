package io.github.kubyk01.application.service.optimizer;

import io.github.kubyk01.application.service.analyzer.ssa.DominatorTree;
import io.github.kubyk01.domain.ir.BasicBlock;
import io.github.kubyk01.domain.ir.BranchTerminator;
import io.github.kubyk01.domain.ir.CondBranchTerminator;
import io.github.kubyk01.domain.ir.Constant;
import io.github.kubyk01.domain.ir.Function;
import io.github.kubyk01.domain.ir.Instruction;
import io.github.kubyk01.domain.ir.LookupSwitchTerminator;
import io.github.kubyk01.domain.ir.Opcode;
import io.github.kubyk01.domain.ir.ReturnTerminator;
import io.github.kubyk01.domain.ir.TableSwitchTerminator;
import io.github.kubyk01.domain.ir.Temporary;
import io.github.kubyk01.domain.ir.Terminator;
import io.github.kubyk01.domain.ir.ThrowTerminator;
import io.github.kubyk01.domain.ir.Type;
import io.github.kubyk01.domain.ir.Value;

import java.util.ArrayDeque;
import java.util.ArrayList;
import java.util.Collections;
import java.util.HashSet;
import java.util.IdentityHashMap;
import java.util.List;
import java.util.Map;
import java.util.Set;
import java.util.function.UnaryOperator;

/** Changes of a function in SSA form. The operands of a PHI follow the order of the predecessors, so that order stays. */
final class IrEdits {

    private IrEdits() {}

    /** True if the function has neither handlers nor variables that are not in SSA form. */
    static boolean simple(Function f) {
        if (f.getEntryBlock() == null || f.isJniNative() || f.getTryCatchRanges() != null && !f.getTryCatchRanges().isEmpty()) return false;
        for (BasicBlock b : f.getBlocks()) {
            if (b.getTerminator() == null || !b.getExceptionalSuccessors().isEmpty()) return false;
            for (Instruction x : b.getInstructions()) {
                if (x.getOpcode() == Opcode.LOAD || x.getOpcode() == Opcode.STORE && x.getResult() == null) return false;
                x.setParent(b);
            }
        }
        return true;
    }

    /** In SSA form an assignment to a variable is a copy. This puts the value itself wherever the copy is used. */
    static void forwardCopies(Function f) {
        Map<Value, Value> by = new IdentityHashMap<>();
        for (BasicBlock b : f.getBlocks()) {
            b.getInstructions().removeIf(x -> {
                if (x.getOpcode() != Opcode.STORE || x.getOperands().size() != 1) return false;
                Value from = x.getOperands().getFirst();
                Type a = from.getType(), to = x.getResult().getType();
                // A boolean in an int variable is no plain copy.
                if (a != to && (a.isPrimitive() || to.isPrimitive() || a.isUnknown() || to.isUnknown())) return false;
                by.put(x.getResult(), from);
                return true;
            });
        }
        replaceUses(f, by);
    }

    static BasicBlock block(Function f, BasicBlock after) {
        // The number of blocks only grows.
        BasicBlock b = new BasicBlock("made" + f.getBlocks().size());
        f.getBlocks().add(f.getBlocks().indexOf(after) + 1, b);
        b.setFunction(f);
        return b;
    }

    /** Moves the instructions from {@code at} on and the end of the block into a new block. */
    static BasicBlock split(Function f, BasicBlock block, int at) {
        BasicBlock tail = block(f, block);
        List<Instruction> rest = block.getInstructions().subList(at, block.getInstructions().size());
        for (Instruction x : List.copyOf(rest)) tail.addInstruction(x);
        rest.clear();
        Terminator end = block.getTerminator();
        for (BasicBlock to : end.getTargets()) to.getPredecessors().replaceAll(p -> p == block ? tail : p);
        block.setTerminator(null);
        tail.setTerminator(end);
        return tail;
    }

    static Temporary add(BasicBlock to, int at, Instruction x, Type result) {
        x.setParent(to);
        to.getInstructions().add(at, x);
        return result == null ? null : define(x, new Temporary(result));
    }

    static Temporary add(BasicBlock to, Instruction x, Type result) {
        return add(to, to.getInstructions().size(), x, result);
    }

    static Temporary define(Instruction x, Temporary result) {
        x.setResult(result);
        result.setDefiningInstruction(x);
        return result;
    }

    static Instruction make(Opcode opcode, Value... operands) {
        Instruction x = new Instruction(opcode);
        for (Value v : operands) x.addOperand(v);
        return x;
    }

    /** A call of a function of the runtime. */
    static Instruction call(String name, Value... arguments) {
        Instruction x = make(Opcode.STATIC_CALL, new Constant(Type.reference(name), name));
        for (Value v : arguments) x.addOperand(v);
        return x;
    }

    static int afterPhis(BasicBlock b) {
        int i = 0;
        while (i < b.getInstructions().size() && b.getInstructions().get(i).getOpcode() == Opcode.PHI) i++;
        return i;
    }

    static boolean isNull(Value v) {
        return v instanceof Constant c && c.getType().isNull();
    }

    static List<Value> operands(Terminator end) {
        Value v = switch (end) {
            case CondBranchTerminator t -> t.getCondition();
            case ReturnTerminator t -> t.getValue();
            case ThrowTerminator t -> t.getException();
            case TableSwitchTerminator t -> t.getKey();
            case LookupSwitchTerminator t -> t.getKey();
            default -> null;
        };
        return v == null ? List.of() : List.of(v);
    }

    static void replace(Terminator end, UnaryOperator<Value> with) {
        switch (end) {
            case CondBranchTerminator t -> t.setCondition(with.apply(t.getCondition()));
            case ReturnTerminator t when t.getValue() != null -> t.setValue(with.apply(t.getValue()));
            case ThrowTerminator t -> t.setException(with.apply(t.getException()));
            case TableSwitchTerminator t -> t.setKey(with.apply(t.getKey()));
            case LookupSwitchTerminator t -> t.setKey(with.apply(t.getKey()));
            default -> { }
        }
    }

    /** A value can be replaced by one that is replaced itself. */
    static void replaceUses(Function f, Map<Value, Value> by) {
        if (by.isEmpty()) return;
        UnaryOperator<Value> with = v -> {
            for (Value next = by.get(v); next != null; next = by.get(v)) v = next;
            return v;
        };
        for (BasicBlock b : f.getBlocks()) {
            for (Instruction x : b.getInstructions()) x.getOperands().replaceAll(with);
            replace(b.getTerminator(), with);
        }
    }

    static Terminator copy(Terminator end, UnaryOperator<Value> value, UnaryOperator<BasicBlock> block) {
        return switch (end) {
            case BranchTerminator t -> new BranchTerminator(block.apply(t.getTarget()));
            case CondBranchTerminator t -> new CondBranchTerminator(value.apply(t.getCondition()), block.apply(t.getTrueTarget()), block.apply(t.getFalseTarget()));
            case ThrowTerminator t -> new ThrowTerminator(value.apply(t.getException()));
            case TableSwitchTerminator t -> new TableSwitchTerminator(value.apply(t.getKey()), t.getMin(), t.getMax(),
                targets(t.getTargetsArray(), block), block.apply(t.getDefaultTarget()));
            case LookupSwitchTerminator t -> new LookupSwitchTerminator(value.apply(t.getKey()), t.getKeys().clone(),
                targets(t.getTargetsArray(), block), block.apply(t.getDefaultTarget()));
            default -> throw new IllegalStateException("cannot copy " + end);
        };
    }

    private static BasicBlock[] targets(BasicBlock[] of, UnaryOperator<BasicBlock> block) {
        BasicBlock[] out = new BasicBlock[of.length];
        for (int i = 0; i < out.length; i++) out[i] = block.apply(of[i]);
        return out;
    }

    static List<BasicBlock> reachable(Function f) {
        Set<BasicBlock> seen = Collections.newSetFromMap(new IdentityHashMap<>());
        ArrayDeque<BasicBlock> work = new ArrayDeque<>(List.of(f.getEntryBlock()));
        while (!work.isEmpty()) {
            BasicBlock b = work.poll();
            if (seen.add(b)) work.addAll(b.getSuccessors());
        }
        List<BasicBlock> out = new ArrayList<>(f.getBlocks());
        out.removeIf(b -> !seen.contains(b));
        return out;
    }

    /** How many loops each block is in. */
    static Map<BasicBlock, Integer> depths(Function f, DominatorTree dominators) {
        Map<BasicBlock, Set<BasicBlock>> loops = new IdentityHashMap<>();
        List<BasicBlock> blocks = reachable(f);
        for (BasicBlock b : blocks) {
            for (BasicBlock head : b.getSuccessors()) {
                if (!dominators.dominates(head, b)) continue;
                Set<BasicBlock> body = loops.computeIfAbsent(head, h -> new HashSet<>(Set.of(h)));
                ArrayDeque<BasicBlock> work = new ArrayDeque<>(List.of(b));
                while (!work.isEmpty()) {
                    BasicBlock x = work.poll();
                    if (body.add(x)) work.addAll(x.getPredecessors());
                }
            }
        }
        Map<BasicBlock, Integer> out = new IdentityHashMap<>();
        for (BasicBlock b : blocks) out.put(b, (int) loops.values().stream().filter(body -> body.contains(b)).count());
        return out;
    }
}
