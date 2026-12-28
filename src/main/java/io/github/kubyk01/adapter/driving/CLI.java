package io.github.kubyk01.adapter.driving;

import io.github.kubyk01.application.service.reload.ReloadRefusedException;
import io.github.kubyk01.domain.inspector.ClassInfo;
import io.github.kubyk01.domain.inspector.FieldInfo;
import io.github.kubyk01.domain.inspector.InspectionResult;
import io.github.kubyk01.domain.inspector.MethodInfo;
import io.github.kubyk01.domain.ir.TargetPlatform;
import io.github.kubyk01.port.primary.InspectorPort;
import io.github.kubyk01.port.primary.OrchestratorPort;
import io.github.kubyk01.port.primary.ReloadPort;
import io.github.kubyk01.util.LlvmUtil;
import lombok.AllArgsConstructor;
import picocli.CommandLine;
import picocli.CommandLine.Command;
import reactor.core.publisher.Mono;

import java.io.File;
import java.io.IOException;
import java.nio.file.Path;
import java.util.List;
import java.util.jar.Attributes;
import java.util.jar.JarFile;
import java.util.jar.Manifest;

@AllArgsConstructor
@Command(name = "jnative", mixinStandardHelpOptions = true, version = "0.1")
public class CLI implements Runnable {

    private final InspectorPort inspector;
    private final OrchestratorPort orchestrator;
    private final ReloadPort reloader;

    @Override
    public void run() {
        System.err.println("Please specify a subcommand: inspect, analyze, reload or reload-server");
        new CommandLine(this).usage(System.err);
    }

    @Command(name = "inspect", description = "Inspect a JAR or CLASS file")
    public void inspect(
        @CommandLine.Parameters(index = "0", description = "Path to JAR or CLASS file") File file,
        @CommandLine.Option(names = "--bytecode", description = "Show bytecode instructions")
        boolean showBytecode) {
        Path path = file.toPath();
        String fileName = path.getFileName().toString().toLowerCase();
        Mono<InspectionResult> resultMono;

        if (fileName.endsWith(".jar")) {
            resultMono = inspector.inspectJar(path);
        } else if (fileName.endsWith(".class")) {
            resultMono = inspector.inspectClass(path, showBytecode);
        } else {
            System.err.println("Unsupported file extension. Use .jar or .class");
            return;
        }

        InspectionResult result = LlvmUtil.awaitMono(resultMono);
        if (result == null) {
            System.err.println("No result received.");
            return;
        }

        printResult(result, showBytecode);
    }

    private void printResult(InspectionResult result, boolean showBytecode) {
        if (!result.isSuccess()) {
            System.err.println("Inspection failed: " + result.getErrorMessage());
            return;
        }

        System.out.println("File: " + result.getFilePath());
        System.out.println("Type: " + result.getFileType());
        System.out.println("Classes found: " + result.getClassCount());
        System.out.println();

        for (ClassInfo classInfo : result.getClasses()) {
            System.out.println("Class: " + classInfo.getClassName());
            System.out.println("  Super: " + classInfo.getSuperName());
            System.out.println("  Fields:");
            for (FieldInfo f : classInfo.getFields()) {
                System.out.println("    " + f.getDescriptor() + " " + f.getName());
            }
            System.out.println("  Methods:");
            for (MethodInfo m : classInfo.getMethods()) {
                System.out.println("    " + m.getDescriptor() + " " + m.getName());
                if (showBytecode && m.getBytecode() != null && !m.getBytecode().isEmpty()) {
                    System.out.println("      Bytecode:");
                    String[] lines = m.getBytecode().split("\n");
                    for (int i = 0; i < lines.length; i++) {
                        System.out.println("        " + i + ": " + lines[i]);
                    }
                }
            }
            System.out.println();
        }
    }

    @Command(name = "analyze", description = "Perform dependency resolution and reachability analysis")
    public void analyze(
        @CommandLine.Parameters(index = "0",
            description = "Path to JAR or directory containing .class files") File file,
        @CommandLine.Option(names = "--entry",
            description = "Entry point class (fully qualified)") String entryClass,
        @CommandLine.Option(names = "--method",
            description = "Entry method name", defaultValue = "main") String entryMethod,
        @CommandLine.Option(names = "--descriptor",
            description = "Method descriptor",
            defaultValue = "([Ljava/lang/String;)V") String descriptor,
        @CommandLine.Option(names = "--classes",
            description = "Show user classes and methods") boolean showClasses,
        @CommandLine.Option(names = "--alias",
            description = "Show alias analysis") boolean showAlias,
        @CommandLine.Option(names = "--escape",
            description = "Show escape analysis") boolean showEscape,
        @CommandLine.Option(names = "--lifetime",
            description = "Show lifetime analysis") boolean showLifetime,
        @CommandLine.Option(names = "--destructor",
            description = "Show destructor insertion") boolean showDestructor,
        @CommandLine.Option(names = "--reachability",
            description = "Show reachable classes and methods from the entry point")
        boolean showReachability,
        @CommandLine.Option(names = "--reachability-enable",
            description = "Run reachability analysis without showing its results")
        boolean enableReachability,
        @CommandLine.Option(names = "--all",
            description = "Show all analysis stages, including reachability")
        boolean showAll,
        @CommandLine.Option(names = "--output",
            description = "Output executable file name. When omitted, the executable "
                + "is placed next to the input file and named after it with the .jar "
                + "or .class extension removed; the .exe suffix is appended when the "
                + "target triple is Windows. Example: Test.jar -> Test (Unix) / "
                + "Test.exe (Windows).")
        String outputFile,
        @CommandLine.Option(names = "--no-compile",
            description = "Do not compile to native executable") boolean noCompile,
        @CommandLine.Option(names = "--include-system",
            description = "Include system/library classes in output") boolean includeSystem,
        @CommandLine.Option(names = "--debug-name",
            description = "Debug only this class or method (shows only matching items)")
        String debugName,
        @CommandLine.Option(names = "--cores",
            description = "Maximum number of CPU cores this run may use. "
                + "A value of 0 (the default) means: use every core "
                + "reported by Runtime.getRuntime().availableProcessors().")
        int cores,
        @CommandLine.Option(names = "--target",
            description = "LLVM target triple. Determines the target triple "
                + "and (unless --data-layout overrides it) the target datalayout "
                + "written into every emitted .ll file. "
                + "Examples: x86_64-pc-linux-gnu, x86_64-pc-windows-msvc, "
                + "aarch64-unknown-linux-gnu, arm64-apple-darwin. "
                + "Default: auto-detected from the build host "
                + "(os.name / os.arch).")
        String targetTriple,

        @CommandLine.Option(names = "--data-layout",
            description = "LLVM target datalayout string. Overrides the value "
                + "that would otherwise be derived from --target. Intended for "
                + "targets not present in the runtime's table, or for unusual ABI "
                + "variants (custom code model, soft-float, non-standard pointer "
                + "width). When this option is used without --target, the triple "
                + "is still auto-detected from the build host.")
        String targetDataLayout,

        @CommandLine.Option(names = "-O",
            description = "Native compiler optimization level (0-3, default: 2). "
                + "Applied during compilation and to LTO linking. "
                + "Accepts both attached form (-O3) and separated form (-O 3).",
            defaultValue = "2")
        int optimizationLevel,

        @CommandLine.Option(names = "-flto",
            description = "LTO mode passed to clang as -flto=<mode> for both "
                + "compilation and linking. Accepts both attached form "
                + "(-flto=thin) and separated form (-flto thin). "
                + "Defaults to thin. Use -flto=full for full LTO or -flto=none to disable LTO.")
        String ltoMode,

        @CommandLine.Option(names = "--snapshot",
            description = "Keep what \"reload\" needs in the directory <output>.jnsnap "
                + "(x86-64 glibc Linux or Windows MSVC with -flto=thin)")
        boolean snapshot) {

        if (entryClass == null && file.isFile()
            && file.getName().toLowerCase().endsWith(".jar")) {
            try (JarFile jar = new JarFile(file)) {
                Manifest manifest = jar.getManifest();
                if (manifest != null) {
                    Attributes mainAttrs = manifest.getMainAttributes();
                    String mainClass = mainAttrs.getValue("Start-Class");
                    if (mainClass == null || mainClass.isEmpty()) {
                        mainClass = mainAttrs.getValue("Main-Class");
                    }
                    if (mainClass != null && !mainClass.isEmpty()) {
                        entryClass = mainClass.replace('.', '/');
                    }
                }
            } catch (IOException e) {
                System.err.println("Failed to read manifest from JAR: " + e.getMessage());
            }
        }

        if (entryClass == null) {
            System.err.println(
                "Error: entry class not specified and could not be determined from manifest.");
            return;
        }

        if (showAll) {
            showClasses = showAlias = showEscape = showLifetime = showDestructor = true;
            showReachability = true;
            enableReachability = true;
        }
        if (showReachability) enableReachability = true;

        // Resolve the target platform from the two optional overrides and
        // the build host. The result is a self-consistent (triple,
        // datalayout) pair: TargetPlatform.resolve() handles the four
        // cases (no override, triple only, datalayout only, both) so the
        // CLI does not need any branching of its own.
        TargetPlatform platform =
            TargetPlatform.resolve(targetTriple, targetDataLayout);

        System.out.println("LLVM target platform:");
        System.out.println("  triple      : " + platform.triple());
        System.out.println("  datalayout  : " + platform.dataLayout());
        if (targetTriple == null && targetDataLayout == null) {
            System.out.println("  (auto-detected from os.name / os.arch; "
                + "use --target or --data-layout to override)");
        }

        Path path = file.toPath();
        orchestrator.analyze(path, entryClass, entryMethod, descriptor,
            showClasses, showAlias, showEscape, showLifetime, showDestructor,
            enableReachability, showReachability,
            outputFile, noCompile, includeSystem, debugName,
            cores, optimizationLevel, ltoMode, platform, snapshot);
    }

    @Command(name = "reload", description = "Replace changed classes in a running program that was built with --snapshot "
        + "and started with JN_RELOAD=on")
    public int reload(
        @CommandLine.Option(names = "--snapshot", required = true,
            description = "The program or its .jnsnap directory") Path snapshot,
        @CommandLine.Option(names = "--class",
            description = "Changed class file; can be repeated. Classes of earlier reloads stay changed") List<Path> classes,
        @CommandLine.Option(names = "--jar",
            description = "The whole changed JAR or class directory instead of single classes") Path jar,
        @CommandLine.Option(names = "--socket", description = SOCKET) String socket,
        @CommandLine.Option(names = "--output",
            description = "Write the patch to this file instead of sending it") Path output,
        @CommandLine.Option(names = "--verify", description = VERIFY) boolean verify,
        @CommandLine.Option(names = "--cores", description = "Maximum number of CPU cores (0: all)") int cores) {
        if ((classes == null) == (jar == null)) {
            System.err.println("Error: give either --class or --jar.");
            return 2;
        }
        return run(() -> reloader.reload(new ReloadPort.Request(snapshot, classes, jar, socket, output, verify, cores)));
    }

    @Command(name = "reload-server", description = "Watch a JAR or a class directory and reload every change")
    public int reloadServer(
        @CommandLine.Parameters(index = "0", description = "JAR or directory with class files to watch") Path watched,
        @CommandLine.Option(names = "--snapshot", required = true,
            description = "The program or its .jnsnap directory") Path snapshot,
        @CommandLine.Option(names = "--socket", description = SOCKET) String socket,
        @CommandLine.Option(names = "--output",
            description = "Write the patches to this file instead of sending them") Path output,
        @CommandLine.Option(names = "--verify", description = VERIFY) boolean verify,
        @CommandLine.Option(names = "--cores", description = "Maximum number of CPU cores (0: all)") int cores) {
        return run(() -> reloader.serve(new ReloadPort.Request(snapshot, null, null, socket, output, verify, cores), watched));
    }

    private static final String SOCKET = "JN_RELOAD_SOCKET of the program: unix:/path or file:/path. "
        + "Defaults to the snapshot's local named pipe on Windows or the only /tmp/jnative-<pid>.sock on Linux";
    private static final String VERIFY = "Compare the patch with a full build of the changed program (Linux)";

    private interface Reload {
        void run() throws IOException, InterruptedException;
    }

    private static int run(Reload reload) {
        try {
            reload.run();
            return 0;
        } catch (ReloadRefusedException e) {
            System.err.println("Refused: " + e.getMessage());
        } catch (IOException e) {
            System.err.println("Reload failed: " + e.getMessage());
        } catch (InterruptedException e) {
            Thread.currentThread().interrupt();
        }
        return 1;
    }
}
