package io.github.kubyk01.application.service.reload;

import io.github.kubyk01.application.service.codegen.llvm.JNativeLayout;
import io.github.kubyk01.application.service.codegen.llvm.LlvmFunctionEmitter;
import io.github.kubyk01.application.service.codegen.llvm.LoopEntries;

import java.io.ByteArrayOutputStream;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.nio.charset.StandardCharsets;
import java.util.ArrayDeque;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.Comparator;
import java.util.Deque;
import java.util.HashMap;
import java.util.HashSet;
import java.util.IdentityHashMap;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Map;
import java.util.Set;
import java.util.TreeMap;
import java.util.TreeSet;
import java.util.regex.Pattern;

import static io.github.kubyk01.application.service.reload.ObjectFile.*;
import static io.github.kubyk01.application.service.reload.ProgramObjects.*;

/**
 * Turns the difference between the objects of the running program and those of the changed program into a patch:
 * every function whose machine code differs, with the new functions and data that they need. Data of the running
 * program cannot change under it, so a difference there refuses the reload.
 */
final class PatchBuilder {

    /** {@code units}: bitcode of the changed units by the functions they define, for the JIT. */
    record Input(ProgramImage image, ProgramObjects base, ProgramObjects next, Map<String, byte[]> units, boolean verified) {}

    record Patch(byte[] bytes, List<String> replaced, List<String> added, boolean contract) {}

    /** Tables that only describe the program: the running one keeps its own, rows for new functions travel in the patch. */
    private static final Pattern DESCRIPTIVE = Pattern.compile("jnative_function_index(_size)?|jnative_function_info(_strings)?"
        + "|__jnative_ref_fixups(_count)?|__jnative_ref_rvas|__jnative_literal_pool(_size)?|jnative_symbol_class_map(_size)?"
        + "|__jnative_annot_[a-z]+_\\d+|jnative_annotation_classes(_size)?"
        + "|jnative_caller_sensitive_symbols(_size)?|jnative_package_locations(_size)?|jnative_package_manifest_\\d+"
        + "|jnative_bitcode.*|jnative_runtime_.*|jnative_embedded_.*");

    static boolean descriptive(String name) {
        return DESCRIPTIVE.matcher(name).matches();
    }

    private static final class Out {
        final int index;
        final Piece piece;
        final byte[] data;
        int symbol;

        Out(int index, Piece piece) {
            this.index = index;
            this.piece = piece;
            Section s = piece.in();
            data = s.type() == SHT_NOBITS ? new byte[0] : piece.elf().bytes(s.offset() + piece.start(), piece.end() - piece.start());
        }
    }

    private record OutSymbol(String name, int type, int binding, int section, long value, long size) {}

    /** {@code symbol} is an entry of {@link #symbols}, or a shipped piece when {@code out} is set. */
    private record Reference(Out out, int symbol, long addend) {}

    private record OutRelocation(long offset, int type, int bias, int size, Reference to) {}

    private record Row(String method, String descriptor, int access, Target mirror) {}

    private record Fixup(long offset, Target target) {}

    private final Input in;
    private final boolean coff;
    private final Map<Piece, Out> shipped = new LinkedHashMap<>();
    private final Deque<Out> pending = new ArrayDeque<>();
    private final Map<Out, List<OutRelocation>> relocations = new HashMap<>();
    private final Map<Piece, Symbol> replaced = new LinkedHashMap<>();
    private final Map<Piece, Symbol> inImage = new HashMap<>();
    private final List<OutSymbol> symbols = new ArrayList<>();
    private final Map<String, Integer> symbolIndex = new HashMap<>();
    private Map<Piece, List<Fixup>> fixups;
    private Map<String, Row> rows;

    private PatchBuilder(Input in) {
        this.in = in;
        this.coff = in.image().coff();
    }

    static Patch build(Input in) {
        return new PatchBuilder(in).run();
    }

    private Patch run() {
        findChanges();
        for (Piece p : replaced.keySet()) ship(p);
        int fixed = 0;
        List<Out> done = new ArrayList<>();
        while (!pending.isEmpty() || fixed < done.size()) {
            while (!pending.isEmpty()) {
                Out out = pending.poll();
                List<OutRelocation> list = new ArrayList<>();
                for (Relocation r : out.piece.elf().relocations(out.piece.section(), out.piece.start(), out.piece.end())) {
                    list.add(new OutRelocation(r.offset() - out.piece.start(), r.type(), r.bias(), r.size(), reference(out.piece, r)));
                }
                relocations.put(out, list);
                done.add(out);
            }
            // The references of new data to other objects are stored in a table of the whole program.
            for (; fixed < done.size(); fixed++) {
                for (Fixup f : fixups().getOrDefault(done.get(fixed).piece, List.of())) resolve(f.target(), true);
            }
        }
        return write(done);
    }

    // ------------------------------------------------------------------ what changed

    private void findChanges() {
        List<String> data = new ArrayList<>(), classes = new ArrayList<>();
        Set<String> withLoops = new HashSet<>(), changedLoops = new HashSet<>();
        List<Piece> all = new ArrayList<>();
        in.next().forEach(all::add);
        for (Piece p : all) {
            String source = in.next().source(p);
            Piece before = in.base().counterpart(p, source);
            if (loopRecord(p)) withLoops.add(methodOf(p));
            if (before == null) {
                if (p.name().startsWith("vtable_") && !p.name().startsWith("vtable_methods_")) classes.add(p.name().substring(7));
                continue;
            }
            if (p.function()) {
                if (!replaceable(p) || in.next().fingerprint(p).equals(in.base().fingerprint(before))) continue;
                Symbol image = image(p);
                if (image != null) replaced.put(p, image);
                changedLoops.add(methodOf(p));
            } else if (loopRecord(p)) {
                if (!in.next().fingerprint(p).equals(in.base().fingerprint(before))) changedLoops.add(methodOf(p));
            } else if (!constant(p) && !DESCRIPTIVE.matcher(baseName(p.name())).matches()
                && !(in.next().fingerprint(p).equals(in.base().fingerprint(before)) && ProgramObjects.sameSize(p, before)) && image(p) != null) {
                data.add(p.name());
            }
        }
        // A method and its loop entries are one: loops that run now look for all of them in the same patch.
        changedLoops.retainAll(withLoops);
        for (Piece p : all) {
            if (p.symbol().local() || !p.function() || !changedLoops.contains(methodOf(p)) || !replaceable(p)) continue;
            Symbol image = image(p);
            if (image != null) replaced.put(p, image);
        }
        for (Map.Entry<String, List<Piece>> twins : in.next().twins().entrySet()) {
            if (twins.getValue().stream().allMatch(ProgramObjects::constant)) continue;
            // Only units with changed code are here, so there may be fewer of them than in the program.
            if (!in.base().twinPrints(twins.getKey()).containsAll(in.next().twinPrints(twins.getKey()))) {
                throw new ReloadRefusedException("the change alters " + twins.getKey().replace("|", ": ") + ", and there are several files with that name");
            }
        }
        if (data.isEmpty()) return;
        if (!classes.isEmpty()) {
            classes.sort(Comparator.naturalOrder());
            throw new ReloadRefusedException("the change brings " + classes.size() + " new class(es): "
                + String.join(", ", classes.subList(0, Math.min(8, classes.size()))) + (classes.size() > 8 ? ", ..." : "")
                + ". Rebuild and restart the program");
        }
        data.sort(Comparator.naturalOrder());
        throw new ReloadRefusedException("the change alters " + data.size() + " data item(s) that the running program already uses: "
            + String.join(", ", data.subList(0, Math.min(8, data.size()))) + (data.size() > 8 ? ", ..." : "") + ". Rebuild and restart the program");
    }

    private static boolean loopRecord(Piece p) {
        return !p.function() && p.symbol() != null && p.name().startsWith(LoopEntries.RECORD);
    }

    /** Name of the method that a function, a loop entry or the record of a loop belongs to. */
    private static String methodOf(Piece p) {
        String name = baseName(p.name());
        if (loopRecord(p)) name = name.substring(LoopEntries.RECORD.length(), name.lastIndexOf('$'));
        return LlvmFunctionEmitter.methodOf(name);
    }

    /** The symbol of the running program that a piece of the new objects stands for, or null when it is new. */
    private Symbol image(Piece p) {
        if (inImage.containsKey(p)) return inImage.get(p);
        String source = in.next().source(p);
        Piece before = in.base().counterpart(p, source);
        Symbol s = in.image().find(before != null ? before.name() : p.name(), source);
        inImage.put(p, s);
        return s;
    }

    /** Functions of a full build that neither the program nor the changed units contain in this form. */
    static List<String> differences(ProgramObjects base, ProgramObjects changed, ProgramObjects full) {
        List<String> out = new ArrayList<>();
        full.forEach(p -> {
            if (!p.function()) return;
            String source = full.source(p);
            Piece now = changed.counterpart(p, source);
            Piece known = now != null ? now : base.counterpart(p, source);
            if (known == null || !full.fingerprint(p).equals((now != null ? changed : base).fingerprint(known))) out.add(p.name());
        });
        out.sort(Comparator.naturalOrder());
        return out;
    }

    // ------------------------------------------------------------------ what to ship

    private Out ship(Piece p) {
        Out known = shipped.get(p);
        if (known != null) return known;
        if (p.in().is(SHF_TLS)) throw new ReloadRefusedException("the change adds the thread-local variable " + p.name());
        Out out = new Out(shipped.size(), p);
        shipped.put(p, out);
        pending.add(out);
        return out;
    }

    private Reference reference(Piece from, Relocation r) {
        Target t = in.next().target(from.elf(), r);
        return resolve(t, t.offset() + r.bias() == 0);
    }

    /** {@code whole}: the reference means the function itself and not a place inside its code. */
    private Reference resolve(Target t, boolean whole) {
        Piece p = t.piece();
        if (p == null) {
            Symbol s = in.image().find(t.name(), "");
            return s != null ? new Reference(null, absolute(s), t.offset())
                : new Reference(null, symbol(new OutSymbol(t.name(), STT_NOTYPE, STB_GLOBAL, SHN_UNDEF, 0, 0)), t.offset());
        }
        if (p.function() && !whole) return new Reference(ship(p), 0, t.offset());
        if (constant(p) || loopRecord(p)) return new Reference(ship(p), 0, t.offset());
        if (p.symbol() == null) throw new ReloadRefusedException("the change uses data without a name in " + in.next().source(p) + ". Rebuild and restart the program");
        Symbol s = image(p);
        if (p.function() && s != null && !replaceable(p)) {
            Piece before = in.base().counterpart(p, in.next().source(p));
            if (before == null || !in.next().fingerprint(p).equals(in.base().fingerprint(before))) s = null;
        }
        return s != null ? new Reference(null, absolute(s), t.offset()) : new Reference(ship(p), 0, t.offset());
    }

    private int absolute(Symbol s) {
        return symbol(new OutSymbol(s.name(), s.type(), STB_LOCAL, SHN_ABS, in.image().value(s), 0));
    }

    private int symbol(OutSymbol s) {
        return symbolIndex.computeIfAbsent(s.binding() + s.name() + " " + s.value(), k -> {
            symbols.add(s);
            return symbols.size() - 1;
        });
    }

    // ------------------------------------------------------------------ tables of the new program

    private int pointer() {
        return in.image().wide() ? 8 : 4;
    }

    private Map<Piece, List<Fixup>> fixups() {
        if (fixups != null) return fixups;
        fixups = new HashMap<>();
        Piece table = in.next().global("__jnative_ref_fixups");
        int first = 0, row = 2 * pointer();
        if (table == null) {
            // The form for COFF: the count, then pairs of 32-bit addresses.
            table = in.next().global("__jnative_ref_rvas");
            first = 8;
            row = 8;
        }
        if (table == null) return fixups;
        Relocation slot = null;
        for (Relocation r : table.elf().relocations(table.section(), table.start(), table.end())) {
            if ((r.offset() - table.start() - first) % row == 0) {
                slot = r;
            } else if (slot != null) {
                Target to = in.next().target(table.elf(), slot);
                if (to.piece() != null) {
                    fixups.computeIfAbsent(to.piece(), k -> new ArrayList<>())
                        .add(new Fixup(to.offset(), in.next().target(table.elf(), r)));
                }
                slot = null;
            }
        }
        return fixups;
    }

    /** Name, descriptor and class of the functions that the new program knows, by symbol. */
    private Map<String, Row> rows() {
        if (rows != null) return rows;
        rows = new HashMap<>();
        Piece index = in.next().global("jnative_function_index"), info = in.next().global("jnative_function_info");
        Piece strings = in.next().global("jnative_function_info_strings");
        if (index == null || info == null || strings == null) return rows;
        Map<Long, String> texts = new HashMap<>();
        for (Relocation r : strings.elf().relocations(strings.section(), strings.start(), strings.end())) {
            Target t = in.next().target(strings.elf(), r);
            if (t.piece() != null) {
                texts.put((r.offset() - strings.start()) / pointer(),
                    t.piece().elf().string(t.piece().in().offset() + t.piece().start() + t.offset()));
            }
        }
        Map<Long, String> names = new HashMap<>();
        Map<Long, Target> mirrors = new HashMap<>();
        for (Relocation r : index.elf().relocations(index.section(), index.start(), index.end())) {
            long at = r.offset() - index.start();
            Target t = in.next().target(index.elf(), r);
            int row = 3 * pointer();
            if (at % row == 0) names.put(at / row, t.name());
            else if (at % row == 2 * pointer()) mirrors.put(at / row, t);
        }
        names.forEach((row, name) -> {
            long at = info.in().offset() + info.start() + 12 * row;
            String method = texts.get((long) info.elf().u32(at)), descriptor = texts.get((long) info.elf().u32(at + 4));
            if (method != null && descriptor != null) rows.put(name, new Row(method, descriptor, info.elf().u32(at + 8), mirrors.get(row)));
        });
        return rows;
    }

    // ------------------------------------------------------------------ the patch

    private final class Bytes {
        private final ByteArrayOutputStream out = new ByteArrayOutputStream();

        Bytes u32(long v) {
            for (int i = 0; i < 4; i++) out.write((int) (v >>> (order() == ByteOrder.BIG_ENDIAN ? 24 - 8 * i : 8 * i)));
            return this;
        }

        Bytes u64(long v) {
            return order() == ByteOrder.BIG_ENDIAN ? u32(v >>> 32).u32(v) : u32(v).u32(v >>> 32);
        }

        /** As long as an address of the program. */
        Bytes word(long v) {
            return in.image().wide() ? u64(v) : u32(v);
        }

        Bytes put(byte[] data) {
            out.writeBytes(data);
            return this;
        }

        Bytes align(int n) {
            while (out.size() % n != 0) out.write(0);
            return this;
        }

        int size() {
            return out.size();
        }

        byte[] get() {
            return out.toByteArray();
        }
    }

    /** The program reads the patch with its own processor. */
    private ByteOrder order() {
        return in.image().bigEndian() ? ByteOrder.BIG_ENDIAN : ByteOrder.LITTLE_ENDIAN;
    }

    private final class Strings {
        private final Bytes bytes = new Bytes().put(new byte[1]);
        private final Map<String, Integer> known = new HashMap<>();

        int add(String s) {
            if (s.isEmpty()) return 0;
            return known.computeIfAbsent(s, k -> {
                int at = bytes.size();
                bytes.put(s.getBytes(StandardCharsets.UTF_8)).put(new byte[1]);
                return at;
            });
        }
    }

    private record Extra(String name, Bytes data, List<OutRelocation> relocations) {}

    private Patch write(List<Out> pieces) {
        Extra frames = frames(pieces);
        Extra faults = faults(pieces);
        // References from the unwind tables may have brought more constants.
        while (!pending.isEmpty()) {
            Out out = pending.poll();
            List<OutRelocation> list = new ArrayList<>();
            for (Relocation r : out.piece.elf().relocations(out.piece.section(), out.piece.start(), out.piece.end())) {
                list.add(new OutRelocation(r.offset() - out.piece.start(), r.type(), r.bias(), r.size(), reference(out.piece, r)));
            }
            relocations.put(out, list);
            pieces.add(out);
        }

        List<Out> added = new ArrayList<>();
        List<Out> locals = new ArrayList<>(), globals = new ArrayList<>();
        for (Out out : pieces) {
            boolean stays = replaced.containsKey(out.piece) || constant(out.piece) || loopRecord(out.piece) || out.piece.symbol() == null
                || (out.piece.function() && !replaceable(out.piece));
            (stays ? locals : globals).add(out);
            if (!stays && out.piece.function()) added.add(out);
        }
        Map<Integer, Integer> numbers = new HashMap<>();
        List<OutSymbol> table = new ArrayList<>();
        table.add(new OutSymbol("", STT_NOTYPE, STB_LOCAL, SHN_UNDEF, 0, 0));
        for (int i = 0; i < symbols.size(); i++) {
            if (symbols.get(i).binding() != STB_LOCAL) continue;
            numbers.put(i, table.size());
            table.add(symbols.get(i));
        }
        for (Out out : locals) define(out, STB_LOCAL, table);
        int firstGlobal = table.size();
        for (Out out : globals) define(out, STB_GLOBAL, table);
        for (int i = 0; i < symbols.size(); i++) {
            if (symbols.get(i).binding() == STB_LOCAL) continue;
            numbers.put(i, table.size());
            table.add(symbols.get(i));
        }

        byte[] object = coff ? coffObject(pieces, frames, table, numbers) : object(pieces, frames, faults, table, firstGlobal, numbers);
        Strings names = new Strings();
        List<byte[]> units = new ArrayList<>();
        Map<byte[], Integer> unitNumbers = new IdentityHashMap<>();
        Bytes replacedRows = new Bytes(), addedRows = new Bytes(), fixupRows = new Bytes(), literals = new Bytes();
        TreeSet<String> replacedNames = new TreeSet<>(), addedNames = new TreeSet<>();
        int fixupCount = 0, literalCount = 0;
        for (Map.Entry<Piece, Symbol> e : replaced.entrySet()) {
            replacedRows.u32(e.getValue().value()).u32(shipped.get(e.getKey()).symbol)
                .u32(unit(e.getKey(), units, unitNumbers)).u32(0);
            replacedNames.add(baseName(e.getKey().name()));
        }
        for (Out out : added) {
            Row row = rows().get(methodOf(out.piece));
            Reference mirror = row == null || row.mirror() == null ? null : resolve(row.mirror(), true);
            int mirrorSymbol = mirror == null || mirror.out() != null && mirror.out().symbol == 0 ? 0 : number(mirror, numbers);
            addedRows.u32(out.symbol).u32(mirrorSymbol).u32(row == null ? 0 : names.add(row.method()))
                .u32(row == null ? 0 : names.add(row.descriptor())).u32(row == null ? 0 : row.access())
                .u32(unit(out.piece, units, unitNumbers));
            addedNames.add(baseName(out.piece.name()));
        }
        for (Out out : globals) {
            if (out.piece.function()) continue;
            for (Fixup f : fixups().getOrDefault(out.piece, List.of())) {
                Reference to = resolve(f.target(), true);
                fixupRows.u32(out.symbol).u32(f.offset()).u32(number(to, numbers)).u32(to.addend());
                fixupCount++;
            }
            if (out.piece.name().startsWith("jstr_")) {
                literals.u32(out.symbol);
                literalCount++;
            }
        }

        // One function alone cannot disagree with others about who owns an object; several can.
        boolean contract = replaced.keySet().stream().map(PatchBuilder::methodOf).distinct().count() > 1;
        int header = JNativeLayout.get("JN_PATCH_HEADER_SIZE");
        Bytes body = new Bytes();
        ByteBuffer head = ByteBuffer.allocate(header).order(order());
        head.putInt(0, JNativeLayout.get("JN_PATCH_MAGIC")).putInt(4, JNativeLayout.get("JN_PATCH_VERSION"));
        byte[] id = in.image().buildId().getBytes(StandardCharsets.US_ASCII);
        for (int i = 0; i < Math.min(id.length, 40); i++) head.put(JNativeLayout.get("JN_PATCH_BUILD_ID") + i, id[i]);
        head.putInt(JNativeLayout.get("JN_PATCH_CONTRACT"), contract ? 1 : 0);
        head.putInt(JNativeLayout.get("JN_PATCH_VERIFIED"), in.verified() ? 1 : 0);
        head.putLong(JNativeLayout.get("JN_PATCH_IMAGE_BASE"), in.image().imageBase());
        section(head, body, header, "REPLACED", replaced.size(), replacedRows.get());
        section(head, body, header, "ADDED", added.size(), addedRows.get());
        section(head, body, header, "FIXUP", fixupCount, fixupRows.get());
        section(head, body, header, "LITERAL", literalCount, literals.get());
        long unitTable = header + body.align(16).size();
        long at = unitTable + 16L * units.size();
        for (byte[] u : units) {
            body.u64(at).u64(u.length);
            at += u.length;
        }
        for (byte[] u : units) body.put(u);
        head.putInt(JNativeLayout.get("JN_PATCH_UNIT_COUNT"), units.size()).putLong(JNativeLayout.get("JN_PATCH_UNITS"), unitTable);
        body.align(16);
        byte[] text = names.bytes.get();
        head.putLong(JNativeLayout.get("JN_PATCH_NAMES"), header + body.size()).putLong(JNativeLayout.get("JN_PATCH_NAMES_SIZE"), text.length);
        body.put(text).align(8);
        // The object starts at a multiple of 8 of the file: the header is one, too.
        head.putLong(JNativeLayout.get("JN_PATCH_OBJECT"), header + body.size()).putLong(JNativeLayout.get("JN_PATCH_OBJECT_SIZE"), object.length);
        body.put(object);
        head.putLong(JNativeLayout.get("JN_PATCH_SIZE"), header + body.size());
        return new Patch(new Bytes().put(head.array()).put(body.get()).get(), List.copyOf(replacedNames), List.copyOf(addedNames), contract);
    }

    private static void section(ByteBuffer head, Bytes body, int header, String name, int count, byte[] rows) {
        body.align(8);
        String plural = switch (name) {
            case "FIXUP", "LITERAL" -> name + "S";
            default -> name;
        };
        head.putInt(JNativeLayout.get("JN_PATCH_" + name + "_COUNT"), count);
        head.putLong(JNativeLayout.get("JN_PATCH_" + plural), header + body.size());
        body.put(rows);
    }

    /** 0: the body changed only through code of other units inside it, so the embedded bitcode is still right. */
    private int unit(Piece p, List<byte[]> units, Map<byte[], Integer> numbers) {
        byte[] bitcode = p.symbol().local() ? null : in.units().get(p.name());
        if (bitcode == null) return 0;
        return numbers.computeIfAbsent(bitcode, k -> {
            units.add(bitcode);
            return units.size();
        });
    }

    private void define(Out out, int binding, List<OutSymbol> table) {
        out.symbol = table.size();
        Piece p = out.piece;
        String name = binding == STB_GLOBAL && ownedByUnit(p.symbol()) ? in.next().source(p) + "|" + baseName(p.name()) : p.name();
        table.add(new OutSymbol(name, p.function() ? STT_FUNC : STT_OBJECT, binding, 1 + out.index, 0, p.end() - p.start()));
    }

    private static int number(Reference r, Map<Integer, Integer> numbers) {
        return r.out() != null ? r.out().symbol : numbers.get(r.symbol());
    }

    // ------------------------------------------------------------------ unwind and null-check tables

    private Extra frames(List<Out> pieces) {
        if (coff) return functionTable(pieces);
        if (in.image().machine() == EM_ARM) return functionIndex(pieces);
        Bytes data = new Bytes();
        List<OutRelocation> list = new ArrayList<>();
        Map<ObjectFile, Map<Long, Integer>> common = new HashMap<>();
        Map<ObjectFile, List<Out>> byFile = byFile(pieces);
        for (Map.Entry<ObjectFile, List<Out>> e : byFile.entrySet()) {
            ObjectFile elf = e.getKey();
            Section s = elf.section(".eh_frame");
            if (s == null) continue;
            Map<Piece, Out> wanted = new HashMap<>();
            for (Out out : e.getValue()) wanted.put(out.piece, out);
            Map<Long, Integer> known = common.computeIfAbsent(elf, k -> new HashMap<>());
            for (long at = 0; at + 4 <= s.size(); ) {
                long length = elf.u32(s.offset() + at) & 0xffffffffL;
                if (length == 0) {
                    at += 4;
                    continue;
                }
                long id = elf.u32(s.offset() + at + 4) & 0xffffffffL;
                long end = at + 4 + length;
                if (id != 0) {
                    List<Relocation> own = elf.relocations(s.index(), at, end);
                    Out function = own.isEmpty() ? null : wanted.get(in.next().target(elf, own.getFirst()).piece());
                    if (function != null) {
                        long cie = at + 4 - id;
                        Integer to = known.get(cie);
                        if (to == null) {
                            to = data.size();
                            known.put(cie, to);
                            long cieEnd = cie + 4 + (elf.u32(s.offset() + cie) & 0xffffffffL);
                            copyFrame(elf, s, cie, cieEnd, 0, null, data, list);
                        }
                        copyFrame(elf, s, at, end, data.size() + 4 - to, function, data, list);
                    }
                }
                at = end;
            }
        }
        return new Extra(".eh_frame", data, list);
    }

    /** On 32-bit ARM each function has an entry of two words: its start, and what to undo or where that is written. */
    private Extra functionIndex(List<Out> pieces) {
        Bytes data = new Bytes();
        List<OutRelocation> list = new ArrayList<>();
        for (Map.Entry<ObjectFile, List<Out>> e : byFile(pieces).entrySet()) {
            ObjectFile file = e.getKey();
            Map<Piece, Out> wanted = new HashMap<>();
            for (Out out : e.getValue()) wanted.put(out.piece, out);
            for (Section s : file.sections()) {
                if (!s.name().startsWith(".ARM.exidx")) continue;
                for (long at = 0; at + 8 <= s.size(); at += 8) {
                    List<Relocation> own = file.relocations(s.index(), at, at + 8).stream().filter(r -> r.type() == ElfFile.R_ARM_PREL31).toList();
                    if (own.isEmpty()) continue;
                    Target start = in.next().target(file, own.getFirst());
                    Out function = wanted.get(start.piece());
                    if (function == null) continue;
                    int to = data.size();
                    data.put(file.bytes(s.offset() + at, 8));
                    list.add(new OutRelocation(to, ElfFile.R_ARM_PREL31, 0, 4, new Reference(function, 0, start.offset())));
                    if (own.size() > 1) {
                        list.add(new OutRelocation(to + 4, ElfFile.R_ARM_PREL31, 0, 4, reference(new Piece(file, null, s.index(), 0, s.size()), own.get(1))));
                    }
                }
            }
        }
        return new Extra(".ARM.exidx", data, list);
    }

    /** Each function has its own entry of three addresses: start, end and what to undo. ARM64 has no end, and often the rule itself. */
    private Extra functionTable(List<Out> pieces) {
        int machine = in.image().machine(), relative = CoffFile.imageRelative(machine);
        Bytes data = new Bytes();
        List<OutRelocation> list = new ArrayList<>();
        for (Map.Entry<ObjectFile, List<Out>> e : byFile(pieces).entrySet()) {
            ObjectFile file = e.getKey();
            Map<Piece, Out> wanted = new HashMap<>();
            for (Out out : e.getValue()) wanted.put(out.piece, out);
            for (Section s : file.sections()) {
                if (!s.name().startsWith(".pdata")) continue;
                if (machine == CoffFile.MACHINE_ARM64) {
                    for (long from = 0; from + 8 <= s.size(); from += 8) {
                        List<Relocation> own = file.relocations(s.index(), from, from + 8);
                        Target start = in.next().target(file, own.getFirst());
                        Out function = wanted.get(start.piece());
                        if (function == null) continue;
                        int at = data.size();
                        data.put(file.bytes(s.offset() + from, 8));
                        list.add(new OutRelocation(at, relative, 0, 4, new Reference(function, 0, start.offset())));
                        if (own.size() > 1) list.add(new OutRelocation(at + 4, relative, 0, 4, reference(new Piece(file, null, s.index(), 0, s.size()), own.get(1))));
                    }
                    continue;
                }
                List<Relocation> own = file.relocations(s.index(), 0, s.size());
                for (int i = 0; i + 2 < own.size(); i += 3) {
                    Target start = in.next().target(file, own.get(i));
                    Out function = wanted.get(start.piece());
                    if (function == null) continue;
                    long end = start.offset() + own.get(i + 1).addend() - own.get(i).addend();
                    int at = data.size();
                    data.put(new byte[12]);
                    list.add(new OutRelocation(at, relative, 0, 4, new Reference(function, 0, start.offset())));
                    list.add(new OutRelocation(at + 4, relative, 0, 4, new Reference(function, 0, end)));
                    list.add(new OutRelocation(at + 8, relative, 0, 4,
                        reference(new Piece(file, null, s.index(), 0, s.size()), own.get(i + 2))));
                }
            }
        }
        return new Extra(".pdata", data, list);
    }

    private void copyFrame(ObjectFile elf, Section s, long from, long to, int id, Out function, Bytes data, List<OutRelocation> list) {
        int start = data.size();
        byte[] record = elf.bytes(s.offset() + from, to - from);
        ByteBuffer.wrap(record).order(order()).putInt(4, id);
        data.put(record);
        boolean first = function != null;
        for (Relocation r : elf.relocations(s.index(), from, to)) {
            Reference target;
            if (first) {
                target = new Reference(function, 0, in.next().target(elf, r).offset());
                first = false;
            } else {
                target = reference(new Piece(elf, null, s.index(), from, to), r);
            }
            list.add(new OutRelocation(start + r.offset() - from, r.type(), r.bias(), r.size(), target));
        }
    }

    private Extra faults(List<Out> pieces) {
        Bytes records = new Bytes();
        List<OutRelocation> list = new ArrayList<>();
        int count = 0;
        for (Map.Entry<ObjectFile, List<Out>> e : byFile(pieces).entrySet()) {
            ObjectFile elf = e.getKey();
            Section s = elf.section(".llvm_faultmaps");
            if (s == null) continue;
            Map<Piece, Out> wanted = new HashMap<>();
            for (Out out : e.getValue()) wanted.put(out.piece, out);
            long at = 8;
            for (int n = elf.u32(s.offset() + 4); n > 0 && at + 16 <= s.size(); n--) {
                long end = at + 16 + 12L * elf.u32(s.offset() + at + 8);
                List<Relocation> own = elf.relocations(s.index(), at, at + 8);
                Target t = own.isEmpty() ? null : in.next().target(elf, own.getFirst());
                Out function = t == null ? null : wanted.get(t.piece());
                if (function != null) {
                    list.add(new OutRelocation(8 + records.size(), own.getFirst().type(), 0, 8, new Reference(function, 0, t.offset())));
                    records.put(elf.bytes(s.offset() + at, end - at));
                    count++;
                }
                at = end;
            }
        }
        return new Extra(".llvm_faultmaps", new Bytes().u32(1).u32(count).put(records.get()), count == 0 ? List.of() : list);
    }

    private static Map<ObjectFile, List<Out>> byFile(List<Out> pieces) {
        Map<ObjectFile, List<Out>> out = new LinkedHashMap<>();
        for (Out p : pieces) if (p.piece.function()) out.computeIfAbsent(p.piece.elf(), k -> new ArrayList<>()).add(p);
        return out;
    }

    // ------------------------------------------------------------------ the object file

    private byte[] object(List<Out> pieces, Extra frames, Extra faults, List<OutSymbol> table, int firstGlobal,
                          Map<Integer, Integer> numbers) {
        Bytes file = new Bytes().put(new byte[64]);
        Strings sectionNames = new Strings(), names = new Strings();
        TreeMap<Integer, long[]> headers = new TreeMap<>();
        int count = 1 + pieces.size();
        List<Map.Entry<Integer, List<OutRelocation>>> relocated = new ArrayList<>();
        for (Out out : pieces) {
            Section s = out.piece.in();
            long align = Math.min(s.align(), out.piece.start() == 0 ? s.align() : Long.lowestOneBit(out.piece.start()));
            boolean code = s.is(SHF_EXECINSTR), empty = s.type() == SHT_NOBITS;
            file.align((int) Math.max(1, Math.min(64, align)));
            headers.put(1 + out.index, new long[]{sectionNames.add(code ? ".text" : empty ? ".bss" : ".data"),
                empty ? SHT_NOBITS : SHT_PROGBITS, SHF_ALLOC | (code ? SHF_EXECINSTR : SHF_WRITE), 0, file.size(),
                out.piece.end() - out.piece.start(), 0, 0, Math.max(1, align), 0});
            file.put(out.data);
            if (!relocations.get(out).isEmpty()) relocated.add(Map.entry(1 + out.index, relocations.get(out)));
        }
        for (Extra extra : List.of(frames, faults)) {
            if (extra.relocations().isEmpty()) continue;
            file.align(8);
            headers.put(count, new long[]{sectionNames.add(extra.name()), SHT_PROGBITS, SHF_ALLOC, 0, file.size(), extra.data().size(), 0, 0, 8, 0});
            file.put(extra.data().get());
            relocated.add(Map.entry(count++, extra.relocations()));
        }
        int symbolSection = count + relocated.size();
        boolean wide = in.image().wide();
        long relocationSize = wide ? 24 : 12, symbolSize = wide ? 24 : 16;
        for (Map.Entry<Integer, List<OutRelocation>> e : relocated) {
            file.align(8);
            headers.put(count++, new long[]{sectionNames.add(".rela"), SHT_RELA, 0, 0, file.size(), relocationSize * e.getValue().size(),
                symbolSection, e.getKey(), 8, relocationSize});
            for (OutRelocation r : e.getValue()) {
                file.word(r.offset()).word((long) number(r.to(), numbers) << (wide ? 32 : 8) | r.type()).word(r.to().addend());
            }
        }
        file.align(8);
        headers.put(count++, new long[]{sectionNames.add(".symtab"), SHT_SYMTAB, 0, 0, file.size(), symbolSize * table.size(),
            symbolSection + 1, firstGlobal, 8, symbolSize});
        for (OutSymbol s : table) {
            ByteBuffer kind = ByteBuffer.allocate(4).order(order()).put((byte) (s.binding() << 4 | s.type())).put((byte) 0).putShort((short) s.section());
            file.u32(names.add(s.name()));
            if (wide) file.put(kind.array()).u64(s.value()).u64(s.size());
            else file.u32(s.value()).u32(s.size()).put(kind.array());
        }
        byte[] text = names.bytes.get();
        headers.put(count++, new long[]{sectionNames.add(".strtab"), SHT_STRTAB, 0, 0, file.size(), text.length, 0, 0, 1, 0});
        file.put(text);
        int shstrtab = sectionNames.add(".shstrtab");
        byte[] sectionText = sectionNames.bytes.get();
        headers.put(count++, new long[]{shstrtab, SHT_STRTAB, 0, 0, file.size(), sectionText.length, 0, 0, 1, 0});
        file.put(sectionText).align(8);
        if (count >= SHN_LORESERVE) throw new ReloadRefusedException("the change touches too much of the program; restart it");
        long sectionTable = file.size();
        file.put(new byte[wide ? 64 : 40]);
        headers.forEach((i, h) -> file.u32(h[0]).u32(h[1]).word(h[2]).word(h[3]).word(h[4]).word(h[5]).u32(h[6]).u32(h[7]).word(h[8]).word(h[9]));

        byte[] out = file.get();
        ByteBuffer eh = ByteBuffer.wrap(out).order(order());
        eh.put(0, new byte[]{0x7f, 'E', 'L', 'F', (byte) (wide ? 2 : 1), (byte) (order() == ByteOrder.BIG_ENDIAN ? 2 : 1), 1});
        eh.putShort(16, (short) 1).putShort(18, (short) in.image().machine()).putInt(20, 1);
        if (wide) eh.putLong(40, sectionTable).putShort(52, (short) 64).putShort(58, (short) 64).putShort(60, (short) count).putShort(62, (short) (count - 1));
        else eh.putInt(32, (int) sectionTable).putShort(40, (short) 52).putShort(46, (short) 40).putShort(48, (short) count).putShort(50, (short) (count - 1));
        return out;
    }

    private byte[] coffObject(List<Out> pieces, Extra frames, List<OutSymbol> table, Map<Integer, Integer> numbers) {
        record Part(String name, long flags, byte[] data, long size, List<OutRelocation> relocations) {}
        List<Part> parts = new ArrayList<>();
        for (Out out : pieces) {
            Section s = out.piece.in();
            boolean code = s.is(SHF_EXECINSTR), empty = s.type() == SHT_NOBITS;
            long align = Math.max(1, Math.min(8192, Math.min(s.align(), out.piece.start() == 0 ? s.align() : Long.lowestOneBit(out.piece.start()))));
            // Code: execute and read; other sections: initialized or not, read and write.
            long flags = (code ? 0x60000020L : empty ? 0xC0000080L : 0xC0000040L) | (Long.numberOfTrailingZeros(align) + 1L) << 20;
            parts.add(new Part(code ? ".text" : empty ? ".bss" : ".data", flags, out.data, out.piece.end() - out.piece.start(), relocations.get(out)));
        }
        if (frames.data().size() > 0) parts.add(new Part(".pdata", 0x40300040L, frames.data().get(), frames.data().size(), frames.relocations()));
        if (parts.size() >= 0xff00) throw new ReloadRefusedException("the change touches too much of the program; restart it");
        int start = 20 + 40 * parts.size();
        Bytes headers = new Bytes(), body = new Bytes(), names = new Bytes(), symbolTable = new Bytes();
        for (Part part : parts) {
            byte[] data = part.data().clone();
            for (OutRelocation r : part.relocations()) {
                ByteBuffer place = ByteBuffer.wrap(data).order(ByteOrder.LITTLE_ENDIAN);
                long content = r.to().addend() + r.bias();
                if (r.size() == 8) place.putLong((int) r.offset(), content);
                else if (r.size() == 4) place.putInt((int) r.offset(), (int) content);
                else place.putInt((int) r.offset(), CoffFile.instruction(r.type(), place.getInt((int) r.offset()), content));
            }
            int count = part.relocations().size();
            if (count >= 0xffff) throw new ReloadRefusedException("the change needs a table with " + count + " addresses; restart the program");
            long at = start + body.size();
            body.put(data);
            long relocated = start + body.size();
            for (OutRelocation r : part.relocations()) body.u32(r.offset()).u32(number(r.to(), numbers)).put(new byte[]{(byte) r.type(), (byte) (r.type() >> 8)});
            headers.put(Arrays.copyOf(part.name().getBytes(StandardCharsets.US_ASCII), 8)).u32(0).u32(0).u32(part.size())
                .u32(data.length == 0 ? 0 : at).u32(count == 0 ? 0 : relocated).u32(0).u32(count).u32(part.flags());
        }
        for (OutSymbol s : table) {
            symbolTable.u32(0).u32(4 + names.size()).u32(s.value());
            names.put(((in.image().wide() ? "" : "_") + s.name()).getBytes(StandardCharsets.UTF_8)).put(new byte[1]);
            int section = s.section() == SHN_ABS || symbolTable.size() == 12 ? 0xffff : s.section();
            symbolTable.u32(section | (s.type() == STT_FUNC ? (long) CoffFile.TYPE_FUNCTION << 16 : 0))
                .put(new byte[]{(byte) (s.binding() == STB_LOCAL ? CoffFile.CLASS_STATIC : CoffFile.CLASS_EXTERNAL), 0});
        }
        return new Bytes().u32(in.image().machine() | (long) parts.size() << 16).u32(0).u32(start + body.size()).u32(table.size()).u32(0)
            .put(headers.get()).put(body.get()).put(symbolTable.get()).u32(4 + names.size()).put(names.get()).get();
    }
}
