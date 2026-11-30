import java.lang.management.GarbageCollectorMXBean;
import java.lang.management.ManagementFactory;
import java.util.ArrayList;

import jdk.teraheap.TeraHeap;

// A Full GC started by -XX:TeraFullGCOccupancyPercent. The test keeps more
// than half of H1 live in the old generation, and H2 nodes point to old and
// young H1 objects. The occupancy is checked at the end of each marking
// cycle (after the last mixed GC, or at Cleanup when no mixed GCs follow).
//
// Phase 1: marking cycles until the occupancy Full GC runs; exactly one Full
// GC must follow (every cycle ends above the threshold, but a second request
// waits for TeraFullGCMinIntervalSec).
// Phase 2: more marking cycles within the minimum interval: no Full GC.
// Every H2 slot must still point to the object stored in it.
//
// Run it with:
//   -x "-XX:TeraFullGCOccupancyPercent=50 -XX:TeraFullGCMinIntervalSec=60"
public class Test_H2_OccupancyFullGC {
  static final class Node {
    Object a;
    final long v;
    Node next;
    Node(long v, Node next) { this.v = v; this.next = next; }
  }

  static final class Target {
    final long id;
    Target(long id) { this.id = id; }
  }

  static final int NODES = 100000;
  static final int OLDS = 20000;
  // About 65% of H1, above 50% of the old generation capacity
  static final long LIVE_BYTES = Runtime.getRuntime().maxMemory() / 100 * 65;
  static final int CHUNK = 128 << 10;    // not humongous

  static int failures = 0;

  static void check(boolean ok, String what) {
    if (!ok) {
      if (failures < 10)
        System.out.println("FAIL  " + what);
      failures++;
    }
  }

  static long fullGCs() {
    long n = 0;
    for (GarbageCollectorMXBean b : ManagementFactory.getGarbageCollectorMXBeans())
      if (b.getName().contains("Old"))
        n += b.getCollectionCount();
    return n;
  }

  static long id(Object o) {
    return o == null ? Long.MIN_VALUE : ((Target) o).id;
  }

  static void checkAll(Node[] nodes, long[] exp, String when) {
    for (int i = 0; i < NODES; i++) {
      check(id(nodes[i].a) == exp[i], when + ": node " + i + " field a: " + id(nodes[i].a) + " != " + exp[i]);
      check(nodes[i].v == NODES - 1 - i, when + ": node " + i + " value");
    }
  }

  public static void main(String[] args) throws Exception {
    // H2 data: a list of nodes, moved to H2 by a Full GC
    Node head = null;
    for (int i = 0; i < NODES; i++)
      head = new Node(i, head);
    TeraHeap.h2TagAndMoveRoot(head, 1);
    System.gc();
    final Node[] nodes = new Node[NODES];
    int k = 0, inH2 = 0;
    for (Node x = head; x != null; x = x.next) {
      nodes[k++] = x;
      if (TeraHeap.isInH2(x))
        inH2++;
    }
    System.out.println("H2 nodes: " + inH2 + "/" + NODES);
    if (TeraHeap.isEnabled())
      check(inH2 > 0, "the H2 data is in H2");

    // Old H1 targets of the H2 nodes
    final Target[] olds = new Target[OLDS];
    final long[] exp = new long[NODES];
    for (int i = 0; i < OLDS; i++)
      olds[i] = new Target(i);
    for (int i = 0; i < NODES; i++) {
      nodes[i].a = olds[i % OLDS];
      exp[i] = i % OLDS;
    }

    // From here on, every Full GC is an occupancy Full GC
    final long fullStart = fullGCs();
    System.out.println("Full GCs before: " + fullStart + ", live MB: " + (LIVE_BYTES >> 20));

    // Live data that keeps the heap above the threshold
    final ArrayList<byte[]> live = new ArrayList<>();
    for (long b = 0; b < LIVE_BYTES; b += CHUNK)
      live.add(new byte[CHUNK]);
    for (int i = 0; i < 10; i++)
      GC.young_gc();

    // Phase 1: marking cycles, with young H2 targets, until the Full GC runs
    long nextYoung = 1L << 40;
    long fulls = fullStart;
    final long deadline = System.currentTimeMillis() + 30000;
    while (fulls == fullStart && System.currentTimeMillis() < deadline) {
      for (int i = 0; i < 1000; i++) {
        final int n = (int) (nextYoung % NODES);
        nodes[n].a = new Target(nextYoung);
        exp[n] = nextYoung++;
      }
      GC.gc();
      Thread.sleep(200);
      fulls = fullGCs();
    }
    // A request in flight finishes within the check interval of the task
    Thread.sleep(1000);
    fulls = fullGCs();
    System.out.println("Full GCs after phase 1: " + fulls);
    check(fulls == fullStart + 1, "phase 1: one occupancy Full GC, got " + (fulls - fullStart));
    checkAll(nodes, exp, "after the occupancy Full GC");

    // Phase 2: marking cycles within the minimum interval, no other Full GC
    for (int round = 0; round < 8; round++) {
      for (int i = 0; i < 1000; i++) {
        final int n = (int) (nextYoung % NODES);
        nodes[n].a = (i % 2 == 0) ? new Target(nextYoung) : olds[i % OLDS];
        exp[n] = (i % 2 == 0) ? nextYoung : i % OLDS;
        nextYoung++;
      }
      GC.gc();
      Thread.sleep(200);
    }
    final long fullEnd = fullGCs();
    System.out.println("Full GCs after phase 2: " + fullEnd);
    check(fullEnd == fulls, "phase 2: no Full GC within the minimum interval, got " + (fullEnd - fulls));
    checkAll(nodes, exp, "at the end");
    check(live.size() > 0, "live data kept");

    if (failures > 0)
      throw new RuntimeException(failures + " check(s) failed");
    System.out.println("PASS");
  }
}
