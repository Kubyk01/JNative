package io.github.kubyk01.application.service.optimizer;

import io.github.kubyk01.application.service.analyzer.classanalysis.annotation.runtime.JNativeProxySupport;
import io.github.kubyk01.application.service.analyzer.dependencyresolver.DependencyResolver;
import io.github.kubyk01.application.service.codegen.llvm.nativepolymorphicfunctionresolver.VarHandleTargetResolver;
import io.github.kubyk01.domain.analyzer.aliasanalysis.AliasAnalysisResult;
import io.github.kubyk01.domain.analyzer.aliasanalysis.AllocationSite;
import io.github.kubyk01.domain.analyzer.aliasanalysis.FieldCell;
import io.github.kubyk01.domain.analyzer.aliasanalysis.PointsToGraph;
import io.github.kubyk01.domain.analyzer.aliasanalysis.PointsToSet;
import io.github.kubyk01.domain.analyzer.dependencyresolver.ClassNode;
import io.github.kubyk01.domain.analyzer.dependencyresolver.FieldNode;
import io.github.kubyk01.domain.analyzer.escapeanalysis.EscapeAnalysisResult;
import io.github.kubyk01.domain.analyzer.escapeanalysis.EscapeStatus;
import io.github.kubyk01.domain.analyzer.lifetime.DestructionPoint;
import io.github.kubyk01.domain.analyzer.lifetime.LifetimeAnalysisResult;
import io.github.kubyk01.domain.analyzer.lifetime.RefCountPlan;
import io.github.kubyk01.domain.ir.BasicBlock;
import io.github.kubyk01.domain.ir.Constant;
import io.github.kubyk01.domain.ir.Function;
import io.github.kubyk01.domain.ir.Instruction;
import io.github.kubyk01.domain.ir.InvokeDynamicInfo;
import io.github.kubyk01.domain.ir.Module;
import io.github.kubyk01.domain.ir.Opcode;
import io.github.kubyk01.domain.ir.Parameter;
import io.github.kubyk01.domain.ir.ReturnTerminator;
import io.github.kubyk01.domain.ir.Terminator;
import io.github.kubyk01.domain.ir.ThrowTerminator;
import io.github.kubyk01.domain.ir.CondBranchTerminator;
import io.github.kubyk01.domain.ir.Temporary;
import io.github.kubyk01.application.service.codegen.llvm.LlvmRuntime;
import io.github.kubyk01.domain.ir.Type;
import io.github.kubyk01.domain.ir.Value;
import io.github.kubyk01.util.LlvmUtil;
import org.objectweb.asm.Opcodes;
import reactor.core.scheduler.Scheduler;

import java.util.ArrayDeque;
import java.util.concurrent.ConcurrentHashMap;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.BitSet;
import java.util.Collections;
import java.util.HashMap;
import java.util.HashSet;
import java.util.IdentityHashMap;
import java.util.Iterator;
import java.util.LinkedHashSet;
import java.util.List;
import java.util.Map;
import java.util.Set;
import java.util.function.BiPredicate;

import static io.github.kubyk01.application.service.analyzer.ssa.TypeResolver.primitiveDescriptor;
import static io.github.kubyk01.util.LlvmUtil.extractFieldName;
import static io.github.kubyk01.util.LlvmUtil.lambdaCaptures;

final class RefCountPlanner {

    static final String WEAK_OWNER = "java/lang/ref/Reference";
    static final String WEAK_FIELD = "referent";

    private final Module module;
    private final DependencyResolver resolver;
    private final AliasAnalysisResult alias;
    private final LifetimeAnalysisResult lifetime;
    private final EscapeAnalysisResult escape;
    private final Scheduler scheduler;
    private final BiPredicate<AllocationSite, DestructionPoint> canPlaceHeapDestructor;
    private final RefCountPlan plan = new RefCountPlan();
    private final BitSet counted = new BitSet();
    private final BitSet erasedArrayOwners = new BitSet();
    private final List<Instruction> fallbackArrays = new ArrayList<>();
    private boolean managesArrays;
    private final BitSet captured = new BitSet();
    private final BitSet weakTargets = new BitSet();
    private final Set<Function> pinned = Collections.newSetFromMap(new IdentityHashMap<>());
    private int weakStores;
    private final Set<String> relatedTypes = new HashSet<>();
    private boolean countsClosures;
    private final Map<String, String> fieldKeys = new java.util.concurrent.ConcurrentHashMap<>();
    private int borrowedLoads;
    private final Map<String, Integer> returnedParameters = new HashMap<>();
    private final Set<String> trackedHolderFields = new HashSet<>();
    private final Map<String, List<FieldNode>> closureFields = new HashMap<>();
    private final BitSet cyclicCallbacks = new BitSet();
    private Set<String> ownedObjectFields = Set.of();
    private OwnedObjectFields.RegionPlan regionPlan = new OwnedObjectFields.RegionPlan(List.of(), Set.of());
    private final BitSet containedSites = new BitSet();
    private final io.github.kubyk01.domain.analyzer.reflection.ReflectInfo reflectInfo;

    RefCountPlanner(Module module, DependencyResolver resolver, AliasAnalysisResult alias, LifetimeAnalysisResult lifetime,
                    EscapeAnalysisResult escape, Scheduler scheduler,
                    BiPredicate<AllocationSite, DestructionPoint> canPlaceHeapDestructor,
                    io.github.kubyk01.domain.analyzer.reflection.ReflectInfo reflectInfo) {
        this.reflectInfo = reflectInfo;
        this.module = module;
        this.scheduler = scheduler;
        this.resolver = resolver;
        this.alias = alias;
        this.lifetime = lifetime;
        this.escape = escape;
        this.canPlaceHeapDestructor = canPlaceHeapDestructor;
    }

    RefCountPlan plan() {
        return plan;
    }

    boolean isPinned(Function f) {
        return pinned.contains(f);
    }

    boolean isCountedType(Type t) {
        return t != null && t.isReference() && !t.isArray() && t.getClassName() != null && plan.isCounted(t.getClassName());
    }

    boolean isCapturedSite(AllocationSite site) {
        return captured.get(site.getId());
    }

    void compute() {
        long started = System.nanoTime();
        int n = AllocationSite.count();
        BitSet freed = freedSites();
        BitSet stored = heapStoredSites(n);
        BitSet returned = new BitSet();
        for (AllocationSite site : lifetime.getReturnedSites()) returned.set(site.getId());
        // An allocation can leave through a return even if one caller has
        // a last-use release. That release covers only its own invocation.
        freed.andNot(returned);
        collectCapturedSites();
        // A closure owns a strong reference even when the lifetime pass found
        // a destruction point for another reference to the same allocation.
        stored.or(captured);
        erasedArrayOwners.or(captured);
        freed.andNot(captured);
        Set<String> uncovered = leakingClasses(freed, n);
        Set<String> leaking = uncovered.isEmpty() ? uncovered : ownObjectFields(freed, uncovered, n);
        // Generated proxy constructors are called by reflection without a bytecode NEW.
        Set<String> proxies = new HashSet<>();
        for (String cls : resolver.getAllClasses()) {
            if (cls.contains(JNativeProxySupport.MARKER)
                    && "java/lang/reflect/Proxy".equals(superOf(cls))) proxies.add(cls);
        }
        leaking.addAll(proxies);
        plan.getCyclicClasses().addAll(proxies);
        plan.getCountedClasses().addAll(leaking);
        plan.getCountDeclarers().addAll(leaking);
        List<CountedSites> countedParts = LlvmUtil.parallelMapOrdered(siteRanges(n), scheduler, r -> {
            BitSet part = new BitSet();
            List<Instruction> arrays = new ArrayList<>();
            List<Instruction> fallback = new ArrayList<>();
            boolean arraysManaged = false;
            for (int id = r[0]; id < r[1]; id++) {
                AllocationSite site = AllocationSite.byId(id);
                Type t = site.getType();
                if (t != null && t.isReference() && !t.isArray() && t.getClassName() != null && leaking.contains(t.getClassName())) {
                    part.set(id);
                }
                // A primitive array can have several owners once it flows through
                // erased storage. Give that allocation the same lifetime as an object.
                if ((erasedArrayOwners.get(id) || !freed.get(id)) && alias.getAllocationSiteToValue().get(site) instanceof Temporary value
                        && value.getType() != null && value.getType().isArray()
                        && (value.getType().getElementType().isPrimitive() || !freed.get(id))) {
                    Instruction allocation = value.getDefiningInstruction();
                    if (allocation != null && allocation.getOpcode() == Opcode.NEW_ARRAY
                            && allocation.getOperands().size() == 2) {
                        arrays.add(allocation);
                        if (!erasedArrayOwners.get(id) || !value.getType().getElementType().isPrimitive()) fallback.add(allocation);
                        part.set(id);
                        arraysManaged = true;
                    }
                }
            }
            return new CountedSites(part, arrays, fallback, arraysManaged);
        });
        for (CountedSites part : countedParts) {
            counted.or(part.bits());
            for (Instruction allocation : part.arrays()) allocation.setRcManagedArray(true);
            fallbackArrays.addAll(part.fallback());
            for (Instruction allocation : part.fallback()) {
                Type type = allocation.getResult().getType();
                String desc = type.getElementType().isPrimitive() ? null : siteArrayDescriptor(type);
                if (desc != null) plan.getCountedArrayTypes().add(desc);
            }
            if (part.managesArrays()) managesArrays = true;
        }
        if (counted.isEmpty() && proxies.isEmpty()) {
            module.setRefCountPlan(plan);
            return;
        }
        countsClosures = !plan.getCountedClasses().isEmpty();
        if (countsClosures) markClosureSites(n);
        inferBackEdges();
        plan.getCyclicClasses().addAll(fieldGraphCyclicClasses());
        BitSet cyclic = conservativeCyclicSites(n);
        // Interface stores can hide the concrete callback even in nonempty field cells.
        plan.getCyclicClasses().addAll(closureFields.keySet());
        // A site cycle through a capture can be invisible in the class-only graph.
        for (int id = cyclic.nextSetBit(0); id >= 0; id = cyclic.nextSetBit(id + 1)) {
            Type type = AllocationSite.byId(id).getType();
            if (type != null && type.isReference() && plan.isCounted(type.getClassName())) {
                plan.getCyclicClasses().add(type.getClassName());
            }
        }
        plan.getCyclicClasses().removeIf(this::hasAcyclicLayout);
        for (String cls : leaking) {
            if (finalAcyclicType(cls)) acyclicCaptures.add(cls);
        }
        for (int id = 0; id < n; id++) {
            Type type = AllocationSite.byId(id).getType();
            if (type != null && type.isArray()) {
                String desc = siteArrayDescriptor(type);
                if (acyclicDescriptor(desc)) acyclicArrays.add(desc);
            }
        }
        trackCyclicArrays(n);
        collectArrayTypes();
        collectHolders(n);
        collectTrackedHolders();
        int stores = markStores();
        computeAcyclicFields(n);
        // All counted stores and field cleanup remain in the plan. Only
        // drop graph metadata when no instance field can carry an ARB edge.
        int candidates = plan.getCyclicClasses().size();
        plan.getCyclicClasses().removeIf(this::hasOnlyCountedEdges);
        markCyclicAllocations(n, stored, returned, cyclic);
        reportOwnedCycles(n, cyclic);
        reportUnknownWriters(n);
        reportUnknownCallers();
        System.out.println("RefCount: removed cycle metadata from "
                + (candidates - plan.getCyclicClasses().size()) + " acyclic holder class(es)");
        module.setRefCountPlan(plan);
        System.out.println("RefCount: " + leaking.size() + " counted class(es), " + counted.cardinality() + " site(s), "
            + stores + " counted store(s), " + weakStores + " weak store(s), " + pinned.size() + " function(s) with hold slots, "
            + plan.getCountedFields().size() + " holder class(es), " + plan.getCountedArrayTypes().size() + " holder array type(s), "
            + plan.getCyclicClasses().size() + " cyclic class(es), " + plan.getAcyclicFields().size() + " acyclic field(s), "
            + plan.getWeakFields().size() + " weak back-edge field(s), "
            + borrowedLoads + " borrowed load(s) in "
            + (System.nanoTime() - started) / 1_000_000 + " ms");
    }

    private Set<String> leakingClasses(BitSet freed, int n) {
        Set<String> leaking = new HashSet<>();
        List<LinkedHashSet<String>> leakParts = LlvmUtil.parallelMapOrdered(siteRanges(n), scheduler, r -> {
            LinkedHashSet<String> part = new LinkedHashSet<>();
            for (int id = r[0]; id < r[1]; id++) {
                if (freed.get(id)) continue;
                String cls = countableClass(AllocationSite.byId(id).getType());
                if (cls != null) part.add(cls);
            }
            return part;
        });
        for (LinkedHashSet<String> part : leakParts) leaking.addAll(part);
        return leaking;
    }

    private Set<String> ownObjectFields(BitSet freed, Set<String> leaking, int n) {
        long started = System.nanoTime();
        Set<String> excluded = new HashSet<>(indirectlyWrittenFields(false));
        if (reflectInfo != null) {
            for (String raw : reflectInfo.getTargetedFields()) {
                String key = fieldKey(raw);
                if (key != null) excluded.add(key);
            }
        }
        FieldWriteSummary refWrites = FieldWriteSummary.buildReferenceStores(module, resolver,
            inst -> fieldKey(extractFieldName(inst)), scheduler);
        OwnedObjectFields fields = new OwnedObjectFields(module, resolver, alias, escape, lifetime,
            this::fieldKey, this::countableClass, refWrites, reflectInfo, scheduler);
        Set<String> owned = fields.candidates(excluded, freed, captured, weakTargets);
        int candidates = owned.size();
        Set<String> counted = leaking;
        while (!owned.isEmpty()) {
            BitSet withOwned = (BitSet) freed.clone();
            withOwned.or(fields.sites(owned));
            counted = leakingClasses(withOwned, n);
            Set<String> kept = fields.retainUncounted(owned, counted);
            if (kept.size() == owned.size()) break;
            owned = kept;
        }
        if (owned.isEmpty()) counted = leaking;
        else {
            freed.or(fields.sites(owned));
            containedSites.or(fields.sites(owned));
        }
        ownedObjectFields = owned;
        regionPlan = fields.regions(owned);
        System.out.println("RefCount: " + owned.size() + " of " + candidates + " uniquely owned object field(s) "
            + owned.stream().limit(20).toList() + ", " + (leaking.size() - counted.size()) + " class(es) left uncounted in "
            + (System.nanoTime() - started) / 1_000_000 + " ms");
        return counted;
    }

    OwnedObjectFields.RegionPlan regionPlan() {
        return regionPlan;
    }

    BitSet containedSites() {
        return containedSites;
    }

    boolean countedSite(int id) {
        return counted.get(id);
    }

    Set<String> ownedObjectFields() {
        return ownedObjectFields;
    }

    String ownedObjectField(Instruction inst) {
        if (ownedObjectFields.isEmpty()) return null;
        String key = fieldKey(extractFieldName(inst));
        return key != null && ownedObjectFields.contains(key) ? key : null;
    }

    private final Set<String> acyclicArrays = new HashSet<>();
    private final Set<String> acyclicCaptures = new HashSet<>();
    private final Set<String> staticRoots = new HashSet<>();
    private final Map<String, Boolean> acyclicLayouts = new HashMap<>();

    private boolean finalAcyclicType(String cls) {
        ClassNode node = resolver.getClassNode(cls);
        return node != null && (node.getAccess() & Opcodes.ACC_FINAL) != 0 && hasAcyclicLayout(cls);
    }

    private boolean hasAcyclicLayout(String cls) {
        // A recursive visit reaches an unfinished layout and conservatively keeps ARB.
        Boolean known = acyclicLayouts.putIfAbsent(cls, false);
        if (known != null) return known;
        Set<String> visited = new HashSet<>();
        for (String c = cls; c != null; c = superOf(c)) {
            if (!visited.add(c)) return false;
            ClassNode node = resolver.getClassNode(c);
            if (node == null || node.isExternal() || node.getFields() == null) return false;
            for (FieldNode field : node.getFields()) {
                if ((field.getAccess() & Opcodes.ACC_STATIC) != 0) continue;
                String d = field.getDescriptor();
                if (!acyclicDescriptor(d)) return false;
            }
        }
        acyclicLayouts.put(cls, true);
        return true;
    }

    private boolean acyclicDescriptor(String descriptor) {
        if (descriptor == null) return false;
        int i = 0;
        while (i < descriptor.length() && descriptor.charAt(i) == '[') i++;
        if (i == descriptor.length()) return false;
        if (i + 1 == descriptor.length()) return "ZBCSIJFD".indexOf(descriptor.charAt(i)) >= 0;
        return descriptor.charAt(i) == 'L' && descriptor.endsWith(";")
                && finalAcyclicType(descriptor.substring(i + 1, descriptor.length() - 1));
    }

    private boolean hasOnlyCountedEdges(String cls) {
        Set<String> fields = plan.getCountedFields().get(cls);
        if (fields == null || fields.isEmpty() || !plan.getAcyclicFields().containsAll(fields)) return false;
        Set<String> visited = new HashSet<>();
        for (String c = cls; c != null; ) {
            if (!visited.add(c) || WEAK_OWNER.equals(c)) return false;
            ClassNode node = resolver.getClassNode(c);
            if (node == null || node.isExternal() || node.getFields() == null) return false;
            for (FieldNode field : node.getFields()) {
                if ((field.getAccess() & Opcodes.ACC_STATIC) != 0 || nonReferenceDescriptor(field.getDescriptor())) continue;
                String key = c + "." + field.getName();
                if (!fields.contains(key) && !plan.getWeakFields().contains(key)) return false;
            }
            c = node.getSuperName();
        }
        return true;
    }

    private Set<String> fieldGraphCyclicClasses() {
        List<String> classes = new ArrayList<>(plan.getCountedClasses());
        int m = classes.size();
        Map<String, Integer> index = new HashMap<>();
        for (int i = 0; i < m; i++) index.put(classes.get(i), i);
        Map<String, BitSet> byAncestor = new HashMap<>();
        for (int i = 0; i < m; i++) {
            for (String a : ancestors(classes.get(i))) byAncestor.computeIfAbsent(a, k -> new BitSet()).set(i);
        }
        BitSet all = byAncestor.getOrDefault("java/lang/Object", new BitSet());
        List<List<Integer>> sitesOf = new ArrayList<>(m);
        for (int i = 0; i < m; i++) sitesOf.add(new ArrayList<>());
        for (int id = counted.nextSetBit(0); id >= 0; id = counted.nextSetBit(id + 1)) {
            Type t = AllocationSite.byId(id).getType();
            if (t == null || !t.isReference() || t.isArray() || t.getClassName() == null) continue;
            Integer i = index.get(t.getClassName());
            if (i != null) sitesOf.get(i).add(id);
        }
        PointsToGraph graph = alias.getGraph();
        Map<Integer, List<Value>> captures = closureCaptures();
        Map<String, BitSet> lambdaReach = lambdaCaptureTargets(graph, captures, index, byAncestor, all);
        List<BitSet> edges = LlvmUtil.parallelMapOrdered(classes, scheduler, cls -> {
            BitSet out = new BitSet();
            Map<String, List<PointsToSet>> cells = new HashMap<>();
            for (int site : sitesOf.get(index.get(cls))) {
                for (FieldCell cell : graph.fieldCells(site)) {
                    String key = instanceReferenceField(cell.field());
                    if (key != null) cells.computeIfAbsent(key, k -> new ArrayList<>()).add(cell.get());
                }
            }
            for (FieldNode f : instanceReferenceFields(cls)) {
                List<PointsToSet> stored = cells.get(f.getOwner() + "." + f.getName());
                boolean exact = stored != null;
                if (exact) {
                    BitSet visited = new BitSet();
                    for (PointsToSet pts : stored) {
                        if (!addSiteTargets(graph, captures, pts, index, out, visited)) {
                            exact = false;
                            break;
                        }
                    }
                }
                if (exact) continue;
                if (canHoldErasedArray(f.getType())) out.or(all);
                else if (mayHoldClosure(f.getDescriptor())) out.or(interfaceTargets(f.getDescriptor(), byAncestor, lambdaReach, all));
                else out.or(targetsOfDescriptor(f.getDescriptor(), byAncestor));
            }
            return out;
        });
        BitSet cyclic = cyclicNodes(edges);
        Set<String> out = new HashSet<>();
        for (int i = cyclic.nextSetBit(0); i >= 0; i = cyclic.nextSetBit(i + 1)) out.add(classes.get(i));
        return out;
    }

    private static final String ANY_LAMBDA = "*";

    private Map<String, BitSet> lambdaCaptureTargets(PointsToGraph graph, Map<Integer, List<Value>> captures,
                                                     Map<String, Integer> index, Map<String, BitSet> byAncestor, BitSet all) {
        List<Map<String, BitSet>> parts = LlvmUtil.parallelMapOrdered(new ArrayList<>(module.getFunctions()), scheduler, function -> {
            Map<String, BitSet> part = new HashMap<>();
            for (BasicBlock block : function.getBlocks()) {
                for (Instruction inst : block.getInstructions()) {
                    if (!LlvmUtil.isLambdaCreation(inst)) continue;
                    if (!(inst.getInvokedynamicData() instanceof InvokeDynamicInfo info)) {
                        part.computeIfAbsent(ANY_LAMBDA, k -> new BitSet()).or(all);
                        continue;
                    }
                    BitSet targets = new BitSet();
                    for (Value v : lambdaCaptures(inst)) {
                        if (!isReference(v)) continue;
                        if (v instanceof Constant constant && constant.getValue() == null
                                || v.getType() != null && v.getType().isNull()) continue;
                        PointsToSet pts = alias.getPointsTo(v);
                        BitSet exact = new BitSet();
                        if (pts != null && !pts.isEmpty() && addSiteTargets(graph, captures, pts, index, exact, new BitSet())) {
                            targets.or(exact);
                            continue;
                        }
                        String desc = descriptorOf(v.getType());
                        if (desc == null || canHoldErasedArray(v.getType()) || mayHoldClosure(desc)) {
                            targets.or(all);
                            break;
                        }
                        targets.or(targetsOfDescriptor(desc, byAncestor));
                    }
                    Set<String> interfaces = new HashSet<>(info.lambdaMarkerInterfaces());
                    if (info.lambdaInterface() != null) interfaces.add(info.lambdaInterface());
                    if (interfaces.isEmpty()) part.computeIfAbsent(ANY_LAMBDA, k -> new BitSet()).or(all);
                    for (String iface : interfaces) {
                        for (String parent : ancestors(iface)) part.computeIfAbsent(parent, k -> new BitSet()).or(targets);
                    }
                }
            }
            return part;
        });
        Map<String, BitSet> out = new HashMap<>();
        for (Map<String, BitSet> part : parts) {
            part.forEach((k, v) -> out.computeIfAbsent(k, x -> new BitSet()).or(v));
        }
        return out;
    }

    private BitSet interfaceTargets(String desc, Map<String, BitSet> byAncestor, Map<String, BitSet> lambdaReach, BitSet all) {
        if (desc == null || lambdaReach.containsKey(ANY_LAMBDA)) return all;
        int dims = 0;
        while (dims < desc.length() && desc.charAt(dims) == '[') dims++;
        String name = desc.substring(dims + 1, desc.length() - 1);
        if (resolver.getClassNode(name) == null) return all;
        BitSet out = (BitSet) targetsOfDescriptor(desc, byAncestor).clone();
        BitSet lambdas = lambdaReach.get(name);
        if (lambdas != null) out.or(lambdas);
        return out;
    }

    private static final String OBJECT_DESC = "Ljava/lang/Object;";
    private static final String[] ARRAY_SUPERS = {OBJECT_DESC, "Ljava/lang/Cloneable;", "Ljava/io/Serializable;"};
    private int[] conservativeComponents;
    private Map<String, Integer> hubIds = new HashMap<>();
    private final Map<String, Set<String>> supertypes = new ConcurrentHashMap<>();

    private int[] conservativeComponents(int n) {
        if (conservativeComponents != null) return conservativeComponents;
        Map<String, Integer> ids = new HashMap<>();
        Map<String, int[]> usage = new HashMap<>();
        conservativeComponents = buildComponents(n, d -> true, true, ids, usage);
        int[][] fullExtra = lastExtra;
        int[][] fullHubs = lastHubs;
        List<String> fullHubNames = lastHubNames;
        hubIds = ids;
        // The extra graph builds below are diagnostic experiments only.
        if (!Boolean.getBoolean("jnative.explainComponents")) return conservativeComponents;
        int giant = logComponents(n, "full", conservativeComponents);
        logComponents(n, "no-object-hub", buildComponents(n, d -> !d.equals(OBJECT_DESC), true, new HashMap<>(), null));
        logComponents(n, "no-captures", buildComponents(n, d -> true, false, new HashMap<>(), null));
        logComponents(n, "neither", buildComponents(n, d -> !d.equals(OBJECT_DESC), false, new HashMap<>(), null));
        logComponents(n, "no-hubs", buildComponents(n, d -> false, true, new HashMap<>(), null));
        List<String> top = new ArrayList<>();
        for (var e : usage.entrySet()) {
            Integer j = ids.get(e.getKey());
            if (j != null && conservativeComponents[n + j] == giant) top.add(e.getKey());
        }
        top.sort((a, b) -> Long.compare((long) usage.get(b)[0] * usage.get(b)[1], (long) usage.get(a)[0] * usage.get(a)[1]));
        StringBuilder sb = new StringBuilder();
        for (String d : top.subList(0, Math.min(12, top.size()))) {
            int[] u = usage.get(d);
            sb.append(' ').append(d).append('=').append(u[0]).append('/').append(u[1]);
        }
        System.out.println("RefCount: " + top.size() + " type hub(s) inside the largest component, top cells/targets:" + sb);
        lastExtra = fullExtra;
        lastHubs = fullHubs;
        lastHubNames = fullHubNames;
        return conservativeComponents;
    }

    private int logComponents(int n, String label, int[] comp) {
        int ids = 0;
        for (int c : comp) ids = Math.max(ids, c + 1);
        int[] size = new int[ids];
        for (int s = 0; s < n; s++) size[comp[s]]++;
        int[] all = new int[ids];
        for (int c : comp) all[c]++;
        int biggest = 0, second = 0, cyclic = 0, giant = -1;
        for (int c = 0; c < ids; c++) {
            if (size[c] > biggest) {
                second = biggest;
                biggest = size[c];
                giant = c;
            } else if (size[c] > second) {
                second = size[c];
            }
        }
        for (int s = 0; s < n; s++) if (all[comp[s]] > 1) cyclic++;
        System.out.println("RefCount: components[" + label + "]: largest " + biggest + " site(s), second "
            + second + ", " + cyclic + " cyclic site(s) of " + n);
        return giant;
    }

    private int[][] lastExtra;
    private int[][] lastHubs;
    private List<String> lastHubNames;

    private int[] buildComponents(int n, java.util.function.Predicate<String> hubOn, boolean withCaptures,
                                  Map<String, Integer> ids, Map<String, int[]> usage) {
        PointsToGraph graph = alias.getGraph();
        int unknown = AllocationSite.UNKNOWN.getId();
        Map<Integer, List<Value>> captures = withCaptures ? closureCaptures() : Map.of();
        for (int s = 0; s < n; s++) liveCells(s);
        List<String> hubDescs = new ArrayList<>();
        Map<String, BitSet> byDesc = new HashMap<>();
        BitSet any = new BitSet(n);
        BitSet anyArray = new BitSet(n);
        for (int s = 0; s < n; s++) {
            if (s == unknown) continue;
            Type type = siteType(s);
            Set<String> keys = typeKeys(type);
            if (keys == null) {
                if (type != null && type.isArray()) anyArray.set(s);
                else any.set(s);
                continue;
            }
            for (String k : keys) byDesc.computeIfAbsent(k, x -> new BitSet(n)).set(s);
        }
        List<String> cellOwners = new ArrayList<>();
        List<String> cellValues = new ArrayList<>();
        List<int[]> writeTargets = new ArrayList<>();
        List<String> writeNames = new ArrayList<>();
        if (unknown >= 0 && unknown < n) {
            for (FieldCell cell : graph.fieldCells(unknown)) {
                PointsToSet pts = cell.get();
                if (pts == null || pts.isEmpty()) continue;
                String field = cell.field();
                if (field != null && !isWeakReferent(field) && isWeakField(field)) continue;
                String owner;
                String valueDesc;
                if (PointsToGraph.ARRAY_ELEMENT_FIELD.equals(field)) {
                    owner = null;
                    valueDesc = OBJECT_DESC;
                } else {
                    int dot = field == null ? -1 : field.lastIndexOf('.');
                    if (dot <= 0) continue;
                    valueDesc = fieldDescriptorOf(field);
                    if (nonReferenceDescriptor(valueDesc)) continue;
                    owner = field.substring(0, dot);
                }
                BitSet targets = new BitSet();
                for (long c = pts.cursor(); pts.has(c); c = pts.next(c)) {
                    int id = pts.id(c);
                    if (id >= 0 && id < n && id != unknown) targets.set(id);
                }
                cellOwners.add(owner);
                cellValues.add(pts.containsUnknown() ? (valueDesc == null ? OBJECT_DESC : valueDesc) : null);
                writeTargets.add(targets.stream().toArray());
                writeNames.add("write via unknown " + field);
            }
        }
        Map<String, BitSet> callbacks = callbackTargets(captures);
        BitSet sources = new BitSet(n);
        for (int s = 0; s < n; s++) {
            if (s == unknown) continue;
            if (captures.containsKey(s) || (withCaptures && !closureFieldsAt(s).isEmpty())) sources.set(s);
            for (FieldCell cell : liveCells(s)) {
                PointsToSet targets = cell.get();
                if (targets != null && !targets.isEmpty()) {
                    sources.set(s);
                    break;
                }
            }
        }
        int[][] extra = new int[n][];
        for (int s = sources.nextSetBit(0); s >= 0; s = sources.nextSetBit(s + 1)) {
            BitSet targets = new BitSet();
            // Interface dispatch can hide the concrete supplier even in a nonempty field cell.
            if (withCaptures) {
                for (FieldNode field : closureFieldsAt(s)) {
                    targets.set(n + hub("capture:" + field.getDescriptor(), hubDescs, ids));
                }
            }
            for (FieldCell cell : liveCells(s)) {
                PointsToSet pts = cell.get();
                if (pts == null || !pts.containsUnknown()) continue;
                String desc = cellDescriptor(s, cell.field());
                if (nonReferenceDescriptor(desc)) continue;
                int j = hub(desc, hubDescs, ids);
                targets.set(n + j);
                if (usage != null) usage.computeIfAbsent(hubDescs.get(j), x -> new int[2])[0]++;
            }
            List<Value> captured = captures.get(s);
            if (captured != null) {
                for (Value v : captured) {
                    PointsToSet pts = alias.getPointsTo(v);
                    if (pts == null || pts.isEmpty() || pts.containsUnknown()) {
                        targets.set(n + hub(descriptorOf(v.getType()), hubDescs, ids));
                    }
                    if (pts == null) continue;
                    for (long c = pts.cursor(); pts.has(c); c = pts.next(c)) {
                        int id = pts.id(c);
                        if (id >= 0 && id < n && id != unknown) targets.set(id);
                    }
                }
            }
            if (!targets.isEmpty()) extra[s] = targets.stream().toArray();
        }
        BitSet all = (BitSet) sources.clone();
        for (String v : cellValues) if (v != null) hub(v, hubDescs, ids);
        int typedCount = hubDescs.size();
        Map<String, List<Integer>> cellsByOwner = new HashMap<>();
        for (int c = 0; c < cellOwners.size(); c++) cellsByOwner.computeIfAbsent(cellOwners.get(c), x -> new ArrayList<>()).add(c);
        int[][] hubs = new int[typedCount + writeTargets.size()][];
        List<String> hubNames = new ArrayList<>(hubDescs);
        for (int j = 0; j < typedCount; j++) {
            String d = hubDescs.get(j);
            BitSet t;
            if (!hubOn.test(d)) {
                t = new BitSet();
            } else if (callbacks.containsKey(d)) {
                hubs[j] = callbacks.get(d).stream().toArray();
                continue;
            } else if (d.equals(OBJECT_DESC)) {
                t = all;
            } else {
                t = (BitSet) any.clone();
                t.and(all);
                BitSet exact = byDesc.get(d);
                if (exact != null) {
                    BitSet e = (BitSet) exact.clone();
                    e.and(all);
                    t.or(e);
                }
                if (d.charAt(0) == '[' || d.equals(ARRAY_SUPERS[1]) || d.equals(ARRAY_SUPERS[2])) {
                    BitSet a = (BitSet) anyArray.clone();
                    a.and(all);
                    t.or(a);
                }
            }
            if (hubOn.test(d)) {
                t = (BitSet) t.clone();
                for (var e : cellsByOwner.entrySet()) {
                    if (!reachesField(d, e.getKey())) continue;
                    for (int c : e.getValue()) {
                        t.set(n + typedCount + c);
                        if (cellValues.get(c) != null) t.set(n + ids.get(cellValues.get(c)));
                    }
                }
            }
            hubs[j] = t.stream().toArray();
            if (usage != null) usage.computeIfAbsent(d, x -> new int[2])[1] = hubs[j].length;
        }
        for (int w = 0; w < writeTargets.size(); w++) {
            hubs[typedCount + w] = writeTargets.get(w);
            hubNames.add(writeNames.get(w));
        }
        lastExtra = extra;
        lastHubs = hubs;
        lastHubNames = hubNames;
        return OwnershipGraph.siteComponents(this::liveCells, n, extra, hubs, unknown, scheduler);
    }

    private FieldCell[][] liveCells;
    private final Map<String, Boolean> primitiveFields = new ConcurrentHashMap<>();

    private FieldCell[] liveCells(int s) {
        if (liveCells == null) liveCells = new FieldCell[AllocationSite.count() + 1][];
        if (s >= liveCells.length) return alias.getGraph().fieldCells(s);
        FieldCell[] cached = liveCells[s];
        if (cached != null) return cached;
        FieldCell[] cells = alias.getGraph().fieldCells(s);
        Type type = siteType(s);
        boolean empty = zeroLengthArray(s) || type != null && type.isArray() && type.getElementType() != null && type.getElementType().isPrimitive();
        int k = 0;
        FieldCell[] kept = new FieldCell[cells.length];
        for (FieldCell cell : cells) {
            String field = cell.field();
            // Only strong edges can keep a component alive. Weak targets
            // still participate in the independent weak clearing analysis.
            if (PointsToGraph.ARRAY_ELEMENT_FIELD.equals(field) ? empty
                    : primitiveField(field) || weakOnly(type, field)) continue;
            kept[k++] = cell;
        }
        FieldCell[] out = k == cells.length ? cells : Arrays.copyOf(kept, k);
        liveCells[s] = out;
        return out;
    }

    private boolean weakOnly(Type type, String field) {
        if (field == null || !isWeakField(field)) return false;
        if (!isWeakReferent(field)) return true;
        // SoftReference stores its referent strongly in this runtime.
        // An unresolved or erased Reference may also be a soft reference.
        if (type == null || !type.isReference() || type.getClassName() == null) return false;
        String cls = type.getClassName();
        return declaredIn(cls, "java/lang/ref/WeakReference")
                || declaredIn(cls, "java/lang/ref/PhantomReference");
    }

    private boolean primitiveField(String field) {
        if (field == null) return false;
        return primitiveFields.computeIfAbsent(field, x -> nonReferenceDescriptor(fieldDescriptorOf(x)));
    }

    private boolean zeroLengthArray(int s) {
        AllocationSite site = AllocationSite.byId(s);
        if (site == null || !(alias.getAllocationSiteToValue().get(site) instanceof Temporary t)) return false;
        Instruction def = t.getDefiningInstruction();
        if (def == null || def.getOpcode() != Opcode.NEW_ARRAY || def.getResult() != t || def.getOperands().isEmpty()) return false;
        return def.getOperands().getFirst() instanceof Constant c && c.getValue() instanceof Number len && len.longValue() == 0;
    }

    private boolean reachesField(String desc, String owner) {
        if (desc == null || desc.equals(OBJECT_DESC)) return true;
        if (owner == null) return desc.charAt(0) == '[' || desc.equals(ARRAY_SUPERS[1]) || desc.equals(ARRAY_SUPERS[2]);
        if (desc.charAt(0) != 'L' || !desc.endsWith(";")) return false;
        String c = desc.substring(1, desc.length() - 1);
        if (c.equals(owner)) return true;
        ClassNode node = resolver.getClassNode(c);
        ClassNode ownerNode = resolver.getClassNode(owner);
        if (node == null || node.isInterface() || ownerNode == null || ownerNode.isInterface()) return true;
        Set<String> up = supertypes(owner);
        if (up == null || up.contains(c)) return true;
        Set<String> down = supertypes(c);
        return down == null || down.contains(owner);
    }

    private String fieldDescriptorOf(String field) {
        int dot = field == null ? -1 : field.lastIndexOf('.');
        if (dot <= 0) return null;
        FieldNode f = resolver.getField(field.substring(0, dot), field.substring(dot + 1));
        return f == null ? null : f.getDescriptor();
    }

    private static int hub(String desc, List<String> hubDescs, Map<String, Integer> ids) {
        String key = desc == null ? OBJECT_DESC : desc;
        return ids.computeIfAbsent(key, k -> {
            hubDescs.add(k);
            return hubDescs.size() - 1;
        });
    }

    private String cellDescriptor(int site, String field) {
        if (PointsToGraph.ARRAY_ELEMENT_FIELD.equals(field)) {
            Type t = siteType(site);
            if (t == null || !t.isArray() || t.getElementType() == null) return null;
            return descriptorOf(t.getElementType());
        }
        int dot = field == null ? -1 : field.lastIndexOf('.');
        if (dot <= 0) return null;
        FieldNode f = resolver.getField(field.substring(0, dot), field.substring(dot + 1));
        return f == null ? null : f.getDescriptor();
    }

    private Type siteType(int id) {
        AllocationSite site = AllocationSite.byId(id);
        if (site == null) return null;
        if (alias.getAllocationSiteToValue().get(site) instanceof Temporary value && value.getType() != null
                && (value.getType().isArray() || value.getType().isReference())) {
            return value.getType();
        }
        return site.getType();
    }

    private static boolean nonReferenceDescriptor(String desc) {
        return desc != null && !desc.isEmpty() && desc.charAt(0) != 'L' && desc.charAt(0) != '[';
    }

    private static String descriptorOf(Type t) {
        if (t == null) return null;
        if (t.isPrimitive()) {
            return switch (t.toString()) {
                case "boolean" -> "Z";
                case "byte" -> "B";
                case "short" -> "S";
                case "char" -> "C";
                case "int" -> "I";
                case "long" -> "J";
                case "float" -> "F";
                case "double" -> "D";
                default -> null;
            };
        }
        if (t.isArray()) {
            String e = descriptorOf(t.getElementType());
            return e == null ? null : "[" + e;
        }
        if (!t.isReference() || (t instanceof Type.ReferenceType r && r.isClosure())) return null;
        String c = t.getClassName();
        if (c == null) return null;
        return c.startsWith("[") ? c : "L" + c + ";";
    }

    private Set<String> typeKeys(Type t) {
        if (t == null) return null;
        if (t.isArray()) {
            Type e = t.getElementType();
            if (e == null) return null;
            Set<String> keys = new HashSet<>(Arrays.asList(ARRAY_SUPERS));
            if (e.isPrimitive()) {
                String d = descriptorOf(t);
                if (d == null) return null;
                keys.add(d);
                return keys;
            }
            Set<String> inner = typeKeys(e);
            if (inner == null) return null;
            for (String k : inner) keys.add("[" + k);
            return keys;
        }
        if (!t.isReference() || (t instanceof Type.ReferenceType r && r.isClosure())) return null;
        String c = t.getClassName();
        if (c == null) return null;
        if (c.startsWith("[")) return typeKeys(Type.fromDescriptor(c));
        Set<String> sup = supertypes(c);
        if (sup == null) return null;
        Set<String> keys = new HashSet<>();
        for (String x : sup) keys.add("L" + x + ";");
        keys.add(OBJECT_DESC);
        return keys;
    }

    private Set<String> supertypes(String cls) {
        Set<String> cached = supertypes.get(cls);
        if (cached != null) return cached.isEmpty() ? null : cached;
        Set<String> out = new HashSet<>();
        ArrayDeque<String> work = new ArrayDeque<>();
        work.add(cls);
        boolean complete = true;
        while (!work.isEmpty()) {
            String c = work.poll();
            if (!out.add(c)) continue;
            ClassNode node = resolver.getClassNode(c);
            if (node == null) {
                if (!c.equals("java/lang/Object")) complete = false;
                continue;
            }
            if (node.getSuperName() != null) work.add(node.getSuperName());
            if (node.getInterfaces() != null) work.addAll(node.getInterfaces());
        }
        supertypes.put(cls, complete ? out : Set.of());
        return complete ? out : null;
    }

    private BitSet conservativeCyclicSites(int n) {
        int[] all = conservativeComponents(n);
        // A callback in the same component as its holder can escape through that field.
        for (var entry : hubIds.entrySet()) {
            if (!entry.getKey().startsWith("capture:")) continue;
            int hub = entry.getValue();
            for (int site : lastHubs[hub]) {
                if (all[site] == all[n + hub]) cyclicCallbacks.set(site);
            }
        }
        int ids = 0;
        for (int c : all) ids = Math.max(ids, c + 1);
        int[] size = new int[ids];
        for (int c : all) size[c]++;
        BitSet cyclic = new BitSet(n);
        for (int s = 0; s < n; s++) {
            if (size[all[s]] > 1) {
                cyclic.set(s);
                continue;
            }
            // One allocation instruction can produce several objects in a
            // loop. An edge back to its own site is not necessarily x == y.
            for (FieldCell cell : liveCells(s)) {
                PointsToSet targets = cell.get();
                if (targets != null && targets.containsId(s)) {
                    cyclic.set(s);
                    break;
                }
            }
            if (lastExtra[s] != null && Arrays.binarySearch(lastExtra[s], s) >= 0) cyclic.set(s);
        }
        return cyclic;
    }

    private void computeAcyclicFields(int n) {
        if (plan.getCyclicClasses().isEmpty()) return;
        PointsToGraph graph = alias.getGraph();
        int[] comp = conservativeComponents(n);
        List<Set<String>[]> parts = LlvmUtil.parallelMapOrdered(siteRanges(n), scheduler, r -> {
            @SuppressWarnings("unchecked")
            Set<String>[] part = new Set[]{new HashSet<String>(), new HashSet<String>()};
            for (int s = r[0]; s < r[1]; s++) {
                for (FieldNode field : closureFieldsAt(s)) {
                    if (comp[s] == comp[n + hubIds.get("capture:" + field.getDescriptor())]) {
                        part[1].add(field.getOwner() + "." + field.getName());
                    }
                }
                for (FieldCell cell : graph.fieldCells(s)) {
                    String key = fieldKey(cell.field());
                    if (key == null) continue;
                    part[0].add(key);
                    PointsToSet pts = cell.get();
                    if (pts == null) continue;
                    if (pts.containsUnknown()) {
                        String d = cellDescriptor(s, cell.field());
                        Integer hub = nonReferenceDescriptor(d) ? null : hubIds.get(d == null ? OBJECT_DESC : d);
                        if (!nonReferenceDescriptor(d) && (hub == null || comp[n + hub] == comp[s])) {
                            part[1].add(key);
                            continue;
                        }
                    }
                    for (long c = pts.cursor(); pts.has(c); c = pts.next(c)) {
                        int t = pts.id(c);
                        if (t < 0 || t >= n || t == s || comp[t] == comp[s]) {
                            part[1].add(key);
                            break;
                        }
                    }
                }
            }
            return part;
        });
        Set<String> seen = new HashSet<>();
        Set<String> cyclicKeys = new HashSet<>();
        for (Set<String>[] part : parts) {
            seen.addAll(part[0]);
            cyclicKeys.addAll(part[1]);
        }
        int total = seen.size();
        seen.removeAll(cyclicKeys);
        for (List<FieldNode> callbacks : closureFields.values()) {
            for (FieldNode field : callbacks) seen.remove(field.getOwner() + "." + field.getName());
        }
        int afterCyclic = seen.size();
        seen.removeAll(plan.getWeakFields());
        int afterWeak = seen.size();
        seen.removeAll(indirectlyWrittenFields());
        int afterIndirect = seen.size();
        seen.removeIf(this::volatileField);
        System.out.println("RefCount: acyclic field filter: " + total + " field(s) with cells, -" + (total - afterCyclic)
            + " cyclic, -" + (afterCyclic - afterWeak) + " weak, -" + (afterWeak - afterIndirect)
            + " reflection/VarHandle/Unsafe, -" + (afterIndirect - seen.size()) + " volatile/unresolved, "
            + seen.size() + " left");
        plan.getAcyclicFields().addAll(seen);
        // A type-correct reflective store cannot introduce a back edge through a closed layout.
        Set<String> checked = new HashSet<>();
        for (Set<String> fields : plan.getCountedFields().values()) {
            for (String key : fields) {
                if (!checked.add(key) || rawWrites.contains(key) || plan.getWeakFields().contains(key)
                        || volatileField(key)) continue;
                int dot = key.lastIndexOf('.');
                FieldNode field = resolver.getField(key.substring(0, dot), key.substring(dot + 1));
                if (acyclicDescriptor(field.getDescriptor())) plan.getAcyclicFields().add(key);
            }
        }
        System.out.println("RefCount: " + (plan.getAcyclicFields().size() - seen.size())
                + " additional acyclic fields proven by layout");
    }

    private boolean volatileField(String key) {
        int dot = key.lastIndexOf('.');
        FieldNode f = resolver.getField(key.substring(0, dot), key.substring(dot + 1));
        return f == null || (f.getAccess() & Opcodes.ACC_VOLATILE) != 0;
    }

    private static final String[] REFLECTIVE_WRITERS = {
        "java/lang/reflect/Field.set",
        "java/lang/invoke/MethodHandles$Lookup.findSetter",
        "java/lang/invoke/MethodHandles$Lookup.unreflectSetter",
        "java/lang/invoke/MethodHandles$Lookup.unreflectVarHandle",
        "jdk/internal/misc/Unsafe.objectFieldOffset(Ljava/lang/reflect/Field;)",
        "sun/misc/Unsafe.objectFieldOffset(Ljava/lang/reflect/Field;)",
        "java/util/concurrent/atomic/AtomicReferenceFieldUpdater.newUpdater",
    };

    private Set<String> rawWrites = Set.of();

    private Set<String> indirectlyWrittenFields() {
        return indirectlyWrittenFields(true);
    }

    private Set<String> indirectlyWrittenFields(boolean registered) {
        Set<String> out = ConcurrentHashMap.newKeySet();
        Map<String, Integer> writers = new ConcurrentHashMap<>();
        VarHandleTargetResolver handles = new VarHandleTargetResolver(resolver);
        List<Function> functions = new ArrayList<>();
        for (Function f : module.getFunctions()) {
            if (f.getEntryBlock() != null) functions.add(f);
        }
        LlvmUtil.parallelMapOrdered(functions, scheduler, f -> {
            for (BasicBlock block : f.getBlocks()) {
                for (Instruction inst : block.getInstructions()) {
                    if (inst.isPolymorphicSignature()) {
                        VarHandleTargetResolver.Target t = handles.resolveCallSite(inst);
                        if (t != null && t.kind() == VarHandleTargetResolver.Kind.INSTANCE_FIELD) {
                            String key = fieldKey(t.owner() + "." + t.fieldName());
                            if (key != null) out.add(key);
                        }
                        continue;
                    }
                    Opcode op = inst.getOpcode();
                    if (op != Opcode.CALL && op != Opcode.STATIC_CALL && op != Opcode.VIRTUAL_CALL
                            && op != Opcode.SPECIAL_CALL && op != Opcode.INTERFACE_CALL) continue;
                    String callee = LlvmUtil.extractCalleeName(inst);
                    if (callee == null) continue;
                    List<Value> ops = LlvmUtil.getCallArguments(inst);
                    for (String w : REFLECTIVE_WRITERS) {
                        if (callee.startsWith(w) && !constantUpdater(callee, ops)) writers.merge(w, 1, Integer::sum);
                    }
                    String cls = null, name = null;
                    if (callee.startsWith("jdk/internal/misc/Unsafe.objectFieldOffset")
                            || callee.startsWith("sun/misc/Unsafe.objectFieldOffset")) {
                        for (Value v : ops) {
                            if (!(v instanceof Constant c) || c.getValue() == null) continue;
                            if (c.getValue() instanceof String str) name = str;
                            else cls = c.getValue().toString();
                        }
                        if (cls == null || name == null) writers.merge("Unsafe.objectFieldOffset(dynamic)", 1, Integer::sum);
                    } else if (callee.startsWith("java/util/concurrent/atomic/AtomicReferenceFieldUpdater.newUpdater")) {
                        for (Value v : ops) {
                            if (!(v instanceof Constant c) || c.getValue() == null) continue;
                            if (c.getValue() instanceof String str) name = str;
                            else if (cls == null) cls = c.getValue().toString();
                        }
                    }
                    if (cls == null || name == null) continue;
                    String key = fieldKey(cls + "." + name);
                    if (key != null) out.add(key);
                }
            }
            return null;
        });
        int direct = out.size();
        rawWrites = Set.copyOf(out);
        Map<String, Integer> byPackage = new HashMap<>();
        int reflected = 0;
        if (registered && reflectInfo != null && !writers.isEmpty()) {
            for (var e : reflectInfo.getClassInfoMap().entrySet()) {
                for (var ref : e.getValue().getFields()) {
                    String key = fieldKey(e.getKey() + "." + ref.getName());
                    if (key == null || !out.add(key)) continue;
                    reflected++;
                    int slash = e.getKey().lastIndexOf('/');
                    byPackage.merge(slash < 0 ? "" : e.getKey().substring(0, slash), 1, Integer::sum);
                }
            }
        }
        List<Map.Entry<String, Integer>> top = new ArrayList<>(byPackage.entrySet());
        top.sort(Map.Entry.<String, Integer>comparingByValue().reversed());
        System.out.println("RefCount: indirect writes: " + direct + " field(s) by VarHandle/Unsafe/updater constants, "
            + reflected + " by reflection metadata; reflective writers " + writers
            + "; top packages " + top.subList(0, Math.min(10, top.size())));
        return out;
    }

    private static boolean constantUpdater(String callee, List<Value> ops) {
        if (!callee.startsWith("java/util/concurrent/atomic/AtomicReferenceFieldUpdater.newUpdater")) return false;
        boolean cls = false, name = false;
        for (Value v : ops) {
            if (!(v instanceof Constant c) || c.getValue() == null) continue;
            if (c.getValue() instanceof String) name = true;
            else cls = true;
        }
        return cls && name;
    }

    private Set<String> ancestors(String cls) {
        Set<String> out = new HashSet<>();
        ArrayDeque<String> work = new ArrayDeque<>();
        work.add(cls);
        while (!work.isEmpty()) {
            String c = work.poll();
            if (!out.add(c)) continue;
            ClassNode node = resolver.getClassNode(c);
            if (node == null) continue;
            if (node.getSuperName() != null && !node.getSuperName().equals(c)) work.add(node.getSuperName());
            if (node.getInterfaces() != null) {
                for (String i : node.getInterfaces()) if (i != null) work.add(i);
            }
        }
        out.add("java/lang/Object");
        return out;
    }

    private List<FieldNode> instanceReferenceFields(String cls) {
        List<FieldNode> out = new ArrayList<>();
        Set<String> seen = new HashSet<>();
        for (String c = cls; c != null && seen.add(c); ) {
            ClassNode node = resolver.getClassNode(c);
            if (node == null) break;
            if (node.getFields() != null) {
                for (FieldNode f : node.getFields()) {
                    String key = instanceReferenceField(c + "." + f.getName());
                    if (key == null) continue;
                    int dot = key.lastIndexOf('.');
                    FieldNode resolved = resolver.getField(key.substring(0, dot), key.substring(dot + 1));
                    if (resolved != null) out.add(resolved);
                }
            }
            c = node.getSuperName();
        }
        return out;
    }

    private List<FieldNode> closureFieldsAt(int site) {
        Type type = AllocationSite.byId(site).getType();
        return type instanceof Type.ReferenceType ref
                ? closureFields.getOrDefault(ref.getClassName(), List.of()) : List.of();
    }

    private Map<String, BitSet> callbackTargets(Map<Integer, List<Value>> captures) {
        Map<String, BitSet> targets = new HashMap<>();
        for (var entry : captures.entrySet()) {
            int id = entry.getKey();
            if (id == AllocationSite.UNKNOWN.getId() || entry.getValue().isEmpty()) continue;
            Value value = alias.getAllocationSiteToValue().get(AllocationSite.byId(id));
            if (!(value instanceof Temporary tmp) || tmp.getDefiningInstruction() == null
                    || !(tmp.getDefiningInstruction().getInvokedynamicData() instanceof InvokeDynamicInfo info)) continue;
            Set<String> interfaces = new HashSet<>(info.lambdaMarkerInterfaces());
            if (info.lambdaInterface() != null) interfaces.add(info.lambdaInterface());
            for (String iface : interfaces) {
                for (String parent : ancestors(iface)) {
                    if (!parent.equals("java/lang/Object")) {
                        targets.computeIfAbsent("capture:L" + parent + ";", k -> new BitSet()).set(id);
                    }
                }
            }
        }
        if (!targets.isEmpty() && closureFields.isEmpty()) {
            for (String cls : plan.getCountedClasses()) {
                List<FieldNode> fields = instanceReferenceFields(cls).stream()
                        .filter(f -> targets.containsKey("capture:" + f.getDescriptor())).toList();
                if (!fields.isEmpty()) closureFields.put(cls, fields);
            }
        }
        return targets;
    }

    private Map<Integer, List<Value>> closureCaptures() {
        List<Map<Integer, List<Value>>> parts = LlvmUtil.parallelMapOrdered(new ArrayList<>(module.getFunctions()), scheduler, function -> {
            Map<Integer, List<Value>> part = new HashMap<>();
            for (BasicBlock block : function.getBlocks()) {
                for (Instruction inst : block.getInstructions()) {
                    if (!LlvmUtil.isLambdaCreation(inst) || inst.getResult() == null) continue;
                    PointsToSet sites = alias.getPointsTo(inst.getResult());
                    if (sites == null) continue;
                    for (long c = sites.cursor(); sites.has(c); c = sites.next(c)) {
                        List<Value> values = part.computeIfAbsent(sites.id(c), k -> new ArrayList<>());
                        for (Value v : lambdaCaptures(inst)) if (isReference(v)) values.add(v);
                    }
                }
            }
            return part;
        });
        Map<Integer, List<Value>> out = new HashMap<>();
        for (Map<Integer, List<Value>> part : parts) {
            part.forEach((id, values) -> out.computeIfAbsent(id, k -> new ArrayList<>()).addAll(values));
        }
        return out;
    }

    private boolean mayHoldClosure(String desc) {
        if (desc == null) return true;
        int dims = 0;
        while (dims < desc.length() && desc.charAt(dims) == '[') dims++;
        if (dims >= desc.length() || desc.charAt(dims) != 'L' || !desc.endsWith(";")) return false;
        ClassNode node = resolver.getClassNode(desc.substring(dims + 1, desc.length() - 1));
        return node == null || node.isInterface();
    }

    private boolean addSiteTargets(PointsToGraph graph, Map<Integer, List<Value>> captures, PointsToSet pts,
                                   Map<String, Integer> index, BitSet out, BitSet visited) {
        if (unknownContents(pts)) return false;
        for (long c = pts.cursor(); pts.has(c); c = pts.next(c)) {
            int id = pts.id(c);
            Type t = AllocationSite.byId(id).getType();
            if (t == null || t.isUnknown()) return false;
            if (t.isNull()) continue;
            if (t instanceof Type.ReferenceType ref && ref.isClosure()) {
                if (visited.get(id)) continue;
                visited.set(id);
                List<Value> values = captures.get(id);
                if (values == null) return false;
                for (Value v : values) {
                    PointsToSet captured = alias.getPointsTo(v);
                    if (captured == null || captured.isEmpty()) {
                        if (v instanceof Constant k && k.getValue() == null || v.getType() != null && v.getType().isNull()) continue;
                        return false;
                    }
                    if (!addSiteTargets(graph, captures, captured, index, out, visited)) return false;
                }
                continue;
            }
            if (t.isArray() || (t.isReference() && t.getClassName() != null && t.getClassName().startsWith("["))) {
                if (visited.get(id)) continue;
                visited.set(id);
                for (FieldCell cell : graph.fieldCells(id)) {
                    if (PointsToGraph.ARRAY_ELEMENT_FIELD.equals(cell.field())
                            && !addSiteTargets(graph, captures, cell.get(), index, out, visited)) return false;
                }
                continue;
            }
            if (!t.isReference() || t.getClassName() == null) continue;
            Integer k = index.get(t.getClassName());
            if (k != null) out.set(k);
        }
        return true;
    }

    private static BitSet targetsOfDescriptor(String desc, Map<String, BitSet> byAncestor) {
        if (desc == null) return new BitSet();
        int dims = 0;
        while (dims < desc.length() && desc.charAt(dims) == '[') dims++;
        if (dims >= desc.length() || desc.charAt(dims) != 'L' || !desc.endsWith(";")) return new BitSet();
        String name = desc.substring(dims + 1, desc.length() - 1);
        if (dims > 0 && (name.equals("java/lang/Cloneable") || name.equals("java/io/Serializable"))) {
            name = "java/lang/Object";
        }
        BitSet targets = byAncestor.get(name);
        return targets == null ? new BitSet() : targets;
    }

    private static BitSet cyclicNodes(List<BitSet> edges) {
        int m = edges.size();
        int[] index = new int[m];
        Arrays.fill(index, -1);
        int[] low = new int[m];
        boolean[] onStack = new boolean[m];
        int[] stack = new int[m];
        int[] frameNode = new int[m];
        int[] frameNext = new int[m];
        BitSet cyclic = new BitSet();
        int counter = 0;
        int sp = 0;
        for (int s = 0; s < m; s++) {
            if (index[s] >= 0) continue;
            int fp = 0;
            index[s] = low[s] = counter++;
            stack[sp++] = s;
            onStack[s] = true;
            frameNode[fp] = s;
            frameNext[fp] = edges.get(s).nextSetBit(0);
            fp++;
            while (fp > 0) {
                int v = frameNode[fp - 1];
                int w = frameNext[fp - 1];
                if (w >= 0) {
                    frameNext[fp - 1] = edges.get(v).nextSetBit(w + 1);
                    if (index[w] < 0) {
                        index[w] = low[w] = counter++;
                        stack[sp++] = w;
                        onStack[w] = true;
                        frameNode[fp] = w;
                        frameNext[fp] = edges.get(w).nextSetBit(0);
                        fp++;
                    } else if (onStack[w]) {
                        low[v] = Math.min(low[v], index[w]);
                    }
                    continue;
                }
                fp--;
                if (fp > 0) {
                    int parent = frameNode[fp - 1];
                    low[parent] = Math.min(low[parent], low[v]);
                }
                if (low[v] != index[v]) continue;
                int top = sp;
                int x;
                do {
                    x = stack[--sp];
                    onStack[x] = false;
                } while (x != v);
                if (top - sp > 1) {
                    for (int k = sp; k < top; k++) cyclic.set(stack[k]);
                } else if (edges.get(v).get(v)) {
                    cyclic.set(v);
                }
            }
        }
        return cyclic;
    }

    private void markClosureSites(int n) {
        List<BitSet> parts = LlvmUtil.parallelMapOrdered(siteRanges(n), scheduler, r -> {
            BitSet part = new BitSet();
            for (int id = r[0]; id < r[1]; id++) {
                if (AllocationSite.byId(id).getType() instanceof Type.ReferenceType ref && ref.isClosure()) part.set(id);
            }
            return part;
        });
        for (BitSet part : parts) counted.or(part);
    }

    private BitSet freedSites() {
        BitSet out = new BitSet();
        int n = AllocationSite.count();
        for (Map.Entry<AllocationSite, Set<DestructionPoint>> e : lifetime.getDestructionPoints().entrySet()) {
            AllocationSite site = e.getKey();
            int id = site.getId();
            if (id >= 0 && id < n && AllocationSite.byId(id) == site) {
                if (e.getValue().isEmpty() || !e.getValue().stream().allMatch(point -> canPlaceHeapDestructor.test(site, point))) continue;
                out.set(id);
                continue;
            }
            for (DestructionPoint dp : e.getValue()) {
                if (!canPlaceHeapDestructor.test(site, dp)) continue;
                PointsToSet pts = alias.getPointsTo(dp.getObjectRef());
                for (long c = pts.cursor(); pts.has(c); c = pts.next(c)) out.set(pts.id(c));
            }
        }
        return out;
    }

    private BitSet heapStoredSites(int n) {
        PointsToGraph graph = alias.getGraph();
        BitSet out = new BitSet();
        List<BitSet[]> parts = LlvmUtil.parallelMapOrdered(siteRanges(n), scheduler, r -> {
            BitSet stored = new BitSet();
            BitSet erased = new BitSet();
            BitSet weak = new BitSet();
            for (int src = r[0]; src < r[1]; src++) {
                for (FieldCell cell : graph.fieldCells(src)) {
                    addAll(stored, cell.get());
                    if (PointsToGraph.ARRAY_ELEMENT_FIELD.equals(cell.field()) || canHoldErasedArray(fieldType(cell.field()))) {
                        addAll(erased, cell.get());
                    }
                    if (isWeakReferent(cell.field())) addAll(weak, cell.get());
                }
            }
            return new BitSet[]{stored, erased, weak};
        });
        for (BitSet[] part : parts) {
            out.or(part[0]);
            erasedArrayOwners.or(part[1]);
            weakTargets.or(part[2]);
        }
        graph.getStaticFieldPointsToMap().forEach((field, pts) -> {
            addAll(out, pts);
            if (canHoldErasedArray(fieldType(field))) addAll(erasedArrayOwners, pts);
        });
        out.clear(AllocationSite.UNKNOWN.getId());
        return out;
    }

    private void collectCapturedSites() {
        List<BitSet> parts = LlvmUtil.parallelMapOrdered(new ArrayList<>(module.getFunctions()), scheduler, function -> {
            BitSet part = new BitSet();
            for (BasicBlock block : function.getBlocks()) {
                for (Instruction inst : block.getInstructions()) {
                    if (inst.getOpcode() != Opcode.INVOKEDYNAMIC) continue;
                    for (Value value : lambdaCaptures(inst)) {
                        if (isReference(value)) addAll(part, alias.getPointsTo(value));
                    }
                }
            }
            return part;
        });
        for (BitSet part : parts) captured.or(part);
        captured.clear(AllocationSite.UNKNOWN.getId());
    }

    private static List<int[]> siteRanges(int n) {
        int chunk = Math.max(1, (n + 255) / 256);
        List<int[]> out = new ArrayList<>();
        for (int lo = 0; lo < n; lo += chunk) out.add(new int[]{lo, Math.min(n, lo + chunk)});
        return out;
    }

    private static void addAll(BitSet out, PointsToSet pts) {
        for (long c = pts.cursor(); pts.has(c); c = pts.next(c)) out.set(pts.id(c));
    }

    private String countableClass(Type t) {
        if (t == null || !t.isReference() || t.isArray() || t.isUnknown() || t.isNull()) return null;
        String cls = t.getClassName();
        if (cls == null || cls.isEmpty() || cls.charAt(0) == '[' || cls.startsWith("__Lambda_")) return null;
        ClassNode node = resolver.getClassNode(cls);
        if (node == null || node.isExternal() || node.isInterface() || (node.getAccess() & Opcodes.ACC_ABSTRACT) != 0) return null;
        for (String c = superOf(cls); c != null; c = superOf(c)) {
            ClassNode sup = resolver.getClassNode(c);
            if (sup == null || sup.isExternal()) return null;
        }
        return cls;
    }

    boolean uncountedLayout(String cls) {
        Set<String> seen = new HashSet<>();
        for (String c = cls; c != null; c = superOf(c)) {
            ClassNode node = resolver.getClassNode(c);
            if (node == null || node.isExternal() || !seen.add(c) || plan.isCounted(c)) return false;
        }
        return true;
    }

    private String superOf(String cls) {
        ClassNode node = resolver.getClassNode(cls);
        if (node == null) return null;
        String sup = node.getSuperName();
        return sup == null || sup.equals("java/lang/Object") || sup.equals(cls) ? null : sup;
    }

    private boolean maybeCountedType(Type t) {
        if (t == null || t.isUnknown()) return true;
        if (t.isArray()) {
            if (managesArrays) return true;
            String desc = arrayDescriptor(t);
            return desc != null && plan.getTrackedArrays().contains(desc);
        }
        if (t.isNull() || !t.isReference()) return false;
        String cls = t.getClassName();
        if (cls == null) return true;
        if (cls.startsWith("[")) return maybeCountedType(Type.array(cls));
        if (managesArrays && canHoldErasedArray(t)) return true;
        // Resolving a missing class installs a non-null external stub.
        return relatedTypes.contains(cls) || resolver.getClassNode(cls) == null || resolver.isMissingClass(cls);
    }

    private static boolean canHoldErasedArray(Type type) {
        if (type == null || type.isUnknown()) return true;
        if (!type.isReference()) return false;
        return switch (type.getClassName()) {
            case "java/lang/Object", "java/lang/Cloneable", "java/io/Serializable" -> true;
            case null, default -> false;
        };
    }

    private boolean maybeCounted(Value v) {
        if (v == null) return false;
        PointsToSet pts = alias.getPointsTo(v);
        if (holdsCounted(pts)) return true;
        return (pts.isEmpty() || pts.containsUnknown()) && maybeCountedType(v.getType());
    }

    private static boolean unknownContents(PointsToSet pts) {
        return pts == null || pts.isEmpty() || pts.containsUnknown();
    }

    private boolean maybeCountedContents(PointsToSet pts, Type declared) {
        if (holdsCounted(pts)) return true;
        return (pts == null || pts.isEmpty() || pts.containsUnknown()) && maybeCountedType(declared);
    }

    private Type fieldType(String raw) {
        if (raw == null) return null;
        int dot = raw.lastIndexOf('.');
        if (dot <= 0) return null;
        FieldNode f = resolver.getField(raw.substring(0, dot), raw.substring(dot + 1));
        return f == null ? null : f.getType();
    }

    private boolean holdsCounted(PointsToSet pts) {
        if (pts == null) return false;
        for (long c = pts.cursor(); pts.has(c); c = pts.next(c)) {
            if (counted.get(pts.id(c))) return true;
        }
        return false;
    }

    private void collectArrayTypes() {
        Set<String> seen = new HashSet<>();
        java.util.ArrayDeque<String> work = new java.util.ArrayDeque<>(plan.getCountedClasses());
        work.add("java/lang/Object");
        if (managesArrays) {
            work.add("java/lang/Cloneable");
            work.add("java/io/Serializable");
        }
        if (countsClosures) {
            for (ClassNode node : resolver.getClassMap().values()) {
                if (node.isInterface()) work.add(node.getName());
            }
        }
        while (!work.isEmpty()) {
            String c = work.poll();
            if (c == null || !seen.add(c)) continue;
            relatedTypes.add(c);
            plan.getCountedArrayTypes().add("[L" + c + ";");
            ClassNode node = resolver.getClassNode(c);
            if (node == null) continue;
            if (node.getSuperName() != null) work.add(node.getSuperName());
            if (node.getInterfaces() != null) work.addAll(node.getInterfaces());
        }
    }

    private record CountedSites(BitSet bits, List<Instruction> arrays, List<Instruction> fallback, boolean managesArrays) {}

    int releaseStaticallyOwnedArrays(Set<String> ownedFields, Set<Instruction> keepStores) {
        if (fallbackArrays.isEmpty()) return 0;
        BitSet candidates = new BitSet();
        for (Instruction allocation : fallbackArrays) {
            PointsToSet pts = alias.getPointsTo(allocation.getResult());
            for (long c = pts.cursor(); pts.has(c); c = pts.next(c)) candidates.set(pts.id(c));
        }
        PointsToGraph graph = alias.getGraph();
        BitSet owned = new BitSet();
        BitSet foreign = new BitSet();
        for (int src = 0; src < AllocationSite.count(); src++) {
            for (FieldCell cell : graph.fieldCells(src)) {
                boolean ownedField = ownedFields.contains(cell.field());
                PointsToSet pts = cell.get();
                for (long c = pts.cursor(); pts.has(c); c = pts.next(c)) {
                    int id = pts.id(c);
                    if (candidates.get(id)) (ownedField ? owned : foreign).set(id);
                }
            }
        }
        graph.getStaticFieldPointsToMap().forEach((field, pts) -> {
            for (long c = pts.cursor(); pts.has(c); c = pts.next(c)) foreign.set(pts.id(c));
        });
        owned.andNot(foreign);
        owned.andNot(lifetime.getReturnedSites().stream().mapToInt(AllocationSite::getId)
            .collect(BitSet::new, BitSet::set, BitSet::or));
        for (Map.Entry<AllocationSite, Set<DestructionPoint>> e : lifetime.getDestructionPoints().entrySet()) {
            if (!e.getValue().isEmpty()) owned.clear(e.getKey().getId());
        }
        int released = 0;
        BitSet releasedSites = new BitSet();
        for (Instruction allocation : fallbackArrays) {
            PointsToSet pts = alias.getPointsTo(allocation.getResult());
            boolean all = !pts.isEmpty();
            for (long c = pts.cursor(); all && pts.has(c); c = pts.next(c)) all = owned.get(pts.id(c));
            if (all && !allocation.isRcCyclic()) {
                allocation.setContainerOwnedArray(true);
                allocation.setRcManagedArray(false);
                for (long c = pts.cursor(); pts.has(c); c = pts.next(c)) releasedSites.set(pts.id(c));
                released++;
            }
        }
        containedSites.or(releasedSites);
        if (released > 0) remarkStores(releasedSites, keepStores);
        System.out.println("RefCount: " + (fallbackArrays.size() - released) + " array allocation(s) counted as fallback, "
            + released + " left to container-array ownership");
        return released;
    }

    private record Holders(List<String> arrayTypes, List<String[]> fields) {}

    private void collectHolders(int n) {
        PointsToGraph graph = alias.getGraph();
        List<Holders> parts = LlvmUtil.parallelMapOrdered(siteRanges(n), scheduler, r -> {
            Holders part = new Holders(new ArrayList<>(), new ArrayList<>());
            for (int src = r[0]; src < r[1]; src++) collectHolders(graph, src, part);
            return part;
        });
        for (Holders part : parts) {
            plan.getCountedArrayTypes().addAll(part.arrayTypes());
            for (String[] field : part.fields()) {
                plan.getCountedFields().computeIfAbsent(field[0], k -> new HashSet<>()).add(field[1]);
            }
        }
        if (countsClosures) collectDeclaredHolders();
    }

    private void collectDeclaredHolders() {
        for (String cls : plan.getCountedClasses()) {
            Set<String> seen = new HashSet<>();
            for (String c = cls; c != null && seen.add(c); ) {
                ClassNode node = resolver.getClassNode(c);
                if (node == null || node.isExternal()) break;
                if (node.getFields() != null) {
                    for (FieldNode f : node.getFields()) {
                        if ((f.getAccess() & Opcodes.ACC_STATIC) != 0 || !maybeCountedType(f.getType())) continue;
                        String key = instanceReferenceField(c + "." + f.getName());
                        if (key != null) plan.getCountedFields().computeIfAbsent(cls, k -> new HashSet<>()).add(key);
                    }
                }
                c = node.getSuperName();
            }
        }
    }

    private void collectHolders(PointsToGraph graph, int src, Holders part) {
        Type t = AllocationSite.byId(src).getType();
        if (t == null || t.isUnknown() || t.isNull()) return;
        boolean arrayClass = t.isReference() && t.getClassName() != null && t.getClassName().startsWith("[");
        for (FieldCell cell : graph.fieldCells(src)) {
            if (!holdsCounted(cell.get()) && !(managesArrays && maybeCountedType(fieldType(cell.field())))) continue;
            if (t.isArray() || arrayClass) {
                if (PointsToGraph.ARRAY_ELEMENT_FIELD.equals(cell.field())) {
                    Value allocation = alias.getAllocationSiteToValue().get(AllocationSite.byId(src));
                    Type valueType = allocation == null ? null : allocation.getType();
                    Type arrayType = valueType != null && valueType.isArray() ? valueType : t;
                    String desc = arrayClass ? t.getClassName() : arrayDescriptor(arrayType);
                    if (desc != null && desc.length() > 1 && (desc.charAt(1) == 'L' || desc.charAt(1) == '[')) {
                        part.arrayTypes().add(desc);
                    }
                }
                continue;
            }
            if (!t.isReference() || t.getClassName() == null || t.getClassName().startsWith("__Lambda_")) continue;
            String key = instanceReferenceField(cell.field());
            if (key != null && declaredIn(t.getClassName(), key.substring(0, key.lastIndexOf('.')))) {
                part.fields().add(new String[]{t.getClassName(), key});
            }
        }
    }

    private boolean declaredIn(String cls, String owner) {
        Set<String> seen = new HashSet<>();
        for (String c = cls; c != null && seen.add(c); ) {
            if (c.equals(owner)) return true;
            ClassNode node = resolver.getClassNode(c);
            c = node == null ? null : node.getSuperName();
        }
        return false;
    }

    private String instanceReferenceField(String raw) {
        String key = fieldKey(raw);
        return key == null || plan.getWeakFields().contains(key) ? null : key;
    }

    private String fieldKey(String raw) {
        if (raw == null) return null;
        String key = fieldKeys.computeIfAbsent(raw, r -> {
            String resolved = resolvedReferenceField(r);
            return resolved == null ? "" : resolved;
        });
        return key.isEmpty() ? null : key;
    }

    private String resolvedReferenceField(String raw) {
        if (raw == null) return null;
        int dot = raw.lastIndexOf('.');
        if (dot <= 0) return null;
        FieldNode f = resolver.getField(raw.substring(0, dot), raw.substring(dot + 1));
        if (f == null || f.getOwner() == null || (f.getAccess() & Opcodes.ACC_STATIC) != 0) return null;
        String d = f.getDescriptor();
        if (d == null || (d.charAt(0) != 'L' && d.charAt(0) != '[')) return null;
        if (WEAK_OWNER.equals(f.getOwner()) && WEAK_FIELD.equals(f.getName())) return null;
        return f.getOwner() + "." + f.getName();
    }

    static String arrayDescriptor(Type t) {
        if (t == null || !t.isArray()) return null;
        Type e = t.getElementType();
        if (e == null) return null;
        if (e.isArray()) {
            String inner = arrayDescriptor(e);
            return inner == null ? null : "[" + inner;
        }
        if (e.isReference() && e.getClassName() != null) return "[L" + e.getClassName() + ";";
        if (e.isPrimitive() && !e.isVoid()) return "[" + primitiveDescriptor(e);
        return null;
    }

    private void remarkStores(BitSet releasedSites, Set<Instruction> keepStores) {
        counted.andNot(releasedSites);
        for (Function f : module.getFunctions()) {
            if (f.getEntryBlock() == null) continue;
            for (BasicBlock block : f.getBlocks()) {
                for (Instruction inst : block.getInstructions()) {
                    if (!keepStores.contains(inst)) inst.setRcStore(false);
                    inst.setRcHold(-1);
                }
            }
            f.setRcHolds(0);
        }
        pinned.clear();
        weakStores = 0;
        borrowedLoads = 0;
        returnedParameters.clear();
        int stores = markStores();
        System.out.println("RefCount: " + releasedSites.cardinality() + " owned array site(s) uncounted, "
            + stores + " counted store(s) after re-marking");
    }

    private int markStores() {
        List<Function> functions = new ArrayList<>();
        for (Function f : module.getFunctions()) {
            if (f.getEntryBlock() != null) functions.add(f);
        }
        // Resolve weak loads before inferring which parameter owns a returned value.
        List<int[]> stores = LlvmUtil.parallelMapOrdered(functions, scheduler, this::markFunctionStoreFlags);
        Map<String, List<Function>> waiting = new HashMap<>();
        ArrayDeque<Function> pending = new ArrayDeque<>(functions);
        while (!pending.isEmpty()) {
            Function f = pending.removeFirst();
            if (f.getTryCatchRanges() != null && !f.getTryCatchRanges().isEmpty()) continue;
            int parameter = f.getBlocks().size() == 1
                    && f.getEntryBlock().getTerminator() instanceof ReturnTerminator ret
                    ? returnedParameter(f, ret.getValue(), waiting) : commonReturnedParameter(f);
            if (parameter < 0) continue;
            returnedParameters.put(f.getName(), parameter);
            List<Function> callers = waiting.remove(f.getName());
            if (callers != null) pending.addAll(callers);
        }
        collectStaticRoots(functions);
        collectFinalStatics(functions);
        writeSummary = FieldWriteSummary.build(module, resolver, inst -> fieldKey(extractFieldName(inst)), scheduler);
        List<int[]> counts = LlvmUtil.parallelMapOrdered(functions, scheduler, this::markFunctionStores);
        int marked = 0;
        for (int i = 0; i < functions.size(); i++) {
            int[] c = counts.get(i);
            marked += stores.get(i)[0];
            weakStores += stores.get(i)[1];
            borrowedLoads += c[3];
            if (c[2] > 0) pinned.add(functions.get(i));
        }
        return marked;
    }

    private Set<String> finalStatics = Set.of();

    private void collectFinalStatics(List<Function> functions) {
        Map<String, Integer> writes = new HashMap<>();
        Set<String> loaded = new HashSet<>();
        for (Function f : functions) {
            for (BasicBlock block : f.getBlocks()) {
                for (Instruction inst : block.getInstructions()) {
                    if (inst.getOpcode() == Opcode.PUT_STATIC) writes.merge(extractFieldName(inst), 1, Integer::sum);
                    else if (inst.getOpcode() == Opcode.GET_STATIC && isReference(inst.getResult())) loaded.add(extractFieldName(inst));
                }
            }
        }
        Set<String> out = new HashSet<>();
        for (String key : loaded) {
            if (key == null || writes.getOrDefault(key, 0) > 1) continue;
            int dot = key.lastIndexOf('.');
            if (dot <= 0 || key.startsWith("java/lang/System.")) continue;
            FieldNode field = resolver.getField(key.substring(0, dot), key.substring(dot + 1));
            if (field == null || "java/lang/System".equals(field.getOwner())) continue;
            int acc = field.getAccess();
            if ((acc & Opcodes.ACC_STATIC) != 0 && (acc & Opcodes.ACC_FINAL) != 0 && (acc & Opcodes.ACC_VOLATILE) == 0) out.add(key);
        }
        finalStatics = out;
        System.out.println("RefCount: " + out.size() + " static final reference field(s) loaded without holds");
    }

    // Keep the counted static store. Only its direct value is rooted for the class lifetime.
    private void collectStaticRoots(List<Function> functions) {
        staticRoots.clear();
        Set<String> excluded = new HashSet<>();
        if (reflectInfo != null) excluded.addAll(reflectInfo.staticFieldKeys(resolver::getField));
        Set<String> written = new HashSet<>();
        VarHandleTargetResolver handles = new VarHandleTargetResolver(resolver);
        for (Function f : functions) {
            for (BasicBlock block : f.getBlocks()) {
                for (Instruction inst : block.getInstructions()) {
                    if (inst.isPolymorphicSignature()) {
                        VarHandleTargetResolver.Target target = handles.resolveCallSite(inst);
                        if (target != null && target.kind() == VarHandleTargetResolver.Kind.STATIC_FIELD)
                            excluded.add(target.owner() + "." + target.fieldName());
                    }
                    if (inst.getOpcode() != Opcode.PUT_STATIC) continue;
                    String key = extractFieldName(inst);
                    if (key == null) continue;
                    if (!written.add(key) || !inst.isRcStore()) {
                        excluded.add(key);
                        continue;
                    }
                    int dot = key.lastIndexOf('.');
                    if (dot <= 0) continue;
                    String owner = key.substring(0, dot);
                    if (owner.equals("java/lang/System") || !owner.equals(f.getOwnerClass())
                            || !f.getName().equals(LlvmRuntime.mangleMethod(owner, "<clinit>", "()V"))
                            || !forwardOnly(f)) continue;
                    FieldNode field = resolver.getField(owner, key.substring(dot + 1));
                    int flags = Opcodes.ACC_STATIC | Opcodes.ACC_FINAL;
                    if (field != null && owner.equals(field.getOwner())
                            && (field.getAccess() & (flags | Opcodes.ACC_VOLATILE)) == flags) staticRoots.add(key);
                }
            }
        }
        staticRoots.removeAll(excluded);
    }

    private int[] markFunctionStoreFlags(Function f) {
        int marked = 0;
        int[] weak = new int[1];
        for (BasicBlock block : f.getBlocks()) {
            for (Instruction inst : block.getInstructions()) {
                if (inst.getOpcode() == Opcode.GET_FIELD && isWeakField(extractFieldName(inst))) {
                    inst.setRcWeak(true);
                }
                if (markStore(inst, weak)) marked++;
            }
        }
        return new int[]{marked, weak[0]};
    }

    // Fluent methods can branch or throw, but every normal exit must return the same argument.
    static int commonReturnedParameter(Function f) {
        Set<Integer> overwritten = new HashSet<>();
        for (BasicBlock block : f.getBlocks()) {
            for (Instruction inst : block.getInstructions()) {
                if (inst.getOpcode() != Opcode.LOAD && inst.getLocalIndex() >= 0)
                    overwritten.add(inst.getLocalIndex());
            }
        }
        int ordinal = -1;
        for (BasicBlock block : f.getBlocks()) {
            if (!(block.getTerminator() instanceof ReturnTerminator ret)) continue;
            Value value = ret.getValue();
            if (!isReference(value)) return -1;
            int slot = -1;
            if (value instanceof Temporary tmp) {
                Instruction load = tmp.getDefiningInstruction();
                if (load == null || load.getResult() != tmp || load.getOpcode() != Opcode.LOAD
                        || load.isRcWeak() || load.isRcManagedArray() || load.getLocalIndex() < 0
                        || overwritten.contains(load.getLocalIndex())) return -1;
                slot = load.getLocalIndex();
            }
            int index = -1;
            for (int i = 0; i < f.getParameters().size(); i++) {
                Parameter param = f.getParameters().get(i);
                if (param == value || (slot >= 0 && param.getIndex() == slot && param.getType().equals(value.getType()))) {
                    index = i;
                    break;
                }
            }
            if (index < 0 || (ordinal >= 0 && ordinal != index)) return -1;
            ordinal = index;
        }
        return ordinal;
    }

    // Trace backwards through one straight-line method. A LOAD sees the
    // most recent STORE, or the entry parameter if the slot was untouched.
    // Slot numbers and call argument ordinals differ after long/double.
    private int returnedParameter(Function f, Value returned, Map<String, List<Function>> waiting) {
        if (!isReference(returned)) return -1;
        int slot = -1;
        List<Instruction> instructions = f.getEntryBlock().getInstructions();
        for (int i = instructions.size() - 1; i >= 0; i--) {
            Instruction inst = instructions.get(i);
            if (slot >= 0) {
                if (inst.getOpcode() != Opcode.STORE || inst.getLocalIndex() != slot) continue;
                slot = -1;
            } else if (inst.getResult() != returned) continue;
            if (inst.getOpcode() == Opcode.STATIC_CALL || inst.getOpcode() == Opcode.SPECIAL_CALL
                    || inst.getOpcode() == Opcode.VIRTUAL_CALL || inst.getExactCallee() != null) {
                // Follow exact forwarding calls only. Recursive chains without
                // a proven identity return never acquire a summary.
                Value argument = borrowedArgument(inst);
                if (argument == null) {
                    String raw = LlvmUtil.analysisCalleeName(inst);
                    if (raw != null && raw.contains(".")) {
                        String name = LlvmRuntime.mangleCallable(raw);
                        if (!returnedParameters.containsKey(name) && module.getFunction(name) != null)
                            waiting.computeIfAbsent(name, unused -> new ArrayList<>()).add(f);
                    }
                    return -1;
                }
                returned = argument;
                continue;
            }
            // A strong final field is rooted for the lifetime of its owner.
            // This summary describes lifetime only, never pointer equality.
            if (inst.getOpcode() == Opcode.GET_FIELD && isBorrowCandidate(inst) && isFinalFieldLoad(inst)) {
                returned = inst.getOperands().getFirst();
                if (!isReference(returned)) return -1;
                continue;
            }
            if (inst.getOpcode() == Opcode.LOAD) {
                slot = inst.getLocalIndex();
                if (slot < 0) return -1;
                continue;
            }
            if ((inst.getOpcode() != Opcode.STORE && inst.getOpcode() != Opcode.CHECKCAST
                    && inst.getOpcode() != Opcode.CAST)
                    || inst.getOperands().isEmpty()) return -1;
            returned = inst.getOperands().getFirst();
            if (!isReference(returned)) return -1;
        }
        for (int i = 0; i < f.getParameters().size(); i++) {
            Parameter p = f.getParameters().get(i);
            if (isReference(p) && (slot >= 0 ? p.getIndex() == slot : p == returned)) return i;
        }
        return -1;
    }

    // Only direct calls may use this summary. A points-to hint cannot prove
    // that an overriding method borrows from the same argument.
    private Value borrowedArgument(Instruction call) {
        boolean stat = call.getOpcode() == Opcode.STATIC_CALL;
        if (returnedParameters.isEmpty() || call.isPolymorphicSignature()
                || (!stat && call.getOpcode() != Opcode.SPECIAL_CALL && call.getOpcode() != Opcode.VIRTUAL_CALL
                    && call.getExactCallee() == null)) return null;
        String raw = LlvmUtil.analysisCalleeName(call);
        if (raw == null || !raw.contains(".")) return null;
        String symbol = LlvmRuntime.mangleCallable(raw);
        Integer idx = returnedParameters.get(symbol);
        if (idx == null) return null;
        Function target = module.getFunction(symbol);
        if (target == null || !target.getName().equals(symbol) || target.isJniNative()
                || module.getFunction("__jnative_" + symbol) != null
                || call.getOperands().size() != target.getParameters().size() + 1) return null;
        if (!stat && call.getExactCallee() == null) {
            int dot = raw.lastIndexOf('.'), paren = raw.indexOf('(');
            if (dot <= 0 || paren <= dot || !raw.substring(0, dot).equals(target.getOwnerClass())) return null;
            String owner = target.getOwnerClass();
            var method = resolver.getMethodNode(owner, raw.substring(dot + 1, paren), raw.substring(paren));
            if (method == null || method.isStatic() || (method.getAccess() & Opcodes.ACC_NATIVE) != 0) return null;
            if ((method.getAccess() & (Opcodes.ACC_PRIVATE | Opcodes.ACC_FINAL)) == 0) {
                ClassNode cls = resolver.getClassNode(owner);
                if (cls == null || (cls.getAccess() & Opcodes.ACC_FINAL) == 0) return null;
            }
        }
        return call.getOperands().get(!stat && idx == 0 ? 0 : idx + 1);
    }

    private static boolean forwardOnly(Function f) {
        if (f.getEntryBlock() == null || (f.getTryCatchRanges() != null && !f.getTryCatchRanges().isEmpty())) return false;
        if (f.getBlocks().size() == 1) return f.getEntryBlock().getTerminator() != null
                && f.getEntryBlock().getTerminator().getTargets().isEmpty();
        Set<BasicBlock> seen = Collections.newSetFromMap(new IdentityHashMap<>());
        for (BasicBlock block : f.getBlocks()) {
            if (block.getTerminator() == null) return false;
            seen.add(block);
            for (BasicBlock target : block.getTerminator().getTargets()) if (seen.contains(target)) return false;
        }
        return true;
    }

    int[] markFunctionStores(Function f) {
        int next = 0;
        Map<Integer, Integer> localHolds = new java.util.HashMap<>();
        Set<Instruction> borrowed = borrowedLoads(f);
        // A caller keeps its arguments alive for the entire invocation, including loop backedges.
        Set<Integer> arguments = new HashSet<>();
        for (Parameter p : f.getParameters()) {
            if (p.getIndex() >= 0 && (p.getType().isReference() || p.getType().isArray())) arguments.add(p.getIndex());
        }
        for (BasicBlock block : f.getBlocks()) {
            if (arguments.isEmpty()) break;
            for (Instruction inst : block.getInstructions()) {
                if (inst.getOpcode() != Opcode.LOAD) arguments.remove(inst.getLocalIndex());
            }
        }
        boolean noHandlers = f.getTryCatchRanges() == null || f.getTryCatchRanges().isEmpty();
        Set<BasicBlock> repeating = noHandlers && !forwardOnly(f)
                ? ScalarReplacer.computeLoopBlocks(f) : Set.of();
        // Dedicated SSA roots survive to exit if their definition cannot run twice.
        Set<Value> rooted = Collections.newSetFromMap(new IdentityHashMap<>());
        Set<Integer> rootedLocals = new HashSet<>();
        BasicBlock previous = null;
        for (BasicBlock block : f.getBlocks()) {
            boolean singleVisit = noHandlers && !repeating.contains(block);
            // Dedicated holds dominate the next block only along a unique incoming edge.
            if (!singleVisit || previous == null || block == f.getEntryBlock()
                    || block.getPredecessors().size() != 1 || block.getPredecessors().getFirst() != previous) {
                rooted.clear();
                rootedLocals.clear();
            }
            previous = singleVisit ? block : null;
            for (Instruction inst : block.getInstructions()) {
                Value res = inst.getResult();
                if (inst.getOpcode() == Opcode.LOAD && arguments.contains(inst.getLocalIndex())
                        && isReference(res) && !inst.isRcWeak() && !inst.isRcManagedArray()) {
                    rooted.add(res);
                    borrowed.add(inst);
                    continue;
                }
                if (inst.getOpcode() == Opcode.GET_STATIC && isReference(res) && !inst.isRcWeak()
                        && !inst.isRcManagedArray() && (staticRoots.contains(extractFieldName(inst))
                            || finalStatics.contains(extractFieldName(inst)))) {
                    if (singleVisit) rooted.add(res);
                    continue;
                }
                if (borrowed.contains(inst)) {
                    // A final field of an already protected object remains
                    // borrowed through local copies and reference casts. A
                    // mutable field is protected only for its checked window.
                    if (singleVisit && isFinalFieldLoad(inst)) {
                        Value owner = inst.getOperands().getFirst();
                        if (owner instanceof Parameter || rooted.contains(owner)) rooted.add(res);
                    }
                    continue;
                }
                // In a repeating block only caller roots and their exact aliases survive backedges.
                if (isReference(res) && !inst.isRcWeak() && !inst.isRcManagedArray()) {
                    Value argument = borrowedArgument(inst);
                    if (argument != null && (argument instanceof Parameter || rooted.contains(argument))) {
                        rooted.add(res);
                        continue;
                    }
                    if (singleVisit && inst.getOpcode() == Opcode.LOAD && rootedLocals.contains(inst.getLocalIndex())) {
                        rooted.add(res);
                        continue;
                    }
                    if ((inst.getOpcode() == Opcode.CHECKCAST || inst.getOpcode() == Opcode.CAST)
                            && !inst.getOperands().isEmpty() && isReference(inst.getOperands().getFirst())) {
                        Value source = inst.getOperands().getFirst();
                        if (source instanceof Parameter || rooted.contains(source)) {
                            rooted.add(res);
                            continue;
                        }
                    }
                }
                if (inst.getOpcode() == Opcode.STORE) {
                    Value stored = inst.getOperands().isEmpty() ? null : inst.getOperands().getFirst();
                    if (singleVisit && inst.getLocalIndex() >= 0) {
                        rootedLocals.remove(inst.getLocalIndex());
                        if (isReference(stored) && (stored instanceof Parameter || rooted.contains(stored))) {
                            rootedLocals.add(inst.getLocalIndex());
                            if (isReference(res)) rooted.add(res);
                            // An existing slot must still overwrite its old reference.
                            if (!localHolds.containsKey(inst.getLocalIndex())) continue;
                        }
                    }
                    if (inst.getLocalIndex() >= 0 && isReference(stored) && maybeCounted(stored)) {
                        Integer k = localHolds.get(inst.getLocalIndex());
                        if (k == null) {
                            k = next++;
                            localHolds.put(inst.getLocalIndex(), k);
                        }
                        inst.setRcHold(k);
                    }
                } else if (isReference(res) && !(inst.getOpcode() == Opcode.NEW && inst.isStackAllocated())
                        && (inst.isRcManagedArray() || inst.isRcWeak()
                            || (countsClosures && LlvmUtil.isLambdaCreation(inst)) || maybeCounted(res))) {
                    // Stack objects stay in the frame arena until unwind. Their
                    // field cleanup remains on the separate stack-drop list.
                    inst.setRcHold(next++);
                    if (singleVisit) {
                        rooted.add(res);
                        // A dedicated hold protects repeated reads until the local is overwritten.
                        if (inst.getOpcode() == Opcode.LOAD && inst.getLocalIndex() >= 0
                                && !inst.isRcWeak() && !inst.isRcManagedArray()) {
                            rootedLocals.add(inst.getLocalIndex());
                        }
                    }
                }
                if (inst.getOpcode() == Opcode.NEW && isCountedType(res == null ? null : res.getType())) {
                    if (mayBeWeakTarget(res)) {
                        inst.setRcWeak(true);
                    }
                }
            }
        }
        f.setRcHolds(next);
        return new int[]{0, 0, next, borrowed.size()};
    }

    private boolean markStore(Instruction inst, int[] weak) {
        List<Value> ops = inst.getOperands();
        switch (inst.getOpcode()) {
            case PUT_FIELD -> {
                if (ops.size() < 3 || !isReference(ops.get(2))) return false;
                Value field = ops.get(1);
                if (field instanceof Constant c && c.getType() == Type.INT) {
                    if (!maybeCounted(ops.get(2))) return false;
                    inst.setRcStore(true);
                    return true;
                }
                String raw = extractFieldName(inst);
                if (isWeakField(raw)) {
                    inst.setRcWeak(true);
                    weak[0]++;
                    return false;
                }
                String holderKey = fieldKey(raw);
                if (holderKey != null && trackedHolderFields.contains(holderKey)) {
                    inst.setRcStore(true);
                    return true;
                }
                PointsToSet old = alias.getFieldPointsToForSites(alias.getPointsTo(ops.getFirst()), raw);
                Type type = fieldType(raw);
                if (!maybeCounted(ops.get(2)) && !maybeCountedContents(old, type)
                        && !(managesArrays && unknownContents(old) && maybeCountedType(type))) return false;
                inst.setRcStore(true);
                return true;
            }
            case ASTORE -> {
                if (ops.size() < 3 || !isReference(ops.get(2))) return false;
                if (maybeCounted(ops.getFirst())) {
                    inst.setRcStore(true);
                    return true;
                }
                PointsToSet old = alias.getFieldPointsToForSites(alias.getPointsTo(ops.getFirst()), PointsToGraph.ARRAY_ELEMENT_FIELD);
                Type arr = ops.getFirst().getType();
                Type element = arr != null && arr.isArray() ? arr.getElementType() : null;
                if (!maybeCounted(ops.get(2)) && !maybeCountedContents(old, element)
                        && !(managesArrays && unknownContents(old) && maybeCountedType(element))) return false;
                inst.setRcStore(true);
                return true;
            }
            case PUT_STATIC -> {
                if (ops.size() < 2 || !isReference(ops.get(1))) return false;
                PointsToSet old = alias.getStaticFieldPointsTo(extractFieldName(inst));
                Type type = fieldType(extractFieldName(inst));
                if (!maybeCounted(ops.get(1)) && !maybeCountedContents(old, type)
                        && !(managesArrays && unknownContents(old) && maybeCountedType(type))) return false;
                inst.setRcStore(true);
                return true;
            }
            default -> {
                return false;
            }
        }
    }

    private boolean mayBeWeakTarget(Value value) {
        PointsToSet sites = alias.getPointsTo(value);
        if (weakTargets.get(AllocationSite.UNKNOWN.getId())) return true;
        for (long c = sites.cursor(); sites.has(c); c = sites.next(c)) {
            if (weakTargets.get(sites.id(c))) return true;
        }
        return false;
    }

    private boolean isWeakReferent(String raw) {
        if (raw == null || !raw.endsWith("." + WEAK_FIELD)) return false;
        int dot = raw.lastIndexOf('.');
        FieldNode f = resolver.getField(raw.substring(0, dot), raw.substring(dot + 1));
        return f != null && WEAK_OWNER.equals(f.getOwner());
    }

    private static boolean isReference(Value v) {
        if (v == null || v.getType() == null) return false;
        Type t = v.getType();
        return t.isReference() || t.isArray() || t.isNull() || t.isUnknown();
    }

    private boolean isWeakField(String raw) {
        if (isWeakReferent(raw)) return true;
        String key = fieldKey(raw);
        return key != null && plan.getWeakFields().contains(key);
    }

    private record Use(BasicBlock block, int index, Instruction inst) {}

    private Set<Instruction> borrowedLoads(Function f) {
        Map<Value, List<Use>> uses = new IdentityHashMap<>();
        for (BasicBlock b : f.getBlocks()) {
            List<Instruction> insts = b.getInstructions();
            for (int i = 0; i < insts.size(); i++) {
                Instruction inst = insts.get(i);
                for (Value v : inst.getOperands()) {
                    if (v instanceof Temporary) uses.computeIfAbsent(v, k -> new ArrayList<>()).add(new Use(b, i, inst));
                }
            }
            Value tv = terminatorValue(b.getTerminator());
            if (tv instanceof Temporary) uses.computeIfAbsent(tv, k -> new ArrayList<>()).add(new Use(b, insts.size(), null));
        }
        Set<Instruction> whole = Collections.newSetFromMap(new IdentityHashMap<>());
        for (boolean grew = true; grew; ) {
            grew = false;
            for (BasicBlock b : f.getBlocks()) {
                for (Instruction inst : b.getInstructions()) {
                    if (whole.contains(inst) || !isBorrowCandidate(inst) || !isFinalFieldLoad(inst)) continue;
                    Value owner = inst.getOperands().getFirst();
                    if (owner instanceof Parameter || owner instanceof Constant
                            || (owner instanceof Temporary t && whole.contains(t.getDefiningInstruction()))) {
                        whole.add(inst);
                        grew = true;
                    }
                }
            }
        }
        Map<Instruction, Integer> windows = new IdentityHashMap<>();
        for (BasicBlock b : f.getBlocks()) {
            List<Instruction> insts = b.getInstructions();
            for (int i = 0; i < insts.size(); i++) {
                Instruction inst = insts.get(i);
                if (!isBorrowCandidate(inst)) continue;
                if (whole.contains(inst)) {
                    windows.put(inst, Integer.MAX_VALUE);
                    continue;
                }
                List<Use> us = uses.getOrDefault(inst.getResult(), List.of());
                int last = i;
                boolean ok = true;
                for (Use u : us) {
                    if (u.block() != b || u.index() <= i) {
                        ok = false;
                        break;
                    }
                    last = Math.max(last, u.index());
                }
                if (!ok) continue;
                boolean stable = isFinalFieldLoad(inst);
                if (!stable) {
                    if (!threadConfined(inst.getOperands().getFirst())) continue;
                    if (!quietWindow(insts, i, last, inst)) continue;
                }
                windows.put(inst, last);
            }
        }
        boolean changed = true;
        while (changed) {
            changed = false;
            for (Iterator<Map.Entry<Instruction, Integer>> it = windows.entrySet().iterator(); it.hasNext(); ) {
                Map.Entry<Instruction, Integer> e = it.next();
                if (!ownerProtected(e.getKey().getOperands().getFirst(), e.getValue(), windows)) {
                    it.remove();
                    changed = true;
                }
            }
        }
        Set<Instruction> borrowed = Collections.newSetFromMap(new IdentityHashMap<>());
        borrowed.addAll(windows.keySet());
        // A dedicated LOAD hold remains valid for this execution of the
        // block. Keep roots at joins, back edges and exception boundaries.
        if (f.getBlocks().size() > 1 && (f.getTryCatchRanges() == null || f.getTryCatchRanges().isEmpty())) {
            Set<Integer> protectedSlots = new HashSet<>();
            for (BasicBlock block : f.getBlocks()) {
                protectedSlots.clear();
                for (Instruction inst : block.getInstructions()) {
                    int slot = inst.getLocalIndex();
                    if (slot < 0) continue;
                    if (inst.getOpcode() != Opcode.LOAD) {
                        protectedSlots.remove(slot);
                        continue;
                    }
                    Value result = inst.getResult();
                    if (!(result instanceof Temporary) || !isReference(result) || inst.isRcWeak()
                            || inst.isRcManagedArray() || !maybeCounted(result)) continue;
                    if (protectedSlots.add(slot)) continue;
                    boolean local = true;
                    for (Use use : uses.getOrDefault(result, List.of())) {
                        if (use.block() != block || use.inst() == null || use.inst().getOpcode() == Opcode.PHI) {
                            local = false;
                            break;
                        }
                    }
                    if (local) borrowed.add(inst);
                }
            }
        }
        return borrowed;
    }

    private static Value terminatorValue(Terminator t) {
        if (t instanceof ReturnTerminator r) return r.getValue();
        if (t instanceof ThrowTerminator th) return th.getException();
        if (t instanceof CondBranchTerminator c) return c.getCondition();
        return null;
    }

    private boolean isBorrowCandidate(Instruction inst) {
        if (inst.isRcWeak() || inst.isRcManagedArray() || !isReference(inst.getResult())) return false;
        List<Value> ops = inst.getOperands();
        return switch (inst.getOpcode()) {
            case GET_FIELD -> ops.size() >= 2 && !(ops.get(1) instanceof Constant c && c.getType() == Type.INT)
                && fieldKey(extractFieldName(inst)) != null;
            case ALOAD -> ops.size() >= 2;
            default -> false;
        };
    }

    private boolean isFinalFieldLoad(Instruction inst) {
        if (inst.getOpcode() != Opcode.GET_FIELD) return false;
        String key = fieldKey(extractFieldName(inst));
        if (key == null) return false;
        int dot = key.lastIndexOf('.');
        FieldNode field = resolver.getField(key.substring(0, dot), key.substring(dot + 1));
        return field != null && (field.getAccess() & Opcodes.ACC_FINAL) != 0 && (field.getAccess() & Opcodes.ACC_STATIC) == 0;
    }

    private boolean threadConfined(Value owner) {
        PointsToSet pts = alias.getPointsTo(owner);
        if (pts == null || pts.isEmpty() || pts.containsUnknown()) return false;
        for (long c = pts.cursor(); pts.has(c); c = pts.next(c)) {
            EscapeStatus status = escape.getSiteStatus(AllocationSite.byId(pts.id(c)));
            if (status != EscapeStatus.STACK && status != EscapeStatus.HEAP && status != EscapeStatus.RETURN) return false;
        }
        return true;
    }

    private boolean quietWindow(List<Instruction> insts, int def, int last, Instruction load) {
        int end = Math.min(last, insts.size() - 1);
        for (int k = def + 1; k <= end; k++) {
            Instruction x = insts.get(k);
            switch (x.getOpcode()) {
                case CALL, VIRTUAL_CALL, INTERFACE_CALL, STATIC_CALL, SPECIAL_CALL -> {
                    boolean arrayLoad = load.getOpcode() == Opcode.ALOAD;
                    String key = arrayLoad ? null : fieldKey(extractFieldName(load));
                    if (writeSummary == null || writeSummary.mayWrite(x, key, arrayLoad)) return false;
                }
                case INVOKEDYNAMIC, MONITOR_ENTER, MONITOR_EXIT, FREE -> {
                    return false;
                }
                case PUT_FIELD -> {
                    if (x.isRcStore() && load.getOpcode() == Opcode.GET_FIELD && mayOverwrite(x, load)) return false;
                }
                case ASTORE -> {
                    if (x.isRcStore() && load.getOpcode() == Opcode.ALOAD
                            && mayAlias(x.getOperands().getFirst(), load.getOperands().getFirst())) return false;
                }
                default -> { }
            }
        }
        return true;
    }

    private boolean mayOverwrite(Instruction put, Instruction load) {
        List<Value> ops = put.getOperands();
        if (ops.size() >= 2 && ops.get(1) instanceof Constant c && c.getType() == Type.INT) return true;
        String a = fieldKey(extractFieldName(put));
        String b = fieldKey(extractFieldName(load));
        if (a == null || b == null) return true;
        return a.equals(b) && mayAlias(ops.getFirst(), load.getOperands().getFirst());
    }

    private boolean mayAlias(Value a, Value b) {
        PointsToSet pa = alias.getPointsTo(a);
        PointsToSet pb = alias.getPointsTo(b);
        if (pa == null || pb == null || pa.isEmpty() || pb.isEmpty() || pa.containsUnknown() || pb.containsUnknown()) return true;
        return pa.intersects(pb);
    }

    private boolean ownerProtected(Value owner, int last, Map<Instruction, Integer> windows) {
        if (owner instanceof Parameter) return true;
        if (owner instanceof Constant) return true;
        if (!(owner instanceof Temporary t)) return false;
        Instruction def = t.getDefiningInstruction();
        if (def == null) return false;
        Integer window = windows.get(def);
        if (window != null) return window >= last;
        if (def.isStackAllocated()) return true;
        if (def.getOpcode() == Opcode.STORE) return false;
        Value res = def.getResult();
        return isReference(res) && (def.isRcManagedArray() || def.isRcWeak() || maybeCounted(res));
    }

    private static final String RAW_OFFSET = "";
    private FieldWriteSummary writeSummary;

    private void inferBackEdges() {
        List<Function> functions = new ArrayList<>();
        for (Function f : module.getFunctions()) {
            if (f.getEntryBlock() != null) functions.add(f);
        }
        List<Map<String, List<PointsToSet[]>>> parts = LlvmUtil.parallelMapOrdered(functions, scheduler, f -> {
            Map<String, List<PointsToSet[]>> part = new HashMap<>();
            for (BasicBlock block : f.getBlocks()) {
                for (Instruction inst : block.getInstructions()) {
                    if (inst.getOpcode() != Opcode.PUT_FIELD) continue;
                    List<Value> ops = inst.getOperands();
                    if (ops.size() < 3 || !isReference(ops.get(2))) continue;
                    PointsToSet receiver = alias.getPointsTo(ops.getFirst());
                    if (ops.get(1) instanceof Constant c && c.getType() == Type.INT) {
                        part.computeIfAbsent(RAW_OFFSET, k -> new ArrayList<>()).add(new PointsToSet[]{receiver, null});
                        continue;
                    }
                    String key = fieldKey(extractFieldName(inst));
                    if (key == null) continue;
                    Value value = ops.get(2);
                    if (value instanceof Constant k && k.getValue() == null) continue;
                    part.computeIfAbsent(key, k -> new ArrayList<>()).add(new PointsToSet[]{receiver, alias.getPointsTo(value)});
                }
            }
            return part;
        });
        Map<String, List<PointsToSet[]>> stores = new HashMap<>();
        for (Map<String, List<PointsToSet[]>> part : parts) {
            part.forEach((k, v) -> stores.computeIfAbsent(k, x -> new ArrayList<>()).addAll(v));
        }
        BitSet rawWritten = new BitSet();
        for (PointsToSet[] store : stores.getOrDefault(RAW_OFFSET, List.of())) {
            if (store[0] == null || store[0].containsUnknown()) return;
            addAll(rawWritten, store[0]);
        }
        stores.remove(RAW_OFFSET);
        List<String> candidates = new ArrayList<>();
        for (Map.Entry<String, List<PointsToSet[]>> e : stores.entrySet()) {
            if (backEdgeCandidate(e.getKey(), e.getValue(), rawWritten)) candidates.add(e.getKey());
        }
        Collections.sort(candidates);
        if (candidates.isEmpty()) return;
        candidates = new WeakFieldSafety(new ArrayList<>(module.getFunctions()), alias, this::fieldKey,
            this::isWeakReferent, this::ancestors, reflectInfo, scheduler).filter(stores, candidates);
        if (candidates.isEmpty()) return;
        OwnershipGraph ownership = OwnershipGraph.build(alias.getGraph(), AllocationSite.count(),
            AllocationSite.UNKNOWN.getId(), this::fieldKey, this::isWeakReferent, scheduler);
        System.out.println(ownership.summary());
        List<Map<Integer, BitSet>> goalList = LlvmUtil.parallelMapOrdered(candidates, scheduler,
            key -> ownershipGoals(stores.get(key)));
        Map<String, Map<Integer, BitSet>> goals = new HashMap<>();
        for (int i = 0; i < candidates.size(); i++) goals.put(candidates.get(i), goalList.get(i));
        Set<String> weak = new LinkedHashSet<>();
        List<String> pending = candidates;
        int window = pending.size();
        int speculation = Math.max(1, Runtime.getRuntime().availableProcessors() * 2);
        while (!pending.isEmpty()) {
            BitSet base = ownership.labelsOf(weak);
            List<String> batch = pending.subList(0, Math.min(window, pending.size()));
            List<OwnershipGraph.Result> results = LlvmUtil.parallelMapOrdered(batch, scheduler, key -> {
                BitSet excluded = (BitSet) base.clone();
                ownership.addLabel(excluded, key);
                return ownership.evaluate(goals.get(key), excluded);
            });
            BitSet accepted = new BitSet();
            boolean ordered = true;
            List<String> rest = new ArrayList<>();
            for (int i = 0; i < batch.size(); i++) {
                OwnershipGraph.Result r = results.get(i);
                if (!r.owned()) continue;
                String key = batch.get(i);
                if (ordered && !r.traversed().intersects(accepted)) {
                    weak.add(key);
                    ownership.addLabel(accepted, key);
                } else {
                    ordered = false;
                    rest.add(key);
                }
            }
            rest.addAll(pending.subList(batch.size(), pending.size()));
            pending = rest;
            window = ordered ? Math.max(speculation, window * 2) : Math.max(speculation, accepted.cardinality() * 2);
        }
        while (!weak.isEmpty()) {
            List<String> current = new ArrayList<>(weak);
            BitSet all = ownership.labelsOf(weak);
            List<OwnershipGraph.Result> results = LlvmUtil.parallelMapOrdered(current, scheduler,
                key -> ownership.evaluate(goals.get(key), all));
            BitSet removed = new BitSet();
            boolean ordered = true;
            boolean changed = false;
            for (int i = 0; i < current.size() && ordered; i++) {
                OwnershipGraph.Result r = results.get(i);
                if (r.owned()) continue;
                if (r.blocked().intersects(removed)) {
                    ordered = false;
                    continue;
                }
                String key = current.get(i);
                weak.remove(key);
                ownership.addLabel(removed, key);
                changed = true;
            }
            if (!changed) break;
        }
        plan.getWeakFields().addAll(weak);
        for (String key : weak) System.out.println("RefCount: weak back-edge " + key);
    }

    private boolean backEdgeCandidate(String key, List<PointsToSet[]> stores, BitSet rawWritten) {
        int dot = key.lastIndexOf('.');
        FieldNode field = resolver.getField(key.substring(0, dot), key.substring(dot + 1));
        if (field == null || (field.getAccess() & (Opcodes.ACC_STATIC | Opcodes.ACC_VOLATILE)) != 0) return false;
        ClassNode owner = resolver.getClassNode(field.getOwner());
        if (owner == null || owner.isExternal()) return false;
        for (PointsToSet[] store : stores) {
            if (!allCountedObjects(store[0]) || !allCountedObjects(store[1])) return false;
            for (long c = store[0].cursor(); store[0].has(c); c = store[0].next(c)) {
                if (rawWritten.get(store[0].id(c))) return false;
            }
        }
        return true;
    }

    private boolean allCountedObjects(PointsToSet pts) {
        if (pts == null || pts.isEmpty() || pts.containsUnknown()) return false;
        for (long c = pts.cursor(); pts.has(c); c = pts.next(c)) {
            int id = pts.id(c);
            Type t = AllocationSite.byId(id).getType();
            if (t != null && t.isNull()) continue;
            if (!counted.get(id) || !isCountedType(t)) return false;
        }
        return true;
    }

    private Map<Integer, BitSet> ownershipGoals(List<PointsToSet[]> stores) {
        Map<Integer, BitSet> goals = new HashMap<>();
        for (PointsToSet[] store : stores) {
            for (long t = store[1].cursor(); store[1].has(t); t = store[1].next(t)) {
                int target = store[1].id(t);
                Type tt = AllocationSite.byId(target).getType();
                if (tt != null && tt.isNull()) continue;
                addAll(goals.computeIfAbsent(target, k -> new BitSet()), store[0]);
            }
        }
        return goals;
    }

    boolean closedCapture(Value capture) {
        PointsToSet origins = alias.getPointsTo(capture);
        if (origins == null || origins.size() != 1 || origins.containsUnknown()) return false;
        int id = origins.id(origins.cursor());
        AllocationSite site = AllocationSite.byId(id);
        if (site == null || !(alias.getAllocationSiteToValue().get(site) instanceof Temporary allocation)) return false;
        // A singleton estimate alone cannot rule out unmodelled native or reflective writes.
        while (capture != allocation) {
            if (!(capture instanceof Temporary tmp)) return false;
            Instruction cast = tmp.getDefiningInstruction();
            if (cast == null || cast.getResult() != tmp || cast.getOpcode() != Opcode.CHECKCAST
                    || cast.getOperands().isEmpty()) return false;
            capture = cast.getOperands().getFirst();
        }
        Instruction def = allocation.getDefiningInstruction();
        if (def == null || def.getResult() != allocation) return false;
        if (def.getOpcode() == Opcode.NEW_ARRAY)
            return zeroLengthArray(id) || acyclicArrays.contains(siteArrayDescriptor(site.getType()));
        return def.getOpcode() == Opcode.NEW && !def.getOperands().isEmpty()
                && def.getOperands().getFirst() instanceof Constant owner
                && owner.getValue() instanceof String name && Boolean.TRUE.equals(acyclicLayouts.get(name));
    }

    private boolean closureNeedsCycleTracking(Instruction inst, PointsToSet sites) {
        // A closure's only outgoing edges are the immutable captures.
        // Even a published closure cannot close a cycle through primitives.
        boolean hasReferences = false;
        for (Value capture : lambdaCaptures(inst)) {
            if (capture instanceof Constant c && c.getValue() == null) continue;
            if (capture != null && capture.getType() != null) {
                Type type = capture.getType();
                if (type.isNull() || (type.isArray() && type.getElementType() != null
                        && type.getElementType().isPrimitive())) continue;
                if (type.isReference() && acyclicCaptures.contains(type.getClassName())) continue;
                // An erased capture can still have exclusively closed allocation layouts.
                if ((type.isReference() || type.isArray()) && closedCapture(capture)) continue;
            }
            if (capture == null || capture.getType() == null || isReference(capture)) {
                hasReferences = true;
                break;
            }
        }
        if (!hasReferences) return false;
        if (sites == null || sites.isEmpty() || sites.containsUnknown()) return true;
        // Retain ordinary capture increments and decrements. Only omit graph
        // edges when every possible closure stays local and is never captured.
        for (long c = sites.cursor(); sites.has(c); c = sites.next(c)) {
            int id = sites.id(c);
            AllocationSite site = AllocationSite.byId(id);
            if (!(site.getType() instanceof Type.ReferenceType ref && ref.isClosure())
                    || escape.getSiteStatus(site) != EscapeStatus.STACK
                    || cyclicCallbacks.get(id) || captured.get(id) || weakTargets.get(id)) return true;
        }
        return false;
    }

    // A scratch buffer with no published reference cannot be reached from its contents.
    // Keep normal element ownership even when the elements themselves can form cycles.
    private static Set<Value> privateBuffers(Function f) {
        Set<Value> buffers = Collections.newSetFromMap(new IdentityHashMap<>());
        for (BasicBlock block : f.getBlocks()) {
            for (Instruction inst : block.getInstructions()) {
                if (inst.getOpcode() != Opcode.NEW_ARRAY || inst.getResult() == null
                        || inst.getOperands().size() != 2 || inst.isRcWeak() || !inst.isRcManagedArray()) continue;
                Type type = inst.getResult().getType();
                if (type.isArray() && !type.getElementType().isPrimitive()) buffers.add(inst.getResult());
            }
        }
        for (BasicBlock block : f.getBlocks()) {
            if (buffers.isEmpty()) break;
            buffers.remove(terminatorValue(block.getTerminator()));
            for (Instruction inst : block.getInstructions()) {
                List<Value> ops = inst.getOperands();
                for (int i = 0; i < ops.size(); i++) {
                    if (!buffers.contains(ops.get(i))) continue;
                    boolean safe = switch (inst.getOpcode()) {
                        case ALOAD, ASTORE, ARRAYLENGTH -> i == 0;
                        case EQ, NE, INSTANCEOF -> true;
                        case STATIC_CALL -> (i == 1 || i == 3) && ops.size() == 6
                                && "java/lang/System.arraycopy(Ljava/lang/Object;ILjava/lang/Object;II)V"
                                    .equals(LlvmUtil.extractCalleeName(inst));
                        default -> false;
                    };
                    if (!safe) buffers.remove(ops.get(i));
                }
            }
        }
        return buffers;
    }

    private static final String[] MARK_REASONS = {
        "pts-null", "pts-empty", "pts-unknown", "cyclic-site", "closure-field", "tracked-array"};

    private boolean effectiveMark(Instruction inst, Opcode op) {
        if (op == Opcode.INVOKEDYNAMIC) return true;
        if (op == Opcode.NEW) {
            return !inst.getOperands().isEmpty() && inst.getOperands().getFirst() instanceof Constant owner
                && owner.getValue() instanceof String name && plan.getCyclicClasses().contains(name);
        }
        String desc = siteArrayDescriptor(inst.getResult().getType());
        return desc != null && plan.getTrackedArrays().contains(desc);
    }

    private void markCyclicAllocations(int n, BitSet stored, BitSet returned, BitSet cyclic) {
        if (plan.getCyclicClasses().isEmpty() && plan.getTrackedArrays().isEmpty()) return;
        // An interface implementation may retain the argument and point back to
        // its caller even if dispatch supplied no corresponding field cell.
        BitSet dispatched = new BitSet();
        for (Function f : module.getFunctions()) {
            for (BasicBlock block : f.getBlocks()) {
                for (Instruction call : block.getInstructions()) {
                    if (call.getOpcode() != Opcode.INTERFACE_CALL) continue;
                    List<Value> args = call.getOperands();
                    var effect = call.getExactCallee() != null
                            ? escape.getCallShape(call, LlvmUtil.extractCalleeName(call))
                            : InvokeDynamicInfo.directBiFunction(call) != null ? escape.getSiteShape(call) : null;
                    for (int i = 2; i < args.size(); i++) {
                        if (effect != null && !EscapeAnalysisResult.CallShape.has(effect.retainedArgs(), i - 1)
                                && !EscapeAnalysisResult.CallShape.has(effect.returnedArgs(), i - 1)) continue;
                        Value arg = args.get(i);
                        if (!isReference(arg)) continue;
                        PointsToSet pts = alias.getPointsTo(arg);
                        if (pts != null) addAll(dispatched, pts);
                    }
                }
            }
        }
        dispatched.and(counted);
        for (int id = dispatched.nextSetBit(0); id >= 0; id = dispatched.nextSetBit(id + 1)) {
            Type t = AllocationSite.byId(id).getType();
            if (isCountedType(t) && plan.getCyclicClasses().contains(t.getClassName())) {
                cyclic.set(id);
                stored.set(id);
            }
        }
        // Exclude only proven local sites from the conservative graph.
        int before = cyclic.cardinality();
        for (int id = cyclic.nextSetBit(0); id >= 0; id = cyclic.nextSetBit(id + 1)) {
            if (stored.get(id) || returned.get(id) || captured.get(id) || cyclicCallbacks.get(id) || weakTargets.get(id)
                    || id == AllocationSite.UNKNOWN.getId()) continue;
            AllocationSite site = AllocationSite.byId(id);
            if (site == null || !(alias.getAllocationSiteToValue().get(site) instanceof Temporary t)) continue;
            Instruction def = t.getDefiningInstruction();
            if (def == null || def.getResult() != t) continue;
            if (escape.getSiteStatus(site) == EscapeStatus.STACK) {
                cyclic.clear(id);
            } else if (escape.getSiteStatus(site) == EscapeStatus.HEAP && def.isLocalLifetime()
                    && def.getOpcode() == Opcode.NEW) {
                PointsToSet origins = alias.getPointsTo(t);
                if (origins != null && !origins.containsUnknown() && origins.size() == 1
                        && origins.containsId(id)) cyclic.clear(id);
            }
        }
        System.out.println("RefCount: excluded " + (before - cyclic.cardinality())
                + " unshared local allocation site(s) from cycle tracking");
        List<Function> functions = new ArrayList<>();
        for (Function f : module.getFunctions()) {
            if (f.getEntryBlock() != null) functions.add(f);
        }
        List<int[]> counts = LlvmUtil.parallelMapOrdered(functions, scheduler, f -> {
            int marked = 0;
            int total = 0;
            Set<Value> buffers = privateBuffers(f);
            int privateCount = 0;
            int[] why = new int[2 * MARK_REASONS.length];
            for (BasicBlock block : f.getBlocks()) {
                for (Instruction inst : block.getInstructions()) {
                    Opcode op = inst.getOpcode();
                    if (op != Opcode.NEW && op != Opcode.NEW_ARRAY && op != Opcode.MULTI_NEW_ARRAY
                            && op != Opcode.INVOKEDYNAMIC) continue;
                    if (inst.getResult() == null) continue;
                    total++;
                    PointsToSet pts = alias.getPointsTo(inst.getResult());
                    boolean mark = pts == null || pts.isEmpty() || pts.containsUnknown();
                    int reason = pts == null ? 0 : pts.isEmpty() ? 1 : pts.containsUnknown() ? 2 : -1;
                    if (!mark) {
                        for (long c = pts.cursor(); pts.has(c); c = pts.next(c)) {
                            if (cyclic.get(pts.id(c))) {
                                mark = true;
                                reason = 3;
                                break;
                            }
                        }
                    }
                    if (!mark && op == Opcode.NEW && !inst.getOperands().isEmpty()
                            && inst.getOperands().getFirst() instanceof Constant owner
                            && owner.getValue() instanceof String name && closureFields.containsKey(name)) {
                        for (long c = pts.cursor(); pts.has(c); c = pts.next(c)) {
                            int id = pts.id(c);
                            if (stored.get(id) || returned.get(id) || captured.get(id)
                                    || escape.getSiteStatus(AllocationSite.byId(id)) != EscapeStatus.STACK) {
                                mark = true;
                                reason = 4;
                                break;
                            }
                        }
                    }
                    if (mark && op == Opcode.NEW && !inst.getOperands().isEmpty()
                            && inst.getOperands().getFirst() instanceof Constant owner
                            && owner.getValue() instanceof String name
                            && (plan.isCounted(name) ? !plan.getCyclicClasses().contains(name) : uncountedLayout(name))) mark = false;
                    if (op == Opcode.NEW_ARRAY && inst.getResult().getType().isArray()) {
                        Type array = inst.getResult().getType();
                        Type element = array.getElementType();
                        // Array elements can be published by native bulk copies and CAS
                        // without an explicit array store in the points-to graph.
                        String desc = siteArrayDescriptor(array);
                        if (!mark && desc != null && plan.getTrackedArrays().contains(desc)) {
                            for (long c = pts.cursor(); pts.has(c); c = pts.next(c)) {
                                int id = pts.id(c);
                                if (stored.get(id) || returned.get(id) || dispatched.get(id)
                                        || escape.getSiteStatus(AllocationSite.byId(id)) != EscapeStatus.STACK) {
                                    mark = true;
                                    reason = 5;
                                    break;
                                }
                            }
                        }
                        if ((element != null && element.isPrimitive()) || (desc != null && acyclicArrays.contains(desc))
                                || (!inst.getOperands().isEmpty() && inst.getOperands().getFirst() instanceof Constant len
                                && Integer.valueOf(0).equals(len.getValue()))) mark = false;
                    }
                    if (mark && LlvmUtil.isLambdaCreation(inst)) {
                        mark = closureNeedsCycleTracking(inst, pts);
                    }
                    if (mark && buffers.contains(inst.getResult())) {
                        mark = false;
                        privateCount++;
                    }
                    if (mark) {
                        inst.setRcCyclic(true);
                        marked++;
                        int r = reason < 0 ? 3 : reason;
                        why[r]++;
                        if (effectiveMark(inst, op)) why[MARK_REASONS.length + r]++;
                    }
                }
            }
            int[] out = new int[3 + why.length];
            out[0] = marked;
            out[1] = total;
            out[2] = privateCount;
            System.arraycopy(why, 0, out, 3, why.length);
            return out;
        });
        int marked = 0;
        int total = 0;
        int privateCount = 0;
        int[] why = new int[2 * MARK_REASONS.length];
        for (int[] c : counts) {
            marked += c[0];
            total += c[1];
            privateCount += c[2];
            for (int r = 0; r < why.length; r++) why[r] += c[3 + r];
        }
        StringBuilder reasons = new StringBuilder();
        for (int r = 0; r < MARK_REASONS.length; r++) {
            reasons.append(r == 0 ? "" : ", ").append(MARK_REASONS[r]).append('=').append(why[r])
                .append('/').append(why[MARK_REASONS.length + r]);
        }
        System.out.println("RefCount: tracked allocation reasons (marked/effective): " + reasons);
        System.out.println("RefCount: " + privateCount + " private buffers excluded from cycle tracking");
        System.out.println("RefCount: " + cyclic.cardinality() + " cyclic allocation site(s) of " + n
            + ", " + marked + " of " + total + " allocation(s) tracked by the cycle collector");
        explainCycles(n, cyclic);
    }

    // Diagnostic only (-Djnative.rc.ownedCycles=true): which cyclic classes form a group that is
    // reachable solely from one owner class, so the group could die with its owner without RC/ARB.
    // Class-level check; a per-instance ownership proof is still required before using it.
    private void reportOwnedCycles(int n, BitSet cyclic) {
        if (!Boolean.getBoolean("jnative.rc.ownedCycles")) return;
        long started = System.nanoTime();
        PointsToGraph graph = alias.getGraph();
        int unknown = AllocationSite.UNKNOWN.getId();
        final int cap = 12;
        String[] key = new String[n];
        for (int s = 0; s < n; s++) if (s != unknown) key[s] = ownedKey(s);
        Map<String, Set<String>> incoming = new HashMap<>();
        Map<String, String> pinned = new HashMap<>();
        Map<String, Integer> cyclicSites = new HashMap<>();
        for (int s = cyclic.nextSetBit(0); s >= 0 && s < n; s = cyclic.nextSetBit(s + 1)) {
            if (key[s] != null) cyclicSites.merge(key[s], 1, Integer::sum);
        }
        java.util.function.BiConsumer<String, PointsToSet> link = (src, pts) -> {
            if (pts == null) return;
            for (long c = pts.cursor(); pts.has(c); c = pts.next(c)) {
                int t = pts.id(c);
                if (t < 0 || t >= n || key[t] == null) continue;
                Set<String> in = incoming.computeIfAbsent(key[t], k -> new LinkedHashSet<>());
                if (in.size() < cap || in.contains(src)) in.add(src);
                else in.add("<many>");
            }
        };
        for (int s = 0; s < n; s++) {
            if (key[s] == null) continue;
            for (FieldCell cell : graph.fieldCells(s)) link.accept(key[s], cell.get());
        }
        for (var e : graph.getStaticFieldPointsToMap().entrySet()) {
            PointsToSet pts = e.getValue();
            for (long c = pts.cursor(); pts.has(c); c = pts.next(c)) {
                int t = pts.id(c);
                if (t >= 0 && t < n && key[t] != null) pinned.putIfAbsent(key[t], "static " + e.getKey());
            }
        }
        if (unknown >= 0 && unknown < n) {
            for (FieldCell cell : graph.fieldCells(unknown)) {
                PointsToSet pts = cell.get();
                if (pts == null) continue;
                for (long c = pts.cursor(); pts.has(c); c = pts.next(c)) {
                    int t = pts.id(c);
                    if (t >= 0 && t < n && key[t] != null) pinned.putIfAbsent(key[t], "written into unknown object via " + cell.field());
                }
            }
        }
        for (var e : closureCaptures().entrySet()) {
            String src = e.getKey() < n && key[e.getKey()] != null ? key[e.getKey()] : "<lambda>";
            for (Value v : e.getValue()) link.accept(src, alias.getPointsTo(v));
        }
        List<Function> functions = new ArrayList<>();
        for (Function f : module.getFunctions()) if (f.getEntryBlock() != null) functions.add(f);
        List<Map<String, String>> parts = LlvmUtil.parallelMapOrdered(functions, scheduler, f -> {
            Map<String, String> held = new HashMap<>();
            String owner = f.getOwnerClass() == null ? "?" : f.getOwnerClass();
            Set<Value> seen = java.util.Collections.newSetFromMap(new java.util.IdentityHashMap<>());
            for (BasicBlock block : f.getBlocks()) {
                for (Instruction inst : block.getInstructions()) {
                    List<Value> vals = new ArrayList<>(inst.getOperands());
                    if (inst.getResult() != null) vals.add(inst.getResult());
                    for (Value v : vals) {
                        if (v == null || !seen.add(v) || !isReference(v)) continue;
                        PointsToSet pts = alias.getPointsTo(v);
                        if (pts == null) continue;
                        for (long c = pts.cursor(); pts.has(c); c = pts.next(c)) {
                            int t = pts.id(c);
                            if (t >= 0 && t < n && key[t] != null) held.putIfAbsent(key[t], owner);
                            if (held.size() > 4096) break;
                        }
                    }
                }
            }
            return held;
        });
        Map<String, Set<String>> holders = new HashMap<>();
        for (Map<String, String> part : parts) {
            for (var e : part.entrySet()) {
                Set<String> h = holders.computeIfAbsent(e.getKey(), k -> new LinkedHashSet<>());
                if (h.size() < cap || h.contains(e.getValue())) h.add(e.getValue());
                else h.add("<many>");
            }
        }
        int passed = 0, passedSites = 0, total = 0, totalSites = 0;
        List<String> passLines = new ArrayList<>();
        Map<String, String> verdict = new HashMap<>();
        List<Map.Entry<String, Integer>> order = new ArrayList<>(cyclicSites.entrySet());
        order.sort((a, b) -> b.getValue() - a.getValue());
        for (var e : order) {
            String k = e.getKey();
            total++;
            totalSites += e.getValue();
            String v = ownedVerdict(k, incoming, holders, pinned);
            verdict.put(k, v);
            if (v.startsWith("PASS")) {
                passed++;
                passedSites += e.getValue();
                if (passLines.size() < 30) passLines.add(k + " (" + e.getValue() + " sites): " + v);
            }
        }
        System.out.println("OwnedCycles: " + passed + " of " + total + " cyclic class(es), " + passedSites + " of "
                + totalSites + " cyclic site(s) have a single owner class (class-level) in "
                + (System.nanoTime() - started) / 1_000_000 + " ms");
        for (String line : passLines) System.out.println("OwnedCycles: " + line);
        String spec = System.getProperty("jnative.rc.ownedCycles.classes", "");
        for (String k : spec.split(",")) {
            k = k.trim();
            if (k.isEmpty()) continue;
            String v = verdict.containsKey(k) ? verdict.get(k) : ownedVerdict(k, incoming, holders, pinned) + " (not cyclic)";
            System.out.println("OwnedCycles: target " + k + ": " + v);
        }
    }

    // Diagnostic only (-Djnative.rc.unknownWriters=cls1,cls2): the stores that put these classes into
    // the UNKNOWN object, and where each store's UNKNOWN base value comes from.
    private void reportUnknownWriters(int n) {
        String spec = System.getProperty("jnative.rc.unknownWriters", "");
        if (spec.isBlank()) return;
        Set<String> targets = new HashSet<>();
        for (String k : spec.split(",")) if (!k.isBlank()) targets.add(k.trim());
        int unknown = AllocationSite.UNKNOWN.getId();
        List<Function> functions = new ArrayList<>();
        for (Function f : module.getFunctions()) if (f.getEntryBlock() != null) functions.add(f);
        List<List<String[]>> parts = LlvmUtil.parallelMapOrdered(functions, scheduler, f -> {
            List<String[]> out = new ArrayList<>();
            for (BasicBlock block : f.getBlocks()) {
                for (Instruction inst : block.getInstructions()) {
                    Opcode op = inst.getOpcode();
                    if (op != Opcode.PUT_FIELD && op != Opcode.ASTORE) continue;
                    List<Value> ops = inst.getOperands();
                    if (ops.size() < 3) continue;
                    PointsToSet base = alias.getPointsTo(ops.getFirst());
                    if (base != null && !base.isEmpty() && !base.containsUnknown()) continue;
                    PointsToSet rhs = alias.getPointsTo(ops.get(2));
                    if (rhs == null) continue;
                    for (long c = rhs.cursor(); rhs.has(c); c = rhs.next(c)) {
                        int t = rhs.id(c);
                        if (t < 0 || t >= n || t == unknown) continue;
                        String k = ownedKey(t);
                        if (k == null || !targets.contains(k)) continue;
                        String field = op == Opcode.ASTORE ? "[]" : LlvmUtil.extractFieldName(inst);
                        String baseKind = base == null || base.isEmpty() ? "EMPTY base" : "UNKNOWN base";
                        out.add(new String[]{k, f.getName() + " " + op + " " + field + " (" + baseKind + ")",
                                originOf(ops.getFirst(), 4)});
                        break;
                    }
                }
            }
            return out;
        });
        Map<String, List<String[]>> byTarget = new HashMap<>();
        for (List<String[]> part : parts) for (String[] r : part) byTarget.computeIfAbsent(r[0], k -> new ArrayList<>()).add(r);
        for (String k : targets) {
            List<String[]> rows = byTarget.getOrDefault(k, List.of());
            System.out.println("UnknownWriters: " + k + ": " + rows.size() + " store(s) into UNKNOWN");
            Map<String, Integer> origins = new HashMap<>();
            for (String[] r : rows) origins.merge(r[2], 1, Integer::sum);
            for (int i = 0; i < Math.min(15, rows.size()); i++) {
                System.out.println("UnknownWriters:   " + rows.get(i)[1] + " <= base from " + rows.get(i)[2]);
            }
            origins.entrySet().stream().sorted((a, b) -> b.getValue() - a.getValue()).limit(10)
                    .forEach(e -> System.out.println("UnknownWriters:   origin x" + e.getValue() + ": " + e.getKey()));
        }
    }

    // Diagnostic only (-Djnative.rc.unknownCallers=owner/Cls.,...): calls on these owners whose receiver
    // may be the UNKNOWN object, grouped by where that receiver comes from.
    private void reportUnknownCallers() {
        String spec = System.getProperty("jnative.rc.unknownCallers", "");
        if (spec.isBlank()) return;
        List<String> prefixes = new ArrayList<>();
        for (String k : spec.split(",")) if (!k.isBlank()) prefixes.add(k.trim());
        List<Function> functions = new ArrayList<>();
        for (Function f : module.getFunctions()) if (f.getEntryBlock() != null) functions.add(f);
        List<List<String[]>> parts = LlvmUtil.parallelMapOrdered(functions, scheduler, f -> {
            List<String[]> out = new ArrayList<>();
            for (BasicBlock block : f.getBlocks()) {
                for (Instruction inst : block.getInstructions()) {
                    Opcode op = inst.getOpcode();
                    if (op != Opcode.VIRTUAL_CALL && op != Opcode.INTERFACE_CALL && op != Opcode.SPECIAL_CALL) continue;
                    String callee = LlvmUtil.analysisCalleeName(inst);
                    if (callee == null) continue;
                    String prefix = null;
                    for (String pre : prefixes) if (callee.startsWith(pre)) { prefix = pre; break; }
                    if (prefix == null || inst.getOperands().isEmpty()) continue;
                    Value recv = inst.getOperands().getFirst();
                    PointsToSet pts = alias.getPointsTo(recv);
                    if (pts != null && !pts.isEmpty() && !pts.containsUnknown()) continue;
                    out.add(new String[]{prefix, f.getName() + " -> " + callee, originOf(recv, 5)});
                }
            }
            return out;
        });
        Map<String, Map<String, Integer>> origins = new HashMap<>();
        Map<String, Map<String, String>> example = new HashMap<>();
        for (List<String[]> part : parts) {
            for (String[] r : part) {
                origins.computeIfAbsent(r[0], k -> new HashMap<>()).merge(r[2], 1, Integer::sum);
                example.computeIfAbsent(r[0], k -> new HashMap<>()).putIfAbsent(r[2], r[1]);
            }
        }
        for (String pre : prefixes) {
            Map<String, Integer> o = origins.getOrDefault(pre, Map.of());
            System.out.println("UnknownCallers: " + pre + ": " + o.values().stream().mapToInt(Integer::intValue).sum()
                    + " call(s) with UNKNOWN receiver, " + o.size() + " distinct origin(s)");
            o.entrySet().stream().sorted((a, b) -> b.getValue() - a.getValue()).limit(20)
                    .forEach(e -> System.out.println("UnknownCallers:   x" + e.getValue() + " " + e.getKey()
                            + "   e.g. " + example.get(pre).get(e.getKey())));
        }
    }

    private String originOf(Value v, int depth) {
        if (v instanceof Parameter p) {
            PointsToSet pp = alias.getPointsTo(p);
            return "param " + p + (pp == null || pp.isEmpty() ? "{}" : pp.containsUnknown() ? "{?}" : "");
        }
        if (!(v instanceof Temporary t) || t.getDefiningInstruction() == null) return String.valueOf(v);
        Instruction def = t.getDefiningInstruction();
        Opcode op = def.getOpcode();
        String here;
        Value next = null;
        switch (op) {
            case GET_FIELD -> { here = "getfield " + LlvmUtil.extractFieldName(def); next = def.getOperands().getFirst(); }
            case ALOAD -> { here = "aload"; next = def.getOperands().getFirst(); }
            case GET_STATIC -> here = "getstatic " + LlvmUtil.extractFieldName(def);
            case CALL, VIRTUAL_CALL, INTERFACE_CALL, STATIC_CALL, SPECIAL_CALL -> here = op + " " + LlvmUtil.extractCalleeName(def);
            case CHECKCAST, CAST, PHI, SELECT -> {
                here = op.toString();
                for (Value o : def.getOperands()) {
                    PointsToSet pts = o == null ? null : alias.getPointsTo(o);
                    if (pts != null && (pts.isEmpty() || pts.containsUnknown()) && isReference(o)) { next = o; break; }
                }
            }
            default -> here = op.toString();
        }
        PointsToSet pts = alias.getPointsTo(v);
        here += pts == null || pts.isEmpty() ? "{}" : pts.containsUnknown() ? "{?}" : "";
        if (next == null || depth <= 0) return here;
        return here + " <- " + originOf(next, depth - 1);
    }

    private String ownedKey(int s) {
        Type t = siteType(s);
        if (t == null) return null;
        if (t.isArray()) return descriptorOf(t);
        return t.isReference() ? t.getClassName() : null;
    }

    private static String ownedClassOf(String key) {
        if (key.startsWith("[L") && key.endsWith(";")) return null;
        return key.startsWith("[") ? null : key;
    }

    private String ownedVerdict(String k, Map<String, Set<String>> incoming, Map<String, Set<String>> holders,
                                Map<String, String> pinned) {
        if (pinned.containsKey(k)) return "FAIL pinned: " + pinned.get(k);
        Set<String> ext = new LinkedHashSet<>(incoming.getOrDefault(k, Set.of()));
        ext.remove(k);
        if (ext.contains("<many>")) return "FAIL referenced from >12 classes: " + ext;
        if (ext.isEmpty()) return "FAIL no heap owner (locals only), holders=" + holders.getOrDefault(k, Set.of());
        String why = null;
        for (String owner : ext) {
            Set<String> group = new LinkedHashSet<>(ext);
            group.remove(owner);
            group.add(k);
            Set<String> allowed = new HashSet<>(group);
            allowed.add(owner);
            Set<String> allowedCode = new HashSet<>();
            allowedCode.add(owner);
            for (String g : group) {
                String cls = ownedClassOf(g);
                if (cls != null) allowedCode.add(cls);
            }
            String bad = null;
            for (String g : group) {
                if (pinned.containsKey(g)) { bad = g + " pinned: " + pinned.get(g); break; }
                for (String in : incoming.getOrDefault(g, Set.of())) {
                    if (!allowed.contains(in)) { bad = g + " also referenced from " + in; break; }
                }
                if (bad != null) break;
                for (String h : holders.getOrDefault(g, Set.of())) {
                    if (!allowedCode.contains(h)) { bad = g + " held in locals of " + h; break; }
                }
                if (bad != null) break;
            }
            if (bad == null) return "PASS owner=" + owner + " group=" + group;
            if (why == null) why = "owner=" + owner + ": " + bad;
        }
        return "FAIL " + why + " (heap sources " + ext + ")";
    }

    private void explainCycles(int n, BitSet cyclic) {
        String spec = System.getProperty("jnative.rc.explain");
        if (spec == null || spec.isBlank() || lastExtra == null) return;
        for (String cls : spec.split(",")) {
            int sites = 0, shown = 0;
            for (int s = cyclic.nextSetBit(0); s >= 0; s = cyclic.nextSetBit(s + 1)) {
                Type t = siteType(s);
                String name = t == null ? null : t.isArray() ? descriptorOf(t) : t.isReference() ? t.getClassName() : null;
                if (!cls.trim().equals(name)) continue;
                sites++;
                if (shown++ < 4) {
                    System.out.println("RcExplain: " + cls.trim() + " " + AllocationSite.byId(s) + " cycle: " + explainCycle(s, n));
                }
            }
            System.out.println("RcExplain: " + cls.trim() + ": " + sites + " cyclic site(s)");
        }
    }

    private String explainCycle(int start, int n) {
        int unknown = AllocationSite.UNKNOWN.getId();
        Map<Integer, Integer> prev = new HashMap<>();
        Map<Integer, String> how = new HashMap<>();
        ArrayDeque<Integer> work = new ArrayDeque<>();
        work.add(start);
        prev.put(start, -1);
        int back = -1;
        String backHow = null;
        while (!work.isEmpty() && back < 0) {
            int u = work.poll();
            List<Integer> next = new ArrayList<>();
            List<String> labels = new ArrayList<>();
            if (u < n) {
                if (u != unknown) {
                    for (FieldCell cell : liveCells(u)) {
                        PointsToSet pts = cell.get();
                        if (pts == null) continue;
                        for (long c = pts.cursor(); pts.has(c); c = pts.next(c)) {
                            int id = pts.id(c);
                            if (id >= 0 && id < n && id != unknown) {
                                next.add(id);
                                labels.add("." + cell.field());
                            }
                        }
                    }
                }
                if (lastExtra[u] != null) {
                    for (int x : lastExtra[u]) {
                        next.add(x);
                        labels.add(x < n ? " capture" : " " + lastHubNames.get(x - n) + (x - n < lastHubNames.size() && !lastHubNames.get(x - n).startsWith("write") ? " (cell with UNKNOWN)" : ""));
                    }
                }
            } else {
                for (int m : lastHubs[u - n]) {
                    next.add(m);
                    labels.add(" member of " + lastHubNames.get(u - n));
                }
            }
            for (int i = 0; i < next.size(); i++) {
                int v = next.get(i);
                if (v == start) {
                    back = u;
                    backHow = labels.get(i);
                    break;
                }
                if (prev.containsKey(v)) continue;
                prev.put(v, u);
                how.put(v, labels.get(i));
                work.add(v);
            }
        }
        if (back < 0) return "no path found";
        List<String> steps = new ArrayList<>();
        steps.add(backHow + " -> back to start");
        for (int v = back; v != start; v = prev.get(v)) {
            String node = v < n ? AllocationSite.byId(v).toString() : "<" + lastHubNames.get(v - n) + ">";
            steps.add(how.get(v) + " -> " + node);
        }
        Collections.reverse(steps);
        return String.join(" ; ", steps);
    }

    private void trackCyclicArrays(int n) {
        if (plan.getCyclicClasses().isEmpty()) return;
        Set<String> supers = new HashSet<>();
        for (String cls : plan.getCyclicClasses()) supers.addAll(ancestors(cls));
        supers.add("java/lang/Cloneable");
        supers.add("java/io/Serializable");
        plan.getTrackedSupertypes().addAll(supers);
        Set<String> arrays = new HashSet<>();
        for (String s : supers) arrays.add("[L" + s + ";");
        for (String d : new ArrayList<>(arrays)) arrays.add("[" + d);
        plan.getTrackedArrays().addAll(arrays);
        for (int id = 0; id < n; id++) {
            Type type = AllocationSite.byId(id).getType();
            String desc = siteArrayDescriptor(type);
            if (desc != null ? arrays.contains(desc) : unknownReferenceArray(type)) counted.set(id);
        }
        List<Function> functions = new ArrayList<>();
        for (Function f : module.getFunctions()) {
            if (f.getEntryBlock() != null) functions.add(f);
        }
        LlvmUtil.parallelMapOrdered(functions, scheduler, f -> {
            for (BasicBlock block : f.getBlocks()) {
                for (Instruction inst : block.getInstructions()) {
                    if (inst.getOpcode() != Opcode.NEW_ARRAY || inst.getResult() == null || inst.isStackAllocated()) continue;
                    String desc = siteArrayDescriptor(inst.getResult().getType());
                    if (desc != null && arrays.contains(desc)) inst.setRcManagedArray(true);
                }
            }
            return null;
        });
    }

    private static boolean unknownReferenceArray(Type t) {
        if (t == null || !t.isArray()) return false;
        Type e = t.getElementType();
        return e == null || e.isUnknown() || (e.isArray() && unknownReferenceArray(e));
    }

    private static String siteArrayDescriptor(Type t) {
        if (t == null) return null;
        if (t.isArray()) return arrayDescriptor(t);
        if (t.isReference() && t.getClassName() != null && t.getClassName().startsWith("[")) return t.getClassName();
        return null;
    }

    private void collectTrackedHolders() {
        for (String cls : plan.getCyclicClasses()) {
            Set<String> seen = new HashSet<>();
            for (String c = cls; c != null && seen.add(c); ) {
                ClassNode node = resolver.getClassNode(c);
                if (node == null || node.isExternal()) break;
                if (node.getFields() != null) {
                    for (FieldNode f : node.getFields()) {
                        if ((f.getAccess() & Opcodes.ACC_STATIC) != 0) continue;
                        String key = instanceReferenceField(c + "." + f.getName());
                        if (key != null && !ownedObjectFields.contains(key)) {
                            plan.getCountedFields().computeIfAbsent(cls, k -> new HashSet<>()).add(key);
                            trackedHolderFields.add(key);
                        }
                    }
                }
                c = node.getSuperName();
            }
        }
    }
}
