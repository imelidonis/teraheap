#include "precompiled.hpp"
#include "gc/g1/g1TeraBackRefRemSet.hpp"

#ifdef TERA_CARDS

#include "gc/teraHeap/teraHeap.hpp"
#include "memory/allocation.inline.hpp"
#include "memory/universe.hpp"

bool                     G1TeraBackRefs::_enabled     = false;
uint                     G1TeraBackRefs::_num_regions = 0;
G1TeraBackRefCardSet**   G1TeraBackRefs::_sets        = NULL;
uint                     G1TeraBackRefs::_num_buffers = 0;
G1TeraBackRefs::Buffer** G1TeraBackRefs::_buffers     = NULL;
char*                    G1TeraBackRefs::_h2_start    = NULL;
size_t                   G1TeraBackRefs::_used_chunks = 0;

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

  // The buffers allocate memory on their first append
  _num_buffers = max_workers;
  _buffers = NEW_C_HEAP_ARRAY(Buffer*, max_workers, mtGC);
  for (uint i = 0; i < max_workers; i++) {
    _buffers[i] = new Buffer(0);
  }

  _used_chunks = 0;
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

#endif // TERA_CARDS
