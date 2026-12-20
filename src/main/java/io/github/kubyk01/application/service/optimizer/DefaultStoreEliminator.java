package io.github.kubyk01.application.service.optimizer;

import io.github.kubyk01.application.service.analyzer.dependencyresolver.DependencyResolver;
import io.github.kubyk01.application.service.codegen.llvm.LlvmRuntime;
import io.github.kubyk01.domain.analyzer.dependencyresolver.ClassNode;
import io.github.kubyk01.domain.analyzer.dependencyresolver.MethodNode;
import io.github.kubyk01.domain.ir.BasicBlock;
import io.github.kubyk01.domain.ir.Constant;
import io.github.kubyk01.domain.ir.Function;
import io.github.kubyk01.domain.ir.Instruction;
import io.github.kubyk01.domain.ir.Module;
import io.github.kubyk01.domain.ir.Value;
import io.github.kubyk01.util.LlvmUtil;

import java.util.HashSet;
import java.util.List;
import java.util.Set;

public final class DefaultStoreEliminator {

    private DefaultStoreEliminator() {}

    public static int apply(Module module, DependencyResolver resolver) {
        int removed = 0;
        for (Function f : module.getFunctions()) {
            if (f.getEntryBlock() == null || f.getParameters().isEmpty()) continue;
            String cls = f.getOwnerClass();
            if (cls == null || !isConstructor(f, cls, resolver)) continue;
            removed += eliminate(f, cls);
        }
        System.out.println("DefaultStoreEliminator: " + removed + " constructor default store(s) removed");
        return removed;
    }

    private static boolean isConstructor(Function f, String cls, DependencyResolver resolver) {
        ClassNode node = resolver.getClassNode(cls);
        if (node == null || node.getMethods() == null) return false;
        for (MethodNode m : node.getMethods()) {
            if ("<init>".equals(m.getName()) && f.getName().equals(LlvmRuntime.mangleMethod(cls, "<init>", m.getDescriptor()))) {
                return true;
            }
        }
        return false;
    }

    private static int eliminate(Function f, String cls) {
        Value self = f.getParameters().getFirst();
        BasicBlock entry = f.getEntryBlock();
        List<Instruction> insts = entry.getInstructions();
        Set<String> stored = new HashSet<>();
        int removed = 0;
        for (int i = 0; i < insts.size(); i++) {
            Instruction x = insts.get(i);
            List<Value> ops = x.getOperands();
            switch (x.getOpcode()) {
                case SPECIAL_CALL -> {
                    if (!"java/lang/Object.<init>()V".equals(LlvmUtil.extractCalleeName(x))) return removed;
                }
                case PUT_FIELD -> {
                    if (ops.size() < 3 || !(ops.get(1) instanceof Constant c) || !c.getType().isReference()
                            || c.getValue() == null) return removed;
                    if (ops.get(2) == self) return removed;
                    String key = c.getValue().toString();
                    boolean own = ops.getFirst() == self && key.startsWith(cls + ".")
                        && key.indexOf('.', cls.length() + 1) < 0;
                    if (own && !stored.contains(key) && isDefault(ops.get(2))) {
                        insts.remove(i);
                        i--;
                        removed++;
                        continue;
                    }
                    stored.add(key);
                }
                case GET_FIELD -> { }
                case STATIC_CALL -> {
                    if (!BoxedFieldUnboxer.isPureHelper(LlvmUtil.extractCalleeName(x))) return removed;
                    for (int k = 1; k < ops.size(); k++) if (ops.get(k) == self) return removed;
                }
                case CALL, VIRTUAL_CALL, INTERFACE_CALL, INVOKEDYNAMIC, MONITOR_ENTER, MONITOR_EXIT,
                     PUT_STATIC, ASTORE, STORE -> {
                    return removed;
                }
                default -> {
                    for (Value v : ops) if (v == self) return removed;
                }
            }
        }
        return removed;
    }

    private static boolean isDefault(Value v) {
        if (!(v instanceof Constant c)) return false;
        Object o = c.getValue();
        return switch (o) {
            case null -> true;
            case Integer n -> n == 0;
            case Long n -> n == 0L;
            case Short n -> n == 0;
            case Byte n -> n == 0;
            case Character n -> n == 0;
            case Boolean b -> !b;
            case Float n -> Float.floatToRawIntBits(n) == 0;
            case Double n -> Double.doubleToRawLongBits(n) == 0L;
            default -> false;
        };
    }
}
