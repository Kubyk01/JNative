package io.github.kubyk01.application.service.reload;

import java.util.Iterator;
import java.util.NoSuchElementException;
import java.util.function.LongFunction;

/** Finds symbols by name. A large program has millions of them, so each takes two numbers here and no objects. */
final class SymbolIndex implements Iterable<Long> {

    static final long NONE = -1;

    /** Name of a stored value: equal hashes are not proof enough. */
    private final LongFunction<String> names;
    private long[] hashes = new long[1 << 12];
    private long[] values = new long[1 << 12];
    private int size;

    SymbolIndex(LongFunction<String> names) {
        this.names = names;
    }

    long get(String name) {
        int at = slot(name, hash(name));
        return hashes[at] == 0 ? NONE : values[at];
    }

    void put(String name, long value) {
        long hash = hash(name);
        int at = slot(name, hash);
        if (hashes[at] == 0) {
            if (++size > hashes.length / 2) {
                grow();
                at = slot(name, hash);
            }
            hashes[at] = hash;
        }
        values[at] = value;
    }

    private int slot(String name, long hash) {
        int mask = hashes.length - 1;
        for (int i = (int) (hash >>> 32) & mask; ; i = (i + 1) & mask) {
            if (hashes[i] == 0 || (hashes[i] == hash && names.apply(values[i]).equals(name))) return i;
        }
    }

    private void grow() {
        long[] oldHashes = hashes, oldValues = values;
        hashes = new long[oldHashes.length * 2];
        values = new long[oldHashes.length * 2];
        int mask = hashes.length - 1;
        for (int i = 0; i < oldHashes.length; i++) {
            if (oldHashes[i] == 0) continue;
            int at = (int) (oldHashes[i] >>> 32) & mask;
            while (hashes[at] != 0) at = (at + 1) & mask;
            hashes[at] = oldHashes[i];
            values[at] = oldValues[i];
        }
    }

    /** Never 0, which marks a free place. */
    private static long hash(String name) {
        long h = 0xcbf29ce484222325L;
        for (int i = 0; i < name.length(); i++) h = (h ^ name.charAt(i)) * 0x100000001b3L;
        h = (h ^ (h >>> 32)) * 0x9e3779b97f4a7c15L;
        h ^= h >>> 29;
        return h == 0 ? 1 : h;
    }

    @Override
    public Iterator<Long> iterator() {
        return new Iterator<>() {
            private int at = -1;

            {
                advance();
            }

            private void advance() {
                do at++; while (at < hashes.length && hashes[at] == 0);
            }

            @Override
            public boolean hasNext() {
                return at < hashes.length;
            }

            @Override
            public Long next() {
                if (!hasNext()) throw new NoSuchElementException();
                long value = values[at];
                advance();
                return value;
            }
        };
    }
}
