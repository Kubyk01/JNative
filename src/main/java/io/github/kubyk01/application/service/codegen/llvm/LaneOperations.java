package io.github.kubyk01.application.service.codegen.llvm;

import io.github.kubyk01.application.service.optimizer.VectorLanes;
import io.github.kubyk01.domain.ir.Constant;
import io.github.kubyk01.domain.ir.Type;

import java.util.List;
import java.util.Map;
import java.util.function.BinaryOperator;
import java.util.function.Consumer;
import java.util.function.UnaryOperator;

/**
 * LLVM's instructions for vectors that {@link VectorLanes} keeps in registers. The lanes are always {@link #TYPE}
 * between the operations, whatever they are made of.
 */
final class LaneOperations {

    static final String TYPE = "<4 x double>", ZERO = "zeroinitializer";

    /** How many lanes of which type. */
    private record Shape(int lanes, String type, String name) {
        boolean floating() {
            return type.equals("double") || type.equals("float");
        }

        String all() {
            return "<" + lanes + " x " + type + ">";
        }

        int bytes() {
            return 32 / lanes;
        }
    }

    private static final Map<String, Shape> SHAPES = Map.of("D", new Shape(4, "double", "f64"), "F", new Shape(8, "float", "f32"),
        "J", new Shape(4, "i64", "i64"), "I", new Shape(8, "i32", "i32"), "S", new Shape(16, "i16", "i16"), "B", new Shape(32, "i8", "i8"));

    static final String DECLARATIONS = declarations();

    private final StringBuilder out;
    private final UnaryOperator<String> names;
    private final Consumer<String> slots;
    private final BinaryOperator<String> decoded;
    private final java.util.function.Function<Constant, String> constants;
    private final int payload;

    /**
     * @param names   makes a new name from a prefix
     * @param slots   takes the declaration of a stack slot
     * @param decoded appends the load of the reference at an address; gets the address and a name for the result, or null
     * @param payload offset of a vector's array
     */
    LaneOperations(StringBuilder out, UnaryOperator<String> names, Consumer<String> slots, BinaryOperator<String> decoded,
            java.util.function.Function<Constant, String> constants, int payload) {
        this.out = out;
        this.names = names;
        this.slots = slots;
        this.decoded = decoded;
        this.constants = constants;
        this.payload = payload;
    }

    private static String declarations() {
        StringBuilder d = new StringBuilder("declare i8* @__jnative_lanes_new(i8*, i8*, i32, i32)\n");
        for (String letter : List.of("D", "F", "J", "I", "S", "B")) {
            Shape s = SHAPES.get(letter);
            String v = s.all(), end = ".v" + s.lanes() + s.name();
            if (s.floating()) {
                for (String f : List.of("minimum", "maximum")) d.append("declare ").append(v).append(" @llvm.").append(f).append(end).append('(').append(v).append(", ").append(v).append(")\n");
                for (String f : List.of("fabs", "sqrt")) d.append("declare ").append(v).append(" @llvm.").append(f).append(end).append('(').append(v).append(")\n");
                d.append("declare ").append(v).append(" @llvm.fma").append(end).append('(').append(v).append(", ").append(v).append(", ").append(v).append(")\n");
                for (String f : List.of("fadd", "fmul")) d.append("declare ").append(s.type()).append(" @llvm.vector.reduce.").append(f).append(end).append('(').append(s.type()).append(", ").append(v).append(")\n");
                for (String f : List.of("fminimum", "fmaximum")) d.append("declare ").append(s.type()).append(" @llvm.vector.reduce.").append(f).append(end).append('(').append(v).append(")\n");
            } else {
                for (String f : List.of("smin", "smax")) d.append("declare ").append(v).append(" @llvm.").append(f).append(end).append('(').append(v).append(", ").append(v).append(")\n");
                d.append("declare ").append(v).append(" @llvm.abs").append(end).append('(').append(v).append(", i1)\n");
                for (String f : List.of("add", "mul", "smin", "smax", "and", "or", "xor")) d.append("declare ").append(s.type()).append(" @llvm.vector.reduce.").append(f).append(end).append('(').append(v).append(")\n");
            }
        }
        return d.toString();
    }

    private void line(String text) {
        out.append("  ").append(text).append('\n');
    }

    private String value(String text) {
        String name = names.apply("lane");
        line(name + " = " + text);
        return name;
    }

    private void label(String name) {
        out.append(name, 1, name.length()).append(":\n");
    }

    /** @param name after the prefix; @param a the operands; @param types LLVM's types of them; @param result name for the result, or null */
    void emit(String name, List<String> a, List<String> types, String result) {
        String letter = name.substring(0, 1), what = name.substring(2);
        Shape s = SHAPES.get(letter);
        String v = s.all(), end = ".v" + s.lanes() + s.name();
        switch (what) {
            case "of" -> {
                String slot = slot(TYPE, 32, ZERO), done = names.apply("lanes_done");
                whenLanes(letter, a.getFirst(), done);
                String data = data(a.getFirst());
                line("store " + TYPE + " " + value("load " + TYPE + ", " + TYPE + "* " + data + ", align 8") + ", " + TYPE + "* " + slot);
                line("br label " + done);
                label(done);
                line(result + " = load " + TYPE + ", " + TYPE + "* " + slot);
            }
            case "mark" -> {
                String slot = slot("i8*", 8, a.getFirst()), done = names.apply("lanes_done");
                whenLanes(letter, a.getFirst(), done);
                line("store i8* " + mark(letter) + ", i8** " + slot);
                line("br label " + done);
                label(done);
                line(result + " = load i8*, i8** " + slot);
            }
            case "object" -> {
                String slot = slot("i8*", 8, a.get(1)), make = names.apply("lanes_make"), done = names.apply("lanes_done");
                line("br i1 " + value("icmp eq i8* " + a.get(1) + ", " + mark(letter)) + ", label " + make + ", label " + done);
                label(make);
                String made = value("call i8* @__jnative_lanes_new(i8* " + vtable(letter) + ", i8* " + constants.apply(new Constant(Type.reference("java/lang/Class"), "[" + letter))
                    + ", i32 " + s.lanes() + ", i32 " + s.bytes() + ")");
                line("store " + TYPE + " " + a.getFirst() + ", " + TYPE + "* " + data(made) + ", align 8");
                line("store i8* " + made + ", i8** " + slot);
                line("br label " + done);
                label(done);
                line(result + " = load i8*, i8** " + slot);
            }
            case "index" -> line(result + " = icmp ult i32 " + a.getFirst() + ", " + s.lanes());
            case "fits" -> {
                String slot = slot("i1", 1, "false"), there = names.apply("lanes_array"), done = names.apply("lanes_done");
                line("br i1 " + value("icmp ne i8* " + a.getFirst() + ", null") + ", label " + there + ", label " + done);
                label(there);
                String length = value("load i32, i32* " + value("bitcast i8* " + value("getelementptr i8, i8* " + a.getFirst() + ", i64 " + JNativeLayout.JAVA_ARR_LENGTH_OFFSET) + " to i32*") + LlvmFunctionEmitter.LOADED_LENGTH);
                // The last place where a vector fits; less than 0 if none does.
                String last = value("sub nsw i32 " + length + ", " + s.lanes());
                line("store i1 " + value("and i1 " + value("icmp sge i32 " + a.get(1) + ", 0") + ", " + value("icmp sle i32 " + a.get(1) + ", " + last)) + ", i1* " + slot);
                line("br label " + done);
                label(done);
                line(result + " = load i1, i1* " + slot);
            }
            case "get" -> line(result + " = load " + TYPE + ", " + TYPE + "* " + element(s, a.get(0), a.get(1)) + ", align " + s.bytes());
            case "put" -> line("store " + TYPE + " " + a.getFirst() + ", " + TYPE + "* " + element(s, a.get(1), a.get(2)) + ", align " + s.bytes());
            case "all" -> line(result + " = bitcast " + v + " " + all(s, a.getFirst(), types.getFirst()) + " to " + TYPE);
            case "lane" -> line(result + " = extractelement " + v + " " + lanes(s, a.getFirst()) + ", i32 " + a.get(1));
            default -> {
                if (what.startsWith("reduce_")) {
                    String by = what.substring(7), x = v + " " + lanes(s, a.getFirst());
                    String function = s.floating() ? switch (by) {
                        case "add" -> "fadd";
                        case "mul" -> "fmul";
                        default -> by.equals("min") ? "fminimum" : "fmaximum";
                    } : by.equals("min") || by.equals("max") ? "s" + by : by;
                    // In order: another one rounds differently.
                    String start = function.equals("fadd") ? s.type() + " 0.0, " : function.equals("fmul") ? s.type() + " 1.0, " : "";
                    line(result + " = call " + s.type() + " @llvm.vector.reduce." + function + end + "(" + start + x + ")");
                    return;
                }
                boolean one = what.endsWith("1");
                String op = one ? what.substring(0, what.length() - 1) : what, x = lanes(s, a.getFirst());
                String y = a.size() < 2 ? null : one ? all(s, a.get(1), types.get(1)) : lanes(s, a.get(1));
                String made = switch (op) {
                    case "add", "sub", "mul", "div" -> value((s.floating() ? "f" : "") + op + " " + v + " " + x + ", " + y);
                    case "and", "or" -> value(op + " " + v + " " + x + ", " + y);
                    case "min", "max" -> value("call " + v + " @llvm." + (s.floating() ? op + "imum" : "s" + op) + end + "(" + v + " " + x + ", " + v + " " + y + ")");
                    case "neg" -> value(s.floating() ? "fneg " + v + " " + x : "sub " + v + " " + ZERO + ", " + x);
                    case "abs" -> value("call " + v + " @llvm." + (s.floating() ? "fabs" + end + "(" + v + " " + x + ")" : "abs" + end + "(" + v + " " + x + ", i1 false)"));
                    case "sqrt" -> value("call " + v + " @llvm.sqrt" + end + "(" + v + " " + x + ")");
                    case "fma" -> value("call " + v + " @llvm.fma" + end + "(" + v + " " + x + ", " + v + " " + y + ", " + v + " " + lanes(s, a.get(2)) + ")");
                    default -> throw new IllegalStateException("unknown operation on lanes: " + name);
                };
                line(result + " = bitcast " + v + " " + made + " to " + TYPE);
            }
        }
    }

    private String slot(String type, int align, String start) {
        String name = names.apply("lanes_slot");
        slots.accept("  " + name + " = alloca " + type + ", align " + align + "\n");
        line("store " + type + " " + start + ", " + type + "* " + name);
        return name;
    }

    private String lanes(Shape s, String x) {
        return s.type().equals("double") ? x : value("bitcast " + TYPE + " " + x + " to " + s.all());
    }

    /** The number in each lane. An int stands for a short or a byte too. */
    private String all(Shape s, String x, String type) {
        if (!type.equals(s.type())) x = value("trunc " + type + " " + x + " to " + s.type());
        String first = value("insertelement " + s.all() + " poison, " + s.type() + " " + x + ", i32 0");
        return value("shufflevector " + s.all() + " " + first + ", " + s.all() + " poison, <" + s.lanes() + " x i32> zeroinitializer");
    }

    private String vtable(String letter) {
        return constants.apply(new Constant(Type.reference("__llvm_vtable_ptr__"), VectorLanes.classOf(letter)));
    }

    private String mark(String letter) {
        return constants.apply(new Constant(Type.reference("java/lang/Class"), VectorLanes.classOf(letter)));
    }

    /** What follows runs if the object is a vector of 32 bytes. */
    private void whenLanes(String letter, String object, String otherwise) {
        String there = names.apply("lanes_object"), is = names.apply("lanes_yes");
        line("br i1 " + value("icmp ne i8* " + object + ", null") + ", label " + there + ", label " + otherwise);
        label(there);
        line("br i1 " + value("icmp eq i8* " + decoded.apply(object, null) + ", " + vtable(letter)) + ", label " + is + ", label " + otherwise);
        label(is);
    }

    /** Address of a vector's lanes. */
    private String data(String object) {
        String array = decoded.apply(value("getelementptr i8, i8* " + object + ", i64 " + payload), null);
        return value("bitcast i8* " + value("getelementptr i8, i8* " + array + ", i64 " + JNativeLayout.JAVA_ARR_HDR) + " to " + TYPE + "*");
    }

    private String element(Shape s, String array, String index) {
        String offset = value("shl nuw nsw i64 " + value("zext i32 " + index + " to i64") + ", " + Integer.numberOfTrailingZeros(s.bytes()));
        return value("bitcast i8* " + value("getelementptr i8, i8* " + value("getelementptr i8, i8* " + array + ", i64 " + JNativeLayout.JAVA_ARR_HDR) + ", i64 " + offset) + " to " + TYPE + "*");
    }
}
