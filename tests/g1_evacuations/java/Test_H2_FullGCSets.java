import java.lang.ref.WeakReference;

import jdk.teraheap.TeraHeap;

// A Full GC with -XX:+TeraFullGCUseBackRefSets. Every H2 node points to the
// same few old H1 objects (a class mirror and a WeakReference, which are
// never labeled, and one shared object), as in HBase: their regions can get
// large back-reference sets, and then the Full GC keeps them in
// place. Each node also points to its own Leaf, replaced between Full GCs
// by young objects (dirty and young cards) that the Full GC moves.
// After each Full GC every H2 slot must point to the object stored in it.
//
// Run it with the new Full GC path:
//   -x "-XX:+UnlockDiagnosticVMOptions -XX:+TeraBackRefRemSet -XX:+TeraBackRefRemSetScan
//       -XX:+TeraH2TargetBitmap -XX:+TeraFullGCUseBackRefSets -XX:+VerifyTeraBackRefRemSet"
// With the default flags it checks the old Full GC path. To pin regions
// (keep them in place), also add -XX:TeraBackRefRemSetSparseMax=1
// -XX:TeraBackRefRemSetCoarsePercent=1 -XX:TeraFullGCPinSetPercent=0: the
// sets become Coarse and every region with a Coarse set is pinned.
public class Test_H2_FullGCSets {
  static final class Hot {
    final long v;
    Hot(long v) { this.v = v; }
  }

  static final class Leaf {
    final long v;
    Leaf(long v) { this.v = v; }
  }

  static final class Node {
    Class<?> c;
    WeakReference<Hot> w;
    Hot h;
    Leaf leaf;
    final long v;
    Node(long v) { this.v = v; }
  }

  static final int ARRAYS = 40;
  static final int PER_ARRAY = 5000;
  static final int AGE_GCS = 10;

  static Hot hot;
  static WeakReference<Hot> weak;
  static int failures = 0;

  static void check(boolean ok, String what) {
    if (!ok) {
      if (failures < 10)
        System.out.println("FAIL  " + what);
      failures++;
    }
  }

  static void checkAll(Node[][] arrays, long leafBase, int round) {
    for (int a = 0; a < ARRAYS; a++) {
      for (int i = 0; i < PER_ARRAY; i++) {
        final Node n = arrays[a][i];
        final long v = (long) a * PER_ARRAY + i;
        check(n.v == v, "round " + round + ": node " + v + " has v " + n.v);
        check(n.c == Hot.class, "round " + round + ": node " + v + " class mirror changed");
        check(n.w == weak && n.w.get() == hot, "round " + round + ": node " + v + " weak reference changed");
        check(n.h == hot && n.h.v == 42, "round " + round + ": node " + v + " shared object changed");
        final long lv = (i % 2 == 0) ? leafBase + v : v;
        check(n.leaf != null && n.leaf.v == lv, "round " + round + ": node " + v + " leaf " +
              (n.leaf == null ? "null" : Long.toString(n.leaf.v)) + " expected " + lv);
      }
    }
  }

  public static void main(String[] args) {
    hot = new Hot(42);
    weak = new WeakReference<>(hot);
    for (int i = 0; i < AGE_GCS; i++)
      GC.young_gc();

    final Node[][] arrays = new Node[ARRAYS][];
    for (int a = 0; a < ARRAYS; a++) {
      arrays[a] = new Node[PER_ARRAY];
      for (int i = 0; i < PER_ARRAY; i++) {
        final Node n = new Node((long) a * PER_ARRAY + i);
        n.c = Hot.class;
        n.w = weak;
        n.h = hot;
        n.leaf = new Leaf(n.v);
        arrays[a][i] = n;
      }
    }
    for (int i = 0; i < AGE_GCS; i++)
      GC.young_gc();
    for (int a = 0; a < ARRAYS; a++)
      TeraHeap.h2TagAndMoveRoot(arrays[a], a + 1);
    // Marking labels the nodes, the mixed GCs move them to H2
    GC.gc();
    GC.gc();
    int inH2 = 0;
    for (int a = 0; a < ARRAYS; a++)
      if (TeraHeap.isInH2(arrays[a][0])) inH2++;
    System.out.println("arrays with nodes in H2: " + inH2 + "/" + ARRAYS);
    checkAll(arrays, 0, 0);

    for (int round = 1; round <= 3; round++) {
      // New leaves for the even nodes: young objects on dirty H2 cards;
      // some are promoted before the Full GC
      final long base = 1_000_000L * round;
      for (int a = 0; a < ARRAYS; a++)
        for (int i = 0; i < PER_ARRAY; i += 2)
          arrays[a][i].leaf = new Leaf(base + (long) a * PER_ARRAY + i);
      GC.young_gc();
      if (round == 2) {
        for (int i = 0; i < AGE_GCS; i++)
          GC.young_gc();
        GC.gc();
      }
      System.gc();
      checkAll(arrays, base, round);
      System.out.println("round " + round + " done, failures " + failures);
    }

    if (failures > 0)
      throw new RuntimeException(failures + " check(s) failed");
    System.out.println("PASS");
  }
}
