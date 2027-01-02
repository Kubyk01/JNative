package io.github.kubyk01.application.service.analyzer.dependencyresolver;

import io.github.kubyk01.util.TripleKeyCache;
import io.github.kubyk01.domain.analyzer.Discoverable;

import io.github.kubyk01.application.service.analyzer.reachabilityanalysis.ReachabilityMetadataParser;
import io.github.kubyk01.application.service.analyzer.ssa.TypeResolver;
import io.github.kubyk01.domain.analyzer.dependencyresolver.ClassNode;
import io.github.kubyk01.domain.analyzer.dependencyresolver.FieldNode;
import io.github.kubyk01.domain.analyzer.dependencyresolver.MethodParameterInfo;
import io.github.kubyk01.domain.analyzer.dependencyresolver.MethodNode;
import io.github.kubyk01.domain.analyzer.reachability.ReachabilityMetadata;
import io.github.kubyk01.domain.ir.Type;
import io.github.kubyk01.util.JImage;
import io.github.kubyk01.util.LlvmUtil;
import lombok.Getter;
import lombok.RequiredArgsConstructor;
import lombok.Setter;
import lombok.extern.slf4j.Slf4j;
import org.objectweb.asm.AnnotationVisitor;
import org.objectweb.asm.ClassReader;
import org.objectweb.asm.ClassVisitor;
import org.objectweb.asm.FieldVisitor;
import org.objectweb.asm.MethodVisitor;
import org.objectweb.asm.Opcodes;

import java.io.ByteArrayInputStream;
import java.io.IOException;
import java.io.UncheckedIOException;
import java.io.InputStream;
import java.lang.reflect.Field;
import java.lang.reflect.Method;
import java.lang.reflect.Modifier;
import java.nio.file.*;
import java.util.*;
import java.util.concurrent.ConcurrentHashMap;
import java.util.jar.JarEntry;
import java.util.jar.JarFile;
import reactor.core.publisher.Flux;
import reactor.core.publisher.Mono;
import reactor.core.scheduler.Scheduler;
import reactor.core.scheduler.Schedulers;
import java.util.stream.Collectors;
import java.util.zip.ZipEntry;
import java.util.zip.ZipInputStream;

/**
 * Resolves class metadata from the input (JAR, directory, or single
 * .class) and from the JDK image when the input references a system class.
 * <p>
 * Thread-safe: called concurrently by the reachability walk, the clinit
 * sort, and code generation. classMap and classBytes are concurrent
 * because lazy-load writes into them while other workers read. subclasses
 * value sets are ConcurrentHashMap.newKeySet() so concurrent lazy-load
 * additions cannot break in-flight subclass-closure iteration (the earlier
 * HashMap/HashSet pair produced a CME the first time a class was forced
 * to load during another worker's getSubclasses). The JRT handle is
 * guarded by synchronizing the load methods; every subsequent caller
 * reads the already-assigned field.
 */
@Slf4j
@RequiredArgsConstructor
public class DependencyResolver {

    private record MethodResult(MethodNode method, String foundOwner) {}
    private record ClassImageRead(byte[] bytes, IOException failure) {}
    private record ClassEntryRead(byte[] bytes, IOException failure) {}
    private enum JarJobKind { NESTED, SERVICE, CLASS, METADATA }
    private record JarJob(JarJobKind kind, JarEntry entry, String name) {}
    private final TripleKeyCache<MethodResult> methodCache = new TripleKeyCache<>();

    private static final String NATIVE_IMAGE_METADATA_PREFIX = "META-INF/native-image/";

    @Getter
    private final Map<String, ClassNode> classMap = new ConcurrentHashMap<>();

    /**
     * Raw {@code .class} bytes for every class that has been parsed from
     * a real class file (as opposed to a reflection-only stub).
     *
     * <p>Concurrent because it is written on the same lazy-load path as
     * {@link #classMap} and read concurrently by the IR translator and
     * the reachability walk.</p>
     */
    private final Map<String, byte[]> classBytes = new ConcurrentHashMap<>();

    /**
     * Direct-subtype index: supertype internal name → set of direct
     * subtypes.
     *
     * <p>The value sets are {@link ConcurrentHashMap#newKeySet()} rather
     * than plain {@link HashSet}s because {@link #getSubclasses} iterates
     * them while a concurrent class load can add to the same set.
     * Iteration over a concurrent key set is weakly consistent: it never
     * throws, and a subclass added while a particular traversal is in
     * flight is simply observed by the next traversal. That is precisely
     * the semantics the callers need — a subtype that becomes known
     * after a subclass-closure query has started cannot have been
     * relevant to that query's answer.</p>
     */
    private final Map<String, Set<String>> subclasses = new ConcurrentHashMap<>();

    private final Set<String> missingClasses = ConcurrentHashMap.newKeySet();
    private final Set<String> loadedClasses  = ConcurrentHashMap.newKeySet();

    @Getter
    private final List<List<String>> proxyInterfaces = new java.util.concurrent.CopyOnWriteArrayList<>();

    @Getter
    private final ReachabilityMetadata reachabilityMetadata = ReachabilityMetadata.builder().build();

    private JImage jdkImage;

    @Setter
    private Scheduler scheduler = Schedulers.boundedElastic();

    @Setter
    private Path targetJavaHome;

    public Path getRuntimeJavaHome() {
        return targetJavaHome != null ? targetJavaHome : Path.of(System.getProperty("java.home"));
    }

    public Path getInputPath() {
        return inputArchive;
    }

    /**
     * Absolute path of the top-level input archive, if {@link #scan(Path)}
     * was given a Spring Boot fat jar. Used by {@link #loadFromNestedJarIndex}
     * to reopen the outer archive and stream out the requested .class entry.
     * <p>
     * Null when the input is a plain jar, a directory, or a single .class
     * file; in those cases there are no nested jars to index.
     */
    private volatile Path inputArchive;

    private final List<Path> scannedJars = new java.util.concurrent.CopyOnWriteArrayList<>();

    private static final String SERVICES_PREFIX = "META-INF/services/";

    private final Map<String, Set<String>> serviceProviders = new ConcurrentHashMap<>();

    /** Class that gets the names of all service providers. */
    public static final String PROVIDER_LOOKUP = ServiceLoaderRewriter.ITERATOR;
    private static final String DISCOVERABLE = "L" + Discoverable.class.getName().replace('.', '/') + ";";
    private final Set<String> discoverableContracts = ConcurrentHashMap.newKeySet();

    public Map<String, List<String>> getServiceProviders() {
        for (String contract : discoverableContracts) {
            Set<String> providers = providersOf(contract.replace('/', '.'));
            for (String candidate : getSubclasses(contract)) {
                ClassNode node = classMap.get(candidate);
                if (node == null || node.isExternal() || node.isInterface()
                        || (node.getAccess() & Opcodes.ACC_ABSTRACT) != 0) continue;
                providers.add(candidate.replace('/', '.'));
            }
        }
        Map<String, List<String>> out = new LinkedHashMap<>();
        for (Map.Entry<String, Set<String>> e : new TreeMap<>(serviceProviders).entrySet()) {
            synchronized (e.getValue()) {
                out.put(e.getKey(), List.copyOf(e.getValue()));
            }
        }
        return out;
    }

    private void addServiceFile(String entryName, byte[] content) {
        String service = entryName.substring(SERVICES_PREFIX.length());
        if (service.isEmpty() || service.indexOf('/') >= 0) return;
        Set<String> providers = providersOf(service);
        for (String line : new String(content, java.nio.charset.StandardCharsets.UTF_8).split("\\R")) {
            int hash = line.indexOf('#');
            String name = (hash >= 0 ? line.substring(0, hash) : line).trim();
            if (!name.isEmpty()) providers.add(name);
        }
    }

    private byte[] transformClass(byte[] bytes) {
        if (BootstrapRewriter.needsRewrite(bytes)) bytes = BootstrapRewriter.rewrite(bytes);
        if (SynchronizedMethodRewriter.needsRewrite(bytes)) bytes = SynchronizedMethodRewriter.rewrite(bytes);
        String className = new ClassReader(bytes).getClassName();
        if (ProxyRewriter.PROXY.equals(className)) return ProxyRewriter.rewrite(bytes);
        if (VectorSupportRewriter.CLASS.equals(className)) return VectorSupportRewriter.rewrite(bytes);
        if (VectorSupportRewriter.isVector(className)) return VectorSupportRewriter.rewriteVector(className, bytes);
        if (!ServiceLoaderRewriter.ITERATOR.equals(className)) return bytes;
        return ServiceLoaderRewriter.rewrite(bytes, getServiceProviders());
    }

    public synchronized void defineSyntheticClass(String internalName, byte[] bytes) {
        if (classBytes.containsKey(internalName)) return;
        try {
            parseClassBytes(internalName, bytes);
        } catch (IOException e) {
            throw new UncheckedIOException(e);
        }
    }

    public List<Path> getScannedJars() {
        return List.copyOf(scannedJars);
    }

    /**
     * Lazy index of every .class entry that lives inside a nested jar of a
     * Spring Boot fat jar.
     *
     * <p>Key   : internal class name ("com/example/Foo").
     * <p>Value : the location of the entry inside the outer archive.</p>
     *
     * <p>The index is populated by {@link #indexNestedJar} during
     * {@link #scan(Path)} — entry names are read from the nested jar's
     * central directory, no bytecode is parsed. Individual class bytes are
     * read on demand the first time {@link #loadSystemClass(String)} is
     * asked for the class and the class is not already in
     * {@link #classMap}.</p>
     *
     * <p>Entries are consumed (removed) on first successful lookup: once a
     * class has been loaded into {@link #classMap} the index entry has no
     * further use. A failed lookup also removes the entry, because the
     * subsequent fallback chain will register the class either as loaded
     * or as missing and a second attempt would only repeat the same I/O.</p>
     */
    private final Map<String, NestedClassRef> nestedClassIndex =
            new ConcurrentHashMap<>();

    /**
     * Location of one .class entry inside a nested jar of the input archive.
     *
     * <p>{@code outerJar} is the top-level archive passed to
     * {@link #scan(Path)}; {@code nestedJarEntryName} is the entry of the
     * outer archive that holds the nested jar (e.g.
     * {@code "BOOT-INF/lib/netty-common-4.1.100.Final.jar"}); and
     * {@code classEntryName} is the entry inside that nested jar
     * (e.g. {@code "io/netty/util/internal/logging/Log4JLogger.class"}).</p>
     */
    private record NestedClassRef(Path outerJar,
                                  String nestedJarEntryName,
                                  String classEntryName) {}

    /**
     * True when {@code name} denotes a Java array type, in either the
     * JVM descriptor form ({@code "[Lfoo/Bar;"}, {@code "[[I"}) or the
     * Java-name form ({@code "foo.Bar[]"}). Array classes have no
     * bytecode; they are synthesised, not loaded.
     */
    private static boolean isArrayTypeName(String name) {
        if (name == null || name.isEmpty()) return false;
        if (name.charAt(0) == '[') return true;
        int n = name.length();
        return n >= 2 && name.charAt(n - 1) == ']' && name.charAt(n - 2) == '[';
    }

    /**
     * Synthetic {@link ClassNode} for an array type: name as given,
     * superclass {@code java/lang/Object}, {@code external = true},
     * no members. Mirrors the JVM's own treatment of array classes;
     * every downstream pass skips external nodes.
     */
    private static ClassNode createArrayClassNode(String arrayName) {
        return ClassNode.builder()
                .name(arrayName)
                .superName("java/lang/Object")
                .isExternal(true)
                .build();
    }

    public synchronized void loadSystemClass(String internalName) {
        // Array types have no class file: they are synthesised by the JVM
        // at run time and cannot be loaded through any of the paths below.
        // Short-circuit with a synthetic ClassNode before the missing-class
        // cache and the ClassLoader / JRT / reflection probes.
        if (isArrayTypeName(internalName)) {
            classMap.computeIfAbsent(internalName,
                    DependencyResolver::createArrayClassNode);
            return;
        }

        if (internalName.startsWith("__Lambda_")) {
            classMap.computeIfAbsent(internalName, name -> ClassNode.builder()
                    .name(name)
                    .superName("java/lang/Object")
                    .isExternal(true)
                    .build());
            return;
        }

        if (classMap.containsKey(internalName)) {
            return;
        }
        if (missingClasses.contains(internalName)) {
            if (!classMap.containsKey(internalName)) {
                ClassNode stub = ClassNode.builder()
                        .name(internalName)
                        .superName("java/lang/Object")
                        .isExternal(true)
                        .build();
                classMap.putIfAbsent(internalName, stub);
            }
            return;
        }

        byte[] bytes = loadFromNestedJarIndex(internalName);

        if (bytes != null) {
            try {
                parseClassBytes(internalName, bytes);
                loadedClasses.add(internalName);
                return;
            } catch (IOException e) {
                log.warn("Failed to parse class {} from nested jar: {}",
                        internalName, e.getMessage());
            }
        }

        if (targetJavaHome == null || ProxyRewriter.SUPPORT.equals(internalName)) {
            try (InputStream is = ClassLoader.getSystemResourceAsStream(internalName + ".class")) {
                if (is != null) {
                    bytes = is.readAllBytes();
                    log.debug("Loaded system class {} via ClassLoader", internalName);
                }
            } catch (IOException e) {
                log.debug("Failed to load system class {} via ClassLoader: {}",
                        internalName, e.getMessage());
            }
        }

        if (bytes == null) {
            bytes = loadClassFromJdkImage(internalName);
        }

        if (bytes != null) {
            try {
                parseClassBytes(internalName, bytes);
                loadedClasses.add(internalName);
                return;
            } catch (IOException e) {
                log.warn("Failed to parse system class {}: {}",
                        internalName, e.getMessage());
            }
        }

        if (targetJavaHome != null) {
            // Not in the target JDK: the class doesn't exist on the target OS.
            missingClasses.add(internalName);
            classMap.putIfAbsent(internalName, ClassNode.builder()
                    .name(internalName)
                    .superName("java/lang/Object")
                    .isExternal(true)
                    .build());
            return;
        }
        loadClassViaReflection(internalName);
    }

    private void loadClassViaReflection(String internalName) {
        try {
            String binaryName = internalName.replace('/', '.');
            Class<?> clazz = Class.forName(binaryName, false, ClassLoader.getSystemClassLoader());

            ClassNode.ClassNodeBuilder builder = ClassNode.builder();
            builder.name(internalName)
                    .superName(clazz.getSuperclass() != null ? clazz.getSuperclass().getName().replace('.', '/') : "java/lang/Object")
                    .interfaces(Arrays.stream(clazz.getInterfaces())
                            .map(c -> c.getName().replace('.', '/'))
                            .collect(Collectors.toList()))
                    .access(clazz.getModifiers())
                    .isInterface(clazz.isInterface())
                    .isExternal(false);

            for (Field field : clazz.getDeclaredFields()) {
                String desc = org.objectweb.asm.Type.getDescriptor(field.getType());
                builder.field(FieldNode.builder()
                        .name(field.getName())
                        .descriptor(desc)
                        .type(Type.fromDescriptor(desc))
                        .access(field.getModifiers())
                        .owner(internalName)   // declaring class
                        .build());
            }

            for (Method method : clazz.getDeclaredMethods()) {
                String desc = org.objectweb.asm.Type.getMethodDescriptor(method);
                org.objectweb.asm.Type retAsmType = org.objectweb.asm.Type.getReturnType(method);
                String returnDesc = retAsmType.getDescriptor();
                org.objectweb.asm.Type[] paramAsmTypes = org.objectweb.asm.Type.getArgumentTypes(method);
                List<Type> paramIrTypes = Arrays.stream(paramAsmTypes)
                        .map(t -> Type.fromDescriptor(t.getDescriptor()))
                        .collect(Collectors.toList());

                boolean isPoly = false;
                boolean isCS = false;
                for (java.lang.annotation.Annotation a : method.getDeclaredAnnotations()) {
                    String an = a.annotationType().getName();
                    if (an.equals("java.lang.invoke.MethodHandle$PolymorphicSignature")) {
                        isPoly = true;
                    } else if (an.equals("jdk.internal.reflect.CallerSensitive")
                            || an.equals("sun.reflect.CallerSensitive")) {
                        isCS = true;
                    }
                }

                MethodNode.MethodNodeBuilder methodBuilder = MethodNode.builder()
                        .name(method.getName())
                        .descriptor(desc)
                        .returnType(Type.fromDescriptor(returnDesc))
                        .parameterTypes(paramIrTypes)
                        .access(method.getModifiers())
                        .isAbstract(Modifier.isAbstract(method.getModifiers()))
                        .isNative(Modifier.isNative(method.getModifiers()))
                        .isStatic(Modifier.isStatic(method.getModifiers()))
                        .isPolymorphicSignature(isPoly)
                        .callerSensitive(isCS);
                for (java.lang.reflect.Parameter parameter : method.getParameters()) {
                    methodBuilder.parameter(new MethodParameterInfo(
                            parameter.isNamePresent() ? parameter.getName() : null,
                            parameter.getModifiers()));
                }
                builder.method(methodBuilder.build());

                if (isPoly) {
                    builder.polymorphicMethodName(method.getName());
                }
            }

            for (java.lang.reflect.Constructor<?> ctor : clazz.getDeclaredConstructors()) {
                String desc = org.objectweb.asm.Type.getConstructorDescriptor(ctor);
                org.objectweb.asm.Type[] paramAsmTypes = org.objectweb.asm.Type.getArgumentTypes(desc);
                List<Type> paramIrTypes = Arrays.stream(paramAsmTypes)
                        .map(t -> Type.fromDescriptor(t.getDescriptor()))
                        .collect(Collectors.toList());

                MethodNode.MethodNodeBuilder constructorBuilder = MethodNode.builder()
                        .name("<init>")
                        .descriptor(desc)
                        .returnType(Type.VOID)
                        .parameterTypes(paramIrTypes)
                        .access(ctor.getModifiers())
                        .isAbstract(false)
                        .isNative(false)
                        .isStatic(false)
                        .isPolymorphicSignature(false);
                for (java.lang.reflect.Parameter parameter : ctor.getParameters()) {
                    constructorBuilder.parameter(new MethodParameterInfo(
                            parameter.isNamePresent() ? parameter.getName() : null,
                            parameter.getModifiers()));
                }
                builder.method(constructorBuilder.build());
            }

            ClassNode node = builder.build();
            classMap.put(internalName, node);
            loadedClasses.add(internalName);
            log.debug("Loaded system class {} via reflection", internalName);

        } catch (ClassNotFoundException e) {
            missingClasses.add(internalName);
            ClassNode stub = ClassNode.builder()
                    .name(internalName)
                    .superName("java/lang/Object")
                    .isExternal(true)
                    .build();
            classMap.putIfAbsent(internalName, stub);
            //log.warn("System class {} not found even via reflection, stub created", internalName);
        } catch (Exception e) {
            log.warn("Failed to load class {} via reflection: {}", internalName, e.getMessage());
            missingClasses.add(internalName);
            ClassNode stub = ClassNode.builder()
                    .name(internalName)
                    .superName("java/lang/Object")
                    .isExternal(true)
                    .build();
            classMap.putIfAbsent(internalName, stub);
        }
    }

    public List<String> peekSupertypes(String internalName) {
        List<String> out = new ArrayList<>();
        ClassNode loaded = classMap.get(internalName);
        if (loaded != null) {
            if (loaded.isExternal()) return out;
            if (loaded.getSuperName() != null) out.add(loaded.getSuperName());
            out.addAll(loaded.getInterfaces());
            return out;
        }
        byte[] bytes = loadClassFromJdkImage(internalName);
        if (bytes == null) return out;
        ClassReader reader = new ClassReader(bytes);
        if (reader.getSuperName() != null) out.add(reader.getSuperName());
        out.addAll(List.of(reader.getInterfaces()));
        return out;
    }

    private byte[] loadClassFromJdkImage(String internalName) {
        try {
            return jdkImage().readClass(internalName);
        } catch (IOException | RuntimeException e) {
            log.debug("Failed to load system class {} from the JDK module image: {}",
                    internalName, e.getMessage());
            return null;
        }
    }

    private synchronized JImage jdkImage() throws IOException {
        if (jdkImage == null) {
            JImage image = JImage.open(getRuntimeJavaHome());
            addModuleProviders(image);
            jdkImage = image;
        }
        return jdkImage;
    }

    private void addModuleProviders(JImage image) throws IOException {
        for (String module : image.moduleNames()) {
            byte[] info = image.read(module, "module-info.class");
            if (info == null) continue;
            new ClassReader(info).accept(new ClassVisitor(Opcodes.ASM9) {
                @Override
                public org.objectweb.asm.ModuleVisitor visitModule(String name, int access, String version) {
                    return new org.objectweb.asm.ModuleVisitor(Opcodes.ASM9) {
                        @Override
                        public void visitProvide(String service, String... providers) {
                            Set<String> set = providersOf(service.replace('/', '.'));
                            for (String p : providers) set.add(p.replace('/', '.'));
                        }
                    };
                }
            }, ClassReader.SKIP_CODE | ClassReader.SKIP_DEBUG | ClassReader.SKIP_FRAMES);
        }
    }

    private Set<String> providersOf(String service) {
        return serviceProviders.computeIfAbsent(service,
                k -> Collections.synchronizedSet(new LinkedHashSet<>()));
    }

    public synchronized void forceLoadSystemClass(String internalName) {
        // Array types have no load path and no cached bytecode to refresh;
        // the synthetic node installed by loadSystemClass() is the final answer.
        if (isArrayTypeName(internalName)) {
            classMap.computeIfAbsent(internalName,
                    DependencyResolver::createArrayClassNode);
            return;
        }

        ClassNode existing = classMap.get(internalName);
        if (existing != null) {
            boolean noBytes = classBytes.get(internalName) == null;
            if (existing.isExternal() || noBytes) {
                classMap.remove(internalName);
                classBytes.remove(internalName);
                missingClasses.remove(internalName);
                loadedClasses.remove(internalName);
            }
        }
        loadSystemClass(internalName);
    }

    /**
     * Discards any cached metadata and re-resolves the class from scratch,
     * preferring the JRT image or ClassLoader over reflection.
     */
    public synchronized void reloadSystemClass(String internalName) {
        // Array types have no class file to reload and no cached bytes to discard.
        if (isArrayTypeName(internalName)) {
            classMap.computeIfAbsent(internalName,
                    DependencyResolver::createArrayClassNode);
            return;
        }

        classMap.remove(internalName);
        classBytes.remove(internalName);
        missingClasses.remove(internalName);
        loadedClasses.remove(internalName);
        loadSystemClass(internalName);
    }

    public void scan(Path path) throws IOException {
        this.inputArchive = path;
        if (Files.isDirectory(path)) {
            Files.walk(path)
                    .filter(p -> p.toString().endsWith(".class"))
                    .forEach(this::parseClassFile);
            Files.walk(path)
                    .filter(p -> p.toString().endsWith(".json")
                            && p.toString().contains(NATIVE_IMAGE_METADATA_PREFIX))
                    .forEach(this::parseMetadataFile);
            try (var files = Files.walk(path)) {
                for (Path file : (Iterable<Path>) files.filter(Files::isRegularFile)::iterator) {
                    String rel = path.relativize(file).toString().replace('\\', '/');
                    if (rel.startsWith(SERVICES_PREFIX)) addServiceFile(rel, Files.readAllBytes(file));
                }
            }
        } else if (path.toString().endsWith(".jar")) {
            // Load the input jar's classes first (as before), so the class map is
            // fully populated before any dependency detection runs.
            scanJar(path, false);

            // Then, if the input is a Maven-built thin jar, resolve and load its
            // declared dependencies. A fat jar (Spring Boot nested jars, shaded,
            // assembly) returns an empty list and its behaviour is unchanged.
            boolean hasNestedJars = !nestedClassIndex.isEmpty();
            List<Path> dependencyJars = MavenDependencyLoader.resolveFromThinJar(
                    path, classMap.keySet(), hasNestedJars);
            if (!dependencyJars.isEmpty()) {
                System.out.println("Loading " + dependencyJars.size()
                        + " Maven dependency jar(s) declared in META-INF/maven/*/pom.xml");
                for (int jnIdx13 = 0; jnIdx13 < dependencyJars.size(); jnIdx13++) {
                    Path depJar = ((List<? extends Path>) dependencyJars).get(jnIdx13);
                    System.out.println("  " + depJar.getFileName());
                    // Load the dependency's classes, skipping any class whose name
                    // is already in the map — the input jar must always win.
                    scanJar(depJar, true);
                }
                List<Path> referencedJars =
                        MavenDependencyLoader.resolveReferencedDependencies(path, dependencyJars);
                if (!referencedJars.isEmpty()) {
                    System.out.println("Loading " + referencedJars.size()
                            + " additional jar(s) that provide classes referenced by the application");
                    for (Path extraJar : referencedJars) {
                        System.out.println("  " + extraJar.getFileName());
                        scanJar(extraJar, true);
                    }
                }
            }
        } else if (path.toString().endsWith(".class")) {
            parseClassFile(path);
        } else {
            throw new IllegalArgumentException("Unsupported file type: " + path);
        }

        buildSubclassIndex();
    }

    /**
     * Loads the {@code .class}, nested-jar and metadata entries of one jar
     * into the class map.
     *
     * @param jarPath       the jar to read
     * @param skipExisting  when {@code true}, a class whose internal name is
     *                      already present in {@link #classMap} is skipped
     *                      instead of being re-parsed. Used when loading
     *                      dependency jars, so that a user class that shares
     *                      a fully-qualified name with a dependency class
     *                      keeps the user's version. It also avoids
     *                      re-adding the dependency's subclass edges for a
     *                      class the resolver already knows about.
     */
    private void scanJar(Path jarPath, boolean skipExisting) throws IOException {
        scannedJars.add(jarPath);
        try (JarFile jar = new JarFile(jarPath.toFile())) {
            String location = jarPath.getFileName().toString();
            byte[] manifest = readManifestBytes(jar);
            List<JarJob> jobs = new ArrayList<>();
            List<Integer> classSlots = new ArrayList<>();
            Enumeration<JarEntry> entries = jar.entries();
            while (entries.hasMoreElements()) {
                JarEntry entry = entries.nextElement();
                String name = entry.getName();

                if (name.endsWith(".jar")) {
                    jobs.add(new JarJob(JarJobKind.NESTED, entry, name));
                    continue;
                }

                int services = name.indexOf(SERVICES_PREFIX);
                if (!entry.isDirectory() && (services == 0
                        || (services > 0 && name.startsWith("classes/", services - "classes/".length())))) {
                    jobs.add(new JarJob(JarJobKind.SERVICE, entry, name.substring(services)));
                    continue;
                }

                if (name.endsWith(".class")) {
                    classSlots.add(jobs.size());
                    jobs.add(new JarJob(JarJobKind.CLASS, entry, name));
                }

                if (name.startsWith(NATIVE_IMAGE_METADATA_PREFIX)
                        && name.endsWith(".json")) {
                    jobs.add(new JarJob(JarJobKind.METADATA, entry, name));
                }
            }

            List<ClassEntryRead> rawClasses = LlvmUtil.parallelMapOrdered(classSlots, scheduler, slot -> {
                JarEntry entry = jobs.get(slot).entry();
                try (InputStream is = jar.getInputStream(entry)) {
                    return new ClassEntryRead(is.readAllBytes(), null);
                } catch (IOException e) {
                    return new ClassEntryRead(null, e);
                }
            });
            int nextClass = 0;
            for (JarJob job : jobs) {
                switch (job.kind()) {
                    case NESTED -> indexNestedJar(jar, jarPath, job.entry());
                    case SERVICE -> {
                        try (InputStream is = jar.getInputStream(job.entry())) {
                            addServiceFile(job.name(), is.readAllBytes());
                        }
                    }
                    case METADATA -> {
                        try (InputStream is = jar.getInputStream(job.entry())) {
                            parseMetadataStream(is, job.name());
                        }
                    }
                    case CLASS -> {
                        String internalName = job.name().substring(0, job.name().length() - ".class".length());
                        boolean skip = skipExisting && classMap.containsKey(internalName);
                        ClassEntryRead read = rawClasses.get(nextClass++);
                        if (!skip) {
                            if (read.failure() != null) throw read.failure();
                            recordPackageSource(new ClassReader(read.bytes()).getClassName(), location, manifest);
                            parseClassBytes(job.name(), read.bytes());
                        }
                    }
                }
            }
        }
    }

    private void parseMetadataFile(Path path) {
        try (InputStream is = Files.newInputStream(path)) {
            parseMetadataStream(is, path.getFileName().toString());
        } catch (IOException e) {
            log.warn("Failed to parse metadata file: {}", path, e);
        }
    }

    private void parseMetadataStream(InputStream is, String fileName) {
        try {
            ReachabilityMetadata metadata = ReachabilityMetadataParser.parse(is, fileName);
            reachabilityMetadata.merge(metadata);
            List<? extends ReachabilityMetadata.ProxyInterface> jnLoop15 = metadata.getProxyInterfaces();
            for (ReachabilityMetadata.ProxyInterface proxy : jnLoop15) {
                if (!proxy.getInterfaces().isEmpty()) {
                    proxyInterfaces.add(new ArrayList<>(proxy.getInterfaces()));
                }
            }
        } catch (Exception e) {
            log.warn("Failed to parse metadata stream: {}", fileName, e);
        }
    }

    /**
     * Records the location of every {@code .class} entry inside a nested
     * jar. No bytecode is read: only the entry names from the central
     * directory. Metadata JSON under {@code META-INF/native-image/} is
     * parsed eagerly (small, consumed in one pass).
     */
    private void indexNestedJar(JarFile outerJar, Path outerJarPath, JarEntry nestedEntry) {
        String nestedName = nestedEntry.getName();
        String location = outerJarPath.getFileName() + "!/" + nestedName;
        List<String> nestedClasses = new ArrayList<>();
        byte[] manifest = null;
        try (InputStream is = outerJar.getInputStream(nestedEntry);
             ZipInputStream zis = new ZipInputStream(is)) {

            ZipEntry entry;
            while ((entry = zis.getNextEntry()) != null) {
                String entryName = entry.getName();

                if (entryName.endsWith(".class")) {
                    String internalName =
                            entryName.substring(0, entryName.length() - 6);
                    nestedClassIndex.putIfAbsent(
                            internalName,
                            new NestedClassRef(outerJarPath, nestedName, entryName));
                    nestedClasses.add(internalName);
                } else if (entryName.equalsIgnoreCase(JarFile.MANIFEST_NAME)) {
                    manifest = zis.readAllBytes();
                } else if (entryName.startsWith(NATIVE_IMAGE_METADATA_PREFIX)
                        && entryName.endsWith(".json")) {
                    parseMetadataStream(new ByteArrayInputStream(zis.readAllBytes()), nestedName + "!/" + entryName);
                } else if (entryName.startsWith(SERVICES_PREFIX) && !entry.isDirectory()) {
                    addServiceFile(entryName, zis.readAllBytes());
                }

                zis.closeEntry();
            }
        } catch (IOException e) {
            log.warn("Failed to index nested jar {}: {}", nestedName, e.getMessage());
        }
        for (String internalName : nestedClasses) {
            recordPackageSource(internalName, location, manifest);
        }
    }

    public record PackageSource(String location, byte[] manifest) {}

    private final Map<String, PackageSource> packageSources = new ConcurrentHashMap<>();

    public PackageSource getPackageSource(String internalPackage) {
        return packageSources.get(internalPackage);
    }

    private void recordPackageSource(String internalClassName, String location, byte[] manifest) {
        if (internalClassName == null) return;
        int slash = internalClassName.lastIndexOf('/');
        if (slash <= 0 || internalClassName.startsWith("META-INF/")) return;
        packageSources.putIfAbsent(internalClassName.substring(0, slash),
                new PackageSource(location, manifest));
    }

    private static byte[] readManifestBytes(JarFile jar) throws IOException {
        JarEntry entry = jar.getJarEntry(JarFile.MANIFEST_NAME);
        if (entry == null) return null;
        try (InputStream is = jar.getInputStream(entry)) {
            return is.readAllBytes();
        }
    }

    public void loadReachableClassIndex() {
        loadAllNestedClasses();
        try {
            jdkImage();
        } catch (IOException e) {
            throw new UncheckedIOException("Cannot read the JDK module image", e);
        }
    }

    public void loadAllClasses() {
        loadAllNestedClasses();
        int before = classBytes.size();
        try {
            JImage image = jdkImage();
            List<String> names = new ArrayList<>();
            for (String name : image.classNames()) {
                if (!classBytes.containsKey(name)) names.add(name);
            }
            List<ClassImageRead> reads = LlvmUtil.parallelMapOrdered(names, scheduler, name -> {
                try {
                    return new ClassImageRead(image.readClass(name), null);
                } catch (IOException e) {
                    return new ClassImageRead(null, e);
                }
            });
            for (int i = 0; i < names.size(); i++) {
                String name = names.get(i);
                if (classBytes.containsKey(name)) continue;
                ClassImageRead read = reads.get(i);
                try {
                    if (read.failure() != null) throw read.failure();
                    parseClassBytes(name, read.bytes());
                    missingClasses.remove(name);
                    loadedClasses.add(name);
                } catch (IOException | RuntimeException e) {
                    log.warn("Failed to load system class {}: {}", name, e.getMessage());
                }
            }
        } catch (IOException e) {
            throw new UncheckedIOException("Cannot read the JDK module image", e);
        }
        System.out.println("Loaded " + (classBytes.size() - before) + " JDK classes from the module image");
    }

    private void loadAllNestedClasses() {
        Map<Path, Map<String, Map<String, String>>> byJar = new HashMap<>();
        for (Map.Entry<String, NestedClassRef> e : nestedClassIndex.entrySet()) {
            String name = e.getKey();
            if (name.startsWith("META-INF/") || name.endsWith("module-info") || name.endsWith("package-info")) {
                continue;
            }
            NestedClassRef ref = e.getValue();
            byJar.computeIfAbsent(ref.outerJar(), k -> new HashMap<>())
                 .computeIfAbsent(ref.nestedJarEntryName(), k -> new HashMap<>())
                 .put(ref.classEntryName(), name);
        }
        Flux.fromIterable(byJar.entrySet())
            .flatMapIterable(outer -> outer.getValue().entrySet().stream()
                .map(nested -> Map.entry(outer.getKey(), nested))
                .toList())
            .flatMap(job -> Mono.fromRunnable(() -> loadNestedJar(job.getKey(), job.getValue().getKey(), job.getValue().getValue()))
                .subscribeOn(Schedulers.boundedElastic()))
            .then()
            .block();
    }

    private void loadNestedJar(Path outerJar, String nestedJarName, Map<String, String> classesByEntry) {
        try (JarFile outer = new JarFile(outerJar.toFile())) {
            JarEntry nestedEntry = outer.getJarEntry(nestedJarName);
            if (nestedEntry == null) return;
            try (InputStream is = outer.getInputStream(nestedEntry);
                 ZipInputStream zis = new ZipInputStream(is)) {
                ZipEntry entry;
                while ((entry = zis.getNextEntry()) != null) {
                    String internalName = classesByEntry.get(entry.getName());
                    if (internalName != null && nestedClassIndex.remove(internalName) != null
                            && !classMap.containsKey(internalName)) {
                        try {
                            parseClassBytes(internalName, zis.readAllBytes());
                            loadedClasses.add(internalName);
                        } catch (IOException | RuntimeException ex) {
                            log.warn("Failed to parse class {} from nested jar: {}",
                                    internalName, ex.getMessage());
                        }
                    }
                    zis.closeEntry();
                }
            }
        } catch (IOException e) {
            log.warn("Failed to read nested jar {} of {}: {}", nestedJarName, outerJar, e.getMessage());
        }
    }

    /**
     * Reads one class's bytes from a nested jar, using the index entry.
     * Removes the entry on success or failure: the caller's fallback
     * chain will register the class either way, and a second attempt
     * would repeat the same I/O.
     */
    private byte[] loadFromNestedJarIndex(String internalName) {
        NestedClassRef ref = nestedClassIndex.remove(internalName);
        if (ref == null) {
            return null;
        }

        try (JarFile outer = new JarFile(ref.outerJar().toFile())) {
            JarEntry nestedEntry = outer.getJarEntry(ref.nestedJarEntryName());
            if (nestedEntry == null) {
                log.warn("Nested jar {} is not present in {}",
                        ref.nestedJarEntryName(), ref.outerJar());
                return null;
            }

            try (InputStream is = outer.getInputStream(nestedEntry);
                 ZipInputStream zis = new ZipInputStream(is)) {
                ZipEntry entry;
                while ((entry = zis.getNextEntry()) != null) {
                    if (entry.getName().equals(ref.classEntryName())) {
                        return zis.readAllBytes();
                    }
                    zis.closeEntry();
                }
            }
        } catch (IOException e) {
            log.warn("Failed to read {} from {}!/{}: {}",
                    ref.classEntryName(), ref.outerJar(),
                    ref.nestedJarEntryName(), e.getMessage());
        }
        return null;
    }

    private void parseClassFile(Path classFile) {
        try {
            parseClassBytes(classFile.toString(), Files.readAllBytes(classFile));
        } catch (Exception e) {
            log.error("Failed to parse class file: {}", classFile, e);
        }
    }

    private void buildSubclassIndex() {
        for (ClassNode cn : classMap.values()) {
            // Array stubs are synthetic; skip them for subclass indexing.
            if (isArrayTypeName(cn.getName())) continue;

            if (cn.getSuperName() != null) {
                indexSubtype(cn.getSuperName(), cn.getName());
            }
            List<? extends String> jnLoop20 = cn.getInterfaces();
            for (String iface : jnLoop20) {
                indexSubtype(iface, cn.getName());
            }
        }
    }

    public boolean isMissingClass(String internalName) {
        if (internalName == null || internalName.isEmpty() || isArrayTypeName(internalName)) return false;
        getClassNode(internalName);
        return missingClasses.contains(internalName);
    }

    public ClassNode getClassNode(String internalName) {
    // Array types have no class file: return a synthetic ClassNode.
        if (isArrayTypeName(internalName)) {
            return classMap.computeIfAbsent(internalName,
                    DependencyResolver::createArrayClassNode);
        }

        ClassNode node = classMap.get(internalName);
        if (node != null) return node;

        loadSystemClass(internalName);
        node = classMap.get(internalName);
        if (node != null) return node;

        // The class was not resolvable through any of the load paths. If
        // no other thread has already installed a stub under this name,
        // install one now; using computeIfAbsent makes the "log once,
        // put once" pattern race-free even though the outer
        // loadSystemClass call already took the monitor for the load
        // itself.
        if (missingClasses.add(internalName)) {
            log.warn("Class not found in input: {} – treated as external", internalName);
        }
        ClassNode stub = ClassNode.builder()
                .name(internalName)
                .superName("java/lang/Object")
                .isExternal(true)
                .build();
        ClassNode previous = classMap.putIfAbsent(internalName, stub);
        return previous != null ? previous : stub;
    }

    private void parseClassBytes(String internalName, byte[] original) throws IOException {
        byte[] bytes = transformClass(original);
        ClassReader reader = new ClassReader(bytes);
        ClassNode.ClassNodeBuilder builder = ClassNode.builder();
        final String[] currentClassName = {null};
        final List<FieldNode> fields = new ArrayList<>();
        final List<MethodNode> methods = new ArrayList<>();
        final List<String> polymorphicMethodNames = new ArrayList<>();

        try {
            reader.accept(new ClassVisitor(Opcodes.ASM9) {
                @Override
                public void visit(int version, int access, String name, String signature,
                                  String superName, String[] interfaces) {
                    currentClassName[0] = name;
                    builder.name(name)
                            .superName(superName)
                            .interfaces(interfaces != null ? Arrays.asList(interfaces) : Collections.emptyList())
                            .access(access)
                            .classFileVersion(version)
                            .signature(signature)
                            .isInterface((access & Opcodes.ACC_INTERFACE) != 0)
                            .isExternal(false);
                }

                @Override
                public AnnotationVisitor visitAnnotation(String desc, boolean visible) {
                    if (DISCOVERABLE.equals(desc) && currentClassName[0] != null) {
                        discoverableContracts.add(currentClassName[0]);
                    }
                    return null;
                }

                @Override
                public FieldVisitor visitField(int access, String name, String descriptor,
                                               String signature, Object value) {
                    fields.add(FieldNode.builder()
                            .name(name)
                            .descriptor(descriptor)
                            .type(Type.fromDescriptor(descriptor))
                            .access(access)
                            .owner(currentClassName[0])   // declaring class
                            .constantValue(value)
                            .build());
                    return null;
                }

                @Override
                public MethodVisitor visitMethod(int access, String name, String descriptor,
                                                 String signature, String[] exceptions) {
                    MethodNode.MethodNodeBuilder mb = MethodNode.builder()
                            .name(name)
                            .descriptor(descriptor)
                            .returnType(TypeResolver.descToReturnType(descriptor))
                            .parameterTypes(TypeResolver.descToParamTypes(descriptor))
                            .access(access)
                            .isAbstract((access & Opcodes.ACC_ABSTRACT) != 0)
                            .isNative((access & Opcodes.ACC_NATIVE) != 0)
                            .isStatic((access & Opcodes.ACC_STATIC) != 0);

                    return new MethodVisitor(Opcodes.ASM9) {
                        @Override
                        public void visitParameter(String parameterName, int parameterAccess) {
                            mb.parameter(new MethodParameterInfo(parameterName, parameterAccess));
                        }

                        @Override
                        public AnnotationVisitor visitAnnotation(String desc, boolean visible) {
                            if ("Ljdk/internal/reflect/CallerSensitive;".equals(desc)
                                    || "Lsun/reflect/CallerSensitive;".equals(desc)) {
                                mb.callerSensitive(true);
                            }
                            if ("Ljava/lang/invoke/MethodHandle$PolymorphicSignature;".equals(desc)) {
                                mb.isPolymorphicSignature(true);
                                polymorphicMethodNames.add(name);
                            }
                            return super.visitAnnotation(desc, visible);
                        }

                        @Override
                        public void visitEnd() {
                            methods.add(mb.build());
                            super.visitEnd();
                        }
                    };
                }
            }, ClassReader.SKIP_CODE);
        } catch (Exception e) {
            throw new IOException("Failed to parse class " + internalName, e);
        }

        ClassNode classNode = builder
                .fields(fields)
                .methods(methods)
                .polymorphicMethodNames(polymorphicMethodNames)
                .build();

        String name = currentClassName[0];
        if (name == null) {
            throw new IOException("Class name not found");
        }

        classMap.put(name, classNode);
        classBytes.put(name, bytes);

        // Defensive guard against array descriptors.
        if (!isArrayTypeName(name) && classNode.getSuperName() != null) {
            indexSubtype(classNode.getSuperName(), name);
        }
        if (!isArrayTypeName(name)) {
            List<? extends String> jnLoop21 = classNode.getInterfaces();
            for (String iface : jnLoop21) {
                indexSubtype(iface, name);
            }
        }
    }

    public MethodNode getMethodNode(String className, String methodName, String descriptor) {
        ClassNode cn = classMap.get(className);
        if (cn == null) return null;
        List<? extends MethodNode> jnLoop22 = cn.getMethods();
        for (MethodNode mn : jnLoop22) {
            if (mn.getName().equals(methodName) && mn.getDescriptor().equals(descriptor)) {
                return mn;
            }
        }
        return null;
    }

    public MethodNode findMethodInHierarchy(String className, String methodName, String descriptor, String[] foundOwner) {
        MethodResult result = resolveMethod(className, methodName, descriptor);
        if (result == null) return null;
        if (foundOwner != null) foundOwner[0] = result.foundOwner();
        return result.method();
    }

    private MethodResult resolveMethod(String className, String methodName, String descriptor) {
        MethodResult cached = methodCache.get(className, methodName, descriptor);
        if (cached != null) return cached;
        MethodResult result = resolveMethodUncached(className, methodName, descriptor);
        if (result != null) methodCache.putIfAbsent(className, methodName, descriptor, result);
        return result;
    }

    private MethodResult resolveMethodUncached(String className, String methodName, String descriptor) {
        ClassNode cn = classMap.get(className);
        if (cn == null) {
            loadSystemClass(className);
            cn = classMap.get(className);
            if (cn == null) return null;
        }
        List<? extends MethodNode> jnLoop23 = cn.getMethods();
        for (MethodNode mn : jnLoop23) {
            if (mn.getName().equals(methodName) && mn.getDescriptor().equals(descriptor)) {
                return new MethodResult(mn, className);
            }
        }
        List<? extends MethodNode> jnLoop24 = cn.getMethods();
        for (MethodNode mn : jnLoop24) {
            if (mn.getName().equals(methodName) && mn.isPolymorphicSignature()) {
                return new MethodResult(mn, className);
            }
        }
        MethodResult best = null;
        String superName = cn.getSuperName();
        if (superName != null && !superName.equals(className)) {
            best = resolveMethod(superName, methodName, descriptor);
        } else if (superName == null && !"java/lang/Object".equals(className)) {
            best = resolveMethod("java/lang/Object", methodName, descriptor);
        }
        if (best != null && !classMap.get(best.foundOwner()).isInterface()) return best;
        List<? extends String> jnLoop25 = cn.getInterfaces();
        for (String iface : jnLoop25) {
            if (iface.equals(className)) continue;
            MethodResult r = resolveMethod(iface, methodName, descriptor);
            if (r == null) continue;
            if (best == null || extendsInterface(r.foundOwner(), best.foundOwner())
                    || (best.method().isAbstract() && !r.method().isAbstract()
                        && !extendsInterface(best.foundOwner(), r.foundOwner()))) {
                best = r;
            }
        }
        return best;
    }

    private boolean extendsInterface(String sub, String sup) {
        ClassNode cn = classMap.get(sub);
        if (cn == null) return false;
        List<? extends String> jnLoop26 = cn.getInterfaces();
        for (String iface : jnLoop26) {
            if (iface.equals(sup) || extendsInterface(iface, sup)) return true;
        }
        return false;
    }

    public FieldNode getField(String className, String fieldName) {
        if (className == null || fieldName == null) return null;

        ClassNode cn = classMap.get(className);
        if (cn == null) {
            loadSystemClass(className);
            cn = classMap.get(className);
            if (cn == null) return null;
        }

        List<? extends FieldNode> jnLoop27 = cn.getFields();
        for (FieldNode f : jnLoop27) {
            if (f.getName().equals(fieldName)) {
                if (f.getOwner() == null) {
                    f.setOwner(cn.getName());
                }
                return f;
            }
        }

        String superName = cn.getSuperName();
        if (superName != null && !superName.equals("java/lang/Object")) {
            FieldNode inherited = getField(superName, fieldName);
            if (inherited != null) return inherited;
        }

        List<? extends String> jnLoop28 = cn.getInterfaces();
        for (String iface : jnLoop28) {
            FieldNode ifaceField = getField(iface, fieldName);
            if (ifaceField != null) return ifaceField;
        }

        return null;
    }

    public byte[] getClassBytes(String internalName) {
        return classBytes.get(internalName);
    }

    private final Map<String, Optional<String>> systemPackageModules = new ConcurrentHashMap<>();
    private volatile Set<String> jdkNativeAccessModules;

    public String systemModuleOfPackage(String internalPackage) {
        if (internalPackage == null || internalPackage.isEmpty()) return null;
        return systemPackageModules.computeIfAbsent(internalPackage, pkg -> {
            try {
                return Optional.ofNullable(jdkImage().moduleOfPackage(pkg));
            } catch (IOException | RuntimeException e) {
                log.debug("Cannot map package {} to a system module: {}", pkg, e.getMessage());
                return Optional.empty();
            }
        }).orElse(null);
    }

    public Set<String> jdkNativeAccessModules() {
        Set<String> cached = jdkNativeAccessModules;
        if (cached != null) return cached;
        synchronized (this) {
            if (jdkNativeAccessModules != null) return jdkNativeAccessModules;
            Set<String> modules = new TreeSet<>();
            modules.add("java.base");
            String holder = "jdk/internal/module/ModuleLoaderMap$Modules";
            getClassNode(holder);
            byte[] bytes = getClassBytes(holder);
            if (bytes != null) {
                new ClassReader(bytes).accept(new ClassVisitor(Opcodes.ASM9) {
                    @Override
                    public MethodVisitor visitMethod(int access, String name, String descriptor,
                                                     String signature, String[] exceptions) {
                        if (!"<clinit>".equals(name)) return null;
                        return new MethodVisitor(Opcodes.ASM9) {
                            private final List<String> pending = new ArrayList<>();

                            @Override
                            public void visitLdcInsn(Object value) {
                                if (value instanceof String s) pending.add(s);
                            }

                            @Override
                            public void visitFieldInsn(int opcode, String owner, String field, String desc) {
                                if (opcode != Opcodes.PUTSTATIC) return;
                                if (field.equals("nativeAccessModules")) modules.addAll(pending);
                                pending.clear();
                            }
                        };
                    }
                }, ClassReader.SKIP_DEBUG | ClassReader.SKIP_FRAMES);
            }
            jdkNativeAccessModules = Set.copyOf(modules);
            return jdkNativeAccessModules;
        }
    }

    private record SubclassClosure(long version, Set<String> classes) {}

    private record DispatchTargets(long version, Set<String> methods) {}

    private final Map<String, DispatchTargets> dispatchTargetCache = new ConcurrentHashMap<>();

    public Set<String> dispatchTargets(String callee) {
        long version = subclassIndexVersion.get();
        DispatchTargets cached = dispatchTargetCache.get(callee);
        if (cached != null && cached.version() == version) return cached.methods();
        Set<String> methods = new HashSet<>();
        int paren = callee.indexOf('(');
        int dot = paren < 0 ? -1 : callee.lastIndexOf('.', paren);
        if (dot > 0 && callee.charAt(0) != '[') {
            String owner = callee.substring(0, dot);
            String name = callee.substring(dot + 1, paren);
            String descriptor = callee.substring(paren);
            Set<String> types = new HashSet<>(getSubclasses(owner));
            types.add(owner);
            for (String type : types) {
                ClassNode node = getClassNode(type);
                if (node == null || node.isInterface() || (node.getAccess() & Opcodes.ACC_ABSTRACT) != 0) continue;
                String[] holder = new String[1];
                MethodNode impl = findMethodInHierarchy(type, name, descriptor, holder);
                if (impl == null || holder[0] == null || impl.isAbstract()) continue;
                methods.add(holder[0] + "." + name + descriptor);
            }
        }
        Set<String> result = Collections.unmodifiableSet(methods);
        dispatchTargetCache.put(callee, new DispatchTargets(version, result));
        return result;
    }

    private final Map<String, SubclassClosure> subclassClosureCache = new ConcurrentHashMap<>();
    private final java.util.concurrent.atomic.AtomicLong subclassIndexVersion =
            new java.util.concurrent.atomic.AtomicLong();

    private void indexSubtype(String parent, String child) {
        if (subclasses.computeIfAbsent(parent, k -> ConcurrentHashMap.newKeySet()).add(child)) {
            subclassIndexVersion.incrementAndGet();
        }
    }

    /** Transitive subtypes of {@code className}; read-only, cached until the subtype index changes. */
    public Set<String> getSubclasses(String className) {
        long version = subclassIndexVersion.get();
        SubclassClosure cached = subclassClosureCache.get(className);
        if (cached != null && cached.version() == version) return cached.classes();
        Set<String> result = new HashSet<>();
        collectSubclasses(className, result);
        Set<String> classes = Collections.unmodifiableSet(result);
        subclassClosureCache.put(className, new SubclassClosure(version, classes));
        return classes;
    }

    private void collectSubclasses(String className, Set<String> accumulator) {
        // The value set may be concurrently modified by another thread
        // that is lazily loading a class; ConcurrentHashMap.newKeySet()
        // makes this iteration weakly consistent and never throwing.
        Set<String> direct = subclasses.getOrDefault(className, Collections.emptySet());
        for (String child : direct) {
            if (accumulator.add(child)) {
                collectSubclasses(child, accumulator);
            }
        }
    }

    public Set<String> getAllClasses() {
        return classMap.keySet();
    }
}
