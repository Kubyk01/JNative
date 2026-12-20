package io.github.kubyk01.application.service.analyzer.aliasanalysis;

import io.github.kubyk01.application.service.analyzer.dependencyresolver.DependencyResolver;
import io.github.kubyk01.application.service.codegen.llvm.nativepolymorphicfunctionresolver.VarHandleTargetResolver;
import io.github.kubyk01.domain.analyzer.aliasanalysis.AllocationSite;
import io.github.kubyk01.domain.analyzer.dependencyresolver.ClassNode;
import io.github.kubyk01.domain.analyzer.dependencyresolver.MethodNode;
import io.github.kubyk01.domain.ir.Constant;
import io.github.kubyk01.domain.analyzer.aliasanalysis.FieldCell;
import io.github.kubyk01.domain.analyzer.aliasanalysis.FunctionSummary;
import io.github.kubyk01.domain.analyzer.aliasanalysis.PointsToGraph;
import io.github.kubyk01.domain.analyzer.aliasanalysis.PointsToSet;
import io.github.kubyk01.domain.analyzer.aliasanalysis.SiteSetBuilder;
import io.github.kubyk01.domain.ir.BasicBlock;
import io.github.kubyk01.domain.ir.Function;
import io.github.kubyk01.domain.ir.Instruction;
import io.github.kubyk01.domain.ir.Module;
import io.github.kubyk01.domain.ir.Opcode;
import io.github.kubyk01.domain.ir.Parameter;
import io.github.kubyk01.domain.ir.Temporary;
import io.github.kubyk01.domain.ir.Type;
import io.github.kubyk01.domain.ir.Value;
import io.github.kubyk01.util.LlvmUtil;
import lombok.extern.slf4j.Slf4j;
import reactor.core.publisher.Flux;
import reactor.core.scheduler.Scheduler;
import reactor.core.scheduler.Schedulers;

import java.util.BitSet;
import java.util.concurrent.atomic.AtomicLongArray;
import java.util.ArrayList;
import java.util.ArrayDeque;
import java.util.Arrays;
import java.util.HashSet;
import java.util.Set;
import java.util.concurrent.atomic.AtomicReferenceArray;
import java.util.IdentityHashMap;
import java.util.List;
import java.util.Map;
import java.util.concurrent.ConcurrentHashMap;
import java.util.concurrent.ConcurrentLinkedQueue;
import java.util.concurrent.atomic.AtomicInteger;
import java.util.concurrent.atomic.AtomicLong;
import java.util.concurrent.atomic.AtomicReference;
import java.util.concurrent.locks.LockSupport;
import java.util.function.IntConsumer;

import static io.github.kubyk01.util.LlvmUtil.canonicalCalleeKey;
import static io.github.kubyk01.util.LlvmUtil.extractCalleeName;
import static io.github.kubyk01.util.LlvmUtil.extractFieldName;
import static io.github.kubyk01.util.LlvmUtil.isPointsToAllocation;
import static io.github.kubyk01.util.LlvmUtil.isLazyClinitWrapper;

@Slf4j
public class InterproceduralPointsTo {

    private static final long MAX_EVALUATIONS = 50_000_000L;
    private static final long PROGRESS_LOG_INTERVAL = 65_536L;

    private static final byte K_LOAD = 1;
    private static final byte K_STORE = 2;
    private static final byte K_PHI = 3;
    private static final byte K_GET_FIELD = 4;
    private static final byte K_PUT_FIELD = 5;
    private static final byte K_GET_STATIC = 6;
    private static final byte K_PUT_STATIC = 7;
    private static final byte K_CALL = 8;
    private static final byte K_COPY = 9;
    private static final byte K_XGET = 10;
    private static final byte K_XPUT = 11;

    private static final int READ = 1;
    private static final int WRITE = 2;
    private static final String UNSAFE = "jdk/internal/misc/Unsafe";
    private static final String SUN_UNSAFE = "sun/misc/Unsafe";
    private static final String UPDATER = "java/util/concurrent/atomic/AtomicReferenceFieldUpdater";
    private static final String UPDATER_IMPL = UPDATER + "$AtomicReferenceFieldUpdaterImpl";
    private static final String VAR_HANDLE = "java/lang/invoke/VarHandle";
    private static final String ARRAYCOPY = "java/lang/System.arraycopy(Ljava/lang/Object;ILjava/lang/Object;II)V";

    private record Access(String field, Value base, Value value, Value result) {}

    private static final byte F_NULL_SUMMARY_DONE = 1;
    private static final byte F_RETURNED_DONE = 2;
    private static final byte F_STATIC_WRITES_DONE = 4;
    private static final byte F_UNKNOWN_FALLBACK = 8;

    private static final int IDLE = 0;
    private static final int QUEUED = 1;
    private static final int RUNNING = 2;
    private static final int DIRTY = 3;

    private static final Parameter[] NO_PARAMS = new Parameter[0];
    private static final FieldCell[] NO_CELLS = new FieldCell[0];
    private static final int[] NO_INTS = new int[0];

    private final Module module;
    private final Map<String, FunctionSummary> summaries;
    private final Scheduler scheduler;
    private final int parallelism;
    private final PointsToGraph graph = new PointsToGraph();
    private final PointsToSet unknownSet = AllocationSite.UNKNOWN.singleton();
    private final int unknownId = AllocationSite.UNKNOWN.getId();

    private final ConcurrentHashMap<String, CallInfo> callInfos = new ConcurrentHashMap<>();
    private final ConcurrentHashMap<String, CallInfo> dispatchInfos = new ConcurrentHashMap<>();
    private final DependencyResolver resolver;
    private static final Set<String> ANY_TYPE = Set.of("<any>");
    private static final Set<String> ARRAY_TYPE = Set.of("<array>");
    private final ConcurrentHashMap<String, Set<String>> classAncestors = new ConcurrentHashMap<>();
    private AtomicReferenceArray<Set<String>> siteAncestors = new AtomicReferenceArray<>(0);
    private final ConcurrentLinkedQueue<FnState> queue = new ConcurrentLinkedQueue<>();
    private final AtomicLong pending = new AtomicLong();
    private final AtomicLong evaluations = new AtomicLong();
    private final AtomicLong enqueues = new AtomicLong();
    private AtomicLongArray fieldEpochs;
    private static final ThreadLocal<BitSet> READERS = ThreadLocal.withInitial(BitSet::new);
    private final AtomicLong nextProgress = new AtomicLong(PROGRESS_LOG_INTERVAL);
    private final AtomicLong lastReport = new AtomicLong();
    private final AtomicReference<Throwable> failure = new AtomicReference<>();
    private volatile boolean aborted;
    private final IntConsumer enqueuer = this::enqueueById;

    private Map<Function, FnState> stateOf;
    private FnState[] states;
    private final VarHandleTargetResolver handles;
    private final ConcurrentHashMap<String, AtomicInteger> modeled = new ConcurrentHashMap<>();

    public InterproceduralPointsTo(Module module,
                                   Map<String, FunctionSummary> summaries,
                                   DependencyResolver resolver,
                                   Scheduler scheduler,
                                   int parallelism) {
        this.module = module;
        this.resolver = resolver;
        this.summaries = summaries;
        this.scheduler = (scheduler != null) ? scheduler : Schedulers.single();
        this.parallelism = (scheduler != null) ? Math.max(1, parallelism) : 1;
        this.handles = resolver == null ? null : new VarHandleTargetResolver(resolver);
    }

    private static final class CallInfo {
        final FunctionSummary summary;
        final Parameter[] params;
        final FnState callee;
        final int[] paramsReturned;
        final PointsToSet returned;
        final FieldCell[] staticWrites;
        final boolean returnsObject;
        Dispatch dispatch;

        CallInfo(FunctionSummary summary, Parameter[] params, FnState callee, int[] paramsReturned,
                 PointsToSet returned, FieldCell[] staticWrites, boolean returnsObject) {
            this.summary = summary;
            this.params = params;
            this.callee = callee;
            this.paramsReturned = paramsReturned;
            this.returned = returned;
            this.staticWrites = staticWrites;
            this.returnsObject = returnsObject;
        }

        boolean returnsParam(int index) {
            return Arrays.binarySearch(paramsReturned, index) >= 0;
        }
    }

    private static final class FnState {
        final Function fn;
        final int id;
        final AtomicInteger state = new AtomicInteger(IDLE);
        Parameter[] params;
        int[] paramSlots;
        PointsToSet[] slots;
        Instruction[] ins;
        byte[] kind;
        int[] aux;
        int[] loadOrdinal;
        Object[] info;
        int[] inOff;
        byte[] flags;
        PointsToSet[] last;
        long[] loadEpoch;
        boolean iterate;

        FnState(Function fn, int id) {
            this.fn = fn;
            this.id = id;
        }
    }

    private static final class IntSeq {
        int[] a = new int[16];
        int n;

        void add(int v) {
            if (n == a.length) a = Arrays.copyOf(a, n << 1);
            a[n++] = v;
        }

        int[] toArray() {
            return Arrays.copyOf(a, n);
        }
    }

    public PointsToGraph analyze() {
        collectAllocationSites();
        siteAncestors = new AtomicReferenceArray<>(AllocationSite.count());

        List<Function> live = new ArrayList<>();
        List<? extends Function> jnLoop1 = module.getFunctions();
        for (Function func : jnLoop1) {
            if (func.getEntryBlock() != null) live.add(func);
        }
        states = new FnState[live.size()];
        stateOf = new IdentityHashMap<>(live.size() * 2);
        for (int i = 0; i < states.length; i++) {
            states[i] = new FnState(live.get(i), i);
            stateOf.put(live.get(i), states[i]);
        }

        LlvmUtil.awaitMono(Flux.fromArray(states)
            .parallel(parallelism)
            .runOn(scheduler)
            .doOnNext(this::compile)
            .sequential()
            .then());

        fieldEpochs = new AtomicLongArray(graph.fieldCount());
        lastReport.set(System.nanoTime());
        for (FnState f : states) enqueue(f);

        int rounds = 0;
        while (true) {
            runWorkers();
            Throwable t = failure.get();
            if (t != null) throw new RuntimeException("points-to analysis failed", t);
            if (aborted) break;
            long fired = fireDeferredRules();
            rounds++;
            if (fired == 0) break;
        }

        if (aborted) {
            System.err.println("PointsTo: WARNING: exceeded " + MAX_EVALUATIONS
                + " evaluations; " + pending.get() + " functions still pending. "
                + "Stopping (results may be imprecise).");
        }
        System.out.println("PointsTo: heap access calls " + new java.util.TreeMap<>(modeled));
        System.out.println("PointsTo: converged after " + evaluations.get()
            + " function evaluations, " + enqueues.get() + " enqueues, "
            + rounds + " round(s), " + AllocationSite.count() + " allocation sites");

        graph.releaseSolverState();
        states = null;
        stateOf = null;
        callInfos.clear();
        dispatchInfos.clear();
        queue.clear();
        return graph;
    }

    private void collectAllocationSites() {
        List<? extends Function> jnLoop2 = module.getFunctions();
        for (Function func : jnLoop2) {
            if (func.getEntryBlock() == null) continue;
            int idx = 0;
            for (BasicBlock block : func.getBlocks()) {
                for (Instruction inst : block.getInstructions()) {
                    if (isPointsToAllocation(inst)) {
                        AllocationSite site = AllocationSite.fromInstruction(
                            inst, func.getName(), idx);
                        graph.putAllocationSite(site, inst.getResult());
                        if (inst.getResult() != null) graph.add(inst.getResult(), site);
                    }
                    idx++;
                }
            }
        }
    }

    private CallInfo callInfo(String calleeKey) {
        CallInfo ci = callInfos.get(calleeKey);
        if (ci != null) return ci;
        return callInfos.computeIfAbsent(calleeKey, this::createCallInfo);
    }

    private CallInfo createCallInfo(String calleeKey) {
        FunctionSummary summary = summaries.get(calleeKey);
        if (summary == null) {
            return new CallInfo(null, NO_PARAMS, null, NO_INTS, PointsToSet.EMPTY, NO_CELLS, false);
        }
        Function calleeFunc = module.getFunction(calleeKey);
        Parameter[] params = NO_PARAMS;
        FnState callee = null;
        if (calleeFunc != null && calleeFunc.getName().equals(calleeKey)) {
            params = calleeFunc.getParameters().toArray(NO_PARAMS);
            callee = stateOf.get(calleeFunc);
        }
        int[] returnedParams = summary.getParamsReturned().stream()
            .mapToInt(Integer::intValue).filter(i -> i >= 0).sorted().distinct().toArray();
        PointsToSet returned = PointsToSet.copyOf(summary.getReturnedAllocations());
        FieldCell[] staticWrites = summary.getStaticFieldWrites().isEmpty()
            ? NO_CELLS
            : summary.getStaticFieldWrites().stream().sorted().map(graph::staticCell).toArray(FieldCell[]::new);
        return new CallInfo(summary, params, callee, returnedParams, returned, staticWrites, summary.isReturnsObject());
    }

    private CallInfo dispatchInfo(String calleeName, String calleeKey) {
        CallInfo ci = dispatchInfos.get(calleeName);
        if (ci != null) return ci;
        return dispatchInfos.computeIfAbsent(calleeName, n -> {
            CallInfo base = callInfo(calleeKey);
            CallInfo d = new CallInfo(base.summary, base.params, base.callee, base.paramsReturned,
                base.returned, base.staticWrites, base.summary == null || base.returnsObject);
            d.dispatch = new Dispatch(n, base);
            return d;
        });
    }

    private final class Dispatch {
        final String name;
        final String descriptor;
        final CallInfo fallback;
        final ConcurrentHashMap<Integer, CallInfo> bySite = new ConcurrentHashMap<>();

        Dispatch(String calleeName, CallInfo fallback) {
            int paren = calleeName.indexOf('(');
            int dot = paren < 0 ? -1 : calleeName.lastIndexOf('.', paren);
            this.name = dot < 0 ? null : calleeName.substring(dot + 1, paren);
            this.descriptor = dot < 0 ? null : calleeName.substring(paren);
            this.fallback = fallback;
        }

        CallInfo target(int siteId) {
            CallInfo t = bySite.get(siteId);
            if (t != null) return t;
            t = resolve(AllocationSite.byId(siteId));
            CallInfo prev = bySite.putIfAbsent(siteId, t);
            return prev != null ? prev : t;
        }

        private CallInfo resolve(AllocationSite site) {
            if (name == null || site.getId() == unknownId || site.getType().isUnknown()) return fallback;
            String cls = site.getType().isArray() ? "java/lang/Object" : site.getTypeName();
            if (resolver.getClassNode(cls) == null) return fallback;
            String[] holder = new String[1];
            MethodNode impl = resolver.findMethodInHierarchy(cls, name, descriptor, holder);
            if (impl == null || holder[0] == null || impl.isAbstract()) return fallback;
            String key = canonicalCalleeKey(holder[0] + "." + name + descriptor);
            CallInfo t = callInfo(key);
            if (t.summary == null && module.getFunction(key) == null) return fallback;
            return t;
        }
    }

    private boolean evalDispatch(Instruction inst, PointsToSet[] last, int o, Dispatch d) {
        Value res = inst.getResult();
        int argc = argCount(inst, true);
        boolean changed = false;
        for (int j = 0; j < argc; j++) {
            Value a = arg(inst, j, true);
            PointsToSet s = a == null ? PointsToSet.EMPTY : graph.get(a);
            if (s != last[o + j]) {
                last[o + j] = s;
                changed = true;
            }
        }
        PointsToSet recv = argc == 0 ? null : last[o];
        if (!changed || recv == null || recv.isEmpty()) return false;
        IdentityHashMap<CallInfo, SiteSetBuilder> groups = new IdentityHashMap<>();
        for (long c = recv.cursor(); recv.has(c); c = recv.next(c)) {
            int id = recv.id(c);
            groups.computeIfAbsent(d.target(id), k -> SiteSetBuilder.acquire()).add(id);
        }
        boolean local = false;
        for (Map.Entry<CallInfo, SiteSetBuilder> e : groups.entrySet()) {
            CallInfo t = e.getKey();
            PointsToSet receivers = e.getValue().build();
            e.getValue().release();
            if (t.summary == null) {
                if (res != null && graph.merge(res, unknownSet)) local = true;
                continue;
            }
            for (FieldCell cell : t.staticWrites) {
                if (!cell.get().containsUnknown() && cell.merge(unknownSet)) cell.forEachReader(enqueuer);
            }
            if (res != null && !t.returned.isEmpty() && graph.merge(res, t.returned)) local = true;
            boolean bound = false;
            for (int j = 0; j < argc; j++) {
                PointsToSet s = j == 0 ? receivers : last[o + j];
                if (s == null || s.isEmpty()) continue;
                if (j < t.params.length && graph.merge(t.params[j], s)) bound = true;
                if (res != null && t.returnsParam(j) && graph.merge(res, s)) local = true;
            }
            if (bound && t.callee != null) enqueue(t.callee);
        }
        return local;
    }

    private static boolean isVirtualLike(Opcode op) {
        return op == Opcode.VIRTUAL_CALL || op == Opcode.INTERFACE_CALL || op == Opcode.SPECIAL_CALL;
    }

    private static int argCount(Instruction inst, boolean virtualLike) {
        int n = inst.getOperands().size();
        if (virtualLike) return n == 0 ? 0 : (n >= 2 ? n - 1 : 1);
        return Math.max(0, n - 1);
    }

    private static Value arg(Instruction inst, int index, boolean virtualLike) {
        List<Value> ops = inst.getOperands();
        if (virtualLike) return index == 0 ? ops.getFirst() : ops.get(index + 1);
        return ops.get(index + 1);
    }

    private void compile(FnState f) {
        Function fn = f.fn;
        List<Parameter> ps = fn.getParameters();
        f.params = ps.toArray(NO_PARAMS);
        f.paramSlots = new int[f.params.length];
        int maxSlot = -1;
        for (int i = 0; i < f.params.length; i++) {
            f.paramSlots[i] = f.params[i].getIndex();
            maxSlot = Math.max(maxSlot, f.paramSlots[i]);
        }

        List<Instruction> rel = new ArrayList<>();
        IntSeq kinds = new IntSeq();
        IntSeq auxs = new IntSeq();
        IntSeq inputs = new IntSeq();
        List<Object> infos = new ArrayList<>();
        int loads = 0;

        for (BasicBlock block : fn.getBlocks()) {
            for (Instruction inst : block.getInstructions()) {
                Opcode op = inst.getOpcode();
                List<Value> ops = inst.getOperands();
                Value res = inst.getResult();
                switch (op) {
                    case LOAD -> {
                        int slot = inst.getLocalIndex();
                        if (res == null || slot < 0) continue;
                        maxSlot = Math.max(maxSlot, slot);
                        rel.add(inst); kinds.add(K_LOAD); auxs.add(slot); inputs.add(1); infos.add(null);
                    }
                    case STORE -> {
                        if (ops.isEmpty() || ops.getFirst() == null) continue;
                        int slot = inst.getLocalIndex();
                        maxSlot = Math.max(maxSlot, slot);
                        rel.add(inst); kinds.add(K_STORE); auxs.add(slot); inputs.add(1); infos.add(null);
                    }
                    case PHI -> {
                        if (res == null) continue;
                        rel.add(inst); kinds.add(K_PHI); auxs.add(0); inputs.add(ops.size()); infos.add(null);
                    }
                    case CAST, CHECKCAST -> {
                        if (res == null || ops.isEmpty() || ops.getFirst() == null) continue;
                        Object target = op == Opcode.CHECKCAST && ops.size() > 1 && ops.get(1) instanceof Constant c
                            ? c.getValue().toString() : null;
                        rel.add(inst); kinds.add(K_COPY); auxs.add(0); inputs.add(1); infos.add(target);
                    }
                    case GET_FIELD, ALOAD -> {
                        if (ops.size() < 2 || res == null) continue;
                        String field = op == Opcode.ALOAD ? PointsToGraph.ARRAY_ELEMENT_FIELD : extractFieldName(inst);
                        rel.add(inst); kinds.add(K_GET_FIELD); auxs.add(graph.fieldId(field)); inputs.add(1); infos.add(field);
                        loads++;
                    }
                    case PUT_FIELD, ASTORE -> {
                        if (ops.size() < 3) continue;
                        String field = op == Opcode.ASTORE ? PointsToGraph.ARRAY_ELEMENT_FIELD : extractFieldName(inst);
                        rel.add(inst); kinds.add(K_PUT_FIELD); auxs.add(graph.fieldId(field)); inputs.add(2); infos.add(field);
                    }
                    case GET_STATIC -> {
                        if (res == null) continue;
                        FieldCell cell = graph.staticCell(extractFieldName(inst));
                        cell.addReader(f.id, states.length);
                        rel.add(inst); kinds.add(K_GET_STATIC); auxs.add(0); inputs.add(1); infos.add(cell);
                    }
                    case PUT_STATIC -> {
                        if (ops.size() < 2) continue;
                        FieldCell cell = graph.staticCell(extractFieldName(inst));
                        rel.add(inst); kinds.add(K_PUT_STATIC); auxs.add(0); inputs.add(1); infos.add(cell);
                    }
                    case CALL, VIRTUAL_CALL, INTERFACE_CALL, STATIC_CALL, SPECIAL_CALL -> {
                        String calleeName = extractCalleeName(inst);
                        if (calleeName == null) continue;
                        List<Access> accesses = heapAccesses(fn, inst, calleeName);
                        if (accesses != null) {
                            for (Access a : accesses) {
                                boolean get = a.result() != null;
                                rel.add(inst); kinds.add(get ? K_XGET : K_XPUT); auxs.add(graph.fieldId(a.field()));
                                inputs.add(get ? 1 : 2); infos.add(a);
                                if (get) loads++;
                            }
                            continue;
                        }
                        String calleeKey = canonicalCalleeKey(calleeName);
                        if (isLazyClinitWrapper(calleeKey)) continue;
                        CallInfo ci = inst.getExactCallee() == null ? null
                                : callInfo(canonicalCalleeKey(inst.getExactCallee()));
                        if (ci == null || ci.summary == null) {
                            ci = op == Opcode.VIRTUAL_CALL || op == Opcode.INTERFACE_CALL
                                    ? dispatchInfo(calleeName, calleeKey) : callInfo(calleeKey);
                        }
                        if (ci.summary == null && ci.dispatch == null && res == null) continue;
                        boolean virtualLike = isVirtualLike(op);
                        int argc = ci.summary == null && ci.dispatch == null ? 0 : argCount(inst, virtualLike);
                        rel.add(inst); kinds.add(K_CALL); auxs.add(virtualLike ? 1 : 0); inputs.add(argc); infos.add(ci);
                    }
                    default -> { }
                }
            }
        }

        int n = rel.size();
        f.ins = rel.toArray(new Instruction[0]);
        f.kind = new byte[n];
        int[] kindInts = kinds.toArray();
        for (int i = 0; i < n; i++) f.kind[i] = (byte) kindInts[i];
        f.aux = auxs.toArray();
        f.info = infos.toArray();
        f.flags = new byte[n];
        f.inOff = new int[n];
        f.loadOrdinal = new int[n];
        int[] inCounts = inputs.toArray();
        int total = 0;
        int loadIndex = 0;
        for (int i = 0; i < n; i++) {
            f.inOff[i] = total;
            total += inCounts[i];
            if (f.kind[i] == K_GET_FIELD || f.kind[i] == K_XGET) f.loadOrdinal[i] = loadIndex++;
        }
        f.last = new PointsToSet[total];
        f.loadEpoch = new long[loads];
        f.slots = new PointsToSet[maxSlot + 1];
        Arrays.fill(f.slots, PointsToSet.EMPTY);
        f.iterate = needsIteration(f, maxSlot);
    }

    private boolean needsIteration(FnState f, int maxSlot) {
        int n = f.ins.length;
        for (int i = 0; i < n; i++) if (f.kind[i] == K_XGET || f.kind[i] == K_XPUT) return true;
        IdentityHashMap<Value, Integer> defPos = new IdentityHashMap<>();
        int[] lastStore = new int[maxSlot + 1];
        Arrays.fill(lastStore, -1);
        for (int i = 0; i < n; i++) {
            Instruction inst = f.ins[i];
            byte k = f.kind[i];
            if (k != K_PUT_FIELD && k != K_PUT_STATIC && inst.getResult() != null) defPos.put(inst.getResult(), i);
            if (k == K_STORE && f.aux[i] >= 0) lastStore[f.aux[i]] = i;
        }
        for (int i = 0; i < n; i++) {
            Instruction inst = f.ins[i];
            List<Value> ops = inst.getOperands();
            switch (f.kind[i]) {
                case K_LOAD -> {
                    if (lastStore[f.aux[i]] >= i) return true;
                }
                case K_STORE, K_GET_FIELD, K_COPY -> {
                    if (definedAtOrAfter(defPos, ops.getFirst(), i)) return true;
                }
                case K_PHI -> {
                    for (Value v : ops) if (definedAtOrAfter(defPos, v, i)) return true;
                }
                case K_PUT_FIELD -> {
                    if (definedAtOrAfter(defPos, ops.get(0), i) || definedAtOrAfter(defPos, ops.get(2), i)) return true;
                }
                case K_PUT_STATIC -> {
                    if (definedAtOrAfter(defPos, ops.get(1), i)) return true;
                }
                case K_CALL -> {
                    CallInfo ci = (CallInfo) f.info[i];
                    if (ci.summary == null && ci.dispatch == null) continue;
                    boolean vl = f.aux[i] == 1;
                    int argc = argCount(inst, vl);
                    for (int j = 0; j < argc; j++) {
                        if (definedAtOrAfter(defPos, arg(inst, j, vl), i)) return true;
                    }
                }
                default -> { }
            }
        }
        return false;
    }

    private static boolean definedAtOrAfter(IdentityHashMap<Value, Integer> defPos, Value v, int pos) {
        if (v == null) return false;
        Integer p = defPos.get(v);
        return p != null && p >= pos;
    }

    private void enqueue(FnState f) {
        while (true) {
            int s = f.state.get();
            if (s == IDLE) {
                if (f.state.compareAndSet(IDLE, QUEUED)) {
                    pending.incrementAndGet();
                    enqueues.incrementAndGet();
                    queue.add(f);
                    return;
                }
            } else if (s == RUNNING) {
                if (f.state.compareAndSet(RUNNING, DIRTY)) return;
            } else {
                return;
            }
        }
    }

    private void enqueueById(int id) {
        enqueue(states[id]);
    }

    private void runWorkers() {
        if (pending.get() == 0) return;
        LlvmUtil.awaitMono(Flux.range(0, parallelism)
            .parallel(parallelism)
            .runOn(scheduler, 1)
            .doOnNext(i -> workerLoop())
            .sequential()
            .then());
    }

    private void workerLoop() {
        int idle = 0;
        while (!aborted) {
            FnState f = queue.poll();
            if (f == null) {
                if (pending.get() == 0) return;
                if ((idle & 1023) == 1023) reportProgress(evaluations.get());
                if (idle < 64) Thread.onSpinWait();
                else if (idle < 128) Thread.yield();
                else LockSupport.parkNanos(200_000L);
                idle++;
                continue;
            }
            idle = 0;
            process(f);
        }
    }

    private void process(FnState f) {
        f.state.set(RUNNING);
        try {
            evaluate(f);
            long n = evaluations.incrementAndGet();
            reportProgress(n);
            if (n >= MAX_EVALUATIONS) aborted = true;
            if (aborted) {
                f.state.set(IDLE);
            } else if (!f.state.compareAndSet(RUNNING, IDLE)) {
                // A concurrent update dirtied this function. Let other queued
                // functions propagate their inputs before taking another pass.
                f.state.set(QUEUED);
                pending.incrementAndGet();
                enqueues.incrementAndGet();
                queue.add(f);
            }
        } catch (Throwable t) {
            failure.compareAndSet(null, t);
            aborted = true;
            f.state.set(IDLE);
        } finally {
            pending.decrementAndGet();
        }
    }

    private void reportProgress(long n) {
        long target = nextProgress.get();
        long previous = lastReport.get();
        long now = System.nanoTime();
        if (n < target && now - previous < 10_000_000_000L) return;
        if (lastReport.compareAndSet(previous, now)) {
            nextProgress.set(n + PROGRESS_LOG_INTERVAL);
            System.out.println("PointsTo: " + n + " evaluations, " + enqueues.get()
                + " enqueues, " + pending.get() + " pending");
        }
    }

    private void evaluate(FnState f) {
        while (runPass(f) && f.iterate) {
            if (aborted) return;
        }
    }

    private boolean runPass(FnState f) {
        boolean local = false;
        PointsToSet[] slots = f.slots;
        for (int p = 0; p < f.params.length; p++) {
            int slot = f.paramSlots[p];
            if (slot < 0) continue;
            PointsToSet pp = graph.get(f.params[p]);
            if (pp.isEmpty()) continue;
            PointsToSet cur = slots[slot];
            PointsToSet u = PointsToSet.union(cur, pp);
            if (u != cur) {
                slots[slot] = u;
                local = true;
            }
        }

        Instruction[] ins = f.ins;
        PointsToSet[] last = f.last;
        for (int i = 0; i < ins.length; i++) {
            Instruction inst = ins[i];
            int o = f.inOff[i];
            switch (f.kind[i]) {
                case K_LOAD -> {
                    PointsToSet src = slots[f.aux[i]];
                    if (src == last[o]) continue;
                    last[o] = src;
                    if (!src.isEmpty() && graph.merge(inst.getResult(), src)) local = true;
                }
                case K_STORE -> {
                    PointsToSet sp = graph.get(inst.getOperands().getFirst());
                    if (sp == last[o]) continue;
                    last[o] = sp;
                    if (sp.isEmpty()) continue;
                    Value res = inst.getResult();
                    if (res != null && graph.merge(res, sp)) local = true;
                    int slot = f.aux[i];
                    if (slot >= 0) {
                        PointsToSet cur = slots[slot];
                        PointsToSet u = PointsToSet.union(cur, sp);
                        if (u != cur) {
                            slots[slot] = u;
                            local = true;
                        }
                    }
                }
                case K_PHI -> {
                    if (evalPhi(inst, last, o)) local = true;
                }
                case K_COPY -> {
                    PointsToSet src = graph.get(inst.getOperands().getFirst());
                    if (src == last[o]) continue;
                    last[o] = src;
                    if (f.info[i] instanceof String target) src = castFilter(src, target);
                    if (!src.isEmpty() && graph.merge(inst.getResult(), src)) local = true;
                }
                case K_GET_FIELD -> {
                    if (evalGetField(f, i, inst.getOperands().getFirst(), inst.getResult(), (String) f.info[i], last, o)) local = true;
                }
                case K_PUT_FIELD -> evalPutField(f, i, inst.getOperands().getFirst(), inst.getOperands().get(2),
                    (String) f.info[i], last, o);
                case K_XGET -> {
                    Access a = (Access) f.info[i];
                    if (evalGetField(f, i, a.base(), a.result(), a.field(), last, o)) local = true;
                }
                case K_XPUT -> {
                    Access a = (Access) f.info[i];
                    evalPutField(f, i, a.base(), a.value(), a.field(), last, o);
                }
                case K_GET_STATIC -> {
                    PointsToSet s = ((FieldCell) f.info[i]).get();
                    if (s == last[o]) continue;
                    last[o] = s;
                    if (!s.isEmpty() && graph.merge(inst.getResult(), s)) local = true;
                }
                case K_PUT_STATIC -> {
                    PointsToSet rhs = graph.get(inst.getOperands().get(1));
                    if (rhs == last[o]) continue;
                    last[o] = rhs;
                    FieldCell cell = (FieldCell) f.info[i];
                    if (cell.merge(rhs)) cell.forEachReader(enqueuer);
                }
                case K_CALL -> {
                    if (evalCall(f, i, inst, last, o)) local = true;
                }
                default -> { }
            }
        }
        return local;
    }

    private boolean evalPhi(Instruction inst, PointsToSet[] last, int o) {
        List<Value> ops = inst.getOperands();
        Value res = inst.getResult();
        PointsToSet cur = graph.get(res);
        PointsToSet single = null;
        SiteSetBuilder builder = null;
        try {
            for (int j = 0, n = ops.size(); j < n; j++) {
                Value v = ops.get(j);
                if (v == null) continue;
                PointsToSet s = graph.get(v);
                if (s == last[o + j]) continue;
                last[o + j] = s;
                if (s.isEmpty() || s == cur || s == single) continue;
                if (single == null) {
                    single = s;
                } else {
                    if (builder == null) {
                        builder = SiteSetBuilder.acquire();
                        builder.addAll(cur);
                        builder.addAll(single);
                    }
                    builder.addAll(s);
                }
            }
            if (builder != null) return graph.merge(res, builder.buildOr(cur));
            return single != null && graph.merge(res, single);
        } finally {
            if (builder != null) builder.release();
        }
    }

    private boolean evalGetField(FnState f, int i, Value baseValue, Value res, String field, PointsToSet[] last, int o) {
        PointsToSet base = graph.get(baseValue);
        PointsToSet prev = last[o];
        if (base.isEmpty()) return false;
        int fieldId = f.aux[i];
        int lo = f.loadOrdinal[i];
        long e0 = fieldEpochs.get(fieldId);
        long since = f.loadEpoch[lo];
        if (base == prev && since == e0) return false;
        f.loadEpoch[lo] = e0;
        last[o] = base;

        PointsToSet cur = graph.get(res);
        PointsToSet old = prev == null ? PointsToSet.EMPTY : prev;
        long oldPosition = old.cursor();
        PointsToSet single = null;
        SiteSetBuilder builder = null;
        try {
            for (long pos = base.cursor(); base.has(pos); pos = base.next(pos)) {
                int id = base.id(pos);
                boolean known = base == prev;
                if (!known) {
                    while (old.has(oldPosition) && old.id(oldPosition) < id) oldPosition = old.next(oldPosition);
                    known = old.has(oldPosition) && old.id(oldPosition) == id;
                }
                if (!fieldApplies(id, field)) continue;
                PointsToSet s;
                if (id == unknownId) {
                    if (known) continue;
                    s = unknownSet;
                } else {
                    FieldCell c;
                    if (known) {
                        c = graph.findFieldCell(id, fieldId);
                        // The result already includes everything observed by the previous load.
                        if (c == null || c.version() <= since) continue;
                    } else {
                        c = graph.fieldCell(id, fieldId, field);
                        // Register before reading so a concurrent write either reaches this load
                        // or schedules another evaluation.
                        c.addReader(f.id, states.length);
                    }
                    s = c.get();
                }
                if (s.isEmpty() || s == cur || s == single) continue;
                if (single == null) {
                    single = s;
                } else {
                    if (builder == null) {
                        builder = SiteSetBuilder.acquire();
                        builder.addAll(cur);
                        builder.addAll(single);
                    }
                    builder.addAll(s);
                }
            }
            if (builder != null) return graph.merge(res, builder.buildOr(cur));
            return single != null && graph.merge(res, single);
        } finally {
            if (builder != null) builder.release();
        }
    }

    private void evalPutField(FnState f, int i, Value baseValue, Value rhsValue, String field, PointsToSet[] last, int o) {
        PointsToSet rhs = graph.get(rhsValue);
        if (rhs.isEmpty()) return;
        PointsToSet base = graph.get(baseValue);
        PointsToSet lastBase = last[o];
        PointsToSet lastRhs = last[o + 1];
        if (base == lastBase && rhs == lastRhs) return;
        int fieldId = f.aux[i];
        boolean fallback = (f.flags[i] & F_UNKNOWN_FALLBACK) != 0;
        PointsToSet old = lastBase == null ? PointsToSet.EMPTY : lastBase;
        PointsToSet added = lastRhs == null || (old.isEmpty() && !fallback) ? rhs : rhs.minus(lastRhs);
        // A single store may update thousands of cells with overlapping readers.
        // Notify each function once after publishing all updates for this store.
        BitSet readers = base.size() >= 32 ? READERS.get() : null;
        if (readers != null) readers.clear();
        IntConsumer notifyReader = readers == null ? enqueuer : readers::set;
        long previous = old.cursor();
        for (long position = base.cursor(); base.has(position); position = base.next(position)) {
            int id = base.id(position);
            while (old.has(previous) && old.id(previous) < id) previous = old.next(previous);
            boolean known = old.has(previous) && old.id(previous) == id;
            if (!fieldApplies(id, field)) continue;
            if (!known) writeField(id, fieldId, field, rhs, null, null, notifyReader);
            else if (!added.isEmpty()) writeField(id, fieldId, field, added, lastRhs, rhs, notifyReader);
        }
        if (fallback && !added.isEmpty()) {
            writeField(unknownId, fieldId, field, added, lastRhs, rhs, notifyReader);
        }
        if (readers != null) {
            for (int r = readers.nextSetBit(0); r >= 0; r = readers.nextSetBit(r + 1)) enqueueById(r);
        }
        last[o] = base;
        last[o + 1] = rhs;
    }

    private Set<String> ancestorsOf(int siteId) {
        if (siteId == unknownId || siteId >= siteAncestors.length()) return ANY_TYPE;
        Set<String> a = siteAncestors.get(siteId);
        if (a != null) return a;
        AllocationSite site = AllocationSite.byId(siteId);
        if (site.getType().isArray()) a = ARRAY_TYPE;
        else if (site.getType().isUnknown()) a = ANY_TYPE;
        else a = ancestorsOf(site.getTypeName());
        siteAncestors.set(siteId, a);
        return a;
    }

    private Set<String> ancestorsOf(String cls) {
        Set<String> a = classAncestors.get(cls);
        if (a != null) return a;
        Set<String> out = new HashSet<>();
        ArrayDeque<String> work = new ArrayDeque<>();
        work.add(cls);
        while (!work.isEmpty()) {
            String c = work.poll();
            if (!out.add(c)) continue;
            ClassNode node = resolver.getClassNode(c);
            if (node == null) {
                if (!c.equals("java/lang/Object")) {
                    out = null;
                    break;
                }
                continue;
            }
            if (node.getSuperName() != null) work.add(node.getSuperName());
            if (node.getInterfaces() != null) work.addAll(node.getInterfaces());
        }
        Set<String> result = out == null ? ANY_TYPE : Set.copyOf(out);
        Set<String> prev = classAncestors.putIfAbsent(cls, result);
        return prev != null ? prev : result;
    }

    private boolean fieldApplies(int siteId, String field) {
        Set<String> a = ancestorsOf(siteId);
        if (a == ANY_TYPE) return true;
        if (PointsToGraph.ARRAY_ELEMENT_FIELD.equals(field)) return a == ARRAY_TYPE;
        if (a == ARRAY_TYPE) return false;
        int dot = field.lastIndexOf('.');
        return dot <= 0 || a.contains(field.substring(0, dot));
    }

    private PointsToSet castFilter(PointsToSet src, String target) {
        if (src.isEmpty() || target.startsWith("[") || target.equals("java/lang/Object")) return src;
        boolean arrayOk = target.equals("java/lang/Cloneable") || target.equals("java/io/Serializable");
        SiteSetBuilder kept = SiteSetBuilder.acquire();
        try {
            for (long c = src.cursor(); src.has(c); c = src.next(c)) {
                int id = src.id(c);
                Set<String> a = ancestorsOf(id);
                if (a == ANY_TYPE || (a == ARRAY_TYPE ? arrayOk : a.contains(target))) kept.add(id);
            }
            return kept.size() == src.size() ? src : kept.build();
        } finally {
            kept.release();
        }
    }

    private void writeField(int siteId, int fieldId, String field, PointsToSet added,
                            PointsToSet previous, PointsToSet current, IntConsumer notifyReader) {
        FieldCell cell = graph.fieldCell(siteId, fieldId, field);
        if (cell.merge(added, previous, current)) {
            // Publish the cell version before readers can observe its epoch.
            // If another writer wins, retry with a fresh version so a reader
            // that already saw the winning epoch will revisit this cell.
            long before;
            do {
                before = fieldEpochs.get(fieldId);
                cell.advanceVersion(before + 1);
            } while (!fieldEpochs.compareAndSet(fieldId, before, before + 1));
            cell.forEachReader(notifyReader);
        }
    }

    private boolean evalCall(FnState f, int i, Instruction inst, PointsToSet[] last, int o) {
        CallInfo ci = (CallInfo) f.info[i];
        if (ci.dispatch != null) return evalDispatch(inst, last, o, ci.dispatch);
        Value res = inst.getResult();
        byte flags = f.flags[i];
        boolean local = false;
        if (ci.summary == null) {
            if ((flags & F_NULL_SUMMARY_DONE) == 0) {
                f.flags[i] = (byte) (flags | F_NULL_SUMMARY_DONE);
                local = graph.merge(res, unknownSet);
            }
            return local;
        }
        if ((flags & F_STATIC_WRITES_DONE) == 0) {
            flags |= F_STATIC_WRITES_DONE;
            for (FieldCell cell : ci.staticWrites) {
                if (!cell.get().containsUnknown() && cell.merge(unknownSet)) cell.forEachReader(enqueuer);
            }
        }
        if (res != null && (flags & F_RETURNED_DONE) == 0) {
            flags |= F_RETURNED_DONE;
            if (!ci.returned.isEmpty() && graph.merge(res, ci.returned)) local = true;
        }
        f.flags[i] = flags;

        boolean virtualLike = f.aux[i] == 1;
        int argc = argCount(inst, virtualLike);
        Parameter[] params = ci.params;
        for (int j = 0; j < argc; j++) {
            Value a = arg(inst, j, virtualLike);
            if (a == null) continue;
            PointsToSet s = graph.get(a);
            if (s == last[o + j]) continue;
            last[o + j] = s;
            if (s.isEmpty()) continue;
            if (j < params.length && graph.merge(params[j], s) && ci.callee != null) enqueue(ci.callee);
            if (res != null && ci.returnsParam(j) && graph.merge(res, s)) local = true;
        }
        return local;
    }

    private List<Access> heapAccesses(Function fn, Instruction inst, String callee) {
        if (handles == null) return null;
        List<Access> out = classifyAccesses(fn, inst, callee);
        String family = callee.startsWith(VAR_HANDLE) ? "varhandle" : callee.startsWith(UPDATER) ? "updater"
            : callee.startsWith(UNSAFE) || callee.startsWith(SUN_UNSAFE) ? "unsafe" : ARRAYCOPY.equals(callee) ? "arraycopy" : null;
        if (family != null) modeled.computeIfAbsent(family + (out == null ? "-unresolved" : "-resolved"), k -> new AtomicInteger()).incrementAndGet();
        return out;
    }

    private List<Access> classifyAccesses(Function fn, Instruction inst, String callee) {
        int paren = callee.indexOf('(');
        int dot = paren < 0 ? -1 : callee.lastIndexOf('.', paren);
        if (dot <= 0) return null;
        String owner = callee.substring(0, dot);
        String name = callee.substring(dot + 1, paren);
        String caller = fn.getOwnerClass();
        if (ARRAYCOPY.equals(callee)) {
            List<Value> args = LlvmUtil.getCallArguments(inst);
            if (args.size() != 5) return null;
            Temporary moved = new Temporary(Type.reference("java/lang/Object"));
            return List.of(new Access(PointsToGraph.ARRAY_ELEMENT_FIELD, args.get(0), null, moved),
                new Access(PointsToGraph.ARRAY_ELEMENT_FIELD, args.get(2), moved, null));
        }
        if (inst.isPolymorphicSignature()) {
            if (!VAR_HANDLE.equals(owner)) return null;
            int mode = varHandleMode(name);
            List<Value> ops = inst.getOperands();
            if (mode == 0 || ops.size() < 2) return null;
            List<Value> rest = ops.subList(2, ops.size());
            VarHandleTargetResolver.Target t = handles.resolveCallSite(inst);
            Value base = null;
            String field = null;
            if (t != null && !rest.isEmpty() && t.kind() == VarHandleTargetResolver.Kind.INSTANCE_FIELD) {
                base = rest.getFirst();
                field = t.owner() + "." + t.fieldName();
            } else if (t != null && !rest.isEmpty() && t.kind() == VarHandleTargetResolver.Kind.ARRAY_ELEMENT) {
                base = rest.getFirst();
                field = PointsToGraph.ARRAY_ELEMENT_FIELD;
            }
            Value value = (mode & WRITE) != 0 && !rest.isEmpty() ? rest.getLast() : null;
            return accesses(base, field, value, (mode & READ) != 0 ? inst.getResult() : null);
        }
        if (UNSAFE.equals(owner) || SUN_UNSAFE.equals(owner)) {
            if (UNSAFE.equals(caller) || SUN_UNSAFE.equals(caller) || UPDATER_IMPL.equals(caller)) return null;
            int mode = unsafeMode(owner, name);
            if (mode == 0) return null;
            List<Value> args = LlvmUtil.getCallArguments(inst);
            int skip = args.size() - paramCount(callee);
            if (skip < 0 || skip > 1 || args.size() - skip < 2) return null;
            Value base = args.get(skip);
            String field = null;
            if (base.getType() != null && base.getType().isArray()) {
                field = PointsToGraph.ARRAY_ELEMENT_FIELD;
            } else {
                VarHandleTargetResolver.Target t = handles.resolveHandleValue(args.get(skip + 1));
                if (t != null && t.kind() == VarHandleTargetResolver.Kind.INSTANCE_FIELD) field = t.owner() + "." + t.fieldName();
                else if (t != null && t.kind() == VarHandleTargetResolver.Kind.ARRAY_ELEMENT) field = PointsToGraph.ARRAY_ELEMENT_FIELD;
            }
            Value value = (mode & WRITE) != 0 ? args.getLast() : null;
            return accesses(base, field, value, (mode & READ) != 0 ? inst.getResult() : null);
        }
        if (UPDATER.equals(owner) || UPDATER_IMPL.equals(owner)) {
            int mode = updaterMode(name);
            List<Value> args = LlvmUtil.getCallArguments(inst);
            if (mode == 0 || args.size() < 2) return null;
            VarHandleTargetResolver.Target t = handles.resolveHandleValue(args.getFirst());
            String field = t != null && t.kind() == VarHandleTargetResolver.Kind.INSTANCE_FIELD
                ? t.owner() + "." + t.fieldName() : null;
            Value value = (mode & WRITE) != 0 ? args.getLast() : null;
            return accesses(args.get(1), field, value, (mode & READ) != 0 ? inst.getResult() : null);
        }
        return null;
    }

    private static List<Access> accesses(Value base, String field, Value value, Value result) {
        if (base == null || field == null) return null;
        List<Access> out = new ArrayList<>(2);
        if (value != null) out.add(new Access(field, base, value, null));
        if (result != null) out.add(new Access(field, base, null, result));
        return out;
    }

    private static int varHandleMode(String name) {
        return switch (name) {
            case "get", "getVolatile", "getOpaque", "getAcquire" -> READ;
            case "set", "setVolatile", "setOpaque", "setRelease", "compareAndSet", "weakCompareAndSet",
                 "weakCompareAndSetPlain", "weakCompareAndSetAcquire", "weakCompareAndSetRelease" -> WRITE;
            case "compareAndExchange", "compareAndExchangeAcquire", "compareAndExchangeRelease",
                 "getAndSet", "getAndSetAcquire", "getAndSetRelease" -> READ | WRITE;
            default -> 0;
        };
    }

    private static int unsafeMode(String owner, String name) {
        if (UNSAFE.equals(owner)) {
            if (name.startsWith("getAndSetReference") || name.startsWith("compareAndExchangeReference")) return READ | WRITE;
            if (name.startsWith("compareAndSetReference") || name.startsWith("weakCompareAndSetReference")
                    || name.startsWith("putReference")) return WRITE;
            return name.startsWith("getReference") ? READ : 0;
        }
        if (name.equals("getAndSetObject")) return READ | WRITE;
        if (name.equals("compareAndSwapObject") || name.startsWith("putObject") || name.equals("putOrderedObject")) return WRITE;
        return name.startsWith("getObject") ? READ : 0;
    }

    private static int updaterMode(String name) {
        return switch (name) {
            case "get", "getPlain", "getOpaque", "getAcquire" -> READ;
            case "set", "lazySet", "setPlain", "setOpaque", "setRelease", "compareAndSet", "weakCompareAndSet",
                 "weakCompareAndSetPlain", "weakCompareAndSetVolatile", "weakCompareAndSetAcquire",
                 "weakCompareAndSetRelease" -> WRITE;
            case "getAndSet" -> READ | WRITE;
            default -> 0;
        };
    }

    private static int paramCount(String callee) {
        int i = callee.indexOf('(') + 1;
        int count = 0;
        while (i > 0 && i < callee.length() && callee.charAt(i) != ')') {
            char c = callee.charAt(i);
            while (c == '[') c = callee.charAt(++i);
            if (c == 'L') i = callee.indexOf(';', i);
            i++;
            count++;
        }
        return count;
    }

    private long fireDeferredRules() {
        AtomicLong fired = new AtomicLong();
        LlvmUtil.awaitMono(Flux.fromArray(states)
            .parallel(parallelism)
            .runOn(scheduler)
            .doOnNext(f -> {
                if (fireDeferredRules(f)) {
                    fired.incrementAndGet();
                    enqueue(f);
                }
            })
            .sequential()
            .then());
        return fired.get();
    }

    private boolean fireDeferredRules(FnState f) {
        boolean any = false;
        for (int i = 0; i < f.ins.length; i++) {
            if ((f.flags[i] & F_UNKNOWN_FALLBACK) != 0) continue;
            Instruction inst = f.ins[i];
            byte k = f.kind[i];
            if (k == K_PUT_FIELD || k == K_XPUT) {
                List<Value> ops = inst.getOperands();
                Value base = k == K_XPUT ? ((Access) f.info[i]).base() : ops.getFirst();
                Value value = k == K_XPUT ? ((Access) f.info[i]).value() : ops.get(2);
                if (graph.get(value).isEmpty() || !graph.get(base).isEmpty()) continue;
                f.flags[i] |= F_UNKNOWN_FALLBACK;
                f.last[f.inOff[i]] = null;
                f.last[f.inOff[i] + 1] = null;
                any = true;
            } else if (k == K_XGET) {
                Access a = (Access) f.info[i];
                if (!graph.get(a.result()).isEmpty() || !graph.get(a.base()).isEmpty()) continue;
                f.flags[i] |= F_UNKNOWN_FALLBACK;
                if (graph.merge(a.result(), unknownSet)) any = true;
            } else if (k == K_CALL) {
                CallInfo ci = (CallInfo) f.info[i];
                Value res = inst.getResult();
                if (ci.dispatch != null) {
                    if (res == null || !ci.returnsObject || !graph.get(res).isEmpty()) continue;
                    f.flags[i] |= F_UNKNOWN_FALLBACK;
                    if (graph.merge(res, unknownSet)) any = true;
                    continue;
                }
                if (ci.summary == null || res == null || !ci.returnsObject || !ci.returned.isEmpty()) continue;
                boolean virtualLike = f.aux[i] == 1;
                int argc = argCount(inst, virtualLike);
                boolean produced = false;
                for (int idx : ci.paramsReturned) {
                    if (idx >= argc) break;
                    Value a = arg(inst, idx, virtualLike);
                    if (a != null && !graph.get(a).isEmpty()) {
                        produced = true;
                        break;
                    }
                }
                if (produced) continue;
                f.flags[i] |= F_UNKNOWN_FALLBACK;
                if (graph.merge(res, unknownSet)) any = true;
            }
        }
        return any;
    }
}
