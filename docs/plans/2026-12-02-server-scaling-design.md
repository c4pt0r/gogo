# Server scaling design (peer runtime, Linux)

Status: design for review. Nothing here is implemented. Input:
[server scaling measurements](2026-12-02-server-scaling-measurements.md)
(the "measurements" below; H1-H7 and the ranked bottlenecks are theirs).
Related: [peer runtime design](2026-11-29-peer-runtime-design.md),
[flow control](2026-11-29-peer-flow-control.md),
[peer performance (WP11)](2026-11-30-peer-performance.md), the
[peer runtime reference](../peer-runtime.md) and
[`runtime/server/PEER_SERVER.md`](../../runtime/server/PEER_SERVER.md).

## 1. Problem

One `gogo-server` in peer mode stops scaling long before the host does:

| path | today (measurements) | limit |
|---|---|---|
| work inside one domain | 12.8x at 16 domains | cores (fine) |
| Calls between domains of one process | peak 182k/s at 4 domains, **61k/s at 32** (-67%), CPU per Call x14 | `ServerPeerBridge.mu` (about 20 acquisitions per Call, 72% of cycles in the kernel futex bucket at 8 pairs) |
| any network traffic | 48-57k TLS Calls/s across CCDs, 78-87k on one, flat from 1 to 16 domains and 1 to 16 connections | the one `gogo-io` thread at 1 core |
| any traffic with peers configured | local Calls 8-11x slower, network 1.5-3.6x slower at 63 configured peers | O(route table) scans: `route_slot`, `terminals`, `flows_clean`, the stats loops |
| wire efficiency | 2.5-2.8 wire frames per data frame, three round trips for an idle-channel Call | demand-driven credit |

The goal is a process whose cross-domain and network throughput grows
with cores, the way independent domains already do, without changing what
a program sees: the same API, the same fail-closed semantics, the same
wire format by default.

## 2. Goals, non-goals, anti-goals

Goals:

- Cross-domain Calls in one process scale with domain pairs until cores
  run out, instead of falling: at least 6x the 1-pair rate at 8 pairs on the
  workstation (today 0.7x).
- Network throughput scales with I/O threads: at least 3x the single-thread
  rate with 4 I/O threads and 4 or more peers, measured with the
  fan-in and multi-peer workloads.
- Per-message cost independent of configured peers and route table size.
- No regression for the 1-domain, 1-peer case (within 5%), and lower
  latency at low load.
- Every existing guarantee kept: fencing a connection fails every route
  on it closed, terminal cleanup is exactly once, budgets and queue limits
  hold, drain/LEAVE ordering, statistics and diagnostics stay correct.

Non-goals:

- More than one TCP connection per remote peer. One hot peer stays bound
  to one I/O thread (about 55-85k Calls/s). Splitting a peer over several
  connections changes the session model; it is a follow-up (§11).
- The v1 star mode and the boards. This is `runtime/server` peer mode only.
- macOS/kqueue performance work beyond keeping it correct.
- A lock-free everything rewrite: locks stay where traffic is rare.

Anti-goals (a "faster" result that fails these is a failure):

- Any window where a fenced or retired route still accepts or delivers a
  frame, or a terminal is reported twice or never.
- A new wire format that old peers cannot talk to without negotiation.
- Unbounded memory: every new queue or table has a configured cap that is
  charged to the existing budget tree.

## 3. Approaches considered

**A. Shard the bridge, then run N I/O shards inside one process
(chosen).** Make the per-message path lock-free on route state (a published
route table with atomic state and counters), keep a small control lock for
rare transitions, then hand each authenticated connection to one of N I/O
threads that owns its socket, crypto, framing and credit. Keeps one
connection per peer, one process, one identity, the existing wire format.
Cost: the biggest change to `peer_bridge_posix.c` and the network layer.

**B. Several processes per host.** Already works and already scales
(measurements: 2.6x local with two processes, 3.8x network with four pairs).
But domains in different processes talk over loopback TCP with full
crypto, each process needs its own identity and configuration, and a
program that wants one service across all cores has to be split by hand.
Kept as the documented workaround until A lands, not as the design.

**C. N I/O threads over one shared bridge lock.** Smallest change, but
the measurements show the I/O thread already contends on `bridge.mu` (19%
contended at 16 network domains); N of them would reproduce the H3
collapse on the network path. Rejected.

**D. Several connections per peer (one per I/O thread).** Would let one
hot peer use several cores, but needs a new session/handshake model,
ordering across connections and new failure semantics. Out of scope; §11.

## 4. Design overview

```
            domains (workers)                          I/O shards
 ┌────────┐ ┌────────┐ ┌────────┐            ┌──────────────────────────┐
 │ dom 1  │ │ dom 2  │ │ dom N  │  tx inbox  │ shard 0 (control + data) │  listener, dial/accept,
 │ VM     │ │ VM     │ │ VM     │ ─────────► │  connections of peers    │  TLS/HELLO, discovery,
 │ dispatch │ dispatch │ dispatch │  per shard │  hashed to 0             │  membership, heartbeats
 └───┬────┘ └───┬────┘ └───┬────┘            ├──────────────────────────┤
     │  local channels: route state           │ shard 1..K-1 (data)      │  sockets, crypto, framing,
     │  read lock-free, inbox publish         │  their connections only  │  credit, egress/ingress
     └────────────► other domain rx inbox     └──────────────────────────┘
                 ┌──────────────────────────────────────────────┐
                 │ RouteTable: slots with atomic state word,    │  written under control.mu
                 │ per-route atomic pending, active lists       │  (rare), read lock-free
                 └──────────────────────────────────────────────┘
```

Three changes, in this order, each useful on its own:

1. **Cheap fixes** (§5): the measured O(table) and wake-up costs, with no
   structural change. Moves the local peak and removes the configured-peers
   cliff.
2. **Bridge split** (§6): route state read without a lock; one control lock
   for transitions; per-endpoint and per-shard state for the rest.
3. **I/O shards** (§7): K threads, each owning a set of connections.

The standing credit window (§8) is independent and gets its own
negotiated capability.

## 5. Phase 1: cheap fixes (no structural change)

Each item is local, keeps the lock, and is measured on its own with
`tools/peerbench -matrix scale` before and after.

| # | change | where | expected |
|---|---|---|---|
| 1.1 | `route_slot()` becomes an index: the dispatch route token carries the route slot; `ready`/`reserve`/`publish`/`fail` look up `routes[slot]` and check the token, no scan | `peer_bridge_posix.c`, `dispatch.h` route token | removes H4 from workers; 8-11x at 63 peers |
| 1.2 | one transport check per encoded message, not per PID (`ready` 5.5 times per frame today) | `runtime/dist/peer` codec admission | about half the `bridge.mu` acquisitions |
| 1.3 | active lists: `terminals`, `flows_clean`, `credits`, `outgoing` and the stats snapshot walk lists of used/retiring slots, one lock per pass instead of one per slot | bridge | 5-14% of the I/O thread; no cost from idle table size |
| 1.4 | no self-wake: an inbox publish by its own consumer thread does not write the wake pipe (reactor RX/TX inboxes on `gogo-io`) | `inbox_posix.c` (a producer flag "same thread as consumer") | up to 19 of 46 syscalls per Call at low load |
| 1.5 | `server_inbox_take`: a ready-channel FIFO (intrusive list of channels with frames) instead of probing up to 256 slots | `inbox_posix.c` | 5-15% of worker CPU |
| 1.6 | worker drain takes `bridge.mu` once per batch (validity of all records, pending decrements) instead of twice per message | `server_peer_bridge_drain` | fewer acquisitions on the receive path |
| 1.7 | TLS read-ahead on, with OpenSSL's read buffer counted in `tls-connection-bytes` (the budget default grows by that buffer) | `peer_tls_openssl.c`, budget | 1 `recv` per record instead of 2 |
| 1.8 | HMAC: use the platform SHA-256 (OpenSSL's, SHA-NI) when the build has OpenSSL; the portable code stays for `PEER_TLS=0` | `runtime/dist/peer` HMAC | 33% of the HMAC I/O thread |
| 1.9 | `--io-cpu LIST` pins the I/O thread (today only domains can be pinned) | `worker_posix.c`, CLI, docs | the 33% cross-CCD loss becomes avoidable |
| 1.10 | bisect and fix the same-VM regression (494k → 282k/s since cce069b4) | VM/server | separate from scaling but blocks a fair baseline |

Exit: local peak moves past 2 pairs, no configured-peers cliff
(within 10% from 0 to 63 extra peers), loopback +10-15%, every existing
test and the 24 h soak pass.

## 6. Phase 2: splitting the bridge lock

### 6.1 What `bridge.mu` guards today

One mutex guards the route table (`SharedRoute`: active, fenced, retiring,
token, pending), the endpoints' shared fields (online, boot, pending
arrays, cleaned, drain state), the I/O owner's credit tables when workers
touch them, the event journal, names, diagnostics views and statistics.
Workers take it about 20 times per Call; the I/O thread per frame and per
slot per pass.

### 6.2 New ownership

| state | written by | read by | protection |
|---|---|---|---|
| route slot state: `{generation, active, fenced, retiring}` | control (I/O shard 0 or the owning shard, see 7.3) under `control.mu` | workers and shards on every frame | one 64-bit atomic word per slot (generation in the high bits, flags low), plus the token's session hash in a field that is written before the word is published (release) and read after it (acquire); readers compare token and word, so a reused slot never matches |
| route value (remote, connection, negotiated, name, status) | control under `control.mu` | workers when a route comes up (sync) | copied out under `control.mu` (rare) |
| `pending` per route, per endpoint per route, `tx_pending` | the worker that reserves, the worker or shard that releases | cleanup | atomics (relaxed increments, release on the decrement that reaches zero) |
| endpoint `online`, `boot`, `drain_boot` | the endpoint's worker under `control.mu` | everyone | a per-endpoint atomic `{boot, online}` word, same pattern as routes |
| egress/ingress credit tables | **one owner: the shard of the connection** | that shard | none (single owner) |
| event journal, names, diagnostics view, statistics snapshots | control or shards | status ports | `control.mu` or per-shard seqlocked snapshots |
| fence, route up/down, retire, cleaned | control | | `control.mu`, then the atomic word |

Rule: **the per-message path takes no shared lock.** A worker sending a
frame reads the route word and the target endpoint word, reserves in the
destination inbox (which has its own mutex, one per destination), bumps an
atomic counter, publishes, and checks the word again after publishing. A
frame published concurrently with a fence is caught by the receiver's own
validity check (it already re-checks `current()` on drain), so the fence
still wins: nothing delivered after the fence is visible to a program. The
second check only shortens the window in which a sender believes the route
is open.

`current()` today also checks both endpoints' `online` and `boot`; that
becomes two atomic loads. `fence_locked()` today scans the whole table for
the connection's other routes; with per-connection route lists (§6.3) it
walks only them.

### 6.3 Tables and lists

- Routes of one connection form a list (connection → routes), so a fence,
  a down and a cleanup touch only them.
- Each shard keeps the list of its active and retiring routes; passes are
  O(active), never O(capacity).
- Local pair routes keep their fixed slots `network_capacity..capacity`;
  their state uses the same atomic word.
- The table size stops mattering to the hot path, so `max-peers`/discovery
  defaults keep their meaning without the H4 cost.

### 6.4 Wake-ups

Unchanged mechanism (inbox wake pipe per consumer), with phase 1.4's
same-thread rule. Workers wake the shard that owns the connection, not a
single `gogo-io`.

### 6.5 Correctness argument and checks

- A slot is reused only after `retiring` is cleared, which requires every
  `pending` counter of that slot to be zero and every endpoint's `cleaned`
  to match the old generation (today's rule, now read from atomics). The
  generation in the word makes an old token fail the comparison forever.
- Increment-before-publish and decrement-after-release keep "pending is
  zero" meaning "no frame of this generation is in any queue".
- TSan gates: the existing `test-peer-*-tsan` suites, plus a stress test
  that fences connections while 16 domains send (new, `runtime/server/test`).
- A model check of the slot word protocol (a small exhaustive interleaving
  test over 2 writers and 2 readers, in C with a deterministic scheduler)
  before the code lands.

Exit: `local-pN-c16` scales at least 6x at 8 pairs over 1 pair;
`bridge.mu`/`control.mu` acquisitions per Call under 1 on the steady
path; all fencing, drain and cleanup tests pass under TSan.

## 7. Phase 3: I/O shards

### 7.1 Threads

- `--io-threads K` (default: `min(4, max(1, cores/8))`, capped at 16 and at
  the number of peers plus one); `--io-cpu LIST` gives one CPU list per
  shard (`0=2-3;1=10-11`) or one list for all.
- Shard 0 owns the listener, dialing, the TLS/HMAC handshake, HELLO/READY,
  discovery, membership and anti-entropy, LEAVE, diagnostics, and the
  connections hashed to it. Shards 1..K-1 own only data connections.
  `--io-threads 1` is exactly today's layout (one shard does everything).
- Each shard has its own poller, reactor slice, RX/TX inboxes, egress and
  ingress credit tables, statistics block and wake pipe.

### 7.2 Connection hand-off

After a connection is authenticated and READY, shard 0 picks a shard
(least loaded by active connections, ties by peer slot) and hands it over:

1. Shard 0 stops polling the fd and finishes any partial write it holds.
2. It moves the connection record (fd, TLS session, reactor buffers,
   negotiated parameters, heartbeat state) into a hand-off message to the
   target shard's command inbox. OpenSSL `SSL` objects may move between
   threads when no thread uses them concurrently, which the hand-off
   guarantees.
3. The target shard registers the fd and owns everything from then on.
4. Route-up for that connection's domains happens on the target shard,
   after the hand-off, so no data frame can arrive on shard 0 for a route
   that lives elsewhere.

A connection never moves again (no rebalancing in this design). A peer
reconnect is a new connection and may land on another shard.

### 7.3 Who is "control" for a route

Route up/down/fence/cleaned run on the shard that owns the route's
connection, under `control.mu` (a short, rare lock). Local pair routes are
controlled by shard 0. Membership events (peer up/down, LEAVE) go from the
owning shard to shard 0 through shard 0's command inbox.

### 7.4 TX path

Each worker endpoint has one TX producer **per shard** (today one,
`tx_producer`). `reserve()` picks the producer of the route's shard from
the route's slot (stored at route up). Queue limits: `bridge-tx-items` and
`bridge-tx-bytes` become per-shard caps whose sum is the configured total
(split evenly; the budget node `bridge.tx` gets one child per shard).

### 7.5 Heartbeats, LEAVE, drain

Each shard runs heartbeats for its own connections. Drain: shard 0 sends
LEAVE on its own connections and asks the other shards (command) to do the
same; the process drain completes when every shard reports drained. The
deadline logic stays in shard 0.

### 7.6 Statistics and diagnostics

Each shard writes its own statistics block (seqlock); readers sum them.
`gogo-server` stats output gains a per-shard line (`io0`, `io1`, ...)
with connections, frames, bytes and busy time, so imbalance is visible.

### 7.7 Placement

Default pinning: none (today's behaviour). With `--io-cpu`, a shard is
pinned; with `--cpu` for domains, the documentation recommends putting a
shard on the same L3 group as the domains that use its peers most
(measured: -33% across CCDs).

Exit: fan-in with 4+ client processes reaches at least 3x the
single-shard rate with K = 4; two-host LAN (wired) runs show the same
scaling; `--io-threads 1` within 5% of phase 2.

## 8. Standing credit window (independent, negotiated)

Today every data frame needs a credit request and grant (2.5-2.8 wire
frames per data frame). A **standing window** keeps credit per channel
after its queue empties, and the receiver grants ahead up to a window it
can hold (`CREDIT_WINDOW` buffers per ingress, already preallocated per
grant):

- New capability bit `PEER_CAP_CREDIT_WINDOW`, offered and required only
  when both sides have it; without it, today's protocol.
- The receiver keeps up to `window` buffers reserved per active channel and
  grants them unasked; idle channels release their reservation after a
  timeout (default 1 s) so memory stays bounded by active channels.
- The aggregate RX budget still bounds the total (the reason credit exists);
  a grant that cannot reserve storage is simply not sent.

This needs its own short design against
[flow control](2026-11-29-peer-flow-control.md) before implementation; it
is listed here so the shard tables (§7) are built with per-channel window
state from the start. Expected: about 60% fewer wire frames, 1.3-1.6x more
per-shard throughput, one round trip for an idle-channel Call.

## 9. Testing and measurement gates

- Every phase: `make test`, all peer TSan/ASan targets (Linux runs them
  under `setarch -R` because of the kernel's mmap randomization), the
  peersoak 1 h smoke, and `tools/peerbench -matrix scale` before/after with
  the numbers committed to `docs/benchmarks/`.
- Phase 2: the fence-under-load stress test and the slot-word model test.
- Phase 3: hand-off tests (a connection handed over mid-handshake-flush;
  a peer that drops during hand-off; a shard that fails), K = 1, 2, 4, 16
  in the network suites, drain with traffic on every shard.
- Final: the 24 h soak (`tools/peersoak`) with `--io-threads 4` on box-1,
  and a two-host wired LAN run on box-1/box-2.

## 10. Docs and book

Each phase updates, in the same change:

| doc | phase 1 | phase 2 | phase 3 | §8 |
|---|---|---|---|---|
| [peer-runtime.md](../peer-runtime.md): known limits, performance table, options | configured-peers cost removed; new numbers; `--io-cpu` | lock limit removed; new local numbers | `--io-threads`, per-shard stats, new limits | capability, window option |
| [known-issues.md](../known-issues.md) | drop the configured-peers note once fixed (add it first if phase 1 lags) | bridge-lock entry rewritten | one-I/O-thread entry rewritten (one hot peer = one core) | |
| book [24-servers.md](../book/24-servers.md) | numbers | "how many domains" advice | "I/O threads" section, placement advice | |
| [FAQ](../FAQ.md) | | "serialized by one lock" answer | "does gogo-server use all cores" | |
| [design.md](../design.md) server section | | bridge ownership table | I/O shards | credit window |
| `runtime/server/PEER_SERVER.md`, `README.md` | options | | options, stats lines | |
| book 12 (toolchain reference), `gogo-server --help` | `--io-cpu` | | `--io-threads` | |

## 11. Follow-ups (out of scope)

- Several connections per peer, for a single hot peer beyond one core.
- Rebalancing connections between shards.
- io_uring or busy-polling for the shards.
- Same design for the v1 star mode, if it ever needs it.

## 12. Open questions, with recommendations

1. **Default `--io-threads`.** Recommend `min(4, max(1, cores/8))`, capped by
   peers + 1: small hosts stay single-threaded (no regression), big hosts
   get parallel I/O without tuning.
2. **Should shard 0 also carry data?** Recommend yes: a dedicated control
   thread idles on most hosts. Revisit if discovery storms show up in
   shard 0's latency (the per-shard stats will tell).
3. **Order: phase 1 first, or bridge split first?** Recommend phase 1 first:
   it is cheap, measurable, de-risks the baseline (including the same-VM
   regression) and fixes the configured-peers cliff that hurts every
   discovery deployment today.
4. **Credit window now or later?** Recommend design it right after phase 2
   and build it with phase 3, since both touch the credit tables.
5. **Is `--io-threads 1` kept forever?** Recommend yes, as the reference
   configuration and for small hosts.
