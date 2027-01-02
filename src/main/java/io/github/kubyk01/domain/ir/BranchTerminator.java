package io.github.kubyk01.domain.ir;

import lombok.Getter;
import lombok.Setter;

import java.util.List;

@Getter
public class BranchTerminator extends Terminator {
    private final BasicBlock target;

    /** What the optimizer may know about the loop that this jump closes. */
    public enum Loop {
        /** No round touches an element that another round writes. */
        SEPARATE,
        /** The same, and it is so short that it would be unrolled before anything can be vectorized. */
        SEPARATE_SHORT
    }

    @Setter
    private Loop loop;

    public BranchTerminator(BasicBlock target) {
        this.target = target;
    }

    @Override
    public List<BasicBlock> getTargets() {
        List<BasicBlock> t = targets;
        if (t == null) targets = t = List.of(target);
        return t;
    }

    @Getter(lombok.AccessLevel.NONE)
    private List<BasicBlock> targets;

    @Override
    public String toString() {
        return "BRANCH " + target.getLabel();
    }
}
