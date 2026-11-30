#include "../include/ioWait.hpp"
#include <bpf/libbpf.h>
#include <bpf/bpf.h>
#include <linux/bpf.h>
#include <stdint.h>
#include <stdio.h>
#include <unistd.h>
#include <errno.h>

#define LOG(fmt, ...) fprintf(stderr, "[eBPF][log] " fmt "\n", ##__VA_ARGS__)

static int mutators_fd = -1;
static int enabled_fd = -1;
static int iowait_fd = -1;

// Helper to clear all entries in a BPF hash map
void clear_bpf_hash_map(int fd) {
  uint32_t key;
  while (bpf_map_get_next_key(fd, nullptr, &key) == 0) {
    if (bpf_map_delete_elem(fd, &key) != 0) {
      LOG("Failed to delete key %u while clearing map: %s", key, strerror(errno));
      break; // avoid spinning forever on a persistent error
    }
  }
}

int ebpf_start() {
  mutators_fd = bpf_obj_get("/sys/fs/bpf/mutators");
  if (mutators_fd < 0) {
    LOG("Failed to open pinned map 'mutators': %s", strerror(errno));
  }

  enabled_fd = bpf_obj_get("/sys/fs/bpf/enabled");
  if (enabled_fd < 0) {
    LOG("Failed to open pinned map 'enabled': %s", strerror(errno));
  }

  iowait_fd = bpf_obj_get("/sys/fs/bpf/iowait");
  if (iowait_fd < 0) {
    LOG("Failed to open pinned map 'iowait': %s", strerror(errno));
  }

  if (mutators_fd < 0 || enabled_fd < 0 || iowait_fd < 0) {
    return 1;
  }

  // Start from a clean slate: a previous JVM may have been killed without
  // cleaning up. Only one FlexHeap JVM per host is supported.
  clear_bpf_hash_map(mutators_fd);
  clear_bpf_hash_map(iowait_fd);
  uint32_t key = 0, value = 0;
  bpf_map_update_elem(enabled_fd, &key, &value, BPF_ANY);

  LOG("eBPF pinned maps opened and cleared");

  return 0;
}

void ebpf_stop() {
  LOG("Clear and close EBPF");
  // Clear and close mutators map
  if (mutators_fd >= 0) {
    clear_bpf_hash_map(mutators_fd);
    close(mutators_fd);
    mutators_fd = -1;
  }

  // Reset and close enabled map (array)
  if (enabled_fd >= 0) {
    uint32_t key = 0;
    uint32_t value = 0;
    bpf_map_update_elem(enabled_fd, &key, &value, BPF_ANY);
    close(enabled_fd);
    enabled_fd = -1;
  }

  // Clear and close iowait map
  if (iowait_fd >= 0) {
    clear_bpf_hash_map(iowait_fd);
    close(iowait_fd);
    iowait_fd = -1;
  }
}

int ebpf_add_tid(int tid) {
  if (mutators_fd < 0)
    return 1;

  uint8_t one = 1;
  if (bpf_map_update_elem(mutators_fd, &tid, &one, BPF_ANY) != 0) {
    LOG("Failed to add TID %d to 'mutators' map: %s", tid, strerror(errno));
    return 1;
  }

  return 0;
}

int ebpf_enable_tracking() {
  if (enabled_fd < 0)
    return 1;

  uint32_t key = 0;
  uint32_t value = 1;
  if (bpf_map_update_elem(enabled_fd, &key, &value, BPF_ANY) != 0) {
    LOG("Failed to enable tracking");
    return 1;
  }

  return 0;
}

double ebpf_disable_tracking() {
  if (enabled_fd < 0 || iowait_fd < 0)
    return -1.0;

  // Disable tracking
  uint32_t key = 0;
  uint32_t value = 0;
  if (bpf_map_update_elem(enabled_fd, &key, &value, BPF_ANY) != 0) {
    LOG("Failed to disable tracking");
    return -1.0;
  }

  // Iterate over all entries in iowait map
  uint32_t lookup_key = 0;
  uint32_t next_key;
  uint64_t wait_value;
  uint64_t total_wait_ns = 0;

  while (bpf_map_get_next_key(iowait_fd, &lookup_key, &next_key) == 0) {
    if (bpf_map_lookup_elem(iowait_fd, &next_key, &wait_value) == 0) {
      total_wait_ns += wait_value;
      bpf_map_delete_elem(iowait_fd, &next_key);
    }
    lookup_key = next_key;
  }

  // Report total wait time (convert to milliseconds)
  double total_wait_ms = total_wait_ns / 1e6;
  return total_wait_ms;
}

