package io.github.kubyk01.port.primary;

import io.github.kubyk01.application.service.reload.Snapshot;
import io.github.kubyk01.domain.ir.TargetPlatform;

import java.io.IOException;
import java.nio.file.Path;
import java.util.Set;

public interface OrchestratorPort {

    void analyze(Path path,
                 String entryClass,
                 String entryMethod,
                 String entryDescriptor,
                 boolean showClasses,
                 boolean showAlias,
                 boolean showEscape,
                 boolean showLifetime,
                 boolean showDestructor,
                 boolean enableReachability,
                 boolean showReachability,
                 String outputFile,
                 boolean noCompile,
                 boolean includeSystem,
                 String debugName,
                 int cores,
                 int optimizationLevel,
                 String ltoMode,
                 TargetPlatform targetPlatform,
                 boolean snapshot);

    /** Compiles the units of a changed program; {@code everything}: also those that did not change. */
    interface ReloadBuild {
        Snapshot.Rebuilt compile(Path work, boolean everything) throws IOException, InterruptedException;
    }

    /** Analyzes a changed version of a running program; its units are written to {@code generated}. */
    ReloadBuild rebuild(Snapshot snapshot, Path input, Set<String> newMethods, Path generated, int cores);
}