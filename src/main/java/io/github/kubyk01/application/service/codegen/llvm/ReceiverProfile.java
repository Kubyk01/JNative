package io.github.kubyk01.application.service.codegen.llvm;

import io.github.kubyk01.domain.ir.BasicBlock;
import io.github.kubyk01.domain.ir.Function;
import io.github.kubyk01.domain.ir.Instruction;
import io.github.kubyk01.domain.ir.Module;
import io.github.kubyk01.domain.ir.Opcode;
import io.github.kubyk01.util.LlvmUtil;

import java.io.BufferedReader;
import java.io.IOException;
import java.io.InputStreamReader;
import java.nio.charset.StandardCharsets;
import java.nio.file.Path;
import java.util.ArrayList;
import java.util.Comparator;
import java.util.HashMap;
import java.util.HashSet;
import java.util.IdentityHashMap;
import java.util.List;
import java.util.Map;
import java.util.Set;
import java.util.TreeSet;
import java.util.concurrent.ConcurrentHashMap;
import java.util.concurrent.ConcurrentMap;
import java.util.concurrent.ConcurrentSkipListSet;
import java.util.function.UnaryOperator;

/**
 * What a recorded run tells the compiler: how often each method ran, and which classes the calls through
 * method tables met. A lookup compares the class with those before it reads any table.
 *
 * <p>The comparison is a call to a function of its own unit, which is inlined when the program is linked.
 * Its branches would not fit the recorded counts, and those are attached when a unit is compiled. For the
 * same reason the call has the inlining cost of the code it stands for.</p>
 */
public final class ReceiverProfile {

    public static final String UNIT = "_receivers.ll";
    public static final String LINKER_SCRIPT = "_receivers.ld";
    static final String LOOKUP = "__jnative_recorded_lookup_";
    static final String CHECK = "__jnative_recorded_check_";
    /** Stands where the recorded build has a poll and this one does not, so that both are alike when the counts are attached. */
    static final String NO_POLL = "__jnative_recorded_no_poll";
    static final String SEEN = "__jnative_saw_receiver";

    /** Name of a counter in the LLVM profile; jnative_runtime/receivers.c writes them. */
    private static final String COUNTER = "jnative.receiver.";
    private static final String COUNTS = "    Block counts: [";
    /** The part of an address that a reference holds, as a symbol of the linker script. */
    private static final String CLASS_REF = "vtable_ref_";

    private static final int LOAD_COST = 5, CALL_COST = 25;
    private static final int MAX_CLASSES = 2;
    private static final double SECOND_CLASS = 0.03, COVERED = 0.8;
    /** Calls below this share of all recorded lookups keep the plain lookup. */
    private static final double RELEVANT = 1.0 / 200_000;

    private record Receiver(String className, long count) {}

    private final boolean recording;
    private final boolean active;
    private final Map<Long, List<Receiver>> recorded;
    private final Map<String, Long> runs;
    private final Set<String> classes = new HashSet<>();
    private final Set<String> recordedVtables = new HashSet<>();
    private final Map<Instruction, Long> sites = new IdentityHashMap<>();
    private final Map<String, List<String>> tables = new HashMap<>();
    private final Set<String> instances = new HashSet<>();
    private final ConcurrentMap<String, String> lookups = new ConcurrentHashMap<>();
    private final ConcurrentMap<String, String> checks = new ConcurrentHashMap<>();
    private final Set<String> compared = new ConcurrentSkipListSet<>();
    private boolean classSymbols;

    private ReceiverProfile(boolean recording, boolean active, Map<Long, List<Receiver>> recorded, Map<String, Long> runs) {
        this.recording = recording;
        this.active = active;
        this.recorded = recorded;
        this.runs = runs;
        recorded.values().forEach(site -> site.forEach(r -> classes.add(r.className())));
        for (String name : classes) recordedVtables.add("@vtable_" + LlvmTypeMapper.sanitizeIdentifier(name));
    }

    public static ReceiverProfile none() {
        return new ReceiverProfile(false, false, Map.of(), Map.of());
    }

    public static ReceiverProfile recording() {
        return new ReceiverProfile(true, true, Map.of(), Map.of());
    }

    /** {@code tool}: the llvm-profdata of the compiler. */
    public static ReceiverProfile read(String tool, Path profile) throws IOException, InterruptedException {
        Process process = new ProcessBuilder(tool, "show", "--counts", "--all-functions", profile.toString())
            .redirectError(ProcessBuilder.Redirect.INHERIT).start();
        Map<Long, List<Receiver>> all = new HashMap<>();
        Map<String, Long> runs = new HashMap<>();
        try (BufferedReader reader = new BufferedReader(new InputStreamReader(process.getInputStream(), StandardCharsets.UTF_8))) {
            String name = "";
            for (String line = reader.readLine(); line != null; line = reader.readLine()) {
                if (line.startsWith("  ") && line.charAt(2) != ' ' && line.endsWith(":")) {
                    name = line.substring(2, line.length() - 1);
                } else if (line.startsWith(COUNTS)) {
                    long most = 0;
                    for (String count : line.substring(COUNTS.length(), line.length() - 1).split(", "))
                        if (!count.isEmpty()) most = Math.max(most, Long.parseLong(count));
                    if (most == 0) continue;
                    if (name.startsWith(COUNTER)) {
                        int site = COUNTER.length(), end = site + 16;
                        all.computeIfAbsent(Long.parseUnsignedLong(name, site, end, 16), k -> new ArrayList<>())
                            .add(new Receiver(name.substring(end + 1), most));
                    } else {
                        runs.merge(name, most, Math::max);
                    }
                }
            }
        }
        int exit = process.waitFor();
        if (exit != 0) throw new IOException(tool + " cannot read " + profile + " (exit code " + exit + ")");
        double total = all.values().stream().mapToDouble(ReceiverProfile::sum).sum();
        Map<Long, List<Receiver>> usual = new HashMap<>();
        all.forEach((site, met) -> {
            List<Receiver> few = few(met);
            if (!few.isEmpty() && sum(met) >= total * RELEVANT) usual.put(site, few);
        });
        if (!all.isEmpty()) System.out.println("Receiver classes: " + usual.size() + " of " + all.size()
            + " recorded call(s) and type check(s) meet one or two classes.");
        return new ReceiverProfile(false, !all.isEmpty(), usual, runs);
    }

    private static double sum(List<Receiver> receivers) {
        return receivers.stream().mapToDouble(Receiver::count).sum();
    }

    /** The classes worth a comparison, the most frequent first, or none when the receivers differ too much. */
    private static List<Receiver> few(List<Receiver> met) {
        double total = sum(met);
        List<Receiver> few = met.stream()
            .sorted(Comparator.comparingLong(Receiver::count).reversed().thenComparing(Receiver::className))
            .limit(MAX_CLASSES).filter(r -> r.count() >= total * SECOND_CLASS).toList();
        return sum(few) >= total * COVERED ? few : List.of();
    }

    /** Whether this build records or uses a recording. Both must hand LLVM the same branches. */
    boolean active() {
        return active;
    }

    boolean isRecording() {
        return recording;
    }

    /** How often the busiest block of the method ran in the recording. */
    long runs(String method) {
        return runs.getOrDefault(method, 0L);
    }

    /** The linker can compute the reference to a class, so that a comparison needs neither a register nor a shift. */
    void setClassSymbols(boolean classSymbols) {
        this.classSymbols = classSymbols;
    }

    /** Names the calls and type checks of every function, equally in the recording and in the build that uses it. */
    void index(Module module) {
        if (!active()) return;
        for (Function function : module.getFunctions()) {
            Map<String, Integer> seen = new HashMap<>();
            for (BasicBlock block : function.getBlocks()) {
                for (Instruction inst : block.getInstructions()) {
                    boolean check = inst.getOpcode() == Opcode.INSTANCEOF || inst.getOpcode() == Opcode.CHECKCAST;
                    if (!check && inst.getOpcode() != Opcode.VIRTUAL_CALL && inst.getOpcode() != Opcode.INTERFACE_CALL) continue;
                    String asks = check ? "is " + LlvmUtil.extractTypeName(inst) : LlvmUtil.extractCalleeName(inst);
                    if (asks == null) continue;
                    long site = hash(function.getName() + '\n' + asks + '\n' + seen.merge(asks, 1, Integer::sum));
                    if (check || recording || recorded.containsKey(site)) sites.put(inst, site);
                }
            }
        }
    }

    /** Keeps what a method table of a recorded class contains; {@code iface} is null for its virtual methods. */
    void table(String className, String iface, List<String> entries) {
        if (classes.contains(className)) tables.put(className + '\n' + (iface == null ? "" : iface), List.copyOf(entries));
    }

    /** Keeps which recorded classes are of this type. */
    void instances(String type, List<String> vtables) {
        for (String vtable : vtables) if (recordedVtables.contains(vtable)) instances.add(type + '\n' + vtable);
    }

    /** Appended to a lookup when the build records. */
    String seen(Instruction call, String vtable) {
        Long site = recording ? sites.get(call) : null;
        return site == null ? "" : seen(vtable, String.valueOf(site));
    }

    private static String seen(String vtable, String site) {
        return "  call void @" + SEEN + "(%JNativeVTable* " + vtable + ", i64 " + site + ") nounwind willreturn \"call-inline-cost\"=\"0\"\n";
    }

    /** Writes the lookup that asks for the recorded classes first, or returns false. */
    boolean append(StringBuilder out, Instruction call, String iface, MethodSlot slot, String vtable, String method) {
        Long site = recording ? null : sites.get(call);
        if (site == null) return false;
        StringBuilder body = new StringBuilder();
        if (!guards(body, recorded.get(site), name -> {
            List<String> entries = tables.get(name + '\n' + (iface == null ? "" : iface));
            String entry = entries == null || slot.index() >= entries.size() ? "" : entries.get(slot.index());
            return !entry.contains("@") || entry.contains("@__jnative_vtable_missing_") ? null : entry;
        })) return false;
        String found = slot.append(body, name -> "%" + name, "%vtable");
        body.append("  ret i8* ").append(found).append("\n}\n");
        String text = body.toString(), name = LOOKUP + Long.toHexString(hash(text));
        lookups.put(name, text);
        out.append("  ").append(method).append(" = call i8* @").append(name).append("(%JNativeVTable* ").append(vtable)
            .append(") nounwind willreturn memory(read) \"call-inline-cost\"=\"").append(slot.cost()).append("\"\n");
        return true;
    }

    /**
     * Writes a type check as a call, or returns false when nothing is recorded and the method tests itself.
     * Every check calls a function or passes a number of its own. Otherwise LLVM would merge the two of
     * {@code if (x instanceof T) ((T) x)} in one of the two builds only, and the counts would not fit.
     */
    boolean check(StringBuilder out, Instruction inst, String type, LlvmGlobalEmitter.TypeTest test, String vtable, String match) {
        Long site = sites.get(inst);
        if (site == null) return false;
        List<Receiver> met = recorded.get(site);
        String name = CHECK + (met == null ? LlvmTypeMapper.sanitizeIdentifier(type) : Long.toHexString(site));
        checks.computeIfAbsent(name, k -> {
            StringBuilder body = new StringBuilder(recording ? seen("%vtable", "%site") : "");
            if (met != null) guards(body, met, c -> !tables.containsKey(c + '\n') ? null
                : "i1 " + instances.contains(type + '\n' + "@vtable_" + LlvmTypeMapper.sanitizeIdentifier(c)));
            int[] names = {0};
            UnaryOperator<String> unique = n -> "%" + n + names[0]++;
            String[] inRanges = test.inRanges(body, unique, "%vtable");
            if (test.bits() == null) return body.append("  ret i1 ").append(inRanges[0]).append("\n}\n").toString();
            body.append("  br i1 ").append(inRanges[0]).append(", label %bitmap, label %outside\noutside:\n  ret i1 false\nbitmap:\n");
            String bit = test.inBits(body, unique, inRanges[1]);
            return body.append("  ret i1 ").append(bit).append("\n}\n").toString();
        });
        int cost = 3 * LOAD_COST * (test.bits() != null ? 3 : test.ranges().length / 2);
        out.append("  ").append(match).append(" = call i1 @").append(name).append("(%JNativeVTable* ").append(vtable).append(", i64 ")
            .append(site).append(") nounwind willreturn memory(read) \"call-inline-cost\"=\"").append(cost).append("\"\n");
        return true;
    }

    /** Compares with the classes, the most frequent first, and returns the answer for each. False if there is none. */
    private boolean guards(StringBuilder body, List<Receiver> met, UnaryOperator<String> answer) {
        double rest = sum(met);
        int guards = 0;
        for (Receiver receiver : met) {
            String known = answer.apply(receiver.className());
            if (known == null) continue;
            if (guards == 0 && classSymbols) body.append("  %address = ptrtoint %JNativeVTable* %vtable to i64\n  %shifted = lshr exact i64 %address, ")
                .append(JNativeLayout.JN_REF_SHIFT).append("\n  %class = trunc i64 %shifted to i32\n");
            String name = LlvmTypeMapper.sanitizeIdentifier(receiver.className());
            compared.add(name);
            rest -= receiver.count();
            body.append("  %same").append(guards).append(classSymbols
                    ? " = icmp eq i32 %class, ptrtoint (i8* @" + CLASS_REF + name + " to i32)\n"
                    : " = icmp eq %JNativeVTable* %vtable, @vtable_" + name + "\n")
                .append("  br i1 %same").append(guards).append(", label %hit").append(guards).append(", label %miss").append(guards)
                .append(", !prof !{!\"branch_weights\", i32 ").append(weight(receiver.count(), rest)).append(", i32 ")
                .append(weight(rest, receiver.count())).append("}\nhit").append(guards).append(":\n  ret ").append(known)
                .append("\nmiss").append(guards++).append(":\n");
        }
        return guards > 0;
    }

    private static long weight(double count, double other) {
        return Math.max(1, Math.round(10_000 * count / (count + other)));
    }

    /** Where the tables of a class hold the method. {@code column} is -1 for an interface that is searched by its {@code id}. */
    record MethodSlot(boolean iface, int column, int id, int index) {

        int cost() {
            return !iface ? 2 * LOAD_COST : column >= 0 ? 3 * LOAD_COST : 4 * LOAD_COST + CALL_COST;
        }

        /** Writes the lookup and returns the name of the method's address. */
        String append(StringBuilder out, UnaryOperator<String> names, String vtable) {
            String table;
            if (!iface) {
                String field = names.apply("methods_field_ptr");
                table = names.apply("methods_arr");
                out.append("  ").append(field).append(" = getelementptr %JNativeVTable, %JNativeVTable* ").append(vtable)
                    .append(", i32 0, i32 0\n  ").append(table).append(" = load i8**, i8*** ").append(field).append("\n");
            } else {
                table = names.apply("itable_ptr");
                if (column >= 0) {
                    String field = names.apply("itables_field"), row = names.apply("itables"), cell = names.apply("itable_cell");
                    out.append("  ").append(field).append(" = getelementptr %JNativeVTable, %JNativeVTable* ").append(vtable)
                        .append(", i32 0, i32 5\n  ").append(row).append(" = load i8***, i8**** ").append(field).append("\n  ")
                        .append(cell).append(" = getelementptr i8**, i8*** ").append(row).append(", i32 ").append(column)
                        .append("\n  ").append(table).append(" = load i8**, i8*** ").append(cell).append("\n");
                } else {
                    String field = names.apply("ifacemap_field_ptr"), map = names.apply("ifacemap_ptr");
                    out.append("  ").append(field).append(" = getelementptr %JNativeVTable, %JNativeVTable* ").append(vtable)
                        .append(", i32 0, i32 1\n  ").append(map).append(" = load %JNativeIfaceMap*, %JNativeIfaceMap** ")
                        .append(field).append("\n  ").append(table)
                        .append(" = call i8** @__jnative_lookup_itable(%JNativeIfaceMap* ").append(map).append(", i32 ")
                        .append(id).append(")\n");
                }
            }
            String entry = names.apply("funcptr_gep"), method = names.apply("funcptr");
            out.append("  ").append(entry).append(" = getelementptr i8*, i8** ").append(table).append(", i32 ").append(index)
                .append("\n  ").append(method).append(" = load i8*, i8** ").append(entry).append("\n");
            return method;
        }
    }

    /** The functions behind the lookups and type checks, or null when there are none. */
    String unit() {
        if (!active) return null;
        StringBuilder out = new StringBuilder();
        out.append("define hidden void @").append(NO_POLL).append("() alwaysinline nounwind willreturn memory(none) {\n  ret void\n}\n");
        if (classSymbols) for (String name : compared) {
            out.append("@").append(CLASS_REF).append(name).append(" = external dso_local global i8, !absolute_symbol !{i64 0, i64 4294967296}\n");
        }
        for (String name : new TreeSet<>(lookups.keySet())) {
            out.append("define hidden i8* @").append(name)
                .append("(%JNativeVTable* %vtable) alwaysinline nounwind willreturn memory(read) {\n").append(lookups.get(name));
        }
        for (String name : new TreeSet<>(checks.keySet())) {
            out.append("define hidden i1 @").append(name).append("(%JNativeVTable* %vtable, i64 %site) alwaysinline nounwind willreturn")
                .append(recording ? " {\n" : " memory(read) {\n").append(checks.get(name));
        }
        return out.toString();
    }

    /** Defines the references to all recorded classes, also to those that only a later reload brings back. */
    String linkerScript() {
        if (!classSymbols || compared.isEmpty()) return null;
        StringBuilder out = new StringBuilder();
        for (String className : new TreeSet<>(classes)) {
            String name = LlvmTypeMapper.sanitizeIdentifier(className), vtable = "vtable_" + name;
            out.append(CLASS_REF).append(name).append(" = DEFINED(").append(vtable).append(") ? ").append(vtable).append(" >> ").append(JNativeLayout.JN_REF_SHIFT).append(" : 0;\n");
        }
        return out.toString();
    }

    private static long hash(String text) {
        long h = 0xcbf29ce484222325L;
        for (int i = 0; i < text.length(); i++) h = (h ^ text.charAt(i)) * 0x100000001b3L;
        h = (h ^ (h >>> 32)) * 0x9e3779b97f4a7c15L;
        h ^= h >>> 29;
        return h == 0 ? 1 : h;
    }
}
