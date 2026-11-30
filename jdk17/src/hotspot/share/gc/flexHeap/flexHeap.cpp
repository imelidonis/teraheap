#include "gc/flexHeap/flexHeap.hpp"
#include "gc/shared/gc_globals.hpp"

FlexHeap *FlexHeap::_flexheap = NULL;

FlexHeap::FlexHeap(FlexHeapStateMachine *fsm, uint conc_gc_thr_count, uint conc_ref_thr_count) {
  assert(EnableFlexHeap, "must be");
  dynamic_resizing_policy =
    new FlexHeapDynamicResizingPolicy(fsm, conc_gc_thr_count, conc_ref_thr_count);
}

FlexHeap::~FlexHeap() {
  delete dynamic_resizing_policy;
}


FlexHeap *FlexHeap::flexheap() {
  assert(_flexheap != NULL, "FlexHeap not initialized!");
  return _flexheap;
}

void FlexHeap::initialize(FlexHeapStateMachine *fsm, uint conc_gc_thr_count, uint conc_ref_thr_count) {
  if (EnableFlexHeap) {
    assert(_flexheap == NULL, "already initialized!");
    _flexheap = new FlexHeap(fsm, conc_gc_thr_count, conc_ref_thr_count);
  }
}

FlexHeapDynamicResizingPolicy *FlexHeap::get_resizing_policy() {
  return dynamic_resizing_policy;
}

