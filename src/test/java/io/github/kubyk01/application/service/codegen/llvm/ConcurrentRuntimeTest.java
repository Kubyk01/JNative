package io.github.kubyk01.application.service.codegen.llvm;

import io.github.kubyk01.application.service.analyzer.dependencyresolver.DependencyResolver;
import io.github.kubyk01.application.service.codegen.llvm.nativepolymorphicfunctionresolver.PolymorphicResolver;
import io.github.kubyk01.application.service.codegen.llvm.nativepolymorphicfunctionresolver.VarHandleTargetResolver;
import io.github.kubyk01.domain.ir.Function;
import io.github.kubyk01.domain.ir.Parameter;
import io.github.kubyk01.domain.ir.Type;
import org.junit.jupiter.api.Test;

import java.util.List;

import static org.junit.jupiter.api.Assertions.*;

class ConcurrentRuntimeTest {
    @Test
    void resolvesProbeEvenWhenLookupComesFromPrivilegedAction() {
        var resolver = new VarHandleTargetResolver(new DependencyResolver());
        assertEquals(new VarHandleTargetResolver.Target(VarHandleTargetResolver.Kind.INSTANCE_FIELD,
                        "java/lang/Thread", "threadLocalRandomProbe", Type.INT),
                resolver.resolve("java/util/concurrent/atomic/Striped64", "THREAD_PROBE"));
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
