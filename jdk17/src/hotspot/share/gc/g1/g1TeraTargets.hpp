#ifndef SHARE_GC_G1_G1TERATARGETS_HPP
#define SHARE_GC_G1_G1TERATARGETS_HPP

#include "memory/allocation.hpp"
#include "memory/sharedDefines.h"
#include "oops/oopsHierarchy.hpp"
#include "utilities/bitMap.hpp"
#include "utilities/globalDefinitions.hpp"
#include "utilities/growableArray.hpp"

class HeapRegion;
class ObjectClosure;
class WorkGang;
class G1TeraTargetRebuildThread;

#ifdef TERA_CARDS

// A bitmap allocated on the C heap
class G1TeraTargetBits : public CHeapObj<mtGC> {
public:
  CHeapBitMap _map;
  G1TeraTargetBits(BitMap::idx_t size) : _map(size, mtGC) { }
};

// H2 target bitmap (TeraH2TargetBitmap): one bit per 512-byte chunk of the
// G1 heap. A bit is set when an H2 slot points to an object that starts in
// the chunk and is in an old region.
//
// The back-reference sets say where the H2 slots that point into an old
// region are: a mixed GC needs them to update those slots when it moves
// the region's objects. Marking needs less: which old objects H2 slots
// point to. So the concurrent-start pause marks, for each set bit, the
// objects that start in the chunk and that the last marking did not find
// dead, instead of scanning the old H2 cards. A dead object is skipped: it
// may point to memory that was freed since. The other live objects of a
// chunk are marked too (floating garbage).
//
// A bit is set wherever the sets record a slot (G1TeraBackRefs::record()),
// so the bitmap holds every target when the sets are complete. Recording
// also labels the target for H2, as the concurrent-start card scan did,
// since the bitmap does not know the slot. A region's bits are cleared
// when it is freed; all bits are cleared when the sets are invalidated.
//
// A bit is not cleared when the slot that set it changes, and a set keeps
// a card after its references are gone. Every TeraH2TargetRebuildCycles
// concurrent starts, a rebuild drops them:
//  - at the end of the concurrent-start pause, the cards of every set are
//    listed. A region whose set is of the form Regions keeps it (its
//    cards are not listed)
//    and its bits. From then on, every pause records into both the
//    bitmaps and both the sets (current and next)
//  - the rebuild threads (TeraH2TargetRebuildThreads, in the suspendible
//    thread set, yielding between cards) scan the listed cards, set the
//    next bits and add to the next sets. Marking does not wait for them
//  - the first pause after the scan swaps current and next
// Every slot is in the next sets and bitmap at the swap: it was on a
// listed card and did not change (the scan found it), or the mutator wrote
// it (its card is dirty: the next pause records it), or the GC wrote it
// (recorded in that pause). A target that moves after its card was scanned
// is recorded at its new address in that pause, and its old region is
// freed, clearing its bits in both bitmaps.
//
// The bits of a region are whole words (a region is at least 1MB), so
// regions freed in parallel do not share a word.
class G1TeraTargets : AllStatic {
public:
  static const uint chunk_word_shift = 9 - LogHeapWordSize;   // 512 bytes
  static const size_t chunk_words = (size_t) 1 << chunk_word_shift;
  typedef GrowableArrayCHeap<uint32_t, mtGC> CardList;

private:
  static bool              _enabled;
  static G1TeraTargetBits* _holders[2];
  static CHeapBitMap*      _bits;        // current
  static CHeapBitMap*      _next_bits;   // the rebuild's, NULL without rebuilds
  static HeapWord*         _heap_base;

  // This concurrent-start pause marks from the bitmap
  static bool              _mark_this_pause;

  // Per GC worker: slots whose target was copied in this pause, to label
  // the target at the end of the pause (another worker may still be
  // copying it when the slot is recorded)
  typedef GrowableArrayCHeap<void*, mtGC> SlotList;
  static SlotList**        _to_label;
  static uint              _num_workers;

  // Rebuild. _dual: the pauses record into the next bitmap and sets too.
  // _running: from the start until the swap, or until the threads stop
  // after an abort. _done: the scan finished, swap at the next pause.
  // _abort: a Full GC dropped the rebuild
  static G1TeraTargetRebuildThread* _thread;
  static WorkGang*         _gang;
  static CardList*         _list;
  // The Coarse chunks copied at the start, and the H2 top then: the rebuild
  // thread expands them into _list before the scan
  static CardList*         _chunks;
  static uint32_t          _top_card;
  static volatile bool     _dual;
  static volatile bool     _running;
  static volatile bool     _done;
  static volatile bool     _abort;
  static uint              _cycles;          // concurrent starts since the last rebuild began
  static uint              _rebuild_cycles;  // concurrent starts during the rebuild

  // Statistics (TeraHeapStatistics)
  static size_t            _marked_bits;
  static size_t            _marked_objects;
  static size_t            _marked_bytes;
  static uint              _mark_workers;
  static double            _mark_ms;

  friend class G1TeraTargetMarkTask;
  friend class G1TeraTargetRebuildTask;
  friend class G1TeraTargetRebuildClosure;
  friend class G1TeraTargetRebuildThread;

  static void start_rebuild();
  static void swap();
  // The rebuild thread: expand the chunks copied at the start into cards,
  // then scan the listed cards
  static void run_rebuild();

public:
  // At heap initialization, with TeraH2TargetBitmap
  static void initialize(HeapWord* heap_base, size_t heap_words, uint max_workers);
  static bool is_enabled() { return _enabled; }

  static BitMap::idx_t index(const void* p) {
    return pointer_delta((const HeapWord*) p, _heap_base) >> chunk_word_shift;
  }
  static HeapWord* chunk_start(BitMap::idx_t i) {
    return _heap_base + (i << chunk_word_shift);
  }

  // GC worker 'worker_id' recorded H2 slot 'slot' that points to old
  // object 'target'. 'copied': the target was copied in this pause; it is
  // labeled at the end of the pause
  static void record(uint worker_id, const void* slot, oop target, bool copied) {
    const BitMap::idx_t i = index(cast_from_oop<HeapWord*>(target));
    if (!_bits->at(i)) {
      _bits->par_set_bit(i);
    }
    if (_dual && !_next_bits->at(i)) {
      _next_bits->par_set_bit(i);
    }
    if (copied) {
      _to_label[worker_id]->append((void*) slot);
    } else {
      label(slot, target);
    }
  }
  // Label the target with the label of the slot's H2 region, unless it
  // has one or is metadata
  static void label(const void* slot, oop target);

  static bool is_set(const void* obj) { return _bits->at(index(obj)); }

  // A Full GC found an H2 slot that points to 'target' (its new address)
  static void set_full_gc(oop target) {
    const BitMap::idx_t i = index(cast_from_oop<HeapWord*>(target));
    if (!_bits->at(i)) {
      _bits->par_set_bit(i);
    }
  }

  // Memory of the bitmaps
  static size_t bitmap_bytes();

  // A region is freed
  static void clear_region(HeapRegion* hr);
  // The sets are invalidated: clear the bits, drop a rebuild. With 'keep'
  // (TeraFullGCUseBackRefSets, indexed by region), the bits of the regions
  // it marks are kept
  static void clear_all(const bool* keep = NULL);

  // Full GC (TeraFullGCUseBackRefSets): visit the objects that start in the
  // set chunks of old region 'hr' and that the last marking did not find
  // dead (a dead object may point to memory freed since). Returns the
  // number of objects visited
  static size_t iterate_targets(HeapRegion* hr, ObjectClosure* cl);

  // At the start of every young and mixed pause: swap if the rebuild is
  // done
  static void begin_pause();

  // Concurrent-start pause, before the H2 card scan: 'marks' when the sets
  // are complete. The card scan then skips the old cards
  static void begin_concurrent_start(bool marks) { _mark_this_pause = marks; }
  static bool marks_this_pause() { return _mark_this_pause; }
  // After the H2 card scan (the next TAMS are set, evacuation not started)
  static void mark(WorkGang* workers);

  // At the end of every young and mixed pause, after the merge: label the
  // copied targets; in a concurrent-start pause that marked, start a
  // rebuild if one is due
  static void end_pause();
};

#endif // TERA_CARDS

#endif // SHARE_GC_G1_G1TERATARGETS_HPP
