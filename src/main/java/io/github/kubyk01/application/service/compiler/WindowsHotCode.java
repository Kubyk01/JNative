package io.github.kubyk01.application.service.compiler;

import io.github.kubyk01.application.service.reload.ReloadRefusedException;
import io.github.kubyk01.application.service.reload.Snapshot;
import org.objectweb.asm.ClassReader;

import java.io.FileNotFoundException;
import java.io.IOException;
import java.io.RandomAccessFile;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.Path;
import java.util.ArrayList;
import java.util.List;
import java.util.Set;
import java.util.TreeSet;
import java.util.UUID;
import java.util.regex.Matcher;
import java.util.regex.Pattern;
import java.util.zip.ZipFile;

/** The PE image owns every Java object and runtime symbol. Only method bodies move. */
public final class WindowsHotCode {
    private static final String APP = "_windows_app.ll";
    private static final Pattern ENTRY = Pattern.compile(
        "(?m)^define (\\S+) @(fn_[\\w.$]+)\\(([^)]*)\\)[^\\n]*\\{\\nentry:\\n");
    private static final Pattern IMPORT = Pattern.compile(
        "(?m)^(?:declare [^@\\n]*@([\\w.$]+)\\(|@([\\w.$]+) = external )");

    private WindowsHotCode() {}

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
            String nativeIr = instrument(ir, methods, names);
            if (methods.isEmpty()) break;
            String id = snapshot == null ? "" : UUID.randomUUID().toString();
            if (snapshot != null) {
                snapshot.set("windows-id", id);
                Files.write(snapshot.file("methods.txt"), methods);
            }
            Files.copy(source, dir.resolve("application.ir"));
            Path instrumented = dir.resolve(APP);
            Files.writeString(instrumented, nativeIr);
            units.set(i, instrumented);
            StringBuilder c = new StringBuilder("#define JN_BUILD \"" + id + "\"\n");
            c.append("static const char *const methods[] = {\n");
            for (String method : methods) c.append('"').append(method).append("\",\n");
            c.append("};\nstatic const char *const imports[] = {\n");
            for (String name : names) c.append('"').append(name).append("\",\n");
            c.append("0};\n#include \"jnative_runtime/jit/windows.c\"\n");
            Path worker = dir.resolve("windows_hot.c");
            Files.writeString(worker, c.toString());
            System.out.println("Windows JIT: " + methods.size() + " application methods");
            return worker;
        }
        if (snapshot != null) throw new ReloadRefusedException("no Windows application methods to reload");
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

    private static String instrument(String ir, List<String> methods, Set<String> names) {
        // Keep the entry guard even in ThinLTO-inlined copies. The embedded IR has no guards.
        String result = ENTRY.matcher(ir).replaceAll(m -> {
            int index = methods.size();
            methods.add(m.group(2));
            String type = m.group(1);
            boolean value = !type.equals("void");
            return Matcher.quoteReplacement(m.group() + """
                  %%jn.table = load atomic ptr, ptr @jn_win_targets acquire, align 8
                  %%jn.ready = icmp ne ptr %%jn.table, null
                  br i1 %%jn.ready, label %%jn.run, label %%jn.count
                jn.run:
                  %%jn.slot = getelementptr ptr, ptr %%jn.table, i64 %d
                  %%jn.target = load ptr, ptr %%jn.slot
                  %stail call %s %%jn.target(%s)
                  ret %s
                jn.count:
                  %%jn.counter = getelementptr i32, ptr @jn_win_counts, i64 %d
                  %%jn.hits = load atomic i32, ptr %%jn.counter monotonic, align 4
                  %%jn.next = add i32 %%jn.hits, 1
                  store atomic i32 %%jn.next, ptr %%jn.counter monotonic, align 4
                """.formatted(index, value ? "%jn.result = " : "", type, m.group(3),
                    value ? type + " %jn.result" : "void", index));
        });
        StringBuilder refs = new StringBuilder();
        for (String name : names) refs.append("ptr @").append(name).append(",\n");
        return result + "\n@jn_win_targets = external global ptr\n@jn_win_counts = external global ["
            + methods.size() + " x i32]\n@jn_win_addresses = constant [" + (names.size() + 1)
            + " x ptr] [\n" + refs + "ptr null]\n";
    }

    public static byte[] patch(Snapshot snapshot, Path generated) throws IOException {
        String ir = Files.readString(generated.resolve(APP));
        List<String> methods = ENTRY.matcher(ir).results().map(m -> m.group(2)).sorted().toList();
        if (!methods.equals(Files.readAllLines(snapshot.file("methods.txt")).stream().sorted().toList())) {
            throw new ReloadRefusedException("the Windows method set changed; rebuild and restart");
        }
        return (snapshot.get("windows-id") + ir).getBytes(StandardCharsets.UTF_8);
    }

    public static String send(Snapshot snapshot, byte[] patch) throws IOException, InterruptedException {
        String path = "\\\\.\\pipe\\jnative-" + snapshot.get("windows-id");
        try (RandomAccessFile pipe = connect(path)) {
            pipe.writeInt(Integer.reverseBytes(patch.length));
            pipe.write(patch);
            String answer = pipe.readLine();
            if (answer == null || !answer.startsWith("OK ")) {
                throw new ReloadRefusedException("Windows reload failed: " + answer);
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
