#include "gc/flexHeap/flexCPUUsage.hpp"
#include "runtime/os.hpp"
#include "runtime/atomic.hpp"

#include <sys/resource.h>

#define BUFFER_SIZE 1024

static double read_thread_time(pid_t tid) {
  char path[64];
  snprintf(path, sizeof(path), "/proc/self/task/%d/stat", tid);

  FILE *file = fopen(path, "r");
  if (!file)
    return 0;

  char line[BUFFER_SIZE];
  if (!fgets(line, sizeof(line), file)) {
    fclose(file);
    return 0;
  }
  fclose(file);

  char *stats = strrchr(line, ')');
  if (!stats || *(stats + 1) != ' ') {
    return 0;
  }
  stats += 2;

  unsigned long long utime = 0, stime = 0;
  sscanf(stats, "%*s %*s %*s %*s %*s %*s %*s %*s %*s %*s %*s %llu %llu", &utime, &stime);

  double cpu_time_secs = (utime + stime) / (double) sysconf(_SC_CLK_TCK);

  return cpu_time_secs;
}

FlexCPUUsage::FlexCPUUsage(uint _conc_gc_thr_count, uint _conc_ref_thr_count) :
  conc_gc_thr_count(_conc_gc_thr_count),
  conc_ref_thr_count(_conc_ref_thr_count) {

  conc_gc_thr_cpu_start_time = NEW_C_HEAP_ARRAY(double, conc_gc_thr_count + 1, mtGC);
  conc_gc_thr_cpu_total_time = NEW_C_HEAP_ARRAY(double, conc_gc_thr_count + 1, mtGC);
  conc_gc_thr_id = NEW_C_HEAP_ARRAY(pid_t, conc_gc_thr_count + 1, mtGC);

  memset(conc_gc_thr_cpu_start_time, 0, (conc_gc_thr_count + 1) * sizeof(double));
  memset(conc_gc_thr_cpu_total_time, 0, (conc_gc_thr_count + 1) * sizeof(double));
  memset(conc_gc_thr_id, 0, (conc_gc_thr_count + 1) * sizeof(pid_t));

  refinement_thr_cpu_start_time = NEW_C_HEAP_ARRAY(double, conc_ref_thr_count, mtGC);
  refinement_thr_cpu_total_time = NEW_C_HEAP_ARRAY(double, conc_ref_thr_count, mtGC);

  memset(refinement_thr_cpu_start_time, 0, conc_ref_thr_count * sizeof(double));
  memset(refinement_thr_cpu_total_time, 0, conc_ref_thr_count * sizeof(double));

  total_stw_cpu_time = 0;

  num_mutator_threads = 0;
  interval = 0;
}

FlexCPUUsage::~FlexCPUUsage() {
  FREE_C_HEAP_ARRAY(double, conc_gc_thr_cpu_start_time);
  FREE_C_HEAP_ARRAY(double, conc_gc_thr_cpu_total_time);
  FREE_C_HEAP_ARRAY(pid_t, conc_gc_thr_id);

  FREE_C_HEAP_ARRAY(double, refinement_thr_cpu_start_time);
  FREE_C_HEAP_ARRAY(double, refinement_thr_cpu_total_time);
}

void FlexCPUUsage::calculate_stw_pauses(double time) {
  int mutators = MAX2(1, Atomic::load(&num_mutator_threads));
  total_stw_cpu_time += (time * MIN2(mutators, os::active_processor_count()));
}

double FlexCPUUsage::calculate_cpu_total_gc_time() {
  double current_thread_cpu_time = 0.0;
  double total_cpu_time = 0.0;
  double conc_gc_thr_cpu_time = 0.0;
  double temp = 0.0;

  for (size_t i = 0; i < conc_gc_thr_count + 1; i++) {
    if (conc_gc_thr_cpu_start_time[i] == 0) {
      conc_gc_thr_cpu_time += conc_gc_thr_cpu_total_time[i];
      conc_gc_thr_cpu_total_time[i] = 0;
      continue;
    }

    current_thread_cpu_time = read_thread_time(conc_gc_thr_id[i]);
    temp = conc_gc_thr_cpu_total_time[i] + (current_thread_cpu_time - conc_gc_thr_cpu_start_time[i]);

    if (temp < 0)
      temp = 0;

    conc_gc_thr_cpu_time += temp;
    conc_gc_thr_cpu_total_time[i] = 0;
    conc_gc_thr_cpu_start_time[i] = current_thread_cpu_time;
  }

  for (size_t i = 0; i < conc_ref_thr_count; i++) {
    total_cpu_time += refinement_thr_cpu_total_time[i];
    refinement_thr_cpu_total_time[i] = 0.0;
  }

  int mutators = MAX2(1, Atomic::load(&num_mutator_threads));
  conc_gc_thr_cpu_time = (mutators + (int) conc_gc_thr_count > os::active_processor_count())
    ? conc_gc_thr_cpu_time - MAX2(0.0, (os::active_processor_count() - mutators) * interval)
    : 0.0;

#ifdef FLEXHEAP_DEBUG
  fprintf(stderr, "for conc gc threads: %f, from stw pauses %f\n", conc_gc_thr_cpu_time, total_stw_cpu_time);
#endif

  total_cpu_time += (total_stw_cpu_time + conc_gc_thr_cpu_time);
  total_stw_cpu_time = 0;

  return total_cpu_time * MILLIUNITS; // convert to ms
}


void FlexCPUUsage::incr_mutator_threads() {
  Atomic::inc(&num_mutator_threads);
}

void FlexCPUUsage::start_conc_gc_thr_timers(int thr_id) {
  assert(thr_id < conc_gc_thr_count + 1 /* orchestrator */, "Wrong Concurrent GC thread id");

#ifdef FLEXHEAP_DEBUG
  fprintf(stderr, "	starting conc gc timer for thread %d\n", thr_id);
#endif

  conc_gc_thr_cpu_start_time[thr_id] = os::elapsedVTime();
  conc_gc_thr_id[thr_id] = os::current_thread_id();
}

void FlexCPUUsage::start_refinement_thr_timers(int thr_id) {
  assert(thr_id < conc_ref_thr_count, "Wrong Concurrent Refinement thread id");

#ifdef FLEXHEAP_DEBUG
  fprintf(stderr, "	starting refinement thread timer for thread %d\n", thr_id);
#endif

  refinement_thr_cpu_start_time[thr_id] = os::elapsedVTime();
}

void FlexCPUUsage::reset_conc_gc_thr_timers(int thr_id) {
  assert(thr_id < conc_gc_thr_count + 1 /* orchestrator */, "Wrong Concurrent GC thread id");

  conc_gc_thr_cpu_start_time[thr_id] = 0;
  conc_gc_thr_id[thr_id] = 0;
}

void FlexCPUUsage::reset_refinement_thr_timers(int thr_id) {
  assert(thr_id < conc_ref_thr_count, "Wrong Concurrent Refinement thread id");

  refinement_thr_cpu_start_time[thr_id] = 0;
}

void FlexCPUUsage::read_conc_gc_thr_cpu_time(int thr_id) {
  assert(thr_id < conc_gc_thr_count + 1 /* orchestrator */, "Wrong Concurrent GC thread id");

  conc_gc_thr_cpu_total_time[thr_id]
    += (os::elapsedVTime() - conc_gc_thr_cpu_start_time[thr_id]);
  reset_conc_gc_thr_timers(thr_id);

#ifdef FLEXHEAP_DEBUG
    fprintf(stderr, "	ending conc gc timer in %.6f for thread %d\n", conc_gc_thr_cpu_total_time[thr_id], thr_id);
#endif
}

void FlexCPUUsage::read_refinement_thr_cpu_time(int thr_id) {
  assert(thr_id < conc_ref_thr_count, "Wrong Concurrent Refinement thread id");

  refinement_thr_cpu_total_time[thr_id]
    += (os::elapsedVTime() - refinement_thr_cpu_start_time[thr_id]);
  reset_refinement_thr_timers(thr_id);

#ifdef FLEXHEAP_DEBUG
  fprintf(stderr, "	ending refinement thread timer in %.6f for thread %d\n", refinement_thr_cpu_total_time[thr_id], thr_id);
#endif
}

#ifdef FLEXHEAP_DEBUG

void FlexCPUUsage::print_conc_gc_total_times(int thr_id) {
  fprintf(stderr, "	reading conc gc timer in %.6f for thread %d\n",conc_gc_thr_cpu_total_time[thr_id], thr_id);
}

#endif // FLEXHEAP_DEBUG

