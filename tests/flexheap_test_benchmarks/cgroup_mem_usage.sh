#!/bin/bash

# Usage: ./cgroup_mem_usage.sh output.csv
# Monitors memory stats for any active Java benchmark in your setup.

set -euo pipefail

OUTPUT=$1
CGROUP_MEM_STAT_FILE="/sys/fs/cgroup/memlim/memory.stat"

# Auto-detect benchmarks dynamically
# We match any Java process running one of your benchmark class names
BENCHMARK_PATTERNS="GCAndIOPhases|GCAndIOPhasesMixedBarrier|HeapPercentage"

echo "Waiting for benchmark process to start (${BENCHMARK_PATTERNS})..."

# Wait until at least one of the benchmarks is running
while [ "$(jps | grep -E "${BENCHMARK_PATTERNS}" | wc -l)" -lt 1 ]; do
  sleep 1
done

echo "timestamp,anon_bytes,file_bytes,kernel_bytes,pgscan_total,pgsteal_total,pgmajfault_total" > "${OUTPUT}"

stat_of() {
  awk -v k="$1" '$1==k {print $2; found=1} END {if(!found) print 0}' "${CGROUP_MEM_STAT_FILE}";
}

# Monitor until the benchmark finishes
while [ "$(jps | grep -E "${BENCHMARK_PATTERNS}" | wc -l)" -ge 1 ]; do
  TIMESTAMP=$(date +%s)

  # Read cgroup stats safely (if available)
  if [ -f "${CGROUP_MEM_STAT_FILE}" ]; then
    ANON_MEM=$(stat_of anon)
    FILE_MEM=$(stat_of file)
    KERNEL_MEM=$(stat_of kernel)
    PGSCAN_TOTAL=$(stat_of pgscan)
    PGSTEAL_TOTAL=$(stat_of pgsteal)
    PGMAJFAULT_TOTAL=$(stat_of pgmajfault)
    echo "${TIMESTAMP},${ANON_MEM},${FILE_MEM},${KERNEL_MEM},${PGSCAN_TOTAL},${PGSTEAL_TOTAL},${PGMAJFAULT_TOTAL}" >> "${OUTPUT}"
  else
    echo "Missing ${CGROUP_MEM_STAT_FILE}" >&2
    exit 1
  fi

  sleep 1
done

