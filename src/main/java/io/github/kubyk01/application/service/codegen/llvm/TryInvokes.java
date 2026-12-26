package io.github.kubyk01.application.service.codegen.llvm;

import java.util.HashMap;
import java.util.Map;
import java.util.regex.Matcher;
import java.util.regex.Pattern;

final class TryInvokes {
    static final String BEGIN = ";;try ";
    static final String END = ";;end";

    private static final Pattern CALL = Pattern.compile("^  (%\\S+ = )?call (.*)$");
    private static final Pattern LABEL = Pattern.compile("^([\\w.$-]+):.*$");
    private static final Pattern INCOMING = Pattern.compile(", %([\\w.$-]+) \\]");
    private static final Pattern NO_THROW = Pattern.compile("@(?:llvm\\.|__jnative_(?:rc_(?!new_array)|weak_"
            + "|borrow_|try_|instanceof|array_instanceof|catch_matches|stateless_lambda"
            + "|block_|new\\(|recorded_|saw_receiver))");

    private TryInvokes() {}

    static String rewrite(String function) {
        String[] lines = function.split("\n", -1);
        StringBuilder out = new StringBuilder(function.length() + function.length() / 4);
        Map<String, String> lastPart = new HashMap<>();
        String block = "entry";
        String pad = null;
        int parts = 0;
        for (int i = 0; i < lines.length; i++) {
            String line = lines[i];
            if (line.startsWith(BEGIN)) {
                pad = line.substring(BEGIN.length());
                continue;
            }
            if (line.equals(END)) {
                pad = null;
                continue;
            }
            Matcher label = LABEL.matcher(line);
            if (label.matches()) block = label.group(1);
            Matcher call = pad == null ? null : CALL.matcher(line);
            if (call != null && call.matches() && !NO_THROW.matcher(line).find()) {
                String next = "after_call_" + parts++;
                out.append("  ").append(call.group(1) == null ? "" : call.group(1)).append("invoke ").append(call.group(2))
                        .append(" to label %").append(next).append(" unwind label %").append(pad).append("\n")
                        .append(next).append(":\n");
                lastPart.put(block, next);
                continue;
            }
            out.append(line);
            if (i < lines.length - 1) out.append("\n");
        }
        if (lastPart.isEmpty()) return out.toString();
        StringBuilder renamed = new StringBuilder(out.length());
        String text = out.toString();
        int start = 0;
        while (start < text.length()) {
            int end = text.indexOf('\n', start);
            if (end < 0) end = text.length() - 1;
            String line = text.substring(start, end + 1);
            if (line.contains(" = phi ")) {
                Matcher in = INCOMING.matcher(line);
                line = in.replaceAll(m -> Matcher.quoteReplacement(", %" + lastPart.getOrDefault(m.group(1), m.group(1)) + " ]"));
            }
            renamed.append(line);
            start = end + 1;
        }
        return renamed.toString();
    }
}
