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

/** An object of the linker or the program itself, in the terms of ELF whatever its format is. */
abstract class ObjectFile {

    static final int EM_386 = 3;
    static final int EM_PPC64 = 21;
    static final int EM_S390 = 22;
    static final int EM_ARM = 40;
    static final int EM_X86_64 = 62;
    static final int EM_AARCH64 = 183;
    static final int EM_RISCV = 243;

    static final int SHT_PROGBITS = 1;
    static final int SHT_SYMTAB = 2;
    static final int SHT_STRTAB = 3;
    static final int SHT_RELA = 4;
    static final int SHT_NOTE = 7;
    static final int SHT_NOBITS = 8;
    static final int SHT_REL = 9;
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

    /** {@code bias}: how far the address that a distance counts from lies behind the relocation. */
    record Relocation(long offset, int type, int symbol, long addend, int bias, int size) {}

    private static final long PART = 1L << 30;

    private final Path path;
    private final ByteBuffer[] parts;
    private List<Symbol> symbols;
    private Symbol[][] bySection;

    ObjectFile(Path path, ByteBuffer[] parts) {
        this.path = path;
        this.parts = parts;
    }

    /** The file may be deleted afterwards. */
    static ObjectFile open(Path path) throws IOException {
        return open(path, false);
    }

    /** For many files that stay: their content takes no memory of the heap, but Windows keeps them locked. */
    static ObjectFile map(Path path) throws IOException {
        return open(path, true);
    }

    private static ObjectFile open(Path path, boolean mapped) throws IOException {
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
            if (size >= 64) {
                if (parts[0].getInt(0) == 0x464C457F) {
                    if (parts[0].get(5) == 2) for (ByteBuffer part : parts) part.order(ByteOrder.BIG_ENDIAN);
                    return new ElfFile(path, parts);
                }
                if (CoffFile.is(parts[0])) return new CoffFile(path, parts);
            }
            throw new IOException(path + " is neither an ELF file nor a COFF file for x86-64");
        }
    }

    boolean bigEndian() {
        return parts[0].order() == ByteOrder.BIG_ENDIAN;
    }

    /** Addresses have 8 bytes. */
    boolean wide() {
        return true;
    }

    /** The number of the processor in the header. */
    abstract int machine();

    abstract List<Section> sections();

    abstract Symbol symbol(int index);

    abstract int symbolCount();

    abstract String symbolName(int index);

    abstract int symbolType(int index);

    abstract int symbolBinding(int index);

    abstract int symbolSection(int index);

    abstract long symbolValue(int index);

    /** Relocations of a section in ascending order. */
    abstract Relocation[] relocations(int section);

    /** First name of the source file that the object was made from, or an empty string. */
    abstract String sourceFile();

    abstract String buildId();

    /** What the values of thread-local variables of the program count from, seen from the thread pointer. */
    abstract long threadLocalEnd();

    /** Where the addresses of the program count from if the system can move it, or 0. */
    long imageBase() {
        return 0;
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

    Section section(String name) {
        for (Section s : sections()) if (s.name().equals(name)) return s;
        return null;
    }

    synchronized List<Symbol> symbols() {
        if (symbols != null) return symbols;
        List<Symbol> out = new ArrayList<>(symbolCount());
        for (int i = 0; i < symbolCount(); i++) out.add(symbol(i));
        return symbols = out;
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
}
