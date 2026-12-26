package io.github.kubyk01.port.secondary;

import io.github.kubyk01.application.service.analyzer.dependencyresolver.DependencyResolver;
import io.github.kubyk01.application.service.codegen.llvm.ReceiverProfile;
import io.github.kubyk01.application.service.reload.Snapshot;
import io.github.kubyk01.domain.ir.Module;
import io.github.kubyk01.domain.ir.TargetPlatform;

import java.io.IOException;
import java.nio.file.Path;
import java.util.List;
import java.util.Set;

public interface CompilerPort {

    void compileAndLink(List<Path> llPaths,
                        Path exePath,
                        Set<String> usedSystemClasses,
                        Module module,
                        DependencyResolver resolver,
                        int cores,
                        int optimizationLevel,
                        String ltoMode,
                        TargetPlatform targetPlatform,
                        Snapshot snapshot)
        throws IOException, InterruptedException;

    /**
     * Repeats the build of a snapshot with the units that differ now, or with all units. The result lies in
     * {@code work} and in the cache of the snapshot.
     */
    Snapshot.Rebuilt relink(Path generated, List<Path> llPaths, Set<String> usedSystemClasses, Module module, DependencyResolver resolver,
                            int cores, Snapshot snapshot, Path work, boolean everything)
        throws IOException, InterruptedException;

    /** What the build knows about the receivers of calls from {@code -Djnative.pgoUse}, or that it records them. */
    ReceiverProfile receivers(TargetPlatform targetPlatform, String ltoMode) throws IOException, InterruptedException;

    boolean hasNativeSupport(String className);

    /**
     * Discovers the platform native shared objects that provide the JNI
     * symbols the module needs, by intersecting each library's exported
     * symbol set with the set of JNI natives in {@code module}. Returns
     * the libraries to append to the link command, in a deterministic
     * order.
     */
    List<Path> collectNativeLibraries(Module module,
                                      DependencyResolver resolver,
                                      TargetPlatform targetPlatform)
        throws IOException;
}
