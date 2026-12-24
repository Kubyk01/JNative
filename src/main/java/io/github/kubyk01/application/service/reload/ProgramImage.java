package io.github.kubyk01.application.service.reload;

import java.util.HashMap;
import java.util.Map;

/** Fixed addresses of the running program, from the symbol table of its file. */
final class ProgramImage {

    private static final ElfFile.Symbol AMBIGUOUS = new ElfFile.Symbol(-1, "", 0, 0, 0, 0, 0, "");

    private final Map<String, ElfFile.Symbol> byName;
    private final Map<String, ElfFile.Symbol> byFile = new HashMap<>();
    private final long threadLocalEnd;
    private final String buildId;

    ProgramImage(ElfFile exe) {
        byName = new HashMap<>(exe.symbols().size() * 2);
        for (ElfFile.Symbol s : exe.symbols()) {
            boolean absolute = s.section() == ElfFile.SHN_ABS;
            if ((!s.defined() && !absolute) || s.type() == ElfFile.STT_FILE || s.type() == ElfFile.STT_SECTION) continue;
            byName.merge(s.name(), s, (a, b) -> a.value() == b.value() ? a : AMBIGUOUS);
            if (s.local() && !s.file().isEmpty()) byFile.merge(s.file() + "|" + s.name(), s, (a, b) -> AMBIGUOUS);
        }
        threadLocalEnd = exe.threadLocalEnd();
        buildId = exe.buildId();
    }

    String buildId() {
        return buildId;
    }

    /** The symbol with exactly this name, in this source file when several units have one, or null. */
    ElfFile.Symbol find(String name, String source) {
        ElfFile.Symbol s = byName.get(name);
        if (s != AMBIGUOUS) return s;
        s = byFile.get(source + "|" + name);
        if (s == AMBIGUOUS) throw new ReloadRefusedException("the program has several variables or functions " + name + " of " + source);
        return s;
    }

    /** What a relocation against the symbol means: an address, or an offset from the thread pointer. */
    long value(ElfFile.Symbol s) {
        return s.type() == ElfFile.STT_TLS ? s.value() - threadLocalEnd : s.value();
    }
}
