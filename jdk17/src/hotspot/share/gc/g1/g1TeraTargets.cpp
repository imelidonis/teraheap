#include "precompiled.hpp"
#include "gc/g1/g1TeraTargets.hpp"

#ifdef TERA_CARDS

#include "gc/g1/g1CollectedHeap.inline.hpp"
#include "gc/g1/g1ConcurrentMark.inline.hpp"
#include "gc/g1/heapRegion.inline.hpp"
#include "gc/shared/workgroup.hpp"
#include "gc/teraHeap/teraHeap.hpp"
#include "memory/universe.hpp"
#include "oops/access.inline.hpp"
#include "oops/oop.inline.hpp"
#include "runtime/atomic.hpp"
#include "utilities/ostream.hpp"
#include "utilities/ticks.hpp"

bool         G1TeraTargets::_enabled         = false;
CHeapBitMap* G1TeraTargets::_bits            = NULL;
G1TeraTargetBits* G1TeraTargets::_bits_holder = NULL;
HeapWord*    G1TeraTargets::_heap_base       = NULL;
bool         G1TeraTargets::_mark_this_pause = false;
G1TeraTargets::SlotList** G1TeraTargets::_to_label = NULL;
uint         G1TeraTargets::_num_workers     = 0;
size_t       G1TeraTargets::_marked_bits     = 0;
size_t       G1TeraTargets::_marked_objects  = 0;
size_t       G1TeraTargets::_marked_bytes    = 0;
uint         G1TeraTargets::_mark_workers    = 0;
double       G1TeraTargets::_mark_ms         = 0.0;

void G1TeraTargets::initialize(HeapWord* heap_base, size_t heap_words, uint max_workers) {
  assert(TeraH2TargetBitmap, "only with TeraH2TargetBitmap");
  _heap_base = heap_base;
  _num_workers = max_workers;
  _to_label = NEW_C_HEAP_ARRAY(SlotList*, max_workers, mtGC);
  for (uint i = 0; i < max_workers; i++) {
    _to_label[i] = new SlotList(0);
  }
  _bits_holder = new G1TeraTargetBits((heap_words + chunk_words - 1) >> chunk_word_shift);
  _bits = &_bits_holder->_map;
  _enabled = true;
}

void G1TeraTargets::label(const void* slot, oop target) {
  TeraHeap* const th = Universe::teraHeap();
  if (!target->is_marked_move_h2() && !th->is_metadata(target)) {
    target->mark_move_h2(th->h2_get_region_label((void*) slot));
  }
}

void G1TeraTargets::clear_region(HeapRegion* hr) {
  _bits->clear_range(index(hr->bottom()), index(hr->end()));
}

void G1TeraTargets::clear_all() {
  _bits->clear();
}

// Marks, in each old region, the objects of the set chunks below the next
// TAMS (an object above it is live anyway) that the last marking did not
// find dead. Workers claim regions.
class G1TeraTargetMarkTask : public AbstractGangTask {
  HeapRegionClaimer _claimer;
  volatile size_t   _bits_visited;
  volatile size_t   _objects;
  volatile size_t   _bytes;

  class MarkClosure : public HeapRegionClosure {
    G1CollectedHeap* const  _g1h;
    G1ConcurrentMark* const _cm;
    CHeapBitMap* const      _bits;
    const uint              _worker_id;
  public:
    size_t _bits_visited;
    size_t _objects;
    size_t _bytes;

    MarkClosure(uint worker_id) :
      _g1h(G1CollectedHeap::heap()), _cm(_g1h->concurrent_mark()),
      _bits(G1TeraTargets::_bits), _worker_id(worker_id),
      _bits_visited(0), _objects(0), _bytes(0) { }

    bool do_heap_region(HeapRegion* hr) {
      if (!hr->is_old()) {
        return false;
      }
      HeapWord* const limit = hr->next_top_at_mark_start();
      if (limit <= hr->bottom()) {
        return false;
      }
      const BitMap::idx_t end = G1TeraTargets::index(limit - 1) + 1;
      for (BitMap::idx_t i = _bits->get_next_one_offset(G1TeraTargets::index(hr->bottom()), end);
           i < end;
           i = _bits->get_next_one_offset(i + 1, end)) {
        _bits_visited++;
        HeapWord* const cs = G1TeraTargets::chunk_start(i);
        HeapWord* const ce = MIN2(cs + G1TeraTargets::chunk_words, limit);
        // The objects that start in the chunk; the one that starts before
        // it has its own bit if it is a target
        HeapWord* p = hr->block_start(cs);
        while (p < ce) {
          const size_t size = hr->block_size(p);
          if (p >= cs && hr->block_is_obj(p)) {
            const oop obj = cast_to_oop(p);
            if (!_g1h->is_obj_dead(obj, hr) && _cm->mark_in_next_bitmap(_worker_id, hr, obj)) {
              _objects++;
              _bytes += size * HeapWordSize;
            }
          }
          p += size;
        }
      }
      return false;
    }
  };

public:
  G1TeraTargetMarkTask(uint n_workers) :
    AbstractGangTask("TeraHeap Mark H2 Targets"), _claimer(n_workers),
    _bits_visited(0), _objects(0), _bytes(0) { }

  void work(uint worker_id) {
    MarkClosure cl(worker_id);
    G1CollectedHeap::heap()->heap_region_par_iterate_from_worker_offset(&cl, &_claimer, worker_id);
    if (TeraHeapStatistics) {
      Atomic::add(&_bits_visited, cl._bits_visited);
      Atomic::add(&_objects, cl._objects);
      Atomic::add(&_bytes, cl._bytes);
    }
  }

  size_t bits_visited() const { return _bits_visited; }
  size_t objects() const      { return _objects; }
  size_t bytes() const        { return _bytes; }
};

void G1TeraTargets::mark(WorkGang* workers) {
  assert(_mark_this_pause, "only in a concurrent-start pause that marks from the bitmap");
  const Ticks start = TeraHeapStatistics ? Ticks::now() : Ticks();
  // Marking workers are numbered up to ParallelGCThreads, as the pause's
  const uint n_workers = workers->active_workers();
  G1TeraTargetMarkTask task(n_workers);
  workers->run_task(&task, n_workers);
  if (TeraHeapStatistics) {
    _marked_bits = task.bits_visited();
    _marked_objects = task.objects();
    _marked_bytes = task.bytes();
    _mark_workers = n_workers;
    _mark_ms = (Ticks::now() - start).seconds() * 1000.0;
  }
}

void G1TeraTargets::end_pause() {
  // The copies are complete: label the targets copied in this pause
  for (uint w = 0; w < _num_workers; w++) {
    SlotList* const list = _to_label[w];
    for (int k = 0; k < list->length(); k++) {
      void* const slot = list->at(k);
      const oop target = RawAccess<>::oop_load((oop*) slot);
      if (target != NULL && !TeraHeap::is_in_h2(target)) {
        label(slot, target);
      }
    }
    if (list->max_length() > (1 << 16)) {
      list->clear_and_deallocate();
    } else {
      list->trunc_to(0);
    }
  }

  if (_mark_this_pause && TeraHeapStatistics) {
    thlog_or_tty->print_cr("[SHRS][TARGETS] | GC = CONC_START | CHUNKS = " SIZE_FORMAT
                           " | BITMAP_BYTES = " SIZE_FORMAT " | MARKED_OBJECTS = " SIZE_FORMAT
                           " | MARKED_BYTES = " SIZE_FORMAT " | WORKERS = %u | MARK_MS = %.3f",
                           _marked_bits, (size_t) _bits->size_in_bytes(), _marked_objects,
                           _marked_bytes, _mark_workers, _mark_ms);
  }
  _mark_this_pause = false;
}

#endif // TERA_CARDS
