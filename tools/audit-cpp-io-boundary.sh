#!/usr/bin/env bash
set -euo pipefail

root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "$root"

status=0

packet_sources=(
  rust-packet-ffi/src/lib.rs
  perf.packet_engine.h
)

# A call of the system function, not of a member such as networkHub->socket().
call='(^|[^>.[:alnum:]_])'
packet_forbidden="AsyncUdpSocket|std::net::UdpSocket|\\btokio\\b|\\bmio\\b|io_uring|${call}socket[[:space:]]*\\(|\\b(bind|sendmsg|recvmsg|sendmmsg|recvmmsg|sendto|recvfrom|send_to|recv_from)[[:space:]]*\\("
# grep ends with 1 when it finds nothing; any other failure stops the audit.
packet_hits="$(grep -nE "$packet_forbidden" "${packet_sources[@]}" || [[ $? -eq 1 ]])"
if [[ -n "$packet_hits" ]]; then
  printf 'quicperf_io_boundary status=failed scope=packet_engine reason=adapter_owned_socket_io\n'
  printf '%s\n' "$packet_hits"
  status=1
fi

adapter_hits="$(
  grep -nE "${call}(socket|sendmsg|recvmsg|sendmmsg|recvmmsg|sendto|recvfrom)[[:space:]]*\\(" perf*.h perf.cpp \
    | sed -E '/^perf\.(networking|tcp)\.h:/d' \
    || [[ $? -eq 1 ]]
)"
if [[ -n "$adapter_hits" ]]; then
  printf 'quicperf_io_boundary status=failed scope=cpp_adapters reason=direct_socket_syscall_outside_networkhub\n'
  printf '%s\n' "$adapter_hits"
  status=1
fi

if [[ "$status" == "0" ]]; then
  printf 'quicperf_io_boundary status=ok cpp_networkhub_owns_udp_io=1 packet_engines_are_sans_io=1\n'
fi

exit "$status"
