package io.github.kubyk01.application.service.optimizer;

import io.github.kubyk01.application.service.analyzer.dependencyresolver.DependencyResolver;
import io.github.kubyk01.application.service.analyzer.ssa.DominatorTree;
import io.github.kubyk01.domain.analyzer.dependencyresolver.ClassNode;
import io.github.kubyk01.domain.analyzer.dependencyresolver.FieldNode;
import io.github.kubyk01.domain.ir.BasicBlock;
import io.github.kubyk01.domain.ir.Constant;
import io.github.kubyk01.domain.ir.Function;
import io.github.kubyk01.domain.ir.Instruction;
import io.github.kubyk01.domain.ir.Opcode;
import io.github.kubyk01.domain.ir.Temporary;
import io.github.kubyk01.domain.ir.Type;
import io.github.kubyk01.domain.ir.Value;
import io.github.kubyk01.util.LlvmUtil;
import org.objectweb.asm.Opcodes;

import java.util.ArrayList;
import java.util.Collections;
import java.util.HashMap;
import java.util.IdentityHashMap;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Map;
import java.util.Set;

/**
 * Objects with final fields that never leave a method become the values of these fields, also where a variable holds
 * one object or another. The constructor has to be part of the method already (see {@link SmallMethodInliner}).
 */
final class ValueObjects {

    private static final int MOST_FIELDS = 8;

    private final DependencyResolver resolver;
    private final Function f;
    /** The values that hold such an object: what NEW made, and PHIs of these. */
    private final Map<Value, String> objects = new LinkedHashMap<>();
    private final Map<Value, Map<String, Instruction>> stores = new IdentityHashMap<>();
    private final Map<Value, Map<String, Value>> fields = new IdentityHashMap<>();
    private final Map<Value, Value> present = new IdentityHashMap<>();
    private final Map<BasicBlock, List<Instruction>> made = new LinkedHashMap<>();

    private ValueObjects(DependencyResolver resolver, Function f) {
        this.resolver = resolver;
        this.f = f;
    }

    /** The fields of a class whose objects this can replace, or null. */
    static List<FieldNode> fields(DependencyResolver resolver, String name) {
        ClassNode c = name == null || name.startsWith("[") || LlvmUtil.isSystemClassName(name) ? null : resolver.getClassNode(name);
        if (c == null || c.isExternal() || !"java/lang/Object".equals(c.getSuperName()) || c.getFields() == null
                || c.getMethods().stream().anyMatch(m -> m.getName().equals("finalize"))) return null;
        List<FieldNode> out = new ArrayList<>();
        for (FieldNode field : c.getFields()) {
            if ((field.getAccess() & Opcodes.ACC_STATIC) != 0) continue;
            if ((field.getAccess() & Opcodes.ACC_FINAL) == 0) return null;
            out.add(field);
        }
        return out.isEmpty() || out.size() > MOST_FIELDS ? null : out;
    }

    /** @param classes names of the classes to look at, which have {@link #fields} */
    static int replace(DependencyResolver resolver, Function f, Set<String> classes) {
        return new ValueObjects(resolver, f).run(classes);
    }

    private int run(Set<String> classes) {
        find(classes);
        if (objects.isEmpty()) return 0;
        DominatorTree dominators = new DominatorTree(f);
        Map<Instruction, Integer> places = new IdentityHashMap<>();
        for (BasicBlock b : f.getBlocks()) for (Instruction x : b.getInstructions()) places.put(x, places.size());
        do {
            while (removeUnsuitable()) { }
        } while (objects.entrySet().removeIf(e -> definition(e.getKey()).getOpcode() == Opcode.NEW && !complete(e.getKey(), e.getValue(), dominators, places)));
        if (objects.isEmpty()) return 0;
        rewrite(dominators, places);
        return (int) objects.keySet().stream().filter(v -> definition(v).getOpcode() == Opcode.NEW).count();
    }

    private static Instruction definition(Value v) {
        return v instanceof Temporary t ? t.getDefiningInstruction() : null;
    }

    private void find(Set<String> classes) {
        List<Instruction> phis = new ArrayList<>();
        for (BasicBlock b : f.getBlocks()) {
            for (Instruction x : b.getInstructions()) {
                if (x.getResult() == null) continue;
                if (x.getOpcode() == Opcode.PHI) phis.add(x);
                if (x.getOpcode() != Opcode.NEW || !x.getResult().getType().isReference()) continue;
                String name = x.getResult().getType().getClassName();
                if (classes.contains(name) && canStart(name)) objects.put(x.getResult(), name);
            }
        }
        for (boolean changed = true; changed; ) {
            changed = false;
            for (Instruction phi : phis) {
                if (objects.containsKey(phi.getResult())) continue;
                for (Value v : phi.getOperands()) {
                    String name = objects.get(v);
                    if (name == null) continue;
                    objects.put(phi.getResult(), name);
                    changed = true;
                    break;
                }
            }
        }
    }

    /** Without the object something else has to start its class; the read of a static field does. */
    private boolean canStart(String name) {
        return starts(name) || starter(name) != null;
    }

    private boolean starts(String name) {
        return name.equals(f.getOwnerClass()) || resolver.getClassNode(name).getMethods().stream().noneMatch(m -> m.getName().equals("<clinit>"));
    }

    private FieldNode starter(String name) {
        for (FieldNode field : resolver.getClassNode(name).getFields()) {
            if ((field.getAccess() & Opcodes.ACC_STATIC) != 0) return field;
        }
        return null;
    }

    private static String field(Instruction x) {
        return x.getOperands().size() > 1 && x.getOperands().get(1) instanceof Constant c && c.getValue() != null ? c.getValue().toString() : "";
    }

    private boolean removeUnsuitable() {
        int before = objects.size();
        stores.clear();
        for (BasicBlock b : f.getBlocks()) {
            for (Instruction x : b.getInstructions()) {
                List<Value> operands = x.getOperands();
                if (x.getOpcode() == Opcode.PHI) {
                    String name = objects.get(x.getResult());
                    boolean all = name != null && operands.stream().allMatch(v -> IrEdits.isNull(v) || name.equals(objects.get(v)));
                    if (all) continue;
                    if (name != null) objects.remove(x.getResult());
                    operands.forEach(objects::remove);
                    continue;
                }
                for (int i = 0; i < operands.size(); i++) {
                    Value v = operands.get(i);
                    String name = objects.get(v);
                    if (name != null && !allowed(x, i, v, name)) objects.remove(v);
                }
            }
            IrEdits.operands(b.getTerminator()).forEach(objects::remove);
        }
        return objects.size() != before;
    }

    private boolean allowed(Instruction x, int operand, Value v, String name) {
        return switch (x.getOpcode()) {
            case GET_FIELD -> operand == 0 && field(x).startsWith(name + ".");
            case PUT_FIELD -> operand == 0 && field(x).startsWith(name + ".") && definition(v).getOpcode() == Opcode.NEW
                && stores.computeIfAbsent(v, k -> new HashMap<>()).put(field(x), x) == null;
            case EQ, NE -> IrEdits.isNull(x.getOperands().get(1 - operand));
            case SPECIAL_CALL -> operand == 0 && "java/lang/Object.<init>()V".equals(LlvmUtil.extractCalleeName(x));
            case STATIC_CALL -> operand == 1 && BoxedFieldUnboxer.NONNULL_FLAG.equals(LlvmUtil.extractCalleeName(x));
            default -> false;
        };
    }

    /** True if each field gets its value once, before the object is used in any other way. */
    private boolean complete(Value v, String name, DominatorTree dominators, Map<Instruction, Integer> places) {
        Map<String, Instruction> by = stores.getOrDefault(v, Map.of());
        if (by.size() != fields(resolver, name).size()) return false;
        for (BasicBlock b : f.getBlocks()) {
            for (Instruction x : b.getInstructions()) {
                for (int i = 0; i < x.getOperands().size(); i++) {
                    if (x.getOperands().get(i) != v) continue;
                    if (x.getOpcode() == Opcode.PHI) {
                        BasicBlock from = b.getPredecessors().get(i);
                        for (Instruction store : by.values()) if (!dominators.dominates(store.getParent(), from)) return false;
                    } else if (x.getOpcode() == Opcode.GET_FIELD) {
                        for (Instruction store : by.values()) if (!before(store, x, dominators, places)) return false;
                    }
                }
            }
        }
        return true;
    }

    private static boolean before(Instruction a, Instruction b, DominatorTree dominators, Map<Instruction, Integer> places) {
        return a.getParent() == b.getParent() ? places.get(a) < places.get(b) : dominators.dominates(a.getParent(), b.getParent());
    }

    private void rewrite(DominatorTree dominators, Map<Instruction, Integer> places) {
        Map<Value, Value> by = new HashMap<>();
        Map<String, List<Instruction>> started = new HashMap<>();
        for (BasicBlock b : f.getBlocks()) {
            List<Instruction> out = new ArrayList<>();
            for (Instruction x : b.getInstructions()) {
                Value first = x.getOperands().isEmpty() ? null : x.getOperands().getFirst();
                switch (x.getOpcode()) {
                    case NEW -> {
                        String name = objects.get(x.getResult());
                        if (name == null) {
                            out.add(x);
                        } else if (!starts(name) && started.computeIfAbsent(name, k -> new ArrayList<>()).stream().noneMatch(s -> before(s, x, dominators, places))) {
                            started.get(name).add(x);
                            FieldNode field = starter(name);
                            String key = name + "." + field.getName();
                            Instruction get = IrEdits.make(Opcode.GET_STATIC, new Constant(Type.reference(key), key));
                            get.setParent(b);
                            IrEdits.define(get, new Temporary(field.getType()));
                            out.add(get);
                        }
                    }
                    case PHI -> {
                        if (!objects.containsKey(x.getResult())) out.add(x);
                    }
                    case GET_FIELD -> {
                        if (!objects.containsKey(first)) {
                            out.add(x);
                            continue;
                        }
                        require(b, out, first);
                        if (x.getResult() != null) by.put(x.getResult(), value(first, field(x), x.getResult().getType()));
                    }
                    case PUT_FIELD, SPECIAL_CALL -> {
                        if (!objects.containsKey(first)) out.add(x);
                    }
                    case EQ, NE -> {
                        for (int i = 0; i < 2; i++) {
                            if (!objects.containsKey(x.getOperands().get(i))) continue;
                            x.getOperands().set(i, present(x.getOperands().get(i)));
                            x.getOperands().set(1 - i, new Constant(Type.INT, 0));
                            break;
                        }
                        out.add(x);
                    }
                    case STATIC_CALL -> {
                        if (x.getOperands().size() < 2 || !objects.containsKey(x.getOperands().get(1))) out.add(x);
                        else by.put(x.getResult(), present(x.getOperands().get(1)));
                    }
                    default -> out.add(x);
                }
            }
            b.getInstructions().clear();
            b.getInstructions().addAll(out);
        }
        made.forEach((b, phis) -> b.getInstructions().addAll(0, phis));
        IrEdits.replaceUses(f, by);
        for (BasicBlock b : f.getBlocks()) {
            b.getInstructions().removeIf(x -> x.getOpcode() == Opcode.STATIC_CALL && BoxedFieldUnboxer.REQUIRE_FLAG.equals(LlvmUtil.extractCalleeName(x))
                && x.getOperands().get(1) instanceof Constant c && Integer.valueOf(1).equals(c.getValue()));
        }
    }

    private void require(BasicBlock b, List<Instruction> out, Value object) {
        Value is = present(object);
        if (is instanceof Constant) return;
        Instruction x = IrEdits.call(BoxedFieldUnboxer.REQUIRE_FLAG, is);
        x.setParent(b);
        out.add(x);
    }

    /** 1 if the variable holds an object, 0 if it is null. */
    private Value present(Value v) {
        if (IrEdits.isNull(v)) return new Constant(Type.INT, 0);
        Instruction x = definition(v);
        if (x.getOpcode() == Opcode.NEW || always(v, Collections.newSetFromMap(new IdentityHashMap<>()))) return new Constant(Type.INT, 1);
        Value known = present.get(v);
        if (known != null) return known;
        Instruction phi = phi(x, Type.INT);
        present.put(v, phi.getResult());
        for (Value o : x.getOperands()) phi.addOperand(present(o));
        return phi.getResult();
    }

    private static boolean always(Value v, Set<Value> seen) {
        if (IrEdits.isNull(v)) return false;
        Instruction x = definition(v);
        return x.getOpcode() == Opcode.NEW || !seen.add(v) || x.getOperands().stream().allMatch(o -> always(o, seen));
    }

    private Instruction phi(Instruction like, Type type) {
        Instruction phi = new Instruction(Opcode.PHI);
        phi.setParent(like.getParent());
        IrEdits.define(phi, new Temporary(type));
        made.computeIfAbsent(like.getParent(), b -> new ArrayList<>()).add(phi);
        return phi;
    }

    private Value value(Value v, String field, Type type) {
        if (IrEdits.isNull(v)) return zero(type);
        Instruction x = definition(v);
        if (x.getOpcode() == Opcode.NEW) return stores.get(v).get(field).getOperands().get(2);
        Map<String, Value> known = fields.computeIfAbsent(v, k -> new HashMap<>());
        if (known.containsKey(field)) return known.get(field);
        Instruction phi = phi(x, type);
        known.put(field, phi.getResult());
        for (Value o : x.getOperands()) phi.addOperand(value(o, field, type));
        return phi.getResult();
    }

    private static Constant zero(Type t) {
        if (t == Type.LONG) return new Constant(t, 0L);
        if (t == Type.DOUBLE) return new Constant(t, 0.0);
        if (t == Type.FLOAT) return new Constant(t, 0.0f);
        return t.isPrimitive() ? new Constant(t, 0) : new Constant(Type.NULL, null);
    }
}
