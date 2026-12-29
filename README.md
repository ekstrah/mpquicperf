# mpquicperf

`mpquicperf` is a fork of
[victorstewart/quicperf](https://github.com/victorstewart/quicperf) that is being
turned into a benchmark of multipath QUIC
([RFC 10069](https://www.rfc-editor.org/rfc/rfc10069)). It keeps quicperf's
shared workloads, TLS material and C++ UDP I/O layer, and will compare only the
QUIC implementations that support multipath.

**Status: work in progress.** No multipath scenario exists yet. The rest of this
page still describes the single-path harness inherited from quicperf.

- Plan: [docs/multipath-fork-plan.md](docs/multipath-fork-plan.md)
- Multipath support per library: [docs/multipath-support.md](docs/multipath-support.md)

Inherited from quicperf: a Linux loopback benchmark harness for comparing QUIC
server implementations under shared application workloads, shared TLS material,
shared socket backends, and a shared saturation policy.

- Methodology: [docs/methodology.md](docs/methodology.md)

## Scenarios

| Scenario | Metric | Purpose |
|---|---|---|
| `download` | `throughput_gbps` | Server-to-client bulk transfer. |
| `upload` | `throughput_gbps` | Client-to-server bulk transfer. |
| `connect` | `connections_per_second` | Full handshake plus bidi stream creation. |
| `reqresp` | `requests_per_second` | Fresh-stream request/response lifecycle cost. |
| `stream_churn` | `streams_per_second` | Repeated stream open/send/receive/finish overhead. |
| `multistream_download` | `throughput_gbps` | Concurrent server-to-client streams on one connection. |
| `multistream_upload` | `throughput_gbps` | Concurrent client-to-server streams on one connection. |
| `bidi` | `throughput_gbps` | Simultaneous upload and download on one connection. |
| `small_payload_pps` | `messages_per_second` | Tiny-message packet/API overhead. |
| `loss_recovery` | `throughput_gbps` | Deterministic loss through `NetworkHub`. |
| `flow_control` | `throughput_gbps` | Small-window flow-control pressure. |
| `idle_footprint` | `server_rss_delta_bytes_per_connection` | Server RSS delta per held idle connection. |
| `close_reset_cleanup` | `streams_per_second` | Graceful fresh-stream cleanup cost. |
| `datagram` | `datagrams_per_second` | Delivered app DATAGRAM echo rate. |
| `resumed_connect` | `connections_per_second` | Session-ticket resumption connection setup. |
| `zero_rtt_reqresp` | `requests_per_second` | 0-RTT request/response exchange. |

Unsupported capability rows, when present, exit cleanly as `unsupported` instead
of running a different workload under the requested label.

## Implementations

Stacks that implement multipath at their pinned version. These are the targets of
this fork:

| Binary | Stack | Multipath version | Notes |
|---|---|---|---|
| `picoperf` | picoquic | draft-ietf-quic-multipath-20 | Native adapter |
| `noqperf` | noq | draft-ietf-quic-multipath-21 | Rust packet engine; C++ owns UDP I/O |
| `xquicperf` | XQUIC | draft-ietf-quic-multipath-10 | Native adapter |
| `tquicperf` | TQUIC | draft-ietf-quic-multipath-05 | Native adapter |

All four adapters run multipath with `QUICPERF_PATHS`. The drafts differ on the
wire; see [docs/multipath-support.md](docs/multipath-support.md).
The other eight stacks of upstream quicperf have no multipath and were removed.

`noqperf` builds unmodified upstream noq (`n0-computer/noq`) at the commit
pinned in `rust-packet-ffi/Cargo.toml`; the C ABI is in `rust-packet-ffi/`.
`tcpperf` is a TCP+TLS sidecar, not part of the QUIC comparison.

## Congestion Control And Schedulers

What each library offers at its pinned version, read from its source. "Used"
is what the adapter selects; `QUICPERF_CONGESTION_PROFILE` chooses between
`cubic` and `bbr` in every adapter.

Congestion control:

| Algorithm | picoquic | noq | XQUIC | TQUIC |
|---|---|---|---|---|
| CUBIC (RFC 9438) | yes | yes, library default | yes, library default | yes |
| NewReno | yes, library default | yes | build option, off here | no |
| BBR version 1 | yes (`bbr1`) | no | yes (`bbr`) | yes (`bbr`), library default |
| BBR version 2 | no | no | yes (`bbr2`) | no |
| BBR version 3 | yes (`bbr`), with picoquic extensions | yes (`bbr3`) | no | yes (`bbr3`) |
| COPA | no | no | build option, off here | yes |
| Others | `dcubic`, `fast`, `prague`, `c4`, `bbr1L` | none | unlimited (build option, off here) | dummy |
| Used for `cubic` | CUBIC | CUBIC | CUBIC | CUBIC |
| Used for `bbr` | BBR version 3 with extensions | BBR version 3 | BBR version 1 | BBR version 1 |

CUBIC is the only algorithm all four have. The `bbr` profile is not one
algorithm: it runs version 3 in picoquic and noq and version 1 in XQUIC and
TQUIC.

Multipath schedulers:

| Scheduler | picoquic | noq | XQUIC | TQUIC |
|---|---|---|---|---|
| Choice offered | none, built in | none, built in | yes | yes |
| Lowest round-trip time first | no | no | yes (`minrtt`), default | yes (`MinRtt`), default |
| Round robin | built in: next path with data and window | no | no | yes (`RoundRobin`), for tests |
| Lowest path first | no | built in: fills a path until it is blocked | no | no |
| Backup path only on failure | path status `backup` | path status `Backup` | yes (`backup`, `backup_fec`) | no |
| Redundant on all paths | no | no | reinjection (`rap`) | yes (`Redundant`) |
| Custom callback | no | no | yes | no |
| Used | built in | built in | `minrtt` | `MinRtt` |

No scheduler is common to all four: picoquic and noq have one each and do not
offer a choice. Only XQUIC and TQUIC share one, lowest round-trip time first,
and both use it here. A multipath result therefore measures a library together
with its scheduler.

## Build

Requirements: CMake 4.3.2 or later, a C++20 compiler, Rust (`cargo`) and
`ripgrep`. Native dependencies are pinned in `depofiles/` and built by `depos`.
Where unprivileged user namespaces are blocked (the Ubuntu 24.04 default),
`depos` builds outside its sandbox and finds tools only in the system
directories, so `cmake` and `ninja` must be present in `/usr/bin`.

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --parallel "$(nproc)"
```

Release builds use `-O3`, native CPU flags where available, and LTO by default.
The Rust packet engine builds in Cargo release mode with native CPU flags and
LTO.

The build also runs `tools/audit-cpp-io-boundary.sh`, which rejects measured
adapter code that bypasses the shared C++ UDP I/O path.

## Run One Row

Server:

```sh
./build/bin/picoperf server syscall loopback download
```

Client:

```sh
./build/bin/picoperf client syscall loopback download
```

General form:

```text
./build/bin/<binary> <server|client> <syscall|iouring> <any|loopback|ipv6> [scenario]
```

## Batch Runs

```sh
QUICPERF_TEST_BYTES=1073741824 \
QUICPERF_REPEAT=5 \
QUICPERF_SCENARIOS="download upload connect flow_control loss_recovery" \
QUICPERF_NETWORKS="syscall iouring" \
QUICPERF_PATH_PROFILES="loopback" \
tools/run-benchmarks.sh
```

Batch output is written under `.run/quicperf-<timestamp>/`.

The main summary file is:

```text
.run/quicperf-<timestamp>/summary.tsv
```

Each run also writes structured raw samples to:

```text
.run/quicperf-<timestamp>/raw-samples.tsv
```

Summary rows include `samples`, `min`, `p50`, `p90`, `p99`, and `max`.
`p50` is the central publication statistic. `p90` and `p99` are bad-tail
statistics: for throughput/rate metrics they use the low tail, and for
lower-is-better metrics they use the high tail.

`QUICPERF_NETWORKS` selects the socket backend (`syscall` or `iouring`).
`QUICPERF_PATH_PROFILES` selects the delivery path and defaults to `loopback`.
Namespace-backed WAN profiles run the client and server in separate network
namespaces through a router namespace with `tc netem` delay, jitter, loss,
queue, and rate shaping applied before the handshake. A profile such as
`lte-good+5g-sub6-good` gives one shaped path per part, each through its own
router, for multipath runs:

```sh
tools/quicperf_network_path.py list
tools/quicperf_network_path.py show lte-good

QUICPERF_BINARIES=picoperf \
QUICPERF_SCENARIOS="download connect" \
QUICPERF_NETWORKS=syscall \
QUICPERF_PATH_PROFILES="dc-fabric-1ms lte-good 5g-sub6-good" \
tools/run-benchmarks.sh
```

Non-loopback path profiles require root or `CAP_NET_ADMIN`, `ip netns`, and
`tc`. The path setup also installs static IPv6 neighbor entries before shaping is
enabled, avoiding cold neighbor-discovery latency in per-sample namespaces. For
WAN throughput scenarios, default flow-control windows are promoted to a bounded
BDP-derived profile so congestion control sees the shaped bottleneck instead of
an artificial receive-window cap. The `flow_control` scenario keeps its
intentionally small windows unless explicitly overridden.

Validate the shaped path profiles before using them for publication rows:

```sh
tools/quicperf_network_validate.py --samples 10 --ping-count 100 --require-idle-host
```

The validator writes qdisc snapshots, expected BDP/queue metadata, ping
RTT/loss/jitter checks, and qdisc/interface audit data under
`.run/network-profile-validation-<utc>/`. See
`docs/network-profile-validation.md` for the profile audit, acceptance criteria,
and source basis.

Public cellular traces can be converted into selectable path profiles with
`tools/quicperf_cellular_profiles.py`. It directly supports UCC 5G, UCC 4G LTE,
and UMN 5Gophers walking-loop traces. Raw public archives stay in ignored
`.data/`; compact generated profile packs are loaded from `profiles/network/*.json`.

Loopback publication rows use CUBIC for every adapter and record the effective
controller in `adapter_features`/`congestion_controller` result columns. For
non-loopback WAN runs, `QUICPERF_CONGESTION_PROFILE=path-auto` selects `cubic`
on the 10G/0.5ms datacenter profile and current BBR elsewhere where the library
exposes BBR. `picoperf` also accepts picoquic-specific `dcubic`, `newreno`,
`prague`, or `c4` values for targeted controller A/B runs.
Picoquic's BDP/cwnd seed is off by default, so that no library starts with a
path-derived window the others lack. `QUICPERF_PICOQUIC_BDP_SEED=1` enables it
on non-loopback path profiles that have RTT and rate metadata, for
picoquic-only A/B runs, and `QUICPERF_PICOQUIC_BDP_SEED_IMMEDIATE=0` then
disables immediate sender seeding. `QUICPERF_PICOQUIC_PACKET_TRAIN=1`
enables picoquic packet-train mode and `QUICPERF_PICOQUIC_BDP_FRAME=0` disables
picoquic's BDP transport extension for A/B runs. The
shared picoquic transfer waits for an
application-level completion exchange so lossy WAN rows cannot pass because the
server exited after enqueueing data that the client never received.

## Smoke

To smoke the ten all-primary production mechanism workloads across every
primary QUIC binary and both network backends:

```sh
tools/run-mechanism-workload-smoke.sh
tools/run-high-value-workload-smoke.sh
tools/run-tls-verify-audit.sh
```

The first command smokes the all-primary mechanism rows. The second adds
capability rows and accepts only explicit unsupported capability gaps. The TLS
audit verifies the shared Ed25519 chain and wrong-chain negative controls.

## Publication

```sh
QUICPERF_PATH_PROFILES=loopback \
QUICPERF_NETWORKS="syscall iouring" \
tools/run-saturation-scout.py

tools/run-fixed-publication-suite.py \
  --plan .run/<scout-run>/benchmark-plan.tsv
```

The scout is bounded, cheap, and excluded from publication statistics. It
chooses client threads on the fixed `1,2,4,8,16` grid and writes
`benchmark-plan.tsv`. The publication runner then executes that fixed plan in
randomized blocks with no adaptive extension. Completed noisy rows are published
with an inconclusive/noisy status; infrastructure failures remain failed.

A successful scout is cached under `profiles/fixed-design/default-scout/` with a
benchmark-relevant fingerprint. Later runs reuse that plan by default and rerun
scout only when dependency pins, benchmark-touching harness code, the path
setup and its profiles, or the scout scope changes. Force a refresh with `QUICPERF_SCOUT_CACHE_MODE=refresh`.

Important artifacts:

| File | Purpose |
|---|---|
| `adaptive-samples.tsv` | Raw sample source of truth |
| `saturation-scout.tsv` | Non-publication scout measurements |
| `benchmark-plan.tsv` | Predeclared publication plan |
| `row-stats.tsv` | Fixed publication row stats |
| `publication-results.tsv` | Selected result rows |
| `publication-row-audit.tsv` | Gate audit for publication rows |
| `pairwise-comparisons.tsv` | Pairwise comparisons for publishable rows |

## Result Interpretation

The public page shows every completed selected row with its
`publication_status`. `publishable` rows passed the fixed audit gates.
`inconclusive` rows completed the declared sample plan but tripped a CI, spread,
drift, or outlier gate; they are visible data with caveats, not hidden failures.
Pairwise comparisons are generated for the publishable subset only. `p99` is
visibility-only unless the row has at least 300 measured samples.

## Controls

Benchmark controls include one pinned userspace server thread, unpinned client
load workers, shared TLS 1.3 Ed25519 material, loopback CUBIC for every adapter,
common `syscall` and `iouring` UDP backends, default UDP GSO/GRO on the
`iouring` path, and C++-owned UDP I/O for the Rust packet engine.

See [docs/methodology.md](docs/methodology.md) for gates, status meanings, and
row selection details.

## Results

No results have been published yet. Upstream quicperf's single-path results
(collected on June 1, 2026) are in
[victorstewart/quicperf](https://github.com/victorstewart/quicperf) and in this
repository at the fork base, upstream commit `43660c9`.

## License

Apache License, Version 2.0. See [LICENSE](LICENSE). This is a modified fork of
[victorstewart/quicperf](https://github.com/victorstewart/quicperf); the fork starts
at upstream commit `43660c9`, and the git history after it lists the changes.
