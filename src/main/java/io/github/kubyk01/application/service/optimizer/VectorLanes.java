package io.github.kubyk01.application.service.optimizer;

import io.github.kubyk01.application.service.analyzer.dependencyresolver.DependencyResolver;
import io.github.kubyk01.application.service.analyzer.ssa.DominatorTree;
import io.github.kubyk01.domain.ir.BasicBlock;
import io.github.kubyk01.domain.ir.BranchTerminator;
import io.github.kubyk01.domain.ir.CondBranchTerminator;
import io.github.kubyk01.domain.ir.Constant;
import io.github.kubyk01.domain.ir.Function;
import io.github.kubyk01.domain.ir.Instruction;
import io.github.kubyk01.domain.ir.Module;
import io.github.kubyk01.domain.ir.Opcode;
import io.github.kubyk01.domain.ir.Parameter;
import io.github.kubyk01.domain.ir.Temporary;
import io.github.kubyk01.domain.ir.Type;
import io.github.kubyk01.domain.ir.UndefinedValue;
import io.github.kubyk01.domain.ir.Value;
import io.github.kubyk01.util.LlvmUtil;

import java.util.ArrayList;
import java.util.Arrays;
import java.util.Collections;
import java.util.HashMap;
import java.util.HashSet;
import java.util.IdentityHashMap;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Map;
import java.util.Set;
import java.util.regex.Matcher;
import java.util.regex.Pattern;

/**
 * Keeps vectors of {@code jdk.incubator.vector} in registers. Each operation of that package makes an object with an
 * array; a method that computes with vectors needs these objects only where they leave it.
 *
 * <p>Such a value becomes two: its lanes, and a reference that is {@link #mark} while the lanes are valid. Everything
 * else, a vector of another size or null, stays the object it is, and its operations the Java calls they are. So Java
 * decides about everything that is not 32 bytes long, also about what has to be thrown.
 */
public final class VectorLanes {

    /** Followed by the letter of the lanes and the name of the operation, see {@code LaneOperations}. */
    public static final String PREFIX = "__jnative_lanes_";

    private static final String PACKAGE = "jdk/incubator/vector/", ANY = "L" + PACKAGE + "Vector;", SPECIES = "L" + PACKAGE + "VectorSpecies;";
    private static final Map<String, String> LETTERS = Map.of("DoubleVector", "D", "FloatVector", "F", "LongVector", "J",
        "IntVector", "I", "ShortVector", "S", "ByteVector", "B");
    private static final Map<String, String> CLASSES = Map.of("D", PACKAGE + "Double256Vector", "F", PACKAGE + "Float256Vector",
        "J", PACKAGE + "Long256Vector", "I", PACKAGE + "Int256Vector", "S", PACKAGE + "Short256Vector", "B", PACKAGE + "Byte256Vector");
    private static final Set<String> TWO = Set.of("add", "sub", "mul", "min", "max"), FLOATING = Set.of("add", "sub", "mul", "min", "max", "div"),
        INTEGRAL = Set.of("add", "sub", "mul", "min", "max", "and", "or");
    private static final Pattern VECTOR = Pattern.compile("L" + PACKAGE + "\\w*Vector;"), CLASS = Pattern.compile("L([^;]+);");
    private static final Constant ZERO = new Constant(Type.LANES, 0);

    /** The vectors among the operands of a call, and the name of what it does with their lanes. */
    private record Operation(String letter, String name, int[] vectors) {}

    private final Function f;
    private final Set<String> present;
    private final Map<Instruction, Operation> operations = new LinkedHashMap<>();
    /** What can live in registers, with the letter of its lanes: results of operations, and PHIs of these. */
    private final Map<Value, String> letters = new LinkedHashMap<>();
    private final Map<Value, Value[]> pairs = new HashMap<>();
    private Map<BasicBlock, Integer> depths;

    private VectorLanes(Function f, Set<String> present) {
        this.f = f;
        this.present = present;
    }

    /** Class of the vectors whose lanes fit into one value. */
    public static String classOf(String letter) {
        return CLASSES.get(letter);
    }

    private static Constant mark(String letter) {
        return new Constant(Type.reference("java/lang/Class"), CLASSES.get(letter));
    }

    public static void apply(Module module, DependencyResolver resolver) {
        Set<String> owners = new HashSet<>(), present = new HashSet<>();
        for (Function f : module.getFunctions()) if (f.getOwnerClass() != null) owners.add(f.getOwnerClass());
        CLASSES.forEach((letter, name) -> {
            if (owners.contains(name)) present.add(letter);
        });
        if (present.isEmpty()) return;
        Map<String, Boolean> known = new HashMap<>();
        Set<String> holders = new HashSet<>();
        // Small classes with vectors in them, and the methods that work with these or with vectors.
        java.util.function.Predicate<String> holder = name -> known.computeIfAbsent(name, n -> {
            var fields = ValueObjects.fields(resolver, n);
            boolean is = fields != null && fields.stream().anyMatch(x -> VECTOR.matcher(x.getDescriptor()).matches());
            if (is) holders.add(n);
            return is;
        });
        SmallMethodInliner inliner = new SmallMethodInliner(module, resolver, name -> {
            int open = name.indexOf('('), dot = name.lastIndexOf('.', open);
            if (dot < 0 || LlvmUtil.isSystemClassName(name.substring(0, dot))) return false;
            if (holder.test(name.substring(0, dot)) || VECTOR.matcher(name).find()) return true;
            for (Matcher m = CLASS.matcher(name.substring(open)); m.find(); ) if (holder.test(m.group(1))) return true;
            return false;
        });
        List<Function> functions = new ArrayList<>();
        for (Function f : module.getFunctions()) {
            if (f.getOwnerClass() == null || LlvmUtil.isSystemClassName(f.getOwnerClass()) || !IrEdits.simple(f)) continue;
            if (!(inliner.inline(f) | usesVectors(f))) continue;
            IrEdits.forwardCopies(f);
            functions.add(f);
        }
        int objects = 0, methods = 0, kept = 0;
        for (Function f : functions) {
            objects += ValueObjects.replace(resolver, f, holders);
            int n = new VectorLanes(f, present).run();
            kept += n;
            if (n > 0) methods++;
        }
        System.out.println("VectorLanes: " + kept + " vector operation(s) in " + methods + " method(s) stay in registers, "
            + objects + " object(s) replaced by their fields");
    }

    private static boolean usesVectors(Function f) {
        for (BasicBlock b : f.getBlocks()) {
            for (Instruction x : b.getInstructions()) {
                String name = nameOf(x);
                if (name != null && name.startsWith(PACKAGE)) return true;
            }
        }
        return false;
    }

    private static String nameOf(Instruction x) {
        return switch (x.getOpcode()) {
            case VIRTUAL_CALL, SPECIAL_CALL, STATIC_CALL -> LlvmUtil.extractCalleeName(x);
            default -> null;
        };
    }

    /* ---------------------------------------------------------------- what can be in registers */

    private int run() {
        List<Instruction> phis = new ArrayList<>();
        for (BasicBlock b : f.getBlocks()) {
            for (Instruction x : b.getInstructions()) {
                Operation o = operation(x);
                if (o != null) operations.put(x, o);
                if (o != null && isVector(x)) letters.put(x.getResult(), o.letter());
                if (x.getOpcode() == Opcode.PHI && x.getResult() != null && !x.getResult().getType().isPrimitive()) phis.add(x);
            }
        }
        if (operations.isEmpty()) return 0;
        Set<Value> never = compared();
        for (boolean changed = true; changed; ) {
            changed = false;
            for (Instruction phi : phis) {
                if (letters.containsKey(phi.getResult()) || never.contains(phi.getResult())) continue;
                Set<String> all = new HashSet<>();
                for (Value v : phi.getOperands()) if (letters.containsKey(v)) all.add(letters.get(v));
                if (all.size() != 1) continue;
                letters.put(phi.getResult(), all.iterator().next());
                changed = true;
            }
        }
        letters.keySet().removeAll(never);
        for (boolean changed = true; changed; ) {
            changed = false;
            for (Instruction phi : phis) {
                String letter = letters.get(phi.getResult());
                if (letter == null || phi.getOperands().stream().allMatch(v -> letters.getOrDefault(v, letter).equals(letter))) continue;
                letters.remove(phi.getResult());
                changed = true;
            }
            changed |= operations.entrySet().removeIf(e -> {
                Instruction x = e.getKey();
                boolean fits = !isVector(x) || letters.containsKey(x.getResult());
                for (int i : e.getValue().vectors()) fits &= letters.getOrDefault(x.getOperands().get(i), e.getValue().letter()).equals(e.getValue().letter());
                if (!fits && isVector(x)) letters.remove(x.getResult());
                return !fits;
            });
        }
        boolean useful = operations.entrySet().stream().anyMatch(e -> Arrays.stream(e.getValue().vectors())
            .anyMatch(i -> letters.containsKey(e.getKey().getOperands().get(i))));
        if (!useful) return 0;
        rewrite();
        return operations.size();
    }

    private static boolean isVector(Instruction x) {
        return x.getResult() != null && !x.getResult().getType().isPrimitive();
    }

    private static boolean comparesWithNull(Instruction x) {
        return (x.getOpcode() == Opcode.EQ || x.getOpcode() == Opcode.NE) && x.getOperands().stream().anyMatch(IrEdits::isNull);
    }

    /** An object that comes back from registers is another one. So what is compared stays as it is. */
    private Set<Value> compared() {
        Set<Value> out = new HashSet<>();
        for (BasicBlock b : f.getBlocks()) {
            for (Instruction x : b.getInstructions()) {
                switch (x.getOpcode()) {
                    case EQ, NE -> {
                        if (!comparesWithNull(x)) out.addAll(x.getOperands());
                    }
                    case MONITOR_ENTER, MONITOR_EXIT -> out.addAll(x.getOperands());
                    default -> { }
                }
            }
        }
        return out;
    }

    private Operation operation(Instruction x) {
        String name = nameOf(x);
        if (name == null || !name.startsWith(PACKAGE)) return null;
        int open = name.indexOf('('), dot = name.lastIndexOf('.', open);
        String letter = dot < 0 ? null : LETTERS.get(name.substring(PACKAGE.length(), dot));
        if (letter == null || !present.contains(letter)) return null;
        String method = name.substring(dot + 1, open), types = name.substring(open), made = ")L" + name.substring(0, dot) + ";";
        boolean floating = letter.equals("D") || letter.equals("F");
        int[] one = {0}, two = {0, 2}, three = {0, 2, 3}, none = {};
        if (x.getOpcode() == Opcode.STATIC_CALL) {
            return switch (method) {
                case "fromArray" -> types.equals("(" + SPECIES + "[" + letter + "I" + made) ? new Operation(letter, "get", none) : null;
                case "broadcast" -> types.equals("(" + SPECIES + letter + made) ? new Operation(letter, "all", none) : null;
                case "zero" -> types.equals("(" + SPECIES + made) ? new Operation(letter, "zero", none) : null;
                default -> null;
            };
        }
        if (x.getOpcode() != Opcode.VIRTUAL_CALL) return null;
        if ((floating ? FLOATING : INTEGRAL).contains(method)) {
            if (types.equals("(" + ANY + made)) return new Operation(letter, method, two);
            return types.equals("(" + letter + made) ? new Operation(letter, method + "1", one) : null;
        }
        return switch (method) {
            case "neg", "abs" -> types.equals("(" + made) ? new Operation(letter, method, one) : null;
            case "sqrt" -> floating && types.equals("(" + made) ? new Operation(letter, method, one) : null;
            case "fma" -> floating && types.equals("(" + ANY + ANY + made) ? new Operation(letter, method, three) : null;
            case "lane" -> types.equals("(I)" + letter) ? new Operation(letter, method, one) : null;
            case "intoArray" -> types.equals("([" + letter + "I)V") ? new Operation(letter, "put", one) : null;
            case "reduceLanes" -> {
                String by = types.endsWith(")" + letter) && x.getOperands().size() == 3 ? staticField(x.getOperands().get(2)) : null;
                String start = PACKAGE + "VectorOperators.";
                by = by != null && by.startsWith(start) ? by.substring(start.length()).toLowerCase(java.util.Locale.ROOT) : "";
                yield TWO.contains(by) && !by.equals("sub") || !floating && Set.of("and", "or", "xor").contains(by)
                    ? new Operation(letter, "reduce_" + by, one) : null;
            }
            default -> null;
        };
    }

    private static String staticField(Value v) {
        Instruction x = v instanceof Temporary t ? t.getDefiningInstruction() : null;
        return x != null && x.getOpcode() == Opcode.GET_STATIC && x.getOperands().getFirst() instanceof Constant c && c.getValue() != null
            ? c.getValue().toString() : null;
    }

    /* ---------------------------------------------------------------- the two values */

    private void rewrite() {
        depths = IrEdits.depths(f, new DominatorTree(f));
        letters.forEach((v, letter) -> pairs.put(v, new Value[]{new Temporary(Type.LANES), new Temporary(v.getType())}));
        Map<Value, Set<Object>> leaving = leaving();
        for (Map.Entry<Instruction, Operation> e : List.copyOf(operations.entrySet())) compute(e.getKey(), e.getValue());
        List<Instruction> phis = new ArrayList<>();
        for (BasicBlock b : f.getBlocks()) {
            for (Instruction x : b.getInstructions()) if (x.getOpcode() == Opcode.PHI && letters.containsKey(x.getResult())) phis.add(x);
        }
        for (Instruction phi : phis) {
            Value[] own = pairs.get(phi.getResult());
            List<BasicBlock> from = phi.getParent().getPredecessors();
            for (int part = 0; part < 2; part++) {
                Instruction x = new Instruction(Opcode.PHI);
                for (int i = 0; i < from.size(); i++) x.addOperand(pair(phi.getOperands().get(i), letters.get(phi.getResult()))[part]);
                phi.getParent().getInstructions().addFirst(x);
                x.setParent(phi.getParent());
                IrEdits.define(x, (Temporary) own[part]);
            }
        }
        // The reference is null exactly when the vector is.
        for (BasicBlock b : f.getBlocks()) {
            for (Instruction x : b.getInstructions()) {
                if (comparesWithNull(x)) x.getOperands().replaceAll(v -> letters.containsKey(v) ? pairs.get(v)[1] : v);
            }
        }
        leaving.forEach(this::leave);
        for (Instruction phi : phis) phi.getParent().getInstructions().remove(phi);
    }

    /** The lanes of a vector and its reference. */
    private Value[] pair(Value v, String letter) {
        if (IrEdits.isNull(v) || v instanceof UndefinedValue) return new Value[]{ZERO, new Constant(Type.NULL, null)};
        Value[] known = pairs.get(v);
        if (known != null) return known;
        BasicBlock b;
        int at;
        if (v instanceof Parameter) {
            b = f.getEntryBlock();
            at = 0;
        } else {
            Instruction x = ((Temporary) v).getDefiningInstruction();
            b = x.getParent();
            at = x.getOpcode() == Opcode.PHI ? IrEdits.afterPhis(b) : b.getInstructions().indexOf(x) + 1;
        }
        Temporary lanes = IrEdits.add(b, at, lane(letter, "of", v), Type.LANES);
        Temporary object = IrEdits.add(b, at + 1, lane(letter, "mark", v), v.getType());
        known = new Value[]{lanes, object};
        pairs.put(v, known);
        return known;
    }

    private static Instruction lane(String letter, String what, Value... arguments) {
        return IrEdits.call(PREFIX + letter + "_" + what, arguments);
    }

    private BasicBlock block(BasicBlock after) {
        BasicBlock b = IrEdits.block(f, after);
        depths.put(b, depths.getOrDefault(after, 0));
        return b;
    }

    /** The operation on lanes if all its vectors have them, or else the call as it was. */
    private void compute(Instruction call, Operation o) {
        List<Value> given = call.getOperands();
        Value[][] vectors = Arrays.stream(o.vectors()).mapToObj(i -> pair(given.get(i), o.letter())).toArray(Value[][]::new);
        BasicBlock start = call.getParent(), after = IrEdits.split(f, start, start.getInstructions().indexOf(call) + 1);
        depths.put(after, depths.getOrDefault(start, 0));
        start.getInstructions().removeLast();
        BasicBlock slow = block(start), fast = block(start);

        BasicBlock at = start;
        Set<Value> asked = Collections.newSetFromMap(new IdentityHashMap<>());
        for (Value[] v : vectors) {
            if (asked.add(v[1])) at = check(at, IrEdits.make(Opcode.EQ, v[1], mark(o.letter())), slow);
        }
        String own = "L" + PACKAGE;
        int first = call.getOpcode() == Opcode.STATIC_CALL ? 1 : 2;
        if (call.getOpcode() == Opcode.STATIC_CALL) {
            String species = nameOf(call).substring(0, nameOf(call).lastIndexOf('.', nameOf(call).indexOf('('))) + ".SPECIES_256";
            if (!species.equals(staticField(given.get(first)))) {
                Temporary wanted = IrEdits.add(at, IrEdits.make(Opcode.GET_STATIC, new Constant(Type.reference(species), species)), Type.reference(own.substring(1) + "VectorSpecies"));
                at = check(at, IrEdits.make(Opcode.EQ, given.get(first), wanted), slow);
            }
        }
        if (o.name().equals("get")) at = check(at, lane(o.letter(), "fits", given.get(first + 1), given.get(first + 2)), slow);
        if (o.name().equals("put")) at = check(at, lane(o.letter(), "fits", given.get(first), given.get(first + 1)), slow);
        if (o.name().equals("lane")) at = check(at, lane(o.letter(), "index", given.get(first)), slow);
        at.setTerminator(new BranchTerminator(fast));

        List<Value> with = new ArrayList<>();
        for (Value[] v : vectors) with.add(v[0]);
        for (int i = o.name().equals("get") || o.name().equals("all") ? first + 1 : first; i < given.size(); i++) {
            boolean vector = false;
            for (int k : o.vectors()) vector |= k == i;
            if (!vector) with.add(given.get(i));
        }
        if (o.name().startsWith("reduce_")) with.removeLast();
        Temporary result = call.getResult();
        Value quick = o.name().equals("zero") ? ZERO : IrEdits.add(fast, lane(o.letter(), o.name(), with.toArray(Value[]::new)),
            isVector(call) ? Type.LANES : result == null ? null : result.getType());
        fast.setTerminator(new BranchTerminator(after));

        for (int k = 0; k < vectors.length; k++) {
            int i = o.vectors()[k];
            if (letters.containsKey(given.get(i))) given.set(i, IrEdits.add(slow, lane(o.letter(), "object", vectors[k]), given.get(i).getType()));
        }
        boolean vector = isVector(call);
        Temporary answer = IrEdits.add(slow, call, result == null ? null : result.getType());
        slow.setTerminator(new BranchTerminator(after));
        if (vector) {
            Value[] pair = pairs.get(result);
            join(after, fast, (Temporary) pair[0], quick, ZERO);
            join(after, fast, (Temporary) pair[1], mark(o.letter()), answer);
        } else if (result != null) {
            join(after, fast, result, quick, answer);
        }
    }

    private BasicBlock check(BasicBlock at, Instruction test, BasicBlock otherwise) {
        Temporary is = IrEdits.add(at, test, Type.BOOLEAN);
        BasicBlock next = block(at);
        CondBranchTerminator end = new CondBranchTerminator(is, next, otherwise);
        end.setLikely(true);
        at.setTerminator(end);
        return next;
    }

    private static void join(BasicBlock at, BasicBlock fast, Temporary result, Value quick, Value slow) {
        Instruction phi = new Instruction(Opcode.PHI);
        for (BasicBlock p : at.getPredecessors()) phi.addOperand(p == fast ? quick : slow);
        phi.setParent(at);
        at.getInstructions().addFirst(phi);
        IrEdits.define(phi, result);
    }

    /* ---------------------------------------------------------------- objects where they are needed */

    /** Where each value is needed as an object: an instruction, or the end of a block. */
    private Map<Value, Set<Object>> leaving() {
        Map<Value, Set<Object>> out = new LinkedHashMap<>();
        for (Value v : letters.keySet()) out.put(v, Collections.newSetFromMap(new IdentityHashMap<>()));
        for (BasicBlock b : f.getBlocks()) {
            for (Instruction x : b.getInstructions()) {
                if (x.getOpcode() == Opcode.PHI && letters.containsKey(x.getResult()) || comparesWithNull(x)) continue;
                Operation o = operations.get(x);
                for (int i = 0; i < x.getOperands().size(); i++) {
                    Value v = x.getOperands().get(i);
                    if (!letters.containsKey(v)) continue;
                    boolean lanes = false;
                    if (o != null) for (int k : o.vectors()) lanes |= k == i;
                    if (!lanes) out.get(v).add(x);
                }
            }
            for (Value v : IrEdits.operands(b.getTerminator())) if (letters.containsKey(v)) out.get(v).add(b.getTerminator());
        }
        return out;
    }

    private void leave(Value v, Set<Object> places) {
        if (places.isEmpty()) return;
        String letter = letters.get(v);
        Value[] pair = pairs.get(v);
        Instruction own = ((Temporary) pair[1]).getDefiningInstruction();
        Object only = places.size() == 1 ? places.iterator().next() : null;
        boolean once = only instanceof Instruction x && x.getOpcode() != Opcode.PHI || only instanceof io.github.kubyk01.domain.ir.Terminator;
        BasicBlock b = only instanceof Instruction x ? x.getParent() : only instanceof io.github.kubyk01.domain.ir.Terminator t ? t.getBlock() : null;
        once = once && depths.getOrDefault(b, 0) <= depths.getOrDefault(own.getParent(), 0);
        if (!once) b = own.getParent();
        int at = !once ? IrEdits.afterPhis(b) : only instanceof Instruction x ? b.getInstructions().indexOf(x) : b.getInstructions().size();
        Temporary object = IrEdits.add(b, at, lane(letter, "object", pair), v.getType());
        for (Object place : places) {
            if (place instanceof Instruction x) x.getOperands().replaceAll(o -> o == v ? object : o);
            else IrEdits.replace((io.github.kubyk01.domain.ir.Terminator) place, o -> o == v ? object : o);
        }
    }
}
