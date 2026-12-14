package io.github.kubyk01.application.service.codegen.llvm;

import org.junit.jupiter.api.Test;
import org.junit.jupiter.api.condition.EnabledIfSystemProperty;

import java.io.IOException;
import java.nio.file.Files;
import java.nio.file.Path;
import java.util.HashSet;
import java.util.regex.Pattern;

import static org.junit.jupiter.api.Assertions.assertTrue;

class LambdaCaptureOrderTest {
    private static final Pattern HOLD = Pattern.compile(
            "@__jnative_rc_hold\\([^,]+,\\s*(?:i8\\*|ptr)\\s+(%[-.a-zA-Z0-9_]+)\\s*\\)");
    private static final Pattern CAPTURE = Pattern.compile(
            "@__jnative_rc_capture\\(\\s*(?:i8\\*|ptr)\\s+(%[-.a-zA-Z0-9_]+)\\s*,");

    // Point jnative.test.ir at unoptimized, RC-enabled JNative output with capturing lambdas.
    @Test
    @EnabledIfSystemProperty(named = "jnative.test.ir", matches = ".+")
    void holdsClosureBeforeRegisteringItsCaptureEdges() throws IOException {
        int captures = 0;
        try (var files = Files.walk(Path.of(System.getProperty("jnative.test.ir")))) {
            var units = files.filter(p -> p.toString().endsWith(".ll") && Files.isRegularFile(p))
                    .iterator();
            while (units.hasNext()) {
                Path unit = units.next();
                var held = new HashSet<String>();
                try (var reader = Files.newBufferedReader(unit)) {
                    int number = 0;
                    for (String line; (line = reader.readLine()) != null; ) {
                        number++;
                        if (line.startsWith("define ")) held.clear();
                        if (!line.contains("call void @__jnative_rc_")) continue;
                        var hold = HOLD.matcher(line);
                        if (hold.find()) held.add(hold.group(1));
                        var capture = CAPTURE.matcher(line);
                        if (capture.find()) {
                            assertTrue(held.contains(capture.group(1)),
                                    unit + ":" + number + " capture precedes closure hold for " + capture.group(1));
                            captures++;
                        }
                    }
                }
            }
        }
        assertTrue(captures > 0, "Expected at least one captured reference in generated IR");
    }
}
