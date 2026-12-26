package io.github.kubyk01.application.service.codegen.llvm.speculative_optimisation;

import io.github.kubyk01.domain.ir.*;
import org.junit.jupiter.api.Test;

import static org.junit.jupiter.api.Assertions.*;

class SpeculativeOptimizationTest {
    private static final String SIGNATURE = "define i32 @fn_test(i32 %param_0, double %param_1) {\n";
    private static final String BODY = SIGNATURE + "entry:\n  ret i32 %param_0\n}\n";
    private final Function method = new Function("fn_test", Type.INT);
    private final BasicBlock block = new BasicBlock("entry");

    SpeculativeOptimizationTest() {
        var first = new Parameter(Type.INT, 0);
        method.addParameter(first);
        method.addParameter(new Parameter(Type.DOUBLE, 1));
        method.addBlock(block);
        method.setEntryBlock(block);
        block.setTerminator(new ReturnTerminator(first));
    }

    private void addWork() {
        Value v = method.getParameters().getFirst();
        for (int i = 0; i < 12; i++) {
            var op = new Instruction(Opcode.ADD);
            op.addOperand(v);
            op.addOperand(new Constant(Type.INT, 1));
            var result = new Temporary(Type.INT);
            op.setResult(result);
            result.setDefiningInstruction(op);
            block.addInstruction(op);
            v = result;
        }
        block.setTerminator(new ReturnTerminator(v));
    }

    @Test
    void cheapMethodsKeepTheirOriginalBody() {
        assertSame(BODY, SpeculativeOptimization.emit(method, SIGNATURE, BODY));
    }

    @Test
    void comparesEveryArgumentByBitsAndPreservesBaseline() {
        addWork();
        String ir = SpeculativeOptimization.emit(method, SIGNATURE, BODY);
        assertTrue(ir.contains("internal thread_local global i8 0"));
        assertTrue(ir.contains("icmp eq i32 %param_0, %old0"));
        assertTrue(ir.contains("bitcast double %param_1 to i64"));
        assertTrue(ir.contains("%same1 = and i1 %same0, %eq1"));
        assertTrue(ir.contains("%hit = and i1 %valid, %same1"));
        assertTrue(ir.contains("br i1 %hit, label %cached, label %uncommon.trap"));
        assertTrue(ir.contains("store i8 %remaining"));
        assertTrue(ir.contains("%next = select i1 %valid, i8 %cost, i8 4"));
        assertTrue(ir.contains("%credit = select i1 %full, i8 8, i8 %reward"));
        assertTrue(ir.contains("%fresh = call i32 @__jn_spec.fn_test.body(i32 %param_0, double %param_1)"));
        assertTrue(ir.endsWith(BODY.substring(SIGNATURE.length())));
    }

    @Test
    void rejectsRuntimeCallsAndHeapReads() {
        addWork();
        String lowered = BODY.replace("  ret", "  call void @helper()\n  ret");
        assertSame(lowered, SpeculativeOptimization.emit(method, SIGNATURE, lowered));
        block.addInstruction(new Instruction(Opcode.GET_STATIC));
        assertSame(BODY, SpeculativeOptimization.emit(method, SIGNATURE, BODY));
    }

    @Test
    void neverRetainsObjectArguments() {
        addWork();
        addWork();
        method.addParameter(new Parameter(Type.reference("example/Item"), 3));
        assertSame(BODY, SpeculativeOptimization.emit(method, SIGNATURE, BODY));
    }
}
