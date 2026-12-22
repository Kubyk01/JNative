package io.github.kubyk01.application.service.codegen.llvm;

import io.github.kubyk01.application.service.optimizer.ScalarReplacer;
import io.github.kubyk01.domain.ir.BasicBlock;
import io.github.kubyk01.domain.ir.Function;
import io.github.kubyk01.domain.ir.IndirectBranchTerminator;
import io.github.kubyk01.domain.ir.Instruction;
import io.github.kubyk01.domain.ir.Opcode;
import io.github.kubyk01.domain.ir.ReturnTerminator;
import io.github.kubyk01.domain.ir.Temporary;
import io.github.kubyk01.domain.ir.ThrowTerminator;
import io.github.kubyk01.domain.ir.Value;

import java.util.*;

import static io.github.kubyk01.util.LlvmUtil.extractCalleeName;

/**
 * Moves the root frame off the normal path of a method.
 *
 * <p>Objects are only reclaimed after every thread has acknowledged a safepoint, and
 * only the roots published at that acknowledgement count. A reference that is dead
 * before the next safepoint therefore needs no root. Blocks that can only end in a
 * throw keep their frame and enter it themselves.</p>
 */
final class FrameShrinker {
    private FrameShrinker() {}

    /** Maps each block that still needs a frame to the block entering it, or null if the whole method needs one. */
    static Map<BasicBlock, BasicBlock> coldFrames(Function f) {
        if (f.getEntryBlock() == null || (f.getTryCatchRanges() != null && !f.getTryCatchRanges().isEmpty())) return null;
        List<BasicBlock> blocks = f.getBlocks();
        Map<BasicBlock, List<BasicBlock>> preds = new IdentityHashMap<>();
        Set<BasicBlock> returning = identitySet();
        for (BasicBlock b : blocks) {
            if (b.getTerminator() instanceof IndirectBranchTerminator) return null;
            if (b.getTerminator() == null || b.getTerminator() instanceof ReturnTerminator) returning.add(b);
            for (BasicBlock t : targets(b)) preds.computeIfAbsent(t, k -> new ArrayList<>()).add(b);
        }
        Set<BasicBlock> hot = closure(returning, preds, null);
        if (!hot.contains(f.getEntryBlock())) return null;
        Map<BasicBlock, BasicBlock> cold = coldRegions(blocks, hot, preds);
        return cold != null && hotNeedsNoRoot(blocks, hot, preds) && coldUsesNoHotReference(blocks, hot) ? cold : null;
    }

    static void dropDeadHolds(Function f) {
        if (f.getRcHolds() == 0 || (f.getTryCatchRanges() != null && !f.getTryCatchRanges().isEmpty())) return;
        List<BasicBlock> blocks = f.getBlocks();
        Map<Temporary, Integer> ids = new IdentityHashMap<>();
        Map<Integer, Integer> slots = new HashMap<>();
        List<List<Instruction>> sources = new ArrayList<>();
        for (BasicBlock b : blocks) {
            if (b.getTerminator() instanceof IndirectBranchTerminator) return;
            for (Instruction i : b.getInstructions()) {
                if (reference(i.getResult())) {
                    if (ids.putIfAbsent(i.getResult(), sources.size()) == null) sources.add(new ArrayList<>());
                    sources.get(ids.get(i.getResult())).add(i);
                }
                if (i.getLocalIndex() < 0) continue;
                if (slots.putIfAbsent(i.getLocalIndex(), sources.size()) == null) sources.add(new ArrayList<>());
                sources.get(slots.get(i.getLocalIndex())).add(i);
            }
        }
        Map<BasicBlock, BitSet> liveIn = new IdentityHashMap<>();
        BitSet needed = new BitSet();
        for (boolean changed = true; changed; ) {
            changed = false;
            for (int k = blocks.size() - 1; k >= 0; k--) {
                BitSet live = new BitSet();
                for (BasicBlock t : targets(blocks.get(k))) live.or(liveIn.getOrDefault(t, new BitSet()));
                flowBack(blocks.get(k), live, needed, ids, slots);
                changed |= !live.equals(liveIn.put(blocks.get(k), live));
            }
        }
        Set<Instruction> keep = Collections.newSetFromMap(new IdentityHashMap<>());
        BitSet done = new BitSet();
        for (int id = needed.nextSetBit(0); id >= 0; id = needed.nextSetBit(0)) {
            needed.clear(id);
            if (done.get(id)) continue;
            done.set(id);
            for (Instruction i : sources.get(id)) {
                if (i.getRcHold() >= 0) {
                    keep.add(i);
                    continue;
                }
                addAll(needed, i.getOperands(), ids);
                if (i.getLocalIndex() >= 0) needed.set(slots.get(i.getLocalIndex()));
            }
        }
        for (BasicBlock b : blocks) {
            for (Instruction i : b.getInstructions()) if (!keep.contains(i) && droppable(i)) i.setRcHold(-1);
        }
        ScalarReplacer.compactHolds(f);
        if (f.getRcHolds() == 0) f.setRcHolds(1);
    }

    private static void flowBack(BasicBlock b, BitSet live, BitSet needed, Map<Temporary, Integer> ids, Map<Integer, Integer> slots) {
        if (b.getTerminator() instanceof ReturnTerminator r && r.getValue() != null) addAll(live, List.of(r.getValue()), ids);
        if (b.getTerminator() instanceof ThrowTerminator t && t.getException() != null) addAll(needed, List.of(t.getException()), ids);
        List<Instruction> body = b.getInstructions();
        for (int k = body.size() - 1; k >= 0; k--) {
            Instruction i = body.get(k);
            Integer result = i.getResult() == null ? null : ids.get(i.getResult());
            if (result != null && i.getOpcode() != Opcode.PHI) live.clear(result);
            if (i.getOpcode() == Opcode.STORE && i.getLocalIndex() >= 0) live.clear(slots.get(i.getLocalIndex()));
            if (!frameFree(i.getOpcode()) || i.isRcStore() || i.isRcWeak() || i.isRcManagedArray()
                    || i.isStackAllocated() || i.isLocalIterator()) {
                needed.or(live);
                addAll(needed, i.getOperands(), ids);
            }
            switch (i.getOpcode()) {
                case PUT_FIELD, PUT_STATIC, ASTORE -> addAll(needed, i.getOperands(), ids);
                case LOAD -> {
                    if (result != null && i.getLocalIndex() >= 0) live.set(slots.get(i.getLocalIndex()));
                }
                default -> { }
            }
            addAll(live, i.getOperands(), ids);
        }
    }

    private static void addAll(BitSet set, List<Value> values, Map<Temporary, Integer> ids) {
        for (Value v : values) {
            Integer id = v instanceof Temporary t ? ids.get(t) : null;
            if (id != null) set.set(id);
        }
    }

    private static boolean droppable(Instruction i) {
        if (i.getRcHold() < 0 || i.isRcWeak() || i.isRcManagedArray() || i.isStackAllocated()
                || i.isLocalIterator() || i.isPolymorphicSignature()) return false;
        return switch (i.getOpcode()) {
            case GET_FIELD, ALOAD, GET_STATIC, LOAD, STORE, CAST, CHECKCAST, PHI -> true;
            case VIRTUAL_CALL, INTERFACE_CALL, STATIC_CALL, SPECIAL_CALL -> {
                String callee = extractCalleeName(i);
                yield callee != null && !callee.startsWith("__jnative_");
            }
            default -> false;
        };
    }

    private static Map<BasicBlock, BasicBlock> coldRegions(List<BasicBlock> blocks, Set<BasicBlock> hot,
                                                          Map<BasicBlock, List<BasicBlock>> preds) {
        Map<BasicBlock, BasicBlock> region = new IdentityHashMap<>();
        int cold = 0;
        for (BasicBlock b : blocks) {
            if (hot.contains(b)) continue;
            cold++;
            List<BasicBlock> from = preds.getOrDefault(b, List.of());
            if (!from.isEmpty() && from.stream().noneMatch(hot::contains)) continue;
            // The frame must be entered exactly once, before any other block of the region.
            if (!hot.containsAll(from) || b.getInstructions().stream().anyMatch(i -> i.getOpcode() == Opcode.PHI)) return null;
            Deque<BasicBlock> work = new ArrayDeque<>(List.of(b));
            while (!work.isEmpty()) {
                BasicBlock x = work.pop();
                BasicBlock owner = region.putIfAbsent(x, b);
                if (owner == null) work.addAll(targets(x));
                else if (owner != b) return null;
            }
        }
        return region.size() == cold ? region : null;
    }

    private static boolean hotNeedsNoRoot(List<BasicBlock> blocks, Set<BasicBlock> hot, Map<BasicBlock, List<BasicBlock>> preds) {
        Set<BasicBlock> calling = identitySet();
        for (BasicBlock b : blocks) {
            if (!hot.contains(b)) continue;
            for (Instruction i : b.getInstructions()) {
                if (i.isRcStore() || i.isRcWeak() || i.isRcManagedArray() || i.isStackAllocated()
                        || i.isLocalIterator() || i.isPolymorphicSignature()) return false;
                if (isCall(i)) {
                    String callee = extractCalleeName(i);
                    if (callee != null && callee.startsWith("__jnative_")) return false;
                    calling.add(b);
                } else if (!frameFree(i.getOpcode())) return false;
            }
        }
        Set<BasicBlock> reachesCall = closure(calling, preds, hot);
        for (BasicBlock b : blocks) {
            if (!hot.contains(b)) continue;
            boolean safepointFollows = targets(b).stream().anyMatch(reachesCall::contains);
            List<Instruction> body = b.getInstructions();
            for (int k = body.size() - 1; k >= 0; k--) {
                if (safepointFollows && body.get(k).getRcHold() >= 0) return false;
                if (isCall(body.get(k))) safepointFollows = true;
            }
        }
        return true;
    }

    private static boolean coldUsesNoHotReference(List<BasicBlock> blocks, Set<BasicBlock> hot) {
        Set<Integer> stored = new HashSet<>();
        for (BasicBlock b : blocks) {
            for (Instruction i : b.getInstructions()) if (i.getOpcode() != Opcode.LOAD) stored.add(i.getLocalIndex());
        }
        Set<Value> references = Collections.newSetFromMap(new IdentityHashMap<>());
        Set<Integer> locals = new HashSet<>();
        for (BasicBlock b : blocks) {
            if (!hot.contains(b)) continue;
            for (Instruction i : b.getInstructions()) {
                if (i.getOpcode() == Opcode.STORE) locals.add(i.getLocalIndex());
                // The caller roots its arguments for the whole call.
                boolean argument = i.getOpcode() == Opcode.LOAD && !stored.contains(i.getLocalIndex());
                if (reference(i.getResult()) && !argument) references.add(i.getResult());
            }
        }
        for (BasicBlock b : blocks) {
            if (hot.contains(b)) continue;
            for (Instruction i : b.getInstructions()) {
                if (i.getOpcode() == Opcode.LOAD && reference(i.getResult()) && locals.contains(i.getLocalIndex())) return false;
                for (Value v : i.getOperands()) if (references.contains(v)) return false;
            }
            if (b.getTerminator() instanceof ThrowTerminator t && references.contains(t.getException())) return false;
        }
        return true;
    }

    private static boolean reference(Temporary value) {
        return value != null && (value.getType() == null || !value.getType().isPrimitive());
    }

    private static boolean isCall(Instruction i) {
        return switch (i.getOpcode()) {
            case CALL, VIRTUAL_CALL, INTERFACE_CALL, STATIC_CALL, SPECIAL_CALL -> true;
            default -> false;
        };
    }

    // None of these allocates, frees, blocks or reaches a safepoint.
    private static boolean frameFree(Opcode op) {
        return switch (op) {
            case ADD, SUB, MUL, DIV, REM, EQ, NE, LT, LE, GT, GE, AND, OR, XOR, SHL, SHR, USHR,
                 CAST, LOAD, STORE, GET_FIELD, PUT_FIELD, GET_STATIC, PUT_STATIC, INSTANCEOF, CHECKCAST,
                 ARRAYLENGTH, ALOAD, ASTORE, NOP, PHI, SELECT -> true;
            default -> false;
        };
    }

    private static Set<BasicBlock> closure(Set<BasicBlock> from, Map<BasicBlock, List<BasicBlock>> preds, Set<BasicBlock> within) {
        Set<BasicBlock> seen = identitySet();
        Deque<BasicBlock> work = new ArrayDeque<>(from);
        while (!work.isEmpty()) {
            BasicBlock b = work.pop();
            if ((within == null || within.contains(b)) && seen.add(b)) work.addAll(preds.getOrDefault(b, List.of()));
        }
        return seen;
    }

    private static List<BasicBlock> targets(BasicBlock b) {
        return b.getTerminator() == null ? List.of() : b.getTerminator().getTargets();
    }

    private static Set<BasicBlock> identitySet() {
        return Collections.newSetFromMap(new IdentityHashMap<>());
    }
}
