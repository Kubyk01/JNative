package io.github.kubyk01.application.service.compiler;

import org.junit.jupiter.api.Test;

import static org.junit.jupiter.api.Assertions.*;

class CompilerLinkTest {
    @Test
    void preservesDistinctCallerAddressesOnMsvc() {
        for (String mode : new String[]{"-flto=thin", "-flto=full", "-fno-lto"}) {
            var flags = Compiler.linkerOptimizationFlags(true, 3, 12, mode);
            assertTrue(flags.contains("-Wl,/opt:noicf"));
            assertTrue(flags.contains("-Wl,/threads:12"));
            assertFalse(Compiler.linkerOptimizationFlags(false, 3, 12, mode).contains("-Wl,/opt:noicf"));
        }
    }
}
