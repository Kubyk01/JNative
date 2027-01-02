package io.github.kubyk01.application.service.analyzer.ssa;

import io.github.kubyk01.application.service.analyzer.dependencyresolver.DependencyResolver;
import io.github.kubyk01.application.service.codegen.llvm.LlvmRuntime;
import io.github.kubyk01.domain.analyzer.dependencyresolver.ClassNode;
import io.github.kubyk01.domain.analyzer.dependencyresolver.MethodNode;
import io.github.kubyk01.domain.analyzer.dependencyresolver.MethodReference;
import io.github.kubyk01.domain.ir.BasicBlock;
import io.github.kubyk01.domain.ir.BranchTerminator;
import io.github.kubyk01.domain.ir.CondBranchTerminator;
import io.github.kubyk01.domain.ir.Constant;
import io.github.kubyk01.domain.ir.Function;
import io.github.kubyk01.domain.ir.IndirectBranchTerminator;
import io.github.kubyk01.domain.ir.Instruction;
import io.github.kubyk01.domain.ir.InvokeDynamicInfo;
import io.github.kubyk01.domain.ir.IrBuilder;
import io.github.kubyk01.domain.ir.Opcode;
import io.github.kubyk01.domain.ir.Parameter;
import io.github.kubyk01.domain.ir.ResolvedCall;
import io.github.kubyk01.domain.ir.Temporary;
import io.github.kubyk01.domain.ir.Terminator;
import io.github.kubyk01.domain.ir.TryCatchRange;
import io.github.kubyk01.domain.ir.Type;
import io.github.kubyk01.domain.ir.UndefinedValue;
import io.github.kubyk01.domain.ir.Value;
import lombok.Getter;
import lombok.Setter;
import lombok.extern.slf4j.Slf4j;
import org.objectweb.asm.Handle;
import org.objectweb.asm.Label;
import org.objectweb.asm.MethodVisitor;
import org.objectweb.asm.Opcodes;

import java.util.*;
import java.nio.charset.StandardCharsets;
import java.security.MessageDigest;
import java.security.NoSuchAlgorithmException;

@Slf4j
public class MethodTranslator extends MethodVisitor {
    private final MethodReference methodRef;
    private final boolean isStatic;
    private final IrBuilder builder;
    private final StackFrame frame;
    private final Map<Label, BasicBlock> labelToBlock = new HashMap<>();
    private final Map<Label, String> blockNames = new HashMap<>();
    private final TryCatchHandler tryCatchHandler;
    private final InstructionHandlers handlers;
    private final List<TryCatchRange> tryCatchRanges = new ArrayList<>();
    private final Map<Integer, Set<BasicBlock>> jsrReturnBlocks = new HashMap<>();
    private final List<IndirectBranchTerminator> indirectBranches = new ArrayList<>();
    private final Set<Label> handlerLabels = new HashSet<>();
    private final DependencyResolver resolver;

    // One translator per method. Unrelated methods and worker scheduling must
    // never renumber the lambda structs, adaptors and vtables in this method.
    private int lambdaOrdinal;

    static String lambdaId(MethodReference method, int ordinal) {
        try {
            String key = method.getOwner() + "\0" + method.getName() + "\0" + method.getDescriptor();
            byte[] hash = MessageDigest.getInstance("SHA-256").digest(key.getBytes(StandardCharsets.UTF_8));
            return "lambda_" + HexFormat.of().formatHex(hash) + "_" + ordinal;
        } catch (NoSuchAlgorithmException e) {
            throw new IllegalStateException("SHA-256 is unavailable", e);
        }
    }

    private final Map<Label, Integer> labelStackBase = new HashMap<>();
    private final Map<Label, Integer> labelStackHeight = new HashMap<>();
    private final Map<Label, List<Type>> labelStackTypes = new HashMap<>();
    private int nextSyntheticLocal = 10000;
    private int ldcBlockCounter = 0;
    private String lastLoadedClass = null;

    /**
     * Bytecode offset of the instruction currently being visited, or -1
     * if no offset has been observed yet. Fed by {@link
     * BytecodeToIr}'s {@code ClassReader} wrapper through
     * {@link #setCurrentBytecodeOffset(int)}.
     * -- SETTER --
     *  Called by
     * 's
     *  wrapper for every bytecode instruction. Stores the instruction's
     *  bytecode offset so that try-range bodies can be computed from the
     *  bytecode interval
     *  rather than from CFG
     *  reachability.
     *  <p>Rationale.
     *  computes the body
     *  of a try-range as the set of blocks reachable from
     *  without going through
     * . For a try-range inside a loop
     *  that is not the whole-method approximation: the only path from
     * <p>
     *  to
     *  in the CFG runs around the entire
     *  loop, so the BFS pulls in the loop header, the loop tail and every
     *  block that feeds back into the header. For a try-range with an
     *  exception handler that jumps back to the loop header — the exact
     *  pattern in
     *  —
     *  that produces false exceptional edges such as
     * <p>
     * , which in turn make the handler's
     *  reads appear live in the loop header and create PHI nodes whose
     *  preheader operand has never been assigned. The PHI's incoming
     *  value on the preheader edge does not exist in the JVM verifier's
     *  model (the slot is not definitely assigned on that path), and
     * <p>
     *  correctly refuses to invent
     *  one: it emits
     * , which
     * <p>
     *  then rejects.</p>
     *  <p>The bytecode-interval formulation is the semantics the JVM
     *  specification uses: the protected range of a try-catch entry is a
     *  half-open interval over the bytecode offsets of the method body.
     *  A block belongs to the body iff its first bytecode instruction has
     *  an offset in
     * .</p>

     */
    @Setter
    private int currentBytecodeOffset = -1;

    /**
     * Bytecode offset of the first instruction of each basic block.
     * Used to compute try-range bodies from the bytecode interval
     * {@code [start, end)}. See {@link #setCurrentBytecodeOffset(int)}.
     */
    private final Map<BasicBlock, Integer> blockOffsets = new HashMap<>();

    @Getter
    private Function currentFunction;
    private BasicBlock currentBlock;

    public MethodTranslator(MethodReference methodRef, boolean isStatic,
                            IrBuilder builder, DependencyResolver resolver) {
        super(Opcodes.ASM9);
        this.methodRef = methodRef;
        this.isStatic = isStatic;
        this.builder = builder;
        this.resolver = resolver;
        this.frame = new StackFrame(builder);
        this.tryCatchHandler = new TryCatchHandler(labelToBlock);
        this.handlers = new InstructionHandlers(builder, frame, resolver);
    }

    /**
     * Records {@code currentBytecodeOffset} against the current basic
     * block if that block does not yet have an offset. Called at the
     * start of every {@code visitXxxInsn} so that a block created by
     * {@link #createNextBlock()} (a synthetic fallthrough of a
     * conditional branch) picks up the offset of the first instruction
     * that lands in it.
     *
     * <p>Never overwrites: the offset of a block is the offset of its
     * first bytecode instruction, which is the only one that matters for
     * the try-range membership test.</p>
     */
    private void recordBlockOffset() {
        BasicBlock current = builder.currentBlock();
        if (current == null) return;
        if (blockOffsets.containsKey(current)) return;
        if (currentBytecodeOffset < 0) return;
        blockOffsets.put(current, currentBytecodeOffset);
    }

    @Override
    public void visitCode() {
        Type returnType = TypeResolver.descToReturnType(methodRef.getDescriptor());
        List<Type> paramTypes = TypeResolver.descToParamTypes(methodRef.getDescriptor());
        String mangledName = LlvmRuntime.mangleMethod(
            methodRef.getOwner(), methodRef.getName(), methodRef.getDescriptor());

        List<Parameter> params = new ArrayList<>();
        int slot = 0;
        int ordinal = 0;
        if (!isStatic) {
            params.add(new Parameter(Type.reference(methodRef.getOwner()), slot, ordinal));
            slot++;
            ordinal++;
        }
        for (Type pt : paramTypes) {
            params.add(new Parameter(pt, slot, ordinal));
            slot += (pt == Type.LONG || pt == Type.DOUBLE) ? 2 : 1;
            ordinal++;
        }

        currentFunction = builder.createFunctionWithSlots(mangledName, returnType, params);
        currentFunction.setOwnerClass(methodRef.getOwner());

        for (Parameter p : params) {
            frame.setLocal(p.getIndex(), p);
        }

        currentBlock = builder.createBlock("entry");
    }

    /** Numbered in order of appearance, so that the same bytecode always gives the same IR text. */
    private String blockName(Label label) {
        String name = blockNames.get(label);
        if (name == null) blockNames.put(label, name = "L" + blockNames.size());
        return name;
    }

    @Override
    public void visitLabel(Label label) {
        BasicBlock current = builder.currentBlock();
        BasicBlock target = labelToBlock.get(label);

        if (target == null) {
            target = builder.createBlock(blockName(label));
            labelToBlock.put(label, target);
        }

        if (current != null
                && current != target
                && current.getTerminator() == null
                && !handlerLabels.contains(label)) {
            emitStackStoresForTarget(label);
            current.setTerminator(new BranchTerminator(target));
        }

        currentBlock = target;
        builder.setCurrentBlock(target);

        // The label itself carries the bytecode offset of the instruction
        // that follows it. Record that offset for the target block.
        if (currentBytecodeOffset >= 0 && !blockOffsets.containsKey(target)) {
            blockOffsets.put(target, currentBytecodeOffset);
        }
        // If the previous block is now a pure pass-through (it has no
        // instructions of its own and was just terminated with a branch
        // to the label), give it the same offset. This is the common case
        // for the method entry block, which becomes
        // `entry: br label %L0` before any instruction is emitted.
        if (current != null && current != target
                && current.getInstructions().isEmpty()
                && !blockOffsets.containsKey(current)
                && currentBytecodeOffset >= 0) {
            blockOffsets.put(current, currentBytecodeOffset);
        }

        if (handlerLabels.contains(label)) {
            frame.clear();
            handlers.loadCaughtException();
        } else {
            emitStackLoadsForLabel(label);
        }
    }

    @Override
    public void visitLineNumber(int line, Label start) {
    }

    @Override
    public void visitInsn(int opcode) {
        recordBlockOffset();
        switch (opcode) {
            case Opcodes.ACONST_NULL:
                handlers.pushNull();
                break;
            case Opcodes.ICONST_M1:
                handlers.pushInt(-1);
                break;
            case Opcodes.ICONST_0:
                handlers.pushInt(0);
                break;
            case Opcodes.ICONST_1:
                handlers.pushInt(1);
                break;
            case Opcodes.ICONST_2:
                handlers.pushInt(2);
                break;
            case Opcodes.ICONST_3:
                handlers.pushInt(3);
                break;
            case Opcodes.ICONST_4:
                handlers.pushInt(4);
                break;
            case Opcodes.ICONST_5:
                handlers.pushInt(5);
                break;
            case Opcodes.LCONST_0:
                handlers.pushLong(0L);
                break;
            case Opcodes.LCONST_1:
                handlers.pushLong(1L);
                break;
            case Opcodes.FCONST_0:
                handlers.pushFloat(0.0f);
                break;
            case Opcodes.FCONST_1:
                handlers.pushFloat(1.0f);
                break;
            case Opcodes.FCONST_2:
                handlers.pushFloat(2.0f);
                break;
            case Opcodes.DCONST_0:
                handlers.pushDouble(0.0);
                break;
            case Opcodes.DCONST_1:
                handlers.pushDouble(1.0);
                break;

            case Opcodes.IADD, Opcodes.DADD, Opcodes.FADD:
                handlers.binaryOp(Opcode.ADD);
                break;
            case Opcodes.ISUB, Opcodes.DSUB:
                handlers.binaryOp(Opcode.SUB);
                break;
            case Opcodes.IMUL, Opcodes.DMUL, Opcodes.FMUL:
                handlers.binaryOp(Opcode.MUL);
                break;
            case Opcodes.IDIV, Opcodes.DDIV:
                handlers.binaryOp(Opcode.DIV);
                break;
            case Opcodes.IREM, Opcodes.DREM:
                handlers.binaryOp(Opcode.REM);
                break;
            case Opcodes.INEG:
                handlers.unaryNeg(Type.INT);
                break;
            case Opcodes.ISHL:
                handlers.shiftOp(Opcode.SHL);
                break;
            case Opcodes.ISHR:
                handlers.shiftOp(Opcode.SHR);
                break;
            case Opcodes.IUSHR:
                handlers.shiftOp(Opcode.USHR);
                break;
            case Opcodes.IAND:
                handlers.binaryOp(Opcode.AND);
                break;
            case Opcodes.IOR:
                handlers.binaryOp(Opcode.OR);
                break;
            case Opcodes.IXOR:
                handlers.binaryOp(Opcode.XOR);
                break;

            case Opcodes.LADD:
                handlers.binaryOp(Opcode.ADD);
                break;
            case Opcodes.LSUB:
                handlers.binaryOp(Opcode.SUB);
                break;
            case Opcodes.LMUL:
                handlers.binaryOp(Opcode.MUL);
                break;
            case Opcodes.LDIV:
                handlers.binaryOp(Opcode.DIV);
                break;
            case Opcodes.LREM:
                handlers.binaryOp(Opcode.REM);
                break;
            case Opcodes.LNEG:
                handlers.unaryNeg(Type.LONG);
                break;
            case Opcodes.LSHL:
                handlers.shiftOp(Opcode.SHL);
                break;
            case Opcodes.LSHR:
                handlers.shiftOp(Opcode.SHR);
                break;
            case Opcodes.LUSHR:
                handlers.shiftOp(Opcode.USHR);
                break;
            case Opcodes.LAND:
                handlers.binaryOp(Opcode.AND);
                break;
            case Opcodes.LOR:
                handlers.binaryOp(Opcode.OR);
                break;
            case Opcodes.LXOR:
                handlers.binaryOp(Opcode.XOR);
                break;
            case Opcodes.FSUB:
                handlers.binaryOp(Opcode.SUB);
                break;
            case Opcodes.FDIV:
                handlers.binaryOp(Opcode.DIV);
                break;
            case Opcodes.FREM:
                handlers.binaryOp(Opcode.REM);
                break;
            case Opcodes.FNEG:
                handlers.unaryNeg(Type.FLOAT);
                break;
            case Opcodes.DNEG:
                handlers.unaryNeg(Type.DOUBLE);
                break;

            case Opcodes.LCMP:
            case Opcodes.FCMPL:
            case Opcodes.FCMPG:
            case Opcodes.DCMPL:
            case Opcodes.DCMPG:
                handlers.cmpOp(opcode);
                break;

            case Opcodes.I2B:
                handlers.convertTo(Type.BYTE);
                break;
            case Opcodes.I2C:
                handlers.convertTo(Type.CHAR);
                break;
            case Opcodes.I2S:
                handlers.convertTo(Type.SHORT);
                break;
            case Opcodes.I2L, Opcodes.F2L, Opcodes.D2L:
                handlers.convertTo(Type.LONG);
                break;
            case Opcodes.I2F, Opcodes.L2F, Opcodes.D2F:
                handlers.convertTo(Type.FLOAT);
                break;
            case Opcodes.I2D, Opcodes.L2D, Opcodes.F2D:
                handlers.convertTo(Type.DOUBLE);
                break;
            case Opcodes.L2I, Opcodes.F2I, Opcodes.D2I:
                handlers.convertTo(Type.INT);
                break;

            case Opcodes.POP:
                if (!frame.isEmpty()) frame.pop();
                break;
            case Opcodes.POP2:
                frame.pop2();
                break;
            case Opcodes.DUP:
                frame.dup();
                break;
            case Opcodes.DUP_X1:
                frame.dupX1();
                break;
            case Opcodes.DUP_X2:
                frame.dupX2();
                break;
            case Opcodes.DUP2:
                frame.dup2();
                break;
            case Opcodes.DUP2_X1:
                frame.dup2X1();
                break;
            case Opcodes.DUP2_X2:
                frame.dup2X2();
                break;
            case Opcodes.SWAP:
                frame.swap();
                break;

            case Opcodes.IRETURN:
            case Opcodes.LRETURN:
            case Opcodes.FRETURN:
            case Opcodes.DRETURN:
            case Opcodes.ARETURN:
                handlers.returnValue();
                break;
            case Opcodes.RETURN:
                handlers.returnVoid();
                break;

            case Opcodes.ARRAYLENGTH:
                handlers.arrayLength();
                break;

            case Opcodes.AALOAD:
            case Opcodes.IALOAD:
            case Opcodes.LALOAD:
            case Opcodes.FALOAD:
            case Opcodes.DALOAD:
            case Opcodes.BALOAD:
            case Opcodes.CALOAD:
            case Opcodes.SALOAD: {
                Value index = frame.pop();
                Value array = frame.pop();
                Instruction inst = builder.addInstruction(Opcode.ALOAD, array, index);
                Type elementType = primitiveArrayLoadType(opcode);
                if (elementType != null && inst.getResult().getType().isUnknown()) {
                    inst.getResult().setType(elementType);
                }
                frame.push(inst.getResult());
                break;
            }

            case Opcodes.AASTORE:
            case Opcodes.IASTORE:
            case Opcodes.LASTORE:
            case Opcodes.FASTORE:
            case Opcodes.DASTORE:
            case Opcodes.BASTORE:
            case Opcodes.CASTORE:
            case Opcodes.SASTORE: {
                Value value = frame.pop();
                Value index = frame.pop();
                Value array = frame.pop();
                builder.addInstruction(Opcode.ASTORE, array, index, value);
                break;
            }

            case Opcodes.ATHROW:
                handlers.throwException();
                break;
            case Opcodes.MONITORENTER:
                handlers.monitorEnter();
                break;
            case Opcodes.MONITOREXIT:
                handlers.monitorExit();
                break;
            case Opcodes.NOP:
                break;

            default:
                log.warn("Unhandled insn opcode: {}", opcode);
        }
    }

    @Override
    public void visitIntInsn(int opcode, int operand) {
        recordBlockOffset();
        switch (opcode) {
            case Opcodes.BIPUSH:
            case Opcodes.SIPUSH:
                handlers.pushInt(operand);
                break;
            case Opcodes.NEWARRAY:
                handlers.newArray(operand);
                break;
            default:
                log.warn("Unhandled int insn: {} {}", opcode, operand);
        }
    }

    @Override
    public void visitVarInsn(int opcode, int var) {
        recordBlockOffset();
        switch (opcode) {
            case Opcodes.ILOAD:
            case Opcodes.LLOAD:
            case Opcodes.FLOAD:
            case Opcodes.DLOAD:
            case Opcodes.ALOAD: {
                Type type = typeOfLoad(opcode, var);
                Instruction load = builder.createLoad(var, type);
                frame.push(load.getResult());
                break;
            }
            case Opcodes.ISTORE:
            case Opcodes.LSTORE:
            case Opcodes.FSTORE:
            case Opcodes.DSTORE:
            case Opcodes.ASTORE: {
                Value val = frame.pop();
                Type localType = typeOfStore(opcode, val);
                Instruction store = builder.createStore(val, var, localType);
                frame.setLocal(var, store.getResult());
                if (val instanceof Temporary t
                    && t.getDefiningInstruction() != null
                    && t.getDefiningInstruction().getOpcode() == Opcode.JSR
                    && !t.getDefiningInstruction().getOperands().isEmpty()
                    && t.getDefiningInstruction().getOperands().getFirst() instanceof Constant c
                    && c.getType() == Type.BLOCK
                    && c.getValue() instanceof BasicBlock returnBlock) {
                    jsrReturnBlocks.computeIfAbsent(var, k -> new HashSet<>()).add(returnBlock);
                }
                break;
            }
            case Opcodes.RET: {
                Instruction load = builder.createLoad(var, Type.BLOCK);
                IndirectBranchTerminator indirect = new IndirectBranchTerminator(load.getResult());
                builder.currentBlock().setTerminator(indirect);
                indirectBranches.add(indirect);
                break;
            }
            default:
                log.warn("Unhandled var insn: {} {}", opcode, var);
        }
    }

    @Override
    public void visitIincInsn(int var, int increment) {
        recordBlockOffset();
        Instruction load = builder.createLoad(var, Type.INT);
        Value loaded = load.getResult();

        Constant incConst = new Constant(Type.INT, increment);
        Instruction add = builder.addInstruction(Opcode.ADD, loaded, incConst);
        Temporary sum = add.getResult();

        Instruction store = builder.createStore(sum, var, Type.INT);
        frame.setLocal(var, store.getResult());
    }

    @Override
    public void visitTypeInsn(int opcode, String type) {
        recordBlockOffset();
        switch (opcode) {
            case Opcodes.NEW:
                handlers.newObject(type);
                break;
            case Opcodes.ANEWARRAY:
                handlers.anewArray(type);
                break;
            case Opcodes.CHECKCAST:
                handlers.checkCast(type);
                break;
            case Opcodes.INSTANCEOF:
                handlers.instanceOf(type);
                break;
            default:
                log.warn("Unhandled type insn: {} {}", opcode, type);
        }
    }

    @Override
    public void visitFieldInsn(int opcode, String owner, String name, String desc) {
        recordBlockOffset();
        switch (opcode) {
            case Opcodes.GETFIELD:
                handlers.getField(owner, name, desc);
                break;
            case Opcodes.PUTFIELD:
                handlers.putField(owner, name);
                break;
            case Opcodes.GETSTATIC:
                // desiredAssertionStatus() is always false, see visitMethodInsn.
                if (name.equals("$assertionsDisabled")) handlers.pushInt(1);
                // The first thing that String does is to set it, and nothing changes it.
                else if (owner.equals("java/lang/String") && name.equals("COMPACT_STRINGS")) handlers.pushInt(1);
                else handlers.getStatic(owner, name, desc);
                break;
            case Opcodes.PUTSTATIC:
                handlers.putStatic(owner, name);
                break;
            default:
                log.warn("Unhandled field insn: {} {} {}", opcode, owner, name);
        }
    }

    @Override
    public void visitMethodInsn(int opcode, String owner, String name, String desc, boolean isInterface) {
        recordBlockOffset();
        if (owner.equals("java/lang/Class")
            && name.equals("desiredAssertionStatus")
            && desc.equals("()Z")) {
            if (opcode != Opcodes.INVOKESTATIC) {
                frame.pop();
            }
            handlers.pushInt(0);
            return;
        }

        boolean isPolymorphic = false;
        ClassNode targetClass = resolver.getClassNode(owner);
        if (targetClass != null) {
            isPolymorphic = targetClass.getPolymorphicMethodNames().contains(name);
        }

        String resolvedOwner = owner;
        if (opcode != Opcodes.INVOKESTATIC && !name.equals("<init>") && !name.equals("<clinit>")) {
            String[] foundOwner = new String[1];
            MethodNode mn = resolver.findMethodInHierarchy(owner, name, desc, foundOwner);
            if (mn != null && foundOwner[0] != null) {
                resolvedOwner = foundOwner[0];
            }
        }

        handlers.callMethod(opcode, resolvedOwner, name, desc, isPolymorphic);
    }

    @Override
    public void visitJumpInsn(int opcode, Label label) {
        recordBlockOffset();
        switch (opcode) {
            case Opcodes.GOTO: {
                BasicBlock target = getOrCreateBlock(label, frame.size());
                emitStackStoresForTarget(label);
                builder.createBranch(target);
                break;
            }

            case Opcodes.IFEQ:
            case Opcodes.IFNE:
            case Opcodes.IFLT:
            case Opcodes.IFGE:
            case Opcodes.IFGT:
            case Opcodes.IFLE: {
                Value val = frame.pop();
                BasicBlock target = getOrCreateBlock(label, frame.size());
                emitStackStoresForTarget(label);

                Constant zero = new Constant(Type.INT, 0);
                Instruction cmp = builder.addInstruction(mapIfOpcode(opcode), val, zero);
                BasicBlock next = createNextBlock();
                builder.createCondBranch(cmp.getResult(), target, next);
                builder.setCurrentBlock(next);
                currentBlock = next;
                break;
            }

            case Opcodes.IF_ICMPEQ:
            case Opcodes.IF_ICMPNE:
            case Opcodes.IF_ICMPLT:
            case Opcodes.IF_ICMPGE:
            case Opcodes.IF_ICMPGT:
            case Opcodes.IF_ICMPLE: {
                Value right = frame.pop();
                Value left = frame.pop();
                BasicBlock target = getOrCreateBlock(label, frame.size());
                emitStackStoresForTarget(label);

                Instruction cmp = builder.addInstruction(mapIfOpcode(opcode), left, right);
                BasicBlock next = createNextBlock();
                builder.createCondBranch(cmp.getResult(), target, next);
                builder.setCurrentBlock(next);
                currentBlock = next;
                break;
            }

            case Opcodes.IF_ACMPEQ:
            case Opcodes.IF_ACMPNE: {
                Value right = frame.pop();
                Value left = frame.pop();
                BasicBlock target = getOrCreateBlock(label, frame.size());
                emitStackStoresForTarget(label);

                Opcode cmpOp = opcode == Opcodes.IF_ACMPEQ ? Opcode.EQ : Opcode.NE;
                Instruction cmp = builder.addInstruction(cmpOp, left, right);
                BasicBlock next = createNextBlock();
                builder.createCondBranch(cmp.getResult(), target, next);
                builder.setCurrentBlock(next);
                currentBlock = next;
                break;
            }

            case Opcodes.IFNULL:
            case Opcodes.IFNONNULL: {
                Value val = frame.pop();
                BasicBlock target = getOrCreateBlock(label, frame.size());
                emitStackStoresForTarget(label);

                Opcode cmpOp = opcode == Opcodes.IFNULL ? Opcode.EQ : Opcode.NE;
                Constant nul = new Constant(Type.NULL, null);
                Instruction cmp = builder.addInstruction(cmpOp, val, nul);
                BasicBlock next = createNextBlock();
                builder.createCondBranch(cmp.getResult(), target, next);
                builder.setCurrentBlock(next);
                currentBlock = next;
                break;
            }

            case Opcodes.JSR: {
                BasicBlock current = builder.currentBlock();
                BasicBlock returnBlock = createNextBlock();
                BasicBlock targetBlock = getOrCreateBlock(label, frame.size());

                Instruction jsrInst = new Instruction(Opcode.JSR);
                jsrInst.addOperand(new Constant(Type.BLOCK, returnBlock));
                Temporary blockVal = builder.newTemporary(Type.BLOCK);
                jsrInst.setResult(blockVal);
                blockVal.setDefiningInstruction(jsrInst);
                current.addInstruction(jsrInst);
                frame.push(blockVal);

                current.setTerminator(new BranchTerminator(targetBlock));

                builder.setCurrentBlock(returnBlock);
                currentBlock = returnBlock;
                break;
            }

            default:
                log.warn("Unhandled jump insn: {}", opcode);
        }
    }

    @Override
    public void visitLookupSwitchInsn(Label dflt, int[] keys, Label[] labels) {
        recordBlockOffset();
        Value key = frame.pop();

        BasicBlock defaultBlock = getOrCreateBlock(dflt, frame.size());
        BasicBlock[] targetBlocks = new BasicBlock[labels.length];
        for (int i = 0; i < labels.length; i++) {
            targetBlocks[i] = getOrCreateBlock(labels[i], frame.size());
        }

        for (Label l : labels) emitStackStoresForTarget(l);
        emitStackStoresForTarget(dflt);

        builder.createLookupSwitch(key, keys, targetBlocks, defaultBlock);
    }

    @Override
    public void visitTableSwitchInsn(int min, int max, Label dflt, Label... labels) {
        recordBlockOffset();
        Value key = frame.pop();

        BasicBlock defaultBlock = getOrCreateBlock(dflt, frame.size());
        BasicBlock[] targetBlocks = new BasicBlock[labels.length];
        for (int i = 0; i < labels.length; i++) {
            targetBlocks[i] = getOrCreateBlock(labels[i], frame.size());
        }

        for (Label l : labels) emitStackStoresForTarget(l);
        emitStackStoresForTarget(dflt);

        builder.createTableSwitch(key, min, max, targetBlocks, defaultBlock);
    }

    @Override
    public void visitLdcInsn(Object value) {
        recordBlockOffset();
        // Keep as instanceof chain: javac emits an invokedynamic type switch
        // for pattern switches, which JNative cannot translate yet.
        switch (value) {
            case Integer i -> handlers.pushInt(i);
            case Long l -> handlers.pushLong(l);
            case Float v -> handlers.pushFloat(v);
            case Double v -> handlers.pushDouble(v);
            case String s -> frame.push(new Constant(Type.reference("java/lang/String"), value));
            case org.objectweb.asm.Type asmType -> {
                int sort = asmType.getSort();
                if (sort == org.objectweb.asm.Type.OBJECT) {
                    String internalName = asmType.getInternalName();
                    lastLoadedClass = internalName;
                    if (isClassMirrorAvailable(internalName)) {
                        frame.push(new Constant(Type.reference("java/lang/Class"), internalName));
                    } else {
                        emitClassLiteralForMissingClass(internalName);
                    }
                } else if (sort == org.objectweb.asm.Type.ARRAY) {
                    frame.push(new Constant(Type.reference("java/lang/Class"),
                        asmType.getDescriptor()));
                } else {
                    frame.push(new Constant(Type.NULL, null));
                }
            }
            case null, default -> frame.push(new Constant(Type.UNKNOWN, value));
        }
    }

    private boolean isClassMirrorAvailable(String internalName) {
        ClassNode cn = resolver.getClassNode(internalName);
        if (cn != null && !cn.isExternal() && resolver.getClassBytes(internalName) != null) {
            return true;
        }
        resolver.forceLoadSystemClass(internalName);
        cn = resolver.getClassNode(internalName);
        return cn != null && !cn.isExternal() && resolver.getClassBytes(internalName) != null;
    }

    private void emitClassLiteralForMissingClass(String internalName) {
        Function func = currentFunction;
        BasicBlock saved = builder.currentBlock();
        if (func == null || saved == null) {
            frame.push(new Constant(Type.reference("java/lang/Class"), internalName));
            return;
        }

        int id = ++ldcBlockCounter;
        BasicBlock throwBlock = new BasicBlock("ldc_ncdfe_" + id + "_" + sanitizeForLabel(internalName));
        BasicBlock okBlock = new BasicBlock("ldc_ok_" + id + "_" + sanitizeForLabel(internalName));
        func.addBlock(throwBlock);
        func.addBlock(okBlock);

        Integer savedOffset = blockOffsets.get(saved);
        if (savedOffset == null && currentBytecodeOffset >= 0) {
            savedOffset = currentBytecodeOffset;
        }
        if (savedOffset != null) {
            blockOffsets.put(throwBlock, savedOffset);
        }

        Constant classConst = new Constant(Type.reference("java/lang/Class"), internalName);

        Instruction isNull = new Instruction(Opcode.EQ);
        isNull.addOperand(classConst);
        isNull.addOperand(new Constant(Type.NULL, null));
        Temporary isNullResult = builder.newTemporary(Type.BOOLEAN);
        isNull.setResult(isNullResult);
        isNullResult.setDefiningInstruction(isNull);
        isNull.setParent(saved);
        saved.addInstruction(isNull);

        saved.setTerminator(new CondBranchTerminator(isNullResult, throwBlock, okBlock));

        builder.setCurrentBlock(throwBlock);
        currentBlock = throwBlock;

        Instruction construct = new Instruction(Opcode.STATIC_CALL);
        construct.addOperand(new Constant(
            Type.reference("__jnative_construct_exception"), "__jnative_construct_exception"));
        construct.addOperand(new Constant(
            Type.reference("__llvm_vtable_ptr__"), "java/lang/NoClassDefFoundError"));
        construct.addOperand(new Constant(Type.reference("java/lang/String"), internalName));
        Temporary exc = builder.newTemporary(Type.reference("java/lang/NoClassDefFoundError"));
        construct.setResult(exc);
        exc.setDefiningInstruction(construct);
        construct.setParent(throwBlock);
        throwBlock.addInstruction(construct);
        builder.createThrow(exc);

        builder.setCurrentBlock(okBlock);
        currentBlock = okBlock;
        frame.push(classConst);
    }

    private static String sanitizeForLabel(String s) {
        StringBuilder sb = new StringBuilder(s.length());
        for (int i = 0; i < s.length(); i++) {
            char c = s.charAt(i);
            if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z')
                || (c >= '0' && c <= '9') || c == '_') {
                sb.append(c);
            } else {
                sb.append('_');
            }
        }
        return sb.toString();
    }

    @Override
    public void visitMultiANewArrayInsn(String desc, int dims) {
        recordBlockOffset();
        handlers.multiNewArray(desc, dims);
    }

    @Override
    public void visitTryCatchBlock(Label start, Label end, Label handler, String type) {
        tryCatchRanges.add(new TryCatchRange(start, end, handler, type,
            blockName(start), blockName(end), blockName(handler)));
        tryCatchHandler.addTryCatch(start, end, handler, type);
        handlerLabels.add(handler);
    }

    @Override
    public void visitInvokeDynamicInsn(String name, String desc, Handle bsm, Object... bsmArgs) {
        recordBlockOffset();
        if (joinsStrings(bsm)) desc = decimalsToText(desc);
        List<Type> paramTypes = TypeResolver.descToParamTypes(desc);
        List<Value> captured = new ArrayList<>();
        for (int i = 0; i < paramTypes.size(); i++) {
            captured.add(frame.pop());
        }
        Collections.reverse(captured);

        ResolvedCall resolved = resolveInvokeDynamic(name, bsm, bsmArgs, captured);
        InvokeDynamicInfo info = new InvokeDynamicInfo(name, desc, bsm, bsmArgs, resolved);

        Instruction inst = new Instruction(Opcode.INVOKEDYNAMIC);
        inst.setInvokedynamicData(info);
        for (Value v : captured) {
            inst.addOperand(v);
        }

        Type retType = TypeResolver.descToReturnType(desc);
        if (!retType.isVoid()) {
            Temporary tmp = builder.newTemporary(retType);
            inst.setResult(tmp);
            tmp.setDefiningInstruction(inst);
            frame.push(tmp);
        }
        builder.currentBlock().addInstruction(inst);
    }

    public static boolean joinsStrings(Handle bsm) {
        return bsm != null && bsm.getOwner().equals("java/lang/invoke/StringConcatFactory")
            && (bsm.getName().equals("makeConcat") || bsm.getName().equals("makeConcatWithConstants"));
    }

    /** The method that writes a float or double as text, null for another type. */
    public static MethodReference decimalToText(org.objectweb.asm.Type type) {
        return switch (type.getSort()) {
            case org.objectweb.asm.Type.FLOAT -> new MethodReference("java/lang/Float", "toString", "(F)Ljava/lang/String;");
            case org.objectweb.asm.Type.DOUBLE -> new MethodReference("java/lang/Double", "toString", "(D)Ljava/lang/String;");
            default -> null;
        };
    }

    /** Replaces the floats and doubles among the arguments on the stack; returns the descriptor for the new ones. */
    private String decimalsToText(String desc) {
        org.objectweb.asm.Type[] types = org.objectweb.asm.Type.getArgumentTypes(desc);
        if (Arrays.stream(types).allMatch(type -> decimalToText(type) == null)) return desc;
        Value[] values = new Value[types.length];
        for (int i = values.length - 1; i >= 0; i--) values[i] = frame.pop();
        for (int i = 0; i < values.length; i++) {
            frame.push(values[i]);
            MethodReference toText = decimalToText(types[i]);
            if (toText == null) continue;
            handlers.callMethod(Opcodes.INVOKESTATIC, toText.getOwner(), toText.getName(), toText.getDescriptor(), false);
            types[i] = org.objectweb.asm.Type.getObjectType("java/lang/String");
        }
        return org.objectweb.asm.Type.getMethodDescriptor(org.objectweb.asm.Type.getReturnType(desc), types);
    }

    private ResolvedCall resolveInvokeDynamic(String samName, Handle bsm,
                                              Object[] bsmArgs, List<Value> captured) {
        if (bsm == null) return ResolvedCall.unsupported();

        String owner = bsm.getOwner();
        String methodName = bsm.getName();

        if (owner.contains("LambdaMetafactory") &&
            (methodName.equals("metafactory") || methodName.equals("altMetafactory"))) {
            if (bsmArgs.length < 3) return ResolvedCall.unsupported();

            org.objectweb.asm.Type samType = (org.objectweb.asm.Type) bsmArgs[0];
            String interfaceMethodSig = samName + samType.getDescriptor();

            String lambdaId = lambdaId(methodRef, lambdaOrdinal++);

            List<Type> capturedTypes = captured.stream()
                .map(Value::getType)
                .collect(java.util.stream.Collectors.toList());
            return ResolvedCall.lambda(lambdaId, interfaceMethodSig, capturedTypes);
        }

        if (joinsStrings(bsm)) {

            String recipe = null;
            Object[] constants = null;
            if (bsmArgs.length >= 1) {
                if (bsmArgs[0] instanceof String s) {
                    recipe = s;
                    constants = bsmArgs.length > 1
                        ? Arrays.copyOfRange(bsmArgs, 1, bsmArgs.length)
                        : new Object[0];
                }
            }
            ResolvedCall call = ResolvedCall.concat(recipe);
            if (constants != null && constants.length > 0) {
                StringBuilder sb = new StringBuilder();
                for (int i = 0; i < constants.length; i++) {
                    if (i > 0) sb.append('\u0000');
                    sb.append(constants[i]);
                }
                call = ResolvedCall.concatWithConstants(recipe, sb.toString());
            }
            return call;
        }

        return ResolvedCall.unsupported();
    }

    @Override
    public void visitMaxs(int maxStack, int maxLocals) { /* no-op */ }

    @Override
    public void visitEnd() {
        if (currentBlock != null && currentBlock.getTerminator() == null) {
            Type returnType = currentFunction.getReturnType();
            if (returnType.isVoid()) {
                handlers.returnVoid();
            } else {
                log.warn(
                        "Method {} ended with an unterminated block {} "
                                + "(return type {}); leaving the terminator empty so "
                                + "the CFG stays honest",
                        methodRef, currentBlock.getLabel(), returnType);
            }
        }

        for (IndirectBranchTerminator ibt : indirectBranches) {
            int var = -1;
            if (ibt.getTargetBlock() instanceof Temporary t
                    && t.getDefiningInstruction() != null) {
                var = t.getDefiningInstruction().getLocalIndex();
            }
            if (var >= 0) {
                ibt.getPossibleTargets().addAll(
                        jsrReturnBlocks.getOrDefault(var, Collections.emptySet()));
            }
        }

        // ------------------------------------------------------------------
        // Compute each try-range's protected body from its BYTECODE
        // interval [start, end).
        //
        // The previous implementation used GraphUtils.getBlocksBetween — a
        // BFS over CFG reachability. For a try-range inside a loop that
        // over-approximates the body: the only CFG path from `start` to
        // `end` goes around the whole loop, so the BFS pulls in the loop
        // header, the loop tail and every feedback block. The result is
        // false exceptional edges (loop_header → handler), which propagate
        // liveness of a slot backwards past its definition, create PHIs
        // whose preheader operand has never been assigned, and produce an
        // UndefinedValue that OutOfSsaPass correctly rejects.
        //
        // The bytecode-interval formulation is the JVMS semantics: the
        // protected range of a try-catch entry is the half-open interval
        // [start, end) over the bytecode offsets of the method body. A
        // block belongs to the body iff its first bytecode instruction has
        // an offset in [start, end).
        //
        // If the offset tracking produced no data for the boundaries (an
        // ASM build whose ClassReader does not call
        // readBytecodeInstructionOffset, or a degenerate / malformed
        // range), fall back to the previous reachability-based
        // approximation. This preserves the previous (buggy but
        // functionally-over-approximating) behaviour on any environment
        // where the offset hook did not fire, so the fix never makes
        // things worse.
        // ------------------------------------------------------------------
        for (TryCatchRange range : tryCatchRanges) {
            BasicBlock rangeStart   = labelToBlock.get(range.start);
            BasicBlock rangeEnd     = labelToBlock.get(range.end);
            BasicBlock rangeHandler = labelToBlock.get(range.handler);
            if (rangeStart == null || rangeEnd == null || rangeHandler == null) {
                continue;
            }

            Integer startOff = blockOffsets.get(rangeStart);
            Integer endOff   = blockOffsets.get(rangeEnd);
            if (startOff == null || endOff == null || startOff >= endOff) {
                // Offset tracking did not produce a usable interval.
                // Fall back to the pre-fix reachability-based body. See the
                // block comment above.
                range.body = GraphUtils.getBlocksBetween(
                        rangeStart, rangeEnd, rangeHandler);
                continue;
            }

            List<BasicBlock> body = new ArrayList<>();
            for (Map.Entry<BasicBlock, Integer> e : blockOffsets.entrySet()) {
                BasicBlock b = e.getKey();
                if (b == rangeHandler) continue;
                int off = e.getValue();
                if (off >= startOff && off < endOff) {
                    body.add(b);
                }
            }
            range.body = body;
        }

        // NOTE: TryCatchHandler.handle() is deliberately NOT called.
        //
        // The same false-edge defect as in the body computation above lived
        // inside TryCatchHandler.handle(): it recomputed the body via
        // GraphUtils.getBlocksBetween and added an exceptional successor
        // from EVERY block in that (over-approximated) body — including
        // blocks with no throwing instructions. addExceptionalEdges() below
        // already adds the edges precisely (only from blocks that actually
        // contain a throwing instruction or throwing terminator), and it
        // uses the corrected range.body. Calling TryCatchHandler.handle()
        // in addition would re-introduce the over-approximation it was
        // meant to avoid.
        currentFunction.setTryCatchRanges(tryCatchRanges);
        addExceptionalEdges();
    }

    private void addExceptionalEdges() {
        for (TryCatchRange range : tryCatchRanges) {
            BasicBlock handlerBlock = labelToBlock.get(range.handler);
            if (handlerBlock == null) continue;

            // range.body was computed in visitEnd() before any handler edge
            // existed in the CFG, so it does not contain this handler nor any
            // sibling handler. Recomputing the body here — as the previous
            // revision did — would escape into the handlers of every range
            // that was processed before this one, because by now those
            // handlers are reachable from the body via exceptional edges.
            if (range.body == null) {
                // Defensive: a TryCatchRange with no precomputed body can only
                // arise if the translator was constructed outside the normal
                // visitEnd() path. Recompute from the current CFG — best
                // effort, and still guarded by the handler exclusion below.
                BasicBlock startBlock = labelToBlock.get(range.start);
                BasicBlock endBlock   = labelToBlock.get(range.end);
                if (startBlock == null || endBlock == null) continue;
                range.body = GraphUtils.getBlocksBetween(
                        startBlock, endBlock, handlerBlock);
            }

            List<? extends BasicBlock> jnLoop8 = range.body;
            for (BasicBlock block : jnLoop8) {
                if (block == handlerBlock) continue;
                for (int instIdx1 = 0; instIdx1 < block.getInstructions().size(); instIdx1++) { Instruction inst = block.getInstructions().get(instIdx1);
                    if (inst.canThrow()) {
                        block.addExceptionalSuccessor(handlerBlock);
                    }
                }
                Terminator term = block.getTerminator();
                if (term != null && term.canThrow()) {
                    block.addExceptionalSuccessor(handlerBlock);
                }
            }
        }
    }

    private BasicBlock getOrCreateBlock(Label label, int expectedHeight) {
        BasicBlock saved = builder.currentBlock();
        BasicBlock block = labelToBlock.get(label);
        if (block == null) {
            block = builder.createBlock(blockName(label));
            labelToBlock.put(label, block);

            labelStackHeight.put(label, expectedHeight);
            labelStackTypes.put(label, frame.snapshotStackTypesFromBottom(expectedHeight));
            if (expectedHeight > 0) {
                labelStackBase.put(label, nextSyntheticLocal);
                nextSyntheticLocal += expectedHeight;
            }
        }
        if (saved != null) {
            builder.setCurrentBlock(saved);
        }
        return block;
    }

    private static Type primitiveArrayLoadType(int opcode) {
        return switch (opcode) {
            case Opcodes.IALOAD -> Type.INT;
            case Opcodes.LALOAD -> Type.LONG;
            case Opcodes.FALOAD -> Type.FLOAT;
            case Opcodes.DALOAD -> Type.DOUBLE;
            case Opcodes.BALOAD -> Type.BYTE;
            case Opcodes.CALOAD -> Type.CHAR;
            case Opcodes.SALOAD -> Type.SHORT;
            default -> null;
        };
    }

    private void emitStackStoresForTarget(Label label) {
        Integer base = labelStackBase.get(label);
        Integer height = labelStackHeight.get(label);
        if (base == null || height == null || height == 0) return;

        List<Type> slotTypes = labelStackTypes.get(label);
        List<Value> stack = frame.snapshotStackFromBottom();
        if (stack.size() < height) {
            log.warn("Stack underflow while materialising slots for {}: "
                    + "expected height {}, got {}",
                label, height, stack.size());
        }
        int start = Math.max(0, stack.size() - height);
        for (int i = 0; i < height; i++) {
            Value v = (start + i) < stack.size()
                ? stack.get(start + i)
                : new UndefinedValue(Type.UNKNOWN);
            Type slotType = (slotTypes != null && i < slotTypes.size()) ? slotTypes.get(i) : null;
            builder.createStore(v, base + i,
                slotType != null && slotType.isPrimitive() ? slotType : v.getType());
        }
    }

    private void emitStackLoadsForLabel(Label label) {
        Integer height = labelStackHeight.get(label);
        if (height == null) return;

        frame.clear();
        if (height == 0) return;

        int base = labelStackBase.get(label);
        List<Type> types = labelStackTypes.get(label);
        for (int i = 0; i < height; i++) {
            Type t = (types != null && i < types.size()) ? types.get(i) : Type.UNKNOWN;
            Instruction load = builder.createLoad(base + i, t);
            frame.push(load.getResult());
        }
    }

    private BasicBlock createNextBlock() {
        BasicBlock saved = builder.currentBlock();
        BasicBlock block = builder.createBlock("block" + currentFunction.getBlocks().size());
        if (saved != null) {
            builder.setCurrentBlock(saved);
        }
        return block;
    }

    private Type typeOfLoad(int opcode, int var) {
        return switch (opcode) {
            case Opcodes.ILOAD -> Type.INT;
            case Opcodes.LLOAD -> Type.LONG;
            case Opcodes.FLOAD -> Type.FLOAT;
            case Opcodes.DLOAD -> Type.DOUBLE;
            case Opcodes.ALOAD -> {
                Value local = frame.getLocal(var);
                if (local != null) {
                    Type lt = local.getType();
                    if (!lt.isUnknown() && !lt.isNull()) {
                        yield lt;
                    }
                }
                yield Type.reference("java/lang/Object");
            }
            default -> Type.UNKNOWN;
        };
    }

    /**
     * Returns the declared type of the JVM local slot written by
     * {@code opcode}.
     *
     * <p>The JVM has exactly five store opcodes, one per declared slot
     * type, and no others: ISTORE (int), LSTORE (long), FSTORE (float),
     * DSTORE (double), ASTORE (reference). A slot written by ISTORE is an
     * int slot for the rest of its live range, regardless of whether the
     * value being stored came from an arithmetic op, an I2B narrowing, a
     * BALOAD, or a literal. Symmetrically, a slot is always read back
     * through the load opcode that corresponds to its declared type, and
     * the two must agree on the width of the value that flows through.</p>
     *
     * <p>ASTORE is the one case where the opcode does not pin the slot to
     * a single concrete reference type: every reference, array, and null
     * shares the same LLVM representation, and the value's own type is
     * preserved when it is a real reference. For null and for the rare
     * UNKNOWN placeholder the fallback is {@code java/lang/Object}, which
     * is what {@link #typeOfLoad} already uses for the same cases.</p>
     */
    private Type typeOfStore(int opcode, Value val) {
        return switch (opcode) {
            case Opcodes.ISTORE -> Type.INT;
            case Opcodes.LSTORE -> Type.LONG;
            case Opcodes.FSTORE -> Type.FLOAT;
            case Opcodes.DSTORE -> Type.DOUBLE;
            case Opcodes.ASTORE -> {
                Type vt = val.getType();
                if (vt.isNull() || vt.isUnknown()) {
                    yield Type.reference("java/lang/Object");
                }
                yield vt;
            }
            default -> val.getType();
        };
    }

    private Opcode mapIfOpcode(int opcode) {
        return switch (opcode) {
            case Opcodes.IFEQ, Opcodes.IF_ICMPEQ, Opcodes.IF_ACMPEQ -> Opcode.EQ;
            case Opcodes.IFNE, Opcodes.IF_ICMPNE, Opcodes.IF_ACMPNE -> Opcode.NE;
            case Opcodes.IFLT, Opcodes.IF_ICMPLT -> Opcode.LT;
            case Opcodes.IFGE, Opcodes.IF_ICMPGE -> Opcode.GE;
            case Opcodes.IFGT, Opcodes.IF_ICMPGT -> Opcode.GT;
            case Opcodes.IFLE, Opcodes.IF_ICMPLE -> Opcode.LE;
            default -> Opcode.EQ;
        };
    }
}