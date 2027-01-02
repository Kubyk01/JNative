package io.github.kubyk01.application.service.analyzer.dependencyresolver;

import org.objectweb.asm.ClassReader;
import org.objectweb.asm.ClassVisitor;
import org.objectweb.asm.ClassWriter;
import org.objectweb.asm.Label;
import org.objectweb.asm.MethodVisitor;
import org.objectweb.asm.Opcodes;
import org.objectweb.asm.Type;

import java.util.List;
import java.util.Map;
import java.util.Set;

/**
 * HotSpot has instructions for the operations in VectorSupport; their Java code calls a lambda for each lane. Here that
 * code asks a native method first: {@code binaryOp(...)} asks {@code binaryOp0}. Where it returns null, the lambda runs.
 */
final class VectorSupportRewriter {

    static final String CLASS = "jdk/internal/vm/vector/VectorSupport";

    /** The parameters that the native method gets. Classes stay classes, all other references are objects. */
    private static final Map<String, int[]> PARAMETERS = Map.ofEntries(
        Map.entry("unaryOp", new int[]{0, 5, 6}),
        Map.entry("binaryOp", new int[]{0, 5, 6, 7}),
        Map.entry("ternaryOp", new int[]{0, 5, 6, 7, 8}),
        Map.entry("broadcastInt", new int[]{0, 5, 6, 7}),
        Map.entry("reductionCoerced", new int[]{0, 5, 6}),
        Map.entry("extract", new int[]{3, 4}),
        Map.entry("insert", new int[]{3, 4, 5}),
        Map.entry("fromBitsCoerced", new int[]{0, 1, 2, 3, 4}),
        Map.entry("load", new int[]{0, 1, 2, 3, 4}),
        Map.entry("store", new int[]{3, 4, 6}),
        Map.entry("test", new int[]{0, 4}),
        Map.entry("maskReductionCoerced", new int[]{0, 4}),
        Map.entry("compare", new int[]{0, 2, 3, 5, 6, 7}),
        Map.entry("blend", new int[]{4, 5, 6}),
        Map.entry("rearrangeOp", new int[]{5, 6, 7}),
        Map.entry("convert", new int[]{0, 4, 5, 6, 7}));

    private static final Type OBJECT = Type.getObjectType("java/lang/Object");

    private static final String PACKAGE = "jdk/incubator/vector/", VECTOR = "L" + PACKAGE + "Vector;";

    /** The classes of vectors with the type of their lanes. */
    private static final Map<String, Type> VECTORS = Map.of(
        PACKAGE + "DoubleVector", Type.DOUBLE_TYPE, PACKAGE + "FloatVector", Type.FLOAT_TYPE,
        PACKAGE + "LongVector", Type.LONG_TYPE, PACKAGE + "IntVector", Type.INT_TYPE,
        PACKAGE + "ShortVector", Type.SHORT_TYPE, PACKAGE + "ByteVector", Type.BYTE_TYPE);

    private static final Set<String> ALL = Set.of("add", "sub", "mul", "min", "max", "neg", "abs"),
        FLOATING = Set.of("div", "sqrt", "fma"), INTEGRAL = Set.of("and", "or");

    private VectorSupportRewriter() {}

    static byte[] rewrite(byte[] bytes) {
        ClassReader reader = new ClassReader(bytes);
        ClassWriter writer = new ClassWriter(reader, ClassWriter.COMPUTE_MAXS);
        reader.accept(new ClassVisitor(Opcodes.ASM9, writer) {
            @Override
            public MethodVisitor visitMethod(int access, String name, String descriptor, String signature, String[] exceptions) {
                MethodVisitor target = super.visitMethod(access, name, descriptor, signature, exceptions);
                int[] parameters = PARAMETERS.get(name);
                if (parameters == null) return target;
                Type[] all = Type.getArgumentTypes(descriptor);
                Type result = Type.getReturnType(descriptor);
                Type[] some = new Type[parameters.length];
                for (int i = 0; i < some.length; i++) some[i] = simple(all[parameters[i]]);
                String nativeDescriptor = Type.getMethodDescriptor(simple(result), some);
                super.visitMethod(Opcodes.ACC_PRIVATE | Opcodes.ACC_STATIC | Opcodes.ACC_NATIVE, name + "0", nativeDescriptor, null, null).visitEnd();
                return new MethodVisitor(Opcodes.ASM9, target) {
                    @Override
                    public void visitCode() {
                        super.visitCode();
                        for (int p : parameters) {
                            int slot = 0;
                            for (int i = 0; i < p; i++) slot += all[i].getSize();
                            super.visitVarInsn(all[p].getOpcode(Opcodes.ILOAD), slot);
                        }
                        super.visitMethodInsn(Opcodes.INVOKESTATIC, CLASS, name + "0", nativeDescriptor, false);
                        if (result.getSort() != Type.OBJECT) {
                            super.visitInsn(result.getOpcode(Opcodes.IRETURN));
                            /* What follows is never reached, and does not have to. */
                            super.visitFrame(Opcodes.F_SAME, 0, null, 0, null);
                            return;
                        }
                        Label java = new Label();
                        super.visitInsn(Opcodes.DUP);
                        super.visitJumpInsn(Opcodes.IFNULL, java);
                        super.visitTypeInsn(Opcodes.CHECKCAST, result.getInternalName());
                        super.visitInsn(Opcodes.ARETURN);
                        super.visitLabel(java);
                        super.visitFrame(Opcodes.F_SAME1, 0, null, 1, new Object[]{OBJECT.getInternalName()});
                        super.visitInsn(Opcodes.POP);
                    }
                };
            }

            @Override
            public void visitEnd() {
                quickMethods(cv);
                super.visitEnd();
            }
        }, 0);
        return writer.toByteArray();
    }

    static boolean isVector(String className) {
        return VECTORS.containsKey(className);
    }

    /** {@code add(v)} looks for an operator, its number and a lambda. Here it asks {@code quickAddD0(this, v)} first. */
    static byte[] rewriteVector(String className, byte[] bytes) {
        Type lane = VECTORS.get(className);
        boolean floating = lane == Type.DOUBLE_TYPE || lane == Type.FLOAT_TYPE;
        ClassReader reader = new ClassReader(bytes);
        ClassWriter writer = new ClassWriter(reader, ClassWriter.COMPUTE_MAXS);
        reader.accept(new ClassVisitor(Opcodes.ASM9, writer) {
            @Override
            public MethodVisitor visitMethod(int access, String name, String descriptor, String signature, String[] exceptions) {
                MethodVisitor target = super.visitMethod(access, name, descriptor, signature, exceptions);
                String quick = quick(name, descriptor);
                if (quick == null || (access & Opcodes.ACC_FINAL) == 0) return target;
                Type[] given = Type.getArgumentTypes(descriptor);
                return new MethodVisitor(Opcodes.ASM9, target) {
                    @Override
                    public void visitCode() {
                        super.visitCode();
                        super.visitVarInsn(Opcodes.ALOAD, 0);
                        int slot = 1;
                        for (Type t : given) {
                            super.visitVarInsn(t.getOpcode(Opcodes.ILOAD), slot);
                            slot += t.getSize();
                        }
                        super.visitMethodInsn(Opcodes.INVOKESTATIC, CLASS, quick, quickDescriptor(given), false);
                        Label java = new Label();
                        super.visitInsn(Opcodes.DUP);
                        super.visitJumpInsn(Opcodes.IFNULL, java);
                        super.visitTypeInsn(Opcodes.CHECKCAST, className);
                        super.visitInsn(Opcodes.ARETURN);
                        super.visitLabel(java);
                        super.visitFrame(Opcodes.F_SAME1, 0, null, 1, new Object[]{OBJECT.getInternalName()});
                        super.visitInsn(Opcodes.POP);
                    }
                };
            }

            private String quick(String name, String descriptor) {
                if (!ALL.contains(name) && !(floating ? FLOATING : INTEGRAL).contains(name)) return null;
                String result = ")L" + className + ";", e = lane.getDescriptor();
                boolean fits = switch (name) {
                    case "neg", "abs", "sqrt" -> descriptor.equals("(" + result);
                    case "fma" -> descriptor.equals("(" + VECTOR + VECTOR + result);
                    default -> descriptor.equals("(" + VECTOR + result) || descriptor.equals("(" + e + result);
                };
                return fits ? quickName(name, e) : null;
            }
        }, 0);
        return writer.toByteArray();
    }

    private static String quickName(String name, String lane) {
        return "quick" + Character.toUpperCase(name.charAt(0)) + name.substring(1) + lane + "0";
    }

    private static String quickDescriptor(Type[] given) {
        StringBuilder d = new StringBuilder("(").append(OBJECT);
        for (Type t : given) d.append(simple(t));
        return d.append(')').append(OBJECT).toString();
    }

    private static void quickMethods(ClassVisitor to) {
        for (Type lane : VECTORS.values()) {
            boolean floating = lane == Type.DOUBLE_TYPE || lane == Type.FLOAT_TYPE;
            for (Set<String> names : List.of(ALL, floating ? FLOATING : INTEGRAL)) {
                for (String name : names) {
                    List<Type[]> forms = switch (name) {
                        case "neg", "abs", "sqrt" -> List.<Type[]>of(new Type[0]);
                        case "fma" -> List.<Type[]>of(new Type[]{OBJECT, OBJECT});
                        default -> List.of(new Type[]{OBJECT}, new Type[]{lane});
                    };
                    for (Type[] given : forms) {
                        to.visitMethod(Opcodes.ACC_PUBLIC | Opcodes.ACC_STATIC | Opcodes.ACC_NATIVE, quickName(name, lane.getDescriptor()),
                            quickDescriptor(given), null, null).visitEnd();
                    }
                }
            }
        }
    }

    private static Type simple(Type t) {
        return t.getSort() != Type.OBJECT || t.getClassName().equals("java.lang.Class") ? t : OBJECT;
    }
}
