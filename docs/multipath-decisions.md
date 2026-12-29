# Multipath decisions

Decisions the owner made while turning the fork into a multipath benchmark,
with the reason and where each is implemented. `docs/methodology.md` stays the
benchmark contract; this file records why it says what it says, and what is
still open. Add an entry when a decision is made, and mark an entry replaced
instead of deleting it.

## Measurement

- **The path count is a setting, not a scenario.** `QUICPERF_PATHS=N` (1 to 8)
  runs any scenario on N paths; the baseline of a multipath row is the same
  scenario with one path. The binaries and the runner reject other values
  (`7b40a9a`, `708bdd4`).
- **Only the measured window counts.** Per-path bytes exclude the handshake,
  the path setup and the drain after the window (`db292a6`, `0cdb36a`,
  `1f82ea0`).
- **A row needs proof.** Multipath must be negotiated before the window
  (`b914202`), every client socket must send and receive before it
  (`3a36d15`), and the client waits until the library reports each extra path
  validated, leaving out abandoned paths (`e2ffc2e`).
- **TQUIC's path proof is weaker.** TQUIC's C interface does not report path
  validation, so its client waits only until each path has received packets.
  Patching TQUIC's interface was rejected: the methodology states the limit
  instead (2026-12-13, `e2ffc2e`). XQUIC's interface keeps listing a closing
  path until it has closed.
- **A badly used path is flagged, not dropped.** A path under 1% of the window's
  bytes gives `multipath_status=path_below_share`, a path with none
  `path_unused`; such a row shows the library's scheduling and is never
  presented as aggregation. Only missing negotiation, or no data on any path,
  stops the run (2026-12-12, `0124c0a`, `1e5b42e`).
- **The settle gap is a recorded setting.** The extra paths settle for 30 ms
  (`QUICPERF_MULTIPATH_SETTLE_MS`) before the window; the value is printed on
  every multipath line because TQUIC's path split depends on it
  (2026-12-12, `16bb58c`, `1c0c26d`).
- **Several client threads settle after the start barrier** and keep their
  connection running while they wait there (`88380a2`).
- **Their measured windows start together.** A second barrier after the settle
  aligns the window starts, because a multi-thread result divides the total by
  the longest window and assumes the windows overlap. Without it, TQUIC's and
  XQUIC's starts spread 6 to 10 ms on loopback, 2.5 to 7% of their windows,
  and longer settles on shaped paths would spread them more. Result lines
  report the spread as `window_start_spread_us` (2026-12-13).
- **TQUIC's connections get unequal shares.** With 4 threads on 2 paths, its
  connections took 138 to 239 ms for the same download in one run. This is a
  result to show, not an adapter fault (2026-12-13).
- **`connect` and `resumed_connect` run with one client thread only.** They time
  the handshake only; more threads are reported unsupported until a shared
  window exists (2026-12-12, `75c0617`, `ec4b904`).
- **Multipath covers the scenarios with one connection per client thread.**
  `connect`, `resumed_connect`, `zero_rtt_reqresp` and `idle_footprint` report
  `multipath_not_wired_for_scenario`; `tcpperf` reports
  `requires_multipath_adapter` (`7b40a9a`, `3680e81`).
- **A packet's address must match a path.** A packet whose local or remote
  address matches no path stops the run instead of going out on path 0
  (2026-12-13, `a36cf62`). XQUIC names a packet's path by its path ID; an ID
  that no client socket carries also stops the run (2026-12-13).
- **DATAGRAMs start with the measured window** on every adapter, so the settle
  before the window stays quiet (2026-12-13, `f3420e6`).
- **An XQUIC DATAGRAM server accepts a client close as the end of the run.**
  After many DATAGRAMs the client's done signal can still sit in XQUIC's send
  queue when the client closes; the server's counters are not published, so a
  close is enough. A server acknowledgement in the protocol was the
  alternative (2026-12-13, `9803e1b`).
- **Shaped paths use a multihomed client.** Each path has its own client
  address and its own router namespace, shaped like the validated single path;
  the server keeps one address. This is the usual deployment, one host on two
  networks and one server; the paths share no link and no queue, and noq's
  single server address still holds. A server address per path was rejected:
  every adapter would need per-path server addresses (2026-12-14). The
  client's `QUICPERF_LOCAL_ADDRESS` and the server's `QUICPERF_REMOTE_ADDRESS`
  take one address or one per path, and other counts stop the run.
  Picoquic's BDP seed is refused with more than one path, because it would
  give path 0 the window of all paths (`3d996ab`). The runner refuses a shaped
  profile unless `QUICPERF_PATHS` equals its number of parts, so two paths
  never share one router; only loopback runs any number of paths. A shared
  bottleneck, RFC 6356's second goal, would be its own named setup
  (2026-12-16).
- **A client socket bound to no address uses path 0** (2026-12-29). The first
  root validation of `lte-good+5g-sub6-good` showed it: Linux applies the first
  source rule to such a socket and gives it that rule's address, although the
  client has no default route. The validator's check that such a ping fails
  is removed. Each path's probes raising only its own router's packet
  counters stays as the proof that the paths are separate; in that run path 0
  moved its router by about 16,000 packets and the other by 3.
- **Shaped rows use CUBIC by default** (2026-12-29). CUBIC (RFC 9438) is the
  only congestion controller all four libraries have; the `bbr` profile runs
  BBR version 3 in picoquic and noq and version 1 in XQUIC and TQUIC, so it
  stays as a separately labelled set. The default was BBR except on
  `dc-fabric-10g`. On `5g-sub6-good` alone with BBR, picoquic at `88da9a4`
  reached 11.8 Mbit/s of 200, where the old pin, noq, XQUIC and TQUIC reached
  161 to 171: its BBR leaves startup early when the delay varies by a few
  milliseconds. Rows taken with the old default are not comparable. No
  scheduler is common to all four, so each library keeps its own.
- **Named references for shaped-path results.** No IETF document defines a
  multipath QUIC benchmark, so the methodology is the fork's own. A multipath
  row is judged against the best single path, the first goal of RFC 6356,
  Section 2; each path is validated before it is measured, as in RFC 6349.
  draft-huitema-moq-qperfm defines a media workload and no measurement
  method; it is the model for a later latency and failover scenario
  (2026-12-14).

## Results and statistics

- **One path setting per run.** `RowKey` leaves out the path count; samples,
  appended sample files and combined sweeps that mix path settings are refused
  (`82be772`, `94c7580`), over the whole file or all sweeps, not only within a
  row, so a resumed run with another path count stops (2026-12-13). Putting a single-path baseline and a multipath row in
  one dataset waits for Phase 7.
- **Documented gaps are not failures.** Unsupported rows with the documented
  multipath reasons pass the audit, are listed after the result tables, and do
  not make a run partial; any other unsupported row does (2026-12-13,
  `01f1d0f`, `2b3cac2`, `7005bcf`).
- **Variance is shown, not averaged away.** XQUIC's two-path download on
  loopback is bimodal: most runs put 85 to 95% on one path, about a third
  split evenly at a quarter of the throughput. Such rows must show their
  spread (2026-12-13).
- **noq's `reqresp` uses one path.** noq fills its lowest path until it is
  congestion-blocked; small requests never block it, so the other paths stay
  unused. This is noq's scheduling, reported as `path_unused` (2026-12-13).

## Tests

- **The window test allows 16 MiB of unread data.** Bytes that arrived in the
  window but wait behind a packet on the other path are counted by the
  sockets, not by the application; XQUIC's even split leaves up to 13 MB so.
  The test passes within 15% of the measured bytes, or within 16 MiB, XQUIC's
  largest receive window (`XQC_MAX_RECV_WINDOW`), plus 5% of the measured
  bytes for packet headers and tags: one run left 15.9 MB unread. The first allowance, one
  connection window (64 MiB, `77f574e`), could hide a post-window leak of up
  to 64 MiB (2026-12-13).
- **Deferred tests.** A Rust test of noq's `stream_recv` with several chunks and
  a FIN, and a regression test for the barrier pump in `88380a2` (two threads
  wait too briefly to show it), wait in the backlog. The DATAGRAM test
  (`f3420e6`) replaces a direct test of `ef30c57`, which loopback cannot show.

## Repository

- **Removed:** `tools/emit-row-stats.py`, a copy of the adaptive suite's
  row-stats writer, and the picoquic congestion-controller suite, a
  single-path experiment from the original project (2026-12-13, `e599636`).
- **No GitHub workflow.** Checks run locally (2026-12-13).
- **Review prompts stay untracked** in `docs/reviews/`.
- **The libraries follow their newest upstream commit** (2026-12-28),
  because a benchmark on old pins misrepresents them. noq now comes from
  upstream `n0-computer/noq`: the fork branch held no change of its own.
  TQUIC stays at `50f5a55`, a branch with DATAGRAM support that TQUIC never
  merged; its main line has four later commits, none about performance, and
  no DATAGRAM interface. XQUIC moves from 1.9.2
  to `main` at `bce8210` although every version from 1.9.5 closes a connection
  with error 0x7 when 8192 received STREAM frames of one stream are unread,
  inside the 16 MiB window it advertises. On loopback with a 4 MiB
  `net.core.rmem_max`, 7 of 14 two-path downloads stopped that way and 4 of 4
  one-path downloads finished; such a row fails and is never repaired.

## Open

- **When to push.** Before Phase 5, after this batch's review and a decision
  on squashing the local commits, or after Phase 5.
- **Per-path RTT** moves to Phase 5, where shaped paths have round trips the
  settle gap must cover. Done: a profile of several paths gives the largest
  round trip of its paths, so the settle gap covers the slowest one.
- **Deferred findings of the pre-Phase-5 review** (2026-12-13):
  - Phase 5: noq's client assumes one server IP address with one port per
    path; per-path addresses in namespaces need per-path endpoints. The
    single server address of shaped paths keeps the assumption true. XQUIC's
    5 s limit on the DATAGRAM close could be short on slow, lossy paths.
    Server ports now stay below the kernel's ephemeral ports (32768). The
    runner's port check reads the host's sockets only; a namespace run needs
    none, because each sample sets up new, empty namespaces.
  - Phase 7: the audit accepts `multipath_not_wired_for_scenario` without
    checking that the run had two or more paths (the files it reads have no
    path column yet); `window_start_spread_us` goes into the samples and the
    audit; the start barrier's 3 ms lead is checked at 8 and 16 threads.
  - Later: the shell tests' random ports overlap the ephemeral range and have
    no cleanup trap; the results page shows an unset settle gap as `0 ms`.
- **picoquic DATAGRAM with two client threads** delivers about 3% of what it
  sends at about 70k DATAGRAMs/s, against 71% at 1.08 M/s with one thread, on
  one path. It predates this batch (`708bdd4`) and is not explained yet.
- **Deferred findings of the Phase 5 setup review** (2026-12-16):
  - The BDP window of an `A+B` profile is the sum of the path rates times the
    largest round trip. It overstates paths with very different round trips
    (`dc-fabric-1ms+lte-congested` reaches the 512 MiB cap); the right sum
    of each path's rate times its round trip needs per-path values in the
    binaries. For the first pair, `lte-good+5g-sub6-good`, the window is
    20.3 MB against 11.8 MB from per-path values; XQUIC's 16 MiB cap is also
    above 11.8 MB, so no library is limited by its window.
  - The settle gap and the window use the static round trip, not a trace's
    peak; this matters only for varying paths.
  - Kept as is: the idle-host gate blocks on any word of a command line that
    names a benchmark program, such as `/tmp/picoperf`. A false alarm stops
    the run and lists the process; a missed benchmark would bias a result.
  - To check on the first root run: the 1% margin for other routers'
    packets in the validator, and whether a varying path's `tc qdisc replace`
    resets the counters.
