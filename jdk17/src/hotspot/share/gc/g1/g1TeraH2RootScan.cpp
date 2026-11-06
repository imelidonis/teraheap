#include "precompiled.hpp"
#include "gc/g1/g1TeraH2RootScan.hpp"

#ifdef TERA_CARDS

#include "gc/g1/g1CollectedHeap.inline.hpp"
#include "gc/g1/g1ConcurrentMark.inline.hpp"
#include "gc/g1/g1TeraBackRefRemSet.hpp"
#include "gc/g1/heapRegion.inline.hpp"
#include "gc/parallel/objectStartArray.inline.hpp"
#include "gc/parallel/psCardTable.hpp"
#include "gc/shared/suspendibleThreadSet.hpp"
#include "gc/shared/workgroup.hpp"
#include "gc/teraHeap/teraHeap.hpp"
#include "memory/iterator.inline.hpp"
#include "memory/universe.hpp"
#include "oops/access.inline.hpp"
#include "oops/oop.inline.hpp"
#include "runtime/atomic.hpp"
#include "runtime/os.hpp"
#include "utilities/growableArray.hpp"
#include "utilities/ostream.hpp"
#include "utilities/quickSort.hpp"
#include "utilities/ticks.hpp"

typedef GrowableArrayCHeap<uint64_t, mtGC> EntryBuffer;   // region << 32 | card
typedef GrowableArrayCHeap<uint32_t, mtGC> CardBuffer;

// Root scan: listed cards a worker claims at a time
static const size_t roots_per_claim = 1024;

// Statistics (TeraHeapStatistics)
struct G1TeraH2RootScanStats {
  size_t cards;            // non-clean cards visited (always counted)
  size_t cleaned;          // old cards cleaned
  size_t old_slots;
  size_t humongous_slots;
  size_t h2_slots;         // H2 -> H2 references grouped
  size_t labeled;
  size_t marked;
  size_t recorded;         // entries appended to the buffer
  size_t flushes;
  size_t added_regions;    // sets added to
  size_t yields;
  jlong  flush_ns;
  jlong  wait_ns;
  jlong  cpu_ns;           // thread CPU time of the scan
};

// One worker adds to the sets at a time
static volatile int _flushing = 0;

// Visits the slots of one H2 card
class G1TeraH2RootScanClosure : public BasicOopIterateClosure {
  G1CollectedHeap* const   _g1h;
  G1ConcurrentMark* const  _cm;
  TeraHeap* const          _th;
  const uint               _worker_id;
  EntryBuffer* const       _buf;      // NULL: do not record
  G1TeraH2RootScanStats*   _stats;    // NULL: no statistics
  uint32_t                 _card;
  bool                     _h1_ref;   // the card holds an H2 -> H1 reference

public:
  G1TeraH2RootScanClosure(G1ConcurrentMark* cm, uint worker_id, EntryBuffer* buf,
                          G1TeraH2RootScanStats* stats) :
    _g1h(G1CollectedHeap::heap()), _cm(cm), _th(Universe::teraHeap()),
    _worker_id(worker_id), _buf(buf), _stats(stats), _card(0), _h1_ref(false) { }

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

    // h2 -> h2: as the old-card walk of the concurrent-start pause did
    if (TeraHeap::is_in_h2(obj)) {
      _th->group_regions((HeapWord*) p, cast_from_oop<HeapWord*>(obj));
      if (_stats != NULL) {
        _stats->h2_slots++;
      }
      return;
    }

    _h1_ref = true;

    // Young objects are not marking roots of this scan: the
    // concurrent-start pause evacuated them into survivor regions (root
    // regions), or they are newer than the snapshot
    HeapRegion* const hr = _g1h->heap_region_containing(obj);
    const bool is_old = hr->is_old();
    if (!is_old && !hr->is_starts_humongous()) {
      return;
    }

    if (is_old) {
      if (_stats != NULL) {
        _stats->old_slots++;
      }
      if (_buf != NULL) {
        const uint64_t entry = ((uint64_t) hr->hrm_index() << 32) | _card;
        // Slots next to each other often give the same entry
        if (_buf->is_empty() || _buf->last() != entry) {
          _buf->append(entry);
          if (_stats != NULL) {
            _stats->recorded++;
          }
        }
      }
    } else if (_stats != NULL) {
      _stats->humongous_slots++;
    }

    // Label first, so that marking counts the object in its region's H2
    // liveness (as H2ToH1Closure::enable_tera_flag() in the pause)
    if (!obj->is_marked_move_h2() && !_th->is_metadata(obj)) {
      obj->mark_move_h2(_th->h2_get_region_label(p));
      if (_stats != NULL) {
        _stats->labeled++;
      }
    }
    if (_cm->mark_in_next_bitmap(_worker_id, hr, obj) && _stats != NULL) {
      _stats->marked++;
    }
  }

  virtual void do_oop(oop* p)       { do_oop_work(p); }
  virtual void do_oop(narrowOop* p) { do_oop_work(p); }
};

class G1TeraH2RootScanTask : public AbstractGangTask {
  G1ConcurrentMark* const      _cm;
  CardTable::CardValue* const  _first;            // card of the H2 start
  // NULL: visit cards [0, _total). Else the cards to visit (root scan,
  // TeraBackRefRootScan), sorted: _total of them
  const uint32_t* const        _list;
  const size_t                 _total;
  const size_t                 _cards_per_claim;  // one H2 region, or a slice of the list
  HeapWord* const              _h2_top;
  const bool                   _record;
  volatile size_t              _next_claim;

  // Statistics, summed over the workers
  G1TeraH2RootScanStats        _sum;

  // Yield if a pause is waiting. Returns true if marking was aborted.
  bool yield_check(G1TeraH2RootScanStats* stats) {
    if (SuspendibleThreadSet::should_yield()) {
      SuspendibleThreadSet::yield();
      if (stats != NULL) {
        stats->yields++;
      }
    }
    // A Full GC aborts marking and empties the sets
    return _cm->has_aborted() || (_record && !G1TeraBackRefs::is_recording());
  }

  // Add the buffer to the sets, if no other worker is adding. With
  // 'must', wait for the other worker. Returns false if marking was
  // aborted (the buffer is then dropped).
  bool flush(EntryBuffer* buf, CardBuffer* cards, bool must, G1TeraH2RootScanStats* stats) {
    if (buf->is_empty()) {
      return true;
    }
    const jlong wait_start = stats != NULL ? os::javaTimeNanos() : 0;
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
    const jlong start = stats != NULL ? os::javaTimeNanos() : 0;
    if (stats != NULL) {
      stats->wait_ns += start - wait_start;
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
      if (G1TeraBackRefs::add_concurrent(r, cards->adr_at(0), (size_t) cards->length()) &&
          stats != NULL) {
        stats->added_regions++;
      }
    }
    buf->clear();
    Atomic::release_store(&_flushing, 0);

    if (stats != NULL) {
      stats->flushes++;
      stats->flush_ns += os::javaTimeNanos() - start;
    }
    return ok;
  }

public:
  G1TeraH2RootScanTask(G1ConcurrentMark* cm, CardTable::CardValue* first, const uint32_t* list,
                       size_t total, size_t cards_per_claim, HeapWord* h2_top, bool record) :
    AbstractGangTask("TeraHeap Concurrent Scan H2 Roots"),
    _cm(cm), _first(first), _list(list), _total(total), _cards_per_claim(cards_per_claim),
    _h2_top(h2_top), _record(record), _next_claim(0) {
    memset(&_sum, 0, sizeof(_sum));
  }

  const G1TeraH2RootScanStats& stats() const { return _sum; }

  void work(uint worker_id) {
    SuspendibleThreadSetJoiner sts_join;

    G1TeraH2RootScanStats local;
    memset(&local, 0, sizeof(local));
    G1TeraH2RootScanStats* const stats = TeraHeapStatistics ? &local : NULL;
    const jlong cpu_start = stats != NULL ? os::current_thread_cpu_time() : 0;

    TeraHeap* const th = Universe::teraHeap();
    PSCardTable* const ct = G1CollectedHeap::heap()->th_card_table();
    ObjectStartArray* const start_array = th->h2_start_array();

    const int limit = (int) MIN2(TeraConcurrentH2RootScanBufferEntries, (uintx) (max_jint / 2));
    EntryBuffer buf(_record ? limit : 0);
    CardBuffer cards(0);
    G1TeraH2RootScanClosure cl(_cm, worker_id, _record ? &buf : NULL, stats);

    // The last object visited, so that the next card does not search the
    // start array again when it is inside the same object
    HeapWord* cached_obj = NULL;
    HeapWord* cached_end = NULL;
    bool aborted = false;
    size_t cards_visited = 0;

    while (!aborted) {
      const size_t c0 = Atomic::fetch_and_add(&_next_claim, _cards_per_claim);
      if (c0 >= _total) {
        break;
      }
      const size_t c1 = MIN2(c0 + _cards_per_claim, _total);

      for (size_t k = c0; k < c1; k++) {
        CardTable::CardValue* const c = _first + (_list != NULL ? (size_t) _list[k] : k);
        // Between cards only: no pause runs while a card is visited
        if (SuspendibleThreadSet::should_yield() || _cm->has_aborted()) {
          if (yield_check(stats)) {
            aborted = true;
            break;
          }
          cached_obj = NULL;
        }

        const CardTable::CardValue v = Atomic::load(c);
        if (PSCardTable::card_is_clean(v)) {
          continue;
        }
        HeapWord* const card_start = ct->addr_for(c);
        if (!th->check_if_valid_object(card_start)) {
          continue;   // past the last object of its H2 region
        }
        HeapWord* const card_end = MIN2(ct->addr_for(c + 1), _h2_top);
        const MemRegion mr(card_start, card_end);

        cards_visited++;
        cl.begin_card(G1TeraBackRefs::card_index(card_start));

        HeapWord* p;
        if (cached_obj != NULL && cached_obj <= card_start && card_start < cached_end) {
          p = cached_obj;
        } else if (th->is_start_of_region(card_start)) {
          p = card_start;
        } else {
          p = start_array->th_object_start(card_start);
        }

        // Only the slots on this card, for every object type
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

        if (_record && buf.length() >= limit) {
          if (!flush(&buf, &cards, buf.length() >= 2 * limit, stats)) {
            aborted = true;
            break;
          }
        }
      }
    }

    if (_record) {
      if (!aborted) {
        flush(&buf, &cards, true, stats);
      }
      buf.clear_and_deallocate();
    }

    // Always counted: for a full walk, the pause-time model's estimate of
    // the old cards it scans
    Atomic::add(&_sum.cards, cards_visited);
    if (stats != NULL) {
      local.cpu_ns = os::current_thread_cpu_time() - cpu_start;
      Atomic::add(&_sum.cleaned, local.cleaned);
      Atomic::add(&_sum.old_slots, local.old_slots);
      Atomic::add(&_sum.humongous_slots, local.humongous_slots);
      Atomic::add(&_sum.h2_slots, local.h2_slots);
      Atomic::add(&_sum.labeled, local.labeled);
      Atomic::add(&_sum.marked, local.marked);
      Atomic::add(&_sum.recorded, local.recorded);
      Atomic::add(&_sum.flushes, local.flushes);
      Atomic::add(&_sum.added_regions, local.added_regions);
      Atomic::add(&_sum.yields, local.yields);
      Atomic::add(&_sum.flush_ns, local.flush_ns);
      Atomic::add(&_sum.wait_ns, local.wait_ns);
      Atomic::add(&_sum.cpu_ns, local.cpu_ns);
    }
  }
};

void G1TeraH2RootScan::scan(G1ConcurrentMark* cm, WorkGang* workers, uint n_workers) {
  assert(EnableTeraHeap && TeraConcurrentH2RootScan, "only with TeraConcurrentH2RootScan");
  TeraHeap* const th = Universe::teraHeap();
  const bool record = G1TeraBackRefs::is_enabled() && G1TeraBackRefs::is_recording();
  const Ticks start = Ticks::now();
  bool scanned = false;
  G1TeraH2RootScanStats stats;
  memset(&stats, 0, sizeof(stats));

  if (!th->h2_is_empty() && !cm->has_aborted()) {
    // H2 does not grow during marking: objects move to H2 only in mixed
    // and Full GCs
    PSCardTable* const ct = G1CollectedHeap::heap()->th_card_table();
    HeapWord* const h2_top = (HeapWord*) th->h2_top_addr();
    CardTable::CardValue* const first = ct->byte_for(th->h2_start_addr());
    CardTable::CardValue* const last  = ct->byte_for(h2_top - 1) + 1;

    // Root scan: only the old cards of the sets, listed by the
    // concurrent-start pause (the dirty and young ones were scanned there)
    const G1TeraBackRefScan::CardList* const roots = G1TeraBackRefScan::concurrent_roots();
    if (roots != NULL) {
      G1TeraH2RootScanTask task(cm, first, roots->length() > 0 ? roots->adr_at(0) : NULL,
                                (size_t) roots->length(), roots_per_claim, h2_top, record);
      workers->run_task(&task, n_workers);
      stats = task.stats();
    } else {
      G1TeraH2RootScanTask task(cm, first, NULL, pointer_delta(last, first, sizeof(CardTable::CardValue)),
                                th->h2_stripe_cards(), h2_top, record);
      workers->run_task(&task, n_workers);
      stats = task.stats();
      // The pause-time model's estimate of a full old-card walk
      if (!cm->has_aborted()) {
        G1TeraBackRefs::set_last_root_scan_cards(stats.cards);
      }
    }
    scanned = true;
  }
  const bool listed = G1TeraBackRefScan::concurrent_roots() != NULL;

  // In the suspendible thread set, so no Full GC runs between the check
  // and the store
  bool complete = false;
  {
    SuspendibleThreadSetJoiner sts_join;
    if (record && !cm->has_aborted() && G1TeraBackRefs::is_recording()) {
      G1TeraBackRefs::set_complete();
      complete = true;
    }
    G1TeraBackRefScan::release_concurrent_roots();
  }

  if (TeraHeapStatistics) {
    thlog_or_tty->print_cr("[SHRS][CONC_SCAN] | ABORTED = %s | COMPLETE = %s | SCANNED = %s | LISTED = %s | WORKERS = %u"
                           " | CARDS = " SIZE_FORMAT " | CLEANED = " SIZE_FORMAT
                           " | OLD_SLOTS = " SIZE_FORMAT " | HUMONGOUS_SLOTS = " SIZE_FORMAT
                           " | H2_SLOTS = " SIZE_FORMAT " | LABELED = " SIZE_FORMAT " | MARKED = " SIZE_FORMAT
                           " | RECORDED = " SIZE_FORMAT " | FLUSHES = " SIZE_FORMAT
                           " | ADDED_REGIONS = " SIZE_FORMAT " | BUFFER_LIMIT_BYTES = " SIZE_FORMAT
                           " | YIELDS = " SIZE_FORMAT " | TIME_MS = %.3f | CPU_MS = %.3f"
                           " | FLUSH_MS = %.3f | WAIT_MS = %.3f",
                           cm->has_aborted() ? "true" : "false", complete ? "true" : "false",
                           scanned ? "true" : "false", listed ? "true" : "false", n_workers,
                           stats.cards, stats.cleaned, stats.old_slots, stats.humongous_slots,
                           stats.h2_slots, stats.labeled, stats.marked, stats.recorded,
                           stats.flushes, stats.added_regions,
                           (size_t) TeraConcurrentH2RootScanBufferEntries * sizeof(uint64_t),
                           stats.yields, (Ticks::now() - start).seconds() * 1000.0,
                           stats.cpu_ns / 1e6, stats.flush_ns / 1e6, stats.wait_ns / 1e6);
    thlog_or_tty->flush();
  }
}

#endif // TERA_CARDS
