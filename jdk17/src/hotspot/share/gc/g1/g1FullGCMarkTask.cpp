/*
 * Copyright (c) 2017, 2021, Oracle and/or its affiliates. All rights reserved.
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

#include "precompiled.hpp"
#include "classfile/classLoaderDataGraph.hpp"
#include "gc/g1/g1CollectedHeap.inline.hpp"
#include "gc/g1/g1FullCollector.hpp"
#include "gc/g1/g1FullGCMarker.inline.hpp"
#include "gc/g1/g1FullGCMarkTask.hpp"
#include "gc/g1/g1FullGCOopClosures.inline.hpp"
#include "gc/g1/g1TeraTargets.hpp"
#include "gc/shared/gcTraceTime.inline.hpp"
#include "gc/shared/referenceProcessor.hpp"
#include "gc/teraHeap/teraHeap.inline.hpp"
#include "memory/iterator.inline.hpp"

G1FullGCMarkTask::G1FullGCMarkTask(G1FullCollector* collector) :
    G1FullGCTask("G1 Parallel Marking Task", collector),
    _root_processor(G1CollectedHeap::heap(), collector->workers()),
    _terminator(collector->workers(), collector->array_queue_set()) {
  // Need cleared claim bits for the roots processing
  ClassLoaderDataGraph::clear_claimed_marks();
}

void G1FullGCMarkTask::work(uint worker_id) {
  Ticks start = Ticks::now();
  ResourceMark rm;
  G1FullGCMarker* marker = collector()->marker(worker_id);
  MarkingCodeBlobClosure code_closure(marker->mark_closure(), !CodeBlobToOopClosure::FixRelocations);

  // Drain backward references: each worker drains the mark stacks
  // worker_id, worker_id + n, ... (one stack per thread of the H2 card scan)
  if (EnableTeraHeap && !Universe::teraHeap()->h2_is_empty()) {
    TeraHeap* th = Universe::teraHeap();
    for (uint s = worker_id; s < th->h2_num_fgc_stacks(); s += collector()->workers()) {
      oop *obj = th->h2_pop_back_ref_to_mark(s);

      while (obj) {

#ifdef TERA_DBG_PHASES
        {
          stdprint << "### Phase 1 mark backward obj: " << *obj << "\n";
          stdprint << (*obj)->klass()->internal_name() << "\n";
        }
#endif // DEBUG

        // Label the object to transfer it to H2, mark it as live and add
        // it to the stack
        marker->h2_mark_back_ref_target(obj, th->h2_get_region_label(obj));

        obj = th->h2_pop_back_ref_to_mark(s);
      }
    }
  }

#ifdef TERA_CARDS
  // TeraFullGCUseBackRefSets: the H2 targets in the regions kept in place,
  // from the target bitmap. Worker w takes pinned regions w, w + n, ...
  if (collector()->h2_uses_sets()) {
    class MarkTargetClosure : public ObjectClosure {
      G1FullGCMarker* const _marker;
    public:
      MarkTargetClosure(G1FullGCMarker* marker) : _marker(marker) { }
      void do_object(oop obj) { _marker->h2_mark_target(obj); }
    } cl(marker);
    const GrowableArrayCHeap<uint, mtGC>* const pinned = collector()->h2_pinned_list();
    G1CollectedHeap* const g1h = G1CollectedHeap::heap();
    size_t visited = 0;
    for (int i = (int) worker_id; i < pinned->length(); i += (int) collector()->workers()) {
      visited += G1TeraTargets::iterate_targets(g1h->region_at(pinned->at(i)), &cl);
    }
    if (TeraHeapStatistics) {
      collector()->add_h2_target_objects(visited);
    }
  }
#endif

  if (ClassUnloading) {
    _root_processor.process_strong_roots(marker->mark_closure(),
                                         marker->cld_closure(),
                                         &code_closure);
  } else {
    _root_processor.process_all_roots(marker->mark_closure(),
                                      marker->cld_closure(),
                                      &code_closure);
  }

  // Mark stack is populated, now process and drain it.
  marker->complete_marking(collector()->oop_queue_set(), collector()->array_queue_set(), &_terminator);
  marker->flush_mark_stats_cache();

  // This is the point where the entire marking should have completed.
  assert(marker->oop_stack()->is_empty(), "Marking should have completed");
  assert(marker->objarray_stack()->is_empty(), "Array marking should have completed");
  log_task("Marking task", worker_id, start);
}
