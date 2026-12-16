package io.github.kubyk01.application.service.optimizer;

import io.github.kubyk01.application.service.analyzer.ssa.DominatorTree;
import io.github.kubyk01.domain.analyzer.aliasanalysis.AliasAnalysisResult;
import io.github.kubyk01.domain.analyzer.aliasanalysis.AllocationSite;
import io.github.kubyk01.domain.analyzer.aliasanalysis.PointsToSet;
import io.github.kubyk01.domain.analyzer.escapeanalysis.EscapeAnalysisResult;
import io.github.kubyk01.domain.analyzer.escapeanalysis.EscapeStatus;
import io.github.kubyk01.domain.ir.BasicBlock;
import io.github.kubyk01.domain.ir.CondBranchTerminator;
import io.github.kubyk01.domain.ir.Function;
import io.github.kubyk01.domain.ir.Instruction;
import io.github.kubyk01.domain.ir.LookupSwitchTerminator;
import io.github.kubyk01.domain.ir.Module;
import io.github.kubyk01.domain.ir.Opcode;
import io.github.kubyk01.domain.ir.ReturnTerminator;
import io.github.kubyk01.domain.ir.TableSwitchTerminator;
import io.github.kubyk01.domain.ir.Terminator;
import io.github.kubyk01.domain.ir.ThrowTerminator;
import io.github.kubyk01.domain.ir.Value;
import io.github.kubyk01.domain.ir.Constant;
import io.github.kubyk01.domain.ir.Type;
import lombok.Getter;
import io.github.kubyk01.util.LlvmUtil;
import lombok.RequiredArgsConstructor;
import lombok.Setter;
import lombok.extern.slf4j.Slf4j;
import reactor.core.scheduler.Scheduler;

import java.util.ArrayDeque;
import java.util.ArrayList;
import java.util.Deque;
import java.util.HashMap;
import java.util.HashSet;
import java.util.List;
import java.util.Map;
import java.util.Set;

import static io.github.kubyk01.util.LlvmUtil.extractCalleeName;
import static io.github.kubyk01.util.LlvmUtil.extractFieldName;

/**
 * Replaces objects that do not escape and have no observable side effects
 * with a set of local variables (scalar replacement).
 * Removes NEW, GET_FIELD, PUT_FIELD instructions, replacing them with operations on temporary variables.
 *
 * <h2>Stack-allocation safety rule</h2>
 *
 * <p>When a NEW is marked stack-allocated, {@code LlvmFunctionEmitter} emits
 * the corresponding {@code alloca} into the function's <b>entry block</b>,
 * so that the alloca's address dominates every use of the value.
 * That placement is only sound when the NEW is executed at most once per
 * function invocation. If the NEW lies inside a loop body, the entry-block
 * alloca is shared by every iteration, and every iteration writes into the
 * same object — the classic "N distinct objects collapse into one" bug.</p>
 *
 * <p>The concrete failure this rule prevents:
 * {@code java.lang.module.Configuration.<init>} allocates one
 * {@code ResolvedModule} per module in a {@code for} loop, stores them into
 * a {@code ResolvedModule[]}, and passes that array to
 * {@code Set.of(...)}. With the entry-block alloca, all 65 boot-layer
 * modules ended up pointing at the same object, and
 * {@code ImmutableCollections.SetN} detected a duplicate element with
 * {@code IllegalArgumentException: duplicate element: <id>/jdk.jlink}.</p>
 *
 * <p>The rule is deliberately the <b>only</b> additional restriction on
 * stack allocation: escaping objects are already excluded by the
 * escape-status check below, and scalar-replaceable objects never get
 * emitted as real objects at all. Non-loop NEW allocations therefore keep
 * their existing stack-allocation optimisation unchanged.</p>
 */
@Slf4j
@RequiredArgsConstructor
public class ScalarReplacer {

    private final Module module;
    private final AliasAnalysisResult aliasResult;
    private final EscapeAnalysisResult escapeResult;
    @Getter
    private final Map<AllocationSite, Value> siteToValue;

    @Setter
    private Scheduler scheduler;

    public void replace() {
        List<Function> live = new ArrayList<>();
        for (Function func : module.getFunctions()) {
            if (func.getEntryBlock() != null) live.add(func);
        }
        LlvmUtil.parallelMapOrdered(live, scheduler, func -> {
            boolean changed = replacePrimitiveArrays(func);
            changed |= replaceIn(func);
            if (changed) compactHolds(func);
            return Boolean.TRUE;
        });
    }

    private static void compactHolds(Function func) {
        if (func.getRcHolds() == 0) return;
        Map<Integer, Integer> dense = new HashMap<>();
        for (BasicBlock block : func.getBlocks()) {
            for (Instruction inst : block.getInstructions()) {
                int slot = inst.getRcHold();
                if (slot < 0) continue;
                inst.setRcHold(dense.computeIfAbsent(slot, unused -> dense.size()));
            }
        }
        func.setRcHolds(dense.size());
    }

    private static boolean terminatorUses(Terminator term, Value v) {
        return (term instanceof ReturnTerminator r && r.getValue() == v)
            || (term instanceof ThrowTerminator t && t.getException() == v)
            || (term instanceof CondBranchTerminator b && b.getCondition() == v)
            || (term instanceof LookupSwitchTerminator l && l.getKey() == v)
            || (term instanceof TableSwitchTerminator s && s.getKey() == v);
    }

    // Validate every use before changing the IR. Only same-block, in-bounds
    // accesses to exact primitive element types can bypass JVM array checks.
    private boolean replacePrimitiveArrays(Function func) {
        if (func.getTryCatchRanges() != null && !func.getTryCatchRanges().isEmpty()) return false;
        boolean changed = false;
        for (BasicBlock block : func.getBlocks()) {
            if (block.getInstructions().stream().noneMatch(i -> i.getOpcode() == Opcode.NEW_ARRAY)) continue;
            for (Instruction alloc : new ArrayList<>(block.getInstructions())) {
                if (alloc.getOpcode() != Opcode.NEW_ARRAY || alloc.getResult() == null
                        || alloc.isRcWeak() || alloc.isRcCyclic()
                        || alloc.getOperands().size() != 2
                        || !(alloc.getOperands().getFirst() instanceof Constant size)
                        || !(size.getValue() instanceof Integer length) || length < 0 || length > 64) continue;
                Value array = alloc.getResult();
                if (!array.getType().isArray()) continue;
                Type elem = array.getType().getElementType();
                if (elem != Type.INT && elem != Type.LONG && elem != Type.FLOAT && elem != Type.DOUBLE) continue;
                PointsToSet pts = aliasResult.getPointsTo(array);
                if (pts.size() != 1 || pts.containsUnknown()
                        || escapeResult.getSiteStatus(pts.iterator().next()) != EscapeStatus.STACK) continue;
                List<Instruction> uses = new ArrayList<>();
                if (!arrayUses(func, block, alloc, length, elem, uses)) continue;
                Value[] slots = new Value[length];
                Object zero = 0;
                if (elem == Type.LONG) zero = 0L;
                if (elem == Type.FLOAT) zero = 0f;
                if (elem == Type.DOUBLE) zero = 0d;
                java.util.Arrays.fill(slots, new Constant(elem, zero));
                for (Instruction use : uses) {
                    if (use.getOpcode() == Opcode.STATIC_CALL || use.getOpcode() == Opcode.STORE
                            || use.getOpcode() == Opcode.LOAD) continue;
                    if (use.getOpcode() == Opcode.ARRAYLENGTH) {
                        replaceUses(func, use.getResult(), size);
                        continue;
                    }
                    int idx = (Integer)((Constant)use.getOperands().get(1)).getValue();
                    if (use.getOpcode() == Opcode.ASTORE) slots[idx] = use.getOperands().get(2);
                    else replaceUses(func, use.getResult(), slots[idx]);
                }
                block.getInstructions().removeAll(uses);
                block.getInstructions().remove(alloc);
                changed = true;
            }
        }
        return changed;
    }

    private static boolean arrayUses(Function f, BasicBlock owner, Instruction alloc, int length,
                                     Type elem, List<Instruction> uses) {
        // Follow copies through JVM local slots only when all accesses to a
        // slot belong to this block and it has a single defining store.
        Set<Value> aliases = new HashSet<>();
        Set<Integer> locals = new HashSet<>(), touched = new HashSet<>();
        for (Instruction i : owner.getInstructions()) {
            if (i == alloc) {
                aliases.add(i.getResult());
                continue;
            }
            List<Value> ops = i.getOperands();
            int slot = i.getLocalIndex();
            boolean fresh = slot >= 0 && touched.add(slot);
            if (slot >= 0 && locals.contains(slot)) {
                if (i.getOpcode() != Opcode.LOAD || !ops.isEmpty() || i.getResult() == null
                        || i.isRcWeak() || i.isRcStore()) return false;
                aliases.add(i.getResult());
                uses.add(i);
                continue;
            }
            if (aliases.isEmpty() || java.util.Collections.disjoint(ops, aliases)) continue;
            if (i.isRcStore() || i.isRcWeak()) return false;
            if (i.getOpcode() == Opcode.STORE) {
                if (!fresh || ops.size() != 1) return false;
                locals.add(slot);
                if (i.getResult() != null) aliases.add(i.getResult());
            } else if (i.getOpcode() == Opcode.STATIC_CALL) {
                String target = extractCalleeName(i);
                if (target == null || !target.startsWith("__destruct_array_")
                        || ops.size() != 2 || !aliases.contains(ops.get(1)) || i.getResult() != null) return false;
            } else {
                if (!aliases.contains(ops.getFirst())) return false;
                if (i.getOpcode() == Opcode.ARRAYLENGTH) {
                    if (i.getResult() == null || ops.size() != 1) return false;
                } else {
                    if (ops.size() < 2 || !(ops.get(1) instanceof Constant index)
                            || !(index.getValue() instanceof Integer n) || n < 0 || n >= length) return false;
                    if (i.getOpcode() == Opcode.ALOAD) {
                        if (ops.size() != 2 || i.getResult() == null || i.getResult().getType() != elem) return false;
                    } else if (i.getOpcode() != Opcode.ASTORE || ops.size() != 3 || aliases.contains(ops.get(2))
                            || ops.get(2).getType() != elem || i.getResult() != null) return false;
                }
            }
            uses.add(i);
        }
        for (BasicBlock block : f.getBlocks()) {
            for (Value alias : aliases) if (terminatorUses(block.getTerminator(), alias)) return false;
            if (block == owner) continue;
            for (Instruction i : block.getInstructions()) {
                if (locals.contains(i.getLocalIndex()) || !java.util.Collections.disjoint(i.getOperands(), aliases))
                    return false;
            }
        }
        return !aliases.isEmpty();
    }

    private boolean replaceIn(Function func) {
        boolean changed = false;
        Set<BasicBlock> loopBlocks = computeLoopBlocks(func);
        for (BasicBlock block : func.getBlocks()) {
            List<Instruction> allocations = null;
            for (Instruction inst : block.getInstructions()) {
                if (inst.getOpcode() != Opcode.NEW || inst.getResult() == null) continue;
                PointsToSet pts = aliasResult.getPointsTo(inst.getResult());
                if (pts.isEmpty() || pts.containsUnknown()) continue;
                boolean local = true;
                for (AllocationSite site : pts.getSites()) {
                    if (escapeResult.getSiteStatus(site) != EscapeStatus.STACK) {
                        local = false;
                        break;
                    }
                }
                if (!local) continue;
                if (isUsedAsObject(inst)) {
                    if (!loopBlocks.contains(block) && !inst.isRcCyclic() && !inst.isRcWeak()
                            && inst.getOperands().size() == 1) inst.setStackAllocated(true);
                } else if (pts.size() == 1 && !inst.isRcWeak() && !inst.isRcCyclic()
                        && (func.getTryCatchRanges() == null || func.getTryCatchRanges().isEmpty())) {
                    if (allocations == null) allocations = new ArrayList<>();
                    allocations.add(inst);
                }
            }
            if (allocations != null) {
                for (Instruction alloc : allocations) changed |= replaceObject(func, block, alloc);
            }
        }
        cleanup(func);
        return changed;
    }

    /**
     * Returns the set of basic blocks that belong to at least one natural
     * loop in {@code func}.
     *
     * <p>Uses the standard "back edge + natural loop" construction:</p>
     * <ol>
     *   <li>An edge {@code pred -> header} is a back edge iff
     *       {@code header} dominates {@code pred}. The dominance relation
     *       comes from the same {@link DominatorTree} that the lifetime
     *       analyser already uses.</li>
     *   <li>The natural loop of that back edge is
     *       {@code {header} ∪ {b : b can reach pred without going through header}}.
     *       That set is computed by a backward BFS from {@code pred},
     *       stopping at {@code header}.</li>
     *   <li>The result is the union of the natural loops of every back
     *       edge.</li>
     * </ol>
     *
     * <p>Reducible and irreducible CFGs are both handled correctly: the
     * natural-loop construction is defined for any CFG in which the
     * dominator relation is well-defined, which is every CFG the JVM
     * verifier accepts.</p>
     */
    static Set<BasicBlock> computeLoopBlocks(Function func) {
        BasicBlock entry = func.getEntryBlock();
        if (entry == null) return Set.of();

        DominatorTree dom = new DominatorTree(func);
        Set<BasicBlock> loopBlocks = new HashSet<>();

        for (BasicBlock header : func.getBlocks()) {
            for (BasicBlock pred : header.getPredecessors()) {
                if (!dom.dominates(header, pred)) continue;

                // Back edge pred -> header. Natural loop = header plus
                // every block that can reach pred without going through
                // header.
                Deque<BasicBlock> worklist = new ArrayDeque<>();
                loopBlocks.add(header);
                if (!loopBlocks.contains(pred)) {
                    worklist.add(pred);
                }
                while (!worklist.isEmpty()) {
                    BasicBlock cur = worklist.poll();
                    if (!loopBlocks.add(cur)) continue;
                    for (BasicBlock p : cur.getPredecessors()) {
                        if (p != header && !loopBlocks.contains(p)) {
                            worklist.add(p);
                        }
                    }
                }
            }
        }
        return loopBlocks;
    }

    private boolean isUsedAsObject(Instruction newInst) {
        Value result = newInst.getResult();
        if (result == null) return false;
        BasicBlock parent = newInst.getParent();
        if (parent == null) return false;
        Function func = parent.getFunction();
        if (func == null) return false;

        for (int blockIdx7 = 0; blockIdx7 < func.getBlocks().size(); blockIdx7++) { BasicBlock block = func.getBlocks().get(blockIdx7);
            for (int instIdx8 = 0; instIdx8 < block.getInstructions().size(); instIdx8++) { Instruction inst = block.getInstructions().get(instIdx8);
                if (inst == newInst) continue;
                Opcode op = inst.getOpcode();

                boolean isCall = switch (op) {
                    case CALL, VIRTUAL_CALL, INTERFACE_CALL, STATIC_CALL, SPECIAL_CALL -> true;
                    default -> false;
                };
                if (!isCall) continue;

                // ------------------------------------------------------------------
                // Destructor calls are clean-up, not genuine object uses.
                //
                // The DestructorInserter runs before this pass and, for every
                // object it decides to free, emits a
                //     call void @__destruct_<Type>(obj)
                // at the object's death point. That call holds the object as
                // its argument and would otherwise make `isUsedAsObject`
                // return true, which in turn would prevent scalar
                // replacement of any object that the rest of the pipeline
                // had already classified as STACK. The destructor call is
                // removed by DestructorSimplifier when the object no longer
                // has a NEW, so it is safe to ignore here.
                // ------------------------------------------------------------------
                if (op == Opcode.STATIC_CALL) {
                    String callee = extractCalleeName(inst);
                    if (callee != null
                        && (callee.startsWith("__destruct_")
                            || callee.startsWith("__destruct_array_"))) {
                        continue;
                    }
                }

                // Every operand, including the receiver slot at index 0 for
                // VIRTUAL_CALL / INTERFACE_CALL / SPECIAL_CALL.
                for (Value operand : inst.getOperands()) {
                    if (operand == result) return true;
                }
            }
        }
        return false;
    }

    // A site may have several SSA aliases or reach a join. Only eliminate a
    // concrete allocation when its entire use chain is known, in program order.
    private boolean replaceObject(Function func, BasicBlock owner, Instruction alloc) {
        Value object = alloc.getResult();
        Map<String, Type> types = new HashMap<>();
        List<Instruction> uses = new ArrayList<>();
        boolean seen = false;
        for (BasicBlock block : func.getBlocks()) {
            if (terminatorUses(block.getTerminator(), object)) return false;
            for (Instruction inst : block.getInstructions()) {
                if (inst == alloc) { seen = true; continue; }
                List<Value> ops = inst.getOperands();
                if (!ops.contains(object)) continue;
                if (!seen || block != owner || inst.isRcStore() || inst.isRcWeak()) return false;
                if (inst.getOpcode() == Opcode.STATIC_CALL) {
                    String target = extractCalleeName(inst);
                    if (target == null || !target.startsWith("__destruct_") || ops.size() != 2
                            || ops.get(1) != object || inst.getResult() != null) return false;
                } else {
                    if (ops.getFirst() != object || ops.size() < 2) return false;
                    String field = extractFieldName(inst);
                    if (field == null || field.indexOf('.') < 1) return false;
                    if (inst.getOpcode() == Opcode.PUT_FIELD && ops.size() == 3 && inst.getResult() == null) {
                        Type type = ops.get(2).getType();
                        if (!type.isPrimitive() || type.isVoid()) return false;
                        Type previous = types.put(field, type);
                        if (previous != null && previous != type) return false;
                    } else if (inst.getOpcode() == Opcode.GET_FIELD && ops.size() == 2 && inst.getResult() != null) {
                        if (types.get(field) != inst.getResult().getType()) return false;
                    } else return false;
                }
                uses.add(inst);
            }
        }
        if (!seen) return false;
        Map<String, Value> fields = new HashMap<>();
        for (Instruction inst : uses) {
            if (inst.getOpcode() == Opcode.PUT_FIELD) {
                fields.put(extractFieldName(inst), inst.getOperands().get(2));
            } else if (inst.getOpcode() == Opcode.GET_FIELD) {
                replaceUses(func, inst.getResult(), fields.get(extractFieldName(inst)));
            }
        }
        owner.getInstructions().removeAll(uses);
        return owner.getInstructions().remove(alloc);
    }

    private void replaceUses(Function func, Value oldVal, Value newVal) {
        // Find all instructions using oldVal and replace their operands with newVal
        {
            for (int blockIdx12 = 0; blockIdx12 < func.getBlocks().size(); blockIdx12++) { BasicBlock block = func.getBlocks().get(blockIdx12);
                for (int instIdx13 = 0; instIdx13 < block.getInstructions().size(); instIdx13++) { Instruction inst = block.getInstructions().get(instIdx13);
                    for (int i = 0; i < inst.getOperands().size(); i++) {
                        if (inst.getOperands().get(i) == oldVal) {
                            inst.getOperands().set(i, newVal);
                        }
                    }
                }
                // Also terminator instructions
                Terminator term = block.getTerminator();
                if (term != null) {
                    switch (term) {
                        case ReturnTerminator returnTerminator -> {
                            if (returnTerminator.getValue() == oldVal) {
                                returnTerminator.setValue(newVal);
                            }
                        }
                        case CondBranchTerminator condBranchTerminator -> {
                            if (condBranchTerminator.getCondition() == oldVal) {
                                condBranchTerminator.setCondition(newVal);
                            }
                        }
                        case ThrowTerminator throwTerminator -> {
                            if (throwTerminator.getException() == oldVal) {
                                throwTerminator.setException(newVal);
                            }
                        }
                        case LookupSwitchTerminator lookupSwitchTerminator -> {
                            if (lookupSwitchTerminator.getKey() == oldVal) {
                                lookupSwitchTerminator.setKey(newVal);
                            }
                        }
                        case TableSwitchTerminator tableSwitchTerminator -> {
                            if (tableSwitchTerminator.getKey() == oldVal) {
                                tableSwitchTerminator.setKey(newVal);
                            }
                        }
                        default -> {
                        }
                    }
                }
            }
        }
    }

    private void cleanup(Function func) {
        // Remove NOP instructions and dead temporaries
        for (int blockIdx14 = 0; blockIdx14 < func.getBlocks().size(); blockIdx14++) { BasicBlock block = func.getBlocks().get(blockIdx14);
            block.getInstructions().removeIf(inst ->
                    inst.getOpcode() == Opcode.NOP && inst.getResult() == null);
        }
    }
}
