package io.github.kubyk01.application.service.analyzer.classanalysis.annotation.runtime;

import java.lang.reflect.Constructor;
import java.lang.reflect.InvocationHandler;
import java.lang.reflect.Proxy;
import java.util.Arrays;
import java.util.concurrent.ConcurrentHashMap;

public final class JNativeProxySupport {

    public static final String MARKER = "$JNativeProxy$";

    /** By the first interface: class loader, interfaces and constructor of each proxy class found. The JDK keeps them as well. */
    private static final ConcurrentHashMap<Class<?>, Object[][]> FOUND = new ConcurrentHashMap<>();

    private JNativeProxySupport() {}

    public static String proxyClassName(String[] interfaceNames) {
        String first = interfaceNames[0];
        int dot = first.lastIndexOf('.');
        String pkg = dot < 0 ? "" : first.substring(0, dot + 1);
        String key = String.join(",", interfaceNames);
        return pkg + MARKER + Integer.toHexString(key.hashCode());
    }

    public static Constructor<?> proxyConstructor(ClassLoader loader, Class<?>[] interfaces) {
        if (interfaces.length == 0) {
            throw new IllegalArgumentException("JNative: proxy without interfaces is not supported");
        }
        Constructor<?> known = known(loader, interfaces);
        if (known != null) return known;
        String[] names = new String[interfaces.length];
        for (int i = 0; i < interfaces.length; i++) {
            names[i] = interfaces[i].getName();
        }
        String className = proxyClassName(names);
        Class<?> proxyClass;
        try {
            proxyClass = Class.forName(className, false, loader);
        } catch (ClassNotFoundException e) {
            throw new IllegalArgumentException("JNative: no precompiled proxy class for interfaces ["
                + String.join(", ", names) + "]; declare them in META-INF/native-image/proxy-config.json", e);
        }
        Constructor<?> constructor;
        try {
            constructor = proxyClass.getConstructor(InvocationHandler.class);
        } catch (NoSuchMethodException e) {
            throw new InternalError("JNative: proxy class " + className + " has no InvocationHandler constructor", e);
        }
        constructor.trySetAccessible();
        // Another loader would be kept alive by the entry.
        if (loader == interfaces[0].getClassLoader()) keep(loader, interfaces.clone(), constructor);
        return constructor;
    }

    private static Constructor<?> known(ClassLoader loader, Class<?>[] interfaces) {
        Object[][] found = FOUND.get(interfaces[0]);
        if (found == null) return null;
        for (Object[] entry : found) {
            if (entry[0] == loader && same((Class<?>[]) entry[1], interfaces)) return (Constructor<?>) entry[2];
        }
        return null;
    }

    private static boolean same(Class<?>[] a, Class<?>[] b) {
        if (a.length != b.length) return false;
        for (int i = 0; i < a.length; i++) {
            if (a[i] != b[i]) return false;
        }
        return true;
    }

    private static synchronized void keep(ClassLoader loader, Class<?>[] interfaces, Constructor<?> constructor) {
        if (known(loader, interfaces) != null) return;
        Object[][] before = FOUND.get(interfaces[0]);
        Object[][] after = before == null ? new Object[1][] : Arrays.copyOf(before, before.length + 1);
        after[after.length - 1] = new Object[] {loader, interfaces, constructor};
        FOUND.put(interfaces[0], after);
    }

    public static boolean isProxyClass(Class<?> cl) {
        return cl != null && cl.getSuperclass() == Proxy.class && cl.getName().contains(MARKER);
    }
}
