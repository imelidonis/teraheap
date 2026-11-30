#ifndef SHARE_GC_FLEXHEAP_FLEXHEAP_HPP
#define SHARE_GC_FLEXHEAP_FLEXHEAP_HPP

#include "memory/allocation.hpp"
#include "memory/sharedDefines.h"
#include "gc/flexHeap/flexHeapDynamicResizingPolicy.hpp"

class FlexHeap: public CHeapObj<mtInternal> {
private:
  static FlexHeap *_flexheap;

  FlexHeapDynamicResizingPolicy *dynamic_resizing_policy;

public:
  FlexHeap(FlexHeapStateMachine *fsm, uint conc_gc_thr_count, uint conc_ref_thr_count);
  ~FlexHeap();

  static FlexHeap *flexheap();
  static void initialize(FlexHeapStateMachine *fsm, uint conc_gc_thr_count, uint conc_ref_thr_count);

  FlexHeapDynamicResizingPolicy *get_resizing_policy();
};

#endif // SHARE_GC_FLEXHEAP_FLEXHEAP_HPP
