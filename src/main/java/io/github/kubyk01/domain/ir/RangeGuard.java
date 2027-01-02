package io.github.kubyk01.domain.ir;

import java.util.List;

/**
 * What {@link Opcode#RANGE_GUARD} tests before a loop that counts from {@code init} towards {@code limit}: if it
 * {@code holds}, no array of the loop is null and no index leaves its array. All numbers named operand are
 * positions in the operand list of the instruction.
 *
 * @param limitIsLength the limit is the length of the array at that position
 * @param step          operand, or -1 for {@code constantStep}
 * @param up            the counter grows
 * @param inclusive     the body still runs when the counter equals the limit
 * @param untilEqual    the loop ends only when the counter equals the limit
 * @param arrays        operands, each array once
 * @param separate      no round touches an element that another round writes
 */
public record RangeGuard(Temporary holds, int init, int limit, boolean limitIsLength, int step, long constantStep,
                         boolean up, boolean inclusive, boolean untilEqual, List<Integer> arrays, List<Access> accesses,
                         boolean separate) {

    /** The index is {@code factor * counter + constant + terms}. */
    public record Access(int array, long factor, long constant, List<Term> terms) {}

    public record Term(int operand, long factor) {}
}
