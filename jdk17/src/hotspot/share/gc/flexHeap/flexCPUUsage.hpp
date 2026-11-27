#ifndef SHARE_GC_FLEXHEAP_FLEXCPUUSAGE_HPP
#define SHARE_GC_FLEXHEAP_FLEXCPUUSAGE_HPP

#include "memory/allocation.hpp"
#include "memory/sharedDefines.h"

class FlexCPUUsage : public CHeapObj<mtInternal> {
private:

  uint conc_gc_thr_count;   //< Concurrent GC Threads count
  uint conc_ref_thr_count;  //< Concurrent Refinement Threads count

protected:
  double *conc_gc_thr_cpu_start_time;
  double *conc_gc_thr_cpu_total_time;
  pid_t  *conc_gc_thr_id;

  double *refinement_thr_cpu_start_time;
  double *refinement_thr_cpu_total_time;

  double total_stw_cpu_time;

  volatile int num_mutator_threads;
  double interval;

public:
  FlexCPUUsage(uint _conc_gc_thr_count, uint _conc_ref_thr_count);
  ~FlexCPUUsage();

  void calculate_stw_pauses(double time);

  double calculate_cpu_total_gc_time();

  void incr_mutator_threads();

  void set_interval(double duration) { interval = duration; }

  // == Timers
	
  void start_conc_gc_thr_timers(int thr_id);
  void start_refinement_thr_timers(int thr_id);

  void reset_conc_gc_thr_timers(int thr_id);
  void reset_refinement_thr_timers(int thr_id);

  void read_conc_gc_thr_cpu_time(int thr_id);
  void read_refinement_thr_cpu_time(int thr_id);

#ifdef FLEXHEAP_DEBUG

  // == Debug

  void print_conc_gc_total_times(int thr_id);

#endif // FLEXHEAP_DEBUG

};

#endif // SHARE_GC_FLEXHEAP_FLEXCPUUSAGE_HPP

