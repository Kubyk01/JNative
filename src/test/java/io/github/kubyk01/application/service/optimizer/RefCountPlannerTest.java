package io.github.kubyk01.application.service.optimizer;

import io.github.kubyk01.application.service.analyzer.dependencyresolver.DependencyResolver;
import io.github.kubyk01.application.service.codegen.llvm.LlvmRuntime;
import io.github.kubyk01.domain.analyzer.aliasanalysis.AliasAnalysisResult;
import io.github.kubyk01.domain.analyzer.aliasanalysis.AllocationSite;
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
    void everyExitMustReturnTheSameUntouchedArgument() {
        method.addParameter(parameter);
        method.addBlock(block);
        method.setEntryBlock(block);
        var other = new BasicBlock("other");
        method.addBlock(other);
        var load = add(Opcode.LOAD, null);
        load.setLocalIndex(0);
        block.setTerminator(new ReturnTerminator(load.getResult()));
        other.setTerminator(new ReturnTerminator(parameter));
        assertEquals(0, RefCountPlanner.commonReturnedParameter(method));
        other.setTerminator(new ReturnTerminator(new Constant(type, null)));
        assertEquals(-1, RefCountPlanner.commonReturnedParameter(method));
        other.setTerminator(new ReturnTerminator(parameter));
        add(Opcode.STORE, new Constant(type, null)).setLocalIndex(0);
        assertEquals(-1, RefCountPlanner.commonReturnedParameter(method));
    }

    @Test
    void publishingReceiverDisqualifiesPrivateConstructor() {
        var module = new io.github.kubyk01.domain.ir.Module();
        String name = "example/Item.<init>()V";
        var ctor = new Function(LlvmRuntime.mangleCallable(name), Type.VOID);
        ctor.addParameter(parameter);
        ctor.addBlock(block);
        ctor.setEntryBlock(block);
        module.addFunction(ctor);
        block.addInstruction(new Instruction(Opcode.SPECIAL_CALL).addOperand(parameter)
                .addOperand(new Constant(type, "java/lang/Object.<init>()V")));
        block.setTerminator(new ReturnTerminator(null));
        assertTrue(ScalarReplacer.privateConstructor(module, name));
        block.addInstruction(new Instruction(Opcode.PUT_STATIC).addOperand(new Constant(type, "example/Item.shared"))
                .addOperand(parameter));
        assertFalse(ScalarReplacer.privateConstructor(module, name));
    }

    @Test
    void parameterCopySurvivesOnlyUniqueIncomingEdge() {
        method.addParameter(parameter);
        method.addBlock(block);
        method.setEntryBlock(block);
        add(Opcode.STORE, parameter);
        var next = new BasicBlock("next");
        method.addBlock(next);
        block.setTerminator(new BranchTerminator(next));
        var load = new Instruction(Opcode.LOAD);
        load.setLocalIndex(1);
        var result = new Temporary(type);
        load.setResult(result);
        result.setDefiningInstruction(load);
        next.addInstruction(load);
        next.setTerminator(new ReturnTerminator(result));
        var aliases = new AliasAnalysisResult(new PointsToGraph(), Map.of());
        var planner = new RefCountPlanner(null, new DependencyResolver(), aliases, null, null, null, null, null);
        planner.markFunctionStores(method);
        assertEquals(-1, load.getRcHold());
        var other = new BasicBlock("other");
        method.addBlock(other);
        other.setTerminator(new BranchTerminator(next));
        planner.markFunctionStores(method);
        assertTrue(load.getRcHold() >= 0);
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

    @Test
    void onlyProvenEmptyArrayCaptureCanDropCycleTracking() {
        var graph = new PointsToGraph();
        var planner = new RefCountPlanner(null, new DependencyResolver(), new AliasAnalysisResult(graph, Map.of()),
                null, null, null, null, null);
        var array = add(Opcode.NEW_ARRAY, new Constant(Type.INT, 0));
        array.getResult().setType(Type.array(type));
        var site = AllocationSite.of("testEmptyCapture", 0, "[Lexample/Item;", Type.array(type));
        graph.putAllocationSite(site, array.getResult());
        var cast = add(Opcode.CHECKCAST, array.getResult());
        graph.add(cast.getResult(), site);
        assertTrue(planner.closedCapture(cast.getResult()));
        graph.add(parameter, site);
        assertFalse(planner.closedCapture(parameter));
        graph.add(cast.getResult(), AllocationSite.UNKNOWN);
        assertFalse(planner.closedCapture(cast.getResult()));
    }

    @Test
    void nestedPrivateStorageKeepsCountsButSkipsGraphOnlyWhileConfined() {
        var module = new io.github.kubyk01.domain.ir.Module();
        module.addFunction(method);
        method.addParameter(parameter);
        method.addBlock(block);
        method.setEntryBlock(block);
        var child = add(Opcode.NEW_ARRAY, new Constant(Type.INT, 1));
        child.addOperand(new Constant(type, "example/Item"));
        child.getResult().setType(Type.array(type));
        var parent = add(Opcode.NEW_ARRAY, new Constant(Type.INT, 1));
        parent.addOperand(new Constant(type, "[Lexample/Item;"));
        parent.getResult().setType(Type.array(child.getResult().getType()));
        parent.setRcManagedArray(true);
        child.setRcManagedArray(true);
        child.setRcHold(0);
        parent.setRcHold(1);
        method.setRcHolds(2);
        var link = new Instruction(Opcode.ASTORE).addOperand(parent.getResult())
                .addOperand(new Constant(Type.INT, 0)).addOperand(child.getResult());
        link.setRcStore(true);
        block.addInstruction(link);
        block.setTerminator(new ReturnTerminator(parameter));
        var publish = new Instruction(Opcode.PUT_STATIC).addOperand(new Constant(type, "example/Item.shared"))
                .addOperand(parent.getResult());
        block.addInstruction(publish);
        parent.setRcCyclic(true);
        child.setRcCyclic(true);
        ScalarReplacer.planFrameAllocations(module, null);
        assertTrue(parent.isRcCyclic());
        assertTrue(child.isRcCyclic());
        block.getInstructions().remove(publish);
        ScalarReplacer.planFrameAllocations(module, null);
        assertFalse(parent.isRcCyclic());
        assertFalse(child.isRcCyclic());
        assertTrue(link.isRcStore());
        assertEquals(0, child.getRcHold());
        assertFalse(child.isStackAllocated());
    }

    @Test
    void typedArrayKeepsItsHeapRootAndTracksCyclesIfPublished() {
        var module = new io.github.kubyk01.domain.ir.Module();
        module.addFunction(method);
        method.addParameter(parameter);
        method.addBlock(block);
        method.setEntryBlock(block);
        var array = add(Opcode.NEW_ARRAY, new Constant(Type.INT, 1));
        array.addOperand(new Constant(type, "example/Item"));
        array.getResult().setType(Type.array(type));
        array.setRcManagedArray(true);
        array.setRcCyclic(true);
        array.setRcHold(0);
        method.setRcHolds(1);
        var store = new Instruction(Opcode.ASTORE).addOperand(array.getResult())
                .addOperand(new Constant(Type.INT, 0)).addOperand(parameter);
        store.setRcStore(true);
        block.addInstruction(store);
        block.setTerminator(new ReturnTerminator(parameter));
        ScalarReplacer.planFrameAllocations(module, null, java.util.List.of());
        assertTrue(array.isRcCyclic());
        assertEquals(0, array.getRcHold());
        ScalarReplacer.planFrameAllocations(module, null);
        assertFalse(array.isRcCyclic());
        assertFalse(array.isStackAllocated());
        assertEquals(0, array.getRcHold());
        array.setRcCyclic(true);
        block.addInstruction(new Instruction(Opcode.STATIC_CALL).addOperand(array.getResult()));
        ScalarReplacer.planFrameAllocations(module, null);
        assertTrue(array.isRcCyclic());
    }

    @Test
    void onlyDisjointTemporaryHoldsShareSlots() {
        var first = add(Opcode.STATIC_CALL, null);
        var overlap = add(Opcode.STATIC_CALL, null);
        add(Opcode.INSTANCEOF, first.getResult());
        var later = add(Opcode.STATIC_CALL, null);
        var returned = add(Opcode.STATIC_CALL, null);
        method.addBlock(block);
        method.setEntryBlock(block);
        block.setTerminator(new ReturnTerminator(returned.getResult()));
        first.setRcHold(0);
        overlap.setRcHold(1);
        later.setRcHold(2);
        returned.setRcHold(3);
        method.setRcHolds(4);
        ScalarReplacer.reuseTemporaryHolds(method);
        assertEquals(3, method.getRcHolds());
        assertEquals(first.getRcHold(), later.getRcHold());
        assertNotEquals(first.getRcHold(), overlap.getRcHold());
        assertNotEquals(later.getRcHold(), returned.getRcHold());
    }
}
