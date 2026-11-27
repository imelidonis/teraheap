#ifndef SHARE_GC_FLEXHEAP_G1FLEXHEAPSIMPLEWAITSTATEMACHINE_HPP
#define SHARE_GC_FLEXHEAP_G1FLEXHEAPSIMPLEWAITSTATEMACHINE_HPP

#include "gc/flexHeap/flexHeapStateMachine.hpp"

class G1FlexHeapSimpleWaitStateMachine : public FlexHeapStateMachine {
private:

  bool has_io_factor = false;

  double delay_before_action = 0;
  double previous_interval_gc = 0;
  double previous_interval_io = 0;
  FlexAction last_action = FlexAction::GROW_HEAP;
  unsigned no_action_intervals = 0;

  double* _gc_history;
  double* _io_history;
  int history_index = 0;

  void analyze_history(FlexState *cur_state_hist, FlexAction *cur_action_hist, double *avg_gc_time, double *avg_io_time);

public:

  G1FlexHeapSimpleWaitStateMachine();
  ~G1FlexHeapSimpleWaitStateMachine();

  virtual void fsm(FlexState *cur_state, FlexAction *cur_action, double gc_time_ms, double io_time_ms);
  virtual void state_wait_after_grow(FlexState *cur_state, FlexAction *cur_action, double gc_time_ms, double io_time_ms);
  virtual void state_wait_after_shrink(FlexState *cur_state, FlexAction *cur_action, double gc_time_ms, double io_time_ms);
  virtual void state_no_action(FlexState *cur_state, FlexAction *cur_action, double gc_time_ms, double io_time_ms);
};

#endif // SHARE_GC_FLEXHEAP_G1FLEXHEAPSIMPLEWAITSTATEMACHINE_HPP

