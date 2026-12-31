package io.github.kubyk01.application.service.reload;

import java.util.Arrays;

/** Fixed addresses of the running program, from the symbol table of its file. */
final class ProgramImage {

    /** Added to the number of a symbol whose name others have as well. */
    private static final long AMBIGUOUS = 1L << 32;

    private final ElfFile exe;
    private final SymbolIndex byName;
    private final SymbolIndex byFile;
    /** Symbols that name a source file; the local symbols behind one belong to it. */
    private int[] files = new int[1024];
    private int fileCount;
    private final long threadLocalEnd;
    private final String buildId;

    ProgramImage(ElfFile exe) {
        this.exe = exe;
        byName = new SymbolIndex(v -> exe.symbolName((int) v));
        byFile = new SymbolIndex(v -> fileOf((int) v) + "|" + exe.symbolName((int) v));
        String file = "";
        for (int i = 0; i < exe.symbolCount(); i++) {
            int type = exe.symbolType(i), section = exe.symbolSection(i);
            if (type == ElfFile.STT_FILE) {
                if (fileCount == files.length) files = Arrays.copyOf(files, fileCount * 2);
                files[fileCount++] = i;
                file = exe.symbolName(i);
                continue;
            }
            boolean defined = section != ElfFile.SHN_UNDEF && section < ElfFile.SHN_LORESERVE;
            if ((!defined && section != ElfFile.SHN_ABS) || type == ElfFile.STT_SECTION) continue;
            String name = exe.symbolName(i);
            long other = byName.get(name);
            if (other == SymbolIndex.NONE) byName.put(name, i);
            else if (other < AMBIGUOUS && exe.symbolValue((int) other) != exe.symbolValue(i)) byName.put(name, AMBIGUOUS + i);
            if (exe.symbolBinding(i) != ElfFile.STB_LOCAL || file.isEmpty()) continue;
            String key = file + "|" + name;
            byFile.put(key, byFile.get(key) == SymbolIndex.NONE ? i : AMBIGUOUS + i);
        }
        threadLocalEnd = exe.threadLocalEnd();
        buildId = exe.buildId();
    }

    private String fileOf(int symbol) {
        int at = Arrays.binarySearch(files, 0, fileCount, symbol);
        return exe.symbolName(files[-at - 2]);
    }

    String buildId() {
        return buildId;
    }

    /** The symbol with exactly this name, in this source file when several units have one, or null. */
    ElfFile.Symbol find(String name, String source) {
        long s = byName.get(name);
        if (s >= AMBIGUOUS) s = byFile.get(source + "|" + name);
        if (s >= AMBIGUOUS) throw new ReloadRefusedException("the program has several variables or functions " + name + " of " + source);
        return s == SymbolIndex.NONE ? null : exe.symbol((int) s);
    }

    /** What a relocation against the symbol means: an address, or an offset from the thread pointer. */
    long value(ElfFile.Symbol s) {
        return s.type() == ElfFile.STT_TLS ? s.value() - threadLocalEnd : s.value();
    }
}
