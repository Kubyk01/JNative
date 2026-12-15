package io.github.kubyk01.application.service.optimizer;

import io.github.kubyk01.application.service.analyzer.dependencyresolver.DependencyResolver;
import io.github.kubyk01.domain.analyzer.aliasanalysis.AliasAnalysisResult;
import io.github.kubyk01.domain.analyzer.aliasanalysis.AllocationSite;
import io.github.kubyk01.domain.analyzer.aliasanalysis.FieldCell;
import io.github.kubyk01.domain.analyzer.aliasanalysis.PointsToGraph;
import io.github.kubyk01.domain.analyzer.aliasanalysis.PointsToSet;
import io.github.kubyk01.domain.analyzer.dependencyresolver.ClassNode;
import io.github.kubyk01.domain.analyzer.dependencyresolver.FieldNode;
import io.github.kubyk01.domain.analyzer.escapeanalysis.EscapeAnalysisResult;
import io.github.kubyk01.domain.analyzer.escapeanalysis.EscapeAnalysisResult.CallShape;
import io.github.kubyk01.domain.analyzer.escapeanalysis.EscapeStatus;
import io.github.kubyk01.domain.analyzer.escapeanalysis.strategies.CallShapeEscapeStrategy;
import io.github.kubyk01.domain.analyzer.lifetime.DestructionPoint;
import io.github.kubyk01.domain.analyzer.lifetime.LifetimeAnalysisResult;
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
import io.github.kubyk01.domain.ir.ResolvedCall;
import io.github.kubyk01.domain.ir.ReturnTerminator;
import io.github.kubyk01.domain.ir.TableSwitchTerminator;
import io.github.kubyk01.domain.ir.Temporary;
import io.github.kubyk01.domain.ir.Terminator;
import io.github.kubyk01.domain.ir.ThrowTerminator;
import io.github.kubyk01.domain.ir.Type;
import io.github.kubyk01.domain.ir.Value;
import io.github.kubyk01.util.LlvmUtil;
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
    private String[] onlyKey;
    private final Map<BasicBlock, BitSet> deaths = new IdentityHashMap<>();

    private final Map<String, BitSet> contents = new HashMap<>();
    private final Map<String, BitSet> ownerBits = new HashMap<>();
    private final Map<String, Set<String>> hazardKeys = new HashMap<>();
    private final Map<String, Boolean> hazardArrays = new HashMap<>();
    private final BitSet candidateSites = new BitSet();

    OwnedObjectFields(Module module, DependencyResolver resolver, AliasAnalysisResult alias, EscapeAnalysisResult escape,
                      LifetimeAnalysisResult lifetime, Keys keys, Classes classes,
                      FieldWriteSummary writes, Scheduler scheduler) {
        this.module = module;
        this.resolver = resolver;
        this.alias = alias;
        this.escape = escape;
        this.keys = keys;
        this.classes = classes;
        this.writes = writes;
        this.scheduler = scheduler;
        indexGraph();
        indexDeaths(lifetime);
    }

    Set<String> candidates(Set<String> excluded, BitSet freed, BitSet returned, BitSet captured, BitSet weak) {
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
                    why = siteProblem(id, freed, returned, captured, weak);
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
            candidateSites.or(contents.get(key));
            BitSet o = new BitSet();
            for (int id : owners.get(key)) o.set(id);
            ownerBits.put(key, o);
            computeHazards(key);
        }
        if (out.isEmpty()) return out;
        List<Function> functions = new ArrayList<>();
        for (Function f : module.getFunctions()) {
            if (f.getEntryBlock() != null) functions.add(f);
        }
        Set<String> rejected = new HashSet<>();
        for (Set<String> part : LlvmUtil.parallelMapOrdered(functions, scheduler, f -> scan(f, out))) rejected.addAll(part);
        if (debug != null) {
            for (String key : rejected) if (key != null && key.contains(debug)) System.out.println("OwnedFields: " + key + " -> rejected by uses");
        }
        out.removeAll(rejected);
        return out;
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
        onlyKey = new String[n];
        for (Map.Entry<String, List<PointsToSet>> e : cells.entrySet()) {
            String key = e.getKey();
            for (PointsToSet pts : e.getValue()) {
                for (long c = pts.cursor(); pts.has(c); c = pts.next(c)) {
                    int id = pts.id(c);
                    if (id < 0 || id >= n) continue;
                    if (onlyKey[id] == null) onlyKey[id] = key;
                    else if (!onlyKey[id].equals(key)) shared.set(id);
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

    private String siteProblem(int id, BitSet freed, BitSet returned, BitSet captured, BitSet weak) {
        if (id == AllocationSite.UNKNOWN.getId()) return "site-unknown";
        AllocationSite site = AllocationSite.byId(id);
        if (shared.get(id)) return "site-shared " + site;
        if (freed.get(id)) return "site-freed " + site;
        if (returned.get(id)) return "site-returned " + site;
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
            String k = x < onlyKey.length ? onlyKey[x] : null;
            if (k == null) continue;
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
                        if (op instanceof Temporary) uses.computeIfAbsent(op, k -> new ArrayList<>()).add(new long[]{b, i});
                    }
                    if (inst.getOpcode() == Opcode.LOAD && inst.getLocalIndex() >= 0) {
                        loads.computeIfAbsent(inst.getLocalIndex(), k -> new ArrayList<>()).add(inst);
                    }
                }
                Terminator term = block.getTerminator();
                if (term == null) continue;
                for (Value op : terminatorOperands(term)) {
                    if (op instanceof Temporary) uses.computeIfAbsent(op, k -> new ArrayList<>()).add(new long[]{b, insts.size()});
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

    private Set<String> scan(Function f, Set<String> owned) {
        Set<String> rejected = new HashSet<>();
        Body body = null;
        Set<Value> moved = Collections.newSetFromMap(new IdentityHashMap<>());
        List<Instruction> stores = new ArrayList<>();
        List<BasicBlock> blocks = f.getBlocks();
        for (int b = 0; b < blocks.size(); b++) {
            List<Instruction> insts = blocks.get(b).getInstructions();
            for (int i = 0; i < insts.size(); i++) {
                Instruction inst = insts.get(i);
                Opcode op = inst.getOpcode();
                if (op == Opcode.PUT_FIELD || op == Opcode.GET_FIELD) {
                    String raw = rawKey(inst);
                    if (raw == null) {
                        rejectOffsetAccess(inst, owned, rejected);
                        continue;
                    }
                    String key = keys.of(raw);
                    if (key == null || !owned.contains(key)) continue;
                    if (op == Opcode.PUT_FIELD) {
                        if (inst.getOperands().size() < 3) rejected.add(key);
                        else if (!isNull(inst.getOperands().get(2))) stores.add(inst);
                        continue;
                    }
                    if (body == null) body = new Body(f);
                    if (!borrowed(body, b, i, inst, key)) rejected.add(key);
                } else if (op == Opcode.NEW && inst.getResult() != null) {
                    int site = newSite(inst);
                    if (site < 0 || !candidateSites.get(site)) continue;
                    if (body == null) body = new Body(f);
                    List<Value> aliases = movedInto(body, b, i, inst, onlyKey[site]);
                    if (aliases == null) rejected.add(onlyKey[site]);
                    else moved.addAll(aliases);
                }
            }
        }
        for (Instruction st : stores) {
            if (!moved.contains(st.getOperands().get(2))) rejected.add(keys.of(rawKey(st)));
        }
        return rejected;
    }

    private int newSite(Instruction inst) {
        PointsToSet pts = alias.getPointsTo(inst.getResult());
        if (pts == null || pts.size() != 1) return -1;
        int id = pts.id(pts.cursor());
        return alias.getAllocationSiteToValue().get(AllocationSite.byId(id)) == inst.getResult() ? id : -1;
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

    private List<Value> movedInto(Body body, int rb, int ri, Instruction root, String key) {
        List<Value> temps = new ArrayList<>();
        List<Integer> slots = new ArrayList<>();
        List<long[]> storedAt = new ArrayList<>();
        temps.add(root.getResult());
        for (int a = 0; a < temps.size(); a++) {
            Value v = temps.get(a);
            for (long[] u : body.usesOf(v)) {
                int b = (int) u[0];
                int i = (int) u[1];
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
                            if (ops.getFirst() == v || raw == null || !key.equals(keys.of(raw))) return null;
                            storedAt.add(u);
                        } else if (ops.getFirst() != v) {
                            return null;
                        }
                    }
                    case CALL, VIRTUAL_CALL, INTERFACE_CALL, STATIC_CALL, SPECIAL_CALL -> {
                        if (!callBorrows(x, v, temps)) return null;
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
        if (storedAt.isEmpty()) return null;
        if (!storedOnEveryPath(body, rb, ri, root, storedAt)) return null;
        for (long[] s : storedAt) {
            int sb = (int) s[0];
            int si = (int) s[1];
            for (Value v : temps) {
                Instruction def = v instanceof Temporary t ? t.getDefiningInstruction() : null;
                Set<Long> at = positions(body.usesOf(v));
                if (reaches(body, sb, si + 1, (b, i) -> def != null && body.at(b, i) == def,
                        (b, i) -> at.contains(pos(b, i)))) return null;
            }
            for (int slot : slots) {
                if (reaches(body, sb, si + 1,
                        (b, i) -> slotAccess(body.at(b, i), slot, Opcode.STORE),
                        (b, i) -> slotAccess(body.at(b, i), slot, Opcode.LOAD))) return null;
            }
        }
        return temps;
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

    private static boolean storedOnEveryPath(Body body, int rb, int ri, Instruction root, List<long[]> storedAt) {
        Set<Long> stores = positions(storedAt);
        boolean[] entered = new boolean[body.blocks.size()];
        ArrayDeque<int[]> work = new ArrayDeque<>();
        work.add(new int[]{rb, ri + 1});
        while (!work.isEmpty()) {
            int[] w = work.poll();
            int b = w[0];
            int size = body.size(b);
            boolean done = false;
            for (int i = w[1]; i < size; i++) {
                if (stores.contains(pos(b, i))) {
                    done = true;
                    break;
                }
                if (body.at(b, i) == root) return false;
            }
            if (done) continue;
            if (body.next[b].length == 0) return false;
            for (int s : body.next[b]) {
                if (!entered[s]) {
                    entered[s] = true;
                    work.add(new int[]{s, 0});
                }
            }
        }
        return true;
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
