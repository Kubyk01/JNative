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

    /** {@code file} is the source of a local symbol. */
    record Symbol(int index, String name, int type, int binding, int section, long value, long size, String file) {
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
    private final List<Section> sections = new ArrayList<>();
    private List<Symbol> symbols;
    private Symbol[][] bySection;
    private Relocation[][] relocations;

    private static final long PART = 1L << 30;

    private ElfFile(Path path, ByteBuffer[] parts) {
        this.path = path;
        this.parts = parts;
    }

    static ElfFile open(Path path) throws IOException {
        try (FileChannel channel = FileChannel.open(path, StandardOpenOption.READ)) {
            long size = channel.size();
            ByteBuffer[] parts = new ByteBuffer[(int) ((size + PART - 1) / PART)];
            for (int i = 0; i < parts.length; i++) {
                // Two parts overlap by one part, so that a value never crosses the end of its buffer.
                long length = Math.min(size - i * PART, Math.min(2 * PART, Integer.MAX_VALUE));
                if (size < 64 << 20) {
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
            elf.readSections();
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

    private void readSections() {
        long table = u64(40);
        int size = u16(58), count = u16(60), names = u16(62);
        if (table == 0) return;
        if (count == 0) count = (int) u64(table + 32);
        if (names == 0xffff) names = u32(table + 40);
        long nameTable = u64(table + (long) names * size + 24);
        for (int i = 0; i < count; i++) {
            long s = table + (long) i * size;
            sections.add(new Section(i, string(nameTable + u32(s)), u32(s + 4), u64(s + 8), u64(s + 16), u64(s + 24),
                u64(s + 32), u32(s + 40), u32(s + 44), Math.max(1, u64(s + 48)), (int) u64(s + 56)));
        }
    }

    Path path() {
        return path;
    }

    List<Section> sections() {
        return sections;
    }

    Section section(String name) {
        for (Section s : sections) if (s.name().equals(name)) return s;
        return null;
    }

    synchronized List<Symbol> symbols() {
        if (symbols != null) return symbols;
        List<Symbol> out = new ArrayList<>();
        for (Section s : sections) {
            if (s.type() != SHT_SYMTAB) continue;
            long names = sections.get(s.link()).offset();
            String file = "";
            for (int i = 0; i < s.size() / 24; i++) {
                long at = s.offset() + 24L * i;
                int info = u8(at + 4), type = info & 15, binding = info >> 4;
                String name = string(names + (u32(at) & 0xffffffffL));
                if (type == STT_FILE) file = name;
                int section = u16(at + 6);
                if (type == STT_SECTION && name.isEmpty() && section < sections.size()) name = sections.get(section).name();
                out.add(new Symbol(i, name, type, binding, section, u64(at + 8), u64(at + 16), binding == STB_LOCAL ? file : ""));
            }
            break;
        }
        return symbols = out;
    }

    /** Named functions and variables of a section in ascending order. */
    synchronized Symbol[] definitions(int section) {
        if (bySection == null) {
            List<List<Symbol>> lists = new ArrayList<>();
            for (int i = 0; i < sections.size(); i++) lists.add(null);
            for (Symbol s : symbols()) {
                if (!s.defined() || (s.type() != STT_FUNC && s.type() != STT_OBJECT && s.type() != STT_TLS)) continue;
                if (lists.get(s.section()) == null) lists.set(s.section(), new ArrayList<>());
                lists.get(s.section()).add(s);
            }
            bySection = new Symbol[sections.size()][];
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
            relocations = new Relocation[sections.size()][];
            for (Section s : sections) {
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
        for (Section s : sections) {
            if (s.type() != SHT_SYMTAB) continue;
            long names = sections.get(s.link()).offset();
            for (int i = 0; i < Math.min(s.size() / 24, 8); i++) {
                long at = s.offset() + 24L * i;
                if ((u8(at + 4) & 15) == STT_FILE) return string(names + (u32(at) & 0xffffffffL));
            }
        }
        return "";
    }

    String buildId() {
        for (Section s : sections) {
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
