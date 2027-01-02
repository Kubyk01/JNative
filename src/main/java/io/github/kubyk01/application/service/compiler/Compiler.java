package io.github.kubyk01.application.service.compiler;

import io.github.kubyk01.application.service.analyzer.dependencyresolver.DependencyResolver;
import io.github.kubyk01.application.service.reload.ReloadRefusedException;
import io.github.kubyk01.application.service.reload.Snapshot;
import io.github.kubyk01.application.service.codegen.llvm.HotCode;
import io.github.kubyk01.application.service.codegen.llvm.LlvmRuntime;
import io.github.kubyk01.application.service.codegen.llvm.ReceiverProfile;
import io.github.kubyk01.domain.analyzer.dependencyresolver.ClassNode;
import io.github.kubyk01.domain.analyzer.dependencyresolver.MethodNode;
import io.github.kubyk01.domain.ir.Module;
import io.github.kubyk01.domain.ir.TargetPlatform;
import io.github.kubyk01.port.secondary.CompilerPort;
import io.github.kubyk01.util.LlvmUtil;
import lombok.extern.slf4j.Slf4j;
import reactor.core.scheduler.Scheduler;
import reactor.core.scheduler.Schedulers;

import java.io.BufferedReader;
import java.io.File;
import java.io.IOException;
import java.io.InputStream;
import java.io.InputStreamReader;
import java.io.UncheckedIOException;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.LinkOption;
import java.nio.file.Path;
import java.nio.file.Paths;
import java.nio.file.StandardCopyOption;
import java.security.MessageDigest;
import java.security.NoSuchAlgorithmException;
import java.util.*;
import java.util.concurrent.*;
import java.util.concurrent.atomic.AtomicInteger;
import java.util.jar.JarEntry;
import java.util.jar.JarFile;
import java.util.regex.Matcher;
import java.util.regex.Pattern;
import java.util.stream.Collectors;

@Slf4j
public class Compiler implements CompilerPort {

    private static final String RUNTIME_SOURCE_RESOURCE_PATH = "jnative_runtime.c";
    private static final String RUNTIME_HEADER_RESOURCE_PATH = "jnative_runtime.h";
    private static final String LAYOUT_HEADER_RESOURCE_PATH = "jnative_layout.h";
    private static final String BYTES_HEADER_RESOURCE_PATH = "jnative_bytes.h";
    private static final String RUNTIME_DIR_RESOURCE_PATH = "jnative_runtime";
    private static final String JIT_SHIM_RESOURCE_PATH = RUNTIME_DIR_RESOURCE_PATH + "/jit/llvm.c";
    private static final String JNI_BRIDGE_RESOURCE_PATH = "jnative_jni_bridge.c";
    private static final String EMBEDDED_RUNTIME_RESOURCE_PATH = "jnative_embedded_runtime.c";

    private static final String PORTABILITY_DIR = "jnative_portability/";
    private static final String PLATFORM_HEADER_RESOURCE_PATH = PORTABILITY_DIR + "jnative_platform.h";
    private static final String PLATFORM_SOURCE_RESOURCE_PATH = PORTABILITY_DIR + "jnative_platform.c";
    private static final String DLFCN_HEADER_RESOURCE_PATH = PORTABILITY_DIR + "jnative_dlfcn_win32.h";
    private static final String PORTABILITY_HEADER_RESOURCE_PATH =
        PORTABILITY_DIR + "jnative_portability.h";
    private static final String PORTABILITY_POSIX_SOURCE_RESOURCE_PATH =
        PORTABILITY_DIR + "jnative_portability_posix.c";
    private static final String PORTABILITY_WINDOWS_SOURCE_RESOURCE_PATH =
        PORTABILITY_DIR + "jnative_portability_windows.c";
    private static final String NATIVE_BASE_PATH = "jnative/";
    private static final String BUILD_ROOT_NAME = "jnative_build_";
    private static final String LTO_JOBS_PROPERTY = "jnative.ltoJobs";
    private static final String THIN_LTO_CACHE_DIR_PROPERTY = "jnative.thinLtoCacheDir";
    private static final String THIN_LTO_CACHE_POLICY_PROPERTY = "jnative.thinLtoCachePolicy";
    private static final String DEFAULT_THIN_LTO_CACHE_POLICY = "cache_size=25%";

    private static final int MIN_OPT_LEVEL = 0;
    private static final int MAX_OPT_LEVEL = 3;


    // Todo remove hard-coded ways
    private static final String[] MINGW_ROOT_CANDIDATES_POSIX = {
        "/usr/x86_64-w64-mingw32",
        "/usr/x86_64-w64-mingw32/sys-root/mingw",
        "/usr/aarch64-w64-mingw32",
        "/usr/aarch64-w64-mingw32/sys-root/mingw",
        "/usr/i686-w64-mingw32",
        "/usr/i686-w64-mingw32/sys-root/mingw",
        "/mingw64",
        "/mingw32",
    };

    private static final String[] MINGW_ROOT_CANDIDATES_WINDOWS = {
        "C:\\msys64\\mingw64",
        "C:\\msys64\\ucrt64",
        "C:\\msys64\\clang64",
        "C:\\msys64\\mingw32",
        "C:\\msys2\\mingw64",
        "C:\\msys2\\ucrt64",
        "C:\\msys2\\clang64",
        "C:\\mingw64",
        "C:\\mingw32",
        "C:\\tools\\mingw64",
        "C:\\tools\\msys64\\mingw64",
        "C:\\tools\\msys64\\ucrt64",
        "C:\\ProgramData\\chocolatey\\lib\\mingw\\tools\\install\\mingw64",
        "C:\\ProgramData\\chocolatey\\lib\\mingw\\tools\\install\\mingw32",
        "C:\\llvm-mingw",
        "C:\\Program Files\\llvm-mingw",
        "C:\\Program Files (x86)\\llvm-mingw",
    };

    private static final String[] GCC_RUNTIME_SEARCH_ROOTS = {
        "/usr/lib/gcc/x86_64-w64-mingw32",
        "/usr/lib/gcc/aarch64-w64-mingw32",
        "/usr/lib/gcc/i686-w64-mingw32",
        "/usr/x86_64-w64-mingw32/sys-root/mingw/lib/gcc/x86_64-w64-mingw32",
        "/usr/aarch64-w64-mingw32/sys-root/mingw/lib/gcc/aarch64-w64-mingw32",
        "/usr/i686-w64-mingw32/sys-root/mingw/lib/gcc/i686-w64-mingw32",
    };

    @Override
    public void compileAndLink(List<Path> llPaths,
                               Path exePath,
                               Set<String> usedClasses,
                               Module module,
                               DependencyResolver resolver,
                               int cores,
                               int optimizationLevel,
                               String ltoMode,
                               TargetPlatform targetPlatform,
                               Snapshot snapshot)
        throws IOException, InterruptedException {

        final int effectiveCores = (cores <= 0) ? 1 : cores;
        final int effectiveOptLevel = clampOptLevel(optimizationLevel);
        final TargetPlatform target = targetPlatform != null ? targetPlatform : TargetPlatform.detectFromBuildHost();
        final boolean gnuLinker = needsGnuLinker(target);
        final String ltoFlag = gnuLinker ? "-fno-lto" : resolveLtoFlag(ltoMode);
        validateProfileOptions(target);
        final boolean ltoEnabled = !"-fno-lto".equals(ltoFlag);
        final Integer ltoJobs = ltoEnabled ? configuredLtoJobs(System.getProperty(LTO_JOBS_PROPERTY)) : null;
        final boolean thinLtoEnabled = "-flto=thin".equals(ltoFlag);
        RuntimeImageEmbedder.validate(resolver.getRuntimeJavaHome());
        if (snapshot != null && (!(thinLtoEnabled || gnuLinker) || !HotCode.supports(target))) {
            throw new IllegalArgumentException("--snapshot needs ThinLTO, the JIT not switched off (-Djnative.jit), and glibc Linux, macOS or Windows MSVC");
        }

        try (BuildWorkspace workspace = BuildWorkspace.create(effectiveCores);
             RuntimeClasspath runtimeClasspath = RuntimeClasspath.create(
                 resolver.getInputPath(), resolver.getScannedJars(), workspace.path())) {
            Path tempDir = workspace.path();
            String compiler = detectCompiler(target);
            requireBackend(compiler, target);
            Path thinLtoCacheDir = snapshot != null ? snapshot.cache()
                : thinLtoEnabled ? resolveThinLtoCacheDir(compiler, target) : null;
            String thinLtoCachePolicy = snapshot != null ? KEEP_EVERYTHING
                : thinLtoEnabled ? resolveThinLtoCachePolicy() : null;

            MsvcToolchain msvcToolchain = null;
            String sysroot = null;

            if (target.isWindows()) {
                boolean isMsvc = target.triple().toLowerCase(Locale.ROOT)
                    .contains("-msvc");
                if (isMsvc) {
                    msvcToolchain = checkWindowsMsvcToolchain(target);
                } else {
                    sysroot = resolveWindowsSysroot(target);
                    System.out.println("MinGW-w64 sysroot: " + sysroot);
                    checkWindowsToolchain(target, compiler, sysroot);
                }
            } else {
                sysroot = resolveUnixSysroot(target);
                if (sysroot != null) System.out.println("Target sysroot: " + sysroot);
            }

            // ------------------------------------------------------------------
            // 1. Extract runtime, headers, JNI bridge.
            // ------------------------------------------------------------------
            RuntimeSources runtime = extractRuntime(tempDir, target);

            // ------------------------------------------------------------------
            // 2. Extract per-class native sources.
            // ------------------------------------------------------------------
            Set<String> classesToCompile = new TreeSet<>(usedClasses);
            classesToCompile.addAll(collectReferencedNativeClasses(module, resolver));
            List<Path> extraSources = extractSystemNativeSources(classesToCompile, tempDir);

            // ------------------------------------------------------------------
            // 3. Build the compile-task list.
            // ------------------------------------------------------------------
            List<CompileTask> tasks = new ArrayList<>();
            List<String> jitArguments = new ArrayList<>();

            Path cDir = tempDir.resolve("c");
            Files.createDirectories(cDir);

            tasks.add(new CompileTask(runtime.runtime(), cDir.resolve("jnative_runtime.o"), SourceKind.C));
            tasks.add(new CompileTask(runtime.platform(), cDir.resolve("jnative_platform.o"), SourceKind.C));
            tasks.add(new CompileTask(runtime.portability(), cDir.resolve("jnative_portability.o"), SourceKind.C));
            tasks.add(new CompileTask(runtime.jniBridge(), cDir.resolve("jnative_jni_bridge.o"), SourceKind.C));
            tasks.add(new CompileTask(runtime.embedded(), cDir.resolve("jnative_embedded_runtime.o"), SourceKind.C));
            List<Path> nativeLibs = resolveNativeLoadOrder(collectNativeLibraries(module,
                runtimeClasspath.entries(), target, tempDir.resolve("native-libraries")), target);
            RuntimeImageEmbedder.Sources runtimeImage = RuntimeImageEmbedder.embed(
                resolver.getRuntimeJavaHome(), runtimeClasspath.entries(), nativeLibs,
                tempDir, target, effectiveCores);
            tasks.add(new CompileTask(runtimeImage.table(), cDir.resolve("jnative_runtime_files.o"), SourceKind.C));
            tasks.add(new CompileTask(runtimeImage.assembly(), cDir.resolve("jnative_runtime_image.o"), SourceKind.ASSEMBLY));

            for (Path src : extraSources) {
                Path rel = tempDir.relativize(src);
                Path objWithPath = cDir.resolve(
                    rel.toString().replaceAll("\\.c$", ".o"));
                Files.createDirectories(objWithPath.getParent());
                tasks.add(new CompileTask(src, objWithPath, SourceKind.C));
            }

            if ((thinLtoEnabled || gnuLinker) && HotCode.application(target)) {
                llPaths = new ArrayList<>(llPaths);
                Path worker = ApplicationHotCode.prepare(llPaths, tempDir, snapshot);
                if (worker != null) tasks.add(new CompileTask(worker, cDir.resolve("hot_application.o"), SourceKind.C));
            }
            if (target.isWindows()) {
                Path symtab = writeWindowsSymbolTable(module, llPaths, tempDir, target, effectiveCores);
                tasks.add(new CompileTask(symtab, cDir.resolve("jnative_self_symbols.o"), SourceKind.SYMBOL_TABLE));
            }

            LlvmSdk jit = thinLtoEnabled ? prepareJit(compiler, target) : null;
            if (jit != null) {
                Path shim = jit.compileShim(compiler, tempDir.resolve(JIT_SHIM_RESOURCE_PATH), target, sysroot, msvcToolchain);
                jitArguments.add(shim.toString());
                jitArguments.addAll(jit.linkerArguments());
            }

            int irIndex = 0;
            for (Path ll : llPaths) {
                String base = sanitizeForObjName(ll.getFileName().toString());
                Path obj = tempDir.resolve("ir")
                    .resolve(String.format("%05d_%s.o", irIndex++, base));
                tasks.add(new CompileTask(ll, obj, unitKind(ll)));
            }

            // ------------------------------------------------------------------
            // 4. Compile.
            // ------------------------------------------------------------------
            // The JVM only waits on clang/lld from here; collect so G1 returns the analysis heap to the OS.
            System.gc();
            int threadCount = Math.min(effectiveCores, tasks.size());
            System.out.println("Compiling " + tasks.size() + " translation unit(s) using "
                + threadCount + " thread(s) (target " + target.triple() + ")...");

            compileAll(compiler, tasks, tempDir, threadCount, effectiveOptLevel,
                ltoFlag, target, sysroot, msvcToolchain, jit != null);

            if (jit != null) {
                List<BitcodeEmbedder.Unit> units = new ArrayList<>();
                for (CompileTask task : tasks) {
                    boolean ir = task.kind == SourceKind.IR;
                    if ((ir || task.kind == SourceKind.C)
                        && "-flto=thin".equals(unitLtoFlag(ltoFlag, task.src.getFileName().toString(), false))) {
                        units.add(new BitcodeEmbedder.Unit(task.obj, ir ? task.src : null));
                    }
                }
                CompileTask bitcode = new CompileTask(BitcodeEmbedder.embed(units, tempDir, target, effectiveCores),
                    cDir.resolve("jnative_bitcode.o"), SourceKind.ASSEMBLY);
                compileOne(compiler, bitcode, tempDir, effectiveOptLevel, ltoFlag, target, sysroot, msvcToolchain, true);
                tasks.add(bitcode);
            }

            // ------------------------------------------------------------------
            // 5. Link.
            //
            // LTO needs LLVM's linker. Pass its worker/optimization
            // settings directly: Clang's MSVC driver does not forward
            // -flto-jobs or -O to lld-link. Linker workers have a separate
            // limit because each LTO backend can consume substantial RAM.
            //
            // ld.lld, unlike the GCC driver, does not automatically add the
            // MinGW-w64 GCC runtime library directory to its search path.
            // The -lgcc / -lgcc_eh flags that Clang's driver passes for a
            // MinGW target therefore fail to resolve. The fix is to add
            // -L<gcc-runtime-dir> explicitly for every directory that
            // contains libgcc.a. See findGccRuntimeLibDirs below.
            // ------------------------------------------------------------------
            List<String> linkCmd = new ArrayList<>();
            linkCmd.add(compiler);

            if (!isMinGwWrapper(compiler)) {
                linkCmd.add("--target=" + target.triple());
            }

            final boolean msvcLinker = target.triple()
                .toLowerCase(Locale.ROOT).contains("-msvc");

            linkCmd.add("-g");
            linkCmd.addAll(extraFlags("JNATIVE_EXTRA_LDFLAGS"));

            if (msvcLinker) {
                if (!isAvailable("lld-link")) {
                    throw new IllegalStateException(
                        "Linking for target '" + target.triple() + "' requires the "
                            + "LLVM linker 'lld-link', but it was not found on PATH. "
                            + "MSVC link.exe cannot consume LLVM bitcode objects. "
                            + "Install LLVM with lld (e.g. `winget install LLVM.LLVM`) "
                            + "and make sure its bin directory is on PATH.");
                }
                linkCmd.add("-fuse-ld=lld");
                // MSVC-mode lld-link reports a symbol made weak in several objects as duplicate
                // (MinGW mode allows it); the runtime relies on ELF-style weak, so allow it.
                linkCmd.add("-Wl,-lld-allow-duplicate-weak");
            } else if (gnuLinker) {
                linkCmd.add("--ld-path=" + findGnuLinker());
            } else {
                // Windows doesn't append .exe to a name that already has an extension (".lld").
                String linker = target.isDarwin() ? "ld64.lld" : "ld.lld";
                if (!isAvailable(TargetPlatform.detectFromBuildHost().isWindows() ? linker + ".exe" : linker)) {
                    throw new IllegalStateException(
                        "Linking for target '" + target.triple() + "' requires the "
                            + "LLVM linker '" + linker + "', but it was not found on PATH. "
                            + "GNU ld does not support ThinLTO options "
                            + "(both '--threads' and '--thinlto-jobs' are rejected). "
                            + "Install the 'lld' package for your distribution "
                            + "(e.g. `sudo apt install lld` on Debian/Ubuntu, "
                            + "`sudo dnf install lld` on Fedora, "
                            + "`sudo pacman -S lld` on Arch) and try again.");
                }

                // The MinGW-w64 GCC runtime library discovery and the
                // libgcc_eh.a fallback symlink are ONLY relevant when
                // cross-compiling to a Windows GNU target. On a native
                // Linux/macOS build, the host toolchain already resolves
                // -lgcc and -lgcc_eh through its own search paths; running
                // findGccRuntimeLibDirs() unconditionally here makes it pick
                // up the mingw-w64 cross-compiler's libgcc.a (if the
                // cross-toolchain happens to be installed), add its directory
                // as -L, and the native ld.lld then tries to link MinGW PE
                // .o members as if they were ELF relocatables — the "archive
                // member 'X.o' is neither ET_REL nor LLVM bitcode" warning
                // storm.
                if (target.isWindows()) {
                    List<Path> gccRuntimeDirs = findGccRuntimeLibDirs(target);
                    for (Path dir : gccRuntimeDirs) {
                        linkCmd.add("-L" + dir);
                    }
                    Path ehFallbackDir = ensureLibgccEh(target, gccRuntimeDirs, tempDir);
                    if (ehFallbackDir != null) {
                        linkCmd.add("-L" + ehFallbackDir);
                    }
                }

                linkCmd.add("-fuse-ld=lld");
            }

            if (target.isWindows()) {
                appendWindowsSysrootToLinker(linkCmd, sysroot, target);
            } else {
                linkCmd.addAll(unixSystem(target, sysroot));
                if (sysroot != null) linkCmd.addAll(gccInstallation(target, sysroot));
            }

            if (msvcLinker) {
                // Windows on ARM64 loads programs only at an address of its own choice.
                if (!target.arch().equals("aarch64")) linkCmd.add("-Wl,/dynamicbase:no");
                if (!target.is32Bit()) linkCmd.add("-Wl,/highentropyva:no");
                else linkCmd.add("-Wl,/largeaddressaware");
            } else if (target.isWindows()) {
                linkCmd.add("-Wl,--disable-dynamicbase");
                linkCmd.add("-Wl,--disable-high-entropy-va");
            } else if (!target.isDarwin()) {
                linkCmd.add("-no-pie");
                // The runtime finds the start of a function in this table.
                if (target.arch().equals("armv7")) linkCmd.add("-Wl,--no-merge-exidx-entries");
            }
            appendRuntimeImageLayout(linkCmd, target, tempDir);
            for (Path ll : llPaths) {
                Path script = ll.resolveSibling(ReceiverProfile.LINKER_SCRIPT);
                if (!ll.endsWith(ReceiverProfile.UNIT) || !Files.exists(script)) continue;
                linkCmd.add(Files.copy(script, tempDir.resolve(script.getFileName())).toAbsolutePath().toString());
            }

            List<String> objectLines = new ArrayList<>(tasks.size());
            for (CompileTask task : tasks) {
                String objPath = task.obj.toAbsolutePath().toString().replace('\\', '/');
                objectLines.add("\"" + objPath + "\"");
            }
            Path objectsRsp = tempDir.resolve("link_objects.rsp");
            Files.write(objectsRsp, objectLines, StandardCharsets.UTF_8);
            linkCmd.add("@" + objectsRsp.toAbsolutePath());
            linkCmd.add("-o");
            linkCmd.add(exePath.toString());

            linkCmd.addAll(jitArguments);
            if (HotCode.regions(target) && msvcLinker) {
                // The JIT needs the names of the program, and addresses of 32 bits.
                linkCmd.addAll(List.of("-Wl,/debug:symtab", "-Wl,/build-id", "-Wl,/base:0x10000000"));
                if (target.arch().equals("aarch64")) linkCmd.add("-Wl,/functionpadmin:32");
            } else if (jit != null || (snapshot != null && HotCode.regions(target))) {
                linkCmd.add("-Wl,--build-id=sha1");
            }
            appendLinkerLibraries(linkCmd, target);
            appendElfVisibility(linkCmd, target, tempDir);
            if (target.isDarwin()) appendOptionalSymbols(linkCmd, tempDir);

            if (thinLtoEnabled) {
                Files.createDirectories(thinLtoCacheDir);
                appendThinLtoCacheOptions(linkCmd, msvcLinker, target,
                    thinLtoCacheDir, thinLtoCachePolicy);
            }
            int linkJobs = ltoJobs == null ? effectiveCores : Math.min(effectiveCores, ltoJobs);
            if (!gnuLinker) linkCmd.addAll(linkerOptimizationFlags(msvcLinker, effectiveOptLevel,
                linkJobs, ltoFlag));
            if (ltoEnabled) linkCmd.addAll(processorOptions(target, msvcLinker));
            if (implicitNullChecks(target)) linkCmd.add("-Wl,-mllvm,-enable-implicit-null-checks,-mllvm,-disable-basic-aa");
            if (ltoEnabled && target.arch().equals("x86_64"))
                linkCmd.add((msvcLinker ? "-Wl,/mllvm:" : "-Wl,-mllvm,") + STACK_BEFORE_REGISTERS);
            if (profilePath("jnative.pgoGenerate") != null) linkCmd.add("-fprofile-generate");
            Path functionOrder = profilePath("jnative.functionOrder");
            if (functionOrder != null) linkCmd.addAll(List.of("-Xlinker", "--symbol-ordering-file=" + functionOrder,
                "-Xlinker", "--no-warn-symbol-ordering"));
            System.out.println("Linking for target " + target.triple() + " using "
                + linkJobs + " worker(s) ("
                + (ltoEnabled ? ltoFlag + " -O" + effectiveOptLevel : "LTO disabled")
                + ")...");
            log.debug("Link command: {}", linkCmd);
            ProcessBuilder linkBuilder = new ProcessBuilder(linkCmd);
            linkBuilder.inheritIO();
            int exit = linkBuilder.start().waitFor();
            if (exit != 0) {
                throw new RuntimeException("Linking failed with exit code " + exit
                    + " (target: " + target.triple() + ")");
            }
            if (!Files.isRegularFile(exePath)) {
                throw new IOException("Linker exited with 0 but did not create " + exePath);
            }
            if (!target.isWindows() && !target.isDarwin()) ElfRefFixups.prepatch(exePath);
            if (snapshot != null) {
                snapshot.set("compiler", compilerCacheIdentity(compiler));
                snapshot.set("jit", String.valueOf(jit != null || HotCode.application(target)));
                snapshot.set("libraries", libraryNames(nativeLibs));
                if (HotCode.regions(target)) recordLink(snapshot, tempDir, tasks, linkCmd, exePath, ltoFlag);
            }
        }
    }

    // =====================================================================
    //  Hot reload: the objects of a build, and the same build again with other units
    // =====================================================================

    /** The snapshot owns its ThinLTO cache: a missing object would look like a changed one. */
    private static final String KEEP_EVERYTHING = "prune_after=0s:cache_size=0%:cache_size_bytes=0:cache_size_files=0";

    private static String libraryNames(List<Path> libraries) {
        return libraries.stream().map(l -> l.getFileName().toString()).sorted().collect(java.util.stream.Collectors.joining(","));
    }

    private static void recordLink(Snapshot snapshot, Path tempDir, List<CompileTask> tasks, List<String> command,
                                   Path exe, String ltoFlag) throws IOException {
        Path link = snapshot.file("link");
        String work = tempDir.toAbsolutePath().toString();
        List<String> objects = new ArrayList<>();
        for (CompileTask task : tasks) {
            String object = tempDir.relativize(task.obj).toString().replace('\\', '/');
            objects.add(object);
            keep(task.obj, link.resolve(object));
            if (task.kind != SourceKind.IR && !isReferenceTable(task.src)) continue;
            String name = Snapshot.unitName(Path.of(snapshot.get("generated")), task.src);
            snapshot.recordUnit(new Snapshot.Unit(name, Snapshot.hash(task.src), object, isThinLto(task.src)));
        }
        Files.write(snapshot.file("objects.txt"), objects, StandardCharsets.UTF_8);
        List<String> arguments = new ArrayList<>();
        for (String argument : command) {
            String a = argument;
            if (a.startsWith("@")) a = "@${objects}";
            else if (a.equals(exe.toString())) a = "${exe}";
            for (String cache : List.of(snapshot.cache().toString(), snapshot.cache().toString().replace('\\', '/'))) a = a.replace(cache, "${cache}");
            for (String at : List.of(work, work.replace('\\', '/'))) {
                int from = a.indexOf(at);
                if (from < 0) continue;
                // Linker scripts and maps; the argument ends with their path.
                Path file = Path.of(a.substring(from));
                keep(file, link.resolve(file.getFileName().toString()));
                a = a.substring(0, from) + "${link}/" + file.getFileName();
            }
            arguments.add(a);
        }
        Files.write(snapshot.file("link.txt"), arguments, StandardCharsets.UTF_8);
    }

    /** Clang's assembler writes this one, because LLVM IR has no addresses relative to the image. */
    private static boolean isReferenceTable(Path unit) {
        return unit.getFileName().toString().equals("_ref_fixups.s");
    }

    private static SourceKind unitKind(Path unit) {
        return isReferenceTable(unit) ? SourceKind.ASSEMBLY : SourceKind.IR;
    }

    private static boolean isThinLto(Path ll) {
        return !isReferenceTable(ll) && "-flto=thin".equals(unitLtoFlag("-flto=thin", ll.getFileName().toString(), false));
    }

    private static void keep(Path file, Path to) throws IOException {
        Files.createDirectories(to.getParent());
        Files.move(file, to, StandardCopyOption.REPLACE_EXISTING);
    }

    @Override
    public Snapshot.Rebuilt relink(Path generated, List<Path> llPaths, Set<String> usedClasses, Module module, DependencyResolver resolver,
                                   int cores, Snapshot snapshot, Path work, boolean everything)
        throws IOException, InterruptedException {
        TargetPlatform target = TargetPlatform.resolve(snapshot.get("target"), snapshot.get("data-layout"));
        int threads = cores <= 0 ? 1 : cores, optimization = clampOptLevel(Integer.parseInt(snapshot.get("optimization")));
        boolean msvc = target.isWindows() && target.triple().toLowerCase(Locale.ROOT).contains("-msvc");
        String compiler = detectCompiler(target), ltoFlag = "-flto=thin";
        String sysroot = target.isWindows() ? msvc ? null : resolveWindowsSysroot(target) : resolveUnixSysroot(target);
        if (!snapshot.get("compiler").equals(compilerCacheIdentity(compiler))) {
            throw new ReloadRefusedException("the program was built with another clang; rebuild it with \"analyze --snapshot\"");
        }
        Files.createDirectories(work);
        try (RuntimeClasspath classpath = RuntimeClasspath.create(resolver.getInputPath(), resolver.getScannedJars(), work)) {
            String libraries = libraryNames(resolveNativeLoadOrder(collectNativeLibraries(module, classpath.entries(), target,
                work.resolve("native-libraries")), target));
            if (!libraries.equals(snapshot.get("libraries"))) {
                throw new ReloadRefusedException("the change needs other native libraries (" + libraries + " instead of "
                    + snapshot.get("libraries") + "). Rebuild and restart the program");
            }
        }
        List<String> objects = new ArrayList<>(Files.readAllLines(snapshot.file("objects.txt")));
        Map<String, Path> replacements = new HashMap<>(), plain = new TreeMap<>(), bitcode = new TreeMap<>();
        List<CompileTask> tasks = new ArrayList<>();
        Set<String> present = new HashSet<>();
        for (Path ll : llPaths) {
            String name = Snapshot.unitName(generated, ll);
            present.add(name);
            Snapshot.Unit before = snapshot.units().get(name);
            if (!everything && before != null && before.hash().equals(Snapshot.hash(ll))) continue;
            Path object = work.resolve("ir").resolve(sanitizeForObjName(name) + ".o");
            tasks.add(new CompileTask(ll, object, unitKind(ll)));
            if (before != null) replacements.put(before.object(), object);
            else objects.add(object.toAbsolutePath().toString());
            if (isThinLto(ll)) definedFunctions(ll).forEach(f -> bitcode.put(f, object));
            else plain.put(name, object);
        }
        for (Snapshot.Unit unit : snapshot.units().values()) if (!present.contains(unit.name())) objects.remove(unit.object());

        extractRuntime(work, target);
        Set<String> nativeClasses = new TreeSet<>(usedClasses);
        nativeClasses.addAll(collectReferencedNativeClasses(module, resolver));
        for (Path source : extractSystemNativeSources(nativeClasses, work)) {
            String object = "c/" + work.relativize(source).toString().replace('\\', '/').replaceAll("\\.c$", ".o");
            if (objects.contains(object)) continue;
            Path to = work.resolve(object);
            tasks.add(new CompileTask(source, to, SourceKind.C));
            objects.add(to.toAbsolutePath().toString());
        }
        System.out.println("Compiling " + tasks.size() + " changed unit(s) of " + llPaths.size() + "...");
        if (!tasks.isEmpty()) {
            compileAll(compiler, tasks, work, Math.min(threads, tasks.size()), optimization, ltoFlag, target, sysroot,
                msvc ? checkWindowsMsvcToolchain(target) : null,
                Boolean.parseBoolean(snapshot.get("jit")));
        }

        Path link = snapshot.file("link"), cache = everything ? work.resolve("lto") : snapshot.cache(), exe = work.resolve("next");
        Files.createDirectories(cache);
        Path response = work.resolve("link_objects.rsp");
        Files.write(response, objects.stream().map(o -> {
            Path file = replacements.getOrDefault(o, Path.of(o).isAbsolute() ? Path.of(o) : link.resolve(o));
            return "\"" + file.toAbsolutePath().toString().replace('\\', '/') + "\"";
        }).toList(), StandardCharsets.UTF_8);
        List<String> command = new ArrayList<>();
        for (String a : Files.readAllLines(snapshot.file("link.txt"))) {
            command.add(a.replace("${objects}", response.toAbsolutePath().toString()).replace("${exe}", exe.toAbsolutePath().toString())
                .replace("${cache}", cache.toAbsolutePath().toString().replace('\\', '/'))
                .replace("${link}", link.toString().replace('\\', '/')));
        }
        System.out.println("Linking the changed program...");
        int exit = new ProcessBuilder(command).inheritIO().start().waitFor();
        if (exit != 0) throw new IOException("Linking failed with exit code " + exit);
        Files.deleteIfExists(exe);
        List<Path> linked = snapshot.newObjects();
        if (everything) {
            try (var files = Files.list(cache)) {
                linked = files.filter(f -> f.getFileName().toString().startsWith("llvmcache-")).sorted().toList();
            }
        }
        return new Snapshot.Rebuilt(linked, plain, bitcode);
    }

    private static List<String> definedFunctions(Path ll) throws IOException {
        try (var lines = Files.lines(ll, StandardCharsets.UTF_8)) {
            return lines.filter(l -> l.startsWith("define ")).map(l -> {
                int at = l.indexOf('@') + 1;
                return l.startsWith("weak", 7) ? "" : l.substring(at, l.indexOf('(', at)).replace("\"", "");
            }).filter(name -> !name.isEmpty()).toList();
        }
    }

    private record RuntimeSources(Path runtime, Path jniBridge, Path embedded, Path platform, Path portability) {}

    private RuntimeSources extractRuntime(Path tempDir, TargetPlatform target) throws IOException {
        Path runtimeSource = extractResource(
            RUNTIME_SOURCE_RESOURCE_PATH,
            tempDir.resolve(RUNTIME_SOURCE_RESOURCE_PATH));
        extractResource(
            RUNTIME_HEADER_RESOURCE_PATH,
            tempDir.resolve(RUNTIME_HEADER_RESOURCE_PATH));
        extractResource(
            LAYOUT_HEADER_RESOURCE_PATH,
            tempDir.resolve(LAYOUT_HEADER_RESOURCE_PATH));
        extractResource(
            BYTES_HEADER_RESOURCE_PATH,
            tempDir.resolve(BYTES_HEADER_RESOURCE_PATH));
        extractResourceDir(RUNTIME_DIR_RESOURCE_PATH, tempDir.resolve(RUNTIME_DIR_RESOURCE_PATH));
        Path jniBridgeSource = extractResource(
            JNI_BRIDGE_RESOURCE_PATH,
            tempDir.resolve(JNI_BRIDGE_RESOURCE_PATH));
        Path embeddedRuntimeSource = extractResource(EMBEDDED_RUNTIME_RESOURCE_PATH,
            tempDir.resolve(EMBEDDED_RUNTIME_RESOURCE_PATH));

        Path portabilityDir = tempDir.resolve("jnative_portability");
        Files.createDirectories(portabilityDir);

        extractResource(
            PLATFORM_HEADER_RESOURCE_PATH,
            portabilityDir.resolve("jnative_platform.h"));
        extractResource(
            DLFCN_HEADER_RESOURCE_PATH,
            portabilityDir.resolve("jnative_dlfcn_win32.h"));
        Path platformSource = extractResource(
            PLATFORM_SOURCE_RESOURCE_PATH,
            portabilityDir.resolve("jnative_platform.c"));
        extractResource(
            PORTABILITY_HEADER_RESOURCE_PATH,
            portabilityDir.resolve("jnative_portability.h"));
        Path portabilitySource;
        if (target.isWindows()) {
            portabilitySource = extractResource(
                PORTABILITY_WINDOWS_SOURCE_RESOURCE_PATH,
                portabilityDir.resolve("jnative_portability_windows.c"));
        } else {
            portabilitySource = extractResource(
                PORTABILITY_POSIX_SOURCE_RESOURCE_PATH,
                portabilityDir.resolve("jnative_portability_posix.c"));
        }
        return new RuntimeSources(runtimeSource, jniBridgeSource, embeddedRuntimeSource, platformSource, portabilitySource);
    }

    private static final class BuildWorkspace implements AutoCloseable {
        private final Path path;
        private final int cores;

        private BuildWorkspace(Path path, int cores) {
            this.path = path;
            this.cores = cores;
        }

        static BuildWorkspace create(int cores) throws IOException {
            Path tempRoot = Paths.get("target", "generated-jnative", ".temp");
            Files.createDirectories(tempRoot);
            return new BuildWorkspace(Files.createTempDirectory(tempRoot, BUILD_ROOT_NAME), cores);
        }

        Path path() {
            return path;
        }

        @Override
        public void close() throws IOException {
            List<Path> ordered;
            try (var paths = Files.walk(path)) {
                ordered = paths.sorted(Comparator.reverseOrder()).toList();
            }
            List<Path> files = new ArrayList<>();
            List<Path> directories = new ArrayList<>();
            for (Path entry : ordered) {
                if (Files.isDirectory(entry, LinkOption.NOFOLLOW_LINKS)) directories.add(entry);
                else files.add(entry);
            }
            if (!files.isEmpty()) {
                int workers = cores <= 0 ? Runtime.getRuntime().availableProcessors() : cores;
                Scheduler cleanup = Schedulers.newParallel("jnative-cleanup",
                    Math.clamp(workers, 1, files.size()));
                try {
                    LlvmUtil.parallelMapOrdered(files, cleanup, entry -> {
                        try {
                            Files.deleteIfExists(entry);
                            return Boolean.TRUE;
                        } catch (IOException e) {
                            throw new UncheckedIOException(e);
                        }
                    });
                } catch (RuntimeException e) {
                    for (Throwable t = e; t != null; t = t.getCause()) {
                        if (t instanceof UncheckedIOException u) throw u.getCause();
                    }
                    throw e;
                } finally {
                    cleanup.dispose();
                }
            }
            for (Path directory : directories) Files.deleteIfExists(directory);
        }

        void retainUntilShutdown() {
            Runtime.getRuntime().addShutdownHook(new Thread(() -> {
                try {
                    close();
                } catch (IOException ignored) {
                    // A shutdown hook must not prevent other hooks from running.
                }
            }, "jnative-temp-cleanup"));
        }
    }

    // =====================================================================
    //  GCC runtime library discovery
    // =====================================================================

    private static List<Path> findGccRuntimeLibDirs(TargetPlatform target) {
        if (!target.isWindows()) {
            return List.of();
        }

        LinkedHashSet<Path> dirs = new LinkedHashSet<>();

        String arch = target.triple().split("-")[0];
        String gccName = arch + "-w64-mingw32-gcc";
        Path gccPath = queryGccForLibgccPath(gccName);
        if (gccPath != null) {
            dirs.add(gccPath);
        }

        String triplePrefix = arch + "-w64-mingw32";
        for (String root : GCC_RUNTIME_SEARCH_ROOTS) {
            Path rootPath = Paths.get(root);
            if (!Files.isDirectory(rootPath)) continue;

            try (var stream = Files.list(rootPath)) {
                stream.filter(Files::isDirectory)
                    .filter(d -> d.getFileName().toString()
                        .startsWith(triplePrefix))
                    .filter(d -> Files.exists(d.resolve("libgcc.a")))
                    .forEach(dirs::add);
            } catch (IOException ignored) { }
        }

        if (dirs.isEmpty()) {
            log.warn("Could not locate a MinGW-w64 GCC runtime library "
                    + "directory containing libgcc.a for target '{}'. "
                    + "If the link step later fails with "
                    + "\"lld: error: unable to find library -lgcc\", install "
                    + "the MinGW-w64 GCC cross-compiler "
                    + "(e.g. `sudo apt install gcc-mingw-w64-x86-64` on "
                    + "Debian/Ubuntu, `sudo dnf install mingw64-gcc` on Fedora).",
                target.triple());
        } else {
            log.debug("GCC runtime library director(ies) for target {}: {}",
                target.triple(), dirs);
        }

        return new ArrayList<>(dirs);
    }

    private static Path queryGccForLibgccPath(String gccName) {
        try {
            Process p = new ProcessBuilder(gccName, "-print-libgcc-file-name")
                .redirectErrorStream(true).start();
            String output;
            try (var reader = new java.io.BufferedReader(
                new java.io.InputStreamReader(p.getInputStream()))) {
                output = reader.readLine();
            }
            p.waitFor();
            if (output == null || output.isBlank()) return null;
            Path libgcc = Paths.get(output.trim());
            if (!Files.exists(libgcc)) return null;
            return libgcc.getParent();
        } catch (IOException | InterruptedException e) {
            if (e instanceof InterruptedException) Thread.currentThread().interrupt();
            return null;
        }
    }

    private static Path ensureLibgccEh(TargetPlatform target,
                                       List<Path> gccRuntimeDirs,
                                       Path tempDir) {
        Path firstLibgcc = null;
        for (Path dir : gccRuntimeDirs) {
            Path eh = dir.resolve("libgcc_eh.a");
            if (Files.isRegularFile(eh)) {
                return null;
            }
            if (firstLibgcc == null) {
                Path lg = dir.resolve("libgcc.a");
                if (Files.isRegularFile(lg)) firstLibgcc = lg;
            }
        }

        if (firstLibgcc == null) {
            return null;
        }

        Path shimDir = tempDir.resolve("libgcc-eh-shim");
        Path shim = shimDir.resolve("libgcc_eh.a");
        try {
            Files.createDirectories(shimDir);
            Files.deleteIfExists(shim);
            Files.createSymbolicLink(shim, firstLibgcc);
            log.info("Created libgcc_eh.a fallback symlink at {}", shim);
            return shimDir;
        } catch (IOException e) {
            try {
                Files.copy(firstLibgcc, shim);
                log.info("Copied libgcc.a to {} as a libgcc_eh.a fallback", shim);
                return shimDir;
            } catch (IOException copyError) {
                log.warn("Could not create libgcc_eh.a fallback at {}: {}",
                    shim, copyError.getMessage());
                return null;
            }
        }
    }

    // =====================================================================
    //  Compiler detection
    // =====================================================================

    private String detectCompiler(TargetPlatform target) {
        if (target.isWindows()) {
            boolean isMsvc = target.triple().toLowerCase(Locale.ROOT)
                .contains("-msvc");

            if (isMsvc) {
                if (isAvailable("clang")) return "clang";
                throw new IllegalStateException(
                    "MSVC target requires clang on PATH. "
                        + "Install LLVM for Windows (https://releases.llvm.org/) "
                        + "or use --target=x86_64-w64-windows-gnu with MinGW-w64.");
            }

            String wrapperName = "x86_64-w64-mingw32-clang";
            if (isAvailable(wrapperName)) {
                return wrapperName;
            }

            String sysroot = findMinGWSysroot();
            if (sysroot != null) {
                Path wrapper = Paths.get(sysroot, "bin", wrapperName + ".exe");
                if (!Files.exists(wrapper)) {
                    wrapper = Paths.get(sysroot, "bin", wrapperName);
                }
                if (Files.isRegularFile(wrapper)) {
                    return wrapper.toString();
                }
            }

            if (isAvailable("clang")) {
                return "clang";
            }
            throw new IllegalStateException(
                "GNU Windows target requires clang or x86_64-w64-mingw32-clang "
                    + "on PATH. Install LLVM for Windows or MSYS2 with mingw-w64.");
        }

        if (isAvailable("clang")) return "clang";
        if (isAvailable("gcc")) return "gcc";
        throw new IllegalStateException(
            "Neither clang nor gcc is installed. At least one is required.");
    }

    private static MsvcToolchain checkWindowsMsvcToolchain(TargetPlatform target) {
        String vswhere = findVswhere();
        if (vswhere == null) {
            throw new IllegalStateException(
                """
                    Visual Studio Installer not found.
                    Expected vswhere.exe at:
                      %ProgramFiles(x86)%\\Microsoft Visual Studio\\Installer\\vswhere.exe
                    
                    Install one of:
                      - Visual Studio Build Tools (no IDE, recommended):
                          winget install Microsoft.VisualStudio.2022.BuildTools --override \
                    "--passive --wait --add Microsoft.VisualStudio.Workload.VCTools \
                    --includeRecommended"
                      - Full Visual Studio with "Desktop development with C++" workload.
                    
                    Or switch to a GNU toolchain that bundles everything:
                      --target=x86_64-w64-windows-gnu   (llvm-mingw, no MSVC needed)
                      https://github.com/mstorsjo/llvm-mingw/releases""");
        }

        String installationPath = runCapture(vswhere,
            "-latest", "-products", "*",
            "-requires", "Microsoft.VisualStudio.Component.VC.Tools.x86.x64",
            "-property", "installationPath");

        if (installationPath == null || installationPath.isBlank()) {
            throw new IllegalStateException(
                """
                    Visual Studio Build Tools are installed, but the C++ \
                    workload (Microsoft.VisualStudio.Component.VC.Tools.x86.x64) \
                    is missing.
                    
                    Open Visual Studio Installer and add:
                      Workload: "Desktop development with C++"
                      Components (in the right panel):
                        - MSVC v143 - VS 2022 C++ x64/x86 build tools
                        - Windows 10/11 SDK
                    
                    Or re-run the installer with the C++ workload:
                      winget install Microsoft.VisualStudio.2022.BuildTools --override \
                    "--passive --wait --add Microsoft.VisualStudio.Workload.VCTools \
                    --includeRecommended"
                    
                    Alternatively, use a self-contained GNU toolchain:
                      --target=x86_64-w64-windows-gnu
                      https://github.com/mstorsjo/llvm-mingw/releases""");
        }

        String vcToolsRoot = installationPath.trim();
        File msvcDir = new File(vcToolsRoot, "VC\\Tools\\MSVC");
        if (!msvcDir.isDirectory()) {
            throw new IllegalStateException(
                "MSVC C++ toolchain directory not found under:\n  "
                    + msvcDir + "\n\n"
                    + "The C++ workload was probably installed partially. "
                    + "Open Visual Studio Installer and add the "
                    + "\"MSVC v143 - VS 2022 C++ x64/x86 build tools\" component.");
        }

        File[] versions = msvcDir.listFiles(File::isDirectory);
        if (versions == null || versions.length == 0) {
            throw new IllegalStateException(
                "No MSVC versions found under:\n  " + msvcDir + "\n\n"
                    + "Reinstall the C++ workload via Visual Studio Installer.");
        }
        Arrays.sort(versions, Comparator.comparing(File::getName).reversed());
        String vcToolsInclude = new File(versions[0], "include").getAbsolutePath();
        if (!new File(vcToolsInclude, "vcruntime.h").exists()) {
            throw new IllegalStateException(
                "MSVC toolchain at " + versions[0] + " has no vcruntime.h.\n"
                    + "The installation is corrupted. Reinstall the C++ workload.");
        }

        String programFilesX86 = System.getenv("ProgramFiles(x86)");
        if (programFilesX86 == null) programFilesX86 = "C:\\Program Files (x86)";
        File sdkIncludeRoot = new File(programFilesX86,
            "Windows Kits\\10\\Include");
        if (!sdkIncludeRoot.isDirectory()) {
            throw new IllegalStateException(
                "Windows SDK not found at:\n  " + sdkIncludeRoot + "\n\n"
                    + "Open Visual Studio Installer and install:\n"
                    + "  Windows 10 SDK (or Windows 11 SDK)\n"
                    + "under the \"Desktop development with C++\" workload.\n\n"
                    + "Alternatively, use a self-contained GNU toolchain:\n"
                    + "  --target=x86_64-w64-windows-gnu\n"
                    + "  https://github.com/mstorsjo/llvm-mingw/releases");
        }

        File[] sdkVersions = sdkIncludeRoot.listFiles(File::isDirectory);
        if (sdkVersions == null || sdkVersions.length == 0) {
            throw new IllegalStateException(
                "Windows SDK directory exists but contains no versions:\n  "
                    + sdkIncludeRoot + "\n\n"
                    + "Reinstall the Windows SDK via Visual Studio Installer.");
        }
        Arrays.sort(sdkVersions, Comparator.comparing(File::getName).reversed());
        File sdkVersionDir = sdkVersions[0];

        File sdkRootDir = sdkIncludeRoot.getParentFile();
        if (sdkRootDir == null
            || !sdkRootDir.isDirectory()
            || !new File(sdkRootDir, "Include").isDirectory()
            || !new File(sdkRootDir, "Lib").isDirectory()) {
            throw new IllegalStateException(
                "Cannot determine the Windows SDK root directory from:\n  "
                    + sdkIncludeRoot + "\n\n"
                    + "Expected layout:\n"
                    + "  <SDK root>\\Include\\<version>\\ucrt\\stdlib.h\n"
                    + "  <SDK root>\\Lib\\<version>\\ucrt\\x64\\ucrt.lib\n\n"
                    + "Reinstall the Windows SDK via Visual Studio Installer.");
        }
        if (!new File(sdkVersionDir, "ucrt\\stdlib.h").exists()) {
            throw new IllegalStateException(
                "Windows SDK version directory " + sdkVersionDir
                    + " has no ucrt\\stdlib.h.\n"
                    + "The installation is corrupted or incomplete. "
                    + "Reinstall the Windows 10/11 SDK.");
        }

        System.out.println("MSVC toolchain:");
        System.out.println("  VC tools : " + versions[0].getName()
            + " (" + vcToolsInclude + ")");
        System.out.println("  Win SDK  : " + sdkVersionDir.getName()
            + " (root: " + sdkRootDir.getAbsolutePath() + ")");

        return new MsvcToolchain(versions[0].getAbsolutePath(),
            sdkRootDir.getAbsolutePath());
    }

    record MsvcToolchain(String vcToolsRoot, String windowsSdkRoot) {}

    private static String findVswhere() {
        String programFilesX86 = System.getenv("ProgramFiles(x86)");
        if (programFilesX86 == null) programFilesX86 = "C:\\Program Files (x86)";
        File vswhere = new File(programFilesX86,
            "Microsoft Visual Studio\\Installer\\vswhere.exe");
        return vswhere.isFile() ? vswhere.getAbsolutePath() : null;
    }

    private static String runCapture(String executable, String... args) {
        List<String> cmd = new ArrayList<>();
        cmd.add(executable);
        cmd.addAll(Arrays.asList(args));
        try {
            Process p = new ProcessBuilder(cmd).redirectErrorStream(true).start();
            String output;
            try (var reader = new BufferedReader(
                new InputStreamReader(p.getInputStream(),
                    StandardCharsets.UTF_8))) {
                output = reader.lines().collect(Collectors.joining("\n")).trim();
            }
            p.waitFor();
            return output.isEmpty() ? null : output;
        } catch (IOException | InterruptedException e) {
            if (e instanceof InterruptedException) Thread.currentThread().interrupt();
            return null;
        }
    }

    private static void checkWindowsToolchain(TargetPlatform target,
                                              String compiler,
                                              String sysroot) {
        if (!target.isWindows()) {
            return;
        }

        String testSource = "#include <stdlib.h>\nint main(void){return 0;}\n";

        List<String> command = new ArrayList<>();
        command.add(compiler);

        boolean isMsvc = target.triple().toLowerCase(Locale.ROOT)
            .contains("-msvc");

        if (!isMinGwWrapper(compiler)) {
            command.add("--target=" + target.triple());
        }

        if (!isMsvc && sysroot != null) {
            command.add("--sysroot=" + sysroot);
        }

        command.add("-fsyntax-only");
        command.add("-x");
        command.add("c");
        command.add("-");

        ProcessBuilder pb = new ProcessBuilder(command);
        pb.redirectErrorStream(true);

        try {
            Process process = pb.start();

            try (var stdin = process.getOutputStream()) {
                stdin.write(testSource.getBytes(java.nio.charset.StandardCharsets.UTF_8));
            }

            String output;
            try (var reader = new java.io.BufferedReader(
                new java.io.InputStreamReader(
                    process.getInputStream(),
                    java.nio.charset.StandardCharsets.UTF_8))) {
                output = reader.lines().collect(Collectors.joining("\n"));
            }

            int exitCode = process.waitFor();
            if (exitCode == 0) {
                return;
            }

            String lower = output.toLowerCase(Locale.ROOT);
            if (lower.contains("stdlib.h") && lower.contains("not found")) {
                String advice = isMsvc
                    ? msvcToolchainAdvice()
                    : gnuToolchainAdvice();
                throw new IllegalStateException(
                    "C toolchain for target '" + target.triple()
                        + "' cannot find standard C headers.\n"
                        + "The compiler '" + compiler + "' reported:\n"
                        + "  fatal error: 'stdlib.h' file not found\n\n"
                        + advice
                        + "\n\nAlternatively, switch to a different "
                        + "toolchain, e.g.:\n"
                        + "  --target=x86_64-w64-windows-gnu   (MinGW-w64)\n"
                        + "  --target=x86_64-pc-windows-msvc   (MSVC SDK)\n"
                        + "\nFull compiler output:\n" + output);
            }

            throw new IllegalStateException(
                "C toolchain check failed for target '" + target.triple()
                    + "' with exit code " + exitCode + ":\n" + output);

        } catch (IOException | InterruptedException e) {
            if (e instanceof InterruptedException) {
                Thread.currentThread().interrupt();
            }
            throw new IllegalStateException(
                "Failed to run C toolchain check for target '"
                    + target.triple() + "': " + e.getMessage(), e);
        }
    }

    private static String msvcToolchainAdvice() {
        return """
                The MSVC target requires the Windows SDK and Visual C++ Build Tools.
                Install one of:

                  1. Visual Studio Build Tools (recommended, no full IDE needed):
                     winget install Microsoft.VisualStudio.2022.BuildTools --override "--passive --wait --add Microsoft.VisualStudio.Workload.VCTools --includeRecommended"

                  2. Full Visual Studio with "Desktop development with C++" workload.

                After installation, clang will locate the SDK automatically
                (via vswhere.exe / environment / registry). No extra flags needed.
                """;
    }

    private static String gnuToolchainAdvice() {
        return """
                The GNU target requires MinGW-w64 (headers + runtime).
                Install one of:

                  1. MSYS2 (recommended):
                     pacman -S mingw-w64-x86_64-gcc mingw-w64-x86_64-clang
                     Then add C:\\msys64\\mingw64\\bin to PATH,
                     or set MINGW_SYSROOT=C:\\msys64\\mingw64.

                  2. llvm-mingw (self-contained clang + MinGW):
                     https://github.com/mstorsjo/llvm-mingw/releases
                     Unpack, add its bin/ to PATH, set MINGW_SYSROOT to its root.

                  3. Chocolatey:
                     choco install mingw

                If MinGW is already installed, point MINGW_SYSROOT at its root
                (the directory containing include\\stdlib.h).
                """;
    }

    private static boolean isMinGwWrapper(String compiler) {
        return compiler.startsWith("x86_64-w64-mingw32-")
            || compiler.startsWith("aarch64-w64-mingw32-")
            || compiler.startsWith("i686-w64-mingw32-");
    }

    private boolean isAvailable(String compiler) {
        try {
            Process p = new ProcessBuilder(compiler, "--version")
                .redirectErrorStream(true).start();
            return p.waitFor() == 0;
        } catch (IOException e) {
            return false;
        } catch (InterruptedException e) {
            Thread.currentThread().interrupt();
            return false;
        }
    }

    // =====================================================================
    //  MinGW-w64 sysroot resolution
    // =====================================================================

    private static String resolveWindowsSysroot(TargetPlatform target) {
        if (!target.isWindows()) return null;

        boolean isMsvc = target.triple().toLowerCase(Locale.ROOT).contains("-msvc");
        if (isMsvc) {
            return null;
        }

        String sysroot = findMinGWSysroot();
        if (sysroot == null) {
            throw new IllegalStateException(
                "MinGW-w64 installation not found for GNU target '"
                    + target.triple() + "'.\n"
                    + "Install one of:\n"
                    + "  - MSYS2 (https://www.msys2.org/) with package\n"
                    + "      mingw-w64-x86_64-gcc   (64-bit)\n"
                    + "      mingw-w64-i686-gcc     (32-bit)\n"
                    + "    default install path: C:\\msys64\\mingw64\n"
                    + "  - llvm-mingw (https://github.com/mstorsjo/llvm-mingw)\n"
                    + "  - Chocolatey: choco install mingw\n"
                    + "  - Or set the MINGW_SYSROOT environment variable to\n"
                    + "    the root of an existing MinGW-w64 installation\n"
                    + "    (the directory that contains include\\stdlib.h).\n"
                    + "Searched:\n"
                    + "  env MINGW_SYSROOT, MSYSTEM_PREFIX, MINGW_PREFIX\n"
                    + "  `where gcc` / `where x86_64-w64-mingw32-gcc`\n"
                    + "  gcc --print-sysroot\n"
                    + String.join("\n  ", MINGW_ROOT_CANDIDATES_WINDOWS));
        }
        return sysroot;
    }

    /**
     * Sysroot for Linux/macOS targets: JNATIVE_SYSROOT, or null for a native build
     * (host toolchain). A cross-OS build has no target libc on the host, so for Linux
     * one is downloaded once (see LinuxSysroot), like mingw-w64 serves Windows targets.
     */
    private static String resolveUnixSysroot(TargetPlatform target)
        throws IOException, InterruptedException {
        String env = System.getenv("JNATIVE_SYSROOT");
        if (env != null && !env.isBlank()) {
            if (!Files.isDirectory(Paths.get(env))) {
                throw new IllegalStateException("JNATIVE_SYSROOT does not exist: " + env);
            }
            return env;
        }
        if (!target.isCross()) return null;
        if (target.isDarwin()) {
            throw new IllegalStateException("Cross-compiling to '" + target.triple()
                + "' needs a macOS SDK; set JNATIVE_SYSROOT to its path.");
        }
        return LinuxSysroot.ensure(target);
    }

    private static String findMinGWSysroot() {
        String[] envVars = { "MINGW_SYSROOT", "MSYSTEM_PREFIX", "MINGW_PREFIX" };
        for (String env : envVars) {
            String val = System.getenv(env);
            if (val != null && !val.isBlank()) {
                String trimmed = val.trim();
                if (!trimmed.equalsIgnoreCase("NONE")
                    && !trimmed.equalsIgnoreCase("SKIP")
                    && hasStdlibHeader(trimmed)) {
                    return trimmed;
                }
            }
        }

        boolean isWindowsHost = System.getProperty("os.name", "")
            .toLowerCase(Locale.ROOT).contains("win");

        String[] gccNames = isWindowsHost
            ? new String[]{ "x86_64-w64-mingw32-gcc.exe",
            "x86_64-w64-mingw32-gcc",
            "gcc.exe", "gcc" }
            : new String[]{ "x86_64-w64-mingw32-gcc", "gcc" };

        for (String gccName : gccNames) {
            String gccPath = findExecutable(gccName);
            if (gccPath == null) continue;

            String printed = queryGccSysroot(gccPath);
            if (hasStdlibHeader(printed)) {
                return printed;
            }

            File gccFile = new File(gccPath);
            File binDir = gccFile.getParentFile();
            if (binDir != null) {
                File rootDir = binDir.getParentFile();
                if (rootDir != null && hasStdlibHeader(rootDir.getAbsolutePath())) {
                    return rootDir.getAbsolutePath();
                }
                if (hasStdlibHeader(binDir.getAbsolutePath())) {
                    return binDir.getAbsolutePath();
                }
            }
        }

        String[] candidates = isWindowsHost
            ? MINGW_ROOT_CANDIDATES_WINDOWS
            : MINGW_ROOT_CANDIDATES_POSIX;
        for (String candidate : candidates) {
            if (hasStdlibHeader(candidate)) {
                return candidate;
            }
        }

        if (isWindowsHost) {
            for (String pfVar : new String[]{ "ProgramFiles(x86)", "ProgramFiles" }) {
                String pf = System.getenv(pfVar);
                if (pf == null) continue;
                Path mingwW64Root = Paths.get(pf, "mingw-w64");
                if (!Files.isDirectory(mingwW64Root)) continue;
                try (var stream = Files.list(mingwW64Root)) {
                    List<? extends Path> jnLoop12 = stream.toList();
                    for (Path sub : jnLoop12) {
                        if (!Files.isDirectory(sub)) continue;
                        for (String triple : new String[]{
                            "mingw64", "mingw32", "x86_64-w64-mingw32" }) {
                            Path candidate = sub.resolve(triple);
                            if (hasStdlibHeader(candidate.toString())) {
                                return candidate.toString();
                            }
                        }
                    }
                } catch (IOException ignored) { }
            }
        }

        return null;
    }

    private static boolean hasStdlibHeader(String root) {
        if (root == null || root.isEmpty()) return false;
        Path p = Paths.get(root);
        if (Files.exists(p.resolve("include").resolve("stdlib.h"))) return true;
        return Files.exists(p.resolve("sys-root").resolve("mingw")
            .resolve("include").resolve("stdlib.h"));
    }

    private static String findExecutable(String name) {
        String pathEnv = System.getenv("PATH");
        if (pathEnv == null) return null;
        boolean isWindows = System.getProperty("os.name", "")
            .toLowerCase(Locale.ROOT).contains("win");
        String[] exts = isWindows
            ? new String[]{ "", ".exe", ".bat", ".cmd" }
            : new String[]{ "" };
        for (String dir : pathEnv.split(File.pathSeparator)) {
            if (dir.isEmpty()) continue;
            for (String ext : exts) {
                File f = new File(dir, name.endsWith(ext) ? name : name + ext);
                if (f.isFile() && f.canExecute()) {
                    return f.getAbsolutePath();
                }
            }
        }
        return null;
    }

    private static String queryGccSysroot(String gccPath) {
        try {
            Process p = new ProcessBuilder(gccPath, "--print-sysroot")
                .redirectErrorStream(false).start();
            String output;
            try (var reader = new java.io.BufferedReader(
                new java.io.InputStreamReader(p.getInputStream()))) {
                output = reader.readLine();
            }
            p.waitFor();
            if (output == null || output.isBlank()) return null;
            return output.trim();
        } catch (IOException | InterruptedException e) {
            if (e instanceof InterruptedException) Thread.currentThread().interrupt();
            return null;
        }
    }

    private static void appendWindowsSysrootToCompiler(List<String> command,
                                                       String sysroot,
                                                       boolean isIr,
                                                       TargetPlatform target) {
        if (sysroot == null) return;

        boolean isMsvc = target.triple().toLowerCase(Locale.ROOT).contains("-msvc");
        if (isMsvc) return;

        command.add("--sysroot=" + sysroot);

        if (isIr) return;

        String tripleDir = mingwTripleDir(target);
        if (Files.isDirectory(Paths.get(sysroot, tripleDir, "include"))) {
            addIfDirectory(command, "-I", sysroot, tripleDir, "include");
            return;
        }
        addIfDirectory(command, "-I", sysroot, "include");
        addIfDirectory(command, "-I", sysroot, "sys-root", "mingw", "include");
    }

    private static void addIfDirectory(List<String> command,
                                       String flag,
                                       String root,
                                       String... relativePath) {
        Path p = Paths.get(root, relativePath);
        if (Files.isDirectory(p)) {
            command.add(flag + p);
        }
    }

    private static void appendWindowsSysrootToLinker(List<String> linkCmd,
                                                     String sysroot,
                                                     TargetPlatform target) {
        if (sysroot == null) return;
        boolean isMsvc = target.triple().toLowerCase(Locale.ROOT).contains("-msvc");
        if (isMsvc) return;

        linkCmd.add("--sysroot=" + sysroot);
        String tripleDir = mingwTripleDir(target);
        if (Files.isDirectory(Paths.get(sysroot, tripleDir, "lib"))) {
            addLibIfDir(linkCmd, sysroot, tripleDir, "lib");
            return;
        }
        addLibIfDir(linkCmd, sysroot, "lib");
        addLibIfDir(linkCmd, sysroot, "sys-root", "mingw", "lib");
    }

    private static String mingwTripleDir(TargetPlatform target) {
        return target.triple().split("-")[0] + "-w64-mingw32";
    }

    private static void addLibIfDir(List<String> cmd, String root, String... rel) {
        Path p = Paths.get(root, rel);
        if (Files.isDirectory(p)) cmd.add("-L" + p);
    }

    // =====================================================================
    //  Optimization flags
    // =====================================================================

    private static int clampOptLevel(int level) {
        return Math.max(MIN_OPT_LEVEL, Math.min(level, MAX_OPT_LEVEL));
    }

    private static Path profilePath(String key) {
        String path = System.getProperty(key);
        return path == null || path.isBlank() ? null : Path.of(path).toAbsolutePath().normalize();
    }

    private static void validateProfileOptions(TargetPlatform target) throws IOException {
        Path generate = profilePath("jnative.pgoGenerate");
        Path use = profilePath("jnative.pgoUse");
        if (generate != null && use != null)
            throw new IllegalArgumentException("Select only one of jnative.pgoGenerate and jnative.pgoUse");
        if (generate != null) Files.createDirectories(generate);
        if (use != null && (!Files.isRegularFile(use) || !Files.isReadable(use) || Files.size(use) == 0))
            throw new IOException("Missing or unreadable merged LLVM profile " + use);
        Path order = profilePath("jnative.functionOrder");
        if (order != null && (target.isWindows() || target.isDarwin()))
            throw new IllegalArgumentException("jnative.functionOrder needs an ELF target, not " + target.triple());
        if (order != null && !Files.isReadable(order))
            throw new IOException("Missing or unreadable function order file " + order);
    }

    @Override
    public ReceiverProfile receivers(TargetPlatform target, String ltoMode) throws IOException, InterruptedException {
        validateProfileOptions(target);
        Path use = profilePath("jnative.pgoUse");
        if (profilePath("jnative.pgoGenerate") != null) return ReceiverProfile.recording();
        // Only the linker can inline the comparisons.
        if (use == null || "-fno-lto".equals(resolveLtoFlag(ltoMode))) return ReceiverProfile.none();
        Process process = new ProcessBuilder(detectCompiler(target), "-print-prog-name=llvm-profdata")
            .redirectError(ProcessBuilder.Redirect.INHERIT).start();
        String tool = new String(process.getInputStream().readAllBytes(), StandardCharsets.UTF_8).strip();
        process.waitFor();
        return ReceiverProfile.read(tool.isEmpty() ? "llvm-profdata" : tool, use);
    }

    private static String resolveLtoFlag(String ltoMode) {
        if (ltoMode == null || ltoMode.isBlank()) return "-flto=thin";
        if ("none".equalsIgnoreCase(ltoMode)) return "-fno-lto";
        return ltoMode.startsWith("-") ? ltoMode : "-flto=" + ltoMode;
    }

    public static Path thinLtoCacheRoot() {
        String configuredPath = System.getProperty(THIN_LTO_CACHE_DIR_PROPERTY);
        Path generatedOutput = Paths.get("target", "generated-jnative")
            .toAbsolutePath().normalize();
        Path root = configuredPath == null || configuredPath.isBlank()
            ? generatedOutput.resolve(".jnative-thinlto-cache")
            : Paths.get(configuredPath.trim()).toAbsolutePath().normalize();
        if (root.equals(generatedOutput)
            || root.startsWith(generatedOutput.resolve(".temp"))) {
            throw new IllegalArgumentException(THIN_LTO_CACHE_DIR_PROPERTY
                + " must not point to the generated-output directory itself or its temporary workspace");
        }
        return root;
    }

    private static Path resolveThinLtoCacheDir(String compiler, TargetPlatform target)
        throws IOException, InterruptedException {
        return thinLtoCacheRoot()
            .resolve(cachePathSegment(target.triple()))
            .resolve(compilerCacheIdentity(compiler));
    }

    private static String resolveThinLtoCachePolicy() {
        String policy = System.getProperty(THIN_LTO_CACHE_POLICY_PROPERTY,
            DEFAULT_THIN_LTO_CACHE_POLICY).trim();
        if (policy.isEmpty()) {
            throw new IllegalArgumentException(THIN_LTO_CACHE_POLICY_PROPERTY
                + " must contain a valid LLD ThinLTO cache policy");
        }
        return policy;
    }

    private static String compilerCacheIdentity(String compiler)
        throws IOException, InterruptedException {
        Process process = new ProcessBuilder(compiler, "--version")
            .redirectErrorStream(true)
            .start();
        String version;
        try (InputStream input = process.getInputStream()) {
            version = new String(input.readAllBytes(), StandardCharsets.UTF_8);
        }
        int exit = process.waitFor();
        if (exit != 0 || version.isBlank()) {
            throw new IOException("Could not determine compiler identity for ThinLTO cache: "
                + compiler);
        }
        try {
            MessageDigest digest = MessageDigest.getInstance("SHA-256");
            digest.update(compiler.getBytes(StandardCharsets.UTF_8));
            digest.update((byte) 0);
            return HexFormat.of().formatHex(digest.digest(version.getBytes(StandardCharsets.UTF_8)));
        } catch (NoSuchAlgorithmException e) {
            throw new IllegalStateException("SHA-256 is unavailable", e);
        }
    }

    private static String cachePathSegment(String value) {
        String segment = value.replaceAll("[^A-Za-z0-9._-]", "_");
        return segment.isBlank() ? "unknown-target" : segment;
    }

    private static void appendThinLtoCacheOptions(List<String> command,
                                                  boolean msvcLinker,
                                                  TargetPlatform target,
                                                  Path cacheDir,
                                                  String cachePolicy) {
        String cachePath = cacheDir.toString().replace('\\', '/');
        if (msvcLinker) {
            appendLinkerArgument(command, "/lldltocache:" + cachePath);
            appendLinkerArgument(command, "/lldltocachepolicy:" + cachePolicy);
        } else if (target.isDarwin()) {
            appendLinkerArgument(command, "-cache_path_lto");
            appendLinkerArgument(command, cachePath);
            appendLinkerArgument(command, "--thinlto-cache-policy=" + cachePolicy);
        } else {
            appendLinkerArgument(command, "--thinlto-cache-dir=" + cachePath);
            appendLinkerArgument(command, "--thinlto-cache-policy=" + cachePolicy);
        }
    }

    /** The JIT is optional: without the static LLVM the program is built as before. */
    private static LlvmSdk prepareJit(String compiler, TargetPlatform target) throws InterruptedException {
        if (!HotCode.regions(target)) return null;
        try {
            return LlvmSdk.ensure(compiler, target);
        } catch (IOException e) {
            System.out.println("Building without the JIT (JN_JIT has no effect): " + e.getMessage());
            return null;
        }
    }

    private static final Pattern WEAK_DECLARATION = Pattern.compile(
        "\\bextern\\b[^;{}=#]*?\\b(\\w+)\\s*(?:\\([^;{}]*\\)|\\[[^]]*])?\\s*"
            + "(?:__attribute__\\s*\\(\\(\\s*weak\\b[^;]*|JNATIVE_WEAK|JN_WEAK)\\s*;");

    /** Mach-O linkers take a missing weak symbol as null only if it is named on the command line. */
    static void appendOptionalSymbols(List<String> command, Path tempDir) throws IOException {
        Set<String> names = new TreeSet<>();
        List<Path> sources;
        try (var files = Files.walk(tempDir)) {
            sources = files.filter(p -> p.toString().endsWith(".c") || p.toString().endsWith(".h")).toList();
        }
        for (Path source : sources) {
            Matcher m = WEAK_DECLARATION.matcher(stripCComments(Files.readString(source)));
            while (m.find()) names.add(m.group(1));
        }
        Path list = tempDir.resolve("link_optional.rsp");
        Files.write(list, names.stream().map(name -> "-U _" + name).toList(), StandardCharsets.UTF_8);
        // Not -Xlinker: clang itself would unpack the file.
        command.add("-Wl,@" + list.toAbsolutePath().toString().replace('\\', '/'));
    }

    static void appendElfVisibility(List<String> command, TargetPlatform target, Path tempDir)
        throws IOException {
        if (!target.triple().toLowerCase(Locale.ROOT).contains("-linux")
            || Boolean.getBoolean("jnative.exportAllSymbols")) return;

        // Keep -rdynamic for dladdr, JNI, user libraries and the runtime's
        // name-based lookups. Localize only generated data reached by direct
        // relocations. In particular, gv_, vtable_, __type_info_ and all
        // executable symbols must remain available by name. RC metadata is
        // found through __jnative_rc_index instead.
        Path map = tempDir.resolve("jnative-visibility.map");
        Files.writeString(map, """
                {
                  local:
                    .str.*;
                    jstr_*;
                    strbytes_*;
                    refmethod_*;
                    refmethods_*;
                    reffield_*;
                    reffields_*;
                    refctor_*;
                    refctors_*;
                    refifaces_*;
                    refclass_*;
                    ifacemap_*;
                    itable_*;
                    __jnative_annot_b_*;
                    __jnative_res_path_*;
                    __jnative_res_data_*;
                    __jnative_rcoff_*;
                    __jnative_rcfields_*;
                    __jnative_rcweak_*;
                    __jnative_rcacyclic_*;
                    __jnative_rcarray_*;
                    __jnative_arb_*;
                    __jnative_arbarray_*;
                };
                """, StandardCharsets.UTF_8);
        appendLinkerArgument(command, "--version-script=" + map.toAbsolutePath());
    }

    static void appendRuntimeImageLayout(List<String> command, TargetPlatform target, Path tempDir)
        throws IOException {
        String triple = target.triple().toLowerCase(Locale.ROOT);
        boolean x86 = triple.startsWith("x86_64-") || triple.startsWith("amd64-");
        if (!triple.contains("-linux") || !(x86 || (HotCode.regions(target) && LlvmSdk.hasStatic(target)))) return;

        // The small code model and crtbegin.o use signed 32-bit addresses for
        // globals. Keep the payload out of .rodata so its size doesn't push
        // .data and .bss out of range. Only the bases need to be near,
        // so the bitcode, which is the largest, comes last.
        Path script = tempDir.resolve("jnative_runtime_image.ld");
        Files.writeString(script, """
                SECTIONS {
                    .jnative_image : { *(.rodata.jnative_runtime) }
                    .jnative_bitcode : { *(.rodata.jnative_bitcode) }
                }
                INSERT AFTER .bss;
                /* LLVM's static constructors run only when the JIT starts. */
                SECTIONS {
                    .jnative_llvm_init : {
                        jnative_llvm_init_start = .;
                        KEEP(*libstdc++.a*(SORT_BY_INIT_PRIORITY(.init_array.*) .init_array))
                        KEEP(*libLLVM*(SORT_BY_INIT_PRIORITY(.init_array.*) .init_array))
                        jnative_llvm_init_end = .;
                    }
                }
                INSERT BEFORE .init_array;
                """, StandardCharsets.UTF_8);
        appendLinkerArgument(command, "-T");
        appendLinkerArgument(command, script.toAbsolutePath().toString());
    }

    private static void appendLinkerArgument(List<String> command, String argument) {
        command.add("-Xlinker");
        command.add(argument);
    }

    static Integer configuredLtoJobs(String value) {
        if (value == null) return null;
        try {
            int jobs = Integer.parseInt(value.trim());
            if (jobs > 0) return jobs;
        } catch (NumberFormatException ignored) {
            // Report the property name for malformed and out-of-range values alike.
        }
        throw new IllegalArgumentException(LTO_JOBS_PROPERTY + " must be a positive integer");
    }

    /** Clang writes the processor into the functions of C sources only; the generated ones get it here. */
    private static List<String> processorOptions(TargetPlatform target, boolean msvcLinker) {
        String option = switch (target.arch()) {
            case "i686" -> "-mcpu=pentium4";
            case "armv7" -> "-mattr=+neon,+vfp3,+d32";
            case "riscv64" -> "-mattr=+m,+a,+f,+d,+c";
            default -> null;
        };
        if (option == null) return List.of();
        return msvcLinker ? List.of("-Xlinker", "/mllvm:" + option) : List.of("-Xlinker", "-mllvm", "-Xlinker", option);
    }

    /** The LLVM project's own Windows packages leave these processors out. */
    private static void requireBackend(String compiler, TargetPlatform target) throws IOException, InterruptedException {
        String backend = switch (target.arch()) {
            case "powerpc64", "powerpc64le" -> "ppc64";
            case "s390x" -> "systemz";
            default -> null;
        };
        if (backend == null) return;
        Process process = new ProcessBuilder(compiler, "--print-targets").redirectErrorStream(true).start();
        String targets = new String(process.getInputStream().readAllBytes(), StandardCharsets.UTF_8);
        if (process.waitFor() == 0 && !targets.contains(backend)) {
            throw new IllegalStateException("'" + compiler + "' was built without the LLVM backend '" + backend + "' that "
                + target.triple() + " needs. Put an LLVM with all backends first on PATH, such as the clang and lld packages of "
                + "conda-forge or of a Linux distribution.");
        }
    }

    /** Its Linux distributions use the first ELF ABI, which LLVM's linker does not know. */
    private static boolean needsGnuLinker(TargetPlatform target) {
        return target.arch().equals("powerpc64");
    }

    private static String findGnuLinker() {
        for (String name : List.of("powerpc64-linux-gnu-ld.bfd", "powerpc64-linux-gnu-ld", "powerpc64-unknown-linux-gnu-ld")) {
            for (String directory : System.getenv().getOrDefault("PATH", "").split(java.io.File.pathSeparator)) {
                for (String suffix : List.of("", ".exe")) {
                    Path linker = directory.isBlank() ? null : Path.of(directory.trim(), name + suffix);
                    if (linker != null && Files.isExecutable(linker)) return linker.toAbsolutePath().toString();
                }
            }
        }
        throw new IllegalStateException("Linking for big-endian 64-bit POWER requires GNU ld for that target, because LLVM's linker "
            + "does not support its ABI. Install e.g. Debian's 'binutils-powerpc64-linux-gnu' and put it on PATH.");
    }

    private static List<String> unixSystem(TargetPlatform target, String sysroot) {
        List<String> options = new ArrayList<>();
        // Without a version clang takes an old macOS that has no thread-local variables.
        if (target.isDarwin()) options.add("-mmacos-version-min=11.0");
        if (sysroot != null) options.addAll(target.isDarwin() ? List.of("-isysroot", sysroot) : List.of("--sysroot=" + sysroot));
        return options;
    }

    /** Clang does not look for Debian's name of this one. */
    private static List<String> gccInstallation(TargetPlatform target, String sysroot) throws IOException {
        Path versions = Path.of(sysroot, "usr", "lib", "gcc", "s390x-linux-gnu");
        if (!target.arch().equals("s390x") || !Files.isDirectory(versions)) return List.of();
        try (var found = Files.list(versions)) {
            return found.filter(v -> Files.exists(v.resolve("crtbegin.o"))).limit(1)
                .map(v -> "--gcc-install-dir=" + v.toString().replace('\\', '/')).toList();
        }
    }

    private static boolean implicitNullChecks(TargetPlatform target) {
        String triple = target.triple().toLowerCase(Locale.ROOT);
        return triple.contains("-linux")
            && (triple.startsWith("x86_64-") || triple.startsWith("amd64-") || triple.startsWith("aarch64-"));
    }

    /**
     * A value that lives across a call goes to the stack unless its uses cost more than two memory accesses, which is
     * what saving and restoring a register costs. Small methods that call others often return before they need it again.
     */
    private static final String STACK_BEFORE_REGISTERS = "-regalloc-csr-first-time-cost=32768";

    static List<String> linkerOptimizationFlags(boolean msvc, int optimizationLevel,
                                                int jobs, String ltoFlag) {
        List<String> flags = new ArrayList<>();
        flags.add(ltoFlag);
        flags.add("-O" + optimizationLevel);
        flags.add(msvc ? "-Wl,/threads:" + jobs : "-Wl,--threads=" + jobs);
        // /OPT:REF enables identical COMDAT folding in lld-link. The runtime
        // maps return addresses to Java owners for Reflection.getCallerClass().
        if (msvc) flags.add("-Wl,/opt:noicf");
        if (!"-fno-lto".equals(ltoFlag)) {
            if (msvc) {
                flags.add("-Wl,/opt:lldltojobs=" + jobs);
                flags.add("-Wl,/opt:lldlto=" + optimizationLevel);
                flags.add("-Wl,/mllvm:-disable-lsr");
            } else {
                flags.add(ltoFlag.contains("thin")
                    ? "-Wl,--thinlto-jobs=" + jobs
                    : "-Wl,--lto-jobs=" + jobs);
                flags.add("-Wl,--lto-O" + optimizationLevel);
                flags.add("-Wl,-mllvm,-disable-lsr");
            }
        }
        return flags;
    }

    // =====================================================================
    //  Per-unit compile
    // =====================================================================

    private enum SourceKind { C, SYMBOL_TABLE, IR, ASSEMBLY }

    private static final class CompileTask {
        private final Path src;
        private final Path obj;
        private final SourceKind kind;
        CompileTask(Path src, Path obj, SourceKind kind) {
            this.src = src; this.obj = obj; this.kind = kind;
        }
    }

    private void compileAll(String compiler, List<CompileTask> tasks,
                            Path includeDir, int threadCount,
                            int optimizationLevel, String ltoFlag, TargetPlatform target,
                            String sysroot, MsvcToolchain msvcToolchain, boolean jit)
        throws IOException, InterruptedException {

        List<CompileTask> scheduledTasks = new ArrayList<>(tasks);
        Map<Path, Long> sourceSizes = new HashMap<>();
        for (CompileTask task : scheduledTasks) {
            sourceSizes.put(task.src, Files.size(task.src));
        }
        scheduledTasks.sort(Comparator.comparingLong(
            (CompileTask task) -> sourceSizes.get(task.src)).reversed());

        if (threadCount <= 1 || tasks.size() <= 1) {
            for (CompileTask task : scheduledTasks) {
                compileOne(compiler, task, includeDir, optimizationLevel,
                    ltoFlag, target, sysroot, msvcToolchain, jit);
            }
            return;
        }

        ExecutorService pool = Executors.newFixedThreadPool(threadCount, r -> {
            Thread t = new Thread(r, "jnative-cc");
            t.setDaemon(true);
            return t;
        });

        final AtomicInteger nextTask = new AtomicInteger(0);
        final List<Throwable> failures = Collections.synchronizedList(new ArrayList<>());

        List<Future<?>> futures = new ArrayList<>(threadCount);
        for (int i = 0; i < threadCount; i++) {
            futures.add(pool.submit(() -> {
                int idx;
                while ((idx = nextTask.getAndIncrement()) < scheduledTasks.size()) {
                    try {
                        compileOne(compiler, scheduledTasks.get(idx), includeDir,
                            optimizationLevel, ltoFlag, target, sysroot,
                            msvcToolchain, jit);
                    } catch (Throwable t) {
                        failures.add(t);
                    }
                }
            }));
        }

        pool.shutdown();
        try {
            for (Future<?> f : futures) {
                try { f.get(); }
                catch (ExecutionException ee) {
                    failures.add(ee.getCause() != null ? ee.getCause() : ee);
                }
            }
            if (!pool.awaitTermination(60, TimeUnit.SECONDS)) pool.shutdownNow();
        } catch (InterruptedException ie) {
            pool.shutdownNow();
            Thread.currentThread().interrupt();
            throw ie;
        }

        if (!failures.isEmpty()) {
            Throwable first = failures.getFirst();
            throw new RuntimeException(
                "Compilation failed for " + failures.size()
                    + " translation unit(s); first failure: " + first.getMessage(),
                first);
        }
    }

    // Keep large address tables out of the combined ThinLTO index. Their
    // relocations still reference the optimized functions in the final link.
    static String unitLtoFlag(String requested, String fileName, boolean symbolTable) {
        if ("-flto=thin".equals(requested) && (symbolTable
            || fileName.equals("_resources.ll") || fileName.equals("jnative_runtime_files.c")
            || (fileName.startsWith("_globals") && fileName.endsWith(LlvmUtil.DATA_IR_SUFFIX)))) {
            return "-fno-lto";
        }
        return requested;
    }

    private void compileOne(String compiler, CompileTask task, Path includeDir,
                            int optimizationLevel, String ltoFlag, TargetPlatform target,
                            String sysroot, MsvcToolchain msvcToolchain, boolean jit)
        throws IOException, InterruptedException {

        Path parent = task.obj.getParent();
        if (parent != null) Files.createDirectories(parent);

        if (task.kind == SourceKind.ASSEMBLY) {
            List<String> command = new ArrayList<>(List.of(compiler, "-c", "-x", "assembler"));
            if (!isMinGwWrapper(compiler)) command.add("--target=" + target.triple());
            command.addAll(List.of(task.src.toString(), "-o", task.obj.toString()));
            runCompileCommand(new ProcessBuilder(command), task, target);
            return;
        }

        List<String> command = new ArrayList<>();
        command.add(compiler);
        command.add("-c");
        command.add("-x");
        command.add(task.kind == SourceKind.IR ? "ir" : "c");
        command.add("-O" + optimizationLevel);
        command.add(unitLtoFlag(ltoFlag, task.src.getFileName().toString(), task.kind == SourceKind.SYMBOL_TABLE));
        if (task.kind == SourceKind.C || (task.kind == SourceKind.IR
            && !task.src.getFileName().toString().endsWith(LlvmUtil.DATA_IR_SUFFIX)
            && !task.src.endsWith(ReceiverProfile.UNIT))) {
            Path generate = profilePath("jnative.pgoGenerate");
            Path use = profilePath("jnative.pgoUse");
            if (generate != null) command.add("-fprofile-generate=" + generate);
            if (use != null) command.add("-fprofile-use=" + use);
            if (use != null && task.kind == SourceKind.C) command.add("-DJN_PGO");
        }
        command.add("-g");
        command.add("-fno-omit-frame-pointer");
        if (task.kind == SourceKind.C && !target.isWindows()) command.add("-fexceptions");
        if (task.kind == SourceKind.C && HotCode.regions(target)) {
            command.add("-DJN_HOTCODE");
            // The loader of new code cannot shorten it, and samples follow the chain of the frames.
            if (target.arch().equals("riscv64")) command.add("-mno-relax");
            if (target.arch().equals("s390x")) command.add("-mbackchain");
        }
        if (task.kind == SourceKind.C && jit) command.add("-DJN_JIT");

        List<String> extraCFlags = task.kind == SourceKind.IR ? List.of() : extraFlags("JNATIVE_EXTRA_CFLAGS");
        // User flags and cross toolchains may resolve paths relative to the caller.
        boolean localSource = task.kind == SourceKind.C && "-flto=thin".equals(ltoFlag)
            && extraCFlags.isEmpty() && (sysroot == null || Path.of(sysroot).isAbsolute()) && msvcToolchain == null
            && !isMinGwWrapper(compiler);
        Path headers = localSource ? Path.of(".") : includeDir;
        if (task.kind == SourceKind.IR) {
            command.add("-Wno-override-module");
            command.addAll(List.of("-mllvm", "-disable-lsr"));
            if (implicitNullChecks(target)) command.addAll(List.of("-mllvm", "-enable-implicit-null-checks", "-mllvm", "-disable-basic-aa"));
            if (target.arch().equals("x86_64")) command.addAll(List.of("-mllvm", STACK_BEFORE_REGISTERS));
        } else {
            command.addAll(extraCFlags);
            command.add("-I" + headers);
            if (Files.isDirectory(includeDir.resolve("jnative_portability"))) {
                command.add("-I" + headers.resolve("jnative_portability"));
            }
        }

        if (target.isWindows()) {
            boolean isMsvc = target.triple().toLowerCase(Locale.ROOT)
                .contains("-msvc");

            if (isMsvc) {
                if (msvcToolchain != null) {
                    command.add("-Xmicrosoft-visualc-tools-root");
                    command.add(msvcToolchain.vcToolsRoot());
                    command.add("-Xmicrosoft-windows-sdk-root");
                    command.add(msvcToolchain.windowsSdkRoot());
                }
                if (!isMinGwWrapper(compiler)) {
                    command.add("--target=" + target.triple());
                }
                command.add("-D_WIN32_WINNT=0x0A00");
                command.add("-DWINVER=0x0A00");
                command.add("-D_WINSOCK_DEPRECATED_NO_WARNINGS=1");
                command.add("-D_CRT_SECURE_NO_WARNINGS=1");
                command.add("-D_CRT_NONSTDC_NO_DEPRECATE=1");
                command.add("-D__USE_MINGW_ANSI_STDIO=1");
            } else {
                appendWindowsSysrootToCompiler(command, sysroot, task.kind == SourceKind.IR, target);
                if (!isMinGwWrapper(compiler)) {
                    command.add("--target=" + target.triple());
                }
                command.add("-D_WIN32_WINNT=0x0A00");
                command.add("-DWINVER=0x0A00");
                command.add("-D_WINSOCK_DEPRECATED_NO_WARNINGS=1");
                command.add("-D_CRT_SECURE_NO_WARNINGS=1");
                command.add("-D__USE_MINGW_ANSI_STDIO=1");
            }
        } else {
            // Without --target clang compiles the C runtime for the HOST (e.g. MSVC headers on Windows).
            command.add("--target=" + target.triple());
            command.addAll(unixSystem(target, sysroot));
            if (task.kind == SourceKind.C && target.is32Bit()) {
                command.add("-D_FILE_OFFSET_BITS=64");
                command.add("-D_TIME_BITS=64");
            }
            // The generated data is part of the same executable.
            if (task.kind == SourceKind.C && !target.isDarwin()) command.add("-fdirect-access-external-data");
        }

        runCompileCommand(compileProcess(command, task.src, task.obj, localSource ? includeDir : null),
            task, target);
    }

    static ProcessBuilder compileProcess(List<String> command, Path source, Path object, Path workspace) {
        // Clang records the input argument verbatim in LLVM source_filename,
        // even with -ffile-prefix-map. Keep both that and DWARF independent
        // of the random workspace, without sharing files between builds.
        if (workspace != null) {
            command.add("-fdebug-compilation-dir=.");
            source = workspace.relativize(source);
            object = object.toAbsolutePath();
        }
        // Profiles name static functions "<file>;<function>", with forward slashes on every host.
        command.addAll(List.of(source.toString().replace(File.separatorChar, '/'), "-o", object.toString()));
        ProcessBuilder process = new ProcessBuilder(command);
        if (workspace != null) process.directory(workspace.toFile());
        return process;
    }

    private void runCompileCommand(ProcessBuilder pb, CompileTask task, TargetPlatform target)
        throws IOException, InterruptedException {
        pb.inheritIO();
        int exit = pb.start().waitFor();
        if (exit != 0) {
            throw new RuntimeException(
                "Compilation of " + task.src + " failed with exit code " + exit
                    + " (target: " + target.triple() + ")");
        }
        if (!Files.isRegularFile(task.obj)) {
            throw new IOException("Compiler exited with 0 but did not create " + task.obj);
        }
    }

    // =====================================================================
    //  Resource extraction
    // =====================================================================

    private String findNativeResourcePath(String className) {
        String base = className.startsWith("java/")
            ? NATIVE_BASE_PATH + className.substring("java/".length())
            : NATIVE_BASE_PATH + className;
        ClassLoader cl = Thread.currentThread().getContextClassLoader();
        for (String suffix : new String[]{".c", "Support.c"}) {
            String path = base + suffix;
            try (InputStream is = cl.getResourceAsStream(path)) {
                if (is != null) return path;
            } catch (IOException ignored) { }
        }
        return null;
    }

    @Override
    public boolean hasNativeSupport(String className) {
        return findNativeResourcePath(className) != null;
    }

    private Path extractResource(String resourcePath, Path destination) throws IOException {
        try (InputStream in = Thread.currentThread().getContextClassLoader()
            .getResourceAsStream(resourcePath)) {
            if (in == null) {
                throw new IOException(
                    "Required resource not found on classpath: " + resourcePath);
            }
            if (destination.getParent() != null) {
                Files.createDirectories(destination.getParent());
            }
            Files.copy(in, destination, StandardCopyOption.REPLACE_EXISTING);
        }
        return destination;
    }

    private void extractResourceDir(String resourceDir, Path destination) throws IOException {
        java.net.URL url = Thread.currentThread().getContextClassLoader().getResource(resourceDir);
        if (url == null) throw new IOException("Required resource not found on classpath: " + resourceDir);
        java.net.URI uri;
        try {
            uri = url.toURI();
        } catch (java.net.URISyntaxException e) {
            throw new IOException("Bad resource URI: " + url, e);
        }
        java.nio.file.FileSystem jar = null;
        if ("jar".equals(uri.getScheme())) {
            try {
                jar = java.nio.file.FileSystems.newFileSystem(uri, Map.of());
            } catch (java.nio.file.FileSystemAlreadyExistsException e) {
                jar = null;
            }
        }
        try {
            Path root = "jar".equals(uri.getScheme())
                ? (jar != null ? jar : java.nio.file.FileSystems.getFileSystem(uri)).getPath(resourceDir)
                : Path.of(uri);
            List<Path> files;
            try (var walk = Files.walk(root)) {
                files = walk.filter(Files::isRegularFile).toList();
            }
            if (files.isEmpty()) throw new IOException("Resource directory is empty: " + resourceDir);
            for (Path file : files) {
                Path target = destination.resolve(root.relativize(file).toString());
                Files.createDirectories(target.getParent());
                Files.copy(file, target, StandardCopyOption.REPLACE_EXISTING);
            }
        } finally {
            if (jar != null) jar.close();
        }
    }

    private List<Path> extractSystemNativeSources(Set<String> usedClasses, Path tempDir)
        throws IOException {
        List<Path> extracted = new ArrayList<>();
        Set<String> seenResources = new HashSet<>();
        Set<String> seenSymbols = new HashSet<>();
        Deque<String> pending = new ArrayDeque<>(usedClasses);
        while (!pending.isEmpty()) {
            String cls = pending.poll();
            String resourcePath = findNativeResourcePath(cls);
            if (resourcePath == null || !seenResources.add(resourcePath)) continue;
            Path targetPath = tempDir.resolve(
                cls.replace('/', File.separatorChar) + ".c");
            try (InputStream in = Thread.currentThread().getContextClassLoader()
                .getResourceAsStream(resourcePath)) {
                if (in == null) continue;
                if (targetPath.getParent() != null) {
                    Files.createDirectories(targetPath.getParent());
                }
                Files.copy(in, targetPath, StandardCopyOption.REPLACE_EXISTING);
                extracted.add(targetPath);
            }
            Matcher m = NATIVE_SYMBOL_REFERENCE.matcher(Files.readString(targetPath));
            while (m.find()) {
                if (!seenSymbols.add(m.group(1))) continue;
                String owner = findNativeOwnerOfSymbol(m.group(1));
                if (owner != null) pending.add(owner);
            }
        }
        return extracted;
    }

    private static final Pattern NATIVE_SYMBOL_REFERENCE =
        Pattern.compile("__jnative_fn_([A-Za-z0-9_]+)");

    private String findNativeOwnerOfSymbol(String mangled) {
        int sep = mangled.indexOf("__");
        String head = sep < 0 ? mangled : mangled.substring(0, sep);
        String[] parts = head.split("_");
        for (int k = parts.length; k >= 1; k--) {
            String candidate = String.join("/", Arrays.copyOfRange(parts, 0, k));
            if (findNativeResourcePath(candidate) != null) return candidate;
        }
        return null;
    }

    // =====================================================================
    //  Windows export table
    // =====================================================================

    private static <T, R> List<R> parallelSymbolScan(List<T> items, int workers,
                                                     String name,
                                                     java.util.function.Function<T, R> mapper) throws IOException {
        int count = workers <= 0 ? Runtime.getRuntime().availableProcessors() : workers;
        Scheduler scan = Schedulers.newParallel(name,
            Math.clamp(count, 1, Math.max(1, items.size())));
        try {
            return LlvmUtil.parallelMapOrdered(items, scan, mapper);
        } catch (RuntimeException e) {
            for (Throwable t = e; t != null; t = t.getCause()) {
                if (t instanceof UncheckedIOException u) throw u.getCause();
            }
            throw e;
        } finally {
            scan.dispose();
        }
    }

    /**
     * The C runtime looks symbols up by name (dlsym/GetProcAddress on itself). A PE export
     * table holds at most 65535 entries, so instead of exporting them this writes a sorted
     * name -> address table that jnative_dlfcn_win32.h / jn_lib_sym_self search first.
     */
    private static Path writeWindowsSymbolTable(Module module,
                                                List<Path> llPaths,
                                                Path tempDir,
                                                TargetPlatform target,
                                                int workers) throws IOException {
        Set<String> exports = new TreeSet<>();
        if (llPaths.stream().anyMatch(path -> path.getFileName().toString().equals("_ref_fixups.s")))
            exports.add("__jnative_ref_rvas");

        // ------------------------------------------------------------------
        // 1. Defined functions in the module. A Function with an entry block
        //    becomes `define void @fn_...` in _module.ll; one without it is a
        //    bare `declare` and has no body to export.
        // ------------------------------------------------------------------
        Set<String> definedFunctions = new HashSet<>();
        List<Set<String>> functionParts = parallelSymbolScan(
            module.getFunctions(), workers, "jnative-symbols-functions", f -> {
                Set<String> part = new HashSet<>();
                if (f.getEntryBlock() != null) part.add(f.getName());
                return part;
            });
        for (Set<String> part : functionParts) definedFunctions.addAll(part);

        // ------------------------------------------------------------------
        // 2. Defined globals from _module.ll.
        //
        //    `@name = global ...` and `@name = constant ...` are global
        //    definitions. Function definitions start with `define`, function
        //    declarations start with `declare`, and operand-only `@` mentions
        //    start with an instruction mnemonic — none of those begin with `@`,
        //    so the `startsWith("@")` filter is exact.
        // ------------------------------------------------------------------
        Set<String> definedGlobals = new HashSet<>();
        List<Path> globalFiles = new ArrayList<>();
        boolean moduleFound = false;
        for (Path ll : llPaths) {
            String fileName = ll.getFileName().toString();
            if (!fileName.equals("_module.ll") && !fileName.startsWith("_globals")) continue;
            moduleFound = true;
            globalFiles.add(ll);
        }
        if (!moduleFound) {
            throw new IllegalStateException(
                "Cannot generate Windows export def: _module.ll not found in "
                    + llPaths);
        }
        List<Set<String>> globalParts = parallelSymbolScan(
            globalFiles, workers, "jnative-symbols-globals", ll -> {
                Set<String> part = new HashSet<>();
                try (var lines = Files.lines(ll)) {
                    lines.forEach(line -> {
                        if (!line.startsWith("@")) return;
                        int eq = line.indexOf(" = ");
                        if (eq <= 0) return;
                        String rhs = line.substring(eq + 3).trim();
                        if (rhs.startsWith("external ") || rhs.startsWith("extern_weak ")
                            || rhs.startsWith("declare ")) return;
                        part.add(line.substring(1, eq).trim().replace("\"", ""));
                    });
                } catch (IOException e) {
                    throw new UncheckedIOException(e);
                }
                return part;
            });
        for (Set<String> part : globalParts) definedGlobals.addAll(part);

        // ------------------------------------------------------------------
        // 3. Globals the C runtime dlsyms.
        //
        //    jnative_runtime.c and the per-class native support files all
        //    resolve these through GetProcAddress / dlsym(RTLD_DEFAULT, ...),
        //    which on Windows can only see the export table. The four prefixes
        //    below are the only global families the runtime looks up by name.
        // ------------------------------------------------------------------
        for (String g : definedGlobals) {
            if (g.startsWith("gv_")
                || g.startsWith("vtable_")
                || g.startsWith("__type_info_")
                || g.startsWith("__jnative_rcfields_")
                || g.startsWith("__jnative_rcoff_")
                || g.startsWith("__jnative_rcweak_")
                || g.startsWith("__jnative_rcacyclic_")
                || g.equals("__jnative_ref_fixups")
                || g.equals("__jnative_ref_fixups_count")
                || g.equals("__jnative_rc_index")
                || g.equals("__jnative_rc_index_mask")
                || g.startsWith("__jnative_arb_")
                || g.startsWith("__jnative_arbarray_")
                || g.startsWith("__jnative_rcarray_")) {
                exports.add(g);
            }
        }

        // ------------------------------------------------------------------
        // 4. Functions the C runtime dlsyms by pattern.
        //
        //    __destruct_<Type> / __destruct_array_<Desc>
        //        resolved by jnative_resolve_destructor() in jnative_runtime.c.
        //
        //    fn_<Class>__clinit____V
        //        built at runtime by ObjectStreamClass.hasStaticInitializer()
        //        and looked up through dlsym.
        // ------------------------------------------------------------------
        for (String f : definedFunctions) {
            if (f.startsWith("__destruct_")) {
                exports.add(f);
            } else if (f.startsWith("fn_")
                && (f.endsWith("__clinit____V") || f.endsWith("__init____V"))) {
                exports.add(f);
            }
        }

        // ------------------------------------------------------------------
        // 5. Functions the C runtime dlsyms by literal.
        //
        //    Anywhere a C source writes a `"fn_..."` or `"__jnative_fn_..."`
        //    string literal, that literal is a dlsym target. The scan is data-
        //    driven: when a future C file adds a new lookup, it is picked up
        //    automatically without touching this Java method.
        //
        //    The literal is only added to the .def when it is also a defined
        //    function in the module. That filter is what makes JDK-version
        //    differences safe: MethodHandleNatives.c still mentions
        //    "fn_java_lang_reflect_Method_getType__..." in its source, but on
        //    JDK 21 that method does not exist, so the literal is skipped
        //    rather than handed to ld.lld as an undefined-symbol requirement.
        // ------------------------------------------------------------------
        List<Path> cSources;
        try (var stream = Files.walk(tempDir)) {
            cSources = stream.filter(p -> p.toString().endsWith(".c")).toList();
        }
        List<Set<String>> literalParts = parallelSymbolScan(
            cSources, workers, "jnative-symbols-c", p -> {
                Set<String> part = new HashSet<>();
                scanFnLiterals(p, part);
                return part;
            });
        Set<String> fnLiteralsInCSources = new HashSet<>();
        for (Set<String> part : literalParts) fnLiteralsInCSources.addAll(part);
        for (String literal : fnLiteralsInCSources) {
            if (definedFunctions.contains(literal)) {
                exports.add(literal);
            }
        }

        // ------------------------------------------------------------------
        // 6. Write the table. TreeSet order == strcmp order (names are ASCII),
        //    so the runtime can bsearch it. Asm labels give the exact symbol
        //    name; 32-bit x86 Windows prefixes C symbols with '_'.
        // ------------------------------------------------------------------
        String prefix = target.triple().matches("i[3-6]86-.*") ? "_" : "";
        StringBuilder sb = new StringBuilder(
            """
                #include <stdlib.h>
                #include <string.h>
                #include <stdint.h>
                """);
        int i = 0;
        for (String sym : exports) {
            sb.append(definedFunctions.contains(sym) ? "extern void s" + i + "(void)" : "extern char s" + i)
                .append(" __asm__(\"").append(prefix).append(sym).append("\");\n");
            i++;
        }
        appendSelfLookup(sb, new ArrayList<>(exports));

        Path src = tempDir.resolve("jnative_self_symbols.c");
        Files.writeString(src, sb.toString());
        System.out.println("Windows self-symbol table: " + exports.size() + " symbol(s)");
        return src;
    }

    // One shared prefix per sorted block. Offsets into the byte pool avoid
    // an absolute pointer (and a PE relocation) for each symbol name.
    static void appendSelfLookup(StringBuilder sb, List<String> names) {
        final int block = 16;
        StringBuilder offsets = new StringBuilder();
        StringBuilder prefixes = new StringBuilder();
        sb.append("static const char pool[] =\n");
        int pos = 0;
        for (int first = 0; first < names.size(); first += block) {
            int end = Math.min(first + block, names.size());
            String a = names.get(first), b = names.get(end - 1);
            int n = 0;
            while (n < a.length() && n < b.length() && a.charAt(n) == b.charAt(n)) n++;
            prefixes.append(pos).append(",\n");
            sb.append('"').append(a, 0, n).append("\\000\"\n");
            pos = Math.addExact(pos, n + 1);
            for (int k = first; k < end; k++) {
                String name = names.get(k);
                offsets.append(pos).append(",\n");
                sb.append('"').append(name, n, name.length()).append("\\000\"\n");
                pos = Math.addExact(pos, name.length() - n + 1);
            }
        }
        sb.append("\"\";\nstatic const uint32_t prefixes[] = {\n").append(prefixes)
            .append("0};\nstatic const uint32_t offsets[] = {\n").append(offsets)
            .append("0};\nstatic const void* const addresses[] = {\n");
        for (int k = 0; k < names.size(); k++) sb.append("(const void*)&s").append(k).append(",\n");
        sb.append("0};\n").append("""
            void* __jnative_self_symbol(const char* name) {
                size_t lo = 0, hi = %d;
                while (lo < hi) {
                    size_t mid = lo + (hi - lo) / 2;
                    const char* prefix = pool + prefixes[mid / %d];
                    size_t n = strlen(prefix);
                    int cmp = strncmp(name, prefix, n);
                    if (!cmp) cmp = strcmp(name + n, pool + offsets[mid]);
                    if (!cmp) return (void*)addresses[mid];
                    if (cmp < 0) hi = mid;
                    else lo = mid + 1;
                }
                return NULL;
            }
            """.formatted(names.size(), block));
    }

    /**
     * Scans one C source file for {@code "fn_..."} and
     * {@code "__jnative_fn_..."} string literals and records every match in
     * {@code out}.
     *
     * <p>The scan runs on the comment-stripped text, so a symbol mentioned
     * only in a comment is not picked up. String literals themselves are
     * preserved verbatim, so a symbol referenced from a {@code #define}
     * (as {@code Perf.c} does) is found even when the {@code #define} and
     * its {@code dlsym} call site are on separate physical lines.</p>
     *
     * <p>False positives — a string that happens to look like a mangled
     * symbol but is not actually passed to {@code dlsym} — are filtered out
     * by the {@code definedFunctions.contains(literal)} check at the call
     * site. So a string that ends up in {@code out} but is not a real
     * function simply does not make it into the {@code .def} file.</p>
     */
    private static void scanFnLiterals(Path cFile, Set<String> out) {
        String content;
        try {
            content = Files.readString(cFile);
        } catch (IOException e) {
            return;
        }
        content = stripCComments(content);

        final int n = content.length();
        int i = 0;
        while ((i = content.indexOf('"', i)) >= 0) {
            int after = i + 1;
            String prefix = null;
            if (content.startsWith("fn_", after)) {
                prefix = "fn_";
            } else if (content.startsWith("__jnative_fn_", after)) {
                prefix = "__jnative_fn_";
            }
            if (prefix == null) {
                i = after;
                continue;
            }
            int j = after;
            while (j < n) {
                char c = content.charAt(j);
                if ((c >= 'a' && c <= 'z')
                    || (c >= 'A' && c <= 'Z')
                    || (c >= '0' && c <= '9')
                    || c == '_') {
                    j++;
                } else {
                    break;
                }
            }
            if (j > after && j < n && content.charAt(j) == '"') {
                out.add(content.substring(after, j));
            }
            i = Math.max(j, after);
        }
    }

    /**
     * Removes C and C++ comments from {@code src} while leaving every string
     * and character literal intact. A string literal that happens to contain
     * {@code //} or {@code /*} must not be treated as a comment, which is why
     * the scan enters string and character literals before it looks at the
     * first two characters of the current position.
     */
    private static String stripCComments(String src) {
        StringBuilder out = new StringBuilder(src.length());
        final int n = src.length();
        int i = 0;
        while (i < n) {
            char quote = src.charAt(i);
            if (quote == '/' && i + 1 < n && src.charAt(i + 1) == '/') {
                while (i < n && src.charAt(i) != '\n') i++;
                continue;
            }
            if (quote == '/' && i + 1 < n && src.charAt(i + 1) == '*') {
                i += 2;
                while (i + 1 < n && !(src.charAt(i) == '*' && src.charAt(i + 1) == '/')) {
                    i++;
                }
                i += 2;
                continue;
            }
            if (quote == '"' || quote == '\'') {
                out.append(src.charAt(i++));
                while (i < n) {
                    char ch = src.charAt(i);
                    out.append(ch);
                    i++;
                    if (ch == '\\' && i < n) {
                        out.append(src.charAt(i++));
                    } else if (ch == quote) {
                        break;
                    }
                }
                continue;
            }
            out.append(quote);
            i++;
        }
        return out.toString();
    }

    // =====================================================================
    //  Linker flags
    // =====================================================================

    private static void appendLinkerLibraries(List<String> linkCmd,
                                              TargetPlatform target) {
        if (target.isWindows()
            && target.triple().toLowerCase(Locale.ROOT).contains("-msvc")) {
            linkCmd.add("-Wl,/subsystem:console");
            linkCmd.add("-Wl,/opt:ref");
            linkCmd.add("-ldbghelp");
            linkCmd.add("-lws2_32");
            linkCmd.add("-liphlpapi");
            linkCmd.add("-lpsapi");
            linkCmd.add("-ladvapi32");
            return;
        }

        if (target.isWindows()) {
            linkCmd.add("-mconsole");
            linkCmd.add("-Wl,--subsystem,console");
            linkCmd.add("-static-libgcc");
            linkCmd.add("-Wl,--gc-sections");
            linkCmd.add("-lm");
            linkCmd.add("-Wl,-Bstatic");
            linkCmd.add("-lwinpthread");
            linkCmd.add("-Wl,-Bdynamic");
            linkCmd.add("-ldbghelp");
            linkCmd.add("-lws2_32");
            linkCmd.add("-liphlpapi");
            linkCmd.add("-lpsapi");
            linkCmd.add("-ladvapi32");
            return;
        }

        if (target.isDarwin()) {
            linkCmd.add("-Wl,-export_dynamic");
            linkCmd.add("-lpthread");
            linkCmd.add("-lm");
            return;
        }

        linkCmd.add("-rdynamic");
        linkCmd.add("-lpthread");
        linkCmd.add("-ldl");
        linkCmd.add("-lm");
        // 64-bit values are atomic only through this library where a structure does not align them.
        if (target.is32Bit()) linkCmd.add("-latomic");
    }

    // =====================================================================
    //  Native library discovery
    // =====================================================================

    @Override
    public List<Path> collectNativeLibraries(Module module,
                                             DependencyResolver resolver,
                                             TargetPlatform target)
        throws IOException {
        BuildWorkspace workspace = BuildWorkspace.create(Runtime.getRuntime().availableProcessors());
        try {
            List<Path> nativeLibraries = collectNativeLibraries(
                module, resolver.getScannedJars(), target, workspace.path());
            if (nativeLibraries.isEmpty()) {
                workspace.close();
                return nativeLibraries;
            }
            workspace.retainUntilShutdown();
            return nativeLibraries;
        } catch (IOException | RuntimeException failure) {
            try {
                workspace.close();
            } catch (IOException cleanupFailure) {
                failure.addSuppressed(cleanupFailure);
            }
            throw failure;
        }
    }

    private List<Path> collectNativeLibraries(Module module, List<Path> classpath,
                                              TargetPlatform target, Path extractDir) throws IOException {

        boolean usesJni = false;
        List<? extends io.github.kubyk01.domain.ir.Function> jnLoop26 = module.getFunctions();
        for (io.github.kubyk01.domain.ir.Function f : jnLoop26) {
            if (f.isJniNative()) {
                usesJni = true;
                break;
            }
        }
        if (!usesJni) return List.of();

        Files.createDirectories(extractDir);
        List<Path> result = new ArrayList<>();
        Set<Path> jars = new LinkedHashSet<>(classpath);
        for (Path jar : jars) {
            extractNativeLibraries(jar, target, extractDir, result);
        }
        Collections.sort(result);
        return result;
    }

    private void extractNativeLibraries(Path jar, TargetPlatform target,
                                        Path extractDir, List<Path> out) throws IOException {
        String suffix = target.nativeLibrarySuffix();
        try (JarFile jf = new JarFile(jar.toFile())) {
            Enumeration<JarEntry> entries = jf.entries();
            while (entries.hasMoreElements()) {
                JarEntry e = entries.nextElement();
                String n = e.getName();
                String base = n.substring(n.lastIndexOf('/') + 1);
                String lower = base.toLowerCase(Locale.ROOT);
                if (e.isDirectory() || !(lower.endsWith(suffix)
                    || suffix.equals(".so") && lower.matches(".*\\.so(?:\\.[0-9]+)+"))) continue;
                if (!matchesTargetArch(n, target)) continue;
                if (!matchesTargetOs(n, target)) continue;
                Path dest = extractDir.resolve(base);
                byte[] bytes;
                try (InputStream is = jf.getInputStream(e)) {
                    bytes = is.readAllBytes();
                }
                if (!elfMatchesTarget(bytes, target)) continue;
                if (Files.exists(dest)) {
                    if (!Arrays.equals(Files.readAllBytes(dest), bytes)) {
                        throw new IOException("Conflicting native library " + base + " in " + jar);
                    }
                    continue;
                }
                Files.write(dest, bytes);
                out.add(dest);
                log.info("Extracted native library {} from {}", base, jar.getFileName());
            }
        }
    }

    private static final Map<String, List<String>> ARCH_ALIASES = Map.of(
        "x86_64", List.of("x86_64", "amd64", "x64"),
        "aarch64", List.of("aarch64", "arm64", "aarch_64"),
        "i686", List.of("i686", "i386", "x86", "x86_32"),
        "arm", List.of("arm", "armv7", "armhf", "arm32"),
        "ppc64le", List.of("ppc64le"),
        "s390x", List.of("s390x"),
        "riscv64", List.of("riscv64"),
        "loongarch64", List.of("loongarch64"));

    private static final Map<String, List<String>> OS_ALIASES = Map.of(
        "linux", List.of("linux"),
        "android", List.of("android"),
        "darwin", List.of("darwin", "mac", "macos", "macosx", "osx"),
        "windows", List.of("windows", "win", "win32", "win64", "mingw"),
        "freebsd", List.of("freebsd"),
        "openbsd", List.of("openbsd"),
        "netbsd", List.of("netbsd"),
        "sunos", List.of("sunos", "solaris"),
        "aix", List.of("aix"));

    private static String targetOs(TargetPlatform target) {
        String t = target.triple().toLowerCase(Locale.ROOT);
        if (t.contains("android")) return "android";
        if (t.contains("linux")) return "linux";
        if (target.isDarwin() || t.contains("darwin") || t.contains("macos") || t.contains("apple")) return "darwin";
        if (target.isWindows() || t.contains("windows") || t.contains("mingw") || t.contains("msvc")) return "windows";
        if (t.contains("freebsd")) return "freebsd";
        if (t.contains("openbsd")) return "openbsd";
        if (t.contains("netbsd")) return "netbsd";
        if (t.contains("solaris") || t.contains("sunos")) return "sunos";
        if (t.contains("aix")) return "aix";
        return null;
    }

    private static boolean matchesTargetOs(String entry, TargetPlatform target) {
        String os = targetOs(target);
        if (os == null) return true;
        String[] tokens = entry.toLowerCase(Locale.ROOT).split("[/\\\\.\\-_]");
        boolean sawOs = false;
        for (Map.Entry<String, List<String>> o : OS_ALIASES.entrySet()) {
            List<? extends String> jnLoop29 = o.getValue();
            for (String alias : jnLoop29) {
                for (String t : tokens) {
                    if (!t.equals(alias)) continue;
                    if (o.getKey().equals(os)) {
                        if (!os.equals("linux") || !containsToken(tokens, OS_ALIASES.get("android"))) return true;
                    }
                    sawOs = true;
                }
            }
        }
        return !sawOs;
    }

    private static boolean containsToken(String[] tokens, List<String> aliases) {
        for (String t : tokens) {
            if (aliases.contains(t)) return true;
        }
        return false;
    }

    private record ElfArch(int elfClass, int elfData, int machine) {}

    private static final Map<String, ElfArch> ELF_ARCHES = Map.of(
        "x86_64", new ElfArch(2, 1, 62),
        "aarch64", new ElfArch(2, 1, 183),
        "i686", new ElfArch(1, 1, 3),
        "arm", new ElfArch(1, 1, 40),
        "ppc64le", new ElfArch(2, 1, 21),
        "ppc64", new ElfArch(2, 2, 21),
        "s390x", new ElfArch(2, 2, 22),
        "riscv64", new ElfArch(2, 1, 243),
        "loongarch64", new ElfArch(2, 1, 258));

    private static String targetArch(TargetPlatform target) {
        String arch = target.triple().split("-")[0].toLowerCase(Locale.ROOT);
        if (arch.matches("i[3-6]86")) return "i686";
        if (arch.equals("arm64")) return "aarch64";
        if (arch.equals("amd64")) return "x86_64";
        if (arch.startsWith("arm")) return "arm";
        if (arch.equals("powerpc64le")) return "ppc64le";
        if (arch.equals("powerpc64")) return "ppc64";
        return arch;
    }

    private static boolean elfMatchesTarget(byte[] bytes, TargetPlatform target) {
        if (bytes.length < 20 || bytes[0] != 0x7f || bytes[1] != 'E' || bytes[2] != 'L' || bytes[3] != 'F') {
            return true;
        }
        int elfClass = bytes[4] & 0xff;
        int elfData = bytes[5] & 0xff;
        int osAbi = bytes[7] & 0xff;
        int machine = elfData == 2
            ? ((bytes[18] & 0xff) << 8) | (bytes[19] & 0xff)
            : ((bytes[19] & 0xff) << 8) | (bytes[18] & 0xff);

        ElfArch expected = ELF_ARCHES.get(targetArch(target));
        if (expected != null
            && (elfClass != expected.elfClass()
            || elfData != expected.elfData()
            || machine != expected.machine())) {
            return false;
        }

        String os = targetOs(target);
        if (os == null) return true;
        return switch (os) {
            case "linux", "android" -> osAbi == 0 || osAbi == 3;
            case "freebsd" -> osAbi == 0 || osAbi == 9;
            case "netbsd" -> osAbi == 0 || osAbi == 2;
            case "openbsd" -> osAbi == 0 || osAbi == 12;
            case "sunos" -> osAbi == 0 || osAbi == 6;
            case "aix" -> osAbi == 0 || osAbi == 7;
            default -> true;
        };
    }

    private static boolean matchesTargetArch(String entry, TargetPlatform target) {
        String arch = target.triple().split("-")[0].toLowerCase(Locale.ROOT);
        if (arch.matches("i[3-6]86")) arch = "i686";
        if (arch.startsWith("arm") && !arch.equals("arm64")) arch = "arm";
        if (arch.equals("arm64")) arch = "aarch64";
        String[] tokens = entry.toLowerCase(Locale.ROOT).split("[/\\\\.-]");
        String matched = null;
        for (Map.Entry<String, List<String>> a : ARCH_ALIASES.entrySet()) {
            List<? extends String> jnLoop33 = a.getValue();
            for (String alias : jnLoop33) {
                for (String t : tokens) {
                    if (t.equals(alias) || t.endsWith("_" + alias)) {
                        if (a.getKey().equals(arch)) return true;
                        matched = a.getKey();
                    }
                }
            }
        }
        return matched == null;
    }

    // =====================================================================
    //  Native library bundling
    // =====================================================================

    private List<Path> resolveNativeLoadOrder(List<Path> roots, TargetPlatform target) {
        Set<Path> dirs = new LinkedHashSet<>();
        for (Path lib : roots) {
            Path parent = lib.toAbsolutePath().getParent();
            if (parent != null) dirs.add(parent);
        }
        LinkedHashSet<Path> ordered = new LinkedHashSet<>();
        Set<Path> visiting = new HashSet<>();
        for (Path lib : roots) {
            visitNativeLibrary(lib.toAbsolutePath(), dirs, target, ordered, visiting);
        }
        return new ArrayList<>(ordered);
    }

    private void visitNativeLibrary(Path lib, Set<Path> dirs, TargetPlatform target,
                                    LinkedHashSet<Path> ordered, Set<Path> visiting) {
        if (ordered.contains(lib) || !visiting.add(lib)) return;
        Set<String> needed;
        try {
            needed = target.isWindows()
                ? PeSymbolReader.readImportedLibraries(lib)
                : ElfSymbolReader.readNeededLibraries(lib);
        } catch (IOException e) {
            log.warn("Could not read dependencies of {}: {}", lib, e.getMessage());
            needed = Set.of();
        }
        for (String soname : needed) {
            if (soname.startsWith("/") || soname.contains("\\")) continue;
            Path dep = findBundledDependency(soname, dirs, target);
            if (dep != null) {
                visitNativeLibrary(dep.toAbsolutePath(), dirs, target, ordered, visiting);
            }
        }
        ordered.add(lib);
    }

    private static Path findBundledDependency(String soname, Set<Path> dirs, TargetPlatform target) {
        for (Path dir : dirs) {
            Path candidate = dir.resolve(soname);
            if (Files.isRegularFile(candidate)) return candidate;
            if (target.isWindows()) {
                try (var stream = Files.list(dir)) {
                    Path match = stream
                        .filter(p -> p.getFileName().toString().equalsIgnoreCase(soname))
                        .findFirst().orElse(null);
                    if (match != null) return match;
                } catch (IOException ignored) {
                }
            }
        }
        return null;
    }

    // =====================================================================
    //  Referenced native classes
    // =====================================================================

    private Set<String> collectReferencedNativeClasses(Module module,
                                                       DependencyResolver resolver) {
        Set<String> result = new HashSet<>();
        List<? extends String> jnLoop39 = new ArrayList<>(resolver.getClassMap().keySet());
        for (String cls : jnLoop39) {
            if (!hasNativeSupport(cls)) continue;
            ClassNode cn = resolver.getClassNode(cls);
            if (cn == null || cn.isExternal()) continue;
            List<? extends MethodNode> jnLoop40 = cn.getMethods();
            for (MethodNode mn : jnLoop40) {
                if (!mn.isNative()) continue;
                String nativeName = "__jnative_" + LlvmRuntime.mangleMethod(
                    cls, mn.getName(), mn.getDescriptor());
                if (module.getFunction(nativeName) != null) {
                    result.add(cls);
                    break;
                }
            }
        }
        return result;
    }

    private static String sanitizeForObjName(String name) {
        StringBuilder sb = new StringBuilder(name.length());
        for (int i = 0; i < name.length(); i++) {
            char c = name.charAt(i);
            if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z')
                || (c >= '0' && c <= '9') || c == '.' || c == '_' || c == '-') {
                sb.append(c);
            } else {
                sb.append('_');
            }
        }
        return sb.toString();
    }

    private static List<String> extraFlags(String variable) {
        String value = System.getenv(variable);
        if (value == null || value.isBlank()) return List.of();
        return List.of(value.trim().split("\\s+"));
    }
}
