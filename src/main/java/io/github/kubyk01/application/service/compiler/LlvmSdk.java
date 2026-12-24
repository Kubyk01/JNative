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
import java.util.Map;
import java.util.regex.Matcher;
import java.util.regex.Pattern;
import java.util.stream.Stream;

/**
 * Static LLVM libraries for the target, linked into the binary so that it can recompile its own hot
 * functions. They must have the same major version as the clang that writes the embedded bitcode.
 */
record LlvmSdk(Path root, int major) {

    private static final String RELEASE = "bookworm";
    private static final String DEBIAN = "https://deb.debian.org/debian/";
    private static final String LLVM = "https://apt.llvm.org/" + RELEASE + "/";
    private static final List<String> DEBIAN_PACKAGES = List.of("libstdc++-12-dev", "zlib1g-dev", "libzstd-dev");
    private static final Pattern CLANG_VERSION = Pattern.compile("clang version (\\d+)\\.");
    private static final Pattern UNUSED_LIBRARY = Pattern.compile(".*/libLLVM(AMDGPU|AArch64|RISCV|Hexagon|ARM|"
        + "PowerPC|SPIRV|Mips|WebAssembly|NVPTX|BPF|SystemZ|LoongArch|AVR|Lanai|MSP430|Sparc|VE|XCore|CSKY|M68k|"
        + "Xtensa|ARC|DirectX|BOLT|Exegesis|ObjectYAML|DebugInfoPDB|DebugInfoLogicalView|DebugInfoGSYM|TableGen|DWP|"
        + "Interpreter|MCA|XRay|Coverage|FuzzMutate|WindowsManifest|DlltoolDriver|LibDriver|OptDriver|Diff|"
        + "DWARFLinker|Orc|JITLink|MCJIT|RuntimeDyld|ExecutionEngine)[^/]*\\.a");

    static LlvmSdk ensure(String compiler) throws IOException, InterruptedException {
        int major = clangMajor(compiler);
        Path root = Paths.get(System.getProperty("user.home"), ".jnative", "llvm", major + "-" + RELEASE + "-amd64");
        LlvmSdk sdk = new LlvmSdk(root, major);
        if (Files.exists(root.resolve(".complete"))) return sdk;

        System.out.println("Downloading static LLVM " + major + " for the built-in JIT to " + root + " ...");
        HttpClient http = HttpClient.newBuilder().followRedirects(HttpClient.Redirect.NORMAL).build();
        String dev = "llvm-" + major + "-dev";
        String[] llvm = findLlvm(http, major, dev);
        Map<String, String[]> debian = LinuxSysroot.findPackages(http,
            DEBIAN + "dists/" + RELEASE + "/main/binary-amd64/Packages.xz", DEBIAN_PACKAGES::contains);

        Files.createDirectories(root.getParent());
        Path tmp = Files.createTempDirectory(root.getParent(), root.getFileName() + ".tmp");
        Map<Path, String> symlinks = new LinkedHashMap<>();
        System.out.println("  " + dev);
        LinuxSysroot.extractDeb(LinuxSysroot.downloadDeb(http, LLVM, llvm), tmp, symlinks, LlvmSdk::keep);
        for (int i = 0; i < DEBIAN_PACKAGES.size(); i++) {
            String name = DEBIAN_PACKAGES.get(i);
            String[] info = debian.get(name);
            if (info == null) throw new IOException("Package '" + name + "' not found in Debian " + RELEASE);
            System.out.println("  " + name);
            LinuxSysroot.extractDeb(LinuxSysroot.downloadDeb(http, DEBIAN, info), tmp, symlinks, LlvmSdk::keep);
        }
        LinuxSysroot.publish(tmp, root, RELEASE + " LLVM " + major);
        return sdk;
    }

    // apt.llvm.org deletes old builds, so the file name always comes from the current index.
    private static String[] findLlvm(HttpClient http, int major, String dev) throws IOException, InterruptedException {
        IOException missing = null;
        for (String suite : new String[]{"llvm-toolchain-" + RELEASE + "-" + major, "llvm-toolchain-" + RELEASE}) {
            try {
                String[] info = LinuxSysroot.findPackages(http,
                    LLVM + "dists/" + suite + "/main/binary-amd64/Packages.gz", dev::equals).get(dev);
                if (info != null) return info;
            } catch (IOException e) {
                missing = e;
            }
        }
        throw new IOException("No package '" + dev + "' on " + LLVM, missing);
    }

    private static boolean keep(String path) {
        if (path.startsWith("usr/share/") || path.endsWith(".so") || path.contains("/cmake/")) return false;
        if (path.endsWith(".a")) return !UNUSED_LIBRARY.matcher("/" + path).matches();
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

    /** Compiles the C++ side of the JIT, or reuses the object of an earlier build. */
    Path compileShim(String compiler, Path source, TargetPlatform target, String sysroot)
        throws IOException, InterruptedException {
        Path usr = root.resolve("usr");
        List<String> command = new ArrayList<>(List.of(compiler, "-c", "-x", "c++", "-std=c++17", "-O2",
            "--target=" + target.triple(), "-fno-exceptions", "-fno-rtti", "-fvisibility=hidden",
            "-fno-omit-frame-pointer", "-ffunction-sections", "-nostdinc++"));
        if (sysroot != null) command.add("--sysroot=" + sysroot);
        for (String dir : List.of("c++/12", "x86_64-linux-gnu/c++/12", "llvm-" + major, "llvm-c-" + major, "")) {
            command.addAll(List.of("-isystem", usr.resolve("include").resolve(dir).toString()));
        }
        command.addAll(List.of("-D_GNU_SOURCE", "-D__STDC_LIMIT_MACROS", "-D__STDC_CONSTANT_MACROS",
            "-D__STDC_FORMAT_MACROS"));
        byte[] key = LinuxSysroot.sha256((String.join("\0", command) + "\0"
            + Files.readString(source) + Files.readString(source.resolveSibling("llvm.h"))).getBytes(StandardCharsets.UTF_8));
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

    /** The libraries refer to each other in cycles, so they form one group. */
    List<String> linkerArguments() throws IOException {
        List<String> arguments = new ArrayList<>(List.of("-Wl,--exclude-libs=ALL", "-Wl,--start-group"));
        Path lib = root.resolve("usr/lib");
        try (Stream<Path> files = Files.list(lib.resolve("llvm-" + major + "/lib"))) {
            files.filter(f -> f.toString().endsWith(".a")).sorted().map(Path::toString).forEach(arguments::add);
        }
        arguments.add("-Wl,--end-group");
        arguments.add(lib.resolve("gcc/x86_64-linux-gnu/12/libstdc++.a").toString());
        arguments.add(lib.resolve("x86_64-linux-gnu/libz.a").toString());
        arguments.add(lib.resolve("x86_64-linux-gnu/libzstd.a").toString());
        return arguments;
    }
}
