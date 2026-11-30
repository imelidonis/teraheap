import java.util.ArrayList;
import java.util.Random;

import jdk.teraheap.TeraHeap;

// Stress H2 region grouping and freeing on H2 cards that also point into
// old H1 regions. Such cards are "old": with -XX:+TeraBackRefRemSetScan a
// mixed GC reaches them only through the back-reference sets, and it does
// not group the H2 -> H2 references on them again. So each of these
// references must have been grouped when it first appeared, or its target
// region is freed while it is still in use (with -XX:+ProtectH2RegionsOnFree
// touching it crashes).
//
// Stress phase. Each generation has four labels: source nodes (S), target
// leaves (T), chain leaves (U, T -> U) and leaves that move later (X).
// Nothing in H1 points to T, U or X: they live only through S. Every node
// also points to an old H1 object, so its card is old. Each generation
// stores its own old objects, and nodes copy leaves only from the even
// generations, so an odd generation is reachable only from its own nodes.
//
// The H2 -> H2 references come from every grouping path:
//  - the application stores into an H2 node (dirty card: the card walk)
//  - a new generation, built in H1 with references to H2 leaves of older
//    generations, moves to H2 (the closure that scans moved objects)
//  - an H2 node points to an H1 leaf tagged with another label, which moves
//    to H2 later (th_ref_update rewrites the slot)
//  - a Full GC every 4th round
// Each round drops the oldest generation, and each epoch drops them all, so
// H2 regions are freed at later remarks.
// After every marking cycle every live node must still reach what it stored.
//
// The stress phase alone does not catch a missing grouping: dependencies
// are kept per region, many references and paths give the same region
// pair, and most regions stay used for other reasons. So a first phase
// isolates each path: a target group that only one H2 -> H2 reference path
// keeps used, in regions nothing else uses, checked after marking cycles
// that allocate nothing else in H2. If that path does not group, the
// target regions are freed and touching them crashes.
public class Test_H2_GroupFreePath {
  static final class Node {
    Object old;       // old H1 object: keeps the card old
    Object h2;        // H2 leaf, in another region
    final long id;
    Node(long id) { this.id = id; }
  }

  static final class Leaf {
    final long id;
    final byte[] blob;
    Leaf u;           // chain: T -> U
    Leaf(long id, int size) {
      this.id = id;
      this.blob = new byte[size];
      blob[0] = (byte) id;
      blob[size - 1] = (byte) (id >>> 8);
    }
    boolean ok(long expId) {
      final int n = blob.length;
      return id == expId && (n == SMALL || n == BIG) && blob[0] == (byte) id && blob[n - 1] == (byte) (id >>> 8);
    }
  }

  static final class Target {
    final long id;
    Target(long id) { this.id = id; }
  }

  // One generation: its H2 node array, and what each node must point to.
  // H1 keeps no reference to the T, U and X leaves.
  static final class Gen {
    final int g;
    final Object[] s;
    final long[] expH2, expU, expOld;
    Gen(int g, int n) {
      this.g = g;
      s = new Object[n];
      expH2 = new long[n];
      expU = new long[n];
      expOld = new long[n];
      java.util.Arrays.fill(expH2, NONE);
      java.util.Arrays.fill(expU, NONE);
      java.util.Arrays.fill(expOld, NONE);
    }
  }

  static final long NONE = Long.MIN_VALUE;
  static final int NODES = 60000;       // per generation
  static final int LEAVES = 20000;      // T leaves per generation
  static final int CHAINS = 10000;      // U leaves per generation
  static final int SHARED = 20000;      // leaves of the shared group
  static final int OLDS = 10000;        // fresh old H1 objects per round
  static final int LIVE = 2;            // live generations
  static final int ROUNDS = 24;
  static final int EPOCH = 4;           // rounds; then all generations are dropped
  static final int STORES = 40000;      // per generation per round
  static final int SHARED_LABEL = 1;
  // Young and mixed GCs move objects to one H2 region per GC thread
  // (TeraH2GroupByGCThread), mixing the generations. Big leaves fill those
  // regions in a few rounds, so older regions hold only dropped generations
  // and can be freed.
  static final int SMALL = 32;
  static final int BIG = 4096;

  static final Random rnd = new Random(11);
  static long nextId = 1;
  static int failures = 0;

  static void check(boolean ok, String what) {
    if (!ok) {
      if (failures < 10)
        System.out.println("FAIL  " + what);
      failures++;
    }
  }

  // Labels of generation g: S, T, U and X. A Full GC places each label in
  // its own regions, and keeps allocating in them until they are full, so
  // generations never share a label: a new generation would keep the
  // regions of a dropped one used.
  static long sLabel(int g) { return 2 + g * 4; }
  static long tLabel(int g) { return 3 + g * 4; }
  static long uLabel(int g) { return 4 + g * 4; }
  static long xLabel(int g) { return 5 + g * 4; }

  // Fresh old H1 objects, each next to a 1KB filler that dies: their regions
  // are mostly garbage, so mixed GCs collect them
  static Target[] makeOlds() {
    final Target[] olds = new Target[OLDS];
    ArrayList<byte[]> fillers = new ArrayList<>();
    for (int i = 0; i < OLDS; i++) {
      olds[i] = new Target(nextId++);
      fillers.add(new byte[1024]);
    }
    for (int i = 0; i < 20 && !(GC.wb.isObjectInOldGen(olds[0]) && GC.wb.isObjectInOldGen(olds[OLDS - 1])); i++)
      GC.young_gc();
    fillers = null;
    return olds;
  }

  // A leaf of the shared group, of generation 'self' or of a live even
  // generation, taken from a node
  static Object pickLeaf(Object[] shared, ArrayList<Gen> live, Gen self, long[] id, long[] u) {
    Gen o = self;
    if (self == null || rnd.nextInt(2) == 0) {
      o = live.get(rnd.nextInt(live.size()));
      if (o.g % 2 != 0)
        o = null;
    }
    if (o == null) {
      final Leaf l = (Leaf) shared[rnd.nextInt(shared.length)];
      id[0] = l.id;
      u[0] = l.u == null ? NONE : l.u.id;
      return l;
    }
    final int k = rnd.nextInt(o.s.length);
    id[0] = o.expH2[k];
    u[0] = o.expU[k];
    return ((Node) o.s[k]).h2;
  }

  // A new generation, built in H1: its nodes point to its own T leaves
  // (which point to U leaves), to leaves already in H2 (shared group and
  // older even generations) and to its old H1 objects olds[from, to).
  // Tagged to move to H2.
  static Gen build(int g, Object[] shared, ArrayList<Gen> live, Target[] olds, int from, int to) {
    final Gen gen = new Gen(g, NODES);
    final Leaf[] u = new Leaf[CHAINS];
    for (int i = 0; i < CHAINS; i++)
      u[i] = new Leaf(nextId++, BIG);
    final Leaf[] t = new Leaf[LEAVES];
    for (int i = 0; i < LEAVES; i++) {
      t[i] = new Leaf(nextId++, BIG);
      if ((i & 1) == 0)
        t[i].u = u[rnd.nextInt(CHAINS)];
    }
    TeraHeap.h2TagAndMoveRoot(u, uLabel(g));
    TeraHeap.h2TagAndMoveRoot(t, tLabel(g));
    TeraHeap.h2TagAndMoveRoot(gen.s, sLabel(g));
    final long[] id = new long[1], uid = new long[1];
    for (int n = 0; n < NODES; n++) {
      final Node x = new Node(nextId++);
      if (rnd.nextInt(3) == 0) {
        x.h2 = live.isEmpty() ? null : pickLeaf(shared, live, null, id, uid);
        if (live.isEmpty()) {
          x.h2 = shared[rnd.nextInt(shared.length)];
          id[0] = ((Leaf) x.h2).id;
          uid[0] = ((Leaf) x.h2).u == null ? NONE : ((Leaf) x.h2).u.id;
        }
        gen.expH2[n] = x.h2 == null ? NONE : id[0];
        gen.expU[n] = x.h2 == null ? NONE : uid[0];
      } else {
        final Leaf l = t[rnd.nextInt(LEAVES)];
        x.h2 = l;
        gen.expH2[n] = l.id;
        gen.expU[n] = l.u == null ? NONE : l.u.id;
      }
      final Target o = olds[from + rnd.nextInt(to - from)];
      x.old = o;
      gen.expOld[n] = o.id;
      gen.s[n] = x;
    }
    return gen;
  }

  // Stores into the H2 nodes of a live generation; its old H1 objects are
  // olds[from, to)
  static void mutate(Gen gen, Object[] shared, ArrayList<Gen> live, Target[] olds, int from, int to) {
    final long[] id = new long[1], uid = new long[1];
    for (int i = 0; i < STORES; i++) {
      final int n = rnd.nextInt(NODES);
      final Node x = (Node) gen.s[n];
      final int op = rnd.nextInt(20);
      if (op < 8) {                    // -> old H1 object (old card)
        final Target o = olds[from + rnd.nextInt(to - from)];
        x.old = o;
        gen.expOld[n] = o.id;
      } else if (op < 14) {            // -> leaf in another H2 region
        final Object l = pickLeaf(shared, live, gen, id, uid);
        x.h2 = l;
        gen.expH2[n] = l == null ? NONE : id[0];
        gen.expU[n] = l == null ? NONE : uid[0];
      } else if (op < 17) {            // -> H1 leaf that moves to H2 later
        final Leaf l = new Leaf(nextId++, BIG);
        TeraHeap.h2TagAndMoveRoot(l, xLabel(gen.g));
        x.h2 = l;
        gen.expH2[n] = l.id;
        gen.expU[n] = NONE;
      } else if (op < 19) {            // the H2 reference is gone
        x.h2 = null;
        gen.expH2[n] = NONE;
        gen.expU[n] = NONE;
      } else {
        x.old = null;
        gen.expOld[n] = NONE;
      }
    }
  }

  static long oldId(Object o) { return o == null ? NONE : ((Target) o).id; }

  // -------- Isolated paths --------
  static final int ISO = 4096;
  static final long ISO_SA = 200, ISO_TA = 201, ISO_SB = 202, ISO_TB = 203, ISO_SC = 204, ISO_XC = 205;
  // H2 sources (H1 keeps them used) and what their nodes point to
  static Object[] isoA, isoB, isoC;
  static long[] isoExpA, isoExpB, isoExpC;
  // H1 references to the targets, dropped once the sources point to them
  static Leaf[] isoTA, isoTB;

  static Object[] nodes(long label) {
    final Object[] a = new Object[ISO];
    for (int i = 0; i < ISO; i++)
      a[i] = new Node(nextId++);
    TeraHeap.h2TagAndMoveRoot(a, label);
    return a;
  }

  static Leaf[] leaves(long label) {
    final Leaf[] a = new Leaf[ISO];
    for (int i = 0; i < ISO; i++)
      a[i] = new Leaf(nextId++, BIG);
    TeraHeap.h2TagAndMoveRoot(a, label);
    return a;
  }

  static int countInH2(Object[] a) {
    int n = 0;
    for (Object o : a)
      if (o != null && TeraHeap.isInH2(o))
        n++;
    return n;
  }

  static void verifyIso(Object[] src, long[] exp, String what) {
    if (src == null)
      return;
    int inH2 = 0;
    for (int i = 0; i < ISO; i++) {
      final Object h = ((Node) src[i]).h2;
      check(h instanceof Leaf && ((Leaf) h).ok(exp[i]), what + " node " + i);
      if (h != null && TeraHeap.isInH2(h))
        inH2++;
    }
    System.out.println(what + ": source in H2 " + TeraHeap.isInH2(src) + ", targets in H2 " + inH2 + "/" + ISO + ", failures " + failures);
  }

  // Paths a (card walk) and c (th_ref_update)
  static void isoLinkAC(Target[] olds) {
    isoExpA = new long[ISO];
    isoExpC = new long[ISO];
    for (int i = 0; i < ISO; i++) {
      // a: a store into an H2 node; the old H1 object keeps the card old,
      // so later mixed GCs reach it through the back-reference sets
      final Node x = (Node) isoA[i];
      x.h2 = isoTA[i];
      x.old = olds[i % OLDS];
      isoExpA[i] = isoTA[i].id;
      // c: an H1 leaf tagged with its own label: marking labels it, the
      // next young GC moves it to H2 and rewrites the slot. Small, so the
      // leaves stay young until then.
      final Leaf l = new Leaf(nextId++, SMALL);
      TeraHeap.h2TagAndMoveRoot(l, ISO_XC);
      ((Node) isoC[i]).h2 = l;
      isoExpC[i] = l.id;
    }
    isoTA = null;
  }

  // Young and mixed GCs move objects to H2 only in G1's mixed phase, and G1
  // has a mixed phase only if old regions hold more garbage than
  // G1HeapWastePercent (5% of the heap). So before the isolated cycles,
  // make about 80MB of old garbage.
  static void oldGarbage() {
    final Object[] a = new Object[80 * 1024];
    for (int i = 0; i < a.length; i++)
      a[i] = new byte[1024];
    for (int i = 0; i < 20 && !(GC.wb.isObjectInOldGen(a[0]) && GC.wb.isObjectInOldGen(a[a.length - 1])); i++)
      GC.young_gc();
  }

  // Path b (objects moved to H2): a source built in H1 that points to H2
  // leaves only, so its cards stay clean once it is in H2. Each node is next
  // to a 1KB filler that dies: if young GCs promote B to old before it
  // moves, its regions are mostly garbage and a mixed GC moves it.
  static void isoBuildB() {
    final Object[] a = new Object[ISO];
    final Object[] fillers = new Object[ISO];
    isoExpB = new long[ISO];
    for (int i = 0; i < ISO; i++) {
      final Node x = new Node(nextId++);
      fillers[i] = new byte[1024];
      x.h2 = isoTB[i];
      isoExpB[i] = isoTB[i].id;
      a[i] = x;
      // Each node is a root and the array stays in H1: an H2 array whose
      // elements are still in H1 gets non-clean cards, and the card walk
      // would group the nodes next to it again
      TeraHeap.h2TagAndMoveRoot(x, ISO_SB);
    }
    isoB = a;
    isoTB = null;
  }

  static void isolatedPaths() {
    isoA = nodes(ISO_SA);
    isoC = nodes(ISO_SC);
    isoTA = leaves(ISO_TA);
    isoTB = leaves(ISO_TB);
    Target[] olds = makeOlds();
    System.gc();                       // the sources and targets move to H2
    oldGarbage();
    isoLinkAC(olds);
    olds = null;                       // no H1 reference into H2 once they move
    GC.gc();                           // a: dirty cards; c: the leaves move after marking
    System.out.println("isolated: c targets in H2: " + countInH2(leavesOf(isoC)) + "/" + ISO);
    GC.gc();                           // marking: only dependencies keep TA, XC
    verifyIso(isoA, isoExpA, "isolated a (card walk)");
    verifyIso(isoC, isoExpC, "isolated c (th_ref_update)");
    oldGarbage();
    isoBuildB();
    // Marking labels B and the young GC after it moves it; while part of B
    // is in H1, H1 keeps TB used
    int cycles = 0;
    do {
      if (cycles > 0)
        oldGarbage();
      GC.gc();
      cycles++;
    } while (countInH2(isoB) < ISO && cycles < 8);
    System.out.println("isolated: b source nodes in H2: " + countInH2(isoB) + "/" + ISO + " after " + cycles + " cycles");
    check(countInH2(isoB) == ISO, "isolated b moved to H2");
    // Marking: only dependencies keep TB. Some cycles keep a region used for
    // other reasons (an H1 card of a dead object that points to it), so
    // check after three of them.
    for (int i = 0; i < 3; i++) {
      GC.gc();
      verifyIso(isoB, isoExpB, "isolated b (moved objects)");
    }
    verifyIso(isoA, isoExpA, "isolated a (card walk)");
    verifyIso(isoC, isoExpC, "isolated c (th_ref_update)");
  }

  static Object[] leavesOf(Object[] src) {
    final Object[] a = new Object[src.length];
    for (int i = 0; i < src.length; i++)
      a[i] = ((Node) src[i]).h2;
    return a;
  }

  // Every live node must reach what it stored; counts the nodes whose
  // leaf is in H2
  static void verify(ArrayList<Gen> live, String when) {
    long inH2 = 0, refs = 0;
    for (Gen gen : live) {
      for (int n = 0; n < NODES; n++) {
        final Node x = (Node) gen.s[n];
        check(x != null, when + ": gen " + gen.g + " node " + n + " is null");
        if (x == null)
          continue;
        check(oldId(x.old) == gen.expOld[n], when + ": gen " + gen.g + " node " + n + " old " + oldId(x.old) + " != " + gen.expOld[n]);
        final Object h = x.h2;
        if (gen.expH2[n] == NONE) {
          check(h == null, when + ": gen " + gen.g + " node " + n + " h2 not null");
          continue;
        }
        if (!(h instanceof Leaf)) {
          check(false, when + ": gen " + gen.g + " node " + n + " h2 is " + (h == null ? "null" : h.getClass().getName()));
          continue;
        }
        final Leaf l = (Leaf) h;
        refs++;
        if (TeraHeap.isInH2(l))
          inH2++;
        check(l.ok(gen.expH2[n]), when + ": gen " + gen.g + " node " + n + " leaf " + l.id + " != " + gen.expH2[n]);
        if (gen.expU[n] == NONE) {
          check(l.u == null, when + ": gen " + gen.g + " node " + n + " chain not null");
        } else {
          check(l.u != null && l.u.ok(gen.expU[n]), when + ": gen " + gen.g + " node " + n + " chain");
        }
      }
    }
    System.out.println(when + ": " + live.size() + " generations, H2 references " + refs + ", in H2 " + inH2 + ", failures " + failures);
  }

  public static void main(String[] args) {
    final boolean enabled = TeraHeap.isEnabled();

    // First the isolated paths, before anything else moves to H2
    if (enabled)
      isolatedPaths();

    // Shared group: lives for the whole run (H1 points to it)
    final Object[] shared = new Object[SHARED];
    for (int i = 0; i < SHARED; i++)
      shared[i] = new Leaf(nextId++, SMALL);
    TeraHeap.h2TagAndMoveRoot(shared, SHARED_LABEL);

    // The first generation and the shared group move to H2 in a Full GC
    final ArrayList<Gen> live = new ArrayList<>();
    Target[] olds = makeOlds();
    int g = 0;
    live.add(build(g++, shared, live, olds, 0, OLDS));
    System.gc();
    System.out.println("shared group in H2: " + TeraHeap.isInH2(shared) + ", gen 0 in H2: " + TeraHeap.isInH2(live.get(0).s));
    if (enabled)
      check(TeraHeap.isInH2(shared) && TeraHeap.isInH2(live.get(0).s), "the first groups are in H2");

    // Each round: stores into the live generations, drop the oldest one,
    // build a new one in H1 (it moves to H2 after the next marking), then a
    // marking cycle (frees the unused H2 regions at remark) and mixed GCs
    final int slice = OLDS / (LIVE + 1);
    for (int round = 0; round < ROUNDS; round++) {
      // A dependency stays until its source region is freed, and the
      // regions the GC threads allocate in stay used, with the
      // dependencies of the dead objects in them. So H2 regions are freed
      // only when everything older than those regions is dead: drop all
      // generations at the start of each epoch.
      if (round > 0 && round % EPOCH == 0)
        live.clear();
      olds = makeOlds();
      for (int i = 0; i < live.size(); i++)
        mutate(live.get(i), shared, live, olds, i * slice, (i + 1) * slice);
      if (live.size() >= LIVE)
        live.remove(0);                // its regions become free
      live.add(build(g++, shared, live, olds, LIVE * slice, OLDS));

      // Every 4th round moves the new generation with a Full GC; the others by
      // evacuation after the next marking (most of it is promoted to old
      // first and stays in H1: a mixed GC does not pick its dense regions)
      if (round % 4 == 3)
        System.gc();
      GC.gc();
      verify(live, "round " + round);
    }
    GC.gc();
    GC.gc();
    verify(live, "end");
    verifyIso(isoA, isoExpA, "end isolated a");
    verifyIso(isoB, isoExpB, "end isolated b");
    verifyIso(isoC, isoExpC, "end isolated c");

    if (failures > 0)
      throw new RuntimeException(failures + " check(s) failed");
    System.out.println("PASS");
  }
}
