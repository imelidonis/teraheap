#include "precompiled.hpp"
#include "gc/g1/g1TeraTargets.hpp"

#ifdef TERA_CARDS

#include "gc/g1/g1CollectedHeap.inline.hpp"
#include "gc/g1/g1ConcurrentMark.inline.hpp"
#include "gc/g1/g1TeraBackRefRemSet.hpp"
#include "gc/g1/heapRegion.inline.hpp"
#include "gc/parallel/objectStartArray.inline.hpp"
#include "gc/parallel/psCardTable.hpp"
#include "gc/shared/concurrentGCThread.hpp"
#include "gc/shared/suspendibleThreadSet.hpp"
#include "gc/shared/workgroup.hpp"
#include "gc/teraHeap/teraHeap.hpp"
#include "memory/iterator.inline.hpp"
#include "memory/universe.hpp"
#include "oops/access.inline.hpp"
#include "oops/oop.inline.hpp"
#include "runtime/atomic.hpp"
#include "runtime/mutex.hpp"
#include "runtime/mutexLocker.hpp"
#include "runtime/os.hpp"
#include "utilities/ostream.hpp"
#include "utilities/quickSort.hpp"
#include "utilities/ticks.hpp"

bool                       G1TeraTargets::_enabled         = false;
G1TeraTargetBits*          G1TeraTargets::_holders[2]      = { NULL, NULL };
CHeapBitMap*               G1TeraTargets::_bits            = NULL;
CHeapBitMap*               G1TeraTargets::_next_bits       = NULL;
HeapWord*                  G1TeraTargets::_heap_base       = NULL;
bool                       G1TeraTargets::_mark_this_pause = false;
G1TeraTargets::SlotList**  G1TeraTargets::_to_label       = NULL;
uint                       G1TeraTargets::_num_workers     = 0;
G1TeraTargetRebuildThread* G1TeraTargets::_thread          = NULL;
WorkGang*                  G1TeraTargets::_gang            = NULL;
G1TeraTargets::CardList*   G1TeraTargets::_list            = NULL;
G1TeraTargets::CardList*   G1TeraTargets::_chunks          = NULL;
uint32_t                   G1TeraTargets::_top_card        = 0;
volatile bool              G1TeraTargets::_dual            = false;
volatile bool              G1TeraTargets::_running         = false;
volatile bool              G1TeraTargets::_done            = false;
volatile bool              G1TeraTargets::_abort           = false;
uint                       G1TeraTargets::_cycles          = 0;
uint                       G1TeraTargets::_rebuild_cycles  = 0;
size_t                     G1TeraTargets::_marked_bits     = 0;
size_t                     G1TeraTargets::_marked_objects  = 0;
size_t                     G1TeraTargets::_marked_bytes    = 0;
uint                       G1TeraTargets::_mark_workers    = 0;
double                     G1TeraTargets::_mark_ms         = 0.0;

// Rebuild statistics (TeraHeapStatistics), summed over the threads
struct G1TeraTargetRebuildStats {
  size_t listed_cards;   // set by the rebuild thread after the expansion
  size_t listed_chunks;
  size_t all_regions;
  size_t cards;          // non-clean cards visited
  size_t cleaned;        // old cards cleaned
  size_t old_slots;
  size_t recorded;       // entries appended to the buffers
  size_t labeled;
  size_t flushes;
  size_t yields;
  jlong  cpu_ns;
  jlong  start_ns;
  jlong  list_ns;        // the copy of the sets in the pause
  jlong  start_pause_ns; // all of start_rebuild() in the pause
  jlong  expand_ns;      // the expansion and sort in the rebuild thread
};
static G1TeraTargetRebuildStats _rstats;

//------------------------------------------------------------------------
// The rebuild thread: waits for a request, then runs the rebuild task
//------------------------------------------------------------------------

class G1TeraTargetRebuildThread : public ConcurrentGCThread {
  Monitor* const _lock;
  bool           _requested;

  void run_service() {
    while (!should_terminate()) {
      {
        MonitorLocker ml(_lock, Mutex::_no_safepoint_check_flag);
        while (!_requested && !should_terminate()) {
          ml.wait();
        }
        if (should_terminate()) {
          break;
        }
        _requested = false;
      }
      G1TeraTargets::run_rebuild();
    }
  }

  void stop_service() {
    MonitorLocker ml(_lock, Mutex::_no_safepoint_check_flag);
    ml.notify();
  }

public:
  G1TeraTargetRebuildThread() :
    _lock(new Monitor(Mutex::leaf, "G1TeraTargetRebuild_lock", true, Monitor::_safepoint_check_never)),
    _requested(false) {
    set_name("G1 H2 Target Rebuild");
    create_and_start();
  }

  // At a safepoint (the VM thread)
  void request() {
    MonitorLocker ml(_lock, Mutex::_no_safepoint_check_flag);
    _requested = true;
    ml.notify();
  }
};

//------------------------------------------------------------------------
// Setup, recording, clearing
//------------------------------------------------------------------------

void G1TeraTargets::initialize(HeapWord* heap_base, size_t heap_words, uint max_workers) {
  assert(TeraH2TargetBitmap, "only with TeraH2TargetBitmap");
  _heap_base = heap_base;
  _num_workers = max_workers;
  _to_label = NEW_C_HEAP_ARRAY(SlotList*, max_workers, mtGC);
  for (uint i = 0; i < max_workers; i++) {
    _to_label[i] = new SlotList(0);
  }
  const BitMap::idx_t size = (heap_words + chunk_words - 1) >> chunk_word_shift;
  _holders[0] = new G1TeraTargetBits(size);
  _bits = &_holders[0]->_map;
  if (TeraH2TargetRebuildCycles > 0) {
    _holders[1] = new G1TeraTargetBits(size);
    _next_bits = &_holders[1]->_map;
    const uint n = TeraH2TargetRebuildThreads > 0 ? (uint) TeraH2TargetRebuildThreads : MAX2((uint) ConcGCThreads, 1u);
    _gang = new WorkGang("G1 H2 Target Rebuild Worker", n, false /* are_GC_task_threads */,
                         true /* are_ConcurrentGC_threads */);
    _gang->initialize_workers();
    _thread = new G1TeraTargetRebuildThread();
  }
  _enabled = true;
}

size_t G1TeraTargets::bitmap_bytes() {
  return _bits->size_in_bytes() + (_next_bits != NULL ? _next_bits->size_in_bytes() : 0);
}

void G1TeraTargets::label(const void* slot, oop target) {
  TeraHeap* const th = Universe::teraHeap();
  if (!target->is_marked_move_h2() && !th->is_metadata(target)) {
    target->mark_move_h2(th->h2_get_region_label((void*) slot));
  }
}

void G1TeraTargets::clear_region(HeapRegion* hr) {
  _bits->clear_range(index(hr->bottom()), index(hr->end()));
  if (_next_bits != NULL) {
    _next_bits->clear_range(index(hr->bottom()), index(hr->end()));
  }
}

size_t G1TeraTargets::iterate_targets(HeapRegion* hr, ObjectClosure* cl) {
  assert_at_safepoint();
  assert(hr->is_old(), "region %u is not old", hr->hrm_index());
  G1CollectedHeap* const g1h = G1CollectedHeap::heap();
  HeapWord* const limit = hr->top();
  if (limit <= hr->bottom()) {
    return 0;
  }
  size_t visited = 0;
  const BitMap::idx_t end = index(limit - 1) + 1;
  for (BitMap::idx_t i = _bits->get_next_one_offset(index(hr->bottom()), end);
       i < end;
       i = _bits->get_next_one_offset(i + 1, end)) {
    HeapWord* const cs = chunk_start(i);
    HeapWord* const ce = MIN2(cs + chunk_words, limit);
    // The objects that start in the chunk; the one that starts before it
    // has its own bit if it is a target
    HeapWord* p = hr->block_start(cs);
    while (p < ce) {
      const size_t size = hr->block_size(p);
      if (p >= cs && hr->block_is_obj(p)) {
        const oop obj = cast_to_oop(p);
        if (!g1h->is_obj_dead(obj, hr)) {
          cl->do_object(obj);
          visited++;
        }
      }
      p += size;
    }
  }
  return visited;
}

void G1TeraTargets::clear_all(const bool* keep) {
  assert_at_safepoint();
  if (keep == NULL) {
    _bits->clear();
  } else {
    // The bits of a region are whole words (see the class comment)
    const BitMap::idx_t per_region = HeapRegion::GrainWords >> chunk_word_shift;
    const uint n = G1CollectedHeap::heap()->max_reserved_regions();
    for (uint r = 0; r < n; r++) {
      if (!keep[r]) {
        _bits->clear_range(r * per_region, (r + 1) * per_region);
      }
    }
  }
  if (_running && !_abort) {
    if (_done) {
      // The threads are finished: nothing waits for the abort
      _running = false;
    } else {
      // The rebuild threads are suspended; they stop when they resume,
      // and the rebuild thread then ends the rebuild
      _abort = true;
    }
    _dual = false;
    _done = false;
    G1TeraBackRefs::drop_next();
    _next_bits->clear();
    if (TeraHeapStatistics) {
      thlog_or_tty->print_cr("[SHRS][TARGET_REBUILD] | STATE = ABORTED | LISTED_CARDS = " SIZE_FORMAT
                             " | TIME_MS = %.3f", Atomic::load(&_rstats.listed_cards),
                             (os::javaTimeNanos() - _rstats.start_ns) / 1e6);
    }
  }
  _cycles = 0;
}

//------------------------------------------------------------------------
// Marking in the concurrent-start pause
//------------------------------------------------------------------------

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

//------------------------------------------------------------------------
// Rebuild
//------------------------------------------------------------------------

typedef GrowableArrayCHeap<uint64_t, mtGC> EntryBuffer;   // region << 32 | card

// One worker adds to the next sets at a time
static volatile int _flushing = 0;

// Visits the slots of one H2 card
class G1TeraTargetRebuildClosure : public BasicOopIterateClosure {
  G1CollectedHeap* const          _g1h;
  CHeapBitMap* const              _next_bits;
  EntryBuffer* const              _buf;
  G1TeraTargetRebuildStats* const _stats;   // NULL: no statistics
  uint32_t                        _card;
  bool                            _h1_ref;  // the card holds an H2 -> H1 reference

public:
  G1TeraTargetRebuildClosure(EntryBuffer* buf, G1TeraTargetRebuildStats* stats) :
    _g1h(G1CollectedHeap::heap()), _next_bits(G1TeraTargets::_next_bits),
    _buf(buf), _stats(stats), _card(0), _h1_ref(false) { }

  void begin_card(uint32_t card) {
    _card = card;
    _h1_ref = false;
  }
  bool card_has_h1_ref() const { return _h1_ref; }

  template <class T> void do_oop_work(T* p) {
    // The mutator may store into the slot at the same time
    T heap_oop = RawAccess<MO_RELAXED>::oop_load(p);
    if (CompressedOops::is_null(heap_oop)) {
      return;
    }
    oop obj = CompressedOops::decode_not_null(heap_oop);
    // H2 -> H2: grouped when the reference was first found
    if (TeraHeap::is_in_h2(obj)) {
      return;
    }
    _h1_ref = true;
    HeapRegion* const hr = _g1h->heap_region_containing(obj);
    if (!hr->is_old()) {
      return;   // young: on a young card; humongous: not in the sets
    }
    const uint64_t entry = ((uint64_t) hr->hrm_index() << 32) | _card;
    // Slots next to each other often give the same entry
    if (_buf->is_empty() || _buf->last() != entry) {
      _buf->append(entry);
      if (_stats != NULL) {
        _stats->recorded++;
      }
    }
    const BitMap::idx_t i = G1TeraTargets::index(cast_from_oop<HeapWord*>(obj));
    if (!_next_bits->at(i)) {
      _next_bits->par_set_bit(i);
    }
    if (_stats != NULL) {
      _stats->old_slots++;
      if (!obj->is_marked_move_h2()) {
        _stats->labeled++;
      }
    }
    G1TeraTargets::label(p, obj);
  }

  virtual void do_oop(oop* p)       { do_oop_work(p); }
  virtual void do_oop(narrowOop* p) { do_oop_work(p); }
  virtual ReferenceIterationMode reference_iteration_mode() { return DO_FIELDS; }
};

class G1TeraTargetRebuildTask : public AbstractGangTask {
  CardTable::CardValue* const _first;   // card of the H2 start
  const uint32_t* const       _list;
  const size_t                _total;
  const size_t                _per_claim;
  const int                   _limit;   // buffer entries before a flush
  volatile size_t             _next_claim;

  // Yield if a pause is waiting. Returns true if the rebuild was aborted
  static bool yield_check(G1TeraTargetRebuildStats* stats) {
    if (SuspendibleThreadSet::should_yield()) {
      SuspendibleThreadSet::yield();
      if (stats != NULL) {
        stats->yields++;
      }
    }
    return G1TeraTargets::_abort;
  }

  // Add the buffer to the next sets, if no other worker is adding. With
  // 'must', wait for the other worker. Returns false if the rebuild was
  // aborted (the buffer is then dropped)
  static bool flush(EntryBuffer* buf, G1TeraTargets::CardList* cards, bool must,
                    G1TeraTargetRebuildStats* stats) {
    if (buf->is_empty()) {
      return true;
    }
    while (Atomic::cmpxchg(&_flushing, 0, 1) != 0) {
      if (!must) {
        return true;   // try again later
      }
      if (yield_check(stats)) {
        buf->clear();
        return false;
      }
      os::naked_yield();
    }
    bool ok = true;
    QuickSort::sort(buf->adr_at(0), (size_t) buf->length(),
                    [](uint64_t a, uint64_t b) { return a < b ? -1 : (a > b ? 1 : 0); }, false);
    int i = 0;
    while (i < buf->length()) {
      // Between regions: a pause may run here, and change the sets
      if (yield_check(stats)) {
        ok = false;
        break;
      }
      const uint r = (uint) (buf->at(i) >> 32);
      cards->trunc_to(0);
      while (i < buf->length() && (uint) (buf->at(i) >> 32) == r) {
        cards->append((uint32_t) buf->at(i));
        i++;
      }
      G1TeraBackRefs::add_concurrent(r, cards->adr_at(0), (size_t) cards->length(), true /* next */);
    }
    buf->clear();
    Atomic::release_store(&_flushing, 0);
    if (stats != NULL) {
      stats->flushes++;
    }
    return ok;
  }

public:
  G1TeraTargetRebuildTask(CardTable::CardValue* first, const uint32_t* list, size_t total, uint n_workers) :
    AbstractGangTask("TeraHeap H2 Target Rebuild"), _first(first), _list(list), _total(total),
    _per_claim(MIN2((size_t) 1024, MAX2((size_t) 64, total / (n_workers * 4 + 1)))),
    // The concurrent scan's buffer limit, split over the threads
    _limit((int) MAX2((uintx) 4096, MIN2(TeraConcurrentH2RootScanBufferEntries, (uintx) (max_jint / 2)) /
                                    MAX2(n_workers, 1u))),
    _next_claim(0) { }

  void work(uint worker_id) {
    SuspendibleThreadSetJoiner sts_join;

    G1TeraTargetRebuildStats local;
    memset(&local, 0, sizeof(local));
    G1TeraTargetRebuildStats* const stats = TeraHeapStatistics ? &local : NULL;
    const jlong cpu_start = stats != NULL ? os::current_thread_cpu_time() : 0;

    TeraHeap* const th = Universe::teraHeap();
    PSCardTable* const ct = G1CollectedHeap::heap()->th_card_table();
    ObjectStartArray* const start_array = th->h2_start_array();

    EntryBuffer buf(0);
    G1TeraTargets::CardList cards(0);
    G1TeraTargetRebuildClosure cl(&buf, stats);

    // The last object visited, so that the next card does not search the
    // start array again when it is inside the same object
    HeapWord* cached_obj = NULL;
    HeapWord* cached_end = NULL;
    bool aborted = G1TeraTargets::_abort;

    while (!aborted) {
      const size_t c0 = Atomic::fetch_and_add(&_next_claim, _per_claim);
      if (c0 >= _total) {
        break;
      }
      const size_t c1 = MIN2(c0 + _per_claim, _total);
      for (size_t k = c0; k < c1; k++) {
        // Between cards only: no pause runs while a card is visited
        if (SuspendibleThreadSet::should_yield()) {
          if (yield_check(stats)) {
            aborted = true;
            break;
          }
          // A pause may have freed the H2 region of the cached object
          cached_obj = NULL;
        }
        CardTable::CardValue* const c = _first + _list[k];
        // A card of a freed H2 region is clean
        const CardTable::CardValue v = Atomic::load(c);
        if (PSCardTable::card_is_clean(v)) {
          continue;
        }
        HeapWord* const card_start = ct->addr_for(c);
        // H2 grows only in pauses
        HeapWord* const h2_top = (HeapWord*) th->h2_top_addr();
        if (card_start >= h2_top || !th->check_if_valid_object(card_start)) {
          continue;   // past the last object of its H2 region
        }
        HeapWord* const card_end = MIN2(ct->addr_for(c + 1), h2_top);
        const MemRegion mr(card_start, card_end);

        if (stats != NULL) {
          stats->cards++;
        }
        cl.begin_card(_list[k]);

        HeapWord* p;
        if (cached_obj != NULL && cached_obj <= card_start && card_start < cached_end) {
          p = cached_obj;
        } else if (th->is_start_of_region(card_start)) {
          p = card_start;
        } else {
          p = start_array->th_object_start(card_start);
        }
        // Only the slots on this card
        while (p < card_end) {
          oop m = cast_to_oop(p);
          const size_t size = m->size();
          if (!m->is_typeArray()) {
            m->oop_iterate(&cl, mr);
          }
          cached_obj = p;
          cached_end = p + size;
          if (!th->check_if_valid_object(p + size)) {
            break;
          }
          p += size;
        }

        // No H2 -> H1 reference left: clean an old card. A store by the
        // mutator dirties the card after it: then the CAS fails, or the
        // card is dirty again after it
        if (!cl.card_has_h1_ref() && PSCardTable::card_is_oldgen(v) &&
            Atomic::cmpxchg(c, v, CardTable::clean_card_val()) == v &&
            stats != NULL) {
          stats->cleaned++;
        }

        if (buf.length() >= _limit) {
          if (!flush(&buf, &cards, buf.length() >= 2 * _limit, stats)) {
            aborted = true;
            break;
          }
        }
      }
    }
    if (!aborted) {
      flush(&buf, &cards, true, stats);
    }
    buf.clear_and_deallocate();

    if (stats != NULL) {
      local.cpu_ns = os::current_thread_cpu_time() - cpu_start;
      Atomic::add(&_rstats.cards, local.cards);
      Atomic::add(&_rstats.cleaned, local.cleaned);
      Atomic::add(&_rstats.old_slots, local.old_slots);
      Atomic::add(&_rstats.recorded, local.recorded);
      Atomic::add(&_rstats.labeled, local.labeled);
      Atomic::add(&_rstats.flushes, local.flushes);
      Atomic::add(&_rstats.yields, local.yields);
      Atomic::add(&_rstats.cpu_ns, local.cpu_ns);
    }
  }
};

void G1TeraTargets::start_rebuild() {
  assert_at_safepoint();
  assert(!_running && G1TeraBackRefs::is_complete(), "sanity");
  const jlong list_start = TeraHeapStatistics ? os::javaTimeNanos() : 0;
  if (_list == NULL) {
    _list = new CardList(0);
    _chunks = new CardList(0);
  }
  _list->trunc_to(0);
  _chunks->trunc_to(0);
  // Only a copy of the sets: the rebuild thread expands the chunks into
  // cards and sorts them (run_rebuild)
  GrowableArrayCHeap<uint, mtGC> all(0);
  _top_card = G1TeraBackRefs::snapshot_all_sets(_list, _chunks, &all);
  const jlong list_end = TeraHeapStatistics ? os::javaTimeNanos() : 0;

  // The regions whose set is of the form Regions keep it and their bits
  _next_bits->clear();
  G1CollectedHeap* const g1h = G1CollectedHeap::heap();
  for (int i = 0; i < all.length(); i++) {
    HeapRegion* const hr = g1h->region_at(all.at(i));
    const BitMap::idx_t end = index(hr->end());
    for (BitMap::idx_t b = _bits->get_next_one_offset(index(hr->bottom()), end); b < end;
         b = _bits->get_next_one_offset(b + 1, end)) {
      _next_bits->set_bit(b);
    }
  }
  G1TeraBackRefs::begin_next(&all);

  memset(&_rstats, 0, sizeof(_rstats));
  _rstats.listed_chunks = (size_t) _chunks->length();
  _rstats.all_regions = (size_t) all.length();
  _rstats.start_ns = os::javaTimeNanos();
  if (TeraHeapStatistics) {
    _rstats.list_ns = list_end - list_start;
    _rstats.start_pause_ns = _rstats.start_ns - list_start;
  }

  _dual = true;
  _running = true;
  _done = false;
  _abort = false;
  _cycles = 0;
  _rebuild_cycles = 0;
  _thread->request();
}

void G1TeraTargets::run_rebuild() {
  // Outside the suspendible thread set: the expansion reads only the copy
  // made in the pause, so a pause (also a Full GC) never waits for it. An
  // abort meanwhile stops the task below at its start
  if (!_abort) {
    const jlong expand_start = TeraHeapStatistics ? os::javaTimeNanos() : 0;
    G1TeraBackRefs::expand_chunks(_list, _chunks, _top_card);
    if (TeraHeapStatistics) {
      _rstats.expand_ns = os::javaTimeNanos() - expand_start;
      Atomic::store(&_rstats.listed_cards, (size_t) _list->length());
    }
  }
  _chunks->clear_and_deallocate();

  TeraHeap* const th = Universe::teraHeap();
  PSCardTable* const ct = G1CollectedHeap::heap()->th_card_table();
  const uint n_workers = _gang->total_workers();
  G1TeraTargetRebuildTask task(ct->byte_for(th->h2_start_addr()),
                               _list->length() > 0 ? _list->adr_at(0) : NULL,
                               (size_t) _list->length(), n_workers);
  _gang->run_task(&task, n_workers);

  // In the suspendible thread set, so no pause runs between the check and
  // the stores
  SuspendibleThreadSetJoiner sts_join;
  if (_abort) {
    _abort = false;
    _running = false;
  } else {
    _done = true;   // swap at the next pause
  }
}

void G1TeraTargets::swap() {
  assert_at_safepoint();
  assert(_done && _dual, "sanity");
  size_t bits_before = 0, bits_after = 0, entries_before = 0, entries_after = 0;
  if (TeraHeapStatistics) {
    bits_before = _bits->count_one_bits();
    bits_after = _next_bits->count_one_bits();
    entries_before = G1TeraBackRefs::total_entries(false);
    entries_after = G1TeraBackRefs::total_entries(true);
  }
  CHeapBitMap* const t = _bits;
  _bits = _next_bits;
  _next_bits = t;
  _next_bits->clear();
  G1TeraBackRefs::swap_next();
  _dual = false;
  _done = false;
  _running = false;
  if (TeraHeapStatistics) {
    thlog_or_tty->print_cr("[SHRS][TARGET_REBUILD] | STATE = DONE | LISTED_CARDS = " SIZE_FORMAT
                           " | LISTED_CHUNKS = " SIZE_FORMAT " | LIST_MS = %.3f | START_PAUSE_MS = %.3f | EXPAND_SORT_MS = %.3f"
                           " | REGION_SETS = " SIZE_FORMAT " | CARDS = " SIZE_FORMAT " | CLEANED = " SIZE_FORMAT
                           " | OLD_SLOTS = " SIZE_FORMAT " | RECORDED = " SIZE_FORMAT " | LABELED = " SIZE_FORMAT
                           " | FLUSHES = " SIZE_FORMAT " | BITS_BEFORE = " SIZE_FORMAT " | BITS_AFTER = " SIZE_FORMAT
                           " | SET_ENTRIES_BEFORE = " SIZE_FORMAT " | SET_ENTRIES_AFTER = " SIZE_FORMAT
                           " | THREADS = %u | CYCLES = %u | YIELDS = " SIZE_FORMAT
                           " | TIME_MS = %.3f | CPU_MS = %.3f",
                           _rstats.listed_cards, _rstats.listed_chunks, _rstats.list_ns / 1e6, _rstats.start_pause_ns / 1e6,
                           _rstats.expand_ns / 1e6, _rstats.all_regions, _rstats.cards, _rstats.cleaned,
                           _rstats.old_slots, _rstats.recorded, _rstats.labeled, _rstats.flushes,
                           bits_before, bits_after, entries_before, entries_after,
                           _gang->total_workers(), _rebuild_cycles, _rstats.yields,
                           (os::javaTimeNanos() - _rstats.start_ns) / 1e6, _rstats.cpu_ns / 1e6);
  }
}

void G1TeraTargets::begin_pause() {
  if (_done) {
    swap();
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

  if (_mark_this_pause) {
    if (TeraHeapStatistics) {
      thlog_or_tty->print_cr("[SHRS][TARGETS] | GC = CONC_START | CHUNKS = " SIZE_FORMAT
                             " | BITMAP_BYTES = " SIZE_FORMAT " | MARKED_OBJECTS = " SIZE_FORMAT
                             " | MARKED_BYTES = " SIZE_FORMAT " | WORKERS = %u | MARK_MS = %.3f",
                             _marked_bits, bitmap_bytes(), _marked_objects,
                             _marked_bytes, _mark_workers, _mark_ms);
    }
    // A rebuild every TeraH2TargetRebuildCycles concurrent starts. The
    // sets are complete (this pause marked from the bitmap)
    if (_thread != NULL) {
      if (_running) {
        _rebuild_cycles++;
      } else if (++_cycles >= TeraH2TargetRebuildCycles) {
        start_rebuild();
      }
    }
  }
  _mark_this_pause = false;
}

#endif // TERA_CARDS
