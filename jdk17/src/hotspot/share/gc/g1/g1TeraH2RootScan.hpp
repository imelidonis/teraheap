#ifndef SHARE_GC_G1_G1TERAH2ROOTSCAN_HPP
#define SHARE_GC_G1_G1TERAH2ROOTSCAN_HPP

#include "memory/allocation.hpp"
#include "memory/sharedDefines.h"

class G1ConcurrentMark;
class WorkGang;

#ifdef TERA_CARDS

// Concurrent H2 root scan (TeraConcurrentH2RootScan).
//
// The concurrent-start pause then scans only the dirty and young H2 cards.
// This scan does, during concurrent marking, what that pause did for the
// old cards:
//  - marks the old (and humongous) objects H2 slots point to, after
//    labeling them with the label of the slot's H2 region, so marking
//    counts them in the region's H2 liveness
//  - groups the H2 regions of H2 -> H2 references
//  - records the slots that point into old regions in the back-reference
//    sets (TeraBackRefRemSet). The sets are complete when the scan ends
//  - cleans the old cards that hold no H2 -> H1 reference
//
// It runs after root-region scanning and before the mark loop, whose
// bitmap scan starts at the bottom of the heap, so every object marked
// here is traced. Young GCs may run during the scan.
//
// Every non-clean card is visited, not only the old ones: a card that was
// old at the concurrent-start pause may have been dirtied since, and the
// young pauses do not mark. On each card, only the slots located on it
// are visited: a card is tagged old or young by the card of the slot.
//
// With TeraBackRefRootScan and complete back-reference sets, only the
// cards the concurrent-start pause listed are visited: the old cards of
// the sets (G1TeraBackRefScan::list_roots()), the only old cards that
// point into old regions. The pause scanned the dirty and young ones.
//
// Old objects do not move during marking (no mixed GC), so a slot value
// stays valid until the card is done. Workers are in the suspendible
// thread set and yield only between cards. A slot the mutator overwrites
// was logged by the SATB pre-barrier; one it writes dirties the card, so
// the next pause records it.
//
// A worker keeps the slots it records in its own buffer and adds them to
// the sets when the buffer holds TeraConcurrentH2RootScanBufferEntries
// entries, and at the end. One worker adds at a time, and never during a
// pause, so each set still has one writer. A worker that cannot add keeps
// scanning, until its buffer holds twice the limit.
class G1TeraH2RootScan : AllStatic {
public:
  static void scan(G1ConcurrentMark* cm, WorkGang* workers, uint n_workers);
};

#endif // TERA_CARDS

#endif // SHARE_GC_G1_G1TERAH2ROOTSCAN_HPP
