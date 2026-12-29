package io.github.kubyk01.application.service.codegen.llvm;

import io.github.kubyk01.application.service.analyzer.classanalysis.annotation.ClassFileAnnotations;

import io.github.kubyk01.application.service.analyzer.dependencyresolver.DependencyResolver;
import io.github.kubyk01.application.service.analyzer.ssa.TypeResolver;
import io.github.kubyk01.application.service.codegen.llvm.nativepolymorphicfunctionresolver.VarHandleTargetResolver;
import io.github.kubyk01.application.service.reload.ReloadRefusedException;
import io.github.kubyk01.domain.analyzer.dependencyresolver.ClassNode;
import io.github.kubyk01.domain.analyzer.lifetime.RefCountPlan;
import io.github.kubyk01.domain.analyzer.dependencyresolver.FieldNode;
import io.github.kubyk01.domain.analyzer.dependencyresolver.FieldReference;
import io.github.kubyk01.domain.analyzer.dependencyresolver.MethodParameterInfo;
import io.github.kubyk01.domain.analyzer.dependencyresolver.MethodNode;
import io.github.kubyk01.domain.analyzer.dependencyresolver.MethodReference;
import io.github.kubyk01.domain.analyzer.reflection.ReflectClassInfo;
import io.github.kubyk01.domain.analyzer.reflection.ReflectInfo;
import io.github.kubyk01.domain.ir.TargetPlatform;
import io.github.kubyk01.domain.ir.BasicBlock;
import io.github.kubyk01.domain.ir.CondBranchTerminator;
import io.github.kubyk01.domain.ir.Constant;
import io.github.kubyk01.domain.ir.Function;
import io.github.kubyk01.domain.ir.IndirectBranchTerminator;
import io.github.kubyk01.domain.ir.Instruction;
import io.github.kubyk01.domain.ir.InvokeDynamicInfo;
import io.github.kubyk01.domain.ir.LookupSwitchTerminator;
import io.github.kubyk01.domain.ir.Module;
import io.github.kubyk01.domain.ir.Opcode;
import io.github.kubyk01.domain.ir.Parameter;
import io.github.kubyk01.domain.ir.ReturnTerminator;
import io.github.kubyk01.domain.ir.TableSwitchTerminator;
import io.github.kubyk01.domain.ir.Terminator;
import io.github.kubyk01.domain.ir.ThrowTerminator;
import io.github.kubyk01.domain.ir.Type;
import io.github.kubyk01.domain.ir.Value;
import io.github.kubyk01.util.LlvmUtil;
import lombok.RequiredArgsConstructor;
import lombok.extern.slf4j.Slf4j;
import org.objectweb.asm.ClassReader;
import org.objectweb.asm.ClassVisitor;
import org.objectweb.asm.Opcodes;

import java.util.*;
import java.nio.charset.StandardCharsets;
import java.util.concurrent.ConcurrentHashMap;
import java.util.concurrent.ConcurrentSkipListMap;
import java.util.function.UnaryOperator;

import static io.github.kubyk01.util.LlvmUtil.getElementSizeOfType;
import static io.github.kubyk01.util.LlvmUtil.extractFieldName;

/**
 * Emits the global data section of the generated module: struct types,
 * vtables, itables, type-info tables, string literals, reflection data.
 * <p>
 * Thread-safety: writes happen before parallel emission, reads happen
 * during. Caches populated before the parallel phase are concurrent;
 * prepareLayouts() is double-checked and idempotent; the only write during
 * emission is registerDeferredString(), guarded by a synchronized set
 * whose readers snapshot under the same monitor. getFieldOffset is safe
 * to call concurrently for the same pair (deterministic result, benign
 * duplicate write).
 * <p>
 * Emitted globals are `constant` except two writable cases:
 *   - @refclass_* mirrors, because Class's own bytecode caches name,
 *     packageName, enumConstants, reflectionData, classValueMap, etc.
 *     in slots of %ReflectionClass on first read. Emitting `constant`
 *     placed them in .rodata and the first lazy store SIGSEGV'd
 *     (Class.getPackageName during ConcurrentSkipListMap.<clinit>).
 *   - @jnative_unnamed_module, which the JDK's Module.defineModules
 *     writes into as java.base (reads/exports/opens); same failure
 *     mode otherwise (SEGV_ACCERR at offset 0x30).
 */
@Slf4j
@RequiredArgsConstructor
public class LlvmGlobalEmitter {

    private record ReflectionParameterData(String pointer, int count) {
    }

    public static final int OBJECT_HEADER_SIZE = JNativeLayout.OBJECT_HEADER_SIZE;

    /**
     * First byte offset of the reserved tail of {@code struct
     * ReflectionClass}. Fields of {@code java.lang.Class} that the
     * emitter has not enumerated land here.
     */
    private static final int CLASS_RESERVED_OFFSET_START = JNativeLayout.JN_CLASS_OFF_RESERVED;

    /**
     * Authoritative mapping from {@code java.lang.Class} instance-field names to
     * byte offsets inside the runtime structure {@code struct ReflectionClass}.
     *
     * <p>This is the single source of truth for addressing {@code Class} fields
     * from generated code. It is consulted <em>instead of</em>
     * {@link #collectInstanceFields(ClassNode)} so that the layout seen by the
     * emitter is the same layout the C runtime sees
     * ({@code jnative_runtime.h} plus every per-class native file that walks the
     * reflection registry).</p>
     *
     * <p>Why the class file's field order cannot be used: a {@code java.lang.Class}
     * instance is not a {@code %struct.java_lang_Class} at runtime. It is one of
     * the {@code @refclass_*} constants emitted as {@code %ReflectionClass}, whose
     * second word is the internal name and whose third word is the superclass.
     * The class file lists {@code cachedConstructor} first and {@code name}
     * second, so a class-file-derived layout puts {@code name} at offset 16 —
     * i.e. on top of {@code superclass}. That silently made
     * {@code Class.getName()} return the superclass mirror instead of a String
     * for every class that has a superclass, and
     * {@code Class.forName()} then received a {@code Class*} where it expected a
     * {@code String*}.</p>
     *
     * <p>Fields with no slot in {@code struct ReflectionClass} are deliberately
     * absent from this map: {@link #getFieldOffset(String, String)} catches them
     * and routes them to the reserved tail rather than throwing. The reserved
     * tail is real, initialised memory (all slots null), so reads and writes
     * are well defined and consistent across calls — see the comment inside
     * {@code getFieldOffset} for the full rationale.</p>
     *
     * <p>Field ordering and ABI contract with {@code jnative_runtime.h}: see
     * the class-level javadoc on {@code ReflectionClass} in that header. The
     * three descriptions (this map, the C struct, and the emitted
     * {@code %ReflectionClass} type) must always agree byte-for-byte.</p>
     */
    private static final Map<String, Integer> JAVA_LANG_CLASS_FIELD_OFFSETS;

    static {
        // Field order and types are fixed by struct ReflectionClass
        // (jnative_runtime.h) and by the @refclass_* constant emission in
        // generateReflectionData() below. Change one, change all three.
        // +152..+216 is the reserved tail (CLASS_RESERVED_SLOT_COUNT slots,
        // each 8 bytes). An unknown java.lang.Class field falls back to
        // CLASS_RESERVED_OFFSET_START; see getFieldOffset().
        // Map                   | null
        JAVA_LANG_CLASS_FIELD_OFFSETS = Map.ofEntries(
            Map.entry("name", JNativeLayout.JN_CLASS_OFF_NAME),
            Map.entry("superclass", JNativeLayout.JN_CLASS_OFF_SUPERCLASS_REF),
            Map.entry("modifiers", JNativeLayout.JN_CLASS_OFF_MODIFIERS),
            Map.entry("objectSize", JNativeLayout.JN_CLASS_OFF_OBJECT_SIZE),
            Map.entry("primitive", JNativeLayout.JN_CLASS_OFF_PRIMITIVE),
            Map.entry("classLoader", JNativeLayout.JN_CLASS_OFF_CLASS_LOADER),
            Map.entry("module", JNativeLayout.JN_CLASS_OFF_MODULE),
            Map.entry("componentType", JNativeLayout.JN_CLASS_OFF_COMPONENT_TYPE),
            Map.entry("packageName", JNativeLayout.JN_CLASS_OFF_PACKAGE_NAME),
            Map.entry("enumConstants", JNativeLayout.JN_CLASS_OFF_ENUM_CONSTANTS),
            Map.entry("annotationData", JNativeLayout.JN_CLASS_OFF_ANNOTATION_DATA),
            Map.entry("genericInfo", JNativeLayout.JN_CLASS_OFF_GENERIC_INFO),
            Map.entry("reflectionData", JNativeLayout.JN_CLASS_OFF_REFLECTION_DATA),
            Map.entry("classValueMap", JNativeLayout.JN_CLASS_OFF_CLASS_VALUE_MAP),
            Map.entry("enumConstantDirectory", JNativeLayout.JN_CLASS_OFF_ENUM_CONSTANT_DIRECTORY));
    }

    /**
     * Internal (slash-form) names of the nine primitive class mirrors that
     * {@code java.lang.Class.getPrimitiveClass(String)} must be able to
     * resolve.
     *
     * <p>The native side of {@code getPrimitiveClass} (see
     * {@code jnative/lang/Class.c}) performs a linear lookup of the requested
     * name in the array {@code reflect_all_classes}; if the name is not
     * present, the function returns {@code NULL}. That {@code NULL} then
     * propagates into the static initializer of the corresponding primitive
     * wrapper:
     *
     * <pre>
     * java.lang.Void.&lt;clinit&gt;
     *     -&gt; Class.getPrimitiveClass("void")
     *         -&gt; reflect_all_classes lookup -&gt; NULL
     *             -&gt; gv_java_lang_Void_TYPE = NULL
     * </pre>
     *
     * <p>and subsequently into any JDK code that reads the wrapper's
     * {@code TYPE} field. On JDK 21 the first such reader is
     * {@code java.lang.invoke.VarForm.initMethodTypes}, which calls
     * {@code MethodType.changeReturnType(Void.TYPE)} during the lazy class
     * initialization of the VarHandle bootstrap machinery. The resulting
     * {@code MethodType} carries a {@code null} {@code rtype}, and the
     * intern-table lookup inside {@code MethodType.makeImpl} dereferences it
     * in {@code MethodType.hashCode()} — producing the
     * "Cannot invoke MethodType.hashCode() because … is null" NPE at
     * program start-up.</p>
     *
     * <p>The names below are in slash form because that is what
     * {@code find_registered_class} compares against, and they are exactly
     * the strings that the JDK's primitive wrappers pass to
     * {@code getPrimitiveClass} ("void", "boolean", "byte", "short",
     * "char", "int", "long", "float", "double").</p>
     */
    private static final Set<String> PRIMITIVE_TYPE_NAMES = Set.of(
        "void", "boolean", "byte", "short", "char",
        "int", "long", "float", "double"
    );

    /**
     * JVM access flags applied to every primitive class mirror.
     *
     * <p>JLS §20.1: the {@code Class} objects that represent the primitive
     * types are declared {@code public}, {@code final} and {@code abstract}.
     * This is the value that {@code Class.getModifiers()} must return for
     * {@code int.class}, {@code void.class}, and their siblings. The three
     * flags are taken directly from ASM's {@code Opcodes} so that they stay
     * in sync with the rest of the emitter.</p>
     */
    private static final int PRIMITIVE_CLASS_MODIFIERS =
        Opcodes.ACC_PUBLIC | Opcodes.ACC_FINAL | Opcodes.ACC_ABSTRACT;

    private final Module module;
    private final DependencyResolver resolver;
    private final Set<String> pointsToStaticFields;
    private final ReflectInfo reflectInfo;

    @lombok.Setter
    private java.util.function.BiConsumer<String, String> adaptorSink;

    @lombok.Setter
    private reactor.core.scheduler.Scheduler scheduler;

    // -------------------------------------------------------------------------
    //  Caches. Every map/set that is written by one thread and read by
    //  another uses a ConcurrentHashMap or ConcurrentHashMap.newKeySet().
    // -------------------------------------------------------------------------

    private final Map<String, String> structNames = new ConcurrentHashMap<>();
    private final Map<String, Integer> fieldOffsets = new ConcurrentHashMap<>();
    private volatile VarHandleTargetResolver varHandleTargets;
    private final Set<String> emittedStringConstants = ConcurrentHashMap.newKeySet();
    private final List<String> stringLiteralPool =
        Collections.synchronizedList(new ArrayList<>());
    private final Set<String> deferredStrings =
        Collections.synchronizedSet(new LinkedHashSet<>());

    /**
     * Internal class names for which {@link #generateReflectionData()} has
     * emitted a {@code @refclass_*} mirror. Populated at the end of that
     * method, so {@link #generateFunctionIndex()} (which runs after it in
     * {@link #generateGlobalDefinitions()}) can decide whether a function's
     * owning class has a mirror to point at.
     */
    private final Set<String> emittedRefClassNames = ConcurrentHashMap.newKeySet();

    /**
     * Lazy-{@code <clinit>} guard wrappers: mangled {@code <clinit>} symbol
     * to wrapper symbol, as produced by
     * {@link io.github.kubyk01.application.service.optimizer.LazyClinitInstrumenter}
     * and handed over by {@link LlvmGenerator#setClinitWrappers(Map)}.
     *
     * <p>Consumed by {@link #emitLazyClinitMap()}, which runs (after
     * {@link #generateReflectionData()} has populated
     * {@link #emittedRefClassNames}) inside
     * {@link #generateGlobalDefinitions()}.
     */
    private Map<String, String> lazyClinitWrappers = new HashMap<>();
    private final Map<String, String> finalFields = new HashMap<>();

    /**
     * Supplies the lazy-{@code <clinit>} wrapper map to the emitter. Called
     * from {@link LlvmGenerator#setClinitWrappers(Map)}; null-tolerant in the
     * same way as that setter.
     */
    public void setLazyClinitWrappers(Map<String, String> wrappers) {
        this.lazyClinitWrappers = (wrappers != null) ? wrappers : new HashMap<>();
    }

    public int getLiteralPoolSize() {
        return stringLiteralPool.size();
    }

    public static final class VtableLayout {
        public final List<String> slots = new ArrayList<>();
        public final Map<String, Integer> slotBySignature = new HashMap<>();
    }

    private final Map<String, VtableLayout> classLayouts = new ConcurrentHashMap<>();
    private final Map<String, VtableLayout> interfaceLayouts = new ConcurrentHashMap<>();
    private final Set<String> classLayoutInProgress = ConcurrentHashMap.newKeySet();
    private final Set<String> ifaceLayoutInProgress = ConcurrentHashMap.newKeySet();

    private final Map<String, Integer> interfaceIds = new ConcurrentHashMap<>();
    private int nextInterfaceId = 0;
    private final Map<String, Integer> interfaceColumns = new HashMap<>();

    /**
     * Numbers that generated code and data contain, the unit of each class, and what was decided by looking at the
     * whole program. A reload has to keep those of the running program, or it would replace nearly every method.
     */
    public record Ids(Map<String, Integer> types, Map<String, Integer> interfaces, Map<String, Integer> columns,
                      int columnCount, Map<String, String> units, Plan plan) {
        public static final Ids NONE = new Ids(Map.of(), Map.of(), Map.of(), 0, Map.of(), Plan.NONE);
    }

    /** The initializers that run before all others, in this order, and the methods that {@link SafepointPolls} chose. */
    public record Plan(List<String> initializedFirst, Set<String> polling, Set<String> pollingRecorded) {
        public static final Plan NONE = new Plan(List.of(), Set.of(), Set.of());
    }

    private Ids known = Ids.NONE;

    /** Reflection does not show them: the tables of the running program stay in use as they are. */
    private Set<String> newMethods = Set.of();
    private String adaptorAttributes = "";

    void setNewMethods(Set<String> methods) { newMethods = methods; }

    private ReceiverProfile receivers = ReceiverProfile.none();

    void setReceivers(ReceiverProfile receivers) { this.receivers = receivers; }

    ReceiverProfile receivers() { return receivers; }

    /** An adaptor may contain a copy of its method, so a new version of the method needs a new adaptor. */
    void setPatchable(boolean patchable) { adaptorAttributes = patchable ? HotCode.PATCHABLE : ""; }

    private boolean isNew(MethodReference m) {
        return !newMethods.isEmpty() && newMethods.contains(m.toString());
    }

    void setKnownIds(Ids ids) {
        known = ids;
    }

    Ids ids(Map<String, String> units, Plan plan) {
        return new Ids(typeIds(), interfaceIds, interfaceColumns, interfaceColumnCount, units, plan);
    }
    private int interfaceColumnCount;
    private volatile boolean layoutsBuilt = false;

    private final Map<String, String> vtableNames = new ConcurrentHashMap<>();
    private final Map<String, Integer> vtableLengths = new ConcurrentHashMap<>();

    private final Map<String, String> typeInfoNames = new ConcurrentHashMap<>();

    /** Cached output of {@link #generateStructs()} (struct type definitions only). */
    private String cachedStructDefinitions;

    /** Cached output of {@link #generateTypeDefinitions()}. */
    private String cachedTypeDefinitions;

    private final Map<String, String> extraStructs = new ConcurrentSkipListMap<>();

    // =========================================================================
    //  Native overrides and embedded resources
    // =========================================================================

    /**
     * Vtable slots that must resolve to a hand-written C function instead of
     * the body translated from bytecode. Key is
     * {@code "owner/name(descriptor)"} with the internal (slash) owner form,
     * e.g. {@code "java/lang/Class.getResourceAsStream(Ljava/lang/String;)Ljava/io/InputStream;"}.
     *
     * <p>Registered through {@link #overrideMethod}. Keys are matched against
     * the whole superclass chain, not just the concrete class, because
     * inherited slots are resolved under the subclass name. A key that
     * resolves to a function without a declaration in the module is a hard
     * error rather than a silent fallthrough, so a typo in the C symbol name
     * fails at codegen time instead of producing an unresolved external.
     */
    private final Map<String, String> methodOverrides = new ConcurrentHashMap<>();

    /**
     * Resource bytes to bake into the image, keyed by the internal path form
     * the JDK passes to {@code Class.getResourceAsStream} (leading {@code '/'}
     * stripped, {@code '/'}-separated, no leading package of the caller).
     *
     * <p>Registered through {@link #addEmbeddedResource} and emitted by
     * {@link #writeEmbeddedResources} as a {@code constant} table the
     * C side indexes with {@code jnative_find_resource}.
     */
    private final Map<String, byte[]> embeddedResources = new LinkedHashMap<>();

    /**
     * Routes a single virtual slot to a native function.
     *
     * <p>The function must already be declared in the module — call
     * {@code LlvmGenerator.ensureExternalFunction(...)} for it first, otherwise
     * {@link #resolveVtableEntry} throws.
     *
     * <p>{@code className} is the class that <em>declares</em> the method, and
     * the registration applies to every subclass as well. That matters because
     * {@link #getOrBuildClassLayout} copies the parent's slot list verbatim
     * into each descendant layout and {@link #generateVtables} then resolves
     * each slot with the <em>concrete</em> class name: a
     * {@code java/lang/Class.getResourceAsStream} slot of
     * {@code jdk/internal/icu/impl/ICUBinary} is looked up under the key
     * {@code jdk/internal/icu/impl/ICUBinary.getResourceAsStream(...)}, which
     * a key registered for {@code java/lang/Class} alone would not match. See
     * {@link #findOverride} for the walk that closes that gap.
     *
     * <p>Registering the same signature on a subclass shadows the inherited
     * one, exactly as a real override would.
     */
    public void overrideMethod(String className, String methodName,
                               String descriptor, String nativeName) {
        methodOverrides.put(overrideKey(className, methodName, descriptor), nativeName);
    }

    private static String overrideKey(String className, String methodName,
                                      String descriptor) {
        return className + "." + methodName + descriptor;
    }

    /**
     * Finds the native override that applies to {@code className}'s
     * {@code name desc} slot, or {@code null} if there is none.
     *
     * <p>Walks the superclass chain, so a registration on the declaring class
     * covers every subclass that inherits the slot. The walk mirrors
     * {@link #getOrBuildClassLayout}'s own parent chain and carries the same
     * guards: unknown classes and self-referential cycles stop the walk
     * instead of spinning, because the class map is a cache of whatever the
     * resolver happened to load and is not guaranteed to be a DAG.
     */
    private String findOverride(String className, String name, String descriptor,
                                String[] ownerOut) {
        for (String owner : overrideOwners(className)) {

            // 1. Explicit override registry (overrideMethod).
            String nativeName = methodOverrides.get(overrideKey(owner, name, descriptor));
            if (nativeName != null) {
                ownerOut[0] = owner;
                return nativeName;
            }

            String rawSymbol = "__jnative_override_"
                + owner.replace('/', '_')
                + "_" + name;
            if (module.getFunction(rawSymbol) != null) {
                ownerOut[0] = owner;
                return rawSymbol;
            }
        }
        return null;
    }

    private volatile NavigableSet<String> overrideRegistryKeys;
    private volatile NavigableSet<String> overrideFunctionNames;
    private final Map<String, String[]> overrideOwnerChains = new ConcurrentHashMap<>();

    private void buildOverrideIndex() {
        NavigableSet<String> fnNames = new TreeSet<>();
        for (Function f : module.getFunctions()) {
            String n = f.getName();
            if (n != null && n.startsWith("__jnative_override_")) fnNames.add(n);
        }
        overrideOwnerChains.clear();
        overrideRegistryKeys = new TreeSet<>(methodOverrides.keySet());
        overrideFunctionNames = fnNames;
    }

    private static boolean hasKeyWithPrefix(NavigableSet<String> keys, String prefix) {
        String next = keys.ceiling(prefix);
        return next != null && next.startsWith(prefix);
    }

    private boolean mayHaveOverride(String owner) {
        NavigableSet<String> regKeys = overrideRegistryKeys;
        NavigableSet<String> fnNames = overrideFunctionNames;
        if (regKeys == null || fnNames == null) return true;
        return hasKeyWithPrefix(regKeys, owner + ".")
            || hasKeyWithPrefix(fnNames, "__jnative_override_" + owner.replace('/', '_') + "_");
    }

    private String[] overrideOwners(String className) {
        if (className == null) return new String[0];
        String[] cached = overrideOwnerChains.get(className);
        if (cached != null) return cached;
        List<String> out = new ArrayList<>();
        String owner = className;
        Set<String> seen = new HashSet<>();
        while (owner != null && !owner.isEmpty() && seen.add(owner)) {
            if (mayHaveOverride(owner)) out.add(owner);
            ClassNode cn = resolver.getClassNode(owner);
            if (cn == null) break;
            owner = cn.getSuperName();
        }
        String[] chain = out.toArray(new String[0]);
        if (overrideRegistryKeys != null && overrideFunctionNames != null) {
            overrideOwnerChains.putIfAbsent(className, chain);
        }
        return chain;
    }

    /**
     * Registers the bytes of one resource to bake into the image.
     *
     * <p>Later registrations for the same path replace earlier ones.
     */
    public void addEmbeddedResource(String path, byte[] data) {
        embeddedResources.put(path, data);
    }

    private static final class LambdaInfo {
        String lambdaId;
        String lambdaClassName;
        String samInterface;
        String samSig;
        String adaptorName;

        /**
         * All interfaces this lambda is an instance of: the SAM interface
         * itself plus every interface reachable from it through transitive
         * {@code extends} edges.
         *
         * <p>Two passes consume this list, and both must see the same set:</p>
         *
         * <ul>
         *   <li>{@link #emitLambdaVtables} builds one itable per interface
         *       here, so that a call site whose static receiver type is an
         *       ancestor of the SAM still resolves through
         *       {@code __jnative_lookup_itable}.</li>
         *   <li>{@link #generateTypeInfo} adds the lambda's vtable to the
         *       {@code @__type_info_*} table of every interface here, so
         *       that {@code obj instanceof AncestorInterface} returns
         *       {@code true} for a lambda whose SAM is a descendant.</li>
         * </ul>
         *
         * <p>The concrete failure this field closes: a lambda whose SAM is
         * {@code Pattern$BmpCharPredicate} is also an instance of
         * {@code Pattern$CharPredicate}, because the former extends the
         * latter. Without this list the lambda's ifacemap carried only
         * {@code BmpCharPredicate} (id 200), the JDK's own dispatch through
         * {@code CharPredicate} (id 201) found no entry in
         * {@code __jnative_lookup_itable} and landed on a garbage function
         * pointer, and every {@code \d} or {@code \s} predicate in
         * {@code java.util.regex} evaluated to {@code false}. The first
         * observable symptom was
         * {@code IllegalArgumentException: Error in security property.
         * Constraint unknown: denyAfter 2019-01-01} thrown from
         * {@code sun.security.util.DisabledAlgorithmConstraints$Constraints.<init>}
         * while parsing its own {@code denyAfter\s+(\d{4})-(\d{2})-(\d{2})}
         * regex.</p>
         *
         * <p>Ordering is stable: the list is built by a depth-first walk that
         * inserts the SAM first and then descends into each {@code extends}
         * edge in declaration order. Both consumers rely on that stability
         * only for determinism of the emitted IR, not for correctness.</p>
         */
        List<String> superInterfaces;

        List<Type> capturedTypes;
    }

    private final Map<String, LambdaInfo> lambdaRegistry = new ConcurrentSkipListMap<>();

    record LambdaTarget(String vtable, String adaptor) {}
    private final Map<Instruction, List<LambdaTarget>> biFunctions = new java.util.IdentityHashMap<>();

    List<LambdaTarget> biFunctions(Instruction site) {
        return biFunctions.getOrDefault(site, List.of());
    }

    // The instantiated SAM signature survives erasure in the bootstrap arguments.
    // Argument types predict likely receivers, but never prove that a mapper cannot escape.
    void indexBiFunctions(List<Instruction> factories) {
        record Candidate(String first, String second, int captures, LambdaTarget target) {}
        Map<String, Candidate> candidates = new LinkedHashMap<>();
        for (Instruction factory : factories) {
            InvokeDynamicInfo info = (InvokeDynamicInfo) factory.getInvokedynamicData();
            if (!info.isBiFunctionApply() || !(info.bootstrapArgs()[2] instanceof org.objectweb.asm.Type type)
                    || type.getSort() != org.objectweb.asm.Type.METHOD) continue;
            var args = type.getArgumentTypes();
            if (args.length != 2 || args[0].getSort() != org.objectweb.asm.Type.OBJECT
                    || args[1].getSort() != org.objectweb.asm.Type.OBJECT) continue;
            String id = info.resolvedCall().getLambdaStructName();
            LambdaInfo lambda = lambdaRegistry.get(id);
            if (lambda == null || !InvokeDynamicInfo.BI_APPLY.equals(lambda.samInterface + "." + lambda.samSig)) continue;
            String table = getVtableName(lambda.lambdaClassName);
            Function body = module.getFunction(lambda.adaptorName);
            if (table == null || body == null || body.getEntryBlock() == null) continue;
            candidates.put(id, new Candidate(args[0].getInternalName(), args[1].getInternalName(),
                    info.resolvedCall().getCapturedTypes().size(),
                    new LambdaTarget(table, "@" + lambda.adaptorName)));
        }
        if (candidates.isEmpty()) return;
        // Prefer adaptors that can expose more captured loads to inlining. A large
        // overload set still gets bounded direct paths and an indirect fallback.
        List<Candidate> ordered = candidates.values().stream()
                .sorted(Comparator.comparingInt(Candidate::captures).reversed()).toList();
        for (Function function : module.getFunctions()) for (BasicBlock block : function.getBlocks()) {
            for (Instruction call : block.getInstructions()) {
                if (call.getOpcode() != Opcode.INTERFACE_CALL || call.getOperands().size() != 4
                        || call.getExactCallee() != null || call.isPolymorphicSignature()
                        || !InvokeDynamicInfo.BI_APPLY.equals(LlvmUtil.extractCalleeName(call))) continue;
                InvokeDynamicInfo direct = InvokeDynamicInfo.directBiFunction(call);
                if (direct != null) {
                    Candidate c = candidates.get(direct.resolvedCall().getLambdaStructName());
                    if (c != null) biFunctions.put(call, List.of(c.target()));
                    continue;
                }
                Type a = call.getOperands().get(2).getType(), b = call.getOperands().get(3).getType();
                if (a == null || b == null || !a.isReference() || !b.isReference()) continue;
                List<LambdaTarget> hits = new ArrayList<>();
                for (Candidate c : ordered) {
                    if (!matchesSamArgument(a.getClassName(), c.first())
                            || !matchesSamArgument(b.getClassName(), c.second())) continue;
                    hits.add(c.target());
                    if (hits.size() == 12) break;
                }
                if (!hits.isEmpty()) biFunctions.put(call, List.copyOf(hits));
            }
        }
        System.out.println("BiFunction.apply sites with direct lambda targets: " + biFunctions.size());
    }

    private boolean matchesSamArgument(String actual, String expected) {
        return actual != null && !"java/lang/Object".equals(expected)
                && (expected.equals(actual) || resolver.getSubclasses(expected).contains(actual));
    }

    // =========================================================================
    //  Extra struct / vtable registry
    // =========================================================================

    public void emitExtraStructs(StringBuilder sb) {
        for (String def : extraStructs.values()) {
            sb.append(def).append("\n");
        }
    }

    // =========================================================================
    //  Layout preparation
    // =========================================================================

    /**
     * Prepares every lazily-built cache that the emitter consults.
     *
     * <p>After this method has returned successfully the class-layout map,
     * the interface-layout map, and the interface-id map are fully
     * populated and are never written to again. The parallel
     * function-emission phase relies on that fact: it reads those maps
     * without taking a lock.</p>
     *
     * <p>Double-checked locking on the {@code volatile layoutsBuilt} flag
     * ensures the expensive initialisation happens exactly once, even if
     * several threads call this method simultaneously.</p>
     */
    public void prepareLayouts() {
        if (layoutsBuilt) {
            return;
        }

        synchronized (this) {
            if (layoutsBuilt) {
                return;
            }

            resolver.forceLoadSystemClass("java/lang/String");

            List<ClassNode> all = new ArrayList<>(resolver.getClassMap().values());
            all.sort(Comparator.comparing(ClassNode::getName));

            for (ClassNode cn : all) {
                if (cn.isExternal()) continue;
                if (cn.isInterface()) continue;
                getOrBuildClassLayout(cn.getName());
            }
            getOrBuildClassLayout("java/lang/Object");

            Set<String> needed = new LinkedHashSet<>();

            for (ClassNode cn : all) {
                if (cn.isExternal()) continue;
                if (cn.isInterface()) continue;
                collectAllInterfacesRec(cn, needed);
            }

            List<? extends Function> jnLoop4 = module.getFunctions();
            for (Function func : jnLoop4) {
                for (BasicBlock block : func.getBlocks()) {
                    for (Instruction inst : block.getInstructions()) {
                        if (inst.getOpcode() != Opcode.INTERFACE_CALL) continue;
                        if (inst.getOperands().size() < 2) continue;
                        Value callee = inst.getOperands().get(1);
                        if (!(callee instanceof Constant c)) continue;
                        if (!c.getType().isReference()) continue;
                        String full = c.getValue().toString();
                        int dotIdx = full.lastIndexOf('.');
                        if (dotIdx <= 0) continue;
                        String owner = full.substring(0, dotIdx);

                        ClassNode ownerNode = resolver.getClassNode(owner);
                        if (ownerNode == null || !ownerNode.isInterface()) continue;
                        needed.add(owner);
                    }
                }
            }

            needed.addAll(interfaceIds.keySet());

            List<String> ifaceNames = new ArrayList<>(needed);
            Collections.sort(ifaceNames);
            interfaceIds.clear();
            interfaceIds.putAll(known.interfaces());
            nextInterfaceId = known.interfaces().values().stream().mapToInt(id -> id + 1).max().orElse(0);
            for (String name : ifaceNames) {
                ClassNode cn = resolver.getClassNode(name);
                if (cn == null || !cn.isInterface()) continue;
                if (!interfaceIds.containsKey(name)) interfaceIds.put(name, nextInterfaceId++);
                getOrBuildInterfaceLayout(name);
            }
            layoutsBuilt = true;
        }
    }

    private VtableLayout getOrBuildClassLayout(String className) {
        VtableLayout cached = classLayouts.get(className);
        if (cached != null) {
            return cached;
        }

        synchronized (this) {
            cached = classLayouts.get(className);
            if (cached != null) {
                return cached;
            }

            if (classLayoutInProgress.contains(className)) {
                // Recursive call for a class currently being built. Return
                // a fresh, empty layout so the caller can proceed; the
                // completed layout will be stored in classLayouts by the
                // outer call.
                return new VtableLayout();
            }
            classLayoutInProgress.add(className);

            VtableLayout layout = new VtableLayout();
            classLayouts.put(className, layout);

            ClassNode cn = resolver.getClassNode(className);
            if (cn == null) {
                classLayoutInProgress.remove(className);
                return layout;
            }

            if (!"java/lang/Object".equals(className)) {
                String superName = cn.getSuperName();
                if (superName == null || superName.equals(className)) {
                    superName = "java/lang/Object";
                }
                VtableLayout parent = getOrBuildClassLayout(superName);
                layout.slots.addAll(parent.slots);
                layout.slotBySignature.putAll(parent.slotBySignature);
            }

            if (!cn.isExternal()) {
                List<? extends MethodNode> jnLoop6 = cn.getMethods();
                for (MethodNode mn : jnLoop6) {
                    if (!isVtableVirtual(mn)) continue;

                    int access = getAccess(className, mn, cn);
                    if ((access & Opcodes.ACC_PRIVATE) != 0) {
                        throw new IllegalStateException(
                            "Private method '" + cn.getName() + "." + mn.getName()
                                + mn.getDescriptor() + "' was offered to the vtable "
                                + "layout builder for class '" + className + "'. "
                                + "isVtableVirtual() should have rejected it.");
                    }

                    String sig = mn.getName() + mn.getDescriptor();
                    if (!layout.slotBySignature.containsKey(sig)) {
                        layout.slotBySignature.put(sig, layout.slots.size());
                        layout.slots.add(sig);
                    }
                }
            }

            classLayoutInProgress.remove(className);
            return layout;
        }
    }

    private static int getAccess(String className, MethodNode mn, ClassNode cn) {
        int access = mn.getAccess();
        if ((access & Opcodes.ACC_STATIC) != 0) {
            throw new IllegalStateException(
                "Static method '" + cn.getName() + "." + mn.getName()
                    + mn.getDescriptor() + "' was offered to the vtable "
                    + "layout builder for class '" + className + "'. "
                    + "isVtableVirtual() should have rejected it; the "
                    + "resolver's access flags are inconsistent.");
        }
        return access;
    }

    private VtableLayout getOrBuildInterfaceLayout(String ifaceName) {
        VtableLayout cached = interfaceLayouts.get(ifaceName);
        if (cached != null) {
            return cached;
        }

        synchronized (this) {
            cached = interfaceLayouts.get(ifaceName);
            if (cached != null) {
                return cached;
            }

            ClassNode cn = resolver.getClassNode(ifaceName);
            if (cn == null || !cn.isInterface()) {
                return new VtableLayout();
            }

            if (ifaceLayoutInProgress.contains(ifaceName)) {
                return new VtableLayout();
            }
            ifaceLayoutInProgress.add(ifaceName);

            VtableLayout layout = new VtableLayout();
            interfaceLayouts.put(ifaceName, layout);

            List<? extends String> jnLoop7 = cn.getInterfaces();
            for (String parent : jnLoop7) {
                if (parent.equals(ifaceName)) continue;
                VtableLayout parentLayout = getOrBuildInterfaceLayout(parent);
                List<? extends String> jnLoop8 = parentLayout.slots;
                for (String sig : jnLoop8) {
                    if (!layout.slotBySignature.containsKey(sig)) {
                        layout.slotBySignature.put(sig, layout.slots.size());
                        layout.slots.add(sig);
                    }
                }
            }

            if (!cn.isExternal()) {
                List<? extends MethodNode> jnLoop9 = cn.getMethods();
                for (MethodNode mn : jnLoop9) {
                    if (!isVtableVirtual(mn)) continue;
                    String sig = mn.getName() + mn.getDescriptor();
                    if (!layout.slotBySignature.containsKey(sig)) {
                        layout.slotBySignature.put(sig, layout.slots.size());
                        layout.slots.add(sig);
                    }
                }
            }

            ifaceLayoutInProgress.remove(ifaceName);
            return layout;
        }
    }

    private boolean isVtableVirtual(MethodNode mn) {
        int access = mn.getAccess();
        if ((access & Opcodes.ACC_STATIC) != 0) return false;
        if ((access & Opcodes.ACC_PRIVATE) != 0) return false;
        String n = mn.getName();
        return !n.equals("<init>") && !n.equals("<clinit>");
    }

    public int getVirtualSlot(String owner, String name, String desc) {
        prepareLayouts();
        VtableLayout layout = getOrBuildClassLayout(owner);
        Integer slot = layout.slotBySignature.get(name + desc);
        return slot != null ? slot : -1;
    }

    public int getInterfaceMethodSlot(String iface, String name, String desc) {
        prepareLayouts();
        if (!interfaceIds.containsKey(iface)) return -1;
        VtableLayout layout = getOrBuildInterfaceLayout(iface);
        Integer slot = layout.slotBySignature.get(name + desc);
        return slot != null ? slot : -1;
    }

    public int getInterfaceId(String iface) {
        prepareLayouts();
        Integer id = interfaceIds.get(iface);
        return id != null ? id : -1;
    }

    public int getInterfaceColumn(String iface) {
        return interfaceColumns.getOrDefault(iface, -1);
    }

    private void assignInterfaceColumns(List<ClassVtableResolution> resolutions) {
        Set<Set<String>> closures = new LinkedHashSet<>();
        for (ClassVtableResolution r : resolutions) {
            Set<String> names = new TreeSet<>();
            for (ItableResolution itable : r.itables()) names.add(itable.iface());
            closures.add(names);
        }
        for (LambdaInfo info : lambdaRegistry.values()) closures.add(new TreeSet<>(info.superInterfaces));
        Map<String, List<BitSet>> users = new TreeMap<>();
        Map<String, Integer> widest = new HashMap<>();
        interfaceColumns.putAll(known.columns());
        interfaceColumnCount = known.columnCount();
        for (Set<String> names : closures) {
            BitSet taken = new BitSet();
            for (String name : names) {
                Integer column = known.columns().get(name);
                if (column != null && taken.get(column)) {
                    throw new ReloadRefusedException("a new class implements " + name
                        + " together with interfaces that no class of the running program combines with it");
                }
                if (column != null) taken.set(column);
            }
            for (String name : names) {
                users.computeIfAbsent(name, k -> new ArrayList<>()).add(taken);
                widest.merge(name, names.size(), Math::max);
            }
        }
        List<String> order = new ArrayList<>(users.keySet());
        order.sort(Comparator.comparing((String name) -> widest.get(name))
                .thenComparing(name -> users.get(name).size()).reversed());
        for (String name : order) {
            if (known.columns().containsKey(name)) continue;
            BitSet used = new BitSet();
            for (BitSet taken : users.get(name)) used.or(taken);
            int column = used.nextClearBit(0);
            for (BitSet taken : users.get(name)) taken.set(column);
            interfaceColumns.put(name, column);
            interfaceColumnCount = Math.max(interfaceColumnCount, column + 1);
        }
    }

    private String emitInterfaceColumns(StringBuilder sb, String className, List<String> ifaces,
                                        List<String> tables, List<Integer> lengths) {
        if (ifaces.isEmpty()) return "null";
        int width = ifaces.stream().mapToInt(name -> interfaceColumns.get(name) + 1).max().orElse(0);
        String[] row = new String[Math.max(width, known == Ids.NONE ? interfaceColumnCount : known.columnCount())];
        Arrays.fill(row, "i8** null");
        for (int i = 0; i < ifaces.size(); i++) {
            row[interfaceColumns.get(ifaces.get(i))] = "i8** bitcast ([" + lengths.get(i) + " x i8*]* "
                    + tables.get(i) + " to i8**)";
        }
        String name = "@itables_" + LlvmTypeMapper.sanitizeIdentifier(className), type = "[" + row.length + " x i8**]";
        sb.append(name).append(" = constant ").append(type).append(" [").append(String.join(", ", row)).append("]\n");
        return "bitcast (" + type + "* " + name + " to i8***)";
    }

    public String getVtableName(String className) {
        return vtableNames.get(className);
    }

    public String getStructName(String className) {
        return structNames.getOrDefault(className, LlvmTypeMapper.toLlvmStruct(className));
    }

    /** How the number of a class tells its types. */
    record TypeTest(int[] ranges, String bits, String only) {

        /** Compares with all ranges. Returns the result and how far the class is from the end of the last range. */
        String[] inRanges(StringBuilder sb, UnaryOperator<String> names, String vtable) {
            String field = names.apply("iof_field"), id = names.apply("iof_id"), match = null, offset = null;
            sb.append("  ").append(field).append(" = getelementptr %JNativeVTable, %JNativeVTable* ").append(vtable)
                    .append(", i32 0, i32 4\n")
                    .append("  ").append(id).append(" = load i64, i64* ").append(field).append("\n");
            for (int i = 0; i < ranges.length; i += 2) {
                int low = ranges[i], high = ranges[i + 1];
                offset = names.apply("iof_off");
                String same = names.apply("iof_in");
                sb.append("  ").append(offset).append(" = add i64 ").append(id).append(", ").append(high).append("\n")
                        .append("  ").append(same).append(" = icmp ule i64 ").append(offset).append(", ").append(high - low).append("\n");
                if (match != null) {
                    String either = names.apply("iof_either");
                    sb.append("  ").append(either).append(" = or i1 ").append(match).append(", ").append(same).append("\n");
                    same = either;
                }
                match = same;
            }
            return new String[]{match, offset};
        }

        /** Looks up a class within the range. */
        String inBits(StringBuilder sb, UnaryOperator<String> names, String offset) {
            String type = "[" + ((ranges[1] - ranges[0]) / 8 + 1) + " x i8]";
            String index = names.apply("iof_idx"), cell = names.apply("iof_cell"), byteOfClass = names.apply("iof_bits");
            String narrow = names.apply("iof_narrow"), shift = names.apply("iof_shift"), moved = names.apply("iof_moved"), bit = names.apply("iof_bit");
            sb.append("  ").append(index).append(" = lshr i64 ").append(offset).append(", 3\n")
                    .append("  ").append(cell).append(" = getelementptr ").append(type).append(", ").append(type).append("* ")
                    .append(bits).append(", i64 0, i64 ").append(index).append("\n")
                    .append("  ").append(byteOfClass).append(" = load i8, i8* ").append(cell).append("\n")
                    .append("  ").append(narrow).append(" = trunc i64 ").append(offset).append(" to i8\n")
                    .append("  ").append(shift).append(" = and i8 ").append(narrow).append(", 7\n")
                    .append("  ").append(moved).append(" = lshr i8 ").append(byteOfClass).append(", ").append(shift).append("\n")
                    .append("  ").append(bit).append(" = trunc i8 ").append(moved).append(" to i1\n");
            return bit;
        }
    }

    private static final Set<String> ARRAY_SUPERTYPES = Set.of("java/lang/Object", "java/lang/Cloneable", "java/io/Serializable");
    private final Map<String, TypeTest> typeTests = new ConcurrentHashMap<>();
    private Map<String, Integer> typeIds;

    TypeTest getTypeTest(String className) {
        return typeTests.get(className);
    }

    private synchronized Map<String, Integer> typeIds() {
        if (typeIds != null) return typeIds;
        Map<String, ClassNode> classes = new TreeMap<>();
        for (ClassNode cls : resolver.getClassMap().values()) {
            if (!cls.isExternal() && !cls.isInterface() && !cls.getName().startsWith("[")) classes.put(cls.getName(), cls);
        }
        Map<String, List<ClassNode>> children = new HashMap<>();
        for (ClassNode cls : classes.values()) {
            String parent = cls.getSuperName();
            children.computeIfAbsent(parent != null && classes.containsKey(parent) ? parent : "", k -> new ArrayList<>()).add(cls);
        }
        Comparator<ClassNode> order = Comparator.comparing((ClassNode cls) -> String.join(",", new TreeSet<>(cls.getInterfaces())))
                .thenComparing(ClassNode::getName);
        children.values().forEach(list -> list.sort(order.reversed()));
        Map<String, Integer> ids = new HashMap<>(known.types());
        int[] next = {known.types().values().stream().mapToInt(id -> id + 1).max().orElse(1)};
        Deque<ClassNode> pending = new ArrayDeque<>(children.getOrDefault("", List.of()));
        while (!pending.isEmpty()) {
            ClassNode cls = pending.pop();
            if ((cls.getAccess() & Opcodes.ACC_ABSTRACT) == 0) ids.computeIfAbsent(cls.getName(), k -> next[0]++);
            children.getOrDefault(cls.getName(), List.of()).forEach(pending::push);
        }
        lambdaRegistry.values().stream()
                .filter(info -> info.lambdaClassName != null)
                .sorted(Comparator.comparing((LambdaInfo info) -> info.superInterfaces == null ? "" : String.join(",", new TreeSet<>(info.superInterfaces)))
                        .thenComparing(info -> info.lambdaClassName))
                .forEach(info -> ids.computeIfAbsent(info.lambdaClassName, k -> next[0]++));
        return typeIds = ids;
    }

    private String buildTypeTest(String className, List<String> vtables, Map<String, Integer> idOfVtable) {
        int[] ids = new int[vtables.size()];
        for (int i = 0; i < ids.length; i++) {
            Integer id = idOfVtable.get(vtables.get(i));
            if (id == null) return "";
            ids[i] = id;
        }
        if (ids.length == 0) return "";
        if (ids.length == 1) {
            typeTests.put(className, new TypeTest(null, null, vtables.getFirst()));
            return "";
        }
        Arrays.sort(ids);
        List<Integer> bounds = new ArrayList<>(List.of(ids[0]));
        for (int i = 1; i < ids.length; i++) {
            if (ids[i] == ids[i - 1] + 1) continue;
            bounds.add(ids[i - 1]);
            bounds.add(ids[i]);
        }
        int high = ids[ids.length - 1];
        bounds.add(high);
        if (bounds.size() <= 4) {
            typeTests.put(className, new TypeTest(bounds.stream().mapToInt(Integer::intValue).toArray(), null, null));
            return "";
        }
        byte[] bits = new byte[(high - ids[0]) / 8 + 1];
        for (int id : ids) bits[(high - id) >> 3] |= (byte) (1 << ((high - id) & 7));
        String name = "@__jnative_type_bits_" + LlvmTypeMapper.sanitizeIdentifier(className);
        typeTests.put(className, new TypeTest(new int[]{ids[0], high}, name, null));
        StringBuilder sb = new StringBuilder(name).append(" = constant [").append(bits.length).append(" x i8] c\"");
        for (byte b : bits) sb.append(String.format("\\%02X", b & 0xff));
        return sb.append("\"\n").toString();
    }

    public String getTypeInfoName(String className) {
        return typeInfoNames.get(className);
    }

    /**
     * Returns the LLVM name of the {@code @refclass_*} mirror for the
     * given class, array descriptor included. The mirror for an array
     * descriptor such as {@code "[B"} is emitted by
     * {@link #generateReflectionData()} alongside the ordinary class
     * mirrors, so the same sanitised-name convention applies to both.
     *
     * <p>Used by NEW_ARRAY, which stores the mirror in the array header
     * at offset 0 so that {@code Object.getClass()} can tell an array
     * from an ordinary object.
     */
    public String getRefClassGlobalName(String className) {
        return "@refclass_" + LlvmTypeMapper.sanitizeIdentifier(className);
    }

    /**
     * Emits the type definitions only ({@code %struct.X = type {...}} and the
     * reflection/resource ABI types), without any global variable
     * definitions. Safe to duplicate across modules: LLVM unifies types by
     * name, so identical definitions in every .ll file merge into one.
     *
     * <p>The result is cached: the types are a pure function of the loaded
     * class map and the reachable instruction set, and every per-class file
     * (plus the module file) is built from the same prelude.</p>
     */
    public String generateTypeDefinitions() {
        if (cachedTypeDefinitions != null) {
            return cachedTypeDefinitions;
        }
        cachedTypeDefinitions = "%JNativeResourceEntry = type { i8*, i8*, i32 }\n" +
            "%ReflectionParameter = type { i8*, i32 }\n" +
            "%ReflectionMethod = type { i8*, i8*, i8*, i32, %ReflectionParameter*, i32, i32 }\n" +
            "%ReflectionField = type { i8*, i8*, i32, i32 }\n" +
            "%ReflectionConstructor = type { i8*, i8*, i32, %ReflectionParameter*, i32, i32 }\n" +
            // Its offsets are the same everywhere, so a 32-bit pointer takes 8 bytes as well.
            "%ReflectionClass = type { i32, i32, i32, i32, "
            + "%ReflectionClass*, %ReflectionClass**, %ReflectionMethod**, %ReflectionField**, %ReflectionConstructor**, "
                .replace(",", narrow ? ", i32," : ",")
            + "i32, i32, " + "i8*, i8*, i8*, ".replace(",", narrow ? ", i32," : ",")
            + "i32, i32, i32, i32, i32, i32, i32, i32, i32, i32, [" + JNativeLayout.JN_CLASS_RESERVED_SLOTS + " x i32] }\n" +
            "%JNativeRefFixup = type { i8*, i8* }\n" +
            "%JNativeSymbolClassEntry = type { i8*, %ReflectionClass* }\n" +
            // One entry of @jnative_lazy_clinit_map; see emitLazyClinitMap()
            // and JNativeLazyClinitEntry in jnative_runtime.h. The two fields
            // are the class whose <clinit> is lazy and the guard wrapper that
            // runs it on first use.
            "%JNativeLazyClinitEntry = type { %ReflectionClass*, i8* }\n" +
            // One entry of @jnative_function_index; see
            // generateFunctionIndex() and JNativeFunctionEntry in
            // jnative_runtime.h. The three fields are the function pointer,
            // its mangled symbol name, and the owning class mirror (NULL
            // when the owning class has no emitted mirror).
            "%JNativeFunctionEntry = type { i8*, i8*, %ReflectionClass* }\n";
        return cachedTypeDefinitions;
    }

    /**
     * Returns ONLY the struct type definitions ({@code %struct.X = type
     * {...}}), without any global variable definitions. Safe to duplicate
     * across modules; LLVM unifies types by name.
     */
    public String generateStructDefinitions() {
        if (cachedStructDefinitions == null) {
            cachedStructDefinitions = generateStructs();
        }
        return cachedStructDefinitions;
    }

    /**
     * Returns ONLY the global variable definitions (static fields, vtables,
     * string literals, reflection data, etc.), without struct type
     * definitions. Every global is emitted with the default (external)
     * linkage. It is defined exactly once, in _module.ll; the per-class files
     * reference it through a bare external declaration. linkonce_odr is
     * deliberately NOT used: the per-class .ll files are compiled as separate
     * ThinLTO translation units with -O3, and LLVM drops every linkonce_odr
     * global that has no reference inside its own module, which would leave
     * the external references unresolved at link time.
     */
    public List<java.util.function.Supplier<String>> globalDefinitionParts() {
        prepareLayouts();
        return List.of(
            () -> generateLayoutConstants() + generateStaticFields() + generateRefCountTables(),
            this::generateVtables,
            () -> generateTypeStringConstants() + generateStringLiterals()
                + generateTypeInfo() + generateUnnamedModule(),
            this::generateReflectionData,
            this::generateFunctionIndex,
            () -> emitLazyClinitMap(lazyClinitWrappers) + emitLazyClinitFlags(),
            this::generateRefFixups);
    }

    private record RefFixup(String global, String type, int offset, String target) {}
    private final java.util.concurrent.ConcurrentLinkedQueue<RefFixup> refFixups = new java.util.concurrent.ConcurrentLinkedQueue<>();
    private java.nio.file.Path rvaOutput;

    void setRvaOutput(java.nio.file.Path output) { rvaOutput = output; }

    private boolean bigEndian;
    private boolean narrow;     // pointers of 32 bits

    void setTarget(TargetPlatform target) {
        bigEndian = target.isBigEndian();
        narrow = target.is32Bit();
    }

    void addRefFixup(String globalName, String globalType, int offset, String targetI8) {
        refFixups.add(new RefFixup(globalName, globalType, offset, targetI8));
    }

    // IMAGE_REL_AMD64_ADDR32NB is independent of the PE load address. Restrict
    // this encoding to plain symbol references. Keep the LLVM representation
    // for other constant expressions or non-COFF targets.
    private boolean writeRvas() {
        if (rvaOutput == null || refFixups.isEmpty()) return false;
        var symbol = java.util.regex.Pattern.compile("@[a-zA-Z_.$][a-zA-Z_0-9.$]*");
        var target = java.util.regex.Pattern.compile("bitcast \\([^@]+@([a-zA-Z_.$][a-zA-Z_0-9.$]*) to i8\\*\\)");
        for (RefFixup f : refFixups) {
            if (!symbol.matcher(f.global()).matches() || !target.matcher(f.target()).matches()
                    || f.offset() < 0) return false;
        }
        try (var out = java.nio.file.Files.newBufferedWriter(rvaOutput)) {
            out.write(".section .rdata,\"dr\"\n.balign 8\n.globl __jnative_ref_rvas\n__jnative_ref_rvas:\n");
            out.write(".quad " + refFixups.size() + "\n");
            for (RefFixup f : refFixups) {
                int start = f.target().indexOf('@') + 1;
                out.write(".long " + f.global().substring(1) + "@IMGREL + " + f.offset() + "\n");
                out.write(".long " + f.target().substring(start, f.target().indexOf(' ', start)) + "@IMGREL\n");
            }
        } catch (java.io.IOException e) {
            throw new java.io.UncheckedIOException(e);
        }
        return true;
    }

    private String generateRefFixups() {
        if (writeRvas()) {
            refFixups.clear();
            return "";
        }
        List<RefFixup> entries = new ArrayList<>(refFixups);
        refFixups.clear();
        StringBuilder sb = new StringBuilder("\n; ----- Compressed reference fixups -----\n");
        sb.append("@__jnative_ref_fixups = global [").append(entries.size()).append(" x %JNativeRefFixup] ");
        if (entries.isEmpty()) {
            sb.append("zeroinitializer\n");
        } else {
            sb.append("[\n");
            for (int i = 0; i < entries.size(); i++) {
                RefFixup f = entries.get(i);
                sb.append("  %JNativeRefFixup { i8* getelementptr (i8, i8* bitcast (")
                        .append(f.type()).append("* ").append(f.global()).append(" to i8*), i64 ")
                        .append(f.offset()).append("), i8* ").append(f.target()).append(" }")
                        .append(i + 1 < entries.size() ? ",\n" : "\n");
            }
            sb.append("]\n");
        }
        sb.append("@__jnative_ref_fixups_count = global i64 ").append(entries.size()).append("\n");
        return sb.toString();
    }

    public String generateLayoutConstants() {
        StringBuilder sb = new StringBuilder();
        sb.append("\n; ----- Layout constants (compile-time) -----\n");

        // Thread
        int threadSize = computeObjectSize("java/lang/Thread");
        int threadHolder = safeGlobalFieldOffset("java/lang/Thread", "holder");
        int threadTid = safeGlobalFieldOffset("java/lang/Thread", "tid");
        int threadName = safeGlobalFieldOffset("java/lang/Thread", "name");
        int threadInterruptLock = safeGlobalFieldOffsetAllowMissing("java/lang/Thread", "interruptLock");
        int threadEetop = safeGlobalFieldOffsetAllowMissing("java/lang/Thread", "eetop");

        int fhSize = computeObjectSize("java/lang/Thread$FieldHolder");
        int fhGroup = safeGlobalFieldOffset("java/lang/Thread$FieldHolder", "group");
        int fhPriority = safeGlobalFieldOffset("java/lang/Thread$FieldHolder", "priority");
        int fhDaemon = safeGlobalFieldOffset("java/lang/Thread$FieldHolder", "daemon");
        int fhStatus = safeGlobalFieldOffset("java/lang/Thread$FieldHolder", "threadStatus");

        int tgSize = computeObjectSize("java/lang/ThreadGroup");
        int tgName = safeGlobalFieldOffset("java/lang/ThreadGroup", "name");
        int tgMaxPrio = safeGlobalFieldOffset("java/lang/ThreadGroup", "maxPriority");
        int tgVmAllow = safeGlobalFieldOffsetAllowMissing("java/lang/ThreadGroup", "vmAllowSuspension");

        sb.append("@THREAD_OBJECT_SIZE          = constant i32 ").append(threadSize).append("\n");
        sb.append("@THREAD_HOLDER_OFFSET        = constant i32 ").append(threadHolder).append("\n");
        sb.append("@THREAD_TID_OFFSET           = constant i32 ").append(threadTid).append("\n");
        sb.append("@THREAD_NAME_OFFSET          = constant i32 ").append(threadName).append("\n");
        sb.append("@THREAD_INTERRUPTLOCK_OFFSET = constant i32 ").append(threadInterruptLock).append("\n");
        sb.append("@THREAD_EETOP_OFFSET         = constant i32 ").append(threadEetop).append("\n");
        sb.append("@FH_OBJECT_SIZE              = constant i32 ").append(fhSize).append("\n");
        sb.append("@FH_GROUP_OFFSET             = constant i32 ").append(fhGroup).append("\n");
        sb.append("@FH_PRIORITY_OFFSET          = constant i32 ").append(fhPriority).append("\n");
        sb.append("@FH_DAEMON_OFFSET            = constant i32 ").append(fhDaemon).append("\n");
        sb.append("@FH_STATUS_OFFSET            = constant i32 ").append(fhStatus).append("\n");
        sb.append("@TG_OBJECT_SIZE              = constant i32 ").append(tgSize).append("\n");
        sb.append("@TG_NAME_OFFSET              = constant i32 ").append(tgName).append("\n");
        sb.append("@TG_MAXPRIORITY_OFFSET       = constant i32 ").append(tgMaxPrio).append("\n");
        sb.append("@TG_VMALLOW_OFFSET           = constant i32 ").append(tgVmAllow).append("\n\n");

        // reflect
        int fieldClazz = safeGlobalFieldOffsetAllowMissing("java/lang/reflect/Field", "clazz");
        int fieldSlot = safeGlobalFieldOffsetAllowMissing("java/lang/reflect/Field", "slot");
        int fieldName = safeGlobalFieldOffsetAllowMissing("java/lang/reflect/Field", "name");
        int fieldType = safeGlobalFieldOffsetAllowMissing("java/lang/reflect/Field", "type");
        int fieldModifiers = safeGlobalFieldOffsetAllowMissing("java/lang/reflect/Field", "modifiers");
        int methodClazz = safeGlobalFieldOffsetAllowMissing("java/lang/reflect/Method", "clazz");
        int methodSlot = safeGlobalFieldOffsetAllowMissing("java/lang/reflect/Method", "slot");
        int methodName = safeGlobalFieldOffsetAllowMissing("java/lang/reflect/Method", "name");
        int methodReturn = safeGlobalFieldOffsetAllowMissing("java/lang/reflect/Method", "returnType");
        int methodParams = safeGlobalFieldOffsetAllowMissing("java/lang/reflect/Method", "parameterTypes");
        int methodExc = safeGlobalFieldOffsetAllowMissing("java/lang/reflect/Method", "exceptionTypes");
        int methodMods = safeGlobalFieldOffsetAllowMissing("java/lang/reflect/Method", "modifiers");
        int ctorClazz = safeGlobalFieldOffsetAllowMissing("java/lang/reflect/Constructor", "clazz");
        int ctorSlot = safeGlobalFieldOffsetAllowMissing("java/lang/reflect/Constructor", "slot");
        int ctorParams = safeGlobalFieldOffsetAllowMissing("java/lang/reflect/Constructor", "parameterTypes");
        int ctorExc = safeGlobalFieldOffsetAllowMissing("java/lang/reflect/Constructor", "exceptionTypes");
        int ctorMods = safeGlobalFieldOffsetAllowMissing("java/lang/reflect/Constructor", "modifiers");
        int ctorRoot = safeGlobalFieldOffsetAllowMissing("java/lang/reflect/Constructor", "root");
        int methodRoot = safeGlobalFieldOffsetAllowMissing("java/lang/reflect/Method", "root");

        sb.append("@JNATIVE_FIELD_CLAZZ_OFFSET      = constant i32 ").append(fieldClazz).append("\n");
        sb.append("@JNATIVE_FIELD_SLOT_OFFSET       = constant i32 ").append(fieldSlot).append("\n");
        sb.append("@JNATIVE_FIELD_NAME_OFFSET       = constant i32 ").append(fieldName).append("\n");
        sb.append("@JNATIVE_FIELD_TYPE_OFFSET       = constant i32 ").append(fieldType).append("\n");
        sb.append("@JNATIVE_FIELD_MODIFIERS_OFFSET  = constant i32 ").append(fieldModifiers).append("\n");
        sb.append("@JNATIVE_METHOD_CLAZZ_OFFSET          = constant i32 ").append(methodClazz).append("\n");
        sb.append("@JNATIVE_METHOD_SLOT_OFFSET           = constant i32 ").append(methodSlot).append("\n");
        sb.append("@JNATIVE_METHOD_NAME_OFFSET           = constant i32 ").append(methodName).append("\n");
        sb.append("@JNATIVE_METHOD_RETURN_TYPE_OFFSET    = constant i32 ").append(methodReturn).append("\n");
        sb.append("@JNATIVE_METHOD_PARAM_TYPES_OFFSET    = constant i32 ").append(methodParams).append("\n");
        sb.append("@JNATIVE_METHOD_EXC_TYPES_OFFSET      = constant i32 ").append(methodExc).append("\n");
        sb.append("@JNATIVE_METHOD_MODIFIERS_OFFSET      = constant i32 ").append(methodMods).append("\n");
        sb.append("@JNATIVE_METHOD_ROOT_OFFSET           = constant i32 ").append(methodRoot).append("\n");
        sb.append("@JNATIVE_CTOR_CLAZZ_OFFSET            = constant i32 ").append(ctorClazz).append("\n");
        sb.append("@JNATIVE_CTOR_SLOT_OFFSET             = constant i32 ").append(ctorSlot).append("\n");
        sb.append("@JNATIVE_CTOR_PARAM_TYPES_OFFSET      = constant i32 ").append(ctorParams).append("\n");
        sb.append("@JNATIVE_CTOR_EXC_TYPES_OFFSET        = constant i32 ").append(ctorExc).append("\n");
        sb.append("@JNATIVE_CTOR_MODIFIERS_OFFSET        = constant i32 ").append(ctorMods).append("\n");
        sb.append("@JNATIVE_CTOR_ROOT_OFFSET             = constant i32 ").append(ctorRoot).append("\n");
        sb.append("@JNATIVE_PARAMETER_NAME_OFFSET        = constant i32 ")
            .append(safeGlobalFieldOffsetAllowMissing("java/lang/reflect/Parameter", "name")).append("\n");
        sb.append("@JNATIVE_PARAMETER_MODIFIERS_OFFSET   = constant i32 ")
            .append(safeGlobalFieldOffsetAllowMissing("java/lang/reflect/Parameter", "modifiers")).append("\n");
        sb.append("@JNATIVE_PARAMETER_EXECUTABLE_OFFSET  = constant i32 ")
            .append(safeGlobalFieldOffsetAllowMissing("java/lang/reflect/Parameter", "executable")).append("\n");
        sb.append("@JNATIVE_PARAMETER_INDEX_OFFSET       = constant i32 ")
            .append(safeGlobalFieldOffsetAllowMissing("java/lang/reflect/Parameter", "index")).append("\n");
        sb.append("@JNATIVE_FIELD_ANNOTATIONS_OFFSET       = constant i32 ")
            .append(safeGlobalFieldOffsetAllowMissing("java/lang/reflect/Field", "annotations")).append("\n");
        sb.append("@JNATIVE_METHOD_ANNOTATIONS_OFFSET      = constant i32 ")
            .append(safeGlobalFieldOffsetAllowMissing("java/lang/reflect/Method", "annotations")).append("\n");
        sb.append("@JNATIVE_METHOD_PARAM_ANNOTATIONS_OFFSET = constant i32 ")
            .append(safeGlobalFieldOffsetAllowMissing("java/lang/reflect/Method", "parameterAnnotations")).append("\n");
        sb.append("@JNATIVE_METHOD_ANNOTATION_DEFAULT_OFFSET = constant i32 ")
            .append(safeGlobalFieldOffsetAllowMissing("java/lang/reflect/Method", "annotationDefault")).append("\n");
        sb.append("@JNATIVE_CTOR_ANNOTATIONS_OFFSET        = constant i32 ")
            .append(safeGlobalFieldOffsetAllowMissing("java/lang/reflect/Constructor", "annotations")).append("\n");
        sb.append("@JNATIVE_CTOR_PARAM_ANNOTATIONS_OFFSET  = constant i32 ")
            .append(safeGlobalFieldOffsetAllowMissing("java/lang/reflect/Constructor", "parameterAnnotations")).append("\n");
        sb.append("@JNATIVE_FIELD_SIGNATURE_OFFSET         = constant i32 ")
            .append(safeGlobalFieldOffsetAllowMissing("java/lang/reflect/Field", "signature")).append("\n");
        sb.append("@JNATIVE_METHOD_SIGNATURE_OFFSET        = constant i32 ")
            .append(safeGlobalFieldOffsetAllowMissing("java/lang/reflect/Method", "signature")).append("\n");
        sb.append("@JNATIVE_CTOR_SIGNATURE_OFFSET          = constant i32 ")
            .append(safeGlobalFieldOffsetAllowMissing("java/lang/reflect/Constructor", "signature")).append("\n\n");

        sb.append("@JNATIVE_SFI_MEMBERNAME_OFFSET    = constant i32 ")
          .append(declaredFieldOffsetOrMissing("java/lang/StackFrameInfo", "memberName")).append("\n");
        sb.append("@JNATIVE_SFI_BCI_OFFSET           = constant i32 ")
          .append(declaredFieldOffsetOrMissing("java/lang/StackFrameInfo", "bci")).append("\n");
        sb.append("@JNATIVE_MEMBERNAME_CLAZZ_OFFSET  = constant i32 ")
          .append(declaredFieldOffsetOrMissing("java/lang/invoke/MemberName", "clazz")).append("\n");
        sb.append("@JNATIVE_MEMBERNAME_NAME_OFFSET   = constant i32 ")
          .append(declaredFieldOffsetOrMissing("java/lang/invoke/MemberName", "name")).append("\n");
        sb.append("@JNATIVE_MEMBERNAME_TYPE_OFFSET   = constant i32 ")
          .append(declaredFieldOffsetOrMissing("java/lang/invoke/MemberName", "type")).append("\n");
        sb.append("@JNATIVE_MEMBERNAME_FLAGS_OFFSET  = constant i32 ")
          .append(declaredFieldOffsetOrMissing("java/lang/invoke/MemberName", "flags")).append("\n");
        sb.append("@JNATIVE_CFI_CLASS_OR_MEMBER_NAME_OFFSET = constant i32 ")
          .append(declaredFieldOffsetOrMissing("java/lang/ClassFrameInfo", "classOrMemberName")).append("\n");
        sb.append("@JNATIVE_CFI_FLAGS_OFFSET                = constant i32 ")
          .append(declaredFieldOffsetOrMissing("java/lang/ClassFrameInfo", "flags")).append("\n");
        sb.append("@JNATIVE_SFI_NAME_OFFSET                 = constant i32 ")
          .append(declaredFieldOffsetOrMissing("java/lang/StackFrameInfo", "name")).append("\n");
        sb.append("@JNATIVE_SFI_TYPE_OFFSET                 = constant i32 ")
          .append(declaredFieldOffsetOrMissing("java/lang/StackFrameInfo", "type")).append("\n");
        sb.append("@JNATIVE_RMN_VMHOLDER_OFFSET             = constant i32 ")
          .append(declaredFieldOffsetOrMissing("java/lang/invoke/ResolvedMethodName", "vmholder")).append("\n");
        sb.append("@JNATIVE_STE_DECLARING_CLASS_OBJECT_OFFSET = constant i32 ")
          .append(declaredFieldOffsetOrMissing("java/lang/StackTraceElement", "declaringClassObject")).append("\n");
        sb.append("@JNATIVE_STE_DECLARING_CLASS_OFFSET        = constant i32 ")
          .append(declaredFieldOffsetOrMissing("java/lang/StackTraceElement", "declaringClass")).append("\n");
        sb.append("@JNATIVE_STE_METHOD_NAME_OFFSET            = constant i32 ")
          .append(declaredFieldOffsetOrMissing("java/lang/StackTraceElement", "methodName")).append("\n");
        sb.append("@JNATIVE_STE_FILE_NAME_OFFSET              = constant i32 ")
          .append(declaredFieldOffsetOrMissing("java/lang/StackTraceElement", "fileName")).append("\n");
        sb.append("@JNATIVE_STE_LINE_NUMBER_OFFSET            = constant i32 ")
          .append(declaredFieldOffsetOrMissing("java/lang/StackTraceElement", "lineNumber")).append("\n\n");
        return sb.toString();
    }

    private int safeGlobalFieldOffset(String owner, String field) {
        try {
            return getFieldOffset(owner, field);
        } catch (Exception e) {
            return 0;
        }
    }

    private int safeGlobalFieldOffsetAllowMissing(String owner, String field) {
        try {
            return getFieldOffset(owner, field);
        } catch (Exception e) {
            return -1;
        }
    }

    private int declaredFieldOffsetOrMissing(String owner, String field) {
        if (resolver.isMissingClass(owner)) return -1;
        ClassNode cn = resolver.getClassNode(owner);
        if (cn == null || cn.isExternal()) return -1;
        return safeGlobalFieldOffsetAllowMissing(owner, field);
    }
    /**
     * Emits the shared java.lang.Module object pointed at by every
     * @refclass_*.module slot (offset 80).
     * <p>
     * Initially describes the unnamed module of the boot loader
     * (isNamed == false, name == null). Class.getModule() is a plain read of
     * that slot, so emitting null there NPEs on thisModule.isNamed().
     * <p>
     * MUST be writable (`global`, not `constant`): the JDK's own module
     * bootstrap (ModuleBootstrap.boot -> ModuleLayer.defineModules) later
     * writes reads/exports/opens and the identity fields on this same
     * object. Emitting `constant` places it in .data.rel.ro, RELRO maps the
     * page read-only, and the first store SIGSEGVs with SEGV_ACCERR inside
     * java.lang.Module.defineModules. Sharing identity between every class
     * is a deliberate simplification of this runtime's module model.
     */
    private String generateUnnamedModule() {
        ClassNode moduleNode = resolver.getClassNode("java/lang/Module");
        if (moduleNode == null || moduleNode.isExternal()) {
            throw new IllegalStateException(
                "java.lang.Module must be loaded and non-external; call "
                    + "DependencyResolver.forceLoadSystemClass(\"java/lang/Module\") "
                    + "before LlvmGlobalEmitter.generateGlobals()");
        }

        String structName = LlvmTypeMapper.toLlvmStruct("java/lang/Module");
        String vtableName = vtableNames.get("java/lang/Module");
        if (vtableName == null) {
            throw new IllegalStateException(
                "vtable_java_lang_Module must be emitted before the unnamed module; "
                    + "check that prepareLayouts() ran after forceLoadSystemClass");
        }

        StringBuilder init = new StringBuilder("i32 0, i32 0");
        int offset = OBJECT_HEADER_SIZE;
        List<? extends FieldNode> jnLoop10 = collectInstanceFields(moduleNode);
        for (FieldNode f : jnLoop10) {
            Type ft = f.getType();
            int align = fieldAlignment(ft);
            offset = (offset + align - 1) & -align;
            String heap = LlvmTypeMapper.toHeapType(ft);
            init.append(", ").append(heap).append(" ")
                .append("i32".equals(heap) && !"i32".equals(LlvmTypeMapper.toLlvmType(ft)) ? "0" : zeroLiteralFor(ft));
            offset += fieldSize(ft);
        }
        int size = (offset + JNativeLayout.OBJECT_ALIGN - 1) & -JNativeLayout.OBJECT_ALIGN;
        if (size > offset) init.append(", [").append(size - offset).append(" x i8] zeroinitializer");
        addRefFixup("@jnative_unnamed_module", structName, JNativeLayout.OBJECT_CLASS_OFFSET,
            "bitcast (%JNativeVTable* " + vtableName + " to i8*)");

        // NOTE: `global`, not `constant`. The JDK's own module bootstrap writes
        // into this object's fields (`reads`, `exports`, `opens`, and later
        // `name`/`loader`/`descriptor`); emitting it as `constant` places it in
        // `.data.rel.ro`, which RELRO maps read-only, and the first such store
        // takes a SIGSEGV (SEGV_ACCERR) inside
        // java.lang.Module.defineModules. See the method javadoc for the full
        // chain of evidence.
        return "\n; ----- Unnamed module singleton (mutable) -----\n"
            + "@jnative_unnamed_module = global " + structName
            + " { " + init + " }, align 16\n\n";
    }

    /**
     * Returns the LLVM literal that spells "zero" for {@code type}, matching
     * the LLVM type that {@link LlvmTypeMapper#toLlvmType(Type)} produces for
     * the same {@link Type}.
     *
     * <p>LLVM's type system is strict about zero literals: an {@code i8*} (or
     * any other pointer type) accepts only {@code null}; an integer type
     * accepts only an integer literal; a floating-point type accepts only a
     * floating-point literal. Emitting {@code 0} where a pointer is expected
     * is not an implicit null — the parser rejects the whole module with
     * "integer constant must have integer type", as happened for the
     * unnamed-module mirror.</p>
     *
     * <p>The mapping is total: every non-null {@link Type} that can occur as
     * the declared type of an instance field is covered, and the {@code null}
     * branch exists only so that a caller passing a null reference does not
     * NPE — no field ever carries a null {@link Type}.</p>
     */
    private static String zeroLiteralFor(Type type) {
        if (type == null) {
            return "null";
        }
        if (type == Type.FLOAT || type == Type.DOUBLE) {
            return "0.0";
        }
        if (type == Type.BOOLEAN) {
            return "false";
        }
        if (type.isPrimitive()) {
            // int, long, byte, short, char.
            return "0";
        }
        // reference, array, null, block, unknown — every one of them is
        // rendered as i8* by LlvmTypeMapper.toLlvmType, and the only
        // well-typed zero for a pointer is `null`.
        return "null";
    }

    // =========================================================================
    //  Embedded resources
    // =========================================================================

    /**
     * Emits every resource registered through {@link #addEmbeddedResource} as a
     * byte array plus one flat lookup table.
     *
     * <p>Streamed into its own {@code _resources.ll}; the caller writes the
     * target preamble and the {@code %JNativeResourceEntry} type first. The
     * C side walks the table with
     * {@code jnative_find_resource} and needs no knowledge of LLVM globals.
     *
     * <p>Paths are sorted so the emitted IR is stable across runs regardless of
     * hash iteration order.
     */
    public void writeEmbeddedResources(java.io.Writer w) throws java.io.IOException {
        w.write("\n; ----- Embedded resources -----\n");

        if (embeddedResources.isEmpty()) {
            w.write("@jnative_builtin_resources = constant "
                + "[1 x %JNativeResourceEntry] "
                + "[%JNativeResourceEntry { i8* null, i8* null, i32 0 }]\n");
            w.write("@jnative_builtin_resources_count = constant i32 0\n\n");
            return;
        }

        List<String> keys = new ArrayList<>(embeddedResources.keySet());
        Collections.sort(keys);

        List<String> entryRefs = new ArrayList<>(keys.size());
        for (int i = 0; i < keys.size(); i++) {
            String path = keys.get(i);
            byte[] data = embeddedResources.get(path);

            String pathRef = writeResourceByteLiteral(w, "__jnative_res_path_" + i,
                path.getBytes(StandardCharsets.UTF_8), 1);
            String dataRef = writeResourceByteLiteral(w, "__jnative_res_data_" + i,
                data, 0);

            entryRefs.add("%JNativeResourceEntry { i8* " + pathRef
                + ", i8* " + dataRef + ", i32 " + data.length + " }");
        }

        w.write("@jnative_builtin_resources = constant [" + entryRefs.size()
            + " x %JNativeResourceEntry] [\n");
        for (int i = 0; i < entryRefs.size(); i++) {
            if (i > 0) w.write(",\n");
            w.write("  ");
            w.write(entryRefs.get(i));
        }
        w.write("\n]\n");
        w.write("@jnative_builtin_resources_count = constant i32 " + entryRefs.size() + "\n\n");
    }

    private static final char[] HEX = "0123456789ABCDEF".toCharArray();

    /**
     * Writes {@code bytes} as a {@code constant [N x i8]} and returns a
     * {@code getelementptr} expression yielding a pointer to its first element.
     * Bytes go straight to {@code w}; no escaped copy is built in the heap.
     *
     * <p>When {@code nulTerminate} is non-zero one {@code \00} byte is appended,
     * so the C side can use {@code strlen} on the path.
     */
    private static String writeResourceByteLiteral(java.io.Writer w, String baseName,
                                                   byte[] bytes, int nulTerminate)
            throws java.io.IOException {
        int total = bytes.length + nulTerminate;
        w.write("@" + baseName + " = unnamed_addr constant [" + total + " x i8] c\"");
        for (byte b : bytes) {
            int v = b & 0xFF;
            if (v < 0x20 || v > 0x7E || v == '\\' || v == '"') {
                w.write('\\');
                w.write(HEX[v >>> 4]);
                w.write(HEX[v & 0xF]);
            } else {
                w.write(v);
            }
        }
        if (nulTerminate != 0) w.write("\\00");
        w.write("\", align 1\n");
        return "getelementptr inbounds ([" + total + " x i8], [" + total
            + " x i8]* @" + baseName + ", i32 0, i32 0)";
    }

    // =========================================================================
    //  Internal value-type for vtable slot resolution
    // =========================================================================

    private record ResolvedFn(String name, String type) {
    }

    private ResolvedFn resolveVtableEntry(String className, String sig) {
        return resolveVtableEntry(className, sig, null);
    }

    private ResolvedFn resolveVtableEntry(String className, String sig, List<Function> pendingNatives) {
        int parenIdx = sig.indexOf('(');
        if (parenIdx <= 0) return null;
        String name = sig.substring(0, parenIdx);
        String desc = sig.substring(parenIdx);

        // ---- explicit native override -------------------------------------
        // Checked before the abstract test on purpose: an override supplies the
        // implementation for a slot the bytecode alone cannot serve, so an
        // abstract declaration overridden here is still a real entry.
        String[] overrideOwner = new String[1];
        String overrideName = findOverride(className, name, desc, overrideOwner);
        if (overrideName != null) {
            if (module.getFunction(overrideName) == null) {
                throw new IllegalStateException(
                    "overrideMethod('" + overrideKey(overrideOwner[0], name, desc)
                        + "' -> '" + overrideName
                        + "') has no declaration in the module. "
                        + "Call LlvmGenerator.ensureExternalFunction(...) first.");
            }
            String[] declOwner = new String[1];
            MethodNode mn = resolver.findMethodInHierarchy(
                overrideOwner[0], name, desc, declOwner);
            if (mn == null) {
                throw new IllegalStateException(
                    "overrideMethod('" + overrideKey(className, name, desc)
                        + "') refers to an unknown method");
            }
            // The receiver is typed as the class the override was registered
            // on, not the concrete one, so every vtable that shares the
            // inherited slot emits the same function-pointer type.
            StringBuilder params = new StringBuilder();
            params.append(LlvmTypeMapper.toLlvmType(Type.reference(overrideOwner[0])));
            boolean overrideCAbi = module.getFunction(overrideName).getEntryBlock() == null;
            List<? extends Type> jnLoop12 = mn.getParameterTypes();
            for (Type pt : jnLoop12) {
                params.append(", ").append(LlvmTypeMapper.toLlvmType(overrideCAbi ? LlvmTypeMapper.toCAbiType(pt) : pt));
            }
            String ret = LlvmTypeMapper.toLlvmType(mn.getReturnType());
            return new ResolvedFn(overrideName, ret + " (" + params + ")*");
        }

        String[] foundOwner = new String[1];
        MethodNode mn = resolver.findMethodInHierarchy(className, name, desc, foundOwner);

        if (mn == null) {
            // The whole method is absent from the hierarchy. This is normal
            // for a class whose parent layout was populated from an older
            // class file, or for an interface method that no class actually
            // declares; the thunk will fire only if a call site ever lands
            // here, and the surrounding diagnostic will name the slot.
            log.warn("resolveVtableEntry: method '{}.{}{}' not found in the "
                    + "class hierarchy; vtable slot will be an unresolved thunk "
                    + "(class={})",
                className, name, desc, className);
            return null;
        }

        String owner = foundOwner[0] != null ? foundOwner[0] : className;
        String baseName = LlvmRuntime.mangleMethod(owner, name, desc);
        String nativeName = "__jnative_" + baseName;

        // ------------------------------------------------------------------
        // Module-first resolution.
        //
        // The order of the branches below is deliberate, and it is the fix
        // for an architectural gap in the previous revision.
        //
        // Abstract methods and native overrides interact through two
        // separate mechanisms:
        //
        //   * BytecodeToIr.translate() walks the reachable method set and,
        //     for every method for which a NativeOverride was discovered,
        //     calls
        //         module.registerAlias(mangleMethod(owner, name, desc),
        //                              overrideFunction)
        //     The alias is keyed by the bytecode method's own mangled name,
        //     and it resolves through Module.getFunction() to a Function
        //     whose name is the C symbol (__jnative_override_...). Such a
        //     Function has no IR entry block: it is emitted by a linked
        //     object, not by the LLVM backend.
        //
        //   * LlvmGlobalEmitter.resolveVtableEntry() looks up the slot's
        //     target by mangleMethod(owner, name, desc) and consults the
        //     module first, then the resolver's hierarchy information.
        //
        // For a concrete method the two mechanisms compose without
        // trouble: the module lookup finds either a real IR body or an
        // alias, and the resolver is only consulted when neither exists.
        //
        // For an *abstract* method the previous revision short-circuited
        // before the module lookup, on the assumption that no call site
        // can ever reach an abstract slot. That assumption is false when
        // the abstract declaration has a native override: the override
        // supplies a body, the walk registered it in the module, and the
        // only reason the slot is unresolved is that resolveVtableEntry
        // never got as far as looking for it. The concrete failure that
        // motivated the reorder:
        //
        //     java.security.cert.X509Certificate declares
        //         public abstract byte[] getEncoded() throws ...;
        //     jnative/security/cert/X509Certificate.c provides
        //         __jnative_override_java_security_cert_X509Certificate_getEncoded
        //     BytecodeToIr.translate() registers the alias
        //         fn_java_security_cert_X509Certificate_getEncoded____B
        //             -> __jnative_override_java_security_cert_X509Certificate_getEncoded
        //     and resolveVtableEntry then returns null because of the
        //     abstract check, so the vtable slot is emitted as an
        //     __jnative_vtable_missing_* thunk. The first caller to
        //     dispatch through it — sun.security.validator.SimpleValidator.<init>
        //     reached from javax.crypto.JarVerifier.<clinit> — aborts with
        //     __jnative_unresolved_slot:
        //
        //         class 'java/security/cert/X509Certificate',
        //         slot 'getEncoded()[B'
        //
        // The reorder below makes the module lookup happen first for every
        // method, abstract included. If the lookup finds a body — either a
        // real IR function or an alias to a differently-named Function —
        // the slot is populated with it. Only when the module has nothing
        // to offer does the resolver's own classification (abstract /
        // native / missing) determine what to do next.
        //
        // The alias check is expressed as `!target.getName().equals(baseName)`:
        // Module.registerAlias() stores the target under the alias key, so
        // getFunction(baseName) returns a Function whose own name is the
        // C symbol rather than baseName. A bare `declare` created by any
        // other path has the same name as its key and no entry block; that
        // case must still be treated as unresolved, because nothing
        // defines the symbol at link time.
        // ------------------------------------------------------------------
        String funcName = null;

        Function target = module.getFunction(baseName);
        if (target != null) {
            boolean hasBody = target.getEntryBlock() != null;
            boolean isAlias = !target.getName().equals(baseName);
            if (hasBody || isAlias) {
                funcName = target.getName();
            }
        }

        if (funcName == null) {
            Function nativeTarget = module.getFunction(nativeName);
            if (nativeTarget != null) {
                funcName = nativeName;
            } else if (mn.isAbstract()) {
                // Abstract slot with no override in the module. The thunk
                // is intentional: no call site can reach a concrete
                // receiver of this class, and any code path that does
                // dispatch through this slot will produce a diagnostic
                // that names the exact class and signature.
                return null;
            } else if (mn.isNative()) {
                Type retType = mn.getReturnType();
                List<Type> paramTypes = mn.getParameterTypes();

                List<Type> allParams = new ArrayList<>();
                allParams.add(Type.reference(owner));
                allParams.addAll(paramTypes);

                Function nf = new Function(nativeName, retType);
                for (int i = 0; i < allParams.size(); i++) {
                    nf.addParameter(new Parameter(allParams.get(i), i));
                }
                if (pendingNatives != null) pendingNatives.add(nf);
                else module.addFunction(nf);
                funcName = nativeName;
            } else {
                return null;
            }
        }

        String ret = LlvmTypeMapper.toLlvmType(mn.getReturnType());
        StringBuilder params = new StringBuilder();
        params.append(LlvmTypeMapper.toLlvmType(Type.reference(owner)));
        Function resolved = module.getFunction(funcName);
        boolean cAbi = resolved == null || resolved.getEntryBlock() == null;
        List<? extends Type> jnLoop13 = mn.getParameterTypes();
        for (Type pt : jnLoop13) {
            params.append(", ").append(LlvmTypeMapper.toLlvmType(cAbi ? LlvmTypeMapper.toCAbiType(pt) : pt));
        }
        return new ResolvedFn(funcName, ret + " (" + params + ")*");
    }

    private String vtableSlotEntry(String className,
                                   String ifaceOrNull,
                                   String sig,
                                   ResolvedFn fn,
                                   StringBuilder sb,
                                   Set<String> emittedThunks) {
        if (fn != null) {
            return "i8* bitcast (" + fn.type + " @" + fn.name + " to i8*)";
        }

        String slotId = LlvmTypeMapper.sanitizeIdentifier(className)
            + (ifaceOrNull == null
            ? ""
            : "_" + LlvmTypeMapper.sanitizeIdentifier(ifaceOrNull))
            + "_" + LlvmTypeMapper.sanitizeIdentifier(sig);

        String thunkName = "__jnative_vtable_missing_" + slotId;

        if (!emittedThunks.add(thunkName)) {
            return "i8* bitcast (i8* (...)* @" + thunkName + " to i8*)";
        }

        String message;
        if (ifaceOrNull == null) {
            message = "class '" + className + "', slot '" + sig + "'";
        } else {
            message = "interface '" + ifaceOrNull
                + "' implemented by '" + className
                + "', slot '" + sig + "'";
        }

        String msgRef = ensureStringConstantPtr(sb, message);

        sb.append("define i8* @").append(thunkName).append("(...) {\n")
            .append("entry:\n")
            .append("  call void @__jnative_unresolved_slot(i8* ")
            .append(msgRef).append(")\n")
            .append("  unreachable\n")
            .append("}\n");

        return "i8* bitcast (i8* (...)* @" + thunkName + " to i8*)";
    }

    // Filled on the emission thread before the parallel function emitters start.
    // Reuse actual slot resolution, including inherited methods and overrides.
    private final Map<Instruction, ResolvedFn> guardedTargets = new java.util.IdentityHashMap<>();

    String guardedTarget(Instruction inst, String signature) {
        return directTarget(guardedTargets.get(inst), signature);
    }

    private String directTarget(ResolvedFn fn, String signature) {
        if (fn == null || !fn.type().equals(signature)) return null;
        Function body = module.getFunction(fn.name());
        return body != null && body.getEntryBlock() != null && fn.name().equals(body.getName())
                ? "@" + fn.name() : null;
    }

    private record PolymorphicTarget(String receiver, ResolvedFn fn) {}
    private final Map<Instruction, List<PolymorphicTarget>> polymorphicTargets = new java.util.IdentityHashMap<>();

    List<LambdaTarget> polymorphicTargets(Instruction inst, String signature) {
        List<LambdaTarget> out = new ArrayList<>();
        for (PolymorphicTarget target : polymorphicTargets.getOrDefault(inst, List.of())) {
            String fn = directTarget(target.fn(), signature);
            String table = getVtableName(target.receiver());
            if (fn != null && table != null) out.add(new LambdaTarget(table, fn));
        }
        return out;
    }

    private ResolvedFn resolveReceiverSlot(Instruction inst, String owner, String sig, ClassVtableResolution actual) {
        if (inst.getOpcode() == Opcode.INTERFACE_CALL) {
            for (var table : actual.itables()) {
                if (!table.iface().equals(owner)) continue;
                Integer slot = table.layout().slotBySignature.get(sig);
                return slot == null ? null : table.fns()[slot];
            }
        } else if (inst.getOpcode() == Opcode.VIRTUAL_CALL) {
            VtableLayout declared = classLayouts.get(owner);
            Integer slot = declared == null ? null : declared.slotBySignature.get(sig);
            if (slot != null && slot.equals(actual.layout().slotBySignature.get(sig))) return actual.vtable()[slot];
        }
        return null;
    }

    private List<String> fewImplementers(String owner, Set<String> concrete, Set<String> lambdaInterfaces) {
        if (lambdaInterfaces.contains(owner)) return List.of();
        List<String> found = new ArrayList<>();
        for (String sub : resolver.getSubclasses(owner)) {
            ClassNode node = resolver.getClassNode(sub);
            if (node == null || !concrete.contains(sub)
                    || java.lang.reflect.Modifier.isAbstract(node.getAccess())) continue;
            if (found.size() == Instruction.MAX_RECEIVER_HINTS) return List.of();
            found.add(sub);
        }
        Collections.sort(found);
        return found;
    }

    private void indexGuardedTargets(List<ClassNode> classes, List<ClassVtableResolution> resolutions) {
        Map<String, ClassVtableResolution> byClass = new HashMap<>();
        for (int i = 0; i < classes.size(); i++) byClass.put(classes.get(i).getName(), resolutions.get(i));
        Set<String> lambdaInterfaces = new HashSet<>();
        for (LambdaInfo info : lambdaRegistry.values()) {
            lambdaInterfaces.add(info.samInterface);
            if (info.superInterfaces != null) lambdaInterfaces.addAll(info.superInterfaces);
        }
        Map<String, List<String>> implementers = new HashMap<>();
        for (Function function : module.getFunctions()) {
            for (var block : function.getBlocks()) {
                for (Instruction inst : block.getInstructions()) {
                    String receiver = inst.getReceiverHint();
                    String exact = inst.getExactCallee();
                    if (exact != null) receiver = exact.substring(0, exact.lastIndexOf('.'));
                    if (receiver == null && inst.getReceiverHints().isEmpty()
                            && (inst.getOpcode() != Opcode.INTERFACE_CALL || inst.isPolymorphicSignature())) continue;
                    String callee = LlvmUtil.extractCalleeName(inst);
                    if (callee == null) continue;
                    int dot = callee.lastIndexOf('.');
                    if (dot < 1) continue;
                    String owner = callee.substring(0, dot), sig = callee.substring(dot + 1);
                    if (receiver == null) {
                        List<String> receivers = inst.getReceiverHints();
                        if (receivers.isEmpty()) receivers = implementers.computeIfAbsent(owner,
                                o -> fewImplementers(o, byClass.keySet(), lambdaInterfaces));
                        List<PolymorphicTarget> targets = new ArrayList<>();
                        for (String candidate : receivers) {
                            var table = byClass.get(candidate);
                            ResolvedFn fn = table == null ? null : resolveReceiverSlot(inst, owner, sig, table);
                            if (fn != null) targets.add(new PolymorphicTarget(candidate, fn));
                        }
                        if (!targets.isEmpty()) {
                            polymorphicTargets.put(inst, targets);
                            continue;
                        }
                        if (inst.getOpcode() != Opcode.INTERFACE_CALL) continue;
                    }
                    // A prediction only selects a guard. The original interface lookup handles misses.
                    if (receiver == null) {
                        receiver = switch (owner) {
                            case "java/util/List", "java/util/Collection", "java/lang/Iterable" -> "java/util/ArrayList";
                            case "java/util/Iterator" -> "java/util/ArrayList$Itr";
                            case "java/util/Map" -> "java/util/HashMap";
                            case "java/util/Set" -> "java/util/HashSet";
                            case "java/util/concurrent/ConcurrentMap" -> "java/util/concurrent/ConcurrentHashMap";
                            case "java/lang/CharSequence" -> "java/lang/String";
                            default -> null;
                        };
                        if (receiver == null || !byClass.containsKey(receiver)) continue;
                        inst.setReceiverHint(receiver);
                    }
                    var actual = byClass.get(receiver);
                    if (actual == null) continue;
                    ResolvedFn fn = resolveReceiverSlot(inst, owner, sig, actual);
                    if (fn != null) guardedTargets.put(inst, fn);
                }
            }
        }
    }

    private String generateVtables() {
        prepareLayouts();
        StringBuilder sb = new StringBuilder();
        Set<String> emittedThunks = new HashSet<>();
        sb.append("\n; ----- Vtables (hierarchy-local slots) -----\n");

        List<ClassNode> allClasses = new ArrayList<>(resolver.getClassMap().values());
        allClasses.sort(Comparator.comparing(ClassNode::getName));

        for (String iface : interfaceLayouts.keySet()) {
            String vtableName = "@vtable_" + LlvmTypeMapper.sanitizeIdentifier(iface);
            vtableNames.put(iface, vtableName);
            String ifaceNameRef = ensureStringConstantPtr(sb, iface);
            sb.append(vtableName)
                .append(" = global %JNativeVTable { i8** null, %JNativeIfaceMap* null, i8* ")
                .append(ifaceNameRef).append(", i8* null, i64 0, i8*** null }, align 16\n");
        }

        List<ClassNode> concreteClasses = new ArrayList<>();
        for (ClassNode cls : allClasses) {
            if (cls.isExternal() || cls.isInterface()) continue;
            concreteClasses.add(cls);
            getOrBuildClassLayout(cls.getName());
        }
        buildOverrideIndex();
        List<ClassVtableResolution> resolutions =
            LlvmUtil.parallelMapOrdered(concreteClasses, scheduler, this::resolveClassVtables);
        for (ClassVtableResolution r : resolutions) {
            for (Function nf : r.vtableNatives()) module.addFunction(nf);
        }
        for (ClassVtableResolution r : resolutions) {
            for (Function nf : r.itableNatives()) module.addFunction(nf);
        }
        assignInterfaceColumns(resolutions);

        for (int ci = 0; ci < concreteClasses.size(); ci++) {
            ClassNode cls = concreteClasses.get(ci);
            ClassVtableResolution resolution = resolutions.get(ci);

            String className = cls.getName();
            VtableLayout layout = resolution.layout();
            int length = Math.max(layout.slots.size(), 1);

            List<String> entries = new ArrayList<>(length);
            for (int i = 0; i < length; i++) entries.add("i8* null");

            for (int i = 0; i < layout.slots.size(); i++) {
                String sig = layout.slots.get(i);
                ResolvedFn fn = resolution.vtable()[i];
                entries.set(i, vtableSlotEntry(className, null, sig, fn, sb, emittedThunks));
            }
            receivers.table(className, null, entries);

            String methodsName = "@vtable_methods_" + LlvmTypeMapper.sanitizeIdentifier(className);
            sb.append(methodsName).append(" = constant [")
                .append(length).append(" x i8*] [");
            for (int i = 0; i < length; i++) {
                if (i > 0) sb.append(", ");
                sb.append(entries.get(i));
            }
            sb.append("]\n");

            vtableLengths.put(className, length);
        }

        for (int ci = 0; ci < concreteClasses.size(); ci++) {
            ClassNode cls = concreteClasses.get(ci);
            String className = cls.getName();

            Map<String, String> itableNames = new LinkedHashMap<>();
            Map<String, Integer> itableLens = new LinkedHashMap<>();
            Map<String, Integer> itableIds = new LinkedHashMap<>();

            for (ItableResolution itable : resolutions.get(ci).itables()) {
                String iface = itable.iface();
                Integer ifaceId = itable.ifaceId();

                VtableLayout ifaceLayout = itable.layout();
                int len = Math.max(ifaceLayout.slots.size(), 1);

                List<String> entries = new ArrayList<>(len);
                for (int i = 0; i < len; i++) entries.add("i8* null");

                for (int i = 0; i < ifaceLayout.slots.size(); i++) {
                    String sig = ifaceLayout.slots.get(i);
                    ResolvedFn fn = itable.fns()[i];
                    entries.set(i, vtableSlotEntry(className, iface, sig, fn, sb, emittedThunks));
                }
                receivers.table(className, iface, entries);

                String itableName = "@itable_"
                    + LlvmTypeMapper.sanitizeIdentifier(className) + "_"
                    + LlvmTypeMapper.sanitizeIdentifier(iface);
                sb.append(itableName).append(" = constant [")
                    .append(len).append(" x i8*] [");
                for (int i = 0; i < len; i++) {
                    if (i > 0) sb.append(", ");
                    sb.append(entries.get(i));
                }
                sb.append("]\n");

                itableNames.put(iface, itableName);
                itableLens.put(iface, len);
                itableIds.put(iface, ifaceId);
            }

            List<String> sortedIfaces = new ArrayList<>(itableIds.keySet());
            sortedIfaces.sort(Comparator.comparingInt(itableIds::get));

            String ifacemapName = "@ifacemap_" + LlvmTypeMapper.sanitizeIdentifier(className);

            if (!sortedIfaces.isEmpty()) {
                String entriesArrayName = "@ifacemap_entries_"
                    + LlvmTypeMapper.sanitizeIdentifier(className);
                sb.append(entriesArrayName).append(" = constant [")
                    .append(sortedIfaces.size()).append(" x %JNativeIfaceMapEntry] [");
                for (int i = 0; i < sortedIfaces.size(); i++) {
                    if (i > 0) sb.append(", ");
                    String iface = sortedIfaces.get(i);
                    sb.append("%JNativeIfaceMapEntry { i32 ").append(itableIds.get(iface))
                        .append(", i8** bitcast ([").append(itableLens.get(iface))
                        .append(" x i8*]* ").append(itableNames.get(iface))
                        .append(" to i8**) }");
                }
                sb.append("]\n");

                sb.append(ifacemapName).append(" = constant %JNativeIfaceMap { i32 ")
                    .append(sortedIfaces.size()).append(", %JNativeIfaceMapEntry* ")
                    .append(entriesArrayName).append(" }\n");
            } else {
                sb.append(ifacemapName)
                    .append(" = constant %JNativeIfaceMap { i32 0, %JNativeIfaceMapEntry* null }\n");
            }

            int methodLen = vtableLengths.getOrDefault(className, 1);
            String methodsName = "@vtable_methods_" + LlvmTypeMapper.sanitizeIdentifier(className);

            String vtableName = "@vtable_" + LlvmTypeMapper.sanitizeIdentifier(className);
            String classNameRef = ensureStringConstantPtr(sb, className);
            String columns = emitInterfaceColumns(sb, className, sortedIfaces,
                    sortedIfaces.stream().map(itableNames::get).toList(),
                    sortedIfaces.stream().map(itableLens::get).toList());
            sb.append(vtableName).append(" = global %JNativeVTable {\n")
                .append("  i8** bitcast ([").append(methodLen).append(" x i8*]* ")
                .append(methodsName).append(" to i8**),\n")
                .append("  %JNativeIfaceMap* ").append(ifacemapName).append(",\n")
                .append("  i8* ").append(classNameRef).append(",\n")
                .append("  i8* null,\n")
                .append("  i64 ").append(-typeIds().getOrDefault(className, 0)).append(",\n")
                .append("  i8*** ").append(columns).append("\n")
                .append("}, align 16\n");

            vtableNames.put(className, vtableName);
        }

        indexGuardedTargets(concreteClasses, resolutions);
        receivers.index(module);
        // Lambda vtables can refer to the same unresolved Object slots as class vtables.
        emitLambdaVtables(sb, emittedThunks);
        return sb.toString();
    }

    private record ItableResolution(String iface, Integer ifaceId, VtableLayout layout, ResolvedFn[] fns) {
    }

    private record ClassVtableResolution(VtableLayout layout, ResolvedFn[] vtable,
                                         List<ItableResolution> itables,
                                         List<Function> vtableNatives,
                                         List<Function> itableNatives) {
    }

    private ClassVtableResolution resolveClassVtables(ClassNode cls) {
        String className = cls.getName();
        VtableLayout layout = getOrBuildClassLayout(className);
        List<Function> vtableNatives = new ArrayList<>();
        ResolvedFn[] vtable = new ResolvedFn[layout.slots.size()];
        for (int i = 0; i < vtable.length; i++) {
            vtable[i] = resolveVtableEntry(className, layout.slots.get(i), vtableNatives);
        }

        List<Function> itableNatives = new ArrayList<>();
        List<ItableResolution> itables = new ArrayList<>();
        for (String iface : collectAllInterfaces(cls)) {
            Integer ifaceId = interfaceIds.get(iface);
            if (ifaceId == null) continue;
            VtableLayout ifaceLayout = getOrBuildInterfaceLayout(iface);
            ResolvedFn[] fns = new ResolvedFn[ifaceLayout.slots.size()];
            for (int i = 0; i < fns.length; i++) {
                fns[i] = resolveVtableEntry(className, ifaceLayout.slots.get(i), itableNatives);
            }
            itables.add(new ItableResolution(iface, ifaceId, ifaceLayout, fns));
        }
        return new ClassVtableResolution(layout, vtable, itables, vtableNatives, itableNatives);
    }

    private Set<String> collectAllInterfaces(ClassNode cls) {
        Set<String> result = new LinkedHashSet<>();
        if (cls != null) collectAllInterfacesRec(cls, result);
        return result;
    }

    private void collectAllInterfacesRec(ClassNode cls, Set<String> out) {
        if (cls == null) return;
        List<? extends String> jnLoop18 = cls.getInterfaces();
        for (String i : jnLoop18) {
            if (out.add(i)) {
                ClassNode in = resolver.getClassNode(i);
                if (in != null) collectAllInterfacesRec(in, out);
            }
        }
        String superName = cls.getSuperName();
        if (superName != null && !superName.equals(cls.getName())) {
            ClassNode sn = resolver.getClassNode(superName);
            if (sn != null) collectAllInterfacesRec(sn, out);
        }
    }

    // =========================================================================
    //  Lambdas
    // =========================================================================

    public String registerLambdaStruct(String lambdaId, List<Type> capturedTypes) {
        String structName = "%struct.lambda_" + lambdaId;
        if (extraStructs.containsKey(structName)) return structName;

        String fields = objectStructBody(capturedTypes);

        extraStructs.putIfAbsent(structName, structName + " = type " + fields);
        return structName;
    }

    /**
     * Registers a lambda class with the emitter and precomputes the
     * interface closure it participates in.
     *
     * <p>The closure is the set of every interface a lambda instance is
     * assignable to: the SAM interface itself plus every interface reachable
     * from it through transitive {@code extends} edges. Two separate
     * emission paths consume this set, and both need it to be complete:</p>
     *
     * <ul>
     *   <li>{@link #emitLambdaVtables} emits one itable per interface in the
     *       closure, so that a call site whose static receiver type is an
     *       ancestor of the SAM still resolves through
     *       {@code __jnative_lookup_itable}.</li>
     *   <li>{@link #generateTypeInfo} adds the lambda's vtable to the
     *       {@code @__type_info_*} table of every interface in the closure,
     *       so that {@code obj instanceof SomeAncestorInterface} returns
     *       {@code true} for a lambda whose SAM is a descendant.</li>
     * </ul>
     *
     * <p>The concrete failure that made this closure necessary:
     * {@code java.util.regex.Pattern.newCharProperty} dispatches on
     * {@code p instanceof Pattern$BmpCharPredicate} and takes two different
     * compilation paths. A lambda whose SAM is {@code BmpCharPredicate} is
     * also an instance of {@code Pattern$CharPredicate}, and the pattern
     * compiler routinely dispatches through the more general ancestor —
     * {@code predicate.is(ch)} in every {@code CharPredicate} call site.
     * When the closure was not computed, the lambda's ifacemap carried only
     * the SAM's id (200) and the ancestor's id (201) was absent, so
     * {@code __jnative_lookup_itable} returned {@code NULL}, the emitted
     * call landed on garbage, and every {@code \d} / {@code \s} predicate
     * evaluated to {@code false}. The first observable symptom was
     * {@code IllegalArgumentException: Error in security property.
     * Constraint unknown: denyAfter 2019-01-01} thrown from
     * {@code sun.security.util.DisabledAlgorithmConstraints$Constraints.<init>}
     * while it parsed its own {@code denyAfter\s+(\d{4})-(\d{2})-(\d{2})}
     * regex.</p>
     */
    public String registerLambdaClass(String lambdaId,
                                      String samInterface,
                                      String samSig,
                                      String adaptorName,
                                      List<Type> capturedTypes,
                                      List<String> markerInterfaces) {
        prepareLayouts();

        if (samInterface == null
            || samInterface.isEmpty()
            || samInterface.indexOf('(') >= 0
            || samInterface.indexOf(')') >= 0
            || samInterface.charAt(0) == '[') {
            throw new IllegalStateException(
                "registerLambdaClass called with an invalid SAM interface name '"
                    + samInterface + "' for lambda " + lambdaId);
        }

        ClassNode samNode = resolver.getClassNode(samInterface);
        if (samNode != null && !samNode.isExternal() && !samNode.isInterface()) {
            throw new IllegalStateException(
                "registerLambdaClass: SAM '" + samInterface
                    + "' resolves to a class, not an interface (lambdaId="
                    + lambdaId + ")");
        }

        String lambdaClassName = "__Lambda_" + lambdaId;
        if (lambdaRegistry.containsKey(lambdaId)) {
            return vtableNames.get(lambdaClassName);
        }

        synchronized (this) {
            if (!interfaceIds.containsKey(samInterface)) {
                interfaceIds.put(samInterface, nextInterfaceId++);
            }
            getOrBuildInterfaceLayout(samInterface);

            /*
             * Compute the transitive closure of super-interfaces of the
             * SAM. The closure is built depth-first, with the SAM itself
             * inserted first, then each {@code extends} edge in
             * declaration order. The order is stable across runs, which
             * is what makes the emitted IR deterministic.
             */
            LinkedHashSet<String> superIfaces = new LinkedHashSet<>();
            collectLambdaSuperInterfaces(samInterface, superIfaces);
            if (markerInterfaces != null) {
                for (String marker : markerInterfaces) {
                    ClassNode markerNode = resolver.getClassNode(marker);
                    if (markerNode == null || !markerNode.isInterface()) continue;
                    collectLambdaSuperInterfaces(marker, superIfaces);
                }
            }
            List<String> superIfacesList = new ArrayList<>(superIfaces);

            /*
             * Every interface in the closure needs a global id. In the
             * common case prepareLayouts() already assigned one because
             * the interface is reachable from some concrete class; the
             * check here closes the corner case where the SAM is only
             * mentioned through a lambda and nothing else in the image
             * references its ancestors.
             */
            for (String iface : superIfacesList) {
                if (!interfaceIds.containsKey(iface)) {
                    interfaceIds.put(iface, nextInterfaceId++);
                }
                getOrBuildInterfaceLayout(iface);
            }

            registerLambdaStruct(lambdaId, capturedTypes);

            LambdaInfo info = new LambdaInfo();
            info.lambdaId = lambdaId;
            info.lambdaClassName = lambdaClassName;
            info.samInterface = samInterface;
            info.samSig = samSig;
            info.adaptorName = adaptorName;
            info.superInterfaces = superIfacesList;
            info.capturedTypes = (capturedTypes != null)
                ? List.copyOf(capturedTypes)
                : List.of();
            lambdaRegistry.put(lambdaId, info);

            String vtableName = "@vtable_" + LlvmTypeMapper.sanitizeIdentifier(lambdaClassName);
            vtableNames.put(lambdaClassName, vtableName);
            return vtableName;
        }
    }

    /**
     * Populates {@code out} with the transitive closure of super-interfaces
     * of {@code ifaceName}, starting with {@code ifaceName} itself.
     *
     * <p>The walk follows only {@code extends} edges in the interface
     * hierarchy. {@code java/lang/Object} is never reached, because
     * {@link ClassNode#getInterfaces()} of an interface lists only its
     * declared super-interfaces, and Object is a class, not an interface.</p>
     *
     * <p>Cycles in the interface hierarchy are forbidden by the JVM, but the
     * {@code out} set is used as a visited-set anyway: a diamond-shaped
     * hierarchy (which is legal) would otherwise be visited exponentially
     * many times.</p>
     */
    private void collectLambdaSuperInterfaces(String ifaceName, Set<String> out) {
        if (ifaceName == null || ifaceName.isEmpty()) return;
        if (!out.add(ifaceName)) return;

        ClassNode cn = resolver.getClassNode(ifaceName);
        if (cn == null) return;
        List<? extends String> jnLoop22 = cn.getInterfaces();
        for (String parent : jnLoop22) {
            collectLambdaSuperInterfaces(parent, out);
        }
    }

    private void emitLambdaVtables(StringBuilder sb, Set<String> emittedThunks) {
        sb.append("\n; ----- Lambda vtables -----\n");

        VtableLayout objectLayout = getOrBuildClassLayout("java/lang/Object");
        int methodLen = Math.max(objectLayout.slots.size(), 1);

        for (LambdaInfo info : lambdaRegistry.values()) {
            String lambdaClassName = info.lambdaClassName;
            String samInterface = info.samInterface;

            List<String> methodEntries = new ArrayList<>(methodLen);
            for (int i = 0; i < methodLen; i++) methodEntries.add("i8* null");
            for (int i = 0; i < objectLayout.slots.size(); i++) {
                String sig = objectLayout.slots.get(i);
                ResolvedFn fn = resolveVtableEntry("java/lang/Object", sig);
                methodEntries.set(i, vtableSlotEntry("java/lang/Object", null, sig, fn, sb, emittedThunks));
            }
            receivers.table(lambdaClassName, null, methodEntries);

            String methodsName = "@vtable_methods_"
                    + LlvmTypeMapper.sanitizeIdentifier(lambdaClassName);
            sb.append(methodsName).append(" = constant [")
                    .append(methodLen).append(" x i8*] [");
            for (int i = 0; i < methodLen; i++) {
                if (i > 0) sb.append(", ");
                sb.append(methodEntries.get(i));
            }
            sb.append("]\n");

            /*
             * One itable per interface in the closure, not just the SAM.
             *
             * This is essential: code in the JDK routinely calls a SAM
             * method through an ancestor interface rather than through the
             * declared SAM type. In java.util.regex, `predicate.is(ch)` is
             * compiled as an INTERFACE_CALL on Pattern$CharPredicate, not
             * on Pattern$BmpCharPredicate, even though the lambda's
             * declared SAM is BmpCharPredicate. When the itable for
             * CharPredicate was missing, __jnative_lookup_itable returned
             * NULL for the call, the emitted code dereferenced a garbage
             * function pointer, and every \d / \s predicate evaluated to
             * false — which in turn made
             * DisabledAlgorithmConstraints$Constraints.<init> reject its
             * own `denyAfter\s+(\d{4})-(\d{2})-(\d{2})` regex with
             * "Constraint unknown: denyAfter 2019-01-01".
             *
             * Every non-SAM slot is resolved through resolveVtableEntry()
             * rather than being filled with an unresolved thunk. The
             * lookup starts at the SAM interface — the most-derived
             * interface in the closure — so findMethodInHierarchy walks
             * the whole chain from there and returns the maximally-
             * specific default, matching what the JVM's own resolution
             * would pick. For a lambda whose SAM is BmpCharPredicate (which
             * extends CharPredicate), a dispatch through
             * CharPredicate.union(CharPredicate) therefore lands on
             * BmpCharPredicate's own override of that method, not on
             * CharPredicate's base default — which is exactly the semantics
             * of default-method resolution in JVMS §5.4.3.3.
             *
             * Only if both lookups fail (no body was ever translated into
             * the module for this slot) does the emitter fall back to the
             * diagnostic thunk, which fires only if a call site ever
             * actually lands on the slot at run time.
             *
             * The SAM slot itself is skipped in the loop and filled in with
             * the adaptor afterwards. That keeps the slot bound to the
             * lambda's own body rather than to any inherited default, and
             * it avoids emitting an unreachable thunk that would have been
             * immediately overwritten.
             */
            if (info.superInterfaces == null || info.superInterfaces.isEmpty()) {
                throw new IllegalStateException(
                        "Lambda '" + info.lambdaId + "' has an empty "
                                + "super-interface closure; registerLambdaClass "
                                + "must never produce this state");
            }

            List<String>  ifaceNames  = new ArrayList<>(info.superInterfaces);
            List<Integer> ifaceIds    = new ArrayList<>(ifaceNames.size());
            List<String>  itableNames = new ArrayList<>(ifaceNames.size());
            List<Integer> itableLens  = new ArrayList<>(ifaceNames.size());

            for (String iface : ifaceNames) {
                Integer ifaceId = interfaceIds.get(iface);
                if (ifaceId == null) {
                    throw new IllegalStateException(
                            "Lambda '" + info.lambdaId + "' super-interface '"
                                    + iface + "' has no global interface id; "
                                    + "registerLambdaClass's closure pass missed it");
                }

                VtableLayout ifaceLayout = getOrBuildInterfaceLayout(iface);
                int len = Math.max(ifaceLayout.slots.size(), 1);

                /*
                 * Locate the SAM method inside this interface's own layout.
                 * For the SAM interface itself this is the abstract method
                 * the lambda implements; for an ancestor the slot exists
                 * only when the ancestor also declares (or inherits) the
                 * same signature — otherwise the ancestor simply has no
                 * entry for it and the adaptor is not placed here.
                 */
                Integer slotObj = ifaceLayout.slotBySignature.get(info.samSig);
                int adaptorSlot = (slotObj != null) ? slotObj : -1;

                List<String> entries = new ArrayList<>(len);
                for (int i = 0; i < len; i++) {
                    // SAM slot: filled in below with the adaptor. Leaving
                    // it out of the resolution loop avoids emitting an
                    // unused thunk for the slot that the adaptor is about
                    // to overwrite.
                    if (i == adaptorSlot) {
                        entries.add(null);
                        continue;
                    }

                    String sig = i < ifaceLayout.slots.size()
                            ? ifaceLayout.slots.get(i)
                            : "<unknown>";

                    ResolvedFn fn = null;
                    if (!"<unknown>".equals(sig)) {
                        // First try the SAM interface — the most-derived
                        // interface of the closure — so that the
                        // maximally-specific default wins, matching the
                        // JVM's own resolution rule.
                        fn = resolveVtableEntry(samInterface, sig);

                        // Fall back to the interface whose itable we are
                        // currently emitting.  With a correctly built
                        // closure this should never be necessary (the SAM
                        // hierarchy reaches every ancestor interface), but
                        // the second lookup costs nothing and makes the
                        // emitter robust against a closure that was built
                        // from an incomplete class map.
                        if (fn == null) {
                            fn = resolveVtableEntry(iface, sig);
                        }
                    }

                    entries.add(vtableSlotEntry(lambdaClassName, iface, sig, fn, sb, emittedThunks));
                }

                // Bind the SAM slot to the lambda's own adaptor. The
                // adaptor's calling convention is the generic
                // `i8* (i8*, ...) *` shape, which the emitter's
                // INTERFACE_CALL path is prepared to accept (it bitcasts
                // the slot back to the concrete function-pointer type
                // derived from the callee signature before invoking).
                if (adaptorSlot >= 0) {
                    entries.set(adaptorSlot,
                            "i8* bitcast (i8* (i8*, ...)* @" + info.adaptorName
                                    + " to i8*)");
                }
                receivers.table(lambdaClassName, iface, entries);

                String itableName = "@itable_"
                        + LlvmTypeMapper.sanitizeIdentifier(lambdaClassName) + "_"
                        + LlvmTypeMapper.sanitizeIdentifier(iface);
                sb.append(itableName).append(" = constant [")
                        .append(len).append(" x i8*] [");
                for (int i = 0; i < len; i++) {
                    if (i > 0) sb.append(", ");
                    sb.append(entries.get(i));
                }
                sb.append("]\n");

                ifaceIds.add(ifaceId);
                itableNames.add(itableName);
                itableLens.add(len);
            }

            String ifacemapEntriesName = "@ifacemap_entries_"
                    + LlvmTypeMapper.sanitizeIdentifier(lambdaClassName);
            String ifacemapName = "@ifacemap_"
                    + LlvmTypeMapper.sanitizeIdentifier(lambdaClassName);

            sb.append(ifacemapEntriesName)
                    .append(" = constant [")
                    .append(ifaceNames.size())
                    .append(" x %JNativeIfaceMapEntry] [");
            for (int i = 0; i < ifaceNames.size(); i++) {
                if (i > 0) sb.append(", ");
                sb.append("%JNativeIfaceMapEntry { i32 ").append(ifaceIds.get(i))
                        .append(", i8** bitcast ([").append(itableLens.get(i))
                        .append(" x i8*]* ").append(itableNames.get(i))
                        .append(" to i8**) }");
            }
            sb.append("]\n");

            sb.append(ifacemapName)
                    .append(" = constant %JNativeIfaceMap { i32 ")
                    .append(ifaceNames.size())
                    .append(", %JNativeIfaceMapEntry* ")
                    .append(ifacemapEntriesName).append(" }\n");

            String vtableName = vtableNames.get(lambdaClassName);
            String lambdaNameRef = ensureStringConstantPtr(sb, lambdaClassName);
            String columns = emitInterfaceColumns(sb, lambdaClassName, ifaceNames, itableNames, itableLens);
            sb.append(vtableName).append(" = global %JNativeVTable {\n")
                    .append("  i8** bitcast ([").append(methodLen).append(" x i8*]* ")
                    .append(methodsName).append(" to i8**),\n")
                    .append("  %JNativeIfaceMap* ").append(ifacemapName).append(",\n")
                    .append("  i8* ").append(lambdaNameRef).append(",\n")
                    .append("  i8* null,\n")
                    .append("  i64 ").append(-typeIds().getOrDefault(lambdaClassName, 0)).append(",\n")
                    .append("  i8*** ").append(columns).append("\n")
                    .append("}, align 16\n");

            vtableLengths.put(lambdaClassName, methodLen);
        }
    }

    // =========================================================================
    //  Structs
    // =========================================================================

    private String generateStructs() {
        Set<String> newClassNames = new HashSet<>();
        List<? extends Function> jnLoop25 = module.getFunctions();
        for (Function func : jnLoop25) {
            for (BasicBlock block : func.getBlocks()) {
                for (Instruction inst : block.getInstructions()) {
                    if (inst.getOpcode() == Opcode.NEW && !inst.getOperands().isEmpty()) {
                        Value v = inst.getOperands().getFirst();
                        if (v instanceof Constant c && c.getType().isReference()) {
                            newClassNames.add(c.getValue().toString());
                        }
                    }
                }
            }
        }

        StringBuilder sb = new StringBuilder();

        String objStruct = LlvmTypeMapper.toLlvmStruct("java/lang/Object");
        ClassNode objNode = resolver.getClassNode("java/lang/Object");
        if (!structNames.containsKey("java/lang/Object")) {
            List<Type> objTypes = objNode != null && !objNode.isExternal()
                ? fieldTypesOf(collectInstanceFields(objNode)) : List.of();
            sb.append(objStruct).append(" = type ").append(objectStructBody(objTypes)).append("\n");
            structNames.put("java/lang/Object", objStruct);
        }

        List<ClassNode> allClasses = new ArrayList<>(resolver.getClassMap().values());
        allClasses.sort(Comparator.comparing(ClassNode::getName));
        for (ClassNode cls : allClasses) {
            if (cls.isExternal()) continue;
            if (structNames.containsKey(cls.getName())) continue;

            String structName = LlvmTypeMapper.toLlvmStruct(cls.getName());
            sb.append(structName).append(" = type ")
                .append(objectStructBody(fieldTypesOf(collectInstanceFields(cls)))).append("\n");
            structNames.put(cls.getName(), structName);
        }

        for (String className : newClassNames) {
            if (!structNames.containsKey(className)) {
                String structName = LlvmTypeMapper.toLlvmStruct(className);
                sb.append(structName).append(" = type ").append(objectStructBody(List.of())).append("\n");
                structNames.put(className, structName);
            }
        }

        sb.append("\n");
        return sb.toString();
    }

    private List<FieldNode> collectInstanceFields(ClassNode cls) {
        List<FieldNode> result = collectDeclaredInstanceFields(cls);
        RefCountPlan plan = module.getRefCountPlan();
        if (plan != null && hasArbSlot(plan, cls.getName())) result.add(arbField(cls.getName()));
        return result;
    }

    private List<FieldNode> collectDeclaredInstanceFields(ClassNode cls) {
        List<FieldNode> result = new ArrayList<>();
        if (cls.getSuperName() != null && !cls.getSuperName().equals("java/lang/Object")) {
            ClassNode superNode = resolver.getClassNode(cls.getSuperName());
            if (superNode != null && !superNode.isExternal()) {
                result.addAll(collectDeclaredInstanceFields(superNode));
            } else {
                result.addAll(phantomFields().getOrDefault(cls.getSuperName(), List.of()));
            }
        }
        List<? extends FieldNode> jnLoop29 = cls.getFields();
        for (FieldNode f : jnLoop29) {
            if ((f.getAccess() & Opcodes.ACC_STATIC) == 0) {
                result.add(f);
            }
        }
        return result;
    }

    private final Map<String, FieldNode> arbFields = new ConcurrentHashMap<>();

    private final Map<String, Boolean> arbSlots = new ConcurrentHashMap<>();

    private boolean hasArbSlot(RefCountPlan plan, String cls) {
        if (!plan.declaresCount(cls) || !plan.isCounted(cls)) return false;
        return arbSlots.computeIfAbsent(cls, c -> {
            if (plan.getCyclicClasses().contains(c)) return true;
            for (String sub : resolver.getSubclasses(c)) {
                if (plan.getCyclicClasses().contains(sub)) return true;
            }
            return false;
        });
    }

    private String arbSlotOwner(RefCountPlan plan, String cls) {
        Set<String> seen = new HashSet<>();
        for (String c = cls; c != null && !c.equals("java/lang/Object") && seen.add(c); ) {
            if (plan.declaresCount(c)) return hasArbSlot(plan, c) ? c : null;
            ClassNode node = resolver.getClassNode(c);
            c = node == null ? null : node.getSuperName();
        }
        return null;
    }

    private FieldNode arbField(String owner) {
        return arbFields.computeIfAbsent(owner, o -> {
            FieldNode f = FieldNode.builder()
                .name(RefCountPlan.ARB_FIELD)
                .descriptor("I")
                .type(Type.INT)
                .access(Opcodes.ACC_PRIVATE | Opcodes.ACC_SYNTHETIC)
                .owner(o)
                .build();
            phantomNodes.add(f);
            return f;
        });
    }

    private String generateRefCountTables() {
        RefCountPlan plan = module.getRefCountPlan();
        if (plan == null) return "";
        Map<String, List<String>> lines = new TreeMap<>();
        for (String cls : plan.getCountedClasses()) {
            ClassNode node = resolver.getClassNode(cls);
            if (node == null || node.isExternal()) continue;
            int offset = JNativeLayout.OBJECT_RC_OFFSET;
            String sym = "__jnative_rcoff_" + RefCountPlan.symbolName(cls);
            lines.computeIfAbsent(sym, k -> new ArrayList<>()).add("@" + sym + " = constant i32 " + offset);
        }
        for (Map.Entry<String, Set<String>> e : plan.getCountedFields().entrySet()) {
            ClassNode node = resolver.getClassNode(e.getKey());
            if (node == null || node.isExternal() || node.isInterface() || "java/lang/Class".equals(e.getKey())) continue;
            Set<Integer> offsets = new TreeSet<>();
            for (String key : e.getValue()) {
                int dot = key.lastIndexOf('.');
                ClassNode owner = resolver.getClassNode(key.substring(0, dot));
                if (owner == null || owner.isExternal()) continue;
                offsets.add(getFieldOffset(key.substring(0, dot), key.substring(dot + 1)));
            }
            if (offsets.isEmpty()) continue;
            StringBuilder arr = new StringBuilder();
            arr.append("i32 ").append(offsets.size());
            for (int off : offsets) arr.append(", i32 ").append(off);
            String sym = "__jnative_rcfields_" + RefCountPlan.symbolName(e.getKey());
            lines.computeIfAbsent(sym, k -> new ArrayList<>())
                .add("@" + sym + " = constant [" + (offsets.size() + 1) + " x i32] [" + arr + "]");
        }
        for (String desc : plan.getCountedArrayTypes()) {
            String sym = "__jnative_rcarray_" + RefCountPlan.symbolName(desc);
            lines.computeIfAbsent(sym, k -> new ArrayList<>()).add("@" + sym + " = constant i32 1");
        }
        for (String cls : plan.getCyclicClasses()) {
            ClassNode node = resolver.getClassNode(cls);
            if (node == null || node.isExternal() || !plan.isCounted(cls)) continue;
            String sym = "__jnative_arb_" + RefCountPlan.symbolName(cls);
            lines.computeIfAbsent(sym, k -> new ArrayList<>()).add("@" + sym + " = constant i32 1");
            String slotOwner = arbSlotOwner(plan, cls);
            if (slotOwner != null) {
                String slot = "__jnative_arbslot_" + RefCountPlan.symbolName(cls);
                lines.computeIfAbsent(slot, k -> new ArrayList<>())
                    .add("@" + slot + " = constant i32 " + getFieldOffset(slotOwner, RefCountPlan.ARB_FIELD));
            }
        }
        for (String desc : plan.getTrackedArrays()) {
            String sym = "__jnative_arbarray_" + RefCountPlan.symbolName(desc);
            lines.computeIfAbsent(sym, k -> new ArrayList<>()).add("@" + sym + " = constant i32 1");
        }
        if (!plan.getWeakFields().isEmpty()) {
            for (String cls : plan.getCountedClasses()) {
                ClassNode node = resolver.getClassNode(cls);
                if (node == null || node.isExternal()) continue;
                Set<Integer> offsets = new TreeSet<>();
                Set<String> seen = new HashSet<>();
                for (String c = cls; c != null && seen.add(c); ) {
                    ClassNode cn = resolver.getClassNode(c);
                    if (cn == null) break;
                    if (cn.getFields() != null) {
                        for (FieldNode f : cn.getFields()) {
                            if ((f.getAccess() & Opcodes.ACC_STATIC) != 0) continue;
                            if (plan.getWeakFields().contains(c + "." + f.getName())) offsets.add(getFieldOffset(c, f.getName()));
                        }
                    }
                    c = cn.getSuperName();
                }
                if (offsets.isEmpty()) continue;
                StringBuilder arr = new StringBuilder("i32 ").append(offsets.size());
                for (int off : offsets) arr.append(", i32 ").append(off);
                String sym = "__jnative_rcweak_" + RefCountPlan.symbolName(cls);
                lines.computeIfAbsent(sym, k -> new ArrayList<>())
                    .add("@" + sym + " = constant [" + (offsets.size() + 1) + " x i32] [" + arr + "]");
            }
        }
        if (!plan.getAcyclicFields().isEmpty()) {
            for (String cls : plan.getCyclicClasses()) {
                ClassNode node = resolver.getClassNode(cls);
                if (node == null || node.isExternal() || !plan.isCounted(cls)) continue;
                Set<String> counted = plan.getCountedFields().getOrDefault(cls, Set.of());
                Set<Integer> offsets = new TreeSet<>();
                Set<String> seen = new HashSet<>();
                for (String c = cls; c != null && seen.add(c); ) {
                    ClassNode cn = resolver.getClassNode(c);
                    if (cn == null) break;
                    if (cn.getFields() != null) {
                        for (FieldNode f : cn.getFields()) {
                            if ((f.getAccess() & Opcodes.ACC_STATIC) != 0) continue;
                            String key = c + "." + f.getName();
                            if (plan.getAcyclicFields().contains(key) && counted.contains(key)) {
                                offsets.add(getFieldOffset(c, f.getName()));
                            }
                        }
                    }
                    c = cn.getSuperName();
                }
                if (offsets.isEmpty()) continue;
                StringBuilder arr = new StringBuilder("i32 ").append(offsets.size());
                for (int off : offsets) arr.append(", i32 ").append(off);
                String sym = "__jnative_rcacyclic_" + RefCountPlan.symbolName(cls);
                lines.computeIfAbsent(sym, k -> new ArrayList<>())
                    .add("@" + sym + " = constant [" + (offsets.size() + 1) + " x i32] [" + arr + "]");
            }
        }
        StringBuilder sb = new StringBuilder("\n; ----- Reference counting tables -----\n");
        Map<String, String> indexed = new LinkedHashMap<>();
        for (List<String> defs : lines.values()) {
            if (defs.size() != 1) continue;
            String def = defs.getFirst();
            sb.append(def).append("\n");
            indexed.put(def.substring(1, def.indexOf(" = ")), constantType(def));
        }
        if (countsLambdaCaptures()) {
            for (LambdaInfo lambda : lambdaRegistry.values()) {
                String lambdaSym = RefCountPlan.symbolName(lambda.lambdaClassName);
                indexed.put("__jnative_rcoff_" + lambdaSym, "i32");
                sb.append("@__jnative_rcoff_").append(RefCountPlan.symbolName(lambda.lambdaClassName))
                    .append(" = constant i32 ").append(lambdaCountOffset(lambda.capturedTypes)).append("\n");
                int[] offsets = lambdaCaptureOffsets(lambda.capturedTypes);
                List<Integer> references = new ArrayList<>();
                for (int i = 0; i < offsets.length; i++) {
                    if ("i8*".equals(LlvmTypeMapper.toLlvmType(lambda.capturedTypes.get(i)))) {
                        references.add(offsets[i]);
                    }
                }
                if (references.isEmpty()) continue;
                if (capturesTracked(plan, lambda.capturedTypes)) {
                    indexed.put("__jnative_arb_" + lambdaSym, "i32");
                    sb.append("@__jnative_arb_").append(RefCountPlan.symbolName(lambda.lambdaClassName))
                        .append(" = constant i32 1\n");
                }
                indexed.put("__jnative_rcfields_" + lambdaSym, "[" + (references.size() + 1) + " x i32]");
                sb.append("@__jnative_rcfields_").append(RefCountPlan.symbolName(lambda.lambdaClassName))
                    .append(" = constant [").append(references.size() + 1).append(" x i32] [i32 ")
                    .append(references.size());
                for (int offset : references) sb.append(", i32 ").append(offset);
                sb.append("]\n");
            }
        }
        sb.append(refCountIndex(indexed));
        return sb.toString();
    }

    private static String constantType(String def) {
        int start = def.indexOf(" = constant ") + " = constant ".length();
        return def.charAt(start) == '[' ? def.substring(start, def.indexOf(']', start) + 1) : "i32";
    }

    static int refCountIndexHash(String name) {
        int h = 0x811C9DC5;
        for (byte b : name.getBytes(StandardCharsets.UTF_8)) {
            h ^= b & 0xff;
            h *= 0x01000193;
        }
        return h;
    }

    private static String refCountIndex(Map<String, String> symbols) {
        int size = 2;
        while (size < symbols.size() * 2) size <<= 1;
        int mask = size - 1;
        String[] names = new String[size];
        for (String name : symbols.keySet()) {
            int slot = refCountIndexHash(name) & mask;
            while (names[slot] != null) slot = (slot + 1) & mask;
            names[slot] = name;
        }
        StringBuilder sb = new StringBuilder("\n; ----- Reference counting symbol index -----\n");
        int id = 0;
        String[] entries = new String[size];
        for (int slot = 0; slot < size; slot++) {
            String name = names[slot];
            if (name == null) continue;
            int len = name.getBytes(StandardCharsets.UTF_8).length + 1;
            String str = "@.jnrcix." + id++;
            sb.append(str).append(" = private unnamed_addr constant [").append(len).append(" x i8] c\"")
                .append(name).append("\\00\"\n");
            String type = symbols.get(name);
            entries[slot] = "{ i8*, i8* } { i8* getelementptr inbounds ([" + len + " x i8], [" + len + " x i8]* "
                + str + ", i64 0, i64 0), i8* bitcast (" + type + "* @" + name + " to i8*) }";
        }
        sb.append("@__jnative_rc_index = constant [").append(size).append(" x { i8*, i8* }] [\n");
        for (int slot = 0; slot < size; slot++) {
            sb.append("  ").append(entries[slot] == null ? "{ i8*, i8* } zeroinitializer" : entries[slot])
                .append(slot + 1 < size ? ",\n" : "\n");
        }
        sb.append("]\n@__jnative_rc_index_mask = constant i64 ").append(mask).append("\n");
        return sb.toString();
    }

    private static boolean capturesTracked(RefCountPlan plan, List<Type> types) {
        if (plan.getCyclicClasses().isEmpty()) return false;
        for (Type t : types) {
            if (t == null || t.isUnknown()) return true;
            if (t.isArray()) {
                String desc = RefCountPlan.arrayDescriptorOf(t);
                if (desc != null && plan.getTrackedArrays().contains(desc)) return true;
                continue;
            }
            if (!t.isReference()) continue;
            String name = t.getClassName();
            if (name == null || plan.getTrackedSupertypes().contains(name) || plan.getCyclicClasses().contains(name)
                    || plan.getTrackedArrays().contains(name)) return true;
        }
        return false;
    }

    boolean hasCountHeader(String name) {
        RefCountPlan plan = module.getRefCountPlan();
        if (plan == null || !plan.isCounted(name)) return false;
        ClassNode node = resolver.getClassNode(name);
        return node != null && !node.isExternal();
    }

    boolean countsLambdaCaptures() {
        RefCountPlan plan = module.getRefCountPlan();
        return plan != null && !plan.getCountedClasses().isEmpty();
    }

    static int lambdaCapturesEnd(List<Type> capturedTypes) {
        int offset = OBJECT_HEADER_SIZE;
        for (Type type : capturedTypes) {
            int align = fieldAlignment(type);
            offset = (offset + align - 1) & -align;
            offset += fieldSize(type);
        }
        return offset;
    }

    static int lambdaCountOffset(List<Type> capturedTypes) {
        return JNativeLayout.OBJECT_RC_OFFSET;
    }

    static int[] lambdaCaptureOffsets(List<Type> capturedTypes) {
        int[] offsets = new int[capturedTypes.size()];
        int offset = OBJECT_HEADER_SIZE;
        for (int i = 0; i < offsets.length; i++) {
            Type type = capturedTypes.get(i);
            int align = fieldAlignment(type);
            offset = (offset + align - 1) & -align;
            offsets[i] = offset;
            offset += fieldSize(type);
        }
        return offsets;
    }

    private volatile Map<String, List<FieldNode>> phantomFields;
    private final Set<FieldNode> phantomNodes = Collections.newSetFromMap(Collections.synchronizedMap(new IdentityHashMap<>()));

    private Map<String, List<FieldNode>> phantomFields() {
        Map<String, List<FieldNode>> p = phantomFields;
        if (p != null) return p;
        synchronized (this) {
            if (phantomFields == null) phantomFields = collectPhantomFields();
            return phantomFields;
        }
    }

    private Map<String, List<FieldNode>> collectPhantomFields() {
        Map<String, Set<String>> names = new TreeMap<>();
        List<? extends Function> jnLoop30 = module.getFunctions();
        for (Function function : jnLoop30) {
            for (BasicBlock block : function.getBlocks()) {
                for (Instruction inst : block.getInstructions()) {
                    Opcode op = inst.getOpcode();
                    String owner;
                    String field;
                    if (op == Opcode.GET_FIELD || op == Opcode.PUT_FIELD) {
                        if (inst.getOperands().size() < 2
                            || !(inst.getOperands().get(1) instanceof Constant c)
                            || !c.getType().isReference()) continue;
                        String full = extractFieldName(inst);
                        int dot = full.lastIndexOf('.');
                        if (dot > 0) {
                            owner = full.substring(0, dot);
                            field = full.substring(dot + 1);
                        } else {
                            Value base = inst.getOperands().getFirst();
                            if (base == null || base.getType() == null) continue;
                            owner = LlvmUtil.extractClassName(base);
                            field = full;
                        }
                    } else if (op == Opcode.VIRTUAL_CALL) {
                        VarHandleTargetResolver.Target vh = getVarHandleTargets().resolveCallSite(inst);
                        if (vh == null || vh.kind() != VarHandleTargetResolver.Kind.INSTANCE_FIELD) continue;
                        owner = vh.owner();
                        field = vh.fieldName();
                    } else {
                        continue;
                    }
                    if (owner == null || field == null || field.isEmpty()
                        || LlvmTypeMapper.LAZY_CLINIT_FLAG_FIELD.equals(field)) continue;
                    String host = unresolvedFieldHost(owner, field);
                    if (host != null) names.computeIfAbsent(host, k -> new TreeSet<>()).add(field);
                }
            }
        }
        Map<String, List<FieldNode>> out = new HashMap<>();
        Type slotType = Type.reference("java/lang/Object");
        for (Map.Entry<String, Set<String>> e : names.entrySet()) {
            List<FieldNode> list = new ArrayList<>(e.getValue().size());
            for (String name : e.getValue()) {
                FieldNode fn = FieldNode.builder()
                    .name(name)
                    .descriptor("Ljava/lang/Object;")
                    .type(slotType)
                    .access(Opcodes.ACC_PRIVATE | Opcodes.ACC_SYNTHETIC)
                    .owner(e.getKey())
                    .build();
                list.add(fn);
                phantomNodes.add(fn);
            }
            out.put(e.getKey(), List.copyOf(list));
        }
        return out;
    }

    private String unresolvedFieldHost(String owner, String field) {
        if ("java/lang/Class".equals(owner) || "java/lang/Object".equals(owner)) return null;
        ClassNode cn = resolver.getClassNode(owner);
        if (cn == null || cn.isInterface()) return null;
        if (cn.isExternal()) return owner.startsWith("[") ? null : owner;
        Set<String> seen = new HashSet<>();
        while (seen.add(cn.getName())) {
            List<? extends FieldNode> jnLoop33 = cn.getFields();
            for (FieldNode f : jnLoop33) {
                if ((f.getAccess() & Opcodes.ACC_STATIC) == 0 && f.getName().equals(field)) return null;
            }
            String sup = cn.getSuperName();
            if (sup == null || sup.equals("java/lang/Object") || sup.equals(cn.getName())) return null;
            ClassNode next = resolver.getClassNode(sup);
            if (next == null || next.isExternal()) return sup;
            cn = next;
        }
        return null;
    }

    private int phantomFieldOffset(String className, String fieldName) {
        List<FieldNode> fields = phantomFields().get(className);
        if (fields == null) return -1;
        int offset = OBJECT_HEADER_SIZE;
        for (FieldNode f : fields) {
            int align = fieldAlignment(f.getType());
            offset = (offset + align - 1) & -align;
            if (f.getName().equals(fieldName)) return offset;
            offset += fieldSize(f.getType());
        }
        return -1;
    }

    // =========================================================================
    //  Static fields
    // =========================================================================

    private final Set<String> staticFieldStringConstants = new LinkedHashSet<>();

    private String generateStaticFields() {
        Map<String, Type> usedFieldTypes = new HashMap<>();
        Set<String> allFields = new TreeSet<>(pointsToStaticFields);
        if (reflectInfo != null) {
            allFields.addAll(reflectInfo.staticFieldKeys(resolver::getField));
        }

        List<? extends Function> jnLoop35 = module.getFunctions();
        for (Function function : jnLoop35) {
            for (BasicBlock block : function.getBlocks()) {
                for (Instruction inst : block.getInstructions()) {
                    Opcode op = inst.getOpcode();
                    if (op == Opcode.VIRTUAL_CALL) {
                        VarHandleTargetResolver.Target vh = getVarHandleTargets().resolveCallSite(inst);
                        if (vh != null && vh.kind() == VarHandleTargetResolver.Kind.STATIC_FIELD) {
                            allFields.add(vh.owner() + "." + vh.fieldName());
                        }
                        continue;
                    }
                    if (op != Opcode.GET_STATIC && op != Opcode.PUT_STATIC) continue;
                    String fullName = extractFieldName(inst);
                    if (fullName == null || fullName.isEmpty()
                        || "unknown".equals(fullName)) {
                        continue;
                    }
                    allFields.add(fullName);
                    Type usedType = op == Opcode.GET_STATIC
                        ? (inst.getResult() != null ? inst.getResult().getType() : null)
                        : (inst.getOperands().size() > 1 ? inst.getOperands().get(1).getType() : null);
                    if (usedType != null && !usedType.isUnknown()) usedFieldTypes.putIfAbsent(fullName, usedType);
                }
            }
        }

        StringBuilder sb = new StringBuilder();

        // ------------------------------------------------------------------
        // Runtime-owned globals referenced through GET_STATIC/PUT_STATIC that
        // are NOT class fields. Emit them as `external global` exactly once
        // here, in _module.ll's globalDefs block, which sits before every
        // function body that reads them.
        //
        // Why this is emitted unconditionally (not gated on `allFields`):
        //   - if a destructor body in the current module already references
        //     gv_jnative_in_shutdown, the declaration must precede the load;
        //   - if no function yet references it, the declaration is inert
        //     (zero bytes in .o, discarded by the linker);
        //   - by emitting it here, parseGlobalDecls() picks it up so that
        //     per-class .ll files can emit their own `external global` for
        //     the same symbol through LlvmGenerator.buildExterns().
        //
        // The `align 4` matches the C-side declaration
        // `volatile int gv_jnative_in_shutdown`; a mismatch would change the
        // alignment of the emitted symbol's slot in _module.o's data segment,
        // which is not what the C side allocates.
        // ------------------------------------------------------------------
        sb.append("@gv_jnative_in_shutdown = external dso_local global i32, align 4\n");

        for (String fullName : allFields) {
            // --------------------------------------------------------------
            // Runtime-owned globals that are NOT class fields.
            //
            // This check runs BEFORE any `.`-based parsing: `fullName` has no
            // separator, and `lastIndexOf('.') == -1` would make
            // `substring(0, -1)` throw StringIndexOutOfBoundsException. That
            // is exactly the crash that motivated this reordering — the
            // length-22 name in the traceback is "jnative_in_shutdown".
            //
            // The symbol is declared above and defined in jnative_runtime.c;
            // emitting it here as a class field would be a duplicate global
            // and a link-time error.
            // --------------------------------------------------------------
            if ("jnative_in_shutdown".equals(fullName)) {
                continue;
            }

            int dot = fullName.lastIndexOf('.');
            if (dot <= 0) {
                // Defensive: any other owner-less key is a producer bug.
                // Such a field cannot be addressed through getFieldOffset()
                // by any class, so a global emitted for it would be dead
                // storage. Skip rather than crash on a negative substring
                // end index.
                continue;
            }

            String owner     = fullName.substring(0, dot);
            String fieldName = fullName.substring(dot + 1);

            if (LlvmTypeMapper.LAZY_CLINIT_FLAG_FIELD.equals(fieldName)) {
                // The lazy-<clinit> completion flag: owned by
                // emitLazyClinitFlags(), not here. A second definition would
                // be a link error.
                continue;
            }

            Type fieldType = getFieldType(owner, fieldName);
            if (fieldType == null) fieldType = usedFieldTypes.getOrDefault(fullName, Type.UNKNOWN);
            String llvmType = LlvmTypeMapper.toLlvmType(fieldType);

            String init = staticFieldInitializer(owner, fieldName, fieldType, llvmType);

            String globalName = "gv_" + LlvmTypeMapper.sanitizeIdentifier(fullName);
            sb.append("@").append(globalName).append(" = global ").append(llvmType)
              .append(" ").append(init).append(", align 8\n");
            if (isFinalStaticField(owner, fieldName) && !owner.equals("java/lang/System")) {
                String holder = resolver.getField(owner, fieldName).getOwner();
                boolean checked = lazyClinitWrappers.containsKey(LlvmRuntime.mangleMethod(holder, "<clinit>", "()V"));
                finalFields.put(globalName, " \"jn-final\"=\"" + (checked ? LlvmTypeMapper.lazyClinitFlagGlobal(holder) : "") + "\"");
            }
        }
        sb.append("\n");
        return sb.toString();
    }

    private String staticFieldInitializer(String owner, String fieldName,
                                          Type fieldType, String llvmType) {
        FieldNode fn = resolver.getField(owner, fieldName);
        Object cv = (fn != null && java.lang.reflect.Modifier.isStatic(fn.getAccess()))
            ? fn.getConstantValue()
            : null;
        boolean refLike = fieldType.isReference() || fieldType.isArray()
            || fieldType.isNull() || fieldType.isUnknown();
        if (refLike) {
            if (cv instanceof String str && "i8*".equals(llvmType)) {
                staticFieldStringConstants.add(str);
                return "bitcast (%struct.java_lang_String* @"
                    + LlvmRuntime.stringObjectGlobalName(str) + " to i8*)";
            }
            return "null";
        }
        if (fieldType == Type.FLOAT || fieldType == Type.DOUBLE) {
            double d = (cv instanceof Number num) ? num.doubleValue() : 0.0;
            if (fieldType == Type.FLOAT) d = (float) d;
            return String.format("0x%016X", Double.doubleToRawLongBits(d));
        }
        long v = (cv instanceof Number num) ? num.longValue() : 0L;
        if ("i1".equals(llvmType)) return v != 0 ? "true" : "false";
        return Long.toString(v);
    }

    // =========================================================================
    //  String / type-name constants
    // =========================================================================

    private String generateTypeStringConstants() {
        List<ClassNode> classes = new ArrayList<>();
        for (ClassNode cn : resolver.getClassMap().values()) {
            if (!cn.isExternal()) classes.add(cn);
        }
        List<Set<String>> classParts = LlvmUtil.parallelMapOrdered(classes, scheduler, cn -> {
            Set<String> part = new HashSet<>();
            part.add(cn.getName());
            return part;
        });

        List<Function> functions = new ArrayList<>(module.getFunctions());
        List<Set<String>> functionParts = LlvmUtil.parallelMapOrdered(functions, scheduler, func -> {
            Set<String> part = new HashSet<>();
            String fn = func.getName();
            if (fn != null && !fn.isEmpty()) part.add(fn);
            for (BasicBlock block : func.getBlocks()) {
                for (Instruction inst : block.getInstructions()) {
                    collectStringConstantsFromInstruction(inst, part);
                }
                Terminator term = block.getTerminator();
                if (term != null) collectStringConstantsFromTerminator(term, part);
            }
            return part;
        });

        Set<String> names = new LinkedHashSet<>();
        names.add("java/lang/Object");
        for (Set<String> part : classParts) names.addAll(part);
        for (Set<String> part : functionParts) names.addAll(part);

        StringBuilder sb = new StringBuilder("\n; ----- String / type-name constants -----\n");
        List<String> sorted = new ArrayList<>(names);
        Collections.sort(sorted);
        List<String> fresh = new ArrayList<>();
        for (String name : sorted) {
            if (!emittedStringConstants.contains(name)) fresh.add(name);
        }
        List<String> rendered = LlvmUtil.parallelMapOrdered(
            fresh, scheduler, LlvmRuntime::typeStringConstant);
        for (int i = 0; i < fresh.size(); i++) {
            if (emittedStringConstants.add(fresh.get(i))) {
                sb.append(rendered.get(i));
            }
        }
        sb.append("\n");
        return sb.toString();
    }

    public void registerDeferredString(String s) {
        if (s != null && !s.isEmpty()) {
            deferredStrings.add(s);
        }
    }

    public String generateDeferredStringConstants() {
        // Snapshot the synchronized set under its own monitor, then work
        // on the copy. This is the read side of the write performed by
        // registerDeferredString() from the parallel emission phase.
        List<String> snapshot;
        synchronized (deferredStrings) {
            if (deferredStrings.isEmpty()) {
                return "";
            }
            snapshot = new ArrayList<>(deferredStrings);
        }
        Collections.sort(snapshot);

        List<String> fresh = new ArrayList<>();
        for (String s : snapshot) {
            if (!emittedStringConstants.contains(s)) fresh.add(s);
        }
        if (fresh.isEmpty()) {
            return "";
        }
        List<String> rendered = LlvmUtil.parallelMapOrdered(
            fresh, scheduler, LlvmRuntime::typeStringConstant);

        StringBuilder body = new StringBuilder();
        boolean any = false;
        for (int i = 0; i < fresh.size(); i++) {
            if (emittedStringConstants.add(fresh.get(i))) {
                body.append(rendered.get(i));
                any = true;
            }
        }
        if (!any) {
            return "";
        }

        return "\n; ----- Deferred string constants (NPE register names) -----\n"
            + body
            + "\n";
    }

    private void collectStringConstantsFromInstruction(Instruction inst, Set<String> names) {
        Opcode op = inst.getOpcode();
        for (Value v : inst.getOperands()) {
            if (v instanceof Constant c
                && c.getType().isReference()
                && c.getValue() instanceof String s) {
                names.add(s);
            }
        }
        if (op == Opcode.INVOKEDYNAMIC
            && inst.getInvokedynamicData() instanceof InvokeDynamicInfo dynInfo
            && dynInfo.bootstrapMethod() != null
            && "java/lang/invoke/StringConcatFactory".equals(dynInfo.bootstrapMethod().getOwner())
            && dynInfo.bootstrapArgs().length >= 1
            && dynInfo.bootstrapArgs()[0] instanceof String recipe) {
            StringBuilder seg = new StringBuilder();
            for (int i = 0; i < recipe.length(); i++) {
                char c = recipe.charAt(i);
                if (c == '\u0001' || c == '\u0002') {
                    if (!seg.isEmpty()) {
                        names.add(seg.toString());
                        seg.setLength(0);
                    }
                } else {
                    seg.append(c);
                }
            }
            if (!seg.isEmpty()) names.add(seg.toString());
            for (int i = 1; i < dynInfo.bootstrapArgs().length; i++) {
                Object a = dynInfo.bootstrapArgs()[i];
                if (a != null) names.add(String.valueOf(a));
            }
        }
    }

    private void addIfStringConstant(Value v, Set<String> names) {
        if (v instanceof Constant c
            && c.getType().isReference()
            && c.getValue() instanceof String s) {
            names.add(s);
        }
    }

    private void collectStringConstantsFromTerminator(Terminator term, Set<String> names) {
        if (term instanceof ReturnTerminator rt) addIfStringConstant(rt.getValue(), names);
        else if (term instanceof ThrowTerminator tt) addIfStringConstant(tt.getException(), names);
        else if (term instanceof CondBranchTerminator cbt) addIfStringConstant(cbt.getCondition(), names);
        else if (term instanceof LookupSwitchTerminator lst) addIfStringConstant(lst.getKey(), names);
        else if (term instanceof TableSwitchTerminator tst) addIfStringConstant(tst.getKey(), names);
        else if (term instanceof IndirectBranchTerminator ibt) addIfStringConstant(ibt.getTargetBlock(), names);
    }

    private Set<String> collectJavaStringLiterals() {
        Set<String> result = new LinkedHashSet<>(staticFieldStringConstants);
        List<? extends Function> jnLoop42 = module.getFunctions();
        for (Function func : jnLoop42) {
            for (BasicBlock block : func.getBlocks()) {
                for (Instruction inst : block.getInstructions()) {
                    for (Value v : inst.getOperands()) {
                        if (v instanceof Constant c
                            && c.getType().isReference()
                            && "java/lang/String".equals(c.getType().getClassName())
                            && c.getValue() instanceof String s) {
                            result.add(s);
                        }
                    }
                    if (inst.getOpcode() == Opcode.INVOKEDYNAMIC
                        && inst.getInvokedynamicData() instanceof InvokeDynamicInfo dynInfo
                        && dynInfo.bootstrapMethod() != null
                        && "java/lang/invoke/StringConcatFactory".equals(dynInfo.bootstrapMethod().getOwner())
                        && dynInfo.bootstrapArgs().length >= 1
                        && dynInfo.bootstrapArgs()[0] instanceof String recipe) {
                        StringBuilder seg = new StringBuilder();
                        for (int i = 0; i < recipe.length(); i++) {
                            char ch = recipe.charAt(i);
                            if (ch == '\u0001' || ch == '\u0002') {
                                if (!seg.isEmpty()) {
                                    result.add(seg.toString());
                                    seg.setLength(0);
                                }
                            } else {
                                seg.append(ch);
                            }
                        }
                        if (!seg.isEmpty()) result.add(seg.toString());
                        for (int i = 1; i < dynInfo.bootstrapArgs().length; i++) {
                            Object a = dynInfo.bootstrapArgs()[i];
                            if (a instanceof String s) result.add(s);
                        }
                    }
                }
                Terminator term = block.getTerminator();
                if (term != null) {
                    List<? extends Value> jnLoop43 = terminatorOperands(term);
                    for (Value v : jnLoop43) {
                        if (v instanceof Constant c
                            && c.getType().isReference()
                            && "java/lang/String".equals(c.getType().getClassName())
                            && c.getValue() instanceof String s) {
                            result.add(s);
                        }
                    }
                }
            }
        }
        result.add("");
        return result;
    }

    private static List<Value> terminatorOperands(Terminator term) {
        List<Value> out = new ArrayList<>();
        if (term instanceof ReturnTerminator rt && rt.getValue() != null) out.add(rt.getValue());
        else if (term instanceof ThrowTerminator tt && tt.getException() != null) out.add(tt.getException());
        else if (term instanceof CondBranchTerminator cbt) out.add(cbt.getCondition());
        else if (term instanceof LookupSwitchTerminator lst) out.add(lst.getKey());
        else if (term instanceof TableSwitchTerminator tst) out.add(tst.getKey());
        else if (term instanceof IndirectBranchTerminator ibt) out.add(ibt.getTargetBlock());
        return out;
    }

    /**
     * Emits every Java string literal as two globals:
     *   @strbytes_<hex> — the backing byte[] (canonical array header:
     *                     klass@0, length@8, elem_size@12, payload@16).
     *   @jstr_<hex>     — the String object (value -> @strbytes, coder
     *                     selects interpretation).
     * <p>
     * Encoding follows the compact-string contract:
     *   coder == 0: LATIN1, one byte per char (all chars <= U+00FF).
     *   coder == 1: UTF-16LE, two bytes per char (otherwise).
     * The length word is the byte count; String.length() recovers the char
     * count via `value.length >> coder`.
     * <p>
     * The previous revision encoded everything as UTF-8 with coder=0, so
     * every non-ASCII literal reported the UTF-8 byte count as its character
     * length. "\uFFFD" (3 UTF-8 bytes) triggered
     * IllegalArgumentException: Replacement too long in
     * JceSecurity.<clinit>.
     * <p>
     * The backing array is an anonymous struct because the klass word is a
     * link-time relocation to @refclass__B, not a compile-time byte
     * sequence. The prior hand-laid [N x i8] layout put the header at
     * length@0 / elem_size@4 / payload@8, so length reads landed 8 bytes
     * short of the payload's true start and String.hashCode() ran off the
     * end of .rodata.
     */
    private String generateStringLiterals() {
        StringBuilder sb = new StringBuilder();
        sb.append("\n; ----- String literal objects -----\n");
        stringLiteralPool.clear();

        String vtableName = vtableNames.get("java/lang/String");
        if (vtableName == null) {
            throw new IllegalStateException(
                    "vtable_java_lang_String must be emitted before string literals");
        }

        /*
         * Class mirror stored at offset 0 of every String's backing byte[].
         * "@refclass__B" is emitted unconditionally by
         * generateReflectionData() (the [B descriptor is one of the fixed
         * entries in the emitClasses set), so the forward reference from
         * these literal initializers is always resolvable at link time.
         * LLVM does not require definition-before-use for global symbol
         * references, and generateStringLiterals() runs before
         * generateReflectionData() in the generateGlobals() chain.
         */
        String byteArrayKlassRef = getRefClassGlobalName("[B");

        List<String> literals = new ArrayList<>(collectJavaStringLiterals());
        Collections.sort(literals);

        List<String> literalTexts = LlvmUtil.parallelMapOrdered(literals, scheduler,
            s -> stringLiteralDefinition(s, byteArrayKlassRef, vtableName));
        for (int li = 0; li < literals.size(); li++) {
            sb.append(literalTexts.get(li));
            stringLiteralPool.add("jstr_" + LlvmRuntime.stringIdSuffix(literals.get(li)));
        }

        int n = stringLiteralPool.size();
        sb.append("@__jnative_literal_pool = constant [").append(n).append(" x i8*] [");
        for (int i = 0; i < n; i++) {
            if (i > 0) sb.append(", ");
            sb.append("i8* bitcast (%struct.java_lang_String* @").append(stringLiteralPool.get(i)).append(" to i8*)");
        }
        sb.append("], align 8\n");
        sb.append("@__jnative_literal_pool_size = constant i32 ").append(n).append("\n");
        return sb.toString();
    }

    private String stringLiteralDefinition(String s, String byteArrayKlassRef, String vtableName) {
        StringBuilder sb = new StringBuilder();
        /*
         * Decide which of the two compact-string encodings the literal
         * must use.
         *
         * The decision is made per character code unit, not per code
         * point. A supplementary character (U+10000..U+10FFFF) is
         * represented in the Java String as two surrogate code units
         * in the range U+DC80..U+DFFF, both of which are greater than
         * 0xFF; a string containing one therefore lands in the UTF-16
         * branch automatically, with no separate surrogate-pair test
         * required.
         *
         * A string consisting entirely of characters in U+0000..U+00FF
         * is encoded in the compact LATIN1 form: one byte per character
         * code unit, equal to the character's low 8 bits. This is the
         * same representation java.lang.String uses internally when
         * String.COMPACT_STRINGS is true.
         *
         * Every other string is encoded as UTF-16: two bytes per
         * character code unit in the target's byte order, matching
         * StringUTF16.isBigEndian(). This is the same
         * representation java.lang.String uses internally when the
         * compact-string optimisation is not in effect.
         */
        boolean latin1 = true;
        int charCount = s.length();
        for (int i = 0; i < charCount; i++) {
            if (s.charAt(i) > 0xFF) {
                latin1 = false;
                break;
            }
        }

        byte[] bytes;
        int coder;
        int lengthField;

        if (latin1) {
            /*
             * Compact LATIN1 form. One byte per character code unit;
             * the byte value is the low 8 bits of the char, which for
             * a char <= 0xFF is the char itself.
             */
            bytes = new byte[charCount];
            for (int i = 0; i < charCount; i++) {
                bytes[i] = (byte) s.charAt(i);
            }
            coder = 0;
            lengthField = charCount;
        } else {
            /*
             * UTF-16 form. Two bytes per character code unit in the
             * target's byte order. Surrogate pairs are emitted as two
             * consecutive code units, exactly as they appear in the
             * Java String.
             *
             * The charCount used here is String.length(), i.e. the
             * number of char code units, not the number of Unicode
             * code points. That is the number of elements that
             * String.length() must report, and it is the number the
             * length word below is derived from.
             */
            bytes = new byte[charCount * 2];
            for (int i = 0; i < charCount; i++) {
                char ch = s.charAt(i);
                bytes[i * 2]     = (byte) (bigEndian ? ch >>> 8 : ch);
                bytes[i * 2 + 1] = (byte) (bigEndian ? ch : ch >>> 8);
            }
            coder = 1;
            lengthField = charCount * 2;
        }

        int len = bytes.length;

        /*
         * Escape the payload for LLVM's c"..." string-literal syntax.
         * Every byte outside printable ASCII, plus backslash, double
         * quote and the common whitespace escapes, is rendered in
         * uppercase two-digit hex. A trailing NUL byte is appended so
         * that C-side consumers can treat the payload as a C string;
         * it is C-side slack, not a Java element — the `length` field
         * below is the true Java-visible byte count, and the NUL is
         * never observed by String.length(), String.charAt() or any
         * other method of String.
         */
        StringBuilder escaped = getStringBuilder(bytes);

        String safe = LlvmRuntime.stringIdSuffix(s);
        String bytesGlobal = "strbytes_" + safe;
        String objGlobal = "jstr_" + safe;

        /*
         * The backing byte[]. Emitted as an anonymous struct so that
         * the klass word at offset 0 can be a real pointer relocation
         * rather than compile-time bytes. LLVM lays the fields out
         * naturally (i8* @0, i32 @8, i32 @12, [N x i8] @16), which is
         * exactly the canonical Java array header:
         *
         *     JAVA_ARR_KLASS_OFFSET      = 0
         *     JAVA_ARR_LENGTH_OFFSET     = 8
         *     JAVA_ARR_ELEM_SIZE_OFFSET  = 12
         *     JAVA_ARR_HDR               = 16
         *
         * `align 8` matches the natural alignment of the i8* header
         * word; the alignment does not change the field offsets but
         * does keep the pointer slot addressable as a pointer.
         *
         * The value written into the length word is `lengthField`,
         * which is the character count in the LATIN1 branch and twice
         * the character count in the UTF-16 branch. That is the value
         * String.length() derives the Java-level length from, via
         * `value.length >> coder`.
         */
        int payloadLen = len + 1;   // NUL terminator is part of the array

        String bytesType = "{ i32, i32, i32, i32, [" + payloadLen + " x i8] }";
        sb.append("@").append(bytesGlobal)
                .append(" = global ").append(bytesType).append(" {\n")
                .append("  i32 0,\n")
                .append("  i32 0,\n")
                .append("  i32 ").append(lengthField).append(",\n")
                .append("  i32 ").append(JNativeLayout.JNATIVE_ELEM_SIZE_BYTE).append(",\n")
                .append("  [").append(payloadLen).append(" x i8] c\"")
                .append(escaped).append("\"\n")
                .append("}, align 16\n");
        addRefFixup("@" + bytesGlobal, bytesType, JNativeLayout.JAVA_ARR_KLASS_OFFSET,
                "bitcast (%ReflectionClass* " + byteArrayKlassRef + " to i8*)");

        ClassNode stringNode = resolver.getClassNode("java/lang/String");
        List<FieldNode> stringFields = collectInstanceFields(stringNode);
        String stringStruct = LlvmTypeMapper.toLlvmStruct("java/lang/String");
        StringBuilder init = new StringBuilder("  i32 0,\n  i32 0");
        int offset = OBJECT_HEADER_SIZE;
        for (FieldNode f : stringFields) {
            Type ft = f.getType();
            int align = fieldAlignment(ft);
            offset = (offset + align - 1) & -align;
            String heap = LlvmTypeMapper.toHeapType(ft);
            String value;
            if ("value".equals(f.getName())) {
                value = "0";
                addRefFixup("@" + objGlobal, stringStruct, offset,
                        "bitcast (" + bytesType + "* @" + bytesGlobal + " to i8*)");
            } else if ("coder".equals(f.getName())) {
                value = String.valueOf(coder);
            } else {
                value = "i1".equals(heap) ? "false" : ("float".equals(heap) || "double".equals(heap)) ? "0.0" : "0";
            }
            init.append(",\n  ").append(heap).append(" ").append(value);
            offset += fieldSize(ft);
        }
        int size = (offset + JNativeLayout.OBJECT_ALIGN - 1) & -JNativeLayout.OBJECT_ALIGN;
        if (size > offset) init.append(",\n  [").append(size - offset).append(" x i8] zeroinitializer");
        sb.append("@").append(objGlobal)
                .append(" = global ").append(stringStruct).append(" {\n")
                .append(init)
                .append("\n}, align 16\n");
        addRefFixup("@" + objGlobal, stringStruct, JNativeLayout.OBJECT_CLASS_OFFSET,
                "bitcast (%JNativeVTable* " + vtableName + " to i8*)");
        return sb.toString();
    }

    private static StringBuilder getStringBuilder(byte[] bytes) {
        StringBuilder escaped = new StringBuilder();
        for (byte b : bytes) {
            int v = b & 0xFF;
            switch (v) {
                case '\\' -> escaped.append("\\5C");
                case '"' -> escaped.append("\\22");
                case '\n' -> escaped.append("\\0A");
                case '\r' -> escaped.append("\\0D");
                case '\t' -> escaped.append("\\09");
                default -> {
                    if (v < 0x20 || v > 0x7E) escaped.append(String.format("\\%02X", v));
                    else escaped.append((char) v);
                }
            }
        }
        escaped.append("\\00");
        return escaped;
    }

    // =========================================================================
    //  Type info
    // =========================================================================

    private String generateTypeInfo() {
        StringBuilder sb = new StringBuilder();
        sb.append("\n; ----- Type info tables -----\n");

        List<ClassNode> allClasses = new ArrayList<>(resolver.getClassMap().values());
        allClasses.sort(Comparator.comparing(ClassNode::getName));

        Map<String, Set<String>> instancesOf = new HashMap<>();
        Set<String> abstractVtables = new HashSet<>();

        // First pass: for every non-external class C (interfaces included), add C's
        // own vtable to instancesOf[S] for every S in C's supertype closure. This
        // includes C itself — see collectSuperclasses(), which always adds cls.getName()
        // to the accumulator.
        List<ClassNode> typedClasses = new ArrayList<>();
        for (ClassNode cls : allClasses) {
            if (cls.isExternal()) continue;
            if (vtableNames.get(cls.getName()) == null) continue;
            typedClasses.add(cls);
            if ((cls.getAccess() & (Opcodes.ACC_ABSTRACT | Opcodes.ACC_INTERFACE)) != 0) abstractVtables.add(vtableNames.get(cls.getName()));
        }
        List<Set<String>> supertypeSets = LlvmUtil.parallelMapOrdered(typedClasses, scheduler, cls -> {
            Set<String> supertypes = new LinkedHashSet<>();
            collectSuperclasses(cls, supertypes);
            collectInterfaces(cls, supertypes);
            return supertypes;
        });
        for (int ti = 0; ti < typedClasses.size(); ti++) {
            String classVtable = vtableNames.get(typedClasses.get(ti).getName());

            for (String supertype : supertypeSets.get(ti)) {
                instancesOf.computeIfAbsent(supertype, k -> new LinkedHashSet<>())
                    .add(classVtable);
            }
        }

        // Second pass: register every lambda's vtable in the type-info set of
        // every interface in its super-interface closure.
        //
        // Lambda classes are synthesised by createLambdaAdaptor() during
        // generateLambdaAdaptors() and are not part of resolver.getClassMap(),
        // so the class-driven first pass above never sees them. Without this
        // explicit registration the lambda's vtable is missing from every
        // @__type_info_* table, and `obj instanceof SomeInterface` returns
        // false even when obj genuinely is a lambda implementing that
        // interface.
        //
        // The first consumer to trip over this is
        // java.util.regex.Pattern.newCharProperty: `p instanceof
        // BmpCharPredicate` returned 0, the slower CharProperty branch was
        // taken, and that set hasSupplementary = true and made the pattern
        // compiler pick a different root node type (Slice instead of
        // SliceI). Even after the ifacemap fix above made dispatch work,
        // instanceof still has to answer correctly for the fast-path
        // selection to happen and for arbitrary user code that asks
        // `lambda instanceof AncestorInterface` to see the truth.
        for (LambdaInfo linfo : lambdaRegistry.values()) {
            if (linfo.superInterfaces == null) continue;
            String lambdaVtable = vtableNames.get(linfo.lambdaClassName);
            if (lambdaVtable == null) continue;

            List<? extends String> jnLoop49 = linfo.superInterfaces;
            for (String iface : jnLoop49) {
                instancesOf
                    .computeIfAbsent(iface, k -> new LinkedHashSet<>())
                    .add(lambdaVtable);
            }
        }

        // Emission pass: emit __type_info_X for every class X. The layout is
        //
        //     __type_info_X = [ vtable_X, <sorted subtype vtables>, null ]
        //
        // The [0] slot MUST be X's own vtable. Callers of __type_info_* use
        // position 0 to recover a class's own vtable from its name (see
        // __jnative_own_class_vtable in jnative_runtime.c and its callers in
        // Object.c / Inet4AddressImpl.c / Inet6AddressImpl.c / NetworkInterface.c).
        // Previously the generator put the alphabetically-first subtype vtable
        // there, which caused find_class_by_vtable() to mis-identify an object
        // of class MemberName as an instance of the interface java.lang.reflect.Member.
        Map<String, Integer> idOfVtable = new HashMap<>();
        typeIds().forEach((name, id) -> {
            String vtable = vtableNames.get(name);
            if (vtable != null) idOfVtable.put(vtable, id);
        });
        for (ClassNode cls : allClasses) {
            if (cls.isExternal()) continue;
            if (cls.getName().startsWith("[")) continue;

            String className = cls.getName();
            String typeInfoName = "@__type_info_" + LlvmTypeMapper.sanitizeIdentifier(className);
            typeInfoNames.put(className, typeInfoName);

            Set<String> entries = instancesOf.getOrDefault(className, Collections.emptySet());
            List<String> sorted = new ArrayList<>(entries);
            Collections.sort(sorted);

            String ownVtable = vtableNames.get(className);
            if (ownVtable != null) {
                sorted.remove(ownVtable);
                sorted.addFirst(ownVtable);
            }

            List<String> exact = sorted.stream().filter(v -> !abstractVtables.contains(v)).toList();
            if (!ARRAY_SUPERTYPES.contains(className)) sb.append(buildTypeTest(className, exact, idOfVtable));
            receivers.instances(className, exact);

            sb.append(typeInfoName).append(" = constant [")
                .append(sorted.size() + 1).append(" x i8*] [");
            for (int i = 0; i < sorted.size(); i++) {
                if (i > 0) sb.append(", ");
                sb.append("i8* bitcast (%JNativeVTable* ")
                    .append(sorted.get(i)).append(" to i8*)");
            }
            if (!sorted.isEmpty()) sb.append(", ");
            sb.append("i8* null]\n");
        }

        // Lambda classes need their own __type_info_X too: Object.getClass()
        // maps vtable -> mirror through __type_info_<cname>[0], so without it
        // getClass() on a lambda (e.g. a @Bean returning a lambda) is null.
        List<String> lambdaNames = new ArrayList<>();
        for (LambdaInfo linfo : lambdaRegistry.values()) {
            if (linfo.lambdaClassName != null && vtableNames.containsKey(linfo.lambdaClassName)) {
                lambdaNames.add(linfo.lambdaClassName);
            }
        }
        Collections.sort(lambdaNames);
        for (String lambdaClassName : lambdaNames) {
            String typeInfoName = "@__type_info_" + LlvmTypeMapper.sanitizeIdentifier(lambdaClassName);
            if (typeInfoNames.putIfAbsent(lambdaClassName, typeInfoName) != null) continue;
            sb.append(typeInfoName).append(" = constant [2 x i8*] [i8* bitcast (%JNativeVTable* ")
                .append(vtableNames.get(lambdaClassName)).append(" to i8*), i8* null]\n");
        }

        return sb.toString();
    }

    private void collectSuperclasses(ClassNode cls, Set<String> accumulator) {
        accumulator.add(cls.getName());
        if (cls.getSuperName() != null && !cls.getSuperName().equals("java/lang/Object")) {
            ClassNode superNode = resolver.getClassNode(cls.getSuperName());
            if (superNode != null && !superNode.isExternal()) {
                collectSuperclasses(superNode, accumulator);
            } else {
                accumulator.add("java/lang/Object");
            }
        } else {
            accumulator.add("java/lang/Object");
        }
    }

    private void collectInterfaces(ClassNode cls, Set<String> accumulator) {
        if (cls == null) return;

        List<? extends String> jnLoop53 = cls.getInterfaces();
        for (String iface : jnLoop53) {
            if (accumulator.add(iface)) {
                ClassNode ifaceNode = resolver.getClassNode(iface);
                if (ifaceNode != null && !ifaceNode.isExternal()) {
                    collectInterfaces(ifaceNode, accumulator);
                }
            }
        }

        String superName = cls.getSuperName();
        if (superName != null
            && !superName.equals(cls.getName())
            && !superName.equals("java/lang/Object")) {
            ClassNode superNode = resolver.getClassNode(superName);
            if (superNode != null && !superNode.isExternal()) {
                collectInterfaces(superNode, accumulator);
            }
        }
    }

    // =========================================================================
    //  Field offsets
    // =========================================================================

    public VarHandleTargetResolver getVarHandleTargets() {
        VarHandleTargetResolver r = varHandleTargets;
        if (r == null) {
            synchronized (this) {
                r = varHandleTargets;
                if (r == null) {
                    r = new VarHandleTargetResolver(resolver);
                    varHandleTargets = r;
                }
            }
        }
        return r;
    }

    public int getFieldOffset(String className, String fieldName) {
        String key = className + "." + fieldName;
        Integer cached = fieldOffsets.get(key);
        if (cached != null) {
            return cached;
        }

        // java.lang.Class is laid out by the runtime struct ReflectionClass,
        // not by the order of the fields in the class file. See
        // JAVA_LANG_CLASS_FIELD_OFFSETS and the report in fun.txt: the
        // class-file-derived layout made getName() read offset 16
        // (superclass) instead of offset 8 (name), so Class.forName() was
        // handed a Class* where it expected a String*.
        //
        // The nine named tail slots (classLoader, module, componentType,
        // packageName, enumConstants, annotationData, genericInfo,
        // reflectionData, classValueMap) and enumConstantDirectory were
        // added to the struct so that generated code under java.lang.Class
        // — checkPackageAccessForPermittedSubclasses (classLoader),
        // getEnumConstantsShared (enumConstants), enumConstantDirectory
        // (enumConstantDirectory), getAnnotation / getDeclaredAnnotations
        // (annotationData), the ReflectionData machinery (reflectionData),
        // etc. — can be emitted. Every @refclass_* constant emits null in
        // those slots, except `module`, which points at the shared
        // unnamed-module singleton from generateUnnamedModule(); see
        // jnative_runtime.h for the rationale.
        //
        // Any other java.lang.Class field the emitter has not yet seen
        // lands in the reserved tail. The reserved tail is real,
        // initialised memory: every @refclass_* constant has
        // CLASS_RESERVED_SLOT_COUNT trailing `i8* null` entries covering
        // it. Reads land in null, and writes to the same field are read
        // back correctly on the next read, so the JDK's own lazy-cache
        // idiom (test for null, compute, store, read) works without
        // forcing an ABI extension every time a new transient field is
        // introduced by the JDK. This is NOT the "silently return an
        // unrelated offset" failure mode the exception below describes:
        // the reserved tail is storage the emitted constants actually
        // have, and every slot in it is documented and null.
        if ("java/lang/Class".equals(className)) {
            Integer mapped = JAVA_LANG_CLASS_FIELD_OFFSETS.get(fieldName);
            if (mapped != null) {
                fieldOffsets.put(key, mapped);
                return mapped;
            }

            fieldOffsets.put(key, CLASS_RESERVED_OFFSET_START);
            return CLASS_RESERVED_OFFSET_START;
        }

        ClassNode cls = resolver.getClassNode(className);
        if (cls == null) {
            throw new IllegalStateException(
                "Cannot resolve class for field offset: " + className + "." + fieldName);
        }
        if (cls.isExternal()) {
            int phantom = phantomFieldOffset(className, fieldName);
            int offset = phantom >= 0 ? phantom : OBJECT_HEADER_SIZE;
            fieldOffsets.put(key, offset);
            return offset;
        }

        List<FieldNode> allFields = collectInstanceFields(cls);
        int offset = OBJECT_HEADER_SIZE;
        int foundOffset = -1;
        for (FieldNode f : allFields) {
            Type ft = f.getType();
            int align = fieldAlignment(ft);
            offset = (offset + align - 1) & -align;
            if (f.getName().equals(fieldName)) {
                foundOffset = offset;
            }
            offset += fieldSize(ft);
        }

        if (foundOffset < 0) {
            throw new IllegalStateException(
                "Field not found in class hierarchy: " + className + "." + fieldName);
        }
        // Duplicate writes from concurrent threads store the same value.
        fieldOffsets.put(key, foundOffset);
        return foundOffset;
    }

    private static int fieldAlignment(Type ft) {
        if (ft == null) return JNativeLayout.JN_REF_SIZE;
        if (ft.isReference() || ft.isArray()) return JNativeLayout.JN_REF_SIZE;
        if (ft == Type.LONG || ft == Type.DOUBLE) return 8;
        if (ft == Type.INT || ft == Type.FLOAT) return 4;
        if (ft == Type.SHORT || ft == Type.CHAR) return 2;
        if (ft == Type.BYTE || ft == Type.BOOLEAN) return 1;
        return JNativeLayout.JN_REF_SIZE;
    }

    private static int fieldSize(Type ft) {
        if (ft == null) return JNativeLayout.JN_REF_SIZE;
        if (ft.isReference() || ft.isArray()) return JNativeLayout.JN_REF_SIZE;
        if (ft == Type.LONG || ft == Type.DOUBLE) return 8;
        if (ft == Type.INT || ft == Type.FLOAT) return 4;
        if (ft == Type.SHORT || ft == Type.CHAR) return 2;
        if (ft == Type.BYTE || ft == Type.BOOLEAN) return 1;
        return JNativeLayout.JN_REF_SIZE;
    }

    public Type getFieldType(String className, String fieldName) {
        // The lazy-<clinit> completion flag is a synthetic field: it exists
        // only in the IR of the guard wrapper and in no class file, so the
        // resolver has no entry for it. It is always an i32.
        if (LlvmTypeMapper.LAZY_CLINIT_FLAG_FIELD.equals(fieldName)) {
            return Type.INT;
        }
        // The fields generated java.lang.Class code can legitimately read
        // must be typed by what the runtime struct holds, not by the class
        // file: `name` is an i8* Java String (or null, in which case getName()
        // goes through initClassName()), and `superclass` is a %ReflectionClass*
        // i.e. another java.lang.Class. The class file agrees for these two
        // (transient String name / Class superclass), but pinning them here
        // keeps the type and the offset from JAVA_LANG_CLASS_FIELD_OFFSETS in
        // one place.
        //
        // The named tail slots are typed the same way. Every reference-typed
        // slot emits an `i8*` load in LLVM regardless, so the exact reference
        // type matters only to the extent that it must be a reference type
        // (not a primitive). The classes named here are pinned to their
        // canonical JDK types so the emitted shape is stable across JDK
        // versions whose class-file declaration order might differ.
        //
        // An unrecognised java.lang.Class field (one that will land in the
        // reserved tail) is typed as Object — the widest reference type.
        // Any reference-typed field the JDK declares is assignable to
        // Object, so this never produces a type error at emission time.
        if ("java/lang/Class".equals(className)) {
            return switch (fieldName) {
                case "name", "packageName" -> Type.reference("java/lang/String");
                case "superclass", "componentType" -> Type.reference("java/lang/Class");
                case "classLoader" -> Type.reference("java/lang/ClassLoader");
                case "module" -> Type.reference("java/lang/Module");
                case "annotationData", "enumConstantDirectory" -> Type.reference("java/util/Map");
                case "classValueMap" -> Type.reference("java/lang/ClassValue");
                case "primitive" -> Type.BOOLEAN;
                default -> Type.reference("java/lang/Object");
            };
        }
        FieldNode fn = resolver.getField(className, fieldName);
        return fn != null ? fn.getType() : null;
    }

    public boolean isFinalStaticField(String className, String fieldName) {
        if (className == null || className.isEmpty() || fieldName == null || fieldName.isEmpty()) return false;
        FieldNode fn = resolver.getField(className, fieldName);
        int flags = Opcodes.ACC_FINAL | Opcodes.ACC_STATIC;
        return fn != null && (fn.getAccess() & flags) == flags;
    }

    /** Tells the JIT that a variable keeps its value once a class is initialized (JN_FINAL_FIELD in jit/llvm.h). */
    String finalFieldAttribute(String globalName) {
        return finalFields.getOrDefault(globalName, "");
    }

    public boolean isVolatileField(String className, String fieldName) {
        if (className == null || className.isEmpty() || fieldName == null || fieldName.isEmpty()) return false;
        FieldNode fn = resolver.getField(className, fieldName);
        return fn != null && (fn.getAccess() & Opcodes.ACC_VOLATILE) != 0;
    }

    /**
     * Exact size, in bytes, of the LLVM struct {@code %struct.<class>} for a
     * top-level class, computed by exactly the same rule that
     * {@link #getFieldOffset(String, String)} uses: an 8-byte object header,
     * then every instance field placed at {@code alignof(field)} with no
     * additional padding, and finally the whole object rounded up to 8 bytes.
     *
     * <p>Returns {@code -1} if the class is not loaded, is external, or is an
     * interface.</p>
     *
     * <p>This exists for the C runtime's {@code calloc(sizeof(Thread))} and
     * {@code calloc(sizeof(Thread$FieldHolder))}: the {@code
     * ReflectionClass.object_size} values produced by
     * {@link #generateReflectionData()} ignore alignment and therefore come
     * out smaller than the real LLVM struct size. Computing the size here is
     * the only way to get a value that agrees with the emitter without
     * duplicating the alignment rules.</p>
     */
    public int computeObjectSize(String className) {
        ClassNode cls = resolver.getClassNode(className);
        if (cls == null || cls.isExternal() || cls.isInterface()) {
            return -1;
        }
        int offset = OBJECT_HEADER_SIZE;
        List<? extends FieldNode> jnLoop55 = collectInstanceFields(cls);
        for (FieldNode f : jnLoop55) {
            int align = fieldAlignment(f.getType());
            int size  = fieldSize(f.getType());
            offset = (offset + align - 1) & -align;
            offset += size;
        }
        return (offset + JNativeLayout.OBJECT_ALIGN - 1) & -JNativeLayout.OBJECT_ALIGN;
    }

    static String objectStructBody(List<Type> fieldTypes) {
        StringBuilder sb = new StringBuilder("{ i32, i32");
        int offset = OBJECT_HEADER_SIZE;
        for (Type t : fieldTypes) {
            int align = fieldAlignment(t);
            int from = offset;
            offset = (offset + align - 1) & -align;
            // 32-bit x86 aligns these to 4 only.
            if (align == 8 && offset > from) sb.append(", [").append(offset - from).append(" x i8]");
            offset += fieldSize(t);
            sb.append(", ").append(LlvmTypeMapper.toHeapType(t));
        }
        int size = (offset + JNativeLayout.OBJECT_ALIGN - 1) & -JNativeLayout.OBJECT_ALIGN;
        if (size > offset) sb.append(", [").append(size - offset).append(" x i8]");
        return sb.append(" }").toString();
    }

    private static List<Type> fieldTypesOf(List<? extends FieldNode> fields) {
        List<Type> out = new ArrayList<>(fields.size());
        for (FieldNode f : fields) out.add(f.getType());
        return out;
    }

    private static boolean isLambdaPseudoClassName(String className) {
        return className != null && className.startsWith("__Lambda_");
    }

    private LambdaInfo findLambdaInfoByClassName(String className) {
        if (className == null || !className.startsWith("__Lambda_")) return null;
        for (LambdaInfo linfo : lambdaRegistry.values()) {
            if (className.equals(linfo.lambdaClassName)) {
                return linfo;
            }
        }
        return null;
    }

    private int computeLambdaObjectSize(String className) {
        LambdaInfo linfo = findLambdaInfoByClassName(className);
        List<Type> captured = linfo == null || linfo.capturedTypes == null ? List.of() : linfo.capturedTypes;
        return (lambdaCapturesEnd(captured) + JNativeLayout.OBJECT_ALIGN - 1) & -JNativeLayout.OBJECT_ALIGN;
    }

    // =========================================================================
    //  Reflection data
    // =========================================================================

    private void addDeclaredMethodMetadata(ReflectClassInfo info) {
        ClassNode cn = resolver.getClassNode(info.getClassName());
        if (cn == null || cn.isExternal() || cn.getMethods() == null) return;
        Set<String> present = new HashSet<>();
        for (MethodReference m : info.getMethods()) present.add(m.getName() + m.getDescriptor());
        List<? extends MethodNode> jnLoop58 = cn.getMethods();
        for (MethodNode mn : jnLoop58) {
            if (mn.getName().equals("<init>") || mn.getName().equals("<clinit>")) continue;
            if (mn.getDescriptor() == null || mn.getDescriptor().isEmpty()) continue;
            MethodReference declared = new MethodReference(info.getClassName(), mn.getName(), mn.getDescriptor());
            if (present.add(mn.getName() + mn.getDescriptor()) && !isNew(declared)) info.addMethod(declared);
        }
    }

    private ReflectionParameterData emitReflectionParameterData(
            Map<List<MethodParameterInfo>, ReflectionParameterData> parameterPool,
            StringBuilder sb,
            StringBuilder strConsts,
            String arrayName,
            MethodNode method,
            String descriptor) {
        if (method == null || descriptor == null || descriptor.isEmpty()) {
            return new ReflectionParameterData("null", 0);
        }

        List<MethodParameterInfo> parameters = method.getParameters();
        int descriptorParameterCount = TypeResolver.descToParamTypes(descriptor).size();
        // The MethodParameters attribute is optional. An absent or incomplete
        // attribute must retain the JDK behavior: synthesize argN names and
        // report isNamePresent() == false instead of claiming partial data.
        if (descriptorParameterCount == 0 || parameters.size() != descriptorParameterCount) {
            return new ReflectionParameterData("null", 0);
        }

        ReflectionParameterData existing = parameterPool.get(parameters);
        if (existing != null) return existing;
        String arrayType = "[" + descriptorParameterCount + " x %ReflectionParameter]";
        sb.append(arrayName).append(" = constant ").append(arrayType).append(" [");
        for (int i = 0; i < parameters.size(); i++) {
            if (i > 0) sb.append(", ");
            MethodParameterInfo parameter = parameters.get(i);
            String namePointer = parameter.name() == null
                ? "null"
                : ensureStringConstantPtr(strConsts, parameter.name());
            sb.append("%ReflectionParameter { i8* ").append(namePointer)
                .append(", i32 ").append(parameter.access()).append(" }");
        }
        sb.append("]\n");

        String pointer = "getelementptr inbounds (" + arrayType + ", " + arrayType
            + "* " + arrayName + ", i32 0, i32 0)";
        ReflectionParameterData data = new ReflectionParameterData(pointer, descriptorParameterCount);
        parameterPool.put(List.copyOf(parameters), data);
        return data;
    }

    private String generateReflectionData() {
        Map<List<MethodParameterInfo>, ReflectionParameterData> parameterPool = new java.util.HashMap<>();
        StringBuilder sb = new StringBuilder();
        StringBuilder strConsts = new StringBuilder();
        sb.append("\n; ----- Reflection data -----\n");
        sb.append("@__jnative_empty_members = private constant [1 x i8*] zeroinitializer\n");

        String classVtableRef = vtableNames.get("java/lang/Class");
        if (classVtableRef == null) {
            throw new IllegalStateException(
                "vtable_java_lang_Class must be emitted before reflection data "
                    + "(Class literal objects need a valid %JNativeVTable* in word[0])");
        }

        Set<String> emitClasses = new TreeSet<>();

        for (String cls : resolver.getClassMap().keySet()) {
            if (cls == null || cls.isEmpty()) continue;
            if (cls.charAt(0) == '[') continue;
            emitClasses.add(cls);
        }

        if (reflectInfo != null) {
            for (String cls : reflectInfo.getAllClasses()) {
                if (cls == null || cls.isEmpty()) continue;
                emitClasses.add(cls);
            }
            for (ReflectClassInfo info : reflectInfo.getClassInfoMap().values()) {
                addDeclaredMethodMetadata(info);
                for (MethodReference method : info.getMethods()) {
                    addReflectionDescriptorTypes(emitClasses, method.getDescriptor());
                }
                for (MethodReference ctor : info.getConstructors()) {
                    addReflectionDescriptorTypes(emitClasses, ctor.getDescriptor());
                }
                for (FieldReference field : info.getFields()) {
                    addReflectionDescriptorTypes(emitClasses, field.getDescriptor());
                }
            }
        }

        for (LambdaInfo linfo : lambdaRegistry.values()) {
            String lambdaClassName = linfo.lambdaClassName;
            if (lambdaClassName == null || lambdaClassName.isEmpty()) continue;
            if (lambdaClassName.charAt(0) == '[') continue;
            emitClasses.add(lambdaClassName);
        }

        // ------------------------------------------------------------------
        // Primitive class mirrors.
        //
        // See PRIMITIVE_TYPE_NAMES for the full rationale. In short:
        // Class.getPrimitiveClass(String) resolves its argument through
        // reflect_all_classes[]; the nine primitive names must be present in
        // that array, otherwise every <primitive-wrapper>.TYPE static field
        // ends up NULL and MethodType.changeReturnType(Void.TYPE) produces
        // the "rtype == null" MethodType that crashes the VarHandle
        // bootstrap at program start-up.
        //
        // The mirrors are added unconditionally rather than gated on the
        // reachability walk having seen a particular wrapper's <clinit>,
        // because a getPrimitiveClass call can originate from any class:
        // the JDK's reflective Field.getType / Method.getReturnType /
        // Class.getComponentType paths all reach it, and those paths are
        // not visible to the build-time reachability analysis.
        // ------------------------------------------------------------------
        emitClasses.addAll(PRIMITIVE_TYPE_NAMES);
        // Executable.getParameters0 constructs instances of this class in
        // the native reflection runtime, so its mirror and type info must
        // exist even if the app only reaches it through framework reflection.
        emitClasses.add("java/lang/reflect/Parameter");

        // ------------------------------------------------------------------
        // Array mirrors.
        //
        // Every NEW_ARRAY and MULTI_NEW_ARRAY in the module writes a
        // @refclass_* mirror of the array being allocated into the array
        // header at offset 0. If no mirror is emitted for that descriptor,
        // the generated code references an undefined global and LLVM
        // rejects the module — so the descriptors are collected by walking
        // the module's own instructions rather than guessed.
        // ------------------------------------------------------------------
        List<? extends Function> jnLoop66 = module.getFunctions();
        for (Function func : jnLoop66) {
            for (BasicBlock block : func.getBlocks()) {
                for (Instruction inst : block.getInstructions()) {
                    if (inst.getOpcode() == Opcode.NEW_ARRAY
                        && inst.getOperands().size() >= 2
                        && inst.getOperands().get(1) instanceof Constant c) {
                        String desc = arrayDescriptorForElemName(c.getValue().toString());
                        if (desc != null) emitClasses.add(desc);
                    } else if (inst.getOpcode() == Opcode.MULTI_NEW_ARRAY
                        && !inst.getOperands().isEmpty()
                        && inst.getOperands().get(0) instanceof Constant c) {
                        // A multi-dimensional descriptor such as "[[I"
                        // needs a mirror for every dimension, because
                        // __jnative_new_multi_array() stamps the klass of
                        // each sub-array separately.
                        String d = c.getValue().toString();
                        for (int i = 0; i < d.length() && d.charAt(i) == '['; i++) {
                            emitClasses.add(d.substring(i));
                        }
                    }
                }
            }
        }

        // Types the runtime constructs unconditionally, whether or not the
        // compiled program allocates one: String's backing byte[], the
        // main(String[]) argument array, the Class[] built by
        // Class.getInterfaces0(), and the reference arrays built by
        // jnative_ref_array_of_class() / jnative_array_alloc().
        emitClasses.add("[Z"); emitClasses.add("[B");
        emitClasses.add("[S"); emitClasses.add("[C");
        emitClasses.add("[I"); emitClasses.add("[J");
        emitClasses.add("[F"); emitClasses.add("[D");
        emitClasses.add("[Ljava/lang/Object;");
        emitClasses.add("[Ljava/lang/String;");
        emitClasses.add("[Ljava/lang/Class;");
        // The result types of Class.getDeclaredFields0 / getDeclaredMethods0
        // / getDeclaredConstructors0. The native side builds them through
        // jnative_ref_array_of_class, which stamps the array's klass mirror
        // from these descriptors; without the mirror the array's word 0 stays
        // null and Object.getClass() on it fails.
        emitClasses.add("[Ljava/lang/reflect/Field;");
        emitClasses.add("[Ljava/lang/reflect/Method;");
        emitClasses.add("[Ljava/lang/reflect/Constructor;");
        emitClasses.add("[Ljava/lang/reflect/Parameter;");

        List<String> classNames = new ArrayList<>();
        for (String cn : emitClasses) {
            boolean isArrayPseudoClass = cn.charAt(0) == '[';
            boolean isPrimitive = PRIMITIVE_TYPE_NAMES.contains(cn);

            if (isPrimitive) {
                // No ClassNode is required (or available) for a primitive:
                // there is no .class file, no bytecode, no superclass, no
                // interfaces, no methods, no fields and no constructors.
                // Everything the emission loop needs is synthesised there
                // from PRIMITIVE_TYPE_NAMES and PRIMITIVE_CLASS_MODIFIERS.
                classNames.add(cn);
                continue;
            }

            if (isArrayPseudoClass) {
                // Same reasoning, extended to array descriptors such as
                // "[I": there is no .class file to find, so asking the
                // resolver for one would only install an external stub
                // (and a spurious "class not found" warning) in classMap.
                // The mirror is synthesised entirely by the emission loop.
                classNames.add(cn);
                continue;
            }

            if (isLambdaPseudoClassName(cn)) {
                classNames.add(cn);
                continue;
            }

            ClassNode node = resolver.getClassNode(cn);

            if (node == null) {
                continue;
            }

            if (node.isExternal() || resolver.getClassBytes(cn) == null) {
                resolver.forceLoadSystemClass(cn);
                node = resolver.getClassNode(cn);
                if (node == null) {
                    continue;
                }

                if (node.isExternal() || resolver.getClassBytes(cn) == null) {
                    continue;
                }
            }

            classNames.add(cn);
        }
        Collections.sort(classNames);

        Map<String, String> classVarNames = new HashMap<>();
        for (String className : classNames) {
            classVarNames.put(className, getRefClassGlobalName(className));
        }

        List<String> classPtrs = new ArrayList<>();

        for (String className : classNames) {
            boolean isPrimitive = PRIMITIVE_TYPE_NAMES.contains(className);
            boolean isArrayPseudoClass = className.charAt(0) == '[';
            boolean isLambdaPseudoClass = isLambdaPseudoClassName(className);
            StringBuilder adaptorDefs = adaptorSink == null || isArrayPseudoClass || isLambdaPseudoClass
                ? sb : new StringBuilder();
            ClassNode classNode = (isPrimitive || isArrayPseudoClass || isLambdaPseudoClass)
                ? null
                : resolver.getClassNode(className);

            boolean isReflectClass = !isPrimitive
                && !isLambdaPseudoClass
                && reflectInfo != null
                && reflectInfo.getClassInfoMap().containsKey(className);

            ReflectClassInfo info;
            if (isReflectClass) {
                info = reflectInfo.getClassInfoMap().get(className);
                if (classNode != null && !classNode.isExternal() && !isArrayPseudoClass) {
                    Map<String, FieldNode> mostDerivedByName = new LinkedHashMap<>();
                    List<? extends FieldNode> jnLoop70 = collectInstanceFields(classNode);
                    for (FieldNode f : jnLoop70) {
                        if ((f.getAccess() & Opcodes.ACC_STATIC) != 0) continue;
                        if (phantomNodes.contains(f)) continue;
                        mostDerivedByName.put(f.getName(), f);
                    }
                    for (FieldNode f : mostDerivedByName.values()) {
                        info.addField(new FieldReference(
                            className, f.getName(), f.getDescriptor()));
                    }
                }
            } else {
                info = new ReflectClassInfo(className);
            }

            // Primitives have no superclass and no interfaces. Leaving
            // info.getSuperName() null and info.getInterfaces() empty is
            // sufficient: every downstream consumer of both already handles
            // the null / empty case (superClassPtr falls back to "null", the
            // interfaces array is emitted with just the null terminator).
            //
            // Arrays are the exception. There is no class file to read a
            // superclass from, but JLS §4.10.3 fixes the answer: an array
            // type is a direct subtype of Object, Cloneable and
            // Serializable. The superclass is set explicitly here and the
            // interfaces are cleared, because the reflection table may
            // already have carried entries that no longer apply.
            if (isArrayPseudoClass) {
                info.setSuperName("java/lang/Object");
                info.getInterfaces().clear();
            } else if (isLambdaPseudoClass) {
                LambdaInfo linfo = findLambdaInfoByClassName(className);
                if (linfo != null) {
                    info.setSuperName("java/lang/Object");
                    info.getInterfaces().clear();
                    info.getInterfaces().addAll(linfo.superInterfaces);
                }
            } else if (!isPrimitive) {
                String superName = (classNode != null) ? classNode.getSuperName() : null;
                if (info.getSuperName() == null && superName != null) {
                    info.setSuperName(superName);
                }

                List<String> classInterfaces =
                    (classNode != null) ? classNode.getInterfaces() : Collections.emptyList();
                if (info.getInterfaces().isEmpty() && !classInterfaces.isEmpty()) {
                    info.getInterfaces().addAll(classInterfaces);
                }
            }

            String cleanClassName = LlvmTypeMapper.sanitizeIdentifier(className);
            String classVarName = "@refclass_" + cleanClassName;

            /*
             * object_size is the single number the C runtime uses for
             * every allocation of this class: jnative_alloc_object(),
             * Unsafe.allocateInstance(), and every per-class native
             * that builds a mirror or a value object from C. It must
             * match sizeof(%struct.<class>) byte-for-byte, because
             * generated code writes instance fields at the offsets
             * returned by getFieldOffset() (which applies the natural
             * alignment of every field type), and the C side writes the
             * same fields at the same offsets into the buffer
             * object_size describes. If object_size is smaller than the
             * LLVM struct, the last field of any class that has an
             * alignment gap lies past the end of the allocation and the
             * C-side value is read out of adjacent heap metadata.
             *
             * The previous computation — header plus the unaligned sum
             * of field sizes — was correct only for classes whose
             * fields happen to have no internal padding. It was wrong
             * by 4 bytes for every class that declares an int or float
             * immediately after a reference or long/double, and that
             * includes ArrayList, LinkedList, StringBuilder, Hashtable,
             * IdentityHashMap, Vector, Stack and many more. On a freshly
             * calloc'ed chunk the four stray bytes happen to be zero
             * (the allocator returned a virgin arena page) and the bug
             * is invisible; on a recycled chunk they hold the previous
             * occupant's prev_size field, the last field reads a stale
             * non-zero value, and the field's reader takes the wrong
             * branch.
             *
             * The concrete failure this fix closes:
             *
             *     java.time.zone.TzdbZoneRulesProvider.load was replaced
             *     by a C override that installs an empty ArrayList into
             *     the provider's regionIds field. ZoneRulesProvider's
             *     registration loop then called provideZoneIds(), which
             *     is new HashSet<>(regionIds). AbstractCollection.addAll
             *     iterates that ArrayList; ArrayList.Itr.hasNext reads
             *     `cursor != size`; size lives at offset 24 of a
             *     24-byte allocation. The read returned a non-zero byte
             *     from the adjacent glibc chunk header, hasNext()
             *     returned true, next() was called, and the very next
             *     instruction — elementData.length with elementData
             *     still null — raised
             *
             *         NullPointerException: Cannot invoke
             *             java.util.ArrayList.Itr.next(Ljava/lang/Object;)
             *             because <array> is null
             *
             *     inside the <clinit> of ZoneRulesProvider.
             *
             * computeObjectSize(className) is the canonical,
             * alignment-aware size computation. It is the same function
             * LlvmGenerator.generateMain() already uses to publish the
             * Thread, Thread$FieldHolder and ThreadGroup sizes to the C
             * runtime, so it is the single source of truth for struct
             * sizes in this codebase. Routing object_size through it
             * makes the emitted constant agree with the LLVM struct
             * layout for every class, without duplicating the alignment
             * rules a second time.
             *
             * Primitives and array pseudo-classes do not have an emitted
             * LLVM struct of their own and are never allocated through
             * jnative_alloc_object() or Unsafe.allocateInstance();
             * arrays go through jnative_array_alloc(), which uses
             * JAVA_ARR_HDR rather than object_size. For those the header
             * size is the only meaningful value, matching the previous
             * behaviour.
             */
            int objectSize;
            if (isPrimitive || isArrayPseudoClass || isLambdaPseudoClass || classNode == null) {
                objectSize = isLambdaPseudoClass
                    ? computeLambdaObjectSize(className)
                    : OBJECT_HEADER_SIZE;
            } else {
                int computed = computeObjectSize(className);
                if (computed > 0) {
                    objectSize = computed;
                } else {
                    /*
                     * computeObjectSize returns -1 only when the class
                     * is not in the class map, is external, or is an
                     * interface. The branch above already excludes the
                     * interface and pseudo-class cases, and the
                     * earlier loop in this method has already filtered
                     * out classes that are absent or external, so this
                     * fallback is unreachable under normal operation.
                     *
                     * It exists so that a future change to the filtering
                     * above cannot silently reintroduce the alignment
                     * bug by handing a value that computeObjectSize
                     * refuses to compute to the naive sum instead. The
                     * fallback performs the same alignment-aware walk
                     * inline, using the same fieldAlignment / fieldSize
                     * helpers that computeObjectSize and getFieldOffset
                     * use internally, so it cannot disagree with either.
                     */
                    objectSize = OBJECT_HEADER_SIZE;
                    List<? extends FieldNode> jnLoop72 = collectInstanceFields(classNode);
                    for (FieldNode f : jnLoop72) {
                        Type ft = f.getType();
                        int align = fieldAlignment(ft);
                        int size  = fieldSize(ft);
                        objectSize = (objectSize + align - 1) & -align;
                        objectSize += size;
                    }
                    objectSize = (objectSize + 7) & ~7;
                }
            }

            // ---- Methods ----
            List<MethodReference> sortedMethods = new ArrayList<>(info.getMethods());
            sortedMethods.removeIf(this::isNew);
            sortedMethods.sort(Comparator.comparing(MethodReference::toString));
            List<String> methodPtrs = new ArrayList<>();
            int methodSlot = 0;
            for (MethodReference method : sortedMethods) {
                int currentMethodSlot = methodSlot++;
                String methodName = method.getName();
                String desc = method.getDescriptor();

                // ------------------------------------------------------------------
                // Null / empty descriptor guard.
                //
                // A MethodReference can reach this point with a null or empty
                // descriptor through several paths:
                //
                //   - a MethodNode synthesised by the reflection machinery
                //     (ClassAnalysis.applyMetadata, or a reflective
                //     Class.getDeclaredMethod / MethodHandles.Lookup.findXxx
                //     handler) whose descriptor slot was never populated;
                //
                //   - a metadata-driven entry whose method name was matched
                //     against the class file's methods by name only, so the
                //     synthesised MethodReference carries a placeholder
                //     descriptor that is later emptied by one of the
                //     comparator / dedup passes above;
                //
                //   - a caller that constructed MethodReference directly
                //     with a null descriptor (the @Value-generated
                //     constructor does not validate).
                //
                // In every case, emitting the reference as-is produces an
                // @refmethod_* constant whose descriptor slot is the LLVM
                // literal `null`. Class.create_method_mirror then passes
                // that null to build_parameter_types_array, which returns
                // null, and the resulting java.lang.reflect.Method has a
                // null parameterTypes field.
                //
                // The JDK iterates parameterTypes without a null check in
                // several places — the canonical one being
                // Executable.sharedToString, which the Method.toString /
                // Method.toGenericString family, the access-check error
                // messages in sun.invoke.util.VerifyAccess, and every
                // Method.appendTo() diagnostic all funnel through. The
                // observable symptom is
                //
                //   java.lang.NullPointerException: Cannot invoke
                //   java.lang.reflect.Executable.sharedToString(...)
                //   because <array> is null
                //
                // raised from a <clinit> that stringifies a Method mirror —
                // MethodHandleImpl$CountingWrapper.<clinit> was the first
                // to reach it on a full JDK closure, because its
                // LOOKUP.findStatic path builds a mirror whose descriptor
                // slot came in empty.
                //
                // Substituting "()V" here does not make the missing
                // descriptor correct — it makes the emitted @refmethod_*
                // constant structurally valid, so the mirror's
                // parameterTypes slot becomes an empty Class[] rather than
                // null and every consumer on the Java side sees a
                // well-defined empty argument list instead of dereferencing
                // null. The warning names the entry so the producer can be
                // fixed at its source.
                // ------------------------------------------------------------------
                if (desc == null || desc.isEmpty()) {
                    log.warn("reflection table entry with null/empty descriptor: "
                            + "{}.{} [{}] — emitting \"()V\" placeholder so the "
                            + "reflective Method mirror does not carry a null "
                            + "parameterTypes array (see Executable.sharedToString)",
                        className, methodName, method);
                    desc = "()V";
                }

                String mangledSuffix = LlvmTypeMapper.sanitizeIdentifier(methodName) + "_"
                    + desc.replaceAll("[^a-zA-Z0-9_]", "_");
                String adaptorName = "__reflect_adaptor_" + cleanClassName + "_" + mangledSuffix;

                Function impl = module.getFunction(
                    LlvmRuntime.mangleMethod(className, methodName, desc));
                String adaptorPtr = "i8* null";
                if (impl != null && impl.getEntryBlock() != null) {
                    adaptorDefs.append(emitAdaptorForMethod(className, method));
                    if (adaptorDefs != sb) {
                        sb.append("declare i8* @").append(adaptorName).append("(i8*, i8**)\n");
                    }
                    adaptorPtr = "i8* bitcast (i8* (i8*, i8**)* @"
                        + adaptorName + " to i8*)";
                }

                int modifiers = 0;
                MethodNode mn = (classNode != null)
                    ? findMethod(classNode, methodName, desc)
                    : null;
                if (mn != null) modifiers = mn.getAccess();

                String methodVar = "@refmethod_" + cleanClassName + "_" + mangledSuffix;
                ReflectionParameterData parameterData = emitReflectionParameterData(
                    parameterPool, sb, strConsts, methodVar + "_parameters", mn, desc);

                sb.append(methodVar).append(" = constant %ReflectionMethod { i8* ")
                    .append(ensureStringConstantPtr(strConsts, methodName))
                    .append(", i8* ").append(ensureStringConstantPtr(strConsts, desc))
                    .append(", ").append(adaptorPtr)
                    .append(", i32 ").append(modifiers)
                    .append(", %ReflectionParameter* ").append(parameterData.pointer())
                    .append(", i32 ").append(parameterData.count())
                    .append(", i32 ").append(currentMethodSlot).append(" }\n");
                methodPtrs.add("i8* bitcast (%ReflectionMethod* " + methodVar + " to i8*)");
            }
            String methodsArray = appendNullTerminatedPtrArray(sb, "@refmethods_" + cleanClassName, methodPtrs);

            // ---- Fields ----
            List<FieldReference> sortedFields = new ArrayList<>(info.getFields());
            {
                Map<String, FieldReference> byName = new LinkedHashMap<>();
                List<? extends FieldReference> jnLoop74 = sortedFields;
                for (FieldReference fr : jnLoop74) {
                    FieldReference existing = byName.get(fr.getName());
                    if (existing == null) {
                        byName.put(fr.getName(), fr);
                        continue;
                    }
                    FieldNode mostDerived = (classNode != null)
                        ? resolver.getField(className, fr.getName())
                        : null;
                    if (mostDerived != null
                        && mostDerived.getDescriptor() != null
                        && mostDerived.getDescriptor().equals(fr.getDescriptor())) {
                        byName.put(fr.getName(), fr);
                    }
                }
                sortedFields = new ArrayList<>(byName.values());
            }
            // As declared: the JVM does it like that, and Jackson writes JSON in this order.
            Map<String, Integer> declared = new HashMap<>();
            if (classNode != null && classNode.getFields() != null) {
                for (FieldNode f : classNode.getFields()) declared.put(f.getName(), declared.size());
            }
            sortedFields.sort(Comparator.comparingInt((FieldReference f) -> declared.getOrDefault(f.getName(), Integer.MAX_VALUE))
                .thenComparing(FieldReference::toString));
            List<String> fieldPtrs = new ArrayList<>();
            List<? extends FieldReference> jnLoop75 = sortedFields;
            for (FieldReference field : jnLoop75) {
                String fieldName = field.getName();
                String desc = field.getDescriptor();
                int modifiers = 0;
                FieldNode fn = resolver.getField(className, fieldName);
                if (fn != null) {
                    modifiers = fn.getAccess();
                    // The resolver's FieldNode is authoritative for the
                    // descriptor: it comes from the class file itself,
                    // whereas a FieldReference sourced from native-image
                    // metadata may carry no descriptor at all, or a stale
                    // one. Only fall back to the reference when the node
                    // is unavailable.
                    //
                    // This matters because the descriptor is what
                    // Class.getDeclaredFields0 hands to
                    // descriptor_to_class_mirror(), which builds the
                    // `type` slot of the java.lang.reflect.Field. A wrong
                    // descriptor produced, for example,
                    // @reffield_java_util_concurrent_ForkJoinPool_poolIds
                    // with "I" for a long field.
                    if (fn.getDescriptor() != null && !fn.getDescriptor().isEmpty()) {
                        desc = fn.getDescriptor();
                    } else if (desc == null) {
                        desc = fn.getDescriptor();
                    }
                }

                int offset = 0;
                if (fn != null && desc != null && (modifiers & Opcodes.ACC_STATIC) == 0) {
                    try {
                        offset = getFieldOffset(className, fieldName);
                    } catch (IllegalStateException ignored) {
                        offset = 0;
                    }
                }

                String fieldVar = "@reffield_" + cleanClassName + "_" + fieldName;
                sb.append(fieldVar).append(" = constant %ReflectionField { i8* ")
                    .append(ensureStringConstantPtr(strConsts, fieldName))
                    .append(", i8* ")
                    .append(desc != null ? ensureStringConstantPtr(strConsts, desc) : "null")
                    .append(", i32 ").append(offset)
                    .append(", i32 ").append(modifiers).append(" }\n");
                fieldPtrs.add("i8* bitcast (%ReflectionField* " + fieldVar + " to i8*)");
            }
            String fieldsArray = appendNullTerminatedPtrArray(sb, "@reffields_" + cleanClassName, fieldPtrs);

            if (!isPrimitive && !isArrayPseudoClass
                && classNode != null && !classNode.isExternal()) {
                Set<String> existingCtorDescs = new HashSet<>();
                for (MethodReference ctor : info.getConstructors()) {
                    existingCtorDescs.add(ctor.getDescriptor());
                }
                List<MethodReference> moduleCtorAdditions = new ArrayList<>();
                List<? extends MethodNode> jnLoop77 = classNode.getMethods();
                for (MethodNode mn : jnLoop77) {
                    if (!mn.getName().equals("<init>")) continue;
                    String desc = mn.getDescriptor();
                    if (desc == null || desc.isEmpty()) continue;
                    if (!existingCtorDescs.add(desc)) continue;
                    String mangled = LlvmRuntime.mangleMethod(className, "<init>", desc);
                    Function f = module.getFunction(mangled);
                    if (f != null && f.getEntryBlock() != null) {
                        moduleCtorAdditions.add(
                            new MethodReference(className, "<init>", desc));
                    }
                }
                for (MethodReference ctor : moduleCtorAdditions) {
                    info.addConstructor(ctor);
                }
            }

            // ---- Constructors ----
            List<MethodReference> sortedCtors = new ArrayList<>(info.getConstructors());
            sortedCtors.removeIf(this::isNew);
            sortedCtors.sort(Comparator.comparing(MethodReference::toString));
            List<String> ctorPtrs = new ArrayList<>();
            int constructorSlot = 0;
            for (MethodReference ctor : sortedCtors) {
                int currentConstructorSlot = constructorSlot++;
                String desc = ctor.getDescriptor();
                // Same null-descriptor guard as for methods above. A null
                // constructor descriptor would give
                // java.lang.reflect.Constructor a null parameterTypes
                // array, and Constructor.sharedToString iterates it
                // without a null check just as Method.sharedToString does.
                if (desc == null || desc.isEmpty()) {
                    log.warn("reflection table entry with null/empty constructor "
                            + "descriptor: {} [{}] — emitting \"()V\" placeholder",
                        className, ctor);
                    desc = "()V";
                }
                String mangledDesc = desc.replaceAll("[^a-zA-Z0-9_]", "_");
                String adaptorName = "__reflect_adaptor_ctor_"
                    + cleanClassName + "_" + mangledDesc;

                String mangledInit = LlvmRuntime.mangleMethod(className, "<init>", desc);
                Function impl = module.getFunction(mangledInit);
                // A native <init> override is registered as an alias: the
                // lookup returns the C function (no body, different name).
                boolean nativeOverride = impl != null && impl.getEntryBlock() == null
                    && !impl.getName().equals(mangledInit)
                    && impl.getParameters().size() == TypeResolver.descToParamTypes(desc).size() + 1;
                String adaptorPtr = "i8* null";
                if (impl != null && (impl.getEntryBlock() != null || nativeOverride)) {
                    adaptorDefs.append(emitAdaptorForConstructor(className, ctor, objectSize,
                        nativeOverride ? impl.getName() : mangledInit, nativeOverride));
                    if (adaptorDefs != sb) {
                        sb.append("declare i8* @").append(adaptorName).append("(i8**)\n");
                    }
                    adaptorPtr = "i8* bitcast (i8* (i8**)* @"
                        + adaptorName + " to i8*)";
                }

                int modifiers = 0;
                MethodNode mn = (classNode != null)
                    ? findMethod(classNode, "<init>", desc)
                    : null;
                if (mn != null) modifiers = mn.getAccess();

                String ctorVar = "@refctor_" + cleanClassName + "_" + mangledDesc;
                ReflectionParameterData parameterData = emitReflectionParameterData(
                    parameterPool, sb, strConsts, ctorVar + "_parameters", mn, desc);
                sb.append(ctorVar).append(" = constant %ReflectionConstructor { i8* ")
                    .append(ensureStringConstantPtr(strConsts, desc))
                    .append(", ").append(adaptorPtr)
                    .append(", i32 ").append(modifiers)
                    .append(", %ReflectionParameter* ").append(parameterData.pointer())
                    .append(", i32 ").append(parameterData.count())
                    .append(", i32 ").append(currentConstructorSlot).append(" }\n");
                ctorPtrs.add("i8* bitcast (%ReflectionConstructor* " + ctorVar + " to i8*)");
            }
            String ctorsArray = appendNullTerminatedPtrArray(sb, "@refctors_" + cleanClassName, ctorPtrs);
            if (adaptorDefs != sb && !adaptorDefs.isEmpty()) {
                adaptorSink.accept(className, adaptorDefs.toString());
            }

            String superClassPtr = "null";
            if (isArrayPseudoClass) {
                String objVar = classVarNames.get("java/lang/Object");
                if (objVar != null) superClassPtr = objVar;
            } else if (info.getSuperName() != null) {
                String superVar = classVarNames.get(info.getSuperName());
                if (superVar != null) superClassPtr = superVar;
            }
            List<String> ifacePtrs = new ArrayList<>();
            List<String> sortedIfaces = new ArrayList<>(info.getInterfaces());
            Collections.sort(sortedIfaces);
            for (String iface : sortedIfaces) {
                String ifaceVar = classVarNames.get(iface);
                if (ifaceVar != null) ifacePtrs.add(ifaceVar);
            }
            String ifacesArray = "@refifaces_" + cleanClassName;
            sb.append(ifacesArray).append(" = constant [")
                .append(ifacePtrs.size() + 1).append(" x %ReflectionClass*] [");
            for (String p : ifacePtrs) sb.append("%ReflectionClass* ").append(p).append(", ");
            sb.append("%ReflectionClass* null]\n");

            // ---- Component type ----
            //
            // Offset 88 of %ReflectionClass backs the Java field
            // Class.componentType, which is what Class.getComponentType()
            // returns. An array class must answer with the class of its
            // elements — "[I" -> int, "[Ljava/lang/String;" ->
            // java/lang/String, "[[I" -> "[I" — and every other class
            // answers null. A null here makes
            // arr.getClass().getComponentType() return null and the
            // reflection code that walks arrays fail.
            String componentTypePtr = "null";
            if (isArrayPseudoClass) {
                String compName = componentNameOfArrayDescriptor(className);
                if (compName != null) {
                    String compVar = classVarNames.get(compName);
                    if (compVar != null) componentTypePtr = compVar;
                }
            }

            // ---- The class object itself ----
            //
            // For primitives and arrays the access flags are the fixed
            // JLS §20.1 set (public final abstract) — array classes are
            // implicitly final and their modifiers are not derivable from
            // any class file; for everything else they come from the
            // ClassNode that the resolver loaded. Primitives and arrays
            // have no ClassNode, so the branch is mandatory here rather
            // than cosmetic.
            int accessFlags;
            if (isPrimitive || isArrayPseudoClass) {
                accessFlags = PRIMITIVE_CLASS_MODIFIERS;
            } else if (isLambdaPseudoClass) {
                accessFlags = Opcodes.ACC_FINAL | Opcodes.ACC_SYNTHETIC;
            } else {
                accessFlags = (classNode != null) ? classNode.getAccess() : 0;
            }

            // MUTABLE GLOBAL — NOT `constant`.
            //
            // java.lang.Class is a live Java object whose own bytecode stores into
            // lazy cache fields on first read: name (8), componentType (88),
            // packageName (96), enumConstants (104), annotationData (112),
            // reflectionData (128), classValueMap (136), enumConstantDirectory (144).
            // `constant` places the mirror in .rodata; the first store takes a
            // SIGSEGV (observed in Class.getPackageName during the VarHandle
            // bootstrap of ConcurrentSkipListMap).
            //
            // Every other @ref* / @vtable_ / @ifacemap_ / @__type_info_* is
            // read-only metadata and stays `constant`. @strbytes_* / @jstr_* are
            // also immutable (String contents never change after construction).
            String instanceVtable = vtableNames.get(className);
            String pad = narrow ? ", i32 0" : "";
            sb.append(classVarName).append(" = global %ReflectionClass { i32 0, i32 0, i32 0, i32 0")
                .append(", %ReflectionClass* ").append(superClassPtr).append(pad)
                .append(", %ReflectionClass** ").append(ifacesArray).append(pad)
                .append(", %ReflectionMethod** ").append(methodsArray).append(pad)
                .append(", %ReflectionField** ").append(fieldsArray).append(pad)
                .append(", %ReflectionConstructor** ").append(ctorsArray).append(pad)
                .append(", i32 ").append(accessFlags)
                .append(", i32 ").append(objectSize)
                .append(", i8* ").append(ensureStringConstantPtr(strConsts, className)).append(pad)
                .append(instanceVtable != null && !isPrimitive && !isArrayPseudoClass
                    ? ", i8* bitcast (%JNativeVTable* " + instanceVtable + " to i8*)" : ", i8* null").append(pad)
                // C reads the whole slot, Java only its first byte.
                .append(isPrimitive ? ", i8* inttoptr (i64 " + (bigEndian ? 1L << 56 : 1) + " to i8*)" : ", i8* null").append(pad)
                .append(", i32 0, i32 0, i32 0, i32 0, i32 0, i32 0, i32 0, i32 0, i32 0, i32 0")
                .append(", [").append(JNativeLayout.JN_CLASS_RESERVED_SLOTS).append(" x i32] zeroinitializer")
                .append(" }, align 16\n");
            addRefFixup(classVarName, "%ReflectionClass", JNativeLayout.JN_CLASS_OFF_KLASS,
                "bitcast (%JNativeVTable* " + classVtableRef + " to i8*)");
            if (!"null".equals(superClassPtr)) {
                addRefFixup(classVarName, "%ReflectionClass", JNativeLayout.JN_CLASS_OFF_SUPERCLASS_REF,
                    "bitcast (%ReflectionClass* " + superClassPtr + " to i8*)");
            }
            addRefFixup(classVarName, "%ReflectionClass", JNativeLayout.JN_CLASS_OFF_MODULE,
                "bitcast (%struct.java_lang_Module* @jnative_unnamed_module to i8*)");
            if (!"null".equals(componentTypePtr)) {
                addRefFixup(classVarName, "%ReflectionClass", JNativeLayout.JN_CLASS_OFF_COMPONENT_TYPE,
                    componentTypePtr.startsWith("@") ? "bitcast (%ReflectionClass* " + componentTypePtr + " to i8*)" : componentTypePtr);
            }

            classPtrs.add("%ReflectionClass* " + classVarName);
        }

        // Publish the set of classes that actually got a mirror, so that
        // generateFunctionIndex() (called after this method) can attach the
        // right @refclass_* pointer to every function whose owner is here.
        emittedRefClassNames.addAll(classNames);

        sb.append("@reflect_all_classes = constant [")
            .append(classPtrs.size() + 1).append(" x %ReflectionClass*] [");
        for (String p : classPtrs) sb.append(p).append(", ");
        sb.append("%ReflectionClass* null]\n");

        sb.append(generateSymbolClassMap(strConsts, classVarNames));
        sb.append(generateClassFileVersionMap(classVarNames));
        sb.append(generateClassSignatureMap(strConsts, classVarNames));
        sb.append(generateCallerSensitiveSymbols(strConsts));
        sb.append(generateAnnotationTable(strConsts, classVarNames));
        sb.append(generateNestedClassTable(classVarNames));
        sb.append(generateNativeAccessPackages(strConsts));
        sb.append(generatePackageLocations(strConsts));
        sb.append(generateClassIntConstants(strConsts,
            "jnative_systemprops_raw_constants", "jdk/internal/util/SystemProps$Raw"));

        sb.append(strConsts);
        return sb.toString();
    }

    /**
     * Emits {@code @jnative_function_index} — a flat table of every function
     * with a body in the module, together with its mangled symbol name and
     * (when the function belongs to a Java class) the {@code @refclass_*}
     * mirror of that class.
     *
     * <p>The table is emitted as {@code global}, not {@code constant},
     * because the runtime sorts it in place by address on first use.
     *
     * <p>The dynamic linker resolves every function pointer in the
     * initializer at load time, so a query at run time maps an instruction
     * pointer to a (symbol, class) pair with a single binary search — no
     * {@code dladdr}, no per-symbol {@code dlsym}, no linear scan of
     * {@code .dynsym}.
     *
     * <p>Functions whose owning class is not in the emitted mirror set get a
     * NULL class pointer; the runtime then falls back to prefix-based
     * classification, exactly as it does today.
     */
    private String generateFunctionIndex() {
        StringBuilder sb = new StringBuilder();
        sb.append("\n; ----- Function index for stack walking -----\n");

        List<Function> allFuncs = new ArrayList<>();
        List<? extends Function> jnLoop81 = module.getFunctions();
        for (Function f : jnLoop81) {
            if (f.getEntryBlock() != null && hasFunctionIndexSignature(f)) {
                allFuncs.add(f);
            }
        }
        allFuncs.sort(Comparator.comparing(Function::getName));

        if (allFuncs.isEmpty()) {
            sb.append("@jnative_function_index = global [1 x %JNativeFunctionEntry] [")
              .append("%JNativeFunctionEntry { i8* null, i8* null, %ReflectionClass* null }]\n");
            sb.append("@jnative_function_index_size = constant i64 0\n");
            sb.append("@jnative_function_info = constant [1 x { i32, i32, i32 }] zeroinitializer\n")
              .append("@jnative_function_info_strings = constant [1 x i8*] zeroinitializer\n");
            return sb.toString();
        }

        StringBuilder strConsts = new StringBuilder();
        List<String> lines = new ArrayList<>(allFuncs.size());
        List<String> infoLines = new ArrayList<>(allFuncs.size());
        Map<String, Integer> infoStrings = new LinkedHashMap<>();
        Map<String, Map<String, MethodNode>> methodsByMangled = new HashMap<>();
        for (Function f : allFuncs) {
            MethodNode mn = methodForFunction(f, methodsByMangled);
            if (mn != null) {
                int nameId = infoStrings.computeIfAbsent(mn.getName(), ignored -> infoStrings.size() + 1);
                int descId = infoStrings.computeIfAbsent(mn.getDescriptor(), ignored -> infoStrings.size() + 1);
                infoLines.add("  { i32, i32, i32 } { i32 " + nameId + ", i32 " + descId
                              + ", i32 " + mn.getAccess() + " }");
            } else {
                infoLines.add("  { i32, i32, i32 } zeroinitializer");
            }
            String name = f.getName();
            String fnPtrTy = llvmFunctionPointerType(f);
            String namePtr = ensureStringConstantPtr(strConsts, name);
            String clsPtr = "null";
            String owner = f.getOwnerClass();
            if (owner != null && !owner.isEmpty() && hasRefClassMirror(owner)) {
                clsPtr = getRefClassGlobalName(owner);
            }
            lines.add("  %JNativeFunctionEntry { i8* bitcast (" + fnPtrTy
                      + " @" + name + " to i8*), i8* " + namePtr
                      + ", %ReflectionClass* " + clsPtr + " }");
        }

        sb.append("@jnative_function_index = global [")
          .append(allFuncs.size())
          .append(" x %JNativeFunctionEntry] [\n");
        for (int i = 0; i < lines.size(); i++) {
            if (i > 0) sb.append(",\n");
            sb.append(lines.get(i));
        }
        sb.append("\n]\n");
        sb.append("@jnative_function_index_size = constant i64 ")
          .append(allFuncs.size()).append("\n\n");

        sb.append("@jnative_function_info = constant [")
          .append(allFuncs.size())
          .append(" x { i32, i32, i32 }] [\n");
        sb.append(String.join(",\n", infoLines));
        sb.append("\n]\n@jnative_function_info_strings = constant [")
          .append(infoStrings.size() + 1).append(" x i8*] [i8* null");
        for (String value : infoStrings.keySet()) {
            sb.append(",\ni8* ").append(ensureStringConstantPtr(strConsts, value));
        }
        sb.append("\n]\n\n");

        sb.append(strConsts);
        return sb.toString();
    }

    private MethodNode methodForFunction(Function f, Map<String, Map<String, MethodNode>> cache) {
        String owner = f.getOwnerClass();
        if (owner == null || owner.isEmpty()) return null;
        Map<String, MethodNode> byMangled = cache.computeIfAbsent(owner, k -> {
            Map<String, MethodNode> m = new HashMap<>();
            ClassNode cn = resolver.getClassNode(k);
            if (cn != null && cn.getMethods() != null) {
                List<? extends MethodNode> jnLoop83 = cn.getMethods();
                for (MethodNode mn : jnLoop83) {
                    m.putIfAbsent(LlvmRuntime.mangleMethod(k, mn.getName(), mn.getDescriptor()), mn);
                }
            }
            return m;
        });
        return byMangled.get(f.getName());
    }

    /**
     * Emits {@code @jnative_lazy_clinit_map} and
     * {@code @jnative_lazy_clinit_map_size}: one row per class whose
     * {@code <clinit>} was given a lazy guard wrapper, pairing the class
     * mirror with the wrapper that runs the initializer on first use.
     *
     * <p>The consumer is the hand-written native file
     * {@code jdk/internal/reflect/MethodHandleObjectFieldAccessorImpl.c},
     * which must run the class initializer before performing a
     * MemberName-targeted field access (see that file's header comment for
     * the access-order invariant). The C side reads the table through the
     * weak declarations in {@code jnative_runtime.h}, so an image with no
     * lazy classes simply resolves the symbols to null and short-circuits.
     *
     * <p>The wrapper column is stored as an {@code i8*} (bitcast of
     * {@code void ()*}), matching {@code JNativeLazyClinitEntry.wrapper}.
     *
     * <p>Must run after {@link #generateReflectionData()} — it needs
     * {@link #emittedRefClassNames} to decide which {@code @refclass_*}
     * constants actually exist.
     *
     * @param clinitWrappers mangled {@code <clinit>} symbol to wrapper
     *                       symbol, as filled by LazyClinitInstrumenter
     */
    public String emitLazyClinitMap(Map<String, String> clinitWrappers) {
        StringBuilder sb = new StringBuilder();
        sb.append("\n; ----- Lazy <clinit> map -----\n");

        // Resolve each clinitName back to its owning internal class name
        // through the IR function itself (ownerClass is set by
        // BytecodeToIr / MethodTranslator when the <clinit> body is built).
        List<String[]> rows = new ArrayList<>();   // {className, wrapperName}
        if (clinitWrappers != null) {
            for (Map.Entry<String, String> e : clinitWrappers.entrySet()) {
                String clinitName = e.getKey();     // e.g. fn_java_lang_Foo__clinit____V
                String wrapperName = e.getValue();
                if (wrapperName == null || wrapperName.isEmpty()) continue;

                Function clinitFn = module.getFunction(clinitName);
                if (clinitFn == null || clinitFn.getEntryBlock() == null) continue;
                String className = clinitFn.getOwnerClass();
                if (className == null || className.isEmpty()) continue;

                Function wrapperFn = module.getFunction(wrapperName);
                if (wrapperFn == null || wrapperFn.getEntryBlock() == null) continue;

                if (!emittedRefClassNames.contains(className)) continue;
                rows.add(new String[]{className, wrapperName});
            }
        }
        rows.sort(Comparator.comparing(r -> r[0]));

        if (rows.isEmpty()) {
            sb.append("@jnative_lazy_clinit_map = constant [1 x %JNativeLazyClinitEntry] ")
              .append("[%JNativeLazyClinitEntry { %ReflectionClass* null, i8* null }]\n");
            sb.append("@jnative_lazy_clinit_map_size = constant i64 0\n");
            return sb.toString();
        }

        sb.append("@jnative_lazy_clinit_map = constant [")
          .append(rows.size())
          .append(" x %JNativeLazyClinitEntry] [\n");
        for (int i = 0; i < rows.size(); i++) {
            String cls = rows.get(i)[0];
            String wrapper = rows.get(i)[1];
            if (i > 0) sb.append(",\n");
            sb.append("  %JNativeLazyClinitEntry { %ReflectionClass* @refclass_")
              .append(LlvmTypeMapper.sanitizeIdentifier(cls))
              .append(", i8* bitcast (void ()* @").append(wrapper).append(" to i8*) }");
        }
        sb.append("\n]\n");
        sb.append("@jnative_lazy_clinit_map_size = constant i64 ")
          .append(rows.size()).append("\n");
        return sb.toString();
    }

    /**
     * Emits the lazy-{@code <clinit>} completion flag of every class that
     * owns a guard wrapper.
     *
     * <p>Each flag is a single {@code i32} global that the wrapper reads
     * before it enters the runtime's {@code <clinit>} state machine and
     * writes once the initializer has completed. It is the fast path: a
     * class whose initializer has already run is recognised by one atomic
     * load instead of a call to {@code __jnative_clinit_enter}, which
     * takes a global mutex and walks the runtime's clinit table with
     * {@code strcmp}.</p>
     *
     * <p>The flag is read with an acquire load and written with a release
     * store, so a thread that observes the flag also observes the state
     * the initializer published.</p>
     *
     * <p>The global is defined here and only here. The generic static
     * field pass ({@link #generateStaticFields()}) sees the wrapper's
     * {@code GET_STATIC}/{@code PUT_STATIC} on the synthetic field and
     * skips it, so the two passes cannot define the same global twice.
     * The per-class files reference these globals through the same
     * external declaration mechanism as every other global.</p>
     */
    public String emitLazyClinitFlags() {
        StringBuilder sb = new StringBuilder();
        sb.append("\n; ----- Lazy <clinit> completion flags -----\n");

        Set<String> classes = new TreeSet<>();
        List<? extends Function> jnLoop85 = module.getFunctions();
        for (Function fn : jnLoop85) {
            if (!LlvmUtil.isLazyClinitWrapper(fn.getName())) continue;
            String owner = fn.getOwnerClass();
            if (owner == null || owner.isEmpty()) continue;
            classes.add(owner);
        }

        for (String cls : classes) {
            sb.append("@").append(LlvmTypeMapper.lazyClinitFlagGlobal(cls))
              .append(" = global i32 0, align 4\n");
        }
        sb.append("\n");
        return sb.toString();
    }

    /**
     * True when the function's emitted definition has the same LLVM type as
     * its IR signature, so that the {@code bitcast (... to i8*)} in the
     * function index is well-typed.
     *
     * <p>{@link LlvmFunctionEmitter#emitFunction} replaces the body of a
     * couple of functions with hand-written text. One of those replacement
     * bodies — {@code fn_java_security_Provider_checkInitialized___V} —
     * declares an extra {@code i8*} parameter that the IR signature does
     * not have. A function-pointer bitcast cannot be validated for such a
     * symbol, so it is left out of the index; the runtime then falls back
     * to the symbol-class map for it, as it did before the index existed.
     */
    private static boolean hasFunctionIndexSignature(Function f) {
        return !"fn_java_security_Provider_checkInitialized___V"
            .equals(f.getName());
    }

    /**
     * True when {@link #generateReflectionData()} emitted a
     * {@code @refclass_*} mirror for this internal class name.
     */
    private boolean hasRefClassMirror(String className) {
        return emittedRefClassNames.contains(className);
    }

    /**
     * The LLVM spelling of the function-pointer type of {@code f}, e.g.
     * {@code "void (i8*, i32)*"} or {@code "i8* ()*"}, used as the source
     * type of the {@code bitcast (... to i8*)} in the function index.
     */
    private static String llvmFunctionPointerType(Function f) {
        StringBuilder sb = new StringBuilder();
        sb.append(LlvmTypeMapper.toLlvmType(f.getReturnType())).append(" (");
        List<Parameter> params = f.getParameters();
        for (int i = 0; i < params.size(); i++) {
            if (i > 0) sb.append(", ");
            Type pt = params.get(i).getType();
            sb.append(LlvmTypeMapper.toLlvmType(f.getEntryBlock() == null ? LlvmTypeMapper.toCAbiType(pt) : pt));
        }
        sb.append(")*");
        return sb.toString();
    }

    private String generateSymbolClassMap(StringBuilder strConsts,
                                          Map<String, String> classVarNames) {
        TreeMap<String, String> map = new TreeMap<>();

        for (ClassNode cn : resolver.getClassMap().values()) {
            if (cn.isExternal()) continue;
            String className = cn.getName();
            if (className == null || className.isEmpty()) continue;
            if (className.charAt(0) == '[') continue;
            if (!classVarNames.containsKey(className)) continue;

            List<? extends MethodNode> jnLoop88 = cn.getMethods();
            for (MethodNode mn : jnLoop88) {
                String base = LlvmRuntime.mangleMethod(
                    className, mn.getName(), mn.getDescriptor());

                Function baseFunc = module.getFunction(base);
                if (baseFunc != null && baseFunc.getEntryBlock() != null) {
                    map.put(base, className);
                }

                String nativeSym = "__jnative_" + base;
                Function nativeFunc = module.getFunction(nativeSym);
                if (nativeFunc != null && nativeFunc.getEntryBlock() != null) {
                    map.put(nativeSym, className);
                }
            }
        }

        StringBuilder sb = new StringBuilder();
        sb.append("\n; ----- Symbol-to-class map (for Reflection.getCallerClass) -----\n");

        if (map.isEmpty()) {
            sb.append("@jnative_symbol_class_map = constant [1 x %JNativeSymbolClassEntry] ["
                + "%JNativeSymbolClassEntry { i8* null, %ReflectionClass* null }]\n");
            sb.append("@jnative_symbol_class_map_size = constant i64 0\n");
            return sb.toString();
        }

        sb.append("@jnative_symbol_class_map = constant [")
            .append(map.size() + 1)
            .append(" x %JNativeSymbolClassEntry] [\n");
        for (Map.Entry<String, String> e : map.entrySet()) {
            String sym = e.getKey();
            String cls = e.getValue();
            String clsVar = classVarNames.get(cls);
            sb.append("  %JNativeSymbolClassEntry { i8* ")
                .append(ensureStringConstantPtr(strConsts, sym))
                .append(", %ReflectionClass* ").append(clsVar)
                .append(" },\n");
        }
        sb.append("  %JNativeSymbolClassEntry { i8* null, %ReflectionClass* null }\n");
        sb.append("]\n");
        sb.append("@jnative_symbol_class_map_size = constant i64 ")
            .append(map.size()).append("\n");
        return sb.toString();
    }

    private String generateClassFileVersionMap(Map<String, String> classVarNames) {
        TreeMap<String, Integer> versions = new TreeMap<>();
        for (ClassNode cn : resolver.getClassMap().values()) {
            String className = cn.getName();
            if (className == null || cn.getClassFileVersion() == 0) continue;
            if (classVarNames.containsKey(className)) {
                versions.put(className, cn.getClassFileVersion());
            }
        }

        StringBuilder sb = new StringBuilder();
        sb.append("@jnative_class_file_versions = constant [")
            .append(versions.size() + 1)
            .append(" x { %ReflectionClass*, i32 }] [\n");
        for (Map.Entry<String, Integer> e : versions.entrySet()) {
            sb.append("  { %ReflectionClass*, i32 } { %ReflectionClass* ")
                .append(classVarNames.get(e.getKey()))
                .append(", i32 ").append(e.getValue()).append(" },\n");
        }
        sb.append("  { %ReflectionClass*, i32 } { %ReflectionClass* null, i32 0 }\n");
        sb.append("]\n");
        sb.append("@jnative_class_file_versions_size = constant i64 ")
            .append(versions.size()).append("\n");
        return sb.toString();
    }

    private String generateClassSignatureMap(StringBuilder strConsts, Map<String, String> classVarNames) {
        TreeMap<String, String> signatures = new TreeMap<>();
        for (ClassNode cn : resolver.getClassMap().values()) {
            String className = cn.getName();
            if (className == null || cn.getSignature() == null) continue;
            if (classVarNames.containsKey(className)) {
                signatures.put(className, cn.getSignature());
            }
        }

        StringBuilder sb = new StringBuilder();
        sb.append("@jnative_class_signatures = constant [")
            .append(signatures.size() + 1)
            .append(" x { %ReflectionClass*, i8* }] [\n");
        for (Map.Entry<String, String> e : signatures.entrySet()) {
            sb.append("  { %ReflectionClass*, i8* } { %ReflectionClass* ")
                .append(classVarNames.get(e.getKey()))
                .append(", i8* ").append(ensureStringConstantPtr(strConsts, e.getValue())).append(" },\n");
        }
        sb.append("  { %ReflectionClass*, i8* } { %ReflectionClass* null, i8* null }\n");
        sb.append("]\n");
        sb.append("@jnative_class_signatures_size = constant i64 ")
            .append(signatures.size()).append("\n");
        return sb.toString();
    }

    private String generateAnnotationTable(StringBuilder strConsts, Map<String, String> classVarNames) {
        StringBuilder data = new StringBuilder();
        Map<java.nio.ByteBuffer, String> blobs = new HashMap<>();
        List<String> rows = new ArrayList<>();
        int blob = 0;
        for (String className : new TreeSet<>(classVarNames.keySet())) {
            byte[] bytes = resolver.getClassBytes(className);
            if (bytes == null) continue;
            ClassFileAnnotations annotations = ClassFileAnnotations.parse(bytes);
            if (annotations == null || annotations.isEmpty()) continue;
            int id = rows.size();
            String cp = annotationBlob(data, "@__jnative_annot_cp_" + id, annotations.getConstantPool());
            String classAnns = annotationBlob(data, "@__jnative_annot_c_" + id, annotations.getClassAnnotations(), blobs);
            List<String> memberRows = new ArrayList<>();
            List<? extends ClassFileAnnotations.Member> jnLoop95 = annotations.getMembers();
            for (ClassFileAnnotations.Member m : jnLoop95) {
                String anns = annotationBlob(data, "@__jnative_annot_b_" + blob++, m.annotations(), blobs);
                String params = annotationBlob(data, "@__jnative_annot_b_" + blob++, m.parameterAnnotations(), blobs);
                String dflt = annotationBlob(data, "@__jnative_annot_b_" + blob++, m.annotationDefault(), blobs);
                memberRows.add("  { i8*, i8*, i8*, i32, i8*, i32, i8*, i32, i8* } { i8* "
                    + ensureStringConstantPtr(strConsts, m.name()) + ", i8* "
                    + ensureStringConstantPtr(strConsts, m.descriptor()) + ", "
                    + anns + ", " + params + ", " + dflt + ", i8* "
                    + ensureStringConstantPtr(strConsts, m.signature()) + " }");
            }
            String membersPtr = "i8* null";
            if (!memberRows.isEmpty()) {
                String membersVar = "@__jnative_annot_m_" + id;
                String arrayType = "[" + memberRows.size() + " x { i8*, i8*, i8*, i32, i8*, i32, i8*, i32, i8* }]";
                data.append(membersVar).append(" = private constant ").append(arrayType).append(" [\n")
                    .append(String.join(",\n", memberRows)).append("\n]\n");
                membersPtr = "i8* bitcast (" + arrayType + "* " + membersVar + " to i8*)";
            }
            rows.add("  { %ReflectionClass*, i8*, i32, i32, i8*, i32, i8*, i32 } { %ReflectionClass* "
                + classVarNames.get(className) + ", " + cp + ", i32 " + annotations.getConstantPoolCount()
                + ", " + classAnns + ", " + membersPtr + ", i32 " + memberRows.size() + " }");
        }
        StringBuilder sb = new StringBuilder(data);
        sb.append("@jnative_annotation_classes = constant [").append(rows.size() + 1)
            .append(" x { %ReflectionClass*, i8*, i32, i32, i8*, i32, i8*, i32 }] [\n");
        for (String row : rows) sb.append(row).append(",\n");
        sb.append("  { %ReflectionClass*, i8*, i32, i32, i8*, i32, i8*, i32 } zeroinitializer\n]\n");
        sb.append("@jnative_annotation_classes_size = constant i64 ").append(rows.size()).append("\n");
        return sb.toString();
    }

    private String generateNestedClassTable(Map<String, String> classVarNames) {
        Map<String, String> declaring = new TreeMap<>();
        Map<String, Set<String>> members = new TreeMap<>();
        for (String className : new TreeSet<>(classVarNames.keySet())) {
            byte[] bytes = resolver.getClassBytes(className);
            if (bytes == null) continue;
            new ClassReader(bytes).accept(new ClassVisitor(Opcodes.ASM9) {
                @Override
                public void visitInnerClass(String name, String outerName, String innerName, int access) {
                    if (outerName == null || innerName == null) return;
                    if (!classVarNames.containsKey(name) || !classVarNames.containsKey(outerName)) return;
                    if (name.equals(className)) declaring.put(name, outerName);
                    if (outerName.equals(className)) members.computeIfAbsent(className, k -> new TreeSet<>()).add(name);
                }
            }, ClassReader.SKIP_CODE | ClassReader.SKIP_DEBUG | ClassReader.SKIP_FRAMES);
        }
        Set<String> classes = new TreeSet<>(declaring.keySet());
        classes.addAll(members.keySet());
        StringBuilder data = new StringBuilder();
        List<String> rows = new ArrayList<>();
        for (String className : classes) {
            String declaringRef = declaring.containsKey(className)
                ? "%ReflectionClass* " + classVarNames.get(declaring.get(className))
                : "%ReflectionClass* null";
            Set<String> list = members.getOrDefault(className, Set.of());
            String membersRef = "%ReflectionClass** null";
            if (!list.isEmpty()) {
                String var = "@__jnative_nested_" + rows.size();
                String type = "[" + (list.size() + 1) + " x %ReflectionClass*]";
                List<String> ptrs = new ArrayList<>();
                for (String m : list) ptrs.add("%ReflectionClass* " + classVarNames.get(m));
                ptrs.add("%ReflectionClass* null");
                data.append(var).append(" = private constant ").append(type).append(" [")
                    .append(String.join(", ", ptrs)).append("]\n");
                membersRef = "%ReflectionClass** getelementptr inbounds (" + type + ", " + type + "* " + var
                    + ", i32 0, i32 0)";
            }
            rows.add("  { %ReflectionClass*, %ReflectionClass*, %ReflectionClass**, i32 } { %ReflectionClass* "
                + classVarNames.get(className) + ", " + declaringRef + ", " + membersRef + ", i32 " + list.size() + " }");
        }
        StringBuilder sb = new StringBuilder(data);
        sb.append("@jnative_nested_classes = constant [").append(rows.size() + 1)
            .append(" x { %ReflectionClass*, %ReflectionClass*, %ReflectionClass**, i32 }] [\n");
        for (String row : rows) sb.append(row).append(",\n");
        sb.append("  { %ReflectionClass*, %ReflectionClass*, %ReflectionClass**, i32 } zeroinitializer\n]\n");
        sb.append("@jnative_nested_classes_size = constant i64 ").append(rows.size()).append("\n");
        return sb.toString();
    }

    // Pool small immutable attributes only. Constant pools remain per class
    // so generating the image doesn't retain all class bytes in the compiler.
    private static String annotationBlob(StringBuilder data, String name, byte[] bytes,
                                         Map<java.nio.ByteBuffer, String> blobs) {
        if (bytes == null || bytes.length == 0 || bytes.length > 512) return annotationBlob(data, name, bytes);
        return blobs.computeIfAbsent(java.nio.ByteBuffer.wrap(bytes), ignored -> annotationBlob(data, name, bytes));
    }

    private static String annotationBlob(StringBuilder data, String name, byte[] bytes) {
        if (bytes == null) return "i8* null, i32 0";
        if (bytes.length == 0) return "i8* null, i32 0";
        data.append(name).append(" = private unnamed_addr constant [").append(bytes.length)
            .append(" x i8] c\"").append(llvmByteString(bytes)).append("\"\n");
        return "i8* getelementptr inbounds ([" + bytes.length + " x i8], [" + bytes.length + " x i8]* "
            + name + ", i32 0, i32 0), i32 " + bytes.length;
    }

    private String generateClassIntConstants(StringBuilder strConsts, String symbol, String className) {
        List<String> rows = new ArrayList<>();
        ClassNode cn = resolver.getClassNode(className);
        if (cn != null && cn.getFields() != null) {
            List<? extends FieldNode> jnLoop98 = cn.getFields();
            for (FieldNode f : jnLoop98) {
                int required = Opcodes.ACC_STATIC | Opcodes.ACC_FINAL;
                if ((f.getAccess() & required) != required) continue;
                if (!(f.getConstantValue() instanceof Integer value)) continue;
                rows.add("  { i8*, i32 } { i8* " + ensureStringConstantPtr(strConsts, f.getName())
                    + ", i32 " + value + " },\n");
            }
        }
        StringBuilder sb = new StringBuilder();
        sb.append("@").append(symbol).append(" = constant [").append(rows.size() + 1)
            .append(" x { i8*, i32 }] [\n");
        rows.forEach(sb::append);
        sb.append("  { i8*, i32 } zeroinitializer\n]\n");
        return sb.toString();
    }

    private String generateNativeAccessPackages(StringBuilder strConsts) {
        Set<String> granted = resolver.jdkNativeAccessModules();
        TreeSet<String> packages = new TreeSet<>();
        for (String className : emittedRefClassNames) {
            if (className.isEmpty() || className.charAt(0) == '[') continue;
            int slash = className.lastIndexOf('/');
            if (slash <= 0) continue;
            String pkg = className.substring(0, slash);
            if (packages.contains(pkg)) continue;
            String moduleName = resolver.systemModuleOfPackage(pkg);
            if (moduleName != null && granted.contains(moduleName)) packages.add(pkg);
        }

        StringBuilder sb = new StringBuilder("\n");
        sb.append("@jnative_native_access_packages = constant [")
            .append(packages.size() + 1).append(" x i8*] [\n");
        for (String pkg : packages) {
            sb.append("  i8* ").append(ensureStringConstantPtr(strConsts, pkg)).append(",\n");
        }
        sb.append("  i8* null\n]\n");
        sb.append("@jnative_native_access_packages_size = constant i64 ")
            .append(packages.size()).append("\n");
        return sb.toString();
    }

    private String generatePackageLocations(StringBuilder strConsts) {
        TreeSet<String> packages = new TreeSet<>();
        for (String className : emittedRefClassNames) {
            if (className.isEmpty() || className.charAt(0) == '[') continue;
            int slash = className.lastIndexOf('/');
            if (slash > 0) packages.add(className.substring(0, slash));
        }

        StringBuilder data = new StringBuilder();
        Map<String, String> manifestGlobals = new HashMap<>();
        List<String> rows = new ArrayList<>(packages.size());
        for (String pkg : packages) {
            String location;
            byte[] manifest = null;
            String moduleName = resolver.systemModuleOfPackage(pkg);
            if (moduleName != null) {
                location = "jrt:/" + moduleName;
            } else {
                DependencyResolver.PackageSource src = resolver.getPackageSource(pkg);
                location = src != null ? src.location() : "";
                manifest = src != null ? src.manifest() : null;
            }
            String manifestPtr = "i8* null";
            int manifestLen = 0;
            if (manifest != null && manifest.length > 0) {
                byte[] bytes = manifest;
                String global = manifestGlobals.computeIfAbsent(location, k -> {
                    String name = "@jnative_package_manifest_" + manifestGlobals.size();
                    data.append(name).append(" = private constant [").append(bytes.length)
                        .append(" x i8] c\"").append(llvmByteString(bytes)).append("\"\n");
                    return name;
                });
                manifestPtr = "i8* getelementptr inbounds ([" + manifest.length + " x i8], ["
                    + manifest.length + " x i8]* " + global + ", i32 0, i32 0)";
                manifestLen = manifest.length;
            }
            rows.add("  { i8*, i8*, i8*, i32 } { i8* " + ensureStringConstantPtr(strConsts, pkg)
                + ", i8* " + ensureStringConstantPtr(strConsts, location)
                + ", " + manifestPtr + ", i32 " + manifestLen + " }");
        }

        StringBuilder sb = new StringBuilder("\n");
        sb.append(data);
        sb.append("@jnative_package_locations = constant [").append(rows.size() + 1)
            .append(" x { i8*, i8*, i8*, i32 }] [\n");
        for (String row : rows) sb.append(row).append(",\n");
        sb.append("  { i8*, i8*, i8*, i32 } zeroinitializer\n]\n");
        sb.append("@jnative_package_locations_size = constant i64 ").append(rows.size()).append("\n");
        return sb.toString();
    }

    private static String llvmByteString(byte[] bytes) {
        StringBuilder out = new StringBuilder(bytes.length + 16);
        for (byte b : bytes) {
            int v = b & 0xFF;
            if (v < 0x20 || v > 0x7E || v == '"' || v == '\\') {
                out.append('\\').append(Character.toUpperCase(Character.forDigit(v >> 4, 16)))
                   .append(Character.toUpperCase(Character.forDigit(v & 0xF, 16)));
            } else {
                out.append((char) v);
            }
        }
        return out.toString();
    }

    private String generateCallerSensitiveSymbols(StringBuilder strConsts) {
        TreeSet<String> symbols = new TreeSet<>();

        for (ClassNode cn : resolver.getClassMap().values()) {
            if (cn.isExternal()) continue;
            String className = cn.getName();
            if (className == null || className.isEmpty()) continue;
            if (className.charAt(0) == '[') continue;

            List<? extends MethodNode> jnLoop105 = cn.getMethods();
            for (MethodNode mn : jnLoop105) {
                if (!mn.isCallerSensitive()) continue;

                String base = LlvmRuntime.mangleMethod(
                    className, mn.getName(), mn.getDescriptor());

                Function baseFunc = module.getFunction(base);
                if (baseFunc != null && baseFunc.getEntryBlock() != null) {
                    symbols.add(base);
                }

                String nativeSym = "__jnative_" + base;
                Function nativeFunc = module.getFunction(nativeSym);
                if (nativeFunc != null && nativeFunc.getEntryBlock() != null) {
                    symbols.add(nativeSym);
                }
            }
        }

        StringBuilder sb = new StringBuilder();
        sb.append("\n; ----- Caller-sensitive symbols (for Reflection.getCallerClass) -----\n");

        if (symbols.isEmpty()) {
            sb.append("@jnative_caller_sensitive_symbols = constant [1 x i8*] [i8* null]\n");
            sb.append("@jnative_caller_sensitive_symbols_size = constant i64 0\n");
            return sb.toString();
        }

        sb.append("@jnative_caller_sensitive_symbols = constant [")
            .append(symbols.size() + 1).append(" x i8*] [\n");
        for (String sym : symbols) {
            sb.append("  i8* ").append(ensureStringConstantPtr(strConsts, sym)).append(",\n");
        }
        sb.append("  i8* null\n]\n");
        sb.append("@jnative_caller_sensitive_symbols_size = constant i64 ")
            .append(symbols.size()).append("\n");
        return sb.toString();
    }

    private String appendNullTerminatedPtrArray(StringBuilder sb, String arrayName, List<String> ptrs) {
        if (ptrs.isEmpty()) return "@__jnative_empty_members";
        sb.append(arrayName).append(" = constant [")
            .append(ptrs.size() + 1).append(" x i8*] [");
        for (String ptr : ptrs) sb.append(ptr).append(", ");
        sb.append("i8* null]\n");
        return arrayName;
    }

    /**
     * Maps the element-type operand of NEW_ARRAY to the JVM array
     * descriptor of the array being allocated, so that a mirror exists
     * for the {@code @refclass_*} pointer that NEW_ARRAY stores in the
     * array header. Primitives map to their single-letter code, an
     * already-array element type keeps its descriptor and gains one
     * dimension, and a class internal name is wrapped in {@code L...;}.
     *
     * @return the array descriptor, or {@code null} when the element name
     *         is unusable
     */
    private static String arrayDescriptorForElemName(String elemName) {
        if (elemName == null || elemName.isEmpty()) return null;
        switch (elemName) {
            case "boolean": return "[Z";
            case "byte":    return "[B";
            case "short":   return "[S";
            case "char":    return "[C";
            case "int":     return "[I";
            case "long":    return "[J";
            case "float":   return "[F";
            case "double":  return "[D";
        }
        if (elemName.startsWith("[")) return "[" + elemName;
        return "[L" + elemName + ";";
    }

    /**
     * Returns the name of the class an array descriptor has as its
     * component type, as a key of {@code classVarNames} — either a class
     * internal name, a primitive name, or (for a multi-dimensional array)
     * the descriptor of the inner array class.
     *
     * <p>"[I" yields "int", "[Ljava/lang/String;" yields
     * "java/lang/String", "[[I" yields "[I", and "java/lang/Object"
     * yields {@code null}.
     */
    private static String componentNameOfArrayDescriptor(String desc) {
        if (desc == null || desc.length() < 2 || desc.charAt(0) != '[') return null;
        String inner = desc.substring(1);
        if (inner.startsWith("[")) return inner;
        if (inner.startsWith("L") && inner.endsWith(";")) {
            return inner.substring(1, inner.length() - 1);
        }
        if (inner.length() == 1) {
            return switch (inner.charAt(0)) {
                case 'Z' -> "boolean";
                case 'B' -> "byte";
                case 'S' -> "short";
                case 'C' -> "char";
                case 'I' -> "int";
                case 'J' -> "long";
                case 'F' -> "float";
                case 'D' -> "double";
                default  -> null;
            };
        }
        return null;
    }

    private static void addReflectionDescriptorTypes(Set<String> emitClasses, String descriptor) {
        if (descriptor == null || descriptor.isEmpty()) return;

        final int n = descriptor.length();
        for (int i = 0; i < n; i++) {
            char c = descriptor.charAt(i);
            if (c == '[') {
                int end = arrayDescriptorEnd(descriptor, i);
                if (end <= i) continue;
                emitClasses.add(descriptor.substring(i, end));

                int j = i;
                while (j < end && descriptor.charAt(j) == '[') j++;
                int dims = j - i;
                for (int k = dims - 1; k >= 1; k--) {
                    emitClasses.add(descriptor.substring(i + dims - k, end));
                }
                if (j < end && descriptor.charAt(j) == 'L') {
                    String className = descriptor.substring(j + 1, end - 1);
                    if (!className.isEmpty()) emitClasses.add(className);
                }
                i = end - 1;
            } else if (c == 'L') {
                int semi = descriptor.indexOf(';', i);
                if (semi > i) {
                    String className = descriptor.substring(i + 1, semi);
                    if (!className.isEmpty()) emitClasses.add(className);
                    i = semi;
                }
            }
        }
    }

    private static int arrayDescriptorEnd(String descriptor, int start) {
        final int n = descriptor.length();
        int j = start;
        while (j < n && descriptor.charAt(j) == '[') j++;
        if (j >= n) return -1;
        char c = descriptor.charAt(j);
        if (c == 'L') {
            int semi = descriptor.indexOf(';', j);
            return semi < 0 ? -1 : semi + 1;
        }
        if (c == 'Z' || c == 'B' || c == 'C' || c == 'S'
            || c == 'I' || c == 'J' || c == 'F' || c == 'D') {
            return j + 1;
        }
        return -1;
    }

    private String ensureStringConstantPtr(StringBuilder defsBuffer, String s) {
        if (s == null) return "null";
        if (emittedStringConstants.add(s)) {
            defsBuffer.append(LlvmRuntime.typeStringConstant(s));
        }
        int len = LlvmRuntime.typeStringArrayLength(s);
        String g = LlvmRuntime.typeStringGlobalName(s);
        return "getelementptr inbounds ([" + len + " x i8], [" + len + " x i8]* "
            + g + ", i32 0, i32 0)";
    }

    private String emitAdaptorForMethod(String className, MethodReference method) {
        String methodName = method.getName();
        String desc = method.getDescriptor();
        String origFuncName = LlvmRuntime.mangleMethod(className, methodName, desc);
        String adaptorName = "__reflect_adaptor_"
            + LlvmTypeMapper.sanitizeIdentifier(className) + "_"
            + LlvmTypeMapper.sanitizeIdentifier(methodName) + "_" + desc.replaceAll("[^a-zA-Z0-9_]", "_");

        List<Type> paramTypes = TypeResolver.descToParamTypes(desc);
        Type retType = TypeResolver.descToReturnType(desc);

        MethodNode mn = findMethod(resolver.getClassNode(className), methodName, desc);
        boolean isStatic = mn != null && mn.isStatic();

        StringBuilder sb = new StringBuilder();
        sb.append("define i8* @").append(adaptorName).append("(i8* %obj, i8** %args)").append(adaptorAttributes).append(" {\n");

        List<String> argLoads = new ArrayList<>();
        for (int i = 0; i < paramTypes.size(); i++) {
            Type pt = paramTypes.get(i);
            String ptLlvm = LlvmTypeMapper.toLlvmType(pt);
            String addr = "%arg" + i + "_addr";
            String val = "%arg" + i + "_val";
            sb.append("  ").append(addr)
                .append(" = getelementptr i8*, i8** %args, i32 ").append(i).append("\n");
            if (pt.isReference() || pt.isArray() || pt.isNull() || pt.isBlock()) {
                sb.append("  ").append(val).append(" = load i8*, i8** ")
                    .append(addr).append("\n");
            } else {
                String ptr = "%arg" + i + "_ptr";
                sb.append("  ").append(ptr).append(" = bitcast i8** ")
                    .append(addr).append(" to ").append(ptLlvm).append("*\n");
                sb.append("  ").append(val).append(" = load ").append(ptLlvm)
                    .append(", ").append(ptLlvm).append("* ").append(ptr).append("\n");
            }
            argLoads.add(val);
        }

        StringBuilder argsCsv = new StringBuilder();
        boolean firstArg = true;
        if (!isStatic) {
            argsCsv.append("i8* %obj");
            firstArg = false;
        }
        Function target = module.getFunction(origFuncName);
        boolean cAbi = target != null && target.getEntryBlock() == null;
        for (int i = 0; i < argLoads.size(); i++) {
            if (!firstArg) argsCsv.append(", ");
            Type pt = paramTypes.get(i);
            String arg = argLoads.get(i);
            if (cAbi && LlvmTypeMapper.toCAbiType(pt) != pt) {
                String wide = "%arg" + i + "_abi";
                sb.append("  ").append(wide)
                    .append(pt == Type.BOOLEAN || pt == Type.CHAR ? " = zext " : " = sext ")
                    .append(LlvmTypeMapper.toLlvmType(pt)).append(" ").append(arg).append(" to i32\n");
                pt = Type.INT;
                arg = wide;
            }
            argsCsv.append(LlvmTypeMapper.toLlvmType(pt))
                .append(" ").append(arg);
            firstArg = false;
        }

        String retLlvm = LlvmTypeMapper.toLlvmType(retType);
        if (retType.isVoid()) {
            sb.append("  call void @").append(origFuncName)
                .append("(").append(argsCsv).append(")\n");
            sb.append("  ret i8* null\n");
        } else {
            sb.append("  %result = call ").append(retLlvm).append(" @")
                .append(origFuncName).append("(").append(argsCsv).append(")\n");
            if (retType.isReference() || retType.isArray()
                || retType.isNull() || retType.isUnknown()) {
                sb.append("  %ret_ptr = bitcast ").append(retLlvm)
                    .append(" %result to i8*\n");
                sb.append("  ret i8* %ret_ptr\n");
            } else {
                sb.append("  %mem = call i8* @calloc(i64 1, i64 ")
                    .append(getElementSizeOfType(retType)).append(")\n");
                sb.append("  %cast = bitcast i8* %mem to ").append(retLlvm).append("*\n");
                sb.append("  store ").append(retLlvm).append(" %result, ")
                    .append(retLlvm).append("* %cast\n");
                sb.append("  ret i8* %mem\n");
            }
        }
        sb.append("}\n\n");
        return sb.toString();
    }

    private String emitAdaptorForConstructor(String className, MethodReference ctor, int objectSize,
                                             String origFuncName, boolean cAbi) {
        String desc = ctor.getDescriptor();
        String adaptorName = "__reflect_adaptor_ctor_"
            + LlvmTypeMapper.sanitizeIdentifier(className) + "_"
            + desc.replaceAll("[^a-zA-Z0-9_]", "_");

        List<Type> paramTypes = TypeResolver.descToParamTypes(desc);

        StringBuilder sb = new StringBuilder();
        sb.append("define i8* @").append(adaptorName).append("(i8** %args)").append(adaptorAttributes).append(" {\n");
        String vtableName = getVtableName(className);
        boolean counted = vtableName != null && hasCountHeader(className);
        if (counted) sb.append("  %root = call i8** @__jnative_rc_frame_enter(i32 1)\n");
        if (counted) {
            boolean cyclic = module.getRefCountPlan().getCyclicClasses().contains(className);
            sb.append("  %vtable = bitcast %JNativeVTable* ").append(vtableName).append(" to i8*\n");
            sb.append("  %obj = call i8* @__jnative_new(i64 ").append(objectSize).append(", i8* %vtable, i32 ")
                .append(cyclic ? 1 : 0).append(")\n");
            sb.append("  store i8* %obj, i8** %root\n");
        } else {
            sb.append("  %obj = call i8* @__jnative_obj_alloc(i64 ").append(objectSize).append(")\n");
        }

        if (vtableName != null && !counted) {
            sb.append("  %vtable_int = ptrtoint %JNativeVTable* ").append(vtableName).append(" to i64\n");
            sb.append("  %vtable_shr = lshr i64 %vtable_int, ").append(JNativeLayout.JN_REF_SHIFT).append("\n");
            sb.append("  %vtable_ref = trunc i64 %vtable_shr to i32\n");
            sb.append("  %vtable_slot = bitcast i8* %obj to i32*\n");
            sb.append("  store i32 %vtable_ref, i32* %vtable_slot\n");
        }

        List<String> argLoads = new ArrayList<>();
        for (int i = 0; i < paramTypes.size(); i++) {
            Type pt = paramTypes.get(i);
            String ptLlvm = LlvmTypeMapper.toLlvmType(pt);
            String addr = "%arg" + i + "_addr";
            String val = "%arg" + i + "_val";
            sb.append("  ").append(addr)
                .append(" = getelementptr i8*, i8** %args, i32 ").append(i).append("\n");
            if (pt.isReference() || pt.isArray() || pt.isNull() || pt.isBlock()) {
                sb.append("  ").append(val).append(" = load i8*, i8** ")
                    .append(addr).append("\n");
            } else {
                String ptr = "%arg" + i + "_ptr";
                sb.append("  ").append(ptr).append(" = bitcast i8** ")
                    .append(addr).append(" to ").append(ptLlvm).append("*\n");
                sb.append("  ").append(val).append(" = load ").append(ptLlvm)
                    .append(", ").append(ptLlvm).append("* ").append(ptr).append("\n");
            }
            argLoads.add(val);
        }

        StringBuilder argsCsv = new StringBuilder();
        argsCsv.append("i8* %obj");
        for (int i = 0; i < argLoads.size(); i++) {
            Type pt = paramTypes.get(i);
            String arg = argLoads.get(i);
            // Same C-ABI widening as emitAdaptorForMethod for native overrides.
            if (cAbi && LlvmTypeMapper.toCAbiType(pt) != pt) {
                String wide = "%arg" + i + "_abi";
                sb.append("  ").append(wide)
                    .append(pt == Type.BOOLEAN || pt == Type.CHAR ? " = zext " : " = sext ")
                    .append(LlvmTypeMapper.toLlvmType(pt)).append(" ").append(arg).append(" to i32\n");
                pt = Type.INT;
                arg = wide;
            }
            argsCsv.append(", ").append(LlvmTypeMapper.toLlvmType(pt)).append(" ").append(arg);
        }
        sb.append("  call void @").append(origFuncName)
            .append("(").append(argsCsv).append(")\n");
        if (counted) sb.append("  call void @__jnative_rc_return_born(i8** %root, i32 1, i8* %obj)\n");
        sb.append("  ret i8* %obj\n");
        sb.append("}\n\n");
        return sb.toString();
    }

    private MethodNode findMethod(ClassNode classNode, String name, String descriptor) {
        if (classNode == null || classNode.isExternal()) return null;
        List<? extends MethodNode> jnLoop107 = classNode.getMethods();
        for (MethodNode m : jnLoop107) {
            if (m.getName().equals(name) && m.getDescriptor().equals(descriptor)) return m;
        }
        if (classNode.getSuperName() != null && !classNode.getSuperName().equals("java/lang/Object")) {
            ClassNode superNode = resolver.getClassNode(classNode.getSuperName());
            if (superNode != null && !superNode.isExternal()) {
                return findMethod(superNode, name, descriptor);
            }
        }
        return null;
    }

    public void ensureInterfaceRegistered(String ifaceName) {
        if (ifaceName == null || ifaceName.isEmpty()) return;

        ClassNode cn = resolver.getClassNode(ifaceName);
        if (cn == null || cn.isExternal() || cn.getMethods().isEmpty()) {
            resolver.forceLoadSystemClass(ifaceName);
            cn = resolver.getClassNode(ifaceName);
        }
        if (cn == null || !cn.isInterface()) return;

        prepareLayouts();
        interfaceLayouts.remove(ifaceName);

        synchronized (this) {
            if (!interfaceIds.containsKey(ifaceName)) {
                interfaceIds.put(ifaceName, nextInterfaceId++);
            }
            getOrBuildInterfaceLayout(ifaceName);
        }
    }

    public void ensureClassLayoutBuilt(String className) {
        if (className == null || className.isEmpty()) return;

        ClassNode cn = resolver.getClassNode(className);
        if (cn == null || cn.isExternal()) {
            resolver.forceLoadSystemClass(className);
            cn = resolver.getClassNode(className);
        }
        if (cn == null || cn.isInterface()) return;

        prepareLayouts();
        synchronized (this) {
            classLayouts.remove(className);
            getOrBuildClassLayout(className);
        }
    }
}
