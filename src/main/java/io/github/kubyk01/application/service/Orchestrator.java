package io.github.kubyk01.application.service;

import io.github.kubyk01.application.service.reload.ReloadRefusedException;
import io.github.kubyk01.application.service.reload.Snapshot;
import io.github.kubyk01.application.service.analyzer.Analyzer;
import io.github.kubyk01.application.service.analyzer.dependencyresolver.DependencyResolver;
import io.github.kubyk01.application.service.analyzer.classanalysis.ClassAnalysis;
import io.github.kubyk01.application.service.analyzer.reachabilityanalysis.ReachabilityAnalysis;
import io.github.kubyk01.application.service.analyzer.ssa.BytecodeToIr;
import io.github.kubyk01.application.service.analyzer.ssa.OutOfSsaPass;
import io.github.kubyk01.application.service.analyzer.ssa.SSATransformer;
import io.github.kubyk01.application.service.codegen.NativeOverride;
import io.github.kubyk01.application.service.codegen.NativeOverrideScanner;
import io.github.kubyk01.application.service.codegen.ResourceEmbedder;
import io.github.kubyk01.application.service.codegen.llvm.LlvmGenerator;
import io.github.kubyk01.application.service.codegen.llvm.LlvmGlobalEmitter;
import io.github.kubyk01.application.service.codegen.llvm.ReceiverProfile;
import io.github.kubyk01.application.service.analyzer.classanalysis.annotation.cglib.CglibPregenerator;
import io.github.kubyk01.application.service.compiler.Compiler;
import io.github.kubyk01.application.service.compiler.RuntimeClasspath;
import io.github.kubyk01.application.service.compiler.TargetJdk;
import io.github.kubyk01.application.service.codegen.llvm.nativepolymorphicfunctionresolver.PolymorphicResolver;
import io.github.kubyk01.application.service.optimizer.ArrayCoAllocator;
import io.github.kubyk01.application.service.optimizer.BoxedFieldUnboxer;
import io.github.kubyk01.application.service.optimizer.DefaultStoreEliminator;
import io.github.kubyk01.application.service.optimizer.FieldLoadHoister;
import io.github.kubyk01.application.service.optimizer.LoopGuardInserter;
import io.github.kubyk01.application.service.optimizer.DestructorInserter;
import io.github.kubyk01.application.service.optimizer.LocalSlotWidthValidator;
import io.github.kubyk01.application.service.optimizer.Optimizer;
import io.github.kubyk01.application.service.optimizer.ScalarReplacer;
import io.github.kubyk01.application.service.optimizer.VectorLanes;
import io.github.kubyk01.domain.analyzer.AnalyzerResult;
import io.github.kubyk01.domain.analyzer.ClinitScheduleEntry;
import io.github.kubyk01.domain.analyzer.aliasanalysis.AliasAnalysisResult;
import io.github.kubyk01.domain.analyzer.aliasanalysis.AllocationSite;
import io.github.kubyk01.domain.analyzer.aliasanalysis.PointsToSet;
import io.github.kubyk01.domain.ir.Opcode;
import io.github.kubyk01.domain.analyzer.dependencyresolver.ClassNode;
import io.github.kubyk01.domain.analyzer.dependencyresolver.MethodReference;
import io.github.kubyk01.domain.analyzer.escapeanalysis.EscapeAnalysisResult;
import io.github.kubyk01.domain.analyzer.lifetime.LifetimeAnalysisResult;
import io.github.kubyk01.domain.ir.BasicBlock;
import io.github.kubyk01.domain.ir.Function;
import io.github.kubyk01.domain.ir.Instruction;
import io.github.kubyk01.domain.ir.Module;
import io.github.kubyk01.domain.ir.Parameter;
import io.github.kubyk01.domain.ir.Value;
import io.github.kubyk01.domain.ir.TargetPlatform;
import io.github.kubyk01.port.primary.OrchestratorPort;
import io.github.kubyk01.port.secondary.CompilerPort;
import io.github.kubyk01.application.service.codegen.llvm.HotCode;
import io.github.kubyk01.application.service.compiler.ApplicationHotCode;
import io.github.kubyk01.util.LlvmUtil;
import lombok.extern.slf4j.Slf4j;
import reactor.core.publisher.Flux;
import reactor.core.publisher.Mono;
import reactor.core.scheduler.Scheduler;
import reactor.core.scheduler.Schedulers;

import java.io.IOException;
import java.io.UncheckedIOException;
import java.nio.file.FileVisitResult;
import java.nio.file.Files;
import java.nio.file.Path;
import java.nio.file.Paths;
import java.nio.file.SimpleFileVisitor;
import java.nio.file.attribute.BasicFileAttributes;
import java.util.ArrayList;
import java.util.Comparator;
import java.util.HashSet;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Map;
import java.util.Set;
import java.util.concurrent.ConcurrentHashMap;
import java.util.concurrent.atomic.AtomicInteger;
import java.util.stream.Collectors;

@Slf4j
public class Orchestrator implements OrchestratorPort {

    private final CompilerPort compiler;

    public Orchestrator(CompilerPort compiler) {
        this.compiler = compiler;
    }

    @Override
    public void analyze(Path path,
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
                        boolean snapshot) {

        final int effectiveCores = (cores <= 0)
                ? Runtime.getRuntime().availableProcessors()
                : cores;

        System.out.println("Using " + effectiveCores + " core(s)"
                + (cores <= 0
                ? " (auto-detected via Runtime.availableProcessors())"
                : " (user-specified via --cores)")
                + " for parallel work");

        // Single, explicit, lifecycle-managed Reactor scheduler replaces
        // ForkJoinPool.commonPool(). All parallel work in the analysis
        // pipeline runs on this scheduler; nothing touches the common pool.
        Scheduler scheduler = Schedulers.newParallel("jnative-analysis", effectiveCores);

        try {
            runAnalysis(path, entryClass, entryMethod, entryDescriptor,
                    showClasses, showAlias, showEscape, showLifetime, showDestructor,
                    enableReachability, showReachability,
                    outputFile, noCompile, includeSystem, debugName,
                    effectiveCores, optimizationLevel, ltoMode, scheduler, targetPlatform,
                    snapshot && !noCompile, null, Set.of(), null);
        } finally {
            scheduler.dispose();
        }
    }

    @Override
    public ReloadBuild rebuild(Snapshot snapshot, Path input, Set<String> newMethods, Path generated, int cores) {
        int workers = cores <= 0 ? Runtime.getRuntime().availableProcessors() : cores;
        Scheduler scheduler = Schedulers.newParallel("jnative-analysis", workers);
        try {
            ReloadBuild build = runAnalysis(input, snapshot.get("entry-class"), snapshot.get("entry-method"),
                    snapshot.get("entry-descriptor"), false, false, false, false, false,
                    Boolean.parseBoolean(snapshot.get("reachability")), false, null, false, false, null,
                    workers, Integer.parseInt(snapshot.get("optimization")), "thin", scheduler,
                    TargetPlatform.resolve(snapshot.get("target"), snapshot.get("data-layout")),
                    false, snapshot, newMethods, generated);
            if (build == null) throw new ReloadRefusedException("the analysis of the changed program failed, see above");
            return build;
        } finally {
            scheduler.dispose();
        }
    }

    /** Returns how to compile the result when it is a changed version of the program of {@code running}, otherwise null. */
    private ReloadBuild runAnalysis(Path path,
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
                             int effectiveCores,
                             int optimizationLevel,
                             String ltoMode,
                             Scheduler scheduler,
                             TargetPlatform targetPlatform,
                             boolean makeSnapshot,
                             Snapshot running,
                             Set<String> newMethods,
                             Path reloadDir) {

        ReceiverProfile receivers;
        Set<String> applicationClasses;
        try {
            applicationClasses = HotCode.application(targetPlatform) && !noCompile
                && (ltoMode == null || ltoMode.isBlank() || ltoMode.endsWith("thin"))
                ? ApplicationHotCode.classes(path) : Set.of();
            receivers = noCompile ? ReceiverProfile.none() : compiler.receivers(targetPlatform, ltoMode);
        } catch (IOException | InterruptedException e) {
            log.error("Failed to read the recorded profile", e);
            System.err.println("Build failed: " + e.getMessage());
            if (e instanceof InterruptedException) Thread.currentThread().interrupt();
            return null;
        }

        // --- 1. Dependency resolution -------------------------------------
        DependencyResolver resolver = new DependencyResolver();
        resolver.setScheduler(scheduler);
        try {
            // Cross-OS build: compile the target OS's JDK class library, not the host's.
            resolver.setTargetJavaHome(TargetJdk.ensure(targetPlatform));
            resolver.scan(path);
        } catch (IOException e) {
            log.error("Failed to scan path: {}", path, e);
            System.out.println("Crash!!" + e.getMessage());
            return null;
        }
        System.out.println("Parsed classes: " + resolver.getAllClasses().size());

        ReachabilityAnalysis reachabilityObj = null;
        if (enableReachability || showReachability) {
            ReachabilityAnalysis reachability = new ReachabilityAnalysis(resolver);
            reachabilityObj = reachability;
            reachability.setScheduler(scheduler);
            reachability.analyzeFromEntry(entryClass, entryMethod, entryDescriptor);
            // WindowsNativeDispatcher.c constructs this exception directly, outside Java's call graph.
            if (targetPlatform.isWindows()) {
                reachability.addExtraReachableMethod(new MethodReference("sun/nio/fs/WindowsException", "<init>", "(I)V"));
            }
            reachability.applyMetadata(resolver.getReachabilityMetadata());
            reachability.expandClassMapToDescriptorClosure();
            reachability.ensureSuperclassClinitsReachable();
            reachability.ensureInterfaceImplementationsReachable();
            if (showReachability) {
                printReachability(reachability, includeSystem, debugName);
            }
        }

        // --- 2. Class analysis --------------------------------------------
        ClassAnalysis analysis = new ClassAnalysis(resolver, reachabilityObj);
        analysis.setScheduler(scheduler);
        analysis.analyze();
        Map<String, byte[]> cglibClasses = Map.of();
        if (!noCompile) {
            try (RuntimeClasspath runtimeClasspath = running != null ? null : RuntimeClasspath.create(path, resolver.getScannedJars(),
                    Paths.get("target", "generated-jnative", ".jnative-spool"))) {
                cglibClasses = running != null ? running.proxies()
                    : CglibPregenerator.generate(runtimeClasspath.entries(), analysis.annotatedApplicationClasses());
                if (!cglibClasses.isEmpty()) {
                    System.out.println("Pre-generated " + cglibClasses.size() + " CGLIB class(es)");
                    cglibClasses.forEach(analysis::define);
                }
            } catch (IOException e) {
                log.error("Failed to prepare runtime classpath", e);
                return null;
            }
        }
        Set<String> allClasses = analysis.getClasses();
        Set<String> lazyOnlyClasses = running != null ? running.lazyClasses(allClasses)
                : analysis.lazyOnlyClasses(entryClass.replace('.', '/'), "java/lang/System", "java/lang/String");
        Set<MethodReference> allMethods = analysis.getMethods();

        Set<String> usedSystemClasses = ConcurrentHashMap.newKeySet();
        Set<String> polymorphicClasses = ConcurrentHashMap.newKeySet();

        // ---- Parallel collection of system classes with native support ----
        //
        // hasNativeSupport() opens one classpath resource per call; on a
        // shaded jar with a few thousand system classes, doing this
        // serially is measurable. The check is stateless and thread-safe
        // (it only reads the current thread's context class loader and
        // the classpath), so it parallelises cleanly.
        LlvmUtil.awaitMono(
            Flux.fromIterable(allClasses)
                .parallel()
                .runOn(scheduler)
                .doOnNext(cls -> {
                    if (LlvmUtil.isSystemClassName(cls)
                        && compiler.hasNativeSupport(cls)) {
                        usedSystemClasses.add(cls);
                    }
                })
                .sequential()
                .then()
        );

        // ---- Parallel collection of polymorphic-method-bearing classes ----
        LlvmUtil.awaitMono(
            Flux.fromIterable(allClasses)
                .parallel()
                .runOn(scheduler)
                .doOnNext(cls -> {
                    ClassNode node = resolver.getClassNode(cls);
                    if (node != null && node.getPolymorphicMethodNames() != null
                            && !node.getPolymorphicMethodNames().isEmpty()) {
                        polymorphicClasses.add(cls);
                    }
                })
                .sequential()
                .then()
        );

        Set<String> toLoad = new HashSet<>(polymorphicClasses);
        toLoad.retainAll(usedSystemClasses);
        PolymorphicResolver polymorphicResolver = new PolymorphicResolver();

        // ---- Parallel C-source parsing ----
        //
        // ParserC.parse reads one resource per class and compiles a
        // regex over a potentially large C file. Both operations are
        // stateless and thread-safe (the compiled Pattern is shared
        // read-only, Matcher instances are per-call), so the parse of
        // distinct files runs concurrently on the analysis scheduler.
        polymorphicResolver.loadAll(toLoad, scheduler);

        // --- 4. Filtering for user-visible listings -----------------------
        Set<String> classesToShow;
        Set<MethodReference> methodsToShow;
        if (includeSystem) {
            classesToShow = allClasses;
            methodsToShow = allMethods;
        } else {
            classesToShow = allClasses.stream()
                    .filter(c -> !LlvmUtil.isSystemClassName(c))
                    .collect(Collectors.toSet());
            methodsToShow = allMethods.stream()
                    .filter(m -> !LlvmUtil.isSystemClassName(
                            m.getOwner() + "." + m.getName()))
                    .collect(Collectors.toSet());
        }

        // --- 5. Optional prints -------------------------------------------

        if (showClasses) {
            Set<String> filteredClasses = classesToShow.stream()
                    .filter(c -> matchesDebug(debugName, c))
                    .collect(Collectors.toSet());
            Set<MethodReference> filteredMethods = methodsToShow.stream()
                    .filter(m -> matchesDebug(debugName, m.getOwner())
                            || matchesDebug(debugName, m.getName()))
                    .collect(Collectors.toSet());

            System.out.println("\nClasses (" + filteredClasses.size() + "):");
            filteredClasses.stream().sorted().forEach(c -> System.out.println("  " + c));

            System.out.println("\nMethods (" + filteredMethods.size() + "):");
            filteredMethods.stream()
                    .sorted(Comparator.comparing(MethodReference::getOwner)
                            .thenComparing(MethodReference::getName))
                    .forEach(m -> System.out.println("  " + m));
        }

        // --- 6. IR translation + SSA --------------------------------------
        System.out.println("\n--- Translating to IR and applying SSA ---");
        System.out.println("Total methods to translate: " + allMethods.size());

        // ------------------------------------------------------------------
        // Native overrides.
        //
        // Scan every reachable class's C source file (under jnative/) for
        // functions named __jnative_override_<Class>_<method>. Each one
        // replaces the Java body of the corresponding method: the Java
        // bytecode is not translated into IR at all, and every call site
        // — direct, virtual, or reflective — is aliased onto the C symbol.
        //
        // The C resource path is derived with the same base rule
        // Compiler.findNativeResourcePath uses: strip a leading "java/"
        // from the class name and prepend "jnative/". So for
        // java.security.SecureRandom the path is
        // "jnative/security/SecureRandom.c".
        // ------------------------------------------------------------------
        List<NativeOverride> nativeOverrides = collectNativeOverrides(analysis, scheduler);

        System.out.println("Native overrides discovered: " + nativeOverrides.size());
        for (NativeOverride o : nativeOverrides) {
            System.out.println("  " + o.getClassName() + "." + o.getMethodName()
                    + (o.getDescriptor() != null ? o.getDescriptor() : "(all overloads)")
                    + " -> " + o.getCFunctionName());
        }

        BytecodeToIr translator = new BytecodeToIr(resolver, analysis, nativeOverrides);
        translator.setScheduler(scheduler);
        Module module = translator.translate();
        module.sortFunctions();

        transformSsa(module, effectiveCores, scheduler);
        VectorLanes.apply(module, resolver);
        BoxedFieldUnboxer.apply(module, resolver, analysis.getReflectInfo());
        DefaultStoreEliminator.apply(module, resolver);
        FieldLoadHoister.apply(module, resolver);

        // --- 7. Analysis pipeline -----------------------------------------
        Analyzer analyzer = new Analyzer();
        analyzer.setScheduler(scheduler);
        analyzer.setParallelism(effectiveCores);
        analyzer.setTranslator(translator);
        analyzer.setReflectInfo(analysis.getReflectInfo());
        analyzer.setLazyOnlyClasses(lazyOnlyClasses);
        analyzer.setReloadableClasses(applicationClasses);
        AnalyzerResult analysisResult = analyzer.analyze(
                module, resolver,
                entryClass, entryMethod, entryDescriptor,
                includeSystem, debugName,
                showAlias, showEscape, showLifetime);

        AliasAnalysisResult aliasResult = analysisResult.aliasResult();
        EscapeAnalysisResult escapeResult = analysisResult.escapeResult();
        LifetimeAnalysisResult lifetimeResult = analysisResult.lifetimeResult();

        // --- 8. Destructor insertion + optimization -----------------------
        Set<String> coAllocatedFields = new ArrayCoAllocator(module, resolver, aliasResult,
                escapeResult, lifetimeResult, analysis.getReflectInfo()).apply();

        DestructorInserter inserter = new DestructorInserter(module, resolver, lifetimeResult,
                aliasResult.getAllocationSiteToValue(), aliasResult, escapeResult);
        inserter.setCoAllocatedFields(coAllocatedFields);
        inserter.setReflectInfo(analysis.getReflectInfo());
        inserter.setScheduler(scheduler);
        inserter.insert();

        System.out.println("\n--- Running Optimizations ---");
        Optimizer optimizer = new Optimizer(module, aliasResult, escapeResult,
                lifetimeResult, aliasResult.getAllocationSiteToValue());
        optimizer.setEnableScalarReplacement(true);
        optimizer.setEnableDestructorSimplification(true);
        optimizer.setEnableDestructorInlining(true);
        optimizer.setEnableDeadDestructorElimination(true);
        optimizer.setScheduler(scheduler);
        optimizer.optimize();

        // --- 9. Post-analysis IR passes -----------------------------------
        analysis.registerClassLiterals(module);
        LoopGuardInserter.apply(module, scheduler);
        OutOfSsaPass.transform(module, scheduler);
        LocalSlotWidthValidator.validate(module, scheduler);
        ScalarReplacer.planFrameAllocations(module, scheduler);

        Set<String> pointsToStaticFields =
                Set.copyOf(aliasResult.getGraph().getStaticFieldPointsToMap().keySet());
        List<ClinitScheduleEntry> clinitSchedule = analysisResult.clinitSchedule();
        Map<String, String> clinitWrappers = analysisResult.clinitWrappers();
        analysisResult = null;
        aliasResult = null;
        escapeResult = null;
        lifetimeResult = null;
        inserter = null;
        optimizer = null;
        releasePointsTo(module);

        // --- 10. LLVM IR generation ---------------------------------------
        System.out.println("\n--- Generating LLVM IR ---");

        // Resources the JDK reads through Class.getResourceAsStream. They
        // live in the java.base module image and never reach the image on
        // their own, so their bytes are collected here and emitted as a
        // lookup table the native override indexes. The whole module is
        // embedded (minus .class files): a narrow set such as the ICU data
        // alone silently returns null for everything else, and the first
        // client outside it — MimeTable.load() — turns that null into
        // InternalError: default mime table not found. An empty result is
        // reported loudly rather than producing an empty table.
        // Resources the JDK reads at run time from outside its own
        // module image. Two sources contribute:
        //
        //   * java.base's own resources (ICU data, META-INF/services,
        //     content-types.properties, ...) — every non-.class entry of
        //     the module, minus the module's classes which are already in
        //     the IR;
        //
        //   * the runtime data files that live under $JAVA_HOME/lib/
        //     rather than under $JAVA_HOME/lib/modules — today that is
        //     exactly lib/tzdb.dat, consumed by
        //     sun.util.calendar.ZoneInfoFile.<clinit>.
        //
        // The two lists are merged before the emitter sees them so a
        // single flat lookup table (jnative_builtin_resources) covers
        // both kinds. The C-side dispatch is by resource key, not by
        // kind, so no consumer needs to know which source an entry came
        // from.
        List<Map.Entry<String, byte[]>> embedded = new ArrayList<>();
        embedded.addAll(ResourceEmbedder.collectJavaBaseResources(resolver.getRuntimeJavaHome(), scheduler));
        embedded.addAll(ResourceEmbedder.collectJdkRuntimeData(resolver.getRuntimeJavaHome()));
        System.out.println("Embedding " + embedded.size()
            + " built-in resource(s) from java.base and JDK runtime data.");

        LlvmGenerator llvmGen = new LlvmGenerator(module, resolver, pointsToStaticFields,
                entryClass, entryMethod, entryDescriptor, analysis.getReflectInfo(),
                polymorphicResolver);
        llvmGen.setScheduler(scheduler);
        llvmGen.setClinitSchedule(clinitSchedule);
        llvmGen.setClinitWrappers(clinitWrappers);
        llvmGen.setEmbeddedResources(embedded);
        llvmGen.setTargetPlatform(targetPlatform);
        llvmGen.setApplicationClasses(applicationClasses);
        llvmGen.setLoopEntries(makeSnapshot || running != null);
        llvmGen.setReceivers(receivers);
        if (running != null) {
            llvmGen.setKnownIds(running.ids(), running.get("generated"));
            llvmGen.setNewMethods(newMethods);
        }

        Path genDir = (running != null ? reloadDir : Paths.get("target", "generated-jnative"))
                .toAbsolutePath().normalize();
        Path thinLtoCacheRoot = Compiler.thinLtoCacheRoot();
        Path compilerTempDir = genDir.resolve(".temp");
        boolean preserveThinLtoCache = thinLtoCacheRoot.startsWith(genDir)
                && !thinLtoCacheRoot.equals(genDir);
        try {
            if (Files.exists(genDir)) {
                // A separate compiler process may still own a workspace here.
                Files.walkFileTree(genDir, new SimpleFileVisitor<>() {
                    @Override
                    public FileVisitResult preVisitDirectory(Path directory,
                                                              BasicFileAttributes attributes) {
                        if (!directory.equals(genDir)
                                && (directory.startsWith(compilerTempDir)
                                || (preserveThinLtoCache
                                && directory.startsWith(thinLtoCacheRoot)))) {
                            return FileVisitResult.SKIP_SUBTREE;
                        }
                        return FileVisitResult.CONTINUE;
                    }

                    @Override
                    public FileVisitResult visitFile(Path file,
                                                     BasicFileAttributes attributes) {
                        try {
                            Files.deleteIfExists(file);
                        } catch (IOException ex) {
                            log.warn("Could not delete stale generated file {}", file, ex);
                        }
                        return FileVisitResult.CONTINUE;
                    }

                    @Override
                    public FileVisitResult postVisitDirectory(Path directory,
                                                              IOException exception) throws IOException {
                        if (exception != null) throw exception;
                        boolean protectedDirectory = directory.startsWith(compilerTempDir)
                                || (preserveThinLtoCache
                                && (directory.startsWith(thinLtoCacheRoot)
                                || thinLtoCacheRoot.startsWith(directory)));
                        if (!directory.equals(genDir) && !protectedDirectory) {
                            try {
                                Files.deleteIfExists(directory);
                            } catch (IOException ex) {
                                log.warn("Could not delete stale generated directory {}", directory, ex);
                            }
                        }
                        return FileVisitResult.CONTINUE;
                    }
                });
            }
            llvmGen.generate(genDir);
        } catch (IOException e) {
            log.error("Failed to write generated IR", e);
            return null;
        }

        List<Path> llPaths = new ArrayList<>();
        try {
            Files.walkFileTree(genDir, new SimpleFileVisitor<>() {
                @Override
                public FileVisitResult preVisitDirectory(Path directory,
                                                          BasicFileAttributes attributes) {
                    if (!directory.equals(genDir)
                            && (directory.startsWith(compilerTempDir)
                            || (preserveThinLtoCache
                            && directory.startsWith(thinLtoCacheRoot)))) {
                        return FileVisitResult.SKIP_SUBTREE;
                    }
                    return FileVisitResult.CONTINUE;
                }

                @Override
                public FileVisitResult visitFile(Path file,
                                                 BasicFileAttributes attributes) {
                    if (file.toString().endsWith(".ll") || file.equals(genDir.resolve("_ref_fixups.s")))
                        llPaths.add(file);
                    return FileVisitResult.CONTINUE;
                }
            });
            llPaths.sort(Comparator.naturalOrder());
        } catch (IOException e) {
            log.error("Failed to enumerate generated IR files under {}", genDir, e);
            return null;
        }
        System.out.println("Generated " + llPaths.size() + " compilation unit(s) in " + genDir);
        LlvmGlobalEmitter.Ids ids = makeSnapshot ? llvmGen.ids() : null;
        llvmGen = null;
        embedded = null;

        if (running != null) {
            try {
                running.checkFacts(module, llPaths);
            } catch (IOException e) {
                throw new UncheckedIOException(e);
            }
            return (work, everything) -> compiler.relink(genDir, llPaths, usedSystemClasses, module, resolver,
                    effectiveCores, running, work, everything);
        }

        // --- 11. Native compilation ---------------------------------------
        if (!noCompile) {
            Path exePath = outputFile != null
                ? Paths.get(outputFile)
                : defaultOutputPath(path, targetPlatform);
            Snapshot snapshot = null;
            boolean complete = false;
            try {
                if (makeSnapshot) {
                    snapshot = Snapshot.create(exePath);
                    snapshot.set("entry-class", entryClass);
                    snapshot.set("entry-method", entryMethod);
                    snapshot.set("entry-descriptor", entryDescriptor);
                    snapshot.set("reachability", String.valueOf(enableReachability || showReachability));
                    snapshot.set("optimization", String.valueOf(optimizationLevel));
                    snapshot.set("target", targetPlatform.triple());
                    snapshot.set("data-layout", targetPlatform.dataLayout());
                    snapshot.set("generated", genDir.toString().replace('\\', '/'));
                    snapshot.recordProperties();
                    snapshot.recordIds(ids);
                    snapshot.recordProxies(cglibClasses);
                    Set<String> eager = new HashSet<>(allClasses);
                    eager.removeAll(lazyOnlyClasses);
                    snapshot.recordClasses(allClasses, eager);
                    snapshot.recordFacts(module, llPaths);
                }
                compiler.compileAndLink(llPaths, exePath, usedSystemClasses, module,
                        resolver, effectiveCores, optimizationLevel, ltoMode, targetPlatform, snapshot);
                if (snapshot != null) snapshot.finish(path, exePath);
                complete = true;
                System.out.println("Native executable built successfully: "
                        + exePath.toAbsolutePath());
                System.out.println("  target triple: " + targetPlatform.triple());
                System.out.println("  target datalayout: " + targetPlatform.dataLayout());
            } catch (IOException | InterruptedException e) {
                log.error("Failed to build native executable", e);
                System.err.println("Build failed: " + e.getMessage());
                if (e instanceof InterruptedException) {
                    Thread.currentThread().interrupt();
                }
            } finally {
                if (snapshot != null && !complete) snapshot.discard();
            }
        } else {
            System.out.println("Skipping native compilation (--no-compile specified)");
        }
        return null;
    }

    private static void transformSsa(Module module, int cores, Scheduler scheduler) {
        List<Function> functions = new ArrayList<>(module.getFunctions());
        int workers = Math.min(cores, functions.size());
        if (workers == 0) return;

        int batchSize = 32;
        AtomicInteger next = new AtomicInteger();
        LlvmUtil.awaitMono(Flux.range(0, workers)
                .flatMap(worker -> Mono.fromRunnable(() -> {
                    // Keep the scratch buffers for the lifetime of the SSA task.
                    SSATransformer transformer = new SSATransformer();
                    for (int start = next.getAndAdd(batchSize); start < functions.size();
                         start = next.getAndAdd(batchSize)) {
                        int end = Math.min(start + batchSize, functions.size());
                        for (int i = start; i < end; i++) transformer.transform(functions.get(i));
                    }
                }).subscribeOn(scheduler), workers)
                .then());
    }

    private void printReachability(ReachabilityAnalysis reachability,
                                   boolean includeSystem,
                                   String debugName) {
        Set<String> classes = reachability.getReachableClasses().stream()
                .filter(cls -> includeSystem || !LlvmUtil.isSystemClassName(cls))
                .filter(cls -> matchesDebug(debugName, cls))
                .collect(Collectors.toSet());
        Set<MethodReference> methods = reachability.getReachableMethods().stream()
                .filter(method -> includeSystem
                        || !LlvmUtil.isSystemClassName(method.getOwner() + "." + method.getName()))
                .filter(method -> matchesDebug(debugName, method.getOwner())
                        || matchesDebug(debugName, method.getName()))
                .collect(Collectors.toSet());

        System.out.println("\n--- Reachability Analysis ---");
        System.out.println("Reachable classes (" + classes.size() + "):");
        classes.stream().sorted().forEach(cls -> System.out.println("  " + cls));
        System.out.println("Reachable methods (" + methods.size() + "):");
        methods.stream().sorted(Comparator.comparing(MethodReference::getOwner)
                        .thenComparing(MethodReference::getName)
                        .thenComparing(MethodReference::getDescriptor))
                .forEach(method -> System.out.println("  " + method));
    }

    // =====================================================================
    //  Native override discovery
    // =====================================================================

    /**
     * Scans the C runtime source of every reachable class for
     * {@code __jnative_override_*} functions and returns them as
     * {@link NativeOverride} records.
     *
     * <p>Two properties of this method matter to its correctness:</p>
     *
     * <ul>
     *   <li>The C resource path is derived with the same rule
     *       {@link io.github.kubyk01.application.service.compiler.Compiler#hasNativeSupport}
     *       uses: a leading {@code "java/"} is stripped and the path is
     *       rebased under {@code "jnative/"}. For
     *       {@code java.security.SecureRandom} the resulting path is
     *       {@code "jnative/security/SecureRandom.c"}, which is where
     *       the file actually lives. Using
     *       {@code ParserC.getResourcePathForClass} here produces
     *       {@code "jnative/java/security/SecureRandom.c"}, which does
     *       not exist, the scan silently returns an empty list, and the
     *       override is never applied.</li>
     *
     *   <li>The scan runs over every reachable class, not only those
     *       that {@code Compiler.hasNativeSupport} reports — a class
     *       may have an override file without having a
     *       {@code __jnative_fn_*} file, and vice versa. Attempting to
     *       read a file that does not exist is a cheap miss:
     *       {@code NativeOverrideScanner.scan} returns an empty list.</li>
     * </ul>
     *
     * <p>Duplicates are collapsed by
     * {@code (className, methodName, descriptor)}. The last entry wins,
     * which lets a later class in iteration order override an earlier
     * one — an unusual case, but one that has a well-defined outcome
     * rather than an exception.</p>
     */
    private List<NativeOverride> collectNativeOverrides(ClassAnalysis analysis, Scheduler scheduler) {
        List<String> classes = new ArrayList<>(analysis.getClasses());
        List<List<NativeOverride>> scans = LlvmUtil.parallelMapOrdered(classes, scheduler, cls ->
            NativeOverrideScanner.scan(cResourcePathForClass(cls)));
        List<NativeOverride> discovered = new ArrayList<>();

        for (int i = 0; i < classes.size(); i++) {
            List<NativeOverride> found = scans.get(i);
            if (!found.isEmpty()) {
                discovered.addAll(found);
                System.out.println("Native overrides in " + cResourcePathForClass(classes.get(i))
                        + ": " + found.size());
            }
        }

        Map<String, NativeOverride> byKey = new LinkedHashMap<>();
        for (NativeOverride o : discovered) {
            String key = o.getClassName() + "." + o.getMethodName()
                    + "#" + o.getDescriptor();
            byKey.put(key, o);
        }
        return new ArrayList<>(byKey.values());
    }

    /**
     * Maps an internal class name to the classpath-relative path of its
     * C runtime source.
     *
     * <p>This is the same base mapping
     * {@code Compiler.findNativeResourcePath} performs before it probes
     * {@code <Class>.c} and then {@code <Class>Support.c}. The scanner
     * only looks at {@code <Class>.c}: override bodies live in the
     * class's own file.</p>
     */
    private static String cResourcePathForClass(String internalName) {
        if (internalName.startsWith("java/")) {
            return "jnative/" + internalName.substring("java/".length()) + ".c";
        }
        return "jnative/" + internalName + ".c";
    }

    private static boolean matchesDebug(String debugName, String name) {
        if (debugName == null) return true;
        return name != null && name.contains(debugName);
    }

    // =====================================================================
    //  Default output-file naming
    // =====================================================================

    /**
     * Derives the default executable path from the input path when the user
     * does not supply an explicit {@code --output}.
     *
     * <p>The naming rule is the one every AOT compiler follows: the
     * executable is named after its input, with the language-specific
     * extension dropped, and the platform's own executable suffix appended
     * when the target is Windows.</p>
     *
     * <ul>
     *   <li>{@code Test.jar} &rarr; {@code Test} (Unix) /
     *       {@code Test.exe} (Windows target).</li>
     *   <li>{@code Foo.class} &rarr; {@code Foo} / {@code Foo.exe}.</li>
     *   <li>A directory {@code build/} &rarr; the file {@code build} placed
     *       next to that directory, or {@code build.exe} on Windows. The
     *       directory itself is untouched.</li>
     *   <li>An input with no parent (a bare relative name such as
     *       {@code Test.jar}) yields a result relative to the current
     *       working directory, matching the resolution the previous
     *       hard-coded {@code "a.out"} used.</li>
     * </ul>
     *
     * <p>The output is always placed <b>next to the input</b>, never inside
     * the current directory unless the input is itself relative. This is
     * the natural layout for build artefacts: {@code jnative analyze
     * jars/Test.jar} produces {@code jars/Test}, which sits next to its
     * source and can be shipped as one directory. It also means that two
     * invocations on different jars in different directories cannot
     * silently collide on a shared name.</p>
     *
     * <p>The Windows suffix is chosen from the <em>target</em> triple, not
     * from the build host's {@code os.name}. A Linux build with
     * {@code --target x86_64-pc-windows-msvc} produces a PE binary that
     * the user will want to name {@code .exe} in order for the receiving
     * Windows system to run it as an executable; keying the suffix off
     * the host would produce {@code Test} on that build and the file would
     * not be double-clickable.</p>
     *
     * @param input          the JAR, directory or single {@code .class}
     *                       file the analysis was run on
     * @param targetPlatform the resolved target platform for this build;
     *                       may be {@code null} only if the caller did not
     *                       resolve one, in which case the host {@code os.name}
     *                       is used as a fallback
     */
    private static void releasePointsTo(Module module) {
        // Capture hints before clearing any shared parameter or temporary.
        for (Function function : module.getFunctions()) {
            for (BasicBlock block : function.getBlocks()) {
                for (Instruction inst : block.getInstructions()) {
                    if ((inst.getOpcode() != Opcode.INTERFACE_CALL && inst.getOpcode() != Opcode.VIRTUAL_CALL)
                            || inst.getOperands().isEmpty() || inst.isPolymorphicSignature()) continue;
                    Value receiver = inst.getOperands().getFirst();
                    if (inst.getReceiverHint() != null || receiver == null || !(receiver.getPointsTo() instanceof PointsToSet sites)
                            || sites.isEmpty()) continue;
                    var hints = new java.util.TreeSet<String>();
                    for (var site : sites) {
                        // Unknown receivers always retain the vtable miss path. This is never an exact callee.
                        if (site == AllocationSite.UNKNOWN) continue;
                        String name = site.getTypeName();
                        if (name == null || site.getType() == null || site.getType().isArray()
                                || site.getType().isUnknown()) {
                            hints.clear();
                            break;
                        }
                        hints.add(name);
                        if (hints.size() > Instruction.MAX_RECEIVER_HINTS) {
                            hints.clear();
                            break;
                        }
                    }
                    if (hints.size() == 1) inst.setReceiverHint(hints.first());
                    else inst.setReceiverHints(List.copyOf(hints));
                }
            }
        }
        List<? extends Function> jnLoop4 = module.getFunctions();
        for (Function function : jnLoop4) {
            for (Parameter p : function.getParameters()) p.clearPointsTo();
            for (BasicBlock block : function.getBlocks()) {
                for (Instruction inst : block.getInstructions()) {
                    if (inst.getResult() != null) inst.getResult().clearPointsTo();
                    for (Value v : inst.getOperands()) {
                        if (v != null) v.clearPointsTo();
                    }
                }
            }
        }
    }

    public static Path defaultOutputPath(Path input, TargetPlatform targetPlatform) {
        Path fileNamePath = input.getFileName();
        String fileName = (fileNamePath != null) ? fileNamePath.toString() : "";

        // Root path ("/", "C:\") or empty input: no sensible stem exists.
        // Fall back to a stable, explicit name rather than producing a path
        // that resolves to the filesystem root.
        if (fileName.isEmpty() || fileName.equals(".") || fileName.equals("..")) {
            fileName = "output";
        }

        // Strip a trailing .jar or .class so that the executable is named
        // after its input rather than after its input's format. Any other
        // extension is left in place: "Test.foo" is not a known JNative
        // input and stripping ".foo" would surprise the user.
        String baseName = fileName;
        int dotIdx = fileName.lastIndexOf('.');
        if (dotIdx > 0) {
            String ext = fileName.substring(dotIdx).toLowerCase(java.util.Locale.ROOT);
            if (ext.equals(".jar") || ext.equals(".class")) {
                baseName = fileName.substring(0, dotIdx);
            }
        }

        boolean targetIsWindows = targetPlatform != null
            ? targetPlatform.triple().toLowerCase(java.util.Locale.ROOT).contains("windows")
            : System.getProperty("os.name", "")
                  .toLowerCase(java.util.Locale.ROOT).contains("win");

        if (targetIsWindows) {
            baseName = baseName + ".exe";
        }

        Path parent = input.getParent();
        return (parent != null) ? parent.resolve(baseName) : Paths.get(baseName);
    }
}
