package io.github.kubyk01.domain.analyzer.lifetime.strategies;

import io.github.kubyk01.domain.analyzer.Discoverable;
import io.github.kubyk01.domain.ir.Instruction;
import io.github.kubyk01.domain.ir.Opcode;

import java.util.List;

/** Final IR pass. Strategies inspect receiver uses after alias and unwind checks. */
@Discoverable
public interface GraphLifetimeStrategies {
    enum Kind { ARRAY, LIST, ITERATOR, HOLDER, ISLAND_MEMBER }
    enum Policy { KEEP, RC_ONLY, FRAME_ARRAY, FRAME_LIST, LOCAL_ITERATOR }

    record Site(Kind kind, String owner, List<Instruction> uses) {
        public Site {
            uses = List.copyOf(uses);
        }

        public boolean privateFieldsOnly() {
            if (kind != Kind.HOLDER || uses.isEmpty()) return false;
            for (Instruction use : uses) {
                if (use.isRcWeak()) return false;
                if (use.getOpcode() != Opcode.GET_FIELD && use.getOpcode() != Opcode.PUT_FIELD
                        && use.getOpcode() != Opcode.SPECIAL_CALL) return false;
            }
            return true;
        }

        public boolean constructedOnce() {
            return uses.stream().filter(i -> i.getOpcode() == Opcode.SPECIAL_CALL).count() == 1;
        }
    }

    int priority();

    /** KEEP defers to the next proof. If all defer, the original graph policy stays in place. */
    Policy analyze(Site site);
}
