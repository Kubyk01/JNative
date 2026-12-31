package io.github.kubyk01.application.service.reload;

import java.io.IOException;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.nio.MappedByteBuffer;
import java.nio.channels.FileChannel;
import java.nio.charset.StandardCharsets;
import java.nio.file.Path;
import java.nio.file.StandardOpenOption;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.Comparator;
import java.util.List;

/** A 64-bit little-endian ELF file: an object of the linker or the program itself. */
final class ElfFile {

    static final int SHT_PROGBITS = 1;
    static final int SHT_SYMTAB = 2;
    static final int SHT_STRTAB = 3;
    static final int SHT_RELA = 4;
    static final int SHT_NOTE = 7;
    static final int SHT_NOBITS = 8;
    static final long SHF_WRITE = 1;
    static final long SHF_ALLOC = 2;
    static final long SHF_EXECINSTR = 4;
    static final long SHF_MERGE = 0x10;
    static final long SHF_STRINGS = 0x20;
    static final long SHF_TLS = 0x400;
    static final int SHN_UNDEF = 0;
    static final int SHN_LORESERVE = 0xff00;
    static final int SHN_ABS = 0xfff1;
    static final int STT_NOTYPE = 0;
    static final int STT_OBJECT = 1;
    static final int STT_FUNC = 2;
    static final int STT_SECTION = 3;
    static final int STT_FILE = 4;
    static final int STT_TLS = 6;
    static final int STB_LOCAL = 0;
    static final int STB_GLOBAL = 1;
    static final int STB_WEAK = 2;
    private static final int PT_TLS = 7;
    private static final int NT_GNU_BUILD_ID = 3;

    record Section(int index, String name, int type, long flags, long address, long offset, long size, int link,
                   int info, long align, int entrySize) {
        boolean is(long flag) {
            return (flags & flag) != 0;
        }
    }

    record Symbol(int index, String name, int type, int binding, int section, long value, long size) {
        boolean defined() {
            return section != SHN_UNDEF && section < SHN_LORESERVE;
        }

        boolean local() {
            return binding == STB_LOCAL;
        }
    }

    record Relocation(long offset, int type, int symbol, long addend) {}

    private final Path path;
    private final ByteBuffer[] parts;
    private long symbolTable;
    private long symbolNames;
    private int symbolCount;
    private List<Section> sections;
    private List<Symbol> symbols;
    private Symbol[][] bySection;
    private Relocation[][] relocations;

    private static final long PART = 1L << 30;

    private ElfFile(Path path, ByteBuffer[] parts) {
        this.path = path;
        this.parts = parts;
    }

    /** The file may be deleted afterwards. */
    static ElfFile open(Path path) throws IOException {
        return open(path, false);
    }

    /** For many files that stay: their content takes no memory of the heap, but Windows keeps them locked. */
    static ElfFile map(Path path) throws IOException {
        return open(path, true);
    }

    private static ElfFile open(Path path, boolean mapped) throws IOException {
        try (FileChannel channel = FileChannel.open(path, StandardOpenOption.READ)) {
            long size = channel.size();
            ByteBuffer[] parts = new ByteBuffer[(int) ((size + PART - 1) / PART)];
            for (int i = 0; i < parts.length; i++) {
                // Two parts overlap by one part, so that a value never crosses the end of its buffer.
                long length = Math.min(size - i * PART, Math.min(2 * PART, Integer.MAX_VALUE));
                if (!mapped && size < 64 << 20) {
                    ByteBuffer copy = ByteBuffer.allocate((int) size);
                    while (copy.hasRemaining()) if (channel.read(copy) < 0) throw new IOException("Cannot read " + path);
                    parts[i] = copy.clear().order(ByteOrder.LITTLE_ENDIAN);
                } else {
                    MappedByteBuffer map = channel.map(FileChannel.MapMode.READ_ONLY, i * PART, length);
                    parts[i] = map.order(ByteOrder.LITTLE_ENDIAN);
                }
            }
            ElfFile elf = new ElfFile(path, parts);
            if (size < 64 || elf.u32(0) != 0x464C457F || elf.u8(4) != 2 || elf.u8(5) != 1) {
                throw new IOException(path + " is not a 64-bit ELF file");
            }
            elf.findSymbols();
            return elf;
        }
    }

    int u8(long at) {
        return part(at).get(in(at)) & 0xff;
    }

    int u16(long at) {
        return part(at).getShort(in(at)) & 0xffff;
    }

    int u32(long at) {
        return part(at).getInt(in(at));
    }

    long u64(long at) {
        return part(at).getLong(in(at));
    }

    byte[] bytes(long at, long size) {
        byte[] out = new byte[Math.toIntExact(size)];
        part(at).get(in(at), out);
        return out;
    }

    private ByteBuffer part(long at) {
        return parts[(int) (at / PART)];
    }

    private static int in(long at) {
        return (int) (at % PART);
    }

    String string(long at) {
        long end = at;
        while (u8(end) != 0) end++;
        return new String(bytes(at, end - at), StandardCharsets.UTF_8);
    }

    private int sectionCount() {
        long table = u64(40);
        if (table == 0) return 0;
        return u16(60) != 0 ? u16(60) : (int) u64(table + 32);
    }

    private void findSymbols() {
        long table = u64(40);
        int size = u16(58);
        for (int i = 0, count = sectionCount(); i < count; i++) {
            long s = table + (long) i * size;
            if (u32(s + 4) != SHT_SYMTAB) continue;
            symbolTable = u64(s + 24);
            symbolCount = (int) (u64(s + 32) / 24);
            symbolNames = u64(table + (long) u32(s + 40) * size + 24);
            return;
        }
    }

    synchronized List<Section> sections() {
        if (sections != null) return sections;
        List<Section> out = new ArrayList<>();
        long table = u64(40);
        int size = u16(58), count = sectionCount(), names = u16(62);
        if (count == 0) return sections = out;
        if (names == 0xffff) names = u32(table + 40);
        long nameTable = u64(table + (long) names * size + 24);
        for (int i = 0; i < count; i++) {
            long s = table + (long) i * size;
            out.add(new Section(i, string(nameTable + u32(s)), u32(s + 4), u64(s + 8), u64(s + 16), u64(s + 24),
                u64(s + 32), u32(s + 40), u32(s + 44), Math.max(1, u64(s + 48)), (int) u64(s + 56)));
        }
        return sections = out;
    }

    Path path() {
        return path;
    }

    Section section(String name) {
        for (Section s : sections()) if (s.name().equals(name)) return s;
        return null;
    }

    synchronized List<Symbol> symbols() {
        if (symbols != null) return symbols;
        List<Symbol> out = new ArrayList<>(symbolCount);
        for (int i = 0; i < symbolCount; i++) out.add(symbol(i));
        return symbols = out;
    }

    Symbol symbol(int index) {
        String name = symbolName(index);
        int type = symbolType(index), section = symbolSection(index);
        if (type == STT_SECTION && name.isEmpty() && section < sections().size()) name = sections().get(section).name();
        long at = symbolTable + 24L * index;
        return new Symbol(index, name, type, symbolBinding(index), section, u64(at + 8), u64(at + 16));
    }

    int symbolCount() {
        return symbolCount;
    }

    String symbolName(int index) {
        return string(symbolNames + (u32(symbolTable + 24L * index) & 0xffffffffL));
    }

    int symbolType(int index) {
        return u8(symbolTable + 24L * index + 4) & 15;
    }

    int symbolBinding(int index) {
        return u8(symbolTable + 24L * index + 4) >> 4;
    }

    int symbolSection(int index) {
        return u16(symbolTable + 24L * index + 6);
    }

    long symbolValue(int index) {
        return u64(symbolTable + 24L * index + 8);
    }

    /** Named functions and variables of a section in ascending order. */
    synchronized Symbol[] definitions(int section) {
        if (bySection == null) {
            List<List<Symbol>> lists = new ArrayList<>();
            for (int i = 0; i < sections().size(); i++) lists.add(null);
            for (Symbol s : symbols()) {
                if (!s.defined() || (s.type() != STT_FUNC && s.type() != STT_OBJECT && s.type() != STT_TLS)) continue;
                if (lists.get(s.section()) == null) lists.set(s.section(), new ArrayList<>());
                lists.get(s.section()).add(s);
            }
            bySection = new Symbol[sections().size()][];
            for (int i = 0; i < bySection.length; i++) {
                bySection[i] = lists.get(i) == null ? new Symbol[0] : lists.get(i).toArray(new Symbol[0]);
                Arrays.sort(bySection[i], Comparator.comparingLong(Symbol::value).thenComparingInt(Symbol::index));
            }
        }
        return bySection[section];
    }

    /** The variable or function that covers an offset of a section, or null. */
    Symbol covering(int section, long offset) {
        Symbol[] all = definitions(section);
        int lo = 0, hi = all.length;
        while (lo < hi) {
            int mid = (lo + hi) >>> 1;
            if (all[mid].value() <= offset) lo = mid + 1;
            else hi = mid;
        }
        for (int i = lo - 1; i >= 0; i--) {
            Symbol s = all[i];
            if (offset < s.value() + s.size() || (s.size() == 0 && offset == s.value())) return s;
            if (s.size() != 0) return null;
        }
        return null;
    }

    /** Relocations of a section in ascending order. */
    synchronized Relocation[] relocations(int section) {
        if (relocations == null) {
            relocations = new Relocation[sections().size()][];
            for (Section s : sections()) {
                if (s.type() != SHT_RELA || s.info() >= relocations.length) continue;
                Relocation[] list = new Relocation[(int) (s.size() / 24)];
                for (int i = 0; i < list.length; i++) {
                    long at = s.offset() + 24L * i, info = u64(at + 8);
                    list[i] = new Relocation(u64(at), (int) info, (int) (info >>> 32), u64(at + 16));
                }
                Arrays.sort(list, Comparator.comparingLong(Relocation::offset));
                relocations[s.info()] = list;
            }
            for (int i = 0; i < relocations.length; i++) if (relocations[i] == null) relocations[i] = new Relocation[0];
        }
        return relocations[section];
    }

    List<Relocation> relocations(int section, long from, long to) {
        Relocation[] all = relocations(section);
        int lo = 0, hi = all.length;
        while (lo < hi) {
            int mid = (lo + hi) >>> 1;
            if (all[mid].offset() < from) lo = mid + 1;
            else hi = mid;
        }
        int end = lo;
        while (end < all.length && all[end].offset() < to) end++;
        return Arrays.asList(all).subList(lo, end);
    }

    /** First name of the source file that the object was made from, or an empty string. */
    String sourceFile() {
        for (int i = 0; i < Math.min(symbolCount, 8); i++) if (symbolType(i) == STT_FILE) return symbolName(i);
        return "";
    }

    String buildId() {
        for (Section s : sections()) {
            if (s.type() != SHT_NOTE || u32(s.offset() + 8) != NT_GNU_BUILD_ID) continue;
            StringBuilder id = new StringBuilder();
            for (byte b : bytes(s.offset() + 16, u32(s.offset() + 4))) id.append(String.format("%02x", b));
            return id.toString();
        }
        return "";
    }

    /** End of the thread-local block of the program: its variables lie below the thread pointer. */
    long threadLocalEnd() {
        long table = u64(32);
        int size = u16(54), count = u16(56);
        for (int i = 0; i < count; i++) {
            long p = table + (long) i * size;
            if (u32(p) != PT_TLS) continue;
            long align = Math.max(1, u64(p + 48));
            return (u64(p + 40) + align - 1) / align * align;
        }
        return 0;
    }
}
