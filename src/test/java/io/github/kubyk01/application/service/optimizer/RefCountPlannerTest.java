package io.github.kubyk01.application.service.optimizer;

import io.github.kubyk01.application.service.analyzer.dependencyresolver.DependencyResolver;
import io.github.kubyk01.domain.analyzer.aliasanalysis.AliasAnalysisResult;
import io.github.kubyk01.domain.analyzer.aliasanalysis.PointsToGraph;
import io.github.kubyk01.domain.ir.*;
import java.util.Map;
import org.junit.jupiter.api.Test;
import static org.junit.jupiter.api.Assertions.*;

class RefCountPlannerTest {
    private final Type type = Type.reference("example/Item");
    private final Parameter parameter = new Parameter(type, 0);
    private final Function method = new Function("identity", type);
    private final BasicBlock block = new BasicBlock("entry");

    private Instruction add(Opcode op, Value source) {
        Instruction inst = new Instruction(op);
        if (source != null) inst.addOperand(source);
        inst.setLocalIndex(1);
        if (op != Opcode.STORE) {
            Temporary result = new Temporary(type);
            inst.setResult(result);
            result.setDefiningInstruction(inst);
        }
        block.addInstruction(inst);
        return inst;
    }

    private void plan(Value result) {
        method.addParameter(parameter);
        method.addBlock(block);
        method.setEntryBlock(block);
        block.setTerminator(new ReturnTerminator(result));
        var aliases = new AliasAnalysisResult(new PointsToGraph(), Map.of());
        new RefCountPlanner(null, new DependencyResolver(), aliases, null, null, null, null, null)
                .markFunctionStores(method);
    }

    @Test
    void parameterThroughLocalAndCastNeedsNoAdditionalRoot() {
        add(Opcode.STORE, parameter);
        var load = add(Opcode.LOAD, null);
        var cast = add(Opcode.CHECKCAST, load.getResult());
        plan(cast.getResult());
        assertEquals(0, method.getRcHolds());
    }

    @Test
    void overwrittenLocalDoesNotInheritParameterProtection() {
        add(Opcode.STORE, parameter);
        var incoming = add(Opcode.LOAD, null);
        // Slot 0 is the caller-held parameter; use a non-argument slot so the load needs its own hold.
        incoming.setLocalIndex(2);
        add(Opcode.STORE, incoming.getResult());
        var load = add(Opcode.LOAD, null);
        plan(load.getResult());
        assertTrue(incoming.getRcHold() >= 0);
        assertEquals(1, method.getRcHolds());
    }
}
