package io.github.kubyk01.domain.ir;

import org.objectweb.asm.Label;

import java.util.List;

public class TryCatchRange {
    public final Label start;
    public final Label end;
    public final Label handler;
    public final String type;
    /** Labels of the blocks that begin at {@link #start}, {@link #end} and {@link #handler}. */
    public final String startBlock;
    public final String endBlock;
    public final String handlerBlock;
    public List<BasicBlock> body;

    public TryCatchRange(Label start, Label end, Label handler, String type,
                         String startBlock, String endBlock, String handlerBlock) {
        this.start = start;
        this.end = end;
        this.handler = handler;
        this.type = type;
        this.startBlock = startBlock;
        this.endBlock = endBlock;
        this.handlerBlock = handlerBlock;
    }
}
