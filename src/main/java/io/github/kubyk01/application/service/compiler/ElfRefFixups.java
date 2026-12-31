package io.github.kubyk01.application.service.compiler;

import io.github.kubyk01.application.service.codegen.llvm.JNativeLayout;

import java.io.IOException;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.nio.MappedByteBuffer;
import java.nio.channels.FileChannel;
import java.nio.charset.StandardCharsets;
import java.nio.file.Path;
import java.nio.file.StandardOpenOption;
import java.util.ArrayList;
import java.util.List;

final class ElfRefFixups {

    private static final int ELF_MAGIC = 0x464C457F;
    private static final int ET_EXEC = 2;
    private static final int PT_LOAD = 1;
    private static final int SHT_SYMTAB = 2;
    private static final int SHT_DYNSYM = 11;
    private static final int SYM_SIZE = 24;
    private static final int FIXUP_SIZE = 16;
    private static final String TABLE = "__jnative_ref_fixups";
    private static final String COUNT = "__jnative_ref_fixups_count";

    private record Segment(long vaddr, long offset, long fileSize) {}

    private ElfRefFixups() {}

    static void prepatch(Path exe) throws IOException {
        try (FileChannel ch = FileChannel.open(exe, StandardOpenOption.READ, StandardOpenOption.WRITE)) {
            ByteBuffer eh = read(ch, 0, 64);
            ByteOrder order = eh.get(5) == 2 ? ByteOrder.BIG_ENDIAN : ByteOrder.LITTLE_ENDIAN;
            if (eh.getInt(0) != ELF_MAGIC || eh.get(4) != 2 || eh.order(order).getShort(16) != ET_EXEC) return;
            long phoff = eh.getLong(32);
            long shoff = eh.getLong(40);
            int phentsize = eh.getShort(54) & 0xffff;
            int phnum = eh.getShort(56) & 0xffff;
            int shentsize = eh.getShort(58) & 0xffff;
            int shnum = eh.getShort(60) & 0xffff;
            if (phnum == 0 || shnum == 0) return;
            List<Segment> loads = new ArrayList<>();
            ByteBuffer ph = read(ch, phoff, phentsize * phnum).order(order);
            for (int i = 0; i < phnum; i++) {
                int b = i * phentsize;
                if (ph.getInt(b) == PT_LOAD) loads.add(new Segment(ph.getLong(b + 16), ph.getLong(b + 8), ph.getLong(b + 32)));
            }
            ByteBuffer sh = read(ch, shoff, shentsize * shnum).order(order);
            long[] table = null;
            long[] count = null;
            for (int type : new int[]{SHT_DYNSYM, SHT_SYMTAB}) {
                for (int i = 0; i < shnum && (table == null || count == null); i++) {
                    int b = i * shentsize;
                    if (sh.getInt(b + 4) != type) continue;
                    int link = sh.getInt(b + 40);
                    if (link <= 0 || link >= shnum) continue;
                    int lb = link * shentsize;
                    long[][] found = findSymbols(ch, order, sh.getLong(b + 24), sh.getLong(b + 32),
                        sh.getLong(lb + 24), sh.getLong(lb + 32));
                    if (table == null) table = found[0];
                    if (count == null) count = found[1];
                }
                if (table != null && count != null) break;
            }
            if (table == null || count == null) return;
            long tableOffset = fileOffset(loads, table[0], table[1]);
            long countOffset = fileOffset(loads, count[0], Long.BYTES);
            if (tableOffset < 0 || countOffset < 0) return;
            long n = read(ch, countOffset, Long.BYTES).order(order).getLong(0);
            if (n <= 0 || n > table[1] / FIXUP_SIZE || n * FIXUP_SIZE > Integer.MAX_VALUE) return;
            ByteBuffer fixups = read(ch, tableOffset, (int) (n * FIXUP_SIZE)).order(order);
            MappedByteBuffer[] mapped = new MappedByteBuffer[loads.size()];
            int shift = JNativeLayout.JN_REF_SHIFT;
            int kept = 0;
            for (int i = 0; i < n; i++) {
                long slot = fixups.getLong(i * FIXUP_SIZE);
                long target = fixups.getLong(i * FIXUP_SIZE + 8);
                int seg = segmentOf(loads, slot, Integer.BYTES);
                if (seg >= 0 && loads.get(seg).fileSize() <= Integer.MAX_VALUE) {
                    if (mapped[seg] == null) {
                        Segment s = loads.get(seg);
                        mapped[seg] = ch.map(FileChannel.MapMode.READ_WRITE, s.offset(), s.fileSize());
                        mapped[seg].order(order);
                    }
                    mapped[seg].putInt((int) (slot - loads.get(seg).vaddr()), (int) (target >>> shift));
                    continue;
                }
                fixups.putLong(kept * FIXUP_SIZE, slot);
                fixups.putLong(kept * FIXUP_SIZE + 8, target);
                kept++;
            }
            for (MappedByteBuffer m : mapped) {
                if (m != null) m.force();
            }
            if (kept > 0) write(ch, tableOffset, fixups.position(0).limit(kept * FIXUP_SIZE));
            ByteBuffer newCount = ByteBuffer.allocate(Long.BYTES).order(order).putLong(0, kept);
            write(ch, countOffset, newCount);
            ch.force(false);
            System.out.println("Prepatched " + (n - kept) + " compressed reference fixup(s), "
                + kept + " left for startup");
        }
    }

    private static long[][] findSymbols(FileChannel ch, ByteOrder order,
                                        long symOffset, long symSize, long strOffset, long strSize)
            throws IOException {
        long[][] out = new long[2][];
        if (symSize <= 0 || symSize > Integer.MAX_VALUE || strSize <= 0 || strSize > Integer.MAX_VALUE) return out;
        ByteBuffer syms = ch.map(FileChannel.MapMode.READ_ONLY, symOffset, symSize).order(order);
        ByteBuffer strs = ch.map(FileChannel.MapMode.READ_ONLY, strOffset, strSize);
        byte[] table = TABLE.getBytes(StandardCharsets.US_ASCII);
        byte[] count = COUNT.getBytes(StandardCharsets.US_ASCII);
        for (int e = 0; e + SYM_SIZE <= symSize; e += SYM_SIZE) {
            if (syms.getShort(e + 6) == 0) continue;
            int name = syms.getInt(e);
            long[] value = {syms.getLong(e + 8), syms.getLong(e + 16)};
            if (out[0] == null && nameIs(strs, name, table)) out[0] = value;
            else if (out[1] == null && nameIs(strs, name, count)) out[1] = value;
            if (out[0] != null && out[1] != null) break;
        }
        return out;
    }

    private static boolean nameIs(ByteBuffer strs, int at, byte[] name) {
        if (at < 0 || at + name.length >= strs.limit()) return false;
        for (int i = 0; i < name.length; i++) {
            if (strs.get(at + i) != name[i]) return false;
        }
        return strs.get(at + name.length) == 0;
    }

    private static int segmentOf(List<Segment> loads, long vaddr, long size) {
        for (int i = 0; i < loads.size(); i++) {
            Segment s = loads.get(i);
            if (vaddr >= s.vaddr() && vaddr + size <= s.vaddr() + s.fileSize()) return i;
        }
        return -1;
    }

    private static long fileOffset(List<Segment> loads, long vaddr, long size) {
        int seg = segmentOf(loads, vaddr, size);
        return seg < 0 ? -1 : loads.get(seg).offset() + (vaddr - loads.get(seg).vaddr());
    }

    private static ByteBuffer read(FileChannel ch, long offset, int size) throws IOException {
        ByteBuffer buf = ByteBuffer.allocate(size).order(ByteOrder.LITTLE_ENDIAN);
        while (buf.hasRemaining()) {
            if (ch.read(buf, offset + buf.position()) < 0) throw new IOException("Unexpected end of ELF file");
        }
        return buf.clear();
    }

    private static void write(FileChannel ch, long offset, ByteBuffer buf) throws IOException {
        long at = offset;
        while (buf.hasRemaining()) at += ch.write(buf, at);
    }
}
