package io.github.kubyk01.domain.analyzer.lifetime.strategies;

public final class OwnershipIslandLifetimeStrategy implements GraphLifetimeStrategies {
    @Override
    public int priority() {
        return 70;
    }

    @Override
    public Policy analyze(Site site) {
        if (site.kind() == Kind.ISLAND_MEMBER) {
            // The parent has no outward alias or reference reads. Keep every counted store.
            for (var use : site.uses()) {
                if (use.isRcWeak()) return Policy.KEEP;
                switch (use.getOpcode()) {
                    case SPECIAL_CALL, GET_FIELD, PUT_FIELD, ARRAYLENGTH, ALOAD -> {}
                    case ASTORE -> { if (!use.isRcStore()) return Policy.KEEP; }
                    default -> { return Policy.KEEP; }
                }
            }
            return Policy.RC_ONLY;
        }
        // A single private owner cannot be reached from its children. Keep child RC intact.
        if (site.kind() != Kind.HOLDER || site.owner().startsWith("io/netty/")
                || site.owner().startsWith("reactor/core/publisher/")) return Policy.KEEP;
        return site.privateFieldsOnly() ? Policy.RC_ONLY : Policy.KEEP;
    }
}
