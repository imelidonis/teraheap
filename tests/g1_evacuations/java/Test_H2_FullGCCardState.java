import java.lang.ref.WeakReference;
import java.util.ArrayList;

import jdk.teraheap.TeraHeap;

// The H2 cards a Full GC leaves. In a Full GC that records the
// back-reference sets (TeraH2TargetBitmap), every H1 object is old after
// it, so an H2 card with a backward reference is old (the young GCs skip
// it, the sets cover it), except a card with a reference to a humongous
// object, which is young: every young GC scans it, so a humongous object
// that only H2 references is never reclaimed eagerly.
//
// A Full GC moves to H2 what the tagged root and the H2 objects reach,
// except class mirrors, Reference objects and arrays of them: the H1
// targets are WeakReferences and humongous arrays of class mirrors. Two
// paths set the cards:
//  - phase 1: the fields of the objects the Full GC moves to H2. Targets:
//    young WeakReferences, old ones next to fillers that die after the
//    Full GC (mixed GCs move them), and humongous arrays;
//  - phase 2: the H2 slots the Full GC scans, stored after the nodes moved
//    to H2. Targets: young WeakReferences and new humongous arrays.
// Only one node in HUM_EVERY points to a humongous array, so most cards
// have only references to old objects after the Full GC. The humongous
// arrays are referenced only by the H2 nodes. After young GCs (eager
// reclaim of humongous objects) and after marking cycles with mixed GCs,
// every H2 slot must point to the object stored in it.
//
// Run it with:
//   -x "-XX:+UnlockDiagnosticVMOptions -XX:+TeraBackRefRemSet -XX:+TeraBackRefRemSetScan
//       -XX:+TeraH2TargetBitmap -XX:+TeraFullGCUseBackRefSets -XX:+VerifyTeraBackRefRemSet"
// With -XX:+TeraHeapStatistics, [FULL_CARDS] prints the H2 cards by state
// after each Full GC. With the default flags it checks the old path
// (dirty and young cards).
public class Test_H2_FullGCCardState {
  static final class Node {
    WeakReference<Target> wa;   // phase 1: young at the Full GC
    WeakReference<Target> wb;   // phase 1: old, its region becomes garbage
    Class<?>[] ha;              // phase 1: humongous, or null
    WeakReference<Target> wc;   // phase 2: young at the Full GC
    Class<?>[] hc;              // phase 2: humongous, or null
    final long v;
    Node next;
    Node(long v, Node next) { this.v = v; this.next = next; }
  }

  static final class Target {
    final long id;
    Target(long id) { this.id = id; }
  }

  static final int NODES = 50000;
  static final int HUM_EVERY = 1000;
  static final int HUMS = 4;
  static final int HUM_LEN = 128 * 1024;   // 1 MB: humongous
  static final int FILLER = 512;
  static final int AGE_GCS = 4;
  static final int CYCLES = 4;

  // The referents of the WeakReferences, kept in H1
  static Target[] keepA;
  static Target[] keepB;
  static Target[] keepC;
  static int failures = 0;

  static void check(boolean ok, String what) {
    if (!ok) {
      if (failures < 10)
        System.out.println("FAIL  " + what);
      failures++;
    }
  }

  // A humongous array of class mirrors; 'k' tells the arrays apart
  static Class<?>[] mirrors(int k) {
    final Class<?>[] c = new Class<?>[HUM_LEN];
    c[0] = Target.class;
    c[k + 1] = Node.class;
    c[HUM_LEN - 1] = Target.class;
    return c;
  }

  static boolean isMirrors(Class<?>[] c, int k) {
    return c != null && c.length == HUM_LEN && c[0] == Target.class && c[k + 1] == Node.class &&
           c[k + 2] == null && c[HUM_LEN - 1] == Target.class;
  }

  static boolean hasHumongous(int i) {
    return i % HUM_EVERY == 0;
  }

  // The index of a node: its value
  static int index(Node n) {
    return (int) n.v;
  }

  static void checkPhase1(Node[] nodes, String when) {
    for (int i = 0; i < NODES; i++) {
      final Node n = nodes[i];
      check(n.v == i, when + ": node " + i + " value " + n.v);
      check(n.wa != null && n.wa.get() == keepA[i], when + ": node " + i + " weak reference wa changed");
      check(n.wb != null && n.wb.get() == keepB[i], when + ": node " + i + " weak reference wb changed");
      if (hasHumongous(i))
        check(isMirrors(n.ha, (i / HUM_EVERY) % HUMS), when + ": node " + i + " humongous array ha changed");
      else
        check(n.ha == null, when + ": node " + i + " ha not null");
    }
  }

  static void checkPhase2(Node[] nodes, String when) {
    checkPhase1(nodes, when);
    for (int i = 0; i < NODES; i++) {
      final Node n = nodes[i];
      check(n.wc != null && n.wc.get() == keepC[i], when + ": node " + i + " weak reference wc changed");
      if (hasHumongous(i))
        check(isMirrors(n.hc, HUMS + (i / HUM_EVERY) % HUMS), when + ": node " + i + " humongous array hc changed");
      else
        check(n.hc == null, when + ": node " + i + " hc not null");
    }
  }

  static void check(Node[] nodes, boolean phase2, String when) {
    if (phase2)
      checkPhase2(nodes, when);
    else
      checkPhase1(nodes, when);
  }

  // Young GCs: a humongous object that only H2 references survives them
  // only if its H2 cards are scanned
  static void youngGCs(Node[] nodes, boolean phase2, String when) {
    for (int i = 0; i < 6; i++) {
      for (int k = 0; k < 2000; k++)
        new Target(k);   // garbage
      GC.young_gc();
    }
    check(nodes, phase2, when + ", young GCs");
  }

  static void cycles(Node[] nodes, boolean phase2, String when) {
    for (int c = 0; c < CYCLES; c++) {
      GC.gc();
      check(nodes, phase2, when + ", marking cycle " + c);
    }
  }

  public static void main(String[] args) {
    // H2 data: a list of nodes. The nodes are reached only from the list
    // until it moves to H2: the Full GC labels what it reaches first from
    // the tagged root
    Node head = null;
    for (int i = 0; i < NODES; i++)
      head = new Node(i, head);

    keepA = new Target[NODES];
    keepB = new Target[NODES];
    keepC = new Target[NODES];
    for (int i = 0; i < NODES; i++) {
      keepA[i] = new Target(i);
      keepB[i] = new Target(i);
      keepC[i] = new Target(i);
    }

    // Old weak references, each next to a filler that stays live through
    // the Full GC and dies after it
    ArrayList<byte[]> fillers = new ArrayList<>();
    for (Node x = head; x != null; x = x.next) {
      x.wb = new WeakReference<>(keepB[index(x)]);
      fillers.add(new byte[FILLER]);
    }
    for (int i = 0; i < AGE_GCS; i++)
      GC.young_gc();

    // Humongous arrays for a few nodes; young weak references
    Class<?>[][] hums = new Class<?>[HUMS][];
    for (int j = 0; j < HUMS; j++)
      hums[j] = mirrors(j);
    for (Node x = head; x != null; x = x.next) {
      final int i = index(x);
      if (hasHumongous(i))
        x.ha = hums[(i / HUM_EVERY) % HUMS];
      x.wa = new WeakReference<>(keepA[i]);
    }
    hums = null;

    // Phase 1: the Full GC moves the nodes to H2
    TeraHeap.h2TagAndMoveRoot(head, 1);
    System.gc();
    final Node[] nodes = new Node[NODES];
    for (Node x = head; x != null; x = x.next)
      nodes[index(x)] = x;
    head = null;
    int inH2 = 0;
    for (int i = 0; i < NODES; i++)
      if (TeraHeap.isInH2(nodes[i])) inH2++;
    System.out.println("H2 nodes: " + inH2 + "/" + NODES);
    if (TeraHeap.isEnabled()) {
      // A stale stack slot can reach the end of the list first (fastdebug):
      // those nodes are not labeled and stay in H1
      check(inH2 > NODES / 2, "most nodes are in H2");
      check(!TeraHeap.isInH2(nodes[0].ha) && !TeraHeap.isInH2(nodes[0].wa) && !TeraHeap.isInH2(nodes[0].wb),
            "the phase 1 targets stay in H1");
    }
    checkPhase1(nodes, "phase 1, after the Full GC");

    // The fillers die: mixed GCs move the old weak references
    fillers = null;
    youngGCs(nodes, false, "phase 1");
    cycles(nodes, false, "phase 1");

    // Phase 2: H2 slots to young weak references and new humongous arrays
    // (dirty cards); the Full GC scans them
    Class<?>[][] hums2 = new Class<?>[HUMS][];
    for (int j = 0; j < HUMS; j++)
      hums2[j] = mirrors(HUMS + j);
    for (int i = 0; i < NODES; i++) {
      nodes[i].wc = new WeakReference<>(keepC[i]);
      if (hasHumongous(i))
        nodes[i].hc = hums2[(i / HUM_EVERY) % HUMS];
    }
    hums2 = null;
    System.gc();
    if (TeraHeap.isEnabled())
      check(!TeraHeap.isInH2(nodes[0].hc) && !TeraHeap.isInH2(nodes[0].wc), "the phase 2 targets stay in H1");
    checkPhase2(nodes, "phase 2, after the Full GC");
    youngGCs(nodes, true, "phase 2");
    cycles(nodes, true, "phase 2");

    // Another Full GC with nothing young
    System.gc();
    youngGCs(nodes, true, "after the last Full GC");
    checkPhase2(nodes, "at the end");

    if (failures > 0)
      throw new RuntimeException(failures + " check(s) failed");
    System.out.println("PASS");
  }
}
