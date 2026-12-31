package io.github.kubyk01.application.service.reload;

import org.objectweb.asm.ClassReader;
import org.objectweb.asm.Opcodes;
import org.objectweb.asm.tree.AbstractInsnNode;
import org.objectweb.asm.tree.AnnotationNode;
import org.objectweb.asm.tree.ClassNode;
import org.objectweb.asm.tree.FieldNode;
import org.objectweb.asm.tree.InvokeDynamicInsnNode;
import org.objectweb.asm.tree.MethodNode;
import org.objectweb.asm.util.Textifier;
import org.objectweb.asm.util.TraceMethodVisitor;

import java.io.ByteArrayInputStream;
import java.io.IOException;
import java.io.PrintWriter;
import java.io.StringWriter;
import java.nio.file.Files;
import java.nio.file.Path;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.List;
import java.util.Map;
import java.util.Objects;
import java.util.Set;
import java.util.TreeMap;
import java.util.TreeSet;
import java.util.zip.CRC32;
import java.util.zip.ZipEntry;
import java.util.zip.ZipInputStream;
import java.util.zip.ZipOutputStream;

/** New versions of classes: whether a running program can take them, and the input of the next build with them inside. */
final class ClassChanges {

    private static final String[] ROOTS = {"", "BOOT-INF/classes/", "WEB-INF/classes/"};

    private ClassChanges() {}

    /** Copies {@code base}, a jar or a directory, with the given class files in place of the old ones. */
    static Path substitute(Path base, List<Path> classFiles, Path to) throws IOException {
        Map<String, byte[]> changed = new TreeMap<>();
        for (Path file : classFiles) {
            byte[] bytes = Files.readAllBytes(file);
            changed.put(new ClassReader(bytes).getClassName(), bytes);
        }
        if (Files.isDirectory(base)) {
            Snapshot.copyTree(base, to);
            for (Map.Entry<String, byte[]> e : changed.entrySet()) {
                Path target = to.resolve(e.getKey() + ".class");
                for (String root : ROOTS) if (Files.isDirectory(to.resolve(root)) && !root.isEmpty()) target = to.resolve(root + e.getKey() + ".class");
                Files.createDirectories(target.getParent());
                Files.write(target, e.getValue());
            }
            return to;
        }
        Map<String, byte[]> left = new TreeMap<>(changed);
        String[] application = {""};
        Files.createDirectories(to.getParent());
        try (ZipInputStream in = new ZipInputStream(Files.newInputStream(base));
             ZipOutputStream out = new ZipOutputStream(Files.newOutputStream(to))) {
            for (ZipEntry entry = in.getNextEntry(); entry != null; entry = in.getNextEntry()) {
                byte[] bytes = in.readAllBytes();
                for (String root : ROOTS) {
                    String name = entry.getName();
                    if (!root.isEmpty() && name.startsWith(root)) application[0] = root;
                    if (!name.startsWith(root) || !name.endsWith(".class")) continue;
                    byte[] now = changed.get(name.substring(root.length(), name.length() - 6));
                    if (now == null) continue;
                    bytes = now;
                    left.remove(name.substring(root.length(), name.length() - 6));
                }
                write(out, entry, bytes);
            }
            for (Map.Entry<String, byte[]> e : left.entrySet()) {
                write(out, new ZipEntry(application[0] + e.getKey() + ".class"), e.getValue());
            }
        }
        return to;
    }

    /** Class files below a directory that are not the ones of {@code base}. */
    static List<Path> differing(Path base, Path directory) throws IOException {
        Map<String, byte[]> before = classes(base);
        List<Path> out = new ArrayList<>();
        try (var files = Files.walk(directory)) {
            for (Path f : (Iterable<Path>) files.filter(p -> p.toString().endsWith(".class")).sorted()::iterator) {
                byte[] bytes = Files.readAllBytes(f);
                String name = new ClassReader(bytes).getClassName() + ".class";
                boolean same = false;
                for (String root : ROOTS) same |= Arrays.equals(before.get(root + name), bytes);
                if (!same) out.add(f);
            }
        }
        return out;
    }

    /** Libraries inside a jar are stored without compression and readers rely on it. */
    private static void write(ZipOutputStream out, ZipEntry like, byte[] bytes) throws IOException {
        ZipEntry entry = new ZipEntry(like.getName());
        if (like.getTime() >= 0) entry.setTime(like.getTime());
        entry.setMethod(like.getMethod() == ZipEntry.STORED ? ZipEntry.STORED : ZipEntry.DEFLATED);
        if (entry.getMethod() == ZipEntry.STORED) {
            CRC32 crc = new CRC32();
            crc.update(bytes);
            entry.setSize(bytes.length);
            entry.setCompressedSize(bytes.length);
            entry.setCrc(crc.getValue());
        }
        out.putNextEntry(entry);
        out.write(bytes);
        out.closeEntry();
    }

    // ------------------------------------------------------------------ what a running program can take

    /** Classes that differ from the built program and methods, as {@code class.name(descriptor)}, that it does not have. */
    record Found(List<String> classes, Set<String> newMethods) {}

    /** Compares two inputs; refuses changes that live objects or finished initializers contradict. */
    static Found check(Path base, Path next) throws IOException {
        Map<String, byte[]> before = classes(base), after = classes(next);
        List<String> changed = new ArrayList<>(), problems = new ArrayList<>();
        Set<String> newMethods = new TreeSet<>();
        after.forEach((name, bytes) -> {
            byte[] old = before.get(name);
            if (Arrays.equals(old, bytes)) return;
            changed.add(name);
            if (old != null) compare(read(old), read(bytes), newMethods, problems);
        });
        if (problems.isEmpty()) return new Found(changed, newMethods);
        throw new ReloadRefusedException(String.join("; ", problems.subList(0, Math.min(5, problems.size())))
            + (problems.size() > 5 ? " and " + (problems.size() - 5) + " more" : "") + ". Rebuild and restart the program");
    }

    private static Map<String, byte[]> classes(Path input) throws IOException {
        Map<String, byte[]> out = new TreeMap<>();
        if (Files.isDirectory(input)) {
            try (var files = Files.walk(input)) {
                for (Path f : (Iterable<Path>) files.filter(p -> p.toString().endsWith(".class"))::iterator) {
                    out.put(input.relativize(f).toString().replace('\\', '/'), Files.readAllBytes(f));
                }
            }
        } else if (input.toString().endsWith(".class")) {
            out.put(input.getFileName().toString(), Files.readAllBytes(input));
        } else {
            readJar(Files.readAllBytes(input), "", out);
        }
        return out;
    }

    private static void readJar(byte[] jar, String prefix, Map<String, byte[]> out) throws IOException {
        try (ZipInputStream in = new ZipInputStream(new ByteArrayInputStream(jar))) {
            for (ZipEntry e = in.getNextEntry(); e != null; e = in.getNextEntry()) {
                if (e.getName().endsWith(".class")) out.putIfAbsent(prefix + e.getName(), in.readAllBytes());
                else if (e.getName().endsWith(".jar")) readJar(in.readAllBytes(), prefix + e.getName() + "!/", out);
            }
        }
    }

    private static ClassNode read(byte[] bytes) {
        ClassNode node = new ClassNode();
        new ClassReader(bytes).accept(node, ClassReader.SKIP_DEBUG | ClassReader.SKIP_FRAMES);
        return node;
    }

    private static void compare(ClassNode before, ClassNode after, Set<String> newMethods, List<String> problems) {
        String name = after.name.replace('/', '.');
        if (before.version != after.version) problems.add(name + " was compiled for another Java version");
        if (!before.superName.equals(after.superName) || !before.interfaces.equals(after.interfaces) || before.access != after.access) {
            problems.add(name + " has another superclass, interfaces or modifiers");
        }
        described(name, before.signature, after.signature, text(before.visibleAnnotations), text(after.visibleAnnotations), problems);
        Map<String, FieldNode> fields = new TreeMap<>();
        for (FieldNode f : before.fields) fields.put(f.name + " " + f.desc, f);
        for (FieldNode f : after.fields) {
            FieldNode old = fields.remove(f.name + " " + f.desc);
            if (old == null) problems.add("the field " + name + "." + f.name + " is new or has another type");
            else if (old.access != f.access) problems.add("the field " + name + "." + f.name + " has other modifiers");
            else if (old.value == null ? f.value != null : !old.value.equals(f.value)) {
                problems.add("the constant " + name + "." + f.name + " has another value");
            } else {
                described("the field " + name + "." + f.name, old.signature, f.signature, text(old.visibleAnnotations),
                    text(f.visibleAnnotations), problems);
            }
        }
        for (FieldNode f : fields.values()) problems.add("the field " + name + "." + f.name + " is gone");
        Map<String, MethodNode> methods = new TreeMap<>();
        for (MethodNode m : before.methods) methods.put(m.name + m.desc, m);
        for (MethodNode m : after.methods) {
            MethodNode old = methods.remove(m.name + m.desc);
            // Every lambda is a class of its own, and code that runs now may count on knowing all classes.
            if (!lambdas(m).equals(old == null ? List.of() : lambdas(old))) {
                problems.add("the method " + name + "." + m.name + " has other lambdas or method references");
            }
            if (old == null) {
                if (dispatched(m)) problems.add("the method " + name + "." + m.name + " is new and neither private nor static");
                newMethods.add(after.name + "." + m.name + m.desc);
            } else if (((old.access ^ m.access) & ~Opcodes.ACC_SYNCHRONIZED) != 0) {
                problems.add("the method " + name + "." + m.name + " has other modifiers");
            } else if (m.name.equals("<clinit>") && !code(old).equals(code(m))) {
                problems.add("the static initializer of " + name + " differs, but it has already run");
            } else {
                described("the method " + name + "." + m.name, old.signature, m.signature, annotations(old), annotations(m), problems);
            }
        }
        // The running program still lists it for reflection.
        for (MethodNode m : methods.values()) problems.add("the method " + name + "." + m.name + " is gone");
    }

    /** What reflection shows of a class or member stays as it was built, and frameworks have already read it. */
    private static void described(String what, String oldSignature, String signature, String oldAnnotations, String annotations,
                                  List<String> problems) {
        if (!Objects.equals(oldSignature, signature)) problems.add(what + " has other generic types");
        if (!oldAnnotations.equals(annotations)) problems.add(what + " has other annotations");
    }

    private static String annotations(MethodNode m) {
        return text(m.visibleAnnotations) + text(m.visibleParameterAnnotations) + text(m.annotationDefault);
    }

    /** Annotations by their values: the class file has numbers of constants, which differ with any change of the class. */
    private static String text(Object value) {
        if (value instanceof AnnotationNode a) return "@" + a.desc + text(a.values);
        if (value instanceof List<?> list) return list.stream().map(ClassChanges::text).toList().toString();
        if (value instanceof Object[] array) return text(Arrays.asList(array));
        return value == null ? "" : value.getClass().getSimpleName() + " " + value;
    }

    private static List<String> lambdas(MethodNode m) {
        List<String> out = new ArrayList<>();
        for (AbstractInsnNode i : m.instructions) {
            if (i instanceof InvokeDynamicInsnNode d && d.bsm.getOwner().equals("java/lang/invoke/LambdaMetafactory")) {
                out.add(d.name + d.desc + Arrays.toString(d.bsmArgs));
            }
        }
        return out;
    }

    /** Such a method has a place in the method tables of all subclasses. */
    private static boolean dispatched(MethodNode m) {
        return (m.access & (Opcodes.ACC_STATIC | Opcodes.ACC_PRIVATE)) == 0 && !m.name.equals("<init>");
    }

    private static String code(MethodNode m) {
        Textifier text = new Textifier();
        TraceMethodVisitor visitor = new TraceMethodVisitor(text);
        for (AbstractInsnNode i : m.instructions) i.accept(visitor);
        StringWriter out = new StringWriter();
        text.print(new PrintWriter(out, true));
        return out.toString();
    }
}
