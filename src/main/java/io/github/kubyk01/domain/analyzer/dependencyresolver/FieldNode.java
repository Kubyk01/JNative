package io.github.kubyk01.domain.analyzer.dependencyresolver;

import io.github.kubyk01.domain.ir.Type;
import lombok.Builder;
import lombok.Data;

@Data
@Builder
public class FieldNode {
    private String name;
    private String descriptor;
    private Type type;          // resolved type
    private int access;
    private String owner;
    private Object constantValue;
    private boolean unboxed;    // its value is in fields of its own, and objects have no room for it
}
