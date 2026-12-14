# Multipath fork: handoff and plan

Written 2026-11-14 as a handoff between machines. It records what was learned
in a read-only review of this repository and the agreed plan for turning it into
a multipath QUIC benchmark. No source file had been changed when this was
written; this document is the only addition.

Everything after the status section is the original handoff, kept as written;
its "unverified" items and starting state are history. Decisions taken since
are in `docs/multipath-decisions.md`, per-library support in
`docs/multipath-support.md`.

## Status on 2026-12-13

- **Phases 0 to 2: done.** The tree builds; the `upstream` remote and the
  `fork-base` tag exist; four libraries with multipath stay (picoquic, noq,
  XQUIC, TQUIC) and the others, their results and tests are gone.
- **Phase 3: done,** with one change to step 12: there is no
  `multipath_download` scenario. `QUICPERF_PATHS` (1 to 8) runs the existing
  scenarios on several paths; `connect`, `resumed_connect`,
  `zero_rtt_reqresp` and `idle_footprint` stay single-path.
- **Phase 4: done** for all four libraries on loopback, not only picoquic.
- **Phase 5: in progress.** Per-path client addresses, `A+B` path profiles with
  a router per path, per-path validation, and the runner checks are done
  (`3d996ab` to `49eb674`). Open: the GSO check, validating both paths, and the
  first experiment, all of which need root.
- **Phase 6:** step 18 has multipath upload; failover and the scheduler
  comparison are open. Steps 19 and 20 are done.
- **Phase 7:** step 21 is partly done (the multipath paragraphs in
  `docs/methodology.md`); step 22 is open.

## Goal

This repository (`ekstrah/mpquicperf`) is a fork of `victorstewart/quicperf`.
The owner wants to change it from a single-path QUIC benchmark into a benchmark
of **multipath QUIC** connection performance, keeping only the QUIC
implementations that support multipath.

## Starting state

- Fork base: commit `43660c9` ("Clarify Quicperf host-gate policy"), identical
  to upstream `main` on 2026-11-14. Branch `main`, clean tree.
- Only remote is `origin` (`git@github.com:ekstrah/mpquicperf.git`). There is
  no `upstream` remote yet.
- Licence: Apache 2.0. `LICENSE` is the unmodified standard text with the
  copyright line left as the unfilled template. There is no `NOTICE` file and
  no copyright headers in the sources. Modifying and redistributing is
  permitted; keep `LICENSE` and state in the README that this is a modified
  fork of `victorstewart/quicperf`.

## What the project is

A Linux benchmark harness that compares QUIC *implementations* (not networks)
under shared workloads, shared TLS material and one shared C++ UDP I/O layer.
It is iperf-like in its core loop, but runs mainly on loopback so the library's
CPU cost is the bottleneck. A client only talks to the server of the same
library.

### Architecture

- `perf.cpp` is compiled once per library with a define (`PICOPERF`,
  `NGTCP2PERF`, ...). `perf.services.h` selects the matching adapter.
- `QuicLibrary<mode>` in `perf.services.h` is the one interface the core calls:
  `instanceSetup`, `connectToServer`, `openStream`, `startPerfTest`, plus
  optional duration-mode, resumption and 0-RTT hooks.
- `NetworkHub<mode>` in `perf.networking.h` owns the UDP socket, the `syscall`
  and `iouring` backends, GSO/GRO, batching, timeouts and deterministic loss.
  `tools/audit-cpp-io-boundary.sh` runs in the build and rejects adapters that
  call socket functions directly.
- Native adapters: `perf.{ngtcp2,lsquic,tquic,quiche,picoquic,xquic,mvfst}.h`,
  about 2,300 to 4,100 lines each.
- Packet-engine adapters: `perf.packet_engine.h` drives Quinn, noq, Neqo and
  s2n-quic through `rust-packet-ffi/` and quic-zig through `zig-packet-ffi/`,
  both sans-I/O C ABIs.
- `perf.benchmark.h` defines the 16 scenarios, metric names and shared
  constants.
- The core decides what to run and measures it; each adapter implements the
  workload (streams, request format, byte counting, completion) against its
  library. A new scenario therefore needs a change in the core plus an
  implementation in every adapter that supports it. Others print
  `status=unsupported` and exit with code 77.
- Process model: one pinned server thread, up to 16 client threads with one
  connection each, a seccomp guard against hidden helper threads. Results are
  `quicperf_result key=value` lines on stdout.
- Dependencies are pinned in `depofiles/*.DepoFile` and built by `depos` 0.5.3.
  Rust libraries come from `victorstewart/*:quicperf-c-abi` fork branches;
  quic-zig from a fork commit; XQUIC carries a build-time patch.
- picoquic is pinned to unmodified upstream `private-octopus/picoquic` at
  `2b1e14d`. The adapter and `perf.picoquic_seed.c` include
  `picoquic_internal.h` and touch `cnx->path[0]` directly. `CMakeLists.txt`
  hardcodes the pin in an include path
  (`.depos/.root/downloads/picoquic/release/master-2b1e14d/src/picoquic`), so a
  picoquic bump must change `CMakeLists.txt` as well as the DepoFile.
- Tooling: `tools/run-benchmarks.sh` runs rows; the publication flow is
  `tools/run-saturation-scout.py` then `tools/run-fixed-publication-suite.py`;
  statistics are in `tools/quicperf_stats.py`.
- Network paths: `tools/quicperf_network_path.py` builds a client, router and
  server namespace path shaped with `tc netem`, from `profiles/network/*.json`
  (7 WAN profiles, 15 cellular trace profiles, 2 switching schedules). Needs
  root or `CAP_NET_ADMIN`.
- Committed results: latest run is `fixed-full-matrix-max16-20260601T175816Z`
  (384 rows, 302 publishable, 82 inconclusive), 12 libraries, single path.

## Findings that affect the work

1. **No multipath anywhere.** The only occurrence of `multipath` in the sources
   is in `depofiles/xquic.DepoFile`, where a patch copies an `enable_multipath`
   field into connection stats. No adapter negotiates the extension.
2. **Single-path assumptions:**
   - `NetworkHub` binds one UDP socket on one port per endpoint.
   - `perf.picoquic.h` calls `picoquic_incoming_packet` with one fixed local
     address (`networkHub->socket.address()`).
   - `quicperf_network_path.py` builds exactly one path.
   - The "cellular switching" profiles change the shaping of one path over
     time; they are not two simultaneous paths.
3. **`AGENTS.md` describes a V2.3 design that is not in the tree.**
   `profiles/v2.3/publication.json`, `tools/quicperfctl`, the SQLite journal
   and `docs/results/v2/` do not exist. The code, README and
   `docs/methodology.md` implement the older scout-plus-fixed-plan flow.
   `AGENTS.md` also freezes 12 servers, 15 scenarios and loopback-only
   publication, which contradicts the multipath goal. It must be rewritten.
4. **One Python test fails on the unmodified tree.** `python3 -m unittest
   discover -s tests` runs 94 tests; 93 pass.
   `test_quicperf_window_contract.WindowContractTests.test_xquic_server_accepts_download_done_marker_without_fin`
   asserts a source string that `perf.xquic.h` no longer contains.
5. **Build requirements** (from `CMakeLists.txt`): CMake >= 4.3.2, a C++20
   compiler, `cargo`, Zig 0.16.0 (looked up under
   `~/.local/zig/zig-x86_64-linux-0.16.0`), `ripgrep` (used by the I/O boundary
   audit), and pkg-config modules `nss` and `nspr` for Neqo. Build commands:

   ```sh
   cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
   cmake --build build --parallel "$(nproc)"
   ```

   The build has not been attempted yet on any machine in this effort.
6. **Multipath support per library is unverified.** Recollection, not checked
   against the pinned versions: picoquic, XQUIC and TQUIC implement multipath
   and noq is built around it; ngtcp2, LSQUIC, mvfst, Neqo and s2n-quic do
   not; quiche, Quinn and quic-zig are unknown. Phase 1 exists to check this.
7. **Loopback is not the interesting case for multipath.** CPU is the
   bottleneck there, so two paths add no throughput; loopback only measures
   multipath overhead. Aggregation, scheduling and failover need two shaped
   paths in network namespaces, which requires root.

## Decisions already made by the owner

- The fork will be re-scoped to multipath QUIC.
- `README.md` will be rewritten for the fork.
- Implementations without multipath support will be dropped.
- The work is to be done on a separate machine, not the one this review ran
  on.

Recommended by the assistant and not objected to, but not explicitly
confirmed:

- Delete the non-multipath adapters, DepoFiles and build targets rather than
  only disabling them with `BUILD_*` options.
- Keep the single-path scenarios for the remaining libraries as the baseline
  for multipath numbers.
- Start with one vertical slice on picoquic before porting other libraries.

## Open decisions

- **Primary metric:** throughput aggregation, failover behaviour, or multipath
  CPU overhead. This picks the first scenario. The plan below assumes
  aggregation.
- **Root access:** whether root or `CAP_NET_ADMIN` is available on the work
  machine for network namespaces and `tc` (needed from Phase 5).
- **Inherited results:** remove `docs/results/` and `docs/latest-results.md`,
  or keep them labelled as upstream single-path results.

## Plan

### Phase 0: make the machine able to build
1. Install CMake >= 4.3.2, Rust, Zig 0.16.0, `ripgrep`, NSS and NSPR
   development packages.
2. Build the unmodified tree and run one loopback row to confirm the baseline:

   ```sh
   ./build/bin/picoperf server syscall loopback download
   ./build/bin/picoperf client syscall loopback download
   ```
3. Add an `upstream` remote for `victorstewart/quicperf` and tag `43660c9` as
   the fork base.

### Phase 1: verify multipath support
4. For each of the 12 libraries at its pinned version, check whether it
   implements the multipath extension, which draft version, and whether the API
   is reachable from the adapter.
5. Record the result as a table in `docs/`. It decides which libraries stay.

### Phase 2: re-scope the fork
6. Delete adapters, DepoFiles and build targets for libraries without
   multipath.
7. Rewrite `README.md` (purpose, attribution to the original) and `AGENTS.md`
   (drop the frozen 12-server, loopback-only and V2.3 rules).
8. Relabel or remove the inherited results.
9. Fix or remove the failing test; trim tests that refer to deleted libraries.

### Phase 3: multipath foundation in the shared core
10. Extend `NetworkHub` to hold several sockets per endpoint, report the local
    address of each received packet, and send from the matching socket, on both
    backends.
11. Extend `QuicLibrary` with hooks for enabling multipath, opening extra paths
    and reporting per-path counters.
12. Add the first scenario (`multipath_download`) and per-path result columns
    in `perf.cpp` and `perf.benchmark.h`.

### Phase 4: first vertical slice with picoquic
13. Implement the hooks in `perf.picoquic.h`: negotiate multipath, open a
    second path, pass real local addresses in and out.
14. Run on loopback with two client ports and confirm both paths carry data.

### Phase 5: multi-path network setup
15. Extend `quicperf_network_path.py` to build two independently shaped links
    between the client and server namespaces; add multipath profiles (for
    example LTE plus 5G).
16. Extend `quicperf_network_validate.py` to check each link separately.
17. Run the picoquic slice over two shaped paths and compare with single-path
    on each link alone.

### Phase 6: widen
18. Add multipath upload, failover when one path drops, and a scheduler
    comparison where the library exposes one.
19. Port each further library that passed Phase 1, one adapter at a time.
20. Update runner scripts, statistics and result rendering for the new rows.

### Phase 7: methodology and results
21. Write the multipath section of `docs/methodology.md`: what is measured,
    baselines, path profiles.
22. Run the matrix and publish the results page.
