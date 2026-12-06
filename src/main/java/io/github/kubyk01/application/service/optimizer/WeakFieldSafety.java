package io.github.kubyk01.application.service.optimizer;

import io.github.kubyk01.domain.analyzer.aliasanalysis.AliasAnalysisResult;
import io.github.kubyk01.domain.analyzer.aliasanalysis.AllocationSite;
import io.github.kubyk01.domain.analyzer.aliasanalysis.FieldCell;
import io.github.kubyk01.domain.analyzer.aliasanalysis.PointsToGraph;
import io.github.kubyk01.domain.analyzer.aliasanalysis.PointsToSet;
import io.github.kubyk01.domain.analyzer.dependencyresolver.FieldReference;
import io.github.kubyk01.domain.analyzer.reflection.ReflectClassInfo;
import io.github.kubyk01.domain.analyzer.reflection.ReflectInfo;
import io.github.kubyk01.domain.ir.BasicBlock;
import io.github.kubyk01.domain.ir.Constant;
import io.github.kubyk01.domain.ir.Function;
import io.github.kubyk01.domain.ir.Instruction;
import io.github.kubyk01.domain.ir.Opcode;
import io.github.kubyk01.domain.ir.Parameter;
import io.github.kubyk01.domain.ir.ReturnTerminator;
import io.github.kubyk01.domain.ir.Temporary;
import io.github.kubyk01.domain.ir.Terminator;
import io.github.kubyk01.domain.ir.ThrowTerminator;
import io.github.kubyk01.domain.ir.Type;
import io.github.kubyk01.domain.ir.Value;
import io.github.kubyk01.util.LlvmUtil;
import reactor.core.scheduler.Scheduler;

import java.util.ArrayList;
import java.util.BitSet;
import java.util.HashMap;
import java.util.HashSet;
import java.util.IdentityHashMap;
import java.util.List;
import java.util.Map;
import java.util.Set;
import java.util.TreeMap;
import java.util.concurrent.ConcurrentHashMap;
import java.util.concurrent.atomic.AtomicIntegerArray;
import java.util.function.Predicate;
import java.util.function.UnaryOperator;

final class WeakFieldSafety {

    private static final Set<String> TRANSPARENT = Set.of(
        LlvmUtil.canonicalCalleeKey("java/lang/Object.hashCode()I"),
        LlvmUtil.canonicalCalleeKey("java/lang/Object.getClass()Ljava/lang/Class;"),
        LlvmUtil.canonicalCalleeKey("java/lang/Object.notify()V"),
        LlvmUtil.canonicalCalleeKey("java/lang/Object.notifyAll()V"),
        LlvmUtil.canonicalCalleeKey("java/lang/Object.wait()V"),
        LlvmUtil.canonicalCalleeKey("java/lang/Object.wait(J)V"),
        LlvmUtil.canonicalCalleeKey("java/lang/Object.wait0(J)V"),
        LlvmUtil.canonicalCalleeKey("java/lang/System.identityHashCode(Ljava/lang/Object;)I"),
        LlvmUtil.canonicalCalleeKey("java/lang/System.arraycopy(Ljava/lang/Object;ILjava/lang/Object;II)V"));

    private record Pair(int[] sites, PointsToSet base) {}

    private record NewStore(Instruction alloc, Parameter owner) {}

    private record Bind(String key, Instruction alloc, Parameter owner) {}

    private record Binder(String key, String function, int receiver, int owner) {}

    private record CallSite(String callee, String caller, Object[] args) {}

    private record HolderIndex(int[] setStart, int[] setSites, int[] xStart, int[] xSets, BitSet badSets) {}

    private static final class Facts {
        final BitSet violated = new BitSet();
        final List<Pair> loadBases = new ArrayList<>();
        final List<Pair> storeOwners = new ArrayList<>();
        final List<NewStore> newStores = new ArrayList<>();
        final List<Bind> binds = new ArrayList<>();
        final List<Binder> binders = new ArrayList<>();
        final List<CallSite> ctorCalls = new ArrayList<>();
        final Set<String> ctorKeys = new HashSet<>();
        final Set<String> otherCalled = new HashSet<>();
        final Map<String, String> badKeys = new HashMap<>();
        final Set<String> unknownBaseFields = new HashSet<>();
        final List<PointsToSet> rawBases = new ArrayList<>();
        final List<PointsToSet> seeds = new ArrayList<>();
        boolean rawUnknown;
        boolean jni;
    }

    private final List<Function> functions;
    private final AliasAnalysisResult alias;
    private final PointsToGraph graph;
    private final UnaryOperator<String> fieldKey;
    private final Predicate<String> weakReferent;
    private final java.util.function.Function<String, Set<String>> ancestors;
    private final ReflectInfo reflect;
    private final Scheduler scheduler;
    private final Map<String, Function> byName = new HashMap<>();
    private final Set<String> nativeSuffixes = new HashSet<>();
    private final int unknown = AllocationSite.UNKNOWN.getId();
    private BitSet receivers;
    private Set<String> keys;

    WeakFieldSafety(List<Function> functions, AliasAnalysisResult alias, UnaryOperator<String> fieldKey,
                    Predicate<String> weakReferent, java.util.function.Function<String, Set<String>> ancestors,
                    ReflectInfo reflect, Scheduler scheduler) {
        this.functions = functions;
        this.alias = alias;
        this.graph = alias.getGraph();
        this.fieldKey = fieldKey;
        this.weakReferent = weakReferent;
        this.ancestors = ancestors;
        this.reflect = reflect;
        this.scheduler = scheduler;
        for (Function f : functions) {
            byName.put(f.getName(), f);
            if (f.getEntryBlock() != null || f.getOwnerClass() == null || TRANSPARENT.contains(f.getName())) continue;
            String prefix = ownerPrefix(f.getOwnerClass());
            if (f.getName().startsWith(prefix)) nativeSuffixes.add(f.getName().substring(prefix.length()));
            else nativeSuffixes.add(f.getName());
        }
    }

    private static String ownerPrefix(String owner) {
        String m = io.github.kubyk01.application.service.codegen.llvm.LlvmRuntime.mangleMethod(owner, "", "");
        return m.substring(0, m.length() - 1);
    }

    private static String suffixOf(String raw) {
        int paren = raw.indexOf('(');
        if (paren <= 0) return null;
        int dot = raw.lastIndexOf('.', paren);
        if (dot <= 0) return null;
        String owner = raw.substring(0, dot);
        String name = raw.substring(dot + 1, paren);
        String desc = raw.substring(paren);
        String m = io.github.kubyk01.application.service.codegen.llvm.LlvmRuntime.mangleMethod(owner, name, desc);
        String prefix = ownerPrefix(owner);
        return m.startsWith(prefix) ? m.substring(prefix.length()) : null;
    }

    List<String> filter(Map<String, List<PointsToSet[]>> stores, List<String> candidates) {
        receivers = new BitSet();
        keys = new HashSet<>(candidates);
        for (String key : candidates) {
            for (PointsToSet[] store : stores.get(key)) addAll(receivers, store[0]);
        }
        receivers.clear(unknown);
        List<Facts> parts = LlvmUtil.parallelMapOrdered(functions, scheduler, this::scan);
        Facts all = merge(parts);
        BitSet opaque = opaqueReach(all.seeds, all.jni);
        BitSet staticHeld = staticHeld();
        Map<Integer, List<Pair>> loadBases = bySite(all.loadBases);
        Map<Integer, List<Pair>> storeOwners = bySite(all.storeOwners);
        Map<String, List<CallSite>> callsByCallee = new HashMap<>();
        for (CallSite cs : all.ctorCalls) callsByCallee.computeIfAbsent(cs.callee(), k -> new ArrayList<>()).add(cs);
        Set<String> reflectedFields = new HashSet<>();
        Set<String> reflectedCtors = new HashSet<>();
        if (reflect != null) {
            for (ReflectClassInfo info : reflect.getClassInfoMap().values()) {
                for (FieldReference ref : info.getFields()) {
                    String k = fieldKey.apply(info.getClassName() + "." + ref.getName());
                    reflectedFields.add(k != null ? k : info.getClassName() + "." + ref.getName());
                }
                if (!info.getConstructors().isEmpty()) reflectedCtors.add(info.getClassName());
            }
        }
        HolderIndex holders = holderIndex(reflectedFields, all.unknownBaseFields);
        List<String> reasons = LlvmUtil.parallelMapOrdered(candidates, scheduler, key -> verdict(key, stores.get(key),
            all, opaque, holders, staticHeld, loadBases, storeOwners, callsByCallee, reflectedFields, reflectedCtors));
        List<String> safe = new ArrayList<>();
        Map<String, Integer> stats = new TreeMap<>();
        for (int i = 0; i < candidates.size(); i++) {
            String reason = reasons.get(i);
            if (reason == null) safe.add(candidates.get(i));
            else stats.merge(reason, 1, Integer::sum);
        }
        System.out.println("RefCount: weak safety: " + candidates.size() + " candidate(s), " + safe.size()
            + " proven, rejected " + stats);
        return safe;
    }

    private String verdict(String key, List<PointsToSet[]> stores, Facts all, BitSet opaque,
                           HolderIndex holders, BitSet staticHeld,
                           Map<Integer, List<Pair>> loadBases, Map<Integer, List<Pair>> storeOwners,
                           Map<String, List<CallSite>> callsByCallee, Set<String> reflectedFields,
                           Set<String> reflectedCtors) {
        if (all.rawUnknown) return "raw-read-unknown";
        if (all.badKeys.containsKey(key)) return all.badKeys.get(key);
        if (reflectedFields.contains(key)) return "reflected-field";
        BitSet r = new BitSet();
        BitSet t = new BitSet();
        for (PointsToSet[] store : stores) {
            addAll(r, store[0]);
            for (long c = store[1].cursor(); store[1].has(c); c = store[1].next(c)) {
                int id = store[1].id(c);
                Type tt = AllocationSite.byId(id).getType();
                if (tt != null && tt.isNull()) continue;
                t.set(id);
            }
        }
        BitSet checkedSets = new BitSet();
        for (int x = r.nextSetBit(0); x >= 0; x = r.nextSetBit(x + 1)) {
            Type type = AllocationSite.byId(x).getType();
            String cls = type == null ? null : type.getClassName();
            if (cls == null) return "receiver-type";
            if (reflectedCtors.contains(cls)) return "reflected-constructor";
            Set<String> supers = ancestors.apply(cls);
            if (supers.contains("java/io/Serializable") || supers.contains("java/lang/Cloneable")) return "serializable-or-cloneable";
            if (all.violated.get(x)) return "escapes";
            if (opaque.get(x)) return "opaque-reachable";
            if (staticHeld.get(x)) return "static-held";
            for (int i = holders.xStart()[x]; i < holders.xStart()[x + 1]; i++) {
                int set = holders.xSets()[i];
                if (checkedSets.get(set)) continue;
                if (holders.badSets().get(set)) return "foreign-holder-field";
                for (int k = holders.setStart()[set]; k < holders.setStart()[set + 1]; k++) {
                    if (!t.get(holders.setSites()[k])) return "foreign-holder";
                }
                checkedSets.set(set);
            }
            for (Pair p : loadBases.getOrDefault(x, List.of())) {
                if (!within(p.base(), t)) return "foreign-load-base";
            }
            for (Pair p : storeOwners.getOrDefault(x, List.of())) {
                if (!within(p.base(), t)) return "foreign-store-owner";
            }
        }
        for (PointsToSet base : all.rawBases) {
            if (intersects(base, t) || intersects(base, r)) return "raw-read";
        }
        Map<Instruction, Parameter> bound = new IdentityHashMap<>();
        for (Bind b : all.binds) {
            if (!b.key().equals(key)) continue;
            Parameter prev = bound.putIfAbsent(b.alloc(), b.owner());
            if (prev != null && prev != b.owner()) return "ambiguous-binding";
        }
        List<Binder> binders = new ArrayList<>();
        for (Binder b : all.binders) if (b.key().equals(key)) binders.add(b);
        Set<Binder> valid = new HashSet<>(binders);
        boolean changed = true;
        while (changed) {
            changed = false;
            for (Binder b : binders) {
                if (!valid.contains(b)) continue;
                if (!binderValid(b, valid, all, callsByCallee)) {
                    valid.remove(b);
                    changed = true;
                }
            }
        }
        if (valid.size() != binders.size()) return "unproven-binder";
        for (Binder b : binders) {
            for (CallSite cs : callsByCallee.getOrDefault(b.function(), List.of())) {
                Object recv = cs.args()[b.receiver()];
                if (!(recv instanceof Instruction alloc)) continue;
                Parameter owner = (Parameter) cs.args()[b.owner()];
                Parameter prev = bound.putIfAbsent(alloc, owner);
                if (prev != null && prev != owner) return "ambiguous-binding";
            }
        }
        for (NewStore ns : all.newStores) {
            int site = allocSite(ns.alloc());
            if (site < 0 || !r.get(site)) continue;
            if (bound.get(ns.alloc()) != ns.owner()) return "unbound-store";
        }
        return null;
    }

    private boolean binderValid(Binder b, Set<Binder> valid, Facts all, Map<String, List<CallSite>> callsByCallee) {
        if (!all.ctorKeys.contains(b.function()) || all.otherCalled.contains(b.function())) return false;
        for (CallSite cs : callsByCallee.getOrDefault(b.function(), List.of())) {
            Object[] args = cs.args();
            if (b.receiver() >= args.length || b.owner() >= args.length) return false;
            Object recv = args[b.receiver()];
            Object owner = args[b.owner()];
            if (!(owner instanceof Parameter po)) return false;
            if (recv instanceof Instruction) continue;
            if (!(recv instanceof Parameter pr)) return false;
            if (!valid.contains(new Binder(b.key(), cs.caller(), pr.getOrdinal(), po.getOrdinal()))) return false;
        }
        return true;
    }

    private int allocSite(Instruction alloc) {
        PointsToSet pts = alias.getPointsTo(alloc.getResult());
        if (pts == null || pts.size() != 1) return -1;
        return pts.id(pts.cursor());
    }

    private Facts scan(Function h) {
        Facts out = new Facts();
        if (h.isJniNative()) out.jni = true;
        if (h.getEntryBlock() == null) return out;
        Map<Value, int[]> xs = new IdentityHashMap<>();
        for (Parameter p : h.getParameters()) consider(p, xs);
        Map<Integer, List<Value>> slots = new HashMap<>();
        for (BasicBlock block : h.getBlocks()) {
            for (Instruction inst : block.getInstructions()) {
                if (inst.getResult() != null) consider(inst.getResult(), xs);
                if (inst.getOpcode() == Opcode.STORE && inst.getLocalIndex() >= 0 && !inst.getOperands().isEmpty()) {
                    slots.computeIfAbsent(inst.getLocalIndex(), k -> new ArrayList<>()).add(inst.getOperands().getFirst());
                }
            }
        }
        Map<Value, Boolean> allowed = new IdentityHashMap<>();
        List<Value> dependent = new ArrayList<>();
        for (Map.Entry<Value, int[]> e : xs.entrySet()) {
            Value v = e.getKey();
            Boolean a = definitionAllowed(v);
            if (a == null) {
                allowed.put(v, Boolean.TRUE);
                dependent.add(v);
            } else {
                allowed.put(v, a);
            }
        }
        boolean changed = true;
        while (changed) {
            changed = false;
            for (Value v : dependent) {
                if (!allowed.get(v)) continue;
                for (Value d : dependencies(v, slots)) {
                    if (xs.containsKey(d) && !allowed.get(d)) {
                        allowed.put(v, Boolean.FALSE);
                        changed = true;
                        break;
                    }
                }
            }
        }
        for (Map.Entry<Value, int[]> e : xs.entrySet()) {
            if (!allowed.get(e.getKey())) violate(out, e.getValue());
        }
        for (BasicBlock block : h.getBlocks()) {
            for (Instruction inst : block.getInstructions()) {
                scanInstruction(h, inst, xs, out);
            }
            Terminator term = block.getTerminator();
            Value tv = term instanceof ReturnTerminator rt ? rt.getValue()
                : term instanceof ThrowTerminator tt ? tt.getException() : null;
            if (tv != null && xs.containsKey(tv)) violate(out, xs.get(tv));
        }
        return out;
    }

    private void consider(Value v, Map<Value, int[]> xs) {
        if (v == null || v.getType() == null || !v.getType().isReference()) return;
        PointsToSet pts = alias.getPointsTo(v);
        if (pts == null || pts.isEmpty()) return;
        int count = 0;
        for (long c = pts.cursor(); pts.has(c); c = pts.next(c)) if (receivers.get(pts.id(c))) count++;
        if (count == 0) return;
        int[] sites = new int[count];
        int k = 0;
        for (long c = pts.cursor(); pts.has(c); c = pts.next(c)) if (receivers.get(pts.id(c))) sites[k++] = pts.id(c);
        xs.put(v, sites);
    }

    private Boolean definitionAllowed(Value v) {
        if (v instanceof Parameter) return Boolean.TRUE;
        if (!(v instanceof Temporary t)) return Boolean.FALSE;
        Instruction def = t.getDefiningInstruction();
        if (def == null) return Boolean.FALSE;
        return switch (def.getOpcode()) {
            case NEW -> Boolean.TRUE;
            case GET_FIELD -> def.getOperands().getFirst() instanceof Parameter && !rawOffset(def) ? Boolean.TRUE : Boolean.FALSE;
            case PHI, SELECT, CHECKCAST, CAST -> null;
            case LOAD -> def.getLocalIndex() >= 0 ? null : Boolean.FALSE;
            default -> Boolean.FALSE;
        };
    }

    private static List<Value> dependencies(Value v, Map<Integer, List<Value>> slots) {
        Instruction def = ((Temporary) v).getDefiningInstruction();
        if (def.getOpcode() == Opcode.LOAD) return slots.getOrDefault(def.getLocalIndex(), List.of());
        return def.getOperands();
    }

    private void scanInstruction(Function h, Instruction inst, Map<Value, int[]> xs, Facts out) {
        Opcode op = inst.getOpcode();
        List<Value> ops = inst.getOperands();
        switch (op) {
            case GET_FIELD -> {
                Value base = ops.getFirst();
                PointsToSet pts = alias.getPointsTo(base);
                boolean unknownBase = pts == null || pts.containsUnknown();
                if (rawOffset(inst)) {
                    if (unknownBase) out.rawUnknown = true;
                    else out.rawBases.add(pts);
                } else if (unknownBase) {
                    String key = fieldKey.apply(LlvmUtil.extractFieldName(inst));
                    if (key != null) out.unknownBaseFields.add(key);
                }
                if (base instanceof Parameter && inst.getResult() != null && xs.containsKey(inst.getResult())) {
                    out.loadBases.add(new Pair(xs.get(inst.getResult()), pts));
                }
                for (int j = 1; j < ops.size(); j++) if (xs.containsKey(ops.get(j))) violate(out, xs.get(ops.get(j)));
            }
            case PUT_FIELD -> {
                if (ops.size() >= 3) {
                    fieldStore(h, inst, ops, xs, out);
                    Value value = ops.get(2);
                    if (xs.containsKey(value)) storeRule(inst, ops, value, xs, out);
                    if (ops.get(1) != value && xs.containsKey(ops.get(1))) violate(out, xs.get(ops.get(1)));
                } else {
                    for (Value v : ops) if (xs.containsKey(v)) violate(out, xs.get(v));
                }
            }
            case VIRTUAL_CALL, INTERFACE_CALL, SPECIAL_CALL, STATIC_CALL, CALL, INVOKEDYNAMIC -> call(h, inst, xs, out);
            case EQ, NE, INSTANCEOF, CHECKCAST, CAST, PHI, SELECT, MONITOR_ENTER, MONITOR_EXIT, STORE, FREE, LOAD, NOP -> { }
            default -> {
                for (Value v : ops) if (xs.containsKey(v)) violate(out, xs.get(v));
            }
        }
    }

    private void fieldStore(Function h, Instruction inst, List<Value> ops, Map<Value, int[]> xs, Facts out) {
        if (rawOffset(inst)) return;
        String key = fieldKey.apply(LlvmUtil.extractFieldName(inst));
        if (key == null || !keys.contains(key)) return;
        Value a = ops.getFirst();
        Value b = ops.get(2);
        if (b instanceof Constant c && c.getValue() == null) return;
        if (a instanceof Temporary ta && ta.getDefiningInstruction() != null
                && ta.getDefiningInstruction().getOpcode() == Opcode.NEW && b instanceof Parameter pb) {
            out.binds.add(new Bind(key, ta.getDefiningInstruction(), pb));
        } else if (a instanceof Parameter pa && b instanceof Parameter pb) {
            out.binders.add(new Binder(key, h.getName(), pa.getOrdinal(), pb.getOrdinal()));
        } else {
            boolean fresh = a instanceof Temporary ta2 && ta2.getDefiningInstruction() != null
                && ta2.getDefiningInstruction().getOpcode() == Opcode.NEW;
            out.badKeys.putIfAbsent(key, fresh ? "store-owner-not-parameter"
                : a instanceof Parameter ? "store-owner-not-parameter" : "store-receiver-not-fresh");
        }
    }

    private void storeRule(Instruction inst, List<Value> ops, Value value, Map<Value, int[]> xs, Facts out) {
        int[] sites = xs.get(value);
        Value base = ops.getFirst();
        if (rawOffset(inst) || !(base instanceof Parameter owner) || fieldKey.apply(LlvmUtil.extractFieldName(inst)) == null) {
            violate(out, sites);
            return;
        }
        out.storeOwners.add(new Pair(sites, alias.getPointsTo(base)));
        Instruction def = value instanceof Temporary t ? t.getDefiningInstruction() : null;
        if (def != null && def.getOpcode() == Opcode.GET_FIELD && !rawOffset(def) && def.getOperands().getFirst() == base) return;
        if (def != null && def.getOpcode() == Opcode.NEW) {
            out.newStores.add(new NewStore(def, owner));
            return;
        }
        violate(out, sites);
    }

    private void call(Function h, Instruction inst, Map<Value, int[]> xs, Facts out) {
        Opcode op = inst.getOpcode();
        String name = LlvmUtil.extractCalleeName(inst);
        String callee = name == null ? null : LlvmUtil.canonicalCalleeKey(name);
        List<Value> ops = inst.getOperands();
        boolean receiverCall = op == Opcode.VIRTUAL_CALL || op == Opcode.INTERFACE_CALL || op == Opcode.SPECIAL_CALL;
        Function target = callee == null ? null : byName.get(callee);
        boolean body;
        if (callee == null || op == Opcode.INVOKEDYNAMIC || inst.isPolymorphicSignature()) {
            body = false;
        } else if (op == Opcode.VIRTUAL_CALL || op == Opcode.INTERFACE_CALL) {
            String suffix = suffixOf(name);
            body = suffix != null && !nativeSuffixes.contains(suffix);
        } else {
            body = target != null && target.getEntryBlock() != null && !target.isJniNative();
        }
        boolean opaque = !body && (callee == null || !TRANSPARENT.contains(callee));
        int calleeIndex = receiverCall ? 1 : 0;
        for (int j = 0; j < ops.size(); j++) {
            Value v = ops.get(j);
            if (j == calleeIndex && op != Opcode.INVOKEDYNAMIC) continue;
            if (opaque && v != null && v.getType() != null && v.getType().isReference()) {
                PointsToSet pts = alias.getPointsTo(v);
                if (pts != null && !pts.isEmpty()) out.seeds.add(pts);
            }
            if (!xs.containsKey(v)) continue;
            boolean receiver = receiverCall && j == 0 && op != Opcode.INVOKEDYNAMIC;
            if (!receiver || !body) violate(out, xs.get(v));
        }
        if (callee == null) return;
        if (op == Opcode.SPECIAL_CALL && name.contains(".<init>(")) {
            out.ctorKeys.add(callee);
            List<Value> args = LlvmUtil.getCallArguments(inst);
            Object[] kinds = new Object[args.size()];
            for (int i = 0; i < args.size(); i++) {
                Value a = args.get(i);
                if (a instanceof Parameter) kinds[i] = a;
                else if (a instanceof Temporary t && t.getDefiningInstruction() != null
                        && t.getDefiningInstruction().getOpcode() == Opcode.NEW) kinds[i] = t.getDefiningInstruction();
            }
            out.ctorCalls.add(new CallSite(callee, h.getName(), kinds));
        } else {
            out.otherCalled.add(callee);
        }
    }

    private static boolean rawOffset(Instruction inst) {
        List<Value> ops = inst.getOperands();
        return ops.size() >= 2 && ops.get(1) instanceof Constant c && c.getType() == Type.INT;
    }

    private static void violate(Facts out, int[] sites) {
        for (int s : sites) out.violated.set(s);
    }

    private static Facts merge(List<Facts> parts) {
        Facts all = new Facts();
        for (Facts f : parts) {
            all.violated.or(f.violated);
            all.loadBases.addAll(f.loadBases);
            all.storeOwners.addAll(f.storeOwners);
            all.newStores.addAll(f.newStores);
            all.binds.addAll(f.binds);
            all.binders.addAll(f.binders);
            all.ctorCalls.addAll(f.ctorCalls);
            all.ctorKeys.addAll(f.ctorKeys);
            all.otherCalled.addAll(f.otherCalled);
            f.badKeys.forEach(all.badKeys::putIfAbsent);
            all.unknownBaseFields.addAll(f.unknownBaseFields);
            all.rawBases.addAll(f.rawBases);
            all.seeds.addAll(f.seeds);
            all.rawUnknown |= f.rawUnknown;
            all.jni |= f.jni;
        }
        return all;
    }

    private static Map<Integer, List<Pair>> bySite(List<Pair> pairs) {
        Map<Integer, List<Pair>> out = new HashMap<>();
        for (Pair p : pairs) {
            for (int s : p.sites()) out.computeIfAbsent(s, k -> new ArrayList<>()).add(p);
        }
        return out;
    }

    private BitSet opaqueReach(List<PointsToSet> seeds, boolean statics) {
        int n = AllocationSite.count();
        AtomicIntegerArray seen = new AtomicIntegerArray(n);
        Set<PointsToSet> expanded = ConcurrentHashMap.newKeySet();
        List<Integer> start = new ArrayList<>();
        if (unknown >= 0 && unknown < n && seen.compareAndSet(unknown, 0, 1)) start.add(unknown);
        List<PointsToSet> roots = new ArrayList<>(seeds);
        if (statics) roots.addAll(graph.getStaticFieldPointsToMap().values());
        for (PointsToSet pts : roots) {
            if (pts == null || !expanded.add(pts)) continue;
            for (long c = pts.cursor(); pts.has(c); c = pts.next(c)) {
                int id = pts.id(c);
                if (id >= 0 && id < n && seen.compareAndSet(id, 0, 1)) start.add(id);
            }
        }
        int[] frontier = start.stream().mapToInt(Integer::intValue).toArray();
        while (frontier.length > 0) {
            int[] current = frontier;
            List<int[]> next = LlvmUtil.parallelMapOrdered(ranges(current.length), scheduler, r -> {
                int[] buf = new int[16];
                int size = 0;
                for (int i = r[0]; i < r[1]; i++) {
                    for (FieldCell cell : graph.fieldCells(current[i])) {
                        PointsToSet pts = cell.get();
                        if (pts == null || pts.isEmpty() || !expanded.add(pts)) continue;
                        for (long c = pts.cursor(); pts.has(c); c = pts.next(c)) {
                            int id = pts.id(c);
                            if (id < 0 || id >= n || !seen.compareAndSet(id, 0, 1)) continue;
                            if (size == buf.length) buf = java.util.Arrays.copyOf(buf, size * 2);
                            buf[size++] = id;
                        }
                    }
                }
                return java.util.Arrays.copyOf(buf, size);
            });
            int total = 0;
            for (int[] p : next) total += p.length;
            frontier = new int[total];
            int k = 0;
            for (int[] p : next) {
                System.arraycopy(p, 0, frontier, k, p.length);
                k += p.length;
            }
        }
        BitSet out = new BitSet(n);
        for (int i = 0; i < n; i++) if (seen.get(i) != 0) out.set(i);
        return out;
    }

    private HolderIndex holderIndex(Set<String> reflectedFields, Set<String> unknownBaseFields) {
        int n = AllocationSite.count();
        ConcurrentHashMap<PointsToSet, Integer> ids = new ConcurrentHashMap<>();
        java.util.concurrent.atomic.AtomicInteger count = new java.util.concurrent.atomic.AtomicInteger();
        int[][] siteSets = new int[n][];
        List<int[]> badParts = LlvmUtil.parallelMapOrdered(ranges(n), scheduler, r -> {
            int[] bad = new int[16];
            int badSize = 0;
            for (int s = r[0]; s < r[1]; s++) {
                FieldCell[] cells = graph.fieldCells(s);
                int[] sets = new int[cells.length];
                int k = 0;
                for (FieldCell cell : cells) {
                    PointsToSet pts = cell.get();
                    if (pts == null || pts.isEmpty()) continue;
                    int id = ids.computeIfAbsent(pts, x -> count.getAndIncrement());
                    sets[k++] = id;
                    if (badHolderField(cell.field(), reflectedFields, unknownBaseFields)) {
                        if (badSize == bad.length) bad = java.util.Arrays.copyOf(bad, badSize * 2);
                        bad[badSize++] = id;
                    }
                }
                siteSets[s] = java.util.Arrays.copyOf(sets, k);
            }
            return java.util.Arrays.copyOf(bad, badSize);
        });
        int total = count.get();
        PointsToSet[] byId = new PointsToSet[total];
        ids.forEach((k, v) -> byId[v] = k);
        ids.clear();
        BitSet badSets = new BitSet(total);
        for (int[] part : badParts) for (int id : part) badSets.set(id);
        int[][] members = new int[total][];
        LlvmUtil.parallelMapOrdered(ranges(total), scheduler, r -> {
            for (int a = r[0]; a < r[1]; a++) {
                members[a] = receiversIn(byId[a]);
                byId[a] = null;
            }
            return Boolean.TRUE;
        });
        AtomicIntegerArray setCount = new AtomicIntegerArray(total);
        LlvmUtil.parallelMapOrdered(ranges(n), scheduler, r -> {
            for (int s = r[0]; s < r[1]; s++) for (int id : siteSets[s]) if (members[id].length > 0) setCount.incrementAndGet(id);
            return Boolean.TRUE;
        });
        int[] setStart = new int[total + 1];
        for (int a = 0; a < total; a++) setStart[a + 1] = setStart[a] + setCount.get(a);
        AtomicIntegerArray setCursor = new AtomicIntegerArray(total);
        for (int a = 0; a < total; a++) setCursor.set(a, setStart[a]);
        int[] setSites = new int[setStart[total]];
        LlvmUtil.parallelMapOrdered(ranges(n), scheduler, r -> {
            for (int s = r[0]; s < r[1]; s++) for (int id : siteSets[s]) if (members[id].length > 0) setSites[setCursor.getAndIncrement(id)] = s;
            return Boolean.TRUE;
        });
        AtomicIntegerArray xCount = new AtomicIntegerArray(n);
        LlvmUtil.parallelMapOrdered(ranges(total), scheduler, r -> {
            for (int a = r[0]; a < r[1]; a++) for (int x : members[a]) xCount.incrementAndGet(x);
            return Boolean.TRUE;
        });
        int[] xStart = new int[n + 1];
        for (int x = 0; x < n; x++) xStart[x + 1] = xStart[x] + xCount.get(x);
        AtomicIntegerArray xCursor = new AtomicIntegerArray(n);
        for (int x = 0; x < n; x++) xCursor.set(x, xStart[x]);
        int[] xSets = new int[xStart[n]];
        LlvmUtil.parallelMapOrdered(ranges(total), scheduler, r -> {
            for (int a = r[0]; a < r[1]; a++) for (int x : members[a]) xSets[xCursor.getAndIncrement(x)] = a;
            return Boolean.TRUE;
        });
        return new HolderIndex(setStart, setSites, xStart, xSets, badSets);
    }

    private boolean badHolderField(String raw, Set<String> reflectedFields, Set<String> unknownBaseFields) {
        if (PointsToGraph.ARRAY_ELEMENT_FIELD.equals(raw) || weakReferent.test(raw)) return true;
        String g = fieldKey.apply(raw);
        if (g == null) return true;
        return reflectedFields.contains(g) || unknownBaseFields.contains(g);
    }

    private BitSet staticHeld() {
        BitSet out = new BitSet();
        for (PointsToSet pts : graph.getStaticFieldPointsToMap().values()) {
            if (pts == null) continue;
            for (int x : receiversIn(pts)) out.set(x);
        }
        return out;
    }

    private int[] receiversIn(PointsToSet pts) {
        int count = 0;
        for (long c = pts.cursor(); pts.has(c); c = pts.next(c)) if (receivers.get(pts.id(c))) count++;
        int[] out = new int[count];
        int k = 0;
        for (long c = pts.cursor(); pts.has(c); c = pts.next(c)) if (receivers.get(pts.id(c))) out[k++] = pts.id(c);
        return out;
    }

    private boolean within(PointsToSet pts, BitSet allowed) {
        if (pts == null || pts.isEmpty()) return false;
        for (long c = pts.cursor(); pts.has(c); c = pts.next(c)) {
            int id = pts.id(c);
            if (id == unknown) return false;
            Type type = AllocationSite.byId(id).getType();
            if (type != null && type.isNull()) continue;
            if (!allowed.get(id)) return false;
        }
        return true;
    }

    private static boolean intersects(PointsToSet pts, BitSet set) {
        for (long c = pts.cursor(); pts.has(c); c = pts.next(c)) if (set.get(pts.id(c))) return true;
        return false;
    }

    private static void addAll(BitSet set, PointsToSet pts) {
        if (pts == null) return;
        for (long c = pts.cursor(); pts.has(c); c = pts.next(c)) set.set(pts.id(c));
    }

    private static List<int[]> ranges(int len) {
        List<int[]> out = new ArrayList<>();
        if (len <= 0) return out;
        int parts = Math.max(1, Math.min(len / 256 + 1, Runtime.getRuntime().availableProcessors() * 8));
        int chunk = (len + parts - 1) / parts;
        for (int s = 0; s < len; s += chunk) out.add(new int[]{s, Math.min(len, s + chunk)});
        return out;
    }
}
