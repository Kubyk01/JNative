package io.github.kubyk01.application.service.codegen.llvm;

import io.github.kubyk01.application.service.analyzer.dependencyresolver.DependencyResolver;
import io.github.kubyk01.application.service.codegen.llvm.nativepolymorphicfunctionresolver.PolymorphicResolver;
import io.github.kubyk01.application.service.codegen.llvm.nativepolymorphicfunctionresolver.VarHandleTargetResolver;
import io.github.kubyk01.domain.ir.Function;
import io.github.kubyk01.domain.ir.BasicBlock;
import io.github.kubyk01.domain.ir.Instruction;
import io.github.kubyk01.domain.ir.Opcode;
import io.github.kubyk01.domain.ir.ReturnTerminator;
import io.github.kubyk01.domain.ir.Temporary;
import io.github.kubyk01.domain.ir.Parameter;
import io.github.kubyk01.domain.ir.Type;
import org.junit.jupiter.api.Test;

import java.lang.invoke.MethodHandles;
import java.lang.invoke.VarHandle;
import java.security.AccessController;
import java.security.PrivilegedAction;
import java.util.List;

import static org.junit.jupiter.api.Assertions.*;

class ConcurrentRuntimeTest {
    @Test
    void forwardOnlyCastsOfCallerRootedArguments() {
        var type = Type.reference("java/lang/Object");
        var f = new Function("bridge", type);
        var arg = new Parameter(type, 0);
        f.addParameter(arg);
        var block = new BasicBlock("entry");
        f.addBlock(block);
        f.setEntryBlock(block);
        var cast = new Instruction(Opcode.CHECKCAST);
        cast.addOperand(arg);
        cast.setResult(new Temporary(type));
        block.addInstruction(cast);
        var call = new Instruction(Opcode.VIRTUAL_CALL);
        call.addOperand(cast.getResult());
        call.setResult(new Temporary(type));
        call.setRcHold(0);
        f.setRcHolds(1);
        block.addInstruction(call);
        block.addInstruction(new Instruction(Opcode.NOP));
        block.setTerminator(new ReturnTerminator(call.getResult()));
        assertTrue(LlvmFunctionEmitter.canForwardReturn(f));
        cast.setRcHold(1);
        f.setRcHolds(2);
        assertFalse(LlvmFunctionEmitter.canForwardReturn(f));
    }

    // Recent JDKs use SharedSecrets instead of Striped64.THREAD_PROBE.
    @SuppressWarnings("removal")
    private static class ProbeHolder {
        private int probe;
        private static final VarHandle PROBE;

        static {
            try {
                var lookup = AccessController.doPrivileged(
                        (PrivilegedAction<MethodHandles.Lookup>) () -> MethodHandles.lookup());
                PROBE = lookup.findVarHandle(ProbeHolder.class, "probe", int.class);
            } catch (ReflectiveOperationException e) {
                throw new ExceptionInInitializerError(e);
            }
        }
    }

    @Test
    void resolvesProbeEvenWhenLookupComesFromPrivilegedAction() {
        var resolver = new VarHandleTargetResolver(new DependencyResolver());
        String holder = ProbeHolder.class.getName().replace('.', '/');
        assertEquals(new VarHandleTargetResolver.Target(VarHandleTargetResolver.Kind.INSTANCE_FIELD,
                        holder, "probe", Type.INT),
                resolver.resolve(holder, "PROBE"));
    }

    @Test
    void integerGetterCannotTreatThreadAsByteArrayAndIndex() {
        var resolver = new PolymorphicResolver();
        String owner = "java/lang/invoke/VarHandle";
        resolver.loadFromClass(owner);
        assertNull(resolver.findBestMatch(owner, "get", Type.INT, List.of(Type.reference("java/lang/Thread"))));
        assertEquals("__jnative_fn_java_lang_invoke_VarHandle_get___BI_I",
                resolver.findBestMatch(owner, "get", Type.INT, List.of(Type.array(Type.BYTE), Type.INT))
                        .getFullFunctionName());
    }

    static String waitStub(String owner) {
        Function fn = new Function("Java_io_netty_channel_epoll_Native_epollWait", Type.INT);
        fn.setOwnerClass(owner);
        fn.setStaticJniNative(true);
        fn.setJniMethodName("epollWait");
        fn.setJniDescriptor("(IJII)I");
        for (Type type : List.of(Type.INT, Type.LONG, Type.INT, Type.INT)) {
            fn.addParameter(new Parameter(type, fn.getParameters().size()));
        }
        return LlvmGenerator.emitJniTrampoline(fn);
    }

    @Test
    void onlyMarksTheBlockingNativeCall() {
        String ir = waitStub("io/netty/channel/epoll/Native");
        int begin = ir.indexOf("@__jnative_block_begin");
        int call = ir.indexOf("call i32 %fn");
        int end = ir.indexOf("@__jnative_block_end");
        assertTrue(begin > ir.indexOf("@__jnative_jni_resolve") && begin < call && call < end);
        assertFalse(waitStub("other/Native").contains("@__jnative_block_begin"));
    }
}
