#include "gc/flexHeap/flexHeapDynamicResizingPolicy.hpp"
#include "runtime/os.hpp"
#include "gc/g1/g1CollectedHeap.hpp"

#include <ioWait.hpp>

class FlexHeapStateMachine;

// GrowH1 action
void FlexHeapDynamicResizingPolicy::action_grow_heap(bool remark_phase) {
  G1CollectedHeap* g1h = G1CollectedHeap::heap();

  should_grow = true;
  g1h->resize_heap_if_necessary();
  if (remark_phase) {
    g1h->uncommit_regions_if_necessary();
  }

  should_grow = false;
}

// ShrinkH1 action
void FlexHeapDynamicResizingPolicy::action_shrink_heap() {
  G1CollectedHeap *g1h = G1CollectedHeap::heap();

  should_shrink = true;

  g1h->resize_heap_if_necessary();
  g1h->uncommit_regions_if_necessary();

  should_shrink = false;
}

// Save the history of the GC and iowait overheads. We maintain two
// ring buffers (one for GC and one for iowait) and update these
// buffers with the new values for GC cost and IO overhead.
void FlexHeapDynamicResizingPolicy::history(double gc_time_ms, double iowait_time_ms) {
  static int index = 0;

  hist_gc_time[index % GC_HIST_SIZE] = gc_time_ms;
  hist_iowait_time[index % IO_HIST_SIZE] = iowait_time_ms;

  index++;
}

// Calculate the average of gc and io costs and return their values.
// We use these values to determine the next actions.
void FlexHeapDynamicResizingPolicy::calculate_gc_io_costs(double *avg_gc_time_ms, double *avg_io_time_ms) {
  history(cpu_usage->calculate_cpu_total_gc_time(), iowait_time_ms);

  *avg_gc_time_ms = calc_avg_time(hist_gc_time, GC_HIST_SIZE);
  *avg_io_time_ms = calc_avg_time(hist_iowait_time, IO_HIST_SIZE);
}

// Find the average of the array elements
double FlexHeapDynamicResizingPolicy::calc_avg_time(double *arr, int size) {
  double sum = 0;

  for (int i = 0; i < size; i++) {
    sum += arr[i];
  }

  return (double) sum / size;
}

#ifdef FLEXHEAP_DEBUG

void FlexHeapDynamicResizingPolicy::print_state_action() {
  fprintf(stderr, "STATE = %s\n", to_string(cur_state));
  fprintf(stderr, "ACTION = %s\n", to_string(cur_action));
}

// Print counters
void FlexHeapDynamicResizingPolicy::debug_print(double avg_iowait_time, double avg_gc_time, double interval,
                                                double cur_iowait_time, double cur_gc_time) {
  fprintf(stderr, "avg_iowait_time_ms = %lf\n", avg_iowait_time);
  fprintf(stderr, "avg_gc_time_ms = %lf\n", avg_gc_time);
  fprintf(stderr, "cur_iowait_time_ms = %lf\n", cur_iowait_time);
  fprintf(stderr, "cur_gc_time_ms = %lf\n", cur_gc_time);
  fprintf(stderr, "interval = %lf\n", interval);
}

#endif // FLEXHEAP_DEBUG

FlexHeapDynamicResizingPolicy::FlexHeapDynamicResizingPolicy(FlexHeapStateMachine *fsm,
                                                             uint conc_gc_thr_count,
                                                             uint conc_ref_thr_count) {
  flex_fsm = fsm;
  cur_state = FlexState::S_NO_ACTION;
  cur_action = FlexAction::NO_ACTION;
  prev_action = FlexAction::NO_ACTION;

  interval_window_start_time = os::elapsedTime();
  gc_time = 0;
  full_gc_timer = 0;
  iowait_time_ms = 0;

  should_grow = false;
  should_shrink = false;
  interval_open = false;

  cpu_usage = new FlexCPUUsage(conc_gc_thr_count, conc_ref_thr_count);

  memset(hist_gc_time, 0, GC_HIST_SIZE * sizeof(double));
  memset(hist_iowait_time, 0, IO_HIST_SIZE * sizeof(double));

  ebpf_start();
}

FlexHeapDynamicResizingPolicy::~FlexHeapDynamicResizingPolicy() {
  delete flex_fsm;
  delete cpu_usage;

  ebpf_stop();
}

void FlexHeapDynamicResizingPolicy::record_mutator_thread_id(pid_t tid) {
  cpu_usage->incr_mutator_threads();
  ebpf_add_tid(tid);
}

void FlexHeapDynamicResizingPolicy::register_stw_pause(double time) {
  cpu_usage->calculate_stw_pauses(time);
}

void FlexHeapDynamicResizingPolicy::register_refinement_threads_timers(int worker_id, bool start) {
  if (start) {
    cpu_usage->start_refinement_thr_timers(worker_id);
    return;
  }

  cpu_usage->read_refinement_thr_cpu_time(worker_id);
}

void FlexHeapDynamicResizingPolicy::register_concurrent_gc_threads_timers(int worker_id, bool start) {
  if (start) {
    cpu_usage->start_conc_gc_thr_timers(worker_id);
    return;
  }

  cpu_usage->read_conc_gc_thr_cpu_time(worker_id);
}

void FlexHeapDynamicResizingPolicy::start_full_gc_timer() {
  full_gc_timer = os::elapsedTime();
}

void FlexHeapDynamicResizingPolicy::end_full_gc_timer() {
  register_stw_pause(os::elapsedTime() - full_gc_timer);
}

void FlexHeapDynamicResizingPolicy::start_interval_stats() {
#ifdef FLEXHEAP_DEBUG
  fprintf(stderr, "\n--------------------starting interval timer and cpu stats-------------------\n\n");
#endif

  interval_open = true;

  interval_window_start_time = os::elapsedTime();
  gc_time = 0;

  ebpf_enable_tracking();
}

void FlexHeapDynamicResizingPolicy::end_interval_stats() {
  if (!interval_open)
    return;

  interval = (os::elapsedTime() - interval_window_start_time);
  cpu_usage->set_interval(interval);

  iowait_time_ms = MIN2(ebpf_disable_tracking(), interval * MILLIUNITS * os::active_processor_count());

  interval_open = false;

#ifdef FLEXHEAP_DEBUG
  fprintf(stderr, "\n-------------------ending interval timer %.6f and cpu stats----------------------\n\n", interval);
#endif
}

void FlexHeapDynamicResizingPolicy::dram_repartition(bool remark_phase) {
  double avg_gc_time_ms, avg_io_time_ms;

  calculate_gc_io_costs(&avg_gc_time_ms, &avg_io_time_ms);

#ifdef FLEXHEAP_DEBUG
  fprintf(stderr, "[FlexHeapDynamicResizingPolicy::dram_repartition() avg gc time ms %f, avg io time ms %f\n", avg_gc_time_ms, avg_io_time_ms);
#endif

  flex_fsm->fsm(&cur_state, &cur_action, avg_gc_time_ms, avg_io_time_ms);

#ifdef FLEXHEAP_DEBUG
  print_state_action();
#endif

  switch (cur_action) {
    case FlexAction::SHRINK_HEAP:
      action_shrink_heap();
      break;

    case FlexAction::GROW_HEAP:
      action_grow_heap(remark_phase);
      break;

    default:
      /* No-Op */
      break;
  }

  prev_action = cur_action;

  start_interval_stats();
}

