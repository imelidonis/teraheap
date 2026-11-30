/*
 * Copyright (c) 2020, 2021, Oracle and/or its affiliates. All rights reserved.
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

#ifndef SHARE_GC_G1_G1FULLCOLLECTOR_INLINE_HPP
#define SHARE_GC_G1_G1FULLCOLLECTOR_INLINE_HPP

#include "gc/g1/g1FullCollector.hpp"

#include "gc/g1/g1FullGCHeapRegionAttr.hpp"
#include "gc/g1/g1TeraBackRefRemSet.hpp"
#include "gc/teraHeap/teraHeap.inline.hpp"
#include "oops/oopsHierarchy.hpp"

bool G1FullCollector::should_compact_humongous(HeapRegion* hr) const {
  if (!EnableTeraHeap || !hr->is_humongous())
    return false;

  oop hum_obj = cast_to_oop(hr->humongous_start_region()->bottom());
  return hum_obj->is_marked_move_h2();
}

bool G1FullCollector::is_compacting(oop obj) const {
  return _region_attr_table.is_compacting(cast_from_oop<HeapWord *>(obj));
}

bool G1FullCollector::is_skip_compacting(uint region_index) const {
  return _region_attr_table.is_skip_compacting(region_index);
}

bool G1FullCollector::is_skip_marking(oop obj) const {
  return _region_attr_table.is_skip_marking(cast_from_oop<HeapWord*>(obj));
}

void G1FullCollector::set_invalid(uint region_idx) {
  _region_attr_table.set_invalid(region_idx);
}

void G1FullCollector::update_from_compacting_to_skip_compacting(uint region_idx) {
  _region_attr_table.verify_is_compacting(region_idx);
  _region_attr_table.set_skip_compacting(region_idx);
}

void G1FullCollector::set_compacting_for_humongous(HeapRegion* hum_region) {
  if (!EnableTeraHeap)
    return;

  assert(hum_region->is_humongous()
         && cast_to_oop(hum_region->humongous_start_region()->bottom())->is_marked_move_h2(),
         "Region should be part of H2 candidate Humongous object");

  _region_attr_table.set_compacting(hum_region->hrm_index());
}

template<class T>
inline bool G1FullCollector::h2_should_trace(T* p, uint worker_id) {
  T heap_oop = RawAccess<>::oop_load(p);

  if (CompressedOops::is_null(heap_oop))
    return false;

  oop obj = CompressedOops::decode_not_null(heap_oop);

  if (Universe::teraHeap()->is_in_h2(obj)) {
    // Group regions if the references belong to two individual groups
    Universe::teraHeap()->group_regions((HeapWord *)p, cast_from_oop<HeapWord *>(obj));
    return false;
  }

  G1CollectedHeap *g1h = G1CollectedHeap::heap();

  assert(g1h->is_in_young(cast_to_oop(heap_oop)) ||
         Universe::teraHeap()->is_in_h2(p), "Error in h2_should_trace");

  const bool to_young = g1h->is_in_young(obj);
  Universe::teraHeap()->h2_push_backward_reference(worker_id, (void *)p, obj, to_young);
  // The card is young for a humongous object, whose cards every young GC
  // scans. A young object is old after the Full GC: in a Full GC that
  // records the back-reference sets, its slot is in its region's set, so
  // its card is old (the walk cleaned the card before this scan). Without
  // the recording the card stays young until the next young GC
  bool young_card = g1h->heap_region_containing(obj)->is_humongous();
#ifdef TERA_CARDS
  if (!(G1TeraBackRefs::is_enabled() && G1TeraBackRefs::is_full_gc_recording())) {
    young_card = young_card || to_young;
  }
#else
  young_card = young_card || to_young;
#endif
  g1h->th_card_table()->inline_write_ref_field_gc((void *) p, obj, !young_card);

  return false;
}

#endif // SHARE_GC_G1_G1FULLCOLLECTOR_INLINE_HPP

