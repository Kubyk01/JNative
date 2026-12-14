package io.github.kubyk01.application.service.analyzer.ssa;

import io.github.kubyk01.domain.analyzer.dependencyresolver.MethodReference;
import org.junit.jupiter.api.Test;

import static org.junit.jupiter.api.Assertions.*;

class LambdaIdTest {
    @Test
    void lambdaNamesDependOnlyOnMethodAndLocalSite() {
        var method = new MethodReference("a/B", "run", "()V");
        String id = MethodTranslator.lambdaId(method, 0);
        assertNotEquals(id, MethodTranslator.lambdaId(method, 1));
        assertNotEquals(id, MethodTranslator.lambdaId(new MethodReference("a_B", "run", "()V"), 0));
        assertNotEquals(id, MethodTranslator.lambdaId(new MethodReference("a/B", "run", "(I)V"), 0));
        assertEquals(id, MethodTranslator.lambdaId(new MethodReference("a/B", "run", "()V"), 0));
        assertTrue(id.matches("[a-z0-9_]+"));
    }
}
