package io.github.kubyk01.application.service.reload;

import java.nio.charset.StandardCharsets;
import java.security.MessageDigest;
import java.security.NoSuchAlgorithmException;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.Collection;
import java.util.HashMap;
import java.util.HashSet;
import java.util.HexFormat;
import java.util.List;
import java.util.Map;
import java.util.Set;
import java.util.function.Consumer;

import static io.github.kubyk01.application.service.reload.ObjectFile.*;

/**
 * The native objects of one build and the meaning of what they contain. A fingerprint covers the code or data
 * and what its relocations stand for, so it is equal exactly when the linked result behaves the same: names
 * that carry a hash of their unit and read-only constants are compared by content, everything else by name.
 */
final class ProgramObjects {

    /** A part of an object: a function, a variable or a whole section without names. */
    record Piece(ObjectFile elf, Symbol symbol, int section, long start, long end) {
        @Override
        public boolean equals(Object o) {
            return o instanceof Piece p && p.elf == elf && p.section == section && p.start == start && p.end == end;
        }

        @Override
        public int hashCode() {
            return System.identityHashCode(elf) * 31 * 31 + section * 31 + Long.hashCode(start);
        }

        boolean function() {
            return symbol != null && symbol.type() == STT_FUNC;
        }

        Section in() {
            return elf.sections().get(section);
        }

        String name() {
            return symbol == null ? in().name() : symbol.name();
        }
    }

    /** Addresses that the code loads, one entry for each, never written while the program runs. Variables have sections of their own. */
    private static boolean addresses(ObjectFile elf, Section s) {
        return s.name().equals(".toc") || elf.machine() == EM_S390 && s.name().equals(".data.rel.ro");
    }

    /** What a relocation points to: a piece plus an offset, or a name that these objects do not define. */
    record Target(Piece piece, String name, long offset) {}

    private final List<ObjectFile> files = new ArrayList<>();
    /** Number of the file and of the symbol in it. */
    private final SymbolIndex globals = new SymbolIndex(v -> file(v).symbolName((int) v));
    private final SymbolIndex statics = new SymbolIndex(v -> staticKey(file(v), file(v).symbolName((int) v)));
    /** Statics of source files that share their name; the program does not record which is which. */
    private final Map<String, List<Piece>> twins = new HashMap<>();
    private final Map<ObjectFile, String> sources = new HashMap<>();
    private final Map<Piece, String> fingerprints = new HashMap<>();
    private final Set<Piece> active = new HashSet<>();
    /** The program that these objects are a part of, or null when they are all of it. */
    private final ProgramObjects program;

    ProgramObjects(Collection<ObjectFile> objects, ProgramObjects program) {
        this.program = program;
        for (ObjectFile elf : objects) {
            sources.put(elf, elf.sourceFile());
            long first = (long) files.size() << 32;
            files.add(elf);
            for (int i = 0; i < elf.symbolCount(); i++) {
                int type = elf.symbolType(i), section = elf.symbolSection(i), binding = elf.symbolBinding(i);
                if (section == SHN_UNDEF || section >= SHN_LORESERVE || (type != STT_FUNC && type != STT_OBJECT && type != STT_TLS)) continue;
                String name = elf.symbolName(i);
                if (binding != STB_LOCAL && (binding != STB_WEAK || globals.get(name) == SymbolIndex.NONE)) globals.put(name, first + i);
                if (binding == STB_LOCAL || name.indexOf(".llvm.") > 0) addStatic(staticKey(elf, name), first + i);
            }
        }
    }

    private void addStatic(String key, long symbol) {
        long other = statics.get(key);
        if (other == SymbolIndex.NONE) statics.put(key, symbol);
        else if (file(other) != file(symbol)) twins.computeIfAbsent(key, k -> new ArrayList<>(List.of(piece(other)))).add(piece(symbol));
    }

    private String staticKey(ObjectFile elf, String name) {
        return sources.get(elf) + "|" + baseName(name);
    }

    private ObjectFile file(long symbol) {
        return files.get((int) (symbol >>> 32));
    }

    private Piece piece(long symbol) {
        return symbol == SymbolIndex.NONE ? null : piece(file(symbol), file(symbol).symbol((int) symbol));
    }

    Map<String, List<Piece>> twins() {
        return twins;
    }

    /** What the twins of a name contain, in no particular order. */
    List<String> twinPrints(String key) {
        return twins.getOrDefault(key, List.of()).stream().map(this::fingerprint).sorted().toList();
    }

    static Piece piece(ObjectFile elf, Symbol s) {
        return new Piece(elf, s, s.section(), s.value(), s.value() + s.size());
    }

    /** ThinLTO appends ".llvm.<hash of the unit>" to a static name that other units refer to. */
    static String baseName(String name) {
        int at = name.indexOf(".llvm.");
        return at > 0 ? name.substring(0, at) : name;
    }

    static boolean ownedByUnit(Symbol s) {
        return s.local() || s.name().indexOf(".llvm.") > 0;
    }

    /** Every definition whose name means one thing. */
    void forEach(Consumer<Piece> action) {
        for (long symbol : globals) action.accept(piece(symbol));
        for (long symbol : statics) {
            if (!twins.containsKey(staticKey(file(symbol), file(symbol).symbolName((int) symbol)))) action.accept(piece(symbol));
        }
    }

    String source(Piece p) {
        return sources.get(p.elf());
    }

    /** The definition with the same meaning in these objects, or null. */
    Piece counterpart(Piece other, String source) {
        if (!ownedByUnit(other.symbol())) return global(other.symbol().name());
        String key = source + "|" + baseName(other.symbol().name());
        if (!twins.containsKey(key)) return piece(statics.get(key));
        if (constant(other)) return null;
        throw new ReloadRefusedException("the change uses " + other.name() + " of " + source + ", and there are several files with that name");
    }

    Piece global(String name) {
        return piece(globals.get(name));
    }

    static boolean readOnly(Section s) {
        return !s.is(SHF_WRITE) || s.name().startsWith(".data.rel.ro");
    }

    /** Constants without a name of their own in the program: a copy is as good as the original. */
    static boolean constant(Piece p) {
        if (p.symbol() == null && (addresses(p.elf(), p.in()) || p.in().is(SHF_EXECINSTR))) return true;
        return !p.function() && readOnly(p.in()) && !p.in().is(SHF_EXECINSTR) && !p.in().is(SHF_TLS)
            && (p.symbol() == null || ownedByUnit(p.symbol()));
    }

    Target target(ObjectFile elf, Relocation r) {
        Symbol s = elf.symbols().get(r.symbol());
        if (!s.defined()) {
            Piece known = s.section() == SHN_ABS ? null : global(s.name());
            return new Target(known, s.name(), r.addend());
        }
        boolean named = s.type() == STT_FUNC || s.type() == STT_OBJECT || s.type() == STT_TLS;
        if (named) return new Target(canonical(elf, s), s.name(), r.addend());
        long raw = s.value() + r.addend();
        long pointed = raw + r.bias();
        Symbol inside = elf.covering(s.section(), pointed);
        // s390x: an instruction that the code runs from there, with the length from a register (EXRL).
        if (inside == null && raw >= 0 && elf.machine() == EM_S390 && elf.sections().get(s.section()).name().equals(".text")) {
            int first = elf.u8(elf.sections().get(s.section()).offset() + raw) >> 6;
            return new Target(new Piece(elf, null, s.section(), raw, raw + (first == 0 ? 2 : first == 3 ? 6 : 4)), s.name(), 0);
        }
        if (inside == null) {
            Symbol[] all = elf.definitions(s.section());
            // An entry of a jump table counts from its own place, so it can point behind the function.
            if (all.length == 1 && (all[0].value() == 0 || all[0].type() == STT_FUNC && raw >= all[0].value())) inside = all[0];
        }
        if (inside == null && raw >= 0 && addresses(elf, elf.sections().get(s.section()))) {
            return new Target(new Piece(elf, null, s.section(), raw & -8, (raw & -8) + 8), s.name(), raw & 7);
        }
        if (inside != null) return new Target(piece(elf, inside), inside.name(), raw - inside.value());
        return new Target(new Piece(elf, null, s.section(), 0, elf.sections().get(s.section()).size()), s.name(), raw);
    }

    /** Several objects may define the same linkonce function; one of them stands for all. */
    private Piece canonical(ObjectFile elf, Symbol s) {
        Piece known = s.local() ? null : global(s.name());
        return known != null ? known : piece(elf, s);
    }

    String fingerprint(Piece p) {
        String known = fingerprints.get(p);
        if (known != null) return known;
        if (!active.add(p)) return "cycle";
        MessageDigest digest = sha256();
        Section section = p.in();
        boolean padded = padded(p);
        put(digest, section.type() == SHT_NOBITS ? "zero" + (padded ? "" : p.end() - p.start()) : "data");
        byte[] content = section.type() == SHT_NOBITS ? new byte[0]
            : p.elf().bytes(section.offset() + p.start(), p.end() - p.start());
        List<Relocation> relocations = p.elf().relocations(p.section(), p.start(), p.end());
        for (int i = 0; i < relocations.size(); i++) {
            int at = (int) (relocations.get(i).offset() - p.start());
            Arrays.fill(content, at, Math.min(content.length, at + relocations.get(i).size()), (byte) 0);
        }
        int length = content.length;
        while (padded && length > 0 && content[length - 1] == 0) length--;
        digest.update(content, 0, length);
        for (int i = 0; i < relocations.size(); i++) {
            Relocation r = relocations.get(i);
            put(digest, (r.offset() - p.start()) + " " + r.type() + " " + identity(p, r));
        }
        active.remove(p);
        String result = HexFormat.of().formatHex(digest.digest());
        fingerprints.put(p, result);
        return result;
    }

    private String identity(Piece from, Relocation r) {
        Target t = target(from.elf(), r);
        Piece p = t.piece();
        if (p == null) {
            Piece unchanged = program == null ? null : program.global(t.name());
            return unchanged == null ? baseName(t.name()) + "+" + t.offset() : program.identity(unchanged, from.name(), t.offset());
        }
        Section s = p.in();
        if (p.symbol() == null && constant(p) && s.is(SHF_MERGE)) {
            long bias = r.bias();
            long at = t.offset() + bias;
            if (at >= 0 && at < s.size()) {
                if (s.is(SHF_STRINGS)) return "string " + p.elf().string(s.offset() + at) + " " + bias;
                long entry = at / Math.max(1, s.entrySize()) * s.entrySize();
                return "constant " + HexFormat.of().formatHex(p.elf().bytes(s.offset() + entry, s.entrySize())) + (at - entry);
            }
        }
        return identity(p, from.name(), t.offset());
    }

    private String identity(Piece p, String user, long offset) {
        if (constant(p)) return "constant " + fingerprint(p) + "+" + offset;
        // A part of a function without an entry of its own changes together with the function.
        boolean part = p.function() && !replaceable(p) && !p.name().equals(user);
        return baseName(p.name()) + "+" + offset + (part ? fingerprint(p) : "");
    }

    /** COFF has no sizes: a variable seems to reach to the next one, and what comes next can change. */
    private static boolean padded(Piece p) {
        return p.elf() instanceof CoffFile && !p.function();
    }

    /** Whether two variables with equal fingerprints can have the same size, as far as the format tells. */
    static boolean sameSize(Piece a, Piece b) {
        return least(a) <= b.end() - b.start() && least(b) <= a.end() - a.start();
    }

    private static long least(Piece p) {
        long size = p.end() - p.start();
        if (!padded(p) || p.end() == p.in().size()) return size;
        return size - Math.min(Long.lowestOneBit(p.end()), p.in().align()) + 1;
    }

    /** The entry of such a function is a nop that the runtime turns into a jump, see HotCode. */
    static boolean replaceable(Piece p) {
        if (!p.function() || p.end() - p.start() < 8) return false;
        ObjectFile elf = p.elf();
        long at = p.in().offset() + p.start();
        return switch (elf.machine()) {
            case EM_AARCH64 -> p.start() >= 16 && elf.u32(at) == 0xd503201f && elf.u32(at - 16) == 0xd503201f;
            case EM_RISCV -> p.start() >= 32 && elf.u32(at) == 0x00000013 && elf.u32(at - 32) == 0x00010001;
            // The nop is behind the two instructions that compute the address of the table of contents.
            case EM_PPC64 -> p.start() >= 24 && elf.u32(at - 24) == 0x60000000
                && (elf.u32(at) == 0x60000000 || p.end() - p.start() >= 12 && elf.u32(at + 8) == 0x60000000);
            case CoffFile.MACHINE_ARM64 -> p.start() == 0 && p.in().align() >= 16;    // the linker puts the room in front of the section
            case EM_ARM -> p.start() >= 8 && elf.u32(at) == 0xe320f000 && elf.u32(at - 8) == 0xe320f000;
            case EM_S390 -> elf.u32(at) == 0xc0040000 && elf.u16(at + 4) == 0;
            default -> elf.u32(at) == 0x00441f0f && elf.u8(at + 4) == 8;
        };
    }

    static MessageDigest sha256() {
        try {
            return MessageDigest.getInstance("SHA-256");
        } catch (NoSuchAlgorithmException e) {
            throw new IllegalStateException("SHA-256 is unavailable", e);
        }
    }

    private static void put(MessageDigest digest, String s) {
        digest.update(s.getBytes(StandardCharsets.UTF_8));
        digest.update((byte) 0);
    }
}
