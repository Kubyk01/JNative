package io.github.kubyk01.application.service.reload;

import java.nio.ByteBuffer;
import java.nio.file.Path;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.Comparator;
import java.util.List;

/** An ELF file: an object of the linker or the program itself. */
final class ElfFile extends ObjectFile {

    private static final int R_64 = 1, R_PC32 = 2, R_PLT32 = 4, R_GOTPCREL = 9, R_PC64 = 24, R_GOTPCRELX = 41, R_REX_GOTPCRELX = 42;
    private static final int R_386_PC32 = 2, R_386_PLT32 = 4;
    static final int R_ARM_PREL31 = 42;
    private static final int R_ARM_CALL = 28, R_ARM_JUMP24 = 29, R_ARM_MOVW_ABS_NC = 43, R_ARM_MOVT_PREL = 46;
    private static final int R_390_PC32DBL = 19, R_390_PLT32DBL = 20, R_390_GOTENT = 26;

    private static final int PT_TLS = 7;
    private static final int NT_GNU_BUILD_ID = 3;

    private final boolean wide;
    private final int symbolSize;
    private long symbolTable;
    private long symbolNames;
    private int symbolCount;
    private List<Section> sections;
    private Relocation[][] relocations;

    ElfFile(Path path, ByteBuffer[] parts) {
        super(path, parts);
        wide = u8(4) == 2;
        symbolSize = wide ? 24 : 16;
        findSymbols();
    }

    @Override
    boolean wide() {
        return wide;
    }

    /** An address or a size in a table: where it is in the format of 64-bit and of 32-bit processors. */
    private long word(long at, int wideOffset, int narrowOffset) {
        return wide ? u64(at + wideOffset) : u32(at + narrowOffset) & 0xffffffffL;
    }

    private int header(int wideOffset, int narrowOffset) {
        return u16(wide ? wideOffset : narrowOffset);
    }

    private int sectionCount() {
        long table = word(0, 40, 32);
        if (table == 0) return 0;
        int count = header(60, 48);
        return count != 0 ? count : (int) word(table, 32, 20);
    }

    private void findSymbols() {
        long table = word(0, 40, 32);
        int size = header(58, 46);
        for (int i = 0, count = sectionCount(); i < count; i++) {
            long s = table + (long) i * size;
            if (u32(s + 4) != SHT_SYMTAB) continue;
            symbolTable = word(s, 24, 16);
            symbolCount = (int) (word(s, 32, 20) / symbolSize);
            symbolNames = word(table + (long) u32(s + (wide ? 40 : 24)) * size, 24, 16);
            return;
        }
    }

    @Override
    synchronized List<Section> sections() {
        if (sections != null) return sections;
        List<Section> out = new ArrayList<>();
        long table = word(0, 40, 32);
        int size = header(58, 46), count = sectionCount(), names = header(62, 50);
        if (count == 0) return sections = out;
        if (names == 0xffff) names = u32(table + (wide ? 40 : 24));
        long nameTable = word(table + (long) names * size, 24, 16);
        for (int i = 0; i < count; i++) {
            long s = table + (long) i * size;
            out.add(new Section(i, string(nameTable + u32(s)), u32(s + 4), word(s, 8, 8), word(s, 16, 12), word(s, 24, 16),
                word(s, 32, 20), u32(s + (wide ? 40 : 24)), u32(s + (wide ? 44 : 28)), Math.max(1, word(s, 48, 32)), (int) word(s, 56, 36)));
        }
        return sections = out;
    }

    @Override
    Symbol symbol(int index) {
        String name = symbolName(index);
        int type = symbolType(index), section = symbolSection(index);
        if (type == STT_SECTION && name.isEmpty() && section < sections().size()) name = sections().get(section).name();
        return new Symbol(index, name, type, symbolBinding(index), section, symbolValue(index), word(row(index), 16, 8));
    }

    private long row(int index) {
        return symbolTable + (long) symbolSize * index;
    }

    @Override
    int symbolCount() {
        return symbolCount;
    }

    @Override
    String symbolName(int index) {
        return string(symbolNames + (u32(row(index)) & 0xffffffffL));
    }

    @Override
    int symbolType(int index) {
        return u8(row(index) + (wide ? 4 : 12)) & 15;
    }

    @Override
    int symbolBinding(int index) {
        return u8(row(index) + (wide ? 4 : 12)) >> 4;
    }

    @Override
    int symbolSection(int index) {
        return u16(row(index) + (wide ? 6 : 14));
    }

    @Override
    long symbolValue(int index) {
        return word(row(index), 8, 4);
    }

    @Override
    synchronized Relocation[] relocations(int section) {
        if (relocations == null) {
            relocations = new Relocation[sections().size()][];
            for (Section s : sections()) {
                if (s.type() == SHT_REL && s.info() < relocations.length) relocations[s.info()] = narrow(s, sections().get(s.info()));
                if (s.type() != SHT_RELA || s.info() >= relocations.length) continue;
                Relocation[] list = new Relocation[(int) (s.size() / 24)];
                for (int i = 0; i < list.length; i++) {
                    long at = s.offset() + 24L * i, info = u64(at + 8);
                    int type = (int) info;
                    if (machine() != EM_X86_64) {
                        // The addend is only in the table; what the content has there belongs to the instruction.
                        // On s390x the distance counts from the instruction, two bytes before the field.
                        boolean behind = machine() == EM_S390 && (type == R_390_PC32DBL || type == R_390_PLT32DBL || type == R_390_GOTENT);
                        list[i] = new Relocation(u64(at), type, (int) (info >>> 32), u64(at + 16), behind ? -2 : 0, 0);
                        continue;
                    }
                    int bias = switch (type) {
                        case R_PC32, R_PLT32, R_GOTPCREL, R_GOTPCRELX, R_REX_GOTPCRELX -> 4;
                        default -> 0;
                    };
                    list[i] = new Relocation(u64(at), type, (int) (info >>> 32), u64(at + 16), bias, type == R_64 || type == R_PC64 ? 8 : 4);
                }
                Arrays.sort(list, Comparator.comparingLong(Relocation::offset));
                relocations[s.info()] = list;
            }
            for (int i = 0; i < relocations.length; i++) if (relocations[i] == null) relocations[i] = new Relocation[0];
        }
        return relocations[section];
    }

    /** This format keeps the addends in the content, in the bits that an instruction has for them. */
    private Relocation[] narrow(Section s, Section content) {
        Relocation[] list = new Relocation[(int) (s.size() / 8)];
        for (int i = 0; i < list.length; i++) {
            long at = s.offset() + 8L * i, offset = u32(at) & 0xffffffffL;
            int info = u32(at + 4), type = info & 0xff, word = content.type() == SHT_NOBITS ? 0 : u32(content.offset() + offset);
            if (machine() == EM_ARM) {
                boolean call = type == R_ARM_CALL || type == R_ARM_JUMP24;
                long addend = call ? word << 8 >> 6 : type == R_ARM_PREL31 ? word << 1 >> 1
                    : type >= R_ARM_MOVW_ABS_NC && type <= R_ARM_MOVT_PREL ? (short) (word >>> 4 & 0xf000 | word & 0xfff) : word;
                list[i] = new Relocation(offset, type, info >>> 8, addend, call ? 8 : 0, 0);
            } else {
                list[i] = new Relocation(offset, type, info >>> 8, word, (type == R_386_PC32 || type == R_386_PLT32) && content.is(SHF_EXECINSTR) ? 4 : 0, 4);
            }
        }
        Arrays.sort(list, Comparator.comparingLong(Relocation::offset));
        return list;
    }

    @Override
    int machine() {
        return u16(18);
    }

    @Override
    String sourceFile() {
        for (int i = 0; i < Math.min(symbolCount, 8); i++) if (symbolType(i) == STT_FILE) return symbolName(i);
        return "";
    }

    @Override
    String buildId() {
        for (Section s : sections()) {
            if (s.type() != SHT_NOTE || u32(s.offset() + 8) != NT_GNU_BUILD_ID) continue;
            StringBuilder id = new StringBuilder();
            for (byte b : bytes(s.offset() + 16, u32(s.offset() + 4))) id.append(String.format("%02x", b));
            return id.toString();
        }
        return "";
    }

    @Override
    long threadLocalEnd() {
        long table = word(0, 32, 28);
        int size = header(54, 42), count = header(56, 44);
        for (int i = 0; i < count; i++) {
            long p = table + (long) i * size;
            if (u32(p) != PT_TLS) continue;
            long align = Math.max(1, word(p, 48, 28)), end = (word(p, 40, 20) + align - 1) / align * align;
            return switch (machine()) {
                case EM_AARCH64 -> -((16 + align - 1) / align * align);    // behind the 16 bytes at the thread pointer
                case EM_ARM -> -((8 + align - 1) / align * align);
                case EM_RISCV -> 0;
                case EM_PPC64 -> 0x7000;
                default -> end;                                            // in front of it
            };
        }
        return 0;
    }
}
