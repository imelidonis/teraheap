#ifndef SHARE_GC_G1_G1TERAOCCUPANCYGC_HPP
#define SHARE_GC_G1_G1TERAOCCUPANCYGC_HPP

#include "gc/g1/g1ServiceThread.hpp"
#include "memory/allocation.hpp"

class G1CollectedHeap;

// TeraFullGCOccupancyPercent: a Full GC when the old generation stays full
// after a mixed GC cycle.
//
// Concurrent marking can find live much of what a Full GC frees, so mixed
// GCs cannot reclaim it and the young generation shrinks. The occupancy is
// checked once per marking cycle, when the cycle ends:
//   - mixed_end: after the last mixed GC of the cycle;
//   - cleanup_no_mixed: at the Cleanup pause, when the marking found too
//     little to reclaim to start mixed GCs.
// The old generation used is the old and humongous regions, as G1 counts it
// to start concurrent marking. Its capacity is the maximum heap minus the
// minimum young generation of G1 (G1NewSizePercent). When the old
// generation used is at least TeraFullGCOccupancyPercent of its capacity,
// the pause requests a Full GC. A Full GC cannot start inside a pause: a
// task of the G1 service thread starts it (GC cause "TeraHeap Occupancy").
//
// After a requested Full GC, the next one may start after
// TeraFullGCMinIntervalSec. The wait doubles after a Full GC that frees less
// than 10 percent of the heap from the old generation, and goes back to
// TeraFullGCMinIntervalSec after one that frees more.
class G1TeraOccupancyGC : AllStatic {
  static volatile bool  _requested;
  static volatile jlong _next_allowed_ms;  // os::elapsedTime, in ms
  static jlong          _interval_ms;      // the current wait
  static size_t         _request_used;     // old gen used at the request
  static uint           _request_full_gcs; // Full GCs done before the request
  static const char*    _request_point;    // the check point of the request
  static size_t         _requests;
  static const char*    _check_point;      // set at the end of a cycle

  static size_t old_capacity(G1CollectedHeap* g1h);

  static jlong now_ms();
  static size_t h2_used();

public:
  // At heap initialization, with TeraFullGCOccupancyPercent
  static void initialize(G1ServiceThread* thread);

  // The end of a mixed GC cycle, at a safepoint: the next check looks at
  // the occupancy
  static void note_mixed_end()        { _check_point = "mixed_end"; }
  static void note_cleanup_no_mixed() { _check_point = "cleanup_no_mixed"; }

  // At the end of a young, mixed or Cleanup pause: request a Full GC after
  // the end of a cycle that left the old generation full
  static void check_after_pause(G1CollectedHeap* g1h, bool young_pause);

  // The service task: start the requested Full GC
  static void run_requested();
};

class G1TeraOccupancyGCTask : public G1ServiceTask {
public:
  G1TeraOccupancyGCTask() : G1ServiceTask("TeraHeap Occupancy GC Task") { }
  virtual void execute();
};

#endif // SHARE_GC_G1_G1TERAOCCUPANCYGC_HPP
