package io.github.kubyk01;

import io.github.kubyk01.adapter.driving.CLI;
import io.github.kubyk01.application.service.Orchestrator;
import io.github.kubyk01.application.service.compiler.Compiler;
import io.github.kubyk01.application.service.inspector.Inspector;
import io.github.kubyk01.application.service.reload.Reloader;
import io.github.kubyk01.port.primary.InspectorPort;
import io.github.kubyk01.port.primary.OrchestratorPort;
import io.github.kubyk01.port.secondary.CompilerPort;
import picocli.CommandLine;
import reactor.core.Exceptions;
import reactor.core.scheduler.Schedulers;

public class JNative {

    public static void main(String[] args) {
        // Reactor drops such an error without a signal, and the main thread would wait for the lost worker for ever.
        Schedulers.onHandleError((thread, error) -> {
            if (!Exceptions.isJvmFatal(error)) return;
            try {
                System.err.println(error instanceof OutOfMemoryError
                    ? "JNative ran out of memory. Give Java more of it with -Xmx" : "JNative stopped: " + error);
            } finally {
                Runtime.getRuntime().halt(1);
            }
        });
        InspectorPort inspector = new Inspector();
        CompilerPort compiler = new Compiler();
        OrchestratorPort orchestrator = new Orchestrator(compiler);
        CLI cli = new CLI(inspector, orchestrator, new Reloader(orchestrator));

        int exitCode = new CommandLine(cli).execute(args);
        System.exit(exitCode);
    }
}