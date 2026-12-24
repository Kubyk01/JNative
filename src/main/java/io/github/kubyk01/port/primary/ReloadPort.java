package io.github.kubyk01.port.primary;

import java.io.IOException;
import java.nio.file.Path;
import java.util.List;

public interface ReloadPort {

    /**
     * {@code snapshot}: the snapshot or the program next to it. {@code jar}: the whole changed input, otherwise
     * {@code classes} replace those of the last reload. {@code output}: a file for the patch instead of sending it.
     */
    record Request(Path snapshot, List<Path> classes, Path jar, String socket, Path output, boolean verify, int cores) {}

    void reload(Request request) throws IOException, InterruptedException;

    /** Repeats the reload whenever {@code watched}, a jar or a directory with class files, changes. */
    void serve(Request request, Path watched) throws IOException, InterruptedException;
}
