#ifndef SHARE_GC_G1_G1TERABACKREFREMSET_HPP
#define SHARE_GC_G1_G1TERABACKREFREMSET_HPP

#include "memory/allocation.hpp"
#include "memory/padded.hpp"
#include "memory/sharedDefines.h"
#include "gc/g1/g1TeraTargets.hpp"
#include "runtime/globals.hpp"
#include "utilities/debug.hpp"
#include "utilities/globalDefinitions.hpp"
#include "utilities/growableArray.hpp"

class G1CollectionSet;
class H2ToH1Closure;
class WorkGang;

#ifdef TERA_CARDS

// H2 back-reference sets: for each G1 old region, the H2 cards that may
// hold a reference into it.
//
// G1's remembered sets are kept per source region, and H2 has no G1
// regions, so H2 keeps its own sets, per target region. A set may keep a
// card after the reference on it is gone (a scan skips such cards), but it
// never misses a card that points into its region.

// The H2 cards of one old region, in one of three forms (small to large):
//  - Sparse:  sorted, unique card indices, at most TeraBackRefRemSetSparseMax
//  - Coarse:  one bit per 2MB part of H2 (a chunk). The bitmap covers the
//             used H2 only and grows with it
//  - Regions: one bit per H2 region (H2RegionSize): the old cards of those
//             H2 regions. Used when the chunks cover more than
//             TeraBackRefRemSetCoarsePercent of the used H2. A mixed GC
//             that collects the region scans the old cards of its H2
//             regions in the card walk (G1TeraBackRefScan)
// Only one thread changes a set at a time.
class G1TeraBackRefCardSet : public CHeapObj<mtGC> {
public:
  enum Form { Sparse, Coarse, Regions };

  // A chunk is 2MB: 2^chunk_card_shift cards
  static const uint chunk_card_shift = 21 - TERA_CARD_SIZE;
  STATIC_ASSERT(TERA_CARD_SIZE < 21);

private:
  // An H2 region is 2^_region_card_shift cards (set at initialization)
  static uint _region_card_shift;

  Form      _form;

  // Sparse
  uint32_t* _cards;
  uint      _len;
  uint      _cap;

  // Coarse: one bit per chunk. Regions: one bit per H2 region
  uint64_t* _bits;
  size_t    _words;   // words allocated in _bits
  size_t    _count;   // bits set

  void add_to_sparse(const uint32_t* cards, uint n);
  void add_to_coarse(const uint32_t* cards, uint n);
  void add_to_regions(const uint32_t* cards, uint n);
  // Make the bitmap cover bit 'index' and 'used' bits
  void grow_bits(size_t index, size_t used);
  void set_bit(size_t index) {
    uint64_t* const word = &_bits[index / BitsPerWord];
    const uint64_t bit = (uint64_t) 1 << (index % BitsPerWord);
    if ((*word & bit) == 0) {
      *word |= bit;
      _count++;
    }
  }
  bool bit_is_set(size_t index) const {
    return index / BitsPerWord < _words &&
           ((_bits[index / BitsPerWord] >> (index % BitsPerWord)) & 1) != 0;
  }
  void to_coarse();
  void to_regions();

public:
  G1TeraBackRefCardSet();
  ~G1TeraBackRefCardSet();

  static void set_region_card_shift(uint shift) { _region_card_shift = shift; }
  static uint region_card_shift()               { return _region_card_shift; }
  // The H2 region of a card
  static size_t region_of(uint32_t card)        { return card >> _region_card_shift; }

  Form form() const      { return _form; }
  bool is_empty() const  { return _form == Sparse && _len == 0; }

  // Sparse: the sorted card indices
  uint sparse_length() const           { return _len; }
  uint sparse_capacity() const         { return _cap; }
  const uint32_t* sparse_cards() const { return _cards; }

  // Coarse: the chunks
  size_t chunk_count() const { return _form == Coarse ? _count : 0; }
  bool chunk_is_set(size_t chunk) const {
    assert(_form == Coarse, "must be");
    return bit_is_set(chunk);
  }

  // Regions: the H2 regions
  size_t region_count() const { return _form == Regions ? _count : 0; }
  bool region_is_set(size_t region) const {
    assert(_form == Regions, "must be");
    return bit_is_set(region);
  }

  // Coarse and Regions: the bitmap
  size_t bit_words() const       { return _words; }
  const uint64_t* bits() const   { return _bits; }

  // Add n sorted, unique card indices
  void add(const uint32_t* cards, uint n);

  // True if the set holds card
  bool contains(uint32_t card) const;

  // Empty the set and free its memory
  void clear();

  // Make this empty set a copy of a set of the form Regions
  void copy_regions(const G1TeraBackRefCardSet* from);
};

// The sets of all G1 regions, and the buffers the GC workers fill during
// a pause. A worker appends (region, card) entries to its own buffer, so
// recording needs no lock or atomic; the buffers are added to the sets at
// the end of the pause (merge_buffers()).
//
// The sets are valid (hold every H2 slot that points into an old region)
// from a concurrent-start pause until a Full GC, and with
// TeraH2TargetBitmap also from the start (H2 is empty then). While they
// are not valid, nothing is recorded. What a pause records:
//  - concurrent-start pause: the sets are emptied, then every slot the H2
//    card scan finds (this pause scans every non-clean card). With
//    TeraConcurrentH2RootScan it skips the old cards: the concurrent H2
//    root scan (g1TeraH2RootScan.hpp) records their slots during marking,
//    and the sets are complete only after it (is_complete()). With
//    TeraBackRefRootScan and complete sets, only the old cards of the sets
//    are scanned for (G1TeraBackRefScan::list_roots()), and the sets of
//    the form Regions are kept. With TeraH2TargetBitmap and complete sets,
//    the sets are kept and the old cards are not scanned: the pause marks
//    from the target bitmap (g1TeraTargets.hpp) and records as other
//    pauses do
//  - other pauses: a slot the card scan finds only if its card was dirty
//    before the scan, or, for an object that is not an array, if the card
//    of its header was. The interpreter, C1 and C2 mark the card of the
//    field itself; the header card is also checked in case a barrier marks
//    it instead. Slots on young and old cards were recorded when they
//    appeared
//  - every pause: the fields of objects just moved to H2, and the H2 slots
//    whose object moved in this pause (to an old region, or stayed in a
//    young region that failed evacuation and becomes old)
class G1TeraBackRefs : AllStatic {
public:
  // Entries: region << 32 | card
  typedef GrowableArrayCHeap<uint64_t, mtGC> Buffer;

  // Why a slot was recorded (statistics)
  enum RecordKind {
    DirtyCard,     // card scan: a new slot on a dirty card
    MovedObject,   // a field of an object just moved to H2
    MovedTarget,   // an H2 slot whose object moved in this pause
    Rebuild,       // card scan in the concurrent-start pause
    NumRecordKinds
  };

private:
  static bool                   _enabled;
  static uint                   _num_regions;
  static G1TeraBackRefCardSet** _sets;      // one per region, NULL until used
  // Target bitmap rebuild (g1TeraTargets.hpp): the sets being rebuilt, one
  // per region, or NULL when no rebuild runs. Pauses add to both
  static G1TeraBackRefCardSet** _next_sets;
  static uint                   _num_buffers;
  static Buffer**               _buffers;   // one per GC worker
  static char*                  _h2_start;
  static size_t                 _used_chunks;
  static size_t                 _used_h2_regions;
  static bool                   _valid;
  static bool                   _rebuild;   // this pause records every slot
  // With TeraH2TargetBitmap, a Full GC records every H2 slot that points
  // to H1 while it adjusts pointers, and the sets are complete after it
  static bool                   _full_gc_recording;
  // Valid and holding every slot: set at the concurrent-start pause, or,
  // with TeraConcurrentH2RootScan, when the concurrent H2 root scan has
  // added its slots
  static bool                   _complete;
  static size_t                 _last_root_scan_cards;

  // Per worker: a copy of the cards of the run being scanned, as they
  // were before the scan (see H2ToH1Closure::begin_run())
  static uint8_t**              _run_states;
  static size_t*                _run_caps;

  // Statistics (TeraHeapStatistics), one per GC worker, padded
  struct WorkerStats {
    size_t recorded[NumRecordKinds];
    // The cards of the runs the H2 card scan cleaned, as they were before
    size_t cards_dirty;
    size_t cards_young;
    size_t cards_old;
    // Mixed GC set scan: listed cards scanned, and skipped because they
    // were no longer old when the worker reached them
    size_t set_cards_scanned;
    size_t set_cards_skipped;
    // H2 -> H2 references the set scan did not group again
    size_t set_groups_skipped;
  };
  static PaddedEnd<WorkerStats>* _stats;
  enum PauseKind { YoungPause, MixedPause, ConcurrentStartPause, FullPause };
  static PauseKind _pause_kind;
  static size_t _merge_entries;          // entries in the buffers at the merge
  static size_t _merged_regions;
  static double _merge_ms;
  static size_t _buffer_peak_bytes;      // buffer memory before the merge
  static size_t _max_total_bytes;        // largest total of the run
  // Mixed GCs: the old regions of the collection set and their sets
  static size_t _cset_old_regions;
  static size_t _cset_set_cards;         // coarse sets count 256 cards per chunk
  static size_t _cset_region_sets;

  static void print_stats();
  static void reset_stats();

  static void sort_buffer(uint b);
  // Add the entries of regions [r0, r1) to their sets. pos[b] is where
  // buffer b's entries of r0 start; it is advanced past r1.
  // Returns the number of regions whose sets were added to
  static size_t merge_regions(uint r0, uint r1, int* pos, GrowableArrayCHeap<uint32_t, mtGC>* cards);

  friend class G1TeraBackRefSortTask;
  friend class G1TeraBackRefMergeTask;
  friend class G1TeraBackRefScan;

public:
  // Allocate the region index and the buffers. Called once, at heap
  // initialization, when TeraBackRefRemSet is on.
  static void initialize(uint max_regions, uint max_workers);

  static bool is_enabled() { return _enabled; }

  // Record in this pause (enabled and the sets are valid)
  static bool is_recording() { return _valid; }
  // This pause records every slot the card scan finds
  static bool is_rebuilding() { return _rebuild; }
  // The sets hold every slot (mixed GCs may scan them, the verifier may
  // check them). From the concurrent-start pause until the concurrent H2
  // root scan is done, the sets are valid (recorded into) but not complete
  static bool is_complete() { return _complete; }
  // The concurrent H2 root scan has added its slots. Called in the
  // suspendible thread set, when marking was not aborted
  static void set_complete() {
    assert(_valid, "only while the sets are valid");
    _complete = true;
  }

  // Concurrent H2 root scan: add n sorted card indices (duplicates
  // allowed, a[] is changed) to the set of 'region', if it is old (with
  // 'next', to the set the target bitmap rebuild fills). The caller is in
  // the suspendible thread set and is the only thread that adds outside
  // of pauses. Returns true if added
  static bool add_concurrent(uint region, uint32_t* a, size_t n, bool next = false);

  // Target bitmap rebuild, at safepoints. begin_next(): from now on the
  // pauses add to the next sets too; the regions in 'regions_form' start
  // with a copy of their set of the form Regions (their cards are not
  // listed). swap_next(): the next sets replace the sets. drop_next(): the
  // rebuild stopped
  static bool has_next() { return _next_sets != NULL; }
  static void begin_next(const GrowableArrayCHeap<uint, mtGC>* regions_form);
  static void swap_next();
  static void drop_next();
  // At a safepoint: the cards of the Sparse sets below the H2 top into
  // 'cards', the 2MB chunks of the Coarse sets into 'chunks' (not
  // expanded), and the regions whose set is of the form Regions into
  // 'regions_form'. Neither list is sorted. Returns the first card at or
  // above the H2 top
  static uint32_t snapshot_all_sets(GrowableArrayCHeap<uint32_t, mtGC>* cards,
                                    GrowableArrayCHeap<uint32_t, mtGC>* chunks,
                                    GrowableArrayCHeap<uint, mtGC>* regions_form);
  // Anywhere (it reads only its arguments): adds the cards of 'chunks'
  // below 'top_card' to 'cards', then sorts 'cards' and drops duplicates
  static void expand_chunks(GrowableArrayCHeap<uint32_t, mtGC>* cards,
                            GrowableArrayCHeap<uint32_t, mtGC>* chunks, uint32_t top_card);
  // Statistics: the summed set sizes (set_card_count, Regions counts 0), of
  // the sets or of the next sets
  static size_t total_entries(bool next);

  // At the start of each young and mixed pause
  static void begin_pause(bool concurrent_start, bool mixed);
  // At the end of each young and mixed pause, after the collection set is
  // freed and the H2 allocator state is updated: add the buffers to the
  // sets and empty them
  static void merge_buffers(WorkGang* workers);
  // Full GC: empty the sets; they are not valid until the next
  // concurrent-start pause. With TeraH2TargetBitmap, the Full GC records
  // the slots instead (begin_full_gc() .. end_full_gc()). With 'keep'
  // (TeraFullGCUseBackRefSets, indexed by region), the sets and target
  // bits of the regions it marks are kept: the Full GC does not move them
  static void invalidate(const bool* keep = NULL);

  // Full GC with TeraFullGCUseBackRefSets, while the sets are complete:
  // mark in 'pinned' (indexed by region) the old regions the Full GC keeps
  // in place, those whose set is of the form Regions, or of the form
  // Coarse and covers more than TeraFullGCPinSetPercent of the used H2;
  // append them to 'list'
  static void full_gc_pin_regions(bool* pinned, GrowableArrayCHeap<uint, mtGC>* list);

  // Full GC with TeraH2TargetBitmap. begin_full_gc(): after
  // invalidate(), before pointer adjustment. record_full_gc(): GC worker
  // 'worker_id' found H2 slot 'slot' pointing to 'target', the new address
  // of an H1 object (entries of regions that are not old after the Full
  // GC are dropped at the merge). end_full_gc(): when the regions have
  // their types: add the entries to the sets, which are then complete
  static void begin_full_gc();
  static bool is_full_gc_recording() { return _full_gc_recording; }
  static void record_full_gc(uint worker_id, const void* slot, oop target);
  static void end_full_gc(WorkGang* workers);

  // Check that every H2 slot that points into an old region is in the
  // region's set; fails with guarantee() if one is missing. Walks all of
  // H2: for tests (VerifyTeraBackRefRemSet).
  static void verify();

  // Statistics (TeraHeapStatistics): count the cards of a run by their
  // state before the scan, and note the collection set of a mixed GC
  static void count_run_cards(uint worker_id, const uint8_t* first, size_t len);
  static void note_collection_set(G1CollectionSet* cset);

  static void count_skipped_group(uint worker_id) { _stats[worker_id].set_groups_skipped++; }

  // Pause-time model (TeraH2ScanPauseModel): the H2 cards the set of
  // 'region' stands for, or 0 if it has none. A coarse set counts every
  // card of its chunks; a set of the form Regions counts the share of
  // 'all_cards' (the old cards a full walk scans) in its H2 regions
  static size_t set_card_count(uint region, size_t all_cards);
  // The set of 'region' is of the form Regions
  static bool has_regions_form(uint region);

  // Non-clean H2 cards the last concurrent H2 root scan visited (0 if
  // none ran): an estimate of the cards a full old-card walk scans
  static size_t last_root_scan_cards() { return _last_root_scan_cards; }
  static void set_last_root_scan_cards(size_t cards) { _last_root_scan_cards = cards; }

  // Worker scratch of at least len bytes for a run's card values
  static uint8_t* run_states(uint worker_id, size_t len);

  // Card index of an H2 address
  static uint32_t card_index(const void* h2_addr) {
    return (uint32_t) (((uintptr_t) h2_addr - (uintptr_t) _h2_start) >> TERA_CARD_SIZE);
  }

  // Chunks of the used H2. update_used_h2() reads the H2 top: call it only
  // when the H2 allocator state is up to date (after
  // TeraHeap::update_allocator_state() in a pause).
  static size_t used_chunks() { return _used_chunks; }
  static size_t used_h2_regions() { return _used_h2_regions; }
  static void update_used_h2();

  // The set of a region: NULL if it has none, or created on first use
  static G1TeraBackRefCardSet* set_or_null(uint region) {
    assert(region < _num_regions, "region out of range: %u", region);
    return _sets[region];
  }
  static G1TeraBackRefCardSet* set_for(uint region);

  // Empty the set of one region, or of all regions (but, with
  // keep_regions_form, the sets of the form Regions)
  static void clear_region(uint region);
  static void clear_all(bool keep_regions_form = false);

  // Record that H2 card 'card' may hold a reference into old region
  // 'region': slot 'slot', which points to 'target'. Called by GC worker
  // 'worker_id' during a pause. With TeraH2TargetBitmap, also sets the
  // target's bit
  static void record(uint worker_id, uint region, uint32_t card, RecordKind kind,
                     const void* slot, oop target) {
    assert(worker_id < _num_buffers, "worker id out of range: %u", worker_id);
    if (G1TeraTargets::is_enabled()) {
      G1TeraTargets::record(worker_id, slot, target, kind == MovedTarget);
    }
    if (TeraHeapStatistics) {
      _stats[worker_id].recorded[kind]++;
    }
    Buffer* const buf = _buffers[worker_id];
    const uint64_t entry = ((uint64_t) region << 32) | card;
    // Slots next to each other often give the same entry
    if (buf->is_empty() || buf->last() != entry) {
      buf->append(entry);
    }
  }

  static uint num_buffers()      { return _num_buffers; }
  static Buffer* buffer(uint i)  { return _buffers[i]; }
  static uint num_regions()      { return _num_regions; }
};

// Mixed GCs scan only the old H2 cards in the back-reference sets of the
// old regions they collect (TeraBackRefRemSetScan), instead of every old
// card of H2. The H2 card walk then skips old cards, as in young GCs.
//
// After the collection set is chosen, the VM thread lists the cards of
// its old regions' sets that are old now: sorted and unique, so a card in
// several sets is scanned once, with no claim bitmap and no atomic per
// card. GC workers claim slices of the list, in a task of its own after
// the card walk: the two must not clean the same cards at the same time
// (see ScanH2BackRefSetsTask in g1CollectedHeap.cpp). Before each optional
// increment, the cards of the new regions' sets are listed, minus the
// cards already scanned in the pause. A pause falls back to the full
// old-card walk when the sets are not valid.
//
// A set of the form Regions knows only the H2 regions of its cards. The
// H2 regions of such sets in the collection set, and among the optional
// regions, make the mask: the card walk scans the old cards of the mask's
// H2 regions, as a full walk does, and no other old card. The listed
// cards leave out those in the mask, so the set scan does not scan them
// again. The walk handles one H2 region per stripe, so it tests the mask
// once per stripe.
//
// Root scan (TeraBackRefRootScan): when the sets are complete, the
// concurrent-start pause lists the old cards of every set before it
// empties them. Every H2 slot that points into an old region is then on
// a listed card, a dirty or young card (the pause walk scans those), or
// in an object this pause moves (recorded as it moves). The listed cards
// are scanned instead of every old card: by this pause after the walk,
// as a mixed GC scans its sets, or by the concurrent H2 root scan. They
// give the marking roots, and the slots that rebuild the sets, so stale
// entries go away as with a full walk. A set of the form Regions does
// not list its cards: its region is not scanned for, and keeps its set. Instead the objects of the region that the last marking found
// live (the objects G1 keeps up to date) are marked in this pause.
class G1TeraBackRefScan : AllStatic {
public:
  typedef GrowableArrayCHeap<uint32_t, mtGC> CardList;

private:
  static bool          _active;    // this pause scans the sets
  static CardList*     _todo;      // cards of the current phase, sorted
  static CardList*     _done;      // cards scanned in earlier phases, sorted
  static volatile int  _next;      // claim index into _todo
  static HeapWord*     _h2_top;    // H2 top at the start of the pause
  static uint          _cset_listed; // collection set entries already listed
  static size_t        _listed_entries; // summed set sizes of the regions the last list_cards listed

  // Root scan (TeraBackRefRootScan)
  static bool          _roots;        // this concurrent-start pause listed the cards of every set
  static CardList*     _conc_roots;   // the list for the concurrent H2 root scan, or NULL
  static GrowableArrayCHeap<uint, mtGC>* _all_regions;  // regions whose set is of the form Regions
  static size_t        _all_marked_objects;
  static size_t        _all_marked_bytes;
  static double        _all_mark_ms;

  // Statistics (TeraHeapStatistics)
  static const char*   _mode;
  static size_t        _initial_cards;
  static size_t        _optional_cards;
  static double        _list_ms;

  // Mixed GCs: the H2 regions whose old cards the walk scans, one bit per
  // H2 region; _mask_regions bits are set, from _mask_sets sets
  static uint64_t*     _mask;
  static size_t        _mask_words;
  static size_t        _mask_regions;
  static size_t        _mask_sets;

  static const int cards_per_claim = 256;

  static void build_mask(G1CollectionSet* cset);
  static void clear_mask();
  friend class G1TeraBackRefMaskClosure;
  static void add_to_mask(const G1TeraBackRefCardSet* set);

  // List the old cards of the sets of the collection set's old regions
  // from entry _cset_listed on, minus the cards in _done
  static void list_cards(G1CollectionSet* cset);

  static void print_roots_stats();

public:
  // Sort a card list and drop the duplicates
  static void sort_unique(CardList* list);

  // Root scan: in the concurrent-start pause, before the sets are emptied,
  // when they are complete. Lists the old cards of every set (for this
  // pause, or with TeraConcurrentH2RootScan for the concurrent H2 root
  // scan) and the regions whose set is of the form Regions
  static void list_roots();
  // This concurrent-start pause listed the roots
  static bool has_roots() { return _roots; }
  // Full GC with TeraFullGCUseBackRefSets: at its start, before the sets
  // are emptied, when they are complete. Lists the old cards of the sets
  // of the old regions that 'pinned' (indexed by region) does not mark,
  // and makes the scan active: the Full GC card walk then visits only the
  // dirty and young cards, and scan() the listed ones. end_pause() ends it
  static void list_full_gc(const bool* pinned);
  // The cards the last list_full_gc() or mixed GC listed
  static size_t initial_cards() { return _initial_cards; }
  // Mark the objects of the regions whose set is of the form Regions that the last
  // marking found live. In the concurrent-start pause, after the next
  // TAMS are set
  static void mark_all_form_regions();
  // For the concurrent H2 root scan: the listed cards, sorted and unique,
  // or NULL if it must walk every card
  static const CardList* concurrent_roots() { return _conc_roots; }
  static void release_concurrent_roots();

  // After the collection set is chosen, in every young and mixed pause
  static void begin_pause(G1CollectionSet* cset, bool mixed, bool concurrent_start);
  static bool is_active() { return _active; }

  // The mask: H2 regions whose old cards this pause's walk scans
  static size_t mask_regions() { return _mask_regions; }
  // The walk of the cards of H2 [from, to) scans the old cards (only
  // when mask_regions() > 0)
  static bool mask_covers(const void* from, const void* to);
  static bool mask_contains(uint32_t card) {
    if (_mask_regions == 0) {
      return false;
    }
    const size_t r = G1TeraBackRefCardSet::region_of(card);
    return r / BitsPerWord < _mask_words && ((_mask[r / BitsPerWord] >> (r % BitsPerWord)) & 1) != 0;
  }

  // Before an optional increment: list the cards of its regions. Returns
  // true if there is something to scan.
  static bool prepare_increment(G1CollectionSet* cset);

  // True if this pause listed the card (verification)
  static bool was_listed(uint32_t card);

  // A GC worker scans its share of the listed cards. Returns the number
  // of cards it scanned
  static size_t scan(H2ToH1Closure* cl, uint worker_id);

  // Pause-time model: the summed set sizes (set_card_count) of the
  // regions whose cards the current phase scans. A card in several sets
  // counts once per set, as in the model's per-region prediction.
  static size_t listed_entries() { return _listed_entries; }

  // At the end of the pause
  static void end_pause();
};

#endif // TERA_CARDS

#endif // SHARE_GC_G1_G1TERABACKREFREMSET_HPP
