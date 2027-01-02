package io.github.kubyk01.application.service.optimizer;

import io.github.kubyk01.application.service.analyzer.dependencyresolver.DependencyResolver;
import io.github.kubyk01.application.service.analyzer.ssa.GraphUtils;
import io.github.kubyk01.application.service.codegen.llvm.LlvmRuntime;
import io.github.kubyk01.domain.analyzer.dependencyresolver.MethodNode;
import io.github.kubyk01.domain.ir.BasicBlock;
import io.github.kubyk01.domain.ir.Constant;
import io.github.kubyk01.domain.ir.Function;
import io.github.kubyk01.domain.ir.Instruction;
import io.github.kubyk01.domain.ir.InvokeDynamicInfo;
import io.github.kubyk01.domain.ir.Module;
import io.github.kubyk01.domain.ir.Opcode;
import io.github.kubyk01.domain.ir.ResolvedCall;
import io.github.kubyk01.domain.ir.Type;
import io.github.kubyk01.domain.ir.Value;
import io.github.kubyk01.util.LlvmUtil;
import org.objectweb.asm.Handle;
import org.objectweb.asm.Opcodes;
import reactor.core.scheduler.Scheduler;

import java.util.ArrayList;
import java.util.Arrays;
import java.util.HashSet;
import java.util.IdentityHashMap;
import java.util.List;
import java.util.Map;
import java.util.Set;
import java.util.concurrent.ConcurrentHashMap;

final class FieldWriteSummary {

    static final int CAP = 64;
    private static final byte ALL = 1;
    private static final byte ARRAYS = 2;
    private static final int[] NONE = new int[0];
    private static final int OPAQUE = -1;

    private static final Set<String> PURE_NATIVES = Set.of(
        "__jnative_require_box_flag",
        "__jnative_nonnull_flag",
        "java/lang/Object.hashCode()I",
        "java/lang/Object.getClass()Ljava/lang/Class;",
        "java/lang/System.identityHashCode(Ljava/lang/Object;)I",
        "java/lang/System.nanoTime()J",
        "java/lang/System.currentTimeMillis()J",
        "java/lang/Thread.currentThread()Ljava/lang/Thread;",
        "java/lang/Float.floatToRawIntBits(F)I",
        "java/lang/Float.intBitsToFloat(I)F",
        "java/lang/Double.doubleToRawLongBits(D)J",
        "java/lang/Double.longBitsToDouble(J)D",
        "java/lang/StrictMath.sqrt(D)D",
        "java/lang/Math.sqrt(D)D");
    private static final String ARRAYCOPY = "java/lang/System.arraycopy(Ljava/lang/Object;ILjava/lang/Object;II)V";

    private static boolean pure(String callee) {
        return PURE_NATIVES.contains(callee) || callee.startsWith(VectorLanes.PREFIX);
    }

    interface FieldKeys {
        String keyOf(Instruction inst);
    }

    private final Module module;
    private final DependencyResolver resolver;
    private final Map<String, Integer> fieldIds = new ConcurrentHashMap<>();
    private final java.util.concurrent.atomic.AtomicInteger nextFieldId = new java.util.concurrent.atomic.AtomicInteger();
    private final List<Function> functions = new ArrayList<>();
    private final Map<Function, Integer> index = new IdentityHashMap<>();
    private final Map<String, int[]> directTargets = new ConcurrentHashMap<>();
    private final Map<String, int[]> virtualTargets = new ConcurrentHashMap<>();
    private int[][] fields;
    private byte[] flags;
    private int lambdaNode;
    private final boolean allReferences;

    private FieldWriteSummary(Module module, DependencyResolver resolver, boolean allReferences) {
        this.module = module;
        this.resolver = resolver;
        this.allReferences = allReferences;
    }

    static FieldWriteSummary build(Module module, DependencyResolver resolver, FieldKeys keys, Scheduler scheduler) {
        FieldWriteSummary s = new FieldWriteSummary(module, resolver, false);
        s.compute(keys, scheduler);
        return s;
    }

    static FieldWriteSummary buildReferenceStores(Module module, DependencyResolver resolver, FieldKeys keys, Scheduler scheduler) {
        FieldWriteSummary s = new FieldWriteSummary(module, resolver, true);
        s.compute(keys, scheduler);
        return s;
    }

    private boolean tracked(Instruction store) {
        if (!allReferences) return store.isRcStore();
        List<Value> ops = store.getOperands();
        if (ops.size() < 3 || ops.get(2) == null) return true;
        Type t = ops.get(2).getType();
        return t == null || !t.isPrimitive();
    }

    private record Direct(int[] fields, byte flags, int[] callees) {}

    private void compute(FieldKeys keys, Scheduler scheduler) {
        for (Function f : module.getFunctions()) {
            if (f.getEntryBlock() != null && index.putIfAbsent(f, functions.size()) == null) functions.add(f);
        }
        int n = functions.size();
        lambdaNode = n;
        List<Direct> direct = LlvmUtil.parallelMapOrdered(functions, scheduler, f -> direct(f, keys));
        Set<Integer> lambdaTargets = new HashSet<>();
        for (Function f : functions) {
            for (BasicBlock b : f.getBlocks()) {
                for (Instruction inst : b.getInstructions()) {
                    if (!LlvmUtil.isLambdaCreation(inst)) continue;
                    for (int t : lambdaTargets(inst)) lambdaTargets.add(t);
                }
            }
        }
        int[][] adj = new int[n + 1][];
        byte[] own = new byte[n + 1];
        int[][] ownFields = new int[n + 1][];
        for (int i = 0; i < n; i++) {
            Direct d = direct.get(i);
            adj[i] = d.callees();
            own[i] = d.flags();
            ownFields[i] = d.fields();
        }
        int[] lt = lambdaTargets.stream().mapToInt(Integer::intValue).sorted().toArray();
        boolean opaqueLambda = lambdaTargets.contains(OPAQUE);
        adj[n] = opaqueLambda ? Arrays.stream(lt).filter(x -> x != OPAQUE).toArray() : lt;
        own[n] = opaqueLambda ? ALL : 0;
        ownFields[n] = NONE;

        List<int[]> sccs = GraphUtils.tarjan(adj, n + 1);
        int[] sccOf = new int[n + 1];
        for (int i = 0; i < sccs.size(); i++) for (int v : sccs.get(i)) sccOf[v] = i;
        int[][] sccFields = new int[sccs.size()][];
        byte[] sccFlags = new byte[sccs.size()];
        for (int i = 0; i < sccs.size(); i++) {
            byte fl = 0;
            Set<Integer> acc = new HashSet<>();
            for (int v : sccs.get(i)) {
                fl |= own[v];
                if ((fl & ALL) != 0) break;
                for (int x : ownFields[v]) acc.add(x);
                for (int w : adj[v]) {
                    int ws = sccOf[w];
                    if (ws == i) continue;
                    fl |= sccFlags[ws];
                    if ((fl & ALL) != 0) break;
                    for (int x : sccFields[ws]) acc.add(x);
                }
                if ((fl & ALL) != 0 || acc.size() > CAP) {
                    fl |= ALL;
                    break;
                }
            }
            sccFlags[i] = fl;
            sccFields[i] = (fl & ALL) != 0 ? NONE : acc.stream().mapToInt(Integer::intValue).sorted().toArray();
        }
        fields = new int[n + 1][];
        flags = new byte[n + 1];
        for (int v = 0; v <= n; v++) {
            fields[v] = sccFields[sccOf[v]];
            flags[v] = sccFlags[sccOf[v]];
        }
    }

    private Direct direct(Function f, FieldKeys keys) {
        Set<Integer> fs = new HashSet<>();
        Set<Integer> callees = new HashSet<>();
        byte fl = 0;
        for (BasicBlock b : f.getBlocks()) {
            for (Instruction inst : b.getInstructions()) {
                Opcode op = inst.getOpcode();
                switch (op) {
                    case PUT_FIELD -> {
                        if (!tracked(inst)) break;
                        List<Value> ops = inst.getOperands();
                        if (ops.size() >= 2 && ops.get(1) instanceof Constant c && c.getType() == Type.INT) {
                            fl |= ALL;
                            break;
                        }
                        String key = keys.keyOf(inst);
                        if (key == null) fl |= ALL;
                        else fs.add(fieldId(key));
                    }
                    case ASTORE -> {
                        if (tracked(inst)) fl |= ARRAYS;
                    }
                    case CALL, STATIC_CALL, SPECIAL_CALL, VIRTUAL_CALL, INTERFACE_CALL -> {
                        String callee = LlvmUtil.analysisCalleeName(inst);
                        if (callee == null) {
                            fl |= ALL;
                            break;
                        }
                        if (ARRAYCOPY.equals(callee)) {
                            fl |= ARRAYS;
                            break;
                        }
                        if (pure(callee)) break;
                        for (int t : targets(inst, callee)) {
                            if (t == OPAQUE) fl |= ALL;
                            else callees.add(t);
                        }
                        if (op == Opcode.INTERFACE_CALL && inst.getExactCallee() == null) callees.add(lambdaNode);
                    }
                    case INVOKEDYNAMIC -> {
                        if (LlvmUtil.isLambdaCreation(inst)) break;
                        fl |= ALL;
                    }
                    default -> { }
                }
                if ((fl & ALL) != 0) return new Direct(NONE, ALL, NONE);
            }
        }
        if (fs.size() > CAP) return new Direct(NONE, ALL, NONE);
        return new Direct(fs.stream().mapToInt(Integer::intValue).sorted().toArray(), fl,
            callees.stream().mapToInt(Integer::intValue).toArray());
    }

    private int fieldId(String key) {
        return fieldIds.computeIfAbsent(key, k -> nextFieldId.getAndIncrement());
    }

    private int[] targets(Instruction inst, String callee) {
        Opcode op = inst.getOpcode();
        if (inst.getExactCallee() == null && (op == Opcode.VIRTUAL_CALL || op == Opcode.INTERFACE_CALL)) {
            return virtualTargets.computeIfAbsent(callee, this::resolveVirtual);
        }
        return directTargets.computeIfAbsent(callee, this::resolveDirect);
    }

    private int[] resolveDirect(String callee) {
        Function f = module.getFunction(callee);
        if (f == null) f = module.getFunction(LlvmRuntime.mangleCallable(callee));
        Integer i = f == null ? null : index.get(f);
        return new int[] { i == null ? OPAQUE : i };
    }

    private int[] resolveVirtual(String callee) {
        int dot = callee.lastIndexOf('.');
        int paren = callee.indexOf('(');
        if (dot <= 0 || paren <= dot) return new int[] { OPAQUE };
        return resolveVirtual(callee.substring(0, dot), callee.substring(dot + 1, paren), callee.substring(paren));
    }

    private int[] resolveVirtual(String owner, String name, String desc) {
        Set<String> candidates = new HashSet<>();
        candidates.add(owner);
        candidates.addAll(resolver.getSubclasses(owner));
        Set<Integer> out = new HashSet<>();
        String[] found = new String[1];
        for (String cls : candidates) {
            found[0] = null;
            MethodNode mn = resolver.findMethodInHierarchy(cls, name, desc, found);
            if (mn == null || mn.isAbstract()) continue;
            if (mn.isNative()) {
                out.add(OPAQUE);
                continue;
            }
            String decl = found[0] != null ? found[0] : cls;
            Function f = module.getFunction(LlvmRuntime.mangleMethod(decl, name, desc));
            Integer i = f == null ? null : index.get(f);
            out.add(i == null ? OPAQUE : i);
        }
        return out.stream().mapToInt(Integer::intValue).toArray();
    }

    private int[] lambdaTargets(Instruction inst) {
        if (!(inst.getInvokedynamicData() instanceof InvokeDynamicInfo info)) return new int[] { OPAQUE };
        ResolvedCall rc = info.resolvedCall();
        if (rc == null || rc.getType() != ResolvedCall.Type.LAMBDA) return new int[] { OPAQUE };
        Object[] args = info.bootstrapArgs();
        if (args == null || args.length < 2 || !(args[1] instanceof Handle h)) return new int[] { OPAQUE };
        String key = h.getOwner() + "." + h.getName() + h.getDesc();
        if (pure(key)) return NONE;
        if (ARRAYCOPY.equals(key)) return new int[] { OPAQUE };
        return switch (h.getTag()) {
            case Opcodes.H_INVOKEVIRTUAL, Opcodes.H_INVOKEINTERFACE -> resolveVirtual(h.getOwner(), h.getName(), h.getDesc());
            default -> {
                Function f = module.getFunction(LlvmRuntime.mangleMethod(h.getOwner(), h.getName(), h.getDesc()));
                Integer i = f == null ? null : index.get(f);
                yield new int[] { i == null ? OPAQUE : i };
            }
        };
    }

    boolean mayWrite(Instruction call, String fieldKey, boolean arrayLoad) {
        Opcode op = call.getOpcode();
        String callee = LlvmUtil.analysisCalleeName(call);
        if (callee == null) return true;
        if (ARRAYCOPY.equals(callee)) return arrayLoad;
        if (pure(callee)) return false;
        Integer fid = fieldKey == null ? null : fieldIds.get(fieldKey);
        for (int t : targets(call, callee)) {
            if (t == OPAQUE || hits(t, fid, fieldKey, arrayLoad)) return true;
        }
        return op == Opcode.INTERFACE_CALL && call.getExactCallee() == null && hits(lambdaNode, fid, fieldKey, arrayLoad);
    }

    boolean mayWriteAny(Instruction call, Set<String> fieldKeys, boolean arrays) {
        String callee = LlvmUtil.analysisCalleeName(call);
        if (callee == null) return true;
        if (ARRAYCOPY.equals(callee)) return arrays;
        if (pure(callee)) return false;
        for (int t : targets(call, callee)) {
            if (t == OPAQUE || hitsAny(t, fieldKeys, arrays)) return true;
        }
        return call.getOpcode() == Opcode.INTERFACE_CALL && call.getExactCallee() == null
                && hitsAny(lambdaNode, fieldKeys, arrays);
    }

    private boolean hitsAny(int node, Set<String> fieldKeys, boolean arrays) {
        byte fl = flags[node];
        if ((fl & ALL) != 0 || (arrays && (fl & ARRAYS) != 0)) return true;
        if (fieldKeys == null) return fields[node].length != 0;
        for (String key : fieldKeys) {
            Integer fid = fieldIds.get(key);
            if (fid != null && Arrays.binarySearch(fields[node], fid) >= 0) return true;
        }
        return false;
    }

    private boolean hits(int node, Integer fid, String fieldKey, boolean arrayLoad) {
        byte fl = flags[node];
        if ((fl & ALL) != 0) return true;
        if (arrayLoad) return (fl & ARRAYS) != 0;
        if (fieldKey == null) return true;
        return fid != null && Arrays.binarySearch(fields[node], fid) >= 0;
    }
}
