package io.github.kubyk01.port.secondary;

import io.github.kubyk01.application.service.codegen.llvm.LlvmGlobalEmitter;
import io.github.kubyk01.application.service.codegen.llvm.ReceiverProfile;
import io.github.kubyk01.domain.analyzer.ClinitScheduleEntry;
import io.github.kubyk01.domain.ir.TargetPlatform;
import reactor.core.scheduler.Scheduler;

import java.io.IOException;
import java.nio.file.Path;
import java.util.List;
import java.util.Map;
import java.util.Set;

public interface LlvmGeneratorPort {

    void setScheduler(Scheduler scheduler);

    void setClinitSchedule(List<ClinitScheduleEntry> schedule);

    void setEmbeddedResources(List<Map.Entry<String, byte[]>> resources);

    void setClinitWrappers(Map<String, String> wrappers);

    void setTargetPlatform(TargetPlatform platform);

    /** For a reload: the numbers and units of the running program, and the directory where its units were. */
    void setKnownIds(LlvmGlobalEmitter.Ids ids, String sourceDir);

    /** For a reload: methods, as {@code class.name(descriptor)}, that the reflection data of the running program does not have. */
    void setNewMethods(Set<String> methods);

    /** Classes that the calls met in a recorded run, or the order to record them. */
    void setReceivers(ReceiverProfile receivers);

    /** Running loops of the application can move to code that replaces theirs. */
    void setLoopEntries(boolean loopEntries);

    /** After {@link #generate}. */
    LlvmGlobalEmitter.Ids ids();

    void generate(Path outputDir) throws IOException;
}