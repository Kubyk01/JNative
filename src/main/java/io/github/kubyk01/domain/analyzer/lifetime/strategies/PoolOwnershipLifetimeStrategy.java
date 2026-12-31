package io.github.kubyk01.domain.analyzer.lifetime.strategies;

public final class PoolOwnershipLifetimeStrategy implements GraphLifetimeStrategies {
    @Override
    public int priority() {
        return 60;
    }

    @Override
    public Policy analyze(Site site) {
        // Only fresh private instances qualify. Checkout, release and queue transfers escape.
        if (site.kind() != Kind.HOLDER || !site.owner().startsWith("io/netty/")) return Policy.KEEP;
        return site.privateFieldsOnly() && site.constructedOnce() ? Policy.RC_ONLY : Policy.KEEP;
    }
}
