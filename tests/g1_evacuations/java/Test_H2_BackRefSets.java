import java.util.ArrayList;
import java.util.Random;

import jdk.teraheap.TeraHeap;

// Stress the H2 back-reference sets (-XX:+TeraBackRefRemSet): H2 objects
// whose fields the application keeps changing to point to old and young H1
// objects, between young, mixed and Full GCs. With
// -XX:+VerifyTeraBackRefRemSet every pause checks that each H2 slot that
// points into an old region is in that region's set.
//
// The paths it covers:
//  - stores of old H1 objects into H2 instance fields and H2 array
//    elements (new references on dirty cards; compiled code marks the card
//    of the object header for an instance field)
//  - stores of young H1 objects that are promoted later
//  - mixed GCs that move the old targets to other old regions (their
//    regions are mostly garbage, so mixed GCs collect them first). The
//    first half of the nodes points only to old objects, so their cards
//    are old: with -XX:+TeraBackRefRemSetScan only the back-reference
//    sets lead the mixed GCs to them
//  - a Full GC in the middle (the sets become valid again at the next
//    concurrent-start pause)
// At the end every H2 slot must still point to the object stored in it.
public class Test_H2_BackRefSets {
  static final class Node {
    Object a;
    Object b;
    long v;
    Node next;
    Node(long v, Node next) { this.v = v; this.next = next; }
  }

  static final class Target {
    final long id;
    Target(long id) { this.id = id; }
  }

  static final int NODES = 100000;
  static final int ARRAY = 50000;       // 400KB: not humongous
  static final int OLDS = 20000;
  static final int ROUNDS = 40;
  static final int STORES = 20000;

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

  public static void main(String[] args) {
    final boolean enabled = TeraHeap.isEnabled();
    final Random rnd = new Random(7);

    // H2 data: a list of nodes and an array, moved to H2 by a Full GC
    Node head = null;
    for (int i = 0; i < NODES; i++)
      head = new Node(i, head);
    final Object[] arr = new Object[ARRAY];
    TeraHeap.h2TagAndMoveRoot(head, 1);
    TeraHeap.h2TagAndMoveRoot(arr, 2);
    System.gc();

    // Random access to the H2 nodes (from H1)
    final Node[] nodes = new Node[NODES];
    int inH2 = 0;
    int k = 0;
    for (Node x = head; x != null; x = x.next) {
      nodes[k++] = x;
      if (TeraHeap.isInH2(x))
        inH2++;
    }
    System.out.println("H2 nodes: " + inH2 + "/" + NODES + ", array in H2: " + TeraHeap.isInH2(arr));
    if (enabled)
      check(inH2 > 0 && TeraHeap.isInH2(arr), "the H2 data is in H2");

    // Old H1 targets, each next to a 1KB filler that dies once the targets
    // are old: their regions are mostly garbage, so mixed GCs move them
    final Target[] olds = new Target[OLDS];
    ArrayList<byte[]> fillers = new ArrayList<>();
    for (int i = 0; i < OLDS; i++) {
      olds[i] = new Target(i);
      fillers.add(new byte[1024]);
    }
    GC.gc();
    GC.gc();
    fillers = null;

    // What each slot must point to
    final long[] expA = new long[NODES];
    final long[] expB = new long[NODES];
    final long[] expArr = new long[ARRAY];
    java.util.Arrays.fill(expA, Long.MIN_VALUE);
    java.util.Arrays.fill(expB, Long.MIN_VALUE);
    java.util.Arrays.fill(expArr, Long.MIN_VALUE);

    // Nodes [0, NODES/2) get only old objects (their cards are old), nodes
    // [NODES/2, NODES) only young ones (their cards are young)
    final int HALF = NODES / 2;
    long nextYoung = 1L << 40;
    for (int round = 0; round < ROUNDS; round++) {
      for (int s = 0; s < STORES; s++) {
        final int n = rnd.nextInt(HALF);
        final int o = rnd.nextInt(OLDS);
        switch (rnd.nextInt(5)) {
          case 0: case 1:              // H2 field -> old object
            nodes[n].a = olds[o];
            expA[n] = o;
            break;
          case 2: {                    // H2 field -> young object
            final long id = nextYoung++;
            nodes[HALF + n].b = new Target(id);
            expB[HALF + n] = id;
            break;
          }
          case 3: {                    // H2 array element -> old object
            final int j = rnd.nextInt(ARRAY);
            arr[j] = olds[o];
            expArr[j] = o;
            break;
          }
          default:                     // the reference is gone
            nodes[n].a = null;
            expA[n] = Long.MIN_VALUE;
            break;
        }
      }

      if (round == ROUNDS / 2)
        System.gc();                   // Full GC
      else if (round % 4 == 3)
        GC.gc();                       // marking cycle and mixed GCs
      else
        GC.young_gc();
    }
    GC.gc();

    for (int i = 0; i < NODES; i++) {
      check(id(nodes[i].a) == expA[i], "node " + i + " field a: " + id(nodes[i].a) + " != " + expA[i]);
      check(id(nodes[i].b) == expB[i], "node " + i + " field b: " + id(nodes[i].b) + " != " + expB[i]);
      check(nodes[i].v == NODES - 1 - i, "node " + i + " value");
    }
    for (int j = 0; j < ARRAY; j++)
      check(id(arr[j]) == expArr[j], "array element " + j + ": " + id(arr[j]) + " != " + expArr[j]);

    if (failures > 0)
      throw new RuntimeException(failures + " check(s) failed");
    System.out.println("PASS");
  }
}
