#!/usr/bin/env bash
# Usage: multipath_window_test.sh <perf binary that supports multipath>
# A 500 ms duration-mode download with QUICPERF_PATHS=2 counts the per-path
# bytes of the measured window only: the client sockets receive at most 15%
# more than the measured payload, not the drain that follows the window.
# Data that arrived in the window but waits unread behind a packet still on
# the other path also counts; it is allowed up to one connection window, the
# most a receiver may hold unread. The result line reports that window as
# socket_rcvbuf_requested.
set -u
unset QUICPERF_MULTIPATH_SETTLE_MS QUICPERF_PATH_RTT_US
bin=$1
port=$((20000 + RANDOM % 20000))
fail=0
export QUICPERF_PATHS=2 QUICPERF_MEASURE_MODE=duration QUICPERF_TARGET_DURATION_MS=500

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
  received=$(grep -m1 '^quicperf_multipath ' "$log" | grep -oE 'path[0-9]+_bytes_received=[0-9]+' | awk -F= '{ total += $2 } END { if (NR) print total }')
  measured=$(grep -m1 '^quicperf_result ' "$log" | grep -oE 'total_units=[0-9]+' | cut -d= -f2)
  window=$(grep -m1 '^quicperf_result ' "$log" | grep -oE 'socket_rcvbuf_requested=[0-9]+' | cut -d= -f2)
  if [ "$status" -eq 0 ] && [ -n "$received" ] && [ -n "$measured" ] && [ "$measured" -gt 0 ] && [ -n "$window" ] &&
    { [ $((received * 100)) -le $((measured * 115)) ] || [ $((received - measured)) -le "$window" ]; }; then
    echo "$backend: received $received for $measured measured, window $window"
  else
    echo "$backend: exit $status, received '${received:-}' for '${measured:-}' measured"
    fail=1
  fi
  rm -f "$log"
  port=$((port + 8)) # a server may listen on one port per path
done
exit $fail
