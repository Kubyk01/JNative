package io.github.kubyk01.application.service.compiler;

import org.junit.jupiter.api.Test;
import org.junit.jupiter.api.condition.EnabledOnOs;
import org.junit.jupiter.api.condition.OS;
import org.junit.jupiter.api.io.TempDir;

import java.nio.file.Files;
import java.nio.file.Path;
import java.util.concurrent.TimeUnit;

import static org.junit.jupiter.api.Assertions.*;

@EnabledOnOs(OS.LINUX)
class ReconciliationTest {
    @TempDir Path temp;

    @Test
    void retainsLiveRootsAndReclaimsReleasedObjectsInBothModes() throws Exception {
        String runtime = "src/main/resources";
        String platform = runtime + "/jnative_portability";
        String exe = temp.resolve("reconciliation").toString();
        run(new ProcessBuilder("clang", "-O2", "-fno-pie", "-no-pie",
                "-ffunction-sections", "-fdata-sections", "-Wl,--gc-sections",
                "-I" + runtime, "-I" + platform, "src/test/c/reconciliation.c",
                platform + "/jnative_portability_posix.c", platform + "/jnative_platform.c",
                "-pthread", "-ldl", "-lm", "-o", exe));
        for (String mode : new String[]{"1", "0"}) {
            ProcessBuilder pb = new ProcessBuilder(exe);
            pb.environment().put("JNATIVE_ASYNC_RECON", mode);
            run(pb);
        }
    }

    private void run(ProcessBuilder pb) throws Exception {
        Path log = temp.resolve("output");
        Process child = pb.redirectErrorStream(true).redirectOutput(log.toFile()).start();
        try {
            assertTrue(child.waitFor(60, TimeUnit.SECONDS), "Reconciliation test timed out");
            assertEquals(0, child.exitValue(), pb.command() + " " + Files.readString(log));
        } finally {
            if (child.isAlive()) child.destroyForcibly();
        }
    }

}
