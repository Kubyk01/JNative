package io.github.kubyk01.application.service.codegen.llvm.speculative_optimisation;

import io.github.kubyk01.domain.ir.*;

import java.util.StringJoiner;
import java.util.regex.Pattern;

import static io.github.kubyk01.application.service.codegen.llvm.LlvmTypeMapper.toLlvmType;

/** One exact argument tuple per thread and method. Deopt happens before any Java work. */
public final class SpeculativeOptimization {
    private static final Pattern WRAPPED = Pattern.compile("(?m)^(define [^\\n]*@([\\w.$]+)\\([^\\n]*\\n)entry:\\n"
        + "  %state = load i8, i8\\* @__jn_spec\\.\\2\\.state\\n[\\s\\S]*?^define internal [^\\n]*@__jn_spec\\.\\2\\.body\\([^\\n]*\\n");

    private SpeculativeOptimization() {}

    /** The functions of a unit as they were: code that is loaded into a running program cannot have thread-local variables. */
    public static String remove(String unit) {
        return unit.contains("@__jn_spec.") ? WRAPPED.matcher(unit).replaceAll("$1") : unit;
    }

    private static boolean scalar(Type type) {
        return type.isPrimitive() && !type.isVoid();
    }

    private static boolean eligible(Function fn) {
        if (!fn.getName().startsWith("fn_") || fn.isJniNative() || fn.getRcHolds() != 0
                || !scalar(fn.getReturnType()) || fn.getParameters().isEmpty()
                || fn.getEntryBlock() == null
                || (fn.getTryCatchRanges() != null && !fn.getTryCatchRanges().isEmpty())) return false;
        for (Parameter p : fn.getParameters()) if (!scalar(p.getType())) return false;

        boolean returns = false;
        int work = 0;
        boolean loop = false;
        var seen = new java.util.HashSet<BasicBlock>();
        for (BasicBlock block : fn.getBlocks()) {
            Terminator end = block.getTerminator();
            if (end instanceof ReturnTerminator ret) {
                if (ret.getValue() == null || !scalar(ret.getValue().getType())) return false;
                returns = true;
            } else if (end instanceof CondBranchTerminator branch) {
                if (!scalar(branch.getCondition().getType())) return false;
            } else if (!(end instanceof BranchTerminator)) return false;
            seen.add(block);
            for (BasicBlock target : end.getTargets()) if (seen.contains(target)) loop = true;

            for (Instruction inst : block.getInstructions()) {
                switch (inst.getOpcode()) {
                    // LOAD and STORE address this invocation's local slots only.
                    case LOAD, STORE, CAST, PHI, NOP -> {}
                    case ADD, SUB, MUL, EQ, NE, LT, LE, GT, GE, AND, OR,
                         XOR, SHL, SHR, USHR, SELECT -> work++;
                    default -> { return false; }
                }
                if (inst.getRcHold() >= 0 || inst.isRcStore()
                        || (inst.getResult() != null && !scalar(inst.getResult().getType()))) return false;
                for (Value v : inst.getOperands()) if (!scalar(v.getType())) return false;
            }
        }
        // A straight-line body must amortize TLS access and each argument comparison.
        return returns && work > 0 && (loop || work >= 8 + 2 * fn.getParameters().size());
    }

    public static String emit(Function fn, String signature, String original) {
        // Also reject helpers inserted during lowering, including runtime and RC calls.
        if (!eligible(fn) || original.contains(" call ") || original.contains(" invoke ")) return original;

        String base = "@__jn_spec." + fn.getName();
        String result = toLlvmType(fn.getReturnType());
        StringBuilder globals = new StringBuilder();
        StringBuilder guard = new StringBuilder();
        StringBuilder save = new StringBuilder();
        StringJoiner args = new StringJoiner(", ");
        String match = "true";
        for (int i = 0; i < fn.getParameters().size(); i++) {
            String type = toLlvmType(fn.getParameters().get(i).getType());
            String arg = "%param_" + i;
            args.add(type + " " + arg);
            String key = base + ".arg" + i;
            if (type.equals("double") || type.equals("float")) {
                String bits = type.equals("double") ? "i64" : "i32";
                guard.append("  %bits").append(i).append(" = bitcast ").append(type).append(" ")
                        .append(arg).append(" to ").append(bits).append("\n");
                arg = "%bits" + i;
                type = bits;
            }
            globals.append(key).append(" = internal thread_local global ").append(type).append(" 0\n");
            guard.append("  %old").append(i).append(" = load ").append(type).append(", ")
                    .append(type).append("* ").append(key).append("\n")
                    .append("  %eq").append(i).append(" = icmp eq ").append(type).append(" ")
                    .append(arg).append(", %old").append(i).append("\n")
                    .append("  %same").append(i).append(" = and i1 ").append(match)
                    .append(", %eq").append(i).append("\n");
            match = "%same" + i;
            save.append("  store ").append(type).append(" ").append(arg).append(", ")
                    .append(type).append("* ").append(key).append("\n");
        }

        // Zero seeds the first tuple. A bounded hit credit pays for subsequent misses.
        // Negative states bypass argument traffic for 64 calls before a new trial.
        String wrapper = """
                entry:
                  %state = load i8, i8* $base.state
                  %disabled = icmp slt i8 %state, 0
                  br i1 %disabled, label %bypass, label %guard
                guard:
                $guard  %valid = icmp ne i8 %state, 0
                  %hit = and i1 %valid, $match
                  br i1 %hit, label %cached, label %uncommon.trap
                cached:
                  %reward = add i8 %state, 2
                  %full = icmp ugt i8 %reward, 8
                  %credit = select i1 %full, i8 8, i8 %reward
                  store i8 %credit, i8* $base.state
                  %value = load $ret, $ret* $base.value
                  ret $ret %value
                uncommon.trap:
                  %unstable = icmp eq i8 %state, 1
                  br i1 %unstable, label %bypass, label %deopt
                bypass:
                  %tick = add i8 %state, 1
                  %remaining = select i1 %disabled, i8 %tick, i8 -64
                  store i8 %remaining, i8* $base.state
                  %plain = tail call $ret $base.body($args)
                  ret $ret %plain
                deopt:
                  %fresh = call $ret $base.body($args)
                $save  store $ret %fresh, $ret* $base.value
                  %cost = sub i8 %state, 1
                  %next = select i1 %valid, i8 %cost, i8 4
                  store i8 %next, i8* $base.state
                  ret $ret %fresh
                }

                $base.state = internal thread_local global i8 0
                $base.value = internal thread_local global $ret zeroinitializer
                """.replace("$guard", guard).replace("$match", match).replace("$save", save)
                .replace("$args", args.toString()).replace("$ret", result).replace("$base", base);
        return signature + wrapper + globals + "\ndefine internal " + result + " " + base
                + ".body(" + args + ") \"frame-pointer\"=\"all\" {\n" + original.substring(signature.length());
    }
}
