# JNative

**Ahead-of-Time Compiler from JVM Bytecode to Native Executable with Static Lifetime Management**

## Idea

JNative compiles JAR and CLASS files directly into native executables without a JVM or garbage collector. For many application patterns, object lifetimes can be determined statically, allowing us to manage memory deterministically -like in Rust- but on top of Java/Kotlin/Scala bytecode.

**The core idea:**

```text
.class/.jar → bytecode analysis → lifetime analysis → destructor insertion → LLVM IR → native executable
```

No JVM. No GC pauses. No runtime interpreter overhead.

## How It Works

1. **Dependency resolution** — Reads `.class` files, plain JARs, directory trees, and Spring Boot fat JARs. Nested JARs are indexed lazily.
2. **Class analysis** — Loads every class of the input, its dependencies and the whole JDK module image, and puts all of them (every method, field and constructor) into the build, so `Class.forName` and reflection work for any class that is in the build. Pre-generates JDK proxy classes for annotation types, Spring Data repositories and `proxy-config.json` entries.
3. **Bytecode to SSA IR** — Converts the JVM stack machine into basic blocks and static single-assignment (SSA) form. Handles `JSR`/`RET`, try/catch, monitor enter/exit, and polymorphic signatures explicitly.
4. **Analysis pipeline** — Runs fixed-point interprocedural points-to/alias, escape, and lifetime analyses on a shared scheduler sized by `--cores`.
5. **Initialization scheduling** — Topologically sorts `<clinit>` bodies and `System.initPhase1/2/3` according to field-writer-before-reader dependencies. Cyclic groups use lazy-triggered initialization; independent groups at the same level can initialize in parallel at startup.
6. **Destructor insertion** — Inserts destructor calls at each allocation's last use. For heap-escaped sites, pairs cleanup with nulling the containing field so later overwrite instrumentation does not double-free.
7. **Optimizations** — Performs scalar replacement of stack-escaping objects, dead-destructor elimination, and destructor inlining while preserving cycle safety through `__jnative_free`'s static-range check and shutdown guard.
8. **LLVM IR generation** — Groups class bodies with a default limit of 1 MiB and global definitions with a target of 8 MiB per unit before declarations are added. Each global definition stays intact so runtime tables retain their layout. Files include only the type definitions, externs, and function declarations they reference.
9. **Native compile and link** — Compiles C and LLVM IR translation units in parallel, scheduling larger sources first. With ThinLTO enabled, JNative combines bitcode and native objects using `clang -flto=thin -fuse-ld=lld`.

## Supported Languages

JNative operates on JVM bytecode and can target code produced by:

- Java
- Kotlin
- Scala
- Groovy

## Prerequisites

- **JDK 21+** to run the JNative CLI.
- **Clang** (primary) or **GCC** (fallback) to compile the C runtime and LLVM IR.

## Target platforms

The target is selected with `--target` and/or `--data-layout`, or auto-detected from `os.name` and `os.arch`.

| Family | Known target triples |
| --- | --- |
| x86-64 | `x86_64-pc-linux-gnu`, `x86_64-pc-windows-msvc`, `x86_64-apple-darwin`, `x86_64-unknown-freebsd` and variants |
| AArch64 / arm64 | `aarch64-unknown-linux-gnu`, `arm64-apple-darwin`, `aarch64-pc-windows-msvc` |
| i686 | `i686-pc-linux-gnu`, `i686-pc-windows-msvc`, `i386-*` |
| RISC-V | `riscv64-unknown-linux-gnu` |
| POWER | `powerpc64le-unknown-linux-gnu`, `powerpc64-unknown-linux-gnu` |
| s390x | `s390x-ibm-linux-gnu` |
| ARMv7 | `armv7-unknown-linux-gnueabihf` |

These triples select LLVM data layouts. Building an executable also requires a matching LLVM backend, target JDK, system libraries and linker. Use `--data-layout` to override the default layout.

Every glibc Linux, MSVC Windows and macOS target in the table is built with JIT and hot reload. All but three optimize groups of methods from the whole program. macOS, big-endian POWER and 32-bit Windows only optimize the methods of the application.

| Target | Needs |
| --- | --- |
| Linux | nothing on x86-64, AArch64 and s390x, where the program contains LLVM; elsewhere LLVM 23 or newer as `libLLVM` at run time, or LLVM 19 or newer when built with `-Djnative.jit=application` |
| Windows x64 and ARM64 | `%ProgramFiles%\LLVM\bin\LLVM-C.dll` of LLVM 23 or newer at run time |
| Windows i686 | a 32-bit LLVM library, named by `JN_LLVM_LIBRARY`; the official installation has none |
| macOS | an SDK in `JNATIVE_SYSROOT` when you build on another system; Homebrew's `llvm` at run time |
| POWER and s390x | a Clang with these backends, which the official Windows installation lacks |
| Big-endian POWER | GNU ld for `powerpc64-linux-gnu`; LLD does not support this ABI, so there is no LTO |

A program without a usable LLVM library keeps its ahead-of-time code. Set `JN_LLVM_LIBRARY` to choose another library.

A test program with exceptions, virtual calls, objects and texts was checked against Java on these targets, with the JIT on and off, and with a reload there and back:

| Target | Checked |
| --- | --- |
| Linux x86-64 and i686, Windows x64 and i686 | on real hardware |
| Linux AArch64, ARMv7, RISC-V, POWER (both byte orders), s390x | in QEMU |
| Windows ARM64 | in QEMU with Wine |
| macOS (both processors) | only compiled and linked, **never run** |

The Java heap is limited to 32 GB, on 32-bit targets to what the address space holds.

## Usage

```bash
# Inspect a JAR or CLASS file
java -jar jnative.jar inspect app.jar
java -jar jnative.jar inspect --bytecode Main.class

# Build a native executable; infer the entry class from the JAR Main-Class manifest
java -jar jnative.jar analyze app.jar

# Choose the entry point and output, and dump analysis results
java -jar jnative.jar analyze app.jar \
    --entry com.example.Main \
    --output myapp \
    --alias --escape --lifetime --destructor

# Cross-compile for the Windows
java -jar jnative.jar analyze app.jar \
    --entry com.example.Main \
    --target x86_64-pc-windows-msvc \
    -O3

# Generate LLVM IR without compiling or linking
java -jar jnative.jar analyze app.jar --entry com.example.Main --no-compile
```

## Adding to Your Project

JNative is a Maven plugin published to Maven Central. Add it to the `pom.xml` of the project you want to compile:

```xml
<properties>
  <jnative.version>0.0.1</jnative.version>
</properties>

<build>
  <plugins>
    <plugin>
      <groupId>io.github.kubyk01</groupId>
      <artifactId>JNative</artifactId>
      <version>${jnative.version}</version>
      <executions>
        <execution>
          <goals>
            <goal>analyze</goal>
          </goals>
        </execution>
      </executions>
      <configuration>
        <entryClass>com.example.Main</entryClass>
      </configuration>
    </plugin>
  </plugins>
</build>
```

Then run:

```bash
mvn package
```

The plugin reads the project JAR built at `target/<finalName>.jar` and writes the native executable next to it. All options from the table below are available as configuration elements (`<entryClass>`, `<outputFile>`, `<optimizationLevel>`, `<target>`, ...) or as `-Djnative.*` properties, for example `-Djnative.optimization-level=3`.

The analysis runs in a separate JVM sized to 70% of the memory available to the JVM by default (`-XX:MaxRAMPercentage=70`). Override the percentage with `<ramPercent>` (`-Djnative.ram-percent=50`) or pin a fixed heap in gigabytes with `<ramGb>` (`-Djnative.ram-gb=8`); `ramGb` takes precedence. The limit is the JVM heap, so the JVM must be started with container support (the default) for the percentage to follow a container limit.

To use JNative without Maven, download `JNative-0.0.1.jar` from the [releases](https://github.com/Kubyk01/JNative/releases) and run the CLI as shown in [Usage](#usage).

## Commands

### `inspect`

```bash
jnative inspect <file.jar|.class> [--bytecode]
```

Prints the class list, methods, and fields. `--bytecode` adds a per-method disassembly.

### `analyze`

```bash
jnative analyze <file.jar|dir|.class> [options]
```

Builds a native executable. With `--no-compile`, JNative writes the compilation units and skips native compilation and linking.

The embedded runtime omits `lib/src.zip`, `lib/ct.sym` and `lib/jvm.lib` by default. Pass `-Djnative.embedDevelopmentFiles=true` before `-jar` if the application reads these files. To embed a smaller module set, set `-Djnative.runtimeImageHome=<path>` to a compatible jlink image for the same target and JDK version. Include modules required by reflection and service loading. Analysis still uses the full target JDK.

On Windows, set the environment variable `JN_RC_STATS` to a positive interval in seconds to print live allocation counts, usable bytes, queued zero-count objects, reconciliation activity and cycle collection counts to stderr. These counters cover JNative's managed heap. Leave the variable unset during latency measurements.

On Windows and Linux, a background worker reconciles zero-count objects and collects dead cycles. If the worker cannot start, application threads handle reconciliation. Threads still acknowledge root snapshots at safepoints.

Windows selectors reuse their WSAPoll buffers. Set `JNATIVE_IOCP=1` before starting the executable to use Winsock socket notifications on a completion port. This requires Windows SDK headers with socket notification support and an OS that exports `ProcessSocketNotifications`. Use this mode only when each socket belongs to a single selector, as described in [Microsoft's socket notification documentation](https://learn.microsoft.com/en-us/windows/win32/api/winsock2/nf-winsock2-processsocketnotifications). Unsupported registrations or an unavailable API trigger a fallback to WSAPoll.

Generated IR goes in `target/generated-jnative`, relative to the current working directory. Temporary bodies stay in `target/generated-jnative/.jnative-spool` until generation finishes successfully. Native compiler workspaces, including extracted C sources and object files, are created under `target/generated-jnative/.temp` and removed after each build. Set the JVM property `-Djnative.llvmUnitBytes=<bytes>` before `-jar` to change the class-body grouping limit, or use `0` for one unit per class.

| Option | Description |
| --- | --- |
| `--entry` | Fully qualified entry class. For a JAR, defaults to the manifest's `Main-Class`. |
| `--method` | Entry method name (default: `main`). |
| `--descriptor` | Entry method descriptor (default: `([Ljava/lang/String;)V`). |
| `--output` | Output file. By default, the input filename with `.jar`/`.class` stripped, next to the input; appends `.exe` for Windows targets. For example, `Test.jar` becomes `Test` or `Test.exe`. |
| `--no-compile` | Generate LLVM IR and any target-specific assembly without compiling or linking. |
| `--include-system` | Include JDK classes and methods in analysis dumps. |
| `--classes` | Show user classes and methods in the build. |
| `--alias` | Show alias-analysis points-to sets. |
| `--escape` | Show per-site escape status. |
| `--lifetime` | Show destruction points. |
| `--destructor` | Show destructor insertion. |
| `--reachability` | Show classes and methods reachable from the selected entry point. |
| `--reachability-enable` | Run reachability analysis without showing its results. |
| `--all` | Equivalent to `--classes --alias --escape --lifetime --destructor --reachability`. |
| `--debug-name` | Restrict analysis output to items whose names contain this substring. |
| `--cores` | Maximum CPU cores. `0` (default) uses `Runtime.availableProcessors()`. Controls parallel analysis, compilation, and linking. |
| `-O` | Optimization level `0`–`3` (default 2), applied during compilation and LTO linking. Use `-flto=none` to disable LTO. |
| `--target` | LLVM target triple; auto-detected from the build host if omitted. |
| `--data-layout` | Override the data layout derived from `--target`. |

### Optimized builds

JNative uses the target JDK's existing runtime image by default. Use `-flto=thin` (default), `-flto=full` or `-flto=none` to select the LTO mode independently of the embedded image.

On Windows x64, keep `_ref_fixups.s` alongside the LLVM units when linking manually. It encodes pairs of 32-bit image-relative offsets. Use `-Djnative.absoluteFixups=true` to generate the portable pointer table instead.

### Runtime optimization and hot reload

Builds with ThinLTO optimize frequently used methods in the background by default. No recorded profile is required. Allow time under load for compilation before comparing steady-state performance. Use `JN_JIT_LOG=1` to see when optimized code is installed and `JN_JIT=off` to disable runtime compilation. Pass `-Djnative.jit=off` before `-jar` at build time to omit the JIT and hot reload.

Hot reload stays opt-in. Build with `--snapshot`, then start the executable with `JN_RELOAD=on`. The JIT can stay enabled during reload.

```sh
java -jar jnative.jar analyze app.jar --target aarch64-unknown-linux-gnu -flto=thin --snapshot --output app
JN_RELOAD=on JN_JIT_LOG=1 ./app
java -jar jnative.jar reload --snapshot app --class classes/example/Service.class
```

Use the same JNative JAR for both commands. A reload can change method bodies, with new texts and calls to library methods that the program did not use before, and can add private and static methods. It refuses changes to fields, superclasses, annotations, lambdas and static initializers. Active calls finish in their previous version. A program that was restarted takes the newest patch as well.

The CLI checks the executable against its snapshot and sends the update over a local channel that only the same user can open: a named pipe on Windows, otherwise a Unix socket (`JN_RELOAD_SOCKET` sets its path). Run one reload-enabled instance per snapshot. Only enable reload for trusted development builds. To update a program on another machine, write the patch to a file with `--output`.

`JN_JIT_CACHE` keeps the code of methods that are compiled one by one (`JN_JIT_REGIONS=off`), groups are not stored. `JN_JIT=cache-only` loads only this code. `reload --verify` compares the patched program with a full build.

Pass `-Djnative.jit=application` before `-jar` at build time for a smaller program whose JIT leaves out the libraries. macOS, big-endian POWER and 32-bit Windows always work this way: once an application method reaches 10,000 calls, a background worker optimizes all methods of the application at O3. Library methods keep their ahead-of-time code. With `--reachability-enable`, reflection cannot call a library method that only the changed code uses.

In PowerShell, build and run the original application.

```powershell
java -jar jnative.jar analyze app.jar --target x86_64-pc-windows-msvc -flto=thin --snapshot --output app.exe
$env:JN_RELOAD = "on"
$env:JN_JIT_LOG = "1"
.\app.exe
```

In another terminal under the same Windows account, send a recompiled class.

```powershell
java -jar jnative.jar reload --snapshot app.exe --class .\classes\example\Service.class
```

### Profile-guided optimization

Use Clang with its profiling runtime and a matching `llvm-profdata`. Store profiles outside the generated output tree. For example, in PowerShell from the directory containing both JARs, build an instrumented executable.

```powershell
java "-Djnative.pgoGenerate=profiles" -jar jnative.jar analyze app.jar -O3 --output train.exe
.\train.exe
```

Exercise representative requests and allow normal process shutdown so LLVM writes the raw profile. Merge only the profiles for this application and rebuild with the same inputs, target and optimization level.

```powershell
llvm-profdata merge -o app.profdata profiles
java "-Djnative.pgoUse=app.profdata" -jar jnative.jar analyze app.jar -O3 --output app.exe
```

The recording also notes which classes each virtual call, interface call and type check meets, in a `.receivers` file next to the raw profile. `llvm-profdata merge` puts both into the same `app.profdata`. A call that nearly always meets one or two classes then compares the class first, so the linker can inline the method, and safepoint polls move to the methods that ran least. This needs `-flto=thin` or `-flto=full`.

### Linker settings

By default, the linker and LTO backends use the full `--cores` limit. To cap only LTO links, set `-Djnative.ltoJobs=N` before `-jar` with a positive integer. With ThinLTO, JNative compiles data-only global units (`_globals*.data.ll`) and the Windows self-symbol lookup table directly to native objects. This keeps large tables out of the ThinLTO index. Global units containing functions still use ThinLTO.

ThinLTO links use a persistent LLD cache. By default, its root is `target/generated-jnative/.jnative-thinlto-cache`, which JNative preserves while clearing generated output. The root contains separate entries for each target triple and compiler identity. Set the JVM property `-Djnative.thinLtoCacheDir=<path>` before `-jar` to choose another cache root. LLD prunes the cache on links using `cache_size=25%` by default; set `-Djnative.thinLtoCachePolicy=<policy>` to use another [LLD cache policy](https://clang.llvm.org/docs/ThinLTO.html#cache-pruning). These settings apply to ThinLTO links only.

For Windows MSVC targets, JNative passes the worker count directly to `lld-link` through `/threads:N` and `/opt:lldltojobs=N`, and the LTO optimization level through `/opt:lldlto=N`. This avoids relying on Clang to forward `-flto-jobs` or `-O` to the MSVC linker; see [LLVM's ThinLTO parallelism documentation](https://clang.llvm.org/docs/ThinLTO.html#controlling-backend-parallelism).

## What Works

The following features are implemented, subject to application-specific constraints:

- **Language constructs:** classes, interfaces, inheritance, polymorphism, erased generics, lambdas, and method references.
- **Objects and fields:** object allocation, field access, static fields, and arrays including multidimensional arrays.
- **Synchronization:** `synchronized`, `wait`, `notify`, and `notifyAll`.
- **Exception handling:** `try`/`catch`/`finally` via `setjmp`/`longjmp` with typed catch dispatch. Exceptions carry diagnostic messages and are matched against `@__type_info_*` vtables, allowing a `catch (IOException)` to catch a runtime-created `FileNotFoundException`.
- **Strings and dynamic calls:** compact-string literals (LATIN1 or UTF-16BE according to content), `invokedynamic` for `LambdaMetafactory` and `StringConcatFactory`, and string concatenation.
- **Type operations:** `instanceof` and `checkcast`.
- **Reflection:** for every class in the build (input, dependencies, JDK):
    - `Class.forName` and `ClassLoader.loadClass` with any class name.
    - `Class.getMethod`, `getDeclaredMethod`, `getConstructor`, `getDeclaredConstructor`, `getField`, `getDeclaredField`, and `newInstance`.
    - `Method.invoke` and `Constructor.newInstance`.
    - `MethodHandles.Lookup.findStatic`, `findVirtual`, `findSpecial`, `findConstructor`, `findGetter`, `findSetter`, `findStaticGetter`, `findStaticSetter`, `findVarHandle`, and `findStaticVarHandle`.
    - `jdk.internal.misc.Unsafe.objectFieldOffset` and `allocateInstance`.
- **GraalVM-compatible metadata:** `proxy-config.json` under `META-INF/native-image/` declares extra JDK proxy interface sets; reflection, JNI and resource configs are not needed because everything is included.
- **Spring Boot:** lazily indexes nested JARs under `BOOT-INF/lib/` and loads individual classes on demand.
- **Concurrency:** `java.lang.Thread` runs on real pthreads, with support for `start`, `join`, `interrupt`, `park`/`unpark`, daemon and priority flags, thread names, context class loaders, and stack-trace-style thread enumeration.
- **Array copying:** `System.arraycopy`, including typed fast paths for `byte[]`, `char[]`, and `int[]`.
- **Compression and checksums:** `java.util.zip.Inflater` through a self-contained DEFLATE decoder without a `libz` dependency, and `java.util.zip.CRC32`.
- **Other runtime APIs:** `SecureRandom` (SHA1PRNG via `sun.security.provider.SecureRandom`), `TimeZone` (offset-form ID fallback), `MappedMemoryUtils`, and `jdk.internal.perf.Perf`.
- **File I/O:** regular file I/O through per-class C overrides for `FileInputStream`, `FileOutputStream`, `RandomAccessFile`, and `UnixFileSystem`.
- **Networking:** `Inet4Address`, `Inet6Address`, `InetAddress`, and `NetworkInterface`, including interface enumeration and reverse lookups.
- **Reflection mirrors:** `Class.getDeclaredMethods0`, `getDeclaredFields0`, and `getDeclaredConstructors0` construct real `Field`, `Method`, and `Constructor` mirrors with populated `parameterTypes`, `exceptionTypes`, and root fields, supporting `Executable.sharedToString` and `ReflectionData` without null-pointer failures.
- **Resources and time zones:** embeds every non-`.class` resource in the target JDK's `java.base` module and its `lib/tzdb.dat`, served through `Class.getResourceAsStream` and `FileInputStream` for `/lib/tzdb.dat`.
- **Ownership cleanup:** stack objects release owned fields on frame exit and exception unwinding. Reference-counted storage is released after the last strong owner and outstanding local borrows disappear.
- **Core system APIs:** `System.out`, `System.err`, `System.in`, `System.getProperties`, `System.setProperty`, `System.currentTimeMillis`, `System.nanoTime`, `System.identityHashCode`, and `System.exit`.

Distribute the executable alone. Application resources, classpath archives, discovered JNI libraries, and the target JDK's `release`, `conf/`, `lib/`, and available `legal/` trees are embedded as binary data. No `<executable>.classpath`, `<executable>.runtime`, or companion JNI libraries are generated or required. Spring Boot classes and dependency JARs retain their classpath order, including duplicate resource names in separate archives. The executable does not require an installed JDK, JVM, or `libz`.

At startup, JDK filesystem APIs and the OS library loader use files materialized from the executable in a private temporary directory. `java.home`, `java.class.path`, and JNI loading point there; normal process exit attempts to remove the extracted files. The module reader accesses the embedded image directly. Cross-compilation reuses complete target JDKs in `~/.jnative/jdk/<version>-<os>-<arch>/` and replaces incomplete caches at the same location after downloading and validating their replacements. Target platform system libraries and runtime ABI requirements still apply.

## Memory Management Model

JNative uses static escape and lifetime analysis to classify each allocation site:

| Classification | Meaning and cleanup behavior |
| --- | --- |
| `STACK` | The object does not escape its defining function. Materialized stack objects release their owned fields at frame exit. Scalar replacement can eliminate the object when only its fields are observable. |
| `HEAP` | The object is stored in another object's field. A destructor is inserted at its last use, with the containing field nulled. Field-overwrite instrumentation also releases the previous value at `PUT_FIELD` when liveness analysis proves no other reference observes it. |
| `RETURN` | The object is returned to the caller; the caller owns it. |
| `GLOBAL` | Static fields hold strong references. The operating system reclaims storage still rooted at process exit. |
| `THREAD` | The object is handed to another thread and is not released per-use. |
| `UNKNOWN` | The analysis cannot classify the site, so cleanup is handled conservatively. |

### Cycle tracking

The compiler computes strongly connected components of the allocation graph. It excludes proven weak edges and keeps potential strong cycles, including cycles between different instances created at the same allocation site. The runtime treats soft referents as strong. The build log reports excluded local sites and classes whose fields only need ordinary reference counting. Set `-Djnative.explainComponents=true` to also compute diagnostic graphs with selected edges omitted.

References between potentially cyclic objects are ordinary counts. Objects that may belong to a dead cycle become candidates. After each zero-count sweep, a cycle pass walks the objects reachable from the candidates and frees those referenced only by each other and absent from every thread root snapshot. On Windows and Linux this runs on the background worker. If the worker cannot start, and on other platforms, the last thread leaving the sweep runs it. Most passes skip objects that already survived one. A full pass runs periodically, when old candidates accumulate, and when the process is idle.

With `JN_RC_STATS=1`, compare changes in these counters over equal request counts and again during idle time.

| Counter | Meaning |
|---|---|
| `cycle_rounds`, `cycle_full` | Cycle passes, and how many of them were full passes |
| `cycle_visited` | Objects examined by those passes |
| `cycle_freed` | Objects reclaimed as members of, or reachable only from, dead cycles |
| `cycle_pending` | Candidates waiting for the next pass |

With `JN_RC_LIFETIME=1` and `JN_RC_STATS=1`, `foreign_inc` counts references taken by a thread other than the allocating one, and `cyclic_freed` counts freed objects of potentially cyclic types.

## Building

```bash
mvn clean package
java -jar target/JNative-0.0.1.jar ...
```

## License

Apache 2.0

*JNative is an experimental AOT compiler. Use with caution in production.*
