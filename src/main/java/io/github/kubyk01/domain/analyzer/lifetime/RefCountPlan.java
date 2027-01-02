package io.github.kubyk01.domain.analyzer.lifetime;

import lombok.Getter;

import java.util.HashMap;
import java.util.HashSet;
import java.util.LinkedHashSet;
import java.util.Map;
import java.util.Set;

@Getter
public final class RefCountPlan {

    public static final String COUNT_FIELD = "$jnrc";

    private final Set<String> countedClasses = new LinkedHashSet<>();
    private final Set<String> countDeclarers = new HashSet<>();
    private final Map<String, Set<String>> countedFields = new HashMap<>();
    private final Set<String> countedArrayTypes = new HashSet<>();
    private final Set<String> cyclicClasses = new HashSet<>();
    private final Set<String> weakFields = new HashSet<>();
    private final Set<String> acyclicFields = new HashSet<>();
    private final Set<String> trackedArrays = new HashSet<>();
    private final Set<String> trackedSupertypes = new HashSet<>();
    private final Set<String> unsharedClasses = new HashSet<>();
    private final Set<String> unsharedFields = new HashSet<>();
    private final Set<String> unsharedArrayFields = new HashSet<>();
    private final Set<String> unsharedObjectFields = new HashSet<>();
    private final Set<String> coAllocatedFields = new HashSet<>();

    public boolean isCounted(String className) {
        return countedClasses.contains(className);
    }

    public boolean declaresCount(String className) {
        return countDeclarers.contains(className);
    }

    /** The set lists arrays with one and two dimensions; those with more are like those with two. The runtime does the same. */
    public boolean isTrackedArray(String descriptor) {
        int dimensions = 0;
        while (dimensions < descriptor.length() && descriptor.charAt(dimensions) == '[') dimensions++;
        return trackedArrays.contains(dimensions > 2 ? descriptor.substring(dimensions - 2) : descriptor);
    }

    public static String arrayDescriptorOf(io.github.kubyk01.domain.ir.Type t) {
        if (t == null || !t.isArray()) return null;
        io.github.kubyk01.domain.ir.Type e = t.getElementType();
        if (e == null) return null;
        if (e.isArray()) {
            String inner = arrayDescriptorOf(e);
            return inner == null ? null : "[" + inner;
        }
        if (e.isReference() && e.getClassName() != null) return "[L" + e.getClassName() + ";";
        return null;
    }

    public static String symbolName(String name) {
        StringBuilder sb = new StringBuilder(name.length());
        for (int i = 0; i < name.length(); i++) {
            char c = name.charAt(i);
            boolean keep = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '$';
            sb.append(keep ? c : '_');
        }
        return sb.toString();
    }
}
