package io.github.kubyk01.domain.analyzer.lifetime.strategies;

import static io.github.kubyk01.util.LlvmUtil.extractCalleeName;

public final class LexicalRegionLifetimeStrategy implements GraphLifetimeStrategies {
    @Override
    public int priority() {
        return 30;
    }

    @Override
    public Policy analyze(Site site) {
        if (site.kind() != Kind.ARRAY || site.uses().isEmpty()) return Policy.KEEP;
        for (var use : site.uses()) {
            switch (use.getOpcode()) {
                case ALOAD, ARRAYLENGTH -> {}
                case ASTORE -> { if (!use.isRcStore()) return Policy.KEEP; }
                case STATIC_CALL -> {
                    if (!"java/lang/System.arraycopy(Ljava/lang/Object;ILjava/lang/Object;II)V"
                            .equals(extractCalleeName(use))) return Policy.KEEP;
                }
                default -> { return Policy.KEEP; }
            }
        }
        return "java/lang/Object".equals(site.owner()) ? Policy.FRAME_ARRAY : Policy.RC_ONLY;
    }
}
