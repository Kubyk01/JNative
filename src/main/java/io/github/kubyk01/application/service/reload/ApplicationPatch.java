package io.github.kubyk01.application.service.reload;

import io.github.kubyk01.application.service.codegen.llvm.LlvmRuntime;
import io.github.kubyk01.application.service.codegen.llvm.LlvmTypeMapper;

import java.io.IOException;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.Path;
import java.util.ArrayDeque;
import java.util.ArrayList;
import java.util.Collection;
import java.util.Deque;
import java.util.HashMap;
import java.util.HashSet;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Map;
import java.util.Set;
import java.util.TreeMap;
import java.util.TreeSet;
import java.util.regex.Matcher;
import java.util.regex.Pattern;

/**
 * The patch where {@code HotCode#application} holds: all methods of the application, with the functions and constants
 * that the program lacks for them. Everything else of the program stays as it is, so a change that would alter it is refused.
 */
public final class ApplicationPatch {

    /** Line of a unit that says what a name is, without defining a function or data. */
    private static final Pattern DECLARED = Pattern.compile(
        "(?m)^(?:declare [^@\\n]*@([\\w.$]+)\\(.*|@([\\w.$]+) = external .*|(%[\\w.$]+) += type .*)\\n");
    private static final Pattern TYPE = Pattern.compile("%[\\w.$]+");
    private static final Pattern LINKAGE = Pattern.compile("\\b(weak|linkonce_odr|hidden|internal|private) ");

    private static final class Unit {
        final String text;
        final Map<String, String> declared = new HashMap<>();
        final Map<String, IrDefinitions.Definition> own;

        Unit(Path file, Map<String, IrDefinitions.Definition> own) throws IOException {
            text = IrDefinitions.source(file);
            this.own = own;
            Matcher m = DECLARED.matcher(text);
            while (m.find()) {
                declared.put(m.group(1) != null ? m.group(1) : m.group(2) != null ? m.group(2) : m.group(3), m.group());
            }
        }
    }

    private record Wanted(String name, IrDefinitions.Definition definition) {}

    private final Set<String> known;
    private final IrDefinitions now;
    private final Unit application;
    private final Map<Path, Unit> units = new HashMap<>();
    private final Map<String, String> carried = new LinkedHashMap<>();
    private final Map<String, String> declarations = new LinkedHashMap<>();
    private final Deque<Wanted> wanted = new ArrayDeque<>();
    private final Set<String> lacking = new TreeSet<>();

    private ApplicationPatch(Set<String> known, IrDefinitions now, Unit application) {
        this.known = known;
        this.now = now;
        this.application = application;
    }

    // ------------------------------------------------------------------ when the program is built

    /** Returns everything that a later version of the application may refer to. */
    public static Set<String> record(Snapshot snapshot, Collection<Path> units, Path application) throws IOException {
        List<Path> others = new ArrayList<>(units);
        others.remove(application);
        IrDefinitions all = IrDefinitions.of(others);
        Set<String> names = new TreeSet<>();
        List<String> lines = new ArrayList<>();
        new TreeMap<>(all.byName).forEach((name, d) -> {
            if (!PatchBuilder.descriptive(name)) lines.add(name + " " + Long.toHexString(d.hash()));
            if (d.visible() && (d.kind() == IrDefinitions.Kind.FUNCTION || name.matches("(gv_|vtable_(?!methods_)|refclass_|__type_info_).*"))) {
                names.add(name);
            }
        });
        all.runtime.removeAll(IrDefinitions.of(List.of(application)).byName.keySet());
        names.addAll(all.runtime);
        Files.write(snapshot.file("definitions.txt"), lines);
        Files.writeString(snapshot.file("application.ir"), IrDefinitions.source(application), StandardCharsets.ISO_8859_1);
        return names;
    }

    public static void recordNames(Snapshot snapshot, Collection<String> names, List<String> methods) throws IOException {
        Files.write(snapshot.file("names.txt"), names);
        Files.write(snapshot.file("methods.txt"), methods);
    }

    // ------------------------------------------------------------------ when it changed

    public static byte[] build(Snapshot snapshot, Path generated, String unit, Set<String> newMethods) throws IOException {
        Path application = generated.resolve(unit);
        List<Path> others = new ArrayList<>();
        try (var files = Files.walk(generated)) {
            files.filter(f -> f.toString().endsWith(".ll") && !f.equals(application)).forEach(others::add);
        }
        IrDefinitions now = IrDefinitions.of(others);
        checkUnchanged(snapshot, now);

        Map<String, IrDefinitions.Definition> own = IrDefinitions.of(List.of(application)).byName;
        ApplicationPatch patch = new ApplicationPatch(new HashSet<>(Files.readAllLines(snapshot.file("names.txt"))), now,
            new Unit(application, own));
        for (String name : patch.application.declared.keySet()) {
            if (!name.startsWith("%") && !name.startsWith("llvm.")) patch.need(name, patch.application);
        }
        // The program still has methods that the new version does not use any more, and may be running them.
        List<String> methods = Files.readAllLines(snapshot.file("methods.txt"));
        Path before = snapshot.file("application.ir");
        Map<String, IrDefinitions.Definition> old = IrDefinitions.of(List.of(snapshot.file("application.ir"))).byName;
        patch.units.put(before, new Unit(before, old));
        for (String method : methods) {
            if (!own.containsKey(method)) patch.wanted.add(new Wanted(method, old.get(method)));
        }
        patch.carry();

        StringBuilder out = new StringBuilder(snapshot.get("application-id"));
        for (String method : newMethods) {
            String owner = method.substring(0, method.indexOf('(')), name = LlvmRuntime.mangleFunction(method);
            String sibling = sibling(snapshot, methods, owner.substring(0, owner.lastIndexOf('.')));
            if (own.containsKey(name) && sibling != null) out.append(";owner ").append(name).append(' ').append(sibling).append('\n');
        }
        Matcher m = DECLARED.matcher(patch.application.text);
        while (m.find()) {
            String name = m.group(1) != null ? m.group(1) : m.group(2);
            m.appendReplacement(out, name != null && patch.carried.containsKey(name) ? "" : Matcher.quoteReplacement(m.group()));
        }
        m.appendTail(out);
        out.append('\n');
        patch.declarations.forEach((name, line) -> {
            if (!patch.carried.containsKey(name)) out.append(line);
        });
        patch.carried.values().forEach(out::append);
        if (!patch.carried.isEmpty()) System.out.println("The patch brings " + patch.carried.size() + " more function(s) and constant(s)");
        return out.toString().getBytes(StandardCharsets.ISO_8859_1);
    }

    private static void checkUnchanged(Snapshot snapshot, IrDefinitions now) throws IOException {
        List<String> changed = new ArrayList<>();
        for (String line : Files.readAllLines(snapshot.file("definitions.txt"))) {
            int space = line.indexOf(' ');
            IrDefinitions.Definition d = now.byName.get(line.substring(0, space));
            if (d != null && !Long.toHexString(d.hash()).equals(line.substring(space + 1))) changed.add(line.substring(0, space));
        }
        if (!changed.isEmpty()) {
            throw new ReloadRefusedException("the change alters " + changed.size() + " item(s) outside of the application: "
                + String.join(", ", changed.subList(0, Math.min(8, changed.size()))) + (changed.size() > 8 ? ", ..." : "")
                + ". Rebuild and restart the program");
        }
    }

    /** Makes sure that the program or the patch has {@code name}, which code of {@code from} uses. */
    private void need(String name, Unit from) {
        if (known.contains(name) || IrDefinitions.text(name) || carried.containsKey(name)) return;
        IrDefinitions.Definition d = from.own.get(name);
        if (d == null) d = now.byName.get(name);
        // Only a full build can add memory that changes, and it knows whether the runtime has its own version of a method.
        if (d == null || d.kind() == IrDefinitions.Kind.DATA || d.fallback()) lacking.add(name);
        else wanted.add(new Wanted(name, d));
    }

    private void carry() throws IOException {
        while (!wanted.isEmpty()) {
            Wanted next = wanted.poll();
            if (carried.containsKey(next.name)) continue;
            Path file = next.definition.unit();
            Unit unit = units.get(file);
            if (unit == null) units.put(file, unit = new Unit(file, now.byName));
            String text = unit.text.substring(next.definition.start(), next.definition.end());
            carried.put(next.name, text);
            Matcher m = IrDefinitions.NAME.matcher(text);
            while (m.find()) {
                String name = m.group(1);
                if (application.own.containsKey(name)) continue;
                declare(name, unit);
                if (!name.startsWith("llvm.")) need(name, unit);
            }
            types(text, unit);
        }
        if (lacking.isEmpty()) return;
        throw new ReloadRefusedException("the change needs " + lacking.size() + " thing(s) that the program does not have: "
            + String.join(", ", lacking.stream().limit(8).toList()) + (lacking.size() > 8 ? ", ..." : "") + ". Rebuild and restart the program");
    }

    private void declare(String name, Unit unit) {
        if (application.declared.containsKey(name) || declarations.containsKey(name)) return;
        String line = unit.declared.get(name);
        if (line == null) {
            IrDefinitions.Definition d = unit.own.get(name);
            if (d == null) return;
            if (d.kind() != IrDefinitions.Kind.FUNCTION) {
                line = "@" + name + " = external global i8\n";
            } else {
                int at = unit.text.indexOf('(', unit.text.indexOf('@', d.start())), depth = 0;
                do {
                    if (unit.text.charAt(at) == '(') depth++;
                    else if (unit.text.charAt(at) == ')') depth--;
                    at++;
                } while (depth > 0);
                line = "declare " + LINKAGE.matcher(unit.text.substring(d.start() + 7, at)).replaceAll("") + "\n";
            }
        }
        declarations.put(name, line);
        types(line, unit);
    }

    private void types(String text, Unit unit) {
        Matcher m = TYPE.matcher(text);
        while (m.find()) {
            String line = unit.declared.get(m.group());
            if (line == null || application.declared.containsKey(m.group()) || declarations.putIfAbsent(m.group(), line) != null) continue;
            types(line, unit);
        }
    }

    /** A method of the same class that the program has: it stands for the new one when somebody asks for the calling class. */
    private static String sibling(Snapshot snapshot, List<String> methods, String owner) throws IOException {
        String prefix = "fn_" + LlvmTypeMapper.sanitizeIdentifier(owner) + "_";
        List<String> longer = Files.readAllLines(snapshot.file("classes.txt")).stream()
            .map(c -> "fn_" + LlvmTypeMapper.sanitizeIdentifier(c) + "_").filter(c -> c.length() > prefix.length() && c.startsWith(prefix)).toList();
        return methods.stream().filter(m -> m.startsWith(prefix) && longer.stream().noneMatch(m::startsWith)).findFirst().orElse(null);
    }
}
