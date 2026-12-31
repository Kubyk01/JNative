package io.github.kubyk01.domain.ir;

import lombok.Getter;
import lombok.Setter;

import java.util.ArrayList;
import java.util.List;
import java.util.Set;

@Getter
public class Function {
    private final String name;
    private final Type returnType;
    private final List<Parameter> parameters = new ArrayList<>();
    private final List<BasicBlock> blocks = new ArrayList<>();
    @Setter
    private BasicBlock entryBlock;
    @Setter
    private Module module;
    @Setter
    private List<TryCatchRange> tryCatchRanges = new ArrayList<>();

    /**
     * Internal class name that owns this function, or null for synthetic
     * functions (main, shutdown, lambda adaptors). Drives per-class .ll
     * file partitioning in LlvmGenerator.
     */
    @Setter
    private String ownerClass;

    @Setter
    private int rcHolds;

    /** Whether the method looks for a waiting safepoint at its start, and the blocks that do so in every turn of a loop. */
    @Setter
    private boolean polling;
    /** The method does so in the build that records a profile. */
    @Setter
    private boolean pollingRecorded;
    @Setter
    private Set<BasicBlock> pollingBlocks = Set.of();

    /**
     * True when this function is an external JNI native that must be
     * invoked through the JNI calling convention: a thread-local
     * {@code JNIEnv*} is passed as the first operand, followed (for a
     * static method) by the {@code jclass} mirror. Set by
     * {@code BytecodeToIr} when the declaring class ships no JNative C
     * implementation and the symbol is resolved from the platform's
     * native shared objects at link time.
     */
    @Setter
    private boolean jniNative;

    /**
     * True when the JNI native is {@code static}, so the emitter knows to
     * prepend the {@code jclass} mirror after the {@code JNIEnv*}. Paired
     * with {@link #jniNative}.
     */
    @Setter
    private boolean staticJniNative;

    @Setter
    private String jniMethodName;

    @Setter
    private String jniDescriptor;

    public Function(String name, Type returnType) {
        this.name = name;
        this.returnType = returnType;
    }

    public void addParameter(Parameter p) {
        parameters.add(p);
    }

    public void addBlock(BasicBlock block) {
        blocks.add(block);
        block.setFunction(this);
    }

    @Override
    public String toString() {
        StringBuilder sb = new StringBuilder();
        sb.append("function ").append(name).append("(");
        for (int i = 0; i < parameters.size(); i++) {
            if (i > 0) sb.append(", ");
            sb.append(parameters.get(i));
        }
        sb.append(") -> ").append(returnType).append(" {\n");
        for (BasicBlock bb : blocks) {
            sb.append(bb);
        }
        sb.append("}\n");
        return sb.toString();
    }
}
