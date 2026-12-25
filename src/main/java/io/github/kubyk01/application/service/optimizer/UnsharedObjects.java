package io.github.kubyk01.application.service.optimizer;

import io.github.kubyk01.application.service.analyzer.dependencyresolver.DependencyResolver;
import io.github.kubyk01.domain.analyzer.aliasanalysis.AliasAnalysisResult;
import io.github.kubyk01.domain.analyzer.aliasanalysis.AllocationSite;
import io.github.kubyk01.domain.analyzer.aliasanalysis.FieldCell;
import io.github.kubyk01.domain.analyzer.aliasanalysis.PointsToGraph;
import io.github.kubyk01.domain.analyzer.aliasanalysis.PointsToSet;
import io.github.kubyk01.domain.analyzer.dependencyresolver.ClassNode;
import io.github.kubyk01.domain.analyzer.dependencyresolver.FieldNode;
import io.github.kubyk01.domain.analyzer.lifetime.RefCountPlan;
import io.github.kubyk01.domain.ir.BasicBlock;
import io.github.kubyk01.domain.ir.Function;
import io.github.kubyk01.domain.ir.Instruction;
import io.github.kubyk01.domain.ir.Module;
import io.github.kubyk01.domain.ir.Opcode;
import io.github.kubyk01.domain.ir.Type;
import io.github.kubyk01.domain.ir.Value;
import io.github.kubyk01.util.LlvmUtil;

import java.util.ArrayDeque;
import java.util.ArrayList;
import java.util.BitSet;
import java.util.HashMap;
import java.util.HashSet;
import java.util.List;
import java.util.Map;
import java.util.Set;
import java.util.function.IntPredicate;
import reactor.core.scheduler.Scheduler;

final class UnsharedObjects {

    private static final String CLONE = ".clone()Ljava/lang/Object;";

    private final Module module;
    private final DependencyResolver resolver;
    private final AliasAnalysisResult alias;
    private final IntPredicate countedSite;
    private final RefCountPlan plan;
    private final BitSet contained;
    private final Scheduler scheduler;
    private final Map<String, Set<String>> ancestors = new HashMap<>();

    UnsharedObjects(Module module, DependencyResolver resolver, AliasAnalysisResult alias,
                    IntPredicate countedSite, BitSet contained, RefCountPlan plan, Scheduler scheduler) {
        this.module = module;
        this.resolver = resolver;
        this.alias = alias;
        this.countedSite = countedSite;
        this.contained = contained;
        this.plan = plan;
        this.scheduler = scheduler;
    }

    void compute() {
        int n = AllocationSite.count();
        int unknown = AllocationSite.UNKNOWN.getId();
        BitSet cloned = clonedSites();
        PointsToGraph graph = alias.getGraph();
        BitSet shared = new BitSet();
        List<Type> unknownSlots = new ArrayList<>();
        boolean anyUnknown = false;
        for (int src = cloned.nextSetBit(0); src >= 0 && src < n; src = cloned.nextSetBit(src + 1)) {
            FieldCell[] cells = graph.fieldCells(src);
            if (cells == null) continue;
            for (FieldCell cell : cells) {
                PointsToSet pts = cell.get();
                if (pts == null) continue;
                for (long c = pts.cursor(); pts.has(c); c = pts.next(c)) shared.set(pts.id(c));
                if (!pts.containsUnknown()) continue;
                Type slot = PointsToGraph.ARRAY_ELEMENT_FIELD.equals(cell.field())
                    ? elementType(AllocationSite.byId(src).getType()) : fieldType(cell.field());
                if (slot == null || slot.isUnknown()) anyUnknown = true;
                else unknownSlots.add(slot);
            }
        }
        shared.set(unknown);
        for (int id = 0; id < n; id++) {
            if (!shared.get(id) && (countedSite.test(id) || (!contained.get(id)
                    && mayHoldUnknown(AllocationSite.byId(id).getType(), anyUnknown, unknownSlots)))) {
                shared.set(id);
            }
        }
        Map<String, Boolean> classes = new HashMap<>();
        for (int id = 0; id < n; id++) {
            Type t = AllocationSite.byId(id).getType();
            if (t == null || !t.isReference() || t.isArray() || t.getClassName() == null) continue;
            classes.merge(t.getClassName(), !shared.get(id), Boolean::logicalAnd);
        }
        Set<String> unsharedClasses = plan.getUnsharedClasses();
        classes.forEach((cls, ok) -> {
            if (ok && !plan.isCounted(cls)) unsharedClasses.add(cls);
        });
        Map<String, Boolean> fields = new HashMap<>();
        Set<String> holdsArrays = new HashSet<>();
        Set<String> holdsObjects = new HashSet<>();
        for (int src = 0; src < n; src++) {
            FieldCell[] cells = graph.fieldCells(src);
            if (cells == null) continue;
            for (FieldCell cell : cells) {
                String raw = cell.field();
                if (raw == null || PointsToGraph.ARRAY_ELEMENT_FIELD.equals(raw)) continue;
                String key = declaredKey(raw);
                Type declared = key == null ? null : fieldType(raw);
                if (key == null || (declared != null && declared.isPrimitive())) continue;
                PointsToSet pts = cell.get();
                boolean ok = pts != null && !pts.containsUnknown();
                for (long c = pts == null ? 0 : pts.cursor(); ok && pts.has(c); c = pts.next(c)) {
                    int id = pts.id(c);
                    ok = !shared.get(id);
                    Type t = AllocationSite.byId(id).getType();
                    if (t != null && t.isArray()) holdsArrays.add(key);
                    else holdsObjects.add(key);
                }
                fields.merge(key, ok, Boolean::logicalAnd);
            }
        }
        Set<String> unsharedFields = plan.getUnsharedFields();
        fields.forEach((key, ok) -> {
            if (!ok) return;
            unsharedFields.add(key);
            if (!holdsObjects.contains(key) && holdsArrays.contains(key)) plan.getUnsharedArrayFields().add(key);
            if (!holdsArrays.contains(key) && holdsObjects.contains(key)) plan.getUnsharedObjectFields().add(key);
        });
        System.out.println("UnsharedObjects: " + cloned.cardinality() + " cloned site(s), " + unsharedClasses.size()
            + " unshared class(es), " + unsharedFields.size() + " unshared field(s)");
    }

    private BitSet clonedSites() {
        List<Function> functions = new ArrayList<>();
        for (Function f : module.getFunctions()) {
            if (f.getEntryBlock() != null) functions.add(f);
        }
        BitSet out = new BitSet();
        for (BitSet part : LlvmUtil.parallelMapOrdered(functions, scheduler, f -> {
            BitSet bits = new BitSet();
            for (BasicBlock b : f.getBlocks()) {
                for (Instruction inst : b.getInstructions()) {
                    Value receiver = cloneReceiver(inst);
                    if (receiver == null) continue;
                    PointsToSet pts = alias.getPointsTo(receiver);
                    if (pts == null || pts.isEmpty()) {
                        bits.set(AllocationSite.UNKNOWN.getId());
                        continue;
                    }
                    for (long c = pts.cursor(); pts.has(c); c = pts.next(c)) bits.set(pts.id(c));
                }
            }
            return bits;
        })) out.or(part);
        return out;
    }

    private static Value cloneReceiver(Instruction inst) {
        Opcode op = inst.getOpcode();
        if (op != Opcode.CALL && op != Opcode.VIRTUAL_CALL && op != Opcode.INTERFACE_CALL
                && op != Opcode.SPECIAL_CALL && op != Opcode.STATIC_CALL) return null;
        String callee = LlvmUtil.extractCalleeName(inst);
        if (callee == null || !callee.endsWith(CLONE)) return null;
        List<Value> ops = inst.getOperands();
        if (op == Opcode.VIRTUAL_CALL || op == Opcode.INTERFACE_CALL || op == Opcode.SPECIAL_CALL) {
            return ops.isEmpty() ? null : ops.getFirst();
        }
        return ops.size() > 1 ? ops.get(1) : null;
    }

    private boolean mayHoldUnknown(Type value, boolean anyUnknown, List<Type> slots) {
        if (anyUnknown) return true;
        for (Type slot : slots) if (assignable(slot, value)) return true;
        return false;
    }

    private boolean assignable(Type slot, Type value) {
        if (value == null || value.isUnknown()) return true;
        if (slot.isArray()) return value.isArray();
        String target = slot.getClassName();
        if (target == null || "java/lang/Object".equals(target)) return true;
        if (value.isArray()) return "java/lang/Cloneable".equals(target) || "java/io/Serializable".equals(target);
        String cls = value.getClassName();
        return cls == null || ancestorsOf(cls).contains(target);
    }

    private Set<String> ancestorsOf(String cls) {
        return ancestors.computeIfAbsent(cls, c -> {
            Set<String> out = new HashSet<>();
            ArrayDeque<String> work = new ArrayDeque<>();
            work.add(c);
            while (!work.isEmpty()) {
                String x = work.poll();
                if (!out.add(x)) continue;
                ClassNode node = resolver.getClassNode(x);
                if (node == null) continue;
                if (node.getSuperName() != null) work.add(node.getSuperName());
                if (node.getInterfaces() != null) work.addAll(node.getInterfaces());
            }
            return out;
        });
    }

    private Type fieldType(String raw) {
        int dot = raw.lastIndexOf('.');
        if (dot <= 0) return null;
        FieldNode f = resolver.getField(raw.substring(0, dot), raw.substring(dot + 1));
        return f == null ? null : f.getType();
    }

    private String declaredKey(String raw) {
        int dot = raw.lastIndexOf('.');
        if (dot <= 0) return null;
        FieldNode f = resolver.getField(raw.substring(0, dot), raw.substring(dot + 1));
        return f == null || f.getOwner() == null ? null : f.getOwner() + "." + f.getName();
    }

    private static Type elementType(Type arrayType) {
        return arrayType != null && arrayType.isArray() ? arrayType.getElementType() : null;
    }
}
