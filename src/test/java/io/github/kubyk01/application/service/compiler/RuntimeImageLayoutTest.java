package io.github.kubyk01.application.service.compiler;

import io.github.kubyk01.domain.ir.TargetPlatform;
import org.junit.jupiter.api.Test;
import org.junit.jupiter.api.condition.EnabledOnOs;
import org.junit.jupiter.api.condition.OS;
import org.junit.jupiter.api.io.TempDir;

import java.io.IOException;
import java.nio.file.Files;
import java.nio.file.Path;
import java.util.ArrayList;
import java.util.List;

import static org.junit.jupiter.api.Assertions.*;
import static org.junit.jupiter.api.Assumptions.assumeTrue;

class RuntimeImageLayoutTest {
    @TempDir Path temp;

    @Test
    void leavesOtherTargetsUnchanged() throws IOException {
        for (String triple : List.of("riscv64-linux-gnu", "i686-pc-linux-gnu",
                "x86_64-apple-darwin", "x86_64-w64-windows-gnu")) {
            List<String> flags = new ArrayList<>();
            Compiler.appendRuntimeImageLayout(flags, TargetPlatform.ofTriple(triple), temp);
            assertTrue(flags.isEmpty(), triple);
        }
        // The program contains LLVM here, unless it has no JIT.
        boolean jit = !List.of("off", "application").contains(System.getProperty("jnative.jit", "").toLowerCase());
        for (String triple : List.of("aarch64-linux-gnu", "s390x-linux-gnu")) {
            List<String> flags = new ArrayList<>();
            Compiler.appendRuntimeImageLayout(flags, TargetPlatform.ofTriple(triple), temp);
            assertEquals(jit, !flags.isEmpty(), triple);
        }
    }

    @Test
    @EnabledOnOs(OS.LINUX)
    void hidesLiteralDataButRetainsRuntimeLookupsAndDirectReferences() throws Exception {
        assumeTrue(available("clang") && available("ld.lld"));
        assumeTrue(!Boolean.getBoolean("jnative.exportAllSymbols"));
        Path dir = Files.createDirectory(temp.resolve("visibility, test"));
        Files.writeString(dir.resolve("data.c"), """
                const char jstr_payload[] = "orders";
                const int refmethod_order = 73;
                const int __jnative_rcoff_Order = 4;
                int gv_Order_count = 3;
                int fn_Order_count(void) { return gv_Order_count; }
                """);
        Files.writeString(dir.resolve("lookup.c"), """
                #include <dlfcn.h>
                #include <string.h>
                extern const char jstr_payload[];
                extern const int refmethod_order;
                int main(void) {
                    if (strcmp(jstr_payload, "orders") || refmethod_order != 73) return 1;
                    if (dlsym(RTLD_DEFAULT, "jstr_payload") || dlsym(RTLD_DEFAULT, "refmethod_order")) return 2;
                    if (!dlsym(RTLD_DEFAULT, "__jnative_rcoff_Order")) return 3;
                    if (!dlsym(RTLD_DEFAULT, "gv_Order_count")) return 4;
                    int (*count)(void) = dlsym(RTLD_DEFAULT, "fn_Order_count");
                    return !count || count() != 3;
                }
                """);
        for (String mode : List.of("-fno-lto", "-flto=thin")) {
            var args = new ArrayList<>(List.of("clang", "-O3", mode, "-fuse-ld=lld",
                    "-rdynamic", "lookup.c", "data.c", "-ldl", "-o", "lookup"));
            Compiler.appendElfVisibility(args, TargetPlatform.ofTriple("x86_64-pc-linux-gnu"), dir);
            Process link = new ProcessBuilder(args).directory(dir.toFile()).redirectErrorStream(true).start();
            String output = new String(link.getInputStream().readAllBytes());
            assertEquals(0, link.waitFor(), output);
            assertEquals(3, new ProcessBuilder(dir.resolve("lookup").toString()).start().waitFor(), mode);
        }
    }

    @Test
    @EnabledOnOs(OS.LINUX)
    void largePayloadDoesNotDisplaceSmallModelGlobals() throws Exception {
        assumeTrue(List.of("amd64", "x86_64").contains(System.getProperty("os.arch")));
        assumeTrue(available("clang") && available("ld.lld"));
        Path dir = Files.createDirectory(temp.resolve("link, test"));
        Files.writeString(dir.resolve("image.s"), """
                .section .rodata.jnative_runtime,"a"
                .balign 16
                .globl jnative_runtime_data
                jnative_runtime_data:
                .byte 42
                .space 2097152
                .section .note.GNU-stack,""
                """);
        Files.writeString(dir.resolve("main.c"), """
                extern const unsigned char jnative_runtime_data[];
                volatile int marker;
                int main(void) { return marker || jnative_runtime_data[0] != 42; }
                """);
        // Start 1 MiB below the signed 32-bit boundary to exercise a 2 MiB image.
        List<String> command = new ArrayList<>(List.of("clang", "-fuse-ld=lld",
                "-fno-pie", "-no-pie", "-Wl,--image-base=0x7ff00000",
                "main.c", "image.s", "-o", "probe"));
        Compiler.appendRuntimeImageLayout(command, TargetPlatform.ofTriple("x86_64-pc-linux-gnu"), dir);
        Process link = new ProcessBuilder(command).directory(dir.toFile()).redirectErrorStream(true).start();
        String output = new String(link.getInputStream().readAllBytes());
        assertEquals(0, link.waitFor(), output);
        assertEquals(0, new ProcessBuilder(dir.resolve("probe").toString()).start().waitFor());
    }

    private static boolean available(String tool) throws InterruptedException {
        try {
            return new ProcessBuilder(tool, "--version").redirectOutput(ProcessBuilder.Redirect.DISCARD)
                    .redirectErrorStream(true).start().waitFor() == 0;
        } catch (IOException e) {
            return false;
        }
    }
}
