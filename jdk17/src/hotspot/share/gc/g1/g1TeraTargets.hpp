#ifndef SHARE_GC_G1_G1TERATARGETS_HPP
#define SHARE_GC_G1_G1TERATARGETS_HPP

#include "memory/allocation.hpp"
#include "memory/sharedDefines.h"
#include "oops/oopsHierarchy.hpp"
#include "utilities/bitMap.hpp"
#include "utilities/globalDefinitions.hpp"
#include "utilities/growableArray.hpp"

class HeapRegion;
class WorkGang;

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
// when it is freed; all bits are cleared when the sets are invalidated. A
// bit is not cleared when the slot that set it changes.
//
// The bits of a region are whole words (a region is at least 1MB), so
// regions freed in parallel do not share a word.
class G1TeraTargets : AllStatic {
public:
  static const uint chunk_word_shift = 9 - LogHeapWordSize;   // 512 bytes
  static const size_t chunk_words = (size_t) 1 << chunk_word_shift;

private:
  static bool         _enabled;
  static CHeapBitMap* _bits;       // in _bits_holder
  static G1TeraTargetBits* _bits_holder;
  static HeapWord*    _heap_base;

  // This concurrent-start pause marks from the bitmap
  static bool         _mark_this_pause;

  // Per GC worker: slots whose target was copied in this pause, to label
  // the target at the end of the pause (another worker may still be
  // copying it when the slot is recorded)
  typedef GrowableArrayCHeap<void*, mtGC> SlotList;
  static SlotList**   _to_label;
  static uint         _num_workers;

  // Statistics (TeraHeapStatistics)
  static size_t       _marked_bits;
  static size_t       _marked_objects;
  static size_t       _marked_bytes;
  static uint         _mark_workers;
  static double       _mark_ms;

  friend class G1TeraTargetMarkTask;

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

  // A region is freed
  static void clear_region(HeapRegion* hr);
  // The sets are invalidated
  static void clear_all();

  // Concurrent-start pause, before the H2 card scan: 'marks' when the sets
  // are complete. The card scan then skips the old cards
  static void begin_concurrent_start(bool marks) { _mark_this_pause = marks; }
  static bool marks_this_pause() { return _mark_this_pause; }
  // After the H2 card scan (the next TAMS are set, evacuation not started)
  static void mark(WorkGang* workers);

  // At the end of every young and mixed pause: label the copied targets
  static void end_pause();
};

#endif // TERA_CARDS

#endif // SHARE_GC_G1_G1TERATARGETS_HPP
