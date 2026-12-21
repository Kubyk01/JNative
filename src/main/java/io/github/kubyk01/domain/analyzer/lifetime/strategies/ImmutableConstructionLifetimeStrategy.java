package io.github.kubyk01.domain.analyzer.lifetime.strategies;

import io.github.kubyk01.domain.ir.Opcode;

public final class ImmutableConstructionLifetimeStrategy implements GraphLifetimeStrategies {
    @Override
    public int priority() {
        return 40;
    }

    @Override
    public Policy analyze(Site site) {
        if (!site.privateFieldsOnly() || !site.constructedOnce()) return Policy.KEEP;
        for (var use : site.uses()) if (use.getOpcode() == Opcode.PUT_FIELD) return Policy.KEEP;
        return Policy.RC_ONLY;
    }
}
