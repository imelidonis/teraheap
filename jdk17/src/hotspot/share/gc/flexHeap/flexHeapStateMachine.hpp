#ifndef SHARE_GC_FLEXHEAP_FLEXHEAPSTATEMACHINE_HPP
#define SHARE_GC_FLEXHEAP_FLEXHEAPSTATEMACHINE_HPP

#include "memory/allocation.hpp"
#include "memory/sharedDefines.h"

enum class FlexState {
  S_NO_ACTION,    //< No action state
  S_WAIT_SHRINK,  //< After shrinking h1 wait for the effect
  S_WAIT_GROW     //< After growing h1 wait for the effect
};

enum class FlexAction {
  NO_ACTION,      //< Do not perform any action
  SHRINK_HEAP,    //< Shrink H1 because the I/O is high
  GROW_HEAP,      //< Grow H1 because the GC is high
  IOSLACK,        //< IO slack for page cache to grow
  WAIT_AFTER_GROW //< After grow wait to see the effect
};

#ifdef FLEXHEAP_DEBUG

constexpr const char *to_string(FlexState state) {
  return
    state == FlexState::S_NO_ACTION   ? "S_NO_ACTION" :
    state == FlexState::S_WAIT_SHRINK ? "S_WAIT_SHRINK" :
    state == FlexState::S_WAIT_GROW   ? "S_WAIT_GROW" :
                                        "Unknown";
}

constexpr const char *to_string(FlexAction action) {
  return
    action == FlexAction::NO_ACTION       ? "NO_ACTION" :
    action == FlexAction::SHRINK_HEAP     ? "SHRINK_HEAP" :
    action == FlexAction::GROW_HEAP       ? "GROW_HEAP" :
    action == FlexAction::IOSLACK         ? "IOSLACK" :
    action == FlexAction::WAIT_AFTER_GROW ? "WAIT_AFTER_GROW" :
                                            "Unknown";
}

#endif // FLEXHEAP_DEBUG

class FlexHeapStateMachine : public CHeapObj<mtInternal> {
private:
  const int is_v2;  // cgroup version detection
  static int detect_cgroup_version();

public:
  FlexHeapStateMachine();
  virtual ~FlexHeapStateMachine() {}

  virtual void fsm(FlexState *cur_state, FlexAction *cur_action, double gc_time_ms, double io_time_ms) = 0;

  virtual void state_wait_after_grow(FlexState *cur_state, FlexAction *cur_action,
                                     double gc_time_ms, double io_time_ms) = 0;

  virtual void state_wait_after_shrink(FlexState *cur_state, FlexAction *cur_action,
                                       double gc_time_ms, double io_time_ms) = 0;

  virtual void state_no_action(FlexState *cur_state, FlexAction *cur_action,
                       double gc_time_ms, double io_time_ms) = 0;

  // Read the memory statistics for the cgroup
  size_t read_cgroup_mem_stats(bool read_page_cache);
};

#endif // SHARE_GC_FLEXHEAP_FLEXHEAPSTATEMACHINE_HPP

