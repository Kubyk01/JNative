package io.github.kubyk01.application.service.analyzer.ssa;

import io.github.kubyk01.application.service.analyzer.dependencyresolver.DependencyResolver;
import io.github.kubyk01.application.service.analyzer.classanalysis.ClassAnalysis;
import io.github.kubyk01.application.service.codegen.NativeOverride;
import io.github.kubyk01.application.service.codegen.llvm.LlvmRuntime;
import io.github.kubyk01.domain.analyzer.dependencyresolver.ClassNode;
import io.github.kubyk01.domain.analyzer.dependencyresolver.MethodNode;
import io.github.kubyk01.domain.analyzer.dependencyresolver.MethodReference;
import io.github.kubyk01.domain.ir.BasicBlock;
import io.github.kubyk01.domain.ir.Function;
import io.github.kubyk01.domain.ir.Instruction;
import io.github.kubyk01.domain.ir.IrBuilder;
import io.github.kubyk01.domain.ir.Module;
import io.github.kubyk01.domain.ir.Opcode;
import io.github.kubyk01.domain.ir.Parameter;
import io.github.kubyk01.domain.ir.Type;
import io.github.kubyk01.util.LlvmUtil;
import lombok.extern.slf4j.Slf4j;
import org.objectweb.asm.ClassReader;
import org.objectweb.asm.ClassVisitor;
import org.objectweb.asm.MethodVisitor;
import org.objectweb.asm.Opcodes;
import reactor.core.scheduler.Scheduler;
import reactor.core.scheduler.Schedulers;

import java.io.IOException;
import java.io.InputStream;
import java.util.ArrayList;
import java.util.HashMap;
import java.util.HashSet;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Map;
import java.util.Set;
import java.util.concurrent.ConcurrentHashMap;

import static io.github.kubyk01.util.LlvmUtil.extractCalleeName;

@Slf4j
public class BytecodeToIr {

    private final DependencyResolver resolver;
    private final ClassAnalysis reachability;
    private final IrBuilder builder = new IrBuilder();
    private final Map<String, Map<String, Set<Integer>>> deadCodeMethods = new ConcurrentHashMap<>();

    private Scheduler scheduler = Schedulers.single();

    /** Mangling of a Java method -> the C override that replaces it. */
    private final Map<String, NativeOverride> overrides = new HashMap<>();
    private final Map<String, List<NativeOverride>> overridesByMember = new HashMap<>();

    public BytecodeToIr(DependencyResolver resolver,
                        ClassAnalysis reachability,
                        List<NativeOverride> nativeOverrides) {
        this.resolver = resolver;
        this.reachability = reachability;
        {
            for (int jnIdx1 = 0; jnIdx1 < nativeOverrides.size(); jnIdx1++) { NativeOverride o = ((List<? extends NativeOverride>) nativeOverrides).get(jnIdx1);
            overrides.put(mangledKey(o), o);
        } }
        for (NativeOverride o : overrides.values()) {
            overridesByMember.computeIfAbsent(o.getClassName() + '.' + o.getMethodName(), k -> new ArrayList<>()).add(o);
        }
    }

    public void setScheduler(Scheduler scheduler) {
        if (scheduler != null) this.scheduler = scheduler;
    }

    public Module translate() {
        // 1. Register every override function up front, before any
        //    Java method is translated. This makes the alias resolvable
        //    from the very first call site that the translator emits.
        Module module = builder.getModule();
        registerOverrides();

        // 2. Translate every reachable method, skipping those that have
        //    an override. Each task gets its own builder so that the
        //    mutable current-function/current-block state is not shared;
        //    the module itself is concurrent.
        ThreadLocal<IrBuilder> builders =
            ThreadLocal.withInitial(() -> new IrBuilder(module));
        Map<String, List<MethodReference>> byOwner = new LinkedHashMap<>();
        for (MethodReference ref : reachability.getMethods()) {
            byOwner.computeIfAbsent(ref.getOwner(), k -> new ArrayList<>()).add(ref);
        }
        LlvmUtil.parallelMapOrdered(
            new ArrayList<>(byOwner.values()), scheduler, refs -> {
                List<MethodReference> translatable = new ArrayList<>(refs.size());
                {
                    for (int jnIdx3 = 0; jnIdx3 < refs.size(); jnIdx3++) { MethodReference ref = ((List<? extends MethodReference>) refs).get(jnIdx3);
                    NativeOverride match = findOverride(ref);
                    if (match != null) {
                        // Alias every reachable overload onto the single C function.
                        String key = LlvmRuntime.mangleMethod(
                            ref.getOwner(), ref.getName(), ref.getDescriptor());
                        Function target = module.getFunction(match.getCFunctionName());
                        module.registerAlias(key, target);
                    } else {
                        translatable.add(ref);
                    }
                } }
                translateMethods(refs.getFirst().getOwner(), translatable, builders.get());
                return null;
            });

        closeOverIrCallees();

        return builder.getModule();
    }

    /**
     * Transitively closes the module with respect to the relation
     * "there is a call to callee in the IR -> callee must be in the module".
     *
     * <p>The main reachability walk runs over bytecode and fills the
     * worklist. It can miss a target in a narrow set of situations — the
     * visitor did not look far enough into a method, the class was still a
     * stub at traversal time, or the caller was synthesized after the walk
     * finished. In each of those cases the caller ends up in the module, its
     * call instruction references the callee by mangled name, and the
     * callee's body is not in the module.</p>
     *
     * <p>The IR itself is a precise record of what is called: every
     * {@code SPECIAL_CALL / STATIC_CALL / CALL} instruction carries the
     * mangled name of its callee in a constant operand, and that name is
     * built by the same
     * {@link io.github.kubyk01.application.service.codegen.llvm.LlvmRuntime#mangleMethod}
     * used for the target function's name. Walking the IR and translating
     * everything that is missing closes the gap without duplicating the
     * bytecode walk.</p>
     *
     * <p>Iterates to a fixed point: a translated callee may itself contain
     * calls to new callees.</p>
     *
     * <p><b>Visibility.</b> This method is {@code public} so that
     * {@link io.github.kubyk01.application.service.analyzer.Analyzer} can
     * invoke it (through {@link #closeOverIrCalleesWithSsa()}) after
     * resurrecting missing {@code <clinit>} functions. The orchestrator
     * drives the initial pass; the analyzer drives the post-resurrection
     * pass. Both walk the same module through the same method, so the
     * reachability invariant "every call target has a body" is enforced
     * from both ends.</p>
     */
    public void closeOverIrCallees() {
        Module module = builder.getModule();
        ThreadLocal<IrBuilder> builders = ThreadLocal.withInitial(() -> new IrBuilder(module));
        int done = 0;
        while (true) {
            List<Function> frontier = new ArrayList<>();
            List<Function> all = module.getFunctions();
            int size = all.size();
            for (int i = done; i < size; i++) {
                Function f = all.get(i);
                if (f.getEntryBlock() != null) frontier.add(f);
            }
            done = size;
            if (frontier.isEmpty()) return;

            List<List<MethodReference>> found = LlvmUtil.parallelMapOrdered(frontier, scheduler, func -> {
                List<MethodReference> out = new ArrayList<>();
                for (BasicBlock block : func.getBlocks()) {
                    for (Instruction inst : block.getInstructions()) {
                        Opcode op = inst.getOpcode();
                        if (op != Opcode.CALL && op != Opcode.STATIC_CALL
                            && op != Opcode.VIRTUAL_CALL && op != Opcode.INTERFACE_CALL
                            && op != Opcode.SPECIAL_CALL) continue;
                        String callee = extractCalleeName(inst);
                        if (callee == null) continue;
                        int dotIdx = callee.lastIndexOf('.');
                        int parenIdx = callee.indexOf('(');
                        if (dotIdx <= 0 || parenIdx <= dotIdx) continue;
                        String owner = callee.substring(0, dotIdx);
                        String methodPart = callee.substring(dotIdx + 1);
                        int localParen = parenIdx - dotIdx - 1;
                        String name = methodPart.substring(0, localParen);
                        String desc = methodPart.substring(localParen);
                        String mangled = LlvmRuntime.mangleMethod(owner, name, desc);
                        if (isResolved(module.getFunction(mangled), mangled)) continue;
                        out.add(new MethodReference(owner, name, desc));
                    }
                }
                return out;
            });

            Map<String, MethodReference> missing = new LinkedHashMap<>();
            for (List<MethodReference> refs : found) {
                for (MethodReference ref : refs) {
                    missing.putIfAbsent(LlvmRuntime.mangleMethod(ref.getOwner(), ref.getName(), ref.getDescriptor()), ref);
                }
            }

            Map<String, List<MethodReference>> byOwner = new LinkedHashMap<>();
            for (Map.Entry<String, MethodReference> e : missing.entrySet()) {
                String mangled = e.getKey();
                MethodReference ref = e.getValue();
                String owner = ref.getOwner();
                if (isResolved(module.getFunction(mangled), mangled)) continue;
                ClassNode cn = resolver.getClassNode(owner);
                if (cn == null || cn.isExternal() || resolver.getClassBytes(owner) == null) {
                    resolver.forceLoadSystemClass(owner);
                    cn = resolver.getClassNode(owner);
                }
                if (cn == null || cn.isExternal()) continue;
                if (isResolved(module.getFunction(mangled), mangled)) continue;
                NativeOverride match = findOverride(ref);
                if (match != null) {
                    Function target = module.getFunction(match.getCFunctionName());
                    if (target != null) module.registerAlias(mangled, target);
                    continue;
                }
                byOwner.computeIfAbsent(owner, k -> new ArrayList<>()).add(ref);
            }
            if (byOwner.isEmpty() && module.getFunctions().size() == done) return;

            LlvmUtil.parallelMapOrdered(new ArrayList<>(byOwner.entrySet()), scheduler, e -> {
                translateMethods(e.getKey(), e.getValue(), builders.get());
                return null;
            });
        }
    }

    private static boolean isResolved(Function f, String mangled) {
        if (f == null) return false;
        if (f.getEntryBlock() != null) return true;
        return !f.getName().equals(mangled);
    }

    /**
     * Closes over IR callees and applies SSA to every function this call
     * translated.
     *
     * <p>The initial {@link #translate()} pass closes over callees
     * <em>before</em> the orchestrator's SSA loop runs, so the functions
     * it adds are SSA-transformed by that external loop along with the
     * rest of the module. Callers that execute after the loop — most
     * notably
     * {@link io.github.kubyk01.application.service.analyzer.Analyzer}
     * after {@code resurrectRemovedClinits} and
     * {@code ensureReferencedClinitsPresent} have added
     * {@code <clinit>} bodies — cannot rely on that external pass: it
     * has already completed, and any function added afterwards would
     * reach the LLVM emitter without PHIs and without the local-slot
     * renaming that SSA performs.</p>
     *
     * <p>The concrete failure this method exists to close is documented
     * in the fun.txt report. A resurrected
     * {@code java/net/Authenticator$RequestorType.<clinit>} emitted two
     * calls — to the enum constructor
     * {@code <init>(Ljava/lang/String;I)V} and to the synthetic
     * {@code $values()} — neither of which had been translated into the
     * module. Without this pass, the LLVM emitter converted both calls
     * into {@code __jnative_unresolved_slot} traps and the executable
     * aborted before {@code main} had produced any output.</p>
     *
     * <p>The function set is snapshotted before the closure, and only
     * functions that appear in the module <em>after</em> the closure
     * and <em>not before</em> are SSA-transformed. Functions that were
     * already present are left alone: they have already been
     * SSA-transformed by the orchestrator, and re-transforming them
     * would be a no-op at best and a corruption at worst.</p>
     */
    public void closeOverIrCalleesWithSsa() {
        Set<String> preexisting = new HashSet<>();
        List<? extends Function> jnLoop4 = builder.getModule().getFunctions();
        for (Function f : jnLoop4) {
            preexisting.add(f.getName());
        }

        closeOverIrCallees();

        List<Function> fresh = new ArrayList<>();
        List<? extends Function> jnLoop5 = builder.getModule().getFunctions();
        for (Function f : jnLoop5) {
            if (preexisting.contains(f.getName())) continue;
            if (f.getEntryBlock() == null) continue;
            fresh.add(f);
        }
        LlvmUtil.parallelMapOrdered(fresh, scheduler, f -> {
            try {
                new SSATransformer().transform(f);
            } catch (Exception e) {
                log.warn("SSA transform failed for callee {} translated "
                        + "by closeOverIrCalleesWithSsa: {}",
                    f.getName(), e.getMessage());
            }
            return null;
        });
    }

    private NativeOverride findOverride(MethodReference ref) {
        List<NativeOverride> candidates = overridesByMember.get(ref.getOwner() + '.' + ref.getName());
        if (candidates == null) return null;
        for (NativeOverride o : candidates) {
            if (o.getDescriptor() != null
                && !LlvmRuntime.mangleMethod(ref.getOwner(), ref.getName(), o.getDescriptor())
                    .equals(LlvmRuntime.mangleMethod(ref.getOwner(), ref.getName(), ref.getDescriptor()))) continue;
            return o;
        }
        return null;
    }

    private void registerOverrides() {
        Module module = builder.getModule();
        for (NativeOverride o : overrides.values()) {
            if (module.getFunction(o.getCFunctionName()) == null) {
                Function f = new Function(o.getCFunctionName(), o.getReturnType());
                List<? extends Parameter> jnLoop8 = o.toParameters();
                for (Parameter p : jnLoop8) {
                    f.addParameter(p);
                }
                module.addFunction(f);
            }
            Function f = module.getFunction(o.getCFunctionName());
            module.registerAlias(mangledKey(o), f);
        }
    }

    private static String mangledKey(NativeOverride o) {
        return LlvmRuntime.mangleMethod(o.getClassName(), o.getMethodName(),
            o.getDescriptor() != null ? o.getDescriptor() : "()V");
    }

    private void translateMethod(MethodReference methodRef) {
        translateMethod(methodRef, builder);
    }

    private void translateMethod(MethodReference methodRef, IrBuilder ir) {
        translateMethods(methodRef.getOwner(), List.of(methodRef), ir);
    }

    private record PendingMethod(MethodReference ref, boolean isStatic, MethodTranslator translator) {}

    private void translateMethods(String owner, List<MethodReference> refs, IrBuilder ir) {
        Map<String, PendingMethod> pending = new LinkedHashMap<>();
        {
            for (int jnIdx9 = 0; jnIdx9 < refs.size(); jnIdx9++) { MethodReference ref = ((List<? extends MethodReference>) refs).get(jnIdx9);
            PendingMethod p = prepareMethod(ref, ir);
            if (p != null) pending.putIfAbsent(ref.getName() + ref.getDescriptor(), p);
        } }
        if (pending.isEmpty()) return;

        byte[] bytes = resolver.getClassBytes(owner);
        Map<String, Set<Integer>> deadCode = deadCodeMethods
            .computeIfAbsent(owner, k -> DeadCodeFilter.scan(bytes));
        MethodTranslator[] current = new MethodTranslator[1];
        ClassReader reader = new ClassReader(bytes) {
            @Override
            protected void readBytecodeInstructionOffset(int bytecodeOffset) {
                if (current[0] != null) current[0].setCurrentBytecodeOffset(bytecodeOffset);
            }
        };

        Map<String, PendingMethod> remaining = new LinkedHashMap<>(pending);
        Set<String> failed = new HashSet<>();
        while (!remaining.isEmpty()) {
            String[] active = new String[1];
            try {
                reader.accept(new ClassVisitor(Opcodes.ASM9) {
                    @Override
                    public MethodVisitor visitMethod(int access, String mName, String mDesc,
                                                     String signature, String[] exceptions) {
                        String key = mName + mDesc;
                        PendingMethod p = remaining.remove(key);
                        current[0] = p == null ? null : p.translator();
                        active[0] = p == null ? null : key;
                        return p == null ? null : DeadCodeFilter.wrap(p.translator(), deadCode.get(key));
                    }
                }, ClassReader.SKIP_DEBUG);
                break;
            } catch (Exception e) {
                String key = active[0];
                if (key == null) {
                    log.warn("Failed to read class {}: {}", owner, e.getMessage());
                    failed.addAll(remaining.keySet());
                    break;
                }
                log.warn("Failed to translate method {}; falling back to external declaration: {}",
                    pending.get(key).ref(), e.getMessage());
                failed.add(key);
            }
        }

        for (Map.Entry<String, PendingMethod> e : pending.entrySet()) {
            PendingMethod p = e.getValue();
            if (failed.contains(e.getKey()) || p.translator().getCurrentFunction() == null) {
                createExternalFunction(p.ref(), p.isStatic(), ir);
            }
        }
    }

    private PendingMethod prepareMethod(MethodReference methodRef, IrBuilder ir) {
        if ("java/lang/Class".equals(methodRef.getOwner())
            && "getEnumConstantsShared".equals(methodRef.getName())
            && "()[Ljava/lang/Object;".equals(methodRef.getDescriptor())) {
            EnumConstantsSharedEmitter.emit(
                methodRef, ir, resolver, reachability);
            return null;
        }

        MethodNode methodNode = null;
        try {
            String owner = methodRef.getOwner();
            String name = methodRef.getName();
            String desc = methodRef.getDescriptor();

            ClassNode classNode = resolver.getClassNode(owner);
            methodNode = findMethod(classNode, name, desc);
            boolean isStatic = methodNode != null && methodNode.isStatic();

            if (classNode.isExternal()) {
                createExternalFunction(methodRef, isStatic, ir);
                return null;
            }

            if (methodNode != null && methodNode.isNative()) {
                // Find the class that actually declares this native method.
                // The owner string passed in may be an interface, an
                // abstract superclass, or an inner class; the native
                // implementation always lives with the declaring class.
                String[] declaringHolder = new String[1];
                MethodNode declaring = resolver.findMethodInHierarchy(owner, name, desc, declaringHolder);
                String declaringOwner = (declaringHolder[0] != null && !declaringHolder[0].isEmpty())
                        ? declaringHolder[0]
                        : owner;
                if (declaring == null) {
                    declaring = methodNode;
                    declaringOwner = owner;
                }

                // A JNative C file is looked up on the declaring class AND
                // on every enclosing class of the declaring class. This
                // covers the case where a native method is declared on an
                // inner class but implemented in a C file named after the
                // enclosing class.
                String nativeFileOwner = findJNativeFileOwner(declaringOwner);

                String symbolName;
                boolean jni;
                if (nativeFileOwner != null) {
                    // JNative implementation exists — keep the historic
                    // symbol.
                    symbolName = "__jnative_"
                        + LlvmRuntime.mangleMethod(declaringOwner, name, desc);
                    jni = false;
                } else {
                    // No JNative implementation. The linker will resolve
                    // the symbol from a platform .so. JNI naming rules
                    // apply; overloads of the same name get the
                    // "__<mangled-descriptor>" suffix.
                    int overloads = countOverloads(declaringOwner, name);
                    symbolName = LlvmRuntime.toJniSymbolName(declaringOwner, name, desc, overloads);
                    jni = true;
                }

                Function func = new Function(symbolName, declaring.getReturnType());
                func.setOwnerClass(declaringOwner);
                func.setJniNative(jni);
                func.setStaticJniNative(jni && declaring.isStatic());
                if (jni) {
                    func.setJniMethodName(name);
                    func.setJniDescriptor(desc);
                }

                List<Type> allParams = new ArrayList<>();
                if (!declaring.isStatic()) {
                    allParams.add(Type.reference(declaringOwner));
                }
                allParams.addAll(declaring.getParameterTypes());

                int slot = 0;
                for (int i = 0; i < allParams.size(); i++) {
                    Type t = allParams.get(i);
                    func.addParameter(new Parameter(t, slot, i));
                    slot += (t == Type.LONG || t == Type.DOUBLE) ? 2 : 1;
                }
                ir.getModule().addFunction(func);

                // The emitter looks up call targets by the mangled JNative
                // name and by the "__jnative_"-prefixed form. Register both
                // as aliases so the call site resolves to the JNI function
                // without a second lookup.
                String jnativeMangled = LlvmRuntime.mangleMethod(declaringOwner, name, desc);
                ir.getModule().registerAlias(jnativeMangled, func);
                ir.getModule().registerAlias("__jnative_" + jnativeMangled, func);

                // Also alias under the original owner, in case the emitter
                // walks through the un-resolved method reference.
                if (!declaringOwner.equals(owner)) {
                    String originalMangled = LlvmRuntime.mangleMethod(owner, name, desc);
                    ir.getModule().registerAlias(originalMangled, func);
                    ir.getModule().registerAlias("__jnative_" + originalMangled, func);
                }
                return null;
            }

            if (methodNode == null || methodNode.isAbstract()) {
                // ------------------------------------------------------------------
                // Abstract declarations and methods missing from the
                // hierarchy have neither bytecode nor a C implementation.
                //
                // Creating an external Function stub for them — as the
                // previous revision did — puts a symbol into the module
                // that has a declare but no define. Every vtable or
                // itable entry that references it then fails to resolve
                // at link time with:
                //
                //
                // The concrete failures this avoids:
                //
                //   * every abstract method of java.io.FileSystem
                //     (getSeparator, getPathSeparator, normalize, resolve,
                //      canonicalize, prefixLength, getDefaultParent,
                //      fromURIPath, isAbsolute, isInvalid,
                //      getBooleanAttributes, checkAccess,
                //      getLastModifiedTime, getLength, delete, list, ...)
                //     — java.io.FileSystem is abstract but reaches the
                //     class map, so a vtable is emitted for it and every
                //     slot is resolved by name;
                //
                //   * every abstract method of java.io.ClassCache
                //     (computeValue, …);
                //
                //   * java.util.Comparator.equals(Object), which is
                //     redeclared abstract in the Comparator interface and
                //     therefore appears in the itable of every lambda that
                //     implements Comparator;
                //
                //   * jdk.internal.classfile.ClassfileTransform.resolve,
                //     an abstract interface method that appears in the
                //     itable of every lambda that implements
                //     ClassfileTransform;
                //
                //   * every abstract method that the interface-
                //     implementation closure or the virtual-dispatch
                //     fixed point drags into the reachable set.
                //
                // The correct behaviour is to leave such methods
                // untranslated. LlvmGlobalEmitter.resolveVtableEntry
                // treats an unresolvable slot as an unresolved thunk that
                // calls __jnative_unresolved_slot, and that trap fires
                // only when a reachable call site actually dispatches
                // through the slot at runtime. This is strictly better
                // than a link-time failure: the module builds, and any
                // actual call to a missing implementation produces a
                // diagnostic that names the exact slot.
                // ------------------------------------------------------------------
                log.debug("Skipping abstract or missing method {} — no IR "
                        + "stub will be created; any vtable/itable reference "
                        + "will resolve to a diagnostic thunk at emission time",
                    methodRef);
                return null;
            }

            byte[] bytes = resolver.getClassBytes(owner);
            if (bytes == null) {
                // Try one more time — the class may have been loaded via
                // reflection earlier and not yet replaced by its real
                // bytecode-backed ClassNode.
                resolver.forceLoadSystemClass(owner);
                bytes = resolver.getClassBytes(owner);
            }
            if (bytes == null) {
                // Do NOT emit a declaration without a body: the linker
                // would fail with an undefined-symbol error.  Skipping the
                // method leaves the mangled name out of the module, and the
                // LLVM emitter will skip any call to it.
                log.warn("No bytecode for class {}; method {}.{}{} will "
                        + "be skipped (no body emitted)",
                    owner, owner, name, desc);
                return null;
            }

            MethodTranslator translator = new MethodTranslator(
                    methodRef, methodNode.isStatic(), ir, resolver);

            return new PendingMethod(methodRef, methodNode.isStatic(), translator);
        } catch (Exception e) {
            log.warn("Failed to translate method {}; falling back to external declaration: {}",
                methodRef, e.getMessage());
            boolean isStatic = methodNode != null && methodNode.isStatic();
            createExternalFunction(methodRef, isStatic, ir);
            return null;
        }
    }

    /**
     * Walks the declaring class and every enclosing class of an inner class,
     * returning the first internal name whose JNative C file exists on the
     * classpath. Returns null when no C file is found.
     */
    private String findJNativeFileOwner(String declaringOwner) {
        String candidate = declaringOwner;
        while (candidate != null && !candidate.isEmpty()) {
            String base = candidate.startsWith("java/")
                ? "jnative/" + candidate.substring("java/".length())
                : "jnative/" + candidate;

            // 1. Exact match: Foo.c
            if (resourceExists(base + ".c")) return candidate;

            // 2. JDK convention: FooSupport.c (Continuation +
            //    ContinuationSupport, IntegerPolynomial +
            //    IntegerPolynomial1305, ...)
            if (resourceExists(base + "Support.c")) return candidate;

            int dollar = candidate.lastIndexOf('$');
            if (dollar < 0) break;
            candidate = candidate.substring(0, dollar);
        }
        return null;
    }

    private static boolean resourceExists(String resourcePath) {
        try (InputStream is = Thread.currentThread().getContextClassLoader()
                .getResourceAsStream(resourcePath)) {
            return is != null;
        } catch (IOException ignored) {
            return false;
        }
    }

    /**
     * Number of methods named {@code name} declared by {@code owner}.
     * Used to decide whether the JNI symbol needs the {@code __<desc>}
     * overload suffix. Returns 1 when the class is unknown, which keeps
     * the unsuffixed JNI form — the common case.
     */
    private int countOverloads(String owner, String name) {
        ClassNode cn = resolver.getClassNode(owner);
        if (cn == null) {
            return 1;
        }
        int n = 0;
        List<? extends MethodNode> jnLoop11 = cn.getMethods();
        for (MethodNode mn : jnLoop11) {
            if (mn.getName().equals(name)) {
                n++;
            }
        }
        return Math.max(n, 1);
    }

    private MethodNode findMethod(ClassNode classNode, String name, String desc) {
        List<? extends MethodNode> jnLoop12 = classNode.getMethods();
        for (MethodNode m : jnLoop12) {
            if (m.getName().equals(name) && m.getDescriptor().equals(desc)) {
                return m;
            }
        }
        if (classNode.getSuperName() != null) {
            ClassNode superNode = resolver.getClassNode(classNode.getSuperName());
            if (superNode != null && !superNode.isExternal()) {
                return findMethod(superNode, name, desc);
            }
        }
        return null;
    }

    private Function createExternalFunction(MethodReference ref, boolean isStatic,
                                            IrBuilder ir) {
        Type retType = TypeResolver.descToReturnType(ref.getDescriptor());
        List<Type> paramTypes = TypeResolver.descToParamTypes(ref.getDescriptor());
        List<Type> allParams = new ArrayList<>();
        if (!isStatic) {
            // Instance method: receiver is the first parameter
            allParams.add(Type.reference(ref.getOwner()));
        }
        allParams.addAll(paramTypes);
        String mangledName = LlvmRuntime.mangleMethod(ref.getOwner(), ref.getName(), ref.getDescriptor());
        Function func = new Function(mangledName, retType);
        func.setOwnerClass(ref.getOwner());
        int slot = 0;
        for (int i = 0; i < allParams.size(); i++) {
            Type t = allParams.get(i);
            func.addParameter(new Parameter(t, slot, i));
            slot += (t == Type.LONG || t == Type.DOUBLE) ? 2 : 1;
        }
        ir.getModule().addFunction(func);
        return func;
    }
}