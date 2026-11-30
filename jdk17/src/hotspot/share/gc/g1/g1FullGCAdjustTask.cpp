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
#include "gc/g1/g1CollectedHeap.hpp"
#include "gc/g1/g1ConcurrentMarkBitMap.inline.hpp"
#include "gc/g1/g1FullCollector.inline.hpp"
#include "gc/g1/g1FullGCAdjustTask.hpp"
#include "gc/g1/g1FullGCCompactionPoint.hpp"
#include "gc/g1/g1FullGCMarker.hpp"
#include "gc/g1/g1FullGCOopClosures.inline.hpp"
#include "gc/g1/heapRegion.inline.hpp"
#include "gc/g1/g1TeraBackRefRemSet.hpp"
#include "gc/shared/gcTraceTime.inline.hpp"
#include "gc/shared/referenceProcessor.hpp"
#include "gc/shared/weakProcessor.inline.hpp"
#include "gc/teraHeap/teraHeap.inline.hpp"
#include "logging/log.hpp"
#include "memory/iterator.inline.hpp"
#include "runtime/atomic.hpp"
#include "runtime/os.hpp"

#ifdef TERA_DBG_VERIFY_CT
// TODO: remove
class G1BackwardReportClosure : public BasicOopIterateClosure {
  oop _obj;
  uint _worker_id;

  template <class T> inline void report(T* p);
public:
  G1BackwardReportClosure(oop obj, uint worker_id) : _obj(obj), _worker_id(worker_id) { }
  template <class T> void do_oop_work(T* p) { 
    oop field = cast_to_oop(p);
    if (!Universe::teraHeap()->is_in_h2(field) && !Universe::teraHeap()->is_in_h2(field->forwardee())) {
      stdprint << "From thread <" << _worker_id << "> obj " << _obj
        << " has back-ref " << field->forwardee() << "\n";
    }
  }
  virtual void do_oop(oop* p) { do_oop_work(p); }
  virtual void do_oop(narrowOop* p) { do_oop_work(p); }

  virtual ReferenceIterationMode reference_iteration_mode() { return DO_FIELDS; }
};
#endif // TERA_DEBUG

#ifdef TERA_DBG_VERIFY_CT
// TODO: remove
class G1ValidateDirtyCardsClosure : public BasicOopIterateClosure {
  oop _h1_obj;
  uint _worker_id;

  template <class T> inline void report(T* p);
public:
  G1ValidateDirtyCardsClosure(oop h1_obj, uint worker_id) : _h1_obj(h1_obj), _worker_id(worker_id) { }

  template <class T> void do_oop_work(T* p) { 
    T heap_oop = RawAccess<>::oop_load(p);
    if (CompressedOops::is_null(heap_oop)) return;
    oop obj = CompressedOops::decode_not_null(heap_oop);
    if (!Universe::teraHeap()->is_in_h2(obj) && !Universe::teraHeap()->is_in_h2(obj->forwardee())) {
      size_t diff = (HeapWord*) p - cast_from_oop<HeapWord*>(_h1_obj);
      HeapWord *h2_field_addr = cast_from_oop<HeapWord *>(_h1_obj->forwardee()) + diff;
      CardTable::CardValue card = *G1CollectedHeap::heap()->th_card_table()->byte_for(h2_field_addr);

      if (card == CardTable::clean_card_val()) {
        stdprint << "ERROR: " << "Card for field " << h2_field_addr << "is not dirty! (" << card << ")" << "\n";
      }
    }
  }

  virtual void do_oop(oop* p) { do_oop_work(p); }
  virtual void do_oop(narrowOop* p) { do_oop_work(p); }

  virtual ReferenceIterationMode reference_iteration_mode() { return DO_FIELDS; }
};
#endif // TERA_DEBUG

#ifdef TERA_CARDS
// Target bitmap: records the fields of an object that moves to H2 and
// point to H1, after they are adjusted. The slot is the field in the H2
// copy
class G1TeraRecordMovedClosure : public BasicOopIterateClosure {
  const char* const _from;   // the object, where it is now
  char* const       _to;     // its H2 copy
  const uint        _worker_id;

  template <class T> void do_oop_work(T* p) {
    const oop o = RawAccess<>::oop_load(p);
    if (o != NULL && !Universe::teraHeap()->is_in_h2(o)) {
      G1TeraBackRefs::record_full_gc(_worker_id, _to + ((const char*) p - _from), o);
    }
  }

public:
  G1TeraRecordMovedClosure(oop from, oop to, uint worker_id) :
    _from((const char*) cast_from_oop<HeapWord*>(from)),
    _to((char*) cast_from_oop<HeapWord*>(to)), _worker_id(worker_id) { }

  virtual void do_oop(oop* p)       { do_oop_work(p); }
  virtual void do_oop(narrowOop* p) { do_oop_work(p); }
  virtual ReferenceIterationMode reference_iteration_mode() { return DO_FIELDS; }
};
#endif

class G1AdjustLiveClosure : public StackObj {
  G1AdjustClosure* _adjust_closure;
  uint worker_id;
public:
  G1AdjustLiveClosure(G1AdjustClosure* cl) :
    _adjust_closure(cl), worker_id(-1) { }

  G1AdjustLiveClosure(G1AdjustClosure* cl, uint id) :
    _adjust_closure(cl), worker_id(id) { }

  size_t apply(oop object) {
    size_t res = 0;

    if (EnableTeraHeap && Universe::teraHeap()->is_in_h2(object->forwardee())) {
      Universe::teraHeap()->thread_enable_groups(worker_id, cast_from_oop<HeapWord*>(object), cast_from_oop<HeapWord*>(object->forwardee()));

    #ifdef TERA_DBG_VERIFY_CT
      G1BackwardReportClosure report_cl(object->forwardee(), worker_id);
      object->oop_iterate_size(&report_cl);
    #endif // TERA_DEBUG

      res = object->oop_iterate_size(_adjust_closure);

#ifdef TERA_CARDS
      if (G1TeraBackRefs::is_enabled() && G1TeraBackRefs::is_full_gc_recording()) {
        G1TeraRecordMovedClosure rec(object, object->forwardee(), worker_id);
        object->oop_iterate(&rec);
      }
#endif

    #ifdef TERA_DBG_VERIFY_CT
      G1ValidateDirtyCardsClosure card_cl(object, worker_id);
      object->oop_iterate(&card_cl);
    #endif // TERA_DEBUG

      Universe::teraHeap()->thread_disable_groups(worker_id);
    } else {
      res = object->oop_iterate_size(_adjust_closure);
    }

    return res;
  }
};

class G1AdjustRegionClosure : public HeapRegionClosure {
  G1FullCollector* _collector;
  G1CMBitMap* _bitmap;
  uint _worker_id;
 public:
  G1AdjustRegionClosure(G1FullCollector* collector, uint worker_id) :
    _collector(collector),
    _bitmap(collector->mark_bitmap()),
    _worker_id(worker_id) { }

  bool do_heap_region(HeapRegion* r) {
    G1AdjustClosure cl(_collector, _worker_id);
    if (r->is_humongous()) {
      // Special handling for humongous regions to get somewhat better
      // work distribution.
      oop obj = cast_to_oop(r->humongous_start_region()->bottom());

      Universe::teraHeap()->thread_enable_groups(_worker_id, cast_from_oop<HeapWord*>(obj), cast_from_oop<HeapWord*>(obj->forwardee()));
      obj->oop_iterate(&cl, MemRegion(r->bottom(), r->top()));
      Universe::teraHeap()->thread_disable_groups(_worker_id);
#ifdef TERA_CARDS
      // A humongous object that moves to H2: its fields are back references
      if (G1TeraBackRefs::is_enabled() && G1TeraBackRefs::is_full_gc_recording() &&
          EnableTeraHeap && obj->is_forwarded() && Universe::teraHeap()->is_in_h2(obj->forwardee())) {
        G1TeraRecordMovedClosure rec(obj, obj->forwardee(), _worker_id);
        obj->oop_iterate(&rec, MemRegion(r->bottom(), r->top()));
      }
#endif
    } else if (!r->is_closed_archive() && !r->is_free()) {
      // Closed archive regions never change references and only contain
      // references into other closed regions and are always live. Free
      // regions do not contain objects to iterate. So skip both.
      G1AdjustLiveClosure adjust(&cl, _worker_id);
      r->apply_to_marked_objects(_bitmap, &adjust);
    }
    return false;
  }
};

// Adjust one H2 slot with a backward reference to H1
static void adjust_back_ref(TeraHeap* th, G1AdjustClosure* cl, uint worker_id, oop* obj) {
#ifdef TERA_DBG_PHASES
  {
    stdprint << "### Phase 3 Adjusting backrefs obj " << *obj << "\n";
  }
#endif // DEBUG

  // The H2 field with a backward reference to H1 is in a reclaimed
  // region with dead objects so skip it.
  if (th->is_in_reclaimed_region((char *) obj)) {
    return;
  }

  th->thread_enable_groups(worker_id, NULL, (HeapWord*) obj);
  cl->do_oop(obj);
#ifdef TERA_CARDS
  // Target bitmap: the slot and the new address of its object
  if (G1TeraBackRefs::is_enabled() && G1TeraBackRefs::is_full_gc_recording()) {
    G1TeraBackRefs::record_full_gc(worker_id, obj, *obj);
  }
#endif
  th->thread_disable_groups(worker_id);
}

G1FullGCAdjustTask::G1FullGCAdjustTask(G1FullCollector* collector) :
    G1FullGCTask("G1 Adjust", collector),
    _root_processor(G1CollectedHeap::heap(), collector->workers()),
    _references_done(false),
    _weak_proc_task(collector->workers()),
    _hrclaimer(collector->workers()),
    _adjust(collector, -1) {
  // Need cleared claim bits for the roots processing
  ClassLoaderDataGraph::clear_claimed_marks();
}

void G1FullGCAdjustTask::work(uint worker_id) {
  Ticks start = Ticks::now();
  ResourceMark rm;

  G1AdjustClosure _adjust_cl(collector(), worker_id);

  // Adjust backward references: the sorted slots (TeraFullGCUseBackRefSets),
  // in chunks claimed in address order; otherwise each worker drains the
  // adjust stacks worker_id, worker_id + n, ...
  if (EnableTeraHeap) {
    TeraHeap* th = Universe::teraHeap();
    const jlong t0 = TeraHeapStatistics ? os::javaTimeNanos() : 0;
    if (th->h2_has_adjust_slots()) {
      oop** begin;
      oop** end;
      while (th->h2_claim_adjust_chunk(&begin, &end)) {
        for (oop** p = begin; p < end; p++) {
          adjust_back_ref(th, &_adjust_cl, worker_id, *p);
        }
      }
    } else {
      for (uint s = worker_id; s < th->h2_num_fgc_stacks(); s += collector()->workers()) {
        for (oop* obj = th->h2_pop_back_ref_to_adjust(s); obj != NULL;
             obj = th->h2_pop_back_ref_to_adjust(s)) {
          adjust_back_ref(th, &_adjust_cl, worker_id, obj);
        }
      }
    }
    if (TeraHeapStatistics) {
      th->h2_set_adjust_ms(worker_id, (os::javaTimeNanos() - t0) / (double) NANOSECS_PER_MILLISEC);
    }
  }

  // Adjust preserved marks first since they are not balanced.
  G1FullGCMarker* marker = collector()->marker(worker_id);
  marker->preserved_stack()->adjust_during_full_gc();

  // Adjust the weak roots.
  if (!Atomic::cmpxchg(&_references_done, false, true)) {
    G1CollectedHeap::heap()->ref_processor_stw()->weak_oops_do(&_adjust_cl);
  }

  AlwaysTrueClosure always_alive;
  _weak_proc_task.work(worker_id, &always_alive, &_adjust_cl);

  CLDToOopClosure adjust_cld(&_adjust_cl, ClassLoaderData::_claim_strong);
  CodeBlobToOopClosure adjust_code(&_adjust_cl, CodeBlobToOopClosure::FixRelocations);
  _root_processor.process_all_roots(&_adjust_cl, &adjust_cld, &adjust_code);

  // Now adjust pointers region by region
  G1AdjustRegionClosure blk(collector(), worker_id);
  G1CollectedHeap::heap()->heap_region_par_iterate_from_worker_offset(&blk, &_hrclaimer, worker_id);
  log_task("Adjust task", worker_id, start);
}
