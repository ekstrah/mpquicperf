#!/usr/bin/env bash
# Usage: multipath_datagram_test.sh <perf binary that supports multipath>
# 100000 DATAGRAMs with QUICPERF_PATHS=2 finish, deliver some DATAGRAMs in
# the measured window and report a multipath status, on the syscall and
# io_uring backends. The workload starts with the measured window: a client
# that sends before it keeps its paths busy, or sends all its DATAGRAMs
# before the window.
set -u
unset QUICPERF_MULTIPATH_SETTLE_MS QUICPERF_PATH_RTT_US QUICPERF_MEASURE_MODE QUICPERF_TARGET_OPERATIONS
bin=$1
port=$((20000 + RANDOM % 20000))
fail=0
export QUICPERF_PATHS=2 QUICPERF_SCENARIO_OPERATIONS=100000

for backend in syscall iouring; do
  log=$(mktemp)
  export QUICPERF_SERVER_PORT=$port
  "$bin" server "$backend" loopback datagram > /dev/null 2>&1 &
  server=$!
  sleep 1
  timeout 30 "$bin" client "$backend" loopback datagram > "$log" 2>&1
  status=$?
  kill "$server" 2> /dev/null
  wait "$server" 2> /dev/null
  if [ "$status" -eq 0 ] &&
    grep -qE '^quicperf_multipath .* paths=2 path_settle_us=30000 negotiated=1 multipath_status=' "$log" &&
    grep -qE '^quicperf_result .* paths=2 path_settle_us=30000 multipath_status=[a-z_]+ minimum_path_share=.* datagram_received=[1-9]' "$log"; then
    echo "$backend: $(grep -m1 -oE 'datagram_received=[0-9]+' "$log"), $(grep -m1 -oE 'multipath_status=[a-z_]+' "$log")"
  else
    echo "$backend: exit $status, '$(grep -vE '^quicperf_(thread_check|server_ready)' "$log" | tail -1)'"
    fail=1
  fi
  rm -f "$log"
  port=$((port + 8)) # a server may listen on one port per path
done
exit $fail
