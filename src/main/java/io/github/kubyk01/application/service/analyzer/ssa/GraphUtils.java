package io.github.kubyk01.application.service.analyzer.ssa;

import io.github.kubyk01.domain.ir.BasicBlock;

import java.util.*;

public final class GraphUtils {

    private GraphUtils() {}

    public static List<BasicBlock> getBlocksBetween(BasicBlock start, BasicBlock end) {
        return getBlocksBetween(start, end, null);
    }

    /**
     * Returns all basic blocks reachable from {@code start} without
     * passing through {@code end}, including both endpoints, and
     * excluding {@code excluded} (and, transitively, everything only
     * reachable through it).
     *
     * <p>This overload is the canonical entry point for computing the
     * body of a JVM try-range. The exclusion parameter exists for
     * exactly that caller pattern.</p>
     *
     * <p><b>Invariant:</b> the returned list never contains
     * {@code excluded}, even when {@code excluded == start} or
     * {@code excluded == end}. The earlier revision added {@code start}
     * and every polled block to the result unconditionally, and the
     * {@code excluded} filter only applied to successors — so a range
     * whose handler block was also its start block put that handler
     * into its own body, and the try-guard emitted for the handler then
     * branched back to the handler's own label, producing a structural
     * livelock with no exit. The check below makes the exclusion
     * unconditional.</p>
     */
    public static List<BasicBlock> getBlocksBetween(BasicBlock start,
                                                    BasicBlock end,
                                                    BasicBlock excluded) {
        List<BasicBlock> result = new ArrayList<>();
        if (start == null || end == null) return result;
        if (start == excluded) return result;

        Queue<BasicBlock> queue = new LinkedList<>();
        Set<BasicBlock> visited = new HashSet<>();
        queue.add(start);
        visited.add(start);

        while (!queue.isEmpty()) {
            BasicBlock b = queue.poll();
            if (b == excluded) continue;      // belt-and-braces
            result.add(b);
            if (b == end) break;
            for (BasicBlock succ : b.getSuccessors()) {
                if (succ == excluded) continue;
                if (!visited.contains(succ)) {
                    visited.add(succ);
                    queue.add(succ);
                }
            }
        }
        return result;
    }

    public static List<int[]> tarjan(int[][] adj, int roots) {
        int n = adj.length;
        int[] index = new int[n];
        Arrays.fill(index, -1);
        int[] low = new int[n];
        boolean[] on = new boolean[n];
        int[] stack = new int[n];
        int[] call = new int[n];
        int[] pos = new int[n];
        int sp = 0;
        int counter = 0;
        List<int[]> sccs = new ArrayList<>();
        for (int r = 0; r < roots; r++) {
            if (index[r] >= 0) continue;
            int cp = 0;
            index[r] = low[r] = counter++;
            stack[sp++] = r;
            on[r] = true;
            call[cp] = r;
            pos[cp++] = 0;
            while (cp > 0) {
                int u = call[cp - 1];
                int[] e = adj[u];
                if (pos[cp - 1] < e.length) {
                    int w = e[pos[cp - 1]++];
                    if (index[w] < 0) {
                        index[w] = low[w] = counter++;
                        stack[sp++] = w;
                        on[w] = true;
                        call[cp] = w;
                        pos[cp++] = 0;
                    } else if (on[w] && index[w] < low[u]) {
                        low[u] = index[w];
                    }
                    continue;
                }
                cp--;
                if (cp > 0) {
                    int p = call[cp - 1];
                    if (low[u] < low[p]) low[p] = low[u];
                }
                if (low[u] == index[u]) {
                    int start = sp - 1;
                    while (stack[start] != u) start--;
                    int[] scc = new int[sp - start];
                    for (int k = 0; k < scc.length; k++) {
                        scc[k] = stack[sp - 1 - k];
                        on[scc[k]] = false;
                    }
                    sp = start;
                    sccs.add(scc);
                }
            }
        }
        return sccs;
    }
}