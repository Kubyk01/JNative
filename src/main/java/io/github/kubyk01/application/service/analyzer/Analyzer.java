package io.github.kubyk01.application.service.analyzer;

import io.github.kubyk01.application.service.analyzer.ssa.GraphUtils;
import io.github.kubyk01.domain.analyzer.reflection.ReflectInfo;

import io.github.kubyk01.application.service.analyzer.aliasanalysis.AliasAnalyzer;
import io.github.kubyk01.application.service.analyzer.dependencyresolver.DependencyResolver;
import io.github.kubyk01.application.service.analyzer.escapeanalysis.EscapeAnalyzer;
import io.github.kubyk01.application.service.analyzer.lifetime.LifetimeAnalyzer;
import io.github.kubyk01.application.service.analyzer.ssa.BytecodeToIr;
import io.github.kubyk01.application.service.analyzer.ssa.MethodTranslator;
import io.github.kubyk01.application.service.analyzer.ssa.SSATransformer;
import io.github.kubyk01.application.service.analyzer.ssa.TypeResolver;
import io.github.kubyk01.application.service.codegen.llvm.LlvmRuntime;
import io.github.kubyk01.application.service.optimizer.DeadCodeEliminator;
import io.github.kubyk01.application.service.optimizer.LazyClinitInstrumenter;
import io.github.kubyk01.domain.analyzer.AnalyzerResult;
import io.github.kubyk01.domain.analyzer.ClinitScheduleEntry;
import io.github.kubyk01.domain.analyzer.aliasanalysis.AliasAnalysisResult;
import io.github.kubyk01.domain.analyzer.aliasanalysis.AllocationSite;
import io.github.kubyk01.domain.analyzer.aliasanalysis.FunctionSummary;
import io.github.kubyk01.domain.analyzer.aliasanalysis.PointsToSet;
import io.github.kubyk01.domain.analyzer.dependencyresolver.ClassNode;
import io.github.kubyk01.domain.analyzer.dependencyresolver.MethodNode;
import io.github.kubyk01.domain.analyzer.dependencyresolver.MethodReference;
import io.github.kubyk01.domain.analyzer.escapeanalysis.EscapeAnalysisResult;
import io.github.kubyk01.domain.analyzer.lifetime.DestructionPoint;
import io.github.kubyk01.domain.analyzer.lifetime.LifetimeAnalysisResult;
import io.github.kubyk01.domain.ir.BasicBlock;
import io.github.kubyk01.domain.ir.BranchTerminator;
import io.github.kubyk01.domain.ir.CondBranchTerminator;
import io.github.kubyk01.domain.ir.ThrowTerminator;
import io.github.kubyk01.domain.ir.Constant;
import io.github.kubyk01.domain.ir.Function;
import io.github.kubyk01.domain.ir.Instruction;
import io.github.kubyk01.domain.ir.IrBuilder;
import io.github.kubyk01.domain.ir.Module;
import io.github.kubyk01.domain.ir.Opcode;
import io.github.kubyk01.domain.ir.Parameter;
import io.github.kubyk01.domain.ir.ReturnTerminator;
import io.github.kubyk01.domain.ir.Temporary;
import io.github.kubyk01.domain.ir.Type;
import io.github.kubyk01.domain.ir.Value;
import io.github.kubyk01.util.LlvmUtil;
import lombok.Setter;
import lombok.extern.slf4j.Slf4j;
import org.objectweb.asm.ClassReader;
import org.objectweb.asm.ClassVisitor;
import org.objectweb.asm.MethodVisitor;
import org.objectweb.asm.Opcodes;
import reactor.core.scheduler.Scheduler;
import reactor.core.scheduler.Schedulers;

import java.util.*;
import java.util.concurrent.ConcurrentHashMap;
import java.util.concurrent.CountDownLatch;
import java.util.concurrent.atomic.AtomicReference;

import static io.github.kubyk01.util.LlvmUtil.isAllocation;

@Slf4j
public class Analyzer {

    private Scheduler scheduler = Schedulers.single();

    public void setScheduler(Scheduler scheduler) {
        if (scheduler != null) this.scheduler = scheduler;
    }

    private final Set<String> deferredClinits = new LinkedHashSet<>();

    @Setter
    private int parallelism = Runtime.getRuntime().availableProcessors();

    @Setter
    private BytecodeToIr translator;

    @Setter
    private ReflectInfo reflectInfo;

    @Setter
    private Set<String> lazyOnlyClasses = Set.of();

    @Setter
    private Set<String> reloadableClasses = Set.of();

    public AnalyzerResult analyze(Module module,
                                  DependencyResolver resolver,
                                  String entryClass,
                                  String entryMethod,
                                  String entryDescriptor,
                                  boolean includeSystem,
                                  String debugName,
                                  boolean showAlias,
                                  boolean showEscape,
                                  boolean showLifetime) {

        System.out.println("\n--- Running dead code elimination ---");
        DeadCodeEliminator dce = new DeadCodeEliminator(module);
        dce.setScheduler(scheduler);
        if (reflectInfo != null) {
            dce.setReflectivelyReadStaticFields(reflectInfo.staticFieldKeys(resolver::getField));
        }
        dce.eliminate();

        int resurrected = resurrectRemovedClinits(module, resolver);
        if (resurrected > 0) {
            System.out.println("Resurrected " + resurrected + " missing <clinit> function(s).");
        }
        int ensured = ensureReferencedClinitsPresent(module, resolver);
        if (ensured > 0) {
            System.out.println("Added " + ensured + " missing <clinit> function(s) for referenced classes.");
        }
        int declaredNatives = declareMissingNativeTargets(module, resolver);
        if (declaredNatives > 0) {
            System.out.println("Declared " + declaredNatives + " missing native-method symbol(s).");
        }

        if (translator != null) {
            translator.closeOverIrCalleesWithSsa();
        }
        module.sortFunctions();

        List<Function> clinitFunctions = new ArrayList<>();
        List<Function> lazyClinits = new ArrayList<>();
        List<? extends Function> jnLoop1 = module.getFunctions();
        for (Function func : jnLoop1) {
            if (!func.getName().endsWith("__clinit____V")) continue;
            if (lazyOnlyClasses.contains(func.getOwnerClass())) {
                lazyClinits.add(func);
                deferredClinits.add(func.getName());
            } else {
                clinitFunctions.add(func);
            }
        }

        List<Function> phaseFunctions = collectPhaseFunctions(module, resolver);

        // One call graph + fact scan shared by the sort and the lazy-<clinit> pass;
        // the module does not change between them.
        InitGraph initGraph = clinitFunctions.isEmpty() && lazyClinits.isEmpty() && phaseFunctions.isEmpty()
            ? null : buildInitGraph(module, resolver);

        List<ClinitScheduleEntry> clinitSchedule = sortInitializers(
            clinitFunctions, phaseFunctions, resolver, module, initGraph,
            entryClass, entryMethod, entryDescriptor);

        List<Function> clinitsToInstrument = new ArrayList<>();
        Set<String> scheduledNames = new HashSet<>();
        for (ClinitScheduleEntry e : clinitSchedule) {
            if (e.bootstrapPhase()) continue;
            Function f = e.function();
            clinitsToInstrument.add(f);
            scheduledNames.add(f.getName());
        }
        for (Function f : clinitFunctions) {
            if (deferredClinits.contains(f.getName())
                && !scheduledNames.contains(f.getName())) {
                clinitsToInstrument.add(f);
            }
        }
        clinitsToInstrument.addAll(lazyClinits);

        Map<String, String> clinitWrappers = new HashMap<>();
        applyLazyClinitForCyclicClasses(module, resolver, initGraph,
            clinitsToInstrument, clinitWrappers,
            deferredClinits);
        initGraph = null;

        inlineAllocationFactories(module, resolver);
        deferFailureSuppliers(module);
        resolveAllocationCalls(module, resolver);
        module.sortFunctions();
        numberAllocationSites(module);
        AliasAnalysisResult aliasResult = new AliasAnalyzer(module, resolver, scheduler, parallelism).analyze();
        if (showAlias) {
            System.out.println("\n--- Alias Analysis ---");
            System.out.println("Alias analysis complete.");
            List<? extends Function> jnLoop4 = module.getFunctions();
            for (Function func : jnLoop4) {
                if (!includeSystem && !isUserFunction(func)) continue;
                if (!matchesDebug(debugName, func)) continue;
                for (BasicBlock block : func.getBlocks()) {
                    for (Instruction inst : block.getInstructions()) {
                        if (inst.getResult() != null) {
                            PointsToSet pts = aliasResult.getPointsTo(inst.getResult());
                            if (!pts.isEmpty()) {
                                System.out.println("  " + func.getName() + " : "
                                    + inst.getResult() + " -> " + pts);
                            }
                        }
                    }
                }
            }
        }

        EscapeAnalysisResult escapeResult = new EscapeAnalyzer(
            module, aliasResult, resolver, scheduler).analyze();
        if (showEscape) {
            System.out.println("\n--- Escape Analysis ---");
            System.out.println("Escape analysis complete.");
            List<? extends Function> jnLoop5 = module.getFunctions();
            for (Function func : jnLoop5) {
                if (!includeSystem && !isUserFunction(func)) continue;
                if (!matchesDebug(debugName, func)) continue;
                for (BasicBlock block : func.getBlocks()) {
                    for (Instruction inst : block.getInstructions()) {
                        if (isAllocation(inst.getOpcode()) && inst.getResult() != null) {
                            PointsToSet pts = aliasResult.getPointsTo(inst.getResult());
                            for (AllocationSite site : pts.getSites()) {
                                if (!includeSystem && !isUserAllocationSite(site)) continue;
                                if (!matchesDebug(debugName, site)) continue;
                                System.out.println("  " + site + " -> " +
                                    escapeResult.getSiteStatus(site));
                            }
                        }
                    }
                }
            }
        }

        Map<String, FunctionSummary> summaries = aliasResult.getFunctionSummaries();
        LifetimeAnalyzer lifetimeAnalyzer =
            new LifetimeAnalyzer(module, aliasResult, escapeResult, summaries);
        lifetimeAnalyzer.setScheduler(scheduler);
        LifetimeAnalysisResult lifetimeResult =
            lifetimeAnalyzer.analyze(aliasResult.getAllocationSiteToValue());

        if (showLifetime) {
            System.out.println("\n--- Lifetime Analysis ---");
            System.out.println(includeSystem
                ? "Destruction points:"
                : "Destruction points (user objects only):");
            for (Map.Entry<AllocationSite, Set<DestructionPoint>> entry
                : lifetimeResult.getDestructionPoints().entrySet()) {
                AllocationSite site = entry.getKey();
                if (!includeSystem && !isUserAllocationSite(site)) continue;
                if (!matchesDebug(debugName, site)) continue;
                System.out.println("  " + site + " -> " + entry.getValue());
            }
            if (!lifetimeResult.getUnresolved().isEmpty()) {
                System.out.print("  Unresolved (cyclic or uncertain): ");
                boolean first = true;
                for (AllocationSite site : lifetimeResult.getUnresolved()) {
                    if (!includeSystem && !isUserAllocationSite(site)) continue;
                    if (!matchesDebug(debugName, site)) continue;
                    if (!first) System.out.print(", ");
                    System.out.print(site);
                    first = false;
                }
                System.out.println();
            }
        }

        return new AnalyzerResult(
            clinitSchedule, clinitWrappers,
            Collections.unmodifiableSet(new LinkedHashSet<>(deferredClinits)),
            aliasResult, escapeResult, lifetimeResult);
    }

    // ------------------------------------------------------------------
    //  Lazy <clinit> for cyclic groups
    // ------------------------------------------------------------------

    private void applyLazyClinitForCyclicClasses(Module module,
                                                 DependencyResolver resolver,
                                                 InitGraph g,
                                                 List<Function> clinitFunctions,
                                                 Map<String, String> clinitWrappers,
                                                 Set<String> forcedDeferredClinits) {
        if (clinitFunctions.isEmpty()) return;

        Map<String, String> clinitNameToClassName = new HashMap<>();
        Map<String, String> classNameToClinitName = new HashMap<>();
        Set<String> clinitNames = new HashSet<>();
        for (Function f : clinitFunctions) clinitNames.add(f.getName());

        for (ClassNode cn : resolver.getClassMap().values()) {
            String clinitName = LlvmRuntime.mangleMethod(cn.getName(), "<clinit>", "()V");
            Function clinit = module.getFunction(clinitName);
            if (clinit == null || clinit.getEntryBlock() == null) continue;
            if (!clinitNames.contains(clinitName)) continue;
            clinitNameToClassName.put(clinitName, cn.getName());
            classNameToClinitName.put(cn.getName(), clinitName);
        }
        if (clinitNameToClassName.isEmpty()) return;

        Set<String> allWithClinit = new HashSet<>(classNameToClinitName.keySet());

        Set<String> forcedClasses = new LinkedHashSet<>();
        if (forcedDeferredClinits != null) {
            for (String clinitName : forcedDeferredClinits) {
                String cls = clinitNameToClassName.get(clinitName);
                if (cls != null && allWithClinit.contains(cls)) forcedClasses.add(cls);
            }
        }

        List<String> nodes = new ArrayList<>(allWithClinit);
        Collections.sort(nodes);
        Map<String, Integer> nodeId = new HashMap<>(nodes.size() * 2);
        for (int i = 0; i < nodes.size(); i++) nodeId.put(nodes.get(i), i);
        int[] graphClassToNode = new int[g.classes().size()];
        for (int i = 0; i < graphClassToNode.length; i++) {
            graphClassToNode[i] = nodeId.getOrDefault(g.classes().get(i), -1);
        }
        IntArrayList[] edges = new IntArrayList[nodes.size()];
        for (int i = 0; i < edges.length; i++) edges[i] = new IntArrayList();

        boolean[] cut = new boolean[g.live().size()];
        List<Integer> roots = new ArrayList<>();
        for (String name : clinitNames) {
            Integer idx = g.index().get(name);
            if (idx == null) continue;
            cut[idx] = true;
            if (clinitNameToClassName.containsKey(name)) roots.add(idx);
        }
        InitFacts[] facts = closeOverInitializers(g, cut, roots);
        final int[] rootSelf = new int[roots.size()];
        final long[][] rootWrites = new long[roots.size()][];
        final long[][] readsOfNode = new long[nodes.size()][];
        forEachIndexParallel(roots.size(), ri -> {
            int idx = roots.get(ri);
            String className = clinitNameToClassName.get(g.live().get(idx).getName());
            int self = nodeId.get(className);
            rootSelf[ri] = self;
            InitFacts f = facts[idx];
            rootWrites[ri] = f.writes();
            readsOfNode[self] = f.reads();
            IntArrayList out = edges[self];
            forEachBit(f.trig(), c -> {
                int dep = graphClassToNode[c];
                if (dep >= 0 && dep != self) out.add(dep);
            });
            ClassNode cn = resolver.getClassNode(className);
            Set<String> supVisited = new HashSet<>();
            while (cn != null && cn.getSuperName() != null
                && !cn.getSuperName().equals(cn.getName())
                && !"java/lang/Object".equals(cn.getSuperName())
                && supVisited.add(cn.getSuperName())) {
                Integer sup = nodeId.get(cn.getSuperName());
                if (sup != null) out.add(sup);
                cn = resolver.getClassNode(cn.getSuperName());
            }
            for (int n : f.nested()) {
                Integer nested = nodeId.get(clinitNameToClassName.get(g.live().get(n).getName()));
                if (nested != null && nested != self) out.add(nested);
            }
        });

        final int nodeWords = (nodes.size() + 63) >>> 6;
        final int fieldCount = g.fields().size();
        final long[][] writerMask = new long[fieldCount][];
        forEachIndexParallel(fieldCount, fld -> {
            int word = fld >>> 6;
            long bit = 1L << fld;
            long[] mask = null;
            for (int ri = 0; ri < rootWrites.length; ri++) {
                long[] writes = rootWrites[ri];
                if (writes == null || word >= writes.length || (writes[word] & bit) == 0) continue;
                if (mask == null) mask = new long[nodeWords];
                int writer = rootSelf[ri];
                mask[writer >>> 6] |= 1L << writer;
            }
            writerMask[fld] = mask;
        });
        final IntArrayList[] readerFields = new IntArrayList[nodes.size()];
        forEachIndexParallel(nodes.size(), reader -> {
            long[] reads = readsOfNode[reader];
            if (reads == null) return;
            IntArrayList fields = new IntArrayList();
            forEachBit(reads, fld -> {
                if (fld < fieldCount && writerMask[fld] != null) fields.add(fld);
            });
            if (!fields.isEmpty()) readerFields[reader] = fields;
        });
        forEachIndexParallel(nodes.size(), reader -> {
            IntArrayList fields = readerFields[reader];
            if (fields == null) return;
            int rw = reader >>> 6;
            long rbit = 1L << reader;
            long[] acc = new long[nodeWords];
            for (int fi = 0; fi < fields.size(); fi++) {
                long[] mask = writerMask[fields.get(fi)];
                if ((mask[rw] & rbit) != 0) continue;
                for (int w = 0; w < nodeWords; w++) acc[w] |= mask[w];
            }
            IntArrayList out = edges[reader];
            for (int w = 0; w < nodeWords; w++) {
                long word = acc[w];
                while (word != 0) {
                    out.add((w << 6) + Long.numberOfTrailingZeros(word));
                    word &= word - 1;
                }
            }
        });

        int[][] adjacency = new int[nodes.size()][];
        forEachIndexParallel(adjacency.length, i -> {
            edges[i].sortUnique();
            adjacency[i] = edges[i].toArray();
            edges[i] = null;
        });

        Set<String> cyclicClasses = new LinkedHashSet<>();
        for (int i : cyclicNodes(adjacency)) cyclicClasses.add(nodes.get(i));
        cyclicClasses.addAll(forcedClasses);
        if (cyclicClasses.isEmpty()) return;

        Set<String> lazyClasses = LazyClinitInstrumenter.propagateLazy(
            cyclicClasses, allWithClinit, resolver);

        System.out.println("Lazy <clinit>: " + cyclicClasses.size()
            + " cyclic class(es), " + lazyClasses.size() + " total lazy class(es).");

        LazyClinitInstrumenter instrumenter =
            new LazyClinitInstrumenter(module, resolver, lazyClasses, scheduler);
        int inserted = instrumenter.instrument();
        System.out.println("Lazy <clinit>: instrumented " + inserted + " trigger site(s).");

        for (String cls : lazyClasses) {
            String clinitName = classNameToClinitName.get(cls);
            if (clinitName == null) continue;
            String wrapperName = "fn___lazy_clinit_run_" + sanitizeForWrapper(cls);
            Function wrapper = module.getFunction(wrapperName);
            if (wrapper != null) clinitWrappers.put(clinitName, wrapper.getName());
        }
    }

    // ------------------------------------------------------------------
    //  Initializer reachability: one shared call graph, SCC-condensed closure
    // ------------------------------------------------------------------

    /**
     * Direct-call graph and per-function static-init facts over functions with
     * a body, indexed by position in {@code live}. Fact ids index
     * {@code classes} (trigger owners) and {@code fields} (static field keys).
     */
    private record InitGraph(List<Function> live, Map<String, Integer> index, int[][] callees,
                             List<String> classes, List<String> fields,
                             Map<String, Integer> fieldIds,
                             int[][] trig, int[][] reads, int[][] writes) {
        int classWords() { return (classes.size() + 63) >>> 6; }
        int fieldWords() { return (fields.size() + 63) >>> 6; }
    }

    /**
     * What one initializer reaches through direct calls without entering
     * another initializer. Bit arrays may be shared between initializers and
     * must not be mutated; {@code nested} holds function indices.
     */
    private record InitFacts(long[] trig, long[] reads, long[] writes, int[] nested) {}

    private static final int[] NO_TARGETS = new int[0];

    private InitGraph buildInitGraph(Module module, DependencyResolver resolver) {
        List<Function> live = new ArrayList<>();
        List<? extends Function> jnLoop14 = module.getFunctions();
        for (Function f : jnLoop14) {
            if (f.getEntryBlock() != null) live.add(f);
        }
        int n = live.size();
        Map<String, Integer> index = new HashMap<>(n * 2);
        for (int i = 0; i < n; i++) index.put(live.get(i).getName(), i);

        int[][] callees = new int[n][];
        String[][] trigNames  = new String[n][];
        String[][] readNames  = new String[n][];
        String[][] writeNames = new String[n][];
        Set<String> classUniverse = ConcurrentHashMap.newKeySet();
        Set<String> fieldUniverse = ConcurrentHashMap.newKeySet();
        Map<String, int[]> directCache  = new ConcurrentHashMap<>();
        Map<String, int[]> virtualCache = new ConcurrentHashMap<>();

        forEachIndexParallel(n, i -> {
            IntArrayList calls = new IntArrayList();
            Set<String> tr = new HashSet<>();
            Set<String> rd = new HashSet<>();
            Set<String> wr = new HashSet<>();
            for (BasicBlock block : live.get(i).getBlocks()) {
                for (Instruction inst : block.getInstructions()) {
                    collectDirectCallees(inst, calls, module, resolver, index, directCache, virtualCache);
                    Opcode op = inst.getOpcode();
                    if (op == Opcode.NEW || op == Opcode.GET_STATIC
                        || op == Opcode.PUT_STATIC || op == Opcode.STATIC_CALL) {
                        String owner = extractTriggerOwner(inst);
                        if (owner != null && !owner.isEmpty()) tr.add(owner);
                    }
                    if (op == Opcode.GET_STATIC || op == Opcode.PUT_STATIC) {
                        String key = extractStaticFieldKey(inst);
                        if (key != null) (op == Opcode.PUT_STATIC ? wr : rd).add(key);
                    }
                }
            }
            calls.sortUnique();
            callees[i] = calls.isEmpty() ? NO_TARGETS : calls.toArray();
            trigNames[i]  = tr.toArray(new String[0]);
            readNames[i]  = rd.toArray(new String[0]);
            writeNames[i] = wr.toArray(new String[0]);
            classUniverse.addAll(tr);
            fieldUniverse.addAll(rd);
            fieldUniverse.addAll(wr);
        });

        List<String> classes = new ArrayList<>(classUniverse);
        List<String> fields  = new ArrayList<>(fieldUniverse);
        Collections.sort(classes);
        Collections.sort(fields);
        Map<String, Integer> classIds = new HashMap<>(classes.size() * 2);
        for (int i = 0; i < classes.size(); i++) classIds.put(classes.get(i), i);
        Map<String, Integer> fieldIds = new HashMap<>(fields.size() * 2);
        for (int i = 0; i < fields.size(); i++) fieldIds.put(fields.get(i), i);

        int[][] trig = new int[n][], reads = new int[n][], writes = new int[n][];
        forEachIndexParallel(n, i -> {
            trig[i]   = toIds(trigNames[i], classIds);
            reads[i]  = toIds(readNames[i], fieldIds);
            writes[i] = toIds(writeNames[i], fieldIds);
            trigNames[i] = readNames[i] = writeNames[i] = null;
        });

        System.out.println("Pre-computing init facts: " + classes.size()
            + " trigger class(es), " + fields.size() + " static field key(s)");
        return new InitGraph(live, index, callees, classes, fields, fieldIds, trig, reads, writes);
    }

    private static int[] toIds(String[] names, Map<String, Integer> ids) {
        if (names.length == 0) return NO_TARGETS;
        int[] out = new int[names.length];
        for (int i = 0; i < names.length; i++) out[i] = ids.get(names[i]);
        return out;
    }

    private static void forEachBit(long[] bits, java.util.function.IntConsumer action) {
        for (int w = 0; w < bits.length; w++) {
            for (long word = bits[w]; word != 0; word &= word - 1) {
                action.accept((w << 6) + Long.numberOfTrailingZeros(word));
            }
        }
    }

    private static List<Integer> cyclicNodes(int[][] adjacency) {
        int n = adjacency.length;
        int[] index = new int[n];
        int[] low = new int[n];
        int[] edgePos = new int[n];
        boolean[] onStack = new boolean[n];
        Arrays.fill(index, -1);
        int[] callStack = new int[n];
        int[] sccStack = new int[n];
        int sccTop = 0;
        int counter = 0;
        List<Integer> cyclic = new ArrayList<>();
        for (int start = 0; start < n; start++) {
            if (index[start] >= 0) continue;
            int callTop = 0;
            callStack[callTop++] = start;
            index[start] = low[start] = counter++;
            sccStack[sccTop++] = start;
            onStack[start] = true;
            while (callTop > 0) {
                int u = callStack[callTop - 1];
                if (edgePos[u] < adjacency[u].length) {
                    int v = adjacency[u][edgePos[u]++];
                    if (index[v] < 0) {
                        index[v] = low[v] = counter++;
                        sccStack[sccTop++] = v;
                        onStack[v] = true;
                        callStack[callTop++] = v;
                    } else if (onStack[v]) {
                        low[u] = Math.min(low[u], index[v]);
                    }
                    continue;
                }
                callTop--;
                if (callTop > 0) {
                    int parent = callStack[callTop - 1];
                    low[parent] = Math.min(low[parent], low[u]);
                }
                if (low[u] != index[u]) continue;
                int first = sccTop;
                int v;
                do {
                    v = sccStack[--sccTop];
                    onStack[v] = false;
                } while (v != u);
                boolean selfLoop = Arrays.binarySearch(adjacency[u], u) >= 0;
                if (first - sccTop > 1 || selfLoop) {
                    for (int i = sccTop; i < first; i++) cyclic.add(sccStack[i]);
                }
            }
        }
        Collections.sort(cyclic);
        return cyclic;
    }

    /**
     * For every root, the union of facts over all functions reachable by
     * direct calls without entering a {@code cut} function (calls into a cut
     * function are recorded as nested instead). Same result as one DFS per
     * root, but each strongly connected component of the call graph is
     * summarized once, bottom-up, so the cost is O(edges x words) instead of
     * O(roots x reachable). Summaries are copy-on-write shared and freed once
     * their last caller component has consumed them.
     */
    private InitFacts[] closeOverInitializers(InitGraph g, boolean[] cut, List<Integer> roots) {
        int n = g.live().size();
        int[][] callees = g.callees();
        int[] cutId = new int[n];
        IntArrayList cutNodes = new IntArrayList();
        for (int i = 0; i < n; i++) {
            if (cut[i]) { cutId[i] = cutNodes.size(); cutNodes.add(i); }
        }
        int classWords = g.classWords(), fieldWords = g.fieldWords();
        int cutWords = (cutNodes.size() + 63) >>> 6;

        // Iterative Tarjan over non-cut edges, started only from roots. A cut
        // node has no incoming non-cut edge, so each root is its own component.
        int[] idx = new int[n];
        Arrays.fill(idx, -1);
        int[] low = new int[n];
        int[] comp = new int[n];
        Arrays.fill(comp, -1);
        int[] tstack = new int[n];
        int[] cstack = new int[n];
        int[] epos = new int[n];
        IntArrayList members = new IntArrayList();   // nodes, grouped by component, sinks first
        IntArrayList compStart = new IntArrayList();
        int counter = 0, comps = 0, tsp = 0;
        for (int root : roots) {
            if (idx[root] >= 0) continue;
            int csp = 0;
            idx[root] = low[root] = counter++;
            tstack[tsp++] = root;
            cstack[csp] = root; epos[csp++] = 0;
            while (csp > 0) {
                int u = cstack[csp - 1];
                int[] su = callees[u];
                if (epos[csp - 1] < su.length) {
                    int v = su[epos[csp - 1]++];
                    if (cut[v]) continue;
                    if (idx[v] < 0) {
                        idx[v] = low[v] = counter++;
                        tstack[tsp++] = v;
                        cstack[csp] = v; epos[csp++] = 0;
                    } else if (comp[v] < 0) {
                        low[u] = Math.min(low[u], idx[v]);
                    }
                    continue;
                }
                csp--;
                if (csp > 0) {
                    int p = cstack[csp - 1];
                    low[p] = Math.min(low[p], low[u]);
                }
                if (low[u] == idx[u]) {
                    compStart.add(members.size());
                    int w;
                    do {
                        w = tstack[--tsp];
                        comp[w] = comps;
                        members.add(w);
                    } while (w != u);
                    comps++;
                }
            }
        }
        compStart.add(members.size());

        int[] refs = new int[comps];
        for (int k = 0; k < members.size(); k++) {
            int u = members.get(k);
            for (int v : callees[u]) {
                if (!cut[v] && comp[v] != comp[u]) refs[comp[v]]++;
            }
        }

        int[] level = new int[comps];
        int maxLevel = -1;
        for (int c = 0; c < comps; c++) {
            int lv = 0;
            for (int k = compStart.get(c); k < compStart.get(c + 1); k++) {
                for (int v : callees[members.get(k)]) {
                    if (!cut[v] && comp[v] != c) lv = Math.max(lv, level[comp[v]] + 1);
                }
            }
            level[c] = lv;
            maxLevel = Math.max(maxLevel, lv);
        }
        List<List<Integer>> byLevel = new ArrayList<>(maxLevel + 1);
        for (int lv = 0; lv <= maxLevel; lv++) byLevel.add(new ArrayList<>());
        for (int c = 0; c < comps; c++) byLevel.get(level[c]).add(c);

        long[][][] summary = new long[comps][][];
        for (List<Integer> levelComps : byLevel) {
            LlvmUtil.parallelMapOrdered(levelComps, scheduler, c -> {
                SharedBits trig = new SharedBits(classWords);
                SharedBits rd   = new SharedBits(fieldWords);
                SharedBits wr   = new SharedBits(fieldWords);
                SharedBits nest = new SharedBits(cutWords);
                int from = compStart.get(c), to = compStart.get(c + 1);
                for (int k = from; k < to; k++) {
                    int u = members.get(k);
                    for (int id : g.trig()[u])   trig.set(id);
                    for (int id : g.reads()[u])  rd.set(id);
                    for (int id : g.writes()[u]) wr.set(id);
                    for (int v : callees[u]) {
                        if (cut[v]) { nest.set(cutId[v]); continue; }
                        if (comp[v] == c) continue;
                        long[][] s = summary[comp[v]];
                        trig.or(s[0]); rd.or(s[1]); wr.or(s[2]); nest.or(s[3]);
                    }
                }
                summary[c] = new long[][] { trig.bits, rd.bits, wr.bits, nest.bits };
                return Boolean.TRUE;
            });
            for (int c : levelComps) {
                for (int k = compStart.get(c); k < compStart.get(c + 1); k++) {
                    for (int v : callees[members.get(k)]) {
                        if (!cut[v] && comp[v] != c && --refs[comp[v]] == 0) summary[comp[v]] = null;
                    }
                }
            }
        }

        InitFacts[] out = new InitFacts[n];
        for (int root : roots) {
            long[][] s = summary[comp[root]];
            IntArrayList nested = new IntArrayList();
            if (s[3] != null) {
                for (int w = 0; w < s[3].length; w++) {
                    for (long word = s[3][w]; word != 0; word &= word - 1) {
                        nested.add(cutNodes.get((w << 6) + Long.numberOfTrailingZeros(word)));
                    }
                }
            }
            out[root] = new InitFacts(
                s[0] != null ? s[0] : new long[classWords],
                s[1] != null ? s[1] : new long[fieldWords],
                s[2] != null ? s[2] : new long[fieldWords],
                nested.toArray());
        }
        return out;
    }

    /** Copy-on-write bitset accumulator: adopts an incoming array by reference until it must diverge. */
    private static final class SharedBits {
        private final int words;
        long[] bits;
        private boolean owned;

        SharedBits(int words) { this.words = words; }

        void set(int id) {
            long mask = 1L << (id & 63);
            if (bits != null && (bits[id >>> 6] & mask) != 0) return;
            own();
            bits[id >>> 6] |= mask;
        }

        void or(long[] add) {
            if (add == null || add == bits) return;
            if (bits == null) { bits = add; return; }
            if (!owned) {
                if (subset(add, bits)) return;
                if (subset(bits, add)) { bits = add; return; }
            }
            own();
            for (int i = 0; i < words; i++) bits[i] |= add[i];
        }

        private void own() {
            if (owned) return;
            bits = bits == null ? new long[words] : bits.clone();
            owned = true;
        }

        private static boolean subset(long[] a, long[] b) {
            for (int i = 0; i < a.length; i++) {
                if ((a[i] & ~b[i]) != 0) return false;
            }
            return true;
        }
    }

    private static String sanitizeForWrapper(String s) {
        StringBuilder sb = new StringBuilder(s.length());
        for (int i = 0; i < s.length(); i++) {
            char c = s.charAt(i);
            if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z')
                || (c >= '0' && c <= '9') || c == '_') {
                sb.append(c);
            } else {
                sb.append('_');
            }
        }
        return sb.toString();
    }

    // ------------------------------------------------------------------
    //  <clinit> resurrection / ensuring / native declaration
    // ------------------------------------------------------------------

    private int resurrectRemovedClinits(Module module, DependencyResolver resolver) {
        int total = 0;
        boolean anyAdded = true;
        int guard = 0;
        final int maxPasses = 8;

        while (anyAdded && guard++ < maxPasses) {
            anyAdded = false;
            Set<String> neededOwners = collectTriggeredOwners(module, resolver);

            for (String owner : neededOwners) {
                ClassNode cn = resolver.getClassNode(owner);
                if (cn == null) continue;

                if (!cn.isExternal() && resolver.getClassBytes(owner) == null) {
                    resolver.reloadSystemClass(owner);
                    cn = resolver.getClassNode(owner);
                    if (cn == null) continue;
                }
                if (cn.isExternal()) continue;

                boolean declaresClinit = false;
                List<? extends MethodNode> jnLoop21 = cn.getMethods();
                for (MethodNode mn : jnLoop21) {
                    if (mn.getName().equals("<clinit>")
                        && mn.getDescriptor().equals("()V")) {
                        declaresClinit = true;
                        break;
                    }
                }
                if (!declaresClinit) continue;

                String clinitName = LlvmRuntime.mangleMethod(owner, "<clinit>", "()V");
                if (module.getFunction(clinitName) != null) continue;
                if (resolver.getClassBytes(owner) == null) continue;

                Function resurrected = retranslateClinit(owner, module, resolver);
                if (resurrected != null) {
                    total++;
                    anyAdded = true;
                    log.debug("Resurrected <clinit> of {}", owner);
                }
            }
        }
        return total;
    }

    private int ensureReferencedClinitsPresent(Module module, DependencyResolver resolver) {
        int added = 0;
        boolean changed = true;
        int guard = 0;
        final int maxPasses = 8;

        while (changed && guard++ < maxPasses) {
            changed = false;
            Set<String> referenced = collectTriggeredOwners(module, resolver);
            for (String owner : referenced) {
                ClassNode cn = resolver.getClassNode(owner);
                if (cn == null || cn.isExternal()) continue;

                if (resolver.getClassBytes(owner) == null) {
                    resolver.reloadSystemClass(owner);
                    cn = resolver.getClassNode(owner);
                    if (cn == null || cn.isExternal()) continue;
                }
                boolean declaresClinit = false;
                List<? extends MethodNode> jnLoop23 = cn.getMethods();
                for (MethodNode mn : jnLoop23) {
                    if (mn.getName().equals("<clinit>")
                        && mn.getDescriptor().equals("()V")) {
                        declaresClinit = true;
                        break;
                    }
                }
                if (!declaresClinit) continue;

                String clinitName = LlvmRuntime.mangleMethod(owner, "<clinit>", "()V");
                if (module.getFunction(clinitName) != null) continue;
                if (resolver.getClassBytes(owner) == null) continue;

                Function resurrected = retranslateClinit(owner, module, resolver);
                if (resurrected != null) {
                    added++;
                    changed = true;
                    log.debug("Ensured <clinit> of {}", owner);
                }
            }
        }
        return added;
    }

    private Set<String> collectTriggeredOwners(Module module, DependencyResolver resolver) {
        List<Function> live = new ArrayList<>();
        for (Function f : module.getFunctions()) {
            if (f.getEntryBlock() != null) live.add(f);
        }
        List<Set<String>> perFunction = LlvmUtil.parallelMapOrdered(live, scheduler, f -> {
            Set<String> owners = new LinkedHashSet<>();
            for (BasicBlock b : f.getBlocks()) {
                for (Instruction inst : b.getInstructions()) {
                    Opcode op = inst.getOpcode();
                    if (op == Opcode.GET_STATIC || op == Opcode.PUT_STATIC
                        || op == Opcode.NEW) {
                        String owner = extractTriggerOwner(inst);
                        if (owner != null && !owner.isEmpty()) owners.add(owner);
                    } else if (op == Opcode.STATIC_CALL || op == Opcode.CALL) {
                        String callee = extractCalleeConstant(inst, 0);
                        if (callee == null) continue;

                        int dotIdx = callee.lastIndexOf('.');
                        int parenIdx = callee.indexOf('(');
                        if (dotIdx <= 0 || parenIdx <= dotIdx) continue;

                        String owner = callee.substring(0, dotIdx);
                        String methodPart = callee.substring(dotIdx + 1);
                        int localParenIdx = parenIdx - dotIdx - 1;
                        String methodName = methodPart.substring(0, localParenIdx);
                        String descriptor = methodPart.substring(localParenIdx);

                        String[] foundOwner = new String[1];
                        MethodNode mn = resolver.findMethodInHierarchy(
                            owner, methodName, descriptor, foundOwner);
                        if (mn != null && mn.isNative()) continue;
                        String declOwner = (foundOwner[0] != null && !foundOwner[0].isEmpty())
                            ? foundOwner[0] : owner;
                        owners.add(declOwner);
                    }
                }
            }
            return owners;
        });
        Set<String> owners = new HashSet<>();
        for (Set<String> part : perFunction) owners.addAll(part);

        Deque<String> worklist = new ArrayDeque<>(owners);
        while (!worklist.isEmpty()) {
            String owner = worklist.poll();
            ClassNode cn = resolver.getClassNode(owner);
            if (cn == null) continue;
            String sup = cn.getSuperName();
            if (sup == null || sup.isEmpty() || sup.equals(owner)
                || "java/lang/Object".equals(sup)) continue;
            if (owners.add(sup)) worklist.add(sup);
        }

        return owners;
    }

    private Function retranslateClinit(String className, Module module, DependencyResolver resolver) {
        byte[] bytes = resolver.getClassBytes(className);
        if (bytes == null) return null;

        MethodReference ref = new MethodReference(className, "<clinit>", "()V");
        IrBuilder builder = new IrBuilder(module);
        MethodTranslator translator = new MethodTranslator(ref, true, builder, resolver);

        try {
            ClassReader reader = new ClassReader(bytes);
            reader.accept(new ClassVisitor(Opcodes.ASM9) {
                @Override
                public MethodVisitor visitMethod(int access, String name, String desc,
                                                 String signature, String[] exceptions) {
                    if (name.equals("<clinit>") && desc.equals("()V")) return translator;
                    return null;
                }
            }, ClassReader.SKIP_DEBUG);
        } catch (Exception e) {
            log.warn("Failed to re-translate <clinit> of {}: {}", className, e.getMessage());
            return null;
        }

        Function func = translator.getCurrentFunction();
        if (func == null) return null;

        try {
            new SSATransformer().transform(func);
        } catch (Exception e) {
            log.warn("SSA transform failed for resurrected <clinit> of {}: {}",
                className, e.getMessage());
        }
        return func;
    }

    private int declareMissingNativeTargets(Module module, DependencyResolver resolver) {
        int added = 0;
        boolean changed = true;
        int guard = 0;
        final int maxPasses = 8;

        while (changed && guard++ < maxPasses) {
            changed = false;

            List<Function> live = new ArrayList<>();
            for (Function f : module.getFunctions()) {
                if (f.getEntryBlock() != null) live.add(f);
            }
            List<Set<String>> perFunction = LlvmUtil.parallelMapOrdered(live, scheduler, f -> {
                Set<String> found = new LinkedHashSet<>();
                for (BasicBlock b : f.getBlocks()) {
                    for (Instruction inst : b.getInstructions()) {
                        Opcode op = inst.getOpcode();
                        if (op != Opcode.STATIC_CALL && op != Opcode.CALL) continue;
                        String callee = extractCalleeConstant(inst, 0);
                        if (callee != null) found.add(callee);
                    }
                }
                return found;
            });
            Set<String> callees = new HashSet<>();
            for (Set<String> part : perFunction) callees.addAll(part);

            List<String> calleeList = new ArrayList<>(callees);
            List<String> nativeOwners = LlvmUtil.parallelMapOrdered(calleeList, scheduler, calleeName -> {
                int dotIdx = calleeName.lastIndexOf('.');
                int parenIdx = calleeName.indexOf('(');
                if (dotIdx <= 0 || parenIdx <= dotIdx) return null;
                String owner = calleeName.substring(0, dotIdx);
                String methodName = calleeName.substring(dotIdx + 1, parenIdx);
                String descriptor = calleeName.substring(parenIdx);
                String[] foundOwner = new String[1];
                MethodNode mn = resolver.findMethodInHierarchy(
                    owner, methodName, descriptor, foundOwner);
                if (mn == null || !mn.isNative()) return null;
                return foundOwner[0] != null ? foundOwner[0] : owner;
            });

            for (int ci = 0; ci < calleeList.size(); ci++) {
                String actualOwner = nativeOwners.get(ci);
                if (actualOwner == null) continue;
                String calleeName = calleeList.get(ci);
                int dotIdx = calleeName.lastIndexOf('.');
                int parenIdx = calleeName.indexOf('(');
                String methodName = calleeName.substring(dotIdx + 1, parenIdx);
                String descriptor = calleeName.substring(parenIdx);
                String nativeName = "__jnative_"
                    + LlvmRuntime.mangleMethod(actualOwner, methodName, descriptor);
                if (module.getFunction(nativeName) != null) continue;

                Type retType = TypeResolver.descToReturnType(descriptor);
                List<Type> paramTypes = TypeResolver.descToParamTypes(descriptor);
                Function func = new Function(nativeName, retType);
                func.setOwnerClass(actualOwner);
                int slot = 0;
                for (int i = 0; i < paramTypes.size(); i++) {
                    Type t = paramTypes.get(i);
                    func.addParameter(new Parameter(t, slot, i));
                    slot += (t == Type.LONG || t == Type.DOUBLE) ? 2 : 1;
                }
                module.addFunction(func);
                added++;
                changed = true;
            }
        }
        return added;
    }

    // ------------------------------------------------------------------
    //  <clinit> sorting
    // ------------------------------------------------------------------

    private List<String> collectBootstrapPhaseFunctions(DependencyResolver resolver) {
        List<String> phases = new ArrayList<>();
        ClassNode systemNode = resolver.getClassNode("java/lang/System");
        if (systemNode == null || systemNode.isExternal()) {
            log.warn("java.lang.System is not loaded; no bootstrap phases will be scheduled");
            return phases;
        }
        List<? extends MethodNode> jnLoop27 = systemNode.getMethods();
        for (MethodNode mn : jnLoop27) {
            if (!mn.isStatic()) continue;
            String n = mn.getName();
            if (!n.startsWith("initPhase")) continue;
            if (n.equals("<clinit>") || n.equals("<init>")) continue;
            phases.add(LlvmRuntime.mangleMethod("java/lang/System", n, mn.getDescriptor()));
        }
        phases.sort(Comparator.naturalOrder());
        return phases;
    }

    private List<Function> collectPhaseFunctions(Module module,
                                                 DependencyResolver resolver) {
        List<String> names = collectBootstrapPhaseFunctions(resolver);
        List<Function> result = new ArrayList<>(names.size());
        for (String name : names) {
            Function f = module.getFunction(name);
            if (f != null && f.getEntryBlock() != null) result.add(f);
        }
        return result;
    }

    private List<ClinitScheduleEntry> sortInitializers(
        List<Function> clinitFunctions,
        List<Function> phaseFunctions,
        DependencyResolver resolver,
        Module module,
        InitGraph g,
        String entryClass,
        String entryMethod,
        String entryDescriptor) {

        if (clinitFunctions.isEmpty() && phaseFunctions.isEmpty()) {
            return List.of();
        }

        System.out.println("Sorting " + clinitFunctions.size()
            + " <clinit> and " + phaseFunctions.size() + " bootstrap-phase function(s)...");

        Set<Function> phaseSet = new HashSet<>(phaseFunctions);

        Set<String> clinitNames = new HashSet<>();
        for (Function f : clinitFunctions) clinitNames.add(f.getName());

        Map<String, Function> classNameToClinit = new HashMap<>();
        Map<String, String>   clinitNameToClassName = new HashMap<>();
        for (ClassNode cn : resolver.getClassMap().values()) {
            String clinitName = LlvmRuntime.mangleMethod(cn.getName(), "<clinit>", "()V");
            if (!clinitNames.contains(clinitName)) continue;
            Function clinit = module.getFunction(clinitName);
            if (clinit == null) continue;
            classNameToClinit.put(cn.getName(), clinit);
            clinitNameToClassName.put(clinitName, cn.getName());
        }

        final List<Function> liveFunctions = g.live();
        final Map<String, Integer> funcIndex = g.index();
        final List<String> classList = g.classes();
        final List<String> fieldList = g.fields();
        final Map<String, Integer> fieldIdMap = g.fieldIds();
        final int fieldWords = g.fieldWords();

        Set<String> allInitializerNames = new HashSet<>(clinitNames);
        for (Function f : phaseFunctions) allInitializerNames.add(f.getName());

        List<Function> allInit = new ArrayList<>(clinitFunctions.size() + phaseFunctions.size());
        allInit.addAll(clinitFunctions);
        allInit.addAll(phaseFunctions);

        boolean[] cut = new boolean[liveFunctions.size()];
        for (String name : allInitializerNames) {
            Integer idx = funcIndex.get(name);
            if (idx != null) cut[idx] = true;
        }
        List<Integer> roots = new ArrayList<>(allInit.size());
        for (Function init : allInit) {
            Integer idx = funcIndex.get(init.getName());
            if (idx != null) roots.add(idx);
        }
        InitFacts[] initFacts = closeOverInitializers(g, cut, roots);

        final long[][] initTriggerBits = new long[liveFunctions.size()][];
        final long[][] initReadBits    = new long[liveFunctions.size()][];
        final long[][] initWriteBits   = new long[liveFunctions.size()][];
        final int[][]  nestedInit      = new int[liveFunctions.size()][];
        for (int idx : roots) {
            initTriggerBits[idx] = initFacts[idx].trig();
            initReadBits[idx]    = initFacts[idx].reads();
            initWriteBits[idx]   = initFacts[idx].writes();
            nestedInit[idx]      = initFacts[idx].nested();
        }
        initFacts = null;

        // Every initializer's trigger facts become direct dependency
        // edges, indexed by function position instead of by Function or
        // name hash lookups.
        final int[][] triggeredDeps = new int[liveFunctions.size()][];
        forEachParallel(allInit, init -> {
            if (phaseSet.contains(init)) return;
            Integer initIdxObj = funcIndex.get(init.getName());
            if (initIdxObj == null) return;
            int initIdx = initIdxObj;
            IntArrayList depList = new IntArrayList();

            String ownClass = clinitNameToClassName.get(init.getName());
            if (ownClass != null) {
                ClassNode cn = resolver.getClassNode(ownClass);
                Set<String> visited = new HashSet<>();
                while (cn != null && cn.getSuperName() != null
                    && !cn.getSuperName().equals(cn.getName())
                    && visited.add(cn.getSuperName())) {
                    String sup = cn.getSuperName();
                    if ("java/lang/Object".equals(sup)) break;
                    Function dep = classNameToClinit.get(sup);
                    if (dep != null) {
                        int depIdx = funcIndex.get(dep.getName());
                        if (depIdx != initIdx) depList.add(depIdx);
                    }
                    cn = resolver.getClassNode(sup);
                }
            }

            int[] nested = nestedInit[initIdx];
            if (nested != null) {
                for (int nestedIdx : nested) {
                    String nestedClass = clinitNameToClassName.get(
                        liveFunctions.get(nestedIdx).getName());
                    if (nestedClass == null) continue;
                    Function dep = classNameToClinit.get(nestedClass);
                    if (dep != null) {
                        int depIdx = funcIndex.get(dep.getName());
                        if (depIdx != initIdx) depList.add(depIdx);
                    }
                }
            }

            long[] bits = initTriggerBits[initIdx];
            if (bits != null) {
                for (int w = 0; w < bits.length; w++) {
                    long word = bits[w];
                    while (word != 0) {
                        int bit = Long.numberOfTrailingZeros(word);
                        Function dep = classNameToClinit.get(
                            classList.get((w << 6) + bit));
                        if (dep != null) {
                            int depIdx = funcIndex.get(dep.getName());
                            if (depIdx != initIdx) depList.add(depIdx);
                        }
                        word &= word - 1;
                    }
                }
            }

            depList.sortUnique();
            triggeredDeps[initIdx] = depList.toArray();
        });

        // Field writers/readers, as function indices per field id.
        IntArrayList[] fieldWriters = new IntArrayList[fieldList.size()];
        IntArrayList[] fieldReaders = new IntArrayList[fieldList.size()];
        for (Function init : allInit) {
            Integer initIdxObj = funcIndex.get(init.getName());
            if (initIdxObj == null) continue;
            int initIdx = initIdxObj;
            long[] rbits = initReadBits[initIdx];
            if (rbits != null) {
                for (int w = 0; w < rbits.length; w++) {
                    long word = rbits[w];
                    while (word != 0) {
                        int fieldId = (w << 6) + Long.numberOfTrailingZeros(word);
                        if (fieldReaders[fieldId] == null) {
                            fieldReaders[fieldId] = new IntArrayList();
                        }
                        fieldReaders[fieldId].add(initIdx);
                        word &= word - 1;
                    }
                }
            }
            long[] wbits = initWriteBits[initIdx];
            if (wbits != null) {
                for (int w = 0; w < wbits.length; w++) {
                    long word = wbits[w];
                    while (word != 0) {
                        int fieldId = (w << 6) + Long.numberOfTrailingZeros(word);
                        if (fieldWriters[fieldId] == null) {
                            fieldWriters[fieldId] = new IntArrayList();
                        }
                        fieldWriters[fieldId].add(initIdx);
                        word &= word - 1;
                    }
                }
            }
        }

        IntArrayList[] depsList = new IntArrayList[liveFunctions.size()];
        int baseEdges = 0;
        for (Function f : allInit) {
            Integer idxObj = funcIndex.get(f.getName());
            if (idxObj == null) continue;
            int idx = idxObj;
            IntArrayList d = new IntArrayList();
            int[] base = triggeredDeps[idx];
            if (base != null) d.addAll(base);
            d.sortUnique();
            depsList[idx] = d;
            baseEdges += d.size();
        }

        final int[] initOrdinal = new int[liveFunctions.size()];
        Arrays.fill(initOrdinal, -1);
        final IntArrayList ordinalToIdx = new IntArrayList();
        for (Function f : allInit) {
            Integer idxObj = funcIndex.get(f.getName());
            if (idxObj == null || initOrdinal[idxObj] >= 0) continue;
            initOrdinal[idxObj] = ordinalToIdx.size();
            ordinalToIdx.add(idxObj);
        }
        final int initWords = (ordinalToIdx.size() + 63) >>> 6;
        final long[][] writerMask = new long[fieldList.size()][];
        final IntArrayList[] readerFields = new IntArrayList[ordinalToIdx.size()];
        for (int fieldId = 0; fieldId < fieldList.size(); fieldId++) {
            IntArrayList writers = fieldWriters[fieldId];
            IntArrayList readers = fieldReaders[fieldId];
            if (writers == null || writers.isEmpty() || readers == null) continue;
            long[] mask = new long[initWords];
            for (int wi = 0; wi < writers.size(); wi++) {
                int ord = initOrdinal[writers.get(wi)];
                mask[ord >>> 6] |= 1L << ord;
            }
            writerMask[fieldId] = mask;
            for (int ri = 0; ri < readers.size(); ri++) {
                int ord = initOrdinal[readers.get(ri)];
                if (readerFields[ord] == null) readerFields[ord] = new IntArrayList();
                readerFields[ord].add(fieldId);
            }
        }
        forEachIndexParallel(ordinalToIdx.size(), ord -> {
            IntArrayList fields = readerFields[ord];
            if (fields == null) return;
            int reader = ordinalToIdx.get(ord);
            IntArrayList rd = depsList[reader];
            if (rd == null) return;
            long[] acc = new long[initWords];
            for (int fi = 0; fi < fields.size(); fi++) {
                long[] mask = writerMask[fields.get(fi)];
                for (int w = 0; w < initWords; w++) acc[w] |= mask[w];
            }
            acc[ord >>> 6] &= ~(1L << ord);
            for (int w = 0; w < initWords; w++) {
                long word = acc[w];
                while (word != 0) {
                    rd.add(ordinalToIdx.get((w << 6) + Long.numberOfTrailingZeros(word)));
                    word &= word - 1;
                }
            }
        });

        int[][] deps = new int[liveFunctions.size()][];
        forEachIndexParallel(ordinalToIdx.size(), ord -> {
            int idx = ordinalToIdx.get(ord);
            IntArrayList d = depsList[idx];
            d.sortUnique();
            deps[idx] = d.toArray();
        });
        int finalEdges = 0;
        for (int ord = 0; ord < ordinalToIdx.size(); ord++) finalEdges += deps[ordinalToIdx.get(ord)].length;
        int provenanceEdges = finalEdges - baseEdges;
        if (provenanceEdges > 0) {
            System.out.println("Added " + provenanceEdges
                + " static-field provenance edge(s) to init dependency graph.");
        }

        IntArrayList[] revList = new IntArrayList[liveFunctions.size()];
        for (Function f : allInit) {
            Integer readerObj = funcIndex.get(f.getName());
            if (readerObj == null) continue;
            int reader = readerObj;
            for (int dep : deps[reader]) {
                if (revList[dep] == null) revList[dep] = new IntArrayList();
                revList[dep].add(reader);
            }
        }
        int[][] revDeps = new int[liveFunctions.size()][];
        for (int i = 0; i < revList.length; i++) {
            if (revList[i] == null) continue;
            revList[i].sortUnique();
            revDeps[i] = revList[i].toArray();
        }

        Map<String, Integer> activationDepth = computeActivationDepth(
            g, clinitNames,
            entryRoots(entryClass, entryMethod, entryDescriptor));

        boolean[] isClinitIdx = new boolean[liveFunctions.size()];
        for (String name : clinitNames) {
            Integer idx = funcIndex.get(name);
            if (idx != null) isClinitIdx[idx] = true;
        }
        int[][] clinitAdj = new int[liveFunctions.size()][];
        for (Function c : clinitFunctions) {
            Integer idxObj = funcIndex.get(c.getName());
            if (idxObj == null || clinitAdj[idxObj] != null) continue;
            int[] all = deps[idxObj];
            int[] out = new int[all.length];
            int k = 0;
            for (int depIdx : all) if (isClinitIdx[depIdx]) out[k++] = depIdx;
            clinitAdj[idxObj] = Arrays.copyOf(out, k);
        }
        ClinitGraph clinitDeps = new ClinitGraph(funcIndex, clinitAdj, liveFunctions);
        List<Function> clinitOrder = tarjanLinearize(clinitFunctions, clinitDeps, activationDepth);

        List<Function> phaseOrder = new ArrayList<>(phaseFunctions);
        phaseOrder.sort(Comparator.comparingInt(Analyzer::phaseOrdinal));

        int[] clinitIndex = new int[liveFunctions.size()];
        Arrays.fill(clinitIndex, -1);
        for (int i = 0; i < clinitOrder.size(); i++) {
            Integer idxObj = funcIndex.get(clinitOrder.get(i).getName());
            if (idxObj != null) clinitIndex[idxObj] = i;
        }

        Map<Function, Integer> afterMap  = new HashMap<>();
        Map<Function, Integer> beforeMap = new HashMap<>();
        for (Function p : phaseOrder) {
            int pIdx = funcIndex.get(p.getName());
            int after = 0;
            for (int d : transitiveClosureInt(deps, pIdx)) {
                int idx = clinitIndex[d];
                if (idx >= 0 && idx + 1 > after) after = idx + 1;
            }
            afterMap.put(p, after);

            int before = clinitOrder.size();
            for (int d : transitiveClosureInt(revDeps, pIdx)) {
                int idx = clinitIndex[d];
                if (idx >= 0 && idx < before) before = idx;
            }
            beforeMap.put(p, before);

            System.out.println("Phase placement: " + p.getName()
                + " after=" + after + ", before=" + before);
        }

        Set<String> deferred = computeDeferredClinits(
            clinitOrder, phaseOrder, afterMap,
            initReadBits, initWriteBits, funcIndex, fieldIdMap, fieldWords);
        deferred.addAll(computeJniDependentClinits(module, clinitOrder));
        deferred.addAll(computeMissingClassClinits(clinitOrder, resolver));

        if (!deferred.isEmpty()) {
            this.deferredClinits.addAll(deferred);

            System.out.println("Deferring " + deferred.size()
                + " <clinit>(s) to lazy initialization.");

            Set<Function> deferredSet = new HashSet<>();
            for (Function c : clinitOrder) {
                if (deferred.contains(c.getName())) deferredSet.add(c);
            }
            clinitOrder.removeIf(deferredSet::contains);

            int[] trimmedAfterDefer = new int[liveFunctions.size()];
            Arrays.fill(trimmedAfterDefer, -1);
            for (int i = 0; i < clinitOrder.size(); i++) {
                Integer idxObj = funcIndex.get(clinitOrder.get(i).getName());
                if (idxObj != null) trimmedAfterDefer[idxObj] = i;
            }
            for (Function p : phaseOrder) {
                int pIdx = funcIndex.get(p.getName());
                int afterTrimmed = 0;
                for (int d : transitiveClosureInt(deps, pIdx)) {
                    int idx = trimmedAfterDefer[d];
                    if (idx >= 0 && idx + 1 > afterTrimmed) afterTrimmed = idx + 1;
                }
                afterMap.put(p, afterTrimmed);

                int beforeTrimmed = clinitOrder.size();
                for (int d : transitiveClosureInt(revDeps, pIdx)) {
                    int idx = trimmedAfterDefer[d];
                    if (idx >= 0 && idx < beforeTrimmed) beforeTrimmed = idx;
                }
                beforeMap.put(p, beforeTrimmed);

                System.out.println("Phase placement (post-defer): " + p.getName()
                    + " after=" + afterTrimmed + ", before=" + beforeTrimmed);
            }
        }

        Map<Function, Integer> clinitLevels = new HashMap<>();
        Set<Function> cyclicClinits = new HashSet<>();
        computeClinitLevelsAndCyclic(clinitOrder, clinitDeps, clinitLevels, cyclicClinits);

        clinitOrder.sort(Comparator.comparingInt(f -> clinitLevels.getOrDefault(f, 0)));

        int[] trimmedIdx = new int[liveFunctions.size()];
        Arrays.fill(trimmedIdx, -1);
        for (int i = 0; i < clinitOrder.size(); i++) {
            Integer idxObj = funcIndex.get(clinitOrder.get(i).getName());
            if (idxObj != null) trimmedIdx[idxObj] = i;
        }
        for (Function p : phaseOrder) {
            int pIdx = funcIndex.get(p.getName());
            int after = 0;
            for (int d : transitiveClosureInt(deps, pIdx)) {
                int idx = trimmedIdx[d];
                if (idx >= 0 && idx + 1 > after) after = idx + 1;
            }
            afterMap.put(p, after);

            int before = clinitOrder.size();
            for (int d : transitiveClosureInt(revDeps, pIdx)) {
                int idx = trimmedIdx[d];
                if (idx >= 0 && idx < before) before = idx;
            }
            beforeMap.put(p, before);
        }

        List<ClinitScheduleEntry> result =
            new ArrayList<>(clinitOrder.size() + phaseOrder.size());
        int ci = 0;
        int prevPhaseSlot = 0;
        int groupCounter = 0;
        int currentLevel = -2;
        for (Function p : phaseOrder) {
            int after  = afterMap.get(p);
            int before = beforeMap.get(p);
            int target = Math.max(after, prevPhaseSlot);

            if (target > before) {
                System.out.println("WARNING: phase " + p.getName()
                    + " has cyclic dependency with clinits (after=" + after
                    + ", before=" + before + "); placed at " + target
                    + " (phase's own dependency edges take priority)");
            }

            while (ci < target && ci < clinitOrder.size()) {
                Function c = clinitOrder.get(ci++);
                int pg;
                if (cyclicClinits.contains(c)) {
                    pg = -1;
                    currentLevel = -2;
                } else {
                    int lvl = clinitLevels.getOrDefault(c, 0);
                    if (lvl != currentLevel) { groupCounter++; currentLevel = lvl; }
                    pg = groupCounter;
                }
                result.add(new ClinitScheduleEntry(c, false, pg));
            }
            result.add(new ClinitScheduleEntry(p, true, -1));
            currentLevel = -2;
            prevPhaseSlot = target;
        }
        while (ci < clinitOrder.size()) {
            Function c = clinitOrder.get(ci++);
            int pg;
            if (cyclicClinits.contains(c)) {
                pg = -1;
                currentLevel = -2;
            } else {
                int lvl = clinitLevels.getOrDefault(c, 0);
                if (lvl != currentLevel) { groupCounter++; currentLevel = lvl; }
                pg = groupCounter;
            }
            result.add(new ClinitScheduleEntry(c, false, pg));
        }

        int cycles = countBrokenCycleEdges(clinitOrder, clinitDeps);
        if (cycles > 0) {
            System.out.println("Clinit cycles: " + cycles
                + " edge(s) inside a <clinit> cycle run in reverse order "
                + "(nested-init semantics of JVMS 5.5).");
        }
        System.out.println("Initialization sort complete (" + result.size()
            + " entries: " + clinitOrder.size() + " clinits, "
            + phaseFunctions.size() + " phase(s)).");
        return result;
    }

    private static int phaseOrdinal(Function f) {
        String name = f.getName();
        int idx = name.indexOf("initPhase");
        if (idx < 0) return Integer.MAX_VALUE;
        int start = idx + "initPhase".length();
        int end = start;
        while (end < name.length() && Character.isDigit(name.charAt(end))) end++;
        if (end == start) return Integer.MAX_VALUE;
        try {
            return Integer.parseInt(name.substring(start, end));
        } catch (NumberFormatException e) {
            return Integer.MAX_VALUE;
        }
    }

    private static int[] transitiveClosureInt(int[][] graph, int start) {
        boolean[] visited = new boolean[graph.length];
        int[] stack = new int[graph.length];
        IntArrayList order = new IntArrayList();
        int top = 0;
        visited[start] = true;
        stack[top++] = start;
        while (top > 0) {
            int cur = stack[--top];
            order.add(cur);
            int[] succ = graph[cur];
            if (succ == null) continue;
            for (int next : succ) {
                if (!visited[next]) {
                    visited[next] = true;
                    stack[top++] = next;
                }
            }
        }
        return order.toArray();
    }

    private static final class IntArrayList {
        private int[] data = new int[4];
        private int size;

        void add(int value) {
            if (size == data.length) {
                data = Arrays.copyOf(data, size << 1);
            }
            data[size++] = value;
        }

        void addAll(int[] values) {
            for (int value : values) add(value);
        }

        int get(int index) {
            return data[index];
        }

        int size() {
            return size;
        }

        boolean isEmpty() {
            return size == 0;
        }

        void sortUnique() {
            if (size < 2) return;
            Arrays.sort(data, 0, size);
            int write = 1;
            for (int read = 1; read < size; read++) {
                if (data[read] != data[write - 1]) {
                    data[write++] = data[read];
                }
            }
            size = write;
        }

        int[] toArray() {
            return Arrays.copyOf(data, size);
        }
    }


    private static Function resolveCallTarget(Module module, String callee) {
        if (callee == null || callee.indexOf('(') < 0) return null;
        Function f = module.getFunction(LlvmRuntime.mangleCallable(callee));
        if (f == null) f = module.getFunction("__jnative_" + LlvmRuntime.mangleCallable(callee));
        if (f == null) f = module.getFunction(callee);
        return f;
    }

    private Set<String> computeJniDependentClinits(Module module, List<Function> clinitOrder) {
        Map<Function, Set<Function>> callers = new HashMap<>();
        Set<Function> tainted = new HashSet<>();
        Deque<Function> work = new ArrayDeque<>();

        final List<? extends Function> functions = module.getFunctions();
        final int n = functions.size();
        final Function[][] targetsOf = new Function[n][];
        final boolean[] callsJni = new boolean[n];
        forEachIndexParallel(n, i -> {
            Function f = functions.get(i);
            if (f.getEntryBlock() == null) return;
            List<Function> targets = new ArrayList<>();
            boolean jni = false;
            for (BasicBlock b : f.getBlocks()) {
                for (Instruction inst : b.getInstructions()) {
                    Opcode op = inst.getOpcode();
                    if (op != Opcode.CALL && op != Opcode.STATIC_CALL && op != Opcode.SPECIAL_CALL
                        && op != Opcode.VIRTUAL_CALL && op != Opcode.INTERFACE_CALL) continue;
                    for (int k = 0; k < Math.min(2, inst.getOperands().size()); k++) {
                        Function target = resolveCallTarget(module, extractCalleeConstant(inst, k));
                        if (target == null) continue;
                        if (target.isJniNative() && target.getEntryBlock() == null) {
                            jni = true;
                        } else {
                            targets.add(target);
                        }
                    }
                }
            }
            targetsOf[i] = targets.toArray(new Function[0]);
            callsJni[i] = jni;
        });
        for (int i = 0; i < n; i++) {
            Function[] targets = targetsOf[i];
            if (targets == null) continue;
            Function f = functions.get(i);
            if (callsJni[i] && tainted.add(f)) work.add(f);
            for (Function target : targets) {
                callers.computeIfAbsent(target, x -> new HashSet<>()).add(f);
            }
        }

        while (!work.isEmpty()) {
            Function f = work.poll();
            for (Function caller : callers.getOrDefault(f, Set.of())) {
                if (tainted.add(caller)) work.add(caller);
            }
        }

        Set<String> result = new LinkedHashSet<>();
        for (Function c : clinitOrder) {
            if (tainted.contains(c)) result.add(c.getName());
        }
        if (!result.isEmpty()) {
            System.out.println("Deferring " + result.size()
                + " <clinit>(s) that call JNI natives to lazy initialization.");
        }
        return result;
    }

    /**
     * A <clinit> that directly uses a class absent from the classpath (e.g. Spring's
     * CoroutinesUtils -> kotlin.jvm.JvmClassMappingKt) throws NoClassDefFoundError when it
     * runs. The JVM only runs it on first use of its class (guarded by KotlinDetector etc.),
     * so it must stay lazy instead of running eagerly at startup.
     */
    private Set<String> computeMissingClassClinits(List<Function> clinitOrder,
                                                   DependencyResolver resolver) {
        List<Boolean> missing = LlvmUtil.parallelMapOrdered(clinitOrder, scheduler, c -> {
            if (c.getEntryBlock() == null) return Boolean.FALSE;
            for (BasicBlock b : c.getBlocks()) {
                for (Instruction inst : b.getInstructions()) {
                    Opcode op = inst.getOpcode();
                    List<String> owners = new ArrayList<>(3);
                    owners.add(extractTriggerOwner(inst));
                    if (op == Opcode.CALL || op == Opcode.STATIC_CALL || op == Opcode.SPECIAL_CALL
                        || op == Opcode.VIRTUAL_CALL || op == Opcode.INTERFACE_CALL) {
                        for (int k = 0; k < 2; k++) {
                            String callee = extractCalleeConstant(inst, k);
                            int paren = callee == null ? -1 : callee.indexOf('(');
                            int dot = callee == null ? -1 : callee.indexOf('.');
                            if (dot > 0 && (paren < 0 || dot < paren)) owners.add(callee.substring(0, dot));
                        }
                    }
                    for (String owner : owners) {
                        if (owner == null || owner.isEmpty() || owner.charAt(0) == '[') continue;
                        if (resolver.isMissingClass(owner)) return Boolean.TRUE;
                    }
                }
            }
            return Boolean.FALSE;
        });
        Set<String> result = new LinkedHashSet<>();
        for (int i = 0; i < clinitOrder.size(); i++) {
            if (missing.get(i)) result.add(clinitOrder.get(i).getName());
        }
        if (!result.isEmpty()) {
            System.out.println("Deferring " + result.size()
                + " <clinit>(s) that use classes missing from the classpath to lazy initialization.");
        }
        return result;
    }

    private Set<String> computeDeferredClinits(
        List<Function> clinitOrder,
        List<Function> phaseOrder,
        Map<Function, Integer> afterMap,
        long[][] initReadBits,
        long[][] initWriteBits,
        Map<String, Integer> funcIndex,
        Map<String, Integer> fieldIdMap,
        int fieldWords) {

        Map<Function, long[]> phaseDirectReadBits = new HashMap<>();
        for (Function p : phaseOrder) {
            long[] bits = new long[fieldWords];
            for (BasicBlock b : p.getBlocks()) {
                for (Instruction inst : b.getInstructions()) {
                    if (inst.getOpcode() != Opcode.GET_STATIC) continue;
                    String key = extractStaticFieldKey(inst);
                    if (key == null) continue;
                    Integer id = fieldIdMap.get(key);
                    if (id != null) bits[id >>> 6] |= 1L << (id & 63);
                }
            }
            phaseDirectReadBits.put(p, bits);
        }

        Set<String> deferred = new LinkedHashSet<>();
        final int MAX_PASSES = 8;
        boolean changed = true;
        int pass = 0;

        while (changed && pass++ < MAX_PASSES) {
            changed = false;

            for (Function p : phaseOrder) {
                int after = afterMap.getOrDefault(p, 0);
                if (after <= 0) continue;

                long[] pWrites = initWriteBits[funcIndex.get(p.getName())];
                if (pWrites == null || bitsEmpty(pWrites)) continue;

                long[] pDirectReads = phaseDirectReadBits.get(p);

                int scanEnd = Math.min(after, clinitOrder.size());
                for (int i = 0; i < scanEnd; i++) {
                    Function c = clinitOrder.get(i);
                    String cName = c.getName();
                    if (deferred.contains(cName)) continue;

                    Integer cIdxObj = funcIndex.get(cName);
                    if (cIdxObj == null) continue;
                    int cIdx = cIdxObj;
                    long[] cReads  = initReadBits[cIdx];
                    long[] cWrites = initWriteBits[cIdx];
                    if (cReads == null || cWrites == null) continue;

                    boolean cReadsP  = bitsIntersect(cReads,  pWrites);
                    boolean cWritesP = (pDirectReads != null) && bitsIntersect(cWrites, pDirectReads);

                    if (cReadsP && !cWritesP) {
                        deferred.add(cName);
                        changed = true;
                    }
                }
            }

            if (changed) {
                Map<Function, Integer> trimmedIdx = new HashMap<>();
                int k = 0;
                for (Function c : clinitOrder) {
                    if (!deferred.contains(c.getName())) trimmedIdx.put(c, k++);
                }
                for (Function p : phaseOrder) {
                    Integer prev = afterMap.get(p);
                    if (prev != null && prev > trimmedIdx.size()) afterMap.put(p, trimmedIdx.size());
                }
            }
        }

        if (pass >= MAX_PASSES) {
            System.out.println("Deferral fixed point did not converge after " + MAX_PASSES
                + " passes; " + deferred.size() + " clinit(s) deferred so far.");
        }

        return deferred;
    }

    private static boolean bitsIntersect(long[] a, long[] b) {
        int n = Math.min(a.length, b.length);
        for (int i = 0; i < n; i++) {
            if ((a[i] & b[i]) != 0) return true;
        }
        return false;
    }

    private static boolean bitsEmpty(long[] bits) {
        for (long bit : bits) {
            if (bit != 0) return false;
        }
        return true;
    }

    private <T> void forEachParallel(List<T> items,
                                     java.util.function.Consumer<T> action) {
        if (items.isEmpty()) return;

        CountDownLatch latch = new CountDownLatch(items.size());
        AtomicReference<Throwable> failure = new AtomicReference<>();

        for (T item : items) {
            scheduler.schedule(() -> {
                try {
                    action.accept(item);
                } catch (Throwable t) {
                    failure.compareAndSet(null, t);
                } finally {
                    latch.countDown();
                }
            });
        }

        try {
            latch.await();
        } catch (InterruptedException e) {
            Thread.currentThread().interrupt();
            throw new RuntimeException("parallel initialization phase interrupted", e);
        }

        Throwable first = failure.get();
        if (first != null) {
            throw new RuntimeException("parallel initialization phase failed", first);
        }
    }

    /** Runs {@code action} over 0..n-1 in about parallelism*4 contiguous chunks. */
    private void forEachIndexParallel(int n, java.util.function.IntConsumer action) {
        if (n == 0) return;
        int chunks = Math.max(1, Math.min(n, parallelism * 4));
        List<int[]> ranges = new ArrayList<>(chunks);
        for (int c = 0; c < chunks; c++) {
            ranges.add(new int[] { (int) ((long) n * c / chunks), (int) ((long) n * (c + 1) / chunks) });
        }
        forEachParallel(ranges, r -> {
            for (int i = r[0]; i < r[1]; i++) action.accept(i);
        });
    }

    /**
     * Adds the indices of the bodies a call can reach. Resolutions are memoized
     * per callee string: the same target is called from many sites, and virtual
     * resolution walks every subclass.
     */
    private static void collectDirectCallees(Instruction inst,
                                             IntArrayList out,
                                             Module module,
                                             DependencyResolver resolver,
                                             Map<String, Integer> index,
                                             Map<String, int[]> directCache,
                                             Map<String, int[]> virtualCache) {
        Opcode op = inst.getOpcode();
        boolean virtual = op == Opcode.VIRTUAL_CALL || op == Opcode.INTERFACE_CALL;
        if (!virtual && op != Opcode.STATIC_CALL && op != Opcode.CALL && op != Opcode.SPECIAL_CALL) return;
        String callee = extractCalleeConstant(inst,
            op == Opcode.STATIC_CALL || op == Opcode.CALL ? 0 : 1);
        if (callee == null) return;
        Map<String, int[]> cache = virtual ? virtualCache : directCache;
        int[] targets = cache.get(callee);
        if (targets == null) {
            targets = virtual
                ? resolveVirtualTargets(callee, module, resolver, index)
                : resolveDirectTarget(callee, module, index);
            cache.putIfAbsent(callee, targets);
        }
        out.addAll(targets);
    }

    private static int[] resolveDirectTarget(String callee, Module module, Map<String, Integer> index) {
        Function f = module.getFunction(callee);
        if (f == null) f = module.getFunction(LlvmRuntime.mangleCallable(callee));
        Integer i = f == null ? null : index.get(f.getName()); // index holds only bodies
        return i == null ? NO_TARGETS : new int[] { i };
    }

    private static int[] resolveVirtualTargets(String callee, Module module,
                                               DependencyResolver resolver,
                                               Map<String, Integer> index) {
        int dotIdx = callee.lastIndexOf('.');
        int parenIdx = callee.indexOf('(');
        if (dotIdx <= 0 || parenIdx <= dotIdx) return NO_TARGETS;
        String owner = callee.substring(0, dotIdx);
        String methodName = callee.substring(dotIdx + 1, parenIdx);
        String descriptor = callee.substring(parenIdx);

        Set<String> candidates = new HashSet<>();
        candidates.add(owner);
        candidates.addAll(resolver.getSubclasses(owner));

        IntArrayList out = new IntArrayList();
        String[] foundOwner = new String[1];
        for (String cls : candidates) {
            foundOwner[0] = null;
            MethodNode mn = resolver.findMethodInHierarchy(cls, methodName, descriptor, foundOwner);
            if (mn == null || mn.isAbstract() || mn.isNative()) continue;
            String decl = foundOwner[0] != null ? foundOwner[0] : cls;
            Integer i = index.get(LlvmRuntime.mangleMethod(decl, methodName, descriptor));
            if (i != null) out.add(i);
        }
        if (out.isEmpty()) return NO_TARGETS;
        out.sortUnique();
        return out.toArray();
    }

    private record ClinitGraph(Map<String, Integer> funcIndex, int[][] adj, List<Function> live) {}

    private record FnGraph(List<Function> nodes, Map<Function, Integer> ids, int roots, int[][] adj) {
        static FnGraph of(List<Function> roots, ClinitGraph deps) {
            List<Function> live = deps.live();
            List<Function> nodes = new ArrayList<>(roots.size());
            Map<Function, Integer> ids = new IdentityHashMap<>(roots.size() * 2);
            IntArrayList gidx = new IntArrayList();
            int[] local = new int[live.size()];
            Arrays.fill(local, -1);
            for (Function f : roots) {
                if (ids.containsKey(f)) continue;
                Integer gi = deps.funcIndex().get(f.getName());
                int id = nodes.size();
                ids.put(f, id);
                nodes.add(f);
                gidx.add(gi == null ? -1 : gi);
                if (gi != null && local[gi] < 0) local[gi] = id;
            }
            int r = nodes.size();
            List<int[]> adj = new ArrayList<>(r);
            for (int i = 0; i < nodes.size(); i++) {
                int gi = gidx.get(i);
                int[] out = gi < 0 || deps.adj()[gi] == null ? new int[0] : deps.adj()[gi];
                int[] e = new int[out.length];
                for (int k = 0; k < out.length; k++) {
                    int w = out[k];
                    int id = local[w];
                    if (id < 0) {
                        id = nodes.size();
                        local[w] = id;
                        Function wf = live.get(w);
                        ids.putIfAbsent(wf, id);
                        nodes.add(wf);
                        gidx.add(w);
                    }
                    e[k] = id;
                }
                adj.add(e);
            }
            return new FnGraph(nodes, ids, r, adj.toArray(new int[0][]));
        }

        int[] sccOf(List<int[]> sccs) {
            int[] sccOf = new int[nodes.size()];
            for (int i = 0; i < sccs.size(); i++) {
                for (int v : sccs.get(i)) sccOf[v] = i;
            }
            return sccOf;
        }
    }

    private static void computeClinitLevelsAndCyclic(
        List<Function> clinitOrder,
        ClinitGraph clinitDeps,
        Map<Function, Integer> outLevels,
        Set<Function> outCyclic) {

        FnGraph g = FnGraph.of(clinitOrder, clinitDeps);
        List<int[]> sccs = GraphUtils.tarjan(g.adj(), g.roots());
        int[] sccOf = g.sccOf(sccs);
        int[] level = new int[sccs.size()];
        for (int i = 0; i < sccs.size(); i++) {
            int lv = 0;
            for (int v : sccs.get(i)) {
                for (int d : g.adj()[v]) {
                    int ds = sccOf[d];
                    if (ds < i && level[ds] + 1 > lv) lv = level[ds] + 1;
                }
            }
            level[i] = lv;
        }

        for (Function c : clinitOrder) {
            outLevels.put(c, level[sccOf[g.ids().get(c)]]);
        }
        for (int[] scc : sccs) {
            if (scc.length > 1) {
                for (int v : scc) outCyclic.add(g.nodes().get(v));
            }
        }
    }

    private static List<Function> tarjanLinearize(List<Function> nodes,
                                                  ClinitGraph deps,
                                                  Map<String, Integer> activationDepth) {
        FnGraph g = FnGraph.of(nodes, deps);
        List<int[]> sccs = GraphUtils.tarjan(g.adj(), g.roots());
        int[] sccOf = g.sccOf(sccs);
        boolean[] visited = new boolean[g.nodes().size()];
        int[] pos = new int[g.nodes().size()];
        List<Function> result = new ArrayList<>(g.nodes().size());
        for (int i = 0; i < sccs.size(); i++) {
            orderScc(g, sccs.get(i), i, sccOf, visited, pos, activationDepth, result);
        }
        return result;
    }

    private static void orderScc(FnGraph g, int[] scc, int id, int[] sccOf,
                                 boolean[] visited, int[] pos,
                                 Map<String, Integer> activationDepth,
                                 List<Function> result) {
        List<Function> nodes = g.nodes();
        if (scc.length == 1) {
            result.add(nodes.get(scc[0]));
            return;
        }
        int entry = scc[0];
        for (int c : scc) {
            if (compareActivation(nodes.get(c), nodes.get(entry), activationDepth) < 0) entry = c;
        }
        int[] stack = new int[scc.length];
        int sp = 0;
        stack[sp++] = entry;
        visited[entry] = true;
        while (sp > 0) {
            int v = stack[sp - 1];
            int[] e = g.adj()[v];
            boolean descended = false;
            while (pos[v] < e.length) {
                int w = e[pos[v]++];
                if (sccOf[w] != id || visited[w]) continue;
                stack[sp++] = w;
                visited[w] = true;
                descended = true;
                break;
            }
            if (descended) continue;
            sp--;
            result.add(nodes.get(v));
        }
        List<Function> rest = new ArrayList<>();
        for (int c : scc) if (!visited[c]) rest.add(nodes.get(c));
        rest.sort(Comparator.comparing(Function::getName));
        result.addAll(rest);
    }

    private static int compareActivation(Function a, Function b,
                                         Map<String, Integer> activationDepth) {
        int da = activationDepth.getOrDefault(a.getName(), Integer.MAX_VALUE);
        int db = activationDepth.getOrDefault(b.getName(), Integer.MAX_VALUE);
        if (da != db) return Integer.compare(da, db);
        return a.getName().compareTo(b.getName());
    }

    /** 0-1 BFS from the roots; entering a <clinit> costs one activation level. */
    private static Map<String, Integer> computeActivationDepth(
        InitGraph g,
        Set<String> clinitNames,
        Collection<String> roots) {
        int n = g.live().size();
        int[] depth = new int[n];
        Arrays.fill(depth, Integer.MAX_VALUE);
        boolean[] isClinit = new boolean[n];
        for (String name : clinitNames) {
            Integer i = g.index().get(name);
            if (i != null) isClinit[i] = true;
        }
        Map<String, Integer> result = new HashMap<>();
        ArrayDeque<Integer> queue = new ArrayDeque<>();
        for (String root : roots) {
            if (root == null) continue;
            result.putIfAbsent(root, 0); // roots count even without a body
            Integer i = g.index().get(root);
            if (i != null && depth[i] != 0) { depth[i] = 0; queue.addLast(i); }
        }

        while (!queue.isEmpty()) {
            int cur = queue.removeFirst();
            int curDepth = depth[cur];
            for (int callee : g.callees()[cur]) {
                int next = curDepth + (isClinit[callee] ? 1 : 0);
                if (depth[callee] <= next) continue;
                depth[callee] = next;
                if (next == curDepth) queue.addFirst(callee);
                else                  queue.addLast(callee);
            }
        }
        for (int i = 0; i < n; i++) {
            if (depth[i] != Integer.MAX_VALUE) result.put(g.live().get(i).getName(), depth[i]);
        }
        return result;
    }

    private static List<String> entryRoots(String entryClass, String entryMethod,
                                           String entryDescriptor) {
        List<String> roots = new ArrayList<>();
        roots.add(LlvmRuntime.mangleMethod(entryClass, entryMethod, entryDescriptor));
        roots.add(LlvmRuntime.mangleMethod("java/lang/String", "<clinit>", "()V"));
        roots.add(LlvmRuntime.mangleMethod("java/lang/System", "<clinit>", "()V"));
        roots.add(LlvmRuntime.mangleMethod("java/jdk/internal/misc/Unsafe", "<clinit>", "()V"));
        roots.add(LlvmRuntime.mangleMethod("java/util/concurrent/ConcurrentHashMap", "<clinit>", "()V"));
        roots.add(LlvmRuntime.mangleMethod("java/util/Properties", "<clinit>", "()V"));
        roots.add(LlvmRuntime.mangleMethod("jdk/internal/util/ArraysSupport", "<clinit>", "()V"));
        return roots;
    }

    private static int countBrokenCycleEdges(List<Function> sorted, ClinitGraph deps) {
        int[] position = new int[deps.live().size()];
        Arrays.fill(position, -1);
        int[] idxs = new int[sorted.size()];
        for (int i = 0; i < sorted.size(); i++) {
            Integer idx = deps.funcIndex().get(sorted.get(i).getName());
            idxs[i] = idx == null ? -1 : idx;
            if (idx != null && position[idx] < 0) position[idx] = i;
        }
        int broken = 0;
        for (int i = 0; i < sorted.size(); i++) {
            int idx = idxs[i];
            if (idx < 0 || position[idx] != i || deps.adj()[idx] == null) continue;
            for (int dep : deps.adj()[idx]) {
                if (position[dep] > i) broken++;
            }
        }
        return broken;
    }

    /** Points-to sets are ordered by site number, so the numbers may not depend on the scheduling of the analysis. */
    private static void numberAllocationSites(Module module) {
        for (Function f : module.getFunctions()) {
            if (f.getEntryBlock() == null) continue;
            int index = 0;
            for (BasicBlock block : f.getBlocks()) {
                for (Instruction inst : block.getInstructions()) {
                    if (LlvmUtil.isPointsToAllocation(inst)) AllocationSite.fromInstruction(inst, f.getName(), index);
                    index++;
                }
            }
        }
    }

    private static void deferFailureSuppliers(Module module) {
        Set<String> guards = new HashSet<>();
        for (String name : List.of(
                "java/util/Objects.requireNonNull(Ljava/lang/Object;Ljava/util/function/Supplier;)Ljava/lang/Object;",
                "org/springframework/util/Assert.notNull(Ljava/lang/Object;Ljava/util/function/Supplier;)V")) {
            String symbol = LlvmRuntime.mangleCallable(name);
            Function target = module.getFunction(symbol);
            if (target == null || target.getEntryBlock() == null || target.getParameters().size() != 2
                    || module.getFunction("__jnative_" + symbol) != null) continue;
            BasicBlock entry = target.getEntryBlock();
            if (!(entry.getTerminator() instanceof CondBranchTerminator branch)
                    || !(branch.getCondition() instanceof Temporary condition)) continue;
            Instruction cmp = condition.getDefiningInstruction();
            if (cmp == null || (cmp.getOpcode() != Opcode.EQ && cmp.getOpcode() != Opcode.NE)
                    || cmp.getOperands().size() != 2 || cmp.getOperands().getFirst() != target.getParameters().getFirst()
                    || !(cmp.getOperands().get(1) instanceof Constant nil) || nil.getValue() != null
                    || entry.getInstructions().stream().anyMatch(i -> i != cmp && i.getOpcode() != Opcode.NOP)) continue;
            BasicBlock success = cmp.getOpcode() == Opcode.NE ? branch.getTrueTarget() : branch.getFalseTarget();
            if (success.getTerminator() instanceof ReturnTerminator ret
                    && (ret.getValue() == null || ret.getValue() == target.getParameters().getFirst())
                    && success.getInstructions().stream().allMatch(i -> i.getOpcode() == Opcode.NOP)) guards.add(name);
        }
        if (guards.isEmpty()) return;
        int suppliers = 0;
        for (Function f : module.getFunctions()) {
            int deferred = 0;
            if (f.getTryCatchRanges() != null && !f.getTryCatchRanges().isEmpty()) continue;
            for (int b = 0; b < f.getBlocks().size(); b++) {
                BasicBlock block = f.getBlocks().get(b);
                List<Instruction> body = block.getInstructions();
                for (int i = 1; i < body.size(); i++) {
                    Instruction call = body.get(i);
                    if (call.getOpcode() != Opcode.STATIC_CALL || call.getOperands().size() != 3
                            || !guards.contains(extractCalleeConstant(call, 0))) continue;
                    int at = i - 1;
                    if (at > 0 && body.get(at).getOpcode() == Opcode.STATIC_CALL
                            && Objects.toString(extractCalleeConstant(body.get(at), 0), "")
                                .startsWith(LazyClinitInstrumenter.WRAPPER_NAME_PREFIX)) at--;
                    Instruction lambda = body.get(at);
                    if (!LlvmUtil.isLambdaCreation(lambda) || lambda.getResult() == null
                            || lambda.getResult() != call.getOperands().get(2) || block.getTerminator() == null
                            || !block.getExceptionalSuccessors().isEmpty() || !onlySupplierUse(f, call, lambda.getResult())) continue;
                    Value checked = call.getOperands().get(1);
                    if (checked == lambda.getResult()) continue;
                    BasicBlock failure = new BasicBlock("supplier_null_" + deferred);
                    BasicBlock join = new BasicBlock("supplier_join_" + deferred++);
                    suppliers++;
                    failure.setFunction(f);
                    join.setFunction(f);
                    f.getBlocks().add(b + 1, failure);
                    f.getBlocks().add(b + 2, join);
                    // Transfer outgoing edges without changing successor phi operand order.
                    var end = block.getTerminator();
                    Map<BasicBlock, Integer> positions = new IdentityHashMap<>();
                    for (BasicBlock succ : end.getTargets()) positions.put(succ, succ.getPredecessors().indexOf(block));
                    block.setTerminator(null);
                    join.setTerminator(end);
                    positions.forEach((succ, index) -> {
                        succ.getPredecessors().remove(join);
                        succ.getPredecessors().add(index, join);
                    });
                    Instruction test = new Instruction(Opcode.EQ);
                    test.addOperand(checked).addOperand(new Constant(Type.NULL, null));
                    test.setResult(new Temporary(Type.BOOLEAN));
                    test.getResult().setDefiningInstruction(test);
                    Instruction phi = new Instruction(Opcode.PHI);
                    phi.setResult(new Temporary(lambda.getResult().getType()));
                    phi.getResult().setDefiningInstruction(phi);
                    phi.addOperand(new Constant(Type.NULL, null)).addOperand(lambda.getResult());
                    call.getOperands().set(2, phi.getResult());
                    join.addInstruction(phi);
                    for (int k = at + 1; k < body.size(); k++) join.addInstruction(body.get(k));
                    body.subList(at, body.size()).clear();
                    block.addInstruction(test);
                    block.setTerminator(new CondBranchTerminator(test.getResult(), failure, join));
                    failure.addInstruction(lambda);
                    failure.setTerminator(new BranchTerminator(join));
                    break;
                }
            }
        }
        System.out.println("Deferred " + suppliers + " single-use suppliers to null branches");
    }

    private static boolean onlySupplierUse(Function f, Instruction call, Value value) {
        for (BasicBlock b : f.getBlocks()) {
            for (Instruction i : b.getInstructions()) {
                if (i != call && i.getOperands().contains(value)) return false;
            }
            var end = b.getTerminator();
            if (end instanceof ReturnTerminator r && r.getValue() == value
                    || end instanceof ThrowTerminator t && t.getException() == value
                    || end instanceof CondBranchTerminator c && c.getCondition() == value) return false;
        }
        return true;
    }

    // All incoming values must be non-null allocations of the same concrete class.
    private static String allocationReceiver(Value value) {
        if (!(value instanceof Temporary t) || t.getDefiningInstruction() == null) return null;
        if (t.getDefiningInstruction().getResult() != value) return null;
        if (t.getDefiningInstruction().getOpcode() == Opcode.NEW)
            return extractCalleeConstant(t.getDefiningInstruction(), 0);
        Set<Value> seen = Collections.newSetFromMap(new IdentityHashMap<>());
        Deque<Value> pending = new ArrayDeque<>();
        pending.push(value);
        String owner = null;
        while (!pending.isEmpty()) {
            Value current = pending.pop();
            if (!seen.add(current)) continue;
            if (!(current instanceof Temporary tmp)) return null;
            Instruction def = tmp.getDefiningInstruction();
            if (def == null || def.getResult() != current) return null;
            switch (def.getOpcode()) {
                case NEW -> {
                    String cls = extractCalleeConstant(def, 0);
                    if (cls == null || (owner != null && !owner.equals(cls))) return null;
                    owner = cls;
                }
                case STORE, CAST, CHECKCAST, PHI -> {
                    if (def.getOperands().isEmpty()) return null;
                    for (Value input : def.getOperands()) {
                        if (!(input instanceof Temporary)) return null;
                        pending.push(input);
                        if (def.getOpcode() != Opcode.PHI) break;
                    }
                }
                default -> { return null; }
            }
        }
        return owner;
    }

    private static void resolveAllocationCalls(Module module, DependencyResolver resolver) {
        int resolved = 0;
        for (Function f : module.getFunctions()) {
            for (BasicBlock block : f.getBlocks()) {
                for (Instruction call : block.getInstructions()) {
                    if ((call.getOpcode() != Opcode.VIRTUAL_CALL && call.getOpcode() != Opcode.INTERFACE_CALL)
                            || call.isPolymorphicSignature() || call.getOperands().size() < 2) continue;
                    String raw = extractCalleeConstant(call, 1);
                    if (raw == null) continue;
                    int dot = raw.lastIndexOf('.'), paren = raw.indexOf('(');
                    if (dot < 1 || paren <= dot) continue;
                    String cls = allocationReceiver(call.getOperands().getFirst());
                    if (cls == null) continue;
                    String name = raw.substring(dot + 1, paren), desc = raw.substring(paren);
                    MethodNode declared = resolver.getMethodNode(raw.substring(0, dot), name, desc);
                    if (declared == null || declared.isStatic() || (declared.getAccess() & Opcodes.ACC_PUBLIC) == 0) continue;
                    MethodNode method = resolver.getMethodNode(cls, name, desc);
                    if (method == null || method.isAbstract() || method.isStatic()
                            || (method.getAccess() & (Opcodes.ACC_PUBLIC | Opcodes.ACC_NATIVE)) != Opcodes.ACC_PUBLIC) continue;
                    String target = cls + raw.substring(dot);
                    String key = LlvmUtil.canonicalCalleeKey(target);
                    Function body = module.getFunction(key);
                    if (body == null || !key.equals(body.getName()) || body.getEntryBlock() == null || body.isJniNative()
                            || !cls.equals(body.getOwnerClass()) || module.getFunction("__jnative_" + key) != null
                            || !resolver.dispatchTargets(raw).contains(target)) continue;
                    call.setExactCallee(target);
                    resolved++;
                }
            }
        }
        System.out.println("Resolved " + resolved + " virtual calls from allocation origins");
    }

    // Restrict cloning to operations with no local state or hidden call metadata.
    static boolean inlineableLeaf(Function f) {
        BasicBlock block = f.getEntryBlock();
        if (block == null || f.getBlocks().size() != 1 || block.getInstructions().size() > 8
                || !(block.getTerminator() instanceof ReturnTerminator ret) || ret.getValue() == null
                || !ret.getValue().getType().equals(f.getReturnType())) return false;
        for (Instruction i : block.getInstructions()) {
            if (i.isPolymorphicSignature() || i.isRcWeak() || i.isRcStore()) return false;
            switch (i.getOpcode()) {
                case NOP, ADD, SUB, MUL, AND, OR, XOR, SHL, SHR, USHR, EQ, NE, LT, LE, GT, GE, CAST -> {}
                case GET_FIELD -> {
                    if (i.getOperands().size() != 2 || !(i.getOperands().get(1) instanceof Constant field)
                            || !(field.getValue() instanceof String)) return false;
                }
                case LOAD -> {
                    if (i.getResult() == null || !i.getOperands().isEmpty()
                            || f.getParameters().stream().noneMatch(p -> p.getIndex() == i.getLocalIndex()
                                && p.getType().equals(i.getResult().getType()))) return false;
                }
                default -> { return false; }
            }
        }
        return ret.getValue() instanceof Parameter || ret.getValue() instanceof Temporary;
    }

    // Give each caller its own allocation and field sites before points-to and escape analysis.
    private void inlineAllocationFactories(Module module, DependencyResolver resolver) {
        Map<String, Function> factories = new HashMap<>();
        Set<String> signatures = new HashSet<>();
        for (Function f : module.getFunctions()) {
            if (f.getEntryBlock() == null || f.getBlocks().size() != 1 || f.isJniNative()
                    || f.getOwnerClass() == null || reloadableClasses.contains(f.getOwnerClass())
                    || (f.getTryCatchRanges() != null && !f.getTryCatchRanges().isEmpty())
                    || !(f.getEntryBlock().getTerminator() instanceof ReturnTerminator ret)) continue;
            List<Instruction> body = f.getEntryBlock().getInstructions();
            if (body.size() > 12 || module.getFunction("__jnative_" + f.getName()) != null) continue;
            boolean leaf = inlineableLeaf(f);
            Temporary t = ret.getValue() instanceof Temporary tmp ? tmp : null;
            if (!leaf && (t == null || t.getDefiningInstruction() == null
                    || (t.getDefiningInstruction().getOpcode() != Opcode.NEW
                        && t.getDefiningInstruction().getOpcode() != Opcode.NEW_ARRAY))) continue;
            int constructors = 0;
            boolean valid = true;
            if (!leaf) for (Instruction i : body) {
                if (i.getOpcode() == Opcode.NOP || i == t.getDefiningInstruction()) continue;
                if (i.getOpcode() == Opcode.SPECIAL_CALL && i.getOperands().size() >= 2
                        && i.getOperands().getFirst() == t && i.getResult() == null
                        && Objects.toString(extractCalleeConstant(i, 1), "").contains(".<init>(")) {
                    constructors++;
                } else if (i.getOpcode() != Opcode.STATIC_CALL || i.getResult() != null
                        || !Objects.toString(extractCalleeConstant(i, 0), "").startsWith(LazyClinitInstrumenter.WRAPPER_NAME_PREFIX)) {
                    valid = false;
                    break;
                }
            }
            if (!leaf && (!valid || constructors != (t.getDefiningInstruction().getOpcode() == Opcode.NEW ? 1 : 0))) continue;
            ClassNode cls = resolver.getClassNode(f.getOwnerClass());
            if (cls == null || cls.isExternal() || cls.getMethods() == null) continue;
            for (MethodNode m : cls.getMethods()) {
                if (!LlvmRuntime.mangleMethod(f.getOwnerClass(), m.getName(), m.getDescriptor()).equals(f.getName())) continue;
                if (m.isCallerSensitive() || (m.getAccess() & (Opcodes.ACC_SYNCHRONIZED | Opcodes.ACC_NATIVE)) != 0) continue;
                signatures.add(m.getName() + m.getDescriptor());
                factories.put(f.getName(), f);
            }
        }
        if (factories.isEmpty()) return;
        int inlined = 0;
        for (Function caller : module.getFunctions()) {
            for (BasicBlock block : caller.getBlocks()) {
                ListIterator<Instruction> it = block.getInstructions().listIterator();
                while (it.hasNext()) {
                    Instruction call = it.next();
                    if (call.getResult() == null || call.isPolymorphicSignature()) continue;
                    boolean stat = call.getOpcode() == Opcode.STATIC_CALL;
                    if (!stat && call.getOpcode() != Opcode.VIRTUAL_CALL && call.getOpcode() != Opcode.INTERFACE_CALL) continue;
                    String raw = extractCalleeConstant(call, stat ? 0 : 1);
                    if (raw == null) continue;
                    int dot = raw.lastIndexOf('.'), paren = raw.indexOf('(');
                    if (dot < 1 || paren <= dot) continue;
                    if (!signatures.contains(raw.substring(dot + 1))) continue;
                    String owner = raw.substring(0, dot);
                    if (!stat) {
                        MethodNode declared = resolver.getMethodNode(owner, raw.substring(dot + 1, paren), raw.substring(paren));
                        if (declared == null || (declared.getAccess() & Opcodes.ACC_PUBLIC) == 0) continue;
                        owner = allocationReceiver(call.getOperands().getFirst());
                        if (owner == null) continue;
                        if (!resolver.dispatchTargets(raw).contains(owner + raw.substring(dot))) continue;
                    }
                    String name = raw.substring(dot + 1, paren), desc = raw.substring(paren);
                    Function f = factories.get(LlvmRuntime.mangleMethod(owner, name, desc));
                    if (f == null || f == caller || !owner.equals(f.getOwnerClass())
                            || f.getParameters().size() + 1 != call.getOperands().size()) continue;
                    if (!f.getReturnType().equals(call.getResult().getType())) continue;
                    MethodNode method = resolver.getMethodNode(owner, name, desc);
                    if (method == null || method.isStatic() != stat || method.isCallerSensitive()
                            || (method.getAccess() & (Opcodes.ACC_SYNCHRONIZED | Opcodes.ACC_NATIVE)) != 0) continue;
                    Map<Value, Value> args = new IdentityHashMap<>();
                    for (Parameter param : f.getParameters()) {
                        int k = param.getOrdinal();
                        if (k < 0 || k >= f.getParameters().size()) break;
                        Value actual = call.getOperands().get(!stat && k == 0 ? 0 : k + 1);
                        // Cloning bypasses the ABI's argument narrowing conversions.
                        if (actual == null || actual.getType() == null
                                || ((param.getType().isPrimitive() || actual.getType().isPrimitive())
                                && !param.getType().equals(actual.getType()))) break;
                        args.put(param, actual);
                    }
                    if (args.size() != f.getParameters().size()) continue;
                    List<Instruction> copies = new ArrayList<>();
                    for (Instruction src : f.getEntryBlock().getInstructions()) {
                        if (src.getOpcode() == Opcode.NOP) continue;
                        if (src.getOpcode() == Opcode.LOAD) {
                            for (Parameter param : f.getParameters()) {
                                if (param.getIndex() == src.getLocalIndex()) args.put(src.getResult(), args.get(param));
                            }
                            continue;
                        }
                        Instruction copy = new Instruction(src.getOpcode());
                        copy.setParent(block);
                        for (Value v : src.getOperands()) copy.addOperand(v instanceof Constant ? v : args.get(v));
                        if (src.getResult() != null) {
                            Temporary result = new Temporary(src.getResult().getType());
                            result.setDefiningInstruction(copy);
                            copy.setResult(result);
                            args.put(src.getResult(), result);
                        }
                        copies.add(copy);
                    }
                    Value result = args.get(((ReturnTerminator) f.getEntryBlock().getTerminator()).getValue());
                    if (result == null || copies.stream().anyMatch(i -> i.getOperands().contains(null))) continue;
                    it.remove();
                    for (Instruction copy : copies) it.add(copy);
                    call.setOpcode(Opcode.CAST);
                    call.setExactCallee(null);
                    call.setReceiverHint(null);
                    call.getOperands().clear();
                    call.addOperand(result);
                    it.add(call);
                    inlined++;
                }
            }
        }
        System.out.println("Inlined " + inlined + " factories and leaf calls before alias analysis");
    }

    private static String extractCalleeConstant(Instruction inst, int operandIdx) {
        if (inst.getOperands().size() <= operandIdx) return null;
        Value v = inst.getOperands().get(operandIdx);
        if (v instanceof Constant c && c.getType().isReference()) {
            return Objects.toString(c.getValue(), null);
        }
        return null;
    }

    private static String extractTriggerOwner(Instruction inst) {
        Opcode op = inst.getOpcode();
        if (op == Opcode.NEW) {
            if (!inst.getOperands().isEmpty()) {
                Value v = inst.getOperands().getFirst();
                if (v instanceof Constant c && c.getType().isReference()) {
                    return c.getValue().toString();
                }
            }
            return null;
        }
        if (op == Opcode.GET_STATIC || op == Opcode.PUT_STATIC || op == Opcode.STATIC_CALL) {
            if (!inst.getOperands().isEmpty()) {
                Value v = inst.getOperands().getFirst();
                if (v instanceof Constant c && c.getType().isReference()) {
                    return extractOwnerClassName(c.getValue().toString());
                }
            }
            return null;
        }
        return null;
    }

    private static String extractOwnerClassName(String ref) {
        int dot = ref.lastIndexOf('.');
        return dot <= 0 ? ref : ref.substring(0, dot);
    }

    private static String extractStaticFieldKey(Instruction inst) {
        Opcode op = inst.getOpcode();
        if (op != Opcode.PUT_STATIC && op != Opcode.GET_STATIC) return null;
        if (inst.getOperands().isEmpty()) return null;
        Value v = inst.getOperands().getFirst();
        if (!(v instanceof Constant c)) return null;
        if (!c.getType().isReference()) return null;
        Object raw = c.getValue();
        if (raw == null) return null;
        String name = raw.toString();
        if (name.isEmpty() || "unknown".equals(name)) return null;
        return name;
    }

    private static boolean matchesDebug(String debugName, Function func) {
        if (debugName == null) return true;
        return func != null && func.getName() != null && func.getName().contains(debugName);
    }

    private static boolean matchesDebug(String debugName, AllocationSite site) {
        if (debugName == null) return true;
        return site != null && site.getMethodName() != null
            && site.getMethodName().contains(debugName);
    }

    private static boolean isUserFunction(Function func) {
        String name = func.getName();
        if (name.startsWith("__destruct_")) {
            String className = name.substring("__destruct_".length()).replace('_', '/');
            return !LlvmUtil.isSystemClassName(className);
        }
        int dotIdx = name.indexOf('.');
        String className = dotIdx > 0 ? name.substring(0, dotIdx) : name;
        return !LlvmUtil.isSystemClassName(className);
    }

    private static boolean isUserAllocationSite(AllocationSite site) {
        Type type = site.getType();
        if (type == null || type.isUnknown()) return false;
        if (type.isArray()) {
            Type elem = type.getElementType();
            if (elem.isPrimitive()) return false;
            if (elem.isReference()) return !LlvmUtil.isSystemClassName(elem.getClassName());
            return false;
        }
        if (type.isReference()) return !LlvmUtil.isSystemClassName(type.getClassName());
        return false;
    }
}
