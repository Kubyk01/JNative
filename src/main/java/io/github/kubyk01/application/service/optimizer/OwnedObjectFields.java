package io.github.kubyk01.application.service.optimizer;

import io.github.kubyk01.application.service.analyzer.dependencyresolver.DependencyResolver;
import io.github.kubyk01.application.service.codegen.llvm.LlvmRuntime;
import io.github.kubyk01.domain.analyzer.aliasanalysis.AliasAnalysisResult;
import io.github.kubyk01.domain.analyzer.aliasanalysis.AllocationSite;
import io.github.kubyk01.domain.analyzer.aliasanalysis.FieldCell;
import io.github.kubyk01.domain.analyzer.aliasanalysis.PointsToGraph;
import io.github.kubyk01.domain.analyzer.aliasanalysis.PointsToSet;
import io.github.kubyk01.domain.analyzer.dependencyresolver.ClassNode;
import io.github.kubyk01.domain.analyzer.dependencyresolver.FieldNode;
import io.github.kubyk01.domain.analyzer.dependencyresolver.MethodNode;
import io.github.kubyk01.domain.analyzer.escapeanalysis.EscapeAnalysisResult;
import io.github.kubyk01.domain.analyzer.escapeanalysis.EscapeAnalysisResult.CallShape;
import io.github.kubyk01.domain.analyzer.escapeanalysis.EscapeStatus;
import io.github.kubyk01.domain.analyzer.escapeanalysis.strategies.CallShapeEscapeStrategy;
import io.github.kubyk01.domain.analyzer.lifetime.DestructionPoint;
import io.github.kubyk01.domain.analyzer.lifetime.LifetimeAnalysisResult;
import io.github.kubyk01.domain.analyzer.reflection.ReflectInfo;
import io.github.kubyk01.domain.ir.BasicBlock;
import io.github.kubyk01.domain.ir.CondBranchTerminator;
import io.github.kubyk01.domain.ir.Constant;
import io.github.kubyk01.domain.ir.Function;
import io.github.kubyk01.domain.ir.IndirectBranchTerminator;
import io.github.kubyk01.domain.ir.Instruction;
import io.github.kubyk01.domain.ir.InvokeDynamicInfo;
import io.github.kubyk01.domain.ir.LookupSwitchTerminator;
import io.github.kubyk01.domain.ir.Module;
import io.github.kubyk01.domain.ir.Opcode;
import io.github.kubyk01.domain.ir.Parameter;
import io.github.kubyk01.domain.ir.ResolvedCall;
import io.github.kubyk01.domain.ir.ReturnTerminator;
import io.github.kubyk01.domain.ir.TableSwitchTerminator;
import io.github.kubyk01.domain.ir.Temporary;
import io.github.kubyk01.domain.ir.Terminator;
import io.github.kubyk01.domain.ir.ThrowTerminator;
import io.github.kubyk01.domain.ir.Type;
import io.github.kubyk01.domain.ir.Value;
import io.github.kubyk01.util.LlvmUtil;
import org.objectweb.asm.Handle;
import org.objectweb.asm.Opcodes;
import reactor.core.scheduler.Scheduler;

import java.util.ArrayDeque;
import java.util.ArrayList;
import java.util.BitSet;
import java.util.Collections;
import java.util.HashMap;
import java.util.HashSet;
import java.util.IdentityHashMap;
import java.util.List;
import java.util.Map;
import java.util.Set;
import java.util.TreeSet;

import static io.github.kubyk01.util.LlvmUtil.extractCalleeName;

final class OwnedObjectFields {

    private static final int MAX_ALIASES = 64;
    private static final int MAX_HAZARD_KEYS = 64;
    private static final int MAX_ANCESTORS = 256;
    private static final String ARRAY = PointsToGraph.ARRAY_ELEMENT_FIELD;
    private static final String UNRESOLVED = "?";

    interface Keys {
        String of(String raw);
    }

    interface Classes {
        String of(Type type);
    }

    private final Module module;
    private final DependencyResolver resolver;
    private final AliasAnalysisResult alias;
    private final EscapeAnalysisResult escape;
    private final Keys keys;
    private final Classes classes;
    private final FieldWriteSummary writes;
    private final Scheduler scheduler;

    private final Map<String, List<PointsToSet>> cells = new HashMap<>();
    private final Map<String, List<Integer>> owners = new HashMap<>();
    private final Set<String> unknownKeys = new HashSet<>();
    private final BitSet shared = new BitSet();
    private List<String>[] keysOf;
    private final Map<BasicBlock, BitSet> deaths = new IdentityHashMap<>();
    private final Map<Function, List<DeathAt>> deathsByFunction = new IdentityHashMap<>();

    private final Map<String, BitSet> contents = new HashMap<>();
    private final Map<String, BitSet> ownerBits = new HashMap<>();
    private final Map<String, Set<String>> hazardKeys = new HashMap<>();
    private final Map<String, Boolean> hazardArrays = new HashMap<>();
    private final BitSet candidateSites = new BitSet();
    private final Map<Instruction, Integer> candidateNews = new IdentityHashMap<>();

    private final ReflectInfo reflectInfo;
    private final Map<Instruction, Function> exactTargets = new IdentityHashMap<>();
    private final Set<Function> eligible = Collections.newSetFromMap(new IdentityHashMap<>());
    private final Set<Function> instanceMethods = Collections.newSetFromMap(new IdentityHashMap<>());
    private final Set<Function> ownedReturns = Collections.newSetFromMap(new IdentityHashMap<>());
    private final Map<Function, BitSet> consumedParams = new IdentityHashMap<>();
    private Set<String> ownedKeys = Set.of();

    private record DeathAt(BasicBlock block, int index, Value ref) {}

    private record Source(int block, int index, Value root, int site, Function returnedBy, int param) {}

    private record Flow(List<Instruction> stores, Map<Instruction, BitSet> transfers, List<Integer> returns,
                        Set<Value> aliases, List<Integer> slots, int deaths) {}

    record RegionCall(Function function, Instruction call, Set<Value> aliases) {}

    record RegionPlan(List<RegionCall> calls, Set<Instruction> allocations) {}

    private static final class Verdict {
        final Set<String> keys = new HashSet<>();
        final Set<Function> returns = Collections.newSetFromMap(new IdentityHashMap<>());
        final Map<Function, BitSet> params = new IdentityHashMap<>();

        void param(Function f, int j) {
            params.computeIfAbsent(f, k -> new BitSet()).set(j);
        }

        void merge(Verdict o) {
            keys.addAll(o.keys);
            returns.addAll(o.returns);
            o.params.forEach((f, bits) -> params.computeIfAbsent(f, k -> new BitSet()).or(bits));
        }
    }

    OwnedObjectFields(Module module, DependencyResolver resolver, AliasAnalysisResult alias, EscapeAnalysisResult escape,
                      LifetimeAnalysisResult lifetime, Keys keys, Classes classes,
                      FieldWriteSummary writes, ReflectInfo reflectInfo, Scheduler scheduler) {
        this.module = module;
        this.resolver = resolver;
        this.alias = alias;
        this.escape = escape;
        this.keys = keys;
        this.classes = classes;
        this.writes = writes;
        this.reflectInfo = reflectInfo;
        this.scheduler = scheduler;
        indexGraph();
        indexDeaths(lifetime);
        indexCalls();
    }

    Set<String> candidates(Set<String> excluded, BitSet freed, BitSet captured, BitSet weak) {
        Set<String> out = new TreeSet<>();
        String debug = System.getenv("JN_OWNED_FIELDS_DEBUG");
        for (Map.Entry<String, List<PointsToSet>> e : cells.entrySet()) {
            String key = e.getKey();
            if (ARRAY.equals(key) || key.startsWith(UNRESOLVED)) continue;
            boolean trace = debug != null && key.contains(debug);
            String why = unknownKeys.contains(key) ? "unknown-content" : excluded.contains(key) ? "reflected"
                : !ownableField(key) ? "field" : ownerProblem(key);
            BitSet sites = new BitSet();
            for (PointsToSet pts : e.getValue()) {
                for (long c = pts.cursor(); why == null && pts.has(c); c = pts.next(c)) {
                    int id = pts.id(c);
                    why = siteProblem(id, freed, captured, weak);
                    sites.set(id);
                }
                if (why != null) break;
            }
            if (why == null && sites.isEmpty()) why = "empty";
            if (trace) System.out.println("OwnedFields: " + key + " -> " + (why == null ? "candidate" : why));
            if (why != null) continue;
            contents.put(key, sites);
            out.add(key);
        }
        for (String key : out) {
            BitSet o = new BitSet();
            for (int id : owners.get(key)) o.set(id);
            ownerBits.put(key, o);
            computeHazards(key);
        }
        if (out.isEmpty()) return out;
        seedOwnership();
        settle(out, debug);
        System.out.println("OwnedFields: " + out.size() + " owned field(s), " + ownedReturns.size()
            + " owned-return function(s), " + paramCount() + " consuming parameter(s) of " + eligible.size()
            + " eligible function(s)");
        return out;
    }

    private void settle(Set<String> out, String debug) {
        List<Function> functions = new ArrayList<>();
        for (Function f : module.getFunctions()) {
            if (f.getEntryBlock() != null) functions.add(f);
        }
        ownedKeys = out;
        while (!out.isEmpty()) {
            candidateSites.clear();
            for (String key : out) candidateSites.or(contents.get(key));
            candidateNews.clear();
            for (int id = candidateSites.nextSetBit(0); id >= 0; id = candidateSites.nextSetBit(id + 1)) {
                if (alias.getAllocationSiteToValue().get(AllocationSite.byId(id)) instanceof Temporary t
                        && t.getDefiningInstruction() != null) candidateNews.put(t.getDefiningInstruction(), id);
            }
            Verdict verdict = new Verdict();
            for (Verdict part : LlvmUtil.parallelMapOrdered(functions, scheduler, this::check)) verdict.merge(part);
            if (debug != null) {
                for (String key : verdict.keys) if (key != null && key.contains(debug)) System.out.println("OwnedFields: " + key + " -> rejected by uses");
            }
            int before = out.size() + ownedReturns.size() + paramCount();
            out.removeAll(verdict.keys);
            ownedReturns.removeAll(verdict.returns);
            verdict.params.forEach((f, bits) -> {
                BitSet current = consumedParams.get(f);
                if (current == null) return;
                current.andNot(bits);
                if (current.isEmpty()) consumedParams.remove(f);
            });
            if (out.size() + ownedReturns.size() + paramCount() == before) break;
        }
    }

    RegionPlan regions(Set<String> owned) {
        List<RegionCall> calls = new ArrayList<>();
        Set<Instruction> allocations = Collections.newSetFromMap(new IdentityHashMap<>());
        if (owned.isEmpty()) return new RegionPlan(calls, allocations);
        ownedKeys = owned;
        candidateSites.clear();
        for (String key : owned) candidateSites.or(contents.get(key));
        candidateNews.clear();
        for (int id = candidateSites.nextSetBit(0); id >= 0; id = candidateSites.nextSetBit(id + 1)) {
            if (alias.getAllocationSiteToValue().get(AllocationSite.byId(id)) instanceof Temporary t
                    && t.getDefiningInstruction() != null) candidateNews.put(t.getDefiningInstruction(), id);
        }
        Set<String> mutable = new HashSet<>();
        for (Function f : module.getFunctions()) {
            if (f.getEntryBlock() == null) continue;
            for (BasicBlock block : f.getBlocks()) {
                List<Instruction> insts = block.getInstructions();
                for (int i = 0; i < insts.size(); i++) {
                    Instruction x = insts.get(i);
                    if (x.getOpcode() != Opcode.PUT_FIELD) continue;
                    String raw = rawKey(x);
                    String key = raw == null ? null : keys.of(raw);
                    if (key != null && owned.contains(key) && !firstConstructorStore(f, block, i, key)) mutable.add(key);
                }
            }
        }
        Map<Function, Boolean> local = new IdentityHashMap<>();
        Map<Function, Set<Function>> extents = new IdentityHashMap<>();
        for (Function f : ownedReturns) {
            boolean objectParams = false;
            for (Parameter p : f.getParameters()) if (isObject(p)) objectParams = true;
            if (objectParams || !consumedParams.getOrDefault(f, new BitSet()).isEmpty()) continue;
            Set<Function> extent = Collections.newSetFromMap(new IdentityHashMap<>());
            ArrayDeque<Function> work = new ArrayDeque<>();
            work.add(f);
            extent.add(f);
            boolean pure = true;
            while (pure && !work.isEmpty()) {
                Function g = work.poll();
                if (!local.computeIfAbsent(g, k -> regionLocal(k, owned, mutable))) {
                    pure = false;
                    break;
                }
                for (BasicBlock block : g.getBlocks()) {
                    for (Instruction x : block.getInstructions()) {
                        if (!isCall(x.getOpcode())) continue;
                        Function t = exactTargets.get(x);
                        if (t != null && extent.add(t)) work.add(t);
                    }
                }
            }
            if (pure) extents.put(f, extent);
        }
        if (extents.isEmpty()) return new RegionPlan(calls, allocations);
        Set<Function> inExtent = Collections.newSetFromMap(new IdentityHashMap<>());
        for (Set<Function> e : extents.values()) inExtent.addAll(e);
        Set<Function> used = Collections.newSetFromMap(new IdentityHashMap<>());
        String regionDebug = System.getenv("JN_REGION_DEBUG");
        for (Function m : module.getFunctions()) {
            if (m.getEntryBlock() == null || inExtent.contains(m)) continue;
            Body body = null;
            List<BasicBlock> blocks = m.getBlocks();
            for (int b = 0; b < blocks.size(); b++) {
                List<Instruction> insts = blocks.get(b).getInstructions();
                for (int i = 0; i < insts.size(); i++) {
                    Instruction x = insts.get(i);
                    if (!isCall(x.getOpcode()) || x.getResult() == null) continue;
                    Function t = exactTargets.get(x);
                    if (t == null || !extents.containsKey(t)) continue;
                    if (body == null) body = new Body(m);
                    Flow flow = consume(body, m, new Source(b, i, x.getResult(), -1, t, -1));
                    String why = flow == null ? "not consumed" : !flow.stores().isEmpty() ? "stored"
                        : !flow.transfers().isEmpty() ? "transferred" : !flow.returns().isEmpty() ? "returned"
                        : !slotsExclusive(body, flow.slots(), flow.aliases()) ? "local slot shared"
                        : flow.deaths() == 0 ? "no destruction point"
                        : usedAfterDeath(body, m, flow.aliases(), flow.slots()) ? "used after destruction point" : null;
                    if (regionDebug != null && m.getName().contains(regionDebug)) {
                        System.out.println("RegionDebug: " + m.getName() + " block " + b + " call " + i + " -> "
                            + (why == null ? "region" : why));
                    }
                    if (why != null) continue;
                    calls.add(new RegionCall(m, x, flow.aliases()));
                    used.add(t);
                }
            }
        }
        for (Function f : used) {
            for (Function g : extents.get(f)) {
                for (BasicBlock block : g.getBlocks()) {
                    for (Instruction x : block.getInstructions()) {
                        if (x.getOpcode() == Opcode.NEW && candidateNews.containsKey(x)) allocations.add(x);
                    }
                }
            }
        }
        System.out.println("OwnedFields: " + extents.size() + " region-pure function(s), " + calls.size()
            + " region call(s), " + allocations.size() + " region allocation site(s)");
        return new RegionPlan(calls, allocations);
    }

    private static boolean slotsExclusive(Body body, List<Integer> slots, Set<Value> aliases) {
        for (int slot : slots) {
            for (BasicBlock block : body.blocks) {
                for (Instruction x : block.getInstructions()) {
                    if (x.getOpcode() == Opcode.STORE && x.getLocalIndex() == slot
                            && (x.getOperands().isEmpty() || !aliases.contains(x.getOperands().getFirst()))) return false;
                }
            }
        }
        return true;
    }

    private boolean usedAfterDeath(Body body, Function m, Set<Value> aliases, List<Integer> slots) {
        for (DeathAt d : deathsByFunction.getOrDefault(m, List.of())) {
            if (!aliases.contains(d.ref())) continue;
            Integer db = body.index.get(d.block());
            if (db == null || d.index() < 0) return true;
            for (int slot : slots) {
                if (reaches(body, db, d.index(),
                        (b, i) -> slotAccess(body.at(b, i), slot, Opcode.STORE),
                        (b, i) -> slotAccess(body.at(b, i), slot, Opcode.LOAD))) return true;
            }
            for (Value v : aliases) {
                Instruction def = v instanceof Temporary t ? t.getDefiningInstruction() : null;
                Set<Long> at = positions(body.usesOf(v));
                if (reaches(body, db, d.index(), (b, i) -> def != null && body.at(b, i) == def,
                        (b, i) -> at.contains(pos(b, i)))) return true;
            }
        }
        return false;
    }

    private boolean regionLocal(Function g, Set<String> owned, Set<String> mutable) {
        if (g.getEntryBlock() == null || g.isJniNative()) return false;
        if (!deathsByFunction.getOrDefault(g, List.of()).isEmpty()) return false;
        for (BasicBlock block : g.getBlocks()) {
            if (block.getTerminator() instanceof ThrowTerminator) return false;
            List<Instruction> insts = block.getInstructions();
            for (int i = 0; i < insts.size(); i++) {
                Instruction x = insts.get(i);
                List<Value> ops = x.getOperands();
                switch (x.getOpcode()) {
                    case CALL, VIRTUAL_CALL, INTERFACE_CALL, STATIC_CALL, SPECIAL_CALL -> {
                        if (exactTargets.get(x) == null && !BoxedFieldUnboxer.isPureHelper(extractCalleeName(x))
                                && !(x.getOpcode() == Opcode.SPECIAL_CALL
                                && "java/lang/Object.<init>()V".equals(extractCalleeName(x)))) return false;
                    }
                    case INVOKEDYNAMIC, MONITOR_ENTER, MONITOR_EXIT, NEW_ARRAY, MULTI_NEW_ARRAY, ASTORE, PUT_STATIC, FREE -> {
                        return false;
                    }
                    case GET_STATIC -> {
                        if (x.getResult() != null && isObject(x.getResult())) return false;
                    }
                    case NEW -> {
                        Integer site = candidateNews.get(x);
                        if (site == null || ops.size() >= 3) return false;
                        Type t = AllocationSite.byId(site).getType();
                        if (t == null || t.getClassName() == null
                                || implementsAny(t.getClassName(), "java/lang/Cloneable")) return false;
                    }
                    case PUT_FIELD -> {
                        if (ops.size() < 3) return false;
                        Value v = ops.get(2);
                        if (isNull(v) || !isObject(v)) continue;
                        String raw = rawKey(x);
                        String key = raw == null ? null : keys.of(raw);
                        if (key == null || !owned.contains(key) || mutable.contains(key)
                                || !firstConstructorStore(g, block, i, key)) return false;
                    }
                    default -> { }
                }
            }
        }
        return true;
    }

    private boolean firstConstructorStore(Function f, BasicBlock block, int index, String key) {
        if (block != f.getEntryBlock() || f.getParameters().isEmpty()) return false;
        Instruction store = block.getInstructions().get(index);
        if (store.getOperands().getFirst() != parameter(f, 0)) return false;
        String cls = key.substring(0, key.lastIndexOf('.'));
        ClassNode node = resolver.getClassNode(cls);
        if (node == null || node.getMethods() == null) return false;
        boolean constructor = false;
        for (var m : node.getMethods()) {
            if ("<init>".equals(m.getName())
                    && f.getName().equals(LlvmRuntime.mangleMethod(cls, "<init>", m.getDescriptor()))) constructor = true;
        }
        if (!constructor) return false;
        for (int k = 0; k < index; k++) {
            Instruction x = block.getInstructions().get(k);
            switch (x.getOpcode()) {
                case PUT_FIELD -> {
                    String raw = rawKey(x);
                    if (raw != null && key.equals(keys.of(raw))) return false;
                }
                case SPECIAL_CALL -> {
                    if (!"java/lang/Object.<init>()V".equals(extractCalleeName(x))) return false;
                }
                case STATIC_CALL -> {
                    if (!BoxedFieldUnboxer.isPureHelper(extractCalleeName(x))) return false;
                }
                case CALL, VIRTUAL_CALL, INTERFACE_CALL, INVOKEDYNAMIC, MONITOR_ENTER, MONITOR_EXIT -> {
                    return false;
                }
                default -> { }
            }
        }
        return true;
    }

    private int paramCount() {
        int n = 0;
        for (BitSet bits : consumedParams.values()) n += bits.cardinality();
        return n;
    }

    private void indexCalls() {
        Set<String> handles = new HashSet<>();
        Set<Function> opaque = Collections.newSetFromMap(new IdentityHashMap<>());
        Map<Function, String> declared = new IdentityHashMap<>();
        Map<Function, MethodNode> methods = new IdentityHashMap<>();
        for (Function f : module.getFunctions()) {
            if (f.getEntryBlock() == null) continue;
            for (BasicBlock block : f.getBlocks()) {
                for (Instruction inst : block.getInstructions()) {
                    for (Value op : inst.getOperands()) {
                        if (op instanceof Constant c && c.getValue() instanceof Handle h) handles.add(h.getOwner() + "." + h.getName());
                    }
                    if (inst.getInvokedynamicData() instanceof InvokeDynamicInfo info && info.bootstrapArgs() != null) {
                        for (Object a : info.bootstrapArgs()) {
                            if (a instanceof Handle h) handles.add(h.getOwner() + "." + h.getName());
                        }
                    }
                    if (!isCall(inst.getOpcode())) continue;
                    String callee = extractCalleeName(inst);
                    if (callee == null) continue;
                    int paren = callee.indexOf('(');
                    int dot = paren < 0 ? -1 : callee.lastIndexOf('.', paren);
                    if (dot <= 0) {
                        Function direct = module.getFunction(callee);
                        if (direct != null) opaque.add(direct);
                        continue;
                    }
                    String owner = callee.substring(0, dot);
                    String name = callee.substring(dot + 1, paren);
                    String desc = callee.substring(paren);
                    String[] found = new String[1];
                    MethodNode mn = resolver.findMethodInHierarchy(owner, name, desc, found);
                    if (mn == null) continue;
                    String decl = found[0] != null ? found[0] : owner;
                    Function target = module.getFunction(LlvmRuntime.mangleMethod(decl, name, desc));
                    if (target == null) continue;
                    boolean priv = (mn.getAccess() & Opcodes.ACC_PRIVATE) != 0;
                    boolean exact = switch (inst.getOpcode()) {
                        case STATIC_CALL -> mn.isStatic();
                        case SPECIAL_CALL -> !mn.isStatic();
                        case VIRTUAL_CALL, INTERFACE_CALL -> priv && !mn.isStatic();
                        default -> false;
                    };
                    if (!exact) {
                        opaque.add(target);
                        continue;
                    }
                    exactTargets.put(inst, target);
                    declared.put(target, decl + "." + name);
                    methods.put(target, mn);
                }
            }
        }
        boolean known = reflectInfo != null && reflectInfo.isTargetsKnown();
        for (Map.Entry<Function, String> e : declared.entrySet()) {
            Function f = e.getKey();
            MethodNode mn = methods.get(f);
            String key = e.getValue();
            String decl = key.substring(0, key.lastIndexOf('.'));
            boolean init = "<init>".equals(mn.getName());
            boolean shape = mn.isStatic() || init || (mn.getAccess() & Opcodes.ACC_PRIVATE) != 0;
            if (!shape || mn.isNative() || mn.isAbstract() || f.isJniNative() || f.getEntryBlock() == null) continue;
            if (opaque.contains(f) || handles.contains(key) || LlvmUtil.isSystemClassName(decl)) continue;
            if (!known || reflectivelyTargeted(decl, mn.getName())) continue;
            eligible.add(f);
            if (!mn.isStatic()) instanceMethods.add(f);
        }
    }

    private boolean reflectivelyTargeted(String decl, String name) {
        Set<String> targeted = reflectInfo.getTargetedMethods();
        if (targeted.contains(decl + "." + name)) return true;
        for (String sub : resolver.getSubclasses(decl)) {
            if (targeted.contains(sub + "." + name)) return true;
        }
        return false;
    }

    private void seedOwnership() {
        for (Function f : eligible) {
            if (isObjectType(f.getReturnType())) ownedReturns.add(f);
            BitSet bits = new BitSet();
            for (Parameter p : f.getParameters()) {
                if (instanceMethods.contains(f) && p.getOrdinal() == 0) continue;
                if (isObjectType(p.getType())) bits.set(p.getOrdinal());
            }
            if (!bits.isEmpty()) consumedParams.put(f, bits);
        }
    }

    private static boolean isObjectType(Type t) {
        return t != null && t.isReference() && !t.isArray() && !t.isNull() && !t.isUnknown();
    }

    private static Parameter parameter(Function f, int ordinal) {
        for (Parameter p : f.getParameters()) if (p.getOrdinal() == ordinal) return p;
        return null;
    }

    BitSet sites(Set<String> owned) {
        BitSet out = new BitSet();
        for (String key : owned) out.or(contents.get(key));
        return out;
    }

    Set<String> retainUncounted(Set<String> owned, Set<String> counted) {
        Set<String> out = new TreeSet<>();
        for (String key : owned) {
            if (uncounted(contents.get(key), counted) && uncounted(ownerBits.get(key), counted)) out.add(key);
        }
        if (out.size() != owned.size()) settle(out, System.getenv("JN_OWNED_FIELDS_DEBUG"));
        return out;
    }

    private boolean uncounted(BitSet sites, Set<String> counted) {
        for (int id = sites.nextSetBit(0); id >= 0; id = sites.nextSetBit(id + 1)) {
            Type t = AllocationSite.byId(id).getType();
            String cls = t == null || !t.isReference() || t.isArray() ? null : t.getClassName();
            if (cls == null || counted.contains(cls)) return false;
        }
        return true;
    }

    private void indexGraph() {
        PointsToGraph graph = alias.getGraph();
        int n = AllocationSite.count();
        Map<String, Set<PointsToSet>> seen = new HashMap<>();
        for (int src = 0; src < n; src++) {
            FieldCell[] fieldCells = graph.fieldCells(src);
            if (fieldCells == null) continue;
            for (FieldCell cell : fieldCells) {
                PointsToSet pts = cell.get();
                if (pts == null || pts.isEmpty()) continue;
                String key = label(cell.field());
                owners.computeIfAbsent(key, k -> new ArrayList<>()).add(src);
                if (pts.containsUnknown()) unknownKeys.add(key);
                if (seen.computeIfAbsent(key, k -> Collections.newSetFromMap(new IdentityHashMap<>())).add(pts)) {
                    cells.computeIfAbsent(key, k -> new ArrayList<>()).add(pts);
                }
            }
        }
        @SuppressWarnings("unchecked")
        List<String>[] byKey = new List[n];
        keysOf = byKey;
        for (Map.Entry<String, List<PointsToSet>> e : cells.entrySet()) {
            String key = e.getKey();
            for (PointsToSet pts : e.getValue()) {
                for (long c = pts.cursor(); pts.has(c); c = pts.next(c)) {
                    int id = pts.id(c);
                    if (id < 0 || id >= n) continue;
                    if (keysOf[id] == null) keysOf[id] = new ArrayList<>(1);
                    if (!keysOf[id].contains(key)) keysOf[id].add(key);
                }
            }
        }
        for (PointsToSet pts : graph.getStaticFieldPointsToMap().values()) {
            for (long c = pts.cursor(); pts.has(c); c = pts.next(c)) shared.set(pts.id(c));
        }
    }

    private String label(String raw) {
        if (ARRAY.equals(raw)) return ARRAY;
        String key = raw == null ? null : keys.of(raw);
        return key == null ? UNRESOLVED + raw : key;
    }

    private void indexDeaths(LifetimeAnalysisResult lifetime) {
        Map<BasicBlock, Function> owner = new IdentityHashMap<>();
        for (Function f : module.getFunctions()) {
            for (BasicBlock b : f.getBlocks()) owner.put(b, f);
        }
        for (Set<DestructionPoint> points : lifetime.getDestructionPoints().values()) {
            for (DestructionPoint dp : points) {
                BasicBlock b = dp.getBlock();
                if (b == null) continue;
                List<Instruction> insts = b.getInstructions();
                BitSet at = deaths.computeIfAbsent(b, k -> new BitSet());
                Instruction before = dp.getBeforeInstruction();
                int idx = before == null ? insts.size() : insts.indexOf(before);
                if (idx < 0) at.set(0, insts.size() + 1);
                else at.set(idx);
                Function f = owner.get(b);
                if (f != null && dp.getObjectRef() != null) {
                    deathsByFunction.computeIfAbsent(f, k -> new ArrayList<>()).add(new DeathAt(b, idx, dp.getObjectRef()));
                }
            }
        }
    }

    private boolean ownableField(String key) {
        int dot = key.lastIndexOf('.');
        if (dot <= 0) return false;
        FieldNode f = resolver.getField(key.substring(0, dot), key.substring(dot + 1));
        if (f == null || (f.getAccess() & (Opcodes.ACC_STATIC | Opcodes.ACC_VOLATILE)) != 0) return false;
        String d = f.getDescriptor();
        return d != null && d.startsWith("L");
    }

    private String ownerProblem(String key) {
        List<Integer> list = owners.get(key);
        if (list == null || list.isEmpty()) return "no-owner";
        for (int id : list) {
            if (id == AllocationSite.UNKNOWN.getId()) return "owner-unknown";
            AllocationSite site = AllocationSite.byId(id);
            Type t = site.getType();
            if (t == null || !t.isReference() || t.isArray() || t.isUnknown() || t.getClassName() == null) return "owner-type " + site;
            if (implementsAny(t.getClassName(), "java/lang/Cloneable", "java/io/Serializable")) return "owner-cloneable " + site;
            EscapeStatus status = escape.getSiteStatus(site);
            if (status == EscapeStatus.STACK) {
                if (!(alias.getAllocationSiteToValue().get(site) instanceof Temporary v)
                        || v.getDefiningInstruction() == null || v.getDefiningInstruction().getParent() == null
                        || inCycle(v.getDefiningInstruction().getParent())) return "owner-stack-loop " + site;
            } else if (status != EscapeStatus.HEAP && status != EscapeStatus.RETURN) {
                return "owner-" + status + " " + site;
            }
        }
        return null;
    }

    private String siteProblem(int id, BitSet freed, BitSet captured, BitSet weak) {
        if (id == AllocationSite.UNKNOWN.getId()) return "site-unknown";
        AllocationSite site = AllocationSite.byId(id);
        if (shared.get(id)) return "site-static " + site;
        if (freed.get(id)) return "site-freed " + site;
        if (captured.get(id)) return "site-captured " + site;
        if (weak.get(id)) return "site-weak " + site;
        Type t = site.getType();
        if (t == null || !t.isReference() || t.isArray() || t.isUnknown() || t.isNull() || classes.of(t) == null) return "site-type " + site;
        EscapeStatus status = escape.getSiteStatus(site);
        if (status != EscapeStatus.HEAP && status != EscapeStatus.RETURN) return "site-" + status + " " + site;
        return alias.getAllocationSiteToValue().get(site) instanceof Temporary v
            && v.getDefiningInstruction() != null && v.getDefiningInstruction().getOpcode() == Opcode.NEW
            ? null : "site-not-new " + site;
    }

    private boolean implementsAny(String cls, String... interfaces) {
        ArrayDeque<String> work = new ArrayDeque<>();
        Set<String> seen = new HashSet<>();
        work.add(cls);
        while (!work.isEmpty()) {
            String c = work.poll();
            if (!seen.add(c)) continue;
            for (String i : interfaces) if (i.equals(c)) return true;
            ClassNode node = resolver.getClassNode(c);
            if (node == null) continue;
            if (node.getSuperName() != null) work.add(node.getSuperName());
            if (node.getInterfaces() != null) work.addAll(node.getInterfaces());
        }
        return false;
    }

    private static boolean inCycle(BasicBlock start) {
        Set<BasicBlock> seen = Collections.newSetFromMap(new IdentityHashMap<>());
        ArrayDeque<BasicBlock> work = new ArrayDeque<>();
        addSuccessors(start, work);
        while (!work.isEmpty()) {
            BasicBlock b = work.poll();
            if (b == start) return true;
            if (seen.add(b)) addSuccessors(b, work);
        }
        return false;
    }

    private static void addSuccessors(BasicBlock b, ArrayDeque<BasicBlock> work) {
        work.addAll(b.getSuccessors());
        work.addAll(b.getExceptionalSuccessors());
    }

    private void computeHazards(String key) {
        Set<String> out = new HashSet<>();
        out.add(key);
        boolean arrays = false;
        boolean all = false;
        BitSet seen = new BitSet();
        int visited = 0;
        ArrayDeque<Integer> work = new ArrayDeque<>();
        for (int o : owners.get(key)) {
            if (!seen.get(o)) {
                seen.set(o);
                work.add(o);
            }
        }
        while (!work.isEmpty()) {
            int x = work.poll();
            if (++visited > MAX_ANCESTORS || shared.get(x)) {
                all = true;
                break;
            }
            List<String> ks = x < keysOf.length ? keysOf[x] : null;
            if (ks == null) continue;
            for (String k : ks) {
                if (k.startsWith(UNRESOLVED)) {
                    all = true;
                    break;
                }
                if (ARRAY.equals(k)) arrays = true;
                else out.add(k);
                if (out.size() > MAX_HAZARD_KEYS) {
                    all = true;
                    break;
                }
                for (int o : owners.getOrDefault(k, List.of())) {
                    if (!seen.get(o)) {
                        seen.set(o);
                        work.add(o);
                    }
                }
            }
            if (all) break;
        }
        hazardKeys.put(key, all ? null : out);
        hazardArrays.put(key, all || arrays);
    }

    private static final class Body {
        final Function function;
        final List<BasicBlock> blocks;
        final Map<BasicBlock, Integer> index = new IdentityHashMap<>();
        final Map<Value, List<long[]>> uses = new IdentityHashMap<>();
        final Map<Integer, List<Instruction>> loads = new HashMap<>();
        final int[][] next;
        final int[][] exceptional;

        Body(Function function) {
            this.function = function;
            this.blocks = function.getBlocks();
            for (int b = 0; b < blocks.size(); b++) index.put(blocks.get(b), b);
            next = new int[blocks.size()][];
            exceptional = new int[blocks.size()][];
            for (int b = 0; b < blocks.size(); b++) {
                BasicBlock block = blocks.get(b);
                next[b] = indexes(block.getSuccessors());
                exceptional[b] = indexes(block.getExceptionalSuccessors());
                List<Instruction> insts = block.getInstructions();
                for (int i = 0; i < insts.size(); i++) {
                    Instruction inst = insts.get(i);
                    for (Value op : inst.getOperands()) {
                        if (op instanceof Temporary || op instanceof Parameter) {
                            uses.computeIfAbsent(op, k -> new ArrayList<>()).add(new long[]{b, i});
                        }
                    }
                    if (inst.getOpcode() == Opcode.LOAD && inst.getLocalIndex() >= 0) {
                        loads.computeIfAbsent(inst.getLocalIndex(), k -> new ArrayList<>()).add(inst);
                    }
                }
                Terminator term = block.getTerminator();
                if (term == null) continue;
                for (Value op : terminatorOperands(term)) {
                    if (op instanceof Temporary || op instanceof Parameter) {
                        uses.computeIfAbsent(op, k -> new ArrayList<>()).add(new long[]{b, insts.size()});
                    }
                }
            }
        }

        private int[] indexes(List<BasicBlock> list) {
            int[] out = new int[list.size()];
            int n = 0;
            for (BasicBlock s : list) {
                Integer i = index.get(s);
                if (i != null) out[n++] = i;
            }
            return n == out.length ? out : java.util.Arrays.copyOf(out, n);
        }

        Instruction at(int b, int i) {
            List<Instruction> insts = blocks.get(b).getInstructions();
            return i < insts.size() ? insts.get(i) : null;
        }

        int size(int b) {
            return blocks.get(b).getInstructions().size();
        }

        List<long[]> usesOf(Value v) {
            return uses.getOrDefault(v, List.of());
        }
    }

    private static List<Value> terminatorOperands(Terminator term) {
        List<Value> out = new ArrayList<>();
        if (term instanceof ReturnTerminator rt) {
            if (rt.getValue() != null) out.add(rt.getValue());
        } else if (term instanceof ThrowTerminator tt) {
            if (tt.getException() != null) out.add(tt.getException());
        } else if (term instanceof CondBranchTerminator cbt) {
            if (cbt.getCondition() != null) out.add(cbt.getCondition());
        } else if (term instanceof LookupSwitchTerminator lst) {
            if (lst.getKey() != null) out.add(lst.getKey());
        } else if (term instanceof TableSwitchTerminator tst) {
            if (tst.getKey() != null) out.add(tst.getKey());
        } else if (term instanceof IndirectBranchTerminator ibt) {
            if (ibt.getTargetBlock() != null) out.add(ibt.getTargetBlock());
        }
        return out;
    }

    private interface Position {
        boolean test(int block, int index);
    }

    private static boolean reaches(Body body, int b0, int i0, Position stop, Position hit) {
        boolean[] entered = new boolean[body.blocks.size()];
        ArrayDeque<int[]> work = new ArrayDeque<>();
        work.add(new int[]{b0, i0});
        while (!work.isEmpty()) {
            int[] w = work.poll();
            int b = w[0];
            int size = body.size(b);
            boolean through = true;
            for (int i = w[1]; i <= size; i++) {
                if (hit.test(b, i)) return true;
                if (stop.test(b, i)) {
                    through = false;
                    break;
                }
            }
            for (int s : body.exceptional[b]) {
                if (!entered[s]) {
                    entered[s] = true;
                    work.add(new int[]{s, 0});
                }
            }
            if (!through) continue;
            for (int s : body.next[b]) {
                if (!entered[s]) {
                    entered[s] = true;
                    work.add(new int[]{s, 0});
                }
            }
        }
        return false;
    }

    private Verdict check(Function g) {
        Verdict verdict = new Verdict();
        Body body = null;
        List<Source> sources = new ArrayList<>();
        List<Instruction> stores = new ArrayList<>();
        List<Instruction> transfersOut = new ArrayList<>();
        List<BasicBlock> blocks = g.getBlocks();
        for (int b = 0; b < blocks.size(); b++) {
            List<Instruction> insts = blocks.get(b).getInstructions();
            for (int i = 0; i < insts.size(); i++) {
                Instruction inst = insts.get(i);
                Opcode op = inst.getOpcode();
                if (op == Opcode.PUT_FIELD || op == Opcode.GET_FIELD) {
                    String raw = rawKey(inst);
                    if (raw == null) {
                        rejectOffsetAccess(inst, ownedKeys, verdict.keys);
                        continue;
                    }
                    String key = keys.of(raw);
                    if (key == null || !ownedKeys.contains(key)) continue;
                    if (op == Opcode.PUT_FIELD) {
                        if (inst.getOperands().size() < 3) verdict.keys.add(key);
                        else if (!isNull(inst.getOperands().get(2))) stores.add(inst);
                        continue;
                    }
                    if (body == null) body = new Body(g);
                    if (!borrowed(body, b, i, inst, key)) verdict.keys.add(key);
                } else if (op == Opcode.NEW) {
                    Integer site = candidateNews.get(inst);
                    if (site == null) continue;
                    if (inst.getResult() == null) {
                        List<String> ks = keysOf[site];
                        if (ks != null) for (String k : ks) if (ownedKeys.contains(k)) verdict.keys.add(k);
                    } else {
                        sources.add(new Source(b, i, inst.getResult(), site, null, -1));
                    }
                } else if (isCall(op)) {
                    Function target = exactTargets.get(inst);
                    if (target == null) continue;
                    if (ownedReturns.contains(target)) {
                        if (inst.getResult() == null) verdict.returns.add(target);
                        else sources.add(new Source(b, i, inst.getResult(), -1, target, -1));
                    }
                    if (consumedParams.containsKey(target)) transfersOut.add(inst);
                }
            }
        }
        BitSet own = consumedParams.get(g);
        if (own != null) {
            for (int j = own.nextSetBit(0); j >= 0; j = own.nextSetBit(j + 1)) {
                Parameter p = parameter(g, j);
                if (p == null) verdict.param(g, j);
                else sources.add(new Source(-1, -1, p, -1, null, j));
            }
        }
        if (sources.isEmpty() && stores.isEmpty() && transfersOut.isEmpty() && !ownedReturns.contains(g)) return verdict;
        if (body == null) body = new Body(g);
        Set<Instruction> validStores = Collections.newSetFromMap(new IdentityHashMap<>());
        Map<Instruction, BitSet> validTransfers = new IdentityHashMap<>();
        Set<Integer> validReturns = new HashSet<>();
        for (Source s : sources) {
            Flow flow = consume(body, g, s);
            if (flow == null) {
                reject(s, g, verdict);
                continue;
            }
            validStores.addAll(flow.stores());
            validReturns.addAll(flow.returns());
            flow.transfers().forEach((call, bits) -> validTransfers.computeIfAbsent(call, k -> new BitSet()).or(bits));
        }
        for (Instruction st : stores) {
            if (!validStores.contains(st)) verdict.keys.add(keys.of(rawKey(st)));
        }
        if (ownedReturns.contains(g)) {
            for (int b = 0; b < blocks.size(); b++) {
                if (blocks.get(b).getTerminator() instanceof ReturnTerminator rt && rt.getValue() != null
                        && !isNull(rt.getValue()) && !validReturns.contains(b)) {
                    verdict.returns.add(g);
                    break;
                }
            }
        }
        for (Instruction call : transfersOut) {
            Function target = exactTargets.get(call);
            BitSet bits = consumedParams.get(target);
            BitSet ok = validTransfers.get(call);
            int argc = argCount(call);
            for (int j = bits.nextSetBit(0); j >= 0; j = bits.nextSetBit(j + 1)) {
                if (j >= argc) {
                    verdict.param(target, j);
                    continue;
                }
                if (isNull(arg(call, j))) continue;
                if (ok == null || !ok.get(j)) verdict.param(target, j);
            }
        }
        return verdict;
    }

    private void reject(Source s, Function g, Verdict verdict) {
        if (s.site() >= 0) {
            List<String> ks = keysOf[s.site()];
            if (ks != null) {
                for (String k : ks) if (ownedKeys.contains(k)) verdict.keys.add(k);
            }
        }
        if (s.returnedBy() != null) verdict.returns.add(s.returnedBy());
        if (s.param() >= 0) verdict.param(g, s.param());
    }

    private Flow consume(Body body, Function g, Source s) {
        List<Value> temps = new ArrayList<>();
        List<Integer> slots = new ArrayList<>();
        List<long[]> ends = new ArrayList<>();
        List<Instruction> stores = new ArrayList<>();
        Map<Instruction, BitSet> transfers = new IdentityHashMap<>();
        List<Integer> returns = new ArrayList<>();
        temps.add(s.root());
        if (s.root() instanceof Parameter p && !parameterAliases(body, p, temps)) return null;
        for (int a = 0; a < temps.size(); a++) {
            Value v = temps.get(a);
            for (long[] u : body.usesOf(v)) {
                int b = (int) u[0];
                int i = (int) u[1];
                if (i == body.size(b)) {
                    if (!(body.blocks.get(b).getTerminator() instanceof ReturnTerminator rt)
                            || rt.getValue() != v || !ownedReturns.contains(g)) return null;
                    ends.add(u);
                    returns.add(b);
                    continue;
                }
                Instruction x = body.at(b, i);
                if (x == null) return null;
                List<Value> ops = x.getOperands();
                switch (x.getOpcode()) {
                    case CAST, CHECKCAST -> {
                        if (x.getResult() != null && !temps.contains(x.getResult())) temps.add(x.getResult());
                    }
                    case GET_FIELD, ARRAYLENGTH, INSTANCEOF -> {
                        if (ops.getFirst() != v) return null;
                    }
                    case EQ, NE -> { }
                    case PUT_FIELD -> {
                        if (ops.size() < 3) return null;
                        if (ops.get(2) == v) {
                            String raw = rawKey(x);
                            String key = raw == null ? null : keys.of(raw);
                            if (ops.getFirst() == v || key == null || !ownedKeys.contains(key)) return null;
                            stores.add(x);
                            ends.add(u);
                        } else if (ops.getFirst() != v) {
                            return null;
                        }
                    }
                    case CALL, VIRTUAL_CALL, INTERFACE_CALL, STATIC_CALL, SPECIAL_CALL -> {
                        int j = transferIndex(x, v);
                        if (j == -2) return null;
                        if (j >= 0) {
                            transfers.computeIfAbsent(x, k -> new BitSet()).set(j);
                            ends.add(u);
                        } else if (!callBorrows(x, v, temps)) {
                            return null;
                        }
                    }
                    case STORE -> {
                        int slot = x.getLocalIndex();
                        if (slot < 0 || ops.isEmpty() || ops.getFirst() != v) return null;
                        if (x.getResult() != null && !temps.contains(x.getResult())) temps.add(x.getResult());
                        if (!slots.contains(slot)) {
                            slots.add(slot);
                            for (Instruction load : body.loads.getOrDefault(slot, List.of())) {
                                if (load.getResult() == null) return null;
                                if (!temps.contains(load.getResult())) temps.add(load.getResult());
                            }
                        }
                    }
                    case INVOKEDYNAMIC -> {
                        if (!CallShapeEscapeStrategy.concatReadsOnly(x, v)) return null;
                    }
                    default -> {
                        return null;
                    }
                }
                if (temps.size() + slots.size() > MAX_ALIASES) return null;
            }
        }
        Set<Value> aliases = Collections.newSetFromMap(new IdentityHashMap<>());
        aliases.addAll(temps);
        List<DeathAt> dead = new ArrayList<>();
        for (DeathAt d : deathsByFunction.getOrDefault(g, List.of())) {
            if (aliases.contains(d.ref())) dead.add(d);
        }
        if (!endsOnEveryPath(body, s, ends, dead)) return null;
        for (long[] e : ends) {
            int eb = (int) e[0];
            int ei = (int) e[1];
            if (ei == body.size(eb)) continue;
            int seen = 0;
            for (Value op : body.at(eb, ei).getOperands()) if (aliases.contains(op)) seen++;
            if (seen != 1) return null;
            for (Value v : temps) {
                Instruction def = v instanceof Temporary t ? t.getDefiningInstruction() : null;
                Set<Long> at = positions(body.usesOf(v));
                Set<Integer> wholeBlocks = new HashSet<>();
                for (DeathAt d : dead) {
                    if (d.ref() != v) continue;
                    Integer db = body.index.get(d.block());
                    if (db == null) continue;
                    if (d.index() < 0) wholeBlocks.add(db);
                    else at.add(pos(db, d.index()));
                }
                if (reaches(body, eb, ei + 1, (b, i) -> def != null && body.at(b, i) == def,
                        (b, i) -> at.contains(pos(b, i)) || wholeBlocks.contains(b))) return null;
            }
            for (int slot : slots) {
                if (reaches(body, eb, ei + 1,
                        (b, i) -> slotAccess(body.at(b, i), slot, Opcode.STORE),
                        (b, i) -> slotAccess(body.at(b, i), slot, Opcode.LOAD))) return null;
            }
        }
        return new Flow(stores, transfers, returns, aliases, slots, dead.size());
    }

    private static boolean parameterAliases(Body body, Parameter p, List<Value> temps) {
        int slot = p.getIndex();
        for (BasicBlock block : body.blocks) {
            for (Instruction x : block.getInstructions()) {
                if (x.getOpcode() == Opcode.STORE && x.getLocalIndex() == slot) return false;
            }
        }
        for (Instruction load : body.loads.getOrDefault(slot, List.of())) {
            if (load.getResult() == null) return false;
            if (!temps.contains(load.getResult())) temps.add(load.getResult());
        }
        return true;
    }

    private int transferIndex(Instruction call, Value v) {
        Function target = exactTargets.get(call);
        BitSet bits = target == null ? null : consumedParams.get(target);
        if (bits == null) return -1;
        int argc = argCount(call);
        int found = -1;
        int count = 0;
        boolean consuming = false;
        for (int j = 0; j < argc; j++) {
            if (arg(call, j) != v) continue;
            count++;
            if (bits.get(j)) {
                consuming = true;
                found = j;
            }
        }
        if (!consuming) return -1;
        return count == 1 ? found : -2;
    }

    private static boolean endsOnEveryPath(Body body, Source s, List<long[]> ends, List<DeathAt> dead) {
        Set<Long> stops = positions(ends);
        for (DeathAt d : dead) {
            Integer db = body.index.get(d.block());
            if (db != null && d.index() >= 0) stops.add(pos(db, d.index()));
        }
        Instruction def = s.root() instanceof Temporary t ? t.getDefiningInstruction() : null;
        int startBlock;
        int startIndex;
        if (s.param() >= 0) {
            Integer entry = body.index.get(body.function.getEntryBlock());
            if (entry == null) return false;
            startBlock = entry;
            startIndex = 0;
        } else {
            startBlock = s.block();
            startIndex = s.index() + 1;
        }
        boolean[] entered = new boolean[body.blocks.size()];
        ArrayDeque<int[]> work = new ArrayDeque<>();
        work.add(new int[]{startBlock, startIndex});
        while (!work.isEmpty()) {
            int[] w = work.poll();
            int b = w[0];
            int size = body.size(b);
            boolean done = false;
            for (int i = w[1]; i <= size; i++) {
                if (stops.contains(pos(b, i))) {
                    done = true;
                    break;
                }
                if (i < size && def != null && body.at(b, i) == def) return false;
            }
            if (done) continue;
            if (body.next[b].length == 0) {
                if (body.blocks.get(b).getTerminator() instanceof ThrowTerminator) continue;
                return false;
            }
            for (int n : body.next[b]) {
                if (!entered[n]) {
                    entered[n] = true;
                    work.add(new int[]{n, 0});
                }
            }
        }
        return true;
    }
    private void rejectOffsetAccess(Instruction inst, Set<String> owned, Set<String> rejected) {
        if (inst.getOperands().isEmpty()) return;
        PointsToSet base = alias.getPointsTo(inst.getOperands().getFirst());
        if (base == null || base.isEmpty()) return;
        for (String key : owned) {
            BitSet o = ownerBits.get(key);
            for (long c = base.cursor(); base.has(c); c = base.next(c)) {
                if (o.get(base.id(c))) {
                    rejected.add(key);
                    break;
                }
            }
        }
    }

    private static String rawKey(Instruction inst) {
        if (inst.getOperands().size() < 2) return null;
        return inst.getOperands().get(1) instanceof Constant c && c.getType().isReference() && c.getValue() != null
            ? c.getValue().toString() : null;
    }

    private static boolean isNull(Value v) {
        return v instanceof Constant c && c.getValue() == null;
    }

    private static boolean isObject(Value v) {
        Type t = v == null ? null : v.getType();
        return t != null && (t.isReference() || t.isArray()) && !t.isNull();
    }

    private static boolean isCall(Opcode op) {
        return op == Opcode.CALL || op == Opcode.VIRTUAL_CALL || op == Opcode.INTERFACE_CALL
            || op == Opcode.STATIC_CALL || op == Opcode.SPECIAL_CALL;
    }

    private static int argCount(Instruction inst) {
        int n = inst.getOperands().size();
        return switch (inst.getOpcode()) {
            case VIRTUAL_CALL, INTERFACE_CALL, SPECIAL_CALL -> n == 0 ? 0 : (n >= 2 ? n - 1 : 1);
            default -> Math.max(0, n - 1);
        };
    }

    private static Value arg(Instruction inst, int j) {
        List<Value> ops = inst.getOperands();
        return switch (inst.getOpcode()) {
            case VIRTUAL_CALL, INTERFACE_CALL, SPECIAL_CALL -> j == 0 ? ops.getFirst() : ops.get(j + 1);
            default -> ops.get(j + 1);
        };
    }

    private boolean callBorrows(Instruction call, Value v, List<Value> aliases) {
        CallShape shape = escape.getCallShape(call, extractCalleeName(call));
        if (shape == null) return false;
        int argc = argCount(call);
        for (int j = 0; j < argc; j++) {
            if (arg(call, j) != v) continue;
            if (CallShape.has(shape.retainedArgs(), j)) return false;
            Value r = call.getResult();
            if (CallShape.has(shape.returnedArgs(), j) && isObject(r) && !aliases.contains(r)) aliases.add(r);
        }
        return true;
    }

    private static boolean slotAccess(Instruction x, int slot, Opcode op) {
        return x != null && x.getOpcode() == op && x.getLocalIndex() == slot;
    }

    private static long pos(int b, int i) {
        return ((long) b << 32) | (i & 0xffffffffL);
    }

    private static Set<Long> positions(List<long[]> uses) {
        Set<Long> out = new HashSet<>();
        for (long[] u : uses) out.add(pos((int) u[0], (int) u[1]));
        return out;
    }

    private boolean borrowed(Body body, int b, int i, Instruction root, String key) {
        List<Value> temps = new ArrayList<>();
        if (root.getResult() == null) return true;
        temps.add(root.getResult());
        int last = i;
        for (int a = 0; a < temps.size(); a++) {
            Value v = temps.get(a);
            for (long[] u : body.usesOf(v)) {
                int ub = (int) u[0];
                int ui = (int) u[1];
                if (ub != b || ui <= i || ui >= body.size(b)) return false;
                Instruction x = body.at(ub, ui);
                List<Value> ops = x.getOperands();
                switch (x.getOpcode()) {
                    case CAST, CHECKCAST -> {
                        if (x.getResult() != null && !temps.contains(x.getResult())) temps.add(x.getResult());
                    }
                    case GET_FIELD, ARRAYLENGTH, INSTANCEOF, ALOAD -> {
                        if (ops.getFirst() != v) return false;
                    }
                    case EQ, NE -> { }
                    case PUT_FIELD -> {
                        if (ops.size() < 3 || ops.getFirst() != v || ops.get(2) == v) return false;
                    }
                    case CALL, VIRTUAL_CALL, INTERFACE_CALL, STATIC_CALL, SPECIAL_CALL -> {
                        if (!callBorrows(x, v, temps)) return false;
                    }
                    default -> {
                        return false;
                    }
                }
                if (temps.size() > MAX_ALIASES) return false;
                last = Math.max(last, ui);
            }
        }
        for (DeathAt d : deathsByFunction.getOrDefault(body.function, List.of())) {
            if (temps.contains(d.ref())) return false;
        }
        if (last == i) return true;
        BitSet dead = deaths.get(body.blocks.get(b));
        if (dead != null) {
            int d = dead.nextSetBit(i + 1);
            if (d >= 0 && d <= last) return false;
        }
        Set<String> hazard = hazardKeys.get(key);
        boolean arrays = hazardArrays.get(key);
        for (int k = i + 1; k <= last; k++) {
            Instruction x = body.at(b, k);
            List<Value> ops = x.getOperands();
            switch (x.getOpcode()) {
                case PUT_FIELD -> {
                    if (ops.size() >= 3 && ops.get(2) != null && ops.get(2).getType() != null
                            && ops.get(2).getType().isPrimitive()) continue;
                    String raw = rawKey(x);
                    String fk = raw == null ? null : keys.of(raw);
                    if (fk == null || hazard == null || hazard.contains(fk)) return false;
                }
                case ASTORE -> {
                    if (arrays && (ops.size() < 3 || ops.get(2) == null || ops.get(2).getType() == null
                            || !ops.get(2).getType().isPrimitive())) return false;
                }
                case CALL, VIRTUAL_CALL, INTERFACE_CALL, STATIC_CALL, SPECIAL_CALL -> {
                    if (writes.mayWriteAny(x, hazard, arrays)) return false;
                }
                case INVOKEDYNAMIC -> {
                    if (!pureIndy(x)) return false;
                }
                case MONITOR_ENTER, MONITOR_EXIT, FREE -> {
                    return false;
                }
                default -> { }
            }
        }
        return true;
    }

    private static boolean pureIndy(Instruction x) {
        if (LlvmUtil.isLambdaCreation(x)) return true;
        if (!(x.getInvokedynamicData() instanceof InvokeDynamicInfo info)) return false;
        ResolvedCall call = info.resolvedCall();
        if (call == null || call.getType() != ResolvedCall.Type.CONCAT) return false;
        for (Value v : x.getOperands()) {
            if (!(v instanceof Constant) && isObject(v) && !"java/lang/String".equals(v.getType().getClassName())) return false;
        }
        return true;
    }
}
