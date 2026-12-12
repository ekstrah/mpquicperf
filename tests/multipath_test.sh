#!/usr/bin/env bash
# Usage: multipath_test.sh <perf binary that supports multipath> [scenario]
# A 16 MiB loopback transfer (default: download) with QUICPERF_PATHS=2
# negotiates multipath and carries data on both client sockets, on the syscall
# and io_uring backends.
set -u
bin=$1
scenario=${2:-download}
port=$((20000 + RANDOM % 20000))
fail=0
export QUICPERF_PATHS=2 QUICPERF_TEST_BYTES=16777216

for backend in syscall iouring; do
  log=$(mktemp)
  export QUICPERF_SERVER_PORT=$port
  "$bin" server "$backend" loopback "$scenario" > /dev/null 2>&1 &
  server=$!
  sleep 1
  timeout 30 "$bin" client "$backend" loopback "$scenario" > "$log" 2>&1
  status=$?
  kill "$server" 2> /dev/null
  wait "$server" 2> /dev/null
  # The client aborts unless multipath was negotiated and both paths carried data.
  if [ "$status" -eq 0 ] && grep -qE '^quicperf_multipath .* paths=2 negotiated=1 .*path1_bytes_sent=[1-9][0-9]* .*path1_bytes_received=[1-9]' "$log"; then
    echo "$backend: two paths ok"
  else
    echo "$backend: exit $status, '$(grep -E '^quicperf_multipath|negotiated|carried|validated' "$log" | head -1)'"
    fail=1
  fi
  rm -f "$log"
  port=$((port + 8)) # a server may listen on one port per path
done
exit $fail
