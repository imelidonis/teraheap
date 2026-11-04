#ifndef SHARE_GC_G1_G1TERABACKREFREMSET_HPP
#define SHARE_GC_G1_G1TERABACKREFREMSET_HPP

#include "memory/allocation.hpp"
#include "memory/sharedDefines.h"
#include "runtime/globals.hpp"
#include "utilities/debug.hpp"
#include "utilities/globalDefinitions.hpp"
#include "utilities/growableArray.hpp"

#ifdef TERA_CARDS

// H2 back-reference sets: for each G1 old region, the H2 cards that may
// hold a reference into it.
//
// G1's remembered sets are kept per source region, and H2 has no G1
// regions, so H2 keeps its own sets, per target region. A set may keep a
// card after the reference on it is gone (a scan skips such cards), but it
// never misses a card that points into its region.

// The H2 cards of one old region, in one of three forms (small to large):
//  - Sparse: sorted, unique card indices, at most TeraBackRefRemSetSparseMax
//  - Coarse: one bit per 2MB part of H2 (a chunk). The bitmap covers the
//            used H2 only and grows with it
//  - All:    every old H2 card. Used when the chunks cover more than
//            TeraBackRefRemSetCoarsePercent of the used H2
// Only one thread changes a set at a time.
class G1TeraBackRefCardSet : public CHeapObj<mtGC> {
public:
  enum Form { Sparse, Coarse, All };

  // A chunk is 2MB: 2^chunk_card_shift cards
  static const uint chunk_card_shift = 21 - TERA_CARD_SIZE;
  STATIC_ASSERT(TERA_CARD_SIZE < 21);

private:
  Form      _form;

  // Sparse
  uint32_t* _cards;
  uint      _len;
  uint      _cap;

  // Coarse
  uint64_t* _chunk_bits;
  size_t    _chunk_words;   // words allocated in _chunk_bits
  size_t    _chunk_count;   // bits set

  void add_to_sparse(const uint32_t* cards, uint n);
  void add_to_coarse(const uint32_t* cards, uint n);
  void grow_chunk_bits(size_t chunk);
  void to_coarse();
  void to_all();

public:
  G1TeraBackRefCardSet();
  ~G1TeraBackRefCardSet();

  Form form() const      { return _form; }
  bool is_empty() const  { return _form == Sparse && _len == 0; }

  // Sparse: the sorted card indices
  uint sparse_length() const           { return _len; }
  const uint32_t* sparse_cards() const { return _cards; }

  // Coarse: the chunks
  size_t chunk_words() const { return _chunk_words; }
  size_t chunk_count() const { return _chunk_count; }
  bool chunk_is_set(size_t chunk) const {
    return chunk / BitsPerWord < _chunk_words &&
           ((_chunk_bits[chunk / BitsPerWord] >> (chunk % BitsPerWord)) & 1) != 0;
  }

  // Add n sorted, unique card indices
  void add(const uint32_t* cards, uint n);

  // True if the set holds card (always true for All)
  bool contains(uint32_t card) const;

  // Empty the set and free its memory
  void clear();
};

// The sets of all G1 regions, and the buffers the GC workers fill during
// a pause. A worker appends (region, card) entries to its own buffer, so
// recording needs no lock or atomic; the buffers are added to the sets at
// the end of the pause.
class G1TeraBackRefs : AllStatic {
public:
  // Entries: region << 32 | card
  typedef GrowableArrayCHeap<uint64_t, mtGC> Buffer;

private:
  static bool                   _enabled;
  static uint                   _num_regions;
  static G1TeraBackRefCardSet** _sets;      // one per region, NULL until used
  static uint                   _num_buffers;
  static Buffer**               _buffers;   // one per GC worker
  static char*                  _h2_start;
  static size_t                 _used_chunks;

public:
  // Allocate the region index and the buffers. Called once, at heap
  // initialization, when TeraBackRefRemSet is on.
  static void initialize(uint max_regions, uint max_workers);

  static bool is_enabled() { return _enabled; }

  // Card index of an H2 address
  static uint32_t card_index(const void* h2_addr) {
    return (uint32_t) (((uintptr_t) h2_addr - (uintptr_t) _h2_start) >> TERA_CARD_SIZE);
  }

  // Chunks of the used H2. update_used_h2() reads the H2 top: call it only
  // when the H2 allocator state is up to date (after
  // TeraHeap::update_allocator_state() in a pause).
  static size_t used_chunks() { return _used_chunks; }
  static void update_used_h2();

  // The set of a region: NULL if it has none, or created on first use
  static G1TeraBackRefCardSet* set_or_null(uint region) {
    assert(region < _num_regions, "region out of range: %u", region);
    return _sets[region];
  }
  static G1TeraBackRefCardSet* set_for(uint region);

  // Empty the set of one region, or of all regions
  static void clear_region(uint region);
  static void clear_all();

  // Record that H2 card 'card' may hold a reference into old region
  // 'region'. Called by GC worker 'worker_id' during a pause.
  static void record(uint worker_id, uint region, uint32_t card) {
    assert(worker_id < _num_buffers, "worker id out of range: %u", worker_id);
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

#endif // TERA_CARDS

#endif // SHARE_GC_G1_G1TERABACKREFREMSET_HPP
