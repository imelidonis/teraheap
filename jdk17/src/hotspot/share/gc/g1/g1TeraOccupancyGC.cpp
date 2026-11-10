#include "precompiled.hpp"
#include "gc/g1/g1CollectedHeap.inline.hpp"
#include "gc/g1/g1Policy.hpp"
#include "gc/g1/heapRegion.hpp"
#include "gc/g1/g1TeraOccupancyGC.hpp"
#include "gc/shared/gcCause.hpp"
#include "gc/teraHeap/teraHeap.hpp"
#include "logging/log.hpp"
#include "memory/universe.hpp"
#include "runtime/atomic.hpp"
#include "runtime/globals.hpp"
#include "runtime/mutexLocker.hpp"
#include "runtime/os.hpp"
#include "utilities/ostream.hpp"

volatile bool  G1TeraOccupancyGC::_requested       = false;
volatile jlong G1TeraOccupancyGC::_next_allowed_ms = 0;
jlong          G1TeraOccupancyGC::_interval_ms     = 0;
size_t         G1TeraOccupancyGC::_request_used    = 0;
uint           G1TeraOccupancyGC::_request_full_gcs = 0;
const char*    G1TeraOccupancyGC::_request_point   = NULL;
size_t         G1TeraOccupancyGC::_requests        = 0;
const char*    G1TeraOccupancyGC::_check_point     = NULL;

// How often the task looks for a request
static const jlong check_interval_ms = 100;

// The old generation used (old, humongous and archive regions), as G1
// counts it to start concurrent marking
static size_t old_used(G1CollectedHeap* g1h) {
  return g1h->non_young_capacity_bytes();
}

// The old generation used, outside a safepoint
static size_t old_used_locked(G1CollectedHeap* g1h) {
  MutexLocker ml(Heap_lock);
  return old_used(g1h);
}

jlong G1TeraOccupancyGC::now_ms() {
  return (jlong) (os::elapsedTime() * 1000.0);
}

size_t G1TeraOccupancyGC::h2_used() {
  if (!EnableTeraHeap) {
    return 0;
  }
  TeraHeap* const th = Universe::teraHeap();
  if (th->h2_is_empty()) {
    return 0;
  }
  return pointer_delta(th->h2_top_addr(), th->h2_start_addr(), 1);
}

void G1TeraOccupancyGC::initialize(G1ServiceThread* thread) {
  _interval_ms = (jlong) TeraFullGCMinIntervalSec * 1000;
  thread->register_task(new G1TeraOccupancyGCTask());
}

size_t G1TeraOccupancyGC::old_capacity(G1CollectedHeap* g1h) {
  const size_t max = g1h->max_capacity();
  const size_t min_young = (size_t) g1h->policy()->min_young_length() * HeapRegion::GrainBytes;
  return max > min_young ? max - min_young : max;
}

void G1TeraOccupancyGC::check_after_pause(G1CollectedHeap* g1h, bool young_pause) {
  assert_at_safepoint();
  const char* const point = _check_point;
  if (point == NULL) {
    return;
  }
  _check_point = NULL;

  const size_t used = old_used(g1h);
  const size_t capacity = old_capacity(g1h);
  const double pct = used * 100.0 / capacity;
  const char* skip = NULL;
  if (Atomic::load(&_requested)) {
    skip = "a request is pending";
  } else if (now_ms() < Atomic::load(&_next_allowed_ms)) {
    skip = "within the minimum interval";
  } else if (young_pause && g1h->evacuation_failed()) {
    // G1 starts its own Full GC after a pause that failed to evacuate
    skip = "evacuation failed";
  } else if (used * 100 < capacity * TeraFullGCOccupancyPercent) {
    skip = "below the threshold";
  }
  if (TeraHeapStatistics) {
    thlog_or_tty->print_cr("[TERA_FULL_TRIGGER] | CHECK_POINT = %s | OLD_USED_MB = " SIZE_FORMAT
                           " | OLD_CAPACITY_MB = " SIZE_FORMAT " | OLD_PCT = %.1f | REQUEST = %s",
                           point, used / M, capacity / M, pct, skip == NULL ? "true" : skip);
  }
  if (skip != NULL) {
    return;
  }
  _request_used = used;
  _request_full_gcs = g1h->total_full_collections();
  _request_point = point;
  _requests++;
  log_info(gc, ergo)("TeraHeap old gen occupancy %.1f%% (" SIZE_FORMAT "M of " SIZE_FORMAT "M) at %s is at least %u%%: request a Full GC",
                     pct, used / M, capacity / M, point, (uint) TeraFullGCOccupancyPercent);
  Atomic::store(&_requested, true);
}

void G1TeraOccupancyGC::run_requested() {
  if (!Atomic::load(&_requested)) {
    return;
  }
  G1CollectedHeap* const g1h = G1CollectedHeap::heap();
  if (g1h->total_full_collections() != _request_full_gcs) {
    // A Full GC ran since the request: it freed what this one would
    if (TeraHeapStatistics) {
      thlog_or_tty->print_cr("[TERA_FULL_TRIGGER] | REQUEST = " SIZE_FORMAT " | DONE = false | DROPPED = another Full GC ran",
                             _requests);
    }
    Atomic::store(&_next_allowed_ms, now_ms() + _interval_ms);
    Atomic::store(&_requested, false);
    return;
  }
  const size_t max = g1h->max_capacity();
  const size_t capacity = old_capacity(g1h);
  const size_t used_before = old_used_locked(g1h);
  const size_t h2_before = h2_used();
  const double start = os::elapsedTime();

  const bool done = g1h->try_collect(GCCause::_tera_occupancy_full_gc);

  const double ms = (os::elapsedTime() - start) * 1000.0;
  const size_t used_after = old_used_locked(g1h);
  const size_t freed = used_before > used_after ? used_before - used_after : 0;
  const size_t h2_after = h2_used();
  if (done) {
    // A Full GC that frees little of the old generation: the data is live,
    // wait longer
    const jlong base_ms = (jlong) TeraFullGCMinIntervalSec * 1000;
    if (freed * 10 < max) {
      _interval_ms = MIN2(_interval_ms * 2, (jlong) 24 * 3600 * 1000);
    } else {
      _interval_ms = base_ms;
    }
    Atomic::store(&_next_allowed_ms, now_ms() + _interval_ms);
  }
  if (TeraHeapStatistics) {
    thlog_or_tty->print_cr("[TERA_FULL_TRIGGER] | REQUEST = " SIZE_FORMAT " | CHECK_POINT = %s | DONE = %s | OLD_PCT = %.1f"
                           " | OLD_CAPACITY_MB = " SIZE_FORMAT
                           " | OLD_USED_AT_REQUEST_MB = " SIZE_FORMAT " | OLD_USED_BEFORE_MB = " SIZE_FORMAT
                           " | OLD_USED_AFTER_MB = " SIZE_FORMAT " | FREED_MB = " SIZE_FORMAT
                           " | H2_GROWTH_MB = " SIZE_FORMAT " | FULL_GC_MS = %.3f | NEXT_WAIT_S = " JLONG_FORMAT,
                           _requests, _request_point, done ? "true" : "false", _request_used * 100.0 / capacity, capacity / M,
                           _request_used / M, used_before / M, used_after / M, freed / M,
                           (h2_after > h2_before ? h2_after - h2_before : 0) / M, ms, _interval_ms / 1000);
  }
  // A request that could not run is dropped: the next pause asks again
  Atomic::store(&_requested, false);
}

void G1TeraOccupancyGCTask::execute() {
  G1TeraOccupancyGC::run_requested();
  schedule(check_interval_ms);
}
