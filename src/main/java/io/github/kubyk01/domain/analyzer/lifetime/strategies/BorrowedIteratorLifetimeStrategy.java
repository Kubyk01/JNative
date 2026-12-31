package io.github.kubyk01.domain.analyzer.lifetime.strategies;

import io.github.kubyk01.domain.ir.Instruction;
import io.github.kubyk01.domain.ir.Opcode;

import static io.github.kubyk01.util.LlvmUtil.extractCalleeName;

public final class BorrowedIteratorLifetimeStrategy implements GraphLifetimeStrategies {
    @Override
    public int priority() {
        return 20;
    }

    @Override
    public Policy analyze(Site site) {
        if (site.kind() != Kind.ITERATOR || site.uses().isEmpty()) return Policy.KEEP;
        for (Instruction use : site.uses()) {
            if (use.getOpcode() != Opcode.INTERFACE_CALL || use.isPolymorphicSignature()
                    || use.getOperands().size() != 2) return Policy.KEEP;
            String name = extractCalleeName(use);
            if (!"java/util/Iterator.hasNext()Z".equals(name)
                    && !"java/util/Iterator.next()Ljava/lang/Object;".equals(name)) return Policy.KEEP;
        }
        return Policy.LOCAL_ITERATOR;
    }
}
