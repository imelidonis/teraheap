/*
 * Copyright (c) 2017, 2020, Oracle and/or its affiliates. All rights reserved.
 * DO NOT ALTER OR REMOVE COPYRIGHT NOTICES OR THIS FILE HEADER.
 *
 * This code is free software; you can redistribute it and/or modify it
 * under the terms of the GNU General Public License version 2 only, as
 * published by the Free Software Foundation.
 *
 * This code is distributed in the hope that it will be useful, but WITHOUT
 * ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or
 * FITNESS FOR A PARTICULAR PURPOSE.  See the GNU General Public License
 * version 2 for more details (a copy is included in the LICENSE file that
 * accompanied this code).
 *
 * You should have received a copy of the GNU General Public License version
 * 2 along with this work; if not, write to the Free Software Foundation,
 * Inc., 51 Franklin St, Fifth Floor, Boston, MA 02110-1301 USA.
 *
 * Please contact Oracle, 500 Oracle Parkway, Redwood Shores, CA 94065 USA
 * or visit www.oracle.com if you need additional information or have any
 * questions.
 *
 */

#ifndef SHARE_GC_G1_G1FULLGCOOPCLOSURES_INLINE_HPP
#define SHARE_GC_G1_G1FULLGCOOPCLOSURES_INLINE_HPP

#include "gc/g1/g1FullGCOopClosures.hpp"

#include "gc/g1/g1Allocator.inline.hpp"
#include "gc/g1/g1FullCollector.inline.hpp"
#include "gc/g1/g1ConcurrentMarkBitMap.inline.hpp"
#include "gc/g1/g1FullGCMarker.inline.hpp"
#include "gc/g1/g1TeraBackRefRemSet.hpp"
#include "gc/g1/heapRegionRemSet.hpp"
#include "gc/teraHeap/teraHeap.inline.hpp"
#include "memory/iterator.inline.hpp"
#include "memory/universe.hpp"
#include "oops/access.inline.hpp"
#include "oops/compressedOops.inline.hpp"
#include "oops/oop.inline.hpp"

template <typename T>
inline void G1MarkAndPushClosure::do_oop_work(T* p) {
  _marker->mark_and_push(p);
}

inline void G1MarkAndPushClosure::do_oop(oop* p) {
  do_oop_work(p);
}

inline void G1MarkAndPushClosure::do_oop(narrowOop* p) {
  do_oop_work(p);
}

inline bool G1MarkAndPushClosure::do_metadata() {
  return true;
}

inline void G1MarkAndPushClosure::do_klass(Klass* k) {
  _marker->follow_klass(k);
}

inline void G1MarkAndPushClosure::do_cld(ClassLoaderData* cld) {
  _marker->follow_cld(cld);
}

// The tag of the H2 card of a field of an object that moves to H2, which
// points to H1 object 'obj' (its address after the Full GC). In a Full GC
// that records the back-reference sets, every slot into an old region is
// in the region's set, and every H1 object is old after the Full GC
// except the humongous ones: the card is old, so that the next young GC
// does not scan it, or young for a humongous object, whose cards every
// young GC scans. Otherwise the card is dirty, as before. Only for a
// field of an object this thread moves to H2 that points to H1: the region
// lookup is done for no other pointer
static inline TeraHeap::H2CardTag h2_moved_field_card_tag(uint worker_id, oop obj) {
#ifdef TERA_CARDS
  if (G1TeraBackRefs::is_enabled() && G1TeraBackRefs::is_full_gc_recording() &&
      Universe::teraHeap()->thread_moves_object_to_h2(worker_id) && !Universe::teraHeap()->is_in_h2(obj)) {
    return G1CollectedHeap::heap()->heap_region_containing(obj)->is_humongous() ? TeraHeap::H2CardYoung
                                                                                : TeraHeap::H2CardOld;
  }
#endif
  return TeraHeap::H2CardDirty;
}

template <class T> inline void G1AdjustClosure::adjust_pointer(T* p) {
  T heap_oop = RawAccess<>::oop_load(p);
  if (CompressedOops::is_null(heap_oop)) {
    return;
  }

  oop obj = CompressedOops::decode_not_null(heap_oop);
  assert(Universe::heap()->is_in(obj) || Universe::teraHeap()->is_in_h2(obj), "should be in heap");

  // Case 1: The reference already points into H2.
  // No pointer adjustment is needed, but we must record the cross-heap /
  // cross-H2-region metadata for this reference slot (e.g., region dependency
  // tracking).
  if (EnableTeraHeap && Universe::teraHeap()->is_in_h2(obj)) {
    Universe::teraHeap()->check_for_cross_heap_cross_h2_region_ref(_worker_id, cast_from_oop<HeapWord*>(obj), (void *) p);
    return;
  }
  if (!_collector->is_compacting(obj)) {
    // We never forward objects in non-compacting regions so there is no need to
    // process them further.
    assert(!Universe::teraHeap()->is_in_h2(obj->forwardee()), "Object in non-compacting region moves to H2 without being marked.");
    if (EnableTeraHeap)
      Universe::teraHeap()->check_for_cross_heap_cross_h2_region_ref(_worker_id, cast_from_oop<HeapWord*>(obj), (void *) p,
                                                                     h2_moved_field_card_tag(_worker_id, obj));
    return;
  }

  oop forwardee = obj->forwardee();
  if (forwardee == NULL) {
    // Not forwarded, return current reference.
    assert(obj->mark() == markWord::prototype_for_klass(obj->klass()) || // Correct mark
           obj->mark_must_be_preserved() || // Will be restored by PreservedMarksSet
           (UseBiasedLocking && obj->has_bias_pattern()), // Will be restored by BiasedLocking
           "Must have correct prototype or be preserved, obj: " PTR_FORMAT ", mark: " PTR_FORMAT ", prototype: " PTR_FORMAT,
           p2i(obj), obj->mark().value(), markWord::prototype_for_klass(obj->klass()).value());

    if (EnableTeraHeap)
      Universe::teraHeap()->check_for_cross_heap_cross_h2_region_ref(_worker_id, cast_from_oop<HeapWord*>(obj), (void *) p,
                                                                     h2_moved_field_card_tag(_worker_id, obj));
    return;
  }

  // Forwarded, just update.
  assert(
    G1CollectedHeap::heap()->is_in_reserved(forwardee) ||
    (EnableTeraHeap && Universe::teraHeap()->is_in_h2(forwardee)),
    "should be in object space or H2");

  // A forwardee in H1 is in a compaction region, never humongous
  if (EnableTeraHeap)
    Universe::teraHeap()->check_for_cross_heap_cross_h2_region_ref(_worker_id, cast_from_oop<HeapWord*>(forwardee), (void *) p,
                                                                   h2_moved_field_card_tag(_worker_id, forwardee));


#ifdef TERA_DBG_PHASES
  if (EnableTeraHeap && (Universe::teraHeap()->is_in_h2(obj->forwardee()) || Universe::teraHeap()->is_in_h2(obj) )) {
    stdprint << "### Phase 3 Adjusting obj (adj-ptr) to point from " << obj << " to " << obj->forwardee() << "\n";
  }
#endif // DEBUG

  RawAccess<IS_NOT_NULL>::oop_store(p, forwardee);
}

inline void G1AdjustClosure::do_oop(oop* p)       { do_oop_work(p); }
inline void G1AdjustClosure::do_oop(narrowOop* p) { do_oop_work(p); }

inline bool G1IsAliveClosure::do_object_b(oop p) {
  if (EnableTeraHeap && Universe::teraHeap()->is_in_h2(p)) {
    Universe::teraHeap()->mark_used_region(cast_from_oop<HeapWord *>(p));
    return true;
  }
  return _bitmap->is_marked(p) || _collector->is_skip_marking(p);
}

template<typename T>
inline void G1FullKeepAliveClosure::do_oop_work(T* p) {
  _marker->mark_and_push(p);
}

#endif // SHARE_GC_G1_G1FULLGCOOPCLOSURES_INLINE_HPP
