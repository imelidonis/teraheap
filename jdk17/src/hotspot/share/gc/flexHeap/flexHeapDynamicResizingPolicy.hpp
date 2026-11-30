#ifndef SHARE_GC_FLEXHEAP_FLEXHEAPDYNAMICRESIZINGPOLICY_HPP
#define SHARE_GC_FLEXHEAP_FLEXHEAPDYNAMICRESIZINGPOLICY_HPP

#include "gc/flexHeap/flexHeapStateMachine.hpp"
#include "gc/flexHeap/flexCPUUsage.hpp"
#include "memory/sharedDefines.h"

#define IO_HIST_SIZE 5
#define GC_HIST_SIZE 1

class FlexHeapDynamicResizingPolicy : public CHeapObj<mtInternal> {

  // FlexHeap State Machine
  FlexHeapStateMachine *flex_fsm;
  FlexState cur_state;
  FlexAction cur_action;
  FlexAction prev_action;

  // Times
  double interval_window_start_time;  //< Window start time
  double interval;                    //< Interval of the window
  double gc_time;                     //< Total gc time for the interval of the window
  double full_gc_timer;
  double iowait_time_ms;              //< iowait time

  // Info
  bool should_shrink;
  bool should_grow;
  bool interval_open;

  // CPU Utilization
  FlexCPUUsage *cpu_usage;

  // History
  double hist_gc_time[GC_HIST_SIZE];  //< History of the gc time in
                                      // previous intervals
  double hist_iowait_time[IO_HIST_SIZE]; //< History of the iowait time in
                                      // previous intervals

  // == Actions

  // GrowH1 action
  void action_grow_heap(bool remark_phase);

  // ShrinkH1 action
  void action_shrink_heap();

  // == Updates

  // Save the history of the GC and iowait overheads. We maintain two
  // ring buffers (one for GC and one for iowait) and update these
  // buffers with the new values for GC cost and IO overhead.
  void history(double gc_time_ms, double iowait_time_ms);

  // == Utility

  // Calculate the average of gc and io costs and return their values.
  // We use these values to determine the next actions.
  void calculate_gc_io_costs(double *avg_gc_time_ms, double *avg_io_time_ms);

  // Find the average of the array elements
  double calc_avg_time(double *arr, int size);

#ifdef FLEXHEAP_DEBUG

  // == Debug

  void print_state_action();

  // Print counters
  void debug_print(double avg_iowait_time, double avg_gc_time, double interval,
                   double cur_iowait_time, double cur_gc_time);

#endif // FLEXHEAP_DEBUG

public:
  FlexHeapDynamicResizingPolicy(FlexHeapStateMachine *fsm,
                                uint conc_gc_thr_count,
                                uint conc_ref_thr_count);
  virtual ~FlexHeapDynamicResizingPolicy();

  bool should_shrink_heap() { return should_shrink; }
  bool should_grow_heap() { return should_grow; }

  // == Setup

  void record_mutator_thread_id(pid_t tid);
  void register_stw_pause(double time);
  void register_refinement_threads_timers(int worker_id, bool start);
  void register_concurrent_gc_threads_timers(int worker_id, bool start);

  // == Timers

  void start_full_gc_timer();
  void end_full_gc_timer();

  void start_interval_stats();
  void end_interval_stats();

  // == FlexHeap repartion Heap/PCache

  void dram_repartition(bool remark_phase = false);
};

#endif // SHARE_GC_FLEXHEAP_FLEXHEAPDYNAMICRESIZINGPOLICY_HPP

