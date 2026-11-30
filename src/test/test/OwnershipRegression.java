import java.lang.ref.WeakReference;

public final class OwnershipRegression {
    private interface Edge {
        Node apply(Node receiver, Node argument);
    }

    private static final class Node {
        final int value;
        Node next;

        Node(int value) {
            this.value = value;
        }
    }

    private static final class Keep implements Edge {
        public Node apply(Node receiver, Node argument) {
            receiver.next = argument;
            return receiver;
        }
    }

    private static final class Return implements Edge {
        public Node apply(Node receiver, Node argument) {
            return argument;
        }
    }

    public static void main(String[] args) {
        Edge[] edges = {new Keep(), new Return()};
        Node[] owners = new Node[513];
        Node anchor = new Node(73);
        WeakReference<Node> weak = new WeakReference<>(anchor);
        long sum = 0;
        for (int i = 0; i < 300_000; i++) {
            Node item = new Node(i);
            Node result = edges[i & 1].apply(anchor, item);
            if (result != ((i & 1) == 0 ? anchor : item)) throw new AssertionError(i);
            owners[i % owners.length] = item;
            if (i % 1024 == 0 && weak.get() != anchor) throw new AssertionError("lost strong root");
            sum += result.value;
        }
        Node[] copy = new Node[owners.length];
        System.arraycopy(owners, 0, copy, 0, owners.length);
        System.arraycopy(copy, 0, copy, 1, copy.length - 1);
        System.arraycopy(copy, 1, copy, 0, copy.length - 1);
        System.arraycopy(copy, 0, copy, 0, copy.length);
        for (int i = 0; i + 1 < copy.length; i++) {
            if (copy[i] != owners[i]) throw new AssertionError(i);
        }
        if (anchor.next.value != 299_998 || sum != 22_510_950_000L) throw new AssertionError(sum);
        System.out.println(sum);
    }
}
