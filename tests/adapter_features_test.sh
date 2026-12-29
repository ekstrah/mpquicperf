#!/usr/bin/env bash
# Usage: adapter_features_test.sh <perf binary>
# The udp_gro label on the result line reports QUICPERF_UDP_GRO, whatever
# QUICPERF_UDP_GSO is. The default congestion profile selects CUBIC on a path
# profile other than loopback, and the bbr profile selects the library's BBR. picoquic's BDP seed is off unless requested. Each case runs a 1 MiB loopback download.
set -u
bin=$1
port=$((20000 + RANDOM % 20000))
fail=0

check() { # <gso> <gro> <expected label, such as udp_gro=on>
  local log
  log=$(mktemp)
  export QUICPERF_UDP_GSO=$1 QUICPERF_UDP_GRO=$2 QUICPERF_SERVER_PORT=$port QUICPERF_TEST_BYTES=1048576
  "$bin" server syscall loopback download > /dev/null 2>&1 &
  local server=$!
  sleep 1
  timeout 30 "$bin" client syscall loopback download > "$log" 2>&1
  kill "$server" 2> /dev/null
  wait "$server" 2> /dev/null
  if grep -qE "^quicperf_result .*[=|]$3[| ]" "$log"; then
    echo "gso=$1 gro=$2: $3 ok"
  else
    echo "gso=$1 gro=$2: expected $3, got '$(grep -oE "${3%%=*}=[a-z0-9_]+" "$log" | head -1)'"
    fail=1
  fi
  rm -f "$log"
  port=$((port + 1))
}

check 1 0 udp_gro=off
check 1 1 udp_gro=on
check 0 1 udp_gro=on
QUICPERF_PATH_PROFILE=lte-good check 1 1 cc=cubic
QUICPERF_PATH_PROFILE=lte-good QUICPERF_CONGESTION_PROFILE=bbr check 1 1 'cc=bbr3?'
case $bin in
  *picoperf) # the path-derived seed is opt-in, even with path metadata
    QUICPERF_PATH_PROFILE=lte-good QUICPERF_PATH_RTT_US=50000 QUICPERF_PATH_MAX_RATE_BPS=50000000 check 1 1 bdp_seed=off ;;
esac
exit $fail
