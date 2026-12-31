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

import static io.github.kubyk01.application.service.reload.ElfFile.*;

/**
 * The native objects of one build and the meaning of what they contain. A fingerprint covers the code or data
 * and what its relocations stand for, so it is equal exactly when the linked result behaves the same: names
 * that carry a hash of their unit and read-only constants are compared by content, everything else by name.
 */
final class ProgramObjects {

    static final int R_64 = 1, R_PC32 = 2, R_PLT32 = 4, R_GOTPCREL = 9, R_32 = 10, R_32S = 11, R_TPOFF32 = 23,
        R_PC64 = 24, R_GOTPCRELX = 41, R_REX_GOTPCRELX = 42;

    /** A part of an object: a function, a variable or a whole section without names. */
    record Piece(ElfFile elf, Symbol symbol, int section, long start, long end) {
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

    /** What a relocation points to: a piece plus an offset, or a name that these objects do not define. */
    record Target(Piece piece, String name, long offset) {}

    private final List<ElfFile> files = new ArrayList<>();
    /** Number of the file and of the symbol in it. */
    private final SymbolIndex globals = new SymbolIndex(v -> file(v).symbolName((int) v));
    private final SymbolIndex statics = new SymbolIndex(v -> staticKey(file(v), file(v).symbolName((int) v)));
    /** Statics of source files that share their name; the program does not record which is which. */
    private final Map<String, List<Piece>> twins = new HashMap<>();
    private final Map<ElfFile, String> sources = new HashMap<>();
    private final Map<Piece, String> fingerprints = new HashMap<>();
    private final Set<Piece> active = new HashSet<>();
    /** The program that these objects are a part of, or null when they are all of it. */
    private final ProgramObjects program;

    ProgramObjects(Collection<ElfFile> objects, ProgramObjects program) {
        this.program = program;
        for (ElfFile elf : objects) {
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

    private String staticKey(ElfFile elf, String name) {
        return sources.get(elf) + "|" + baseName(name);
    }

    private ElfFile file(long symbol) {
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

    static Piece piece(ElfFile elf, Symbol s) {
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
        return !p.function() && readOnly(p.in()) && !p.in().is(SHF_EXECINSTR) && !p.in().is(SHF_TLS)
            && (p.symbol() == null || ownedByUnit(p.symbol()));
    }

    Target target(ElfFile elf, Relocation r) {
        Symbol s = elf.symbols().get(r.symbol());
        if (!s.defined()) {
            Piece known = s.section() == SHN_ABS ? null : global(s.name());
            return new Target(known, s.name(), r.addend());
        }
        boolean named = s.type() == STT_FUNC || s.type() == STT_OBJECT || s.type() == STT_TLS;
        if (named) return new Target(canonical(elf, s), s.name(), r.addend());
        long raw = s.value() + r.addend();
        long pointed = raw + switch (r.type()) {
            case R_PC32, R_PLT32, R_GOTPCREL, R_GOTPCRELX, R_REX_GOTPCRELX -> 4;
            default -> 0;
        };
        Symbol inside = elf.covering(s.section(), pointed);
        if (inside == null) {
            Symbol[] all = elf.definitions(s.section());
            if (all.length == 1 && all[0].value() == 0) inside = all[0];
        }
        if (inside != null) return new Target(piece(elf, inside), inside.name(), raw - inside.value());
        return new Target(new Piece(elf, null, s.section(), 0, elf.sections().get(s.section()).size()), s.name(), raw);
    }

    /** Several objects may define the same linkonce function; one of them stands for all. */
    private Piece canonical(ElfFile elf, Symbol s) {
        Piece known = s.local() ? null : global(s.name());
        return known != null ? known : piece(elf, s);
    }

    String fingerprint(Piece p) {
        String known = fingerprints.get(p);
        if (known != null) return known;
        if (!active.add(p)) return "cycle";
        MessageDigest digest = sha256();
        Section section = p.in();
        put(digest, section.type() == SHT_NOBITS ? "zero" + (p.end() - p.start()) : "data");
        byte[] content = section.type() == SHT_NOBITS ? new byte[0]
            : p.elf().bytes(section.offset() + p.start(), p.end() - p.start());
        List<Relocation> relocations = p.elf().relocations(p.section(), p.start(), p.end());
        for (int i = 0; i < relocations.size(); i++) {
            int at = (int) (relocations.get(i).offset() - p.start());
            Arrays.fill(content, at, Math.min(content.length, at + size(relocations.get(i).type())), (byte) 0);
        }
        digest.update(content);
        for (int i = 0; i < relocations.size(); i++) {
            Relocation r = relocations.get(i);
            put(digest, (r.offset() - p.start()) + " " + r.type() + " " + identity(p, r));
        }
        active.remove(p);
        String result = HexFormat.of().formatHex(digest.digest());
        fingerprints.put(p, result);
        return result;
    }

    static int size(int relocation) {
        return relocation == R_64 || relocation == R_PC64 ? 8 : 4;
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
            long bias = r.type() == R_64 || r.type() == R_32 || r.type() == R_32S ? 0 : 4;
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

    /** The entry of such a function is a 5-byte nop that the runtime turns into a jump. */
    static boolean replaceable(Piece p) {
        if (!p.function() || p.end() - p.start() < 8) return false;
        long at = p.in().offset() + p.start();
        return p.elf().u8(at) == 0x0f && p.elf().u8(at + 1) == 0x1f && p.elf().u8(at + 2) == 0x44
            && p.elf().u8(at + 3) == 0 && p.elf().u8(at + 4) == 8;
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
