package io.github.kubyk01.application.service.compiler;

import io.github.kubyk01.application.service.codegen.llvm.HotCode;
import io.github.kubyk01.application.service.reload.ApplicationPatch;
import io.github.kubyk01.application.service.reload.ReloadRefusedException;
import io.github.kubyk01.application.service.reload.Snapshot;
import io.github.kubyk01.domain.ir.TargetPlatform;
import org.junit.jupiter.api.Test;
import org.junit.jupiter.api.condition.EnabledOnOs;
import org.junit.jupiter.api.condition.OS;
import org.junit.jupiter.api.io.TempDir;

import java.nio.file.Files;
import java.nio.file.Path;
import java.util.ArrayList;
import java.util.List;
import java.util.Set;
import java.util.concurrent.TimeUnit;

import static org.junit.jupiter.api.Assertions.*;
import static org.junit.jupiter.api.Assumptions.assumeTrue;

class ApplicationHotCodeTest {
    private static final String IR = TargetPlatform.ofTriple("x86_64-pc-windows-msvc").preamble() + """
        @bias = external global i32
        declare i32 @plus(i32)
        define i32 @fn_Test_value(i32 %param_0) "frame-pointer"="all" {
        entry:
          %x = mul i32 %param_0, 3
          %y = call i32 @plus(i32 %x)
          %b = load i32, ptr @bias
          %z = add i32 %y, %b
          ret i32 %z
        }
        """;

    @Test
    void selectsOnlyImplementedBackends() {
        boolean enabled = !"off".equalsIgnoreCase(System.getProperty("jnative.jit"));
        for (String triple : List.of("x86_64-pc-linux-gnu", "aarch64-unknown-linux-gnu", "i686-pc-linux-gnu", "riscv64-unknown-linux-gnu",
                "powerpc64le-unknown-linux-gnu", "s390x-ibm-linux-gnu", "armv7-unknown-linux-gnueabihf", "x86_64-pc-windows-msvc",
                "aarch64-pc-windows-msvc")) {
            assertEquals(enabled, HotCode.regions(TargetPlatform.ofTriple(triple)), triple);
            assertFalse(HotCode.application(TargetPlatform.ofTriple(triple)), triple);
        }
        for (String triple : List.of("x86_64-apple-darwin", "arm64-apple-darwin", "powerpc64-unknown-linux-gnu", "i686-pc-windows-msvc")) {
            assertEquals(enabled, HotCode.application(TargetPlatform.ofTriple(triple)), triple);
            assertFalse(HotCode.regions(TargetPlatform.ofTriple(triple)), triple);
        }
        assertFalse(HotCode.supports(TargetPlatform.ofTriple("x86_64-w64-windows-gnu")));
    }

    @Test
    void keepsGuardsOutOfJitCodeAndCompletesPatches(@TempDir Path temp) throws Exception {
        Path input = Files.createDirectory(temp.resolve("ir")).resolve("_application.ll");
        Files.writeString(input, IR);
        var units = new ArrayList<>(List.of(input));
        Snapshot snapshot = Snapshot.create(temp.resolve("app.exe"));
        ApplicationHotCode.prepare(units, temp, snapshot);
        assertEquals(IR, Files.readString(temp.resolve("application.ir")));
        assertTrue(Files.readString(units.getFirst()).contains("load atomic ptr"));
        Files.writeString(input, IR.replace("fn_Test_value", "fn_Other"));
        String patch = patch(snapshot, input);
        assertTrue(patch.contains("@fn_Other(i32 %param_0)"));
        assertTrue(patch.contains("@fn_Test_value(i32 %param_0)"), "the program still has the old method");

        Path library = input.resolveSibling("_library.ll");
        Files.writeString(library, """
            %Pair = type { i32, i32 }
            @offsets = constant [2 x i32] [
              i32 1, i32 2
            ]
            declare i32 @plus(i32)
            define weak i32 @fn_Lib_native(i32 %a) {
              ret i32 0
            }
            define i32 @fn_Lib_twice(i32 %a) {
              %p = getelementptr %Pair, ptr @offsets, i32 0, i32 1
              %b = load i32, ptr %p
              %c = call i32 @plus(i32 %b)
              ret i32 %c
            }
            """);
        Files.writeString(input, IR.replace("@plus", "@fn_Lib_twice"));
        patch = patch(snapshot, input);
        for (String line : List.of("define i32 @fn_Lib_twice(", "@offsets = constant", "%Pair = type", "declare i32 @plus(")) {
            assertEquals(2, patch.split(java.util.regex.Pattern.quote(line), -1).length, line);
        }
        assertFalse(patch.contains("declare i32 @fn_Lib_twice("));
        Files.writeString(input, IR.replace("@plus", "@fn_Lib_native"));
        assertThrows(ReloadRefusedException.class, () -> patch(snapshot, input));
        Files.writeString(input, IR.replace("@bias", "@gv_Lib_new"));
        assertThrows(ReloadRefusedException.class, () -> patch(snapshot, input));
    }

    private static String patch(Snapshot snapshot, Path input) throws Exception {
        return new String(ApplicationPatch.build(snapshot, input.getParent(), "_application.ll", Set.of()));
    }

    @Test
    @EnabledOnOs(OS.WINDOWS)
    void jitAndReloadInOneProcess(@TempDir Path dir) throws Exception {
        Path llvm = Path.of(System.getenv("ProgramFiles"), "LLVM", "bin");
        assumeTrue(Files.exists(llvm.resolve("LLVM-C.dll")) && Files.exists(llvm.resolve("clang.exe")));
        Path input = Files.createDirectory(dir.resolve("ir")).resolve("_application.ll");
        Files.writeString(input, IR);
        var units = new ArrayList<>(List.of(input));
        Path exe = dir.resolve("app.exe");
        Snapshot snapshot = Snapshot.create(exe);
        Path worker = ApplicationHotCode.prepare(units, dir, snapshot);
        Path jit = Files.createDirectories(dir.resolve("jnative_runtime/jit"));
        try (var source = getClass().getResourceAsStream("/jnative_runtime/jit/application.c")) {
            Files.copy(source, jit.resolve("application.c"));
        }
        Path main = Files.writeString(dir.resolve("main.c"), """
            #include <windows.h>
            #include <stdint.h>
            #include <stdio.h>
            int bias = 4;
            int plus(int n) { return n+1; }
            uintptr_t (*__jnative_moved_code)(uintptr_t);
            extern int fn_Test_value(int);
            extern void **jn_app_targets;
            void *__jnative_make_string_obj(const char *bytes, int32_t length) { return 0; }
            void *__jnative_make_string_mutf8(const uint8_t *bytes, int32_t length) { return 0; }
            void *__jnative_string_intern(void *string) { return string; }
            void __jnative_rc_pin(void *object) {}
            int main(void) {
                for (int i=0; i<12000; i++) if (fn_Test_value(10)!=35) return 1;
                while (!__atomic_load_n(&jn_app_targets, __ATOMIC_ACQUIRE)) Sleep(10);
                if (fn_Test_value(10)!=35) return 2;
                fclose(fopen("ready","w"));
                while (fn_Test_value(10)==35) Sleep(10);
                return fn_Test_value(10)==75 ? 0 : 3;
            }
            """);
        var command = new ArrayList<>(List.of(llvm.resolve("clang.exe").toString(), "-O2", "-flto=thin", "-fuse-ld=lld",
            "-D_CRT_SECURE_NO_WARNINGS", "-ladvapi32", main.toString(), worker.toString(), "-o", exe.toString()));
        for (Path unit : units) command.add(unit.toString());
        Process build = new ProcessBuilder(command).directory(dir.toFile()).redirectErrorStream(true).start();
        String diagnostics = new String(build.getInputStream().readAllBytes());
        assertEquals(0, build.waitFor(), diagnostics);
        var run = new ProcessBuilder(exe.toString()).directory(dir.toFile()).redirectErrorStream(true);
        run.environment().put("JN_RELOAD", "on");
        run.environment().remove("JN_JIT");
        Process app = run.start();
        try {
            for (int i = 0; i < 200 && app.isAlive() && !Files.exists(dir.resolve("ready")); i++) Thread.sleep(50);
            assertTrue(Files.exists(dir.resolve("ready")), "JIT failed to install");
            assertThrows(ReloadRefusedException.class, () -> ApplicationHotCode.send(snapshot, new byte[36]));
            Files.writeString(input, IR.replace(", 3", ", 7"));
            ApplicationHotCode.send(snapshot, patch(snapshot, input).getBytes());
            assertTrue(app.waitFor(10, TimeUnit.SECONDS));
            assertEquals(0, app.exitValue(), new String(app.getInputStream().readAllBytes()));
        } finally {
            if (app.isAlive()) app.destroyForcibly().waitFor();
        }
    }
}
