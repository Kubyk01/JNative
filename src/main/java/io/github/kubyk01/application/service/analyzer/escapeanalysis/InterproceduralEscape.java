package io.github.kubyk01.application.service.analyzer.escapeanalysis;

import io.github.kubyk01.application.service.analyzer.dependencyresolver.DependencyResolver;
import io.github.kubyk01.domain.analyzer.aliasanalysis.AliasAnalysisResult;
import io.github.kubyk01.domain.analyzer.aliasanalysis.AllocationSite;
import io.github.kubyk01.domain.analyzer.aliasanalysis.PointsToSet;
import io.github.kubyk01.domain.analyzer.escapeanalysis.EscapeStatus;
import io.github.kubyk01.domain.analyzer.escapeanalysis.EscapeSummary;
import io.github.kubyk01.domain.ir.BasicBlock;
import io.github.kubyk01.domain.ir.Function;
import io.github.kubyk01.domain.ir.Instruction;
import io.github.kubyk01.domain.ir.Module;
import io.github.kubyk01.domain.ir.Parameter;
import io.github.kubyk01.domain.ir.Value;
import io.github.kubyk01.util.LlvmUtil;
import lombok.extern.slf4j.Slf4j;
import reactor.core.scheduler.Scheduler;
import reactor.core.scheduler.Schedulers;

import java.util.ArrayList;
import java.util.List;
import java.util.Map;
import java.util.concurrent.ConcurrentHashMap;
import java.util.stream.IntStream;

import static io.github.kubyk01.util.LlvmUtil.isPointsToAllocation;

/**
 * Interprocedural escape fixed point: runs IntraproceduralEscape over every
 * live function and merges the results into a global site->status map.
 * <p>
 * Workers start from the shared globalStatus map. When a function raises a site,
 * every other function with a value that may point to it runs again: a list of
 * callers and allocators alone misses some, and then the result depends on the order.
 * <p>
 * The lattice is monotone (EscapeStatus.ordinal only grows), so the loop
 * terminates in O(sites x lattice height). globalStatus is a
 * ConcurrentHashMap: workers read it, the main thread writes after each
 * batch.
 */
@Slf4j
public class InterproceduralEscape {

    /**
     * Maximum number of functions processed in one parallel batch.
     * Matches the constant used by {@link io.github.kubyk01.application.service.analyzer.aliasanalysis.InterproceduralPointsTo}
     * so that the two fixed-point passes have the same memory footprint
     * profile. Without this limit the very first batch on a full JDK
     * closure is the entire reachable set (tens of thousands of
     * functions) and each element is a freshly built
     * {@code Map<AllocationSite, EscapeStatus>}.
     */
    private static final int EVAL_BATCH_SIZE = 2048;

    private final Module module;
    private final AliasAnalysisResult aliasResult;
    private final Map<String, EscapeSummary> summaries;
    private final DependencyResolver resolver;
    private final Scheduler scheduler;

    /**
     * Global best-known escape status per allocation site, shared across
     * every worker that evaluates an {@link IntraproceduralEscape}.
     *
     * <p>Concurrent because it is read by workers (through
     * {@link IntraproceduralEscape}'s seed mechanism and its
     * {@code getMaxStatus} fallback) and written by the main thread
     * after every batch. Iteration order is not observed anywhere, so
     * the weak consistency of {@link ConcurrentHashMap} is sufficient.</p>
     */
    private final Map<AllocationSite, EscapeStatus> globalStatus =
            new ConcurrentHashMap<>();

    public InterproceduralEscape(Module module,
                                 AliasAnalysisResult aliasResult,
                                 Map<String, EscapeSummary> summaries,
                                 DependencyResolver resolver) {
        this(module, aliasResult, summaries, resolver, Schedulers.single());
    }

    public InterproceduralEscape(Module module,
                                 AliasAnalysisResult aliasResult,
                                 Map<String, EscapeSummary> summaries,
                                 DependencyResolver resolver,
                                 Scheduler scheduler) {
        this.module = module;
        this.aliasResult = aliasResult;
        this.summaries = summaries;
        this.resolver = resolver;
        this.scheduler = (scheduler != null) ? scheduler : Schedulers.single();
    }

    /**
     * Runs the interprocedural fixed point and returns the final
     * site-to-status map.
     *
     * <p>The returned map is the {@link #globalStatus} field itself, not
     * a copy. Callers treat it as read-only after this method returns;
     * that convention is documented here and enforced only by the fact
     * that nothing in the codebase writes to the map after the fixed
     * point converges.</p>
     */
    public Map<AllocationSite, EscapeStatus> analyze() {

        // ------------------------------------------------------------------
        // Seed every allocation site to STACK.
        //
        // This is the lattice bottom. The fixed point only ever raises a
        // site's status, so the seed determines the "unreached" default
        // that intraprocedural analysis starts from.
        // ------------------------------------------------------------------
        List<? extends Function> jnLoop1 = module.getFunctions();
        for (Function func : jnLoop1) {
            if (func.getEntryBlock() == null) continue;
            for (BasicBlock block : func.getBlocks()) {
                for (Instruction inst : block.getInstructions()) {
                    if (isPointsToAllocation(inst) && inst.getResult() != null) {
                        PointsToSet pts = aliasResult.getPointsTo(inst.getResult());
                        for (AllocationSite site : pts.getSites()) {
                            globalStatus.put(site, EscapeStatus.STACK);
                        }
                    }
                }
            }
        }

        List<Function> live = new ArrayList<>();
        List<? extends Function> jnLoop3 = module.getFunctions();
        for (Function f : jnLoop3) {
            if (f.getEntryBlock() != null) live.add(f);
        }
        if (live.isEmpty()) return globalStatus;

        int n = live.size();
        // The batch that evaluated a function last, the one that raised a site last, and the function that did it.
        int[] evaluated = new int[n];
        int[] raised = new int[AllocationSite.count()];
        int[] raisedBy = new int[raised.length];
        NativeBodyEscapeAnalyzer nativeAnalyzer = new NativeBodyEscapeAnalyzer(resolver);
        // Points-to and function summaries are final throughout this pass.
        Map<String, EscapeSummary> dispatch = new ConcurrentHashMap<>();
        List<Integer> all = IntStream.range(0, n).boxed().toList(), work = all;
        long processed = 0;
        int batches = 0, rounds = 0;

        while (!work.isEmpty()) {
            rounds++;
            for (int from = 0; from < work.size(); from += EVAL_BATCH_SIZE) {
                int batch = ++batches;
                List<Integer> part = work.subList(from, Math.min(work.size(), from + EVAL_BATCH_SIZE));
                List<Map<AllocationSite, EscapeStatus>> results = LlvmUtil.parallelMapOrdered(part, scheduler,
                    f -> new IntraproceduralEscape(live.get(f), aliasResult, summaries, resolver, globalStatus, nativeAnalyzer,
                        dispatch).analyze());
                for (int i = 0; i < part.size(); i++) {
                    int f = part.get(i);
                    evaluated[f] = batch;
                    results.get(i).forEach((site, status) -> {
                        if (status.ordinal() <= globalStatus.getOrDefault(site, EscapeStatus.STACK).ordinal()) return;
                        globalStatus.put(site, status);
                        raised[site.getId()] = batch;
                        raisedBy[site.getId()] = f;
                    });
                }
                processed += part.size();
            }
            // A function counts on the status of every site that its values may point to.
            List<Boolean> outdated = LlvmUtil.parallelMapOrdered(all, scheduler, f -> {
                Function function = live.get(f);
                for (Parameter p : function.getParameters()) if (outdated(p, f, evaluated[f], raised, raisedBy)) return true;
                for (BasicBlock block : function.getBlocks()) {
                    for (Instruction inst : block.getInstructions()) {
                        if (outdated(inst.getResult(), f, evaluated[f], raised, raisedBy)) return true;
                    }
                }
                return false;
            });
            work = all.stream().filter(outdated::get).toList();
        }

        System.out.println("InterproceduralEscape: converged after "
                + processed + " function evaluations in " + rounds + " round(s)");
        return globalStatus;
    }

    private boolean outdated(Value value, int function, int evaluated, int[] raised, int[] raisedBy) {
        if (value == null) return false;
        PointsToSet sites = aliasResult.getPointsTo(value);
        for (long c = sites.cursor(); sites.has(c); c = sites.next(c)) {
            int site = sites.id(c);
            if (raised[site] >= evaluated && raisedBy[site] != function) return true;
        }
        return false;
    }
}