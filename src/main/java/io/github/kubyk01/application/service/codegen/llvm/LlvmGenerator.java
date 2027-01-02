package io.github.kubyk01.application.service.codegen.llvm;

import io.github.kubyk01.application.service.compiler.ApplicationHotCode;
import io.github.kubyk01.application.service.analyzer.dependencyresolver.DependencyResolver;
import io.github.kubyk01.application.service.analyzer.ssa.TypeResolver;
import io.github.kubyk01.application.service.codegen.llvm.nativepolymorphicfunctionresolver.PolymorphicResolver;
import io.github.kubyk01.domain.analyzer.ClinitScheduleEntry;
import io.github.kubyk01.domain.analyzer.dependencyresolver.ClassNode;
import io.github.kubyk01.domain.analyzer.dependencyresolver.FieldNode;
import io.github.kubyk01.domain.analyzer.dependencyresolver.FieldReference;
import io.github.kubyk01.domain.analyzer.dependencyresolver.MethodNode;
import io.github.kubyk01.domain.analyzer.dependencyresolver.MethodReference;
import io.github.kubyk01.domain.analyzer.lifetime.RefCountPlan;
import io.github.kubyk01.domain.ir.BasicBlock;
import io.github.kubyk01.domain.ir.Constant;
import io.github.kubyk01.domain.ir.Function;
import io.github.kubyk01.domain.ir.Instruction;
import io.github.kubyk01.domain.ir.InvokeDynamicInfo;
import io.github.kubyk01.domain.ir.IrBuilder;
import io.github.kubyk01.domain.ir.Module;
import io.github.kubyk01.domain.ir.Opcode;
import io.github.kubyk01.domain.ir.Parameter;
import io.github.kubyk01.domain.ir.ResolvedCall;
import io.github.kubyk01.domain.ir.ReturnTerminator;
import io.github.kubyk01.domain.ir.Temporary;
import io.github.kubyk01.domain.ir.Type;
import io.github.kubyk01.domain.ir.Value;
import io.github.kubyk01.domain.ir.TargetPlatform;
import io.github.kubyk01.domain.analyzer.reflection.ReflectClassInfo;
import io.github.kubyk01.domain.analyzer.reflection.ReflectInfo;
import io.github.kubyk01.port.secondary.LlvmGeneratorPort;
import io.github.kubyk01.util.LlvmUtil;
import lombok.extern.slf4j.Slf4j;
import org.objectweb.asm.Handle;
import org.objectweb.asm.Opcodes;
import reactor.core.scheduler.Scheduler;
import reactor.core.scheduler.Schedulers;

import java.io.IOException;
import java.io.Writer;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.Path;
import java.util.ArrayDeque;
import java.util.ArrayList;
import java.util.Collections;
import java.util.Comparator;
import java.util.Deque;
import java.util.HashMap;
import java.util.HashSet;
import java.util.LinkedHashMap;
import java.util.LinkedHashSet;
import java.util.List;
import java.util.Map;
import java.util.Set;
import java.util.TreeMap;


@Slf4j
public class LlvmGenerator implements LlvmGeneratorPort {

    private final Module module;
    private final DependencyResolver resolver;
    private final ReflectInfo reflectInfo;
    private final String entryClass;
    private final String entryMethod;
    private final String entryDescriptor;

    private final LlvmGlobalEmitter globalEmitter;

    /**
     * The polymorphic-resolver instance handed to the constructor.
     *
     * <p>It is stored as a {@code final} field so that the
     * {@link ThreadLocal} factory inside {@link #generate()} can capture
     * it. Keeping it {@code final} makes the compiler reject any future
     * revision that forgets to initialise it.</p>
     */
    private final PolymorphicResolver polymorphicResolverRef;

    private List<ClinitScheduleEntry> clinitSchedule = new ArrayList<>();
    private Map<String, String> clinitWrappers = new HashMap<>();
    private Scheduler scheduler = Schedulers.single();

    @Override
    public void setScheduler(Scheduler scheduler) {
        if (scheduler != null) this.scheduler = scheduler;
        globalEmitter.setScheduler(this.scheduler);
    }

    /**
     * LLVM target platform: the {@code target datalayout} and
     * {@code target triple} lines that head every emitted {@code .ll}
     * file. Populated by {@link #setTargetPlatform(TargetPlatform)} from
     * the orchestrator, which derives it from the CLI overrides and the
     * build host. Defaults to the platform detected from the running
     * JVM, so the class is usable from unit tests that never call the
     * setter.
     */
    private TargetPlatform targetPlatform = TargetPlatform.detectFromBuildHost();

    /**
     * Resources to bake into the image, in the order the caller collected
     * them. Each entry is a path and its bytes; the path is the internal
     * form {@code Class.getResourceAsStream} resolves to (leading {@code '/'}
     * stripped, {@code '/'}-separated).
     *
     * <p>Supplied by the {@link
     * io.github.kubyk01.application.service.Orchestrator} via
     * {@link #setEmbeddedResources(List)} and forwarded to
     * {@link LlvmGlobalEmitter#addEmbeddedResource(String, byte[])}.
     */
    private List<Map.Entry<String, byte[]>> embeddedResources = new ArrayList<>();

    @Override
    public void setClinitSchedule(List<ClinitScheduleEntry> schedule) {
        this.clinitSchedule = (schedule != null) ? schedule : new ArrayList<>();
    }

    private final Map<String, String> unitOfClass = new HashMap<>();
    private Set<String> applicationClasses = Set.of();

    public void setApplicationClasses(Set<String> classes) {
        applicationClasses = classes;
    }
    private Map<String, String> knownUnits = Map.of();
    private String sourceDir;
    /** Of the running program when this is a reload, otherwise null. */
    private LlvmGlobalEmitter.Plan runningPlan;
    private LlvmGlobalEmitter.Plan plan = LlvmGlobalEmitter.Plan.NONE;
    private List<String> initializedFirst = List.of();
    private boolean loopEntries;

    @Override
    public void setReceivers(ReceiverProfile receivers) {
        globalEmitter.setReceivers(receivers);
    }

    @Override
    public void setLoopEntries(boolean loopEntries) {
        this.loopEntries = loopEntries && HotCode.supports(targetPlatform);
    }

    @Override
    public void setNewMethods(Set<String> methods) { globalEmitter.setNewMethods(methods); }

    @Override
    public void setKnownIds(LlvmGlobalEmitter.Ids ids, String sourceDir) {
        globalEmitter.setKnownIds(ids);
        knownUnits = ids.units();
        this.sourceDir = sourceDir;
        runningPlan = ids.plan();
    }

    @Override
    public LlvmGlobalEmitter.Ids ids() {
        return globalEmitter.ids(unitOfClass, plan);
    }

    @Override
    public void setEmbeddedResources(List<Map.Entry<String, byte[]>> resources) {
        this.embeddedResources = (resources != null) ? resources : new ArrayList<>();
    }

    @Override
    public void setClinitWrappers(Map<String, String> wrappers) {
        this.clinitWrappers = wrappers != null ? wrappers : new HashMap<>();
        // Forwarded so that LlvmGlobalEmitter.emitLazyClinitMap() can emit
        // @jnative_lazy_clinit_map from generateGlobalDefinitions().
        globalEmitter.setLazyClinitWrappers(this.clinitWrappers);
    }

    /**
     * Overrides the LLVM target platform used in the module header.
     *
     * <p>Passing {@code null} keeps the currently configured platform.
     * This mirrors the null-tolerant behaviour of
     * {@link #setClinitSchedule(List)} and
     * {@link #setEmbeddedResources(List)}, so a caller that builds the
     * argument conditionally does not need a null check at the call
     * site.</p>
     */
    @Override
    public void setTargetPlatform(TargetPlatform platform) {
        if (platform != null) {
            this.targetPlatform = platform;
        }
    }

    public LlvmGenerator(Module module, DependencyResolver resolver,
                         Set<String> pointsToStaticFields,
                         String entryClass, String entryMethod, String entryDescriptor,
                         ReflectInfo reflectInfo,
                         PolymorphicResolver polymorphicResolver) {
        this.module = module;
        this.resolver = resolver;
        this.entryClass = entryClass;
        this.entryMethod = entryMethod;
        this.entryDescriptor = entryDescriptor;
        this.reflectInfo = reflectInfo;
        this.globalEmitter = new LlvmGlobalEmitter(module, resolver, pointsToStaticFields, reflectInfo);
        this.polymorphicResolverRef = polymorphicResolver;
    }

    /**
     * Returns the symbol that {@code main} should call to trigger the given
     * {@code <clinit>}: the lazy wrapper when one has been created for it,
     * the body itself otherwise.
     */
    private String eagerTarget(String realClinitName) {
        String wrapper = clinitWrappers.get(realClinitName);
        return wrapper != null ? wrapper : realClinitName;
    }

    @Override
    public void generate(Path outputDir) throws IOException {
        long maxUnitBytes = Long.parseLong(System.getProperty("jnative.llvmUnitBytes",
                Long.toString(1024L * 1024L)));
        if (maxUnitBytes < 0) {
            throw new IllegalArgumentException("jnative.llvmUnitBytes must be nonnegative");
        }
        Files.createDirectories(outputDir);
        if (sourceDir == null) sourceDir = outputDir.toAbsolutePath().toString().replace('\\', '/');
        Path rvas = outputDir.resolve("_ref_fixups.s");
        Files.deleteIfExists(rvas);
        globalEmitter.setRvaOutput(targetPlatform.isWindows() && targetPlatform.triple().startsWith("x86_64-")
                && !Boolean.getBoolean("jnative.absoluteFixups") ? rvas : null);
        ensureExternalDeclarations();
        generateLambdaAdaptors();
        initializedFirst = InitializedClasses.apply(module, resolver, scheduler, runningPlan);
        SafepointPolls.plan(module, resolver, scheduler, globalEmitter.receivers(), runningPlan);
        if (loopEntries) plan = SafepointPolls.planOf(module, initializedFirst);
        globalEmitter.prepareLayouts();

        Path spoolDir = outputDir.resolve(".jnative-spool");
        deleteTree(spoolDir);
        Files.createDirectories(spoolDir);
        Path moduleSpool = spoolDir.resolve(".module.body");
        Map<String, Path> classSpools = new LinkedHashMap<>();
        Map<String, Long> classBytes = new HashMap<>();
        globalEmitter.setPatchable(HotCode.regions(targetPlatform) ? HotCode.patchable(targetPlatform) : "");
        globalEmitter.setTarget(targetPlatform);
        globalEmitter.receivers().setClassSymbols(!targetPlatform.isWindows() && !targetPlatform.isDarwin());
        globalEmitter.setAdaptorSink((className, text) -> {
            try (java.io.Writer w = openSpool(classSpools.computeIfAbsent(className, k -> spoolPath(spoolDir, k)))) {
                w.write(text);
                classBytes.merge(className, (long) text.length(), Long::sum);
            } catch (IOException e) {
                throw new java.io.UncheckedIOException(e);
            }
        });

        String structDefs   = globalEmitter.generateStructDefinitions();
        Map<String, GlobalDecl> knownGlobals = new HashMap<>();
        Map<String, String> globalFunctionDecls = new HashMap<>();
        List<AssemblyUnit> globalUnits = new ArrayList<>();
        int partIndex = 0;
        for (var part : globalEmitter.globalDefinitionParts()) {
            spoolGlobalUnits(part.get(), spoolDir, partIndex++, globalUnits, knownGlobals, globalFunctionDecls);
        }
        // The lambda struct text and the reflection ABI types take part in the
        // per-file prelude filtering, so they are materialised once here.
        StringBuilder extraBuf = new StringBuilder();
        globalEmitter.emitExtraStructs(extraBuf);
        String extraStructsText = extraBuf.toString();
        String reflectionTypesText = globalEmitter.generateTypeDefinitions();

        // Every .ll file needs the same filtered prelude. Parsing the
        // runtime declarations once here — instead of once per output
        // file — removes the dominant cost of buildFilteredPrelude.
        Map<String, String> preludeDefs = new LinkedHashMap<>();
        preludeDefs.putAll(parseSingleLineDefinitions(LlvmRuntime.getVtableTypeDefinition()));
        preludeDefs.putAll(parseSingleLineDefinitions(reflectionTypesText));
        preludeDefs.putAll(parseSingleLineDefinitions(extraStructsText));
        preludeDefs.putAll(parseSingleLineDefinitions(structDefs));
        preludeDefs.putAll(parseSingleLineDefinitions(LlvmRuntime.getDeclarations()));
        preludeDefs.putAll(parseSingleLineDefinitions(LoopEntries.DECLARATIONS));
        globalFunctionDecls.keySet().removeIf(name -> preludeDefs.containsKey("@" + name));
        RegionSet preludeKeys = new RegionSet(preludeDefs.size());
        for (String k : preludeDefs.keySet()) preludeKeys.add(k);

        // ---- 1. Emit EVERY function body, grouped by owner class. Bodies
        //         are emitted by owner group and spooled to one file per class,
        //         so the heap never holds the whole program's IR text. ----
        List<Function> toEmit = new ArrayList<>();
        List<? extends Function> jnLoop2 = module.getFunctions();
        for (Function f : jnLoop2) {
            if (f.getEntryBlock() != null) toEmit.add(f);
        }
        toEmit.sort(Comparator.comparing((Function f) ->
            f.getOwnerClass() == null ? "" : f.getOwnerClass()).thenComparing(Function::getName));


        int totalToEmit = toEmit.size();
        long[] bodyBytes = new long[totalToEmit];
        List<OwnerGroup> ownerGroups = new ArrayList<>();
        int groupStart = 0;
        while (groupStart < totalToEmit) {
            String owner = toEmit.get(groupStart).getOwnerClass();
            String key = owner == null ? "" : owner;
            int groupEnd = groupStart + 1;
            while (groupEnd < totalToEmit) {
                String nextOwner = toEmit.get(groupEnd).getOwnerClass();
                String nextKey = nextOwner == null ? "" : nextOwner;
                if (!key.equals(nextKey)) break;
                groupEnd++;
            }
            Path spool = key.isEmpty()
                ? moduleSpool
                : classSpools.computeIfAbsent(key, k -> spoolPath(spoolDir, k));
            for (int i = groupStart; i < groupEnd; i++) classBytes.merge(key, estimatedBytes(toEmit.get(i)), Long::sum);
            ownerGroups.add(new OwnerGroup(groupStart, groupEnd, spool));
            groupStart = groupEnd;
        }
        try {
            List<long[]> sizes = LlvmUtil.parallelMapOrdered(ownerGroups, scheduler, group -> {
                long[] bytes = new long[group.end() - group.start()];
                try (java.io.Writer w = openSpool(group.spool())) {
                    for (int i = group.start(); i < group.end(); i++) {
                        LlvmFunctionEmitter emitter = new LlvmFunctionEmitter(
                            module, globalEmitter, polymorphicResolverRef, resolver);
                        emitter.setUnwinding(!NativeAbi.jumpsToHandlers(targetPlatform));
                        emitter.setPatchable(HotCode.regions(targetPlatform) ? HotCode.patchable(targetPlatform) : "");
                        emitter.setLoopSection(loopEntries && HotCode.regions(targetPlatform) ? HotCode.loopSection(targetPlatform) : null);
                        emitter.setWide(targetPlatform.triple().startsWith("x86_64-"));
                        String body = emitter.emitFunction(toEmit.get(i));
                        w.write(body);
                        bytes[i - group.start()] = body.length();
                    }
                } catch (IOException e) {
                    throw new java.io.UncheckedIOException(e);
                }
                return bytes;
            });
            for (int g = 0; g < ownerGroups.size(); g++) {
                OwnerGroup group = ownerGroups.get(g);
                long[] bytes = sizes.get(g);
                System.arraycopy(bytes, 0, bodyBytes, group.start(), bytes.length);
            }
        } catch (RuntimeException e) {
            IOException io = unwrapIOException(e);
            if (io != null) throw io;
            throw e;
        }

        int batchSize = INITIAL_EMIT_BATCH;
        int from = 0;
        while (from < totalToEmit) {
            int end = Math.min(from + batchSize, totalToEmit);
            long batchBytes = 0L;
            for (int i = from; i < end; i++) batchBytes += bodyBytes[i];
            int emitted = end - from;
            from = end;

            if (batchBytes > TARGET_EMIT_BATCH_BYTES && batchSize > MIN_EMIT_BATCH) {
                int next = Math.max(MIN_EMIT_BATCH, batchSize / 2);
                System.out.println("IR bodies: " + from + "/" + totalToEmit
                    + " function(s), batch=" + emitted
                    + " " + (batchBytes / (1024 * 1024)) + " MB, shrinking "
                    + batchSize + " -> " + next);
                batchSize = next;
            } else if (batchBytes < TARGET_EMIT_BATCH_BYTES / 4 && batchSize < MAX_EMIT_BATCH) {
                int next = Math.min(MAX_EMIT_BATCH, batchSize * 2);
                System.out.println("IR bodies: " + from + "/" + totalToEmit
                    + " function(s), batch=" + emitted
                    + " " + (batchBytes / (1024 * 1024)) + " MB, growing "
                    + batchSize + " -> " + next);
                batchSize = next;
            } else {
                System.out.println("IR bodies: " + from + "/" + totalToEmit
                    + " function(s), batch=" + emitted
                    + " " + (batchBytes / (1024 * 1024)) + " MB");
            }
        }

        // A new diagnostic string should not invalidate the startup code in
        // _module.ll. Emit these constants through the data-only shard path.
        spoolGlobalUnits(globalEmitter.generateDeferredStringConstants(), spoolDir,
                partIndex, globalUnits, knownGlobals, globalFunctionDecls);

        // ---- 3. Functions without bodies: declarations for _module.ll. ----
        //         moduleAvailable = everything already defined OR declared in
        //         _module.ll; the module extern pass must skip these, because
        //         LLVM rejects both a redeclaration and a declaration of a
        //         locally-defined symbol ("invalid redefinition of function"). ----
        StringBuilder moduleDecls = new StringBuilder();
        Set<String> moduleAvailable = new HashSet<>();
        {
            for (int jnIdx3 = 0; jnIdx3 < toEmit.size(); jnIdx3++) { Function f = ((List<? extends Function>) toEmit).get(jnIdx3);
            if (f.getOwnerClass() == null || f.getOwnerClass().isEmpty()) {
                moduleAvailable.add(f.getName());
            }
        } }
        boolean jniResolveDeclared = false;
        List<Function> declarations = new ArrayList<>();
        for (Function func : module.getFunctions()) {
            if (func.getEntryBlock() == null) declarations.add(func);
        }
        declarations.sort(Comparator.comparing(Function::getName));
        for (Function func : declarations) {
            if (func.isJniNative()
                && func.getJniMethodName() != null
                && moduleAvailable.add(func.getName())) {
                if (!jniResolveDeclared) {
                    moduleDecls.append("declare i8* @__jnative_jni_resolve(i8**, i8*, i8*, i8*, i8*, i8*)\n");
                    jniResolveDeclared = true;
                }
                moduleDecls.append(emitJniTrampoline(func));
                continue;
            }
            if (moduleAvailable.add(func.getName())) {
                if (func.getName().startsWith("__jnative_fn_")
                    && !func.getName().startsWith("__jnative_fn_java_lang_invoke_MethodHandle_invoke")) {
                    moduleDecls.append(emitWeakNativeDefault(func));
                    continue;
                }
                moduleDecls.append(emitDeclaration(func));
                if (func.getName().startsWith("__jnative_fn_java_lang_invoke_MethodHandle_invoke")) {
                    Path spool = classSpools.computeIfAbsent(
                        "java/lang/invoke/MethodHandle", k -> spoolPath(spoolDir, k));
                    try (java.io.Writer w = openSpool(spool)) {
                        w.write(emitWeakDefaultDefinition(func));
                    }
                }
            }
        }

        // ---- 4. Write _module.ll. ----
        //
        // Order: the filtered prelude, then the externs, then the tail
        // (owner-less bodies + moduleDecls + runInit + main).
        //
        // The tail is assembled into a single string first, so the prelude
        // filter and the extern pass both see exactly the same content and do
        // not double-count it.
        String runInit = generateRunAllInitializers();
        String main = generateMain();
        String moduleBodies = Files.exists(moduleSpool)
            ? readSpool(moduleSpool)
            : "";
        Files.deleteIfExists(moduleSpool);

        String moduleTail = moduleBodies
            + moduleDecls
            + runInit
            + main;
        moduleBodies = null;

        List<AssemblyUnit> assemblies = new ArrayList<>();
        assemblies.add(new AssemblyUnit("_module.ll", moduleTail, null));
        String lookups = globalEmitter.receivers().unit(), classRefs = globalEmitter.receivers().linkerScript();
        if (lookups != null) assemblies.add(new AssemblyUnit(ReceiverProfile.UNIT, lookups, null));
        if (classRefs != null) Files.writeString(outputDir.resolve(ReceiverProfile.LINKER_SCRIPT), classRefs);
        assemblies.addAll(globalUnits);
        moduleTail = null;

        try {
            for (var iterator = assemblies.iterator(); iterator.hasNext();) {
                AssemblyUnit unit = iterator.next();
                if (unit.spool() != null && Files.size(unit.spool()) > GLOBAL_UNIT_CHARS) {
                    writeAssemblyUnit(outputDir, unit, knownGlobals, globalFunctionDecls, preludeDefs, preludeKeys);
                    iterator.remove();
                }
            }
            LlvmUtil.parallelMapOrdered(assemblies, scheduler, unit -> {
                try {
                    writeAssemblyUnit(outputDir, unit, knownGlobals, globalFunctionDecls, preludeDefs, preludeKeys);
                    return unit.name();
                } catch (IOException e) {
                    throw new java.io.UncheckedIOException(e);
                }
            });
        } catch (RuntimeException e) {
            IOException io = unwrapIOException(e);
            if (io != null) throw io;
            throw e;
        }

        // Embedded resources get their own translation unit, streamed byte by
        // byte: as IR text they are several times their raw size and holding
        // them in globalDefs ran the heap out (OutOfMemoryError in
        // generateGlobalDefinitions). Only C references these symbols.
        try (var w = Files.newBufferedWriter(outputDir.resolve("_resources.ll"),
                StandardCharsets.UTF_8)) {
            w.write(sourceName(outputDir, outputDir.resolve("_resources.ll")));
            w.write(targetPlatform.preamble());
            w.write("%JNativeResourceEntry = type { i8*, i8*, i32 }\n");
            globalEmitter.writeEmbeddedResources(w);
        }

        // Keep the application together so the JIT can optimize it without loading the JDK.
        List<Path> application = new ArrayList<>();
        for (String name : applicationClasses) {
            Path spool = classSpools.remove(name);
            if (spool != null) {
                application.add(spool);
                unitOfClass.put(name, ApplicationHotCode.UNIT);
            }
        }
        List<ClassUnit> classUnits = partitionClassBodies(classSpools, classBytes, maxUnitBytes, knownUnits, unitOfClass);
        if (!application.isEmpty()) classUnits.add(new ClassUnit(ApplicationHotCode.UNIT, application));
        LlvmUtil.parallelMapOrdered(classUnits, scheduler, unit -> {
            try {
                String body = readClassBodies(unit.bodies());
                String externs = buildExterns(body, knownGlobals, Map.of(), module);
                String[] wrapped = wrapNativeCalls(body, externs);
                body = wrapped[0];
                externs = wrapped[1];
                String prelude = buildFilteredPrelude(body, externs, preludeDefs, preludeKeys);
                Path out = outputDir.resolve(unit.name() + ".ll");
                if (out.getParent() != null) Files.createDirectories(out.getParent());
                writeLl(out, sourceName(outputDir, out), prelude, externs, body);
                List<? extends Path> jnLoop5 = unit.bodies();
                for (Path source : jnLoop5) {
                    Files.deleteIfExists(source);
                }
            } catch (IOException ex) {
                throw new java.io.UncheckedIOException(ex);
            }
            return unit.name();
        });
        deleteTree(spoolDir);
    }

    private static final int MIN_EMIT_BATCH = 64;
    private static final int MAX_EMIT_BATCH = 4096;
    private static final int INITIAL_EMIT_BATCH = 256;
    private static final long TARGET_EMIT_BATCH_BYTES = 32L * 1024 * 1024;
    private static final int GLOBAL_UNIT_CHARS = 8 * 1024 * 1024;

    private record ClassUnit(String name, List<Path> bodies) {}

    private record AssemblyUnit(String name, String body, Path spool) {}

    private record OwnerGroup(int start, int end, Path spool) {}

    private void writeAssemblyUnit(Path outputDir, AssemblyUnit unit, Map<String, GlobalDecl> globals,
                                   Map<String, String> functions, Map<String, String> preludeDefs,
                                   RegionSet preludeKeys) throws IOException {
        String body = unit.spool() == null ? unit.body() : readSpool(unit.spool());
        String externs = buildExterns(body, globals, unit.spool() == null ? Map.of() : functions, module);
        String[] wrapped = wrapNativeCalls(body, externs);
        String prelude = buildFilteredPrelude(wrapped[0], wrapped[1], preludeDefs, preludeKeys);
        String name = unit.name();
        if (unit.spool() != null && !LlvmUtil.containsFunctionDefinition(prelude)
                && !LlvmUtil.containsFunctionDefinition(wrapped[1])
                && !LlvmUtil.containsFunctionDefinition(wrapped[0])) {
            name = name.substring(0, name.length() - ".ll".length()) + LlvmUtil.DATA_IR_SUFFIX;
        }
        writeLl(outputDir.resolve(name), sourceName(outputDir, outputDir.resolve(name)), prelude, wrapped[1], wrapped[0]);
        if (unit.spool() != null) Files.deleteIfExists(unit.spool());
    }

    /**
     * Keeps a complete definition together. Each unit later receives declarations
     * for the definitions it references, including those from the same original part.
     */
    private static void spoolGlobalUnits(String text, Path spoolDir, int partIndex,
                                         List<AssemblyUnit> units, Map<String, GlobalDecl> globals,
                                         Map<String, String> functions) throws IOException {
        int shardIndex = 0;
        int shardChars = 0;
        Writer writer = null;
        try {
            for (int start = 0; start < text.length();) {
                int lineEnd = text.indexOf('\n', start);
                if (lineEnd < 0) lineEnd = text.length();
                int next = Math.min(lineEnd + 1, text.length());
                int localLinkage = -1;
                int linkageEnd = -1;

                if (text.charAt(start) == '@') {
                    GlobalDefinition definition = readGlobalDefinition(text, start, lineEnd);
                    if (definition == null) {
                        throw new IOException("Invalid global definition in part " + partIndex);
                    }
                    globals.put(definition.name(), definition.declaration());
                    next = definition.end();
                    localLinkage = definition.localLinkage();
                    linkageEnd = definition.linkageEnd();
                } else if (text.startsWith("declare ", start) || text.startsWith("define ", start)) {
                    boolean defined = text.startsWith("define ", start);
                    String header = text.substring(start, lineEnd);
                    int at = header.indexOf('@');
                    int paren = header.indexOf('(', at);
                    int openingBrace = header.lastIndexOf('{');
                    if (at < 0 || paren <= at || (defined && openingBrace <= paren)) {
                        throw new IOException("Invalid function header in globals part " + partIndex);
                    }
                    String declaration = defined
                        ? "declare " + header.substring("define ".length(), openingBrace).stripTrailing()
                        : header;
                    functions.putIfAbsent(header.substring(at + 1, paren), declaration);
                    if (!defined) {
                        // Reinsert declarations only in the units that reference them.
                        start = next;
                        continue;
                    }
                    next = skipInitializer(text, start + openingBrace, text.length());
                } else if (text.charAt(start) == ';' || text.substring(start, lineEnd).isBlank()) {
                    start = next;
                    continue;
                } else {
                    throw new IOException("Unexpected top-level IR in globals part " + partIndex
                        + " at character " + start);
                }

                int size = next - start;
                if (writer == null || size > GLOBAL_UNIT_CHARS - shardChars) {
                    if (writer != null) {
                        writer.close();
                        writer = null;
                    }
                    String name = "_globals" + partIndex + "_" + shardIndex++;
                    Path spool = spoolDir.resolve(name + ".body");
                    writer = Files.newBufferedWriter(spool, StandardCharsets.UTF_8);
                    units.add(new AssemblyUnit(name + ".ll", null, spool));
                    shardChars = 0;
                }

                if (localLinkage >= 0) {
                    // This symbol can now be referenced from another unit in the same executable.
                    writer.write(text, start, localLinkage - start);
                    writer.write("hidden");
                    writer.write(text, linkageEnd, next - linkageEnd);
                } else {
                    writer.write(text, start, size);
                }
                shardChars += size;
                start = next;
            }
        } finally {
            if (writer != null) writer.close();
        }
    }

    private static IOException unwrapIOException(RuntimeException e) {
        for (Throwable t = e; t != null; t = t.getCause()) {
            if (t instanceof java.io.UncheckedIOException u) return u.getCause();
        }
        return null;
    }

    /**
     * About how long the text of a function is. The real length would not do: a build that records a profile writes a
     * bit more than the one that uses it. If they put other classes together, small functions would be inlined at other
     * places before Clang looks for the counters, and those functions would lose their profile.
     */
    private static long estimatedBytes(Function func) {
        long instructions = 0;
        for (var block : func.getBlocks()) instructions += block.getInstructions().size();
        return 200 + 220 * instructions;
    }

    private static List<ClassUnit> partitionClassBodies(Map<String, Path> classSpools, Map<String, Long> classBytes,
                                                       long maxUnitBytes, Map<String, String> known,
                                                       Map<String, String> unitOfClass) {
        List<ClassUnit> units = new ArrayList<>();
        if (!known.isEmpty()) {
            // A class that grew must not push others into another unit; new classes get a unit of their own.
            Map<String, List<Path>> bodiesOf = new TreeMap<>();
            for (Map.Entry<String, Path> entry : new TreeMap<>(classSpools).entrySet()) {
                String unit = known.getOrDefault(entry.getKey(), entry.getKey());
                bodiesOf.computeIfAbsent(unit, k -> new ArrayList<>()).add(entry.getValue());
            }
            bodiesOf.forEach((name, paths) -> units.add(new ClassUnit(name, paths)));
            return units;
        }
        List<Path> bodies = new ArrayList<>();
        List<Map.Entry<String, Path>> classes = new ArrayList<>(classSpools.entrySet());
        classes.sort(Map.Entry.comparingByKey());
        long bytes = 0;
        String firstClass = null;
        {
            for (int jnIdx6 = 0; jnIdx6 < classes.size(); jnIdx6++) { Map.Entry<String, Path> entry = ((List<? extends Map.Entry<String, Path>>) classes).get(jnIdx6);
            long size = classBytes.getOrDefault(entry.getKey(), 0L);
            if (!bodies.isEmpty() && (maxUnitBytes == 0 || size > maxUnitBytes - bytes)) {
                units.add(new ClassUnit(firstClass, List.copyOf(bodies)));
                bodies.clear();
                bytes = 0;
            }
            if (bodies.isEmpty()) firstClass = entry.getKey();
            unitOfClass.put(entry.getKey(), firstClass);
            bodies.add(entry.getValue());
            bytes += size;
        } }
        if (!bodies.isEmpty()) {
            units.add(new ClassUnit(firstClass, List.copyOf(bodies)));
        }
        return units;
    }

    private static String readClassBodies(List<Path> sources) throws IOException {
        if (sources.size() == 1) {
            return readSpool(sources.getFirst());
        }
        StringBuilder body = new StringBuilder();
        {
            for (int jnIdx7 = 0; jnIdx7 < sources.size(); jnIdx7++) { Path source = ((List<? extends Path>) sources).get(jnIdx7);
            appendSpool(body, source);
            body.append('\n');
        } }
        return body.toString();
    }

    private static String readSpool(Path spool) throws IOException {
        StringBuilder sb = new StringBuilder((int) Math.min(Files.size(spool), Integer.MAX_VALUE - 16));
        appendSpool(sb, spool);
        return sb.toString();
    }

    private static void appendSpool(StringBuilder sb, Path spool) throws IOException {
        char[] chunk = new char[1 << 20];
        try (java.io.Reader r = Files.newBufferedReader(spool, StandardCharsets.UTF_8)) {
            for (int n; (n = r.read(chunk)) > 0; ) sb.append(chunk, 0, n);
        }
    }

    private static Path spoolPath(Path spoolDir, String className) {
        return spoolDir.resolve(className + ".body");
    }

    private static java.io.Writer openSpool(Path spool) throws IOException {
        if (spool.getParent() != null) Files.createDirectories(spool.getParent());
        return Files.newBufferedWriter(spool, StandardCharsets.UTF_8,
            java.nio.file.StandardOpenOption.CREATE,
            java.nio.file.StandardOpenOption.WRITE,
            java.nio.file.StandardOpenOption.APPEND);
    }

    private static void deleteTree(Path root) throws IOException {
        if (!Files.exists(root)) return;
        List<Path> paths;
        try (java.util.stream.Stream<Path> walk = Files.walk(root)) {
            paths = walk.sorted(Comparator.reverseOrder()).toList();
        }
        for (Path p : paths) Files.deleteIfExists(p);
    }

    /**
     * Builds the prelude for a single .ll file, including only the type
     * definitions and function declarations that are actually needed by
     * {@code bodyContent}.
     *
     * <p>Algorithm:</p>
     * <ol>
     *   <li>Every possible candidate (vtable types, reflection ABI types,
     *       lambda structs, class structs, runtime declares) is parsed into
     *       one ordered map {@code name -> definition-line}.</li>
     *   <li>All {@code %Type} and {@code @func} names occurring in
     *       {@code bodyContent} are collected (string literals are
     *       skipped).</li>
     *   <li>From those names the ones present in the map are selected, and
     *       their dependencies are added recursively: if a type definition
     *       references other types, those are pulled in as well.</li>
     *   <li>All definitions that made it into the set are emitted in their
     *       original order. That order guarantees dependent types are declared
     *       after their dependencies (the emitter already follows it).</li>
     * </ol>
     */
    private String buildFilteredPrelude(String bodyContent,
                                        String externs,
                                        Map<String, String> allDefs,
                                        RegionSet defKeys) {

        // Transitive closure of the set of used names. The two texts are
        // scanned separately instead of concatenating a copy of the body.
        Set<String> needed = new LinkedHashSet<>();
        Deque<String> worklist = new ArrayDeque<>();

        seedFilter(needed, worklist, defKeys, bodyContent);
        seedFilter(needed, worklist, defKeys, externs);

        while (!worklist.isEmpty()) {
            String name = worklist.poll();
            String def = allDefs.get(name);
            if (def == null) continue;
            seedFilter(needed, worklist, defKeys, def);
        }

        StringBuilder sb = new StringBuilder();
        // The module header carries the target platform configured for
        // this build: the value detected from the build host by default,
        // or whatever the CLI's --target / --data-layout options
        // supplied. Both lines come from a single TargetPlatform value,
        // so a partial override cannot produce a triple that disagrees
        // with its datalayout.
        sb.append(targetPlatform.preamble());

        for (Map.Entry<String, String> e : allDefs.entrySet()) {
            if (needed.contains(e.getKey())) {
                sb.append(e.getValue()).append('\n');
            }
        }
        sb.append('\n');
        return sb.toString();
    }

    /**
     * Parses a block of textual LLVM definitions into a {@code symbol -> line}
     * map.
     *
     * <p>Only single-line definitions are recognised:</p>
     * <ul>
     *   <li>{@code %Name = type { ... }} — key {@code "%Name"};</li>
     *   <li>{@code declare ... @name(...) ...} — key {@code "@name"}.</li>
     * </ul>
     *
     * <p>Every block produced by the runtime
     * ({@code getVtableTypeDefinition}, {@code generateTypeDefinitions},
     * {@code generateStructDefinitions}, {@code emitExtraStructs},
     * {@code getDeclarations}) consists solely of single-line definitions, so
     * a more elaborate parser is unnecessary.</p>
     */
    private static Map<String, String> parseSingleLineDefinitions(String text) {
        Map<String, String> out = new LinkedHashMap<>();
        if (text == null) return out;

        for (String rawLine : text.split("\n")) {
            String line = rawLine.trim();
            if (line.isEmpty() || line.startsWith(";")) continue;

            if (line.startsWith("%")) {
                int eq = line.indexOf(" = type ");
                if (eq > 0) {
                    String name = line.substring(0, eq).trim();
                    out.put(name, line);
                }
            } else if (line.startsWith("declare ")) {
                int at = line.indexOf('@');
                if (at > 0) {
                    int paren = line.indexOf('(', at);
                    int nameEnd = (paren > 0) ? paren : line.length();
                    out.put(line.substring(at, nameEnd), line);
                }
            }
        }
        return out;
    }

    /**
     * Adds every name from {@code text} that exists in {@code allDefs} to
     * {@code needed}/{@code worklist}.
     *
     * <p>The content of string literals {@code "..."} is ignored: LLVM escapes
     * {@code \\XX} are not expanded, but an escaped quote or backslash is
     * skipped correctly. This guards against false positives on strings that
     * contain {@code %} or {@code @}.</p>
     */
    private static void seedFilter(Set<String> needed,
                                   Deque<String> worklist,
                                   RegionSet defKeys,
                                   String text) {
        if (text == null || text.isEmpty()) return;

        int n = text.length();
        int i = 0;
        while (i < n) {
            char c = text.charAt(i);

            // Skip a whole string literal.
            if (c == '"') {
                i++;
                while (i < n) {
                    char d = text.charAt(i);
                    if (d == '\\' && i + 1 < n) { i += 2; continue; }
                    if (d == '"') { i++; break; }
                    i++;
                }
                continue;
            }

            // Reference to a type (%Type) or a symbol (@func).
            if (c == '%' || c == '@') {
                int start = i;
                int j = i + 1;
                int h = c; // String.hashCode polynomial over the token, sigil included
                while (j < n) {
                    char d = text.charAt(j);
                    boolean ident =
                           (d >= 'a' && d <= 'z')
                        || (d >= 'A' && d <= 'Z')
                        || (d >= '0' && d <= '9')
                        || d == '_' || d == '.' || d == '$' || d == '-';
                    if (!ident) break;
                    h = 31 * h + d;
                    j++;
                }
                if (j > start + 1) {
                    String key = defKeys.find(text, start, j, h); // no substring per token
                    if (key != null && needed.add(key)) {
                        worklist.add(key);
                    }
                }
                i = j;
                continue;
            }

            i++;
        }
    }

    /**
     * Type of one top-level global as emitted in the textual IR: its LLVM
     * type string and whether it was declared {@code constant}.
     */
    private static final class GlobalDecl {
        final String type;
        final boolean constant;
        GlobalDecl(String type, boolean constant) {
            this.type = type;
            this.constant = constant;
        }
    }

    private record GlobalDefinition(String name, GlobalDecl declaration, int end,
                                    int localLinkage, int linkageEnd) {}

    private static GlobalDefinition readGlobalDefinition(String src, int start, int lineEnd) {
        int eq = src.indexOf('=', start, lineEnd);
        if (eq <= start + 1) return null;
        int typeStart = eq + 1;
        while (typeStart < lineEnd && Character.isWhitespace(src.charAt(typeStart))) typeStart++;
        int localLinkage = -1;
        int linkageEnd = -1;
        boolean constant = false;
        while (typeStart < lineEnd) {
            int end = matchLinkageKeyword(src, typeStart, lineEnd);
            if (end < 0) break;
            String keyword = src.substring(typeStart, end);
            if (keyword.equals("private") || keyword.equals("internal")) {
                localLinkage = typeStart;
                linkageEnd = end;
            }
            if (keyword.equals("constant")) constant = true;
            typeStart = end;
            while (typeStart < lineEnd && Character.isWhitespace(src.charAt(typeStart))) typeStart++;
        }
        int typeEnd = scanTypeToken(src, typeStart, lineEnd);
        if (typeEnd <= typeStart) return null;
        return new GlobalDefinition(src.substring(start + 1, eq).stripTrailing(),
            new GlobalDecl(src.substring(typeStart, typeEnd).intern(), constant),
            skipInitializer(src, typeEnd, src.length()), localLinkage, linkageEnd);
    }

    private static final String[] LLVM_GLOBAL_MODIFIERS = {
        "private", "internal", "linkonce_odr", "weak_odr", "linkonce", "weak", "external",
        "common", "appending", "extern_weak", "dllimport", "dllexport", "thread_local",
        "hidden", "protected", "dso_local", "dso_preemptable",
        "unnamed_addr", "local_unnamed_addr", "constant", "global"
    };

    /**
     * Matches one LLVM linkage/precedence keyword at offset {@code i} and
     * returns the index just past it, or -1 when the next token is not a
     * keyword. Never scans past {@code limit}.
     */
    private static int matchLinkageKeyword(String s, int i, int limit) {
        for (String kw : LLVM_GLOBAL_MODIFIERS) {
            int after = i + kw.length();
            if (after > limit || after > s.length()) continue;
            if (!s.regionMatches(i, kw, 0, kw.length())) continue;
            if (after < s.length() && after != limit
                && !Character.isWhitespace(s.charAt(after))) continue;
            return after;
        }
        return -1;
    }

    /**
     * Scans one LLVM type token starting at offset {@code i}; returns the
     * index just past the token, or -1 when the position does not hold the
     * start of a type. Bracketed array/struct types are consumed as a single
     * balanced unit.
     */
    private static int scanTypeToken(String s, int i, int limit) {
        if (i >= limit) return -1;
        char c = s.charAt(i);
        if (c == '[' || c == '{') {
            char close = (c == '[') ? ']' : '}';
            int depth = 0;
            while (i < s.length()) {
                char ch = s.charAt(i);
                if (ch == c) depth++;
                else if (ch == close) { depth--; if (depth == 0) return i + 1; }
                i++;
            }
            return -1;
        }
        int start = i;
        while (i < s.length()) {
            char ch = s.charAt(i);
            if (Character.isWhitespace(ch) || ch == ',' || ch == '}' || ch == ']') break;
            i++;
        }
        return i > start ? i : -1;
    }

    /**
     * Skips the remainder of a global definition — its initializer, which may
     * span several lines and contain brace/bracket-balanced literals — so the
     * next line begins at {@code i}.
     *
     * <p>The skip is string-literal aware. LLVM string literals (both
     * {@code "..."} and {@code c"..."}) can legally contain raw {@code '['},
     * {@code ']'}, {@code '{'} and {@code '}'} bytes, and the emitted
     * {@code @.str.*} constants do exactly that: any Java string containing a
     * bracket or a brace — for example the vtable slot string
     * {@code class '[B', slot 'wait(JI)V'} — is emitted with the byte verbatim
     * inside {@code c"..."}. Treating those bytes as structural nesting
     * desynchronizes {@code depth}, the initializer skip never terminates at
     * its own newline, and every subsequent global definition is swallowed by
     * a single call. The result is that {@code knownGlobals} is truncated,
     * {@code buildExterns} emits no {@code external constant} line for the
     * dropped {@code @.str.*} symbols, and clang rejects every per-class
     * module with "use of undefined value '@.str....'".</p>
     *
     * <p>While the scanner is inside a string, {@code depth} is left
     * unchanged. A backslash consumes the following character so that an
     * escaped quote ({@code \22}, which is how {@code typeStringConstant}
     * renders {@code "}) or an escaped bracket ({@code \5B}) does not
     * terminate the string early or perturb the counter.</p>
     */
    private static int skipInitializer(String s, int start, int n) {
        int depth = 0, i = start;
        boolean inString = false;
        while (i < n) {
            char c = s.charAt(i);
            if (inString) {
                if (c == '\\') {
                    // Consume the backslash and the character it escapes.
                    // LLVM escapes are either \" or \\ or a two-digit hex
                    // escape \XX; in every form the byte immediately after
                    // the backslash must not be interpreted as a quote or
                    // as a bracket.
                    i += 2;
                    continue;
                }
                if (c == '"') {
                    inString = false;
                }
                // Inside a string literal, '[', ']', '{', '}' are data,
                // not structural nesting: `depth` must not change.
            } else {
                if (c == '"') {
                    inString = true;
                } else if (c == ';') {
                    int lineEnd = s.indexOf('\n', i);
                    if (lineEnd < 0) return n;
                    if (depth == 0) return lineEnd + 1;
                    i = lineEnd;
                } else if (c == '{' || c == '[' || c == '(') {
                    depth++;
                } else if (c == '}' || c == ']' || c == ')') {
                    depth--;
                } else if (c == '\n' && depth == 0) {
                    return i + 1;
                }
            }
            i++;
        }
        return i;
    }

    /**
     * Scans the emitted body for {@code @symbol} references and emits:
     *
     * <ul>
     *   <li>an {@code external} global/constant declaration for each name
     *       that maps to a known global defined in another unit,</li>
     *   <li>a {@code declare} line for each referenced function the current
     *       file does not define ({@code module.getFunction(name)}).</li>
     * </ul>
     *
     * Local SSA names ({@code %...}) and LLVM intrinsics
     * ({@code @llvm.*}) are ignored.
     *
     * <p><b>Identifier character set.</b> LLVM permits {@code $} inside
     * unquoted identifiers — every symbol that involves an inner or
     * anonymous Java class carries at least one, because the JVM uses
     * {@code $} as the separator between an outer class and its nested
     * class, and {@code LlvmRuntime.mangleMethod} intentionally preserves
     * it (it only replaces characters outside {@code [a-zA-Z0-9_]}) —
     * and the mangled names produced for destructors use the raw internal
     * class name with {@code '/'} and {@code '.'} folded to {@code '_'}
     * but <em>not</em> {@code '$'}. A previous revision scanned only
     * {@code [a-zA-Z0-9_.]} and therefore truncated
     * {@code @__destruct_com_sun_crypto_provider_SunJCE$1} to
     * {@code @__destruct_com_sun_crypto_provider_SunJCE}, looked up the
     * wrong name in the module, found nothing, and emitted no
     * {@code declare}. clang then rejected every per-class .ll file that
     * contained a call to such a destructor with
     *
     * <pre>
     * error: use of undefined value '@__destruct_...$1'
     * </pre>
     *
     * <p>The character set below matches the one used by
     * {@link #seedFilter(Set, Deque, RegionSet, String)} and by every symbol
     * that {@code LlvmRuntime.mangleMethod} actually produces.</p>
     *
     * <p>The body of a typical class references a few dozen globals, so the
     * resulting extern block is a few KB rather than the tens of MB that the
     * whole-module extern list would be.</p>
     */
    private String buildExterns(String bodyContent,
                                Map<String, GlobalDecl> knownGlobals,
                                Map<String, String> knownFunctionDecls,
                                Module module) {
        List<String> used = collectUsedSymbols(bodyContent);
        Set<String> definedHere = collectLocalDefinitions(bodyContent);
        String adapters = buildJniAliasAdapters(used, definedHere, module);
        if (!adapters.isEmpty()) {
            // Only the adapter text is new; scan it instead of the whole body again.
            java.util.TreeSet<String> all = new java.util.TreeSet<>(used);
            all.addAll(collectUsedSymbols(adapters));
            used = new ArrayList<>(all);
            definedHere.addAll(collectLocalDefinitions(adapters));
        }

        StringBuilder sb = new StringBuilder(adapters);
        {
            for (int jnIdx11 = 0; jnIdx11 < used.size(); jnIdx11++) { String name = ((List<? extends String>) used).get(jnIdx11);
            if (name.startsWith("llvm.")) continue;
            if (definedHere.contains(name)) continue;
            GlobalDecl d = knownGlobals.get(name);
            if (d != null) {
                if (d.constant) {
                    sb.append("@").append(name).append(" = external dso_local constant ")
                      .append(d.type).append("\n");
                } else {
                    sb.append("@").append(name).append(" = external dso_local global ")
                      .append(d.type).append(globalEmitter.finalFieldAttribute(name)).append("\n");
                }
                continue;
            }
            String declaration = knownFunctionDecls.get(name);
            if (declaration != null) {
                sb.append(declaration).append('\n');
                continue;
            }
            Function func = module.getFunction(name);
            if (func != null) {
                // _module.ll has the default of a native method. The linker imports nothing for a name that is defined here.
                sb.append(emitDeclaration(func));
                continue;
            }
            if (name.startsWith(ReceiverProfile.LOOKUP)) {
                sb.append("declare i8* @").append(name).append("(%JNativeVTable*)\n");
                continue;
            }
            if (name.startsWith(ReceiverProfile.CHECK)) {
                sb.append("declare i1 @").append(name).append("(%JNativeVTable*, i64)\n");
                continue;
            }
            if (name.equals(ReceiverProfile.NO_POLL)) {
                sb.append("declare void @").append(name).append("() \"call-inline-cost\"=\"0\"\n");
                continue;
            }
            if (name.startsWith("refclass_")) {
                sb.append("@").append(name).append(" = extern_weak global %ReflectionClass\n");
                continue;
            }
            if (name.startsWith("__jnative_fn_")) {
                String stub = weakNativeStub(name, bodyContent, adapters);
                if (stub != null) sb.append(stub);
            }
        } }
        return sb.toString();
    }

    private static final String NATIVE_PREFIX = "__jnative_fn_";
    private static final String NATIVE_WRAP_PREFIX = "__jnrc_fn_";

    // Leaf natives: no references, no allocation, no Java callbacks, never block.
    static final Set<String> LEAF_NATIVES = Set.of(
        "__jnative_fn_java_lang_System_nanoTime___J",
        "__jnative_fn_java_lang_System_currentTimeMillis___J",
        "__jnative_fn_java_lang_Float_floatToRawIntBits__F_I",
        "__jnative_fn_java_lang_Float_intBitsToFloat__I_F",
        "__jnative_fn_java_lang_Double_doubleToRawLongBits__D_J",
        "__jnative_fn_java_lang_Double_longBitsToDouble__J_D");

    // Natives that only touch memory, their return root or immortal class metadata. They need no frame,
    // and no safepoint either: the loops around them have one.
    private static final java.util.regex.Pattern FRAMELESS_NATIVES = java.util.regex.Pattern.compile(
        "__jnative_fn_(?:jdk_internal_misc_Unsafe_(?:"
            + "(?:get|put|compareAndSet|compareAndExchange|weakCompareAndSet|getAndSet|getAndAdd)"
            + "(?:Int|Long|Byte|Short|Char|Float|Double|Boolean|Reference)(?:Volatile|Acquire|Release|Opaque|Plain)?"
            + "|putOrdered(?:Int|Long))__.*"
            + "|java_lang_Thread_currentThread___Ljava_lang_Thread_"
            + "|java_lang_ref_Reference_get0___Ljava_lang_Object_"
            + "|java_lang_ref_Reference_refersTo0__Ljava_lang_Object__Z"
            + "|java_lang_Class_(?:isInterface|isArray|isPrimitive|isHidden)___Z"
            + "|java_lang_Class_getSuperclass___Ljava_lang_Class_"
            + "|java_lang_Class_isInstance__Ljava_lang_Object__Z"
            + "|java_lang_Class_isAssignableFrom__Ljava_lang_Class__Z"
            + "|java_lang_Object_getClass___Ljava_lang_Class_"
            + "|java_lang_Object_hashCode___I"
            + "|java_lang_System_identityHashCode__Ljava_lang_Object__I"
            + "|jdk_internal_vm_vector_VectorSupport_[a-zA-Z]+0__.*)");

    private static String[] wrapNativeCalls(String body, String externs) {
        Map<String, String[]> sigs = new HashMap<>();
        for (String line : externs.split("\n")) {
            String l = line.trim();
            String head = l.startsWith("declare ") ? "declare " : l.startsWith("define weak ") ? "define weak " : null;
            if (head == null) continue;
            int at = l.indexOf(" @" + NATIVE_PREFIX);
            if (at < 0) continue;
            int open = l.indexOf('(', at);
            if (open < 0) continue;
            int close = matchingParen(l, open);
            if (close < 0) continue;
            String params = l.substring(open + 1, close);
            if (params.contains("...")) continue;
            if (LEAF_NATIVES.contains(l.substring(at + 2, open))) continue;
            sigs.put(l.substring(at + 2, open), new String[]{l.substring(head.length(), at).trim(), params});
        }
        if (sigs.isEmpty()) return new String[]{body, externs};
        StringBuilder out = new StringBuilder(body.length() + 64);
        java.util.TreeSet<String> used = new java.util.TreeSet<>();
        int n = body.length();
        int i = 0;
        while (i < n) {
            int at = body.indexOf('@', i);
            if (at < 0) {
                out.append(body, i, n);
                break;
            }
            out.append(body, i, at + 1);
            int j = at + 1;
            while (j < n && isSymbolChar(body.charAt(j))) j++;
            String name = body.substring(at + 1, j);
            if (sigs.containsKey(name)) {
                out.append(NATIVE_WRAP_PREFIX).append(name, NATIVE_PREFIX.length(), name.length());
                used.add(name);
            } else {
                out.append(name);
            }
            i = j;
        }
        if (used.isEmpty()) return new String[]{body, externs};
        StringBuilder wrappers = new StringBuilder(externs);
        for (String name : used) {
            String[] sig = sigs.get(name);
            String ret = sig[0];
            List<String> types = splitTopLevel(sig[1]);
            StringBuilder formals = new StringBuilder();
            StringBuilder actuals = new StringBuilder();
            for (int k = 0; k < types.size(); k++) {
                if (k > 0) {
                    formals.append(", ");
                    actuals.append(", ");
                }
                String ty = types.get(k);
                int sp = ty.indexOf(' ');
                if (sp > 0 && !ty.startsWith("{") && !ty.startsWith("<") && !ty.startsWith("[")) ty = ty.substring(0, sp);
                formals.append(ty).append(" %a").append(k);
                actuals.append(ty).append(" %a").append(k);
            }
            String wrapped = NATIVE_WRAP_PREFIX + name.substring(NATIVE_PREFIX.length());
            wrappers.append("define linkonce_odr hidden ").append(ret).append(" @").append(wrapped)
                .append("(").append(formals).append(") {\n");
            boolean light = FRAMELESS_NATIVES.matcher(name).matches();
            if (!light) wrappers.append("  %jn_nf = call i32 @__jnative_rc_native_enter()\n");
            boolean isVoid = "void".equals(ret);
            wrappers.append("  ").append(isVoid ? "" : "%jn_r = ").append("call ").append(ret).append(" @").append(name)
                .append("(").append(actuals).append(")\n");
            String retRef = "null";
            if (!light && !isVoid && ret.endsWith("*")) {
                if ("i8*".equals(ret)) {
                    retRef = "%jn_r";
                } else {
                    wrappers.append("  %jn_rp = bitcast ").append(ret).append(" %jn_r to i8*\n");
                    retRef = "%jn_rp";
                }
            }
            if (!light) wrappers.append("  call void @__jnative_rc_native_exit(i32 %jn_nf, i8* ").append(retRef).append(")\n");
            wrappers.append(isVoid ? "  ret void\n" : "  ret " + ret + " %jn_r\n").append("}\n");
        }
        return new String[]{out.toString(), wrappers.toString()};
    }

    private static boolean isSymbolChar(char c) {
        return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9')
            || c == '_' || c == '.' || c == '$' || c == '-';
    }

    private static int matchingParen(String s, int open) {
        int depth = 0;
        for (int k = open; k < s.length(); k++) {
            char c = s.charAt(k);
            if (c == '(') depth++;
            else if (c == ')' && --depth == 0) return k;
        }
        return -1;
    }

    private static List<String> splitTopLevel(String s) {
        List<String> out = new ArrayList<>();
        int depth = 0;
        int start = 0;
        for (int k = 0; k < s.length(); k++) {
            char c = s.charAt(k);
            if (c == '(' || c == '[' || c == '{' || c == '<') depth++;
            else if (c == ')' || c == ']' || c == '}' || c == '>') depth--;
            else if (c == ',' && depth == 0) {
                String part = s.substring(start, k).trim();
                if (!part.isEmpty()) out.add(part);
                start = k + 1;
            }
        }
        String last = s.substring(start).trim();
        if (!last.isEmpty()) out.add(last);
        return out;
    }

    /** Unique {@code @symbol} names in the text, sorted. */
    private static List<String> collectUsedSymbols(String bodyContent) {
        RegionSet used = new RegionSet(256);
        int i = 0, n = bodyContent.length();
        while ((i = bodyContent.indexOf('@', i)) >= 0) {
            int j = i + 1;
            int h = 0;
            while (j < n) {
                char c = bodyContent.charAt(j);
                // a-zA-Z0-9_ . $ - — the exact set LLVM accepts in
                // unquoted identifiers and the exact set the mangler
                // produces.
                if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z')
                    || (c >= '0' && c <= '9') || c == '_' || c == '.'
                    || c == '$' || c == '-') {
                    h = 31 * h + c;
                    j++;
                } else {
                    break;
                }
            }
            if (j > i + 1) used.addRegion(bodyContent, i + 1, j, h); // allocates only first sighting
            i = j;
        }

        List<String> out = used.toList();
        Collections.sort(out);
        return out;
    }

    private String buildJniAliasAdapters(List<String> sortedUsed, Set<String> definedHere, Module module) {
        StringBuilder sb = new StringBuilder();
        {
            for (int jnIdx12 = 0; jnIdx12 < sortedUsed.size(); jnIdx12++) { String name = ((List<? extends String>) sortedUsed).get(jnIdx12);
            if (definedHere.contains(name)) continue;
            Function func = module.getFunction(name);
            if (func == null || !func.isJniNative() || func.getJniMethodName() == null) continue;
            if (func.getEntryBlock() != null || func.getName().equals(name)) continue;

            String ret = LlvmTypeMapper.toLlvmType(func.getReturnType());
            List<String> types = new ArrayList<>();
            for (Parameter p : func.getParameters()) {
                types.add(LlvmTypeMapper.toLlvmType(LlvmTypeMapper.toCAbiType(p.getType())));
            }
            StringBuilder params = new StringBuilder();
            StringBuilder args = new StringBuilder("i8* %env");
            if (func.isStaticJniNative()) {
                args.append(", i8* bitcast (%ReflectionClass* ")
                    .append(globalEmitter.getRefClassGlobalName(func.getOwnerClass()))
                    .append(" to i8*)");
            }
            for (int k = 0; k < types.size(); k++) {
                if (k > 0) params.append(", ");
                params.append(types.get(k)).append(" %a").append(k);
                args.append(", ").append(types.get(k)).append(" %a").append(k);
            }
            sb.append("define weak ").append(ret).append(" @").append(name)
              .append("(").append(params).append(") {\n");
            sb.append("  %env = call i8* @__jnative_get_jnienv()\n");
            if ("void".equals(ret)) {
                sb.append("  call void @").append(func.getName()).append("(").append(args).append(")\n");
                sb.append("  ret void\n");
            } else {
                sb.append("  %r = call ").append(ret).append(" @").append(func.getName())
                  .append("(").append(args).append(")\n");
                sb.append("  ret ").append(ret).append(" %r\n");
            }
            sb.append("}\n");
        } }
        return sb.toString();
    }

    private static Set<String> collectLocalDefinitions(String body) {
        Set<String> out = new HashSet<>();
        int n = body.length();
        int i = 0;
        while (i < n) {
            int eol = body.indexOf('\n', i);
            if (eol < 0) eol = n;
            int start = i;
            if (body.startsWith("define ", start) || body.startsWith("declare ", start)) {
                int at = body.indexOf(" @", start);
                if (at >= 0 && at < eol) {
                    int paren = body.indexOf('(', at);
                    if (paren > at && paren < eol) out.add(body.substring(at + 2, paren));
                }
            } else if (body.charAt(start) == '@') {
                int end = start + 1;
                while (end < eol && body.charAt(end) != ' ' && body.charAt(end) != '=') end++;
                if (end > start + 1) out.add(body.substring(start + 1, end));
            }
            i = eol + 1;
        }
        return out;
    }

    /** Stub from the first call site in {@code body}, else in {@code extra}. */
    private static String weakNativeStub(String name, String body, String extra) {
        String stub = weakNativeStub(name, body);
        return stub != null || extra.isEmpty() ? stub : weakNativeStub(name, extra);
    }

    /** Profiles, promoted names and hot reload identify a unit by this name, wherever its text lies. */
    private String sourceName(Path outputDir, Path out) {
        return "source_filename = \"" + sourceDir + "/" + outputDir.relativize(out).toString().replace('\\', '/') + "\"\n";
    }

    private void writeLl(Path out, String source, String prelude, String externs, String body) throws IOException {
        NativeAbi abi = new NativeAbi(targetPlatform);
        try (var w = Files.newBufferedWriter(out, StandardCharsets.UTF_8)) {
            w.write(source);
            w.write(abi.adapt(prelude));
            w.write(abi.adapt(externs));
            w.write(abi.adapt(body));
            if (body.contains(LaneOperations.TYPE)) w.write(abi.adapt(LaneOperations.DECLARATIONS));
            if (body.contains("!llvm.loop !")) w.write(LlvmFunctionEmitter.LOOP_METADATA);
            if (targetPlatform.isWindows() && targetPlatform.arch().equals("aarch64") && HotCode.regions(targetPlatform)) w.write(COMPILE_UNIT);
        }
    }

    /** The linker leaves room in front of functions only in objects with the record that LLVM writes for a compile unit. */
    private static final String COMPILE_UNIT = """

            !llvm.dbg.cu = !{!0}
            !llvm.module.flags = !{!2, !3}
            !0 = distinct !DICompileUnit(language: DW_LANG_C, file: !1, emissionKind: NoDebug)
            !1 = !DIFile(filename: "jnative", directory: "")
            !2 = !{i32 2, !"CodeView", i32 1}
            !3 = !{i32 2, !"Debug Info Version", i32 3}
            """;

    private static String weakNativeStub(String name, String body) {
        String key = " @" + name + "(";
        int at = body.indexOf(key);
        if (at < 0) return null;
        int lineStart = body.lastIndexOf('\n', at) + 1;
        int callIdx = body.lastIndexOf("call ", at);
        if (callIdx < lineStart) return null;
        String ret = body.substring(callIdx + 5, at).trim();
        if (ret.isEmpty()) return null;

        List<String> types = new ArrayList<>();
        int p = at + key.length();
        int argStart = p;
        int depth = 1;
        for (; p < body.length() && depth > 0; p++) {
            char c = body.charAt(p);
            if (c == '(' || c == '[' || c == '{') {
                depth++;
            } else if (c == ')' || c == ']' || c == '}') {
                depth--;
                if (depth == 0) addArgType(types, body.substring(argStart, p));
            } else if (c == ',' && depth == 1) {
                addArgType(types, body.substring(argStart, p));
                argStart = p + 1;
            }
        }
        if (depth != 0) return null;

        StringBuilder sb = new StringBuilder();
        sb.append("define weak ").append(ret).append(" @").append(name).append("(")
          .append(String.join(", ", types)).append(") {\n  ret ").append(ret);
        if (!"void".equals(ret)) sb.append(" zeroinitializer");
        sb.append("\n}\n");
        return sb.toString();
    }

    private static void addArgType(List<String> types, String arg) {
        String a = arg.trim();
        if (a.isEmpty()) return;
        int sp = a.indexOf(' ');
        types.add(sp < 0 ? a : a.substring(0, sp));
    }

    private void ensureExternalDeclarations() {
        resolver.forceLoadSystemClass("java/lang/Object");
        resolver.forceLoadSystemClass("java/lang/Class");
        resolver.forceLoadSystemClass("java/lang/NoClassDefFoundError");
        // Class.getModule() reads the `module` slot of every @refclass_*
        // constant, and the slot points at the unnamed-module singleton that
        // generateUnnamedModule() emits. Without this class the emitter has
        // no struct or vtable to build that object from.
        resolver.forceLoadSystemClass("java/lang/Module");
        // The native Class.getResourceAsStream override returns a
        // ByteArrayInputStream over the embedded bytes, and constructs it
        // from C via jnative_class_by_name().
        resolver.forceLoadSystemClass("java/io/InputStream");
        resolver.forceLoadSystemClass("java/io/ByteArrayInputStream");
        resolver.forceLoadSystemClass("java/util/Dictionary");
        resolver.forceLoadSystemClass("java/util/Hashtable");
        resolver.forceLoadSystemClass("java/util/Properties");
        resolver.forceLoadSystemClass("java/util/concurrent/ConcurrentHashMap");
        resolver.forceLoadSystemClass("java/util/concurrent/ConcurrentHashMap$Node");

        // Reflection mirrors created by Class.getDeclared{Fields,Methods,
        // Constructors}0. Their Class<?> objects must exist in
        // reflect_all_classes[] so that jnative_class_by_name() can find
        // them when the native side constructs a mirror.
        //
        // AccessibleObject and Executable are not optional padding: they
        // declare the instance fields that come first in the layout of
        // Field, Method and Constructor (see the layout table in
        // jnative_runtime.h). collectInstanceFields() walks the
        // superclass chain but silently SKIPS a superclass whose ClassNode
        // is missing or external, so leaving either of these unloaded
        // shifts every offset of the three concrete classes and turns the
        // mirror writes in Class.c into writes into a neighbouring field.
        resolver.forceLoadSystemClass("java/lang/reflect/Field");
        resolver.forceLoadSystemClass("java/lang/reflect/Method");
        resolver.forceLoadSystemClass("java/lang/reflect/Constructor");
        resolver.forceLoadSystemClass("java/lang/reflect/AccessibleObject");
        resolver.forceLoadSystemClass("java/lang/reflect/Executable");

        // Thread bootstrap layout setup -- the C runtime needs exact field
        // offsets to synthesise the main thread, its holder and its thread
        // group with the same object layout the LLVM backend uses. Loading
        // the three classes here guarantees they are visible to
        // getFieldOffset() at codegen time, where LlvmGlobalEmitter's
        // generateLayoutConstants() turns them into @THREAD_* /
        // @FH_* / @TG_* LLVM globals.
        resolver.forceLoadSystemClass("java/lang/Thread");
        resolver.forceLoadSystemClass("java/lang/Thread$FieldHolder");
        resolver.forceLoadSystemClass("java/lang/ThreadGroup");

        ensureExternalFunction(
            "__jnative_fn_jdk_internal_util_SystemProps_Raw_cmdProperties___Ljava_util_HashMap_",
            Type.reference("java/util/HashMap"));

        // Route Class.getResourceAsStream to the C override. Every
        // java.lang.Class mirror shares @vtable_java_lang_Class, so this one
        // registration covers the call the JDK makes on ICUBinary.class as
        // well as any other. Declared before the override is registered so
        // resolveVtableEntry() finds the Function object.
        ensureExternalFunction(
            "__jnative_override_Class_getResourceAsStream",
            Type.reference("java/io/InputStream"),
            Type.reference("java/lang/Class"),
            Type.reference("java/lang/String"));
        globalEmitter.overrideMethod(
            "java/lang/Class",
            "getResourceAsStream",
            "(Ljava/lang/String;)Ljava/io/InputStream;",
            "__jnative_override_Class_getResourceAsStream");

        List<? extends Map.Entry<String, byte[]>> jnLoop13 = embeddedResources;
        for (Map.Entry<String, byte[]> e : jnLoop13) {
            globalEmitter.addEmbeddedResource(e.getKey(), e.getValue());
        }

        ensureReflectClassRegistered("java/util/HashMap");
        ensureReflectClassRegistered("java/util/Properties");
        ensureReflectClassRegistered("java/util/concurrent/ConcurrentHashMap");
        ensureReflectClassRegistered("java/io/ByteArrayInputStream");
        // The reflect.Field/Method/Constructor mirrors carry the
        // declaring class, so the @refclass_* constant for the mirror class
        // itself has to be emitted; ensureReflectClassRegistered also
        // recurses into the superclass chain (Executable, AccessibleObject).
        ensureReflectClassRegistered("java/lang/reflect/Field");
        ensureReflectClassRegistered("java/lang/reflect/Method");
        ensureReflectClassRegistered("java/lang/reflect/Constructor");
    }

    private void ensureExternalFunction(String name, Type returnType, Type... paramTypes) {
        if (module.getFunction(name) != null) return;
        Function f = new Function(name, returnType);
        for (int i = 0; i < paramTypes.length; i++) {
            f.addParameter(new Parameter(paramTypes[i], i));
        }
        module.addFunction(f);
    }

    private void ensureReflectClassRegistered(String className) {
        if (reflectInfo == null) return;
        if (className == null || className.isEmpty()) return;

        ClassNode cn = resolver.getClassNode(className);
        if (cn == null || cn.isExternal() || resolver.getClassBytes(className) == null) {
            resolver.forceLoadSystemClass(className);
            cn = resolver.getClassNode(className);
        }
        if (cn == null) return;

        ReflectClassInfo info = reflectInfo.getOrCreateClassInfo(className);
        if (info.getSuperName() == null && cn.getSuperName() != null) {
            info.setSuperName(cn.getSuperName());
        }
        info.getInterfaces().addAll(cn.getInterfaces());

        List<? extends FieldNode> jnLoop14 = cn.getFields();
        for (FieldNode field : jnLoop14) {
            if ((field.getAccess() & Opcodes.ACC_STATIC) == 0) {
                FieldReference ref = new FieldReference(
                    className, field.getName(), field.getDescriptor());
                info.addField(ref);
            }
        }

        List<? extends MethodNode> jnLoop15 = cn.getMethods();
        for (MethodNode mn : jnLoop15) {
            if (mn.getName().equals("<init>")) {
                MethodReference ref = new MethodReference(
                    className, mn.getName(), mn.getDescriptor());
                info.addConstructor(ref);
            }
        }

        String superName = cn.getSuperName();
        if (superName != null && !superName.isEmpty()) {
            ensureReflectClassRegistered(superName);
        }
    }

    private static List<String> jniParamTypes(Function func) {
        List<String> types = new ArrayList<>();
        types.add("i8*");
        if (func.isStaticJniNative()) types.add("i8*");
        for (Parameter p : func.getParameters()) {
            types.add(LlvmTypeMapper.toLlvmType(LlvmTypeMapper.toCAbiType(p.getType())));
        }
        return types;
    }

    private static String jniStringConstant(StringBuilder defs, String global, String value) {
        byte[] bytes = value.getBytes(StandardCharsets.UTF_8);
        StringBuilder lit = new StringBuilder();
        for (byte b : bytes) {
            int c = b & 0xFF;
            if (c >= 0x20 && c < 0x7F && c != '"' && c != '\\') {
                lit.append((char) c);
            } else {
                lit.append('\\').append(String.format("%02X", c));
            }
        }
        int len = bytes.length + 1;
        defs.append(global).append(" = private unnamed_addr constant [").append(len)
            .append(" x i8] c\"").append(lit).append("\\00\"\n");
        return "i8* getelementptr inbounds ([" + len + " x i8], [" + len + " x i8]* "
            + global + ", i32 0, i32 0)";
    }

    static String emitJniTrampoline(Function func) {
        String sym = func.getName();
        String owner = func.getOwnerClass();
        String method = func.getJniMethodName();
        String desc = func.getJniDescriptor();
        String[] values = {
            owner, method, desc,
            LlvmRuntime.toJniSymbolName(owner, method, desc, 1),
            LlvmRuntime.toJniSymbolName(owner, method, desc, 2)
        };

        StringBuilder sb = new StringBuilder();
        String slot = "@__jni_slot_" + sym;
        sb.append(slot).append(" = internal global i8* null\n");
        List<String> refs = new ArrayList<>();
        for (int i = 0; i < values.length; i++) {
            refs.add(jniStringConstant(sb, "@__jni_s" + i + "_" + sym, values[i]));
        }

        List<String> types = jniParamTypes(func);
        String ret = LlvmTypeMapper.toLlvmType(func.getReturnType());
        boolean boolRet = func.getReturnType() == Type.BOOLEAN;
        String nativeRet = boolRet ? "i8" : ret;

        StringBuilder params = new StringBuilder();
        StringBuilder args = new StringBuilder();
        for (int i = 0; i < types.size(); i++) {
            if (i > 0) {
                params.append(", ");
                args.append(", ");
            }
            params.append(types.get(i)).append(" %a").append(i);
            args.append(types.get(i)).append(" %a").append(i);
        }

        sb.append("define weak ").append(ret).append(" @").append(sym)
          .append("(").append(params).append(") {\n");
        sb.append("  %fp = call i8* @__jnative_jni_resolve(i8** ").append(slot);
        for (String r : refs) sb.append(", ").append(r);
        sb.append(")\n");
        sb.append("  %fn = bitcast i8* %fp to ").append(nativeRet)
          .append(" (").append(String.join(", ", types)).append(")*\n");
        if ("void".equals(ret)) {
            sb.append("  call void %fn(").append(args).append(")\n");
            sb.append("  ret void\n");
        } else {
            // These Netty waits take primitive coordinates and do not touch
            // Java roots while parked. Let RC snapshot an idle event loop.
            boolean epollWait = "io/netty/channel/epoll/Native".equals(owner)
                    && switch (method + desc) {
                        case "epollWait0(IJIIIIJ)J", "epollWait(IJII)I", "epollBusyWait0(IJI)I" -> true;
                        default -> false;
                    };
            if (epollWait) sb.append("  %blocked = call i8* @__jnative_block_begin()\n");
            sb.append("  %r = call ").append(nativeRet).append(" %fn(").append(args).append(")\n");
            if (epollWait) sb.append("  call void @__jnative_block_end(i8* %blocked)\n");
            if (boolRet) {
                sb.append("  %b = icmp ne i8 %r, 0\n");
                sb.append("  ret i1 %b\n");
            } else {
                sb.append("  ret ").append(ret).append(" %r\n");
            }
        }
        sb.append("}\n");
        return sb.toString();
    }

    private String emitDeclaration(Function func) {
        StringBuilder sb = new StringBuilder();
        if (func.isJniNative() && func.getEntryBlock() == null && func.getJniMethodName() != null) {
            sb.append("declare ").append(LlvmTypeMapper.toLlvmType(func.getReturnType()))
              .append(" @").append(func.getName()).append("(")
              .append(String.join(", ", jniParamTypes(func))).append(")\n");
            return sb.toString();
        }
        sb.append("declare ").append(LlvmTypeMapper.toLlvmType(func.getReturnType()))
            .append(" @").append(func.getName()).append("(");
        List<Parameter> params = func.getParameters();
        for (int i = 0; i < params.size(); i++) {
            if (i > 0) sb.append(", ");
            Type pt = params.get(i).getType();
            sb.append(LlvmTypeMapper.toLlvmType(func.getEntryBlock() == null ? LlvmTypeMapper.toCAbiType(pt) : pt));
        }
        sb.append(")\n");
        return sb.toString();
    }

    private static boolean isJdkClass(String owner) {
        if (owner == null) return true;
        return owner.startsWith("java/") || owner.startsWith("javax/")
            || owner.startsWith("jdk/") || owner.startsWith("sun/")
            || owner.startsWith("com/sun/");
    }

    private String emitWeakNativeDefault(Function func) {
        String ret = LlvmTypeMapper.toLlvmType(func.getReturnType());
        StringBuilder sb = new StringBuilder();
        sb.append("define weak ").append(ret).append(" @").append(func.getName()).append("(");
        List<Parameter> params = func.getParameters();
        for (int i = 0; i < params.size(); i++) {
            if (i > 0) sb.append(", ");
            sb.append(LlvmTypeMapper.toLlvmType(LlvmTypeMapper.toCAbiType(params.get(i).getType())));
        }
        sb.append(") {\n  ret ").append(ret);
        if (!"void".equals(ret)) sb.append(" zeroinitializer");
        sb.append("\n}\n");
        return sb.toString();
    }

    private String emitWeakDefaultDefinition(Function func) {
        String ret = LlvmTypeMapper.toLlvmType(func.getReturnType());
        StringBuilder sb = new StringBuilder();
        sb.append("define weak ").append(ret).append(" @").append(func.getName()).append("(");
        List<Parameter> params = func.getParameters();
        for (int i = 0; i < params.size(); i++) {
            if (i > 0) sb.append(", ");
            sb.append(LlvmTypeMapper.toLlvmType(params.get(i).getType()));
        }
        sb.append(") {\n  ret ").append(ret);
        if (!"void".equals(ret)) sb.append(" zeroinitializer");
        sb.append("\n}\n");
        return sb.toString();
    }

    private int safeFieldOffset(String owner, String field, int fallback) {
        try {
            return globalEmitter.getFieldOffset(owner, field);
        } catch (Exception e) {
            log.warn("Could not compute field offset for {}.{}: {}; falling back to {}",
                owner, field, e.getMessage(), fallback);
            return fallback;
        }
    }

    private String generateRunAllInitializers() {
        StringBuilder globals = new StringBuilder();
        StringBuilder sb = new StringBuilder();
        sb.append("define void @__jnative_run_all_initializers() {\n");

        String stringClinitName = "fn_java_lang_String__clinit____V";
        String unsafeConstantsClinitName =
            "fn_jdk_internal_misc_UnsafeConstants__clinit____V";
        for (String base : List.of(unsafeConstantsClinitName, stringClinitName)) {
            Function f = module.getFunction(base);
            if (!clinitWrappers.containsKey(base) && f != null && f.getEntryBlock() != null)
                sb.append("  call void @").append(base).append("()\n");
        }
        for (String wrapper : initializedFirst) sb.append("  call void @").append(wrapper).append("()\n");

        Function stringClinit = module.getFunction(stringClinitName);
        if (stringClinit != null && stringClinit.getEntryBlock() != null) {
            if (clinitWrappers.containsKey(stringClinitName))
                sb.append("  call void @").append(eagerTarget(stringClinitName)).append("()\n");
        } else {
            log.warn("java.lang.String.<clinit> is missing from the module; "
                + "COMPACT_STRINGS will default to false and every String.length() "
                + "will be halved. Check that ClassAnalysis triggers "
                + "triggerClinit(\"java/lang/String\", ...) and that the class has "
                + "bytecode available.");
        }

        String systemClinitName = "fn_java_lang_System__clinit____V";
        String propsClinitName  = "fn_java_util_Properties__clinit____V";
        String unsafeClinitName = "fn_jdk_internal_misc_Unsafe__clinit____V";
        String chmClinitName    = "fn_java_util_concurrent_ConcurrentHashMap__clinit____V";
        String arraysClinitName = "fn_jdk_internal_util_ArraysSupport__clinit____V";
        String setJlaName       = "fn_java_lang_System_setJavaLangAccess___V";
        String characterDataLatin1ClinitName = "fn_java_lang_CharacterDataLatin1__clinit____V";
        String accessibleObjectClinitName = "fn_java_lang_reflect_AccessibleObject__clinit____V";
        /*
         * <clinit> function of java.lang.StackTraceElement$HashedModules.
         *
         * Its static initializer unconditionally calls
         *
         *     ModuleLayer.boot().configuration().findModule("java.base")
         *
         * and ModuleLayer.boot() reads System.bootLayer. The System.bootLayer
         * field is assigned EXCLUSIVELY inside System.initPhase2()
         * (through ModuleBootstrap.boot()) — see System.java:2217-2242.
         *
         * Therefore any invocation of this <clinit> BEFORE Stage 5 runs
         * initPhase2 is guaranteed to NPE. That is exactly what happened:
         * Stage 4 (the eager-<clinit> schedule) invoked it through the
         * lazy-wrapper (fn___lazy_clinit_run_java_lang_StackTraceElement_HashedModules),
         * bypassing the isHashedInJavaBase / VM.isModuleSystemInited()
         * guard inside StackTraceElement, and crashed on the first
         * .configuration() call.
         *
         * Fix: the class is excluded from Stage 4 and initialised
         * explicitly in the new Stage 5b — right after initPhase2, once
         * bootLayer has been assigned, but before the user entry point
         * gains control.
         */
        String hashedModulesClinitName =
            "fn_java_lang_StackTraceElement_HashedModules__clinit____V";

        Function systemClinit = module.getFunction(systemClinitName);
        if (systemClinit != null && systemClinit.getEntryBlock() != null) {
            sb.append("  call void @").append(eagerTarget(systemClinitName)).append("()\n");
        }

        Function setJlaFn = module.getFunction(setJlaName);
        if (setJlaFn != null && setJlaFn.getEntryBlock() != null) {
            sb.append("  call void @").append(setJlaName).append("()\n");
        }

        // ------------------------------------------------------------------
        // Bootstrap prerequisite <clinit>s.
        //
        // Everything in this array runs *before* VM.saveProperties(props).
        // Anything VM.saveProperties reaches transitively — directly or
        // through its own callees — must be initialised here, otherwise the
        // static-field read it performs will see the JVM default (null, 0,
        // false) instead of the value its own <clinit> would have installed.
        //
        // UnsafeConstants is listed *before* Unsafe and must stay that
        // way. Unsafe.<clinit> reads ADDRESS_SIZE0, PAGE_SIZE,
        // BIG_ENDIAN, UNALIGNED_ACCESS and DATA_CACHE_LINE_FLUSH_SIZE
        // out of UnsafeConstants and folds them into Unsafe.ADDRESS_SIZE,
        // Unsafe.PAGE_SIZE, Unsafe.unalignedAccess() and the rest of
        // the derived static state. If UnsafeConstants.<clinit> has not
        // run by then, Unsafe caches the placeholder zeros forever and
        // every Unsafe.allocateMemory() call returns NULL. See
        // UnsafeConstants.c for the full failure chain.
        //
        // CharacterDataLatin1 is the newest addition to the non-Unsafe
        // part of this list. VM.saveProperties() parses the
        // "java.class.version" entry we install in
        // __jnative_make_bootstrap_props() via Integer.parseInt("65"),
        // and Integer.parseInt calls Character.digit(int, int), which
        // calls CharacterData.of(int). The ASCII fast path in
        // CharacterData.of is
        //
        //     if (ch >>> 8 == 0) return CharacterDataLatin1.instance;
        //
        // so it reads a static field of CharacterDataLatin1. If that
        // class's <clinit> has not run yet, `instance` is still null
        // and the subsequent virtual call NPEs on the null receiver.
        // The same Character.digit path is reached by Long.parseLong("-1")
        // for "sun.nio.MaxDirectMemorySize", so one entry covers both
        // parses.
        // ------------------------------------------------------------------
        String[] bootstrapPrereqClinits = {
            accessibleObjectClinitName,
            characterDataLatin1ClinitName,
            unsafeConstantsClinitName,   // MUST precede unsafeClinitName
            unsafeClinitName,
            chmClinitName,
            propsClinitName,
            arraysClinitName,
        };

        // ------------------------------------------------------------------
        // Fail loudly if UnsafeConstants was somehow left out of the
        // module. This can only happen if the reachability analysis
        // stopped triggering clinit on UnsafeConstants when
        // Unsafe.<clinit> reads its fields — which would itself be a
        // bug — but the failure mode it prevents is a silent
        // Unsafe.allocateMemory() == NULL, which is far harder to
        // diagnose at run time than a build-time warning.
        // ------------------------------------------------------------------
        {
            Function ucc = module.getFunction(unsafeConstantsClinitName);
            if (ucc == null || ucc.getEntryBlock() == null) {
                log.warn("jdk.internal.misc.UnsafeConstants.<clinit> is "
                    + "missing from the module; Unsafe.ADDRESS_SIZE will "
                    + "be read as 0 and every Unsafe.allocateMemory() call "
                    + "will return NULL. Check that ClassAnalysis "
                    + "triggers clinit on UnsafeConstants when Unsafe.<clinit> "
                    + "reads its fields.");
            }
        }

        for (String prereq : bootstrapPrereqClinits) {
            Function f = module.getFunction(prereq);
            if (f == null || f.getEntryBlock() == null) continue;
            sb.append("  call void @").append(eagerTarget(prereq)).append("()\n");
        }

        int propsTableOff      = safeFieldOffset("java/util/Properties", "table",       8);
        int propsCountOff      = safeFieldOffset("java/util/Properties", "count",      16);
        int propsThresholdOff  = safeFieldOffset("java/util/Properties", "threshold",  20);
        int propsLoadFactorOff = safeFieldOffset("java/util/Properties", "loadFactor", 24);
        int propsModCountOff   = safeFieldOffset("java/util/Properties", "modCount",   28);
        int propsDefaultsOff   = safeFieldOffset("java/util/Properties", "defaults",   32);
        int propsMapOff        = safeFieldOffset("java/util/Properties", "map",        40);
        int chmTableOff        = safeFieldOffset("java/util/concurrent/ConcurrentHashMap", "table",     24);
        int chmBaseCountOff    = safeFieldOffset("java/util/concurrent/ConcurrentHashMap", "baseCount", 40);
        int chmSizeCtlOff      = safeFieldOffset("java/util/concurrent/ConcurrentHashMap", "sizeCtl",   48);

        String offsetArgs =
            "i32 " + propsTableOff      + ", " +
                "i32 " + propsCountOff      + ", " +
                "i32 " + propsThresholdOff  + ", " +
                "i32 " + propsLoadFactorOff + ", " +
                "i32 " + propsModCountOff   + ", " +
                "i32 " + propsDefaultsOff   + ", " +
                "i32 " + propsMapOff        + ", " +
                "i32 " + chmTableOff        + ", " +
                "i32 " + chmBaseCountOff    + ", " +
                "i32 " + chmSizeCtlOff;

        // ------------------------------------------------------------------
        // Stage 2: install the bootstrap Properties table on java.lang.System.
        //
        // initPhase1 reads System.props (it iterates the saved property
        // names through saveAndRemoveProperties), so the bootstrap table
        // must exist before initPhase1 runs.
        // ------------------------------------------------------------------
        sb.append("  %bootstrap_props = call i8* @__jnative_make_bootstrap_props(")
            .append(offsetArgs).append(")\n");
        appendCountedStaticStore(sb, "%bootstrap_props", "@gv_java_lang_System_props", "%bootstrap_props_old");

        // ------------------------------------------------------------------
        // Stage 3: prime jdk.internal.misc.VM.savedProps.
        //
        // System.initPhase1() is the only writer of
        // @gv_jdk_internal_misc_VM_savedProps in a stock JDK, and it is
        // emitted in stage 5 below, i.e. AFTER the eager <clinit> loop.
        // VM.getSavedProperty(String) throws
        // IllegalStateException("Not yet initialized") while savedProps is
        // still null, and several <clinit> bodies read it transitively:
        //
        //   jdk.internal.loader.ClassLoaders.<clinit>
        //       -> VM.getSavedProperty("jdk.boot.class.path.append")
        //   java.util.concurrent.ThreadLocalRandom.<clinit>
        //       -> VM.getSavedProperty("java.util.secureRandomSeed")
        //   jdk.internal.icu.text.NormalizerBase$NFCModeImpl.<clinit>
        //       -> ... -> Class.getResourceAsStream
        //              -> BootLoader.findResourceAsStream
        //              -> lazy_clinit_run(ClassLoaders)
        //
        // Calling VM.saveProperties(Map) here with the very same bootstrap
        // table that initPhase1 would install removes the ordering
        // dependency without moving the phases: saveProperties() keeps
        // savedProps if it is already set, so the later initPhase1 call
        // becomes a no-op instead of a conflicting second write.
        //
        // The call instruction MUST carry the `i8* ` type prefix on its
        // argument. The LLVM call syntax requires a type token on every
        // argument, including SSA values whose type is already known from
        // their definition; omitting it produces
        //     call void @fn_...(%bootstrap_props)
        // which the LLVM parser rejects with "invalid type for function
        // argument" because it expects a type, not an SSA name, at that
        // position. The same rule applies to every other call site in
        // this method.
        // ------------------------------------------------------------------
        Function saveProps = module.getFunction(
            "fn_jdk_internal_misc_VM_saveProperties__Ljava_util_Map__V");
        if (saveProps != null && saveProps.getEntryBlock() != null) {
            sb.append("  call void @fn_jdk_internal_misc_VM_saveProperties__Ljava_util_Map__V(")
                .append("i8* %bootstrap_props)\n");
        } else {
            log.warn("jdk.internal.misc.VM.saveProperties is missing from the module; "
                + "VM.savedProps stays null during the eager <clinit> schedule and any "
                + "<clinit> calling VM.getSavedProperty will throw "
                + "IllegalStateException(\"Not yet initialized\").");
        }

        // ------------------------------------------------------------------
        // Stage 4: unified initialization schedule.
        //
        // clinitSchedule is the result of Analyzer.sortInitializers(), in
        // which the <clinit> functions and the bootstrap phases
        // System.initPhase1/2/3 are interleaved by a topological sort over
        // the dependency graph. Every phase stands exactly where its
        // dependencies require it: initPhase2, for example, stands before
        // SecurityManager.<clinit>, ModuleLayer.<clinit> and any other
        // <clinit> that (transitively) reads System.bootLayer, because the
        // field-provenance analysis built the corresponding edge.
        //
        // Bootstrap prerequisites (String.<clinit>, System.<clinit>,
        // UnsafeConstants.<clinit>, Unsafe.<clinit>, Properties.<clinit>,
        // ConcurrentHashMap.<clinit>, ArraysSupport.<clinit>,
        // CharacterDataLatin1.<clinit>, AccessibleObject.<clinit>) have
        // already run above and must be skipped.
        //
        // HashedModules.<clinit> (StackTraceElement$HashedModules) is
        // skipped here and executed as a separate Stage 5b: its <clinit>
        // reads System.bootLayer and must run after initPhase3, not right
        // after initPhase2. Field provenance yields only the nearest
        // dependency; the explicit exclusion preserves the "phases fully
        // done" semantics.
        // ------------------------------------------------------------------

        Set<String> bootstrapPrereqNames = Set.of(
            stringClinitName,
            systemClinitName,
            unsafeClinitName,
            unsafeConstantsClinitName,
            chmClinitName,
            propsClinitName,
            arraysClinitName,
            characterDataLatin1ClinitName,
            accessibleObjectClinitName
        );

        int bootstrapPhaseIdx = 0;
        List<ClinitScheduleEntry> currentBatch = new ArrayList<>();
        int batchIdCounter = 0;
        boolean jniPreloaded = false;
        boolean systemPropsInitialized = false;
        globals.append("declare void @__jnative_jni_preload_bundled()\n");

        List<? extends ClinitScheduleEntry> jnLoop18 = clinitSchedule;
        for (ClinitScheduleEntry entry : jnLoop18) {
            Function f = entry.function();
            String name = f.getName();

            if (bootstrapPrereqNames.contains(name)) continue;
            if (name.equals(hashedModulesClinitName)) continue;

            if (!jniPreloaded && !entry.bootstrapPhase() && !isJdkClass(f.getOwnerClass())) {
                if (!currentBatch.isEmpty()) {
                    emitParallelBatch(sb, globals, currentBatch, batchIdCounter++);
                    currentBatch.clear();
                }
                sb.append("  call void @__jnative_jni_preload_bundled()\n");
                jniPreloaded = true;
            }

            // Deferred clinits are NOT in clinitSchedule: Analyzer.sortInitializers
            // removes them before emitting the schedule so that Stage 4 cannot
            // call them eagerly. They run on demand through their lazy wrapper
            // at the first active-use site. See Analyzer.computeDeferredClinits
            // for the full rationale.

            if (entry.bootstrapPhase()) {
                if (!currentBatch.isEmpty()) {
                    emitParallelBatch(sb, globals, currentBatch, batchIdCounter++);
                    currentBatch.clear();
                }
                // Bootstrap phase: call it with zero arguments and discard
                // the result. The arguments are taken from the phase's real
                // signature, so initPhase2(ZZ)I and initPhase1()V are
                // handled correctly and without hard-coding.
                if ("java/lang/System".equals(f.getOwnerClass()) && name.contains("_initPhase1_")) {
                    systemPropsInitialized = true;
                }
                Type retType = f.getReturnType();
                String retLlvm = LlvmTypeMapper.toLlvmType(retType);

                StringBuilder args = new StringBuilder();
                List<Parameter> params = f.getParameters();
                for (int i = 0; i < params.size(); i++) {
                    if (i > 0) args.append(", ");
                    Type pt = params.get(i).getType();
                    args.append(LlvmTypeMapper.toLlvmType(pt))
                        .append(" ").append(zeroLiteralForType(pt));
                }

                if (retType.isVoid()) {
                    sb.append("  call void @").append(name)
                        .append("(").append(args).append(")\n");
                } else {
                    sb.append("  %bootstrap_phase_result_").append(bootstrapPhaseIdx++)
                        .append(" = call ").append(retLlvm)
                        .append(" @").append(name)
                        .append("(").append(args).append(")\n");
                }
            } else {
                // Ordinary <clinit>.
                //
                // A negative parallel group marks a class that participates
                // in a non-trivial cycle in the class dependency graph. Such
                // a class cannot be initialised eagerly: no flat order of
                // its <clinit> can be correct, because the cycle would
                // require one of the members to run before the other.
                //
                // The cyclic <clinit> is therefore SKIPPED here entirely
                // and runs on first use through its lazy wrapper
                // (fn___lazy_clinit_run_*), which the Analyzer installed at
                // every active-use site of the class. Calling the wrapper
                // eagerly from this schedule would defeat the purpose of
                // the lazy mechanism: the wrapper would run the <clinit>
                // body at the very point where the cycle is still open,
                // which is exactly the situation the deferral exists to
                // avoid.
                //
                // The batch is NOT flushed here. A skipped clinit imposes no
                // ordering constraint on the remaining batch, so the batch
                // keeps accumulating and the parallel groups stay intact.
                int pg = entry.parallelGroup();
                if (pg == -1) {

                } else {
                    if (!currentBatch.isEmpty()
                        && currentBatch.getFirst().parallelGroup() != pg) {
                        emitParallelBatch(sb, globals, currentBatch, batchIdCounter++);
                        currentBatch.clear();
                    }
                    currentBatch.add(entry);
                }
            }
        }
        if (!currentBatch.isEmpty()) {
            emitParallelBatch(sb, globals, currentBatch, batchIdCounter++);
        }
        if (!jniPreloaded) {
            sb.append("  call void @__jnative_jni_preload_bundled()\n");
        }

        // ------------------------------------------------------------------
        // Stage 5b: post-bootstrap <clinit> schedule.
        //
        // Classes whose static initializer depends on state that only
        // exists once the module system is fully up. The only member at
        // present is java.lang.StackTraceElement$HashedModules:
        //
        //     static Set<String> HASHED_MODULES = hashedModules();
        //     static Set<String> hashedModules() {
        //         Optional<ResolvedModule> rm =
        //             ModuleLayer.boot()            // <-- System.bootLayer
        //                 .configuration()
        //                 .findModule("java.base");
        //         ...
        //     }
        //
        // System.bootLayer is assigned EXCLUSIVELY inside initPhase2()
        // (through ModuleBootstrap.boot()), so this <clinit> must run
        // after Stage 5. It used to fall into the Stage 4 eager loop and
        // crashed with NPE on ModuleLayer.boot() == null — see the
        // detailed comment on hashedModulesClinitName above.
        //
        // The position within Stage 5b is deliberately AFTER initPhase3:
        // initPhase3 (SystemImpl.initPhase3) installs the final hooks and
        // activates the security managers; by the time it returns, the
        // module layer is guaranteed to be fully functional, and any
        // future class with the same dependency can be added to this same
        // list without risking a race with the bootstrap phases.
        //
        // The call goes through eagerTarget(), not the raw name: the
        // class is marked lazy (it has the wrapper
        // fn___lazy_clinit_run_java_lang_StackTraceElement_HashedModules),
        // and the wrapper owns the __jnative_clinit_enter /
        // __jnative_clinit_exit state machine. Calling the body directly
        // would bypass the state machine and leave the clinit_table in
        // the "not started" state, which would cause a re-initialisation
        // on a later lazy access from Java code.
        // ------------------------------------------------------------------
        {
            Function hashedModulesClinit = module.getFunction(hashedModulesClinitName);
            if (hashedModulesClinit != null && hashedModulesClinit.getEntryBlock() != null) {
                sb.append("  call void @")
                  .append(eagerTarget(hashedModulesClinitName))
                  .append("()\n");
            } else {
                log.warn("java.lang.StackTraceElement$HashedModules.<clinit> "
                    + "is missing from the module; the class will be initialised "
                    + "lazily on the first real access through StackTraceElement. "
                    + "If that access happens before System.initPhase2 has run, "
                    + "the runtime will still NPE on ModuleLayer.boot().");
            }
        }

        // ------------------------------------------------------------------
        // Stage 6: refresh System.props with the fully initialised values.
        //
        // The pre-initPhase1 bootstrap table carries placeholder values for
        // entries that are only meaningful after the VM bootstrap has
        // finished (e.g. java.home resolution in some configurations). The
        // refresh below replaces that placeholder table with the final one
        // before the user entry point runs. Kept at this position: it is
        // after the general <clinit> schedule, so any <clinit> that read
        // the bootstrap table has already seen a consistent snapshot.
        // ------------------------------------------------------------------
        if (!systemPropsInitialized) {
            sb.append("  %final_props = call i8* @__jnative_make_bootstrap_props(")
                .append(offsetArgs).append(")\n");
            appendCountedStaticStore(sb, "%final_props", "@gv_java_lang_System_props", "%final_props_old");
        }

        // ------------------------------------------------------------------
        // End of initializers
        // ------------------------------------------------------------------
        sb.append("  ret void\n");
        sb.append("}\n\n");

        return globals.toString() + sb;
    }

    private static void appendCountedStaticStore(StringBuilder sb, String value, String global, String old) {
        sb.append("  call void @__jnative_rc_inc(i8* ").append(value).append(")\n");
        sb.append("  ").append(old).append(" = load i8*, i8** ").append(global).append("\n");
        sb.append("  store i8* ").append(value).append(", i8** ").append(global).append("\n");
        sb.append("  call void @__jnative_rc_dec(i8* ").append(old).append(")\n");
    }

    /**
     * Emits one parallel batch. Batches of size 1 degrade to a plain
     * sequential call — spawning a thread to run one function costs more
     * than it saves, and the emitter cannot know at compile time whether a
     * size-1 batch is a corner case of a larger level or a genuinely
     * singleton level.
     */
    private void emitParallelBatch(StringBuilder body, StringBuilder globals,
                                   List<ClinitScheduleEntry> batch, int batchId) {
        if (batch.isEmpty()) return;

        if (batch.size() == 1) {
            String name = batch.getFirst().function().getName();
            body.append("  call void @").append(eagerTarget(name)).append("()\n");
            return;
        }

        String arrayName = "__jnative_par_batch_" + batchId;
        globals.append("@").append(arrayName).append(" = private constant [")
               .append(batch.size()).append(" x i8*] [");
        for (int i = 0; i < batch.size(); i++) {
            if (i > 0) globals.append(", ");
            String target = eagerTarget(batch.get(i).function().getName());
            globals.append("i8* bitcast (void ()* @").append(target)
                   .append(" to i8*)");
        }
        globals.append("]\n");

        body.append("  call void @__jnative_run_parallel(i8** bitcast ([")
            .append(batch.size()).append(" x i8*]* @").append(arrayName)
            .append(" to i8**), i32 ").append(batch.size()).append(")\n");
    }

    private String generateMain() {
        StringBuilder sb = new StringBuilder();
        sb.append("define i32 @main(i32 %argc, i8** %argv) {\n");
        sb.append("  call void @__jnative_rc_thread_attach()\n");
        sb.append("  %jn_has_args = icmp sgt i32 %argc, 1\n");
        sb.append("  %jn_arg_count = sub i32 %argc, 1\n");
        sb.append("  %jn_argc = select i1 %jn_has_args, i32 %jn_arg_count, i32 0\n");
        sb.append("  %jn_argv = getelementptr i8*, i8** %argv, i64 1\n");
        sb.append("  %args = call i8* @__jnative_create_string_array(i32 %jn_argc, i8** %jn_argv)\n");
        sb.append("  call void @").append(LlvmRuntime.mangleMethod(entryClass, entryMethod, entryDescriptor)).append("(i8* %args)\n");
        sb.append("  call void @__jnative_wait_non_daemon_threads()\n");
        sb.append("  call void @__jnative_main_exit()\n");
        sb.append("  ret i32 0\n");
        sb.append("}\n\n");

        int ifaceId  = globalEmitter.getInterfaceId("java/lang/Runnable");
        int runSlot  = globalEmitter.getInterfaceMethodSlot("java/lang/Runnable", "run", "()V");
        sb.append("@__jnative_runnable_iface_id = constant i32 ").append(ifaceId).append("\n");
        sb.append("@__jnative_run_method_slot = constant i32 ").append(runSlot).append("\n");

        int toStringSlot = globalEmitter.getVirtualSlot(
            "java/lang/Object", "toString", "()Ljava/lang/String;");
        sb.append("@__jnative_tostring_slot = constant i32 ")
            .append(toStringSlot).append("\n\n");

        int privActionIfaceId = globalEmitter.getInterfaceId("java/security/PrivilegedAction");
        int privActionRunSlot = globalEmitter.getInterfaceMethodSlot(
            "java/security/PrivilegedAction", "run", "()Ljava/lang/Object;");
        sb.append("@__jnative_privilegedaction_iface_id = constant i32 ")
            .append(privActionIfaceId).append("\n");
        sb.append("@__jnative_privilegedaction_run_slot = constant i32 ")
            .append(privActionRunSlot).append("\n");

        int privExcActionIfaceId = globalEmitter.getInterfaceId("java/security/PrivilegedExceptionAction");
        int privExcActionRunSlot = globalEmitter.getInterfaceMethodSlot(
            "java/security/PrivilegedExceptionAction", "run", "()Ljava/lang/Object;");
        sb.append("@__jnative_privilegedexceptionaction_iface_id = constant i32 ")
            .append(privExcActionIfaceId).append("\n");
        sb.append("@__jnative_privilegedexceptionaction_run_slot = constant i32 ")
            .append(privExcActionRunSlot).append("\n\n");

        return sb.toString();
    }

    /**
     * LLVM literal "zero" for an IR type. Bootstrap phases are invoked with
     * zero arguments; the returned result is discarded.
     */
    private String zeroLiteralForType(Type type) {
        if (type == null) return "null";
        if (type == Type.BOOLEAN) return "false";
        if (type == Type.FLOAT || type == Type.DOUBLE) return "0.0";
        if (type.isReference() || type.isArray() || type.isNull()
            || type.isBlock() || type.isUnknown()) {
            return "null";
        }
        return "0";
    }

    private void generateLambdaAdaptors() {
        List<Instruction> lambdaInsts = new ArrayList<>();
        List<? extends Function> jnLoop19 = module.getFunctions();
        for (Function func : jnLoop19) {
            for (BasicBlock block : func.getBlocks()) {
                for (Instruction inst : block.getInstructions()) {
                    if (inst.getOpcode() == Opcode.INVOKEDYNAMIC) {
                        InvokeDynamicInfo info = (InvokeDynamicInfo) inst.getInvokedynamicData();
                        ResolvedCall call = info.resolvedCall();
                        if (call != null && call.getType() == ResolvedCall.Type.LAMBDA) {
                            lambdaInsts.add(inst);
                        }
                    }
                }
            }
        }
        lambdaInsts.sort(Comparator.comparing(inst ->
            ((InvokeDynamicInfo) inst.getInvokedynamicData()).resolvedCall().getLambdaStructName()));
        for (Instruction inst : lambdaInsts) {
            InvokeDynamicInfo info = (InvokeDynamicInfo) inst.getInvokedynamicData();
            createLambdaAdaptor(info.resolvedCall(), info);
        }
        globalEmitter.indexBiFunctions(lambdaInsts);
    }

    private void createLambdaAdaptor(ResolvedCall call, InvokeDynamicInfo info) {
        String lambdaId = call.getLambdaStructName();
        String adaptorName = "adaptor_" + lambdaId;

        Object[] bsmArgs = info.bootstrapArgs();
        if (bsmArgs.length < 2) return;

        if (module.getFunction(adaptorName) != null) return;

        Handle implHandle = (Handle) bsmArgs[1];
        int handleTag = implHandle.getTag();

        boolean isStatic      = (handleTag == Opcodes.H_INVOKESTATIC);
        boolean isConstructor = (handleTag == Opcodes.H_NEWINVOKESPECIAL);

        Opcode callOpcode = switch (handleTag) {
            case Opcodes.H_INVOKESTATIC                          -> Opcode.STATIC_CALL;
            case Opcodes.H_INVOKEINTERFACE                       -> Opcode.INTERFACE_CALL;
            case Opcodes.H_INVOKEVIRTUAL                         -> Opcode.VIRTUAL_CALL;
            case Opcodes.H_INVOKESPECIAL, Opcodes.H_NEWINVOKESPECIAL -> Opcode.SPECIAL_CALL;
            default                                              -> Opcode.STATIC_CALL;
        };

        String implOwner = implHandle.getOwner();
        String implName  = implHandle.getName();
        String implDesc  = implHandle.getDesc();

        if (!(bsmArgs[0] instanceof org.objectweb.asm.Type samType)) return;
        if (samType.getSort() != org.objectweb.asm.Type.METHOD) return;

        String samDescriptor = samType.getDescriptor();
        String samSig        = info.name() + samDescriptor;

        String samInterface = info.lambdaInterface();
        if (samInterface == null) return;

        Type retType = TypeResolver.descToReturnType(samDescriptor);
        List<Type> paramTypes = TypeResolver.descToParamTypes(samDescriptor);

        IrBuilder builder = new IrBuilder(module);
        List<Type> allParamTypes = new ArrayList<>();
        allParamTypes.add(Type.reference("java/lang/Object"));
        allParamTypes.addAll(paramTypes);
        Function adaptorFunc =
            builder.createFunction(adaptorName, retType, allParamTypes);

        globalEmitter.registerLambdaClass(
            lambdaId, samInterface, samSig, adaptorName, call.getCapturedTypes(),
            info.lambdaMarkerInterfaces());

        builder.createBlock(adaptorName + "_entry");
        BasicBlock entry = builder.currentBlock();
        adaptorFunc.setEntryBlock(entry);

        /* -------- load captured fields from the lambda object --------- */
        List<Type>  capturedTypes = call.getCapturedTypes();
        List<Value> loadedCaptures = new ArrayList<>(capturedTypes.size());
        int[] offsets = LlvmGlobalEmitter.lambdaCaptureOffsets(capturedTypes);
        Parameter lambdaObj = adaptorFunc.getParameters().getFirst();

        for (int i = 0; i < capturedTypes.size(); i++) {
            Type capType = capturedTypes.get(i);
            Instruction getField = new Instruction(Opcode.GET_FIELD);
            getField.addOperand(lambdaObj);
            getField.addOperand(new Constant(Type.INT, offsets[i]));
            Temporary tmp = builder.newTemporary(capType);
            getField.setResult(tmp);
            tmp.setDefiningInstruction(getField);
            entry.addInstruction(getField);
            loadedCaptures.add(tmp);
        }

        /* -------- SAM parameters (skip the lambda receiver at slot 0) - */
        List<Value> samArgs = new ArrayList<>();
        for (int i = 1; i < adaptorFunc.getParameters().size(); i++) {
            samArgs.add(adaptorFunc.getParameters().get(i));
        }

        /* =============================================================
         * Constructor reference: REF_newInvokeSpecial.
         *
         * The adaptor must allocate a fresh instance of implOwner and
         * invoke <init> on it. The SAM arguments become the constructor
         * arguments. This path cannot go through the generic dispatch
         * below because the "receiver" is not a capture and not a SAM
         * parameter — it is a freshly allocated object.
         * ============================================================= */
        if (isConstructor) {
            buildConstructorAdaptor(
                builder, entry, implOwner, implDesc, loadedCaptures, samArgs);
            return;
        }

        /* =============================================================
         * Ordinary method reference.
         *
         * Compute the exact arity the target implementation expects:
         * implArity declared parameters, plus the implicit receiver for
         * a non-static method.
         * ============================================================= */
        List<Type> implParamTypes = TypeResolver.descToParamTypes(implDesc);
        int implArity = implParamTypes.size();
        int totalArgs = implArity + (isStatic ? 0 : 1);

        /* Build the argument list according to JLS §15.13.3:            *
         *                                                              *
         *   REF_invokeStatic    : captures || SAM args                 *
         *   REF_invoke* with    : captured[0] || captured[1..]         *
         *     captures present    || SAM args                          *
         *   REF_invoke* without : SAM[0] || SAM[1..]                   *
         *     captures           (SAM[0] plays the receiver role)      */
        List<Value> callArgs = new ArrayList<>();

        if (isStatic) {
            callArgs.addAll(loadedCaptures);
            callArgs.addAll(samArgs);
        } else if (!loadedCaptures.isEmpty()) {
            // Bound instance reference: captures[0] is the receiver,
            // the remaining captures and all SAM args follow.
            callArgs.addAll(loadedCaptures);
            callArgs.addAll(samArgs);
        } else {
            // Unbound instance reference: the first SAM argument is the
            // receiver. This is the branch that used to emit a literal
            // `null` receiver and produced the StringJoiner NPE.
            if (samArgs.isEmpty()) {
                emitUnresolvedAdaptor(entry, adaptorName);
                return;
            }
            callArgs.addAll(samArgs);
        }

        /* Trim or pad to exactly match the target method's arity.      *
         * Trimming discards trailing SAM parameters the implementation *
         * cannot accept; padding inserts null for the inverse case.    */
        while (callArgs.size() > totalArgs) {
            callArgs.removeLast();
        }
        while (callArgs.size() < totalArgs) {
            callArgs.add(new Constant(Type.NULL, null));
        }

        /* JLS §15.13.3: SAM slots are erased (Object) while the target may
         * take primitives, so box/unbox every non-receiver argument. */
        int firstImplArg = isStatic ? 0 : 1;
        for (int i = firstImplArg; i < callArgs.size(); i++) {
            callArgs.set(i, adaptValue(builder, callArgs.get(i), implParamTypes.get(i - firstImplArg)));
        }

        String calleeName = implOwner + "." + implName + implDesc;

        if (callOpcode == Opcode.INTERFACE_CALL) {
            globalEmitter.ensureInterfaceRegistered(implOwner);
        } else if (callOpcode == Opcode.VIRTUAL_CALL) {
            globalEmitter.ensureClassLayoutBuilt(implOwner);
        }

        /* =============================================================
         * Emit the call instruction. Operand layout for the emitter:
         *
         *   STATIC_CALL         : [callee, arg0, arg1, ...]
         *   VIRTUAL/INTERFACE/  : [receiver, callee, arg0, arg1, ...]
         *     SPECIAL_CALL
         * ============================================================= */
        Instruction callInst = new Instruction(callOpcode);
        Constant calleeConst = new Constant(Type.reference(calleeName), calleeName);

        if (isStatic) {
            callInst.addOperand(calleeConst);
            {
                for (int jnIdx22 = 0; jnIdx22 < callArgs.size(); jnIdx22++) { Value arg = ((List<? extends Value>) callArgs).get(jnIdx22);
                callInst.addOperand(arg);
            } }
        } else {
            callInst.addOperand(callArgs.getFirst());
            callInst.addOperand(calleeConst);
            for (int i = 1; i < callArgs.size(); i++) {
                callInst.addOperand(callArgs.get(i));
            }
        }

        /* The call result carries the target's own return type; the SAM's
         * erased return type is reached by boxing/unboxing afterwards. */
        Type implRet = TypeResolver.descToReturnType(implDesc);
        if (!retType.isVoid() && !implRet.isVoid()) {
            Temporary result = builder.newTemporary(implRet);
            callInst.setResult(result);
            result.setDefiningInstruction(callInst);
            entry.addInstruction(callInst);
            builder.createReturn(adaptValue(builder, result, retType));
        } else {
            entry.addInstruction(callInst);
            builder.createReturn(retType.isVoid() ? null : new Constant(Type.NULL, null));
        }
    }

    /**
     * Boxes a primitive {@code v} when {@code to} is a reference, unboxes a
     * reference {@code v} when {@code to} is primitive, otherwise returns
     * {@code v} unchanged. The boxing methods are made reachable by
     * {@code MethodBytecodeVisitor.addMethodRefBoxing}.
     */
    private Value adaptValue(IrBuilder builder, Value v, Type to) {
        Type from = v.getType();
        if (from.isPrimitive() && !to.isPrimitive()) {
            String w = TypeResolver.wrapperClassOf(TypeResolver.primitiveDescriptor(from));
            String callee = w + ".valueOf(" + TypeResolver.primitiveDescriptor(from) + ")L" + w + ";";
            return builder.addInstruction(Opcode.STATIC_CALL, Type.reference(w),
                new Constant(Type.reference(callee), callee), v).getResult();
        }
        if (to.isPrimitive() && (from.isReference() || from.isUnknown())) {
            String w = TypeResolver.wrapperClassOf(TypeResolver.primitiveDescriptor(to));
            String callee = w + "." + to + "Value()" + TypeResolver.primitiveDescriptor(to);
            globalEmitter.ensureClassLayoutBuilt(w);
            return builder.addInstruction(Opcode.VIRTUAL_CALL, to,
                v, new Constant(Type.reference(callee), callee)).getResult();
        }
        return v;
    }

    /**
     * Builds the body of a lambda adaptor for a constructor reference
     * (bootstrap-method handle tag {@code REF_newInvokeSpecial}).
     *
     * <p>A constructor reference such as {@code HashMap::new} binds the
     * constructor {@code <init>} of {@code HashMap} to the SAM. The
     * adaptor's job is to allocate a fresh instance of the class and
     * forward the SAM arguments to {@code <init>}. Unlike an ordinary
     * virtual or static reference, the receiver is neither a capture
     * nor a SAM argument: it is the freshly allocated object.</p>
     *
     * <p>Before this method existed, {@link #createLambdaAdaptor} emitted
     * {@code call <init>(null, ...)} for constructor references. The
     * generated {@code <init>} body begins by writing the object's vtable
     * pointer into {@code *(obj + 0)}, so the immediate consequence was a
     * write to the null address — a SIGSEGV in any constructor reference
     * reachable from the program.</p>
     */
    private void buildConstructorAdaptor(IrBuilder builder,
                                         BasicBlock entry,
                                         String implOwner,
                                         String implDesc,
                                         List<Value> captures,
                                         List<Value> samArgs) {
        List<Type> ctorParamTypes = TypeResolver.descToParamTypes(implDesc);
        int ctorArity = ctorParamTypes.size();

        List<Value> ctorArgs = new ArrayList<>(captures);
        ctorArgs.addAll(samArgs);
        while (ctorArgs.size() > ctorArity) {
            ctorArgs.removeLast();
        }
        while (ctorArgs.size() < ctorArity) {
            ctorArgs.add(new Constant(Type.NULL, null));
        }
        for (int i = 0; i < ctorArity; i++) {
            ctorArgs.set(i, adaptValue(builder, ctorArgs.get(i), ctorParamTypes.get(i)));
        }

        // Ensure the class layout (and its vtable) is built.
        globalEmitter.ensureClassLayoutBuilt(implOwner);

        // Allocate a fresh instance of the target class. Opcode.NEW's
        // operand is a Constant with the class's internal name; the
        // resulting Temporary has type Type.reference(implOwner).
        Instruction newInst = builder.addInstruction(
            Opcode.NEW,
            new Constant(Type.reference(implOwner), implOwner));
        // Reference counting was planned before this function existed.
        newInst.setRcHold(0);
        RefCountPlan plan = module.getRefCountPlan();
        newInst.setRcCyclic(plan != null && plan.getCyclicClasses().contains(implOwner));
        Value obj = newInst.getResult();

        // Invoke <init> on the freshly allocated object. Operand layout
        // for SPECIAL_CALL is [receiver, callee, arg0, arg1, ...].
        String calleeName = implOwner + "." + "<init>" + implDesc;
        Instruction ctorCall = new Instruction(Opcode.SPECIAL_CALL);
        ctorCall.addOperand(obj);
        ctorCall.addOperand(new Constant(Type.reference(calleeName), calleeName));
        {
            for (int jnIdx23 = 0; jnIdx23 < ctorArgs.size(); jnIdx23++) { Value arg = ((List<? extends Value>) ctorArgs).get(jnIdx23);
            ctorCall.addOperand(arg);
        } }
        entry.addInstruction(ctorCall);

        // The adaptor's return value is the constructed object. The
        // emitter bitcasts between i8* reference types automatically
        // when the declared return type differs from the object type
        // (Object vs. HashMap, etc.).
        entry.setTerminator(new ReturnTerminator(obj));
    }

    /**
     * Emits a well-defined failure path for the degenerate case where an
     * unbound method reference has an empty SAM parameter list — a
     * shape Java's method-reference rules never actually produce, but
     * which a malformed {@code invokedynamic} could present.
     *
     * <p>The adaptor calls {@code __jnative_unresolved_slot} with a
     * diagnostic string and returns null. The call is declared
     * {@code noreturn} in {@code LlvmRuntime.getDeclarations()}, so the
     * return terminator is unreachable; it is emitted anyway so the IR
     * remains structurally valid for the LLVM verifier.</p>
     */
    private void emitUnresolvedAdaptor(BasicBlock entry, String adaptorName) {
        String message =
            "unresolvable lambda adaptor " + adaptorName
                + ": SAM declares no parameters but the implementation is "
                + "not static, so no receiver can be derived";

        Instruction unresolved = new Instruction(Opcode.STATIC_CALL);
        unresolved.addOperand(new Constant(
            Type.reference("__jnative_unresolved_slot"), "__jnative_unresolved_slot"));
        unresolved.addOperand(new Constant(
            Type.reference("java/lang/String"), message));
        entry.addInstruction(unresolved);
        entry.setTerminator(new ReturnTerminator(new Constant(Type.NULL, null)));
    }
}
