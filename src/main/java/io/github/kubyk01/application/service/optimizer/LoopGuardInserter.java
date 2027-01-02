package io.github.kubyk01.application.service.optimizer;

import io.github.kubyk01.domain.ir.BasicBlock;
import io.github.kubyk01.domain.ir.BranchTerminator;
import io.github.kubyk01.domain.ir.CondBranchTerminator;
import io.github.kubyk01.domain.ir.Constant;
import io.github.kubyk01.domain.ir.Function;
import io.github.kubyk01.domain.ir.Instruction;
import io.github.kubyk01.domain.ir.Module;
import io.github.kubyk01.domain.ir.Opcode;
import io.github.kubyk01.domain.ir.RangeGuard;
import io.github.kubyk01.domain.ir.Temporary;
import io.github.kubyk01.domain.ir.Type;
import io.github.kubyk01.domain.ir.UndefinedValue;
import io.github.kubyk01.domain.ir.Value;
import io.github.kubyk01.util.LlvmUtil;
import reactor.core.scheduler.Scheduler;

import java.util.ArrayList;
import java.util.LinkedHashMap;
import java.util.LinkedHashSet;
import java.util.List;
import java.util.Map;
import java.util.Set;

/**
 * Tests once before a counting loop whether all its array accesses are in range. LLVM then makes two loops
 * of it ("unswitching"), and the one without checks can be unrolled and vectorized.
 */
public final class LoopGuardInserter {

    /** LLVM does not make two loops out of a long one. */
    private static final int MAX_INSTRUCTIONS = 60;
    private static final int MAX_ARRAYS = 6;
    private static final int MAX_ACCESSES = 16;
    private static final int MAX_TERMS = 3;
    private static final long MAX_FACTOR = 1 << 16;
    /** LLVM unrolls a loop with fewer rounds completely. */
    private static final int SHORT_ROUNDS = 64;

    private final FieldLoadHoister.Loop loop;
    private final Instruction guard = new Instruction(Opcode.RANGE_GUARD);
    /** Of the variable that ends the loop, if it moves by one; 0 otherwise. */
    private long unitStep;
    private Value start;

    private LoopGuardInserter(FieldLoadHoister.Loop loop) {
        this.loop = loop;
    }

    public static void apply(Module module, Scheduler scheduler) {
        List<Function> functions = new ArrayList<>();
        for (Function f : module.getFunctions()) if (f.getEntryBlock() != null) functions.add(f);
        int guards = LlvmUtil.parallelMapOrdered(functions, scheduler, LoopGuardInserter::guards)
            .stream().mapToInt(Integer::intValue).sum();
        System.out.println("LoopGuardInserter: " + guards + " loop(s) test their array accesses once");
    }

    private static int guards(Function f) {
        int blocks = f.getBlocks().size();
        if (blocks < 3 || blocks > FieldLoadHoister.MAX_BLOCKS || !accessesArrays(f)) return 0;
        List<FieldLoadHoister.Loop> loops = FieldLoadHoister.loops(f);
        int guards = 0;
        for (FieldLoadHoister.Loop loop : loops) {
            boolean innermost = loops.stream().noneMatch(l -> l != loop && loop.blocks().contains(l.header()));
            if (innermost && new LoopGuardInserter(loop).insert()) guards++;
        }
        return guards;
    }

    private static boolean accessesArrays(Function f) {
        for (BasicBlock b : f.getBlocks()) for (Instruction x : b.getInstructions()) if (isAccess(x)) return true;
        return false;
    }

    private static boolean isAccess(Instruction x) {
        return x.getOpcode() == Opcode.ALOAD && x.getResult() != null && x.getOperands().size() >= 2
            || x.getOpcode() == Opcode.ASTORE && x.getOperands().size() >= 3;
    }

    private boolean insert() {
        int size = 0;
        for (BasicBlock b : loop.blocks()) {
            if (!b.getExceptionalSuccessors().isEmpty()) return false;
            for (Instruction x : b.getInstructions()) {
                switch (x.getOpcode()) {
                    case CALL, VIRTUAL_CALL, INTERFACE_CALL, STATIC_CALL, SPECIAL_CALL -> {
                        String callee = LlvmUtil.extractCalleeName(x);
                        if (callee == null || !callee.startsWith("java/lang/Math.")) return false;
                    }
                    case INVOKEDYNAMIC, MONITOR_ENTER, MONITOR_EXIT, FREE -> {
                        return false;
                    }
                    default -> { }
                }
                if (++size > MAX_INSTRUCTIONS) return false;
            }
        }
        moveInvariantMath();
        return guard();
    }

    /** Index math that gives the same in each round belongs before the loop, where the guard can use it. */
    private void moveInvariantMath() {
        for (boolean changed = true; changed; ) {
            changed = false;
            for (BasicBlock b : loop.blocks()) {
                for (Instruction x : List.copyOf(b.getInstructions())) {
                    boolean math = switch (x.getOpcode()) {
                        case ADD, SUB, MUL, SHL, SHR, USHR, AND, OR, XOR -> x.getResult() != null && x.getResult().getType() == Type.INT;
                        default -> false;
                    };
                    if (!math || !x.getOperands().stream().allMatch(v -> isInt(v) && isInvariant(source(v)))) continue;
                    x.getOperands().replaceAll(LoopGuardInserter::source);
                    b.getInstructions().remove(x);
                    loop.preheader().addInstruction(x);
                    changed = true;
                }
            }
        }
    }

    private boolean guard() {
        BasicBlock header = loop.header();
        if (!(header.getTerminator() instanceof CondBranchTerminator branch)
            || !(branch.getCondition() instanceof Temporary t) || t.getDefiningInstruction() == null) return false;
        boolean stays = loop.blocks().contains(branch.getTrueTarget());
        if (stays == loop.blocks().contains(branch.getFalseTarget())) return false;
        Instruction test = t.getDefiningInstruction();
        if (test.getParent() != header || test.getOperands().size() != 2) return false;
        Value left = source(test.getOperands().get(0));
        Value right = source(test.getOperands().get(1));
        Opcode relation = stays ? test.getOpcode() : negated(test.getOpcode());
        if (!isCounter(left)) {
            Value swap = left;
            left = right;
            right = swap;
            relation = mirrored(relation);
        }
        if (relation == null || relation == Opcode.EQ || !isCounter(left) || !isInt(right)) return false;
        Instruction counter = ((Temporary) left).getDefiningInstruction();

        Variable variable = variable(counter);
        if (variable == null) return false;
        Value init = variable.init;
        Index step = index(variable.next, counter.getResult(), 0);
        if (step == null || step.factor != 1) return false;
        Value stepValue = null;
        if (!step.terms.isEmpty()) {
            Map.Entry<Value, Long> only = step.terms.entrySet().iterator().next();
            if (step.terms.size() != 1 || step.constant != 0 || only.getValue() != 1) return false;
            stepValue = only.getKey();
        } else if (step.constant == 0) {
            return false;
        }
        boolean up;
        boolean untilEqual = relation == Opcode.NE;
        if (untilEqual) {
            if (stepValue != null || Math.abs(step.constant) != 1) return false;
            up = step.constant > 0;
        } else {
            up = relation == Opcode.LT || relation == Opcode.LE;
            if (stepValue == null && up != step.constant > 0) return false;
        }
        boolean inclusive = relation == Opcode.LE || relation == Opcode.GE;
        if (stepValue == null && Math.abs(step.constant) == 1) {
            unitStep = step.constant;
            start = init;
        }

        Value limit = right;
        Instruction length = null;
        if (!isInvariant(right)) {
            length = ((Temporary) right).getDefiningInstruction();
            if (length == null || length.getOpcode() != Opcode.ARRAYLENGTH || !isInvariant(source(length.getOperands().getFirst()))) return false;
            limit = source(length.getOperands().getFirst());
        }

        List<Instruction> accesses = new ArrayList<>();
        List<Index> indexes = new ArrayList<>();
        Set<Value> arrays = new LinkedHashSet<>();
        boolean needed = false;
        for (BasicBlock b : loop.blocks()) {
            if (b == header) continue;
            for (Instruction x : b.getInstructions()) {
                if (!isAccess(x)) continue;
                Value array = source(x.getOperands().getFirst());
                if (!isArray(array) || !isInvariant(array)) continue;
                Index index = index(x.getOperands().get(1), counter.getResult(), 0);
                if (index == null || accesses.size() == MAX_ACCESSES) continue;
                if (!arrays.contains(array) && arrays.size() == MAX_ARRAYS) continue;
                arrays.add(array);
                accesses.add(x);
                indexes.add(index);
                // LLVM sees by itself that i < a.length makes a[i] safe.
                needed |= length == null || array != limit || !up || index.factor != 1 || index.constant != 0 || !index.terms.isEmpty()
                    || !(init instanceof Constant);
            }
        }
        if (!needed) return false;
        if (length != null) arrays.add(limit);

        Map<Value, Integer> positions = new LinkedHashMap<>();
        List<RangeGuard.Access> checks = new ArrayList<>();
        for (int i = 0; i < accesses.size(); i++) {
            Index index = indexes.get(i);
            List<RangeGuard.Term> terms = new ArrayList<>();
            index.terms.forEach((value, factor) -> terms.add(new RangeGuard.Term(operand(positions, value), factor)));
            RangeGuard.Access check = new RangeGuard.Access(operand(positions, source(accesses.get(i).getOperands().getFirst())),
                index.factor, index.constant, terms);
            if (!checks.contains(check)) checks.add(check);
        }
        Temporary holds = new Temporary(Type.BOOLEAN);
        holds.setDefiningInstruction(guard);
        guard.setResult(holds);
        boolean separate = stepValue == null && isSeparate(accesses, indexes);
        RangeGuard range = new RangeGuard(holds, operand(positions, init), operand(positions, limit), length != null,
            stepValue == null ? -1 : operand(positions, stepValue), step.constant, up, inclusive, untilEqual,
            arrays.stream().map(a -> operand(positions, a)).toList(), checks, separate);
        guard.setRangeGuard(range);
        loop.preheader().addInstruction(guard);
        for (Instruction x : accesses) x.setRangeGuard(range);
        if (separate) markSeparate(init, limit, step.constant);
        for (BasicBlock b : loop.blocks()) {
            for (Instruction x : b.getInstructions()) {
                if (x.getOpcode() == Opcode.ARRAYLENGTH && arrays.contains(source(x.getOperands().getFirst()))) x.setRangeGuard(range);
            }
        }
        return true;
    }

    /**
     * Two Java arrays are the same or have nothing in common. So rounds only meet when one writes an element
     * and another uses a different index for the same kind of array.
     */
    private boolean isSeparate(List<Instruction> accesses, List<Index> indexes) {
        long all = loop.blocks().stream().flatMap(b -> b.getInstructions().stream()).filter(LoopGuardInserter::isAccess).count();
        if (all != accesses.size()) return false;
        boolean writes = false;
        for (int i = 0; i < accesses.size(); i++) {
            Type element = element(accesses.get(i));
            if (element == null || !element.isPrimitive()) return false;
            if (accesses.get(i).getOpcode() != Opcode.ASTORE) continue;
            writes = true;
            if (indexes.get(i).factor == 0) return false;
            for (int k = 0; k < accesses.size(); k++) {
                Type other = element(accesses.get(k));
                if (other != null && size(other) == size(element) && !indexes.get(k).equals(indexes.get(i))) return false;
            }
        }
        return writes;
    }

    private static Type element(Instruction access) {
        Type array = access.getOperands().getFirst().getType();
        return array != null && array.isArray() && !array.getElementType().isUnknown() ? array.getElementType() : null;
    }

    private static int size(Type t) {
        if (t == Type.LONG || t == Type.DOUBLE) return 8;
        if (t == Type.INT || t == Type.FLOAT) return 4;
        return t == Type.SHORT || t == Type.CHAR ? 2 : 1;
    }

    private void markSeparate(Value init, Value limit, long step) {
        List<BasicBlock> latches = loop.header().getPredecessors().stream().filter(loop.blocks()::contains).toList();
        if (latches.size() != 1 || !(latches.getFirst().getTerminator() instanceof BranchTerminator back)) return;
        long rounds = init instanceof Constant a && limit instanceof Constant b && a.getValue() instanceof Integer from && b.getValue() instanceof Integer to
            ? Math.abs(((long) to - from) / step) : Long.MAX_VALUE;
        back.setLoop(rounds >= 4 && rounds <= SHORT_ROUNDS && canBeVectorized() ? BranchTerminator.Loop.SEPARATE_SHORT : BranchTerminator.Loop.SEPARATE);
    }

    /** One straight body whose rounds only meet in the counter. Otherwise it is better unrolled. */
    private boolean canBeVectorized() {
        if (loop.blocks().size() != 2) return false;
        for (BasicBlock b : loop.blocks()) {
            int variables = 0;
            for (Instruction x : b.getInstructions()) {
                switch (x.getOpcode()) {
                    case PHI -> variables++;
                    case CALL, VIRTUAL_CALL, INTERFACE_CALL, STATIC_CALL, SPECIAL_CALL, REM -> {
                        return false;
                    }
                    case DIV -> {
                        if (x.getResult() == null || x.getResult().getType() != Type.DOUBLE && x.getResult().getType() != Type.FLOAT) return false;
                    }
                    default -> { }
                }
            }
            if (variables > 1) return false;
        }
        return true;
    }

    private int operand(Map<Value, Integer> positions, Value value) {
        return positions.computeIfAbsent(value, v -> {
            guard.addOperand(v);
            return guard.getOperands().size() - 1;
        });
    }

    private static Opcode negated(Opcode op) {
        return switch (op) {
            case LT -> Opcode.GE;
            case LE -> Opcode.GT;
            case GT -> Opcode.LE;
            case GE -> Opcode.LT;
            case EQ -> Opcode.NE;
            case NE -> Opcode.EQ;
            default -> null;
        };
    }

    private static Opcode mirrored(Opcode op) {
        return switch (op) {
            case LT -> Opcode.GT;
            case LE -> Opcode.GE;
            case GT -> Opcode.LT;
            case GE -> Opcode.LE;
            case EQ, NE -> op;
            case null, default -> null;
        };
    }

    /** Each write to a local variable makes a copy. */
    private static Value source(Value v) {
        while (v instanceof Temporary t && t.getDefiningInstruction() != null && t.getDefiningInstruction().getOpcode() == Opcode.STORE) {
            Value stored = t.getDefiningInstruction().getOperands().getFirst();
            if (stored.getType() != t.getType() && !(isArray(stored) && isArray(t))) break;
            v = stored;
        }
        return v;
    }

    private boolean isCounter(Value v) {
        return v instanceof Temporary t && t.getType() == Type.INT && t.getDefiningInstruction() != null
            && t.getDefiningInstruction().getOpcode() == Opcode.PHI && t.getDefiningInstruction().getParent() == loop.header();
    }

    private boolean isInvariant(Value v) {
        if (!(v instanceof Temporary t)) return !(v instanceof UndefinedValue);
        return t.getDefiningInstruction() != null && !loop.blocks().contains(t.getDefiningInstruction().getParent());
    }

    private static boolean isArray(Value v) {
        return v.getType() != null && (v.getType().isArray() || v.getType().isReference());
    }

    private static boolean isInt(Value v) {
        return v instanceof Constant c ? c.getValue() instanceof Integer : v.getType() == Type.INT;
    }

    private record Variable(Value init, Value next) {}

    /** What the variable is before the loop, and after a round; null if that depends on the path. */
    private Variable variable(Instruction phi) {
        Value init = null;
        Value next = null;
        List<BasicBlock> predecessors = loop.header().getPredecessors();
        if (predecessors.size() != phi.getOperands().size()) return null;
        for (int i = 0; i < predecessors.size(); i++) {
            Value v = source(phi.getOperands().get(i));
            if (predecessors.get(i) == loop.preheader()) {
                init = v;
            } else if (next == null || next == v) {
                next = v;
            } else {
                return null;
            }
        }
        return init == null || next == null || !isInt(init) || !isInvariant(init) ? null : new Variable(init, next);
    }

    /** A second variable that moves by a constant in each round: {@code init + steps * (counter - start)}. */
    private Index companion(Instruction phi, Value counter, int depth) {
        Variable variable = variable(phi);
        if (variable == null) return null;
        long unit = unitStep;
        unitStep = 0;
        Index step = index(variable.next, phi.getResult(), depth + 1);
        unitStep = unit;
        if (step == null || step.factor != 1 || !step.terms.isEmpty()) return null;
        long steps = step.constant * unit;
        return sum(sum(new Index(steps, 0, Map.of()), index(variable.init, counter, depth + 1), 1), index(start, counter, depth + 1), -steps);
    }

    private record Index(long factor, long constant, Map<Value, Long> terms) {}

    /** {@code v} as a sum of the counter, constants and values from before the loop, each with a factor. */
    private Index index(Value copy, Value counter, int depth) {
        Value v = source(copy);
        if (v == counter) return new Index(1, 0, Map.of());
        if (!isInt(v) || depth > 6) return null;
        if (v instanceof Constant c) return new Index(0, (Integer) c.getValue(), Map.of());
        if (isInvariant(v)) return new Index(0, 0, Map.of(v, 1L));
        Instruction x = ((Temporary) v).getDefiningInstruction();
        if (x == null) return null;
        if (x.getOpcode() == Opcode.PHI) return unitStep != 0 && isCounter(v) ? companion(x, counter, depth) : null;
        if (x.getOperands().size() != 2) return null;
        Value a = x.getOperands().get(0);
        Value b = x.getOperands().get(1);
        return switch (x.getOpcode()) {
            case ADD -> sum(index(a, counter, depth + 1), index(b, counter, depth + 1), 1);
            case SUB -> sum(index(a, counter, depth + 1), index(b, counter, depth + 1), -1);
            case MUL -> b instanceof Constant c && c.getValue() instanceof Integer n
                ? sum(new Index(0, 0, Map.of()), index(a, counter, depth + 1), n)
                : a instanceof Constant c && c.getValue() instanceof Integer n
                ? sum(new Index(0, 0, Map.of()), index(b, counter, depth + 1), n) : null;
            case SHL -> b instanceof Constant c && c.getValue() instanceof Integer n && n >= 0 && n < 16
                ? sum(new Index(0, 0, Map.of()), index(a, counter, depth + 1), 1L << n) : null;
            default -> null;
        };
    }

    private static Index sum(Index a, Index b, long factor) {
        if (a == null || b == null || Math.abs(factor) > MAX_FACTOR || Math.abs(a.factor) > MAX_FACTOR) return null;
        Map<Value, Long> terms = new LinkedHashMap<>(a.terms);
        b.terms.forEach((value, f) -> terms.merge(value, f * factor, Long::sum));
        terms.values().removeIf(f -> f == 0);
        Index sum = new Index(a.factor + b.factor * factor, a.constant + b.constant * factor, terms);
        boolean small = Math.abs(sum.factor) <= MAX_FACTOR && Math.abs(sum.constant) <= Integer.MAX_VALUE
            && terms.size() <= MAX_TERMS && terms.values().stream().allMatch(f -> Math.abs(f) <= MAX_FACTOR);
        return small ? sum : null;
    }
}
