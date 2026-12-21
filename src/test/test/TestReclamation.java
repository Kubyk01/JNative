import java.lang.ref.Reference;
import java.lang.ref.WeakReference;

/** Run as a native executable with JN_RC_CHECK=1 and both values of JNATIVE_ASYNC_RECON. */
public final class TestReclamation {
    private static volatile Node published;
    private static volatile Node rescued;
    private static volatile Throwable failure;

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
                WeakReference<Node> weak = new WeakReference<>(root);
                Node[] local = new Node[] {root, root.next};
                if (weak.get() != root || local[1] != root.next) throw new AssertionError("Lost live root");
                verify(local[0]);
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
        published = rescued = null;
        System.out.println("Reclamation checks passed");
    }
}
