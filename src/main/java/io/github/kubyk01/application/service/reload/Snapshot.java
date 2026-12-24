package io.github.kubyk01.application.service.reload;

import io.github.kubyk01.application.service.codegen.llvm.LlvmGlobalEmitter.Ids;
import io.github.kubyk01.domain.analyzer.lifetime.RefCountPlan;
import io.github.kubyk01.domain.ir.Module;

import java.io.BufferedReader;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.io.UncheckedIOException;
import java.nio.charset.StandardCharsets;
import java.nio.file.FileVisitResult;
import java.nio.file.Files;
import java.nio.file.Path;
import java.nio.file.SimpleFileVisitor;
import java.nio.file.StandardCopyOption;
import java.nio.file.attribute.BasicFileAttributes;
import java.security.DigestInputStream;
import java.security.MessageDigest;
import java.util.ArrayList;
import java.util.Collection;
import java.util.HashMap;
import java.util.HashSet;
import java.util.HexFormat;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Map;
import java.util.Properties;
import java.util.Set;
import java.util.TreeMap;
import java.util.TreeSet;
import java.util.concurrent.ConcurrentHashMap;

/**
 * Everything of a build that "jnative reload" needs to build a changed version of the same program: its input
 * and settings, the numbers and ownership decisions that live objects depend on, the objects of the linker and
 * its ThinLTO cache. It is a directory next to the program.
 */
public final class Snapshot {

    private static final String SUFFIX = ".jnsnap", MARKER = "snapshot.properties";
    private static final int FORMAT = 1;

    /** One LLVM unit: its path in the directory of generated units, the hash of its text and the object that was made from it. */
    public record Unit(String name, String hash, String object, boolean thinLto) {}

    /**
     * What a reload build produced: native objects of the changed ThinLTO units, objects of the other changed units
     * by name, and the objects with the bitcode of the changed units by the functions they define.
     */
    public record Rebuilt(List<Path> linked, Map<String, Path> plain, Map<String, Path> bitcode) {}

    private final Path dir;
    private final boolean reloading;
    private final Properties settings = new Properties();
    private final Map<String, Unit> units = new LinkedHashMap<>();
    private Ids ids = Ids.NONE;
    private Set<String> facts = Set.of();
    private Set<String> classes = Set.of();
    private Set<String> eager = Set.of();
    private Map<String, String> layouts = Map.of();

    private Snapshot(Path dir, boolean reloading) {
        this.dir = dir;
        this.reloading = reloading;
    }

    // ------------------------------------------------------------------ writing

    /** Starts the snapshot of a new build; an older one of the same program is deleted. */
    public static Snapshot create(Path exe) throws IOException {
        Path dir = directoryOf(exe);
        if (Files.exists(dir)) {
            if (!Files.isRegularFile(dir.resolve(MARKER)) && !isEmpty(dir)) {
                throw new IOException(dir + " exists and is not a snapshot of JNative");
            }
            deleteTree(dir);
        }
        Files.createDirectories(dir.resolve("lto"));
        // Marks the directory as ours before the build is complete.
        Files.writeString(dir.resolve(MARKER), "");
        return new Snapshot(dir, false);
    }

    public static Path directoryOf(Path exe) {
        return exe.toAbsolutePath().resolveSibling(exe.getFileName() + SUFFIX);
    }

    public void set(String key, String value) {
        settings.setProperty(key, value);
    }

    public void recordIds(Ids ids) {
        this.ids = ids;
    }

    /** {@code eager}: classes whose static initializers run at the start of the program. */
    public void recordClasses(Collection<String> classes, Collection<String> eager) {
        this.classes = new TreeSet<>(classes);
        this.eager = new TreeSet<>(eager);
    }

    public void recordFacts(Module module, List<Path> llFiles) throws IOException {
        facts = factsOf(module);
        layouts = layoutsOf(llFiles);
    }

    public void recordUnit(Unit unit) {
        units.put(unit.name(), unit);
    }

    public void finish(Path input, Path exe) throws IOException {
        Path copy = dir.resolve("input").resolve(input.toAbsolutePath().getFileName());
        copyTree(input, copy);
        set("input", copy.getFileName().toString());
        set("exe", exe.toAbsolutePath().toString());
        set("build-id", ElfFile.open(exe).buildId());
        set("jnative", jnativeHash());
        set("columns", String.valueOf(ids.columnCount()));
        List<String> lines = new ArrayList<>();
        units.values().forEach(u -> lines.add(u.hash() + "\t" + u.object() + "\t" + (u.thinLto() ? 1 : 0) + "\t" + u.name()));
        Files.write(dir.resolve("units.txt"), lines);
        lines.clear();
        new TreeMap<>(ids.types()).forEach((name, id) -> lines.add("type\t" + id + "\t" + name));
        new TreeMap<>(ids.interfaces()).forEach((name, id) -> lines.add("interface\t" + id + "\t" + name));
        new TreeMap<>(ids.columns()).forEach((name, id) -> lines.add("column\t" + id + "\t" + name));
        new TreeMap<>(ids.units()).forEach((name, unit) -> lines.add("unit\t" + unit + "\t" + name));
        Files.write(dir.resolve("ids.txt"), lines);
        Files.write(dir.resolve("facts.txt"), facts);
        Files.write(dir.resolve("classes.txt"), classes);
        Files.write(dir.resolve("eager.txt"), eager);
        lines.clear();
        new TreeMap<>(layouts).forEach((name, layout) -> lines.add(name + "\t" + layout));
        Files.write(dir.resolve("layouts.txt"), lines);
        try (var files = Files.list(cache())) {
            Files.write(dir.resolve("lto.txt"), files.map(f -> f.getFileName().toString()).sorted().toList());
        }
        set("format", String.valueOf(FORMAT));
        try (OutputStream out = Files.newOutputStream(dir.resolve(MARKER))) {
            settings.store(out, "JNative snapshot");
        }
        System.out.println("Snapshot for hot reload: " + dir);
    }

    // ------------------------------------------------------------------ reading

    /** {@code path}: the snapshot directory or the program. */
    static Snapshot open(Path path) throws IOException {
        Path dir = Files.isDirectory(path) ? path.toAbsolutePath() : directoryOf(path);
        if (!Files.isRegularFile(dir.resolve(MARKER))) {
            throw new ReloadRefusedException("there is no snapshot in " + dir + "; build the program with \"analyze --snapshot\"");
        }
        Snapshot s = new Snapshot(dir, true);
        try (InputStream in = Files.newInputStream(dir.resolve(MARKER))) {
            s.settings.load(in);
        }
        if (!String.valueOf(FORMAT).equals(s.settings.getProperty("format"))) {
            throw new ReloadRefusedException("the snapshot " + dir + " is incomplete or was made by another version of JNative");
        }
        if (!s.get("jnative").equals(jnativeHash())) {
            throw new ReloadRefusedException("the program was built with another JNative; rebuild it with \"analyze --snapshot\"");
        }
        for (String line : Files.readAllLines(dir.resolve("units.txt"))) {
            String[] f = line.split("\t", 4);
            s.recordUnit(new Unit(f[3], f[0], f[1], f[2].equals("1")));
        }
        Map<String, Integer> types = new HashMap<>(), interfaces = new HashMap<>(), columns = new HashMap<>();
        Map<String, String> unitOfClass = new HashMap<>();
        for (String line : Files.readAllLines(dir.resolve("ids.txt"))) {
            String[] f = line.split("\t", 3);
            if (f[0].equals("unit")) unitOfClass.put(f[2], f[1]);
            else (f[0].equals("type") ? types : f[0].equals("interface") ? interfaces : columns).put(f[2], Integer.valueOf(f[1]));
        }
        s.ids = new Ids(types, interfaces, columns, Integer.parseInt(s.get("columns")), unitOfClass);
        s.facts = new HashSet<>(Files.readAllLines(dir.resolve("facts.txt")));
        s.classes = new HashSet<>(Files.readAllLines(dir.resolve("classes.txt")));
        s.eager = new HashSet<>(Files.readAllLines(dir.resolve("eager.txt")));
        s.layouts = new HashMap<>();
        for (String line : Files.readAllLines(dir.resolve("layouts.txt"))) {
            int tab = line.indexOf('\t');
            s.layouts.put(line.substring(0, tab), line.substring(tab + 1));
        }
        return s;
    }

    public boolean reloading() {
        return reloading;
    }

    public String get(String key) {
        String value = settings.getProperty(key);
        if (value == null) throw new ReloadRefusedException("the snapshot " + dir + " has no entry " + key);
        return value;
    }

    public Path file(String name) {
        return dir.resolve(name);
    }

    public Path cache() {
        return dir.resolve("lto");
    }

    /** What the program was built from. */
    Path input() {
        return dir.resolve("input").resolve(get("input"));
    }

    /** The input of the last reload: the next one continues from there. */
    Path current() {
        Path current = dir.resolve("current").resolve(get("input"));
        return Files.exists(current) ? current : input();
    }

    void setCurrent(Path input) throws IOException {
        Path current = dir.resolve("current");
        if (input.toAbsolutePath().normalize().startsWith(current)) return;
        deleteTree(current);
        copyTree(input, current.resolve(get("input")));
    }

    /** Settings of the build that are system properties. */
    void restoreProperties() {
        for (String name : System.getProperties().stringPropertyNames()) {
            if (name.startsWith("jnative.")) System.clearProperty(name);
        }
        for (String key : settings.stringPropertyNames()) {
            if (key.startsWith("jnative.")) System.setProperty(key, settings.getProperty(key));
        }
    }

    public void recordProperties() {
        for (String name : System.getProperties().stringPropertyNames()) {
            if (name.startsWith("jnative.")) set(name, System.getProperty(name));
        }
    }

    /** A failed build leaves nothing behind. */
    public void discard() {
        try {
            deleteTree(dir);
        } catch (IOException e) {
            System.err.println("Cannot delete the unfinished snapshot " + dir + ": " + e.getMessage());
        }
    }

    public Map<String, Unit> units() {
        return units;
    }

    /** Name of a generated unit in the snapshot; {@code generated} is the directory of this build. */
    public static String unitName(Path generated, Path unit) {
        return generated.relativize(unit).toString().replace('\\', '/');
    }

    public Ids ids() {
        return ids;
    }

    /** New classes have to initialize themselves on first use: the start of the program is over. */
    public Set<String> lazyClasses(Collection<String> all) {
        Set<String> lazy = new HashSet<>(all);
        lazy.removeAll(eager);
        return lazy;
    }

    /** Objects that the linker added to the cache since the snapshot was made. */
    public List<Path> newObjects() throws IOException {
        Set<String> known = new HashSet<>(Files.readAllLines(dir.resolve("lto.txt")));
        try (var files = Files.list(cache())) {
            return files.filter(f -> f.getFileName().toString().startsWith("llvmcache-") && !known.contains(f.getFileName().toString()))
                .sorted().toList();
        }
    }

    List<Path> cachedObjects() throws IOException {
        List<Path> out = new ArrayList<>();
        for (String name : Files.readAllLines(dir.resolve("lto.txt"))) {
            if (!name.startsWith("llvmcache-")) continue;
            Path object = cache().resolve(name);
            if (!Files.isRegularFile(object)) throw new ReloadRefusedException("the snapshot misses " + object);
            out.add(object);
        }
        return out;
    }

    /** The cache keeps exactly the objects of the running program, so that new files are changed units. */
    void dropNewObjects() throws IOException {
        for (Path object : newObjects()) Files.deleteIfExists(object);
    }

    // ------------------------------------------------------------------ what live objects depend on

    /** Objects of the running program were allocated and counted under these decisions. */
    public void checkFacts(Module module, List<Path> llFiles) throws IOException {
        List<String> changed = new ArrayList<>();
        Set<String> now = factsOf(module);
        for (String fact : now) if (!facts.contains(fact) && concernsKnownClass(fact)) changed.add(fact);
        for (String fact : facts) if (!now.contains(fact)) changed.add(fact);
        Set<String> names = new TreeSet<>();
        for (String fact : changed) names.add(fact.substring(fact.indexOf('\t') + 1) + " (" + fact.substring(0, fact.indexOf('\t')) + ")");
        layoutsOf(llFiles).forEach((name, layout) -> {
            String before = layouts.get(name);
            if (before != null && !before.equals(layout)) names.add(name + " (layout)");
        });
        if (names.isEmpty()) return;
        throw new ReloadRefusedException("the change needs another memory layout or ownership of objects that already exist: "
            + String.join(", ", names.stream().limit(8).toList()) + (names.size() > 8 ? " and " + (names.size() - 8) + " more" : "")
            + ". Rebuild and restart the program");
    }

    private boolean concernsKnownClass(String fact) {
        String name = fact.substring(fact.indexOf('\t') + 1);
        if (name.startsWith("[")) {
            name = name.substring(name.lastIndexOf('[') + 1);
            if (name.startsWith("L")) name = name.substring(1, name.length() - (name.endsWith(";") ? 1 : 0));
        }
        int dot = name.indexOf('.');
        return classes.contains(dot > 0 ? name.substring(0, dot) : name);
    }

    private static Set<String> factsOf(Module module) {
        Set<String> out = new TreeSet<>();
        RefCountPlan plan = module.getRefCountPlan();
        if (plan == null) return out;
        plan.getCountedClasses().forEach(c -> out.add("counted\t" + c));
        plan.getCountDeclarers().forEach(c -> out.add("holds the count\t" + c));
        plan.getCountedFields().forEach((c, fields) -> fields.forEach(f -> out.add("counted field\t" + (f.contains(".") ? f : c + "." + f))));
        plan.getCountedArrayTypes().forEach(c -> out.add("counted array\t" + c));
        plan.getCyclicClasses().forEach(c -> out.add("cyclic\t" + c));
        plan.getWeakFields().forEach(f -> out.add("weak field\t" + f));
        plan.getTrackedArrays().forEach(c -> out.add("tracked array\t" + c));
        plan.getOwnedArrayFields().forEach((c, fields) -> fields.forEach(f -> out.add("owned array\t" + (f.contains(".") ? f : c + "." + f))));
        plan.getOwnedObjectFields().forEach(f -> out.add("owned object\t" + f));
        plan.getCoAllocatedFields().forEach(f -> out.add("allocated together\t" + f));
        plan.getUnsharedClasses().forEach(c -> out.add("unshared\t" + c));
        plan.getUnsharedFields().forEach(f -> out.add("unshared field\t" + f));
        plan.getUnsharedArrayFields().forEach(f -> out.add("unshared array\t" + f));
        plan.getUnsharedObjectFields().forEach(f -> out.add("unshared object\t" + f));
        return out;
    }

    private static Map<String, String> layoutsOf(List<Path> llFiles) throws IOException {
        Map<String, String> out = new ConcurrentHashMap<>();
        try {
            llFiles.parallelStream().filter(p -> p.toString().endsWith(".ll")).forEach(p -> {
                try (BufferedReader in = Files.newBufferedReader(p, StandardCharsets.UTF_8)) {
                    for (String line = in.readLine(); line != null && !line.startsWith("define "); line = in.readLine()) {
                        int at = line.startsWith("%") ? line.indexOf(" = type ") : -1;
                        if (at > 0) out.putIfAbsent(line.substring(0, at), line.substring(at + 8));
                    }
                } catch (IOException e) {
                    throw new UncheckedIOException(e);
                }
            });
        } catch (UncheckedIOException e) {
            throw e.getCause();
        }
        return out;
    }

    // ------------------------------------------------------------------ files

    public static String hash(Path file) throws IOException {
        MessageDigest digest = ProgramObjects.sha256();
        try (InputStream in = new DigestInputStream(Files.newInputStream(file), digest)) {
            in.transferTo(OutputStream.nullOutputStream());
        }
        return HexFormat.of().formatHex(digest.digest());
    }

    /** Another version of the analyses would not reproduce the decisions of the running program. */
    private static String jnativeHash() throws IOException {
        try {
            Path code = Path.of(Snapshot.class.getProtectionDomain().getCodeSource().getLocation().toURI());
            return Files.isRegularFile(code) ? hash(code) : "directory";
        } catch (java.net.URISyntaxException e) {
            throw new IOException(e);
        }
    }

    private static boolean isEmpty(Path dir) throws IOException {
        try (var files = Files.list(dir)) {
            return files.findAny().isEmpty();
        }
    }

    static void copyTree(Path from, Path to) throws IOException {
        Files.createDirectories(to.toAbsolutePath().getParent());
        try (var files = Files.walk(from)) {
            for (Path file : (Iterable<Path>) files::iterator) {
                Path target = to.resolve(from.relativize(file).toString());
                if (Files.isDirectory(file)) Files.createDirectories(target);
                else Files.copy(file, from.equals(file) ? to : target, StandardCopyOption.REPLACE_EXISTING);
            }
        }
    }

    static void deleteTree(Path root) throws IOException {
        if (!Files.exists(root)) return;
        Files.walkFileTree(root, new SimpleFileVisitor<>() {
            @Override
            public FileVisitResult visitFile(Path file, BasicFileAttributes attributes) throws IOException {
                Files.delete(file);
                return FileVisitResult.CONTINUE;
            }

            @Override
            public FileVisitResult postVisitDirectory(Path directory, IOException e) throws IOException {
                if (e != null) throw e;
                Files.delete(directory);
                return FileVisitResult.CONTINUE;
            }
        });
    }
}
