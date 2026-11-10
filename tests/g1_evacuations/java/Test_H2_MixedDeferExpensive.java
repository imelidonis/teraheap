import java.util.ArrayList;
import java.util.Random;

import jdk.teraheap.TeraHeap;

// Mixed GCs with -XX:+TeraMixedDeferExpensiveRegions. Every H2 node points
// to an old H1 target, and the targets share a few old regions whose
// fillers die: these regions are mostly garbage, so they are the first
// mixed GC candidates, and their back-reference sets are large. A mixed GC
// defers such a region (it leaves the candidates) when its predicted H2
// set scan is above TeraMixedDeferRegionH2ScanMs.
//
// Between the marking cycles the nodes get new targets: old ones from the
// same regions and young ones. At the end, also after a Full GC, every H2
// slot must point to the object stored in it.
//
// Run it with:
//   -x "-XX:+UnlockDiagnosticVMOptions -XX:+TeraBackRefRemSet -XX:+TeraBackRefRemSetScan
//       -XX:+TeraH2TargetBitmap -XX:+TeraH2ScanPauseModel -XX:+TeraMixedDeferExpensiveRegions
//       -XX:TeraMixedDeferRegionH2ScanMs=1 -XX:+VerifyTeraBackRefRemSet"
// With -XX:+TeraHeapStatistics each deferral prints a [SHRS][CSET_DEFER]
// line.
public class Test_H2_MixedDeferExpensive {
  static final class Node {
    Object a;
    Object b;
    final long v;
    Node next;
    Node(long v, Node next) { this.v = v; this.next = next; }
  }

  static final class Target {
    final long id;
    Target(long id) { this.id = id; }
  }

  static final int NODES = 200000;
  static final int OLDS = 20000;
  static final int ROUNDS = 12;
  static final int STORES = 50000;

  static int failures = 0;

  static void check(boolean ok, String what) {
    if (!ok) {
      if (failures < 10)
        System.out.println("FAIL  " + what);
      failures++;
    }
  }

  static long id(Object o) {
    return o == null ? Long.MIN_VALUE : ((Target) o).id;
  }

  static void checkAll(Node[] nodes, long[] expA, long[] expB, String when) {
    for (int i = 0; i < NODES; i++) {
      check(id(nodes[i].a) == expA[i], when + ": node " + i + " field a: " + id(nodes[i].a) + " != " + expA[i]);
      check(id(nodes[i].b) == expB[i], when + ": node " + i + " field b: " + id(nodes[i].b) + " != " + expB[i]);
      check(nodes[i].v == NODES - 1 - i, when + ": node " + i + " value");
    }
  }

  public static void main(String[] args) {
    final boolean enabled = TeraHeap.isEnabled();
    final Random rnd = new Random(11);

    // H2 data: a list of nodes, moved to H2 by a Full GC
    Node head = null;
    for (int i = 0; i < NODES; i++)
      head = new Node(i, head);
    TeraHeap.h2TagAndMoveRoot(head, 1);
    System.gc();

    final Node[] nodes = new Node[NODES];
    int inH2 = 0;
    int k = 0;
    for (Node x = head; x != null; x = x.next) {
      nodes[k++] = x;
      if (TeraHeap.isInH2(x))
        inH2++;
    }
    System.out.println("H2 nodes: " + inH2 + "/" + NODES);
    if (enabled)
      check(inH2 > 0, "the H2 data is in H2");

    // Old H1 targets, each next to a 1KB filler that dies once the targets
    // are old: few regions, mostly garbage
    final Target[] olds = new Target[OLDS];
    ArrayList<byte[]> fillers = new ArrayList<>();
    for (int i = 0; i < OLDS; i++) {
      olds[i] = new Target(i);
      fillers.add(new byte[1024]);
    }
    GC.gc();
    GC.gc();
    fillers = null;

    // Every node points to a target: each target region gets the cards of
    // all the nodes
    final long[] expA = new long[NODES];
    final long[] expB = new long[NODES];
    java.util.Arrays.fill(expB, Long.MIN_VALUE);
    for (int i = 0; i < NODES; i++) {
      nodes[i].a = olds[i % OLDS];
      expA[i] = i % OLDS;
    }

    long nextYoung = 1L << 40;
    for (int round = 0; round < ROUNDS; round++) {
      for (int s = 0; s < STORES; s++) {
        final int n = rnd.nextInt(NODES);
        switch (rnd.nextInt(4)) {
          case 0: case 1: {            // H2 field -> old target
            final int o = rnd.nextInt(OLDS);
            nodes[n].a = olds[o];
            expA[n] = o;
            break;
          }
          case 2: {                    // H2 field -> young object
            final long id = nextYoung++;
            nodes[n].b = new Target(id);
            expB[n] = id;
            break;
          }
          default:                     // the reference is gone
            nodes[n].b = null;
            expB[n] = Long.MIN_VALUE;
            break;
        }
      }
      // Marking cycle and mixed GCs: the target regions are candidates
      GC.gc();
      checkAll(nodes, expA, expB, "round " + round);
      System.out.println("round " + round + " done, failures " + failures);
    }

    System.gc();
    checkAll(nodes, expA, expB, "after the Full GC");
    GC.gc();
    checkAll(nodes, expA, expB, "after the last mixed GCs");

    if (failures > 0)
      throw new RuntimeException(failures + " check(s) failed");
    System.out.println("PASS");
  }
}
