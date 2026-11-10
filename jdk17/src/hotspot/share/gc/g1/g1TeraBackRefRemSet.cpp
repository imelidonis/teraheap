#include "precompiled.hpp"
#include "gc/g1/g1TeraBackRefRemSet.hpp"

#ifdef TERA_CARDS

#include "gc/g1/g1CollectedHeap.inline.hpp"
#include "gc/g1/g1CollectionSet.hpp"
#include "gc/g1/g1ConcurrentMark.inline.hpp"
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
#include "utilities/count_trailing_zeros.hpp"
#include "utilities/population_count.hpp"
#include "utilities/quickSort.hpp"
#include "utilities/ticks.hpp"

bool                     G1TeraBackRefs::_enabled     = false;
uint                     G1TeraBackRefs::_num_regions = 0;
G1TeraBackRefCardSet**   G1TeraBackRefs::_sets        = NULL;
G1TeraBackRefCardSet**   G1TeraBackRefs::_next_sets   = NULL;
uint                     G1TeraBackRefs::_num_buffers = 0;
G1TeraBackRefs::Buffer** G1TeraBackRefs::_buffers     = NULL;
char*                    G1TeraBackRefs::_h2_start    = NULL;
size_t                   G1TeraBackRefs::_used_chunks = 0;
size_t                   G1TeraBackRefs::_used_h2_regions = 0;
bool                     G1TeraBackRefs::_valid       = false;
bool                     G1TeraBackRefs::_rebuild     = false;
bool                     G1TeraBackRefs::_complete    = false;
bool                     G1TeraBackRefs::_full_gc_recording = false;
size_t                   G1TeraBackRefs::_last_root_scan_cards = 0;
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
size_t                   G1TeraBackRefs::_cset_region_sets  = 0;

// A buffer keeps its memory between pauses, up to this many entries (8MB)
static const int max_kept_buffer_length = 1 << 20;
// Below this many entries the merge runs in the VM thread
static const size_t parallel_merge_min_entries = 8192;

//------------------------------------------------------------------------
// G1TeraBackRefCardSet
//------------------------------------------------------------------------

uint G1TeraBackRefCardSet::_region_card_shift = 0;

G1TeraBackRefCardSet::G1TeraBackRefCardSet() :
  _form(Sparse),
  _cards(NULL), _len(0), _cap(0),
  _bits(NULL), _words(0), _count(0) { }

G1TeraBackRefCardSet::~G1TeraBackRefCardSet() {
  clear();
}

void G1TeraBackRefCardSet::clear() {
  if (_cards != NULL) {
    FREE_C_HEAP_ARRAY(uint32_t, _cards);
  }
  if (_bits != NULL) {
    FREE_C_HEAP_ARRAY(uint64_t, _bits);
  }
  _form = Sparse;
  _cards = NULL;
  _len = 0;
  _cap = 0;
  _bits = NULL;
  _words = 0;
  _count = 0;
}

void G1TeraBackRefCardSet::add(const uint32_t* cards, uint n) {
  if (n == 0) {
    return;
  }
  switch (_form) {
    case Sparse:  add_to_sparse(cards, n); break;
    case Coarse:  add_to_coarse(cards, n); break;
    case Regions: add_to_regions(cards, n); break;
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

void G1TeraBackRefCardSet::grow_bits(size_t index, size_t used) {
  const size_t bits = MAX2(used, index + 1);
  const size_t words = (bits + BitsPerWord - 1) / BitsPerWord;
  if (words <= _words) {
    return;
  }
  _bits = REALLOC_C_HEAP_ARRAY(uint64_t, _bits, words, mtGC);
  memset(_bits + _words, 0, (words - _words) * sizeof(uint64_t));
  _words = words;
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
  grow_bits(cards[n - 1] >> chunk_card_shift, G1TeraBackRefs::used_chunks());
  for (uint i = 0; i < n; i++) {
    set_bit(cards[i] >> chunk_card_shift);
  }

  const size_t used = MAX2(G1TeraBackRefs::used_chunks(), (size_t) 1);
  if (_count * 100 > TeraBackRefRemSetCoarsePercent * used) {
    to_regions();
  }
}

// One bit per H2 region instead of per chunk: the H2 regions of the set
// chunks
void G1TeraBackRefCardSet::to_regions() {
  assert(_form == Coarse, "must be");
  assert(_region_card_shift >= chunk_card_shift, "an H2 region is at least a chunk");

  uint64_t* const chunk_bits = _bits;
  const size_t chunk_words = _words;
  _bits = NULL;
  _words = 0;
  _count = 0;
  _form = Regions;

  const uint shift = _region_card_shift - chunk_card_shift;   // chunks per region, log2
  const size_t chunks = chunk_words * BitsPerWord;
  grow_bits(chunks == 0 ? 0 : (chunks - 1) >> shift, G1TeraBackRefs::used_h2_regions());
  for (size_t w = 0; w < chunk_words; w++) {
    uint64_t word = chunk_bits[w];
    while (word != 0) {
      const size_t chunk = w * BitsPerWord + count_trailing_zeros(word);
      set_bit(chunk >> shift);
      word &= word - 1;
    }
  }

  FREE_C_HEAP_ARRAY(uint64_t, chunk_bits);
}

void G1TeraBackRefCardSet::add_to_regions(const uint32_t* cards, uint n) {
  assert(_form == Regions, "must be");

  // The cards are sorted: the last one has the largest H2 region
  grow_bits(region_of(cards[n - 1]), G1TeraBackRefs::used_h2_regions());
  for (uint i = 0; i < n; i++) {
    set_bit(region_of(cards[i]));
  }
}

void G1TeraBackRefCardSet::copy_regions(const G1TeraBackRefCardSet* from) {
  assert(is_empty() && _bits == NULL, "only into an empty set");
  assert(from->form() == Regions, "must be");
  _form = Regions;
  if (from->_words > 0) {
    _bits = NEW_C_HEAP_ARRAY(uint64_t, from->_words, mtGC);
    memcpy(_bits, from->_bits, from->_words * sizeof(uint64_t));
  }
  _words = from->_words;
  _count = from->_count;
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
      return bit_is_set(card >> chunk_card_shift);
    case Regions:
      return bit_is_set(region_of(card));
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

  // The set form Regions keeps one bit per H2 region
  assert(is_power_of_2(H2RegionSize) && H2RegionSize >= ((size_t) 1 << 21), "checked at TeraHeap initialization");
  G1TeraBackRefCardSet::set_region_card_shift(log2i_exact(H2RegionSize) - TERA_CARD_SIZE);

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
  _used_h2_regions = 0;
  // With the target bitmap, the sets are complete from the start: H2 is
  // empty, and every slot is recorded as it appears
  _valid = TeraH2TargetBitmap;
  _rebuild = false;
  _complete = TeraH2TargetBitmap;
  _enabled = true;
}

void G1TeraBackRefs::update_used_h2() {
  const size_t used_bytes = (size_t) (Universe::teraHeap()->h2_top_addr() - _h2_start);
  const size_t chunk_bytes = (size_t) 1 << (G1TeraBackRefCardSet::chunk_card_shift + TERA_CARD_SIZE);
  _used_chunks = (used_bytes + chunk_bytes - 1) / chunk_bytes;
  _used_h2_regions = (used_bytes + H2RegionSize - 1) / H2RegionSize;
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
  if (_next_sets != NULL && _next_sets[region] != NULL) {
    delete _next_sets[region];
    _next_sets[region] = NULL;
  }
}

void G1TeraBackRefs::begin_next(const GrowableArrayCHeap<uint, mtGC>* regions_form) {
  assert_at_safepoint();
  assert(_next_sets == NULL, "a rebuild runs already");
  _next_sets = NEW_C_HEAP_ARRAY(G1TeraBackRefCardSet*, _num_regions, mtGC);
  for (uint i = 0; i < _num_regions; i++) {
    _next_sets[i] = NULL;
  }
  for (int i = 0; i < regions_form->length(); i++) {
    const uint r = regions_form->at(i);
    G1TeraBackRefCardSet* const set = new G1TeraBackRefCardSet();
    set->copy_regions(_sets[r]);
    _next_sets[r] = set;
  }
}

static void free_sets(G1TeraBackRefCardSet** sets, uint n) {
  for (uint i = 0; i < n; i++) {
    if (sets[i] != NULL) {
      delete sets[i];
    }
  }
  FREE_C_HEAP_ARRAY(G1TeraBackRefCardSet*, sets);
}

void G1TeraBackRefs::swap_next() {
  assert_at_safepoint();
  assert(_next_sets != NULL, "no rebuild");
  free_sets(_sets, _num_regions);
  _sets = _next_sets;
  _next_sets = NULL;
}

void G1TeraBackRefs::drop_next() {
  assert_at_safepoint();
  if (_next_sets != NULL) {
    free_sets(_next_sets, _num_regions);
    _next_sets = NULL;
  }
}

uint32_t G1TeraBackRefs::snapshot_all_sets(GrowableArrayCHeap<uint32_t, mtGC>* out,
                                           GrowableArrayCHeap<uint32_t, mtGC>* chunks_out,
                                           GrowableArrayCHeap<uint, mtGC>* regions_form) {
  assert_at_safepoint();
  const uint32_t top_card = card_index((HeapWord*) Universe::teraHeap()->h2_top_addr()) + 1;
  G1CollectedHeap* const g1h = G1CollectedHeap::heap();
  for (uint r = 0; r < _num_regions; r++) {
    const G1TeraBackRefCardSet* const set = _sets[r];
    if (set == NULL || !g1h->region_at(r)->is_old()) {
      continue;
    }
    switch (set->form()) {
      case G1TeraBackRefCardSet::Sparse: {
        const uint32_t* const cards = set->sparse_cards();
        for (uint k = 0; k < set->sparse_length() && cards[k] < top_card; k++) {
          out->append(cards[k]);
        }
        break;
      }
      case G1TeraBackRefCardSet::Coarse: {
        // One word at a time: most words of a large H2 are zero
        const uint64_t* const bits = set->bits();
        for (size_t w = 0; w < set->bit_words(); w++) {
          for (uint64_t word = bits[w]; word != 0; word &= word - 1) {
            chunks_out->append((uint32_t) (w * BitsPerWord + count_trailing_zeros(word)));
          }
        }
        break;
      }
      case G1TeraBackRefCardSet::Regions:
        regions_form->append(r);
        break;
    }
  }
  return top_card;
}

void G1TeraBackRefs::expand_chunks(GrowableArrayCHeap<uint32_t, mtGC>* out,
                                   GrowableArrayCHeap<uint32_t, mtGC>* chunks, uint32_t top_card) {
  // Sets of different regions often share chunks: expand each one once
  G1TeraBackRefScan::sort_unique(chunks);
  const uint32_t per_chunk = (uint32_t) 1 << G1TeraBackRefCardSet::chunk_card_shift;
  for (int i = 0; i < chunks->length(); i++) {
    const uint32_t first = chunks->at(i) << G1TeraBackRefCardSet::chunk_card_shift;
    for (uint32_t k = first; k < first + per_chunk && k < top_card; k++) {
      out->append(k);
    }
  }
  G1TeraBackRefScan::sort_unique(out);
}

size_t G1TeraBackRefs::total_entries(bool next) {
  G1TeraBackRefCardSet** const sets = next ? _next_sets : _sets;
  if (sets == NULL) {
    return 0;
  }
  size_t n = 0;
  for (uint r = 0; r < _num_regions; r++) {
    const G1TeraBackRefCardSet* const set = sets[r];
    if (set != NULL && set->form() != G1TeraBackRefCardSet::Regions) {
      n += set->form() == G1TeraBackRefCardSet::Sparse ? set->sparse_length()
                                                       : set->chunk_count() << G1TeraBackRefCardSet::chunk_card_shift;
    }
  }
  return n;
}

void G1TeraBackRefs::clear_all(bool keep_regions_form) {
  for (uint i = 0; i < _num_regions; i++) {
    if (keep_regions_form && _sets[i] != NULL && _sets[i]->form() == G1TeraBackRefCardSet::Regions) {
      continue;
    }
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
  // Target bitmap rebuild: swap in the next bitmap and sets when done
  if (G1TeraTargets::is_enabled()) {
    G1TeraTargets::begin_pause();
  }
  _pause_kind = concurrent_start ? ConcurrentStartPause : (mixed ? MixedPause : YoungPause);
  if (TeraHeapStatistics) {
    reset_stats();
  }
  if (concurrent_start) {
    // Target bitmap: the sets are complete, so the bitmap holds every old
    // object an H2 slot points to. The pause marks from it, and keeps the
    // sets
    const bool targets = G1TeraTargets::is_enabled() && _valid && _complete &&
                         !Universe::teraHeap()->h2_is_empty();
    G1TeraTargets::begin_concurrent_start(targets);
    if (targets) {
      _rebuild = false;
      return;
    }
    // Root scan: the sets are complete, so their old cards are the only
    // old cards that point into old regions. List them before emptying
    // the sets, and keep the sets of the form Regions (their regions are
    // not scanned for)
    const bool roots = TeraBackRefRootScan && _valid && _complete &&
                       !Universe::teraHeap()->h2_is_empty();
    if (roots) {
      G1TeraBackRefScan::list_roots();
    }
    // Rebuild: this pause scans every non-clean H2 card, or with the
    // root scan the listed ones and the dirty and young ones
    clear_all(roots);
    _valid = true;
    _rebuild = true;
    // With the concurrent H2 root scan, the old cards are recorded after
    // this pause
    _complete = !TeraConcurrentH2RootScan;
  } else {
    _rebuild = false;
  }
}

void G1TeraBackRefs::full_gc_pin_regions(bool* pinned, GrowableArrayCHeap<uint, mtGC>* list) {
  assert_at_safepoint();
  assert(_complete, "only while the sets hold every slot");
  update_used_h2();
  const size_t used_chunks = MAX2(_used_chunks, (size_t) 1);
  G1CollectedHeap* const g1h = G1CollectedHeap::heap();
  for (uint r = 0; r < _num_regions; r++) {
    const G1TeraBackRefCardSet* const set = _sets[r];
    if (set == NULL || !g1h->region_at(r)->is_old()) {
      continue;
    }
    if (set->form() == G1TeraBackRefCardSet::Regions ||
        (set->form() == G1TeraBackRefCardSet::Coarse &&
         set->chunk_count() * 100 > (size_t) TeraFullGCPinSetPercent * used_chunks)) {
      pinned[r] = true;
      list->append(r);
    }
  }
}

void G1TeraBackRefs::invalidate(const bool* keep) {
  assert(_enabled, "only with TeraBackRefRemSet");
  if (keep == NULL) {
    clear_all();
  } else {
    for (uint r = 0; r < _num_regions; r++) {
      if (!keep[r]) {
        clear_region(r);
      }
    }
  }
  if (G1TeraTargets::is_enabled()) {
    // Also drops a rebuild and its next sets
    G1TeraTargets::clear_all(keep);
  }
  for (uint b = 0; b < _num_buffers; b++) {
    _buffers[b]->clear_and_deallocate();
  }
  _valid = false;
  _rebuild = false;
  _complete = false;
}

void G1TeraBackRefs::begin_full_gc() {
  assert(_enabled && G1TeraTargets::is_enabled(), "only with TeraH2TargetBitmap");
  assert(!_valid, "after invalidate()");
  _full_gc_recording = true;
  if (TeraHeapStatistics) {
    reset_stats();
  }
}

void G1TeraBackRefs::record_full_gc(uint worker_id, const void* slot, oop target) {
  assert(_full_gc_recording, "only in a Full GC that records");
  assert(worker_id < _num_buffers, "worker id out of range: %u", worker_id);
  if (target == NULL || TeraHeap::is_in_h2(target)) {
    return;
  }
  const uint region = G1CollectedHeap::heap()->addr_to_region(cast_from_oop<HeapWord*>(target));
  const uint64_t entry = ((uint64_t) region << 32) | card_index(slot);
  Buffer* const buf = _buffers[worker_id];
  if (buf->is_empty() || buf->last() != entry) {
    buf->append(entry);
  }
  G1TeraTargets::set_full_gc(target);
  if (TeraHeapStatistics) {
    _stats[worker_id].recorded[Rebuild]++;
  }
}

void G1TeraBackRefs::end_full_gc(WorkGang* workers) {
  assert(_full_gc_recording, "only in a Full GC that records");
  const Ticks start = Ticks::now();
  _full_gc_recording = false;
  size_t slots = 0;
  if (TeraHeapStatistics) {
    for (uint i = 0; i < _num_buffers; i++) {
      slots += _stats[i].recorded[Rebuild];
    }
    reset_stats();
  }
  _valid = true;
  _complete = true;
  _rebuild = false;
  _pause_kind = FullPause;
  merge_buffers(workers);
  if (TeraHeapStatistics) {
    thlog_or_tty->print_cr("[SHRS][TARGETS] | GC = FULL | SLOTS = " SIZE_FORMAT " | ENTRIES = " SIZE_FORMAT
                           " | MERGED_REGIONS = " SIZE_FORMAT " | SET_ENTRIES = " SIZE_FORMAT
                           " | MERGE_MS = %.3f", slots, _merge_entries, _merged_regions,
                           total_entries(false), (Ticks::now() - start).seconds() * 1000.0);
  }
  if (VerifyTeraBackRefRemSet) {
    verify();
  }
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
    // Target bitmap rebuild: the next sets get what the pauses record
    if (_next_sets != NULL) {
      if (_next_sets[r] == NULL) {
        _next_sets[r] = new G1TeraBackRefCardSet();
      }
      _next_sets[r]->add(a, (uint) k);
    }
    merged++;
  }
}

size_t G1TeraBackRefs::set_card_count(uint region, size_t all_cards) {
  const G1TeraBackRefCardSet* const set = set_or_null(region);
  if (set == NULL) {
    return 0;
  }
  switch (set->form()) {
    case G1TeraBackRefCardSet::Sparse: return set->sparse_length();
    case G1TeraBackRefCardSet::Coarse: return set->chunk_count() << G1TeraBackRefCardSet::chunk_card_shift;
    default: {
      // The old cards of its H2 regions: their share of every old card
      const size_t used = MAX2(_used_h2_regions, (size_t) 1);
      return (size_t) ((double) all_cards * MIN2(set->region_count(), used) / used);
    }
  }
}

bool G1TeraBackRefs::has_regions_form(uint region) {
  const G1TeraBackRefCardSet* const set = set_or_null(region);
  return set != NULL && set->form() == G1TeraBackRefCardSet::Regions;
}

bool G1TeraBackRefs::add_concurrent(uint region, uint32_t* a, size_t n, bool next) {
  assert(_valid, "only while the sets are valid");
  assert(!next || _next_sets != NULL, "no rebuild");
  assert(region < _num_regions, "region out of range: %u", region);
  // The sets are only for old regions
  if (n == 0 || !G1CollectedHeap::heap()->region_at(region)->is_old()) {
    return false;
  }
  size_t k = 1;
  for (size_t i = 1; i < n; i++) {
    if (a[i] != a[k - 1]) {
      a[k++] = a[i];
    }
  }
  if (next) {
    if (_next_sets[region] == NULL) {
      _next_sets[region] = new G1TeraBackRefCardSet();
    }
    _next_sets[region]->add(a, (uint) k);
  } else {
    set_for(region)->add(a, (uint) k);
  }
  return true;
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
  _cset_region_sets = 0;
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
  size_t _region_sets;
  G1TeraBackRefCSetClosure() : _old_regions(0), _set_cards(0), _region_sets(0) { }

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
        case G1TeraBackRefCardSet::Regions: _region_sets++; break;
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
  _cset_region_sets = cl._region_sets;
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

  size_t sparse_sets = 0, sparse_cards = 0, coarse_sets = 0, coarse_chunks = 0, region_sets = 0, h2_regions = 0;
  size_t set_objects = 0, sparse_bytes = 0, coarse_bytes = 0, region_bytes = 0;
  // The next sets of a target bitmap rebuild
  size_t next_bytes = 0;
  if (_next_sets != NULL) {
    next_bytes = (size_t) _num_regions * sizeof(G1TeraBackRefCardSet*);
    for (uint r = 0; r < _num_regions; r++) {
      const G1TeraBackRefCardSet* const set = _next_sets[r];
      if (set != NULL) {
        next_bytes += sizeof(G1TeraBackRefCardSet) + (size_t) set->sparse_capacity() * sizeof(uint32_t) +
                      set->bit_words() * sizeof(uint64_t);
      }
    }
  }
  for (uint r = 0; r < _num_regions; r++) {
    const G1TeraBackRefCardSet* const set = _sets[r];
    if (set == NULL) {
      continue;
    }
    set_objects++;
    sparse_bytes += (size_t) set->sparse_capacity() * sizeof(uint32_t);
    switch (set->form()) {
      case G1TeraBackRefCardSet::Sparse:
        sparse_sets++; sparse_cards += set->sparse_length();
        break;
      case G1TeraBackRefCardSet::Coarse:
        coarse_sets++; coarse_chunks += set->chunk_count();
        coarse_bytes += set->bit_words() * sizeof(uint64_t);
        break;
      case G1TeraBackRefCardSet::Regions:
        region_sets++; h2_regions += set->region_count();
        region_bytes += set->bit_words() * sizeof(uint64_t);
        break;
    }
  }

  size_t scratch_bytes = 0;
  size_t buffer_bytes = 0;
  for (uint i = 0; i < _num_buffers; i++) {
    scratch_bytes += _run_caps[i];
    buffer_bytes += (size_t) _buffers[i]->max_length() * sizeof(uint64_t);
  }
  const size_t index_bytes = (size_t) _num_regions * sizeof(G1TeraBackRefCardSet*);
  const size_t sets_bytes = set_objects * sizeof(G1TeraBackRefCardSet) + sparse_bytes + coarse_bytes + region_bytes;
  const size_t bitmap_bytes = G1TeraTargets::is_enabled() ? G1TeraTargets::bitmap_bytes() : 0;
  const size_t total_bytes = index_bytes + sets_bytes + buffer_bytes + scratch_bytes + next_bytes + bitmap_bytes;
  // During the pause the buffers were at their largest
  const size_t peak_bytes = index_bytes + sets_bytes + MAX2(buffer_bytes, _buffer_peak_bytes) + scratch_bytes +
                            next_bytes + bitmap_bytes;
  _max_total_bytes = MAX2(_max_total_bytes, peak_bytes);

  const char* const tag = _pause_kind == MixedPause ? "MIXED" :
                          (_pause_kind == ConcurrentStartPause ? "CONC_START" :
                          (_pause_kind == FullPause ? "FULL" : "YOUNG"));

  thlog_or_tty->print_cr("[SHRS] | GC = %s | RECORDED_DIRTY = " SIZE_FORMAT " | RECORDED_MOVED_OBJECT = " SIZE_FORMAT
                         " | RECORDED_MOVED_TARGET = " SIZE_FORMAT " | RECORDED_REBUILD = " SIZE_FORMAT
                         " | ENTRIES = " SIZE_FORMAT " | MERGED_REGIONS = " SIZE_FORMAT " | MERGE_MS = %.3f"
                         " | SPARSE_SETS = " SIZE_FORMAT " (CARDS = " SIZE_FORMAT ") | COARSE_SETS = " SIZE_FORMAT
                         " (CHUNKS = " SIZE_FORMAT ") | REGION_SETS = " SIZE_FORMAT " (H2_REGION_BITS = " SIZE_FORMAT
                         ") | USED_H2_REGIONS = " SIZE_FORMAT,
                         tag, rec[DirtyCard], rec[MovedObject], rec[MovedTarget], rec[Rebuild],
                         _merge_entries, _merged_regions, _merge_ms,
                         sparse_sets, sparse_cards, coarse_sets, coarse_chunks, region_sets, h2_regions,
                         _used_h2_regions);
  thlog_or_tty->print_cr("[SHRS][MEM] | GC = %s | SPARSE_BYTES = " SIZE_FORMAT " | COARSE_BYTES = " SIZE_FORMAT
                         " | REGION_BYTES = " SIZE_FORMAT " | SET_OBJECTS = " SIZE_FORMAT " | INDEX_BYTES = " SIZE_FORMAT
                         " | BUFFER_BYTES = " SIZE_FORMAT " | BUFFER_PEAK_BYTES = " SIZE_FORMAT
                         " | SCRATCH_BYTES = " SIZE_FORMAT " | NEXT_SET_BYTES = " SIZE_FORMAT
                         " | TARGET_BITMAP_BYTES = " SIZE_FORMAT " | TOTAL_BYTES = " SIZE_FORMAT
                         " | PAUSE_PEAK_BYTES = " SIZE_FORMAT " | MAX_PAUSE_PEAK_BYTES = " SIZE_FORMAT,
                         tag, sparse_bytes, coarse_bytes, region_bytes, set_objects, index_bytes, buffer_bytes, _buffer_peak_bytes,
                         scratch_bytes, next_bytes, bitmap_bytes, total_bytes, peak_bytes, _max_total_bytes);
  thlog_or_tty->print_cr("[SHRS][CARDS] | GC = %s | DIRTY = " SIZE_FORMAT " | YOUNG = " SIZE_FORMAT " | OLD = " SIZE_FORMAT,
                         tag, dirty, young, old);
  if (_pause_kind == MixedPause) {
    // What a scan of the sets would visit, against the old cards scanned now
    thlog_or_tty->print_cr("[SHRS][CSET] | OLD_REGIONS = " SIZE_FORMAT " | SET_CARDS = " SIZE_FORMAT
                           " | REGION_SETS = " SIZE_FORMAT " | MASK_H2_REGIONS = " SIZE_FORMAT
                           " | OLD_CARDS_SCANNED = " SIZE_FORMAT,
                           _cset_old_regions, _cset_set_cards, _cset_region_sets,
                           G1TeraBackRefScan::mask_regions(), old);
  }
}

//------------------------------------------------------------------------
// Mixed GCs: scan the old cards of the collection set's sets
// (TeraBackRefRemSetScan)
//------------------------------------------------------------------------

bool                          G1TeraBackRefScan::_active         = false;
G1TeraBackRefScan::CardList*  G1TeraBackRefScan::_todo           = NULL;
G1TeraBackRefScan::CardList*  G1TeraBackRefScan::_done           = NULL;
volatile int                  G1TeraBackRefScan::_next           = 0;
HeapWord*                     G1TeraBackRefScan::_h2_top         = NULL;
uint                          G1TeraBackRefScan::_cset_listed    = 0;
size_t                        G1TeraBackRefScan::_listed_entries = 0;
const char*                   G1TeraBackRefScan::_mode           = "OFF";
size_t                        G1TeraBackRefScan::_initial_cards  = 0;
size_t                        G1TeraBackRefScan::_optional_cards = 0;
double                        G1TeraBackRefScan::_list_ms        = 0.0;
bool                          G1TeraBackRefScan::_roots          = false;
G1TeraBackRefScan::CardList*  G1TeraBackRefScan::_conc_roots     = NULL;
GrowableArrayCHeap<uint, mtGC>* G1TeraBackRefScan::_all_regions  = NULL;
size_t                        G1TeraBackRefScan::_all_marked_objects = 0;
size_t                        G1TeraBackRefScan::_all_marked_bytes   = 0;
double                        G1TeraBackRefScan::_all_mark_ms        = 0.0;
uint64_t*                     G1TeraBackRefScan::_mask           = NULL;
size_t                        G1TeraBackRefScan::_mask_words     = 0;
size_t                        G1TeraBackRefScan::_mask_regions   = 0;
size_t                        G1TeraBackRefScan::_mask_sets      = 0;

static HeapWord* card_addr(uint32_t card) {
  return (HeapWord*) (Universe::teraHeap()->h2_start_addr() + ((size_t) card << TERA_CARD_SIZE));
}

// The set scan: a listed card that is not clean
static bool card_is_listed_and_unclean(PSCardTable* ct, uint32_t card) {
  return !PSCardTable::card_is_clean(*ct->byte_for(card_addr(card)));
}

static bool card_is_old(PSCardTable* ct, uint32_t card) {
  return PSCardTable::card_is_oldgen(*ct->byte_for(card_addr(card)));
}

static bool sorted_contains(const GrowableArrayCHeap<uint32_t, mtGC>* list, uint32_t card) {
  int lo = 0, hi = list->length();
  while (lo < hi) {
    const int mid = lo + (hi - lo) / 2;
    if (list->at(mid) < card) {
      lo = mid + 1;
    } else {
      hi = mid;
    }
  }
  return lo < list->length() && list->at(lo) == card;
}

// Adds the H2 regions of the sets of the form Regions of the old regions
// it visits to the mask (G1TeraBackRefScan::build_mask())
class G1TeraBackRefMaskClosure : public HeapRegionClosure {
public:
  bool do_heap_region(HeapRegion* hr) {
    if (hr->is_old()) {
      const G1TeraBackRefCardSet* const set = G1TeraBackRefs::set_or_null(hr->hrm_index());
      if (set != NULL && set->form() == G1TeraBackRefCardSet::Regions) {
        G1TeraBackRefScan::add_to_mask(set);
      }
    }
    return false;
  }
};

// Adds the old cards of the sets of the old regions it visits, from
// entry 'from' on, to 'out': the collection set's (mixed GC), or every
// region's (root scan). A card in an H2 region of the mask is left out:
// the walk scans it. A set of the form Regions adds no card: with 'all'
// (root scan), its region is added to 'all'; in a mixed GC, its H2 regions
// are in the mask
class G1TeraBackRefListClosure : public HeapRegionClosure {
  const uint _from;
  uint _index;
  PSCardTable* const _ct;
  const uint32_t _top_card;     // cards at or above it hold no object yet
  const GrowableArrayCHeap<uint32_t, mtGC>* const _done;
  GrowableArrayCHeap<uint32_t, mtGC>* const _out;
  GrowableArrayCHeap<uint, mtGC>* const _all;
  const bool* const _skip;      // regions not to list (Full GC), or NULL
  size_t _entries;              // summed set sizes, as set_card_count counts them

  void add(uint32_t card) {
    if (card < _top_card && !G1TeraBackRefScan::mask_contains(card) &&
        card_is_old(_ct, card) && !sorted_contains(_done, card)) {
      _out->append(card);
    }
  }

public:
  G1TeraBackRefListClosure(uint from, PSCardTable* ct, uint32_t top_card,
                           const GrowableArrayCHeap<uint32_t, mtGC>* done,
                           GrowableArrayCHeap<uint32_t, mtGC>* out,
                           GrowableArrayCHeap<uint, mtGC>* all = NULL,
                           const bool* skip = NULL) :
    _from(from), _index(0), _ct(ct), _top_card(top_card), _done(done), _out(out), _all(all),
    _skip(skip), _entries(0) { }

  uint count() const { return _index; }
  size_t entries() const { return _entries; }

  bool do_heap_region(HeapRegion* hr) {
    const uint i = _index++;
    if (i < _from || !hr->is_old() || (_skip != NULL && _skip[hr->hrm_index()])) {
      return false;
    }
    const G1TeraBackRefCardSet* const set = G1TeraBackRefs::set_or_null(hr->hrm_index());
    if (set == NULL) {
      return false;
    }
    switch (set->form()) {
      case G1TeraBackRefCardSet::Sparse: {
        _entries += set->sparse_length();
        const uint32_t* const cards = set->sparse_cards();
        for (uint k = 0; k < set->sparse_length(); k++) {
          add(cards[k]);
        }
        break;
      }
      case G1TeraBackRefCardSet::Coarse: {
        _entries += set->chunk_count() << G1TeraBackRefCardSet::chunk_card_shift;
        const size_t chunks = set->bit_words() * BitsPerWord;
        for (size_t c = 0; c < chunks; c++) {
          if (set->chunk_is_set(c)) {
            const uint32_t first = (uint32_t) (c << G1TeraBackRefCardSet::chunk_card_shift);
            for (uint32_t k = 0; k < ((uint32_t) 1 << G1TeraBackRefCardSet::chunk_card_shift); k++) {
              add(first + k);
            }
          }
        }
        break;
      }
      case G1TeraBackRefCardSet::Regions:
        if (_all != NULL) {
          _all->append(hr->hrm_index());
        } else {
          assert(G1TeraBackRefScan::mask_regions() > 0, "its H2 regions are in the mask");
        }
        break;
    }
    return false;
  }
};

void G1TeraBackRefScan::add_to_mask(const G1TeraBackRefCardSet* set) {
  assert(set->form() == G1TeraBackRefCardSet::Regions, "must be");
  const size_t words = set->bit_words();
  if (words > _mask_words) {
    _mask = REALLOC_C_HEAP_ARRAY(uint64_t, _mask, words, mtGC);
    memset(_mask + _mask_words, 0, (words - _mask_words) * sizeof(uint64_t));
    _mask_words = words;
  }
  const uint64_t* const bits = set->bits();
  for (size_t w = 0; w < words; w++) {
    _mask[w] |= bits[w];
  }
  _mask_sets++;
}

void G1TeraBackRefScan::build_mask(G1CollectionSet* cset) {
  assert(_mask_sets == 0 && _mask_regions == 0, "cleared at the end of the last pause");
  G1TeraBackRefMaskClosure cl;
  cset->iterate(&cl);
  cset->iterate_optional(&cl);
  size_t n = 0;
  for (size_t w = 0; w < _mask_words; w++) {
    n += population_count(_mask[w]);
  }
  _mask_regions = n;
}

void G1TeraBackRefScan::clear_mask() {
  if (_mask_sets > 0) {
    memset(_mask, 0, _mask_words * sizeof(uint64_t));
  }
  _mask_sets = 0;
  _mask_regions = 0;
}

bool G1TeraBackRefScan::mask_covers(const void* from, const void* to) {
  assert(_mask_regions > 0, "only with a mask");
  const size_t r0 = G1TeraBackRefCardSet::region_of(G1TeraBackRefs::card_index(from));
  const size_t r1 = G1TeraBackRefCardSet::region_of(G1TeraBackRefs::card_index((const char*) to - 1));
  for (size_t r = r0; r <= r1 && r / BitsPerWord < _mask_words; r++) {
    if (((_mask[r / BitsPerWord] >> (r % BitsPerWord)) & 1) != 0) {
      return true;
    }
  }
  return false;
}

void G1TeraBackRefScan::list_cards(G1CollectionSet* cset) {
  const Ticks start = TeraHeapStatistics ? Ticks::now() : Ticks();
  if (_todo == NULL) {
    _todo = new CardList(0);
    _done = new CardList(0);
  }
  _todo->trunc_to(0);

  const uint32_t top_card = G1TeraBackRefs::card_index(_h2_top) + 1;
  G1TeraBackRefListClosure cl(_cset_listed, G1CollectedHeap::heap()->th_card_table(), top_card, _done, _todo);
  cset->iterate(&cl);
  _cset_listed = cl.count();
  _listed_entries = cl.entries();

  // Sorted and unique: a card in several sets is scanned once
  sort_unique(_todo);
  _next = 0;

  if (TeraHeapStatistics) {
    _list_ms += (Ticks::now() - start).seconds() * 1000.0;
  }
}

void G1TeraBackRefScan::sort_unique(CardList* list) {
  if (list->length() > 1) {
    QuickSort::sort(list->adr_at(0), (size_t) list->length(),
                    [](uint32_t x, uint32_t y) { return x < y ? -1 : (x > y ? 1 : 0); }, false);
    uint32_t* const a = list->adr_at(0);
    int k = 1;
    for (int i = 1; i < list->length(); i++) {
      if (a[i] != a[k - 1]) {
        a[k++] = a[i];
      }
    }
    list->trunc_to(k);
  }
}

void G1TeraBackRefScan::list_roots() {
  assert(G1TeraBackRefs::is_complete(), "only when the sets hold every slot");
  const Ticks start = TeraHeapStatistics ? Ticks::now() : Ticks();
  if (_todo == NULL) {
    _todo = new CardList(0);
    _done = new CardList(0);
  }
  if (_all_regions == NULL) {
    _all_regions = new GrowableArrayCHeap<uint, mtGC>(0);
  }
  _done->trunc_to(0);
  _all_regions->trunc_to(0);
  release_concurrent_roots();

  // For this pause, or for the concurrent H2 root scan
  CardList* const out = TeraConcurrentH2RootScan ? (_conc_roots = new CardList(0)) : _todo;
  out->trunc_to(0);

  // The H2 top now, before this pause moves objects to H2 (the same top
  // the card walk uses)
  _h2_top = (HeapWord*) Universe::teraHeap()->h2_top_addr();
  const uint32_t top_card = G1TeraBackRefs::card_index(_h2_top) + 1;
  G1TeraBackRefListClosure cl(0, G1CollectedHeap::heap()->th_card_table(), top_card, _done, out, _all_regions);
  G1CollectedHeap::heap()->heap_region_iterate(&cl);
  _listed_entries = cl.entries();
  sort_unique(out);
  _next = 0;
  _roots = true;
  _all_marked_objects = 0;
  _all_marked_bytes = 0;
  _all_mark_ms = 0.0;

  if (TeraHeapStatistics) {
    _list_ms = (Ticks::now() - start).seconds() * 1000.0;
  }
}

void G1TeraBackRefScan::list_full_gc(const bool* pinned) {
  assert_at_safepoint();
  assert(G1TeraBackRefs::is_complete(), "only when the sets hold every slot");
  const Ticks start = TeraHeapStatistics ? Ticks::now() : Ticks();
  if (_todo == NULL) {
    _todo = new CardList(0);
    _done = new CardList(0);
  }
  if (_all_regions == NULL) {
    _all_regions = new GrowableArrayCHeap<uint, mtGC>(0);
  }
  _todo->trunc_to(0);
  _done->trunc_to(0);
  _all_regions->trunc_to(0);

  // Only the cards that are old now: a dirty or young card is scanned by
  // the card walk, which runs first, so no card is scanned twice
  _h2_top = (HeapWord*) Universe::teraHeap()->h2_top_addr();
  const uint32_t top_card = G1TeraBackRefs::card_index(_h2_top) + 1;
  G1TeraBackRefListClosure cl(0, G1CollectedHeap::heap()->th_card_table(), top_card, _done, _todo,
                              _all_regions, pinned);
  G1CollectedHeap::heap()->heap_region_iterate(&cl);
  // Every set of the form Regions is pinned
  assert(_all_regions->is_empty(), "a set of the form Regions was not pinned");
  _listed_entries = cl.entries();
  sort_unique(_todo);
  _next = 0;
  _cset_listed = 0;
  _initial_cards = (size_t) _todo->length();
  _optional_cards = 0;
  _mode = "FULL";
  _active = true;

  if (TeraHeapStatistics) {
    _list_ms = (Ticks::now() - start).seconds() * 1000.0;
  }
}

void G1TeraBackRefScan::release_concurrent_roots() {
  if (_conc_roots != NULL) {
    delete _conc_roots;
    _conc_roots = NULL;
  }
}

void G1TeraBackRefScan::mark_all_form_regions() {
  assert(_roots, "only after list_roots()");
  if (_all_regions->is_empty()) {
    return;
  }
  const Ticks start = TeraHeapStatistics ? Ticks::now() : Ticks();
  G1CollectedHeap* const g1h = G1CollectedHeap::heap();
  G1ConcurrentMark* const cm = g1h->concurrent_mark();
  for (int i = 0; i < _all_regions->length(); i++) {
    HeapRegion* const hr = g1h->region_at(_all_regions->at(i));
    if (!hr->is_old()) {
      continue;
    }
    // Objects G1 keeps up to date: not dead by the last marking. A dead
    // object may point to memory that was freed since, so it is skipped
    HeapWord* addr = hr->bottom();
    HeapWord* const limit = hr->next_top_at_mark_start();
    while (addr < limit) {
      const size_t size = hr->block_size(addr);
      if (hr->block_is_obj(addr)) {
        const oop obj = cast_to_oop(addr);
        if (!g1h->is_obj_dead(obj, hr) && cm->mark_in_next_bitmap(0, hr, obj)) {
          _all_marked_objects++;
          _all_marked_bytes += size * HeapWordSize;
        }
      }
      addr += size;
    }
  }
  if (TeraHeapStatistics) {
    _all_mark_ms = (Ticks::now() - start).seconds() * 1000.0;
  }
}

void G1TeraBackRefScan::print_roots_stats() {
  thlog_or_tty->print_cr("[SHRS][ROOTS] | MODE = %s | LISTED_CARDS = %d | SET_ENTRIES = " SIZE_FORMAT
                         " | ALL_REGIONS = %d | ALL_MARKED_OBJECTS = " SIZE_FORMAT
                         " | ALL_MARKED_BYTES = " SIZE_FORMAT " | LIST_MS = %.3f | MARK_MS = %.3f",
                         TeraConcurrentH2RootScan ? "CONCURRENT" : "PAUSE",
                         TeraConcurrentH2RootScan ? (_conc_roots != NULL ? _conc_roots->length() : 0) : _todo->length(),
                         _listed_entries, _all_regions->length(), _all_marked_objects,
                         _all_marked_bytes, _list_ms, _all_mark_ms);
}

void G1TeraBackRefScan::begin_pause(G1CollectionSet* cset, bool mixed, bool concurrent_start) {
  _active = false;
  _mode = "OFF";
  _initial_cards = 0;
  _optional_cards = 0;
  if (concurrent_start) {
    // Root scan: this pause scans the listed cards after the walk, as a
    // mixed GC scans its sets. With TeraConcurrentH2RootScan, the
    // concurrent H2 root scan does
    if (_roots && !TeraConcurrentH2RootScan) {
      _initial_cards = (size_t) _todo->length();
      _cset_listed = 0;
      _next = 0;
      _mode = "ROOTS";
      _active = true;
    }
    return;
  }
  _listed_entries = 0;
  _list_ms = 0.0;
  if (!TeraBackRefRemSetScan || !mixed) {
    return;
  }
  if (!G1TeraBackRefs::is_recording()) {
    _mode = "FALLBACK_NOT_VALID";
    return;
  }
  if (!G1TeraBackRefs::is_complete()) {
    // The concurrent H2 root scan did not finish: no mixed GC is expected
    _mode = "FALLBACK_INCOMPLETE";
    return;
  }
  if (Universe::teraHeap()->h2_is_empty()) {
    _mode = "H2_EMPTY";
    return;
  }

  // The H2 regions of the sets of the form Regions in the collection set,
  // or among the optional regions: the walk scans their old cards
  build_mask(cset);

  // The H2 top now, before this pause moves objects to H2 (the same top
  // the card walk uses)
  _h2_top = (HeapWord*) Universe::teraHeap()->h2_top_addr();
  _cset_listed = 0;
  if (_done != NULL) {
    _done->trunc_to(0);
  }
  list_cards(cset);
  _initial_cards = (size_t) _todo->length();
  _mode = _mask_regions > 0 ? "SETS_AND_H2_REGIONS" : "SETS";
  _active = true;
}

bool G1TeraBackRefScan::was_listed(uint32_t card) {
  return _todo != NULL && (sorted_contains(_todo, card) || sorted_contains(_done, card));
}

bool G1TeraBackRefScan::prepare_increment(G1CollectionSet* cset) {
  assert(_active, "only when the pause scans the sets");
  // The cards scanned so far are not scanned again
  for (int i = 0; i < _todo->length(); i++) {
    _done->append(_todo->at(i));
  }
  if (_done->length() > 1) {
    QuickSort::sort(_done->adr_at(0), (size_t) _done->length(),
                    [](uint32_t x, uint32_t y) { return x < y ? -1 : (x > y ? 1 : 0); }, false);
  }
  list_cards(cset);
  _optional_cards += (size_t) _todo->length();
  return _todo->length() > 0;
}

size_t G1TeraBackRefScan::scan(H2ToH1Closure* cl, uint worker_id) {
  assert(_active, "only when the pause scans the sets");
  PSCardTable* const ct = G1CollectedHeap::heap()->th_card_table();
  TeraHeap* const th = Universe::teraHeap();
  const uint32_t stripe = (uint32_t) th->h2_stripe_cards();
  const int len = _todo->length();
  const uint32_t* const cards = len > 0 ? _todo->adr_at(0) : NULL;
  size_t scanned = 0, skipped = 0;

  while (true) {
    const int i0 = Atomic::fetch_and_add(&_next, cards_per_claim);
    if (i0 >= len) {
      break;
    }
    const int i1 = MIN2(i0 + cards_per_claim, len);

    int i = i0;
    while (i < i1) {
      // A clean card holds no back reference any more (the walk scanned
      // it as part of an object that covers it): skip it. A card that is
      // young now is scanned: another worker may have tagged it young while
      // scanning an object that reaches into it, and only that object is
      // known to be scanned. A slot scanned twice is handled (Full GC:
      // h2_sort_adjust_slots(); evacuation: the slot is updated once)
      if (!card_is_listed_and_unclean(ct, cards[i])) {
        skipped++;
        i++;
        continue;
      }
      // A run of cards next to each other, not clean, in one H2 region
      int j = i + 1;
      while (j < i1 && cards[j] == cards[j - 1] + 1 && cards[j] % stripe != 0 && card_is_listed_and_unclean(ct, cards[j])) {
        j++;
      }
      HeapWord* const run_start = card_addr(cards[i]);
      if (th->check_if_valid_object(run_start)) {
        CardTable::CardValue* const first = ct->byte_for(run_start);
        ct->h2_scan_card_range(cl, first, first + (j - i), NULL, NULL, (oop*) _h2_top);
      }
      scanned += (size_t) (j - i);
      i = j;
    }
  }

  if (TeraHeapStatistics) {
    G1TeraBackRefs::_stats[worker_id].set_cards_scanned += scanned;
    G1TeraBackRefs::_stats[worker_id].set_cards_skipped += skipped;
  }
  return scanned;
}

void G1TeraBackRefScan::end_pause() {
  if (TeraHeapStatistics && _roots) {
    print_roots_stats();
  }
  if (TeraHeapStatistics && strcmp(_mode, "OFF") != 0) {
    size_t scanned = 0, skipped = 0, groups = 0;
    for (uint i = 0; i < G1TeraBackRefs::_num_buffers; i++) {
      scanned += G1TeraBackRefs::_stats[i].set_cards_scanned;
      skipped += G1TeraBackRefs::_stats[i].set_cards_skipped;
      groups += G1TeraBackRefs::_stats[i].set_groups_skipped;
    }
    thlog_or_tty->print_cr("[SHRS][SCAN] | MODE = %s | LISTED_CARDS = " SIZE_FORMAT " | OPTIONAL_CARDS = " SIZE_FORMAT
                           " | SCANNED = " SIZE_FORMAT " | SKIPPED = " SIZE_FORMAT " | GROUPS_SKIPPED = " SIZE_FORMAT
                           " | REGION_SETS = " SIZE_FORMAT " | MASK_H2_REGIONS = " SIZE_FORMAT " OF " SIZE_FORMAT
                           " | LIST_MS = %.3f",
                           _mode, _initial_cards, _optional_cards, scanned, skipped, groups,
                           _mask_sets, _mask_regions, G1TeraBackRefs::used_h2_regions(), _list_ms);
  }
  clear_mask();
  if (_todo != NULL) {
    // Keep the memory of small lists between pauses
    if (_todo->max_length() > (1 << 16)) {
      _todo->clear_and_deallocate();
      _done->clear_and_deallocate();
    } else {
      _todo->trunc_to(0);
      _done->trunc_to(0);
    }
  }
  _active = false;
  _mode = "OFF";
  _roots = false;
  _listed_entries = 0;
  _list_ms = 0.0;
}

//------------------------------------------------------------------------
// Verification (VerifyTeraBackRefRemSet)
//------------------------------------------------------------------------

class G1TeraBackRefVerifyClosure : public BasicOopIterateClosure {
  G1CollectedHeap* const _g1h;
  size_t _slots;      // H2 slots that point into an old region
  size_t _errors;
  oop _holder;        // the H2 object being checked

  template <class T> void do_oop_work(T* p) {
    const oop obj = RawAccess<>::oop_load(p);
    if (obj == NULL || TeraHeap::is_in_h2(obj)) {
      return;
    }
    HeapRegion* const hr = _g1h->heap_region_containing(obj);
    // A slot into a freed region was not updated when its object moved
    if (hr->is_free()) {
      if (_errors < 10) {
        const int cv = *_g1h->th_card_table()->byte_for(p);
        thlog_or_tty->print_cr("[SHRS][VERIFY] ERROR: H2 slot " PTR_FORMAT " (card %u, state %d, %s by this pause's set scan) -> "
                               PTR_FORMAT " in free region %u: stale reference",
                               p2i(p), G1TeraBackRefs::card_index(p), cv,
                               G1TeraBackRefScan::was_listed(G1TeraBackRefs::card_index(p)) ? "listed" : "not listed",
                               p2i(obj), hr->hrm_index());
      }
      _errors++;
      return;
    }
    if (!hr->is_old()) {
      return;
    }
    _slots++;
    // Target bitmap: the bit of the object's chunk
    if (G1TeraTargets::is_enabled() && !G1TeraTargets::is_set(cast_from_oop<HeapWord*>(obj))) {
      if (_errors < 10) {
        thlog_or_tty->print_cr("[SHRS][VERIFY] ERROR: H2 slot " PTR_FORMAT " -> " PTR_FORMAT
                               " in old region %u: the target bit is not set",
                               p2i(p), p2i(obj), hr->hrm_index());
      }
      _errors++;
    }
    const uint32_t card = G1TeraBackRefs::card_index(p);
    G1TeraBackRefCardSet* const set = G1TeraBackRefs::set_or_null(hr->hrm_index());
    if (set == NULL || !set->contains(card)) {
      if (_errors < 10) {
        const int cv = *_g1h->th_card_table()->byte_for(p);
        thlog_or_tty->print_cr("[SHRS][VERIFY] ERROR: H2 slot " PTR_FORMAT " (card %u, %s) -> "
                               PTR_FORMAT " in old region %u is not in its set (%s)",
                               p2i(p), card,
                               PSCardTable::card_is_clean(cv) ? "clean" : PSCardTable::card_is_dirty(cv) ? "dirty" :
                               PSCardTable::card_is_newgen(cv) ? "young" : PSCardTable::card_is_oldgen(cv) ? "old" : "other",
                               p2i(obj), hr->hrm_index(),
                               set == NULL ? "no set" : "card missing");
        if (_errors < 3) {
          const int hv = *_g1h->th_card_table()->byte_for(cast_from_oop<HeapWord*>(_holder));
          thlog_or_tty->print_cr("[SHRS][VERIFY]   in H2 object " PTR_FORMAT " (%s, " SIZE_FORMAT " words, header card %u state %d)"
                                 ", target mark " PTR_FORMAT ", target region top " PTR_FORMAT,
                                 p2i(_holder), _holder->klass()->external_name(), (size_t) _holder->size(),
                                 G1TeraBackRefs::card_index(cast_from_oop<HeapWord*>(_holder)), hv,
                                 obj->mark().value(), p2i(hr->top()));
        }
      }
      _errors++;
    }
  }

public:
  G1TeraBackRefVerifyClosure() :
    _g1h(G1CollectedHeap::heap()), _slots(0), _errors(0), _holder(NULL) { }

  void set_holder(oop o) { _holder = o; }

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
      cl.set_holder(obj);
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
