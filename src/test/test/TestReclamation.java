import java.lang.ref.Reference;
import java.lang.ref.WeakReference;

/** Run natively with JN_RC_CHECK=1 to stress background reconciliation and deferred mutations. */
public final class TestReclamation {
    private static volatile Node published;
    private static volatile Node rescued;
    private static volatile WeakReference<Node> previous;
    private static volatile Throwable failure;
    private static volatile Node[] shared;
    private static final Node[] retained = new Node[2];

    private static final class Node {
        final int id;
        final byte[] payload;
        Node next;

        Node(int id) {
            this.id = id;
            payload = new byte[32 + (id & 511)];
            payload[payload.length - 1] = (byte) id;
        }
    }

    private static final class Unwind extends RuntimeException {
        final Node root;
        Unwind(Node root) { this.root = root; }
    }

    private static void verify(Node root) {
        Node cursor = root;
        for (int i = 0; i < 24; i++) {
            if (cursor.id != root.id + i || cursor.payload[cursor.payload.length - 1] != (byte) cursor.id)
                throw new AssertionError("Corrupt payload");
            cursor = cursor.next;
        }
        if (cursor != root) throw new AssertionError("Broken cycle");
    }

    private static void publish(int id) {
        Node root = new Node(id);
        Node last = root;
        for (int i = 1; i < 24; i++) last = last.next = new Node(id + i);
        last.next = root;
        published = root;
        if ((id & 255) == 0) throw new Unwind(root);
    }

    private static void overwrite(Node root) {
        Node[] slots = {root, root, root.next, null};
        System.arraycopy(slots, 0, slots, 1, 3);
        slots[0] = null;
        slots[1] = root.next.next;
        slots[1] = null;
        if (slots[2] != root || slots[3] != root.next) throw new AssertionError("Lost duplicate edge");
        verify(slots[2]);
        shared = slots;
    }

    private static void exercise(int base) {
        try {
            for (int i = 0; i < 20000 && failure == null; i++) {
                try {
                    publish(base + i);
                } catch (Unwind ex) {
                    verify(ex.root);
                    rescued = ex.root;
                }
                Node root = published;
                overwrite(root);
                Node[] other = shared;
                other[0] = root;
                other[0] = null;
                verify(other[2]);
                // Publish a new cycle through an already shared slot and keep only that edge.
                Node fresh = new Node(base + i);
                fresh.next = fresh;
                retained[base == 0 ? 0 : 1] = fresh;
                WeakReference<Node> weak = new WeakReference<>(root);
                Node[] local = new Node[] {root, root.next};
                if (weak.get() != root || local[1] != root.next) throw new AssertionError("Lost live root");
                verify(local[0]);
                // A concurrent promotion must keep the entire old cycle alive through clear().
                WeakReference<Node> old = previous;
                previous = weak;
                if (old != null) {
                    Node promoted = old.get();
                    old.clear();
                    if (old.get() != null) throw new AssertionError("Weak slot not cleared");
                    if (promoted != null) verify(promoted);
                }
                Reference.reachabilityFence(root);
            }
        } catch (Throwable ex) {
            failure = ex;
        }
    }

    public static void main(String[] args) throws InterruptedException {
        Thread other = new Thread(() -> exercise(100000));
        other.start();
        exercise(0);
        other.join();
        if (failure != null) throw new AssertionError(failure);
        verify(rescued);
        verify(published);
        for (int i = 0; i < retained.length; i++) {
            Node node = retained[i];
            if (node.next != node || node.id != i * 100000 + 19999)
                throw new AssertionError("Lost first shared edge");
            retained[i] = null;
        }
        published = rescued = null;
        shared = null;
        previous = null;
        System.out.println("Reclamation checks passed");
    }
}
