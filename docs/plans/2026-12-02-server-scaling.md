# Server scaling, phases 1 to 3: implementation record

Status: phases 1, 2 and 3 of the
[server scaling design](2026-12-02-server-scaling-design.md) are
implemented; the standing credit window (§8) is not.

- Phase 1 (§5, "cheap fixes, no structural change"): items 1.1, 1.2, 1.3,
  1.3b, 1.4 (with its poll change), 1.5, 1.7, 1.8 and 1.9. Item 1.6 is
  phase 2 by design; item 1.10 (the same-VM regression) was fixed separately
  (dccbd36a) and is the base of this work. The sections from "Result" to
  "Deferred" below are phase 1's.
- [Phase 2](#phase-2-the-bridge-split) (§6, the bridge split): the route,
  connection and endpoint words, no shared lock on the per-message path,
  item 1.6, two worker-loop fixes the split exposed, and a review fix (a
  retiring pair's idle receiver, 2.4). All its gates pass.
- [Phase 3](#phase-3-io-shards) (§7, I/O shards): `--io-threads K`, each
  I/O thread owning its connections from the first byte over a shared
  control block, per-peer route ranges, no bridge lock on the I/O side's
  per-frame path. Every gate passes (4.55x at K=4 on 16-client fan-in).

Baseline and tooling:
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

### 1.6: done in phase 2 ([below](#16-one-validity-check-per-drained-batch-in-21)).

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

## Phase 2: the bridge split

Design §6: route state read without a lock, one control lock for the rare
transitions, per-endpoint state for the rest. Built on phase 1 (5a99d226).

### Result

Every gate passes.

| gate (design §6, §9; task) | result | numbers (before → after) |
|---|---|---|
| local peak moves past 2 pairs | **pass** | p1/p2/p4/p8/p16-c16 = 308/440/375/315/247k → 299/584/1079/1920/2429k (5 repetitions, medians); the curve rises through 16 pairs, the largest case measured (32 domains on 28 CPUs) |
| §6 exit: 8 pairs at least 4x the 1-pair rate (target 6x) | **pass** | 6.4x (before 1.0x); 16 pairs 8.1x |
| §6 exit: `bridge.mu` acquisitions per Call under 1 on the steady path | **pass** | 250 acquisitions in a 2 s window at 1, 8 and 16 pairs alike, all by `gogo-io`'s timed passes: 0.0004 per Call at 1 pair, 0.00007 at 8 (before: 19.4-21.7) |
| no case regresses more than 5% | **pass** | the only case below its baseline is local-p1-c16, -2.8% in the sweep and -0.5% in an alternating A/B run (301.5 → 300.1k) |
| 0 → 63 extra peers within 10% | **pass** | local-p1-c1 141.9 → 143.7k (+1.3%), local-p4-c16 1081.3 → 1081.7k (0.0%), loop-tls-w4-c16 74.5 → 70.1k (-5.9%), loop-tls-w1-c1 14.9 → 13.8k (-7.4%) |
| all tests and TSan clean | **pass** | see [Tests](#tests-1) |

Throughput, before (5a99d226) and after (79ede84f), medians, ops/s:

| case | before | after | change |
|---|--:|--:|--:|
| local-p1-c16 | 307.9k | 299.1k | -2.8% |
| local-p2-c16 | 439.7k | 584.0k | +32.8% |
| local-p4-c16 | 374.8k | 1079.0k | +187.9% |
| local-p8-c16 | 315.4k | 1919.8k | +508.6% |
| local-p16-c16 | 246.8k | 2429.0k | +884.2% |
| local-p1-c1 | 134.7k | 144.3k | +7.1% |
| loop-tls-w1-c1 | 14.6k | 14.7k | +0.9% |
| loop-tls-w4-c16 | 66.6k | 70.7k | +6.2% |
| loop-hmac-w4-c16 | 78.4k | 78.4k | 0.0% |
| fanin-tls-w4-c16 | 62.1k | 63.3k | +1.9% |
| local-p1-c1 +0 / +63 | 135.2k / 135.2k | 141.9k / 143.7k | +4.9% / +6.2% |
| local-p4-c16 +0 / +63 | 435.2k / 376.5k | 1081.3k / 1081.7k | +148.5% / +187.3% |
| loop-tls-w1-c1 +0 / +63 | 14.7k / 13.7k | 14.9k / 13.8k | +1.0% / +0.9% |
| loop-tls-w4-c16 +0 / +63 | 65.6k / 65.8k | 74.5k / 70.1k | +13.5% / +6.5% |

Latency and CPU (before → after, medians): local-p8-c16 p50 415 → 63 us,
46.5 → 7.2 CPU us per Call; local-p16-c16 p50 1023 → 95 us, 102.6 → 10.1;
local-p4-c16 p50 175 → 57 us; local-p1-c1 p50 7 → 6 us, 9.1 → 8.5. The
loopback cases are bound by the one I/O thread (phase 3); they moved by the
lock-free `outgoing_release` and the I/O passes no longer waiting for
workers.

What limits the local curve now: the per-destination inbox mutexes. At 8
and 16 pairs they are the only locks with contention (7-9% of acquisitions
contended, 12-17% of a thread-second waiting per worker), with 8.8 (8
pairs) and 5.2 (16 pairs) acquisitions of all mutexes per Call, every one an
inbox mutex. At 16 pairs 32 domains share 28 CPUs.

### How it was measured

- Host, pinning, tools and windows as in phase 1: the workstation, `server=2-9,18-25;
  client=10-15,26-31; a=2-15,18-31`, `tools/peerbench -matrix scale`, 3 s
  windows after 1 s warm-up (2 s for the extra-peers sweep). Other
  services ran on the host; each record carries its load averages
  (`load_before`, `load_after`).
- A fresh baseline on origin/main at 5a99d226, built in its own tree, then
  the same cases at each step: local-p1/p2/p4/p8/p16-c16 with 5
  repetitions (`part` local5), the sweep local-p1-c1, loop-tls-w1-c1,
  loop-tls-w4-c16, loop-hmac-w4-c16, fanin-tls-w4-c16 with 3 (`sweep`), and
  local-p1-c1, local-p4-c16, loop-tls-w1-c1, loop-tls-w4-c16 with 0 and 63
  unreachable static peers with 3 (`peers-0`, `peers-63`). Steps 2.1 and
  2.2 ran local5 only; the baseline and the final tree ran everything.
- local-p1-c16 was also run alternating trees, 3 repetitions per round
  (`ab-p1`: baseline and 2.1, 3 rounds; `ab2-p1`: baseline, 2.2 and 2.3,
  2 rounds), because
  its first result was 5% low (see 2.3).
- Mutex counts: `mutexprof` (LD_PRELOAD) on local-p1/p8/p16-c16 of the
  final tree, 2 s windows (`part` mutexprof; its throughput carries the
  profiler's overhead). Profiles: `perf record` and `perf stat` probes
  (`tools/peerbench/probe.sh record|stat`), not kept.
- Raw results: `docs/benchmarks/2026-12-02-scaling-phase2.jsonl`. Every
  record carries `set` (before, 2.1, 2.2, final, 2.4), `commit` and `part`. The
  `commit` fields name the trees as measured, before the branch was rebased
  onto 6f537646: 0013e7dc, e61081e4 and 86d2de1a are now b2d34929,
  d55516f0 and 79ede84f, with the same bridge and worker code (the rebase
  merged an unrelated `pump` call into the worker loop).

Throughput after each step (ops/s, medians of 5):

| case | before | 2.1 | 2.2 | 2.3 (final) |
|---|--:|--:|--:|--:|
| local-p1-c16 | 307.9k | 290.4k | 289.7k | 299.1k |
| local-p2-c16 | 439.7k | 601.6k | 566.6k | 584.0k |
| local-p4-c16 | 374.8k | 1099.0k | 1083.8k | 1079.0k |
| local-p8-c16 | 315.4k | 1812.9k | 1874.6k | 1919.8k |
| local-p16-c16 | 246.8k | 2184.8k | 2372.6k | 2429.0k |

local-p2-c16 varies between runs (601.6k, 566.6k, 584.0k on trees whose
2-pair path does not differ); read it as about 580k.

### Items

#### Word protocol model: 2f184972

`runtime/server/test/test_peer_words.c` (part of `test-peer-worker`)
explores every interleaving of a model of the protocol, each step one
seq_cst load or store or one critical section: two writers (a worker's
fail and the control thread's down, clean and reuse) and two readers (a
sender that watches the journal, sends on two routes of one connection
and syncs; a receiver that watches, drains and syncs), a new local pair
whose receiver has not seen `dirty`, and the `credit_blocked` exchange.
Explored states are memoized (12393 for the first model after 2.4). Each rule also
runs broken and must produce its violation: DOWN appended before the
words, routes fenced one by one instead of by the connection word (both:
a program that saw DOWN still sends), pending incremented after the check
together with no `cleaned[]` handshake (a frame of the old generation is
published into the reused slot; either guard alone prevents it), a
record for a valid but uninstalled route dropped (a frame is lost), and
`credit_blocked` stored after the last reservation attempt (the I/O thread
sleeps with free storage).

#### 2.1 the bridge split: b2d34929

Words (design §6.2): every route slot has an atomic word `generation << 3 |
active | fenced | retiring`, every connection one word `generation << 1 |
fenced` (network connections by peer slot, local pairs by pair index after
them), every endpoint one word, its boot while online and 0 otherwise. All
seq_cst; `set_active`, `set_retiring`, `set_fenced`, `conn_fence`,
`server_peer_bridge_online` and `_detach` store them under `bridge.mu`, and
every transition stores them before its UP, DOWN or CHANGED event. A fence
stores the connection word first, which closes every route of the
connection in one store, then each route's word before its DOWN.
`mux_up`'s "queued failure may precede" scan became a check of the
connection word, `fence_locked` walks the active list instead of the table.

Per-message path: `ready`, `reserve`, `publish` and `cancel` take no lock.
A worker binds each route it installs (`OwnerRoute`: spec, generation,
connection index, source boot; bound before `peer_dispatch_route_up`,
which calls `ready`), and the check compares the route's word with its own
copy's generation, the connection word with its connection generation,
`stopping`, and for a local pair both endpoint words with the boots it was
built for. `reserve` charges the route's pending and the target's RX
pending (or `tx_pending`) first, then checks. The fields that never change
after `server_peer_bridge_new` (`local`, `owner`, `target`, `reverse`) are
read directly; the shared value never is. A full queue or a failed publish
takes the lock to fence, only if the slot still holds the reserved
generation.

Drain: each record is checked the same way (item 1.6, below). A record
whose route word is current for its generation but whose route the worker
has not installed sets `dirty` and syncs before it is dispatched. The
`cleaned[]` pass needs the lock, so it runs only when the retire epoch
(bumped when a route starts retiring) moved or a retiring slot still waited
for this endpoint at the last pass. `credit_blocked` is stored by the I/O
thread before it retries the failed reservation once, and read (load, then
exchange) by a worker after it released RX storage. Pending counters are
atomics; `watchers`, late replies and the local statistics are atomics or
per-endpoint counters (on the endpoint's own cache line) summed by readers.
`outgoing_release`, `detach`'s record release and `flushed` no longer lock.

Before → after: local-p1/p2/p4/p8/p16-c16 = 308/440/375/315/247k →
290/602/1099/1813/2185k. local-p1-c16 fell 5.7% (fixed by 2.3).

Tests (`test_peer_bridge`, white box, with dispatcher and mux stubs through
test seams in the bridge file):

- event order: a hook at every event append checks, at a DOWN, that no
  bound route of that session is live for any endpoint, at an UP that the
  route and connection words are live, and for local events the endpoint
  word; driven through a connection fence of two routes (the second route
  is closed before the first DOWN), a fenced connection's late route
  (comes up fenced), a domain down on a live connection, a newer connection
  on the same index, and detach/online.
- charge first: a hook inside the word check requires the route's pending
  to be charged already, for live and refused reservations, network and
  local.
- new pair: `local_routes` brings a pair up, the receiver's `dirty` is
  cleared by hand, the sender's three frames are delivered (forced sync);
  a frame fenced after publish is dropped with its charges returned; the
  pair goes down, an owner that still has the route installed does not
  mark it cleaned, both owners clean, the next generation comes up and
  carries a frame.
- `credit_blocked`: a hook between the flag store and the retry requires
  the flag set and frees RX storage, and the retry must use it; with RX
  still full, a worker drain that releases a record clears the flag and
  wakes the I/O thread.
- stress (fence under load, design §6.5): 16 domains each send on their
  local pair and on network routes and drain, watching the journal; a
  control thread fences, downs, cleans (`terminals`) and reuses 4
  connections of 4 routes (`mux_up` asserts nothing is pending on a reused
  slot), runs `local_routes`, and consumes the TX queue; domains also fail
  their pair now and then. Checked: a send on a session whose DOWN the
  domain had already seen is refused; a slot is never reused while one of
  its records is being delivered; every terminal is cleaned once per
  generation; after quiescing every pending counter, `tx_pending` and queue
  is zero; the words match the control copy. 1.5 s by default
  (`GOGO_BRIDGE_STRESS_MS`): about 1.5M local and 0.3M network sends and
  1600 connection cycles plain, 0.5M/0.3M and 1900 cycles in 10 s under
  TSan on macOS.
- `words_match` (route, connection and endpoint words equal what the
  control copy implies) after every step of the older tests too.

Mutation check (not committed): each of these edits makes one of the tests
above fail, and the unmodified file passes: no connection-word fence;
connection word fenced after the events; DOWN before the word in
`mux_down`; UP before the word in `mux_up`; endpoint word cleared after
the local DOWN; charge after the check; no forced sync; `credit_blocked`
stored after the retry; no retry; `cleaned[]` marked while the route is
still installed. (2.4 adds two more: no release wake, no backstop.)

#### 1.6 one validity check per drained batch (in 2.1)

The design moved it here "with a re-validation of the rest of the batch
whenever a sync ran mid-batch". With the lock gone the per-record check is
a handful of seq_cst loads of read-mostly lines, so each record keeps its
own check; a route that goes down mid-batch stops at the next record.

#### 2.2 no runtime lock on every worker pass: d55516f0

With `bridge.mu` gone, mutexprof showed `runtime.mu` (worker_posix.c) as the
next shared lock: every pass took it three times (`control()` for stop and
the probe, `lifecycle()` for the drain request, the per-step statistics),
47% contended at 8 pairs, 3 s of waiting per 2 s window across the workers.
`stop`, `drain`, `probe` and `stopping` are now atomics, still written
under `runtime.mu` and followed by the domain's control wake; the owner reads
them without it. The per-step statistics (state, step calls, last step,
CPU, memory, probe ack) are relaxed atomics that `server_domain_stats`
fills in; `lifecycle()` takes the lock only once a drain was requested.

Before → after (vs 2.1): local-p16-c16 2185 → 2373k, local-p8-c16 1813 →
1875k; the smaller cases within noise.

Tests: the existing `test-workers` and `test-peer-worker` suites (stats,
probes, drains, restarts) and their TSan runs.

#### 2.3 one thread CPU clock read per step: 79ede84f

local-p1-c16 stayed about 5% under its baseline after 2.1 and 2.2 (290k
against 301-308k), with every bridge function cheaper in the profile. The
cause is the worker loop: without the lock each worker makes more, shorter
passes per frame (mutexprof: 1.09 passes per frame before, about 1.9
after 2.1, counted by `runtime.mu`, which every pass took three times;
`perf stat`: context switches per Call 0.59 → 0.68), and every
pass read `CLOCK_THREAD_CPUTIME_ID` twice, a system call on Linux (no
vDSO). The value read after a step now also serves the next pass's
cpu-percent throttle check (a waiting thread spends no CPU).

Before → after: alternating A/B of local-p1-c16, 2 rounds of 3: baseline
301.5k, 2.2 290.1k, 2.3 300.1k; in the sweep 289.7 → 299.1k (2.2 → 2.3),
local-p16-c16 2373 → 2429k.

Tests: `test-workers` (the throttle and statistics tests) passed.

#### 2.4 review fix: a retiring pair's idle receiver: 297d9217, ff601553

Review finding (Important, liveness). A sender that has not synced yet
keeps sending on a retiring local pair; each refused `reserve` charges the
receiver's RX pending, sees the dead word and uncharges. A receiver whose
`cleaned[]` pass ran inside such a window saw its pending charged, owed
another pass (`retire_left`), and had nothing queued to wake it: an idle
receiver slept in `poll`, the pair stayed retiring, and Calls between the
two domains failed until some unrelated route change woke it. The stress
test missed it because every domain drains continuously; the model missed
it because its receiver re-checked pending in a blocking guard instead of
running only when woken.

Fix: `uncharge` (a refused reserve, `cancel`) wakes the target when the
RX pending it returns reaches zero on a retiring route (both sides
seq_cst, as `record_done` already did for the sender's charge), and
`local_routes` wakes an owner that still owes its pass with nothing
pending, for both slots of a retiring pair, as a backstop (at most once per
I/O pass).

Tests. The model (297d9217) gained model 4: the receiver runs its pass
only when woken and gates it on the retire epoch or an owed slot, the
sender charges the route and the receiver's RX pending per refused
reserve; without both wakes it finds the pair stuck (90 states), either
wake alone suffices. Model 1's reuse became three steps (terminals
snapshot, `mux_cleaned`, `mux_up`), still with no violation. The white-box
`retiring_pair_test` (ff601553) drains the receiver inside a refused
reserve's charge window through the live hook (it then owes a pass, with
nothing pending), checks that the uncharge woke it, consumes that wake
without draining, checks that the next `local_routes` wakes it again, then
that the pair comes back as generation 2 and carries a frame. Without the
release wake it fails at the first wake check; without the backstop at the
second.

Cost: local-p1-c16 and local-p8-c16 alternating with 2.3, 2 rounds of 3
(`part` ab3): 303.0k → 301.5k (-0.5%) and 1909k → 1927k (+0.9%), within
noise; the wake is off the steady path (it needs a retiring route).

### Rulings

Ruling: the connection word is keyed by the network peer slot (the local
pairs after them) and holds the lease generation, not the session — because
the lease claims a new generation only after every route of the previous
one was cleaned (`claim` needs the lease free), so (slot, generation)
names one connection — cost if wrong: a route on a second connection
sharing slot and generation would be closed early (fail closed), never
admitted wrongly. The white-box tests that reused a generation with a
different session were changed to use a new connection.

Ruling: the route word keeps the generation's low 61 bits — 3 flag bits
in one 64-bit word — cost if wrong: after 2^61 route ups of one slot an old
generation could match; local pairs stop at 2^61 (the mux's own limit is
2^64 as before).

Ruling: the hot path reads the worker's own bound route copy, and
`bound` is set before `peer_dispatch_route_up` — because the dispatcher's
`route_up` calls `ready`, and the copy is what makes the check need no
shared value — cost if wrong: none found; a route the dispatcher refuses is
unbound again before the next call.

Ruling: item 1.6 is a per-record lock-free check, not a batched one — the
design batched it to save locks; without the lock there is nothing to
batch and DOWN ordering holds per record — cost if wrong: about five
loads per record.

Ruling: the design's "checks the words again after publishing" is read as
the second check inside `publish`, before the frame enters the inbox; a
fence after that is caught by the consumer (drain or the I/O thread's
`tx_live`), as the design says — cost if wrong: a frame published in the
same instant as a fence returns OK to its sender and is dropped by the
consumer, exactly as a fence just after publishing was under the lock.

Ruling: the control lock keeps its name `bridge.mu` (the design calls it
`control.mu`) — it is that lock, now off the per-message path; renaming
it changes no behavior — cost if wrong: a reader of the design looks for
`control.mu` in the code.

Ruling: pending counters use seq_cst, not the table's "relaxed increments,
release on the last decrement" — the rule text says seq_cst, the model
relies on it, and x86 read-modify-writes are full barriers anyway — cost
if wrong: a few cycles per message on ARM.

Ruling: `credit_blocked` is retried once and left set when the retry
succeeds — clearing it could lose another grant's flag — cost if wrong:
one spurious I/O wake after the next RX release.

Ruling: the `cleaned[]` pass runs on an epoch change or an owed slot, not
every batch — it needs `bridge.mu`, which the steady path must not take —
cost if wrong: an endpoint that missed an epoch would never mark a slot
cleaned; `attach` forces a first pass and an owed slot is retried every
batch until done.

Ruling: `fence_locked` walks the active list, not per-connection route
lists (design §6.3) — an inactive route was fenced when it went down or
retired, so only active ones can need it, and fences are rare — cost if
wrong: a fence costs O(active routes) instead of O(routes of the
connection).

Ruling: the white-box tests reach the dispatcher, mux and three ordering
points through macros in `peer_bridge_posix.c` that default to the real
calls — the tests compile that file — cost if wrong: none at run time; the
seams are visible in the source.

Ruling: the worker statistics use relaxed atomics and the flags
seq_cst atomics written under `runtime.mu` (2.2) instead of a per-domain
lock — readers already copy under `runtime.mu`, and the owner must take
nothing shared per pass — cost if wrong: a stats snapshot can mix fields
of two consecutive steps.

Ruling: one thread CPU clock read per step (2.3) — the throttle's view
lags by the CPU the thread spends between the end of one step and the
next check (`server_peer_bridge_drain`, `lifecycle`, the local pump; the
poll itself costs none) — cost if wrong: the cpu-percent throttle may allow
one more step per window.

### Tests

- macOS (M3 Ultra): `make test` passed; the 31 peer and server `-san` and
  `-tsan` targets passed, except that the first `test-peer-worker-san` run
  caught a heap overflow in the new `credit_blocked` test (a record written
  past a 64-byte reservation; test only), fixed in 06b49970, after which
  `test-peer-worker`, `-san` and `-tsan` passed. The TSan stress with
  `GOGO_BRIDGE_STRESS_MS=10000`: 470k local and 340k network sends, 1883
  connection cycles, no report.
- Linux (workstation, tests on CPUs 10-15,26-31 under `setarch -R`, the
  soak on the others): the 31 `-san`/`-tsan` targets passed (the
  `test-peer-worker` ones with 06b49970). `make test` aborted at
  `test_peer_bridge` on the first run (glibc `free(): invalid pointer`,
  the same overflow) and passed after the fix. The TSan stress for 20 s:
  2.5M local and 1.6M network sends, 9312 connection cycles, 37264
  terminals, no report; the plain 1.5 s run makes 5.2M local sends.
- Soak: `tools/peersoak` 1 h smoke on the workstation (CPUs 2-9,18-25, the
  defaults: 4 nodes plus a transient one, 3 domains each, faults
  hup/kill/term/join) on 06b49970: PASS, 0 violations, 76 faults, 56 quiet
  checks ok, 14.8M Calls and 7.4M sink messages with no gap or duplicate,
  RSS at most 16 MiB per process. One node's quiet-window RSS rose from
  15.7 to 16.7 MiB over the hour (slope 1.0 MiB/h, 12 windows; the others
  0); the driver does not count it as a violation, and a longer run would
  tell whether it levels off.
- After the review fix (2.4, on the branch rebased onto 6f537646): macOS
  `make test` and the 31 peer and server `-san`/`-tsan` targets passed
  again; Linux (CPUs 2-15,18-31, TSan under `setarch -R`)
  `test-peer-worker` and `test-workers` with their `-san` and `-tsan`
  variants passed, and the 20 s TSan stress ran 1.8M local and 1.2M
  network sends and 7233 connection cycles with no report. The soak above
  ran before 2.4.
- VM core size (`make vmsize`): 34427 bytes, unchanged (no file under
  `runtime/vm` changed).

### Deferred

- The budget root's atomics (design §6.2 "hot-path fields"): every queued
  frame still charges the process node with compare-and-swap loops. At 16
  pairs `add` and `server_budget_release` are about 2% of the process's
  cycles; per-endpoint counters would need a new way to enforce the
  process cap.
- Per-connection route lists and per-shard active lists (§6.3), waking the
  owning shard (§6.4): phase 3, with the shards.
- The inbox mutex is now the most taken lock (5-14 acquisitions per Call)
  and the only contended one at 8 and 16 pairs.
- Step 2.1 is one commit: the words, their lock-free readers and the
  tests of their ordering rules are one protocol; the model test came
  first on its own.

## Phase 3: I/O shards

Design §7: `--io-threads K` runs K I/O threads, each owning its connections
from the first byte, over a shared control block for peer-keyed state.
Built on phase 2 (71a0ad43).

### Result

Every gate passes.

| gate (design §7, §9; task) | result | numbers |
|---|---|---|
| network throughput scales with I/O threads: K=4 with 4 or more peers at least 3x the single-shard rate, no client `gogo-io` at 0.9 core | **pass** | fanin-tls-w16-c16 (one server, 16 client processes): 62.8k / 125.8k / 285.5k Calls/s with K = 1 / 2 / 4, **4.55x** at K=4 (2.00x at K=2); busiest client `gogo-io` 0.61 core. fanin-w4 (3.71x) and fanin-w8 (3.78x) do not count: a client reached 0.98 and 0.93 core |
| `--io-threads 1` within 5% of phase 2 in every case | **pass** | every case within 5%: the lowest are local-p16-c16 -3.4% and local-p1-c1 -2.1% in the alternating A/B (sweeps -2.7%, -2.8%), local-p8-c16 -3.9% in its sweep and -1.8% in the A/B; loop-tls-w4-c16 with 63 extra peers read -16.8% in its first sweep, the case's bimodality (+0.2% in the A/B); every other case between -2.5% and +17.8% |
| 0 → 63 extra peers within 10% | **pass** | K=1: local-p1-c1 -0.2%, local-p4-c16 -0.8%, loop-tls-w1-c1 -4.6%, loop-tls-w4-c16 +3.8% (A/B; -18.5% in its first sweep, the bimodality below); K=4: +1.6%, +3.0%, -7.1%, +9.2% |
| all tests and TSan clean | **pass** | see [Tests](#tests-2) |

What K does not change: one connection (two processes, loop-*) stays at
its single-thread rate, because the connection lives on one shard, and
the local curve is the same at K = 1, 2 and 4 (local pairs never use an
I/O thread).

Proposed default: `--io-threads` = min(4, max(1, cores/8)), capped by the
peer capacity (`max-peers` with discovery, the static peer count
otherwise), as design §7.1 and §12 propose: 4 on this 32-thread host, 1
for a process with one peer. The cost of an extra shard is an idle thread
and about 0.6 MiB (below); one connection and local traffic do not change
with K, and fan-in with many peers scales to 4.55x at 4. The default stays
1 in this change.

### How it was measured

- Host, pinning, tools and windows as in phases 1 and 2: the workstation
  (Ryzen 9 9950X, Linux 6.17, gcc 13.3, OpenSSL 3.0.13, Go 1.27.1),
  `server=2-9,18-25; client=10-15,26-31; a=2-15,18-31`, `tools/peerbench
  -matrix scale`, 3 s windows after 1 s warm-up (2 s for the extra-peers
  sweep), medians. `-io-threads K` passes `--io-threads K` to the measured
  process only (the server, or `a` in the local cases); every client runs
  one I/O thread.
- A fresh baseline on origin/main at 71a0ad43 (`set` before), built in its
  own tree, and the branch at 95e92cb1 with `--io-threads` 1, 2 and 4
  (`set` k1, k2, k4); the commits after it change the drain wait, the
  order of a shard's teardown, a header and a test, none of the measured
  paths. `part` sweep: loop-tls-w1-c1, loop-tls-w4-c16,
  loop-hmac-w4-c16, fanin-tls-w4/w8/w16-c16 and local-p1-c1, 3
  repetitions; `part` local5: local-p1/p2/p4/p8/p16-c16, 5 repetitions;
  `part` peers-0 and peers-63: local-p1-c1, local-p4-c16, loop-tls-w1-c1,
  loop-tls-w4-c16 with 0 and 63 unreachable static peers, 3 repetitions
  (before, k1, k4); `part` place-off and place-shard (K=4, two alternating
  rounds of 3): no `--io-cpu`, and `--io-cpu '0=2,18;1=3,19;2=4,20;3=5,21'`
  (one core with its SMT sibling per shard, inside the server's CPUs);
  `part` ab (local-p1-c1, local-p8-c16, local-p16-c16) and abpeers-0/63
  (loop-tls-w4-c16, 2 s): before and k1 alternating, 3 rounds of 3.
- The design's gate case is fan-in with at least 4 peers, and a run in
  which a client's `gogo-io` reaches 0.9 core does not count. Every client
  runs one I/O thread, so with few clients the clients saturate before the
  server: at K=4, fanin-w4's clients use 0.98 core each and fanin-w8's
  busiest 0.93 (the shard 0 client, alone on its shard). fanin-w16 (16
  client processes) keeps every client at 0.61 core or less and is the
  gate case; the other two are reported but do not count.
- Raw results: `docs/benchmarks/2026-12-02-scaling-phase3.jsonl` (502
  result records, 52 runs: 382 and 36 here, the rest the review check
  in 3.8). Branch hashes, in this section and in the records' `commit`,
  are those after the rebase onto 4f38a94f (a docs-only commit); the
  trees measured had the same code. Every record carries `set`, `commit` and
  `part`; the run records also carry `io_threads` and `server_args`.

Throughput by I/O threads (Calls/s, medians of 3; the server's `--io-threads`):

| case | before | K=1 | K=2 | K=4 | K=1 vs before | K=2 / K=1 | K=4 / K=1 |
|---|--:|--:|--:|--:|--:|--:|--:|
| fanin-tls-w16-c16 (16 client processes) | 62.4k | 62.8k | 125.8k | 285.5k | +0.6% | 2.00x | **4.55x** |
| fanin-tls-w8-c16 (8)* | 63.7k | 64.5k | 125.2k | 244.0k | +1.2% | 1.94x | 3.78x |
| fanin-tls-w4-c16 (4)* | 65.0k | 63.5k | 129.0k | 235.7k | -2.3% | 2.03x | 3.71x |
| loop-tls-w4-c16 (one connection) | 60.1k | 70.9k | 65.5k | 70.2k | +17.8% | 0.92x | 0.99x |
| loop-hmac-w4-c16 (one connection) | 80.4k | 80.3k | 82.2k | 81.9k | -0.1% | 1.02x | 1.02x |
| loop-tls-w1-c1 (one Call in flight) | 14.9k | 15.5k | 15.0k | 15.2k | +3.5% | 0.97x | 0.98x |
| local-p1-c1 | 145.5k | 141.4k | 142.1k | 142.9k | -2.8% | 1.00x | 1.01x |

\* a client's `gogo-io` reached 0.9 core at K=4 (fan-in w8, w4) or K=2
(w4); those cells do not count for the gate.

Busiest client `gogo-io` (cores, median of the repetitions' maxima):

| case | K=1 | K=2 | K=4 |
|---|--:|--:|--:|
| fanin-tls-w16-c16 | 0.10 | 0.28 | 0.61 |
| fanin-tls-w8-c16 | 0.22 | 0.46 | 0.93 |
| fanin-tls-w4-c16 | 0.35 | 0.94 | 0.98 |

The server's I/O threads in fan-in run at 0.91-0.99 core each at every K:
the server is the bottleneck where the gate is measured. Latency (p50)
of fanin-w16 falls with K: 4351 / 1599 / 991 us; CPU per Call (both
sides) 50.7 / 52.8 / 53.2 us. One connection (loop-*) stays where it was
at every K: its connection lives on one shard. loop-tls-w4-c16 is bimodal
from run to run (55-75k, see the extra-peers note below): its unpinned I/O
threads land on either CCD.

The local curve does not depend on K (medians of 5):

| case | before | K=1 | K=2 | K=4 | K=1 vs before | K=4 vs K=1 |
|---|--:|--:|--:|--:|--:|--:|
| local-p1-c16 | 300.2k | 301.2k | 302.8k | 301.8k | +0.3% | +0.2% |
| local-p2-c16 | 587.6k | 587.1k | 585.4k | 584.1k | -0.1% | -0.5% |
| local-p4-c16 | 1.09M | 1.07M | 1.07M | 1.08M | -1.8% | +1.1% |
| local-p8-c16 | 1.94M | 1.86M | 1.89M | 1.89M | -3.9% | +1.4% |
| local-p16-c16 | 2.40M | 2.34M | 2.35M | 2.35M | -2.7% | +0.7% |

The local cases at K=1 came out 1.8-3.9% under the baseline in the sweeps,
so they were run again alternating trees (`part` ab, 3 rounds of 3,
medians of 9):

| case | before | K=1 | change |
|---|--:|--:|--:|
| local-p1-c1 | 143.9k | 140.9k | -2.1% |
| local-p8-c16 | 1.92M | 1.88M | -1.8% |
| local-p16-c16 | 2.42M | 2.33M | -3.4% |

A small, steady loss on the local path, inside the 5% gate. The local
path changed only in its data layout (a shard index in the route, the
owner's route copy and the queued record; per-shard TX producers and
ingress tables in the endpoint) and in a one-iteration loop over the
shards' `credit_blocked` flags per drain; it was not narrowed further.
The third round's K=1 local-p8 and local-p16 runs were 10-15% lower than
the first two (1.65M, 2.05M) and pull the medians down a little.

Extra peers (medians of 3, 2 s windows):

| case | before +0 / +63 | K=1 +0 / +63 | K=4 +0 / +63 | 0 → 63: before, K=1, K=4 |
|---|--:|--:|--:|--:|
| local-p1-c1 | 145.0k / 144.7k | 142.5k / 142.2k | 140.0k / 142.2k | -0.3%, -0.2%, +1.6% |
| local-p4-c16 | 1.11M / 1.09M | 1.08M / 1.07M | 1.06M / 1.09M | -1.7%, -0.8%, +3.0% |
| loop-tls-w1-c1 | 14.8k / 13.9k | 14.9k / 14.2k | 15.2k / 14.1k | -6.0%, -4.6%, -7.1% |
| loop-tls-w4-c16 | 71.7k / 71.3k | 72.8k / 59.4k | 66.1k / 72.2k | -0.5%, -18.5%, +9.2% |

loop-tls-w4-c16 at K=1 with 63 extra peers (59.4k, -18.5% against 0)
is the case's bimodality, not the peers: run again alternating (`part`
abpeers-0/63, 3 rounds of 3, medians of 9) it is 67.8k / 70.3k (+3.8%) at
K=1 and 68.5k / 70.2k (+2.4%) before, each with runs between 50k and
73k in both trees.

Placement, K=4 (two alternating rounds of 3, medians of 6):

| case | no `--io-cpu` | `--io-cpu` one core per shard | change |
|---|--:|--:|--:|
| fanin-tls-w16-c16 | 282.8k | 302.2k | +6.9% |
| fanin-tls-w8-c16 | 245.0k | 245.5k | +0.2% |
| loop-tls-w4-c16 | 70.0k | 70.9k | +1.3% |

The shards were pinned to CPUs 2-5 with their SMT siblings (CCD0, where
most of the server's CPUs are); the server's domains stayed unpinned in
its CPU set and the clients ran on CCD1.

Memory: an idle `gogo-server` with 2 domains and 64 configured peers
(HMAC; about discovery's default `max-peers`) on the workstation:

| `--io-threads` | 1 | 2 | 4 | 8 |
|---|--:|--:|--:|--:|
| RSS | 9.5 MiB | 10.2 MiB | 11.4 MiB | 13.8 MiB |
| threads | 8 | 9 | 11 | 15 |

About 0.63 MiB resident per extra I/O thread. Each shard's private mux
route table (about 1 MiB at 64 peers) is allocated zeroed and touched only
as routes are used, so most of it is not resident when idle.

### Items

#### 3.1 a lease guard: b5d3400f

A lease shared by several owner threads names a `PeerLeaseGuard`
(`runtime/dist/peer/session.h`), a lock the owners share. Every lease
write (the dial reservation, claim, ACTIVE, fence, cleaned) and every read
by a session that does not hold the lease happens inside it; the holder
reads its own lease on every frame (`peer_session_active` in write,
receive and tick) without it. That is safe because no other session writes
a held lease: a rival only reads it, and claims only a FREE lease. A
single owner leaves the guard NULL (the boards' v1 transport does not use
this module).

Test: `test_session` guarded_lease runs a handshake, frames, a rival's
refused claim, a fail, cleaned and a failed dial with every call wrapped:
each change a call makes to the lease must happen between an enter and the
next leave (the lease before the call equals the snapshot at the first
enter, each leave equals the next enter, the last leave the lease after
it), the guard is never nested, and the holder's frames take no guard.
Mutations: no guard around ACTIVE in `progress`, and none around the fence
in `peer_session_fail`, each fail it.

#### 3.2 network shards over a control block: 736e6822, d714e01e

`ServerPeerControl` holds the process's peer-keyed state: the remote
table (leases, candidates, backoff, dial and active ends as
`shard*capacity+slot`, a count of the ends that reference each slot),
rivals and decisions, membership, gossip versions, seeds and the count of
pending handshakes, all under its `mu`, which is also every lease's guard.
A network built without one gets a private control with one shard, so the
single-thread layout is unchanged. Each shard keeps its own ends, reactor,
RX inbox, TLS fd index, statistics and a per-peer index of its active
ends, so sends, `find_active` and the frame path take no lock.

- Placement: `server_peer_shard_for(K, i)` is a weighted round robin of
  period 2K-1 (shards 1..K-1, then 0, then 1..K-1). Shard 0's listener
  accepts, checks the address, takes an admission, and passes the
  descriptor (unread) to the shard for its accept index through a queue in
  the control block, waking that shard's RX inbox; the shard takes an end
  slot without a second admission. A peer is dialed by the shard of its
  slot. A shard that quiesces or stops closes its queued descriptors and
  returns their admissions; shard 0 passes nothing to a closed shard.
- Rival checks read the lease under the control lock (the session may
  live on another shard), and `rival_seen` takes the claimant's boot from
  the lease instead of scanning ends.
- Shard 0 runs reconcile, seed dials and anti-entropy; every shard builds
  DELTAs for its own `member_self` connections from the shared table
  (under the lock) and writes them after it, and sends LEAVE on its own
  connections. Members times are taken under the lock and never decrease.
- Diagnostics: shard 0 reports every section with its own pending ends;
  another shard only its pending ends (slot = shard × capacity + end).
- Dialing is planned under the lock only when the control serial moved
  (bumped by any change that can start or stop a dial, including a
  lease's guard), a deadline came, or the last plan was limited by end
  slots or admissions. As first committed, every plan and every reconcile
  pass also bumped the serial, so the shards re-planned each other for
  ever; fixed in 91821404 (3.8).
- With a budget and K above 1, `net.rx`, `net.tx` and `tls` are parents
  created by the control, and each shard's nodes (`net.rx.N`, ...) get
  the full limits. The TLS adapter's connection count is a CAS.
- A shard leaves the control block before its RX inbox is freed (d714e01e,
  found reading the code after the first commit): other shards wake that
  inbox through the block.

Tests (`test_peer_network`, plain and TSan): the suite's harness now runs
K networks per node, each on its own thread; mesh, pending limit, cleanup
gate, owner LEAVE, identity diagnostics, the claimed rival, dial budget
and a new placement group run with 2, 4 and 16 shards per node.
`shard_placement`: the dialer's connection is on its slot's shard and the
acceptor's on its accept index's shard; after a restart the acceptor's
new session is on another shard (the lease moved) and carries data, while
the old token is stale. `handoff_dropped`: with max-pending 1 a passed,
unread descriptor holds the admission (a second connection is refused),
quiescing shard 1 closes it (the client reads EOF), and the next
connection is admitted. `test_peer_tls_network` sharded_rival: two
certificate-authenticated rivals, one handshaking on each shard of a node
whose session lives on shard 1, are refused as one CONCURRENT rival entry
(count 2) and the session keeps carrying data. Mutations, each failing:
rival checks by the shard's own active-end index instead of the lease
(HMAC and TLS), a dropped hand-off that keeps its admission, and placing
every accepted connection on shard 0.

#### 3.3 mux route ranges and shared generations: dbe2baed

With `routes_per_peer` R, peer slot p's routes take [p·R, (p+1)·R), and a
connection's down walks only that range. `route_generations`, one array
for every shard's mux, holds each slot's last generation, written only by
the shard whose connection holds the peer's lease; the lease hand-off
under the control lock orders the old shard's last write before the new
shard's first. The bridge uses R = 64 (2 × 32 domains), which is its
existing capacity formula. Each shard's mux keeps private tables.

Test: `test_peer_mux` sharded_routes: a node with two muxes over one
control, a peer at slot 1 behind an unreachable one: three connections
alternate between the shards, and each one's routes are in [4, 8) with
rising generations. Mutations: one pool for every peer (slots 0..), and
shard-private generations, each fail it.

#### 3.4 word model: 6705e25d

Three models (`test_peer_words`): an I/O thread delivers a frame after a
lock-free word check, which is safe because the receiver checks the words
again on drain (broken: the receiver trusts the I/O check, and a program
that saw DOWN gets the frame); a route slot moving to another shard keeps
rising generations (broken: a shard-private counter repeats generation 1,
the worker's stale cleaned[] mark matches it, and the slot is reused while
the worker has it installed); a worker that releases RX storage wakes every
shard whose credit_blocked is set (broken: one shared flag whose waker
wakes one shard leaves the other asleep with free storage). 51, 14 and 243
states.

#### 3.5 no bridge lock on the I/O per-frame path: b865d8f7

`mux_frame`, `mux_credit`, `outgoing`, `credits` and `flows_clean` check a
network route by its words: the route word for the token's generation
(generations of a slot only rise, across shards), `stopping`, and the
endpoint word (or `drain_boot` once `draining`). They never read the
shared route value. `stop` now writes `drain_boot` before it stores
`draining`. Without this, every shard would take `bridge.mu` per frame
(design §3, approach C).

#### 3.6 bridge shards: ad08e790, 25f29227, c934bc87, d9069201

`IoShard`: thread, mux (over its network on the shared control), TX inbox,
egress table, failing and retiring lists (with atomic counts),
`credit_blocked`, flows, announced domains, names it published,
diagnostics view and a statistics block under its own lock. Endpoints get
a TX producer and ingress tables per shard. A network route's control is
the shard of its connection (`SharedRoute.shard`, set at `mux_up`); a
worker binds the shard with the route and queues its sends on that
shard's inbox (`Record.shard`); the shard's `terminals` retire only its
own routes. Shard 0 also runs the local pairs, the shared diagnostics and
the drain deadline; a drain completes when every shard has left and
drained; the probe's acknowledgment is the smallest shard's.

A shard's steady-state pass takes no bridge lock (shard 0 still runs the
local pairs under it once per pass, as the single thread did):
`announcements` re-read the endpoints only when the local-domain serial
(bumped with every local event and at stop) moved, `terminals` lock only
while the shard's lists are not empty, the probe and stop flags are
atomics, and statistics go under the shard's own lock. Names are published by the shard whose
connection carries them and cleared only by it (with its token).
After LEAVE, shard 0 polled every 5 ms until every shard had drained
rather than spinning (25f29227); it now waits 50 ms like the others
(7f4b0097, 3.8). c934bc87 moves the shard
declarations of `worker.h` out of its wide-identity part (the star and
file-system test builds failed); d9069201 is the test fix in Tests.

Tests: `test_peer_bridge` builds the fake bridge with the bridge's own
`shard_init`; the stress test now runs its control side as two shards
(1 or 4 with `GOGO_BRIDGE_STRESS_SHARDS`) that deliver network frames
through the credit path without the lock and hand each retired connection
to the next shard; it checks that a domain never receives a frame of a
session whose DOWN it saw, that a shard's TX inbox holds only its own
routes' sends, and that only the controlling shard reports a route
cleaned. New: io_unlocked (with `bridge.mu` held by the test thread,
another thread runs a shard's credit request, grant pass, frame, TX pass
and cleanup), credit_blocked_shards, probe. `test_peer_worker` runs again
with three I/O threads: per-shard budget nodes with full limits under
their parents, a probe acknowledged by every shard, per-shard pinning
(Linux). Mutations, each failing: every send to shard 0's inbox; waking
only the first blocked shard; the largest acknowledgment; a lock in
`mux_frame`; `terminals` over every retiring route; per-shard TX limits
split by K; a drain that ends when shard 0 alone has drained.

#### 3.7 CLI, tools: aff3be97, 95e92cb1

`gogo-server --io-threads K` (peer mode, 1..16), `--io-cpu` with one list
or `N=LIST;...` per shard, and a `server ioN` statistics line per shard
(connections, frames, bytes, thread CPU, probe). `test-peer-server` and
`test-peer-server-tls` (discovery and gossip included) also run with three
I/O threads. peerbench `-io-threads`, `-server-args`, and `io`/`io_max`
in the thread summary; peersoak `-io-threads`.

#### 3.8 review fixes: 7454aae6, 91821404, bcbb9e80, e6bfeff4, 7f4b0097, 95363c1e, e500974d

A fresh review of the twelve commits above found nothing critical and two
important issues; each fix has a test that fails with the old code
(checked by restoring it).

- **Lost hand-off wake** (important, 7454aae6). A shard took its passed
  descriptors before its RX messages and acknowledged the inbox after
  them; shard 0 signals a hand-off through that inbox's wake, so one
  stored in between lost its wake to the ack and waited a full poll (50
  ms in the bridge). Hand-offs are now taken after the ack. Test
  `handoff_wake`: a hook just before the ack publishes a hand-off whose
  client has already sent bytes, and the pass must not poll with it
  queued (the old order polls 1002 ms).
- **Dial re-planning ping-pong** (important, 91821404). Every dial plan
  ended with `unlock_changed`, which bumped the shared serial whether or
  not anything changed, and so did shard 0's reconcile: at K above 1 each
  shard's plan made the others plan again, taking the control lock and
  scanning every peer slot on every I/O pass. A plan now bumps the serial
  only when it started a dial and records the serial while it holds the
  lock; reconcile bumps it only when the candidates changed. A
  `dial_plans` counter joins the network statistics. Tests: `idle_plans`
  (an idle mesh at 1, 2, 4 and 16 shards plans nothing for 2.5 s; the old
  code planned 6 times at 2 shards) and TLS `idle_reconcile` (a discovery
  node's shard 1 plans nothing in 200 idle passes; the old code planned
  in all 200).

  Quick check after the fixes (branch at 95e92cb1, `set` pre, against
  e500974d, `set` rev; alternating, 2 rounds of 3, medians of 6, `part`
  review-*): fanin-tls-w16-c16 K=1 63.2k / 63.6k, K=4 284.8k / 285.9k;
  loop-tls-w4-c16 K=1 69.1k / 71.5k, K=4 68.2k / 68.9k; local-p1-c1 K=1
  142.8k / 142.6k, K=4 143.3k / 141.6k; local-p16-c16 K=1 2.35M / 2.35M,
  K=4 2.35M / 2.36M. loop-tls-w1-c1 at K=4 with 0 / 63 extra peers:
  14.9k / 14.4k (-2.9%) before the fixes and 15.0k / 14.2k (-5.1%) after:
  the earlier -7.1% was not the re-planning. In both trees the client
  process's `gogo-io` (one I/O thread, also configured with the 63
  unreachable peers) spends about 6% more CPU with them (1.06 s against
  1.00 s per 2 s window); it is still within the 10% gate.
- **Shard 0's diagnostics wake** (bcbb9e80). The network test stepped
  shard 0 every 20 ms because another shard's change to the shared
  diagnostics did not wake it. An unlock of the control block now wakes
  shard 0 (under the lock) when the diagnostics serial moved since its
  last wake; the test's workaround is gone, and without the wake the
  16-shard dial-budget diagnostics test times out.
- **Retire before CLEANED** (e6bfeff4). `terminals` cleared a clean
  route's retiring flag after `server_peer_mux_cleaned`, safe only because
  the lease is freed later on the same thread; `mux_up`'s check is an
  assert. The flag is now cleared in the critical section that picks the
  route, before CLEANED. The test bridge's CLEANED requires it (flag and
  route word); the old order fails the stress test at once.
- **Drain wait** (7f4b0097). The reviewer found the drain wake path sound,
  so shard 0 now waits 50 ms like the others (5 ms before). gogo-server
  with 4 I/O threads and 3 connected peers stops in 11-12 ms either way
  (SIGTERM to exit, 15 runs each, workstation).
- **CLI** (95363c1e): `--io-threads` given twice is a usage error (the
  usage-error test covers it); `io_shard_cpus` is sized by
  `SERVER_IO_THREADS_MAX`, asserted at compile time to equal
  `SERVER_PEER_SHARDS_MAX`; peerbench's `-server-args` help no longer
  shows shell quotes, which `strings.Fields` would keep.
- **Runtime-level hub test** (e500974d): `hub_test` in `test_peer_worker`
  (1 and 3 I/O threads, plain and TSan): a hub accepts four probing peers,
  at least two shards carry connections and frames, and one peer
  reconnects twice while the others keep calling.
- **Docs**: [peer-runtime.md](../peer-runtime.md#known-limits) now says
  that I/O threads do not isolate peers: they share the parent and process
  budgets, so one thread's burst can fence sessions on the others, as
  with one thread.

### Rulings

Ruling: the lease is guarded inside the session module (a guard the lease
names), not by the network around its calls — because a session's frame
write and receive fence the lease on an error path inside the call, and a
rival on another shard reads the lease at the same time; wrapping every
frame in the lock would put a lock on the hot path — cost if wrong: none
found; a single owner passes NULL and keeps the old code path (a few
branches); the boards' v1 transport does not use this module.

Ruling: the network's control block has its own lock, not `bridge.mu` (the
design calls the peer-keyed lock `control.mu`; phase 2 ruled that
`bridge.mu` is the bridge's control lock) — the network layer is used
without the bridge (its tests, the mux) and must not depend on it; a shard
never holds the control lock while it calls a session function or a
callback, and the bridge never calls the network while holding `bridge.mu`,
so there is no lock order to keep — cost if wrong: two locks to reason
about instead of one.

Ruling: dial placement uses the same weighted sequence as accept
(`server_peer_shard_for`: shard 0 once per round of 2K-1, every other shard
twice), not `slot % K` — the design asks for a lower weight on shard 0 in
both cases — cost if wrong: with K=2 shard 0 gets a third of the
connections rather than half.

Ruling: `max-pending` stays a process-wide limit (one admission count in
the control block; a passed descriptor holds its admission), while each
shard's end table keeps the full size — a per-shard limit would multiply
the handshake bound by K, and it is a protection limit — cost if wrong: a
handshake flood can still fill the process's pending budget as before, on
any shard.

Ruling: a descriptor for a shard that is closed is started on shard 0 —
the alternative is refusing it — cost if wrong: during a drain or a failed
start, shard 0 may hold a connection another shard would have held.

Ruling: gossip DELTAs are built by each shard for its own connections,
from the shared table under the lock, and LEAVE is sent by each shard when
the drain reaches it, instead of shard 0 building frames and sending them
to the shards as commands (design §7.2, §7.5) — the frames, their order on
each connection and the drain order are the same, and no command queue or
frame copies are needed — cost if wrong: every shard takes the control
lock once per gossip round (pacing: at most every 10-250 ms).

Ruling: local domain changes reach the shards as a snapshot each shard
diffs against what it announced (an announce serial in the bridge), not
as an ordered command stream (design §7.2) — the bridge already announced
from snapshots with one I/O thread; each domain's down still precedes its
new up on every connection, because each shard compares with its own
announced boot — cost if wrong: a shard that misses an intermediate state
(a domain that went down and up between two of its passes) announces only
the end state, as the single thread did.

Ruling: the I/O side's lock-free checks use the route word (its generation
and flags) and the endpoint word, not the connection word — a frame or
grant that races a connection fence is caught by the worker's drain check
(word model 5) or goes out on a connection that its shard fails next —
cost if wrong: as phase 1's ruling for passes: one more credit or data
frame onto a connection that is being fenced.

Ruling: peer p's routes take the fixed range [64p, 64p+64) — the design's
rule, which lets a shard allocate without a global allocator — cost if
wrong: one peer can no longer borrow route slots of other peers; a peer
whose 32 domains each restart while their old routes still retire runs
out of its 64 slots and its session is fenced (PEER_FULL), where the
shared pool might have had room.

Ruling: each shard's mux keeps private tables, and only the generations
are shared — private tables need no hand-off rule beyond the generation
array — cost if wrong: memory: about 1 MiB of route table per extra shard
at 64 peers (measured below with the rest).

Ruling: statistics are published per shard under the shard's own lock,
and readers sum them; control-level counters (identity, membership,
decisions) are reported by shard 0 only — no seqlock: readers are the
stats and status calls, a few per second — cost if wrong: a reader may
mix two consecutive passes of different shards.

Ruling: a peer's name is published by the shard whose connection carries
it, and cleared only by that shard, with its token — otherwise a shard
that no longer holds the peer would clear the name its new shard set —
cost if wrong: a name may lag by one pass after a reconnect.

Ruling: thread names stay `gogo-io` with one shard, and are `gogo-io0` ..
`gogo-ioK-1` with several — tools and docs that look for `gogo-io` keep
working at the default — cost if wrong: scripts matching the exact name
see no I/O thread with K above 1 (peerbench, statsum and perftop match the
prefix).

Ruling: the `ioN` line's busy time is the thread's CPU clock read by the
stats caller (`pthread_getcpuclockid`), Linux only — phase 2 found a CPU
clock read per pass costly; the caller reads it a few times a second —
cost if wrong: macOS reports 0.

Ruling: the probe is acknowledged with the smallest shard acknowledgment —
the design's "acknowledged only when every shard has acknowledged it" —
cost if wrong: none.

Ruling: the inbox mutex is not changed in this phase — none of the gates
needs it (the local curve does not depend on K, and the network gate is
met without it), and it is on the path of every local message, where a
change needs its own measurements and its own ordering tests — cost if
wrong: the local curve keeps its phase 2 shape (7-9% contention at 8-16
pairs).

Ruling: the network gate is measured on fanin-tls-w16-c16 (16 client
processes), not on fan-in with 4 or 8 — with one I/O thread per client
process, 4 or 8 clients saturate their own threads at K=4 (0.98 and 0.93
core), which the design's rule excludes; 16 clients stay at 0.61 core or
less, and the server's four I/O threads run at 0.91-0.99 core, so the
server is what is measured — cost if wrong: the 3x rule is met on a case
with more peers than the design's minimum of 4 (w4 and w8 reach 3.71x and
3.78x, with the clients as the limit).

Ruling: the default stays `--io-threads 1` in this change, as the task
asks; the proposal is in the result above.

### Tests

- macOS (M3 Ultra): `make test` after `rm -rf build`: passed. The 31
  peer and server `-san` and `-tsan` targets passed, except that the first
  `test-peer-worker-tsan` run caught a test-only race (the stress test's
  main thread read a shard's flow list, fixed in d9069201), after which
  `test-peer-worker`, `-san` and `-tsan` passed. A first run of the
  sanitizer set also stopped `test-workers` and `test-server-fs` at a build
  error in the builds without wide identity (c934bc87), which
  `make test` would have caught too. The TSan bridge stress for 10 s:
  2 shards: 468k local and 438k network sends, 36.8k network frames delivered, 828 connection cycles, each moving shard; 4 shards: 395k / 374k, 47.7k frames, 820 cycles; no report.
- Linux (workstation, CPUs 10-15,26-31, TSan under `setarch -R`, while the
  soak ran on the others): `make test`
  after `rm -rf build`, then the same 31 `-san`/`-tsan` targets, all
  passed (GOTOOLCHAIN=go1.27.1). The TSan bridge stress for 20 s: 2
  shards, 2800513 local + 1850482 network sends, 85969 of 87035 network
  frames delivered, 7281 refused after DOWN, 9304 connection cycles (each
  moved shard); 4 shards, 2919140 + 2632987 sends, 167972 of 168579
  frames, 5752 refused, 5155 cycles.
- Soak: `tools/peersoak -duration 2h -io-threads 4` on the workstation
  (CPUs 2-9,18-25; the defaults: 4 nodes plus a transient one, 3 domains
  each, faults hup/kill/term/join) on d9069201, before the review fixes:
  PASS, 0 violations, 149 faults (41 hup, 29 kill, 37 term, 42 join), 107
  quiet checks ok, 29.3M Calls, 14.3M sink messages with no gap or
  duplicate, 0 send gaps. RSS per node (start / 1 h / end, MiB): n0 15.5 /
  18.4 / 18.6 (never restarted), n1 15.0 / 17.1 / 17.6, n2 15.0 / 17.3 /
  17.2, n3 15.2 / 17.7 / 16.9, n4 16.2 / 17.6 / 17.1 (n1-n4 restarted 21
  to 26 times, so their 1 h and end figures are of young processes); at
  most 18.6 MiB. n0's quiet-window RSS rose from 17.6 to 19.1 MiB over
  the two hours (slope 0.5 MiB/h after warm-up, 24 windows; phase 2's 1 h
  smoke showed 1.0 MiB/h on one node); the driver does not count it as a
  violation. The review fixes change when a shard takes a hand-off, when
  the serial moves and one wait; none of the I/O loop's per-frame work,
  so the soak was not repeated.
- After the review fixes (3.8, e500974d): macOS `make test` after
  `rm -rf build` and the 31 peer and server `-san`/`-tsan` targets passed;
  Linux (CPUs 10-15,26-31, TSan under `setarch -R`) `test-peer-network`,
  `test-peer-tls-network` and `test-peer-worker`, plain and `-tsan`,
  passed.
- VM core size (`make vmsize`): 34427 bytes, unchanged (no file under
  `runtime/vm` changed). The guard adds a few branches to
  `runtime/dist/peer/session.c`, which no board links (`make distsize`,
  the boards' v1 transport: 12418 bytes, unchanged).

### Deferred

- The inbox mutex (phase 2's deferral) is unchanged: see the ruling above.
  The budget root's atomics (also phase 2's) remain.
- Rebalancing connections between shards, and several connections per
  peer (design §11): one busy peer stays on one shard, about one core.
- The bridge's `fence_locked` still walks the active list (phase 2
  ruling), not per-connection lists; the mux's down walks the peer's range.
- The design's final gates (§9): the 24 h soak with `--io-threads 4` on
  box-1 and a two-host wired LAN run on box-1/box-2 were not run (box-1 ran
  another 24 h soak; box-2 was not to be used). This pass ran the 2 h soak
  on the workstation (above).
- `busy_ms` of the `ioN` lines is 0 on macOS (no per-thread CPU clock of
  another thread there).
- The standing credit window (§8) is the next step, measured alone.
- The default stays 1 I/O thread (see the result for the proposal).
