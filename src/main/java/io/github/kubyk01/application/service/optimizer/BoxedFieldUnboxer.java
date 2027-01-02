package io.github.kubyk01.application.service.optimizer;

import io.github.kubyk01.application.service.analyzer.dependencyresolver.DependencyResolver;
import io.github.kubyk01.domain.analyzer.dependencyresolver.ClassNode;
import io.github.kubyk01.domain.analyzer.dependencyresolver.FieldNode;
import io.github.kubyk01.domain.analyzer.reflection.ReflectInfo;
import io.github.kubyk01.domain.ir.BasicBlock;
import io.github.kubyk01.domain.ir.CondBranchTerminator;
import io.github.kubyk01.domain.ir.Constant;
import io.github.kubyk01.domain.ir.Function;
import io.github.kubyk01.domain.ir.IndirectBranchTerminator;
import io.github.kubyk01.domain.ir.Instruction;
import io.github.kubyk01.domain.ir.LookupSwitchTerminator;
import io.github.kubyk01.domain.ir.Module;
import io.github.kubyk01.domain.ir.Opcode;
import io.github.kubyk01.domain.ir.Parameter;
import io.github.kubyk01.domain.ir.ReturnTerminator;
import io.github.kubyk01.domain.ir.TableSwitchTerminator;
import io.github.kubyk01.domain.ir.Temporary;
import io.github.kubyk01.domain.ir.Terminator;
import io.github.kubyk01.domain.ir.ThrowTerminator;
import io.github.kubyk01.domain.ir.Type;
import io.github.kubyk01.domain.ir.Value;
import io.github.kubyk01.util.LlvmUtil;
import org.objectweb.asm.Opcodes;

import java.util.ArrayDeque;
import java.util.ArrayList;
import java.util.Collections;
import java.util.HashMap;
import java.util.HashSet;
import java.util.IdentityHashMap;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Map;
import java.util.Set;

public final class BoxedFieldUnboxer {

    static final String FLAG_SUFFIX = "$jnf";
    static final String VALUE_SUFFIX = "$jnv";
    private static final String HELPER_PREFIX = "__jnv_unbox_";
    static final String REQUIRE_FLAG = "__jnative_require_box_flag";
    static final String NONNULL_FLAG = "__jnative_nonnull_flag";

    private record Box(String cls, String desc, Type prim, String valueOf, String unbox) {}

    private static final Map<String, Box> BOXES = Map.of(
        "Ljava/lang/Long;", new Box("java/lang/Long", "J", Type.LONG,
            "java/lang/Long.valueOf(J)Ljava/lang/Long;", "java/lang/Long.longValue()J"),
        "Ljava/lang/Integer;", new Box("java/lang/Integer", "I", Type.INT,
            "java/lang/Integer.valueOf(I)Ljava/lang/Integer;", "java/lang/Integer.intValue()I"),
        "Ljava/lang/Short;", new Box("java/lang/Short", "S", Type.SHORT,
            "java/lang/Short.valueOf(S)Ljava/lang/Short;", "java/lang/Short.shortValue()S"),
        "Ljava/lang/Byte;", new Box("java/lang/Byte", "B", Type.BYTE,
            "java/lang/Byte.valueOf(B)Ljava/lang/Byte;", "java/lang/Byte.byteValue()B"),
        "Ljava/lang/Character;", new Box("java/lang/Character", "C", Type.CHAR,
            "java/lang/Character.valueOf(C)Ljava/lang/Character;", "java/lang/Character.charValue()C"),
        "Ljava/lang/Boolean;", new Box("java/lang/Boolean", "Z", Type.BOOLEAN,
            "java/lang/Boolean.valueOf(Z)Ljava/lang/Boolean;", "java/lang/Boolean.booleanValue()Z"),
        "Ljava/lang/Double;", new Box("java/lang/Double", "D", Type.DOUBLE,
            "java/lang/Double.valueOf(D)Ljava/lang/Double;", "java/lang/Double.doubleValue()D"),
        "Ljava/lang/Float;", new Box("java/lang/Float", "F", Type.FLOAT,
            "java/lang/Float.valueOf(F)Ljava/lang/Float;", "java/lang/Float.floatValue()F"));

    private record Site(Function function, BasicBlock block, Instruction inst) {}

    private final Module module;
    private final DependencyResolver resolver;
    private final ReflectInfo reflectInfo;
    private final Map<String, Function> helpers = new HashMap<>();

    private BoxedFieldUnboxer(Module module, DependencyResolver resolver, ReflectInfo reflectInfo) {
        this.module = module;
        this.resolver = resolver;
        this.reflectInfo = reflectInfo;
    }

    static boolean isPureHelper(String callee) {
        return callee != null && (callee.startsWith(HELPER_PREFIX) || callee.equals(NONNULL_FLAG) || callee.equals(REQUIRE_FLAG));
    }

    public static int apply(Module module, DependencyResolver resolver, ReflectInfo reflectInfo) {
        return new BoxedFieldUnboxer(module, resolver, reflectInfo).run();
    }

    private int run() {
        if (reflectInfo == null || !reflectInfo.isTargetsKnown()) return 0;
        List<Function> functions = new ArrayList<>();
        for (Function f : module.getFunctions()) {
            if (f.getEntryBlock() != null) functions.add(f);
        }
        Map<String, Box> candidates = new LinkedHashMap<>();
        Map<String, List<Site>> gets = new HashMap<>();
        Map<String, List<Site>> puts = new HashMap<>();
        Set<String> rejected = new HashSet<>();
        List<Type> rawBases = new ArrayList<>();
        Map<String, Set<String>> reflectedNames = new HashMap<>();
        for (Function f : functions) {
            for (BasicBlock block : f.getBlocks()) {
                for (Instruction inst : block.getInstructions()) {
                    Opcode op = inst.getOpcode();
                    if (op == Opcode.GET_FIELD || op == Opcode.PUT_FIELD) {
                        List<Value> ops = inst.getOperands();
                        if (ops.size() < 2) continue;
                        if (!(ops.get(1) instanceof Constant c) || !c.getType().isReference() || c.getValue() == null) {
                            rawBases.add(ops.getFirst().getType());
                            continue;
                        }
                        String key = c.getValue().toString();
                        (op == Opcode.GET_FIELD ? gets : puts).computeIfAbsent(key, k -> new ArrayList<>())
                            .add(new Site(f, block, inst));
                        if (!candidates.containsKey(key) && !rejected.contains(key)) {
                            Box box = candidateBox(key);
                            if (box == null) rejected.add(key);
                            else candidates.put(key, box);
                        }
                    } else if (isCall(op) || op == Opcode.INVOKEDYNAMIC) {
                        String callee = LlvmUtil.extractCalleeName(inst);
                        if (findsAnyField(f, inst, callee)) return 0;
                        boolean reflective = callee == null || callee.contains("Field") || callee.contains("VarHandle")
                            || callee.contains("Updater") || callee.contains("Offset");
                        if (!reflective) continue;
                        Set<String> classes = new HashSet<>();
                        for (Value v : inst.getOperands()) {
                            if (v instanceof Constant k && k.getType().isReference()
                                    && "java/lang/Class".equals(k.getType().getClassName())
                                    && k.getValue() instanceof String cls) classes.add(cls);
                        }
                        if (classes.isEmpty()) classes.add("*");
                        for (Value v : inst.getOperands()) {
                            if (v instanceof Constant k && k.getValue() instanceof String s
                                    && !"java/lang/Class".equals(k.getType().getClassName())) {
                                reflectedNames.computeIfAbsent(s, x -> new HashSet<>()).addAll(classes);
                            }
                        }
                    }
                }
            }
        }
        candidates.keySet().removeIf(key -> {
            String owner = key.substring(0, key.lastIndexOf('.'));
            String name = key.substring(key.lastIndexOf('.') + 1);
            for (String cls : reflectedNames.getOrDefault(name, Set.of())) {
                if ("*".equals(cls) || isSubclass(cls, owner)) return true;
            }
            for (Type base : rawBases) {
                if (base == null || !base.isReference() || base.isUnknown() || base.getClassName() == null) return true;
                String b = base.getClassName();
                if (isSubclass(owner, b) || isSubclass(b, owner)) return true;
            }
            return false;
        });
        Map<Function, Uses> uses = new IdentityHashMap<>();
        for (boolean changed = true; changed && !candidates.isEmpty(); ) {
            changed = false;
            for (var it = candidates.entrySet().iterator(); it.hasNext(); ) {
                var e = it.next();
                boolean ok = true;
                for (Site s : gets.getOrDefault(e.getKey(), List.of())) {
                    Uses u = uses.computeIfAbsent(s.function(), Uses::new);
                    if (!readOk(s.inst(), e.getValue(), candidates, u)) {
                        ok = false;
                        break;
                    }
                }
                if (!ok) {
                    it.remove();
                    changed = true;
                }
            }
        }
        if (candidates.isEmpty()) return 0;
        Map<Function, Map<Integer, String>> paramStores = constructorParamStores(functions, candidates);
        for (Map.Entry<String, Box> e : candidates.entrySet()) addFields(e.getKey(), e.getValue());
        Map<Value, Value[]> unboxed = new IdentityHashMap<>();
        Set<Function> touched = Collections.newSetFromMap(new IdentityHashMap<>());
        for (Map.Entry<String, Box> e : candidates.entrySet()) {
            for (Site s : gets.getOrDefault(e.getKey(), List.of())) {
                rewriteGet(s, e.getKey(), e.getValue(), unboxed);
                touched.add(s.function());
            }
        }
        Set<Instruction> boxCalls = Collections.newSetFromMap(new IdentityHashMap<>());
        for (Map.Entry<String, Box> e : candidates.entrySet()) {
            for (Site s : puts.getOrDefault(e.getKey(), List.of())) {
                rewritePut(s, e.getKey(), e.getValue(), unboxed, boxCalls);
                touched.add(s.function());
            }
        }
        if (!paramStores.isEmpty()) {
            for (Function f : functions) {
                if (rewriteConstructorCalls(f, paramStores, candidates, boxCalls)) touched.add(f);
            }
        }
        for (Function f : touched) removeDeadBoxCalls(f, boxCalls);
        System.out.println("BoxedFieldUnboxer: " + paramStores.size() + " constructor(s) take unboxed arguments at call sites");
        System.out.println("BoxedFieldUnboxer: " + candidates.size() + " boxed field(s) unboxed "
            + new ArrayList<>(candidates.keySet()).subList(0, Math.min(20, candidates.size())));
        return candidates.size();
    }

    private Box candidateBox(String key) {
        int dot = key.lastIndexOf('.');
        if (dot <= 0) return null;
        String owner = key.substring(0, dot);
        String name = key.substring(dot + 1);
        if (LlvmUtil.isSystemClassName(owner)) return null;
        ClassNode node = resolver.getClassNode(owner);
        if (node == null || node.isExternal() || node.getFields() == null) return null;
        FieldNode field = null;
        for (FieldNode f : node.getFields()) if (f.getName().equals(name)) field = f;
        if (field == null) return null;
        if ((field.getAccess() & (Opcodes.ACC_STATIC | Opcodes.ACC_VOLATILE)) != 0) return null;
        Box box = BOXES.get(field.getDescriptor());
        if (box == null) return null;
        if (reflectInfo.getTargetedFields().contains(key)) return null;
        if (implementsSerializable(owner)) return null;
        for (FieldNode f : node.getFields()) {
            if (f.getName().equals(name + FLAG_SUFFIX) || f.getName().equals(name + VALUE_SUFFIX)) return null;
        }
        return box;
    }

    private boolean implementsSerializable(String cls) {
        ArrayDeque<String> work = new ArrayDeque<>();
        Set<String> seen = new HashSet<>();
        work.add(cls);
        while (!work.isEmpty()) {
            String c = work.poll();
            if (!seen.add(c)) continue;
            if ("java/io/Serializable".equals(c)) return true;
            ClassNode n = resolver.getClassNode(c);
            if (n == null) continue;
            if (n.getSuperName() != null) work.add(n.getSuperName());
            if (n.getInterfaces() != null) work.addAll(n.getInterfaces());
        }
        return false;
    }

    private boolean isSubclass(String cls, String ancestor) {
        Set<String> seen = new HashSet<>();
        for (String c = cls; c != null && seen.add(c); ) {
            if (c.equals(ancestor)) return true;
            ClassNode n = resolver.getClassNode(c);
            c = n == null ? null : n.getSuperName();
        }
        return false;
    }

    private static final class Uses {
        final Map<Value, List<Instruction>> byValue = new IdentityHashMap<>();
        final Set<Value> inTerminators = Collections.newSetFromMap(new IdentityHashMap<>());

        Uses(Function f) {
            for (BasicBlock block : f.getBlocks()) {
                for (Instruction inst : block.getInstructions()) {
                    for (Value v : inst.getOperands()) {
                        if (v instanceof Temporary) byValue.computeIfAbsent(v, k -> new ArrayList<>()).add(inst);
                    }
                }
                for (Value v : terminatorValues(block.getTerminator())) {
                    if (v != null) inTerminators.add(v);
                }
            }
        }
    }

    private boolean readOk(Instruction get, Box box, Map<String, Box> candidates, Uses uses) {
        Temporary r = get.getResult();
        if (r == null) return true;
        if (uses.inTerminators.contains(r)) return false;
        for (Instruction x : uses.byValue.getOrDefault(r, List.of())) {
            List<Value> ops = x.getOperands();
            switch (x.getOpcode()) {
                case EQ, NE -> {
                    if (ops.size() != 2) return false;
                    Value other = ops.get(0) == r ? ops.get(1) : ops.get(0);
                    if (other == r || !isNull(other)) return false;
                }
                case VIRTUAL_CALL, SPECIAL_CALL, INTERFACE_CALL -> {
                    if (!box.unbox().equals(LlvmUtil.extractCalleeName(x)) || ops.getFirst() != r) return false;
                    for (int i = 1; i < ops.size(); i++) if (ops.get(i) == r) return false;
                }
                case PUT_FIELD -> {
                    if (ops.size() < 3 || ops.get(2) != r || ops.getFirst() == r) return false;
                    if (!(ops.get(1) instanceof Constant c) || c.getValue() == null) return false;
                    Box target = candidates.get(c.getValue().toString());
                    if (target == null || !target.cls().equals(box.cls())) return false;
                }
                default -> {
                    return false;
                }
            }
        }
        return true;
    }

    private void addFields(String key, Box box) {
        int dot = key.lastIndexOf('.');
        String owner = key.substring(0, dot);
        String name = key.substring(dot + 1);
        ClassNode node = resolver.getClassNode(owner);
        List<FieldNode> fields = new ArrayList<>(node.getFields());
        for (FieldNode f : fields) if (f.getName().equals(name)) f.setUnboxed(true);
        fields.add(FieldNode.builder().name(name + FLAG_SUFFIX).descriptor("I").type(Type.INT)
            .access(Opcodes.ACC_PRIVATE | Opcodes.ACC_SYNTHETIC).owner(owner).build());
        fields.add(FieldNode.builder().name(name + VALUE_SUFFIX).descriptor(box.desc()).type(box.prim())
            .access(Opcodes.ACC_PRIVATE | Opcodes.ACC_SYNTHETIC).owner(owner).build());
        node.setFields(fields);
    }

    private static Instruction fieldGet(BasicBlock block, Value base, String key, Type type) {
        Instruction get = new Instruction(Opcode.GET_FIELD);
        get.addOperand(base);
        get.addOperand(new Constant(Type.reference(key), key));
        Temporary t = new Temporary(type);
        get.setResult(t);
        t.setDefiningInstruction(get);
        get.setParent(block);
        return get;
    }

    private static Instruction fieldPut(BasicBlock block, Value base, String key, Value value) {
        Instruction put = new Instruction(Opcode.PUT_FIELD);
        put.addOperand(base);
        put.addOperand(new Constant(Type.reference(key), key));
        put.addOperand(value);
        put.setParent(block);
        return put;
    }

    private static Instruction staticCall(BasicBlock block, String callee, Type result, Value... args) {
        Instruction call = new Instruction(Opcode.STATIC_CALL);
        call.addOperand(new Constant(Type.reference(callee), callee));
        for (Value a : args) call.addOperand(a);
        if (result != null) {
            Temporary t = new Temporary(result);
            call.setResult(t);
            t.setDefiningInstruction(call);
        }
        call.setParent(block);
        return call;
    }

    private void rewriteGet(Site s, String key, Box box, Map<Value, Value[]> unboxed) {
        Instruction get = s.inst();
        Temporary r = get.getResult();
        List<Instruction> insts = s.block().getInstructions();
        int idx = insts.indexOf(get);
        Value base = get.getOperands().getFirst();
        Instruction flag = fieldGet(s.block(), base, key + FLAG_SUFFIX, Type.INT);
        Instruction value = fieldGet(s.block(), base, key + VALUE_SUFFIX, box.prim());
        insts.set(idx, flag);
        insts.add(idx + 1, value);
        if (r == null) return;
        Value tf = flag.getResult();
        Value tv = value.getResult();
        unboxed.put(r, new Value[]{tf, tv});
        Function f = s.function();
        for (BasicBlock block : f.getBlocks()) {
            List<Instruction> list = block.getInstructions();
            for (int i = 0; i < list.size(); i++) {
                Instruction x = list.get(i);
                List<Value> ops = x.getOperands();
                if (!ops.contains(r)) continue;
                switch (x.getOpcode()) {
                    case EQ, NE -> {
                        ops.replaceAll(value1 -> value1 == r ? tf : new Constant(Type.INT, 0));
                    }
                    case VIRTUAL_CALL, SPECIAL_CALL, INTERFACE_CALL -> {
                        Temporary res = x.getResult();
                        list.set(i, staticCall(block, REQUIRE_FLAG, null, tf));
                        if (res != null) replaceAllUses(f, res, tv);
                    }
                    default -> { }
                }
            }
        }
    }

    private void rewritePut(Site s, String key, Box box, Map<Value, Value[]> unboxed, Set<Instruction> boxCalls) {
        Instruction put = s.inst();
        List<Instruction> insts = s.block().getInstructions();
        int idx = insts.indexOf(put);
        if (idx < 0) return;
        Value base = put.getOperands().getFirst();
        Value v = put.getOperands().get(2);
        List<Instruction> out = new ArrayList<>();
        Value flag;
        Value value;
        Value[] copied = unboxed.get(v);
        if (isNull(v)) {
            flag = new Constant(Type.INT, 0);
            value = zero(box.prim());
        } else if (copied != null) {
            flag = copied[0];
            value = copied[1];
        } else if (v instanceof Temporary t && t.getDefiningInstruction() != null
                && t.getDefiningInstruction().getOpcode() == Opcode.STATIC_CALL
                && box.valueOf().equals(LlvmUtil.extractCalleeName(t.getDefiningInstruction()))
                && t.getDefiningInstruction().getOperands().size() == 2) {
            flag = new Constant(Type.INT, 1);
            value = t.getDefiningInstruction().getOperands().get(1);
            boxCalls.add(t.getDefiningInstruction());
        } else {
            Instruction nn = staticCall(s.block(), NONNULL_FLAG, Type.INT, v);
            Instruction un = staticCall(s.block(), helperFor(box).getName(), box.prim(), v);
            out.add(nn);
            out.add(un);
            flag = nn.getResult();
            value = un.getResult();
        }
        out.add(fieldPut(s.block(), base, key + FLAG_SUFFIX, flag));
        out.add(fieldPut(s.block(), base, key + VALUE_SUFFIX, value));
        insts.remove(idx);
        insts.addAll(idx, out);
    }

    private Map<Function, Map<Integer, String>> constructorParamStores(List<Function> functions, Map<String, Box> candidates) {
        Map<Function, Map<Integer, String>> out = new IdentityHashMap<>();
        for (Function g : functions) {
            String cls = g.getOwnerClass();
            if (cls == null || g.getParameters().isEmpty() || !isConstructor(g, cls)) continue;
            Value self = g.getParameters().getFirst();
            boolean plain = true;
            Set<String> read = new HashSet<>();
            Map<Value, Integer> useCount = new IdentityHashMap<>();
            for (BasicBlock block : g.getBlocks()) {
                for (Instruction x : block.getInstructions()) {
                    Opcode op = x.getOpcode();
                    if (isCall(op) || op == Opcode.INVOKEDYNAMIC) {
                        String callee = LlvmUtil.extractCalleeName(x);
                        boolean allowed = op == Opcode.SPECIAL_CALL && "java/lang/Object.<init>()V".equals(callee);
                        if (!allowed && !isPureHelper(callee)) plain = false;
                    }
                    if (op == Opcode.GET_FIELD && x.getOperands().size() >= 2 && x.getOperands().get(1) instanceof Constant c
                            && c.getValue() != null) read.add(c.getValue().toString());
                    for (Value v : x.getOperands()) if (v instanceof Parameter) useCount.merge(v, 1, Integer::sum);
                }
                for (Value v : terminatorValues(block.getTerminator())) {
                    if (v instanceof Parameter) useCount.merge(v, 2, Integer::sum);
                }
            }
            if (!plain) continue;
            Map<Integer, String> stores = new HashMap<>();
            for (BasicBlock block : g.getBlocks()) {
                for (Instruction x : block.getInstructions()) {
                    List<Value> ops = x.getOperands();
                    if (x.getOpcode() != Opcode.PUT_FIELD || ops.size() < 3 || ops.getFirst() != self) continue;
                    if (!(ops.get(2) instanceof Parameter p) || p == self || useCount.getOrDefault(p, 0) != 1) continue;
                    if (!(ops.get(1) instanceof Constant c) || c.getValue() == null) continue;
                    String key = c.getValue().toString();
                    if (!candidates.containsKey(key) || !key.startsWith(cls + ".")) continue;
                    if (read.contains(key) || read.contains(key + FLAG_SUFFIX) || read.contains(key + VALUE_SUFFIX)) continue;
                    stores.put(p.getOrdinal(), key);
                }
            }
            if (!stores.isEmpty()) out.put(g, stores);
        }
        return out;
    }

    private boolean isConstructor(Function f, String cls) {
        ClassNode node = resolver.getClassNode(cls);
        if (node == null || node.getMethods() == null) return false;
        for (var m : node.getMethods()) {
            if ("<init>".equals(m.getName())
                    && f.getName().equals(io.github.kubyk01.application.service.codegen.llvm.LlvmRuntime
                        .mangleMethod(cls, "<init>", m.getDescriptor()))) return true;
        }
        return false;
    }

    private boolean rewriteConstructorCalls(Function f, Map<Function, Map<Integer, String>> paramStores,
                                            Map<String, Box> candidates, Set<Instruction> boxCalls) {
        boolean changed = false;
        for (BasicBlock block : f.getBlocks()) {
            List<Instruction> insts = block.getInstructions();
            for (int i = 0; i < insts.size(); i++) {
                Instruction x = insts.get(i);
                if (x.getOpcode() != Opcode.SPECIAL_CALL) continue;
                String callee = LlvmUtil.extractCalleeName(x);
                if (callee == null) continue;
                Function g = module.getFunction(io.github.kubyk01.application.service.codegen.llvm.LlvmRuntime.mangleCallable(callee));
                Map<Integer, String> stores = g == null ? null : paramStores.get(g);
                if (stores == null) continue;
                List<Value> ops = x.getOperands();
                Value receiver = ops.getFirst();
                List<Instruction> after = new ArrayList<>();
                for (Map.Entry<Integer, String> e : stores.entrySet()) {
                    int at = e.getKey() + 1;
                    if (at >= ops.size()) continue;
                    Value a = ops.get(at);
                    Box box = candidates.get(e.getValue());
                    if (!(a instanceof Temporary t) || t.getDefiningInstruction() == null
                            || t.getDefiningInstruction().getOpcode() != Opcode.STATIC_CALL
                            || !box.valueOf().equals(LlvmUtil.extractCalleeName(t.getDefiningInstruction()))
                            || t.getDefiningInstruction().getOperands().size() != 2) continue;
                    ops.set(at, new Constant(Type.NULL, null));
                    after.add(fieldPut(block, receiver, e.getValue() + FLAG_SUFFIX, new Constant(Type.INT, 1)));
                    after.add(fieldPut(block, receiver, e.getValue() + VALUE_SUFFIX, t.getDefiningInstruction().getOperands().get(1)));
                    boxCalls.add(t.getDefiningInstruction());
                }
                if (after.isEmpty()) continue;
                insts.addAll(i + 1, after);
                i += after.size();
                changed = true;
            }
        }
        return changed;
    }

    private void removeDeadBoxCalls(Function f, Set<Instruction> boxCalls) {
        Uses uses = new Uses(f);
        for (BasicBlock block : f.getBlocks()) {
            block.getInstructions().removeIf(x -> boxCalls.contains(x) && x.getResult() != null
                && uses.byValue.getOrDefault(x.getResult(), List.of()).isEmpty()
                && !uses.inTerminators.contains(x.getResult()));
        }
    }

    private Function helperFor(Box box) {
        return helpers.computeIfAbsent(box.desc(), d -> {
            String name = HELPER_PREFIX + d;
            Function existing = module.getFunction(name);
            if (existing != null) return existing;
            Function func = new Function(name, box.prim());
            Parameter p = new Parameter(Type.reference(box.cls()), 0);
            func.addParameter(p);
            BasicBlock entry = new BasicBlock(name + "_entry");
            BasicBlock load = new BasicBlock(name + "_load");
            BasicBlock none = new BasicBlock(name + "_null");
            func.addBlock(entry);
            func.addBlock(load);
            func.addBlock(none);
            func.setEntryBlock(entry);
            Instruction isNull = new Instruction(Opcode.EQ);
            isNull.addOperand(p);
            isNull.addOperand(new Constant(Type.NULL, null));
            Temporary c = new Temporary(Type.BOOLEAN);
            isNull.setResult(c);
            c.setDefiningInstruction(isNull);
            isNull.setParent(entry);
            entry.addInstruction(isNull);
            entry.setTerminator(new CondBranchTerminator(c, none, load));
            entry.addSuccessor(none);
            entry.addSuccessor(load);
            Instruction read = fieldGet(load, p, box.cls() + ".value", box.prim());
            load.addInstruction(read);
            load.setTerminator(new ReturnTerminator(read.getResult()));
            none.setTerminator(new ReturnTerminator(zero(box.prim())));
            module.addFunction(func);
            return func;
        });
    }

    private static Constant zero(Type t) {
        if (t == Type.LONG) return new Constant(Type.LONG, 0L);
        if (t == Type.DOUBLE) return new Constant(Type.DOUBLE, 0.0);
        if (t == Type.FLOAT) return new Constant(Type.FLOAT, 0.0f);
        return new Constant(Type.INT, 0);
    }

    /** Code outside the JDK that asks a class for all its fields, or for one whose name is not known here, could use every field. */
    private static boolean findsAnyField(Function f, Instruction call, String callee) {
        if (callee == null || !callee.startsWith("java/lang/Class.get") || f.getOwnerClass() == null
                || LlvmUtil.isSystemClassName(f.getOwnerClass())) return false;
        String method = callee.substring("java/lang/Class.".length());
        if (method.startsWith("getDeclaredFields(") || method.startsWith("getFields(")) return true;
        return (method.startsWith("getDeclaredField(") || method.startsWith("getField("))
            && call.getOperands().stream().noneMatch(v -> v instanceof Constant k && k.getValue() instanceof String
                && !k.getValue().equals(callee) && !"java/lang/Class".equals(k.getType().getClassName()));
    }

    private static boolean isCall(Opcode op) {
        return op == Opcode.CALL || op == Opcode.VIRTUAL_CALL || op == Opcode.INTERFACE_CALL
            || op == Opcode.STATIC_CALL || op == Opcode.SPECIAL_CALL;
    }

    private static boolean isNull(Value v) {
        return v instanceof Constant c && c.getValue() == null;
    }

    private static List<Value> terminatorValues(Terminator t) {
        List<Value> out = new ArrayList<>(1);
        if (t instanceof ReturnTerminator r) out.add(r.getValue());
        else if (t instanceof ThrowTerminator th) out.add(th.getException());
        else if (t instanceof CondBranchTerminator c) out.add(c.getCondition());
        else if (t instanceof LookupSwitchTerminator l) out.add(l.getKey());
        else if (t instanceof TableSwitchTerminator ts) out.add(ts.getKey());
        else if (t instanceof IndirectBranchTerminator ib) out.add(ib.getTargetBlock());
        return out;
    }

    static void replaceAllUses(Function f, Value old, Value replacement) {
        for (BasicBlock block : f.getBlocks()) {
            for (Instruction inst : block.getInstructions()) {
                List<Value> ops = inst.getOperands();
                for (int i = 0; i < ops.size(); i++) if (ops.get(i) == old) ops.set(i, replacement);
            }
            Terminator t = block.getTerminator();
            if (t instanceof ReturnTerminator r && r.getValue() == old) r.setValue(replacement);
            else if (t instanceof ThrowTerminator th && th.getException() == old) th.setException(replacement);
            else if (t instanceof CondBranchTerminator c && c.getCondition() == old) c.setCondition(replacement);
            else if (t instanceof LookupSwitchTerminator l && l.getKey() == old) l.setKey(replacement);
            else if (t instanceof TableSwitchTerminator ts && ts.getKey() == old) ts.setKey(replacement);
            else if (t instanceof IndirectBranchTerminator ib && ib.getTargetBlock() == old) ib.setTargetBlock(replacement);
        }
    }
}
