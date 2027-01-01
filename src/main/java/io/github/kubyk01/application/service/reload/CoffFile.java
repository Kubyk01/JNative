package io.github.kubyk01.application.service.reload;

import java.nio.ByteBuffer;
import java.nio.charset.StandardCharsets;
import java.nio.file.Path;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.Comparator;
import java.util.List;

/** A COFF object for x86 or ARM64, or a program for Windows that was linked with /debug:symtab. */
final class CoffFile extends ObjectFile {

    static final int MACHINE_ARM64 = 0xAA64;
    static final int MACHINE_X86 = 0x14C;
    private static final int MACHINE_X64 = 0x8664;
    private static final int X86_ADDR32NB = 7, X86_REL32 = 20;
    private static final int X64_ADDR64 = 1, X64_ADDR32NB = 3, X64_REL32 = 4, X64_REL32_5 = 9;
    private static final int ARM64_ADDR32NB = 2, ARM64_BRANCH26 = 3, ARM64_PAGE = 4, ARM64_ADR = 5, ARM64_LOW_ADD = 6, ARM64_LOW_ACCESS = 7,
        ARM64_THREAD_LOW_ADD = 9, ARM64_THREAD_HIGH = 10, ARM64_THREAD_LOW_ACCESS = 11, ARM64_ADDR64 = 14, ARM64_BRANCH19 = 15, ARM64_BRANCH14 = 16,
        ARM64_REL32 = 17;
    static final int CLASS_EXTERNAL = 2, CLASS_STATIC = 3, TYPE_FUNCTION = 0x20;
    private static final int CLASS_FILE = 103, CLASS_WEAK_EXTERNAL = 105;
    private static final int UNDEFINED = 0, ABSOLUTE = -1;
    private static final long CODE = 0x20, UNINITIALIZED = 0x80, RELOCATIONS_OVERFLOW = 0x01000000, EXECUTE = 0x20000000, WRITE = 0x80000000L;
    private static final int SYMBOL = 18, BIG_SYMBOL = 20;

    private final boolean program;
    private final long imageBase, sectionTable, symbolTable, strings;
    private final int sectionCount, entrySize;
    /** The symbols without the records that only describe the one before them; relocations count those as well. */
    private final int[] entries;
    private List<Section> sections;
    private long[] ends;
    private Relocation[][] relocations;

    static boolean is(ByteBuffer file) {
        int start = file.getShort(0) & 0xffff;
        if (start == 0x5A4D) {
            int pe = file.getInt(60);
            return pe > 0 && pe + 28 < file.limit() && file.getInt(pe) == 0x4550 && known(file.getShort(pe + 4));
        }
        return known(start) || (start == 0 && file.getShort(2) == -1 && file.getShort(4) == 2 && known(file.getShort(6)));
    }

    private static boolean known(int machine) {
        return List.of(MACHINE_X64, MACHINE_ARM64, MACHINE_X86).contains(machine & 0xffff);
    }

    /** The relocation for an address that counts from the start of the program. */
    static int imageRelative(int machine) {
        return machine == MACHINE_ARM64 ? ARM64_ADDR32NB : machine == MACHINE_X86 ? X86_ADDR32NB : X64_ADDR32NB;
    }

    @Override
    boolean wide() {
        return machine() != MACHINE_X86;
    }

    /** Where an ARM64 instruction has the addend of such a relocation: {first bit, bits, unit as a power of 2}, or null for plain data. */
    private static int[] field(int type, int code) {
        return switch (type) {
            case ARM64_BRANCH26 -> new int[]{0, 26, 2};
            case ARM64_BRANCH19 -> new int[]{5, 19, 2};
            case ARM64_BRANCH14 -> new int[]{5, 14, 2};
            case ARM64_PAGE, ARM64_ADR -> new int[]{5, 19, 2};    // and two bits more, see below
            case ARM64_LOW_ADD, ARM64_THREAD_LOW_ADD -> new int[]{10, 12, 0};
            case ARM64_THREAD_HIGH -> new int[]{10, 12, 12};
            case ARM64_LOW_ACCESS, ARM64_THREAD_LOW_ACCESS -> new int[]{10, 12, (code >>> 30) + ((code & 0x4800000) == 0x4800000 ? 4 : 0)};
            default -> null;
        };
    }

    private static long instructionAddend(int type, int code, int[] field) {
        boolean signed = field[0] != 10;
        long value = (long) code << 64 - field[0] - field[1];
        value = (signed ? value >> 64 - field[1] : value >>> 64 - field[1]) << field[2];
        return type == ARM64_PAGE || type == ARM64_ADR ? value | code >>> 29 & 3 : value;
    }

    /** The same instruction with another addend. */
    static int instruction(int type, int code, long addend) {
        int[] field = field(type, code);
        int mask = (1 << field[1]) - 1 << field[0];
        int out = code & ~mask | (int) (addend >> field[2]) << field[0] & mask;
        return type == ARM64_PAGE || type == ARM64_ADR ? out & ~(3 << 29) | (int) (addend & 3) << 29 : out;
    }

    CoffFile(Path path, ByteBuffer[] parts) {
        super(path, parts);
        program = u16(0) == 0x5A4D;
        long header = program ? (u32(60) & 0xffffffffL) + 4 : 0;
        boolean big = !program && u16(0) == 0;
        entrySize = big ? BIG_SYMBOL : SYMBOL;
        sectionCount = big ? u32(44) : u16(header + 2);
        symbolTable = u32(big ? 48 : header + 8) & 0xffffffffL;
        int count = symbolTable == 0 ? 0 : u32(big ? 52 : header + 12);
        strings = symbolTable + (long) count * entrySize;
        sectionTable = big ? 56 : header + 20 + u16(header + 16);
        imageBase = !program ? 0 : wide() ? u64(header + 20 + 24) : u32(header + 20 + 28) & 0xffffffffL;
        int[] all = new int[count];
        int n = 0;
        for (int i = 0; i < count; i += 1 + u8(at(i) + entrySize - 1)) all[n++] = i;
        entries = Arrays.copyOf(all, n);
    }

    private long at(int entry) {
        return symbolTable + (long) entry * entrySize;
    }

    private long atSymbol(int index) {
        return at(entries[index]);
    }

    private String name(long at, int size) {
        int end = 0;
        while (end < size && u8(at + end) != 0) end++;
        return new String(bytes(at, end), StandardCharsets.UTF_8);
    }

    @Override
    synchronized List<Section> sections() {
        if (sections != null) return sections;
        List<Section> out = new ArrayList<>();
        out.add(new Section(0, "", 0, 0, 0, 0, 0, 0, 0, 1, 0));
        for (int i = 1; i <= sectionCount; i++) {
            long s = sectionTable + 40L * (i - 1);
            String name = name(s, 8);
            if (name.startsWith("//")) {
                long from = 0;
                for (char c : name.substring(2).toCharArray()) {
                    from = from * 64 + "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/".indexOf(c);
                }
                name = string(strings + from);
            } else if (name.startsWith("/")) {
                name = string(strings + Long.parseLong(name.substring(1)));
            }
            long flags = u32(s + 36) & 0xffffffffL;
            boolean code = (flags & (CODE | EXECUTE)) != 0;
            long own = SHF_ALLOC | (code ? SHF_EXECINSTR : 0) | ((flags & WRITE) != 0 ? SHF_WRITE : 0) | (name.startsWith(".tls") ? SHF_TLS : 0);
            int align = (int) (flags >>> 20) & 15;
            out.add(new Section(i, name, (flags & UNINITIALIZED) != 0 ? SHT_NOBITS : SHT_PROGBITS, own,
                program ? imageBase + (u32(s + 12) & 0xffffffffL) : 0, u32(s + 20) & 0xffffffffL,
                (program ? u32(s + 8) : u32(s + 16)) & 0xffffffffL, 0, 0, align == 0 ? 16 : 1L << (align - 1), 0));
        }
        return sections = out;
    }

    @Override
    Symbol symbol(int index) {
        int type = symbolType(index), section = symbolSection(index);
        long value = symbolValue(index);
        long size = type == STT_FUNC || type == STT_OBJECT || type == STT_TLS ? end(index) - value : 0;
        return new Symbol(index, symbolName(index), type, symbolBinding(index), section, value, size);
    }

    /** The format has no sizes: a symbol reaches to the next one or to the end of its section. */
    private synchronized long end(int index) {
        if (ends == null) {
            long[] all = new long[entries.length];
            Integer[] order = new Integer[entries.length];
            int n = 0;
            for (int i = 0; i < entries.length; i++) {
                int type = symbolType(i), section = symbolSection(i);
                if (section != SHN_UNDEF && section < SHN_LORESERVE && (type == STT_FUNC || type == STT_OBJECT || type == STT_TLS)) order[n++] = i;
            }
            Arrays.sort(order, 0, n, Comparator.<Integer>comparingInt(this::symbolSection).thenComparingLong(this::symbolValue));
            for (int k = n - 1; k >= 0; k--) {
                int i = order[k], next = k + 1 < n ? order[k + 1] : -1;
                Section s = sections().get(symbolSection(i));
                all[i] = next < 0 || symbolSection(next) != s.index() ? s.address() + s.size()
                    : symbolValue(next) == symbolValue(i) ? all[next] : symbolValue(next);
            }
            ends = all;
        }
        return ends[index];
    }

    @Override
    int symbolCount() {
        return entries.length;
    }

    @Override
    String symbolName(int index) {
        long s = atSymbol(index);
        String name = u32(s) == 0 ? string(strings + (u32(s + 4) & 0xffffffffL)) : name(s, 8);
        // 32-bit Windows writes "_" in front of the names of C.
        return !wide() && name.startsWith("_") ? name.substring(1) : name;
    }

    private int storage(int index) {
        return u8(atSymbol(index) + entrySize - 2);
    }

    @Override
    int symbolType(int index) {
        long s = atSymbol(index);
        int storage = storage(index), section = section(index);
        if (storage == CLASS_FILE) return STT_FILE;
        if (section <= UNDEFINED || (storage != CLASS_EXTERNAL && storage != CLASS_STATIC && storage != CLASS_WEAK_EXTERNAL)) return STT_NOTYPE;
        if (u16(s + entrySize - 4) == TYPE_FUNCTION) return STT_FUNC;
        if (!program && storage == CLASS_STATIC && u32(s + 8) == 0 && u8(s + entrySize - 1) > 0) return STT_SECTION;
        Section in = sections().get(section);
        return in.is(SHF_TLS) ? STT_TLS : in.is(SHF_EXECINSTR) ? STT_FUNC : STT_OBJECT;
    }

    @Override
    int symbolBinding(int index) {
        return switch (storage(index)) {
            case CLASS_EXTERNAL -> STB_GLOBAL;
            case CLASS_WEAK_EXTERNAL -> STB_WEAK;
            default -> STB_LOCAL;
        };
    }

    private int section(int index) {
        long s = atSymbol(index);
        return entrySize == BIG_SYMBOL ? u32(s + 12) : (short) u16(s + 12);
    }

    @Override
    int symbolSection(int index) {
        int section = section(index);
        return section == ABSOLUTE ? SHN_ABS : section < 0 ? SHN_LORESERVE : section;
    }

    @Override
    long symbolValue(int index) {
        int section = section(index);
        long value = u32(atSymbol(index) + 8) & 0xffffffffL;
        return section > 0 ? sections().get(section).address() + value : value;
    }

    @Override
    synchronized Relocation[] relocations(int section) {
        if (relocations == null) relocations = new Relocation[sectionCount + 1][];
        if (relocations[section] != null) return relocations[section];
        if (section == 0) return relocations[0] = new Relocation[0];
        long s = sectionTable + 40L * (section - 1), at = u32(s + 24) & 0xffffffffL, data = u32(s + 20) & 0xffffffffL;
        int count = u16(s + 32);
        if ((u32(s + 36) & RELOCATIONS_OVERFLOW) != 0 && count == 0xffff) {
            count = u32(at) - 1;
            at += 10;
        }
        Relocation[] list = new Relocation[count];
        for (int i = 0; i < count; i++, at += 10) {
            long offset = u32(at) & 0xffffffffL;
            int type = u16(at + 8), symbol = Arrays.binarySearch(entries, u32(at + 4));
            boolean arm = machine() == MACHINE_ARM64;
            int[] field = arm ? field(type, u32(data + offset)) : null;
            if (field != null) {
                list[i] = new Relocation(offset, type, symbol, instructionAddend(type, u32(data + offset), field), 0, 0);
                continue;
            }
            int size = wide() && type == (arm ? ARM64_ADDR64 : X64_ADDR64) ? 8 : 4;
            int bias = arm ? type == ARM64_REL32 ? 4 : 0 : !wide() ? type == X86_REL32 ? 4 : 0 : type >= X64_REL32 && type <= X64_REL32_5 ? 4 + type - X64_REL32 : 0;
            // The addend is what the place contains.
            long content = size == 8 ? u64(data + offset) : u32(data + offset);
            list[i] = new Relocation(offset, type, symbol, content - bias, bias, size);
        }
        Arrays.sort(list, Comparator.comparingLong(Relocation::offset));
        return relocations[section] = list;
    }

    @Override
    int machine() {
        return u16(program ? (u32(60) & 0xffffffffL) + 4 : u16(0) == 0 ? 6 : 0);
    }

    @Override
    String sourceFile() {
        for (int i = entries.length - 1; i >= 0; i--) {
            if (storage(i) == CLASS_FILE) return name(atSymbol(i) + entrySize, u8(atSymbol(i) + entrySize - 1) * entrySize);
        }
        return "";
    }

    @Override
    long imageBase() {
        return imageBase;
    }

    /** The GUID that the linker computes from the content of the program (/build-id). */
    @Override
    String buildId() {
        if (!program) return "";
        long debug = (u32(60) & 0xffffffffL) + 24 + (wide() ? 112 : 96) + 6 * 8;
        long directory = fileOffset(u32(debug) & 0xffffffffL);
        for (int i = 0; directory >= 0 && i < u32(debug + 4) / 28; i++) {
            long entry = directory + 28L * i, data = u32(entry + 24) & 0xffffffffL;
            if (u32(entry + 12) != 2 || u32(entry + 16) < 20 || u32(data) != 0x53445352) continue;
            StringBuilder id = new StringBuilder();
            for (byte b : bytes(data + 4, 16)) id.append(String.format("%02x", b));
            return id.toString();
        }
        return "";
    }

    private long fileOffset(long address) {
        for (Section s : sections()) {
            long at = address + imageBase - s.address();
            if (s.index() > 0 && address > 0 && at >= 0 && at < s.size()) return s.offset() + at;
        }
        return -1;
    }

    /** The thread pointer leads to the start of the thread-local section. */
    @Override
    long threadLocalEnd() {
        for (Section s : sections()) if (s.is(SHF_TLS)) return s.address();
        return 0;
    }
}
