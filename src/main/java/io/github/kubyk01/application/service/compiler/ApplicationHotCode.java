package io.github.kubyk01.application.service.compiler;

import io.github.kubyk01.application.service.codegen.llvm.speculative_optimisation.SpeculativeOptimization;
import io.github.kubyk01.application.service.reload.ApplicationPatch;
import io.github.kubyk01.application.service.reload.ReloadRefusedException;
import io.github.kubyk01.application.service.reload.Snapshot;
import io.github.kubyk01.util.LlvmUtil;
import org.objectweb.asm.ClassReader;

import java.io.FileNotFoundException;
import java.io.IOException;
import java.io.RandomAccessFile;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.Path;
import java.util.ArrayList;
import java.util.Collection;
import java.util.List;
import java.util.Set;
import java.util.TreeMap;
import java.util.TreeSet;
import java.util.UUID;
import java.util.regex.Matcher;
import java.util.regex.Pattern;
import java.util.zip.ZipFile;

/**
 * JIT and hot reload where {@link HotCode#application} holds: jnative_runtime/jit/application.c builds the methods of
 * the application again. The image owns every Java object and runtime symbol, only method bodies move.
 */
public final class ApplicationHotCode {
    /** The unit of the generated code that holds the application. */
    public static final String UNIT = "_application";
    private static final String APP = UNIT + ".ll";
    /** Named like the other large tables: no LTO. */
    private static final String NAMES = "_globals_names" + LlvmUtil.DATA_IR_SUFFIX;
    private static final Pattern ENTRY = Pattern.compile(
        "(?m)^define ((?:signext |zeroext )?\\S+) @(fn_[\\w.$]+)\\(([^)]*)\\)[^\\n]*\\{\\nentry:\\n");
    /** A stack slot of fixed size. */
    private static final Pattern SLOT = Pattern.compile("(?m)^  %\\S+ = alloca [^%\\n]*\\n");
    private static final Pattern IMPORT = Pattern.compile(
        "(?m)^(?:declare [^@\\n]*@([\\w.$]+)\\(|@([\\w.$]+) = external )");

    private ApplicationHotCode() {}

    public static Set<String> classes(Path input) throws IOException {
        Set<String> names = new TreeSet<>();
        if (Files.isDirectory(input)) {
            try (var files = Files.walk(input)) {
                files.filter(p -> p.toString().endsWith(".class")).forEach(p -> names.add(input.relativize(p).toString()));
            }
        } else if (input.toString().endsWith(".class")) {
            return Set.of(new ClassReader(Files.readAllBytes(input)).getClassName());
        } else {
            try (ZipFile zip = new ZipFile(input.toFile())) {
                zip.stream().filter(e -> e.getName().endsWith(".class")).forEach(e -> names.add(e.getName()));
            }
        }
        Set<String> classes = new TreeSet<>();
        for (String name : names) {
            classes.add(name.substring(0, name.length() - 6).replace('\\', '/').replaceFirst("^(BOOT|WEB)-INF/classes/", ""));
        }
        return classes;
    }

    static Path prepare(List<Path> units, Path dir, Snapshot snapshot) throws IOException {
        for (int i = 0; i < units.size(); i++) {
            Path source = units.get(i);
            if (!source.endsWith(APP)) continue;
            String ir = Files.readString(source);
            List<String> methods = new ArrayList<>();
            Set<String> names = imports(ir);
            if (snapshot != null) names.addAll(ApplicationPatch.record(snapshot, units, source));
            String nativeIr = instrument(ir, methods);
            if (methods.isEmpty()) break;
            String id = snapshot == null ? "" : UUID.randomUUID().toString();
            if (snapshot != null) {
                snapshot.set("application-id", id);
                ApplicationPatch.recordNames(snapshot, names, methods);
            }
            Files.writeString(dir.resolve("application.ir"), SpeculativeOptimization.remove(ir));
            Path instrumented = dir.resolve(APP);
            Files.writeString(instrumented, nativeIr);
            units.set(i, instrumented);
            units.add(Files.writeString(dir.resolve(NAMES), names(ir.substring(0, ir.indexOf("\n\n") + 2), names)));
            StringBuilder c = new StringBuilder("#define JN_BUILD \"" + id + "\"\n");
            c.append("static const char *const methods[] = {\n");
            for (String method : methods) c.append('"').append(method).append("\",\n");
            c.append("};\n#include \"jnative_runtime/jit/application.c\"\n");
            Path worker = dir.resolve("hot_application.c");
            Files.writeString(worker, c.toString());
            System.out.println("JIT: " + methods.size() + " application methods");
            return worker;
        }
        if (snapshot != null) throw new ReloadRefusedException("the application has no methods to reload");
        return null;
    }

    private static Set<String> imports(String ir) {
        Set<String> names = new TreeSet<>();
        Matcher matcher = IMPORT.matcher(ir);
        while (matcher.find()) {
            String name = matcher.group(1) != null ? matcher.group(1) : matcher.group(2);
            if (!name.startsWith("llvm.")) names.add(name);
        }
        return names;
    }

    private static String instrument(String ir, List<String> methods) {
        // Every copy that ThinLTO inlines checks as well. The embedded IR has no checks.
        StringBuilder out = new StringBuilder(ir.length() + ir.length() / 4);
        Matcher m = ENTRY.matcher(ir);
        int copied = 0;
        while (m.find()) {
            int index = methods.size();
            methods.add(m.group(2));
            String type = m.group(1), plain = type.substring(type.indexOf(' ') + 1);
            boolean value = !type.equals("void");
            // LLVM only optimizes stack slots of the first block.
            int end = m.end();
            while (ir.charAt(end) == ' ') end = ir.indexOf('\n', end) + 1;
            String block = ir.substring(m.end(), end);
            out.append(ir, copied, m.end());
            SLOT.matcher(block).results().forEach(slot -> out.append(slot.group()));
            out.append("""
                  %%jn.table = load atomic ptr, ptr @jn_app_targets acquire, align 8
                  %%jn.ready = icmp ne ptr %%jn.table, null
                  br i1 %%jn.ready, label %%jn.run, label %%jn.count, !prof !{!"branch_weights", i32 1, i32 1000}
                jn.run:
                  %%jn.slot = getelementptr ptr, ptr %%jn.table, i64 %d
                  %%jn.target = load ptr, ptr %%jn.slot
                  %stail call %s %%jn.target(%s)
                  ret %s
                jn.count:
                  %%jn.counter = getelementptr i32, ptr @jn_app_counts, i64 %d
                  %%jn.hits = load atomic i32, ptr %%jn.counter monotonic, align 4
                  %%jn.next = add i32 %%jn.hits, 1
                  store atomic i32 %%jn.next, ptr %%jn.counter monotonic, align 4
                """.formatted(index, value ? "%jn.result = " : "", type, m.group(3),
                    value ? plain + " %jn.result" : "void", index));
            out.append(SLOT.matcher(block).replaceAll(""));
            copied = end;
        }
        out.append(ir, copied, ir.length());
        out.append("\n@jn_app_targets = external global ptr\n@jn_app_counts = external global [")
            .append(methods.size()).append(" x i32]\n");
        table(out, "jn_app_methods", methods);
        return out.toString();
    }

    private static void table(StringBuilder out, String name, Collection<String> symbols) {
        out.append('@').append(name).append(" = constant [").append(symbols.size() + 1).append(" x ptr] [\n");
        for (String symbol : symbols) out.append("ptr @").append(symbol).append(",\n");
        out.append("ptr null]\n");
    }

    /** The address of everything that code of the application can refer to, found by a hash of its name. */
    private static String names(String preamble, Set<String> names) {
        TreeMap<Long, String> byHash = new TreeMap<>(Long::compareUnsigned);
        for (String name : names) {
            if (byHash.put(hash(name), name) != null) throw new IllegalStateException("two names have the hash of " + name);
        }
        StringBuilder out = new StringBuilder(preamble);
        for (String name : names) out.append('@').append(name).append(" = external global i8\n");
        out.append("@jn_app_name_count = constant i32 ").append(names.size())
            .append("\n@jn_app_names = constant [").append(names.size() + 1).append(" x i64] [\n");
        for (long hash : byHash.keySet()) out.append("i64 ").append(hash).append(",\n");
        out.append("i64 0]\n");
        table(out, "jn_app_addresses", byHash.values());
        return out.toString();
    }

    private static long hash(String name) {
        long hash = 0xcbf29ce484222325L;
        for (int i = 0; i < name.length(); i++) hash = (hash ^ name.charAt(i)) * 0x100000001b3L;
        return hash;
    }

    /** Through the pipe of a Windows program. */
    public static String send(Snapshot snapshot, byte[] patch) throws IOException, InterruptedException {
        String path = "\\\\.\\pipe\\jnative-" + snapshot.get(snapshot.application() ? "application-id" : "build-id");
        try (RandomAccessFile pipe = connect(path)) {
            if (snapshot.application()) pipe.writeInt(Integer.reverseBytes(patch.length));
            else pipe.writeLong(Long.reverseBytes(patch.length));
            pipe.write(patch);
            String answer = pipe.readLine();
            if (answer == null || !answer.startsWith("OK ")) {
                throw new ReloadRefusedException("the program refused the patch: " + answer);
            }
            return "Program: " + answer.substring(3);
        }
    }

    private static RandomAccessFile connect(String path) throws IOException, InterruptedException {
        // Windows reports a busy pipe as FileNotFoundException until the previous client disconnects.
        for (int attempt = 0; ; attempt++) {
            try {
                return new RandomAccessFile(path, "rw");
            } catch (FileNotFoundException e) {
                if (attempt == 10) throw new IOException("Cannot open " + path + ". Start the matching executable with JN_RELOAD=on", e);
                Thread.sleep(50);
            }
        }
    }
}
