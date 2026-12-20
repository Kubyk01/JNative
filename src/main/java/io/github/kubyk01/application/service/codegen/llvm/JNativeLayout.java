package io.github.kubyk01.application.service.codegen.llvm;

import java.io.IOException;
import java.io.InputStream;
import java.nio.charset.StandardCharsets;
import java.util.HashMap;
import java.util.Map;
import java.util.regex.Matcher;
import java.util.regex.Pattern;

public final class JNativeLayout {

    private static final String RESOURCE = "/jnative_layout.h";
    private static final Pattern DEFINE = Pattern.compile(
        "^\\s*#\\s*define\\s+([A-Za-z_][A-Za-z0-9_]*)\\s+(0[xX][0-9A-Fa-f]+|-?[0-9]+)\\s*$");
    private static final Map<String, Long> DEFINES = load();

    public static final int JN_REF_SHIFT = get("JN_REF_SHIFT");
    public static final int JN_REF_SIZE = get("JN_REF_SIZE");
    public static final int OBJECT_HEADER_SIZE = get("OBJECT_HEADER_SIZE");
    public static final int OBJECT_CLASS_OFFSET = get("OBJECT_CLASS_OFFSET");
    public static final int OBJECT_RC_OFFSET = get("OBJECT_RC_OFFSET");
    public static final int OBJECT_ALIGN = get("OBJECT_ALIGN");
    public static final int JAVA_ARR_KLASS_OFFSET = get("JAVA_ARR_KLASS_OFFSET");
    public static final int JAVA_ARR_LENGTH_OFFSET = get("JAVA_ARR_LENGTH_OFFSET");
    public static final int JAVA_ARR_ELEM_SIZE_OFFSET = get("JAVA_ARR_ELEM_SIZE_OFFSET");
    public static final int JAVA_ARR_HDR = get("JAVA_ARR_HDR");
    public static final int JAVA_ARR_FLAG_OWNED = get("JAVA_ARR_FLAG_OWNED");
    public static final int JAVA_ARR_PREFIX = get("JAVA_ARR_PREFIX");
    public static final int JNATIVE_ELEM_SIZE_BYTE = get("JNATIVE_ELEM_SIZE_BYTE");
    public static final int JNATIVE_ELEM_SIZE_SHORT = get("JNATIVE_ELEM_SIZE_SHORT");
    public static final int JNATIVE_ELEM_SIZE_INT = get("JNATIVE_ELEM_SIZE_INT");
    public static final int JNATIVE_ELEM_SIZE_LONG = get("JNATIVE_ELEM_SIZE_LONG");
    public static final int JNATIVE_ELEM_SIZE_REFERENCE = get("JNATIVE_ELEM_SIZE_REFERENCE");
    public static final int JN_CLASS_OFF_KLASS = get("JN_CLASS_OFF_KLASS");
    public static final int JN_CLASS_OFF_RC = get("JN_CLASS_OFF_RC");
    public static final int JN_CLASS_OFF_NAME = get("JN_CLASS_OFF_NAME");
    public static final int JN_CLASS_OFF_SUPERCLASS_REF = get("JN_CLASS_OFF_SUPERCLASS_REF");
    public static final int JN_CLASS_OFF_SUPERCLASS = get("JN_CLASS_OFF_SUPERCLASS");
    public static final int JN_CLASS_OFF_INTERFACES = get("JN_CLASS_OFF_INTERFACES");
    public static final int JN_CLASS_OFF_METHODS = get("JN_CLASS_OFF_METHODS");
    public static final int JN_CLASS_OFF_FIELDS = get("JN_CLASS_OFF_FIELDS");
    public static final int JN_CLASS_OFF_CONSTRUCTORS = get("JN_CLASS_OFF_CONSTRUCTORS");
    public static final int JN_CLASS_OFF_MODIFIERS = get("JN_CLASS_OFF_MODIFIERS");
    public static final int JN_CLASS_OFF_OBJECT_SIZE = get("JN_CLASS_OFF_OBJECT_SIZE");
    public static final int JN_CLASS_OFF_CNAME = get("JN_CLASS_OFF_CNAME");
    public static final int JN_CLASS_OFF_VTABLE = get("JN_CLASS_OFF_VTABLE");
    public static final int JN_CLASS_OFF_PRIMITIVE = get("JN_CLASS_OFF_PRIMITIVE");
    public static final int JN_CLASS_OFF_CLASS_LOADER = get("JN_CLASS_OFF_CLASS_LOADER");
    public static final int JN_CLASS_OFF_MODULE = get("JN_CLASS_OFF_MODULE");
    public static final int JN_CLASS_OFF_COMPONENT_TYPE = get("JN_CLASS_OFF_COMPONENT_TYPE");
    public static final int JN_CLASS_OFF_PACKAGE_NAME = get("JN_CLASS_OFF_PACKAGE_NAME");
    public static final int JN_CLASS_OFF_ENUM_CONSTANTS = get("JN_CLASS_OFF_ENUM_CONSTANTS");
    public static final int JN_CLASS_OFF_ANNOTATION_DATA = get("JN_CLASS_OFF_ANNOTATION_DATA");
    public static final int JN_CLASS_OFF_GENERIC_INFO = get("JN_CLASS_OFF_GENERIC_INFO");
    public static final int JN_CLASS_OFF_REFLECTION_DATA = get("JN_CLASS_OFF_REFLECTION_DATA");
    public static final int JN_CLASS_OFF_CLASS_VALUE_MAP = get("JN_CLASS_OFF_CLASS_VALUE_MAP");
    public static final int JN_CLASS_OFF_ENUM_CONSTANT_DIRECTORY = get("JN_CLASS_OFF_ENUM_CONSTANT_DIRECTORY");
    public static final int JN_CLASS_OFF_RESERVED = get("JN_CLASS_OFF_RESERVED");
    public static final int JN_CLASS_RESERVED_SLOTS = get("JN_CLASS_RESERVED_SLOTS");
    public static final int JN_CLASS_SIZE = get("JN_CLASS_SIZE");

    private JNativeLayout() {
    }

    public static int get(String name) {
        Long v = DEFINES.get(name);
        if (v == null) {
            throw new IllegalStateException("jnative_layout.h does not define required constant " + name);
        }
        return (int) (long) v;
    }

    private static Map<String, Long> load() {
        try (InputStream in = JNativeLayout.class.getResourceAsStream(RESOURCE)) {
            if (in == null) {
                throw new IllegalStateException("classpath resource " + RESOURCE + " not found");
            }
            String text = new String(in.readAllBytes(), StandardCharsets.UTF_8);
            Map<String, Long> out = new HashMap<>();
            for (String line : text.split("\n")) {
                Matcher m = DEFINE.matcher(line);
                if (!m.matches()) continue;
                String v = m.group(2);
                long value = v.startsWith("0x") || v.startsWith("0X")
                    ? Long.parseLong(v.substring(2), 16)
                    : Long.parseLong(v);
                out.put(m.group(1), value);
            }
            return out;
        } catch (IOException e) {
            throw new IllegalStateException("cannot read " + RESOURCE, e);
        }
    }
}
