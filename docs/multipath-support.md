# Multipath support at the pinned versions

Checked 2026-11-14 against the exact sources the build fetches: the native
pins in `depofiles/*.DepoFile` and the Rust commits in
`rust-packet-ffi/Cargo.lock`. Search: `multipath`, `initial_max_path_id`,
`enable_multipath` and the multipath transport-parameter code points, then the
public header or crate API for each hit.

## Libraries with multipath

| Library | Pin | Multipath version | Enable | Open a path | Path stats | Scheduler |
|---|---|---|---|---|---|---|
| picoquic | `2b1e14d` (2026-05-15) | draft-ietf-quic-multipath-20 (per `picoquic.h`), TP `initial_max_path_id` = `0x3e` | `picoquic_set_default_multipath_option` | `picoquic_probe_new_path_ex` | `picoquic_get_path_quality`, `picoquic_get_path_addr` | built-in only |
| noq | `e2130ab` (`victorstewart/noq:quicperf-c-abi`) | draft-ietf-quic-multipath-21 (latest draft cited in source), TP `initial_max_path_id` = `0x3e` | `TransportConfig::max_concurrent_multipath_paths` | `Connection::open_path` / `open_path_ensure` | `Connection::path_stats` | built-in only |
| XQUIC | `main` at `bce8210` (after 1.9.9) + quicperf patch | draft-ietf-quic-multipath-10, TP `0x0f739bbc1b666d09` | `enable_multipath` in connection settings | `xqc_conn_create_path` | `xqc_conn_get_stats` → `paths_info[]` (max 8 paths) | `xqc_minrtt_scheduler_cb`, `xqc_backup_scheduler_cb`, `xqc_backup_fec_scheduler_cb`, or custom |
| TQUIC | `50f5a55` | draft-ietf-quic-multipath-05, TP `enable_multipath` = `0x0f739bbc1b666d05` | `quic_config_enable_multipath` | `quic_conn_add_path` | `quic_conn_paths`, `quic_conn_path_stats` | min-RTT, redundant, round-robin (`quic_config_set_multipath_algorithm`) |

All four expose the path API to the adapter. noq is reached through this
repository's own `rust-packet-ffi/src/lib.rs`, so new C ABI functions go there,
not into the fork.

## Libraries without multipath

| Library | Pin | Evidence |
|---|---|---|
| ngtcp2 | `1.22.1` | No occurrence. |
| LSQUIC | `4.7.0` | Only gQUIC header flag bits; docs say multipath "has not been exposed via an API". |
| mvfst | `main-155afab` | No occurrence. |
| quiche | `0.29.0` | Only a test helper named `..._multi_path`. |
| Quinn | `2d35538` | No occurrence in any `.rs` file. |
| Neqo | `f21a27d` | No occurrence in any `.rs` file. |
| s2n-quic | `15175ed` | No occurrence in any `.rs` file. |
| quic-zig | `97a7bec` | Listed as future work in `PRIORITIES.md` and `SPEC/STATUS.md`. |

`tcpperf` (TCP+TLS sidecar) is out of scope.

## Implementations outside this repository

Multipath QUIC was published as RFC 10069 in November 2026. Its
`initial_max_path_id` code point (`0x3e`) is the one picoquic and noq already
use. Survey of 2026-11-14 (GitHub search plus each project's tracker):

| Implementation | Status | Fit for quicperf |
|---|---|---|
| tobi-quic (`shiguredo/tobi-quic`, Rust) | Released; README claims RFC 10069, sans-I/O engine, 7 schedulers, per-path stats | Candidate via `rust-packet-ffi`. New (created 2026-10-25), client-focused. |
| MsQuic | PR #4724, open, author calls it "experimental, incomplete" | Not until merged. |
| quicly (h2o) | PR #670, draft-21, open, WIP | Not until merged. |
| Quinn | PR #2692 (draft-21) closed unmerged; noq is the multipath fork | Covered by noq. |
| quiche (Cloudflare) | PR #1493, preparatory refactor only, open | No. |
| quic-go | Issue #3343 open; PR #5208 closed unmerged | No (and Go is outside the C++ I/O model). |
| ngtcp2 | Issue #2318, roadmap request only | No. |
| LSQUIC | Issue #340 closed without multipath work | No. |
| aioquic, Google quiche, Linux kernel QUIC | No multipath found by issue search; source not checked | Not checked further. |
| `qdeconinck/mp-quic`, `givememonkblanc/mp-quic-go`, `aioquicMP` | Research forks of quic-go / aioquic; pre-IETF or single-author | No. |
| quiche multipath fork (`qdeconinck/quiche`, branch `multipath`) | Draft-12, per the WG list below; upstream PR #1310 never merged | No: unmerged fork on an old draft. |
| Ericsson aioquic extension | Python, draft-12, per the WG list | No: Python is outside the C++ I/O model. |
| Rask (Ericsson), AppleQUIC | Listed by the WG; source not public | No: cannot be built. |

Upstream heads of the in-repo libraries have not moved: TQUIC `develop` is
still draft-05 and XQUIC `main` is still draft-10.

## Interoperability testing

The QUIC WG keeps a [list of multipath implementations][wg-impls] and an
[interop test plan][wg-interop] (checked 2026-11-16). The list does not include
noq, TQUIC or tobi-quic. The test plan targets draft-04 and is run by hand: each
implementation tests against the others' public servers, and results go into a
shared spreadsheet. Its core feature codes are H (multipath negotiated in the
handshake), V (new path validated), D (stream data sent on all paths) and C
(path closed with PATH_ABANDON). The QUIC Interop Runner, which automates
interop for core QUIC, has no multipath test: the only one proposed (PR #329,
last updated 2023-11-01) is still unmerged.

mpquicperf measures performance, not interoperability: each client talks to the
server of its own library, and the four stacks implement different drafts. The
multipath gate in `AGENTS.md` (multipath negotiated, every claimed path carried
data) corresponds to codes H and D.

[wg-impls]: https://github.com/quicwg/multipath/wiki/QUIC-Implementations-with-multipath-support
[wg-interop]: https://github.com/quicwg/multipath/wiki/Implementation-Draft-Interop

## Caveat: the four speak different protocol versions

Draft 05 (TQUIC), draft 10 (XQUIC), draft 20 (picoquic) and draft 21 (noq) differ in
wire format, path identifiers and frame set. Each client only talks to its own
server, so this does not block measurement, but results compare four different
protocol versions, not four implementations of one. Bringing TQUIC or XQUIC to
a current draft would be a dependency refresh, which needs explicit approval.
