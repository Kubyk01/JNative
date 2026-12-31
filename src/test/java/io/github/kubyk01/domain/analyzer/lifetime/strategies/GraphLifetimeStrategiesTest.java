package io.github.kubyk01.domain.analyzer.lifetime.strategies;

import io.github.kubyk01.domain.analyzer.lifetime.strategies.GraphLifetimeStrategies.Kind;
import io.github.kubyk01.domain.analyzer.lifetime.strategies.GraphLifetimeStrategies.Policy;
import io.github.kubyk01.domain.analyzer.lifetime.strategies.GraphLifetimeStrategies.Site;
import io.github.kubyk01.domain.ir.Instruction;
import io.github.kubyk01.domain.ir.Opcode;
import io.github.kubyk01.util.StrategyScanner;
import org.junit.jupiter.api.Test;

import java.util.List;

import static org.junit.jupiter.api.Assertions.*;

class GraphLifetimeStrategiesTest {
    @Test
    void discoversBuiltinsInPriorityOrder() {
        var strategies = StrategyScanner.scan(GraphLifetimeStrategies.class, GraphLifetimeStrategies::priority);
        var builtins = List.of(ContainerOwnershipLifetimeStrategy.class, BorrowedIteratorLifetimeStrategy.class,
                LexicalRegionLifetimeStrategy.class, ImmutableConstructionLifetimeStrategy.class,
                SubscriptionOwnershipLifetimeStrategy.class, PoolOwnershipLifetimeStrategy.class,
                OwnershipIslandLifetimeStrategy.class);
        assertEquals(builtins, strategies.stream().map(Object::getClass).filter(builtins::contains).toList());
    }

    @Test
    void callbacksAndPoolTransfersKeepTheGraph() {
        var init = new Instruction(Opcode.SPECIAL_CALL);
        var write = new Instruction(Opcode.PUT_FIELD);
        for (String owner : List.of("reactor/core/publisher/Subscriber", "io/netty/buffer/Entry")) {
            GraphLifetimeStrategies strategy = owner.startsWith("reactor/")
                    ? new SubscriptionOwnershipLifetimeStrategy() : new PoolOwnershipLifetimeStrategy();
            var local = new Site(Kind.HOLDER, owner, List.of(init, write));
            assertEquals(Policy.RC_ONLY, strategy.analyze(local));
            assertEquals(Policy.KEEP, new ImmutableConstructionLifetimeStrategy().analyze(local));
            for (Opcode escape : List.of(Opcode.INTERFACE_CALL, Opcode.VIRTUAL_CALL, Opcode.PUT_STATIC)) {
                var published = new Site(Kind.HOLDER, owner, List.of(init, write, new Instruction(escape)));
                assertEquals(Policy.KEEP, strategy.analyze(published));
                assertEquals(Policy.KEEP, new OwnershipIslandLifetimeStrategy().analyze(published));
            }
        }
    }

    @Test
    void weakFieldsCannotJustifyRemovingGraphTracking() {
        var weak = new Instruction(Opcode.PUT_FIELD);
        weak.setRcWeak(true);
        var site = new Site(Kind.HOLDER, "example/Owner", List.of(weak));
        assertEquals(Policy.KEEP, new OwnershipIslandLifetimeStrategy().analyze(site));
    }
}
