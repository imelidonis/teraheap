#include "precompiled.hpp"
#include "gc/g1/g1TeraBackRefRemSet.hpp"

#ifdef TERA_CARDS

#include "gc/g1/g1CollectedHeap.inline.hpp"
#include "gc/g1/g1CollectionSet.hpp"
#include "gc/parallel/psCardTable.hpp"
#include "gc/g1/heapRegion.inline.hpp"
#include "gc/shared/workgroup.hpp"
#include "gc/teraHeap/teraHeap.hpp"
#include "memory/allocation.inline.hpp"
#include "memory/iterator.inline.hpp"
#include "memory/padded.inline.hpp"
#include "memory/universe.hpp"
#include "oops/access.inline.hpp"
#include "oops/oop.inline.hpp"
#include "utilities/ostream.hpp"
#include "runtime/atomic.hpp"
#include "utilities/quickSort.hpp"
#include "utilities/ticks.hpp"

bool                     G1TeraBackRefs::_enabled     = false;
uint                     G1TeraBackRefs::_num_regions = 0;
G1TeraBackRefCardSet**   G1TeraBackRefs::_sets        = NULL;
uint                     G1TeraBackRefs::_num_buffers = 0;
G1TeraBackRefs::Buffer** G1TeraBackRefs::_buffers     = NULL;
char*                    G1TeraBackRefs::_h2_start    = NULL;
size_t                   G1TeraBackRefs::_used_chunks = 0;
bool                     G1TeraBackRefs::_valid       = false;
bool                     G1TeraBackRefs::_rebuild     = false;
uint8_t**                G1TeraBackRefs::_run_states  = NULL;
size_t*                  G1TeraBackRefs::_run_caps    = NULL;

PaddedEnd<G1TeraBackRefs::WorkerStats>* G1TeraBackRefs::_stats = NULL;
G1TeraBackRefs::PauseKind G1TeraBackRefs::_pause_kind        = G1TeraBackRefs::YoungPause;
size_t                   G1TeraBackRefs::_merge_entries     = 0;
size_t                   G1TeraBackRefs::_merged_regions    = 0;
double                   G1TeraBackRefs::_merge_ms          = 0.0;
size_t                   G1TeraBackRefs::_buffer_peak_bytes = 0;
size_t                   G1TeraBackRefs::_max_total_bytes   = 0;
size_t                   G1TeraBackRefs::_cset_old_regions  = 0;
size_t                   G1TeraBackRefs::_cset_set_cards    = 0;
size_t                   G1TeraBackRefs::_cset_all_regions  = 0;

// A buffer keeps its memory between pauses, up to this many entries (8MB)
static const int max_kept_buffer_length = 1 << 20;
// Below this many entries the merge runs in the VM thread
static const size_t parallel_merge_min_entries = 8192;

//------------------------------------------------------------------------
// G1TeraBackRefCardSet
//------------------------------------------------------------------------

G1TeraBackRefCardSet::G1TeraBackRefCardSet() :
  _form(Sparse),
  _cards(NULL), _len(0), _cap(0),
  _chunk_bits(NULL), _chunk_words(0), _chunk_count(0) { }

G1TeraBackRefCardSet::~G1TeraBackRefCardSet() {
  clear();
}

void G1TeraBackRefCardSet::clear() {
  if (_cards != NULL) {
    FREE_C_HEAP_ARRAY(uint32_t, _cards);
  }
  if (_chunk_bits != NULL) {
    FREE_C_HEAP_ARRAY(uint64_t, _chunk_bits);
  }
  _form = Sparse;
  _cards = NULL;
  _len = 0;
  _cap = 0;
  _chunk_bits = NULL;
  _chunk_words = 0;
  _chunk_count = 0;
}

void G1TeraBackRefCardSet::add(const uint32_t* cards, uint n) {
  if (n == 0) {
    return;
  }
  switch (_form) {
    case Sparse: add_to_sparse(cards, n); break;
    case Coarse: add_to_coarse(cards, n); break;
    case All:    break;
  }
}

// Merge two sorted, unique lists in place: the array grows (by doubling)
// to hold both, and the merge writes from the end, so no second array is
// needed
void G1TeraBackRefCardSet::add_to_sparse(const uint32_t* cards, uint n) {
  assert(_form == Sparse, "must be");

  const size_t total = (size_t) _len + n;
  if (total > _cap) {
    size_t cap = MAX2(MAX2((size_t) _cap * 2, total), (size_t) 16);
    cap = MIN2(cap, (size_t) max_juint);
    _cards = REALLOC_C_HEAP_ARRAY(uint32_t, _cards, cap, mtGC);
    _cap = (uint) cap;
  }

  // i: last old card, j: last new card, k: last free slot
  intptr_t i = (intptr_t) _len - 1;
  intptr_t j = (intptr_t) n - 1;
  intptr_t k = (intptr_t) total - 1;
  while (j >= 0) {
    if (i >= 0 && _cards[i] > cards[j]) {
      _cards[k--] = _cards[i--];
    } else {
      if (i >= 0 && _cards[i] == cards[j]) {
        i--;  // in both lists: keep one
      }
      _cards[k--] = cards[j--];
    }
  }
  // Now the old cards [0, i] are in place and the merged cards are at
  // [k + 1, total). Duplicates leave a gap between them: close it.
  const size_t merged = (size_t) (total - 1 - k);
  if (k > i) {
    memmove(&_cards[i + 1], &_cards[k + 1], merged * sizeof(uint32_t));
  }
  _len = (uint) (i + 1 + merged);

  if (_len > TeraBackRefRemSetSparseMax) {
    to_coarse();
  }
}

// Make the chunk bitmap cover 'chunk' and the used H2
void G1TeraBackRefCardSet::grow_chunk_bits(size_t chunk) {
  const size_t used = MAX2(G1TeraBackRefs::used_chunks(), chunk + 1);
  const size_t words = (used + BitsPerWord - 1) / BitsPerWord;
  if (words <= _chunk_words) {
    return;
  }
  _chunk_bits = REALLOC_C_HEAP_ARRAY(uint64_t, _chunk_bits, words, mtGC);
  memset(_chunk_bits + _chunk_words, 0, (words - _chunk_words) * sizeof(uint64_t));
  _chunk_words = words;
}

void G1TeraBackRefCardSet::to_coarse() {
  assert(_form == Sparse, "must be");

  uint32_t* const cards = _cards;
  const uint len = _len;
  _cards = NULL;
  _len = 0;
  _cap = 0;
  _form = Coarse;

  add_to_coarse(cards, len);

  FREE_C_HEAP_ARRAY(uint32_t, cards);
}

void G1TeraBackRefCardSet::add_to_coarse(const uint32_t* cards, uint n) {
  assert(_form == Coarse, "must be");

  // The cards are sorted: the last one has the largest chunk
  grow_chunk_bits(cards[n - 1] >> chunk_card_shift);

  for (uint i = 0; i < n; i++) {
    const size_t chunk = cards[i] >> chunk_card_shift;
    uint64_t* const word = &_chunk_bits[chunk / BitsPerWord];
    const uint64_t bit = (uint64_t) 1 << (chunk % BitsPerWord);
    if ((*word & bit) == 0) {
      *word |= bit;
      _chunk_count++;
    }
  }

  const size_t used = MAX2(G1TeraBackRefs::used_chunks(), (size_t) 1);
  if (_chunk_count * 100 > TeraBackRefRemSetCoarsePercent * used) {
    to_all();
  }
}

void G1TeraBackRefCardSet::to_all() {
  clear();
  _form = All;
}

bool G1TeraBackRefCardSet::contains(uint32_t card) const {
  switch (_form) {
    case Sparse: {
      // Binary search in the sorted list
      uint lo = 0, hi = _len;
      while (lo < hi) {
        const uint mid = lo + (hi - lo) / 2;
        if (_cards[mid] < card) {
          lo = mid + 1;
        } else {
          hi = mid;
        }
      }
      return lo < _len && _cards[lo] == card;
    }
    case Coarse:
      return chunk_is_set(card >> chunk_card_shift);
    case All:
      return true;
  }
  ShouldNotReachHere();
  return false;
}

//------------------------------------------------------------------------
// G1TeraBackRefs
//------------------------------------------------------------------------

void G1TeraBackRefs::initialize(uint max_regions, uint max_workers) {
  assert(!_enabled, "initialize once");
  assert(EnableTeraHeap && TeraBackRefRemSet, "only with TeraBackRefRemSet");

  _h2_start = Universe::teraHeap()->h2_start_addr();
  const size_t h2_cards = (size_t) (Universe::teraHeap()->h2_end_addr() - _h2_start) >> TERA_CARD_SIZE;
  guarantee(h2_cards <= (size_t) max_juint + 1,
            "H2 has too many cards for 32-bit card indices: " SIZE_FORMAT, h2_cards);

  _num_regions = max_regions;
  _sets = NEW_C_HEAP_ARRAY(G1TeraBackRefCardSet*, max_regions, mtGC);
  for (uint i = 0; i < max_regions; i++) {
    _sets[i] = NULL;
  }

  // The buffers and the run scratch allocate memory on first use
  _num_buffers = max_workers;
  _buffers = NEW_C_HEAP_ARRAY(Buffer*, max_workers, mtGC);
  _run_states = NEW_C_HEAP_ARRAY(uint8_t*, max_workers, mtGC);
  _run_caps = NEW_C_HEAP_ARRAY(size_t, max_workers, mtGC);
  for (uint i = 0; i < max_workers; i++) {
    _buffers[i] = new Buffer(0);
    _run_states[i] = NULL;
    _run_caps[i] = 0;
  }

  _stats = PaddedArray<WorkerStats, mtGC>::create_unfreeable(max_workers);
  for (uint i = 0; i < max_workers; i++) {
    memset((WorkerStats*) &_stats[i], 0, sizeof(WorkerStats));
  }

  _used_chunks = 0;
  _valid = false;
  _rebuild = false;
  _enabled = true;
}

void G1TeraBackRefs::update_used_h2() {
  const size_t used_bytes = (size_t) (Universe::teraHeap()->h2_top_addr() - _h2_start);
  const size_t chunk_bytes = (size_t) 1 << (G1TeraBackRefCardSet::chunk_card_shift + TERA_CARD_SIZE);
  _used_chunks = (used_bytes + chunk_bytes - 1) / chunk_bytes;
}

G1TeraBackRefCardSet* G1TeraBackRefs::set_for(uint region) {
  assert(region < _num_regions, "region out of range: %u", region);
  if (_sets[region] == NULL) {
    _sets[region] = new G1TeraBackRefCardSet();
  }
  return _sets[region];
}

void G1TeraBackRefs::clear_region(uint region) {
  assert(region < _num_regions, "region out of range: %u", region);
  if (_sets[region] != NULL) {
    delete _sets[region];
    _sets[region] = NULL;
  }
}

void G1TeraBackRefs::clear_all() {
  for (uint i = 0; i < _num_regions; i++) {
    clear_region(i);
  }
}

uint8_t* G1TeraBackRefs::run_states(uint worker_id, size_t len) {
  assert(worker_id < _num_buffers, "worker id out of range: %u", worker_id);
  if (len > _run_caps[worker_id]) {
    const size_t cap = MAX2(len, _run_caps[worker_id] * 2);
    _run_states[worker_id] = REALLOC_C_HEAP_ARRAY(uint8_t, _run_states[worker_id], cap, mtGC);
    _run_caps[worker_id] = cap;
  }
  return _run_states[worker_id];
}

void G1TeraBackRefs::begin_pause(bool concurrent_start, bool mixed) {
  assert(_enabled, "only with TeraBackRefRemSet");
  _pause_kind = concurrent_start ? ConcurrentStartPause : (mixed ? MixedPause : YoungPause);
  if (TeraHeapStatistics) {
    reset_stats();
  }
  if (concurrent_start) {
    // Rebuild: this pause scans every non-clean H2 card
    clear_all();
    _valid = true;
    _rebuild = true;
  } else {
    _rebuild = false;
  }
}

void G1TeraBackRefs::invalidate() {
  assert(_enabled, "only with TeraBackRefRemSet");
  clear_all();
  for (uint b = 0; b < _num_buffers; b++) {
    _buffers[b]->clear_and_deallocate();
  }
  _valid = false;
  _rebuild = false;
}

//------------------------------------------------------------------------
// Merge of the buffers into the sets, at the end of a pause
//------------------------------------------------------------------------

// The comparators are lambdas, not functions, so QuickSort inlines them

void G1TeraBackRefs::sort_buffer(uint b) {
  Buffer* const buf = _buffers[b];
  if (buf->length() > 1) {
    QuickSort::sort(buf->adr_at(0), (size_t) buf->length(),
                    [](uint64_t a, uint64_t b) { return a < b ? -1 : (a > b ? 1 : 0); }, false);
  }
}

// First position in sorted buffer 'buf' whose region is >= r
static int lower_bound(G1TeraBackRefs::Buffer* buf, uint r) {
  const uint64_t key = (uint64_t) r << 32;
  int lo = 0, hi = buf->length();
  while (lo < hi) {
    const int mid = lo + (hi - lo) / 2;
    if (buf->at(mid) < key) {
      lo = mid + 1;
    } else {
      hi = mid;
    }
  }
  return lo;
}

size_t G1TeraBackRefs::merge_regions(uint r0, uint r1, int* pos, GrowableArrayCHeap<uint32_t, mtGC>* cards) {
  G1CollectedHeap* const g1h = G1CollectedHeap::heap();
  size_t merged = 0;

  while (true) {
    // The next region with entries, in any buffer
    uint r = r1;
    for (uint b = 0; b < _num_buffers; b++) {
      if (pos[b] < _buffers[b]->length()) {
        r = MIN2(r, (uint) (_buffers[b]->at(pos[b]) >> 32));
      }
    }
    if (r >= r1) {
      return merged;
    }

    // Its cards, from every buffer
    cards->trunc_to(0);
    uint contributors = 0;
    for (uint b = 0; b < _num_buffers; b++) {
      Buffer* const buf = _buffers[b];
      const int start = pos[b];
      while (pos[b] < buf->length() && (uint) (buf->at(pos[b]) >> 32) == r) {
        cards->append((uint32_t) buf->at(pos[b]));
        pos[b]++;
      }
      if (pos[b] > start) {
        contributors++;
      }
    }

    // Drop the entries of a region that is no longer old: the sets are
    // only for old regions
    if (!g1h->region_at(r)->is_old()) {
      continue;
    }

    // Sorted (one buffer is sorted already) and unique
    uint32_t* const a = cards->adr_at(0);
    const size_t n = (size_t) cards->length();
    if (contributors > 1) {
      QuickSort::sort(a, n, [](uint32_t x, uint32_t y) { return x < y ? -1 : (x > y ? 1 : 0); }, false);
    }
    size_t k = 1;
    for (size_t i = 1; i < n; i++) {
      if (a[i] != a[k - 1]) {
        a[k++] = a[i];
      }
    }
    set_for(r)->add(a, (uint) k);
    merged++;
  }
}

class G1TeraBackRefSortTask : public AbstractGangTask {
  const uint _n_workers;
public:
  G1TeraBackRefSortTask(uint n_workers) :
    AbstractGangTask("H2 Back-Reference Sort"), _n_workers(n_workers) { }

  void work(uint worker_id) {
    for (uint b = worker_id; b < G1TeraBackRefs::_num_buffers; b += _n_workers) {
      G1TeraBackRefs::sort_buffer(b);
    }
  }
};

// Workers claim 64 regions at a time, so each set has one writer
// Workers claim one region at a time from the regions that have entries.
// Those are often few and next to each other (the regions the pause
// promoted into), so claiming ranges of region indices would leave most
// workers idle.
class G1TeraBackRefMergeTask : public AbstractGangTask {
  const uint* const _regions;
  const uint _num;
  volatile uint _next;
  volatile size_t _merged_regions;
public:
  G1TeraBackRefMergeTask(const uint* regions, uint num) :
    AbstractGangTask("H2 Back-Reference Merge"), _regions(regions), _num(num),
    _next(0), _merged_regions(0) { }

  size_t merged_regions() const { return _merged_regions; }

  void work(uint worker_id) {
    const uint nb = G1TeraBackRefs::_num_buffers;
    int* const pos = NEW_C_HEAP_ARRAY(int, nb, mtGC);
    GrowableArrayCHeap<uint32_t, mtGC> cards(0);

    while (true) {
      const uint i = Atomic::fetch_and_add(&_next, 1u);
      if (i >= _num) {
        break;
      }
      const uint r = _regions[i];
      for (uint b = 0; b < nb; b++) {
        pos[b] = lower_bound(G1TeraBackRefs::_buffers[b], r);
      }
      const size_t merged = G1TeraBackRefs::merge_regions(r, r + 1, pos, &cards);
      if (TeraHeapStatistics && merged > 0) {
        Atomic::add(&_merged_regions, merged);
      }
    }

    FREE_C_HEAP_ARRAY(int, pos);
  }
};

void G1TeraBackRefs::merge_buffers(WorkGang* workers) {
  assert(_valid, "only while the sets are valid");
  const Ticks start = TeraHeapStatistics ? Ticks::now() : Ticks();

  size_t total = 0;
  for (uint b = 0; b < _num_buffers; b++) {
    total += (size_t) _buffers[b]->length();
  }
  if (TeraHeapStatistics) {
    _merge_entries = total;
    _buffer_peak_bytes = 0;
    for (uint b = 0; b < _num_buffers; b++) {
      _buffer_peak_bytes += (size_t) _buffers[b]->max_length() * sizeof(uint64_t);
    }
  }

  if (total > 0) {
    update_used_h2();

    if (total < parallel_merge_min_entries) {
      for (uint b = 0; b < _num_buffers; b++) {
        sort_buffer(b);
      }
      int* const pos = NEW_C_HEAP_ARRAY(int, _num_buffers, mtGC);
      for (uint b = 0; b < _num_buffers; b++) {
        pos[b] = 0;
      }
      GrowableArrayCHeap<uint32_t, mtGC> cards(0);
      _merged_regions += merge_regions(0, _num_regions, pos, &cards);
      FREE_C_HEAP_ARRAY(int, pos);
    } else {
      const uint n_workers = workers->active_workers();
      G1TeraBackRefSortTask sort_task(n_workers);
      workers->run_task(&sort_task, n_workers);

      // The regions that have entries, in order: a k-way walk over the
      // sorted buffers that skips each region's entries by binary search
      GrowableArrayCHeap<uint, mtGC> regions(0);
      int* const pos = NEW_C_HEAP_ARRAY(int, _num_buffers, mtGC);
      for (uint b = 0; b < _num_buffers; b++) {
        pos[b] = 0;
      }
      while (true) {
        uint r = _num_regions;
        for (uint b = 0; b < _num_buffers; b++) {
          if (pos[b] < _buffers[b]->length()) {
            r = MIN2(r, (uint) (_buffers[b]->at(pos[b]) >> 32));
          }
        }
        if (r >= _num_regions) {
          break;
        }
        regions.append(r);
        for (uint b = 0; b < _num_buffers; b++) {
          if (pos[b] < _buffers[b]->length() && (uint) (_buffers[b]->at(pos[b]) >> 32) == r) {
            pos[b] = lower_bound(_buffers[b], r + 1);
          }
        }
      }
      FREE_C_HEAP_ARRAY(int, pos);

      if (regions.length() > 0) {
        G1TeraBackRefMergeTask merge_task(regions.adr_at(0), (uint) regions.length());
        workers->run_task(&merge_task, MIN2(n_workers, (uint) regions.length()));
        _merged_regions += merge_task.merged_regions();
      }
    }

    for (uint b = 0; b < _num_buffers; b++) {
      if (_buffers[b]->max_length() > max_kept_buffer_length) {
        _buffers[b]->clear_and_deallocate();
      } else {
        _buffers[b]->trunc_to(0);
      }
    }
  }

  _rebuild = false;

  if (TeraHeapStatistics) {
    _merge_ms = (Ticks::now() - start).seconds() * 1000.0;
    print_stats();
  }
}

//------------------------------------------------------------------------
// Statistics (TeraHeapStatistics)
//------------------------------------------------------------------------

void G1TeraBackRefs::reset_stats() {
  for (uint i = 0; i < _num_buffers; i++) {
    memset((WorkerStats*) &_stats[i], 0, sizeof(WorkerStats));
  }
  _merge_entries = 0;
  _merged_regions = 0;
  _merge_ms = 0.0;
  _buffer_peak_bytes = 0;
  _cset_old_regions = 0;
  _cset_set_cards = 0;
  _cset_all_regions = 0;
}

void G1TeraBackRefs::count_run_cards(uint worker_id, const uint8_t* first, size_t len) {
  WorkerStats& s = _stats[worker_id];
  for (size_t i = 0; i < len; i++) {
    const int v = first[i];
    if (PSCardTable::card_is_dirty(v)) {
      s.cards_dirty++;
    } else if (PSCardTable::card_is_newgen(v)) {
      s.cards_young++;
    } else if (PSCardTable::card_is_oldgen(v)) {
      s.cards_old++;
    }
  }
}

class G1TeraBackRefCSetClosure : public HeapRegionClosure {
public:
  size_t _old_regions;
  size_t _set_cards;
  size_t _all_regions;
  G1TeraBackRefCSetClosure() : _old_regions(0), _set_cards(0), _all_regions(0) { }

  bool do_heap_region(HeapRegion* hr) {
    if (!hr->is_old()) {
      return false;
    }
    _old_regions++;
    const G1TeraBackRefCardSet* const set = G1TeraBackRefs::set_or_null(hr->hrm_index());
    if (set != NULL) {
      switch (set->form()) {
        case G1TeraBackRefCardSet::Sparse: _set_cards += set->sparse_length(); break;
        case G1TeraBackRefCardSet::Coarse: _set_cards += set->chunk_count() << G1TeraBackRefCardSet::chunk_card_shift; break;
        case G1TeraBackRefCardSet::All:    _all_regions++; break;
      }
    }
    return false;
  }
};

void G1TeraBackRefs::note_collection_set(G1CollectionSet* cset) {
  G1TeraBackRefCSetClosure cl;
  cset->iterate(&cl);
  _cset_old_regions = cl._old_regions;
  _cset_set_cards = cl._set_cards;
  _cset_all_regions = cl._all_regions;
}

void G1TeraBackRefs::print_stats() {
  size_t rec[NumRecordKinds] = { 0, 0, 0, 0 };
  size_t dirty = 0, young = 0, old = 0;
  for (uint i = 0; i < _num_buffers; i++) {
    for (int k = 0; k < NumRecordKinds; k++) {
      rec[k] += _stats[i].recorded[k];
    }
    dirty += _stats[i].cards_dirty;
    young += _stats[i].cards_young;
    old += _stats[i].cards_old;
  }

  size_t sparse_sets = 0, sparse_cards = 0, coarse_sets = 0, coarse_chunks = 0, all_sets = 0;
  size_t set_objects = 0, sparse_bytes = 0, coarse_bytes = 0;
  for (uint r = 0; r < _num_regions; r++) {
    const G1TeraBackRefCardSet* const set = _sets[r];
    if (set == NULL) {
      continue;
    }
    set_objects++;
    sparse_bytes += (size_t) set->sparse_capacity() * sizeof(uint32_t);
    coarse_bytes += set->chunk_words() * sizeof(uint64_t);
    switch (set->form()) {
      case G1TeraBackRefCardSet::Sparse: sparse_sets++; sparse_cards += set->sparse_length(); break;
      case G1TeraBackRefCardSet::Coarse: coarse_sets++; coarse_chunks += set->chunk_count(); break;
      case G1TeraBackRefCardSet::All:    all_sets++; break;
    }
  }

  size_t scratch_bytes = 0;
  size_t buffer_bytes = 0;
  for (uint i = 0; i < _num_buffers; i++) {
    scratch_bytes += _run_caps[i];
    buffer_bytes += (size_t) _buffers[i]->max_length() * sizeof(uint64_t);
  }
  const size_t index_bytes = (size_t) _num_regions * sizeof(G1TeraBackRefCardSet*);
  const size_t sets_bytes = set_objects * sizeof(G1TeraBackRefCardSet) + sparse_bytes + coarse_bytes;
  const size_t total_bytes = index_bytes + sets_bytes + buffer_bytes + scratch_bytes;
  // During the pause the buffers were at their largest
  const size_t peak_bytes = index_bytes + sets_bytes + MAX2(buffer_bytes, _buffer_peak_bytes) + scratch_bytes;
  _max_total_bytes = MAX2(_max_total_bytes, peak_bytes);

  const char* const tag = _pause_kind == MixedPause ? "MIXED" :
                          (_pause_kind == ConcurrentStartPause ? "CONC_START" : "YOUNG");

  thlog_or_tty->print_cr("[SHRS] | GC = %s | RECORDED_DIRTY = " SIZE_FORMAT " | RECORDED_MOVED_OBJECT = " SIZE_FORMAT
                         " | RECORDED_MOVED_TARGET = " SIZE_FORMAT " | RECORDED_REBUILD = " SIZE_FORMAT
                         " | ENTRIES = " SIZE_FORMAT " | MERGED_REGIONS = " SIZE_FORMAT " | MERGE_MS = %.3f"
                         " | SPARSE_SETS = " SIZE_FORMAT " (CARDS = " SIZE_FORMAT ") | COARSE_SETS = " SIZE_FORMAT
                         " (CHUNKS = " SIZE_FORMAT ") | ALL_SETS = " SIZE_FORMAT,
                         tag, rec[DirtyCard], rec[MovedObject], rec[MovedTarget], rec[Rebuild],
                         _merge_entries, _merged_regions, _merge_ms,
                         sparse_sets, sparse_cards, coarse_sets, coarse_chunks, all_sets);
  thlog_or_tty->print_cr("[SHRS][MEM] | GC = %s | SPARSE_BYTES = " SIZE_FORMAT " | COARSE_BYTES = " SIZE_FORMAT
                         " | SET_OBJECTS = " SIZE_FORMAT " | INDEX_BYTES = " SIZE_FORMAT
                         " | BUFFER_BYTES = " SIZE_FORMAT " | BUFFER_PEAK_BYTES = " SIZE_FORMAT
                         " | SCRATCH_BYTES = " SIZE_FORMAT " | TOTAL_BYTES = " SIZE_FORMAT
                         " | PAUSE_PEAK_BYTES = " SIZE_FORMAT " | MAX_PAUSE_PEAK_BYTES = " SIZE_FORMAT,
                         tag, sparse_bytes, coarse_bytes, set_objects, index_bytes, buffer_bytes, _buffer_peak_bytes,
                         scratch_bytes, total_bytes, peak_bytes, _max_total_bytes);
  thlog_or_tty->print_cr("[SHRS][CARDS] | GC = %s | DIRTY = " SIZE_FORMAT " | YOUNG = " SIZE_FORMAT " | OLD = " SIZE_FORMAT,
                         tag, dirty, young, old);
  if (_pause_kind == MixedPause) {
    // What a scan of the sets would visit, against the old cards scanned now
    thlog_or_tty->print_cr("[SHRS][CSET] | OLD_REGIONS = " SIZE_FORMAT " | SET_CARDS = " SIZE_FORMAT
                           " | ALL_SETS = " SIZE_FORMAT " | OLD_CARDS_SCANNED = " SIZE_FORMAT,
                           _cset_old_regions, _cset_set_cards, _cset_all_regions, old);
  }
}

//------------------------------------------------------------------------
// Verification (VerifyTeraBackRefRemSet)
//------------------------------------------------------------------------

class G1TeraBackRefVerifyClosure : public BasicOopIterateClosure {
  G1CollectedHeap* const _g1h;
  size_t _slots;      // H2 slots that point into an old region
  size_t _errors;

  template <class T> void do_oop_work(T* p) {
    const oop obj = RawAccess<>::oop_load(p);
    if (obj == NULL || TeraHeap::is_in_h2(obj)) {
      return;
    }
    HeapRegion* const hr = _g1h->heap_region_containing(obj);
    if (!hr->is_old()) {
      return;
    }
    _slots++;
    const uint32_t card = G1TeraBackRefs::card_index(p);
    G1TeraBackRefCardSet* const set = G1TeraBackRefs::set_or_null(hr->hrm_index());
    if (set == NULL || !set->contains(card)) {
      if (_errors < 10) {
        thlog_or_tty->print_cr("[SHRS][VERIFY] ERROR: H2 slot " PTR_FORMAT " (card %u) -> "
                               PTR_FORMAT " in old region %u is not in its set (%s)",
                               p2i(p), card, p2i(obj), hr->hrm_index(),
                               set == NULL ? "no set" : "card missing");
      }
      _errors++;
    }
  }

public:
  G1TeraBackRefVerifyClosure() :
    _g1h(G1CollectedHeap::heap()), _slots(0), _errors(0) { }

  virtual void do_oop(oop* p)       { do_oop_work(p); }
  virtual void do_oop(narrowOop* p) { do_oop_work(p); }
  virtual ReferenceIterationMode reference_iteration_mode() { return DO_FIELDS; }

  size_t slots() const  { return _slots; }
  size_t errors() const { return _errors; }
};

void G1TeraBackRefs::verify() {
  assert(_valid, "only while the sets are valid");
  TeraHeap* const th = Universe::teraHeap();
  if (th->h2_is_empty()) {
    return;
  }

  G1TeraBackRefVerifyClosure cl;
  size_t objects = 0;

  // Every H2 object, as TeraHeap::check_if_valid_h2() walks them
  ::h2_start_iterate_regions();
  for (HeapWord* region = (HeapWord*) ::h2_get_next_region(); region != NULL;
       region = (HeapWord*) ::h2_get_next_region()) {
    HeapWord* addr = region;
    while (true) {
      const oop obj = cast_to_oop(addr);
      obj->oop_iterate(&cl);
      objects++;
      if (!th->check_if_valid_object(addr + obj->size())) {
        break;
      }
      addr += obj->size();
    }
  }

  thlog_or_tty->print_cr("[SHRS][VERIFY] | OBJECTS = " SIZE_FORMAT " | OLD_SLOTS = " SIZE_FORMAT
                         " | ERRORS = " SIZE_FORMAT, objects, cl.slots(), cl.errors());
  guarantee(cl.errors() == 0, "H2 back-reference sets miss " SIZE_FORMAT " slots", cl.errors());
}

#endif // TERA_CARDS
