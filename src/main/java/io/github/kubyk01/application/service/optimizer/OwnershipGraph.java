package io.github.kubyk01.application.service.optimizer;

import io.github.kubyk01.domain.analyzer.aliasanalysis.FieldCell;
import io.github.kubyk01.domain.analyzer.aliasanalysis.PointsToGraph;
import io.github.kubyk01.domain.analyzer.aliasanalysis.PointsToSet;
import io.github.kubyk01.util.LlvmUtil;
import reactor.core.scheduler.Scheduler;

import java.util.ArrayList;
import java.util.Arrays;
import java.util.BitSet;
import java.util.Collection;
import java.util.List;
import java.util.Map;
import java.util.concurrent.ConcurrentHashMap;
import java.util.concurrent.ConcurrentLinkedQueue;
import java.util.concurrent.atomic.AtomicInteger;
import java.util.concurrent.atomic.AtomicIntegerArray;
import java.util.function.Function;
import java.util.function.Predicate;

final class OwnershipGraph {

    record Result(boolean owned, BitSet traversed, BitSet blocked) {}

    private static final int SPLIT = 1 << 12;
    private static final int BIG = 1 << 14;

    private final int sites;
    private final int total;
    private final int[] comp;
    private final int[] edgeStart;
    private final int[] edgeLabel;
    private final int[] edgeArray;
    private final int[][] arrays;
    private final Map<String, Integer> labels;
    private final ConcurrentLinkedQueue<Scratch> scratch = new ConcurrentLinkedQueue<>();
    private final String summary;

    private OwnershipGraph(int sites, int total, int[] comp, int[] edgeStart, int[] edgeLabel, int[] edgeArray,
                           int[][] arrays, Map<String, Integer> labels, String summary) {
        this.sites = sites;
        this.total = total;
        this.comp = comp;
        this.edgeStart = edgeStart;
        this.edgeLabel = edgeLabel;
        this.edgeArray = edgeArray;
        this.arrays = arrays;
        this.labels = labels;
        this.summary = summary;
    }

    String summary() {
        return summary;
    }

    int component(int site) {
        return site >= 0 && site < sites ? comp[site] : -2;
    }

    void addLabel(BitSet set, String key) {
        Integer id = labels.get(key);
        if (id != null) set.set(id);
    }

    BitSet labelsOf(Collection<String> keys) {
        BitSet set = new BitSet();
        for (String key : keys) addLabel(set, key);
        return set;
    }

    static OwnershipGraph build(PointsToGraph graph, int n, int unknown, Function<String, String> fieldKey,
                                Predicate<String> weakReferent, Scheduler scheduler) {
        ConcurrentHashMap<String, Integer> labels = new ConcurrentHashMap<>();
        AtomicInteger labelCount = new AtomicInteger();
        ConcurrentHashMap<PointsToSet, Integer> setIds = new ConcurrentHashMap<>();
        AtomicInteger setCount = new AtomicInteger();
        int[][] rawLabel = new int[n][];
        int[][] rawSet = new int[n][];
        int[] none = new int[0];
        forRanges(n, scheduler, (lo, hi) -> {
            for (int s = lo; s < hi; s++) {
                if (s == unknown) {
                    rawLabel[s] = none;
                    rawSet[s] = none;
                    continue;
                }
                FieldCell[] cells = graph.fieldCells(s);
                int[] lab = new int[cells.length];
                int[] set = new int[cells.length];
                int k = 0;
                for (FieldCell cell : cells) {
                    String raw = cell.field();
                    if (weakReferent.test(raw)) continue;
                    PointsToSet pts = cell.get();
                    if (pts == null || pts.isEmpty()) continue;
                    int label = -1;
                    if (!PointsToGraph.ARRAY_ELEMENT_FIELD.equals(raw)) {
                        String key = fieldKey.apply(raw);
                        if (key != null) label = labels.computeIfAbsent(key, x -> labelCount.getAndIncrement());
                    }
                    lab[k] = label;
                    set[k] = setIds.computeIfAbsent(pts, x -> setCount.getAndIncrement());
                    k++;
                }
                rawLabel[s] = k == 0 ? none : Arrays.copyOf(lab, k);
                rawSet[s] = k == 0 ? none : Arrays.copyOf(set, k);
            }
        });
        int setTotal = setCount.get();
        PointsToSet[] setById = new PointsToSet[setTotal];
        setIds.forEach((k, v) -> setById[v] = k);
        setIds.clear();
        int[][] rawTargets = new int[setTotal][];
        forRanges(setTotal, scheduler, (lo, hi) -> {
            for (int a = lo; a < hi; a++) {
                PointsToSet pts = setById[a];
                int count = 0;
                for (long c = pts.cursor(); pts.has(c); c = pts.next(c)) {
                    int id = pts.id(c);
                    if (id >= 0 && id < n && id != unknown) count++;
                }
                int[] targets = new int[count];
                int k = 0;
                for (long c = pts.cursor(); pts.has(c); c = pts.next(c)) {
                    int id = pts.id(c);
                    if (id >= 0 && id < n && id != unknown) targets[k++] = id;
                }
                rawTargets[a] = targets;
                setById[a] = null;
            }
        });

        int total = n + setTotal;
        int[] outStart = new int[total + 1];
        forRanges(total, scheduler, (lo, hi) -> {
            for (int v = lo; v < hi; v++) outStart[v + 1] = v < n ? rawSet[v].length : rawTargets[v - n].length;
        });
        prefix(outStart);
        int[] out = new int[outStart[total]];
        forRanges(total, scheduler, (lo, hi) -> {
            for (int v = lo; v < hi; v++) {
                int p = outStart[v];
                if (v < n) {
                    for (int a : rawSet[v]) out[p++] = n + a;
                } else {
                    for (int t : rawTargets[v - n]) out[p++] = t;
                }
            }
        });
        AtomicIntegerArray inCount = new AtomicIntegerArray(total);
        forRanges(total, scheduler, (lo, hi) -> {
            for (int v = lo; v < hi; v++) {
                for (int e = outStart[v]; e < outStart[v + 1]; e++) inCount.incrementAndGet(out[e]);
            }
        });
        int[] inStart = new int[total + 1];
        forRanges(total, scheduler, (lo, hi) -> {
            for (int v = lo; v < hi; v++) inStart[v + 1] = inCount.get(v);
        });
        prefix(inStart);
        AtomicIntegerArray cursor = new AtomicIntegerArray(total);
        forRanges(total, scheduler, (lo, hi) -> {
            for (int v = lo; v < hi; v++) cursor.set(v, inStart[v]);
        });
        int[] in = new int[inStart[total]];
        forRanges(total, scheduler, (lo, hi) -> {
            for (int v = lo; v < hi; v++) {
                for (int e = outStart[v]; e < outStart[v + 1]; e++) in[cursor.getAndIncrement(out[e])] = v;
            }
        });

        Scc scc = new Scc(total, outStart, out, inStart, in, scheduler);
        int[] all = scc.run();
        int componentCount = scc.ids.get();

        int[] comp = new int[n];
        forRanges(n, scheduler, (lo, hi) -> {
            for (int s = lo; s < hi; s++) comp[s] = s == unknown ? -2 : all[s];
        });
        int[][] arrays = new int[setTotal][];
        forRanges(setTotal, scheduler, (lo, hi) -> {
            for (int a = lo; a < hi; a++) {
                int ca = all[n + a];
                int[] raw = rawTargets[a];
                int count = 0;
                for (int t : raw) if (all[t] == ca) count++;
                if (count == raw.length) {
                    arrays[a] = raw;
                    continue;
                }
                int[] kept = new int[count];
                int k = 0;
                for (int t : raw) if (all[t] == ca) kept[k++] = t;
                arrays[a] = kept;
            }
        });
        int[] edgeStart = new int[n + 1];
        forRanges(n, scheduler, (lo, hi) -> {
            for (int s = lo; s < hi; s++) {
                int count = 0;
                for (int a : rawSet[s]) if (all[n + a] == all[s] && arrays[a].length > 0) count++;
                edgeStart[s + 1] = count;
            }
        });
        prefix(edgeStart);
        int[] edgeLabel = new int[edgeStart[n]];
        int[] edgeArray = new int[edgeStart[n]];
        forRanges(n, scheduler, (lo, hi) -> {
            for (int s = lo; s < hi; s++) {
                int p = edgeStart[s];
                int[] sets = rawSet[s];
                int[] labs = rawLabel[s];
                for (int i = 0; i < sets.length; i++) {
                    int a = sets[i];
                    if (all[n + a] != all[s] || arrays[a].length == 0) continue;
                    edgeLabel[p] = labs[i];
                    edgeArray[p] = a;
                    p++;
                }
            }
        });

        AtomicIntegerArray memberCount = new AtomicIntegerArray(componentCount);
        forRanges(n, scheduler, (lo, hi) -> {
            for (int s = lo; s < hi; s++) if (comp[s] >= 0) memberCount.incrementAndGet(comp[s]);
        });
        List<int[]> stats = mapRanges(componentCount, scheduler, (lo, hi) -> {
            int largest = 0;
            int cyclic = 0;
            for (int c = lo; c < hi; c++) {
                int size = memberCount.get(c);
                largest = Math.max(largest, size);
                if (size > 1) cyclic++;
            }
            return new int[]{largest, cyclic};
        });
        int largest = 0;
        int cyclic = 0;
        for (int[] st : stats) {
            largest = Math.max(largest, st[0]);
            cyclic += st[1];
        }
        String summary = "RefCount: ownership graph " + n + " site(s), " + setTotal + " shared set(s), "
            + out.length + " raw edge(s), " + edgeArray.length + " intra-component edge(s), "
            + cyclic + " cyclic component(s), largest " + largest + " site(s)";
        return new OwnershipGraph(n, total, comp, edgeStart, edgeLabel, edgeArray, arrays, labels, summary);
    }

    static int[] siteComponents(java.util.function.IntFunction<FieldCell[]> cellsOf, int n, int[][] extra, int[][] hubs, int excluded, Scheduler scheduler) {
        int h = hubs == null ? 0 : hubs.length;
        ConcurrentHashMap<PointsToSet, Integer> setIds = new ConcurrentHashMap<>();
        AtomicInteger setCount = new AtomicInteger();
        int[][] rawSet = new int[n][];
        int[] none = new int[0];
        forRanges(n, scheduler, (lo, hi) -> {
            for (int s = lo; s < hi; s++) {
                FieldCell[] cells = s == excluded ? new FieldCell[0] : cellsOf.apply(s);
                int[] set = new int[cells.length];
                int k = 0;
                for (FieldCell cell : cells) {
                    PointsToSet pts = cell.get();
                    if (pts == null || pts.isEmpty()) continue;
                    set[k++] = n + h + setIds.computeIfAbsent(pts, x -> setCount.getAndIncrement());
                }
                rawSet[s] = k == 0 ? none : Arrays.copyOf(set, k);
            }
        });
        int setTotal = setCount.get();
        PointsToSet[] setById = new PointsToSet[setTotal];
        setIds.forEach((k, v) -> setById[v] = k);
        setIds.clear();
        int[][] rawTargets = new int[setTotal][];
        forRanges(setTotal, scheduler, (lo, hi) -> {
            for (int a = lo; a < hi; a++) {
                PointsToSet pts = setById[a];
                int count = 0;
                for (long c = pts.cursor(); pts.has(c); c = pts.next(c)) {
                    int id = pts.id(c);
                    if (id >= 0 && id < n && id != excluded) count++;
                }
                int[] targets = new int[count];
                int k = 0;
                for (long c = pts.cursor(); pts.has(c); c = pts.next(c)) {
                    int id = pts.id(c);
                    if (id >= 0 && id < n && id != excluded) targets[k++] = id;
                }
                rawTargets[a] = targets;
                setById[a] = null;
            }
        });
        int total = n + h + setTotal;
        int[] outStart = new int[total + 1];
        forRanges(total, scheduler, (lo, hi) -> {
            for (int v = lo; v < hi; v++) {
                outStart[v + 1] = v < n
                    ? rawSet[v].length + (extra == null || extra[v] == null ? 0 : extra[v].length)
                    : v < n + h ? hubs[v - n].length : rawTargets[v - n - h].length;
            }
        });
        prefix(outStart);
        int[] out = new int[outStart[total]];
        forRanges(total, scheduler, (lo, hi) -> {
            for (int v = lo; v < hi; v++) {
                int p = outStart[v];
                if (v < n) {
                    for (int a : rawSet[v]) out[p++] = a;
                    if (extra != null && extra[v] != null) for (int x : extra[v]) out[p++] = x;
                } else if (v < n + h) {
                    for (int x : hubs[v - n]) out[p++] = x;
                } else {
                    for (int x : rawTargets[v - n - h]) out[p++] = x;
                }
            }
        });
        AtomicIntegerArray inCount = new AtomicIntegerArray(total);
        forRanges(total, scheduler, (lo, hi) -> {
            for (int v = lo; v < hi; v++) {
                for (int e = outStart[v]; e < outStart[v + 1]; e++) inCount.incrementAndGet(out[e]);
            }
        });
        int[] inStart = new int[total + 1];
        forRanges(total, scheduler, (lo, hi) -> {
            for (int v = lo; v < hi; v++) inStart[v + 1] = inCount.get(v);
        });
        prefix(inStart);
        AtomicIntegerArray cursor = new AtomicIntegerArray(total);
        forRanges(total, scheduler, (lo, hi) -> {
            for (int v = lo; v < hi; v++) cursor.set(v, inStart[v]);
        });
        int[] in = new int[inStart[total]];
        forRanges(total, scheduler, (lo, hi) -> {
            for (int v = lo; v < hi; v++) {
                for (int e = outStart[v]; e < outStart[v + 1]; e++) in[cursor.getAndIncrement(out[e])] = v;
            }
        });
        Scc scc = new Scc(total, outStart, out, inStart, in, scheduler);
        return scc.run();
    }

    Result evaluate(Map<Integer, BitSet> goals, BitSet excluded) {
        BitSet traversed = new BitSet();
        BitSet blocked = new BitSet();
        for (Map.Entry<Integer, BitSet> e : goals.entrySet()) {
            int ct = component(e.getKey());
            if (ct < 0) return new Result(false, traversed, blocked);
            BitSet receivers = e.getValue();
            for (int r = receivers.nextSetBit(0); r >= 0; r = receivers.nextSetBit(r + 1)) {
                if (component(r) != ct) return new Result(false, traversed, blocked);
            }
        }
        Scratch s = scratch.poll();
        if (s == null) s = new Scratch(total);
        try {
            for (Map.Entry<Integer, BitSet> e : goals.entrySet()) {
                if (!reaches(s, e.getKey(), e.getValue(), excluded, traversed, blocked)) {
                    return new Result(false, traversed, blocked);
                }
            }
            return new Result(true, traversed, blocked);
        } finally {
            scratch.add(s);
        }
    }

    private boolean reaches(Scratch s, int root, BitSet goal, BitSet excluded, BitSet traversed, BitSet blocked) {
        int missing = goal.cardinality();
        if (missing == 0) return true;
        int epoch = ++s.epoch;
        int[] seen = s.seen;
        IntList queue = s.queue;
        queue.clear();
        queue.add(root);
        for (int head = 0; head < queue.size; head++) {
            int v = queue.a[head];
            if (v < sites) {
                for (int e = edgeStart[v]; e < edgeStart[v + 1]; e++) {
                    int label = edgeLabel[e];
                    if (label >= 0) {
                        if (excluded.get(label)) {
                            blocked.set(label);
                            continue;
                        }
                        traversed.set(label);
                    }
                    int u = sites + edgeArray[e];
                    if (seen[u] == epoch) continue;
                    seen[u] = epoch;
                    queue.add(u);
                }
            } else {
                for (int u : arrays[v - sites]) {
                    if (seen[u] == epoch) continue;
                    seen[u] = epoch;
                    if (goal.get(u) && --missing == 0) return true;
                    queue.add(u);
                }
            }
        }
        return false;
    }

    private static final class Scratch {
        final int[] seen;
        final IntList queue = new IntList();
        int epoch;

        Scratch(int total) {
            seen = new int[total];
        }
    }

    private static final class Scc {
        private record Part(int id, int[] nodes) {}

        private final int total;
        private final int[] outStart;
        private final int[] out;
        private final int[] inStart;
        private final int[] in;
        private final Scheduler scheduler;
        private final AtomicIntegerArray part;
        private final AtomicIntegerArray count;
        private final AtomicInteger ids = new AtomicInteger(1);
        private final int[] tIndex;
        private final int[] tLow;

        Scc(int total, int[] outStart, int[] out, int[] inStart, int[] in, Scheduler scheduler) {
            this.total = total;
            this.outStart = outStart;
            this.out = out;
            this.inStart = inStart;
            this.in = in;
            this.scheduler = scheduler;
            this.part = new AtomicIntegerArray(total);
            this.count = new AtomicIntegerArray(total);
            this.tIndex = new int[total];
            this.tLow = new int[total];
        }

        int[] run() {
            int[] all = new int[total];
            forRanges(total, scheduler, (lo, hi) -> {
                for (int v = lo; v < hi; v++) all[v] = v;
            });
            List<Part> work = new ArrayList<>();
            work.add(new Part(0, all));
            while (!work.isEmpty()) {
                List<Part> next = new ArrayList<>();
                List<Part> small = new ArrayList<>();
                for (Part p : work) {
                    if (p.nodes.length == 0) continue;
                    if (p.nodes.length < BIG) {
                        small.add(p);
                    } else {
                        for (Part q : split(p)) {
                            if (q.nodes.length == 0) continue;
                            if (q.nodes.length < BIG) small.add(q);
                            else next.add(q);
                        }
                    }
                }
                LlvmUtil.parallelMapOrdered(small, scheduler, p -> {
                    tarjan(p.id, p.nodes);
                    return Boolean.TRUE;
                });
                work = next;
            }
            int[] result = new int[total];
            forRanges(total, scheduler, (lo, hi) -> {
                for (int v = lo; v < hi; v++) result[v] = part.get(v);
            });
            return result;
        }

        private List<Part> split(Part p) {
            int pid = p.id;
            int[] nodes = p.nodes;
            peel(pid, nodes, inStart, in, outStart, out);
            nodes = filter(nodes, pid);
            peel(pid, nodes, outStart, out, inStart, in);
            nodes = filter(nodes, pid);
            if (nodes.length < BIG) return List.of(new Part(pid, nodes));
            int pivot = pivot(nodes);
            int pf = ids.getAndIncrement();
            int ps = ids.getAndIncrement();
            int pb = ids.getAndIncrement();
            part.set(pivot, pf);
            sweep(new int[]{pivot}, (v, next) -> {
                for (int e = outStart[v]; e < outStart[v + 1]; e++) {
                    int u = out[e];
                    if (part.compareAndSet(u, pid, pf)) next.add(u);
                }
            });
            part.set(pivot, ps);
            sweep(new int[]{pivot}, (v, next) -> {
                for (int e = inStart[v]; e < inStart[v + 1]; e++) {
                    int u = in[e];
                    if (part.compareAndSet(u, pf, ps) || part.compareAndSet(u, pid, pb)) next.add(u);
                }
            });
            return List.of(new Part(pf, filter(nodes, pf)), new Part(pb, filter(nodes, pb)), new Part(pid, filter(nodes, pid)));
        }

        private void peel(int pid, int[] nodes, int[] backStart, int[] back, int[] fwdStart, int[] fwd) {
            int[] start = concat(mapRanges(nodes.length, scheduler, (lo, hi) -> {
                IntList zero = new IntList();
                for (int i = lo; i < hi; i++) {
                    int v = nodes[i];
                    int c = 0;
                    for (int e = backStart[v]; e < backStart[v + 1]; e++) if (part.get(back[e]) == pid) c++;
                    count.set(v, c);
                    if (c == 0) zero.add(v);
                }
                return zero.toArray();
            }));
            sweep(start, (v, next) -> {
                part.set(v, ids.getAndIncrement());
                for (int e = fwdStart[v]; e < fwdStart[v + 1]; e++) {
                    int u = fwd[e];
                    if (part.get(u) == pid && count.decrementAndGet(u) == 0) next.add(u);
                }
            });
        }

        private int pivot(int[] nodes) {
            List<long[]> best = mapRanges(nodes.length, scheduler, (lo, hi) -> {
                long score = -1;
                int node = nodes[lo];
                for (int i = lo; i < hi; i++) {
                    int v = nodes[i];
                    long sc = (long) (outStart[v + 1] - outStart[v] + 1) * (inStart[v + 1] - inStart[v] + 1);
                    if (sc > score) {
                        score = sc;
                        node = v;
                    }
                }
                return new long[]{score, node};
            });
            long score = -1;
            int node = nodes[0];
            for (long[] b : best) {
                if (b[0] > score) {
                    score = b[0];
                    node = (int) b[1];
                }
            }
            return node;
        }

        private int[] filter(int[] nodes, int pid) {
            return concat(mapRanges(nodes.length, scheduler, (lo, hi) -> {
                IntList kept = new IntList();
                for (int i = lo; i < hi; i++) if (part.get(nodes[i]) == pid) kept.add(nodes[i]);
                return kept.toArray();
            }));
        }

        private interface Step {
            void visit(int v, IntList next);
        }

        private void sweep(int[] start, Step step) {
            int[] frontier = start;
            while (frontier.length > 0) {
                int[] current = frontier;
                if (current.length < SPLIT) {
                    IntList next = new IntList();
                    for (int v : current) step.visit(v, next);
                    frontier = next.toArray();
                } else {
                    frontier = concat(mapRanges(current.length, scheduler, (lo, hi) -> {
                        IntList next = new IntList();
                        for (int i = lo; i < hi; i++) step.visit(current[i], next);
                        return next.toArray();
                    }));
                }
            }
        }

        private void tarjan(int pid, int[] nodes) {
            for (int v : nodes) tIndex[v] = -1;
            IntList stack = new IntList();
            IntList frameNode = new IntList();
            IntList frameCursor = new IntList();
            int counter = 0;
            for (int start : nodes) {
                if (part.get(start) != pid || tIndex[start] >= 0) continue;
                tIndex[start] = tLow[start] = counter++;
                stack.add(start);
                frameNode.add(start);
                frameCursor.add(outStart[start]);
                while (frameNode.size > 0) {
                    int top = frameNode.size - 1;
                    int v = frameNode.a[top];
                    int cur = frameCursor.a[top];
                    int end = outStart[v + 1];
                    int next = -1;
                    while (cur < end) {
                        int u = out[cur++];
                        if (part.get(u) != pid) continue;
                        if (tIndex[u] < 0) {
                            next = u;
                            break;
                        }
                        tLow[v] = Math.min(tLow[v], tIndex[u]);
                    }
                    frameCursor.a[top] = cur;
                    if (next >= 0) {
                        tIndex[next] = tLow[next] = counter++;
                        stack.add(next);
                        frameNode.add(next);
                        frameCursor.add(outStart[next]);
                        continue;
                    }
                    frameNode.size--;
                    frameCursor.size--;
                    if (frameNode.size > 0) {
                        int parent = frameNode.a[frameNode.size - 1];
                        tLow[parent] = Math.min(tLow[parent], tLow[v]);
                    }
                    if (tLow[v] != tIndex[v]) continue;
                    int id = ids.getAndIncrement();
                    int x;
                    do {
                        x = stack.a[--stack.size];
                        part.set(x, id);
                    } while (x != v);
                }
            }
        }
    }

    private interface RangeTask {
        void run(int lo, int hi);
    }

    private interface RangeMap<R> {
        R apply(int lo, int hi);
    }

    private static List<int[]> ranges(int len) {
        List<int[]> out = new ArrayList<>();
        if (len <= 0) return out;
        int parts = Math.max(1, Math.min(len / 256 + 1, Runtime.getRuntime().availableProcessors() * 8));
        int chunk = (len + parts - 1) / parts;
        for (int s = 0; s < len; s += chunk) out.add(new int[]{s, Math.min(len, s + chunk)});
        return out;
    }

    private static void forRanges(int len, Scheduler scheduler, RangeTask task) {
        LlvmUtil.parallelMapOrdered(ranges(len), scheduler, r -> {
            task.run(r[0], r[1]);
            return Boolean.TRUE;
        });
    }

    private static <R> List<R> mapRanges(int len, Scheduler scheduler, RangeMap<R> map) {
        return LlvmUtil.parallelMapOrdered(ranges(len), scheduler, r -> map.apply(r[0], r[1]));
    }

    private static void prefix(int[] a) {
        for (int i = 1; i < a.length; i++) a[i] += a[i - 1];
    }

    private static int[] concat(List<int[]> parts) {
        int size = 0;
        for (int[] p : parts) size += p.length;
        int[] out = new int[size];
        int k = 0;
        for (int[] p : parts) {
            System.arraycopy(p, 0, out, k, p.length);
            k += p.length;
        }
        return out;
    }

    private static final class IntList {
        int[] a = new int[16];
        int size;

        void add(int v) {
            if (size == a.length) a = Arrays.copyOf(a, size * 2);
            a[size++] = v;
        }

        void clear() {
            size = 0;
        }

        int[] toArray() {
            return Arrays.copyOf(a, size);
        }
    }
}
