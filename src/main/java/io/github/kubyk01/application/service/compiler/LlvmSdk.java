package io.github.kubyk01.application.service.compiler;

import io.github.kubyk01.domain.ir.TargetPlatform;

import java.io.ByteArrayInputStream;
import java.io.IOException;
import java.net.http.HttpClient;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.Path;
import java.nio.file.Paths;
import java.nio.file.StandardCopyOption;
import java.util.ArrayList;
import java.util.HexFormat;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Locale;
import java.util.Map;
import java.util.Set;
import java.util.TreeSet;
import java.util.regex.Matcher;
import java.util.regex.Pattern;
import java.util.stream.Stream;

/**
 * Static LLVM libraries for the target, linked into the binary so that it can recompile its own hot
 * functions. They must have the same major version as the clang that writes the embedded bitcode.
 */
record LlvmSdk(Path root, int major, Processor processor) {

    private static final String RELEASE = "bookworm";
    private static final String DEBIAN = "https://deb.debian.org/debian/";
    private static final String LLVM = "https://apt.llvm.org/" + RELEASE + "/";
    private static final List<String> DEBIAN_PACKAGES = List.of("libstdc++-12-dev", "zlib1g-dev", "libzstd-dev");
    private static final Pattern CLANG_VERSION = Pattern.compile("clang version (\\d+)\\.");
    private static final List<String> TARGETS = List.of("X86", "AMDGPU", "AArch64", "RISCV", "Hexagon", "ARM", "PowerPC", "SPIRV",
        "Mips", "WebAssembly", "NVPTX", "BPF", "SystemZ", "LoongArch", "AVR", "Lanai", "MSP430", "Sparc", "VE", "XCore", "CSKY", "M68k", "Xtensa");
    private static final Pattern UNUSED_LIBRARY = Pattern.compile(".*/libLLVM(" + "ARC|DirectX|BOLT|Exegesis|ObjectYAML|DebugInfoPDB|DebugInfoLogicalView|DebugInfoGSYM|TableGen|DWP|"
        + "Interpreter|MCA|XRay|Coverage|FuzzMutate|WindowsManifest|DlltoolDriver|LibDriver|OptDriver|Diff|"
        + "DWARFLinker|Orc|JITLink|MCJIT|RuntimeDyld|ExecutionEngine)[^/]*\\.a");

    /** What Debian and LLVM call a processor. {@code debian}: null where nobody builds a static LLVM. */
    record Processor(String debian, String libraries, String gcc, String llvm) {

        static Processor of(TargetPlatform target) {
            String triple = target.triple().toLowerCase(Locale.ROOT), name = triple.substring(0, triple.indexOf('-'));
            boolean linux = triple.contains("-linux");
            return switch (name) {
                case "x86_64", "amd64" -> debian(linux, "amd64", "x86_64-linux-gnu", "x86_64-linux-gnu", "X86");
                case "aarch64", "arm64" -> debian(linux, "arm64", "aarch64-linux-gnu", "aarch64-linux-gnu", "AArch64");
                case "s390x" -> debian(linux, "s390x", "s390x-linux-gnu", "s390x-linux-gnu", "SystemZ");
                case "i386", "i486", "i586", "i686" -> debian(false, null, null, null, "X86");
                case "riscv64" -> debian(false, null, null, null, "RISCV");
                case "powerpc64", "powerpc64le" -> debian(false, null, null, null, "PowerPC");
                default -> debian(false, null, null, null, "ARM");
            };
        }

        private static Processor debian(boolean ready, String debian, String libraries, String gcc, String llvm) {
            return new Processor(ready ? debian : null, libraries, gcc, llvm);
        }

        boolean keeps(String library) {
            String name = library.substring(library.lastIndexOf('/') + 1);
            if (UNUSED_LIBRARY.matcher("/" + library).matches()) return false;
            return TARGETS.stream().noneMatch(t -> !t.equals(llvm) && name.startsWith("libLLVM" + t));
        }
    }

    static boolean hasStatic(TargetPlatform target) {
        return Processor.of(target).debian() != null;
    }

    static LlvmSdk ensure(String compiler, TargetPlatform target) throws IOException, InterruptedException {
        int major = clangMajor(compiler);
        Processor processor = Processor.of(target);
        // The headers are the same for all.
        String architecture = processor.debian() == null ? "amd64" : processor.debian();
        Processor packages = processor.debian() == null ? new Processor("amd64", null, null, "X86") : processor;
        Path root = Paths.get(System.getProperty("user.home"), ".jnative", "llvm", major + "-" + RELEASE + "-" + architecture);
        LlvmSdk sdk = new LlvmSdk(root, major, processor);
        if (Files.exists(root.resolve(".complete"))) return sdk;

        System.out.println("Downloading static LLVM " + major + " for the built-in JIT to " + root + " ...");
        HttpClient http = HttpClient.newBuilder().followRedirects(HttpClient.Redirect.NORMAL).build();
        String dev = "llvm-" + major + "-dev";
        String[] llvm = findLlvm(http, major, dev, architecture);
        Map<String, String[]> debian = LinuxSysroot.findPackages(http,
            DEBIAN + "dists/" + RELEASE + "/main/binary-" + architecture + "/Packages.xz", DEBIAN_PACKAGES::contains);

        Files.createDirectories(root.getParent());
        Path tmp = Files.createTempDirectory(root.getParent(), root.getFileName() + ".tmp");
        Map<Path, String> symlinks = new LinkedHashMap<>();
        System.out.println("  " + dev);
        LinuxSysroot.extractDeb(LinuxSysroot.downloadDeb(http, LLVM, llvm), tmp, symlinks, p -> keep(p, packages));
        for (int i = 0; i < DEBIAN_PACKAGES.size(); i++) {
            String name = DEBIAN_PACKAGES.get(i);
            String[] info = debian.get(name);
            if (info == null) throw new IOException("Package '" + name + "' not found in Debian " + RELEASE);
            System.out.println("  " + name);
            LinuxSysroot.extractDeb(LinuxSysroot.downloadDeb(http, DEBIAN, info), tmp, symlinks, p -> keep(p, packages));
        }
        LinuxSysroot.publish(tmp, root, RELEASE + " LLVM " + major);
        return sdk;
    }

    // apt.llvm.org deletes old builds, so the file name always comes from the current index.
    private static String[] findLlvm(HttpClient http, int major, String dev, String architecture)
        throws IOException, InterruptedException {
        IOException missing = null;
        for (String suite : new String[]{"llvm-toolchain-" + RELEASE + "-" + major, "llvm-toolchain-" + RELEASE}) {
            try {
                String[] info = LinuxSysroot.findPackages(http,
                    LLVM + "dists/" + suite + "/main/binary-" + architecture + "/Packages.gz", dev::equals).get(dev);
                if (info != null) return info;
            } catch (IOException e) {
                missing = e;
            }
        }
        throw new IOException("No package '" + dev + "' on " + LLVM, missing);
    }

    private static boolean keep(String path, Processor processor) {
        if (path.startsWith("usr/share/") || path.endsWith(".so") || path.contains("/cmake/")) return false;
        if (path.endsWith(".a")) return processor.keeps(path);
        return path.startsWith("usr/include/");
    }

    private static int clangMajor(String compiler) throws IOException, InterruptedException {
        Process process = new ProcessBuilder(compiler, "--version").redirectErrorStream(true).start();
        String version = new String(process.getInputStream().readAllBytes(), StandardCharsets.UTF_8);
        process.waitFor();
        Matcher m = CLANG_VERSION.matcher(version);
        if (!m.find()) throw new IOException("Cannot read the clang version of " + compiler);
        return Integer.parseInt(m.group(1));
    }

    /** Compile the JIT against the LLVM C API, or reuse the cached object. */
    Path compileShim(String compiler, Path source, TargetPlatform target, String sysroot, Compiler.MsvcToolchain msvc)
        throws IOException, InterruptedException {
        Path usr = root.resolve("usr");
        List<String> command = new ArrayList<>(List.of(compiler, "-c", "-x", "c", "-std=c11", "-O2", "--target=" + target.triple(),
            "-fvisibility=hidden", "-fno-omit-frame-pointer", "-ffunction-sections"));
        if (sysroot != null) command.add("--sysroot=" + sysroot);
        if (msvc != null) command.addAll(List.of("-Xmicrosoft-visualc-tools-root", msvc.vcToolsRoot(),
            "-Xmicrosoft-windows-sdk-root", msvc.windowsSdkRoot(), "-D_CRT_SECURE_NO_WARNINGS", "-D_WIN32_WINNT=0x0A00"));
        writeInterface(source, target);
        for (String dir : List.of("llvm-" + major, "llvm-c-" + major, "")) {
            command.addAll(List.of("-isystem", usr.resolve("include").resolve(dir).toString()));
        }
        command.addAll(List.of("-D_GNU_SOURCE", "-D__STDC_LIMIT_MACROS", "-D__STDC_CONSTANT_MACROS",
            "-D__STDC_FORMAT_MACROS"));
        StringBuilder text = new StringBuilder(String.join("\0", command));
        for (String name : List.of("llvm.c", "llvm_bridge.c", "llvm.h", "llvm_api.h", "inflate.c")) {
            text.append('\0').append(Files.readString(source.resolveSibling(name)));
        }
        byte[] key = LinuxSysroot.sha256(text.toString().getBytes(StandardCharsets.UTF_8));
        Path object = root.resolve("shim").resolve(HexFormat.of().formatHex(key, 0, 12) + ".o");
        if (Files.isRegularFile(object)) return object;

        Files.createDirectories(object.getParent());
        Path tmp = Files.createTempFile(object.getParent(), "shim", ".o");
        command.addAll(List.of(source.toString(), "-o", tmp.toString()));
        int exit = new ProcessBuilder(command).inheritIO().start().waitFor();
        if (exit != 0) {
            Files.deleteIfExists(tmp);
            throw new IOException("Compilation of the JIT failed with exit code " + exit);
        }
        Files.move(tmp, object, StandardCopyOption.REPLACE_EXISTING);
        return object;
    }

    private static final Pattern LLVM_CALL = Pattern.compile("\\bLLVM[A-Z]\\w*(?=\\s*\\()");

    /** Where no static LLVM exists, the JIT looks up its functions in the library of the machine when it starts. */
    private void writeInterface(Path source, TargetPlatform target) throws IOException {
        Path header = source.resolveSibling("llvm_api.h");
        String start = "#define TRIPLE \"" + target.triple() + "\"\n#define INITIALIZE(part) LLVMInitialize" + processor.llvm() + "##part()\n";
        if (isStatic()) {
            Files.writeString(header, start);
            return;
        }
        Set<String> names = new TreeSet<>();
        for (String part : List.of("TargetInfo", "Target", "TargetMC", "AsmPrinter", "AsmParser")) {
            names.add("LLVMInitialize" + processor.llvm() + part);
        }
        for (String file : List.of("llvm.c", "llvm_bridge.c")) {
            LLVM_CALL.matcher(Files.readString(source.resolveSibling(file))).results().forEach(m -> names.add(m.group()));
        }
        StringBuilder declarations = new StringBuilder();
        StringBuilder table = new StringBuilder("static const struct { const char *name; void **to; } llvm_functions[] = {\n");
        for (String name : names) {
            declarations.append("static __typeof__(").append(name).append(") *at_").append(name).append(";\n");
            table.append("    {\"").append(name).append("\", (void **)&at_").append(name).append("},\n");
        }
        table.append("};\n");
        for (String name : names) table.append("#define ").append(name).append(" at_").append(name).append('\n');
        Files.writeString(header, start + "#define JN_LLVM_LIBRARY\n" + declarations + table);
    }

    /** The program contains LLVM. Otherwise the JIT looks for a library when it starts. */
    boolean isStatic() {
        return processor.debian() != null;
    }

    /** The libraries refer to each other in cycles, so they form one group. */
    List<String> linkerArguments() throws IOException {
        if (!isStatic()) return List.of();
        List<String> arguments = new ArrayList<>(List.of("-Wl,--exclude-libs=ALL", "-Wl,--start-group"));
        Path lib = root.resolve("usr/lib");
        try (Stream<Path> files = Files.list(lib.resolve("llvm-" + major + "/lib"))) {
            files.filter(f -> f.toString().endsWith(".a")).sorted().map(Path::toString).forEach(arguments::add);
        }
        arguments.add("-Wl,--end-group");
        arguments.add(lib.resolve("gcc/" + processor.gcc() + "/12/libstdc++.a").toString());
        arguments.add(lib.resolve(processor.libraries() + "/libz.a").toString());
        arguments.add(lib.resolve(processor.libraries() + "/libzstd.a").toString());
        return arguments;
    }
}
