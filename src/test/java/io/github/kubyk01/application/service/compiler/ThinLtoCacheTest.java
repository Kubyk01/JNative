package io.github.kubyk01.application.service.compiler;

import org.junit.jupiter.api.Test;
import org.junit.jupiter.api.condition.EnabledOnOs;
import org.junit.jupiter.api.condition.OS;
import org.junit.jupiter.api.io.TempDir;

import java.io.IOException;
import java.nio.file.Files;
import java.nio.file.Path;
import java.util.ArrayList;
import java.util.List;
import java.util.Set;
import java.util.stream.Collectors;

import static org.junit.jupiter.api.Assertions.*;
import static org.junit.jupiter.api.Assumptions.assumeTrue;

class ThinLtoCacheTest {
    @TempDir Path temp;

    @Test
    void dataChangesStayOutsideTheThinLtoIndex() {
        for (String file : List.of("_resources.ll", "jnative_runtime_files.c", "_globals7_0.data.ll")) {
            assertEquals("-fno-lto", Compiler.unitLtoFlag("-flto=thin", file, false));
            assertEquals("-flto=full", Compiler.unitLtoFlag("-flto=full", file, false));
        }
        assertEquals("-flto=thin", Compiler.unitLtoFlag("-flto=thin", "_globals7_0.ll", false));
        assertEquals("-flto=thin", Compiler.unitLtoFlag("-flto=thin", "_module.ll", false));
    }

    @Test
    @EnabledOnOs(OS.LINUX)
    void changingWorkspaceReusesBothModulesAndEditingOneRebuildsIt() throws Exception {
        assumeTrue(available("clang") && available("ld.lld"));
        Set<Path> cold = build(1);
        assertEquals(2, cold.size());
        assertEquals(cold, build(1));
        Set<Path> changed = build(2);
        assertTrue(changed.containsAll(cold));
        assertEquals(3, changed.size());
    }

    private Set<Path> build(int value) throws Exception {
        Path dir = Files.createTempDirectory(temp, "jnative_build_");
        Path cache = temp.resolve("cache");
        Files.writeString(dir.resolve("main.c"), "int main(void) { return " + value + "; }");
        Files.writeString(dir.resolve("other.c"), "const char *name(void) { return __FILE__; }");
        List<String> link = new ArrayList<>(List.of("clang", "-fuse-ld=lld", "-flto=thin",
                "-rdynamic", "-Xlinker", "--thinlto-cache-dir=" + cache));
        for (String file : List.of("main.c", "other.c")) {
            Path object = dir.resolve(file + ".o");
            var flags = new ArrayList<>(List.of("clang", "-c", "-g", "-O3", "-flto=thin"));
            check(Compiler.compileProcess(flags, dir.resolve(file), object, dir));
            link.add(object.toString());
        }
        Path executable = dir.resolve("probe");
        link.addAll(List.of("-o", executable.toString()));
        check(new ProcessBuilder(link));
        assertEquals(value, new ProcessBuilder(executable.toString()).start().waitFor());
        try (var files = Files.list(cache)) {
            return files.filter(p -> p.getFileName().toString().startsWith("llvmcache-"))
                    .collect(Collectors.toSet());
        }
    }

    private static void check(ProcessBuilder command) throws Exception {
        Process process = command.redirectErrorStream(true).start();
        String output = new String(process.getInputStream().readAllBytes());
        assertEquals(0, process.waitFor(), output);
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
