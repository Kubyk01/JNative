package io.github.kubyk01.adapter.driving;

import io.github.kubyk01.application.service.Orchestrator;
import io.github.kubyk01.application.service.compiler.Compiler;
import io.github.kubyk01.domain.ir.TargetPlatform;
import org.apache.maven.plugin.AbstractMojo;
import org.apache.maven.plugin.MojoExecutionException;
import org.apache.maven.plugin.MojoFailureException;
import org.apache.maven.plugins.annotations.LifecyclePhase;
import org.apache.maven.plugins.annotations.Mojo;
import org.apache.maven.plugins.annotations.Parameter;

import java.io.File;
import java.io.IOException;
import java.nio.file.Files;
import java.nio.file.Path;
import java.nio.file.Paths;
import java.util.ArrayList;
import java.util.List;
import java.util.Locale;
import java.util.jar.Attributes;
import java.util.jar.JarFile;
import java.util.jar.Manifest;

@Mojo(name = "analyze", defaultPhase = LifecyclePhase.PACKAGE)
public class JNativeMojoPlugin extends AbstractMojo {

    @Parameter(defaultValue = "${project.build.directory}/${project.build.finalName}.jar",
        property = "jnative.input")
    private File input;

    @Parameter(property = "jnative.entry")
    private String entryClass;

    @Parameter(defaultValue = "main", property = "jnative.method")
    private String entryMethod;

    @Parameter(defaultValue = "([Ljava/lang/String;)V", property = "jnative.descriptor")
    private String entryDescriptor;

    @Parameter(property = "jnative.classes")
    private boolean showClasses;

    @Parameter(property = "jnative.alias")
    private boolean showAlias;

    @Parameter(property = "jnative.escape")
    private boolean showEscape;

    @Parameter(property = "jnative.lifetime")
    private boolean showLifetime;

    @Parameter(property = "jnative.destructor")
    private boolean showDestructor;

    @Parameter(property = "jnative.reachability")
    private boolean showReachability;

    @Parameter(property = "jnative.reachability-enable")
    private boolean enableReachability;

    @Parameter(property = "jnative.all")
    private boolean showAll;

    @Parameter(property = "jnative.output")
    private String outputFile;

    @Parameter(property = "jnative.no-compile")
    private boolean noCompile;

    @Parameter(property = "jnative.include-system")
    private boolean includeSystem;

    @Parameter(property = "jnative.snapshot")
    private boolean snapshot;

    @Parameter(property = "jnative.debug-name")
    private String debugName;

    @Parameter(defaultValue = "0", property = "jnative.cores")
    private int cores;

    @Parameter(property = "jnative.target")
    private String target;

    @Parameter(property = "jnative.data-layout")
    private String dataLayout;

    @Parameter(defaultValue = "2", property = "jnative.optimization-level")
    private int optimizationLevel;

    @Parameter(property = "jnative.lto")
    private String lto;

    @Parameter(defaultValue = "70", property = "jnative.ram-percent")
    private int ramPercent;

    @Parameter(property = "jnative.ram-gb")
    private double ramGb;

    @Override
    public void execute() throws MojoExecutionException, MojoFailureException {
        if (input == null || !input.isFile()) {
            throw new MojoFailureException(
                "Input JAR/CLASS not found: " + input
                    + ". Build it first (e.g. mvn package) or set -Djnative.input=<path>.");
        }
        if (ramGb < 0) {
            throw new MojoFailureException("jnative.ram-gb must be >= 0 (0 means: use jnative.ram-percent).");
        }
        if (ramGb == 0 && (ramPercent < 1 || ramPercent > 100)) {
            throw new MojoFailureException("jnative.ram-percent must be between 1 and 100.");
        }

        String entry = entryClass;
        if (entry == null && input.getName().toLowerCase(Locale.ROOT).endsWith(".jar")) {
            entry = mainClassFromManifest(input);
        }
        if (entry == null) {
            throw new MojoFailureException(
                "No entry class: set <entryClass>/<entryMethod> or -Djnative.entry=<class>, "
                    + "or add Main-Class/Start-Class to the JAR manifest.");
        }

        if (showAll) {
            showClasses = showAlias = showEscape = showLifetime = showDestructor = true;
            showReachability = true;
        }
        if (showReachability) {
            enableReachability = true;
        }

        TargetPlatform platform = TargetPlatform.resolve(target, dataLayout);
        getLog().info("JNative target: " + platform.triple() + " (" + platform.dataLayout() + ")");

        if (!runInChildJvm(entry)) {
            getLog().warn("JNative plugin jar not found; running inside the Maven JVM. "
                + "Heap is then limited by MAVEN_OPTS/.mvn/jvm.config, not jnative.ram-*.");
            new Orchestrator(new Compiler()).analyze(input.toPath(), entry, entryMethod,
                entryDescriptor, showClasses, showAlias, showEscape, showLifetime,
                showDestructor, enableReachability, showReachability, outputFile,
                noCompile, includeSystem, debugName, cores, optimizationLevel, lto,
                platform, snapshot);
        }

        if (!noCompile) {
            Path output = outputFile != null
                ? Paths.get(outputFile)
                : Orchestrator.defaultOutputPath(input.toPath(), platform);
            if (!Files.isRegularFile(output)) {
                throw new MojoFailureException(
                    "Native build did not produce " + output + "; see the log above.");
            }
            getLog().info("Native executable: " + output.toAbsolutePath());
        }
    }

    private boolean runInChildJvm(String entry) throws MojoExecutionException, MojoFailureException {
        Path pluginJar = pluginJar();
        if (pluginJar == null || !Files.isRegularFile(pluginJar)) {
            return false;
        }

        List<String> command = new ArrayList<>();
        command.add(javaExecutable());
        command.addAll(memoryArguments());
        for (String name : System.getProperties().stringPropertyNames()) {
            if (name.startsWith("jnative.")) {
                command.add("-D" + name + "=" + System.getProperty(name));
            }
        }
        command.add("-cp");
        command.add(pluginJar.toString());
        command.add("io.github.kubyk01.JNative");
        command.add("analyze");
        command.add(input.getAbsolutePath());
        addArgument(command, "--entry", entry);
        addArgument(command, "--method", entryMethod);
        addArgument(command, "--descriptor", entryDescriptor);
        if (showClasses) command.add("--classes");
        if (showAlias) command.add("--alias");
        if (showEscape) command.add("--escape");
        if (showLifetime) command.add("--lifetime");
        if (showDestructor) command.add("--destructor");
        if (enableReachability) command.add("--reachability-enable");
        if (showReachability) command.add("--reachability");
        addArgument(command, "--output", outputFile);
        if (noCompile) command.add("--no-compile");
        if (includeSystem) command.add("--include-system");
        if (snapshot) command.add("--snapshot");
        addArgument(command, "--debug-name", debugName);
        addArgument(command, "--cores", cores);
        addArgument(command, "-O", optimizationLevel);
        addArgument(command, "--target", target);
        addArgument(command, "--data-layout", dataLayout);
        addArgument(command, "-flto", lto);

        getLog().info("JNative heap: " + command.get(1));
        try {
            int exitCode = new ProcessBuilder(command).inheritIO().start().waitFor();
            if (exitCode != 0) {
                throw new MojoFailureException("JNative exited with code " + exitCode);
            }
        } catch (InterruptedException e) {
            Thread.currentThread().interrupt();
            throw new MojoExecutionException("Interrupted while waiting for JNative", e);
        } catch (IOException e) {
            throw new MojoExecutionException("Failed to start the JNative JVM", e);
        }
        return true;
    }

    private List<String> memoryArguments() {
        if (ramGb > 0) {
            return List.of("-Xmx" + Math.round(ramGb * 1024) + "m");
        }
        return List.of("-XX:MaxRAMPercentage=" + ramPercent);
    }

    private static void addArgument(List<String> command, String name, Object value) {
        if (value != null) {
            command.add(name);
            command.add(String.valueOf(value));
        }
    }

    private static String javaExecutable() {
        String exe = System.getProperty("os.name", "").toLowerCase(Locale.ROOT).contains("win")
            ? "java.exe" : "java";
        return Paths.get(System.getProperty("java.home"), "bin", exe).toString();
    }

    private static Path pluginJar() {
        try {
            return Paths.get(JNativeMojoPlugin.class.getProtectionDomain()
                .getCodeSource().getLocation().toURI());
        } catch (Exception e) {
            return null;
        }
    }

    private static String mainClassFromManifest(File jarFile) {
        try (JarFile jar = new JarFile(jarFile)) {
            Manifest manifest = jar.getManifest();
            if (manifest == null) {
                return null;
            }
            Attributes attributes = manifest.getMainAttributes();
            String mainClass = attributes.getValue("Start-Class");
            if (mainClass == null || mainClass.isEmpty()) {
                mainClass = attributes.getValue("Main-Class");
            }
            return (mainClass == null || mainClass.isEmpty())
                ? null
                : mainClass.replace('.', '/');
        } catch (IOException e) {
            return null;
        }
    }
}
