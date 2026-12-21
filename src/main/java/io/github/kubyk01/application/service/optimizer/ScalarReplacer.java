package io.github.kubyk01.application.service.optimizer;

import io.github.kubyk01.application.service.codegen.llvm.LlvmRuntime;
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
import io.github.kubyk01.domain.ir.Parameter;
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
            boolean changed = replaceLocalArrays(func);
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

    // Validate all aliases and indices before removing any array checks.
    private boolean replaceLocalArrays(Function func) {
        if (func.getTryCatchRanges() != null && !func.getTryCatchRanges().isEmpty()) return false;
        boolean changed = false;
        int stackBudget = 1024;
        for (BasicBlock block : func.getBlocks()) {
            if (block.getInstructions().stream().noneMatch(i -> i.getOpcode() == Opcode.NEW_ARRAY)) continue;
            for (Instruction alloc : new ArrayList<>(block.getInstructions())) {
                if (alloc.getOpcode() != Opcode.NEW_ARRAY || alloc.getResult() == null
                        || alloc.isRcWeak() || alloc.isContainerOwnedArray()
                        || alloc.getOperands().size() != 2
                        || !(alloc.getOperands().getFirst() instanceof Constant size)
                        || !(size.getValue() instanceof Integer length) || length < 0 || length > 64) continue;
                Value array = alloc.getResult();
                if (!array.getType().isArray()) continue;
                Type elem = array.getType().getElementType();
                if (!(alloc.getOperands().get(1) instanceof Constant component)) continue;
                boolean objects = elem.isReference() && "java/lang/Object".equals(elem.getClassName())
                        && "java/lang/Object".equals(component.getValue());
                if (!objects && (alloc.isRcCyclic() || !elem.isPrimitive() || elem.isVoid()
                        || !elem.toString().equals(component.getValue()))) continue;
                List<Instruction> uses = new ArrayList<>();
                Set<Value> aliases = new HashSet<>();
                if (!localUses(func, block, alloc, uses, aliases, "__destruct_array_")) continue;
                if ((!objects && elem != Type.INT && elem != Type.LONG && elem != Type.FLOAT && elem != Type.DOUBLE)
                        || !arrayUses(length, elem, uses, aliases)) {
                    if (objects) continue;
                    // No alias leaves this block, so each execution may reinitialize the same buffer.
                    int bytes = 32 + length * Long.BYTES;
                    if (bytes > stackBudget || !primitiveBufferUses(uses, elem)) continue;
                    stackBudget -= bytes;
                    alloc.setStackAllocated(true);
                    alloc.setRcManagedArray(false);
                    alloc.setRcHold(-1);
                    for (Instruction use : uses) {
                        if (use.getOpcode() == Opcode.STATIC_CALL) block.getInstructions().remove(use);
                        else if (use.getOpcode() == Opcode.STORE || use.getOpcode() == Opcode.LOAD) use.setRcHold(-1);
                    }
                    changed = true;
                    continue;
                }
                Value[] slots = new Value[length];
                Object zero = 0;
                if (elem == Type.LONG) zero = 0L;
                if (elem == Type.FLOAT) zero = 0f;
                if (elem == Type.DOUBLE) zero = 0d;
                java.util.Arrays.fill(slots, objects ? new Constant(Type.NULL, null) : new Constant(elem, zero));
                for (Instruction use : uses) {
                    if (use.getOpcode() == Opcode.STATIC_CALL || use.getOpcode() == Opcode.STORE
                            || use.getOpcode() == Opcode.LOAD) continue;
                    if (use.getOpcode() == Opcode.ARRAYLENGTH) {
                        replaceUses(func, use.getResult(), size);
                        continue;
                    }
                    int idx = (Integer)((Constant)use.getOperands().get(1)).getValue();
                    if (use.getOpcode() == Opcode.ASTORE) slots[idx] = use.getOperands().get(2);
                    else if (objects) {
                        // Keep the declared SSA type. Each replacement is null or a caller-owned parameter.
                        use.setOpcode(Opcode.CAST);
                        use.getOperands().clear();
                        use.addOperand(slots[idx]);
                        use.setRcHold(-1);
                    } else replaceUses(func, use.getResult(), slots[idx]);
                }
                if (objects) uses.removeIf(i -> i.getOpcode() == Opcode.CAST);
                block.getInstructions().removeAll(uses);
                block.getInstructions().remove(alloc);
                changed = true;
            }
        }
        return changed;
    }

    private static boolean primitiveBufferUses(List<Instruction> uses, Type elem) {
        for (Instruction use : uses) {
            List<Value> ops = use.getOperands();
            switch (use.getOpcode()) {
                case LOAD, STORE, STATIC_CALL -> { }
                case ARRAYLENGTH -> { if (ops.size() != 1) return false; }
                case ALOAD, ASTORE -> {
                    if (ops.size() != (use.getOpcode() == Opcode.ALOAD ? 2 : 3)
                            || !ops.getFirst().getType().isArray()
                            || ops.getFirst().getType().getElementType() != elem
                            || !ops.get(1).getType().isPrimitive()) return false;
                    Value value = ops.size() == 2 ? use.getResult() : ops.get(2);
                    if (value == null || !value.getType().isPrimitive()) return false;
                }
                default -> { return false; }
            }
        }
        return true;
    }

    private static boolean arrayUses(int length, Type elem, List<Instruction> uses, Set<Value> aliases) {
        for (Instruction i : uses) {
            if (i.getOpcode() == Opcode.STATIC_CALL || i.getOpcode() == Opcode.STORE
                    || i.getOpcode() == Opcode.LOAD) continue;
            List<Value> ops = i.getOperands();
            if (i.getOpcode() == Opcode.ARRAYLENGTH) {
                if (i.getResult() == null || ops.size() != 1) return false;
            } else {
                if (ops.size() < 2 || !(ops.get(1) instanceof Constant index)
                        || !(index.getValue() instanceof Integer n) || n < 0 || n >= length) return false;
                if (i.getOpcode() == Opcode.ALOAD) {
                    if (ops.size() != 2 || i.getResult() == null || !elem.equals(i.getResult().getType())) return false;
                } else if (i.getOpcode() != Opcode.ASTORE || ops.size() != 3 || aliases.contains(ops.get(2))
                        || i.getResult() != null) return false;
                else if (elem.isReference()) {
                    Value stored = ops.get(2);
                    if (!(stored instanceof Constant && stored.getType().isNull())
                            && !(stored instanceof Parameter && (stored.getType().isReference()
                            || stored.getType().isArray()))) return false;
                } else if (ops.get(2).getType() != elem) return false;
            }
        }
        return true;
    }

    private static boolean localUses(Function f, BasicBlock owner, Instruction alloc,
                                     List<Instruction> uses, Set<Value> aliases, String destructor) {
        // Follow copies through JVM local slots only when all accesses to a
        // slot belong to this block and every store writes the same object.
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
                if (i.getOpcode() == Opcode.STORE && ops.size() == 1 && aliases.contains(ops.getFirst())
                        && !i.isRcWeak() && !i.isRcStore()) {
                    if (i.getResult() != null) aliases.add(i.getResult());
                    uses.add(i);
                    continue;
                }
                if (i.getOpcode() != Opcode.LOAD || !ops.isEmpty() || i.getResult() == null
                        || i.isRcWeak() || i.isRcStore()) return false;
                aliases.add(i.getResult());
                uses.add(i);
                continue;
            }
            if (aliases.isEmpty() || java.util.Collections.disjoint(ops, aliases)) continue;
            if (i.isRcWeak() || (i.isRcStore() && !(alloc.getOpcode() == Opcode.NEW_ARRAY
                    && i.getOpcode() == Opcode.ASTORE && alloc.getResult().getType().getElementType().isReference()))) return false;
            if (i.getOpcode() == Opcode.STORE) {
                if (!fresh || ops.size() != 1) return false;
                locals.add(slot);
                if (i.getResult() != null) aliases.add(i.getResult());
            } else if (i.getOpcode() == Opcode.STATIC_CALL) {
                String target = extractCalleeName(i);
                if (target == null || !target.startsWith(destructor)
                        || ops.size() != 2 || !aliases.contains(ops.get(1)) || i.getResult() != null) return false;
            } else {
                if (!aliases.contains(ops.getFirst())) return false;
                for (int j = 1; j < ops.size(); j++) if (aliases.contains(ops.get(j))) return false;
            }
            uses.add(i);
        }
        for (BasicBlock block : f.getBlocks()) {
            for (Value alias : aliases) if (terminatorUses(block.getTerminator(), alias)) return false;
            for (Instruction i : block.getInstructions()) {
                // A loop-header phi can refer to an allocation later in the same block.
                if (block == owner && i == alloc) break;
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
                            && inst.getOperands().size() == 1) {
                        inst.setStackAllocated(true);
                        // The frame's stack cleanup list already owns this allocation.
                        if (inst.getRcHold() >= 0) {
                            inst.setRcHold(-1);
                            changed = true;
                        }
                    }
                } else if (pts.size() == 1 && !inst.isRcWeak() && !inst.isRcCyclic()
                        && (func.getTryCatchRanges() == null || func.getTryCatchRanges().isEmpty())) {
                    if (allocations == null) allocations = new ArrayList<>();
                    allocations.add(inst);
                }
            }
            if (allocations != null) {
                for (Instruction alloc : allocations) {
                    if (replaceObject(func, block, alloc)) {
                        changed = true;
                    } else if (!loopBlocks.contains(block) && alloc.getOperands().size() == 1) {
                        // The same STACK proof applies when scalar replacement fails at a join.
                        alloc.setStackAllocated(true);
                        alloc.setRcHold(-1);
                        changed = true;
                    }
                }
            }
        }
        cleanup(func);
        return changed;
    }

    // Inspect the final use chain after destructor lowering and phi copies have been inserted.
    public static void planFrameAllocations(Module module, Scheduler scheduler) {
        record Counts(int iterators, int lists, int arrays) {}
        Counts empty = new Counts(0, 0, 0);
        List<Counts> counts = LlvmUtil.parallelMapOrdered(module.getFunctions(), scheduler, f -> {
            if (f.getEntryBlock() == null || f.getRcHolds() == 0
                    || (f.getTryCatchRanges() != null && !f.getTryCatchRanges().isEmpty())) return empty;
            Set<BasicBlock> loops = null;
            int count = 0, lists = 0, arrays = 0;
            for (BasicBlock block : f.getBlocks()) {
                for (Instruction inst : block.getInstructions()) {
                    if ((inst.getRcHold() < 0 && !inst.isStackAllocated()) || inst.getResult() == null) continue;
                    boolean array = inst.getOpcode() == Opcode.NEW_ARRAY && inst.isRcManagedArray()
                            && !inst.isContainerOwnedArray() && inst.getOperands().size() == 2
                            && inst.getOperands().get(1) instanceof Constant;
                    boolean frameArray = array && "java/lang/Object".equals(
                            ((Constant) inst.getOperands().get(1)).getValue());
                    boolean list = inst.getOpcode() == Opcode.NEW && inst.getOperands().size() == 1
                            && inst.getOperands().getFirst() instanceof Constant owner
                            && "java/util/ArrayList".equals(owner.getValue());
                    boolean holder = inst.getOpcode() == Opcode.NEW && inst.isRcCyclic() && !list
                            && !inst.isRcWeak() && inst.getOperands().size() == 1
                            && inst.getOperands().getFirst() instanceof Constant name && name.getValue() instanceof String;
                    if (array || list || holder) {
                        if (array && !frameArray && (!inst.isRcCyclic() || inst.isRcWeak())) continue;
                        // NEW's weak-target flag includes UNKNOWN from unrelated Reference stores.
                        // Prove every alias locally instead: no approved use publishes a weak reference.
                        if (loops == null) loops = computeLoopBlocks(f);
                        if (!loops.contains(block) && localUsesOnly(f, inst, holder ? module : null)) {
                            // Private holders and typed arrays retain heap ownership without graph edges.
                            inst.setRcCyclic(false);
                            if (holder || (array && !frameArray)) continue;
                            inst.setStackAllocated(true);
                            inst.setPrivateList(list);
                            inst.setRcHold(-1);
                            if (array) arrays++; else lists++;
                        }
                        continue;
                    }
                    if (inst.getRcHold() < 0 || (inst.getOpcode() != Opcode.INTERFACE_CALL && inst.getOpcode() != Opcode.VIRTUAL_CALL)
                            || inst.isPolymorphicSignature()
                            || inst.getOperands().size() != 2 || inst.getExactCallee() != null) continue;
                    String name = extractCalleeName(inst);
                    if (name == null || !name.endsWith(".iterator()Ljava/util/Iterator;")) continue;
                    if (loops == null) loops = computeLoopBlocks(f);
                    if (loops.contains(block) || !localUsesOnly(f, inst, null)) continue;
                    inst.setLocalIterator(true);
                    count++;
                }
            }
            if (lists + arrays != 0) {
                compactHolds(f);
                // Frame-owned arrays and lists still require an unwind record.
                if (f.getRcHolds() == 0) f.setRcHolds(1);
            }
            reuseTemporaryHolds(f);
            return new Counts(count, lists, arrays);
        });
        System.out.println("Frame sites: iterators=" + counts.stream().mapToInt(Counts::iterators).sum()
                + " lists=" + counts.stream().mapToInt(Counts::lists).sum()
                + " arrays=" + counts.stream().mapToInt(Counts::arrays).sum());
    }

    static void reuseTemporaryHolds(Function f) {
        BasicBlock block = f.getEntryBlock();
        if (f.getRcHolds() < 2 || block == null || f.getBlocks().size() != 1
                || !(block.getTerminator() instanceof ReturnTerminator)
                || (f.getTryCatchRanges() != null && !f.getTryCatchRanges().isEmpty())) return;
        // A field borrow, local copy or returned alias may outlive its owner's last explicit use.
        Map<Value, Integer> last = new java.util.IdentityHashMap<>();
        int[] writes = new int[f.getRcHolds()];
        List<Instruction> body = block.getInstructions();
        for (int i = 0; i < body.size(); i++) {
            Instruction inst = body.get(i);
            if (inst.getRcHold() >= 0) writes[inst.getRcHold()]++;
            int end = switch (inst.getOpcode()) {
                case EQ, NE, INSTANCEOF, ARRAYLENGTH -> i;
                default -> Integer.MAX_VALUE;
            };
            for (Value v : inst.getOperands()) last.merge(v, end, Integer::max);
        }
        int slot = -1, until = -1;
        boolean changed = false;
        for (int i = 0; i < body.size(); i++) {
            Instruction inst = body.get(i);
            Value value = inst.getResult();
            if (inst.getRcHold() < 0 || writes[inst.getRcHold()] != 1 || value == null
                    || inst.isRcWeak() || inst.isStackAllocated() || inst.isRcManagedArray()
                    || inst.isPolymorphicSignature() || terminatorUses(block.getTerminator(), value)) continue;
            switch (inst.getOpcode()) {
                case GET_STATIC, GET_FIELD, ALOAD, STATIC_CALL, SPECIAL_CALL, INTERFACE_CALL, VIRTUAL_CALL -> { }
                default -> { continue; }
            }
            int end = last.getOrDefault(value, i);
            if (end == Integer.MAX_VALUE || i <= until) continue;
            if (slot < 0) slot = inst.getRcHold();
            else {
                inst.setRcHold(slot);
                changed = true;
            }
            until = end;
        }
        if (changed) compactHolds(f);
    }

    // Exact ArrayList receivers only. Iterators, views, callbacks and exported buffers can outlive the frame.
    private static boolean privateListCall(Instruction use) {
        String name = extractCalleeName(use);
        if (name == null || use.isPolymorphicSignature()) return false;
        if (use.getOpcode() == Opcode.SPECIAL_CALL)
            return name.equals("java/util/ArrayList.<init>()V") || name.equals("java/util/ArrayList.<init>(I)V")
                    || name.equals("java/util/ArrayList.<init>(Ljava/util/Collection;)V");
        if (use.getOpcode() != Opcode.VIRTUAL_CALL && use.getOpcode() != Opcode.INTERFACE_CALL) return false;
        if (!name.startsWith("java/util/ArrayList.") && !name.startsWith("java/util/List.")
                && !name.startsWith("java/util/Collection.")) return false;
        return switch (name.substring(name.indexOf('.') + 1)) {
            case "size()I", "isEmpty()Z", "clear()V", "get(I)Ljava/lang/Object;",
                 "set(ILjava/lang/Object;)Ljava/lang/Object;", "add(Ljava/lang/Object;)Z",
                 "add(ILjava/lang/Object;)V", "remove(I)Ljava/lang/Object;", "toArray()[Ljava/lang/Object;",
                 "toArray([Ljava/lang/Object;)[Ljava/lang/Object;", "addAll(Ljava/util/Collection;)Z",
                 "addAll(ILjava/util/Collection;)Z", "ensureCapacity(I)V", "trimToSize()V" -> true;
            default -> false;
        };
    }

    // A constructor may initialize this holder, but cannot publish it or invoke user code.
    static boolean privateConstructor(Module module, String name) {
        if (name == null || !name.contains(".<init>(")) return false;
        String symbol = LlvmRuntime.mangleCallable(name);
        Function ctor = module.getFunction(symbol);
        if (ctor == null || !symbol.equals(ctor.getName()) || ctor.isJniNative()
                || module.getFunction("__jnative_" + symbol) != null
                || ctor.getParameters().isEmpty() || ctor.getBlocks().size() != 1
                || ctor.getEntryBlock() == null || !(ctor.getEntryBlock().getTerminator() instanceof ReturnTerminator ret)
                || ret.getValue() != null || (ctor.getTryCatchRanges() != null && !ctor.getTryCatchRanges().isEmpty()))
            return false;
        Set<Value> self = java.util.Collections.newSetFromMap(new java.util.IdentityHashMap<>());
        self.add(ctor.getParameters().getFirst());
        for (Instruction i : ctor.getEntryBlock().getInstructions()) {
            List<Value> args = i.getOperands();
            switch (i.getOpcode()) {
                case NOP -> { }
                case LOAD -> {
                    if (i.getLocalIndex() == 0) self.add(i.getResult());
                }
                case SPECIAL_CALL -> {
                    if (args.size() != 2 || !self.contains(args.getFirst())
                            || !"java/lang/Object.<init>()V".equals(extractCalleeName(i))) return false;
                }
                case PUT_FIELD -> {
                    if (args.size() != 3 || !self.contains(args.getFirst()) || self.contains(args.get(2))
                            || i.isRcWeak()) return false;
                }
                default -> { return false; }
            }
        }
        return true;
    }

    private static boolean localUsesOnly(Function f, Instruction factory, Module holderModule) {
        Set<Value> aliases = java.util.Collections.newSetFromMap(new java.util.IdentityHashMap<>());
        aliases.add(factory.getResult());
        Set<Integer> slots = new HashSet<>();
        boolean changed;
        do {
            changed = false;
            for (BasicBlock b : f.getBlocks()) for (Instruction i : b.getInstructions()) {
                if ((i.getOpcode() == Opcode.CAST || i.getOpcode() == Opcode.CHECKCAST)
                        && !i.getOperands().isEmpty() && aliases.contains(i.getOperands().getFirst())
                        && i.getResult() != null && (i.getResult().getType().isReference() || i.getResult().getType().isArray())) {
                    changed |= aliases.add(i.getResult());
                } else if (i.getOpcode() == Opcode.STORE && i.getOperands().size() == 1
                        && aliases.contains(i.getOperands().getFirst())) {
                    if (i.getLocalIndex() < 0) return false;
                    changed |= slots.add(i.getLocalIndex());
                    if (i.getResult() != null) changed |= aliases.add(i.getResult());
                } else if (i.getOpcode() == Opcode.LOAD && slots.contains(i.getLocalIndex())
                        && i.getResult() != null) changed |= aliases.add(i.getResult());
            }
        } while (changed);
        List<Instruction> calls = new ArrayList<>();
        for (BasicBlock b : f.getBlocks()) {
            for (Value alias : aliases) if (terminatorUses(b.getTerminator(), alias)) return false;
            for (Instruction use : b.getInstructions()) {
                if (java.util.Collections.disjoint(use.getOperands(), aliases)) continue;
                if ((use.getOpcode() == Opcode.CAST || use.getOpcode() == Opcode.CHECKCAST)
                        && aliases.contains(use.getResult())) continue;
                if (use.getOpcode() == Opcode.EQ || use.getOpcode() == Opcode.NE || use.getOpcode() == Opcode.INSTANCEOF) continue;
                if (use.getOpcode() == Opcode.STORE && use.getOperands().size() == 1) continue;
                if (use.getOpcode() == Opcode.STATIC_CALL && use.getOperands().size() == 2
                        && aliases.contains(use.getOperands().get(1))) {
                    String helper = extractCalleeName(use);
                    if ("__jnative_free_container".equals(helper) || "__jnative_borrow_enter".equals(helper)
                            || "__jnative_rc_drop".equals(helper) || "__jnative_rc_temp_dead".equals(helper)) continue;
                }
                if (factory.getOpcode() == Opcode.NEW || factory.getOpcode() == Opcode.NEW_ARRAY) {
                    List<Value> args = use.getOperands();
                    if (factory.getOpcode() == Opcode.NEW_ARRAY && use.getOpcode() == Opcode.STATIC_CALL
                            && args.size() == 6 && "java/lang/System.arraycopy(Ljava/lang/Object;ILjava/lang/Object;II)V"
                            .equals(extractCalleeName(use)) && (aliases.contains(args.get(1)) || aliases.contains(args.get(3)))) {
                        calls.add(use);
                        continue;
                    }
                    if (!aliases.contains(args.getFirst())
                            || !java.util.Collections.disjoint(args.subList(1, args.size()), aliases)) return false;
                    if (factory.getOpcode() == Opcode.NEW) {
                        if (holderModule == null) {
                            if (!privateListCall(use)) return false;
                        } else if (use.getOpcode() == Opcode.SPECIAL_CALL) {
                            String ctor = extractCalleeName(use);
                            Object owner = ((Constant) factory.getOperands().getFirst()).getValue();
                            if (ctor == null || !ctor.startsWith(owner + ".<init>(")
                                    || !privateConstructor(holderModule, ctor)) return false;
                        } else if (use.isRcWeak() || (use.getOpcode() != Opcode.GET_FIELD
                                && use.getOpcode() != Opcode.PUT_FIELD)) return false;
                    } else if (use.getOpcode() != Opcode.ALOAD && use.getOpcode() != Opcode.ARRAYLENGTH
                            && !(use.getOpcode() == Opcode.ASTORE && use.isRcStore())) return false;
                    calls.add(use);
                    continue;
                }
                if (use.getOpcode() != Opcode.INTERFACE_CALL || use.isPolymorphicSignature()
                        || use.getOperands().size() != 2 || !aliases.contains(use.getOperands().getFirst())) return false;
                String method = extractCalleeName(use);
                if (!"java/util/Iterator.hasNext()Z".equals(method)
                        && !"java/util/Iterator.next()Ljava/lang/Object;".equals(method)) return false;
                calls.add(use);
            }
        }
        if (factory.getOpcode() != Opcode.NEW && factory.getOpcode() != Opcode.NEW_ARRAY)
            for (Instruction use : calls) use.setReceiverHint("java/util/ArrayList$Itr");
        return !calls.isEmpty();
    }

    // Include multi-entry cycles and exceptional edges. No recursive DFS on generated methods.
    static Set<BasicBlock> computeLoopBlocks(Function func) {
        if (func.getBlocks().size() == 1) {
            BasicBlock only = func.getBlocks().getFirst();
            return only.getSuccessors().contains(only) ? Set.of(only) : Set.of();
        }
        Set<BasicBlock> seen = new HashSet<>(), loops = new HashSet<>();
        Deque<BasicBlock> work = new ArrayDeque<>(), order = new ArrayDeque<>();
        Deque<java.util.Iterator<BasicBlock>> edges = new ArrayDeque<>();
        Map<BasicBlock, List<BasicBlock>> reverse = new HashMap<>();
        for (BasicBlock start : func.getBlocks()) {
            if (!seen.add(start)) continue;
            work.push(start);
            edges.push(start.getSuccessors().iterator());
            while (!work.isEmpty()) {
                if (!edges.peek().hasNext()) {
                    order.push(work.pop());
                    edges.pop();
                    continue;
                }
                BasicBlock next = edges.peek().next();
                if (next == work.peek()) loops.add(next);
                reverse.computeIfAbsent(next, k -> new ArrayList<>()).add(work.peek());
                if (seen.add(next)) {
                    work.push(next);
                    edges.push(next.getSuccessors().iterator());
                }
            }
        }
        for (BasicBlock root : order) {
            if (!seen.remove(root)) continue;
            work.push(root);
            while (!work.isEmpty()) {
                for (BasicBlock pred : reverse.getOrDefault(work.pop(), List.of())) {
                    if (!seen.remove(pred)) continue;
                    loops.add(root);
                    loops.add(pred);
                    work.push(pred);
                }
            }
        }
        return loops;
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
        Map<String, Type> types = new HashMap<>();
        List<Instruction> uses = new ArrayList<>();
        if (!localUses(func, owner, alloc, uses, new HashSet<>(), "__destruct_")) return false;
        for (Instruction inst : uses) {
            if (inst.getOpcode() == Opcode.STATIC_CALL || inst.getOpcode() == Opcode.STORE
                    || inst.getOpcode() == Opcode.LOAD) continue;
            List<Value> ops = inst.getOperands();
            if (ops.size() < 2) return false;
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
