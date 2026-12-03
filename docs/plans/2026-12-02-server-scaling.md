# Server scaling, phase 1: implementation record

Status: phase 1 of the [server scaling design](2026-12-02-server-scaling-design.md)
(§5, "cheap fixes, no structural change") is implemented: items 1.1, 1.2,
1.3, 1.3b, 1.4 (with its poll change), 1.5, 1.7, 1.8 and 1.9. Item 1.6 is
phase 2 by design; item 1.10 (the same-VM regression) was fixed separately
(dccbd36a) and is the base of this work. Baseline and tooling:
[server scaling measurements](2026-12-02-server-scaling-measurements.md).

## Result

Three of the four exit gates pass; one is missed.

| gate (design §5) | result | numbers (before → after) |
|---|---|---|
| local peak moves past 2 pairs | **missed** | every point rose, but the peak is still 2 pairs: p1/p2/p4/p8-c16 = 156/191/145/101k → 296/458/423/316k (5 repetitions each, medians) |
| no configured-peers cliff: local and loopback within 10% from 0 to 63 extra peers | **pass** | local-p1-c1 135.2 → 135.7k (+0.4%), local-p4-c16 383.9 → 412.7k (+7.5%, a noisy case), loop-tls-w4-c16 65.7 → 67.4k (+2.6%), loop-tls-w1-c1 14.7 → 13.8k (-6.1%). Before: 8.2-11x (local) and 1.5-3.7x (loopback, 12.0k vs 3.27k) slower at 63 |
| loopback +10-15% | **pass except one case** | loop-tls-w1-c1 +20.2%, fanin-tls-w4-c16 +24.9%, loop-hmac-w4-c16 +50.6%, loop-tls-w4-c16 **+8.2%** (sweep) / +9.8% (extra-peers run at 0) with the server's I/O thread on the other CCD; with `--io-cpu` on the clients' CCD it is 79.2k (+27% over the same build unpinned in that experiment, whose pinned run had two more server CPUs) |
| no case regresses more than 5% | **pass** | every measured case is faster than before; the smallest gain is loop-tls-w4-c16 +8.2% |

On the missed gate: the bridge lock is still global (phase 2), and 1.5 lifted
2 pairs (+29%) more than 4 (+5%), so the curve still bends at 2 pairs; 4
pairs reach 0.92x of 2 pairs (before 0.76x) and 8 pairs 0.69x (before 0.53x).
Phase 2 is the change aimed at this.

The 24 h soak gate of the design belongs to the phase as a whole; this pass
ran the 1 h `tools/peersoak` smoke (below).

## How it was measured

- Host: the workstation (Ryzen 9 9950X, two CCDs, Linux 6.17, gcc 13.3,
  OpenSSL 3.0.13, Go 1.27.1), as in the measurements.
- Pinning: the measurements doc's split, `server=2-9,18-25;
  client=10-15,26-31;a=2-15,18-31` (CPUs 0, 1, 16, 17 left to other
  services). A first baseline on the shifted split `4-9,20-25 /
  10-15,26-31 / 4-15,20-31` (CPUs 2-3 and 18-19 were lent to the regression
  bisect) was discarded when the tree was rebased onto dccbd36a and the CPUs
  came back; every number here is from the rebased tree on the split above.
- Each item was built at its own commit (`git archive | ssh … tar -x`,
  `make peer-bench`) and run with `tools/peerbench -matrix scale -reps 3`:
  the cases local-p1/p2/p4/p8-c16, local-p1-c1, loop-tls-w1-c1,
  loop-tls-w4-c16, loop-hmac-w4-c16, fanin-tls-w4-c16 (3 s windows after 1 s
  warm-up), and the extra-peers sweep (local-p1-c1, local-p4-c16,
  loop-tls-w1-c1, loop-tls-w4-c16 with 0, 15, 63 unreachable static peers,
  2 s windows). Medians. The local pair curve was re-run with 5 repetitions
  for the before and after builds.
- Load average before the runs was 1.2-2.5 (other services); the local
  4-pair case varies by up to ±15% between repetitions (lock hand-off), so a
  one-step change below that in it is noise (see 1.4).
- Raw results: `docs/benchmarks/2026-12-02-scaling-phase1.jsonl`. Every
  record carries `set` (before, 1.1 … 1.9), `commit` and `part` (sweep,
  peers-0/15/63, local5, place-off/place-io).

Throughput after each item (ops/s, medians; "+N" = N extra peers):

| case | before | 1.1 | 1.2 | 1.3 | 1.3b | 1.4 | 1.5 | 1.7 | 1.8 | 1.9 | final vs before |
|---|--:|--:|--:|--:|--:|--:|--:|--:|--:|--:|--:|
| local-p1-c16 | 157.2k | 227.2k | 228.2k | 224.3k | 254.1k | 237.2k | 296.2k | 302.4k | 307.3k | 294.5k | +87.3% |
| local-p1-c1 | 106.9k | 126.3k | 123.9k | 127.5k | 129.7k | 130.8k | 135.0k | 136.4k | 136.3k | 136.3k | +27.5% |
| local-p2-c16 | 190.4k | 298.9k | 310.6k | 317.4k | 337.1k | 317.6k | 434.8k | 446.7k | 443.2k | 455.6k | +139.3% |
| local-p4-c16 | 138.9k | 271.3k | 302.3k | 316.1k | 353.2k | 333.2k | 371.2k | 381.3k | 354.4k | 356.2k | +156.3% |
| local-p8-c16 | 101.0k | 242.6k | 289.4k | 284.8k | 286.8k | 284.8k | 316.1k | 316.7k | 318.4k | 315.3k | +212.1% |
| loop-tls-w4-c16 | 60.4k | 60.3k | 61.0k | 61.5k | 62.4k | 62.0k | 63.9k | 64.8k | 63.7k | 65.4k | +8.2% |
| loop-hmac-w4-c16 | 50.8k | 50.5k | 50.7k | 53.9k | 52.5k | 54.2k | 53.8k | 53.9k | 77.3k | 76.6k | +50.6% |
| loop-tls-w1-c1 | 12.3k | 12.0k | 12.1k | 13.3k | 13.5k | 14.1k | 14.7k | 14.7k | 14.7k | 14.7k | +20.2% |
| fanin-tls-w4-c16 | 49.6k | 49.3k | 50.9k | 56.1k | 57.2k | 57.5k | 59.9k | 62.5k | 61.8k | 61.9k | +24.9% |
| local-p1-c1 +0 | 106.5k | 124.7k | 122.7k | 127.5k | 130.0k | 127.0k | 136.1k | 135.2k | 136.6k | 135.2k | +26.9% |
| local-p4-c16 +0 | 145.5k | 303.7k | 356.0k | 305.0k | 337.2k | 310.7k | 355.4k | 395.4k | 399.2k | 383.9k | +163.9% |
| loop-tls-w4-c16 +0 | 59.9k | 60.6k | 61.4k | 62.3k | 62.0k | 62.8k | 61.9k | 65.1k | 65.1k | 65.7k | +9.8% |
| loop-tls-w1-c1 +0 | 12.0k | 12.1k | 12.1k | 13.3k | 13.5k | 14.1k | 14.3k | 14.8k | 14.7k | 14.7k | +22.7% |
| local-p1-c1 +15 | 36.9k | 125.3k | 128.0k | 128.6k | 131.8k | 128.6k | 131.7k | 134.8k | 135.3k | 135.0k | +265.4% |
| local-p4-c16 +15 | 42.0k | 269.9k | 332.7k | 321.4k | 355.7k | 315.4k | 314.6k | 433.2k | 403.9k | 368.1k | +776.4% |
| loop-tls-w4-c16 +15 | 52.4k | 53.1k | 54.6k | 62.3k | 61.9k | 62.2k | 52.0k | 63.8k | 64.6k | 67.3k | +28.4% |
| loop-tls-w1-c1 +15 | 7.7k | 7.6k | 7.7k | 13.1k | 13.2k | 14.7k | 12.5k | 14.4k | 14.4k | 14.6k | +91.1% |
| local-p1-c1 +63 | 11.4k | 125.3k | 124.5k | 127.3k | 132.3k | 129.2k | 135.1k | 135.5k | 136.5k | 135.7k | +1094.2% |
| local-p4-c16 +63 | 13.3k | 269.4k | 332.8k | 333.6k | 339.9k | 341.7k | 430.7k | 397.2k | 445.1k | 412.7k | +2999.2% |
| loop-tls-w4-c16 +63 | 39.6k | 39.6k | 39.9k | 61.3k | 61.8k | 61.6k | 62.3k | 62.7k | 66.9k | 67.4k | +70.3% |
| loop-tls-w1-c1 +63 | 3.3k | 3.3k | 3.3k | 12.6k | 12.7k | 13.1k | 13.6k | 13.7k | 13.7k | 13.8k | +323.5% |

The loop-tls-w4-c16 +15 dip at 1.5 (52.0k, three consistent repetitions)
did not recur at 1.7, 1.8 or 1.9 (63.8-67.3k) or in any other case of that
run; it is read as host interference, not as an effect of 1.5.

Latency and CPU (before → after, medians): local-p1-c1 p50 8 → 6 us,
11.6 → 9.0 CPU us per Call; local-p2-c16 p50 167 → 67 us, 14.5 → 7.0 CPU
us per Call; loop-tls-w1-c1 (one Call in flight over TLS) p50 83 → 67 us,
p99 95 → 75 us, 102 → 78 CPU us per Call; loop-tls-w4-c16 p50 1087 → 991
us.

## Items

### 1.1 `route_slot()` by index: 17c445a0

`route_spec()` puts the bridge's route slot and generation into
`PeerRouteSpec` (`transport_slot`, `transport_generation`; the dispatcher's
own `PeerRouteToken` is unchanged). `ready`, `reserve`, `publish` and
`fail` check that one slot against the full token and the same predicate
as before (owner, generation, `current()`, connection generation, session,
remote domain).

Before → after: local-p1-c1 +63 11.4 → 125.3k (the configured-peers cliff
of local traffic is gone), local-p2-c16 190 → 299k, local-p8-c16 101 →
243k; loopback unchanged.

Test: `test_peer_bridge` (new, white box, part of `test-peer-worker`):
another route's slot, an out-of-range slot and an old generation are
refused; a reservation whose slot is reused is refused at publish and its
charges return; a stale `fail` does not fence the replacement; local pair
specs are bound to owner and incarnation.

Ruling: the slot is checked with its generation, a stricter test than the
old scan (which matched session/connection/remote anywhere) — because a
reused slot must never match an old spec by construction, not by session
luck — cost if wrong: none found; a spec built without `route_spec()` (no
such caller) would be refused rather than found.

### 1.2 one transport check per route per admission: 30935b58, 058c1a13

An admission (one encode or decode) remembers up to 4 routes whose
transport check passed; `begin` and every PID of the body on such a route
cost nothing, a PID on another route costs one check per distinct route.
`message()` no longer checks before publish; `receive` starts with its
route checked. Active dispatcher routes form a list, so `route_of`,
`route_up`'s conflict check, the Unlink fallback and `stop` cost O(active
routes) instead of O(`max_routes`) (4097 with 63 peers).

Before → after (vs 1.1): local-p4-c16 271 → 302k, local-p8-c16 243 → 289k,
local-p4-c16 +0 304 → 356k; others within noise.

Test: `test_dispatch` admission_checks: one `ready()` per Send, Call and
receive, one more for a PID on another route, a body PID whose route is
down still refused on send (nothing published) and on receive.

Ruling: the check before publish is dropped, and `PeerTransport.publish`
now states that it must re-verify the route (the bridge does under
`bridge.mu`, the test transports do) — because it duplicated publish's own
check one call earlier, and a fence between the two is caught by publish in
both versions — cost if wrong: a transport whose publish does not verify
would accept a frame on a route fenced after reserve; only the bridge is a
production transport.

Ruling: a fifth distinct route in one admission is checked again each
time instead of growing the cache — a bounded stack array, no allocation in
the encoder — cost if wrong: bodies with more than 4 distinct remote
domains pay one lock per further PID, as before.

### 1.3 active lists, one lock per pass: 707253ad

Dense slot lists (O(1) add/remove) replace whole-table walks: active,
retiring and fail-requested routes (under `bridge.mu`, kept exact by
`set_active`/`set_retiring`/`set_fail_requested`), used egress and ingress
flows (I/O owner), each endpoint's installed routes (worker). `terminals`,
`flows_clean`, `credits`, `outgoing`, the stats snapshot, the worker drain's
retiring scan, `sync_routes`, `announcements` and `info_door`/door lookups
walk only them, with one lock per pass; peer names are compared without the
lock and published only on change.

Before → after (vs 1.2): loop-tls-w1-c1 +63 3.3 → 12.6k, loop-tls-w4-c16
+63 39.9 → 61.3k (the loopback cliff is gone), fanin-tls-w4-c16 50.9 →
56.1k, loop-tls-w1-c1 12.1 → 13.3k.

Test: `test_peer_bridge` lists_test: through route up, fence, terminals,
route down and flow create/clean (many freed in one pass) every list holds
exactly the slots whose flag is set.

Ruling: liveness for a pass is read once under the lock and used after it
— the per-slot locks it replaces also released the lock before acting, so
the check is at most one pass's work earlier — cost if wrong: a flow fenced
during the pass may get one more credit or data frame onto a connection that
`terminals` is about to fail, which the per-slot version allowed too.

Ruling: `sync_routes` keeps a per-candidate lock when copying a route value
— copying every candidate under one lock needs capacity-sized
`ServerPeerRoute` scratch per endpoint (megabytes at 63 peers) — cost if
wrong: one lock per newly installed route on a route change, not per frame.

Ruling: `fence_locked` and `mux_up`'s "queued failure" scan stay O(table)
— they run per fence or route up, never per frame, and phase 2 replaces
them with the connection word — cost if wrong: a fence storm with many
configured peers is slower, as today.

### 1.3b indexed per-frame lookups: db24b569

The inbox `channel_slot` (every reserve), the bridge's `ingress()`/
`egress()` (256 slots per frame) and the network's `tls_fd()` (all ends on
every TLS callback) become open-addressing indexes with backward-shift
deletion; channel and flow slots come from a stack of free slots, lowest on
top as the old first-empty scan chose them. The fd index holds hints that
are checked against the end, so a closed and reused fd never answers for
the old end.

Before → after (vs 1.3): local-p1-c16 224 → 254k, local-p4-c16 316 →
353k, local-p2-c16 317 → 337k; loopback within noise.

Tests: `test_inbox` channel_index_churn (20000 posts/takes over 96 keys
sharing buckets on a 32-slot table: per-key FIFO, refusal exactly when
full, `used_channels` follows a model); `test_peer_bridge` flow_index_test
(both flow tables filled with colliding keys, refused when full, freed in a
scrambled order with lookups between). `tls_fd` sits on every TLS callback;
the TLS network and server suites reconnect over reused fds.

### 1.4 no self-wake, with the poll change: 2006780b

`server_inbox_bind` binds an inbox to its consumer thread: a wake made by
that thread sets a flag instead of writing the pipe, and
`server_inbox_ready` reports the flag, queued frames, terminals or close.
The reactor binds its TX inbox and the owner's RX inbox
(`server_reactor_own_inbox`; the peer network adds its RX inbox) to the
polling thread and checks them right before `poller_wait`, polling with
timeout 0 while one holds work. Wakes from other threads still write the
pipe; `server_inbox_wait` returns at once for a remembered own wake.

Before → after (vs 1.3b): loop-tls-w1-c1 13.5 → 14.1k, +15 13.2 → 14.7k;
loop-hmac-w4-c16 52.5 → 54.2k. Local cases moved -6% (local-p1-c16 254 →
237k, local-p4-c16 +0 337 → 311k), but 1.4 does not touch the local path
(local pairs never cross `gogo-io`), local-p4-c16 varies ±15% between
repetitions, and those cases were back above 1.3b one item later; read as
noise.

Test: `test_reactor` own_publications (both backends): a seed frame
published before the poll blocks (the TLS-pending path) and a post by the
polling thread are taken without waiting for a 3 s timeout and leave no
pipe byte; a post from another thread still makes the pipe readable.
Without the check before `poller_wait` the reactor suites stall.

Ruling: only the reactor's TX inbox and the network RX inbox are bound
(the design's scope); the bridge's command inbox and the worker inboxes
keep pipe wakes — the I/O thread's own wakes of the command inbox are rare
(fences, a budget-limited credit pass), and binding a worker inbox would
need the same check in the worker loop — cost if wrong: a few pipe syscalls
per fence remain.

Ruling: binding follows the polling thread (rebound if another thread
polls an owned reactor) — tests poll owned reactors from their main thread
— cost if wrong: none; a reactor polled by two threads at once is already a
contract violation.

### 1.5 ready-channel FIFO in `take`: 2578e3fb

Channels with queued frames form an intrusive FIFO: a channel joins when its
first frame is queued; `take` pops the first, takes one frame and requeues
it at the end while it has frames.

Before → after (vs 1.4): local-p2-c16 318 → 435k, local-p1-c16 237 →
296k, local-p8-c16 285 → 316k, fanin-tls-w4-c16 57.5 → 59.9k,
loop-tls-w1-c1 14.1 → 14.7k.

Test: `test_inbox` ready_round_robin pins the order; the existing fairness,
credit and churn tests pass unchanged.

Ruling: the round order follows when a channel became ready instead of its
slot number — both are one frame per channel per round, and a slot order
needs a scan or a sorted structure — cost if wrong: a consumer that relied
on slot order (none; slots are assigned on demand) would see another order.

### 1.6: phase 2 (not done, by design).

### 1.7 TLS read-ahead with `SSL_has_pending`: b7bbc211

Read-ahead is on; `server_peer_tls_pending` reports `SSL_pending` or, unless
the last `SSL_read` wanted socket bytes (`starved`), `SSL_has_pending`.

Before → after (vs 1.5): fanin-tls-w4-c16 59.9 → 62.5k, loop-tls-w4-c16
63.9 → 64.8k, loop-tls-w4-c16 +0 61.9 → 65.1k.

Memory: OpenSSL heap per connection over a handshake and 50 x 16000 B
(`CRYPTO_set_mem_functions` counter, two connections, after the first
measurement's one-time library setup): 51.9 KiB with and without
read-ahead on macOS (OpenSSL 3.6.5), 52.8 KiB with and without on the
workstation (OpenSSL 3.0.13); the read buffer is allocated at full record
size either way.

Test: `test_peer_tls` read_ahead_buffered: two records in one socket read,
the second pending with no socket edge left; a partial record buffered but
not pending until the rest arrives. With `SSL_pending` alone the reactor
transport test stalls; with `SSL_has_pending` alone the partial check
fails (busy spin).

Ruling: `tls-connection-bytes` stays 64 KiB — measured per-connection
memory is unchanged by read-ahead — cost if wrong: none; the charge is a
budget, not an allocation.

### 1.8 OpenSSL SHA-256 for HMAC: c24e71d9, 943b36c1

With `GOGO_PEER_TLS` (gogo-server built with OpenSSL, the default) `Sha256`
wraps `SHA256_CTX` and calls OpenSSL's `SHA256_*` (SHA-NI on x86, the
ARMv8 extensions); HMAC keeps its copied inner/outer midstates. The
portable code stays for `PEER_TLS=0` and the boards.

Before → after (vs 1.7): loop-hmac-w4-c16 53.9 → 77.3k (+43%); HMAC is
now faster than TLS on this host (77k vs 64k).

Test: `test_hmac_openssl` (part of `test-peer-tls`): the FIPS 180-4 and
RFC 4231 known answers through the OpenSSL build.

Ruling: the deprecated `SHA256_*` API with `OPENSSL_SUPPRESS_DEPRECATED`,
not EVP — the HMAC keeps two precomputed midstates per key and copies them
per MAC; `EVP_MD_CTX_copy_ex` allocates on provider builds — cost if wrong:
when OpenSSL removes `SHA256_*`, switch to EVP with preallocated contexts.

### 1.9 `--io-cpu LIST`: 6b2e09a0

`gogo-server --io-cpu 2-3,18-19` pins the I/O thread (peer `gogo-io`, star
`gogo-reactor`) with `pthread_setaffinity_np` once it exists
(`ServerRuntimeConfig.io_cpus`); a list with a CPU outside the process's
affinity, or any list on a host without thread pinning, is a usage error.

Without the flag nothing changes (the 1.9 column equals 1.8 within noise).
Placement experiment (`part` place-off/place-io; server domains on CCD0
`2-9,18-25`, clients on CCD1 `10-15,26-31`; place-io adds CPUs 15,31 to
the server and passes `--io-cpu 15,31` to every process, so the pinned run
had two more CPUs in the server's set, which hold only its I/O thread; the
domains stayed on CCD0). Unpinned is 19-21% slower than pinned; the
measurements doc's 33% compares both processes on one CCD with two CCDs,
a different experiment:

| case | I/O thread unpinned (CCD0) | `--io-cpu 15,31` (CCD1, with the clients) |
|---|--:|--:|
| loop-tls-w1-c16 | 64.9k | 79.9k (+23%) |
| loop-tls-w4-c16 | 62.6k | 79.2k (+27%) |
| loop-hmac-w4-c16 | 76.8k | 96.0k (+25%) |

Tests: `test_worker` io_affinity (list syntax; on Linux `gogo-reactor`'s
`Cpus_allowed_list` is the list and an outside CPU is refused; elsewhere
any list is refused); `test_peer_worker` io_cpu_test (Linux: `gogo-io` is
pinned).

Ruling: every listed CPU must be allowed, not the intersection — like
`--cpu`, a typo should not silently pin elsewhere — cost if wrong: a list
written for a larger machine must be trimmed.

Ruling: a non-Linux host refuses `--io-cpu` at the command line (exit 1),
while `--cpu` fails only its domain — the I/O thread has no per-domain
failure to report into — cost if wrong: a portable launch script must drop
the flag on macOS.

Ruling: `--io-cpu` also pins the star's `gogo-reactor` — one I/O-thread
option for both modes — cost if wrong: none.

## Tests

- macOS (M3 Ultra): `make test` passed; every peer and server `-san` and
  `-tsan` target passed (29 targets; `test-peer-tls-san` failed first on
  `sprintf` in `test_hmac.c` under the SDK's deprecation, fixed in
  943b36c1, then passed).
- Linux (workstation, everything pinned to CPUs 2-15,18-31): `make test`
  passed (it skips `vmsize`: no Xtensa compiler there); every peer and
  server `-san` target passed, and every `-tsan` target passed under
  `setarch $(uname -m) -R`, including test-peer-tls-network(-san/-tsan) and
  test-peer-server-tls(-san/-tsan). Two test-only build errors that macOS
  did not show were fixed and the targets rerun: `test-peer-tls-san`
  (`poll.h` included before the fixture's feature macros, 51f57164) and
  `test-workers` (`-Wformat-truncation` in io_affinity, 8c9963a9).
- Soak: `tools/peersoak` 1 h smoke on the workstation (CPUs 2-15,18-31,
  the defaults: 4 nodes plus a transient one, 3 domains each, faults
  hup/kill/term/join) on the phase 1 tree: PASS, 0 violations, 71 faults,
  55 quiet checks ok, 14.6M Calls and 6.9M sink messages with no gap or
  duplicate, RSS at most 16 MiB per process and no growth after warm-up.
  `test-workers`(-san, -tsan under `setarch -R`) also passed there after
  8c9963a9 (the Linux `--io-cpu` checks ran).
- VM core size (`make vmsize`): 34427 bytes, unchanged (no file under
  `runtime/vm` changed; the history's last row, 34423 at 683b395, predates
  unrelated VM commits).

## Deferred

- Item 1.6 (one validity check per drained batch): phase 2, as the design
  says.
- The `run_io`/network per-step loops over all ends and configured peers
  (deadlines, heartbeats, retry timers, `output`, the names compare) are
  still O(ends) per pass without a lock; they did not show at 63 extra peers
  (loopback within 6%), so they were left.
- The local peak gate needs phase 2 (the global bridge lock).
