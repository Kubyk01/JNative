package io.github.kubyk01.application.service.analyzer;

import io.github.kubyk01.domain.ir.*;
import org.junit.jupiter.api.Test;

import static org.junit.jupiter.api.Assertions.*;

class LeafInliningTest {
    @Test
    void getterCanInlineButPublicationCannot() {
        Type type = Type.reference("example/Owner");
        var fn = new Function("getter", Type.INT);
        var self = new Parameter(type, 0);
        fn.addParameter(self);
        var block = new BasicBlock("entry");
        fn.addBlock(block);
        fn.setEntryBlock(block);
        var read = new Instruction(Opcode.GET_FIELD).addOperand(self)
                .addOperand(new Constant(type, "example/Owner.value"));
        var value = new Temporary(Type.INT);
        read.setResult(value);
        value.setDefiningInstruction(read);
        block.addInstruction(read);
        block.setTerminator(new ReturnTerminator(value));
        assertTrue(Analyzer.inlineableLeaf(fn));
        block.addInstruction(new Instruction(Opcode.PUT_STATIC)
                .addOperand(new Constant(type, "example/Owner.shared")).addOperand(self));
        assertFalse(Analyzer.inlineableLeaf(fn));
    }
}
