# Server scaling design (peer runtime, Linux)

Status: approved. Phases 1, 2 and 3 are implemented, see the
[implementation record](2026-12-02-server-scaling.md) (phase 1: three of
its four exit gates pass, the local peak stayed at 2 pairs; phase 2: every
gate passes, 6.4x the 1-pair rate at 8 pairs; phase 3: every gate passes, 4.55x the single-thread rate at 4 I/O threads with 16 peers); the
standing credit window (§8) is not.
Input:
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
 │ dom 1  │ │ dom 2  │ │ dom N  │  tx inbox  │ shard 0 (control + data) │  listener, discovery,
 │ VM     │ │ VM     │ │ VM     │ ─────────► │  its own connections     │  diagnostics; plus what
 │ dispatch │ dispatch │ dispatch │  per shard │                          │  every shard does
 └───┬────┘ └───┬────┘ └───┬────┘            ├──────────────────────────┤
     │  local channels: route state           │ shard 1..K-1 (data)      │  dial/handshake, sockets,
     │  read lock-free, inbox publish         │  their connections only  │  crypto, framing, credit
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
3. **I/O shards** (§7): K threads, each owning its connections from the
   first byte; peer-keyed state (leases, members) in a shared control block.

The standing credit window (§8) is independent and gets its own
negotiated capability.

## 5. Phase 1: cheap fixes (no structural change)

Each item is local, keeps the lock, and is measured on its own with
`tools/peerbench -matrix scale` before and after.

| # | change | where | expected |
|---|---|---|---|
| 1.1 | `route_slot()` becomes an index: `route_spec()` adds the transport slot and generation to `PeerRouteSpec` (the dispatch `PeerRouteToken` is dispatch's own index and stays); `ready`/`reserve`/`publish`/`fail` look up `routes[slot]` and check the token, no scan | `peer_bridge_posix.c`, `runtime/dist/peer` route spec | removes H4 from workers; 8-11x at 63 peers |
| 1.2 | cache one transport check per route per admission: today `begin` (dispatch.c:102), `route_of` per PID (:113) and the pre-publish check (:407) each call `ready`, and `begin`/pre-publish duplicate `reserve`/`publish`'s own checks; PIDs on other routes still need one check per distinct route | `runtime/dist/peer` dispatch | about half the `bridge.mu` acquisitions |
| 1.3 | active lists: `terminals`, `flows_clean`, `credits`, `outgoing`, the stats snapshot, the worker drain's retiring scan (:1063) and `sync_routes` (2 lock pairs per slot over the whole capacity, per endpoint, on every route change) walk lists of used/retiring/changed slots, one lock per pass instead of one per slot | bridge | 5-14% of the I/O thread; no cost from idle table size or discovery churn |
| 1.3b | the other per-frame scans: `channel_slot` on every reserve (inbox_posix.c:233), `ingress()`/`egress()` (256 slots per frame) and `tls_fd()` (a network-wide scan on every TLS callback) become indexed lookups | inbox, bridge, network | needed for the configured-peers exit gate |
| 1.4 | no self-wake: an inbox publish by its own consumer thread does not write the wake pipe (reactor RX/TX inboxes on `gogo-io`). **Only together with** a poll change: before blocking, the I/O loop checks its own inboxes for queued items and polls with timeout 0 if any (today the reactor reads TLS-pending and seed bytes before `poller_wait`, reactor_posix.c:562-569, and relies on the self-wake to make `n->rx` readable; `server_inbox_ack` re-arms through the pipe, inbox_posix.c:540) | `inbox_posix.c`, `reactor_posix.c`, `run_io` | up to 19 of 46 syscalls per Call at low load |
| 1.5 | `server_inbox_take`: a ready-channel FIFO (intrusive list of channels with frames) instead of probing up to 256 slots | `inbox_posix.c` | 5-15% of worker CPU |
| 1.6 | **moved to phase 2** (review): batching the drain's validity check breaks DOWN ordering when a mid-batch `sync_routes` (:1037) takes a route down; phase 2 removes the lock from this path anyway | - | - |
| 1.7 | TLS read-ahead on, and `server_peer_tls_pending` switches from `SSL_pending` to `SSL_has_pending` (with read-ahead, buffered ciphertext is not counted by `SSL_pending`, and a connection with no socket edge left would stall). Measure OpenSSL's per-connection memory with and without read-ahead before changing `tls-connection-bytes` | `peer_tls_openssl.c` | 1 `recv` per record instead of 2 |
| 1.8 | HMAC: use the platform SHA-256 (OpenSSL's, SHA-NI) when the build has OpenSSL; the portable code stays for `PEER_TLS=0` | `runtime/dist/peer` HMAC | 33% of the HMAC I/O thread |
| 1.9 | `--io-cpu LIST` pins the I/O thread (today only domains can be pinned) | `worker_posix.c`, CLI, docs | the 33% cross-CCD loss becomes avoidable |
| 1.10 | bisect and fix the same-VM regression (494k → 282k/s since cce069b4) | VM/server | separate from scaling but blocks a fair baseline |

Exit: local peak moves past 2 pairs, no configured-peers cliff
(within 10% from 0 to 63 extra peers, which needs 1.1, 1.3 and 1.3b together), loopback +10-15%, every existing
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
frame increments the route's `pending` first, then reads the connection
word, the route word and the target endpoint word (all `seq_cst`),
reserves in the destination inbox (which has its own mutex, one per
destination), publishes, and checks the words again after publishing; on a
failed check it cancels and decrements. A frame published concurrently
with a fence is caught by the receiver's own validity check (it already
re-checks `current()` on drain), so the fence still wins: nothing
delivered after the fence is visible to a program.

**Connection word.** Each connection has its own atomic word
`{generation, fenced}`. A route is current only if its own word and its
connection's word both say so. Fencing a connection is one store, so all
its routes close at once, as `fence_locked` does today in one critical
section (without it, a program could see DOWN for route A and still send
on route B of the same connection). It also makes `mux_up`'s "a queued
failure may precede" scan O(1).

**Order of words and events.** Under `control.mu`, the words are stored
(release) **before** the UP/DOWN/CHANGED event is appended to the journal.
So a program that has seen DOWN can never get a frame on that route, and
one that has seen UP can send. This order is a rule of the code, checked
by a test (§9).

**Hot-path fields.** `reserve` must not read mutable `SharedRoute.value`
fields that `local_routes` rewrites (today it reads
`value.remote.generation` and copies the reverse slot's token, :252-275).
Workers take these from their own installed route copy; the reverse token
of a local pair is `{reverse, generation, session}` of their own token.
`local_stats` (per message today, :309), `late_replies`, `watchers` and
the budget root's atomics (budget_posix.c:152/162) become per-endpoint
counters summed by readers.

**Drain of a route that is valid but not installed.** Today a new local
pair is made active and every endpoint marked `dirty` in one critical
section, so a receiver is always dirty before a frame for the pair exists.
Without the lock, a frame can arrive at a worker whose `dirty` flag is not
set yet. Rule: in drain, a record whose words are current but whose route
the worker has not installed forces a sync of that one slot (ignoring
`dirty`) before it is dispatched; it is never dropped.

**`credit_blocked`.** Today the shard's failed RX reservation and the flag
store share a critical section, and the releasing worker checks the flag
afterwards. Lock-free, the order becomes: the shard sets its
`credit_blocked` flag (seq_cst) **before** retrying the reservation; a
worker that releases RX storage reads it after the release. One flag per
shard; the worker wakes every shard whose flag is set.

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

- What prevents slot reuse is the `cleaned[]` handshake, not the pending
  counters alone: a slot is reused only after `retiring` is cleared, which
  needs every endpoint's `cleaned` to match the old generation, and a
  worker inside `reserve` still holds its installed route, so it cannot
  have marked the slot cleaned. Pending counters are incremented before
  validation (above), so "pending is zero after cleaned" means no frame of
  that generation is queued. The generation in the word makes an old token
  fail the comparison forever.
- The protocol words use `seq_cst` (the cost is a few nanoseconds against
  the 115-500 ns lock holds measured today), so the model test below can
  rely on sequentially consistent interleavings.
- TSan gates: the existing `test-peer-*-tsan` suites, plus a stress test
  that fences connections while 16 domains send (new, `runtime/server/test`).
- A model check of the word protocol before the code lands: an exhaustive
  interleaving test over 2 writers and 2 readers with a deterministic
  scheduler. It is valid because the words are `seq_cst`; any relaxation
  later needs a C11 model checker (e.g. CDSChecker/GenMC) instead.
- Event-order test: a watcher sees DOWN, then every send on that
  connection's routes fails, under 16 sending domains.
- New-pair test: frames sent the moment a local pair comes up are all
  delivered (finding: valid-but-not-installed).

Phase 2 also takes item 1.6 (one validity pass per drained batch), with
a re-validation of the rest of the batch whenever a sync ran mid-batch.

Exit: `local-pN-c16` no longer falls as pairs are added and reaches at
least 4x the 1-pair rate at 8 pairs (target 6x; the per-destination inbox
mutexes and 1.65 context switches per Call may cap it below);
`bridge.mu`/`control.mu` acquisitions per Call under 1 on the steady
path; all fencing, drain and cleanup tests pass under TSan.

## 7. Phase 3: I/O shards

### 7.1 Threads

- `--io-threads K` (default **1** until the phase 3 gates pass, then
  `min(4, max(1, cores/8))` capped by `max-peers`, not by the current
  peer count, which discovery does not know at start); `--io-cpu LIST`
  gives one CPU list per shard (`0=2-3;1=10-11`) or one list for all.
- Every shard is a full peer network for **its own connections**: its own
  poller, reactor, RX/TX inboxes, `ServerPeerMux` state for its peers,
  egress/ingress credit tables, statistics block and wake pipe. Shard 0
  additionally owns the listener, discovery, anti-entropy and
  `diag_refresh` (O(members² + peers²) every second), so the placement
  weight of shard 0 is lower (below).
- `--io-threads 1` is exactly today's layout.

### 7.2 Connection ownership (no hand-off)

A connection is owned by one shard from its first byte; nothing is handed
over after READY. (The review showed a post-READY hand-off does not fit
the network layer: `activated()` runs `callbacks.up` and sends the
DOMAIN_UP/STATUS/DIRECTORY announcements on the accepting thread, frames
after READY are already in that thread's RX batch with sequence and MAC
state advanced, and the reactor has no detach-without-close.)

- **Dial:** the shard is chosen by the peer's slot (`slot % K`, with shard
  0's weight lowered), and that shard dials, runs TLS/HMAC and HELLO, and
  calls `callbacks.up` itself.
- **Accept:** the listener on shard 0 accepts and passes the **raw fd**
  (before any byte is read) to a shard chosen round-robin over the
  weighted shards; that shard runs the whole handshake. Passing a fd that
  has never been read is safe: no TLS or session state exists yet.
- A reconnect is a new connection and may land on another shard.

**Process-global, peer-keyed state** moves out of the per-shard network
into a control block under `control.mu`: `Remote` and the lease (read by
a rival's HELLO, written by `end_fail`/`peer_session_fail`), `rivals[]`,
the members table, and the peer-to-slot map (`find_active`). A shard
takes `control.mu` for these at handshake, at failure and on membership
frames, which are rare. Lease reads on the HELLO path take the lock, so a
rival on shard 1 sees the same lease state that shard 2 writes.

**Gossip and LEAVE.** Shard 0's discovery builds PEER_MEMBERS and LEAVE
frames and sends them to the other shards as commands; each shard writes
them into its own connections' sessions.

**Route slots.** Peer `p` keeps the fixed range `[64p, 64p+64)` (which
matches today's capacity formula), so a shard allocates route slots for
its peers without a global allocator. Local pair slots stay in the
upper range, controlled by shard 0.

**Local-domain table.** Every shard needs the local domains (to announce
them on its connections). Domain up/down/status/directory changes go to
every shard as one ordered command stream; each shard keeps its own
`announced[]`.

**Other single-owner state** made per shard or atomic: the TLS adapter's
`live` counter (peer_tls_openssl.c:331/343) becomes atomic; `tls_fd()`
becomes a per-shard index (also item 1.3b); `server_peer_bridge_probe` is
acknowledged only when every shard has acknowledged it.

### 7.3 Who is "control" for a route

Route up/down/fence/cleaned run on the shard that owns the route's
connection, under `control.mu` (rare). Local pair routes are controlled by
shard 0.

### 7.4 TX path

Each worker endpoint has one TX producer **per shard** (today one,
`tx_producer`). `reserve()` picks the producer of the route's shard
(recorded in the worker's installed route). Budgets: each shard's
`bridge.tx` cap is the **full** configured total, and one shared parent
budget node enforces the aggregate, so a hot shard can still absorb a
burst of today's size (a full reserve fences the session, so an even split
would turn today's bursts into fenced sessions at K = 4). The same applies
to `net.tx`, `net.rx` and the TLS budget: per-shard nodes under one
parent. Memory added per shard: about 20 KiB of egress tables, plus 48 KiB
of ingress tables per worker per shard. Grants from different shards to
one destination inbox are not coordinated; the destination's channel
round-robin keeps them fair at the inbox.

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

Exit: with K = 4 and 4 or more peers, the server reaches at least 3x
the single-shard rate. Clients run on box-2 (wired LAN) or on enough
local cores that every client `gogo-io` stays below 0.9 core; a run where
a client saturates does not count. `--io-threads 1` within 5% of phase 2.

## 8. Standing credit window (independent, negotiated, after phase 3)

Today every data frame needs a credit request and grant (2.5-2.8 wire
frames per data frame). A standing window would grant ahead so that
active channels stop paying a round trip per frame. The flow-control design
deliberately forbids speculative idle grants, and the review confirms why:
16 units of about 4.2 KiB is about 67 KiB per channel against a 2 MiB /
256-item domain RX inbox, so about 16 idle channels would fill it, and a
local `reserve` that then meets FULL fences the local pair. A receiver also
cannot take back storage behind a grant it has already sent: the sender's
later frame would get `PEER_QUOTA` and the session would close.

So the window is small and earned:

- New capability `PEER_CAP_CREDIT_WINDOW`, used only when both sides offer
  it; otherwise today's protocol.
- Only channels that carried data recently (default: in the last 100 ms)
  get unasked grants, at most 1-2 units each, drawn from a capped budget
  child of the domain RX inbox (default 1/8 of it), never from the
  inbox's own headroom.
- Reclaiming needs a return frame: the receiver sends REVOKE(n) and the
  sender answers RETURN(n) with the unused units, or uses them first. Only
  returned units are released. This is wire protocol and gets its own short
  design against [flow control](2026-11-29-peer-flow-control.md).
- Built after phase 3 is stable, so its effect is measured alone (two risky
  changes at once would confound the numbers). The shard tables in §7 keep
  per-channel window fields from the start.

Expected: most data frames on busy channels need no credit frames, which
removes up to about 60% of wire frames on those channels and the extra
round trips of back-to-back Calls; an idle channel's first Call still pays
today's three round trips.

## 9. Testing and measurement gates

- Every phase: `make test`, all peer TSan/ASan targets (Linux runs them
  under `setarch -R` because of the kernel's mmap randomization), the
  peersoak 1 h smoke, and `tools/peerbench -matrix scale` before/after with
  the numbers committed to `docs/benchmarks/`.
- Phase 2: the fence-under-load stress test, the word-protocol model
  test, the event-order and new-pair tests; lock acquisitions per Call
  measured with `mutexprof` (target under 1 on the steady path).
- Phase 3: an accepted fd passed to a shard that fails before reading it;
  a rival HELLO on one shard while the active session lives on another
  (identity conflicts behave as today); a reconnect landing on a different
  shard; K = 1, 2, 4, 16 in the network suites; drain with traffic on every
  shard; the probe acknowledged by all shards.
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
| `runtime/server/README.md` thread names (:571), `probe_ack` meaning (:639); `PEER_SERVER.md` :366, :973 | | | per-shard threads and probe | |
| [peer-runtime.md](../peer-runtime.md) limits table (:220-228) and `bridge.tx` note (:490) | | | per-shard meaning of every limit | window budget |
| [flow control](2026-11-29-peer-flow-control.md) bounds table; [budget tree](2026-11-30-peer-budget.md) | | | per-shard budget nodes | window budget child, REVOKE/RETURN |
| `tools/peerbench`, `tools/peersoak` flags | | | `--io-threads` in matrices | |

## 11. Follow-ups (out of scope)

- Several connections per peer, for a single hot peer beyond one core.
- Rebalancing connections between shards.
- io_uring or busy-polling for the shards.
- Same design for the v1 star mode, if it ever needs it.

## 12. Open questions, with recommendations (after review)

1. **Default `--io-threads`.** 1 until the phase 3 gates pass; then
   `min(4, max(1, cores/8))` capped by `max-peers`.
2. **Should shard 0 also carry data?** Yes, with a lower placement weight,
   because handshakes, discovery and `diag_refresh` run there.
3. **Order.** Phase 1 first, without 1.6 (moved to phase 2) and with 1.4
   only together with its poll fix.
4. **Credit window.** Design right after phase 2; build after phase 3 is
   stable, measured alone.
5. **Keep `--io-threads 1` forever?** Yes: the reference configuration and
   the simplest path on macOS/kqueue.

## 13. Review findings and where they are answered

| # | finding | answered in |
|---|---|---|
| 1 | a new local pair could drop its first frame (valid word, route not installed, `dirty` not set) | §6.2 "valid but not installed", §6.5 new-pair test |
| 2 | per-route words lose atomic connection fencing; word/event order | §6.2 connection word and order rule, §6.5 event-order test |
| 3 | post-READY hand-off does not fit the network layer; peer-keyed global state | §7.2 rewritten: ownership from the first byte, control block, slot ranges, gossip as commands |
| 4 | the wrong mechanism credited for slot-reuse safety | §6.5 (`cleaned[]` handshake, increment before validate, seq_cst) |
| 5 | `credit_blocked` lost wake-ups | §6.2 `credit_blocked` |
| 6 | hot-path reads of mutable route fields; missing shared counters | §6.2 hot-path fields |
| 7 | batching drain validity breaks DOWN ordering | §5 1.6 moved to phase 2 with re-validation |
| 8 | skipping the self-wake stalls the poll | §5 1.4 with the poll change |
| 9 | read-ahead needs `SSL_has_pending`; memory unmeasured | §5 1.7 |
| 10 | 1.1/1.2 details wrong | §5 1.1, 1.2 |
| 11 | missing O(table) costs | §5 1.3, 1.3b |
| 12 | even TX budget split fences bursts; net/TLS budgets | §7.4 |
| 13 | standing window breaks flow-control invariants | §8 rewritten |
| 14 | gates not measurable as written | §6 exit (4x, target 6x), §7 exit (client saturation rule), §9 mutexprof |
| 15 | docs table incomplete | §10 |
