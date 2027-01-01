package io.github.kubyk01.application.service.reload;

import io.github.kubyk01.port.primary.OrchestratorPort;
import io.github.kubyk01.port.primary.OrchestratorPort.ReloadBuild;
import io.github.kubyk01.port.primary.ReloadPort;
import io.github.kubyk01.application.service.compiler.ApplicationHotCode;

import java.io.IOException;
import java.lang.management.ManagementFactory;
import java.net.StandardProtocolFamily;
import java.net.UnixDomainSocketAddress;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.nio.channels.FileChannel;
import java.nio.channels.FileLock;
import java.nio.channels.SocketChannel;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.Path;
import java.nio.file.StandardCopyOption;
import java.nio.file.StandardOpenOption;
import java.util.ArrayList;
import java.util.Collection;
import java.util.HashMap;
import java.util.List;
import java.util.Map;
import java.util.TreeMap;

/**
 * Hot reload on the side of the developer: builds the changed program from the snapshot of the running one and
 * sends the functions that differ. A patch always describes the whole way from the built program, so a program
 * that was restarted takes the newest one as well.
 */
public final class Reloader implements ReloadPort {

    private final OrchestratorPort orchestrator;

    public Reloader(OrchestratorPort orchestrator) {
        this.orchestrator = orchestrator;
    }

    @Override
    public void reload(Request request) throws IOException, InterruptedException {
        long started = System.nanoTime();
        Path dir = Files.isDirectory(request.snapshot()) ? request.snapshot().toAbsolutePath() : Snapshot.directoryOf(request.snapshot());
        Snapshot snapshot = Snapshot.open(dir);
        boolean pipe = snapshot.windows() && request.output() == null && request.socket() == null;
        Destination destination = request.output() != null || pipe ? null : Destination.of(request.socket());
        try (FileChannel channel = FileChannel.open(dir.resolve("lock"), StandardOpenOption.CREATE, StandardOpenOption.WRITE);
             FileLock lock = channel.tryLock()) {
            if (lock == null) throw new ReloadRefusedException("another reload works with " + dir);
            Path work = dir.resolve("work");
            Snapshot.deleteTree(work);
            snapshot.dropNewObjects();
            try {
                Path next = request.jar() != null ? request.jar() : ClassChanges.substitute(snapshot.current(), request.classes(),
                    work.resolve("input").resolve(snapshot.get("input")));
                byte[] patch = build(snapshot, next, work, request);
                if (pipe) {
                    System.out.println(ApplicationHotCode.send(snapshot, patch));
                } else if (destination != null) {
                    System.out.println(destination.send(patch));
                } else {
                    Files.write(request.output(), patch);
                    System.out.println("Patch: " + request.output().toAbsolutePath());
                }
                snapshot.setCurrent(next);
            } finally {
                snapshot.dropNewObjects();
                Snapshot.deleteTree(work);
            }
        }
        System.out.printf("Reload took %.1f s%n", (System.nanoTime() - started) / 1e9);
    }

    private byte[] build(Snapshot snapshot, Path next, Path work, Request request) throws IOException, InterruptedException {
        Path executable = Path.of(snapshot.get("exe"));
        ObjectFile exe = snapshot.application() ? null : ObjectFile.open(executable);
        if (!(exe == null ? Snapshot.hash(executable) : exe.buildId()).equals(snapshot.get("build-id"))) {
            throw new ReloadRefusedException(snapshot.get("exe") + " was rebuilt without \"--snapshot\"");
        }
        ClassChanges.Found found = ClassChanges.check(snapshot.input(), next);
        List<String> changed = found.classes();
        if (exe == null) {
            if (request.verify()) throw new ReloadRefusedException("--verify does not work with the JIT of whole applications");
            if (changed.isEmpty()) return snapshot.get("application-id").getBytes(StandardCharsets.US_ASCII);
            snapshot.restoreProperties();
            Path generated = work.resolve("generated");
            orchestrator.rebuild(snapshot, next, found.newMethods(), generated, request.cores());
            return ApplicationPatch.build(snapshot, generated, ApplicationHotCode.UNIT + ".ll", found.newMethods());
        }
        System.out.println(changed.size() + " class(es) differ from the built program" + (changed.isEmpty() ? "" : ": "
            + String.join(", ", changed.subList(0, Math.min(8, changed.size()))) + (changed.size() > 8 ? ", ..." : "")));
        ProgramObjects base = new ProgramObjects(List.of(), null), now = base;
        Map<String, byte[]> units = new HashMap<>();
        if (!changed.isEmpty()) {
            snapshot.restoreProperties();
            ReloadBuild build = orchestrator.rebuild(snapshot, next, found.newMethods(), work.resolve("generated"), request.cores());
            Snapshot.Rebuilt rebuilt = build.compile(work.resolve("changed"), false);
            Snapshot.Rebuilt everything = request.verify() ? build.compile(work.resolve("everything"), true) : null;
            // The analysis of a large program and the symbols of its objects do not fit into memory together.
            build = null;
            base = new ProgramObjects(baseObjects(snapshot), null);
            now = new ProgramObjects(open(rebuilt.linked(), rebuilt.plain().values()), base);
            if (everything != null) verify(base, now, everything);
            Map<Path, byte[]> bitcode = new HashMap<>();
            for (Map.Entry<String, Path> e : rebuilt.bitcode().entrySet()) {
                byte[] bytes = bitcode.get(e.getValue());
                if (bytes == null) bitcode.put(e.getValue(), bytes = Files.readAllBytes(e.getValue()));
                units.put(e.getKey(), bytes);
            }
        }
        PatchBuilder.Patch patch = PatchBuilder.build(new PatchBuilder.Input(new ProgramImage(exe), base, now, units,
            changed.isEmpty() || request.verify()));
        System.out.println(patch.replaced().size() + " function(s) replaced, " + patch.added().size() + " added, "
            + patch.bytes().length + " bytes" + (patch.contract() ? "; threads switch when they have left the old code" : ""));
        for (String name : patch.replaced().subList(0, Math.min(40, patch.replaced().size()))) System.out.println("  " + name);
        for (String name : patch.added().subList(0, Math.min(40, patch.added().size()))) System.out.println("  + " + name);
        return patch.bytes();
    }

    /** The code of the running program and the patch together have to be the code of a full build. */
    private static void verify(ProgramObjects base, ProgramObjects changed, Snapshot.Rebuilt everything) throws IOException {
        List<String> wrong = PatchBuilder.differences(base, changed,
            new ProgramObjects(open(everything.linked(), everything.plain().values()), null));
        if (wrong.isEmpty()) {
            System.out.println("Verified against a full build");
            return;
        }
        throw new ReloadRefusedException("a full build gives other code for " + wrong.size() + " function(s): "
            + String.join(", ", wrong.subList(0, Math.min(8, wrong.size()))));
    }

    private static List<ObjectFile> baseObjects(Snapshot snapshot) throws IOException {
        List<ObjectFile> out = new ArrayList<>();
        for (Path p : snapshot.cachedObjects()) out.add(ObjectFile.map(p));
        for (Snapshot.Unit unit : snapshot.units().values()) {
            if (!unit.thinLto()) out.add(ObjectFile.map(snapshot.file("link").resolve(unit.object())));
        }
        return out;
    }

    private static List<ObjectFile> open(Collection<Path> first, Collection<Path> second) throws IOException {
        List<ObjectFile> out = new ArrayList<>();
        for (Path p : first) out.add(ObjectFile.open(p));
        for (Path p : second) out.add(ObjectFile.open(p));
        return out;
    }

    // ------------------------------------------------------------------ the way to the program

    private record Destination(boolean socket, Path path) {

        static Destination of(String address) throws IOException {
            if (address != null) {
                boolean file = address.startsWith("file:");
                Path path = Path.of(file || address.startsWith("unix:") ? address.substring(5) : address);
                return new Destination(!file, path);
            }
            Path tmp = Path.of("/tmp");
            List<Path> found = List.of();
            if (Files.isDirectory(tmp)) {
                try (var files = Files.list(tmp)) {
                    found = files.filter(f -> f.getFileName().toString().matches("jnative-\\d+\\.sock")).toList();
                }
            }
            if (found.size() == 1) return new Destination(true, found.get(0));
            throw new ReloadRefusedException(found.isEmpty()
                ? "no running program with JN_RELOAD=on found; use --socket unix:/path, --socket file:/path or --output"
                : "several programs are running: " + found + "; choose one with --socket");
        }

        /** Returns the answer of the program. */
        String send(byte[] patch) throws IOException {
            if (!socket) {
                // The program must never see half a patch.
                Path part = path.resolveSibling(path.getFileName() + ".part");
                Files.write(part, patch);
                if (Files.getFileStore(part).supportsFileAttributeView("posix")) {
                    Files.setPosixFilePermissions(part, java.nio.file.attribute.PosixFilePermissions.fromString("rw-------"));
                }
                Files.move(part, path, StandardCopyOption.REPLACE_EXISTING);
                return "Written to " + path;
            }
            try (SocketChannel channel = SocketChannel.open(StandardProtocolFamily.UNIX)) {
                channel.connect(UnixDomainSocketAddress.of(path));
                ByteBuffer size = ByteBuffer.allocate(8).order(ByteOrder.LITTLE_ENDIAN).putLong(patch.length).flip();
                while (size.hasRemaining()) channel.write(size);
                ByteBuffer data = ByteBuffer.wrap(patch);
                while (data.hasRemaining()) channel.write(data);
                ByteBuffer answer = ByteBuffer.allocate(4096);
                while (answer.hasRemaining() && channel.read(answer) >= 0) {}
                String text = new String(answer.array(), 0, answer.position(), StandardCharsets.UTF_8).strip();
                if (text.startsWith("OK")) return "Program: " + text.substring(2).strip();
                throw new ReloadRefusedException("the program refused the patch: "
                    + (text.isEmpty() ? "no answer" : text.replaceFirst("^ERROR ", "")));
            }
        }
    }

    // ------------------------------------------------------------------ server

    private static final long POLL_MS = 500;

    /** Every reload runs in a JVM of its own: the analyses keep state for the life of the process. */
    @Override
    public void serve(Request request, Path watched) throws IOException, InterruptedException {
        Snapshot snapshot = Snapshot.open(request.snapshot());
        boolean directory = Files.isDirectory(watched);
        Path next = snapshot.file("server").resolve(snapshot.get("input"));
        System.out.println("Watching " + watched.toAbsolutePath());
        Map<Path, String> done = state(watched), seen = done;
        boolean first = true;
        for (;;) {
            Map<Path, String> now = state(watched);
            if ((!first && now.equals(done)) || !now.equals(seen) || now.isEmpty()) {
                // A build that still writes its files is not a change yet.
                seen = now;
                Thread.sleep(POLL_MS);
                continue;
            }
            done = now;
            Path jar = watched;
            try {
                if (directory) {
                    List<Path> classes = ClassChanges.differing(snapshot.input(), watched);
                    if (first && classes.isEmpty()) {
                        first = false;
                        continue;
                    }
                    Snapshot.deleteTree(next);
                    jar = ClassChanges.substitute(snapshot.input(), classes, next);
                } else if (first && ClassChanges.check(snapshot.input(), watched).classes().isEmpty()) {
                    first = false;
                    continue;
                }
                first = false;
                int exit = new ProcessBuilder(command(request, jar)).inheritIO().start().waitFor();
                System.out.println(exit == 0 ? "Waiting for the next change" : "The program keeps running its current code; waiting for the next change");
            } catch (ReloadRefusedException e) {
                first = false;
                System.err.println("Refused: " + e.getMessage());
            } catch (IOException e) {
                // The file was replaced meanwhile: look again.
                System.err.println("Cannot read " + watched + ": " + e.getMessage());
                done = Map.of();
                Thread.sleep(POLL_MS);
            }
        }
    }

    private static Map<Path, String> state(Path watched) throws IOException {
        Map<Path, String> out = new TreeMap<>();
        if (!Files.exists(watched)) return out;
        try (var files = Files.walk(watched)) {
            for (Path f : (Iterable<Path>) files::iterator) {
                if (!Files.isRegularFile(f) || (!f.equals(watched) && !f.toString().endsWith(".class"))) continue;
                out.put(f, Files.size(f) + " " + Files.getLastModifiedTime(f));
            }
        } catch (java.io.UncheckedIOException | java.nio.file.NoSuchFileException e) {
            return Map.of();
        }
        return out;
    }

    private static List<String> command(Request request, Path jar) {
        List<String> command = new ArrayList<>();
        command.add(Path.of(System.getProperty("java.home"), "bin", "java").toString());
        for (String argument : ManagementFactory.getRuntimeMXBean().getInputArguments()) {
            if (!argument.startsWith("-agentlib") && !argument.startsWith("-javaagent")) command.add(argument);
        }
        command.addAll(List.of("-cp", System.getProperty("java.class.path"), "io.github.kubyk01.JNative", "reload",
            "--snapshot", request.snapshot().toString(), "--jar", jar.toString(), "--cores", String.valueOf(request.cores())));
        if (request.socket() != null) command.addAll(List.of("--socket", request.socket()));
        if (request.output() != null) command.addAll(List.of("--output", request.output().toString()));
        if (request.verify()) command.add("--verify");
        return command;
    }
}
