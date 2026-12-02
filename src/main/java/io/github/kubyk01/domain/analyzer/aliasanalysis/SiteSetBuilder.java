package io.github.kubyk01.domain.analyzer.aliasanalysis;

import java.util.Arrays;
import java.util.IdentityHashMap;

public final class SiteSetBuilder {

    private static final ThreadLocal<SiteSetBuilder> LOCAL = ThreadLocal.withInitial(SiteSetBuilder::new);

    private long[] words = new long[1024];
    private int[] touched = new int[256];
    private int touchedCount;
    private int count;
    private boolean busy;
    private IdentityHashMap<PointsToSet, Boolean> addedLargeSets;

    public static SiteSetBuilder acquire() {
        SiteSetBuilder b = LOCAL.get();
        if (b.busy) return new SiteSetBuilder();
        b.busy = true;
        return b;
    }

    public void release() {
        clear();
        busy = false;
    }

    public int size() { return count; }

    public void add(int id) {
        int w = id >>> 6;
        ensureWord(w);
        long bit = 1L << id;
        long cur = words[w];
        if ((cur & bit) != 0) return;
        if (cur == 0) touch(w);
        words[w] = cur | bit;
        count++;
    }

    /** Adds one sorted run of allocation-site ids. */
    void addSorted(int[] ids) {
        if (ids.length < 8) {
            for (int id : ids) add(id);
            return;
        }

        ensureWord(ids[ids.length - 1] >>> 6);
        int i = 0;
        while (i < ids.length) {
            int id = ids[i++];
            int word = id >>> 6;
            long mask = 1L << id;
            while (i < ids.length && (ids[i] >>> 6) == word) mask |= 1L << ids[i++];

            long current = words[word];
            long added = mask & ~current;
            if (added == 0) continue;
            if (current == 0) touch(word);
            words[word] = current | added;
            count += Long.bitCount(added);
        }
    }

    private void ensureWord(int word) {
        if (word >= words.length) words = Arrays.copyOf(words, Math.max(word + 1, words.length << 1));
    }

    private void touch(int word) {
        if (touchedCount == touched.length) touched = Arrays.copyOf(touched, touched.length << 1);
        touched[touchedCount++] = word;
    }

    public void addAll(PointsToSet s) {
        if (s.size() >= PointsToSet.DELTA_MIN_BASE) {
            if (addedLargeSets == null) addedLargeSets = new IdentityHashMap<>();
            if (addedLargeSets.put(s, Boolean.TRUE) != null) return;
        }
        s.addTo(this);
    }

    public PointsToSet buildOr(PointsToSet base) {
        if (base != null && count == base.size() && containsAll(base)) {
            clear();
            return base;
        }
        if (base != null && base.size() >= PointsToSet.DELTA_MIN_BASE && count > base.size() && containsAll(base)) {
            for (long c = base.cursor(); base.has(c); c = base.next(c)) {
                int id = base.id(c);
                words[id >>> 6] &= ~(1L << id);
            }
            count -= base.size();
            int k = drain();
            return PointsToSet.plus(base, PointsToSet.scratch(0), k);
        }
        return build();
    }

    private boolean containsAll(PointsToSet s) {
        if (addedLargeSets != null && addedLargeSets.containsKey(s)) return true;
        for (long c = s.cursor(); s.has(c); c = s.next(c)) {
            int id = s.id(c);
            int w = id >>> 6;
            if (w >= words.length || (words[w] & (1L << id)) == 0) return false;
        }
        return true;
    }

    public PointsToSet build() {
        if (count == 0) return PointsToSet.EMPTY;
        int k = drain();
        return PointsToSet.intern(PointsToSet.scratch(0), k, false);
    }

    private int drain() {
        int[] out = PointsToSet.scratch(count);
        Arrays.sort(touched, 0, touchedCount);
        int k = 0;
        for (int t = 0; t < touchedCount; t++) {
            int w = touched[t];
            long bits = words[w];
            words[w] = 0;
            int baseId = w << 6;
            while (bits != 0) {
                int b = Long.numberOfTrailingZeros(bits);
                out[k++] = baseId + b;
                bits &= bits - 1;
            }
        }
        touchedCount = 0;
        count = 0;
        if (addedLargeSets != null) addedLargeSets.clear();
        return k;
    }

    public void clear() {
        for (int t = 0; t < touchedCount; t++) words[touched[t]] = 0;
        touchedCount = 0;
        count = 0;
        if (addedLargeSets != null) addedLargeSets.clear();
    }
}
