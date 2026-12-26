package io.github.kubyk01.application.service.codegen.llvm;

import io.github.kubyk01.application.service.analyzer.dependencyresolver.DependencyResolver;
import io.github.kubyk01.domain.analyzer.dependencyresolver.FieldNode;
import io.github.kubyk01.domain.ir.BasicBlock;
import io.github.kubyk01.domain.ir.Constant;
import io.github.kubyk01.domain.ir.Function;
import io.github.kubyk01.domain.ir.IndirectBranchTerminator;
import io.github.kubyk01.domain.ir.Instruction;
import io.github.kubyk01.domain.ir.Module;
import io.github.kubyk01.domain.ir.Opcode;
import io.github.kubyk01.domain.ir.ThrowTerminator;
import io.github.kubyk01.domain.ir.TryCatchRange;
import io.github.kubyk01.util.LlvmUtil;
import org.objectweb.asm.Opcodes;
import reactor.core.scheduler.Scheduler;

import java.util.ArrayDeque;
import java.util.ArrayList;
import java.util.BitSet;
import java.util.Collection;
import java.util.Collections;
import java.util.Deque;
import java.util.HashMap;
import java.util.HashSet;
import java.util.IdentityHashMap;
import java.util.List;
import java.util.Map;
import java.util.Set;
import java.util.TreeMap;
import java.util.regex.Pattern;

/**
 * Removes checks whether a class is initialized where that is certain.
 *
 * <p>Nobody can tell when an initializer runs that only computes values and creates objects for its own
 * class. Such classes are initialized before anything else, and never checked. All others are checked once
 * on every way through a method.</p>
 */
final class InitializedClasses {
    private static final int MOST_METHODS = 64;
    private static final int MOST_INSTRUCTIONS = 4000;
    /** Initialized before all others, also without a check. */
    private static final Set<String> BASE = Set.of("jdk/internal/misc/UnsafeConstants", "java/lang/String");
    /** What another class holds in a final field of such a type looks the same at any time, and nothing can change it. */
    private static final Set<String> FIXED = Set.of("Z", "B", "C", "S", "I", "J", "F", "D", "Ljava/lang/String;",
            "Ljava/lang/Class;", "Ljava/lang/Boolean;", "Ljava/lang/Character;", "Ljava/lang/Byte;", "Ljava/lang/Short;",
            "Ljava/lang/Integer;", "Ljava/lang/Long;", "Ljava/lang/Float;", "Ljava/lang/Double;",
            "Ljdk/internal/misc/Unsafe;");
    private static final Pattern QUIET_NATIVES = Pattern.compile("(?:__jnative_)?fn_(?:"
            + "jdk_internal_misc_Unsafe_(?!park|unpark).*|jdk_internal_misc_CDS_.*|\\w+_registerNatives___V"
            + "|java_lang_Class_(?:desiredAssertionStatus0|getPrimitiveClass|isArray|isPrimitive|isInterface|isHidden"
            + "|getSuperclass|getComponentType)__.*"
            + "|java_lang_StringUTF16_isBigEndian___Z|java_lang_Object_(?:getClass|hashCode)___.*"
            + "|java_lang_System_(?:arraycopy|identityHashCode)__.*|java_lang_String_intern___.*"
            + "|java_lang_Runtime_availableProcessors___I|java_lang_(?:Float|Double|Math|StrictMath)_.*)");

    private final Module module;
    private final DependencyResolver resolver;
    private final Map<String, String> classOf = new TreeMap<>();    // of a wrapper
    private final Map<String, String> wrapperOf = new HashMap<>();
    private final Map<String, String> superOf = new HashMap<>();    // from wrapper to wrapper

    private InitializedClasses(Module module, DependencyResolver resolver) {
        this.module = module;
        this.resolver = resolver;
        for (Function f : module.getFunctions()) {
            if (!LlvmUtil.isLazyClinitWrapper(f.getName()) || f.getEntryBlock() == null || f.getOwnerClass() == null) continue;
            classOf.put(f.getName(), f.getOwnerClass());
            wrapperOf.put(f.getOwnerClass(), f.getName());
            for (BasicBlock b : f.getBlocks())
                for (Instruction i : b.getInstructions()) if (checked(i) != null) superOf.put(f.getName(), checked(i));
        }
    }

    /**
     * Returns the initializers to run before any other code, in this order. With {@code running} the methods are for
     * a program that runs already: only the classes it initialized first need no check.
     */
    static List<String> apply(Module module, DependencyResolver resolver, Scheduler scheduler, LlvmGlobalEmitter.Plan running) {
        InitializedClasses pass = new InitializedClasses(module, resolver);
        List<String> first = running == null ? pass.initializedFirst(scheduler)
                : running.initializedFirst().stream().filter(pass.classOf::containsKey).toList();
        Set<String> certain = new HashSet<>(first);
        List<Function> functions = new ArrayList<>();
        for (Function f : module.getFunctions()) if (f.getEntryBlock() != null && !pass.classOf.containsKey(f.getName())) functions.add(f);
        List<int[]> counts = LlvmUtil.parallelMapOrdered(functions, scheduler, f -> pass.removeFrom(f, certain));
        int[] sum = new int[3];
        for (int[] c : counts) for (int k = 0; k < 3; k++) sum[k] += c[k];
        System.out.println("Class checks: " + sum[0] + ", removed " + sum[1] + " of " + first.size()
                + " class(es) initialized first and " + sum[2] + " repeated one(s).");
        return first;
    }

    private static String checked(Instruction i) {
        return i.getOpcode() == Opcode.STATIC_CALL && i.getOperands().size() == 1
                && i.getOperands().getFirst() instanceof Constant c && c.getValue() instanceof String s
                && LlvmUtil.isLazyClinitWrapper(s) ? s : null;
    }

    // ------------------------------------------------------------------ initializers that can run at any time

    private List<String> initializedFirst(Scheduler scheduler) {
        List<String> wrappers = new ArrayList<>(classOf.keySet());
        List<Set<String>> found = LlvmUtil.parallelMapOrdered(wrappers, scheduler, w -> {
            Set<String> needs = needsOf(classOf.get(w));
            return needs != null ? needs : Set.of("");
        });
        Map<String, Set<String>> open = new TreeMap<>();
        for (int i = 0; i < wrappers.size(); i++) if (!found.get(i).contains("")) open.put(wrappers.get(i), found.get(i));
        List<String> order = new ArrayList<>();
        Set<String> done = new HashSet<>();
        for (boolean more = true; more; ) {
            more = false;
            for (var it = open.entrySet().iterator(); it.hasNext(); ) {
                var e = it.next();
                if (!done.containsAll(e.getValue())) continue;
                order.add(e.getKey());
                done.add(e.getKey());
                it.remove();
                more = true;
            }
        }
        return order;
    }

    /** The checks of other classes that the initializer leads to, or null if it must not run early. */
    private Set<String> needsOf(String owner) {
        Set<String> needs = new HashSet<>();
        String own = wrapperOf.get(owner);
        if (superOf.containsKey(own)) needs.add(superOf.get(own));
        Set<Function> seen = Collections.newSetFromMap(new IdentityHashMap<>());
        Deque<Function> work = new ArrayDeque<>();
        Function initializer = module.getFunction(LlvmRuntime.mangleMethod(owner, "<clinit>", "()V"));
        if (initializer == null || initializer.getEntryBlock() == null) return null;
        seen.add(initializer);
        work.add(initializer);
        int size = 0;
        boolean neverFails = LlvmUtil.isSystemClassName(owner);
        while (!work.isEmpty()) {
            Function f = work.poll();
            for (BasicBlock b : f.getBlocks()) {
                size += b.getInstructions().size();
                if (b.getTerminator() instanceof ThrowTerminator && neverFails) continue;
                if (b.getTerminator() instanceof ThrowTerminator || b.getTerminator() instanceof IndirectBranchTerminator) return null;
                for (Instruction i : b.getInstructions()) {
                    if (!isQuiet(i, owner, needs, seen, work)) return null;
                }
            }
            if (seen.size() > MOST_METHODS || size > MOST_INSTRUCTIONS) return null;
        }
        needs.remove(own);
        return needs;
    }

    private boolean isQuiet(Instruction i, String owner, Set<String> needs, Set<Function> seen, Deque<Function> work) {
        switch (i.getOpcode()) {
            case ADD, SUB, MUL, DIV, REM, EQ, NE, LT, LE, GT, GE, AND, OR, XOR, SHL, SHR, USHR, CAST, LOAD, STORE,
                 GET_FIELD, PUT_FIELD, NEW, NEW_ARRAY, MULTI_NEW_ARRAY, INSTANCEOF, CHECKCAST, ARRAYLENGTH,
                 ALOAD, ASTORE, NOP, PHI, SELECT, FREE -> {
                return true;
            }
            case GET_STATIC, PUT_STATIC -> {
                FieldNode field = fieldOf(i);
                if (field == null) return false;
                if (field.getOwner().equals(owner)) return true;
                if (i.getOpcode() == Opcode.PUT_STATIC || (field.getAccess() & Opcodes.ACC_FINAL) == 0
                        || !FIXED.contains(field.getDescriptor())) return false;
                String wrapper = wrapperOf.get(field.getOwner());
                if (wrapper != null) needs.add(wrapper);
                return wrapper != null || BASE.contains(field.getOwner());
            }
            case STATIC_CALL, SPECIAL_CALL, CALL -> {
                String wrapper = checked(i);
                if (wrapper != null) {
                    needs.add(wrapper);
                    return true;
                }
                String callee = LlvmUtil.extractCalleeName(i);
                return callee != null && !i.isPolymorphicSignature() && follow(callee, seen, work);
            }
            case VIRTUAL_CALL -> {
                String callee = LlvmUtil.extractCalleeName(i);
                if (callee == null || i.isPolymorphicSignature()) return false;
                Collection<String> targets = resolver.dispatchTargets(callee);
                return targets.size() == 1 && follow(targets.iterator().next(), seen, work);
            }
            case INVOKEDYNAMIC -> {
                return LlvmUtil.isLambdaCreation(i);
            }
            default -> {
                return false;
            }
        }
    }

    private boolean follow(String callee, Set<Function> seen, Deque<Function> work) {
        Function f = module.getFunction(callee);
        if (f == null) f = module.getFunction(LlvmRuntime.mangleCallable(callee));
        if (f == null || f.getEntryBlock() == null) return QUIET_NATIVES.matcher(f == null ? callee : f.getName()).matches();
        // It first asks whether the VM has booted, but the answer is the same before.
        if (f.getName().equals("fn_java_lang_Class_desiredAssertionStatus___Z")) return true;
        if (seen.add(f)) work.add(f);
        return true;
    }

    private FieldNode fieldOf(Instruction i) {
        if (i.getOperands().isEmpty() || !(i.getOperands().getFirst() instanceof Constant c)
                || !(c.getValue() instanceof String field)) return null;
        int dot = field.lastIndexOf('.');
        if (dot <= 0) return null;
        FieldNode node = resolver.getField(field.substring(0, dot), field.substring(dot + 1));
        return node != null && node.getOwner() != null ? node : null;
    }

    // ------------------------------------------------------------------ checks within one method

    /** Returns how many checks there were, and how many went for each of the two reasons. */
    private int[] removeFrom(Function f, Set<String> certain) {
        int[] counts = new int[3];
        Map<String, Integer> ids = new HashMap<>();
        int left = 0;
        for (BasicBlock b : f.getBlocks()) {
            for (Instruction i : b.getInstructions()) {
                String w = checked(i);
                if (w == null) continue;
                counts[0]++;
                if (certain.contains(w)) {
                    counts[1]++;
                } else {
                    ids.putIfAbsent(w, ids.size());
                    left++;
                }
            }
        }
        if (counts[1] > 0) {
            for (BasicBlock b : f.getBlocks()) b.getInstructions().removeIf(i -> checked(i) != null && certain.contains(checked(i)));
        }
        if (left < 2) return counts;

        List<BasicBlock> blocks = f.getBlocks();
        Map<BasicBlock, List<BasicBlock>> before = new IdentityHashMap<>();
        Set<BasicBlock> unknown = Collections.newSetFromMap(new IdentityHashMap<>());
        Set<String> handlers = new HashSet<>();
        if (f.getTryCatchRanges() != null) for (TryCatchRange r : f.getTryCatchRanges()) handlers.add(r.handlerBlock);
        for (BasicBlock b : blocks) {
            if (b.getTerminator() instanceof IndirectBranchTerminator) return counts;
            if (b.getTerminator() != null)
                for (BasicBlock s : b.getTerminator().getTargets()) before.computeIfAbsent(s, k -> new ArrayList<>()).add(b);
            unknown.addAll(b.getExceptionalSuccessors());
        }
        unknown.add(f.getEntryBlock());
        for (BasicBlock b : blocks) if (!before.containsKey(b) || handlers.contains(b.getLabel())) unknown.add(b);

        Map<BasicBlock, BitSet> known = new IdentityHashMap<>();    // at the end of each block
        BitSet all = new BitSet();
        all.set(0, ids.size());
        for (BasicBlock b : blocks) known.put(b, (BitSet) all.clone());
        for (boolean changed = true; changed; ) {
            changed = false;
            for (BasicBlock b : blocks) {
                BitSet now = atStart(b, before, unknown, known, all);
                for (Instruction i : b.getInstructions()) learn(i, ids, now);
                if (!now.equals(known.get(b))) {
                    known.put(b, now);
                    changed = true;
                }
            }
        }
        for (BasicBlock b : blocks) {
            BitSet now = atStart(b, before, unknown, known, all);
            for (var it = b.getInstructions().iterator(); it.hasNext(); ) {
                Instruction i = it.next();
                String w = checked(i);
                if (w == null) continue;
                if (now.get(ids.get(w))) {
                    it.remove();
                    counts[2]++;
                } else {
                    learn(i, ids, now);
                }
            }
        }
        return counts;
    }

    private static BitSet atStart(BasicBlock b, Map<BasicBlock, List<BasicBlock>> before, Set<BasicBlock> unknown,
                                  Map<BasicBlock, BitSet> known, BitSet all) {
        if (unknown.contains(b)) return new BitSet();
        BitSet now = (BitSet) all.clone();
        for (BasicBlock p : before.get(b)) now.and(known.getOrDefault(p, new BitSet()));
        return now;
    }

    // The initializer of a class has run those of its superclasses before.
    private void learn(Instruction i, Map<String, Integer> ids, BitSet now) {
        for (String w = checked(i); w != null; w = superOf.get(w)) if (ids.containsKey(w)) now.set(ids.get(w));
    }
}
