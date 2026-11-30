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
#include "classfile/systemDictionary.hpp"
#include "code/codeCache.hpp"
#include "compiler/oopMap.hpp"
#include "gc/g1/g1CollectedHeap.hpp"
#include "gc/g1/g1FullCollector.inline.hpp"
#include "gc/g1/g1FullGCAdjustTask.hpp"
#include "gc/g1/g1FullGCCompactTask.hpp"
#include "gc/g1/g1FullGCMarker.inline.hpp"
#include "gc/g1/g1FullGCMarkTask.hpp"
#include "gc/g1/g1FullGCPrepareTask.hpp"
#include "gc/g1/g1FullGCScope.hpp"
#include "gc/g1/g1OopClosures.hpp"
#include "gc/g1/g1Policy.hpp"
#include "gc/g1/g1RegionMarkStatsCache.inline.hpp"
#include "gc/g1/g1TeraBackRefRemSet.hpp"
#include "gc/g1/g1TeraTargets.hpp"
#include "gc/shared/gcTraceTime.inline.hpp"
#include "gc/shared/preservedMarks.hpp"
#include "gc/shared/referenceProcessor.hpp"
#include "gc/shared/verifyOption.hpp"
#include "gc/shared/weakProcessor.inline.hpp"
#include "gc/shared/workerPolicy.hpp"
#include "gc/teraHeap/teraHeap.inline.hpp"
#include "logging/log.hpp"
#include "runtime/biasedLocking.hpp"
#include "runtime/handles.inline.hpp"
#include "runtime/os.hpp"
#include "utilities/debug.hpp"

bool G1FullGCSubjectToDiscoveryClosure::do_object_b(oop p) {
  if (EnableTeraHeap && Universe::teraHeap()->is_in_h2(p)) {
    Universe::teraHeap()->mark_used_region(cast_from_oop<HeapWord*>(p));
  }
  assert(p != NULL, "must be");
  return true;
}

static void clear_and_activate_derived_pointers() {
#if COMPILER2_OR_JVMCI
  DerivedPointerTable::clear();
#endif
}

static void deactivate_derived_pointers() {
#if COMPILER2_OR_JVMCI
  DerivedPointerTable::set_active(false);
#endif
}

static void update_derived_pointers() {
#if COMPILER2_OR_JVMCI
  DerivedPointerTable::update_pointers();
#endif
}

G1CMBitMap* G1FullCollector::mark_bitmap() {
  return _heap->concurrent_mark()->next_mark_bitmap();
}

ReferenceProcessor* G1FullCollector::reference_processor() {
  return _heap->ref_processor_stw();
}

uint G1FullCollector::calc_active_workers() {
  G1CollectedHeap* heap = G1CollectedHeap::heap();
  uint max_worker_count = heap->workers()->total_workers();
  // Only calculate number of workers if UseDynamicNumberOfGCThreads
  // is enabled, otherwise use max.
  if (!UseDynamicNumberOfGCThreads) {
    return max_worker_count;
  }

  // Consider G1HeapWastePercent to decide max number of workers. Each worker
  // will in average cause half a region waste.
  uint max_wasted_regions_allowed = ((heap->num_regions() * G1HeapWastePercent) / 100);
  uint waste_worker_count = MAX2((max_wasted_regions_allowed * 2) , 1u);
  uint heap_waste_worker_limit = MIN2(waste_worker_count, max_worker_count);

  // Also consider HeapSizePerGCThread by calling WorkerPolicy to calculate
  // the number of workers.
  uint current_active_workers = heap->workers()->active_workers();
  uint active_worker_limit = WorkerPolicy::calc_active_workers(max_worker_count, current_active_workers, 0);

  // Finally consider the amount of used regions.
  uint used_worker_limit = heap->num_used_regions();
  assert(used_worker_limit > 0, "Should never have zero used regions.");

  // Update active workers to the lower of the limits.
  uint worker_count = MIN3(heap_waste_worker_limit, active_worker_limit, used_worker_limit);
  log_debug(gc, task)("Requesting %u active workers for full compaction (waste limited workers: %u, "
                      "adaptive workers: %u, used limited workers: %u)",
                      worker_count, heap_waste_worker_limit, active_worker_limit, used_worker_limit);
  worker_count = heap->workers()->update_active_workers(worker_count);
  log_info(gc, task)("Using %u workers of %u for full compaction", worker_count, max_worker_count);

  return worker_count;
}

G1FullCollector::G1FullCollector(G1CollectedHeap* heap,
                                 bool explicit_gc,
                                 bool clear_soft_refs,
                                 bool do_maximum_compaction) :
    _heap(heap),
    _scope(heap->g1mm(), explicit_gc, clear_soft_refs, do_maximum_compaction),
    _num_workers(calc_active_workers()),
    _oop_queue_set(_num_workers),
    _array_queue_set(_num_workers),
    _preserved_marks_set(true),
    _serial_compaction_point(),
    _is_alive(this, heap->concurrent_mark()->next_mark_bitmap()),
    _is_alive_mutator(heap->ref_processor_stw(), &_is_alive),
    _always_subject_to_discovery(),
    _is_subject_mutator(heap->ref_processor_stw(), &_always_subject_to_discovery),
    _region_attr_table(),
    _h2_use_sets(false),
    _h2_pinned(NULL),
    _h2_pinned_list(NULL),
    _h2_target_objects(0),
    _h2_sort_ms(0.0) {
  assert(SafepointSynchronize::is_at_safepoint(), "must be at a safepoint");

  _preserved_marks_set.init(_num_workers);
  _markers = NEW_C_HEAP_ARRAY(G1FullGCMarker*, _num_workers, mtGC);
  _compaction_points = NEW_C_HEAP_ARRAY(G1FullGCCompactionPoint*, _num_workers, mtGC);

  _live_stats = NEW_C_HEAP_ARRAY(G1RegionMarkStats, _heap->max_regions(), mtGC);
  for (uint j = 0; j < heap->max_regions(); j++) {
    _live_stats[j].clear();
  }

  for (uint i = 0; i < _num_workers; i++) {
    _markers[i] = new G1FullGCMarker(this, i, _preserved_marks_set.get(i), _live_stats);
    _compaction_points[i] = new G1FullGCCompactionPoint();
    _oop_queue_set.register_queue(i, marker(i)->oop_stack());
    _array_queue_set.register_queue(i, marker(i)->objarray_stack());
  }
  _region_attr_table.initialize(heap->reserved(), HeapRegion::GrainBytes);
}

G1FullCollector::~G1FullCollector() {
  for (uint i = 0; i < _num_workers; i++) {
    delete _markers[i];
    delete _compaction_points[i];
  }
  FREE_C_HEAP_ARRAY(G1FullGCMarker*, _markers);
  FREE_C_HEAP_ARRAY(G1FullGCCompactionPoint*, _compaction_points);
  FREE_C_HEAP_ARRAY(G1RegionMarkStats, _live_stats);
  if (_h2_pinned != NULL) {
    FREE_C_HEAP_ARRAY(bool, _h2_pinned);
    delete _h2_pinned_list;
  }
}

class PrepareRegionsClosure : public HeapRegionClosure {
  G1FullCollector* _collector;

public:
  PrepareRegionsClosure(G1FullCollector* collector) : _collector(collector) { }

  bool do_heap_region(HeapRegion* hr) {
    G1CollectedHeap::heap()->prepare_region_for_full_compaction(hr);
    _collector->before_marking_update_attribute_table(hr);
    return false;
  }
};

void G1FullCollector::prepare_collection() {
#ifdef RUSAGE_MUTATOR
  if (EnableTeraHeap && TeraHeapStatistics) {
    // Start of Full
    struct rusage current_start;
    getrusage(RUSAGE_SELF, &current_start);

    TeraStatistics *stats = Universe::teraHeap()->get_tera_stats();

    stats->add_mutator_system_time(
      current_start.ru_stime.tv_sec - stats->get_last_mutator_system_time()
    );
    stats->add_mutator_major_page_faults(
      current_start.ru_majflt - stats->get_last_mutator_major_page_faults()
    );
    stats->add_mutator_minor_page_faults(
      current_start.ru_minflt - stats->get_last_mutator_minor_page_faults()
    );
  }
#endif // RUSAGE_MUTATOR

  _heap->policy()->record_full_collection_start();

  _heap->print_heap_before_gc();
  _heap->print_heap_regions();

  _heap->abort_concurrent_cycle();
  _heap->verify_before_full_collection(scope()->is_explicit_gc());

  _heap->gc_prologue(true);
  _heap->prepare_heap_for_full_collection();

  PrepareRegionsClosure cl(this);
  _heap->heap_region_iterate(&cl);

  reference_processor()->enable_discovery();
  reference_processor()->setup_policy(scope()->should_clear_soft_refs());

  // We should save the marks of the currently locked biased monitors.
  // The marking doesn't preserve the marks of biased objects.
  BiasedLocking::preserve_marks();

  // Clear and activate derived pointer collection.
  clear_and_activate_derived_pointers();

  // Reset to find unused regions in H2.
  if (EnableTeraHeap) {
    Universe::teraHeap()->h2_reset_used_field();
    // Start with empty backward reference and humongous stacks
    Universe::teraHeap()->h2_clear_fgc_stacks();
    assert(Universe::teraHeap()->humongous_to_verify_empty(),
           "Humongous verify stacks must be empty: checked at the end of the previous Full GC");
  }

#ifdef TERA_CARDS
  // Full GC moves the old objects: the H2 back-reference sets are empty
  // and not valid until the next concurrent-start pause. With the target
  // bitmap, this Full GC records every H2 -> H1 slot as it adjusts it, and
  // the sets and the bitmap are complete after it.
  //
  // TeraFullGCUseBackRefSets, when the sets are complete: the Full GC does
  // not scan all of H2. It keeps in place the old regions whose set covers
  // much of H2 (pinned: their objects, labeled ones included, do not move,
  // so the H2 slots into them stay right, and their sets and bits are
  // kept), lists the old cards of the other sets before emptying them, and
  // marks the targets in pinned regions from the target bitmap. Every H2
  // slot into an old region is on a card of the region's set; slots into
  // young and humongous objects are on young cards, which the walk scans
  if (G1TeraBackRefs::is_enabled()) {
    _h2_use_sets = TeraFullGCUseBackRefSets && G1TeraTargets::is_enabled() &&
                   G1TeraBackRefs::is_complete() && !Universe::teraHeap()->h2_is_empty();
    if (_h2_use_sets) {
      const uint n = _heap->max_reserved_regions();
      _h2_pinned = NEW_C_HEAP_ARRAY(bool, n, mtGC);
      memset(_h2_pinned, 0, n * sizeof(bool));
      _h2_pinned_list = new GrowableArrayCHeap<uint, mtGC>(0);
      G1TeraBackRefs::full_gc_pin_regions(_h2_pinned, _h2_pinned_list);
      G1TeraBackRefScan::list_full_gc(_h2_pinned);
      G1TeraBackRefs::invalidate(_h2_pinned);
    } else {
      G1TeraBackRefs::invalidate();
    }
    if (G1TeraTargets::is_enabled()) {
      G1TeraBackRefs::begin_full_gc();
    }
  }
#endif

  if (EnableTeraHeap && TeraHeapStatistics) {
    Universe::teraHeap()->get_tera_stats()->set_is_in_full_gc(G1CollectedHeap::heap()->collector_state()->in_full_gc());
  #ifdef TWO_FACTOR_COST_MODEL_IN_CSET 
    Universe::teraHeap()->get_tera_stats()->set_which_phase(TeraStatistics::full_gc);
    for (uint worker_id = 0; worker_id < workers(); worker_id++){
      Universe::teraHeap()->get_tera_stats()->set_during_h1_time_flag(worker_id, 1);
    }
  #endif
  }
}

void G1FullCollector::collect() {
#ifdef TERA_DEBUG
  {
    stdprint << "Begin Collection" << "\n";
  }
#endif // DEBUG

  phase1_mark_live_objects();
  verify_after_marking();

  // Don't add any more derived pointers during later phases
  deactivate_derived_pointers();

  phase2_prepare_compaction();

#ifdef TERA_CARDS
  // TeraFullGCUseBackRefSets: a pinned region with no live object is
  // compacted after all; its kept set and bits are dropped (the slots into
  // its new contents are recorded as they are adjusted)
  if (_h2_use_sets) {
    for (int i = 0; i < _h2_pinned_list->length(); i++) {
      const uint r = _h2_pinned_list->at(i);
      if (!is_skip_compacting(r)) {
        _h2_pinned[r] = false;
        G1TeraBackRefs::clear_region(r);
        G1TeraTargets::clear_region(_heap->region_at(r));
      }
    }
  }
#endif

  if (EnableTeraHeap)
    Universe::teraHeap()->update_allocator_state();

  phase3_adjust_pointers();

  phase4_do_compaction();

  if (EnableTeraHeap) {
    assert(Universe::teraHeap()->h2_verify_top(), "[ERROR][Full] h2 top is corrupted!\n");
  }

#ifdef TERA_DEBUG
  {
    stdprint << "End Collection" << "\n";
  }
#endif // DEBUG
}

void G1FullCollector::complete_collection() {
#ifdef TERA_DEBUG
  {
    stdprint << "Completing Collection" << "\n";
  }
#endif // DEBUG

  if (EnableTeraHeap) {
    Universe::teraHeap()->h2_complete_transfers();  

    // Marking, pointer adjustment and compaction drained all stacks; free
    // the segments the stacks keep for reuse
    assert(Universe::teraHeap()->h2_fgc_stacks_empty(),
           "Full GC backward reference and humongous stacks must be empty");
    Universe::teraHeap()->h2_clear_fgc_stacks();
  }
  
#ifdef RUSAGE_MUTATOR
  if (EnableTeraHeap && TeraHeapStatistics) {
    // End of Full
    struct rusage current_end;
    getrusage(RUSAGE_SELF, &current_end);

    TeraStatistics *stats = Universe::teraHeap()->get_tera_stats();

    stats->set_last_mutator_system_time(current_end.ru_stime.tv_sec);
    stats->set_last_mutator_major_page_faults(current_end.ru_majflt);
    stats->set_last_mutator_minor_page_faults(current_end.ru_minflt);
  }
#endif // RUSAGE_MUTATOR

  if (EnableTeraHeap && TeraHeapStatistics) {

  #ifdef TWO_FACTOR_COST_MODEL_IN_CSET
    Universe::teraHeap()->get_tera_stats()->record_h2_max_allocate_time();
    Universe::teraHeap()->get_tera_stats()->record_h2_max_copy_time();
  #endif
    Universe::teraHeap()->get_tera_stats()->print_gc_stats();
  }

  // Restore all marks.
  restore_marks();

  // When the pointers have been adjusted and moved, we can
  // update the derived pointer table.
  update_derived_pointers();

  BiasedLocking::restore_marks();

  _heap->concurrent_mark()->swap_mark_bitmaps();
  // Prepare the bitmap for the next (potentially concurrent) marking.
  _heap->concurrent_mark()->clear_next_bitmap(_heap->workers());

  _heap->prepare_heap_for_mutators();

#ifdef TERA_CARDS
  // Target bitmap: the regions are old now; add the slots this Full GC
  // recorded to the sets
  if (G1TeraBackRefs::is_enabled() && G1TeraBackRefs::is_full_gc_recording()) {
    G1TeraBackRefs::end_full_gc(_heap->workers());
  }
  // The H2 cards the next young GC scans (dirty and young) and skips (old)
  if (EnableTeraHeap && TeraHeapStatistics && !Universe::teraHeap()->h2_is_empty()) {
    print_h2_card_states();
  }
#endif

  if (EnableTeraHeap) {
    // Called only in debug mode
    _heap->verify_transfered_humongous_are_on_free_list();
  }

  _heap->policy()->record_full_collection_end();
  _heap->gc_epilogue(true);

  _heap->verify_after_full_collection();

  _heap->print_heap_after_full_collection(scope()->heap_transition());
#ifdef TERA_DEBUG
  {
    stdprint << "Completed Collection" << "\n";
  }
#endif // DEBUG
}

void G1FullCollector::before_marking_update_attribute_table(HeapRegion* hr) {
  if (hr->is_free()) {
    // Set as Invalid by default.
    _region_attr_table.verify_is_invalid(hr->hrm_index());
  } else if (hr->is_closed_archive()) {
    _region_attr_table.set_skip_marking(hr->hrm_index());
  } else if (hr->is_pinned()) {
    if (EnableTeraHeap && should_compact_humongous(hr))
      // We should mark as compacting to preserve their marks.
      _region_attr_table.set_compacting(hr->hrm_index());
    else
      _region_attr_table.set_skip_compacting(hr->hrm_index());
  } else {
    // Everything else should be compacted.
    _region_attr_table.set_compacting(hr->hrm_index());
  }
}

class G1FullGCRefProcProxyTask : public RefProcProxyTask {
  G1FullCollector& _collector;

public:
  G1FullGCRefProcProxyTask(G1FullCollector &collector, uint max_workers)
    : RefProcProxyTask("G1FullGCRefProcProxyTask", max_workers),
      _collector(collector) {}

  void work(uint worker_id) override {
    assert(worker_id < _max_workers, "sanity");
    G1IsAliveClosure is_alive(&_collector);
    uint index = (_tm == RefProcThreadModel::Single) ? 0 : worker_id;
    G1FullKeepAliveClosure keep_alive(_collector.marker(index));
    G1FollowStackClosure* complete_gc = _collector.marker(index)->stack_closure();
    _rp_task->rp_work(worker_id, &is_alive, &keep_alive, complete_gc);
  }
};

#ifdef TERA_CARDS
void G1FullCollector::print_h2_card_states() {
  TeraHeap* const th = Universe::teraHeap();
  PSCardTable* const ct = _heap->th_card_table();
  const CardTable::CardValue* c = ct->byte_for(th->h2_start_addr());
  const CardTable::CardValue* const end = ct->byte_for((HeapWord*) th->h2_top_addr() - 1) + 1;
  size_t dirty = 0, young = 0, old = 0, clean = 0;
  for (; c < end; c++) {
    const int v = *c;
    if (PSCardTable::card_is_dirty(v)) {
      dirty++;
    } else if (PSCardTable::card_is_newgen(v)) {
      young++;
    } else if (PSCardTable::card_is_oldgen(v)) {
      old++;
    } else {
      clean++;
    }
  }
  thlog_or_tty->print_cr("[FULL_CARDS] | DIRTY = " SIZE_FORMAT " | YOUNG = " SIZE_FORMAT " | OLD = " SIZE_FORMAT
                         " | CLEAN = " SIZE_FORMAT, dirty, young, old, clean);
}
#endif

void G1FullCollector::phase1_mark_live_objects() {
#ifdef TERA_DEBUG
  {
    stdprint << "Begin Phase 1" << "\n";
  }
#endif // DEBUG

  // Recursively traverse all live objects and mark them.
  GCTraceTime(Info, gc, phases) info("Phase 1: Mark live objects", scope()->timer());

  if (EnableTeraHeap && !Universe::teraHeap()->h2_is_empty()) {
    #ifdef TERA_DEBUG
    {
      stdprint << "Scan H2 cards\n";
    }
    #endif // DEBUG

#ifdef TERA_CARDS
    // TeraFullGCRandomFaults: the cards to scan and the slots to adjust
    // are scattered over H2; a fault reads only its page until phase 3 ends
    if (_h2_use_sets && TeraFullGCRandomFaults) {
      Universe::teraHeap()->h2_fgc_random_faults_begin();
    }
#endif

    // Find Backward References.
    _heap->tera_scan_cards();

    #ifdef TERA_DEBUG
    {
      stdprint << "Finished H2 cards\n";
    }
    #endif // DEBUG
  }

#ifdef TERA_CARDS
  // TeraFullGCUseBackRefSets: a slot may have been pushed twice (an object
  // on a dirty or young card and on a listed card); it must be adjusted once
  size_t h2_dup_slots = 0;
  if (_h2_use_sets) {
    const jlong t0 = TeraHeapStatistics ? os::javaTimeNanos() : 0;
    h2_dup_slots = Universe::teraHeap()->h2_sort_adjust_slots();
    if (TeraHeapStatistics) {
      _h2_sort_ms = (os::javaTimeNanos() - t0) / (double) NANOSECS_PER_MILLISEC;
    }
  }
#endif

  {
    // Do the actual marking.
    G1FullGCMarkTask marking_task(this);
    run_task(&marking_task);
  }

#ifdef TERA_CARDS
  if (_h2_use_sets && TeraHeapStatistics) {
    thlog_or_tty->print_cr("[FULL_SETS] | PINNED_REGIONS = %d | LISTED_CARDS = " SIZE_FORMAT
                           " | TARGET_OBJECTS = " SIZE_FORMAT " | DUPLICATE_SLOTS = " SIZE_FORMAT,
                           _h2_pinned_list->length(), G1TeraBackRefScan::initial_cards(),
                           _h2_target_objects, h2_dup_slots);
  }
#endif

  {
    uint old_active_mt_degree = reference_processor()->num_queues();
    reference_processor()->set_active_mt_degree(workers());
    GCTraceTime(Debug, gc, phases) debug("Phase 1: Reference Processing", scope()->timer());
    // Process reference objects found during marking.
    ReferenceProcessorPhaseTimes pt(scope()->timer(), reference_processor()->max_num_queues());
    G1FullGCRefProcProxyTask task(*this, reference_processor()->max_num_queues());
    const ReferenceProcessorStats& stats = reference_processor()->process_discovered_references(task, pt);
    scope()->tracer()->report_gc_reference_stats(stats);
    pt.print_all_references();
    assert(marker(0)->oop_stack()->is_empty(), "Should be no oops on the stack");

    reference_processor()->set_active_mt_degree(old_active_mt_degree);
  }

  // Weak oops cleanup.
  {
    GCTraceTime(Debug, gc, phases) debug("Phase 1: Weak Processing", scope()->timer());
    WeakProcessor::weak_oops_do(_heap->workers(), &_is_alive, &do_nothing_cl, 1);
  }

  // Class unloading and cleanup.
  if (ClassUnloading) {
    GCTraceTime(Debug, gc, phases) debug("Phase 1: Class Unloading and Cleanup", scope()->timer());
    // Unload classes and purge the SystemDictionary.
    bool purged_class = SystemDictionary::do_unloading(scope()->timer());
    _heap->complete_cleaning(&_is_alive, purged_class);
  }

  scope()->tracer()->report_object_count_after_gc(&_is_alive);

  // Free unused H2 regions
  if (EnableTeraHeap) {
    Universe::teraHeap()->free_unused_regions();
  }

#ifdef TERA_DEBUG
  {
    stdprint << "Finished Phase 1" << "\n";
  }
#endif // DEBUG
}

void G1FullCollector::phase2_prepare_compaction() {
  GCTraceTime(Info, gc, phases) info("Phase 2: Prepare for compaction", scope()->timer());
  G1FullGCPrepareTask task(this);
  run_task(&task);

  // To avoid OOM when there is memory left.
  if (!task.has_freed_regions()) {
    task.prepare_serial_compaction();
  }
}

void G1FullCollector::phase3_adjust_pointers() {
  // Adjust the pointers to reflect the new locations
  GCTraceTime(Info, gc, phases) info("Phase 3: Adjust pointers", scope()->timer());

  G1FullGCAdjustTask task(this);
  run_task(&task);

#ifdef TERA_CARDS
  if (EnableTeraHeap) {
    TeraHeap* const th = Universe::teraHeap();
    th->h2_fgc_random_faults_end();
    if (th->h2_has_adjust_slots()) {
      if (TeraHeapStatistics) {
        double max_ms = 0.0, sum_ms = 0.0;
        for (uint w = 0; w < workers(); w++) {
          max_ms = MAX2(max_ms, th->h2_adjust_ms(w));
          sum_ms += th->h2_adjust_ms(w);
        }
        thlog_or_tty->print_cr("[FULL_SETS][ADJUST] | SLOTS = " SIZE_FORMAT " | CHUNKS = " SIZE_FORMAT
                               " | SORT_MS = %.3f | MAX_WORKER_MS = %.3f | SUM_WORKER_MS = %.3f"
                               " | RANDOM_FAULTS = %s",
                               th->h2_adjust_slots(), th->h2_adjust_chunks(), _h2_sort_ms,
                               max_ms, sum_ms, TeraFullGCRandomFaults ? "on" : "off");
      }
      th->h2_free_adjust_slots();
    }
  }
#endif
}

void G1FullCollector::phase4_do_compaction() {
  // Compact the heap using the compaction queues created in phase 2.
  GCTraceTime(Info, gc, phases) info("Phase 4: Compact heap", scope()->timer());
  G1FullGCCompactTask task(this);
  run_task(&task);

  // Serial compact to avoid OOM when very few free regions.
  if (serial_compaction_point()->has_regions()) {
    task.serial_compaction();
  }
}

void G1FullCollector::restore_marks() {
  _preserved_marks_set.restore(_heap->workers());
  _preserved_marks_set.reclaim();
}

void G1FullCollector::run_task(AbstractGangTask* task) {
  _heap->workers()->run_task(task, _num_workers);
}

void G1FullCollector::verify_after_marking() {
  if (!VerifyDuringGC || !_heap->verifier()->should_verify(G1HeapVerifier::G1VerifyFull)) {
    // Only do verification if VerifyDuringGC and G1VerifyFull is set.
    return;
  }

#if COMPILER2_OR_JVMCI
  DerivedPointerTableDeactivate dpt_deact;
#endif
  _heap->prepare_for_verify();
  // Note: we can verify only the heap here. When an object is
  // marked, the previous value of the mark word (including
  // identity hash values, ages, etc) is preserved, and the mark
  // word is set to markWord::marked_value - effectively removing
  // any hash values from the mark word. These hash values are
  // used when verifying the dictionaries and so removing them
  // from the mark word can make verification of the dictionaries
  // fail. At the end of the GC, the original mark word values
  // (including hash values) are restored to the appropriate
  // objects.
  GCTraceTime(Info, gc, verify) tm("Verifying During GC (full)");
  _heap->verify(VerifyOption_G1UseFullMarking);
}
