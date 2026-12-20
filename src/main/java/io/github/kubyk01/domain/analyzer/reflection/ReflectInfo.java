package io.github.kubyk01.domain.analyzer.reflection;

import io.github.kubyk01.domain.analyzer.dependencyresolver.FieldNode;
import io.github.kubyk01.domain.analyzer.dependencyresolver.FieldReference;
import io.github.kubyk01.domain.analyzer.dependencyresolver.MethodReference;
import lombok.Getter;
import lombok.Setter;

import java.util.LinkedHashSet;
import java.util.Map;
import java.util.Set;
import java.util.concurrent.ConcurrentHashMap;
import java.util.function.BiFunction;

@Getter
public class ReflectInfo {
    private final Map<String, ReflectClassInfo> classInfoMap = new ConcurrentHashMap<>();
    private final Set<String> targetedFields = ConcurrentHashMap.newKeySet();
    private final Set<String> targetedMethods = ConcurrentHashMap.newKeySet();
    @Setter
    private volatile boolean targetsKnown;

    public ReflectClassInfo getOrCreateClassInfo(String className) {
        return classInfoMap.computeIfAbsent(className, ReflectClassInfo::new);
    }

    public void addMethod(String className, MethodReference method) {
        getOrCreateClassInfo(className).addMethod(method);
        targetedMethods.add(className + "." + method.getName());
    }

    public void addField(String className, FieldReference field) {
        getOrCreateClassInfo(className).addField(field);
        targetedFields.add(className + "." + field.getName());
    }

    public void addConstructor(String className, MethodReference constructor) {
        getOrCreateClassInfo(className).addConstructor(constructor);
        targetedMethods.add(className + ".<init>");
    }

    public Set<String> getAllClasses() {
        return classInfoMap.keySet();
    }

    public Set<String> staticFieldKeys(BiFunction<String, String, FieldNode> lookup) {
        Set<String> keys = new LinkedHashSet<>();
        for (Map.Entry<String, ReflectClassInfo> e : classInfoMap.entrySet()) {
            for (FieldReference ref : e.getValue().getFields()) {
                FieldNode fn = lookup.apply(e.getKey(), ref.getName());
                if (fn == null || !java.lang.reflect.Modifier.isStatic(fn.getAccess())) continue;
                String owner = fn.getOwner() != null ? fn.getOwner() : e.getKey();
                keys.add(owner + "." + fn.getName());
            }
        }
        return keys;
    }
}
