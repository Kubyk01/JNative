package io.github.kubyk01.application.service.compiler;

import io.github.kubyk01.application.service.codegen.llvm.JNativeLayout;
import io.github.kubyk01.domain.ir.TargetPlatform;
import io.github.kubyk01.util.LlvmUtil;
import reactor.core.scheduler.Scheduler;
import reactor.core.scheduler.Schedulers;

import java.io.BufferedOutputStream;
import java.io.BufferedReader;
import java.io.ByteArrayOutputStream;
import java.io.IOException;
import java.io.OutputStream;
import java.io.UncheckedIOException;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.Path;
import java.util.ArrayList;
import java.util.List;
import java.util.zip.Deflater;
import java.util.zip.DeflaterOutputStream;

/**
 * Packs the bitcode of every unit into one image for the built-in JIT: a header, a unit table, a
 * function index sorted by name hash and the deflated units. Offsets are relative to the header.
 */
final class BitcodeEmbedder {

    private static final int HEADER_SIZE = 32;
    private static final int UNIT_SIZE = 24;
    private static final int FUNCTION_SIZE = 16;

    /** {@code ir} is the LLVM text the object was compiled from, or null for a C source. */
    record Unit(Path object, Path ir) {}

    private record Function(long hash, int size) {}

    private record Packed(byte[] data, int rawSize, List<Function> functions) {}

    private record Entry(long hash, int unit, int size) {}

    private BitcodeEmbedder() {}

    static Path embed(List<Unit> units, Path output, TargetPlatform target, int cores) throws IOException {
        Scheduler scheduler = Schedulers.newParallel("jnative-bitcode", Math.clamp(cores, 1, Math.max(1, units.size())));
        List<Packed> packed;
        try {
            packed = LlvmUtil.parallelMapOrdered(units, scheduler, BitcodeEmbedder::pack);
        } catch (RuntimeException e) {
            for (Throwable t = e; t != null; t = t.getCause()) {
                if (t instanceof UncheckedIOException u) throw u.getCause();
            }
            throw e;
        } finally {
            scheduler.dispose();
        }

        List<Entry> index = new ArrayList<>();
        for (int unit = 0; unit < packed.size(); unit++) {
            List<Function> functions = packed.get(unit).functions();
            if (functions == null) continue;
            for (int i = 0; i < functions.size(); i++) {
                index.add(new Entry(functions.get(i).hash(), unit, functions.get(i).size()));
            }
        }
        index.sort((a, b) -> a.hash() != b.hash() ? Long.compareUnsigned(a.hash(), b.hash())
            : Integer.compare(a.unit(), b.unit()));

        ByteBuffer head = ByteBuffer.allocate(HEADER_SIZE + packed.size() * UNIT_SIZE + index.size() * FUNCTION_SIZE)
            .order(target.isBigEndian() ? ByteOrder.BIG_ENDIAN : ByteOrder.LITTLE_ENDIAN);
        head.putInt(JNativeLayout.get("JN_BITCODE_MAGIC")).putInt(JNativeLayout.get("JN_BITCODE_VERSION"));
        head.putInt(packed.size()).putInt(index.size());
        head.putLong(HEADER_SIZE).putLong(HEADER_SIZE + (long) packed.size() * UNIT_SIZE);
        long offset = head.capacity();
        for (int i = 0; i < packed.size(); i++) {
            Packed unit = packed.get(i);
            head.putLong(offset).putInt(unit.data().length).putInt(unit.rawSize());
            head.putInt(unit.functions() == null ? 0 : 1).putInt(0);
            offset += unit.data().length;
        }
        for (int i = 0; i < index.size(); i++) {
            Entry e = index.get(i);
            head.putLong(e.hash()).putInt(e.unit()).putInt(e.size());
        }

        Path data = output.resolve("jnative_bitcode.bin");
        try (OutputStream out = new BufferedOutputStream(Files.newOutputStream(data))) {
            out.write(head.array());
            for (int i = 0; i < packed.size(); i++) out.write(packed.get(i).data());
        }
        Path assembly = output.resolve("jnative_bitcode.s");
        // 32-bit Windows has longer names, and its linker wants to know that the file has no handlers for exceptions.
        boolean old = target.isWindows() && target.arch().equals("i686");
        String name = old ? "_jnative_bitcode" : "jnative_bitcode";
        String content = (old ? ".globl @feat.00\n@feat.00 = 1\n" : "") + ".balign 16\n.globl " + name + "\n" + name + ":\n.incbin \""
            + data.toAbsolutePath().toString().replace('\\', '/') + "\"\n";
        // The largest part comes last ("$z"), so that everything else stays close together.
        Files.writeString(assembly, target.isWindows() ? ".section .rdata$zjnative_bitcode,\"dr\"\n" + content
            : ".section .rodata.jnative_bitcode,\"a\"\n.hidden jnative_bitcode\n" + content + ".section .note.GNU-stack,\"\"\n");
        System.out.println("Embedding bitcode of " + units.size() + " unit(s) with " + index.size()
            + " function(s) for the JIT, " + offset + " bytes");
        return assembly;
    }

    private static Packed pack(Unit unit) {
        try {
            byte[] raw = Files.readAllBytes(unit.object());
            ByteArrayOutputStream out = new ByteArrayOutputStream(raw.length / 3);
            Deflater deflater = new Deflater(6);
            try (DeflaterOutputStream deflated = new DeflaterOutputStream(out, deflater, 1 << 16)) {
                deflated.write(raw);
            } finally {
                deflater.end();
            }
            return new Packed(out.toByteArray(), raw.length, unit.ir() == null ? null : functions(unit.ir()));
        } catch (IOException e) {
            throw new UncheckedIOException(e);
        }
    }

    /** Weak definitions are stand-ins for the C runtime and may lose against the real function. */
    private static List<Function> functions(Path ir) throws IOException {
        List<Function> functions = new ArrayList<>();
        try (BufferedReader reader = Files.newBufferedReader(ir, StandardCharsets.UTF_8)) {
            String name = null;
            int size = 0;
            for (String line = reader.readLine(); line != null; line = reader.readLine()) {
                if (name != null) {
                    if (line.startsWith("}")) {
                        functions.add(new Function(hash(name), size));
                        name = null;
                    } else if (line.startsWith("  ")) {
                        size++;
                    }
                } else if (line.startsWith("define ") && !line.startsWith("define weak ")) {
                    int at = line.indexOf('@') + 1;
                    int end = line.indexOf('(', at);
                    if (at == 0 || end < 0 || line.endsWith("}")) continue;
                    name = line.substring(at, end);
                    if (name.startsWith("\"")) name = name.substring(1, name.length() - 1);
                    size = 0;
                }
            }
        }
        return functions;
    }

    /** FNV-1a, the same as jn_name_hash in the runtime. */
    private static long hash(String name) {
        long h = 0xcbf29ce484222325L;
        for (byte b : name.getBytes(StandardCharsets.UTF_8)) h = (h ^ (b & 0xff)) * 0x100000001b3L;
        return h;
    }
}
