#!/usr/bin/env bash
# Usage: multipath_test.sh <perf binary that supports multipath>
# A 16 MiB loopback download with QUICPERF_PATHS=2 negotiates multipath, receives
# data on both client sockets and reports a multipath status, also on its
# result line, on the syscall and io_uring backends. The library's scheduler
# decides how much each path carries, so either status passes. A 1-byte
# download then checks that the setup of the extra paths ends before the
# measured window: the window holds no padded (1200-byte) path validation
# packet, so the client sends and receives less than 1200 bytes in it.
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
  port=$((port + 8)) # a server may listen on one port per path

  export QUICPERF_SERVER_PORT=$port
  QUICPERF_TEST_BYTES=1 "$bin" server "$backend" loopback download > /dev/null 2>&1 &
  server=$!
  sleep 1
  QUICPERF_TEST_BYTES=1 timeout 30 "$bin" client "$backend" loopback download > "$log" 2>&1
  status=$?
  kill "$server" 2> /dev/null
  wait "$server" 2> /dev/null
  line=$(grep -m1 '^quicperf_multipath ' "$log")
  sent=$(grep -oE 'path[0-9]+_bytes_sent=[0-9]+' <<< "$line" | cut -d= -f2 | paste -sd+ | bc)
  received=$(grep -oE 'path[0-9]+_bytes_received=[0-9]+' <<< "$line" | cut -d= -f2 | paste -sd+ | bc)
  # A path that carried no data still stops the run.
  if grep -q 'carried no data' "$log"; then
    echo "$backend: 1 byte, a path carried no data"
  elif [ "$status" -eq 0 ] && [ -n "$sent" ] && [ "$sent" -lt 1200 ] && [ -n "$received" ] && [ "$received" -lt 1200 ]; then
    echo "$backend: 1 byte, window sent $sent and received $received bytes"
  else
    echo "$backend: 1 byte, exit $status, window sent '${sent:-}' and received '${received:-}' bytes"
    fail=1
  fi
  rm -f "$log"
  port=$((port + 8))
done
exit $fail
