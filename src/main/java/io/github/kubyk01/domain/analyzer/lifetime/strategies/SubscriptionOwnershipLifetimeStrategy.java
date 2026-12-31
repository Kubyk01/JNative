package io.github.kubyk01.domain.analyzer.lifetime.strategies;

public final class SubscriptionOwnershipLifetimeStrategy implements GraphLifetimeStrategies {
    @Override
    public int priority() {
        return 50;
    }

    @Override
    public Policy analyze(Site site) {
        // A subscriber passed to subscribe, request, cancel or a callback fails confinement.
        if (site.kind() != Kind.HOLDER || !site.owner().startsWith("reactor/core/publisher/"))
            return Policy.KEEP;
        return site.privateFieldsOnly() && site.constructedOnce() ? Policy.RC_ONLY : Policy.KEEP;
    }
}
