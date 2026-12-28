# AGENTS.md

Repository instructions for mpquicperf, a fork of `victorstewart/quicperf` that
is being turned into a benchmark of multipath QUIC (RFC 10069). The plan is
`docs/multipath-fork-plan.md`; per-library multipath support is in
`docs/multipath-support.md`. `docs/methodology.md` is the benchmark contract;
change established methodology only with explicit user authorization.

## Working rules

- Work on `main` unless the user names another branch or worktree. Start with
  `git status --short --branch` and preserve unrelated changes.
- Work in small steps. Before each commit, review the change with the
  `huitema-style` checklist, report the findings, and wait for the user's
  approval. Commit messages are one plain sentence, with no body and no
  trailer. Do not push unless asked.
- Before a fresh run, recheck current profiles, pins, scripts, host state, and
  identities. Never act from an old status summary.
- Prefer the smallest root-cause change and delete obsolete machinery. Keep
  shared modules free of consumer policy and composition roots limited to
  wiring and lifecycle.
- Never mutate an earlier result to fit a later methodology.
- Reuse a build directory only after its source path, compiler, dependency and
  generated graphs, and configuration still match.
- Evaluate eBPF for Linux observability only when its measured benefit justifies
  privilege, verifier, portability, lifecycle, and attack-surface costs; retain
  a simpler fallback where required.

## Scope

Only QUIC implementations that support multipath at their pinned version stay
in the tree: `picoperf` (picoquic), `noqperf` (noq), `xquicperf` (XQUIC) and
`tquicperf` (TQUIC). They implement different multipath drafts (see
`docs/multipath-support.md`), so name the implementation and its draft on every
result; never present one as a ranking of RFC 10069 implementations. `tcpperf`
is a TCP+TLS sidecar and stays out of QUIC tables unless explicitly requested.

Single-path scenarios remain as the baseline for multipath numbers. A multipath
result is compared with the same library running single-path on each of its
paths alone. Adding a library requires multipath support verified at its
pinned version and recorded in `docs/multipath-support.md`.

## Dependencies and forks

Refresh dependencies or forks only when the task explicitly requests an
upgrade; a request for fresh results alone does not authorize refresh. Inventory
`depofiles/*.DepoFile`, `rust-packet-ffi/Cargo.{toml,lock}`, and
`CMakeLists.txt`. For native sources, compare pins with upstream via
`git ls-remote` or release archives, then update `VERSION`, `SOURCE`, dependent
`DEPENDS VERSION` fields, and compatibility patches together. A compatibility
patch or build-flag change in a DepoFile also bumps its `VERSION`.
`CMakeLists.txt` hardcodes the picoquic pin in an include path, so a picoquic
bump changes it too.

noq is built from upstream `n0-computer/noq` at the commit in
`rust-packet-ffi/Cargo.toml`; a noq bump changes that `rev` and `Cargo.lock`
together. Keep required third-party patches in
DepoFiles and apply them at build time; never push them upstream without
separate authorization. Verify each refreshed C ABI or source package through
this repository, not only its upstream build.

## Fairness and validity

- C++ owns measured UDP socket creation, receive/send, batching, backend
  selection, loss, clocks, timeout scheduling, and the event loop. The Rust
  packet engine and native adapters use the shared I/O boundary;
  `tools/audit-cpp-io-boundary.sh` enforces it in the build and may not be
  bypassed.
- GSO/GRO is the `iouring` default. DATAGRAM rows require batch-equivalent loops
  and agreement in sent, received, unreturned/lost, delivery ratio, UDP packet,
  send-batch, receive-poll, and DATAGRAM-per-packet accounting. Fix accounting,
  loss filtering, or receive splitting; never quarantine a semantic gap.
  `loss_recovery` drops at QUIC-packet granularity under GSO.
- `idle_footprint` publishes `server_rss_delta_bytes_per_connection`, never a
  placeholder `idle_connections` row. `picoperf`'s default BBR means picoquic's
  current `bbr` algorithm string.
- Endpoint workload windows, reset, negotiated settings, terminal events,
  cleanup, host policy, isolation, and identity gates fail closed. A multipath
  row must also prove that multipath was negotiated and that every path it
  claims carried data.
- Unsupported rows indicate an adapter-contract gap unless upstream/local API
  evidence proves a library limitation. Name the measured quantity on every
  result; never imply generic, client-invariant, or global ranking semantics.

## Network and artifacts

Loopback measures per-path CPU overhead only. Aggregation, scheduling, and
failover need two or more shaped paths in network namespaces, which require
root or `CAP_NET_ADMIN`, `ip netns`, and `tc`; validate each path and the idle
host before interpreting results. Keep raw traces in ignored `.data/`; only
compact generated profile packs belong in `profiles/network/*.json`.

Public docs link committed compact artifacts, never `.run/`. Do not commit
journals, samples, raw health streams, events, logs, build products, `.run`,
`.data`, `.tasks`, or large evidence; put full evidence in checksummed release
assets.

Keep one canonical public results page unless asked otherwise. Use full words,
readable scenario tables, correct metric direction, and no mostly-empty `n/a`
tables. Show intervals, variance misses, and path-profile sensitivity; mark
unsupported or nonpublishable rows explicitly and place unsupported rows after
measured rows. Never invent a global leaderboard. Retract or quarantine
implausible tables when fairness is challenged or audit evidence is incomplete.

## Verification and evidence

Run checks proportionate to the task: the build (which runs the I/O-boundary
audit), `python3 -m unittest discover -s tests`, and a loopback smoke row for
each binary a change can affect. Broader smoke and TLS audits
(`tools/run-*-smoke.sh`, `tools/run-tls-verify-audit.sh`) are for changes whose
scope reaches them.

Performance changes require representative before/after evidence. Library work
requires profiles of library source, not only adapters. Every picoquic source
change needs a recorded profile artifact, expected mechanism, same-build A/B,
p50 delta, and accept/reject decision; if profiles are diffuse, examine stream
lifecycle, receive scheduling, packetization, and allocation.

Unavailable physical gates are `NOT_RUN`, never passed. Continue deterministic
implementation work when possible. Never claim an unobserved check passed.
