#!/usr/bin/env bash
# Usage: multipath_test.sh <perf binary that supports multipath>
# A 16 MiB loopback download with QUICPERF_PATHS=2 negotiates multipath, receives
# data on both client sockets and reports a multipath status, also on its
# result line, on the syscall and io_uring backends. The library's scheduler
# decides how much each path carries, so either status passes.
set -u
bin=$1
port=$((20000 + RANDOM % 20000))
fail=0
export QUICPERF_PATHS=2 QUICPERF_TEST_BYTES=16777216

for backend in syscall iouring; do
  log=$(mktemp)
  export QUICPERF_SERVER_PORT=$port
  "$bin" server "$backend" loopback download > /dev/null 2>&1 &
  server=$!
  sleep 1
  timeout 30 "$bin" client "$backend" loopback download > "$log" 2>&1
  status=$?
  kill "$server" 2> /dev/null
  wait "$server" 2> /dev/null
  # The client aborts unless multipath was negotiated and both paths carried
  # data during the measured window. A library may send all its ACKs on path 0.
  if [ "$status" -eq 0 ] &&
    grep -qE '^quicperf_multipath .* paths=2 negotiated=1 multipath_status=(all_paths_used|path_below_share) .*path1_bytes_received=[1-9]' "$log" &&
    grep -qE '^quicperf_result .* paths=2 multipath_status=(all_paths_used|path_below_share) minimum_path_share=0\.[0-9]+ ' "$log"; then
    echo "$backend: two paths ok, $(grep -oE 'multipath_status=[a-z_]+' "$log")"
  else
    echo "$backend: exit $status, '$(grep -E '^quicperf_multipath|negotiated|carried|validated' "$log" | head -1)'"
    fail=1
  fi
  rm -f "$log"
  port=$((port + 8)) # a server may listen on one port per path
done
exit $fail
