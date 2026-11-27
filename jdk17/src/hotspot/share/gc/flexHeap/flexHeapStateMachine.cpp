#include "gc/flexHeap/flexHeapStateMachine.hpp"
#include "memory/allocation.hpp"
#include "runtime/os.hpp"
#include "utilities/ostream.hpp"

#define BUFFER_SIZE 1024

FlexHeapStateMachine::FlexHeapStateMachine() : is_v2(detect_cgroup_version()) {}

int FlexHeapStateMachine::detect_cgroup_version() {
  struct stat buffer;
  return (stat("/sys/fs/cgroup/cgroup.controllers", &buffer) == 0);
}

size_t FlexHeapStateMachine::read_cgroup_mem_stats(bool read_page_cache) {
  // Determine memory.stat path
  const char *file_path = is_v2 ? "/sys/fs/cgroup/memlim/memory.stat" : "/sys/fs/cgroup/memory/memlim/memory.stat";

  // Open the file for reading
  FILE *file = fopen(file_path, "r");

  if (file == NULL) {
    fprintf(stderr, "Failed to open memory.stat\n");
    return 0;
  }

  char line[BUFFER_SIZE];
  size_t res = 0;
  const char *search_key = read_page_cache ? (is_v2 ? "file" : "cache") : (is_v2 ? "anon" : "rss");

  // Read file and find the required value
  while (fgets(line, sizeof(line), file)) {
    if (strncmp(line, search_key, strlen(search_key)) == 0) { // Match the key at start
      res = atoll(line + strlen(search_key) + 1); // Extract the value
      break;
    }
  }

  // Close the file
  fclose(file);
  return res;
}

