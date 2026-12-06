#!/usr/bin/env bash
# Usage: adapter_features_test.sh <perf binary>
# The udp_gro label on the result line reports QUICPERF_UDP_GRO, whatever
# QUICPERF_UDP_GSO is. Each case runs a 1 MiB loopback download.
set -u
bin=$1
port=$((20000 + RANDOM % 20000))
fail=0

check() { # <gso> <gro> <expected udp_gro label>
  local log
  log=$(mktemp)
  export QUICPERF_UDP_GSO=$1 QUICPERF_UDP_GRO=$2 QUICPERF_SERVER_PORT=$port QUICPERF_TEST_BYTES=1048576
  "$bin" server syscall loopback download > /dev/null 2>&1 &
  local server=$!
  sleep 1
  timeout 30 "$bin" client syscall loopback download > "$log" 2>&1
  kill "$server" 2> /dev/null
  wait "$server" 2> /dev/null
  if grep -qE "^quicperf_result .*udp_gro=$3[| ]" "$log"; then
    echo "gso=$1 gro=$2: udp_gro=$3 ok"
  else
    echo "gso=$1 gro=$2: expected udp_gro=$3, got '$(grep -oE 'udp_gro=[a-z_]+' "$log" | head -1)'"
    fail=1
  fi
  rm -f "$log"
  port=$((port + 1))
}

check 1 0 off
check 1 1 on
check 0 1 on
exit $fail
