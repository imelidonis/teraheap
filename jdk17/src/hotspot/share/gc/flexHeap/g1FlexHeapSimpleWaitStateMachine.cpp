#include "gc/flexHeap/g1FlexHeapSimpleWaitStateMachine.hpp"
#include "gc/g1/g1CollectedHeap.hpp"
#include "gc/g1/g1Policy.hpp"
#include "gc/g1/g1IHOPControl.hpp"
#include "gc/shared/gc_globals.hpp"
#include "runtime/os.hpp"

#include <float.h>

static double change_percent(double cur, double prev) {
  if (cur == 0.0) return (prev == 0.0) ? 0.0 : -DBL_MAX;
  return (cur - prev) / cur;
}

G1FlexHeapSimpleWaitStateMachine::G1FlexHeapSimpleWaitStateMachine() {
  has_io_factor = FlexNegligibleIOFactor > 0.0;

  _gc_history = NEW_C_HEAP_ARRAY(double, FlexIntervalHistoryAmount, mtGC);
  _io_history = NEW_C_HEAP_ARRAY(double, FlexIntervalHistoryAmount, mtGC);

  memset(_gc_history, 0, FlexIntervalHistoryAmount * sizeof(double));
  memset(_io_history, 0, FlexIntervalHistoryAmount * sizeof(double));
}

G1FlexHeapSimpleWaitStateMachine::~G1FlexHeapSimpleWaitStateMachine() {
  FREE_C_HEAP_ARRAY(double, _gc_history);
  FREE_C_HEAP_ARRAY(double, _io_history);
}

void G1FlexHeapSimpleWaitStateMachine::state_wait_after_grow(FlexState *cur_state,
							 FlexAction *cur_action,
							 double gc_time_ms,
							 double io_time_ms) {

  G1CollectedHeap* g1h = G1CollectedHeap::heap();
  size_t conc_mark_start_threshold = g1h->policy()->get_ihop_control()->get_conc_mark_start_threshold();
  size_t used_bytes = g1h->non_young_capacity_bytes();
  const size_t unused = g1h->unused_committed_regions_in_bytes();
  const size_t capacity = g1h->capacity();
  const size_t used = capacity - unused;
  bool ihop = false;

  if (conc_mark_start_threshold != 0) {
    ihop = ((double) used_bytes / conc_mark_start_threshold < 1.0);
  }

  bool is_delay_decreased = (gc_time_ms + io_time_ms) < delay_before_action;

  double gc_change_percent = change_percent(gc_time_ms, previous_interval_gc);
  double io_change_percent = change_percent(io_time_ms, previous_interval_io);
  bool overhead_increased = (gc_change_percent >= 0) || (io_change_percent >= 0);
  bool gc_increased = (gc_change_percent > io_change_percent);

  bool io_negligible = has_io_factor && (io_time_ms * FlexNegligibleIOFactor < gc_time_ms);

  bool under_h1_max_limit = g1h->capacity() < g1h->max_capacity();
  bool exceed_h1_max_limit = !under_h1_max_limit;

  previous_interval_io = io_time_ms;
  previous_interval_gc = gc_time_ms;
  delay_before_action = gc_time_ms + io_time_ms;

  #ifdef FLEXHEAP_DEBUG
    fprintf(stderr, "in state_wait_after_grow gc is %.2f, io is %.2f\n", gc_time_ms, io_time_ms);
    fprintf(stderr, "gc_percent_change is %.2f, io_percent_change_is %.2f, overhead_increased is %s ihop is %s no_action_intervals = %d\n",
        gc_change_percent,
        io_change_percent,
        overhead_increased ? "true" : "false",
	ihop ? "true" : "false" , no_action_intervals);
  #endif

  if (!is_delay_decreased && overhead_increased) {
    gc_increased = gc_increased || (has_io_factor && io_negligible && (gc_time_ms > io_time_ms));

    if (gc_increased) {
      *cur_state = FlexState::S_WAIT_GROW;
      *cur_action = exceed_h1_max_limit ? FlexAction::WAIT_AFTER_GROW : FlexAction::GROW_HEAP;
      last_action = *cur_action;
    } else {
      *cur_state =  (used > (capacity * 0.95)) ? FlexState::S_WAIT_GROW : FlexState::S_WAIT_SHRINK;
      *cur_action = (used > (capacity * 0.95)) ? FlexAction::WAIT_AFTER_GROW : FlexAction::SHRINK_HEAP;
      last_action = *cur_action;
    }
    return;
  }

  if (!ihop && under_h1_max_limit) {
    *cur_state = FlexState::S_WAIT_GROW;
    *cur_action = FlexAction::GROW_HEAP;
    last_action = *cur_action;
    return;
  }

  *cur_state = FlexState::S_NO_ACTION;
  *cur_action = FlexAction::NO_ACTION;

  return;
}

void G1FlexHeapSimpleWaitStateMachine::state_wait_after_shrink(FlexState *cur_state,
							   FlexAction *cur_action,
							   double gc_time_ms,
							   double io_time_ms) {

  G1CollectedHeap* g1h = G1CollectedHeap::heap();
  size_t conc_mark_start_threshold = g1h->policy()->get_ihop_control()->get_conc_mark_start_threshold();
  size_t used_bytes = g1h->non_young_capacity_bytes();
  const size_t unused = g1h->unused_committed_regions_in_bytes();
  const size_t capacity = g1h->capacity();
  const size_t used = capacity - unused;
  bool ihop = false;

  if (conc_mark_start_threshold != 0) {
    ihop = ((double) used_bytes / conc_mark_start_threshold < 1.0);
  }

  bool is_delay_decreased = (gc_time_ms + io_time_ms) < delay_before_action;

  double gc_change_percent = change_percent(gc_time_ms, previous_interval_gc);
  double io_change_percent = change_percent(io_time_ms, previous_interval_io);
  bool overhead_increased = (gc_change_percent >= 0) || (io_change_percent >= 0);
  bool gc_increased = (gc_change_percent > io_change_percent);

  bool io_negligible = has_io_factor && (io_time_ms * FlexNegligibleIOFactor < gc_time_ms);

  bool exceed_h1_max_limit = g1h->capacity() >= g1h->max_capacity();

  previous_interval_io = io_time_ms;
  previous_interval_gc = gc_time_ms;
  delay_before_action = gc_time_ms + io_time_ms;


#ifdef FLEXHEAP_DEBUG
  fprintf(stderr, "in state_wait_after_shrink gc is %.2f, io is %.2f\n", gc_time_ms, io_time_ms);
  fprintf(stderr, "gc_percent_change is %.2f, io_percent_change_is %.2f, overhead_increased is %s ihop is %s no_action_intervals is %d\n",
          gc_change_percent,
          io_change_percent,
          overhead_increased ? "true" : "false",
          ihop ? "true" : "false" , no_action_intervals);
#endif

  if (!is_delay_decreased && overhead_increased) {
    gc_increased = gc_increased || (has_io_factor && io_negligible && (gc_time_ms > io_time_ms));

    if (gc_increased) {
      *cur_state = FlexState::S_WAIT_GROW;
      *cur_action = exceed_h1_max_limit ? FlexAction::WAIT_AFTER_GROW : FlexAction::GROW_HEAP;
      last_action = FlexAction::GROW_HEAP;
    } else {
      *cur_state = (used > (capacity * 0.90)) ? FlexState::S_WAIT_GROW : FlexState::S_WAIT_SHRINK;
      *cur_action = (used > (capacity * 0.90)) ? FlexAction::GROW_HEAP : FlexAction::SHRINK_HEAP;
      last_action = *cur_action;
    }
    return;
  }

  size_t cur_rss = read_cgroup_mem_stats(false);
  size_t cur_cache = read_cgroup_mem_stats(true);
  bool ioslack = ((cur_rss + cur_cache) < (FlexDRAMLimit * 0.8));

  if (ioslack) {
    *cur_state = FlexState::S_WAIT_SHRINK;
    *cur_action = FlexAction::IOSLACK;
    return;
  }

  if (!ioslack && (used < (capacity * 0.90))) {
    *cur_state = FlexState::S_WAIT_SHRINK;
    *cur_action = FlexAction::SHRINK_HEAP;
    last_action = *cur_action;
    return;
  }

  *cur_state = FlexState::S_NO_ACTION;
  *cur_action = FlexAction::NO_ACTION;
}

void G1FlexHeapSimpleWaitStateMachine::state_no_action(FlexState *cur_state,
						   FlexAction *cur_action,
						   double gc_time_ms,
						   double io_time_ms) {

  bool is_delay_decreased = (gc_time_ms + io_time_ms) < delay_before_action;
  double gc_change_percent = change_percent(gc_time_ms, previous_interval_gc);
  double io_change_percent = change_percent(io_time_ms, previous_interval_io);

  delay_before_action = gc_time_ms + io_time_ms;
  previous_interval_io = io_time_ms;
  previous_interval_gc = gc_time_ms;


  if (is_delay_decreased) {
    *cur_state = FlexState::S_NO_ACTION;
    *cur_action = FlexAction::NO_ACTION;
    return;
  }

  G1CollectedHeap *g1h = G1CollectedHeap::heap();

  bool overhead_increased = (gc_change_percent < 0 && io_change_percent < 0) ? false : true;
  bool gc_increased = (gc_change_percent > io_change_percent);

  const size_t unused = g1h->unused_committed_regions_in_bytes();
  const size_t capacity = g1h->capacity();
  const size_t used = capacity - unused;

  bool io_negligible = has_io_factor && (io_time_ms * FlexNegligibleIOFactor < gc_time_ms);

  bool exceed_h1_max_limit = g1h->capacity() >= g1h->max_capacity();

  if (!is_delay_decreased && overhead_increased) {
    gc_increased = gc_increased || (has_io_factor && io_negligible && (gc_time_ms > io_time_ms));

    if (gc_increased) {
      *cur_state = FlexState::S_WAIT_GROW;
      *cur_action = exceed_h1_max_limit ? FlexAction::WAIT_AFTER_GROW : FlexAction::GROW_HEAP;
      last_action = FlexAction::GROW_HEAP;
    } else {
      *cur_state = (used > (capacity * 0.90)) ? FlexState::S_WAIT_GROW : FlexState::S_WAIT_SHRINK;
      *cur_action = (used > (capacity * 0.90)) ? FlexAction::GROW_HEAP : FlexAction::SHRINK_HEAP;
      last_action = *cur_action;
    }
    return;
  }

  *cur_state = FlexState::S_NO_ACTION;
  *cur_action = FlexAction::NO_ACTION;
}

void G1FlexHeapSimpleWaitStateMachine::analyze_history(FlexState *cur_state_hist, FlexAction *cur_action_hist, double *avg_gc_time, double *avg_io_time) {
  double sum_gc_time = 0.0;
  double sum_io_time = 0.0;

  uintx history_counter = FlexIntervalHistoryAmount;

  for (uintx i = 0; i < FlexIntervalHistoryAmount; ++i) {
    #ifdef FLEXHEAP_DEBUG
      fprintf(stderr, "gc_history[%ld] = %f\n", i, _gc_history[i]);
      fprintf(stderr, "io_history[%ld] = %f\n", i, _io_history[i]);
    #endif

    if (_gc_history[i] == 0 && _io_history[i] == 0) {
      history_counter--;
    }

    sum_gc_time += _gc_history[i];
    sum_io_time += _io_history[i];
  }

  if (history_counter) {
    *avg_gc_time = sum_gc_time / history_counter;
    *avg_io_time = sum_io_time / history_counter;
  } else {
    *avg_gc_time = 0.0;
    *avg_io_time = 0.0;
  }

  #ifdef FLEXHEAP_DEBUG
    fprintf(stderr, "Historical Analysis (Averages over %u intervals):\n", FlexIntervalHistoryAmount);
    fprintf(stderr, "  Avg GC Time: %.2fms, Avg IO Time: %.2fms at timestamp = %.6f\n", *avg_gc_time, *avg_io_time, os::elapsedTime());
  #endif
}

void G1FlexHeapSimpleWaitStateMachine::fsm(FlexState *cur_state,
				       FlexAction *cur_action,
				       double gc_time_ms,
				       double io_time_ms) {
  double avg_gc_time = 0;
  double avg_io_time = 0;

  _gc_history[history_index] = gc_time_ms;
  _io_history[history_index] = io_time_ms;
  history_index = (history_index + 1) % FlexIntervalHistoryAmount;

  analyze_history(cur_state, cur_action, &avg_gc_time, &avg_io_time);

  switch (*cur_state) {
    case FlexState::S_WAIT_GROW:
      state_wait_after_grow(cur_state, cur_action, avg_gc_time, avg_io_time);
      break;

    case FlexState::S_WAIT_SHRINK:
      state_wait_after_shrink(cur_state, cur_action, avg_gc_time, avg_io_time);
      break;

    case FlexState::S_NO_ACTION:
      state_no_action(cur_state, cur_action, avg_gc_time, avg_io_time);
      break;

    default:
      break;
  }
}

