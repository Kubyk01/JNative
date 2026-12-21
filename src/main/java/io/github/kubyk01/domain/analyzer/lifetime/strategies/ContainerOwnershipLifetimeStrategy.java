package io.github.kubyk01.domain.analyzer.lifetime.strategies;

import io.github.kubyk01.domain.ir.Instruction;
import io.github.kubyk01.domain.ir.Opcode;

import static io.github.kubyk01.util.LlvmUtil.extractCalleeName;

public final class ContainerOwnershipLifetimeStrategy implements GraphLifetimeStrategies {
    @Override
    public int priority() {
        return 10;
    }

    @Override
    public Policy analyze(Site site) {
        if (site.kind() != Kind.LIST || site.uses().isEmpty()) return Policy.KEEP;
        for (Instruction use : site.uses()) if (!privateListCall(use)) return Policy.KEEP;
        return Policy.FRAME_LIST;
    }

    private static boolean privateListCall(Instruction use) {
        String name = extractCalleeName(use);
        if (name == null || use.isPolymorphicSignature()) return false;
        if (use.getOpcode() == Opcode.SPECIAL_CALL)
            return name.equals("java/util/ArrayList.<init>()V") || name.equals("java/util/ArrayList.<init>(I)V")
                    || name.equals("java/util/ArrayList.<init>(Ljava/util/Collection;)V");
        if (use.getOpcode() != Opcode.VIRTUAL_CALL && use.getOpcode() != Opcode.INTERFACE_CALL) return false;
        if (!name.startsWith("java/util/ArrayList.") && !name.startsWith("java/util/List.")
                && !name.startsWith("java/util/Collection.")) return false;
        return switch (name.substring(name.indexOf('.') + 1)) {
            case "size()I", "isEmpty()Z", "clear()V", "get(I)Ljava/lang/Object;",
                 "set(ILjava/lang/Object;)Ljava/lang/Object;", "add(Ljava/lang/Object;)Z",
                 "add(ILjava/lang/Object;)V", "remove(I)Ljava/lang/Object;", "toArray()[Ljava/lang/Object;",
                 "toArray([Ljava/lang/Object;)[Ljava/lang/Object;", "addAll(Ljava/util/Collection;)Z",
                 "addAll(ILjava/util/Collection;)Z", "ensureCapacity(I)V", "trimToSize()V" -> true;
            default -> false;
        };
    }
}
