#include <stdio.h>
#include <bpf/libbpf.h>
#include <stdlib.h>
#include <string.h>
#include <linux/magic.h>
#include <sys/statfs.h>
#include <unistd.h>

static const char* PIN_LINK       = "/sys/fs/bpf/sched_switch_link";
static const char* PIN_EXIT_LINK  = "/sys/fs/bpf/sched_exit_link";
static const char* PIN_MUTATORS   = "/sys/fs/bpf/mutators";
static const char* PIN_ENABLED    = "/sys/fs/bpf/enabled";
static const char* PIN_IOWAIT     = "/sys/fs/bpf/iowait";

static const char *PINS[] = {
  PIN_LINK,
  PIN_EXIT_LINK,
  PIN_MUTATORS,
  PIN_ENABLED,
  PIN_IOWAIT
};

static int fail(struct bpf_link *switch_link, struct bpf_link *exit_link,
                struct bpf_object *obj) {
  for (const char *p : PINS)
    unlink(p);

  if (exit_link)
    bpf_link__destroy(exit_link);

  if (switch_link)
    bpf_link__destroy(switch_link);

  bpf_object__close(obj);

  return 1;
}

int main() {
  struct bpf_object *obj = nullptr;
  struct bpf_program *prog = nullptr;
  struct bpf_program *exit_prog = nullptr;
  struct bpf_link *switch_link = nullptr;
  struct bpf_link *exit_link = nullptr;

  // libbpf version: run 1.0 onwards for convinient error handling
  if (libbpf_major_version() < 1) {
    fprintf(stderr, "libbpf version %u.%u not supported!\n", libbpf_major_version(), libbpf_minor_version());
    return 1;
  }

  // Verify that /sys/fs/bpf is indeed a bppfs mount
  struct statfs sfs;
  if (statfs("/sys/fs/bpf", &sfs) != 0 || sfs.f_type != BPF_FS_MAGIC) {
    fprintf(stderr, "'/sys/fs/bpf' is not a bpffs mount!\n");
    return 1;
  }

  const char *bpf_obj_path = "../build/sched_switch.bpf.o";

  // Open the BPF object file
  obj = bpf_object__open_file(bpf_obj_path, nullptr);
  if (!obj) {
    fprintf(stderr, "Failed to open BPF object file: %s\n", bpf_obj_path);
    return 1;
  }

  // Load the BPF program into the kernel
  if (bpf_object__load(obj)) {
    fprintf(stderr, "Failed to load BPF object\n");
    bpf_object__close(obj);
    return 1;
  }

  // Find the tracepoint program by name
  prog = bpf_object__find_program_by_name(obj, "handle_sched_switch");
  if (!prog) {
    fprintf(stderr, "Could not find program 'handle_sched_switch'\n");
    bpf_object__close(obj);
    return 1;
  }

  exit_prog = bpf_object__find_program_by_name(obj, "handle_sched_exit");
  if (!exit_prog) {
    fprintf(stderr, "Could not find program 'handle_sched_exit'\n");
    bpf_object__close(obj);
    return 1;
  }

  // Attach the program to the sched:sched_switch tracepoint
  switch_link = bpf_program__attach_tracepoint(prog, "sched", "sched_switch");
  if (!switch_link) {
    fprintf(stderr, "Failed to attach tracepoint sched:sched_switch\n");
    bpf_object__close(obj);
    return 1;
  }

  // Attach sched_process_exit (tp_btf; the SEC name tells libbpf how to attach)
  exit_link = bpf_program__attach(exit_prog);
  if (!exit_link) {
    fprintf(stderr, "Failed to attach tp_btf sched_process_exit\n");
    return fail(switch_link, exit_link, obj);
  }

  // Pin the link
  if (bpf_link__pin(switch_link, PIN_LINK) != 0) {
    fprintf(stderr, "Failed to pin BPF link\n");
    return fail(switch_link, exit_link, obj);
  }
  if (bpf_link__pin(exit_link, PIN_EXIT_LINK) != 0) {
    fprintf(stderr, "Failed to pin sched_exit link\n");
    return fail(switch_link, exit_link, obj);
  }

  // Pin relevant maps
  struct bpf_map *map;
  int pinned_counter = 0;

  bpf_object__for_each_map(map, obj) {
    const char *name = bpf_map__name(map);
    const char *pin = nullptr;

    if (strcmp(name, "mutators") == 0) {
      pin = PIN_MUTATORS;
    } else if (strcmp(name, "enabled") == 0) {
      pin = PIN_ENABLED;
    } else if (strcmp(name, "iowait") == 0) {
      pin = PIN_IOWAIT;
    }

    if (!pin) continue;
    if (bpf_map__pin(map, pin) != 0) {
      fprintf(stderr, "Failed to pin map %s\n", name);
      return fail(switch_link, exit_link, obj);
    }
    
    pinned_counter++;
  }

  if (pinned_counter != 3) {
    fprintf(stderr, "Expected maps mutators/enabled/iowait, pinned only %d\n", pinned_counter);
    return fail(switch_link, exit_link, obj);
  }

  printf("BPF program loaded and pinned successfully.\n");
  bpf_object__close(obj);

  return 0;
}

